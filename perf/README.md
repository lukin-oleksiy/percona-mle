# Performance tools

| Tool | What it answers |
|---|---|
| `regression.py` | Is a change slower? Two MLE builds side by side, alternating, with a verdict per case (`setup.sql`). |
| `bench.py` | How fast is one build, and how much memory does it take, per runtime? Absolute numbers for every worker kind and for SQL stored programs (`bench_setup.sql`). |
| `e2e/` | Against the same logic in an application: clients over a network with a delay (its own README). |

`mle_perf.py` is what they share (and `e2e/e2e.py`): a server of a server build with one MLE build in a plugin
directory of its own, a data directory made once from a setup file and reused, sessions kept open, the machine's
state.

## regression.py

    perf/regression.py --server <release server build> --base <MLE build> --new <MLE build>
                       [--rounds 5] [--threshold 5] [--settle 20] [--only REGEX]
                       [--work DIR] [--port 13997] [--wait-quiet] [--json FILE]

Runs the cases of `setup.sql` on the base build and on the new build, one server run per build and round, the order
alternating. `--threshold` is in percent (some cases have a wider one of their own); `--settle`, seconds after a
server start; `--work`, the data directory and logs (default `<new build>/perf`); `--only`, cases whose name
matches. The cases cover the JVM worker only (GraalJS, GraalPy, Java): a change to the CPython or the V8 worker
is not measured here (use `bench.py`).

Verdicts: `SLOWER` when the median over the rounds of new/base is above the threshold for both the best and the
median run, and the new build is slower in all rounds but one at most; `check` when only one of the two measures
is over (noise more often than not: run it again with `--only`); `faster` when both are below by as much. The exit
status is 1 when a case is `SLOWER`.

## bench.py

    perf/bench.py --server <release server build> --mle <release MLE build> [--json results.json]
                  [--suite calls,library,cold,memory] [--quick] [--only REGEX] [--wait-quiet]
                  [--work DIR] [--port 13995]

`--server-arg=OPTION` (repeatable, here and in `e2e/e2e.py`) adds a mysqld option to every server start, for
comparing a setting: `--server-arg=--loose-mle.numpy_huge_pages=ON`. Write it with `=`: argparse takes a value
that starts with `--` for an option of its own. The JSON's environment records it (`server_args`).

One server runs every worker kind at once (a routine's `LANGUAGE` chooses it): the JVM worker (GraalJS, GraalPy,
Java), the CPython worker and the V8 worker. When the server build has them, js_lang (V8 inside mysqld) and the
language router are installed too; the router maps `LANGUAGE JS` to the V8 worker, and to js_lang around the
js_lang measurements. The same work is written once per runtime in `bench_setup.sql`.

| Suite | Measures |
|---|---|
| `calls` | a call (`a + b`) and per-row logic (Levenshtein) per row, net of a plain scan; JavaScript compute (numbers, objects, JSON); SQL from routines: 100,000 rows read one by one, small statements, `executeMany` of 1,000 rows; vectors: the 10 nearest of 100,000 (SQL, HNSW with its recall, numpy, Java's Vector API), a `VECTOR(768)` argument per row. The runtimes' results are compared. |
| `library` | the built-in vector library (related items of 10,000 vectors) from Java, JavaScript and Python, against numpy in GraalPy and in CPython (one BLAS thread in both workers), and the library from Java with one thread (`mle.vector_threads = 1`) |
| `cold` | a new connection's first call, at the client, per runtime (with numpy too): without a pool (a new worker) and with one |
| `memory` | PSS per worker: one worker, and eight at once, per runtime (with numpy too); the JVM worker with its AOT cache relocated (the JDK's default) against mapped at its own address (MLE's); js_lang's cost per session in mysqld |

Statements are timed inside the server (the statement's own timer in performance_schema's statement history;
`SYSDATE(6)` around it when that history is off), in one session, after a warm-up that ends when two runs in a
row are within 3 % (at most 20); the best of 5 runs is reported (all runs are in the JSON). Cold starts are the
median of 7 new `mysql` processes. A full run takes about 10 minutes on a 16-CPU laptop; the data directory (1M rows, 100,000 vectors
with an HNSW index) is made once in `<MLE build>/perf-bench` (`--work`) in about 2 minutes. `--quick` (fewer runs)
checks the tool; its numbers are not for publishing.

Needs:
- release builds (RelWithDebInfo) of the server (with the router and js_lang for those numbers) and of MLE
  (`MLE_CPYTHON` and `MLE_V8` on);
- `sudo -n` for the `memory` suite: workers are not dumpable, so their `/proc/<pid>/smaps_rollup` needs root (the
  suite is skipped without it);
- a quiet machine and the CPU governor `performance` for stable numbers (`--wait-quiet` waits for a load average
  below 1.5); the report and the JSON state the machine, the builds' commits and the runtimes' versions.

The JSON: `environment` (CPU, memory, kernel, governor, load, commits, versions, the MLE settings) and `results`,
each with `value` and `unit` (`us_per_row`, `us_per_stmt`, `ms`, `MiB_pss_per_worker`, ...) and the measurements
behind it, keyed `calls.<case>.<runtime>`, `library.related_10k.<variant>`, `cold.<no_pool|pool>.<runtime>`,
`memory.<mle|aot_relocated>.<one|eight>.<runtime>`; `warnings` lists cases where the runtimes disagree.
