# Reviewing Percona MLE

A guide for engineers reviewing this code: what to read first, how a call goes through it, each area with its
files, the parts of the specification it implements, what to look for, and the tests that cover it.

**How the code was written.** An AI coding agent (Claude Code) wrote the code, its comments, tests and documents,
directed by one engineer, who set the architecture and agreed a design before each phase. The protocol
specification was reviewed in six rounds; the code had two AI-assisted reviews (the proof of concept's and the
MVP's; their findings were fixed). No engineer other than its author has reviewed it yet. Read the comments as
claims to check against the code, not as facts.

## 1. Before the code (about an hour)

1. `README.md`: what MLE is, the three workers, and the **Layout** table (what each directory holds).
2. `docs/protocol.md`, the host–worker protocol, specification 1.0. Enough to start:
   - §1 terms, roles and trust (who trusts whom: the host trusts nothing a worker sends);
   - §3–§5 the shared memory region, turns, messages and chunks;
   - §8–§10 the dialogue, the operations, SQL from guest code;
   - §11 interruption, deadlines, a worker's death;
   - §16 sequence diagrams.

   The rest is reference: encoding (§7), limits (§12), validation (§13), test vectors (§17), host policy
   (Appendix A), languages (Appendix B). Code comments cite it by section: `§10.1` is always protocol.md.
3. `docs/limits.md`: what MLE does not do, decided.
4. `docs/prewarming.md` if you review pools, the worker cache or memory.

## 2. The processes

```mermaid
---
config:
  flowchart:
    wrappingWidth: 400
---
flowchart LR
  subgraph MY["mysqld"]
    direction TB
    CM["<b>component_mle</b> (component_mle/)<br/>routines, sessions, SQL from routines,<br/>sysvars, UDFs"]
    HL["<b>libmle_host</b> (host/, include/mle/)<br/>the host side of the protocol;<br/>client of the launcher"]
    CM --> HL
  end
  L["<b>mle_launcher</b> (launcher/)<br/>one per server; clone3 into a cgroup leaf,<br/>rlimits, Landlock, warm pools;<br/>reaps workers, reports exits and OOM kills"]
  subgraph WK["worker processes"]
    direction TB
    WN["one per session, principal (§1) and kind;<br/>kept for a later session of the same principal<br/>(engine_reuse_worker)"]
    J["<b>mle_worker</b> (worker/graalvm/:<br/>main.cc + Java in src/main/java)<br/>JVM: GraalJS, GraalPy, Java"]
    P["<b>mle_cpython_worker</b> (worker/cpython/)<br/>CPython"]
    V["<b>mle_v8_worker</b> (worker/v8/)<br/>V8 (libnode)"]
    SC["each installs its seccomp filter<br/>(worker/common/seccomp.cc) before any guest code"]
    WN ~~~ J ~~~ P ~~~ V ~~~ SC
  end
  MY -->|"socket<br/>(shared/launcher_protocol.h)"| L
  L -->|"clone3, exec"| WK
  MY <==>|"mailbox (§3, §4),<br/>control socket (§6), pidfd"| WK
  classDef host fill:#dbeafe,stroke:#1d4ed8,color:#000
  classDef worker fill:#dcfce7,stroke:#15803d,color:#000
  classDef infra fill:#fef3c7,stroke:#b45309,color:#000
  classDef fixed fill:#f3f4f6,stroke:#6b7280,color:#000
  class CM,HL host
  class J,P,V worker
  class L infra
  class WN,SC fixed
  style MY fill:#3b82f61a,stroke:#1d4ed8
  style WK fill:#22c55e1f,stroke:#15803d
```

The host and a worker share one memory region (the mailbox: a header, statistics and an arena; §3) and take turns
on it (§4); a control socket carries interrupts (§6); the host holds the worker's pidfd. mysqld never forks: the
launcher is its own process.

## 3. One CALL through the code

A `CALL p(1)` of a `LANGUAGE PYTHON` procedure:

1. **The server** routes the routine's language to `component_mle` (the language router, `lang_router.language_map`).
   `component_mle/component.cc`: `Services::execute` → `Session::execute` (`component_mle/session.cc`).
2. **Arguments**: `Routine::read_args` (`component_mle/routine.cc`) reads them through the `mysql_stored_program_*`
   services into `mle::Value`s (`include/mle/value.h`).
3. **The worker**: `Session::prepared_worker` → `Session::worker_for` takes the session's worker for this principal
   and kind (§1; `component_mle/session.h`), or one kept from an earlier session of the same principal
   (`engine_reuse_worker`, `component_mle/engine.cc`), or one from the launcher's pool (`engine_new_worker`,
   `host/launcher.cc`, `launcher/main.cc`), sends OPTIONS and PREPARE when needed.
