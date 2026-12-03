/* Copyright (c) 2026 Percona LLC and/or its affiliates. All rights
   reserved.

   This program is free software; you can redistribute it and/or
   modify it under the terms of the GNU General Public License
   as published by the Free Software Foundation; version 2 of
   the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA */

#ifndef MLE_DEFAULTS_H
#define MLE_DEFAULTS_H

/**
  @file include/mle/defaults.h

  Where the MLE files are and how the worker classes (JVM, CPython, V8) are
  configured by default. Used by the component, the benchmark harness and
  the tests, so that all of them run workers the same way.

  Installed layout (one directory, e.g. `<plugin dir>/mle`):

      mle_launcher, mle_worker   executables
      mle-worker.jar, deps/      the worker's Java code and GraalJS/GraalPy
      resources/                 language resources, extracted at build time
      python-venv/               GraalPy venv with numpy
      mle.aot                    JDK AOT cache (optional)
      cpython/                   the CPython worker (optional): mle_cpython_worker,
                                 python/ (its code), site-packages/ (numpy)
      v8/                        the V8 worker (optional): mle_v8_worker (the
                                 distribution's V8 from libnode; exp note 63)
*/

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "mle/launcher.h"

namespace mle {

struct Layout {
  std::string launcher_exe;
  std::string worker_exe;
  std::string worker_jar;
  std::string resource_cache;
  /** The venv directory, set only when it has a
      `lib/python<version>/site-packages` (its bin/python need not be
      there); empty: Python without packages. */
  std::string python_venv;
  /** Empty: no AOT cache. */
  std::string aot_cache;
  /** The GraalVM JDK 25 that runs the worker. */
  std::string java_home;
  /** Third-party packages (read-only for workers); empty: none. */
  std::string package_dir;
  /** GraalPy is installed (deps/python-language-*.jar; an optional package). */
  bool python = false;
  /** The CPython worker (exp design note 62): `<dir>/cpython/mle_cpython_worker`;
      empty: not installed. */
  std::string cpython_exe;
  /** Its Python code: `<dir>/cpython/python` (the package mle_cpython). */
  std::string cpython_code;
  /** Its packages (numpy): `<dir>/cpython/site-packages`; empty: none. */
  std::string cpython_site;
  /** Bytecode of its code kept apart (a build tree): `<dir>/cpython/pycache`; empty: none. */
  std::string cpython_pycache;
  /** The V8 worker (exp design note 63): `<dir>/v8/mle_v8_worker`; empty: not installed. */
  std::string v8_exe;

  /** The installed layout below dir; optional parts that do not exist are
      left empty. Symlinks are resolved (the build tree has a layout of
      symlinks for MTR: `<build>/plugin_output_directory/mle`). */
  static Layout installed(const std::string &dir, const std::string &java_home);
};

struct JvmClassOptions {
  std::string name = "jvm";
  /** cgroup memory.max of each worker: JVM, GraalJS, GraalPy, numpy and
      the page cache they read. A worker with Python and numpy does not fit
      in 1 GiB (W6). */
  uint64_t memory_max = 2ULL << 30;
  /** cgroup pids.max: threads count (JVM, compiler, GraalPy, BLAS). */
  uint32_t pids_max = 512;
  /** Java heap (-Xmx). */
  std::string heap = "512m";
  /** Loaded before READY (comma list of java, js, python, numpy); vectors:
      the vector helper warmed up after READY while the worker is idle. */
  std::string prewarm = "java,js,python";
  uint32_t pool_size = 0;
  /** BLAS threads per worker; many sessions each have a worker. */
  int blas_threads = 1;
  /** glibc's mmap threshold for the worker (GLIBC_TUNABLES), fixed so that
      freed large blocks (numpy arrays) go back to the system at once (exp
      note 45); 0: glibc's adaptive default. */
  uint64_t malloc_mmap_threshold = 0;
  /** numpy asks for transparent huge pages for large arrays
      (NUMPY_MADVISE_HUGEPAGE; mle.numpy_huge_pages, AUTO resolved by the
      engine: numpy_huge_pages_safe(), exp note 77). */
  bool numpy_huge_pages = false;
  /** Threads of the vector helper (com.percona.mle.vectors.Vectors, exp note
      33): at most this many per call, never more than the CPUs. */
  uint32_t vector_threads = 4;
  /** A JVM worker with Python set up, idle this long between top-level
      requests, runs a full GC and malloc_trim (exp note 68 §8); 0: never. */
  uint32_t idle_trim_ms = 0;
  /** Truffle's compiler threads (polyglot.engine.CompilerThreads); the
      JVM's (-XX:CICompilerCount) get at least 2. */
  int compiler_threads = 2;
  bool inherit_stderr = false;
  std::vector<std::string> extra_jvm_options;
  /** Paths workers must never read (ClassConfig::hidden_paths). */
  std::vector<std::string> hidden_paths;
};

/** The selected value of a THP setting file's text ("always [madvise] never"
    -> "madvise"); "" if none is selected. */
std::string thp_selected(std::string_view text);

/** Whether numpy may ask for transparent huge pages on a host with these THP
    settings (mle.numpy_huge_pages = AUTO, exp note 77): only where a page
    fault never waits for memory compaction, THP defrag "defer" or "never",
    and THP is not disabled. enabled and defrag: the texts of
    /sys/kernel/mm/transparent_hugepage/{enabled,defrag}. why: the reason, for
    the error log. */
bool numpy_huge_pages_safe(std::string_view enabled, std::string_view defrag,
                           std::string *why);

/** numpy_huge_pages_safe() for this host's /sys settings (false if they
    cannot be read). */
bool host_numpy_huge_pages_safe(std::string *why);

/** The worker class for layout and options: executable, JVM options,
    Landlock paths, environment and limits. */
ClassConfig jvm_worker_class(const Layout &layout,
                             const JvmClassOptions &options = {});

/** The V8 worker class (exp design note 63; LANGUAGE JS): mle_v8_worker with
    the V8 heap limit heap_max (bytes; --heap-mb) and the DBA's npm packages
    (`<package_dir>/js`). Limits and hidden paths as for the JVM class, but
    no memory.high (0), an empty environment, and --message-mb (a quarter of
    memory_max, at least 16 MiB). */
ClassConfig v8_worker_class(const Layout &layout, const JvmClassOptions &options,
                            uint64_t heap_max);

/** The CPython worker class (exp design note 62; LANGUAGE CPYTHON):
    mle_cpython_worker with its code, its site-packages and the DBA's CPython
    packages (`<package_dir>/cpython/site-packages`) on sys.path. Limits,
    environment and hidden paths as for the JVM class (MLE_PREWARM_NUMPY=1
    added when prewarm names numpy), but no memory.high (0), and with
    --message-mb (a quarter of memory_max, at least 16 MiB). */
ClassConfig cpython_worker_class(const Layout &layout,
                                 const JvmClassOptions &options = {});

/** Whether the JVM worker's GraalPy can import numpy: from the GraalPy venv
    or the DBA's `<package_dir>/python/site-packages`. A worker that pre-warms
    numpy without it fails its start (mle.pool_prewarm). */
bool jvm_has_numpy(const Layout &layout);

/** Whether the CPython worker can import numpy: from its own site-packages
    or the DBA's `<package_dir>/cpython/site-packages`. */
bool cpython_has_numpy(const Layout &layout);

}  // namespace mle

#endif  // MLE_DEFAULTS_H
