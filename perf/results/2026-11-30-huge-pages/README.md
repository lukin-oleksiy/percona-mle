# numpy's huge pages off and on, 30 Nov 2026

The source of the README's "with them off, numpy's work was 30–65 % slower" (section "Performance"). Two full runs
of `perf/bench.py` and `perf/e2e/e2e.py` on the same laptop, release builds, governor `performance`:

| Directory | Code | numpy's huge pages | THP defrag | When |
|---|---|---|---|---|
| `off/` | `4428b4e` (huge pages off by default then) | off | `madvise` | 15:00–15:23 |
| `on-defer/` | `5f6bd7f`, `--server-arg=--loose-mle.numpy_huge_pages=ON` | on | `defer` (set for the run) | 16:00–16:21 |

The cases that use numpy differ by 28–64 % (e2e `bulk` with Python: CPython 30.7 → 20.3 ms, GraalPy 33.8 → 20.6 ms;
GraalPy's ten nearest of 100,000: 388 → 282 ms; the numpy related-items case: CPython 2.46 → 1.90 s, GraalPy 2.49 →
1.94 s); the others are within the spread between runs.

Conditions: the `off/` run was the less quiet one. A memory-pressure guard running beside the tools paused the
clients 10 times (none in `on-defer/`), and the host's memory had been fragmented by earlier runs. Read the two runs for
the size of the effect, not to the percent. The JSON of `off/` predates the `thp` and `server_args` fields; the THP
setting is from the run's log.