4. **The request**: `mle::Worker::call` → `Worker::request` (`host/worker.cc`) encodes CALL (`host/codec.cc`),
   posts it in the mailbox and waits for the turn to come back (`Worker::wait_post`, `Worker::receive`).
5. **In the worker** (JVM): `Mailbox` (FFM, futex) → `Dispatcher` → `Polyglot` (GraalPy) runs the routine. Its
   SQL goes through `PySql` / `GuestSql` → `com.percona.mle.sql.Session` → an SQL message to the host.
   CPython: `worker.py` `Dispatcher.serve` → `_mlewire.serve` (`module.cc`: the request loop; simple routines
   run there in C++) → `Dispatcher.handle` → `sql.py`.
   V8: `Worker::handle` → `Worker::call` (`worker/v8/worker.cc`) → `sql.js`.
6. **SQL from the routine**: the host serves it inside the same CALL (`Worker::serve_sql`) through
   `CallHooks` → `SqlRunner` (`component_mle/sql.h`): `mysql_stmt_*` services on the session's thread, in its
   transaction, with the routine's security context; rows go back in batches (§10.3).
7. **The result**: RESULT (§9.4) is decoded (`host/codec.cc`, every length checked); console output is kept
   (`Session::keep_console`) and may become warnings (`Session::console_to_warnings`); a failure becomes the
   error (`Session::report`, only then); OUT values are stored (`Routine::store_results`).
8. **KILL** at any point: `Worker` polls `CallHooks::killed()` at every bounded sleep; once a request waits long
   or runs SQL, the server's kill handler (`Session::install_kill_handler`, `KillGuard`) interrupts at once.
   Either way INTERRUPT goes on the control socket (`Worker::interrupt`); the worker raises it in guest code
   (`Control.java`, CPython's `mailbox.cc`, V8's `TerminateExecution`); after a grace period the host ends the
   worker (§11).

The same call as a sequence (JVM worker, one SQL statement from the routine, no failure or KILL):

```mermaid
sequenceDiagram
  participant C as Client
  box rgba(59, 130, 246, 0.1) mysqld
  participant S as server
  participant M as component_mle<br/>Session / SqlRunner
  participant H as libmle_host<br/>mle::Worker
  end
  box rgba(34, 197, 94, 0.12) worker process
  participant W as worker (JVM)<br/>Mailbox → Dispatcher → Polyglot
  end
  C->>S: CALL p(1)
  S->>M: Services::execute → Session::execute
  M->>H: Session::prepared_worker
  H->>W: OPTIONS, PREPARE (if needed)
  M->>H: Worker::call
  H->>W: CALL (posted in the mailbox)
  Note over W: the routine runs
  W->>H: SQL
  H->>M: Worker::serve_sql → CallHooks → SqlRunner
  M->>S: mysql_stmt_* (the session's thread and transaction)
  S-->>M: rows
  H->>W: SQL_RESULT (rows in batches)
  W->>H: RESULT
  H-->>M: Worker::call returns
  M->>S: Routine::store_results, console (Session::keep_console)
  S-->>C: OK
```

## 4. Areas

Suggested order. Each area can be reviewed on its own once §1–§3 above are read.

### 4.1 Protocol core and host library — high risk

