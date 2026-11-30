# Known limits

Behaviour that guest code, application developers and administrators can
meet, which is kept on purpose for now (a real fix is a larger change, or
costs speed). The wire protocol's own rules are in `protocol.md`; how
values map to each language is in its Appendix B.

## Routines and languages

* **JavaScript, async routines.** A body is an async function only if
  `await` stands at its top level (Appendix B.7). Such a routine cannot be
  called from another routine of the same worker on the JVM worker
  (`LANGUAGE JAVASCRIPT`): its promise cannot settle while the outer
  routine runs, and the call fails. On the V8 worker (`LANGUAGE JS`) it
  settles, because a nested call runs pending promise jobs, the outer
  routine's included (B.7).
* **JavaScript, fresh `globalThis`.** Each call of a body-form routine
  gets a fresh `globalThis`, but it is made from the worker's real global
  object: state put on its prototype or on built-in objects
  (`Array.prototype`, …) is shared by routines that run in the same
  worker, which are routines of the same account, and, through the worker
  cache, by that account's later sessions (B.6). Imported Python modules
  and the static fields of Java routines' classes are kept alike.
* **Java, the routine form.** Whether a Java source is a method body or a
  class, and the class's name, are found by regular expressions over the
  source; a comment or string that looks like a class declaration can
  mislead them. The compile then fails with an error.
* **Java libraries.** `CREATE LIBRARY … LANGUAGE JAVA` compiles the
  library on its own: a Java library cannot use another library.
* **Python and Java parameter names** are ASCII identifiers (Python would
  accept more, but normalises them, so a name could change; Java would
  accept more too). JavaScript parameter names may be any JavaScript
  identifier.
* **Python, KILL in the CPython worker.** An interrupt wakes guest code that sleeps or waits
  (`time.sleep`, locks, `Event.wait`) through the worker's own SIGUSR1 handler. Guest code that
  replaces that handler, or a long call into native code that does not return to Python, is
  ended only when the grace period (`mle.interrupt_grace_ms`) ends the worker.
* **Python, zero dates.** A zero or partial date and the zero TIMESTAMP
  are `None` in Python (B.4), which guest code cannot tell from NULL.
* **JavaScript and Python routines compiled again in every session.** A
  session's first call of a JavaScript or Python routine compiles it, even
  in a worker that comes warm from the worker cache: the worker keeps no
  compiled code of these languages from the previous session. The cost
  grows with the body: for a 600-line routine, about 100 ms in GraalPy
  (`LANGUAGE PYTHON`), 11 ms in CPython, 5 ms in GraalJS and 0.4 ms in
  V8, against 0.5–3.6 ms for a one-line routine (exp note 72). A connection that stays
  open pays it once per routine. (Java routines stay compiled in a kept
  worker, up to 64 of them, keyed by their text, schema and `USING`
  libraries: exp note 38.) Candidate improvement: the same for JavaScript
  and Python.

## SQL from routines

* **No SQL in stored functions and triggers.** The server refuses
  statements there; a routine's SQL fails with "SQL statements are not
  allowed in stored functions and triggers: use a stored procedure"
  (Appendix A). A routine that runs SQL must be a procedure.
* **Row members and column labels.** A row's own members (JavaScript
  `getField`, `getLength`, `toArray`; Python's list methods) win over
  column labels of the same name: read such a column by index or with
  `getField()`.
* **Errors in stored functions.** A routine that ends with an SQL error
  raised before the current one, or its own SQL error, inside a stored
  function reaches the client as the component's routine error, not with
  its own number (Appendix A: the server lets the host raise no condition
  of its choice there; the same refusal reads differently in a trigger).
* **Large results in mysqld.** The server's statement service holds a
  routine's whole result in memory and frees it after the statement, so
  every large result (top-10 of 100k vectors) is paged in again, 4 KiB at
  a time. Starting mysqld with `GLIBC_TUNABLES=glibc.malloc.hugetlb=1` in
  its environment puts its allocations on transparent huge pages (THP in
  `madvise` or `always` mode): top-10 of 100k vectors took 44 % less time
  in the CPython worker, but mysqld held 69–145 MiB more and `sysbench
  oltp_read_write` (64 threads) ran 3–4 % slower (exp note 71). The server keeps the
  default until the workloads are known. Candidate improvements: huge
  pages for the statement service's large result blocks only, or keeping
  those blocks for the next run of a kept statement.

## Vectors and statistics

* **Frames** keep BIGINT and DECIMAL columns as doubles: keys above 2^53
  merge in `groupBy()` and `rows()`.
* **Float sums.** `inverseNorm` sums |v|² in float (tiny vectors count as
  zero, huge ones give NaN), and Euclidean distance and ranking sum
  squared differences in float, which overflow for huge values.
* **KILL and statistics.** The vector calls stop within milliseconds of a
  KILL; the `Stats` and `Frame` calls do not look for it, so a long one
  is ended by the grace period (`mle.interrupt_grace_ms`), with its worker.
* **Histograms** have at most 1,000,000 bins (`histogram(x, bins)` and
  `histogramEdges(x, edges)`).

## Administration

* **Every statement pays a little while the component is installed.** The
  component follows the server's query events, to see statements that
  change a library, a routine, a right or an account; the server builds
  and delivers that event for every statement, MLE or not. Measured: about
  700 instructions (0.1–0.2 µs) per statement, 1 % of a sysbench point
  select, not visible in throughput (exp note 73). Candidate improvement: a server-side
  filter that delivers only the statement types a component asks for.
* **The system time zone.** `time_zone = SYSTEM` reaches the workers as
  the IANA name of mysqld's zone; if none can be found, as the current
  offset, which is wrong after the next change of daylight saving time
  for as long as a session keeps its options (Appendix A).
* **`time_zone` changes.** A session's zone is fixed at its first routine;
  after `SET time_zone`, call `mle_session_reset()` (Oracle's rule, §7.2).
* **`CREATE_<LANGUAGE>_ROUTINE`** is checked by the component: routines
  created while the component was not installed were not checked.
* **`mle_package`** installs into the live package directory: a worker
  that imports a package while it is being installed can see it half
  written. (Two `mle_package` runs wait for each other.)
* **AppArmor.** Workers run in the launcher's profile stacked with
  `percona-mle-worker`; paths added for workers in `local/percona-mle`
  (another `mle.dir` or `mle.package_dir`) go into
  `local/percona-mle-worker` too.
* **`mle.max_workers`** (default 64, 1–100,000) is the most workers that
  sessions hold at a time (one per session, worker kind and principal);
  beyond it calls fail with a concurrency limit error. At the limit a
  worker in the worker cache stays there rather than being taken.
* **Settings while sessions end.** `SET GLOBAL mle.<setting> = DEFAULT`
  of a setting that shapes workers does not wait for sessions that are
  ending: right after a disconnect it can leave the value with a warning
  (a value that is set, not DEFAULT, waits up to a second).
