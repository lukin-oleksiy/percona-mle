# HOWTO: run the MLE demos

Five demos of Percona Server with MLE, each a short SQL session in one Docker container:

| | Demo | What it shows |
|---|---|---|
| 1 | One function on every worker | the same function in Python (GraalPy, CPython), JavaScript (GraalJS, V8) and Java gives the same answers, many times faster than the SQL stored function |
| 2 | Polyglot on the JVM worker | Python, Java and JavaScript in one runtime borrow each other's libraries; one `CALL` runs all three |
| 3 | Vectors and the built-in library | numpy on both Python workers returns SQL's exact nearest ids; MLE's vector library does what SQL has no syntax for |
| 4 | Errors at CREATE and at run time | compile errors stop at `CREATE`; a run-time error names the routine, the line and the function, on every worker |
| 5 | Misbehaving routines | endless loops, a native crash and memory blow-ups each cost one worker process; mysqld goes on |

`demo.sh` (next to this file) does every step; it uses `../run.sh` and `../build-image.sh`, and `demo.py` for the
demos themselves.

## 1. What you need

- Linux with Docker 24 or later, cgroup v2 and Landlock (kernel 6.12 or later; tested on 7.0); python3 3.9 or later.
- About 8 GB of memory for the container, and 5 GB of disk for the image.
- The image `percona-mle:dev`: build it or load it (step 2).

## 2. Get the image

From release builds of Percona Server with the language router and of percona-mle against it (`../README.md`,
"Build"; best with `-DMLE_BUILD_JDK=ON`, `-DMLE_CPYTHON=ON` and `-DMLE_V8=ON`, which all five demos need together:
demos 1, 4 and 5 use the three worker kinds, demo 2 the JVM worker only, demo 3 the JVM and CPython workers):

    docker/demo/demo.sh build ../BUILD-server-release ../BUILD-mle-release

or from an archive that `docker/publish.sh save` wrote (its checksum is checked when the `.sha256` file is next to it):

    docker/demo/demo.sh load /some/dir/percona-mle-dev.tar.gz

Another image: `MLE_IMAGE=registry.example.com/team/percona-mle:0.1` before each command.

## 3. Start the demo container

    docker/demo/demo.sh start

It creates the container `mle-demo` on its first start (data in the volume `mle-demo-data`, port 3310 on this host
only, 8 GB memory limit), waits until the server answers, and prints the accounts. Each demo's setup creates what it
needs and drops what an earlier run left, so the demos can run again on the same container. A clean start:
`demo.sh reset` (removes the container and its data, then starts a new one).

## 4. Check that every demo works

    docker/demo/demo.sh check            # all five, about 3 minutes; or: demo.sh check 3 5

Each demo runs its setup as root, then its statements in one session of the application account, without pauses.
Every statement is checked: it must succeed, or fail where the demo means it to (the `error` directives in
`N-demo.sql`), and where the file says so, its output must match (`expect`) or agree with other workers' answers
(`same`). The output:

    demo 1 (One function on every worker): ok, 5 s
    demo 2 (Polyglot on the JVM worker): ok, 3 s
    demo 3 (Vectors and the built-in library): ok, 147 s
    demo 4 (Errors at CREATE and at run time): ok, 0 s
    demo 5 (Misbehaving routines): ok, 15 s

Demo 3's time is mostly its setup (60,000 random vectors of 768 dimensions). On a failure the output says which
statement and why, for example:

      demo 4: failed: SELECT cpy_share(10, 0);
        ERROR 6113 (HY000): Python> ZeroDivisionError: division by zero (cpy_share, line 4, in per_part)

and the exit status is 1. `-v` also shows the sessions.

## 5. Show a demo

    docker/demo/demo.sh run 1            # the session as a terminal shows it
    docker/demo/demo.sh run 1 --step     # for a talk: each statement runs when you press Enter

The comments in green say what comes next. Demo 5 has a step in a second session (`session 2>`): it kills the
query the first session is running, two seconds after it started.

By hand, without python3: `docker/run.sh` with `MLE_NAME=mle-demo MLE_PORT=3310` set:
`run.sh root --force < docker/demo/N-setup.sql`, then `run.sh sql < docker/demo/N-demo.sql` (all statements at
once; demo 5's second session is then not shown).

## 6. Timings

The demos print the client's times: those of this container on this host. They are not MLE's performance figures:
those are measured with `perf/` on release builds running on the host itself, not in a container (`../../README.md`,
"Performance"). A container adds Docker's seccomp profile and, unprivileged, no per-worker cgroups; and the host is
usually busy with other things. Compare times within a demo (SQL against a worker, one worker against another), not
with the published figures. What moves them:

- **The first call of a worker kind** in a new session starts a worker (GraalPy with numpy: several seconds). Demo 1
  warms its functions up (a hidden step), as a running application would be warm.
- **numpy and huge pages:** `mle.numpy_huge_pages = AUTO` gives numpy transparent huge pages only where the host's
  THP defrag is `defer` or `never` (with defrag `madvise` a page fault in a fresh numpy array can wait for memory
  compaction). A container shares the host's kernel and its setting. With `madvise` (the usual default) numpy works
  noticeably slower (on the host: `../../README.md`, "Performance"): demo 3's numpy steps take longer. `demo.sh start`
  and `check` say so. For numpy with huge pages, for the time of the demo:

      cat /sys/kernel/mm/transparent_hugepage/defrag           # note the setting in []
      echo defer | sudo tee /sys/kernel/mm/transparent_hugepage/defrag
      # ... demos ...; then put the noted setting back

  then `demo.sh reset` (a running server decided at its start).
- Other heavy work on the machine (builds, tests) makes everything slower and less even.

## 7. When something fails

| What you see | What to do |
|---|---|
| `the container mle-demo is not running` | `demo.sh start` |
| `the setup failed` | `demo.sh logs` (the server's log has MLE's messages); `demo.sh reset` and again |
| `LANGUAGE CPYTHON` or `LANGUAGE JS` fails at `CREATE` | `demo.sh status` lists the languages: without `CPYTHON` or `JS` the image lacks that worker kind; build it with `-DMLE_CPYTHON=ON -DMLE_V8=ON` |
| a worker killed for memory outside demo 5 | more memory for the container: `MLE_MEMORY=12g demo.sh reset` |
| port 3310 in use | `MLE_PORT=3320 demo.sh reset` |
| different times than in a recording or the talk | section 6 |

Demo 5 kills workers on purpose; its error log lines ("Component mle reported") are expected.

## 8. Stop and clean up

    docker/demo/demo.sh stop             # the data stays
    docker/demo/demo.sh rm               # the container and its data

## Changing a demo

`N-setup.sql` runs as root and is not shown; `N-demo.sql` is the session. In `N-demo.sql`, blocks are separated by
blank lines; `-- text` lines before a statement are its comment; `--@` lines are directives for `demo.py` (and for
the recorder of the talk's videos), not shown:

| Directive | Meaning |
|---|---|
| `--@ hidden` | runs, not shown |
| `--@ background` / `--@ session2` | the first statement runs while the second is issued from another connection (`@first_session`: the first one's connection id) |
| `--@ shell CMD` | a command on the host; `$NAME` is the container |
| `--@ error` | the statement must fail |
| `--@ expect REGEX` | its output must match (one per line, several allowed) |
| `--@ same KEY` | the last column of its rows holds one value, the same in every block with this KEY |

After a change: `demo.sh check N`.