| | |
|---|---|
| Files | `shared/protocol.h` (constants, layouts), `include/mle/codec.h` + `host/codec.cc` (bodies), `include/mle/worker.h` + `host/worker.cc` (turns, requests, SQL serving, failures), `include/mle/launcher.h` + `host/launcher.cc`, `shared/launcher_protocol.cc` (mysqld's client of the launcher: socket messages, the descriptors it passes); the zone files' reader `shared/tzif.h` + `shared/tzif.cc` is reviewed with time zones in §4.3 |
| Spec | §3–§5, §7–§9, §12, §13 |
| Look for | decoding of worker messages as hostile input (lengths, counts, nesting, UTF-8); turn and memory ordering (§4.2: a sequentially consistent post and sleep-flag handshake, acquire on discovery); chunk reassembly and size limits; every failure path ends the worker, never mysqld; what happens to the session when a worker dies mid-call |
| Tests | `unittest/host/codec-t.cc`, `codec_fuzz-t.cc`, `worker_protocol-t.cc` (scripted bad workers: `unittest/support/mle_test_worker.cc`, `proto_scripts.cc`), `unittest/worker/worker_failures-t.cc`; MTR `test_worker_violations` |

### 4.2 Launcher and sandbox — high risk

| | |
|---|---|
| Files | `launcher/main.cc` (poll loop, pools), `launcher/child.cc` (descriptors, rlimits, Landlock, exec), `launcher/cgroup.cc` (leaves and limits), `worker/common/seccomp.cc` (the filter every worker installs), `packaging/selinux/`, `packaging/apparmor/` |
| Spec | §2, §6, §11.4–§11.6, Appendix A |
| Look for | what a worker can reach: files (Landlock rules), syscalls (the seccomp list: no new processes, no exec, no sockets but AF_UNIX pairs, no ptrace), other processes; descriptor leaks into workers; cgroup leaf ownership with several mysqld on one host; a launcher or worker crash never takes mysqld down; the SELinux and AppArmor rules grant no more than the code needs |
| Tests | `unittest/launcher/launcher-t.cc`; MTR `seccomp_process`, `failures`, `v8_failures`, `*memory_limit`, `numpy_memory` |

### 4.3 The component (inside mysqld) — high risk

| | |
|---|---|
| Files | `component_mle/component.cc` (services, install), `session.h/.cc` (workers per principal, execute, KILL, console), `routine.h/.cc` (arguments and results), `sql.h` with `sql.cc` (statements held, kept, errors), `sql_statements.cc` (preparing, binding, running), `sql_results.cc` (rows, replies) and `sql_internal.h` (what they share): SQL from routines, `engine.h/.cc` (launcher, generations), `privileges.h/.cc` (the `CREATE_<LANGUAGE>_ROUTINE` privileges), `settings.cc` (also the server paths workers never see), `status.cc`, `udfs.cc`, `accounts.h/.cc`, `time_zone.h/.cc` with the compiled zone files' reader `shared/tzif.h` + `shared/tzif.cc` (TZif, Appendix A; also used by the V8 worker, `worker/v8/values.cc`) |
| Spec | §1 (principals), §9, §10, §11.1–§11.3, Appendix A |
| Look for | privileges: SQL runs with the routine's security context (definer or invoker); the per-language CREATE privilege (`check_create_privilege`); a worker serves one principal (§1: the routine's owner and the account its SQL runs as) and is retired when one of them is dropped or renamed (`accounts.h`); locking between sessions and the engine (`engine.cc`); memory the host holds for a routine's SQL (§10.7, `SqlBudget`); errors and warnings reaching the client; everything a nested call (a routine calling a routine) can change under its caller; replication and the binary log of SQL from routines; the language router and js_lang side by side (the V8 worker shares `CREATE_JS_ROUTINE` with js_lang) |
| Tests | MTR suite (`mysql-test/suite/component_mle/t/`): `sql_*` (`sql_rpl`: replication), `router`, `accounts_change`, `review_isolation`, `session_state`, `options_replace`, `worker_reuse`, `install_errors`; gtests `accounts-t`, `time_zone-t`, `tzif-t` |

### 4.4 The JVM worker (Java)

