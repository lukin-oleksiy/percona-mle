# Percona MLE — multi-language stored programs for Percona Server

Stored functions and procedures in **JavaScript**, **Python** (with numpy) and **Java**, run in sandboxed worker
processes outside the server, with SQL from routines in every language.

```sql
CREATE FUNCTION similarity(a VECTOR(768), b VECTOR(768)) RETURNS DOUBLE DETERMINISTIC LANGUAGE PYTHON AS $$
    import numpy as np
    return float(a @ b / (np.linalg.norm(a) * np.linalg.norm(b)))
$$;
```

Three kinds of worker, one package each (the JVM worker's Python and JDK in packages of their own); they can be installed together, and a routine's `LANGUAGE` chooses the
worker:

| Worker | `LANGUAGE` | Runtime | For |
|---|---|---|---|
| JVM worker | `JAVASCRIPT` (Oracle MySQL compatible), `PYTHON`, `JAVA` | GraalVM: GraalJS, GraalPy, Java | all three languages, calls between them (polyglot), libraries shared across languages, the built-in vector and statistics library (`com.percona.mle.vectors`, `com.percona.mle.stats`) |
| CPython worker | `CPYTHON` | the distribution's CPython (3.12+) with numpy | Python with little memory and a fast start |
| V8 worker | `JS` | the distribution's libnode (V8) | JavaScript with little memory and a fast start; the language name js_lang uses |

All three speak one protocol with the server, specified in `docs/protocol.md` (version 1.0), start through the
same launcher and sandbox, and give guest code the same SQL API.

A separate product: it builds against Percona Server and installs into it as a component (`component_mle`); the
server needs only its generic language router (`component_lang_router`, built with js_lang or
`-DWITH_LANG_ROUTER=ON`). Supported server lines: trunk-based releases (26.x), then 9.7.

*An MVP:* the protocol is specified and reviewed, the three workers implement it; not for production yet. Licensed
under the GNU General Public License version 2 (`LICENSE`), as Percona Server. Code comments cite the project's
design notes by name (e.g. `14-phase6-libraries.md`); those notes are not published.

## Layout

mysqld loads `component_mle`, which uses the host library to talk to workers; the workers themselves are started by
`mle_launcher`, a process of its own that sandboxes them (mysqld is not forked).

| Directory | What |
|---|---|
| `component_mle/` | `component_mle`, the part inside mysqld: the language service (routines, libraries), sessions and their workers, SQL from routines, the UDFs (`mle_eval`, `mle_session_state`, ...), the `mle.*` system variables and `mle_*` status variables, accounts and time zones |
| `host/` | `mle_host`, the host library linked into the component (also the tests and the harness): the host side of the host–worker protocol (`worker.cc`), its codec, the client of the launcher, the default set-up of each worker class (`defaults.cc`) |
| `include/mle/` | the host library's API: messages and values (`codec.h`, `value.h`), workers (`worker.h`), the launcher (`launcher.h`), the installed layout (`defaults.h`) |
| `shared/` | `mle_shared`, what every MLE process uses: the protocol's constants and layouts (`protocol.h`), the launcher's control messages (`launcher_protocol.h/.cc`), the reader of the compiled zone files (`tzif.h/.cc`, also used by the V8 worker) |
| `launcher/` | `mle_launcher`, the process that starts every worker: mailbox and socket per worker, warm pools, clone, Landlock, rlimits, the cgroup leaf with its limits (`cgroup.cc`), exits and OOM kills reported to mysqld |
| `worker/graalvm/` | the GraalVM worker (GraalJS, GraalPy, Java): `mle_worker`, its executable (`main.cc`: the seccomp filter, then the JVM through JNI on a thread with a known stack), and its Java part, built with Maven (`pom.xml`): `mle-worker.jar`, the AOT cache, the GraalPy venv with numpy (`python/pom.xml`) |
| `worker/graalvm/src/main/java/com/percona/mle/` | the GraalVM worker's Java code: `worker/` (protocol, dispatcher, GraalJS, GraalPy and Java routines, libraries, Oracle's JavaScript rules), `api/` (the host API of routines: `Mle`, `MleSql`), `sql/` (the SQL API of routines), `vectors/` and `stats/` (the built-in vector and statistics library), `internal/` (their shared engine: kernels, threads, guest arrays; guests cannot look it up) |
| `worker/cpython/` | `mle_cpython_worker`, the CPython worker: the embedding and the `_mlewire` extension in C++, the dispatcher and SQL API in Python (`python/mle_cpython/`) |
| `worker/v8/` | `mle_v8_worker`, the V8 worker on the distribution's libnode: C++ (values, modules, the worker) and the JavaScript it embeds (`api.js`, `sql.js`) |
| `worker/common/` | C++ shared by the workers: the seccomp filter every worker kind installs (`seccomp.cc`); for the native workers (CPython, V8) the mailbox, the wire reader and writer, the statements of §10.1, the RESULT writer |
| `tools/` | `mle_package` (the DBA's tool for npm, PyPI and Maven packages), `mle_aot_cache` (makes the AOT cache at install) |
| `unittest/` | GoogleTest tests, 14 binaries with all workers built, in a directory per what they test: `shared/` (the zone files' reader), `host/` (codec, protocol), `launcher/`, `component_mle/` (accounts, time zones), `worker/` (each worker kind, failures, body forms, the conformance of all workers); `support/`: what tests share, `mle_test_worker` (a scripted worker for protocol tests), `mle_proto_scripts` |
| `mysql-test/suite/component_mle/` | the MTR suite: `t/` and `r/`; `include/` (requirements, and the scripts that run JavaScript tests on V8 and Python tests on CPython); `std_data/` (a package directory) |
| `docs/` | `protocol.md`: the host–worker protocol, specification 1.0; `protocol-review.md`: its reviews, the differences from the code before it, the measurements; `limits.md`: known limits; `prewarming.md`: pools, pre-warming and worker reuse, for administrators |
| `perf/` | `regression.py` (two builds side by side), `bench.py` (every runtime of one build), `mle_perf.py` (what they share), their SQL; `e2e/`: against the same logic in an application over a network; `results/`: published runs (JSON) |
| `perf/harness/` | `mle_harness`, a command-line driver for workers without mysqld (development: start-up, calls, memory) |
| `docker/` | the server + MLE image (`Dockerfile`), the DBA tools image (`Dockerfile.tools`, with a GraalPy launcher), compose, `run.sh` (start, SQL, status), `demo/` (five demos: their SQL, `demo.sh` to check and show them, `HOWTO.md`) |
| `packaging/` | the packages' scripts: `debian/`, `rpm/`, the AppArmor profiles (`apparmor/`), the SELinux policy (`selinux/`) |
| `cmake/` | `packaging.cmake` (the packages: CPack, deb and rpm), `server.cmake` (building against a configured Percona Server tree), `mtr.sh.in` (the `mtr` wrapper of a build) |
| `ci.sh` | builds and runs every test, with cgroups, Landlock and all workers required |

## Build

Needs: a configured and built Percona Server (with the language router and its unit tests), a GraalVM Community
JDK 25 (`MLE_JAVA_HOME`, default `$JAVA_HOME`), Maven, network access to Maven Central, the GraalPy wheel index and, for the CPython worker, PyPI.
MLE uses GraalVM 25.6.5.1: the GraalJS, GraalPy and polyglot jars of that version (`graalvm.version` in
`worker/graalvm/pom.xml` and `worker/graalvm/python/pom.xml`), on the matching GraalVM Community JDK 25.0.5.1. The last commit
on GraalVM 25.5.5.0.3 is tagged `graalvm-25.5.5.0.3`.

    cmake -G Ninja -S percona-mle -B BUILD-mle \
          -DMYSQL_SOURCE_DIR=<server source> -DMYSQL_BUILD_DIR=<server build> [-DMLE_BUILD_JDK=ON]
    ninja -C BUILD-mle

**Workers by language name** (exp design note 63): every installed worker runs its languages at once. The JVM
worker runs `LANGUAGE JAVASCRIPT` (GraalJS), `PYTHON` (GraalPy) and `JAVA`; the CPython worker `LANGUAGE CPYTHON`;
the V8 worker `LANGUAGE JS` (the name js_lang uses: `lang_router.language_map` picks which component runs it). A
session that uses two kinds holds two workers. Each kind has its own pool and limits (`mle.pool_size`,
`mle.memory_max`, `mle.heap_max` for the JVM worker; `mle.cpython_*`, `mle.v8_*`) and its own privilege
(`CREATE_CPYTHON_ROUTINE`; `CREATE_JS_ROUTINE`, shared with js_lang).

**The CPython worker** (`-DMLE_CPYTHON=ON`, the default when Python 3.12 or later with its headers is found,
e.g. `python3-dev`): `mle_cpython_worker` embeds the distribution's CPython and runs `LANGUAGE CPYTHON`, with
the same launcher, sandbox, protocol and SQL API (exp design note 62). A worker takes 11–16 MB (PSS; 22–31 MB
with numpy) instead of hundreds, answers a new connection's first call in about 60 ms, and frees numpy memory at
once. The build installs numpy
(`MLE_CPYTHON_NUMPY`, default `numpy==2.4.4`) from PyPI into `cpython/site-packages`. In a build tree the
worker's Python code (`worker/cpython/python`) is linked, not copied: an edit needs no build, the next worker
reads it. Not on CPython: Java and JavaScript routines, cross-language libraries and the GraalVM-only helpers
(`com.percona.mle.stats`: Stats, Frame; `com.percona.mle.vectors`: Vectors, VectorSet).

**The V8 worker** (`-DMLE_V8=ON`, the default when V8's headers and libnode are found, e.g. `libnode-dev` or
`nodejs-devel`): `mle_v8_worker` runs `LANGUAGE JS` on the distribution's libnode; V8 itself is not built here. A
release build sets `-DMLE_REQUIRE_ALL_WORKERS=ON`, so that a worker that cannot be built fails the configure step
instead of leaving its package out.

The build type follows the server build's (a debug server gives a debug MLE). For development the build links
`component_mle.so` and `mle/` into the server build's `plugin_output_directory`
(`-DMLE_LINK_INTO_SERVER_BUILD=OFF` to skip).

## Test

    ./ci.sh BUILD-mle                                    # build, every gtest and the MTR suite

`ci.sh` runs the tests in a delegated cgroup v2 (`systemd-run --user --scope -p Delegate=yes`), which the
workers' memory and process limits need, and turns the skips of a test that cannot run (no cgroup, no Landlock,
a worker kind not built) into failures. By hand:

    systemd-run --user --scope -q -p Delegate=yes BUILD-mle/mtr --parallel=4   # the MTR suite
    systemd-run --user --scope -q -p Delegate=yes BUILD-mle/runtime_output_directory/mle_codec-t   # each gtest

Without a delegated cgroup the memory-limit tests skip (`have_mle_cgroup.inc`). The benchmarks among the gtests
are disabled; `--gtest_also_run_disabled_tests` runs them.

Performance, a change against the commit before it (release builds, a quiet machine, the CPU governor
`performance`; about 25 minutes for 5 rounds):

    git worktree add ../percona-mle-base <commit>        # the code to compare with, built once:
    cmake -S ../percona-mle-base -B ../BUILD-mle-base -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
      -DMYSQL_SOURCE_DIR=... -DMYSQL_BUILD_DIR=<release server build> -DMLE_BUILD_JDK=ON \
      -DMLE_LINK_INTO_SERVER_BUILD=OFF -DMLE_WITH_UNIT_TESTS=OFF && ninja -C ../BUILD-mle-base
    perf/regression.py --server <release server build> --base ../BUILD-mle-base --new ../BUILD-mle-release

It runs each case of `perf/setup.sql` (the call path, values of every kind, SQL from routines read and written,
libraries, errors, vectors, a new connection's worker) on both builds in alternating order on the same data, and
exits with status 1 when a case is slower: the median over the rounds beyond the threshold (5 % by default; wider for the connection, scan and error cases), for the best
and for the median run of a round, and slower in all rounds but one.

## Performance

Absolute numbers of one build, every runtime (about 10 minutes), and an application against the same logic in a
stored procedure (8 to 10 minutes); `perf/README.md` and `perf/e2e/README.md` say what each case does:

    perf/bench.py --server <release server build> --mle ../BUILD-mle-release --wait-quiet --json bench.json
    perf/e2e/e2e.py --server <release server build> --mle ../BUILD-mle-release --wait-quiet --json e2e.json

**The run below:** 30 Nov 2026, after a fresh boot with the machine otherwise idle, full runs (not `--quick`), one run
of each tool; the JSON with every measurement is in `perf/results/2026-11-30/`. A developer laptop, not a dedicated
machine: HP ZBook Power G10 A, AMD Ryzen 9 7940HS (8 cores, 16 threads), 64 GB, Ubuntu 26.04.1, kernel 7.0, CPU
governor `performance`, transparent huge pages `madvise` with defrag `defer` (advised for numpy-heavy work: with
`mle.numpy_huge_pages` `AUTO`, the default, numpy's huge pages are on only where THP defrag is `defer` or `never`).
Release builds (RelWithDebInfo): MLE `84bec41`, Percona Server 26.7.0 with js_lang and the language router. GraalVM CE
25.6.5.1 (JDK 25.0.5.1), GraalPy 25.6.5 (Python 3.13), CPython 3.14.4, numpy 2.4.4, libnode 127. MLE defaults, except
`mle.sql_result_max` 1 GB in both runs, and `mle.heap_max` 2 GB and `mle.memory_max` 4 GB in the end-to-end run.
bench.py times statements in the server and reports the best of 5 runs after a warm-up; lower is better everywhere
except requests per second.

Against GraalVM 25.5.5 (the code before the update, `perf/regression.py` on the same machine, 26 Nov, 45 cases): no
case slower; Python routines with DECIMAL values 13–36 % faster.

Against the run of 29 Nov (`d1c48a2`, `perf/results/2026-11-29/`): the same within the spread between days. Since
then `mle.numpy_huge_pages` (default `AUTO`) leaves numpy's huge pages on only where THP defrag is `defer` or
`never`: with them off, numpy's work was 30–65 % slower in a run of the afternoon of 30 Nov (bulk Python 20 → 31–34
ms, the numpy library case 1.9 → 2.5 s; `perf/results/2026-11-30-huge-pages/`); with defrag `defer` it is back at 29 Nov's numbers. Numbers move by up to 30 %
between days with no code behind them, mostly where a JIT decides (GraalJS's `executeMany` 19.6 → 14.0 ms this time);
the HNSW search, under a millisecond, went 0.25 → 0.46 ms. Compare columns of the same run, and changes between builds with `perf/regression.py`.

### Calls (bench.py)

µs per row over 1,000,000 rows, net of a plain scan of the same rows:

| | SQL (PSM) | js_lang | V8 worker | GraalJS | GraalPy | CPython | Java |
|---|---:|---:|---:|---:|---:|---:|---:|
| `a + b` | 1.11 | 1.21 | 1.29 | 1.18 | 1.19 | 1.21 | 1.13 |
| Levenshtein of two strings | 91.8 | 2.14 | 2.26 | 2.43 | 2.61 | 9.28 | 1.50 |

A call into a worker costs up to 0.2 µs more than an SQL stored function's, about what js_lang's V8 inside mysqld costs;
per-row logic runs 10 (CPython) to 61 (Java) times faster than in an SQL stored function.

JavaScript, one call (ms):

| | js_lang | V8 worker | GraalJS |
|---|---:|---:|---:|
| `Math.sqrt(i) * Math.sin(i)`, 5,000,000 times | 212 | 213 | 123 |
| make and sort 200,000 objects | 49.0 | 53.5 | 94.3 |
| `JSON.stringify` 200,000 small objects, `JSON.parse` the array | 80.3 | 90.7 | 141 |

### SQL from routines (bench.py)

| | SQL (PSM) | V8 worker | GraalJS | GraalPy | CPython | Java |
|---|---:|---:|---:|---:|---:|---:|
| read 100,000 rows one by one (ms) | 91.3 | 26.4 | 24.2 | 26.3 | 36.3 | 19.8 |
| a small statement (µs each) | | 3.79 | 3.84 | 4.32 | 5.43 | 3.29 |
| `executeMany`, 1,000 rows (ms) | | 12.8 | 14.0 | 14.7 | 13.6 | 12.8 |

### Vectors (bench.py)

| | ms |
|---|---:|
| 10 nearest of 100,000 `VECTOR(768)`: SQL, exact | 96 |
| the same with an HNSW index (`M = 16`, default search settings; 5 of the exact 10 found) | 0.46 |
| the same in GraalPy, numpy | 271 |
| the same in CPython, numpy | 260 |
| the same in Java, the Vector API | 234 |
| related items of 10,000 vectors (cosine), the built-in library from Java / JavaScript / Python | 217 / 218 / 217 |
| the same, the library on one thread (`mle.vector_threads` is 4) | 794 |
| the same in numpy, one BLAS thread: GraalPy / CPython | 1,904 / 1,874 |

A `VECTOR(768)` argument costs 4.2 µs per row in GraalPy and 2.5 µs in CPython.

### A new connection's first call (bench.py)

ms at the client, median of 7 new `mysql` processes; a plain connection with no routine takes 5.3 ms:

| | new worker (pool off) | worker from the pool |
|---|---:|---:|
| js_lang (in mysqld) | 7.4 | |
| V8 worker | 28 | 6.9 |
| CPython | 58 | 16 |
| CPython, `import numpy` | 223 | 187 |
| GraalJS | 715 | 150 |
| Java | 627 | 50 |
| GraalPy | 2,124 | 1,700 |
| GraalPy, `import numpy` | 4,146 | 3,795 |

A worker from the pool has the polyglot engine ready and sets JavaScript and GraalPy up on their first use, which
keeps Java and Python workers smaller; `mle.pool_prewarm` sets them up in advance (`js`: GraalJS's first call in
about 20 ms; `python`; `numpy`).

### Memory per worker (bench.py)

PSS in MiB per worker, one worker alone and each of eight at once (they share code and the AOT cache):

| | one | each of eight |
|---|---:|---:|
| V8 worker | 37 | 10 |
| CPython | 16 | 11 |
| CPython, numpy | 31 | 22 |
| Java | 241 | 140 |
| GraalJS | 310 | 207 |
| GraalPy | 549 | 409 |
| GraalPy, numpy | 596 | 489 |

js_lang costs 0.5 MiB per session inside mysqld. The JVM worker maps its AOT cache at the cache's own address
(`-XX:ArchiveRelocationMode=0`), so that workers share its pages. Side by side with the cache relocated, as the JDK
does by default: each of eight GraalJS workers takes 205 MiB instead of 270, and GraalPy with numpy 501 instead of
599; one worker alone takes the same either way, and new workers' start and calls cost the same within the
measurement's noise (5 rounds, GraalVM 25.6).

### An application against the same logic in MLE (e2e.py)

Clients in a network namespace with 1 ms added delay (round trip 1.20 ms, an application server on a LAN); clients
and server on the same laptop. Median ms per request with one client (change against the application in the same
language), and requests per second with several clients:

| Case | Java app | `LANGUAGE JAVA` | Python app (numpy) | `LANGUAGE PYTHON` (GraalPy) | `LANGUAGE CPYTHON` |
|---|---:|---:|---:|---:|---:|
| `chatty`: 3 dependent queries, 200 HNSW candidates | 6.43 | 3.70 (−42 %) | 7.53 | 6.45 (−14 %) | 4.91 (−35 %) |
| `mmr500`: re-rank 500 candidates with their vectors | 4.56 | 3.95 (−14 %) | 6.96 | 7.62 (+10 %) | 7.00 (+1 %) |
| `rescore1000`: rescore 1,000 candidates | 5.40 | 4.66 (−14 %) | 6.27 | 7.41 (+18 %) | 7.13 (+14 %) |
| `bulk`: ~5,000 vectors of a category | 25.9 | 17.1 (−34 %) | 39.5 | 20.7 (−48 %) | 20.3 (−49 %) |
| `wb200`: read 200 rows, score, upsert, commit | 7.30 | 4.48 (−39 %) | 6.82 | 6.32 (−7 %) | 6.43 (−6 %) |
| `wb1000`: the same with 1,000 rows | 13.9 | 10.3 (−26 %) | 17.8 | 14.2 (−20 %) | 14.6 (−18 %) |
| `wbvec200`: write back 200 rows with a `VECTOR(768)` each | 15.3 | 10.9 (−29 %) | 25.9 | 14.0 (−46 %) | 15.2 (−41 %) |
| `chatty`, 8 clients (req/s) | 1,237 | 1,648 | 940 | 913 | 1,298 |
| `mmr500`, 8 clients (req/s) | 1,171 | 1,493 | 797 | 853 | 956 |
| `wb200`, 4 clients (req/s) | 564 | 864 | 547 | 530 | 580 |

MLE wins where the application needs several round trips or moves many rows; where one query brings all the data
and the work is numpy's, the Python application is as fast or up to 10 % faster (`mmr500`) and 14–18 % faster
(`rescore1000`).

### The protocol specification against the code before it

`perf/regression.py`, the specified protocol (1.0) against the code before the specification (`2a87613`):
calls 13–16 % faster, `TIMESTAMP` values 13–23 %, per-row logic, libraries and prepared and nested calls 4–10 %; the
other cases (rows, statements, writes, vectors, connections, cold start, idle memory) equal within measurement.
The component's subscription to query events adds about 0.1 µs to every statement on the server, MLE or not;
measured and accepted (`docs/limits.md`, "Every statement pays a little while the component is installed").
Since then the protocol carries a body of up to 40 bytes in the poster's own cache line: calls from Java and Python 1–3 % faster,
the others equal within measurement.

## First call and memory: pools, pre-warming, reuse

A session's first call is fast when its worker comes warm from the worker cache, or from a pool that prepared the
routine's language. JVM workers prepare Java and the polyglot engine; `mle.pool_prewarm` adds JavaScript (`js`),
GraalPy (`python`), numpy (`numpy`) and the vector library (`vectors`, the default), each for memory per worker
(29 Nov, `d1c48a2`; `docs/prewarming.md` says how it was measured). `numpy` applies only to a worker kind that can
import numpy:

| `mle.pool_prewarm` | Idle pool worker | First call from the pool: JavaScript / Python / Python with numpy / Java (ms) |
|---|---:|---|
| `vectors` (default) | 166 MB | 157 / 1,791 / 4,039 / 50 |
| `js,vectors` | 185 MB | 16 / 1,740 / 3,774 / 47 |
| `python,vectors` | 337 MB | 114 / 78 / 2,481 / 49 |
| `numpy,vectors` | 394 MB | 123 / 36 / 41 / 54 |

A GraalPy worker idle in its session gives 60–80 MB back after `mle.idle_trim_ms` (default 5000; 0: never).
`docs/prewarming.md` describes a worker's life, the pool and cache variables, the idle trim, how to choose, and what
to watch.

## Diagnostics

Environment variables of mysqld, for diagnosing and profiling workers; not for production:

| Variable | Effect |
|---|---|
| `MLE_WORKER_STDERR=1` | workers write to mysqld's stderr (the error log) |
| `MLE_JVM_OPTIONS="..."` | more JVM options for JVM workers |
| `MLE_DEBUG_WRITE_DIR=/dir` | workers may write files in `/dir` (the sandbox allows it; a warning in the error log) |
| `MLE_SQL_TRACE=1` | the stages of each top-level CALL's SQL, one line in the error log |

A JDK Flight Recorder recording of a JVM worker:

    MLE_DEBUG_WRITE_DIR=/tmp/mle-jfr \
    MLE_JVM_OPTIONS="-XX:FlightRecorderOptions=repository=/tmp/mle-jfr -XX:StartFlightRecording=delay=10s,duration=30s,filename=/tmp/mle-jfr/w.jfr,settings=profile" \
      mysqld ...
    jfr view hot-methods /tmp/mle-jfr/w.jfr

The same directory takes Truffle's compilation log: `-Dpolyglot.log.file=/dir/truffle.log
-Dpolyglot.engine.TraceCompilation=true`.

## Install and packages

Packages (`cpack -G DEB` or `cpack -G RPM` in the build directory; the server must be built with
`INSTALL_LAYOUT=DEB` or `RPM`), one per install component (`cmake --install BUILD-mle --component <c>`):

| Package | Component | Contents | Needs |
|---|---|---|---|
| `percona-mle-common` | `MleCommon` | `component_mle`, `mle_launcher`, `mle_worker` | the server |
| `percona-mle-apparmor` | `MleApparmor` | the AppArmor profile (DEB only; `-DMLE_APPARMOR=ON`, the default where `/etc/apparmor.d` exists) | common; recommended by it |
| `percona-mle` | `MleCore` | the JVM build: worker jar, runtime jars, JavaScript and Java | common; jdk with `-DMLE_BUILD_JDK=ON` (else `mle.java_home` names a GraalVM JDK 25) |
| `percona-mle-jdk` | `MleJdk` | a trimmed GraalVM runtime (`-DMLE_BUILD_JDK=ON`) | |
| `percona-mle-python-runtime` | `MlePythonRuntime` | GraalPy's standard library and the numpy venv | common |
| `percona-mle-python` | `MlePython` | GraalPy for the JVM build | percona-mle, python-runtime |
| `percona-mle-cpython` | `MleCPython` | the CPython worker, its Python code and numpy (`-DMLE_CPYTHON=ON`) | common, the distribution's libpython3.x |
| `percona-mle-v8` | `MleV8` | the V8 worker (`-DMLE_V8=ON`): `LANGUAGE JS` on the distribution's libnode | common, libnode (DEB: `libnode127`; RPM: `nodejs-libs`, `nodejs-full-i18n`) |
| `percona-mle-tools` | `MleTools` | `mle_package` (third-party npm, PyPI, Maven packages; `install cpython ...` for the CPython worker) | common, python3 (recommends nodejs, npm, maven; suggests them in an RPM built with CMake 3.31, whose CPack cannot write Recommends; DEB: python3.X-venv) |
| `percona-mle-selinux` | `MleSelinux` | the SELinux policy module (RPM only; `-DMLE_SELINUX=ON`, the default with selinux-policy-devel) | pulled by common where SELinux policy is installed |

`-DMLE_DEBUG_BUILD_DIR=<a Debug build of percona-mle>` adds the debug server's variants to `percona-mle-common`
(`<plugin dir>/debug`, `<plugin dir>/debug/mle`, with links to the release runtime).

With the JVM build, `<plugin dir>/mle/mle_aot_cache` makes the JDK AOT cache that workers start from (the
`percona-mle` package runs it: Debian triggers, RPM file triggers, once per transaction that changes the JDK,
jars or Python). A new JVM worker starts 20–45 % sooner with it: Java 0.48 → 0.38 s, with JavaScript 1.40 →
0.78 s, with Python 4.0 → 2.7 s, with numpy 6.3 → 5.1 s (29 Nov, `mle_harness startup` against `--no-aot`, medians
of 5 alternating rounds). The JVM uses a cache only with the JDK that made it and ignores it silently otherwise.

`mle_package install python` needs a GraalPy with pip, of the workers' GraalVM version (the version in the name of
`<plugin dir>/mle/deps/python-language-<version>.jar`), and the packages do not bring one: the venv they install is
for the workers only, without a usable `bin/`. Get a GraalPy of that version, make a venv with it
(`graalpy -m venv DIR`) and give `mle_package --graalpy DIR/bin/graalpy`; `docker/Dockerfile.tools` does this with
GraalPy's jars from Maven on MLE's own runtime. In a build tree the tool finds the build's venv itself.

SELinux (`packaging/selinux/percona_mle.te`): mysqld (`mysqld_t`) starts `mle_launcher` in `mle_launcher_t`
(cgroups, mailboxes; no JIT), which starts workers in `mle_worker_t` (`execmem` for the JIT compilers); mysqld
gains only the workers' descriptors and signals. On RHEL-like kernels Landlock must be enabled on the kernel
command line (`lsm=landlock,...`).

AppArmor (`packaging/apparmor`, Debian and Ubuntu): `percona-mle` is the profile of `mle_launcher`; workers run in it
stacked with `percona-mle-worker` (they start with `no_new_privs`, so AppArmor allows only a stack that keeps the
launcher's profile), and paths added for workers go into both `local/percona-mle` and `local/percona-mle-worker`; `abstractions/percona-mle-mysqld` holds the
rules mysqld's profile needs, and the package's `postinst` includes it from `local/usr.sbin.mysqld`. Both follow the
mode of the server's packaged profile (complain). Checked enforcing in an Ubuntu 26.04 VM with a server installed in
the package layout: JVM workers, cgroups, packages, `KILL`, a dying worker, no denials.

In the server:

    INSTALL COMPONENT 'file://component_lang_router';
    INSTALL COMPONENT 'file://component_mle';
    GRANT CREATE_JAVASCRIPT_ROUTINE, CREATE_PYTHON_ROUTINE, CREATE_JAVA_ROUTINE ON *.* TO ...;   -- JVM worker
    GRANT CREATE_CPYTHON_ROUTINE, CREATE_JS_ROUTINE ON *.* TO ...;   -- CPython and V8 workers (CREATE_JS_ROUTINE: js_lang's too)

Linux only: Landlock ABI ≥ 6 (kernel 6.12+), cgroup v2 with a delegated cgroup for per-worker memory limits.
x86-64 so far.
