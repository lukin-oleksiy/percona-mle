# Workers: pools, pre-warming and reuse

For administrators: what decides how long a session's first call of a
routine takes, and what memory buys a shorter one. Three groups of server
variables control it: the pools, `mle.pool_prewarm`, and the worker cache.
A fourth, `mle.idle_trim_ms`, decides what a worker gives back while its
session is idle.

## A worker's life

* A session gets one worker per kind (JVM, CPython, V8) and account when it
  first calls a routine of that kind. A JVM worker runs Java, JavaScript
  (`LANGUAGE JAVASCRIPT`) and Python (`LANGUAGE PYTHON`) in one process.
* The worker comes from the **pool** if one is waiting there: a worker the
  launcher started in advance. The launcher refills the pool at once.
  Otherwise the session waits while a worker starts. Every installed worker
  kind has its pool, whatever `mle.languages` enables: for a language you
  turn off, set its pool size to 0 to save the memory.
* A new worker prepares what its kind always prepares, plus what
  `mle.pool_prewarm` lists, before it answers READY. The rest is set up on
  the first call that needs it.
* When the session ends, its workers are reset (no routines, no session
  state). The **worker cache** keeps them, warm, for the same account's next
  session, until it times out. Otherwise they end.

So a session's first call is fast when its worker comes warm from the cache,
or from a pool that prepared the routine's language. It is slow when the
worker starts while the session waits, or when its language still has to be
set up.

## What a worker prepares

| Worker | Always, before READY | With `mle.pool_prewarm` |
|---|---|---|
| JVM | Java (the compiler ready), the polyglot engine and context that its languages share | `js`: JavaScript; `python`: GraalPy; `numpy`: GraalPy and numpy; `vectors`: the vector library's kernels compiled |
| CPython | Python and MLE's own code | `numpy`: numpy imported |
| V8 | V8 and MLE's JavaScript API | nothing to choose |

`js`, `python` and `numpy` apply to every JVM worker the server starts:
pool workers, and workers started for a session that found the pool empty.
That session waits for them too. `vectors` runs after READY and only while
the worker waits for a request, so a pool worker warms up in the pool, and a
worker started for a waiting session skips it.

## `mle.pool_prewarm`

`none`, or a comma list of `js`, `python`, `numpy` and `vectors`, in any
letter case. Default: `vectors`. The value replaces the default, so keep
`vectors` in a list unless you do not want it:

    SET GLOBAL mle.pool_prewarm = 'js,vectors';

A change restarts the engine, which ends the workers in the worker cache;
a value that means the same as the current one changes nothing. It is
refused while a session holds a worker. An invalid value set at startup
(my.cnf, the command line) is not refused: it means the default.

`numpy` applies only to a worker kind that can import numpy: the GraalPy
venv or the DBA's `python/site-packages` for JVM workers, the CPython
worker's own or the DBA's `cpython/site-packages` for CPython workers. A
kind without numpy pre-warms Python without it, and the error log says so
when the engine starts.

Measured on main `d1c48a2` (29 Nov 2026): a pool worker's first call of
each kind, ms at the client including the connection (median of 7 new
`mysql` processes), and what an idle pool worker takes (PSS, two pool
workers).

| `mle.pool_prewarm` | Idle pool worker | First JavaScript call | First Python call | Python with `import numpy` | First Java call |
|---|---:|---:|---:|---:|---:|
| `vectors` (default) | 166 MB | 157 | 1,791 | 4,039 | 50 |
| `js,vectors` | 185 MB | **16** | 1,740 | 3,774 | 47 |
| `python,vectors` | 337 MB | 114 | **78** | 2,481 | 49 |
| `numpy,vectors` | 394 MB | 123 | **36** | **41** | 54 |

* `js` costs about 20 MB per JVM worker. It saves about 140 ms on the first
  JavaScript call.
* `python` costs about 170 MB per JVM worker and about 2 s of its start
  (spent while it waits in the pool). It saves about 1.7 s on the first
  Python call.
* `numpy` costs about 230 MB per JVM worker and about 2.5 s more of its
  start. Python's first `import numpy` in a worker otherwise takes about
  2.5 s (Python pre-warmed) or 4 s (not).
* `vectors` costs about 2 CPU-seconds per pool worker, spent while it
  waits, and no memory to speak of. The vector library's first call is then
  as fast as later ones: related items of 10,000 × `VECTOR(768)` take
  0.23 s instead of 0.55 s (exp note 35).
* `numpy` also makes a CPython worker import numpy before READY. Its first
  `import numpy` otherwise adds about 190 ms (a pooled CPython worker's
  first call: 17 ms, with `import numpy` 206 ms), and a CPython worker with
  numpy takes about 11 MB more.

These costs hold for every JVM worker, not only for the pool: with `python`,
a Java-only workload pays about 170 MB per worker for Python it never runs.