| | |
|---|---|
| Files | `worker/graalvm/main.cc` (the JVM's start: not dumpable, the seccomp filter, libjvm by dlopen, no exec); `worker/graalvm/src/main/java/com/percona/mle/`: `worker/` — `Main`, `Mailbox`, `MessageReader/Writer`, `Dispatcher` (requests), `Control` (interrupts), `Polyglot` (GraalJS and GraalPy context), `JsOracle` (Oracle's JavaScript rules), `JavaRoutines` (javac in memory), `GuestSql`/`JsSql`/`PySql`/`JavaSql` (the SQL API per language), `LibraryFileSystem` (CREATE LIBRARY), `MemoryWatch`, `ThreadWatch`, `FrameLimit`; `sql/` — the SQL API core (`Session`, `SqlResult`, `Statements`, `PreparedStatement`, `BatchRewrite`, `ValueMapper`); `api/` — the host API (`Mle`, `MleSql`, `MleSqlException`, `MleJson`); `vectors/` and `stats/` — the vector and statistics library (`Vectors`, `Stats`, ...); `internal/` — their engine (`VectorEngine`, `GuestVectors`), public to the library's packages but not to guests (`Polyglot.lookupAllowed`) nor to Java routines (javac does not see it, `JavaRoutines`; nor does their class loader, `ApiLoader`) |
| Spec | §9, §10, §11.1, Appendix B; the JavaScript API follows Oracle's MLE documentation |
| Look for | a malformed host message ends the process (`ProtocolFailure`); guest code cannot reach the worker's internals (class loaders, polyglot access); interrupts at every blocking point; memory and threads a routine leaves behind |
| Tests | `unittest/worker/java_worker-t.cc`, `polyglot_worker-t.cc`, `body_forms-t.cc` (the routine body forms); MTR without a prefix (`js_*`, `py_*`, `java_*`, `polyglot_*`, `sql_js`, `sql_py`, `sql_java`, `libraries*`, `vectors*`, `stats*`) |

### 4.5 The CPython worker

| | |
|---|---|
| Files | `worker/cpython/main.cc` (embedding), `module.cc` (`_mlewire`: request loop, statements, SQL round trips), `codec.cc` (values, rows, columns into numpy), `mailbox.cc` (GIL-free waits, interrupts); `python/mle_cpython/`: `worker.py` (dispatcher), `sql.py` (the SQL API, same names as the JVM worker's Python API), `wire.py`, `sql_batch.py`, `libraries.py` |
| Look for | reference counting and error paths in the C++ (`Ref` owns a `PyObject` reference: look for raw ones); bounds checks in `codec.cc`; what guest Python can import or patch (`_ban_threads`, the site directories) |
| Tests | `unittest/worker/cpython_codec-t.cc`; MTR `cpython_*` — most run a JVM worker's Python test on CPython (`include/py_on_cpython.inc`) |

### 4.6 The V8 worker

| | |
|---|---|
| Files | `worker/v8/main.cc`, `worker.h/.cc` (isolate, requests, errors, Oracle's routine form), `values.h/.cc` (MySQL values ↔ JavaScript, by `JsOracle.java`'s rules), `modules.cc` (ES modules, libraries, npm packages), `api.js`, `sql.js` (the SQL API in JavaScript) |
| Look for | handle scopes and `TryCatch` on every path into V8; heap limits and `TerminateExecution`; that `sql.js` and `JsSql.java` behave the same (the conformance suite is the check) |
| Tests | `unittest/worker/v8_values-t.cc`; MTR `v8_*` — most run the JVM worker's JavaScript test on V8 (`include/js_on_v8.inc`) |

### 4.7 Shared by the native workers

`worker/common/`: `mailbox.h/.cc` (start-up checks, turns, chunks, READY), `wire.h` (bounds-checked reading
and writing), `statements.h` (the statement states of §10.1), `result.h/.cc` (RESULT bodies). Used by the
CPython and V8 workers; the JVM worker has the same in Java (`Mailbox`, `MessageReader`, `Statements`).
`unittest/worker/worker_conformance-t.cc` runs one set of cases against every worker kind.

### 4.8 Build, packages, tools

`CMakeLists.txt`, `cmake/` (building against a server tree, packages), `packaging/` (deb, rpm, AppArmor,
SELinux), `docker/`, `tools/mle_package` (the DBA's npm/PyPI/Maven tool), `tools/mle_aot_cache`, `ci.sh`, `perf/`.

## 5. Where the risk is

In order of what a mistake would cost:

1. **mysqld's safety**: anything in `component_mle/` and `host/` that can crash, hang or leak in the server, whatever
   a worker does (§1: the host trusts nothing a worker sends).
2. **Isolation**: the sandbox (launcher, seccomp, Landlock, cgroups, SELinux, AppArmor) and the rule that a worker
   serves one principal (§1), so code that takes over a worker can do only what its owner's code may do.
   Third-party packages (`mle.package_dir`, `tools/mle_package`; MTR `packages`) are code every routine can
   import: `engine.cc` warns when mysqld can write there. Debug-only paths (`mle.debug_test_worker`,
   `mle_debug_worker_pid`) are under `#ifndef NDEBUG` and must stay out of release builds.
   A known deviation: at CREATE the code is checked in a (creator, creator) worker, where §1 says
   (definer, creating account); the server does not tell the definer then (`component_mle/session.h`).
3. **Privileges of SQL from routines**: security context, definer/invoker, what a nested call can do.
4. **Concurrency**: the mailbox turns (§4), KILL racing a call's end, sessions sharing the engine.
5. **Data**: value conversions (temporal types and time zones, DECIMAL, unsigned integers, VECTOR, charsets),
   which are many and per language.

Performance code has fast paths (`host/worker.cc`; the CPython worker's `module.cc` and `codec.cc`); a change that
simplifies one should be measured: `perf/regression.py` compares two builds side by side, but its cases cover the
JVM worker only, so the CPython and V8 workers are measured with `perf/bench.py` (one build's absolute numbers).

## 6. Conventions you will meet

- `§n.m` is a section of `docs/protocol.md`; `Appendix A` and `B` are its appendices.
- Comments cite **design notes that are not in this repository**: `exp note 62`, `14-phase6-libraries.md`,
  `11-phase4-component.md §6`, decisions `D-10`, `D-14`. They hold the reasoning and measurements behind a
  choice; ask the author when a comment's reason is not enough on its own.
- Comments also cite **earlier review findings** by id (`C15`, `V8-11`, `review C110`, `MVP review ...`); the
  fix is in the code and a test, the review reports are not in the repository.
- MLE defines no error numbers of its own: it reports through the server's language-component errors
  (`ER_LANGUAGE_COMPONENT*`, e.g. 6000, 6113), which js_lang uses too.
- MTR tests named `*_mvp`, `review_*`, `*_fixes` hold the regression tests of those reviews.
- C++: C++20. Headers are `.h`, as the server's. Every include of the project's own headers is a path from the
  source tree's root (`"component_mle/session.h"`, `"shared/protocol.h"`, `"worker/v8/values.h"`), except
  libmle_host's API (`"mle/worker.h"`, from `include/`); a header's guard is that path (`MLE_SHARED_PROTOCOL_H`,
  `MLE_WORKER_H`). Namespaces: `mle` (libmle_host's API), `mle::wire`, `mle::tz` and `mle::launcher` (`shared/`:
  the protocol, the zone files, the launcher's messages; the launcher too), `mle::component`, `mle::common` (the
  workers' shared code), `mle::cpython`, `mle::v8w`. Java 25.

## 7. Building, testing, reading the API

    cmake -G Ninja -S percona-mle -B BUILD-mle -DMYSQL_SOURCE_DIR=<server source> -DMYSQL_BUILD_DIR=<server build>
    ninja -C BUILD-mle
    ./ci.sh BUILD-mle                      # builds, then every gtest and the MTR suite
    BUILD-mle/mtr <test>                   # one MTR test (in a delegated cgroup: see README, Test)

API documentation from the code's comments: `ninja -C BUILD-mle mle_docs` (needs doxygen; graphviz for diagrams)
writes `BUILD-mle/docs/cpp/html/index.html` (C++ and the workers' Python, with this guide and the specification)
and `BUILD-mle/docs/java/index.html` (Javadoc of the JVM worker, package-private classes included).

## 8. Reporting findings

One finding per item: file and line, what is wrong, the input or sequence that shows it, and how serious it is
(blocker: mysqld crash, isolation or privilege escape, data corruption; major: a wrong result or a lost error;
minor; nit). Findings are fixed with a regression test in the MTR suite or the gtests; findings about the
specification are fixed in `docs/protocol.md` first, then in every worker.