## Choosing

* **The default** (`vectors`) suits most servers. Java workers stay small (a
  Java worker takes about 145 MB with eight at once). Each language is set
  up once per worker, on its first call. With the worker cache, later
  sessions of the same account get that worker warm.
* **JavaScript first calls matter** (an application that opens a new
  connection per request and calls JavaScript routines at once): `js,vectors`.
* **Python with numpy is the main workload, and memory allows it:**
  `numpy,vectors`. Without it a fresh worker's first numpy call takes
  seconds.
* **Memory is tight:** `none`, small pools, and a smaller worker cache. Every
  first call then pays its language's setup.

## Pool and cache sizes

| Variable | Default | Range | |
|---|---|---|---|
| `mle.pool_size`, `mle.cpython_pool_size`, `mle.v8_pool_size` | 2 each | 0–64 | workers of each kind kept ready for new sessions; 0: none |
| `mle.worker_cache_size` | 4 | 0–1024 | idle, reset workers kept for their account's next session, in all (any account, any kind; when it is full the oldest ends); 0: a session's workers end with it |
| `mle.worker_cache_timeout` | 60 s | 1–86,400 s | how long a kept worker waits for a session |

A pool size can be changed only while no session holds a worker; the
change restarts the engine, which ends the workers in the worker cache.
The cache's size and timeout can be changed at any time.

What the pools and the cache hold costs memory while nothing runs: for the
JVM pool, `mle.pool_size` × the idle pool worker above (366 MB with the
defaults). A CPython or V8 pool worker takes 10–20 MB, so their pools are
cheap.

## Memory of an idle session: `mle.idle_trim_ms`

A worker keeps the memory of its last calls while its session stays
connected and idle, as an application's connection pool keeps sessions. A
JVM worker with Python set up gives memory back after `mle.idle_trim_ms`
(default 5000) of idleness: a full GC and `malloc_trim`, once per idle
period. `0` turns it off; at most 3,600,000. It can be changed only while
no session holds a worker, and the change restarts the engine. A call that
comes while the trim runs waits for it. Measured on one worker idle in its
session:

| Worker | Given back | The trim's pause |
|---|---:|---:|
| GraalPy | about 80 MB (−15 %) | about 80 ms |
| GraalPy with numpy | about 60 MB (−9 %) | about 145 ms |
| Java, GraalJS | nothing: they are not trimmed | |

A worker counts as having Python set up once any Python ran or was checked
in it: also a Java session's worker that an earlier session of the account
used for Python, through the worker cache. With `python` or `numpy` in
`mle.pool_prewarm` every JVM worker has Python set up from its start, so
the workers of Java-only and JavaScript-only sessions are trimmed too.

## Watching it

| Status variable | What it counts |
|---|---|
| `mle_pool_idle` | workers waiting in the pools |
| `mle_workers` | workers sessions hold now |
| `mle_workers_spawned` | workers started since the engine started |
| `mle_workers_cached` | reset workers kept for reuse |
| `mle_worker_reuses` | workers sessions got from the worker cache, since the component was installed (a session that gets a JVM and a CPython worker counts 2) |
| `mle_worker_memory_young_gcs`, `mle_worker_memory_full_gcs` | young and full GCs the workers forced during calls (the memory watcher's), counted when a session releases its workers |
| `mle_worker_idle_gcs` | full GCs the workers forced between calls (after starting, after a session, idle trims), counted the same way |
| `mle_worker_failures` | workers that died, were killed or misbehaved |

Many spawned workers against few reuses means sessions find no warm worker:
a larger worker cache or pool helps, if memory allows. (`mle_workers_spawned`
starts again at 0 when the engine restarts; `mle_worker_reuses` does not.)

A worker kind whose pool workers die 3 times in a row is no longer
refilled: `mle_pool_idle` stays below the pool sizes. The cause is in the
error log; with `MLE_WORKER_STDERR=1` in mysqld's environment the workers'
own messages are there too. A setting that restarts the engine starts the
pools again.

## How the numbers were measured

29 Nov 2026, release builds of main `d1c48a2`, GraalVM CE 25.6.5.1, the
laptop of the README's Performance section, CPU governor `performance`, the
machine otherwise idle. `mle.worker_cache_size` was 0, so every call came
from a fresh pool worker; a JVM pool of 2, the other kinds' pools off. Each
value was set at the server's start; the pool refilled before each call,
which then waited 8 s more. The idle pool worker is the median PSS of the
two pooled JVM workers before any call (set with `SET GLOBAL`, with the
other kinds' pools running, the same within a few MB). The start costs are
`mle_harness startup`'s (with the AOT cache). The figures for
`vectors` are from exp note 35, and CPython's from the README's tables of
that time. They vary by about ±5–10 % between runs on this machine.
