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

/**
  @file component_mle/settings.cc

  The mle.* system variables (11-phase4-component.md §6).

  - Settings that shape workers (memory_max, heap_max, pool_size,
    vector_threads, idle_trim_ms) can be
    changed while no session holds a worker, else 6116 (as Oracle's
    mle.memory_max "while the component is active"). A change restarts the
    engine, so INSTALL COMPONENT ... SET GLOBAL mle.memory_max = ... works
    (the server applies those values after the component started).
  - dir, java_home and cgroup_base say what mysqld executes and where:
    read-only, like plugin_dir (command line, my.cnf, SET PERSIST_ONLY).
  - languages, max_workers, spin_us, interrupt_grace_ms: dynamic.
*/

#include <cctype>
#include <strings.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <climits>
#include <iterator>
#include <mutex>
#include <thread>
#include <string>

#include <my_inttypes.h>
#include <mysql/components/component_implementation.h>
#include <mysql/components/services/component_sys_var_service.h>
#include <mysql/components/services/mysql_runtime_error_service.h>
#include <mysql/components/services/mysql_runtime_warning.h>
#include <mysql/components/services/mysql_system_variable.h>
#include <mysqld_error.h>

#include "component_mle/component.h"
#include "component_mle/session.h"

extern REQUIRES_SERVICE_PLACEHOLDER(component_sys_variable_register);
extern REQUIRES_SERVICE_PLACEHOLDER(component_sys_variable_unregister);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_system_variable_reader);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_runtime_error);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_runtime_warning);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_current_thread_reader);

namespace mle::component {

namespace {

constexpr const char kAllLanguageNames[] = "JAVASCRIPT,PYTHON,JAVA,JS,CPYTHON";

/* Variable values (written by the server). */
ulonglong g_memory_max = 0;
ulonglong g_heap_max = 0;
ulonglong g_malloc_mmap_threshold = 0;
/** mle.numpy_huge_pages: OFF, ON or AUTO (2, the default). */
ulong g_numpy_huge_pages = 2;
uint g_pool_size = 0;
ulonglong g_cpython_memory_max = 0;
uint g_cpython_pool_size = 0;
ulonglong g_v8_memory_max = 0;
ulonglong g_v8_heap_max = 0;
uint g_v8_pool_size = 0;
uint g_vector_threads = 4;
uint g_idle_trim_ms = 5000;
uint g_max_workers = 0;
uint g_worker_cache_size = 0;
uint g_worker_cache_timeout = 0;
uint g_spin_us = 0;
uint g_interrupt_grace_ms = 0;
ulonglong g_sql_result_max = 0;
ulonglong g_sql_row_max = 0;
ulonglong g_sql_call_results_max = 0;
uint g_sql_statements_max = 0;
uint g_sql_statement_cache = 0;
uint g_sql_chunk_rows = 0;
bool g_sql_exec_time = false;
char *g_languages = nullptr;
char *g_cgroup_base = nullptr;
char *g_dir = nullptr;
char *g_java_home = nullptr;
char *g_package_dir = nullptr;
char *g_pool_prewarm = nullptr;
#ifndef NDEBUG
/** mle.debug_test_worker (debug builds, read-only): the language TEST. */
bool g_debug_test_worker = false;
/** mle.debug_no_use_cursor (debug builds): prepared statements as on a server
    without the "use_cursor" attribute (independent review C110). */
bool g_debug_no_use_cursor = false;
#endif

std::atomic<unsigned> g_language_bits{kAllLanguages};
/** What is installed (Python is an optional package): set at engine start. */
std::atomic<unsigned> g_installed_bits{kAllLanguages};

/** Default of mle.dir; must outlive the registration. */
std::string g_default_dir;

std::string text(const char *s) { return s == nullptr ? "" : s; }

/** Engine restart after a setting changed; on a failure the running engine
    and its settings stay, and the failure is reported as a warning and in
    the log. */
bool restart_engine(MYSQL_THD thd, const char *variable) {
  std::string error, info;
  if (engine_start(current_settings(), &error, &info)) {
    log_info(std::string("mle.") + variable + " changed. " + info);
    return true;
  }
  const std::string message = std::string("MLE: mle.") + variable +
                              " changed, but the engine cannot start with it"
                              " (the previous settings stay in effect): " +
                              error;
  log_error(message);
  mysql_service_mysql_runtime_warning->emit(thd, ER_LANGUAGE_COMPONENT,
                                            message.c_str());
  return false;
}

/** Whether a session holds a worker, after waiting up to a second for the
    sessions that are ending: a client that disconnects and runs SET GLOBAL
    at once used to get 6116, the server not having ended its session yet
    (exp note 34). The check runs without the system variables' lock. The
    session running the SET cannot give its own worker back: no wait. */
bool workers_held(MYSQL_THD thd) {
  const Session *own = Session::of(thd);
  if (own != nullptr && own->holds_worker()) return true;
  for (int i = 0; i < 100 && engine_workers_in_use() > 0; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  return engine_workers_in_use() > 0;
}

/** Whether a session holds a worker now, without waiting: for an update,
    which runs under the system variables' lock (its check already waited;
    SET ... = DEFAULT has no check, and then a worker held is held). */
bool workers_held_now(MYSQL_THD thd) {
  const Session *own = Session::of(thd);
  return (own != nullptr && own->holds_worker()) || engine_workers_in_use() > 0;
}

/** Check of an integer setting that shapes workers: refused while a
    session holds a worker; range checked here (a custom check replaces the
    server's range check; the server rejects non-integers before). */
template <typename T, const char *Name, ulonglong Min, ulonglong Max>
int check_shaping(MYSQL_THD thd, SYS_VAR *, void *save,
                  struct st_mysql_value *value) {
  long long v = 0;
  if (value->val_int(value, &v) != 0) return 1;
  if (v < 0 && !value->is_unsigned(value)) return 1;
  const auto u = static_cast<ulonglong>(v);
  if (u < Min || u > Max) return 1;  // ER_WRONG_VALUE_FOR_VAR, no wait
  if (workers_held(thd)) {
    my_error(ER_LANGUAGE_COMPONENT_SET_SYSTEM_VARIABLE, MYF(0),
             (std::string("mle.") + Name).c_str());
    return 1;
  }
  *static_cast<T *>(save) = static_cast<T>(u);
  return 0;
}

/** As check_shaping, for an enumeration: one of its names in any letter
    case, or its index (a custom check replaces the server's own). */
template <const char *Name, const TYPE_LIB *Values>
int check_shaping_enum(MYSQL_THD thd, SYS_VAR *, void *save,
                       struct st_mysql_value *value) {
  long long index = -1;
  if (value->value_type(value) == MYSQL_VALUE_TYPE_STRING) {
    char buffer[32];
    int length = sizeof(buffer);
    const char *s = value->val_str(value, buffer, &length);
    if (s == nullptr) return 1;
    const std::string word(s, static_cast<size_t>(length));
    for (unsigned i = 0; i < Values->count; i++)
      if (strcasecmp(word.c_str(), Values->type_names[i]) == 0) index = i;
  } else if (value->val_int(value, &index) != 0) {
    return 1;
  }
  if (index < 0 || index >= static_cast<long long>(Values->count)) return 1;
  if (workers_held(thd)) {
    my_error(ER_LANGUAGE_COMPONENT_SET_SYSTEM_VARIABLE, MYF(0),
             (std::string("mle.") + Name).c_str());
    return 1;
  }
  *static_cast<ulong *>(save) = static_cast<ulong>(index);
  return 0;
}

template <typename T, const char *Name>
void update_shaping(MYSQL_THD thd, SYS_VAR *, void *val_ptr,
                    const void *save) {
  T &variable = *static_cast<T *>(val_ptr);
  const T before = variable, value = *static_cast<const T *>(save);
  if (value == before) return;  // nothing to restart for
  // SET ... = DEFAULT comes here without the check above: an update cannot
  // refuse, so the value stays and a warning says why.
  if (workers_held_now(thd)) {
    const std::string message =
        std::string("MLE: mle.") + Name +
        " is not changed: a session holds a worker";
    mysql_service_mysql_runtime_warning->emit(thd, ER_LANGUAGE_COMPONENT,
                                              message.c_str());
    return;
  }
  variable = value;
  // The engine keeps running with its settings when it cannot start with
  // the new ones: the variable shows what is in effect.
  if (!restart_engine(thd, Name)) variable = before;
}

constexpr const char kMemoryMax[] = "memory_max";
constexpr const char kHeapMax[] = "heap_max";
constexpr const char kMallocMmapThreshold[] = "malloc_mmap_threshold";
constexpr const char kNumpyHugePages[] = "numpy_huge_pages";
constexpr const char kPoolSize[] = "pool_size";
constexpr const char kCPythonMemoryMax[] = "cpython_memory_max";
constexpr const char kCPythonPoolSize[] = "cpython_pool_size";
constexpr const char kV8MemoryMax[] = "v8_memory_max";
constexpr const char kV8HeapMax[] = "v8_heap_max";
constexpr const char kV8PoolSize[] = "v8_pool_size";
/** mle.pool_prewarm's default (exp note 35): the vector helper warmed up. */
constexpr const char kPoolPrewarm[] = "vectors";
constexpr const char kVectorThreads[] = "vector_threads";
constexpr const char kIdleTrimMs[] = "idle_trim_ms";
constexpr uint kIdleTrimMsMax = 3600 * 1000;

constexpr ulonglong kMiB = 1ULL << 20;
constexpr ulonglong kMemoryMaxMin = 256 * kMiB;
constexpr ulonglong kMemoryMaxMax = 1ULL << 40;
constexpr ulonglong kHeapMaxMin = 64 * kMiB;
constexpr ulonglong kHeapMaxMax = 64ULL << 30;
/** glibc's largest mmap threshold on 64-bit systems (HEAP_MAX_SIZE / 2). */
constexpr ulonglong kMallocMmapThresholdMax = 32 * kMiB;
constexpr ulonglong kPoolSizeMax = 64;
constexpr ulonglong kVectorThreadsMax = 256;

int check_languages(MYSQL_THD, SYS_VAR *, void *save,
                    struct st_mysql_value *value) {
  int length = 0;
  /* Without a buffer the value is copied to the THD's memory and lives
     until the end of the statement. */
  const char *s = value->val_str(value, nullptr, &length);
  unsigned bits = 0;
  if (s == nullptr ||
      !parse_languages({s, static_cast<size_t>(length)}, &bits))
    return 1;
  *static_cast<const char **>(save) = s;
  return 0;
}

/** mle.pool_prewarm: none, or a list of js, python, numpy and vectors;
    shapes workers (refused while a session holds one). */
int check_prewarm(MYSQL_THD thd, SYS_VAR *, void *save, struct st_mysql_value *value) {
  int length = 0;
  const char *s = value->val_str(value, nullptr, &length);
  std::string normalized;
  if (s == nullptr || !parse_prewarm({s, static_cast<size_t>(length)}, &normalized))
    return 1;
  if (workers_held(thd)) {
    my_error(ER_LANGUAGE_COMPONENT_SET_SYSTEM_VARIABLE, MYF(0), "mle.pool_prewarm");
    return 1;
  }
  *static_cast<const char **>(save) = s;
  return 0;
}

/** Incremented when mle.spin_us or mle.interrupt_grace_ms changes: a
    session gives its workers the new values then, not on every call. */
std::atomic<uint64_t> g_timing_generation{1};

void update_timing(MYSQL_THD, SYS_VAR *, void *val_ptr, const void *save) {
  *static_cast<uint *>(val_ptr) = *static_cast<const uint *>(save);
  g_timing_generation.fetch_add(1, std::memory_order_release);
}

/** mle.pool_prewarm's text as set (not PLUGIN_VAR_MEMALLOC: the server
    frees a MEMALLOC variable's old text after the update, so an update
    could not keep it). Changed only under the system variables' lock. */
std::string g_pool_prewarm_text;

/** As update_shaping: nothing for an unchanged setting; the value stays,
    with a warning, while a session holds a worker (SET ... = DEFAULT has
    no check) or when the engine cannot start with the new one. */
void update_prewarm(MYSQL_THD thd, SYS_VAR *, void *val_ptr, const void *save) {
  char *&variable = *static_cast<char **>(val_ptr);
  const std::string before = text(variable), value = text(*static_cast<char *const *>(save));
  std::string normal_before, normal_value;
  if (!parse_prewarm(before, &normal_before)) normal_before = kPoolPrewarm;
  if (!parse_prewarm(value, &normal_value)) normal_value = kPoolPrewarm;
  const auto set = [&variable](const std::string &v) {
    g_pool_prewarm_text = v;
    variable = g_pool_prewarm_text.data();
  };
  if (normal_value == normal_before) {
    set(value);  // the same setting as written now: nothing to restart for
    return;
  }
  if (workers_held_now(thd)) {
    mysql_service_mysql_runtime_warning->emit(
        thd, ER_LANGUAGE_COMPONENT, "MLE: mle.pool_prewarm is not changed: a session holds a worker");
    return;
  }
  set(value);
  if (!restart_engine(thd, "pool_prewarm")) set(before);
}

void update_languages(MYSQL_THD, SYS_VAR *, void *val_ptr, const void *save) {
  char *s = *static_cast<char *const *>(save);
  *static_cast<char **>(val_ptr) = s;
  unsigned bits = 0;
  if (parse_languages(text(s), &bits)) g_language_bits = bits;
}

/** A registered variable, to unregister. */
struct Registered {
  const char *name;
  bool done;
};
Registered g_registered[] = {
    {"memory_max", false}, {"heap_max", false},    {"pool_size", false},
    {"cpython_memory_max", false}, {"cpython_pool_size", false},
    {"v8_memory_max", false}, {"v8_heap_max", false}, {"v8_pool_size", false},
    {"max_workers", false}, {"spin_us", false},    {"interrupt_grace_ms", false},
    {"languages", false},  {"cgroup_base", false}, {"dir", false},
    {"java_home", false},  {"sql_result_max", false}, {"sql_row_max", false},
    {"sql_statements_max", false}, {"sql_chunk_rows", false},
    {"sql_exec_time", false},
    {"sql_call_results_max", false}, {"sql_statement_cache", false},
    {"worker_cache_size", false}, {"worker_cache_timeout", false},
    {"package_dir", false}, {"pool_prewarm", false},
    {"vector_threads", false}, {"idle_trim_ms", false}, {"console", false},
    {"malloc_mmap_threshold", false}, {"numpy_huge_pages", false},
    {"debug_test_worker", false},
    {"debug_no_use_cursor", false}};

/** mle.console (session): OFF, or WARNINGS (exp note 39). */
const char *g_console_values[] = {"OFF", "WARNINGS", nullptr};
TYPE_LIB g_console_typelib = {2, "mle_console", g_console_values, nullptr};
const char *g_numpy_huge_pages_values[] = {"OFF", "ON", "AUTO", nullptr};
TYPE_LIB g_numpy_huge_pages_typelib = {3, "mle_numpy_huge_pages", g_numpy_huge_pages_values, nullptr};
ulong g_console = 0;

void mark(const char *name) {
  for (auto &r : g_registered)
    if (strcmp(r.name, name) == 0) r.done = true;
}

template <typename Arg>
bool reg(const char *name, int flags, const char *comment,
         mysql_sys_var_check_func check, mysql_sys_var_update_func update,
         Arg *arg, void *variable) {
  if (mysql_service_component_sys_variable_register->register_variable(
          kName, name, flags, comment, check, update, arg, variable)) {
    log_error(std::string("Cannot register the system variable mle.") + name);
    return true;
  }
  mark(name);
  return false;
}

/** `<plugin dir>/mle` */
std::string default_dir() {
  char buffer[4096];
  void *value = buffer;
  size_t length = sizeof(buffer) - 1;
  if (mysql_service_mysql_system_variable_reader->get(
          nullptr, "GLOBAL", "mysql_server", "plugin_dir", &value, &length))
    return "mle";
  std::string dir(static_cast<const char *>(value), length);
  while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
  return dir + "/mle";
}

}  // namespace

bool register_settings() {
  ENUM_CHECK_ARG(enum) console;
  console.def_val = 0;
  console.typelib = &g_console_typelib;
  if (reg("console", PLUGIN_VAR_ENUM | PLUGIN_VAR_THDLOCAL,
          "Debugging aid, per session: OFF, or WARNINGS to add what each "
          "routine call prints (print, console.log, System.out/err) and a "
          "failed call's traceback to the statement's warnings (SHOW "
          "WARNINGS).",
          nullptr, nullptr, &console, &g_console))
    return true;

  INTEGRAL_CHECK_ARG(ulonglong) memory_max;
  memory_max.def_val = 2ULL << 30;
  memory_max.min_val = kMemoryMaxMin;
  memory_max.max_val = kMemoryMaxMax;
  memory_max.blk_sz = kMiB;
  if (reg("memory_max", PLUGIN_VAR_LONGLONG | PLUGIN_VAR_UNSIGNED,
          "Memory limit of each JVM worker process in bytes (cgroup "
          "memory.max: JVM, GraalJS, GraalPy, numpy). Can be changed while no "
          "session holds a worker; restarts the engine.",
          check_shaping<ulonglong, kMemoryMax, kMemoryMaxMin, kMemoryMaxMax>,
          update_shaping<ulonglong, kMemoryMax>, &memory_max, &g_memory_max))
    return true;

  ulonglong_check_arg_s heap_max;
  heap_max.def_val = 512 * kMiB;
  heap_max.min_val = kHeapMaxMin;
  heap_max.max_val = kHeapMaxMax;
  heap_max.blk_sz = kMiB;
  if (reg("heap_max", PLUGIN_VAR_LONGLONG | PLUGIN_VAR_UNSIGNED,
          "Java heap of each MLE worker in bytes (-Xmx). Can be changed while "
          "no session holds a worker; restarts the engine.",
          check_shaping<ulonglong, kHeapMax, kHeapMaxMin, kHeapMaxMax>,
          update_shaping<ulonglong, kHeapMax>, &heap_max, &g_heap_max))
    return true;

  // Exp note 45: glibc raises its mmap threshold after frees (up to 32 MiB),
  // so numpy's large arrays then come from malloc's heap and freed ones are
  // kept there; a worker building 16 MB arrays call after call reached its
  // limit and was killed. Fixed, every freed large array goes back at once.
  // 4 MiB, not lower: smaller arrays stay in malloc's reused heap (a fresh
  // mapping per call cost Python P2's 1.5 MB matrix 1.2 ms, exp note 46).
  ulonglong_check_arg_s malloc_mmap_threshold;
  malloc_mmap_threshold.def_val = 4 * kMiB;
  malloc_mmap_threshold.min_val = 0;
  malloc_mmap_threshold.max_val = kMallocMmapThresholdMax;
  malloc_mmap_threshold.blk_sz = 0;
  if (reg("malloc_mmap_threshold", PLUGIN_VAR_LONGLONG | PLUGIN_VAR_UNSIGNED,
          "Allocations of at least this many bytes in MLE workers get their "
          "own memory mapping, returned to the system when freed (glibc's "
          "mmap threshold, fixed); 0: glibc's adaptive default. Can be "
          "changed while no session holds a worker; restarts the engine.",
          check_shaping<ulonglong, kMallocMmapThreshold, 0,
                        kMallocMmapThresholdMax>,
          update_shaping<ulonglong, kMallocMmapThreshold>,
          &malloc_mmap_threshold, &g_malloc_mmap_threshold))
    return true;

  // Exp note 77: numpy asks for transparent huge pages on large arrays: a
  // fault per 2 MB, not per 4 KB, makes numpy work about a third faster. With
  // THP defrag "madvise" (the usual default) such a fault may wait for the
  // kernel to compact memory; workers give every large array fresh pages
  // (above), so on a host with fragmented memory that stalled them on every
  // array (memory pressure 30-70 % with RAM free; P4 p99 at 8 clients
  // 113-239 ms instead of 52-58). AUTO: on where no fault waits (defrag
  // "defer" or "never"), resolved when the engine starts.
  {  // a scope of its own: ENUM_CHECK_ARG defines a type
    ENUM_CHECK_ARG(enum) numpy_huge_pages;
    numpy_huge_pages.def_val = 2;
    numpy_huge_pages.typelib = &g_numpy_huge_pages_typelib;
    if (reg("numpy_huge_pages", PLUGIN_VAR_ENUM,
            "Whether numpy in MLE workers asks for transparent huge pages "
            "for its large arrays (NUMPY_MADVISE_HUGEPAGE): OFF, ON, or AUTO "
            "(on when the host's THP defrag is defer or never, where the "
            "kernel never stalls a page fault to compact memory; the error "
            "log says which). Can be changed while no session holds a "
            "worker; restarts the engine.",
            check_shaping_enum<kNumpyHugePages, &g_numpy_huge_pages_typelib>,
            update_shaping<ulong, kNumpyHugePages>, &numpy_huge_pages,
            &g_numpy_huge_pages))
      return true;
  }

  INTEGRAL_CHECK_ARG(uint) pool_size;
  pool_size.def_val = 2;  // measured: first sessions of new accounts (12 §17)
  pool_size.min_val = 0;
  pool_size.max_val = kPoolSizeMax;
  pool_size.blk_sz = 0;
  if (reg("pool_size", PLUGIN_VAR_INT | PLUGIN_VAR_UNSIGNED,
          "Started JVM workers kept ready for sessions (Java and the polyglot "
          "engine ready; JavaScript and Python as mle.pool_prewarm says). Can "
          "be changed while no session holds a worker; restarts the engine.",
          check_shaping<uint, kPoolSize, 0, kPoolSizeMax>,
          update_shaping<uint, kPoolSize>, &pool_size, &g_pool_size))
    return true;

  // The CPython and V8 workers' own (exp design note 63): tens of MB a worker,
  // not the JVM's gigabytes.
  ulonglong_check_arg_s cpython_memory_max;
  cpython_memory_max.def_val = 1ULL << 30;
  cpython_memory_max.min_val = kMemoryMaxMin;
  cpython_memory_max.max_val = kMemoryMaxMax;
  cpython_memory_max.blk_sz = kMiB;
  if (reg("cpython_memory_max", PLUGIN_VAR_LONGLONG | PLUGIN_VAR_UNSIGNED,
          "Memory limit of each CPython worker process (LANGUAGE CPYTHON) in "
          "bytes (cgroup memory.max). Can be changed while no session holds a "
          "worker; restarts the engine.",
          check_shaping<ulonglong, kCPythonMemoryMax, kMemoryMaxMin, kMemoryMaxMax>,
          update_shaping<ulonglong, kCPythonMemoryMax>, &cpython_memory_max,
          &g_cpython_memory_max))
    return true;
  uint_check_arg_s cpython_pool_size;
  cpython_pool_size.def_val = 2;
  cpython_pool_size.min_val = 0;
  cpython_pool_size.max_val = kPoolSizeMax;
  cpython_pool_size.blk_sz = 0;
  if (reg("cpython_pool_size", PLUGIN_VAR_INT | PLUGIN_VAR_UNSIGNED,
          "Started CPython workers kept ready for sessions. Can be changed "
          "while no session holds a worker; restarts the engine.",
          check_shaping<uint, kCPythonPoolSize, 0, kPoolSizeMax>,
          update_shaping<uint, kCPythonPoolSize>, &cpython_pool_size, &g_cpython_pool_size))
    return true;
  ulonglong_check_arg_s v8_memory_max;
  v8_memory_max.def_val = 1ULL << 30;
  v8_memory_max.min_val = kMemoryMaxMin;
  v8_memory_max.max_val = kMemoryMaxMax;
  v8_memory_max.blk_sz = kMiB;
  if (reg("v8_memory_max", PLUGIN_VAR_LONGLONG | PLUGIN_VAR_UNSIGNED,
          "Memory limit of each V8 worker process (LANGUAGE JS) in bytes "
          "(cgroup memory.max). Can be changed while no session holds a "
          "worker; restarts the engine.",
          check_shaping<ulonglong, kV8MemoryMax, kMemoryMaxMin, kMemoryMaxMax>,
          update_shaping<ulonglong, kV8MemoryMax>, &v8_memory_max, &g_v8_memory_max))
    return true;
  ulonglong_check_arg_s v8_heap_max;
  v8_heap_max.def_val = 512 * kMiB;
  v8_heap_max.min_val = kHeapMaxMin;
  v8_heap_max.max_val = kHeapMaxMax;
  v8_heap_max.blk_sz = kMiB;
  if (reg("v8_heap_max", PLUGIN_VAR_LONGLONG | PLUGIN_VAR_UNSIGNED,
          "JavaScript heap of each V8 worker in bytes (V8's old space and "
          "young generation). Can be changed while no session holds a worker; "
          "restarts the engine.",
          check_shaping<ulonglong, kV8HeapMax, kHeapMaxMin, kHeapMaxMax>,
          update_shaping<ulonglong, kV8HeapMax>, &v8_heap_max, &g_v8_heap_max))
    return true;
  uint_check_arg_s v8_pool_size;
  v8_pool_size.def_val = 2;
  v8_pool_size.min_val = 0;
  v8_pool_size.max_val = kPoolSizeMax;
  v8_pool_size.blk_sz = 0;
  if (reg("v8_pool_size", PLUGIN_VAR_INT | PLUGIN_VAR_UNSIGNED,
          "Started V8 workers kept ready for sessions. Can be changed while no "
          "session holds a worker; restarts the engine.",
          check_shaping<uint, kV8PoolSize, 0, kPoolSizeMax>,
          update_shaping<uint, kV8PoolSize>, &v8_pool_size, &g_v8_pool_size))
    return true;

  uint_check_arg_s vector_threads;
  vector_threads.def_val = 4;
  vector_threads.min_val = 1;
  vector_threads.max_val = kVectorThreadsMax;
  vector_threads.blk_sz = 0;
  if (reg("vector_threads", PLUGIN_VAR_INT | PLUGIN_VAR_UNSIGNED,
          "Threads the vector helper (com.percona.mle.vectors.Vectors) may use for "
          "one call in a worker, at most the number of CPUs; 1: no threads. "
          "Can be changed while no session holds a worker; restarts the "
          "engine.",
          check_shaping<uint, kVectorThreads, 1, kVectorThreadsMax>,
          update_shaping<uint, kVectorThreads>, &vector_threads,
          &g_vector_threads))
    return true;

  // Exp note 68 §8: a GraalPy worker idle in its session keeps the heap and
  // native memory of its last calls; a full GC and malloc_trim gave back
  // 60-80 MB (9-15 %). Java and JavaScript-only workers gave back nothing
  // and are not trimmed.
  uint_check_arg_s idle_trim_ms;
  idle_trim_ms.def_val = 5000;
  idle_trim_ms.min_val = 0;
  idle_trim_ms.max_val = kIdleTrimMsMax;
  idle_trim_ms.blk_sz = 0;
  if (reg("idle_trim_ms", PLUGIN_VAR_INT | PLUGIN_VAR_UNSIGNED,
          "Milliseconds a JVM worker with Python set up waits idle in its "
          "session before it gives memory back (a full GC, ~80-150 ms, and "
          "malloc_trim); a call that comes meanwhile waits for it. 0: never. "
          "Can be changed while no session holds a worker; restarts the "
          "engine.",
          check_shaping<uint, kIdleTrimMs, 0, kIdleTrimMsMax>,
          update_shaping<uint, kIdleTrimMs>, &idle_trim_ms, &g_idle_trim_ms))
    return true;

  STR_CHECK_ARG(pool_prewarm) pool_prewarm;
  pool_prewarm.def_val = const_cast<char *>(kPoolPrewarm);
  if (reg("pool_prewarm", PLUGIN_VAR_STR,
          "What JVM workers prepare before a session needs them (pool workers, "
          "and workers started for a waiting session): none, or a comma list "
          "of js (JavaScript; without it a worker sets JavaScript up on its "
          "first JavaScript call), python (GraalPy started), numpy (Python "
          "and numpy; CPython workers import numpy; a kind without numpy "
          "skips it) and vectors (the vector helper's kernels compiled while "
          "a pool worker waits). Each costs memory per worker and start time: "
          "docs/prewarming.md. Can be changed while no session holds a "
          "worker; restarts the engine.",
          check_prewarm, update_prewarm, &pool_prewarm, &g_pool_prewarm))
    return true;

  uint_check_arg_s max_workers;
  max_workers.def_val = 64;
  max_workers.min_val = 1;
  max_workers.max_val = 100000;
  max_workers.blk_sz = 0;
  if (reg("max_workers", PLUGIN_VAR_INT | PLUGIN_VAR_UNSIGNED,
          "Most MLE workers held by sessions at a time (one per session and "
          "principal); beyond it calls fail with a concurrency limit error.",
          nullptr, nullptr, &max_workers, &g_max_workers))
    return true;

  // Reuse of workers by later sessions of the same principal (12 §17).
  uint_check_arg_s cache_size;
  cache_size.def_val = 4;
  cache_size.min_val = 0;
  cache_size.max_val = 1024;
  cache_size.blk_sz = 0;
  if (reg("worker_cache_size", PLUGIN_VAR_INT | PLUGIN_VAR_UNSIGNED,
          "Most idle workers kept, after a reset, for later sessions of the "
          "same account (user@host); 0: a session's workers end with it.",
          nullptr, nullptr, &cache_size, &g_worker_cache_size))
    return true;

  uint_check_arg_s cache_timeout;
  cache_timeout.def_val = 60;
  cache_timeout.min_val = 1;
  cache_timeout.max_val = 86400;
  cache_timeout.blk_sz = 0;
  if (reg("worker_cache_timeout", PLUGIN_VAR_INT | PLUGIN_VAR_UNSIGNED,
          "Seconds a kept idle worker waits for a session before it ends.",
          nullptr, nullptr, &cache_timeout, &g_worker_cache_timeout))
    return true;

  uint_check_arg_s spin_us;
  spin_us.def_val = 50;
  spin_us.min_val = 0;
  spin_us.max_val = 10000;
  spin_us.blk_sz = 0;
  if (reg("spin_us", PLUGIN_VAR_INT | PLUGIN_VAR_UNSIGNED,
          "Microseconds a session spins waiting for its worker before it "
          "sleeps.",
          nullptr, update_timing, &spin_us, &g_spin_us))
    return true;

  uint_check_arg_s grace;
  grace.def_val = 1000;
  // The specification's advice (Appendix A): not below about 100 ms, else
  // a worker that is about to stop is killed instead.
  grace.min_val = 100;
  grace.max_val = 600000;
  grace.blk_sz = 0;
  if (reg("interrupt_grace_ms", PLUGIN_VAR_INT | PLUGIN_VAR_UNSIGNED,
          "Milliseconds a worker has to stop a killed statement's routine "
          "before the worker is killed (at least 100).",
          nullptr, update_timing, &grace, &g_interrupt_grace_ms))
    return true;

  // SQL from routines (12-phase5-sql-api.md §4, §11). Larger than Oracle's
  // 1 MB limits by default: rows with vectors are large already.
  ulonglong_check_arg_s result_max;
  result_max.def_val = 64 * kMiB;
  result_max.min_val = 1024;
  result_max.max_val = 1ULL << 40;
  result_max.blk_sz = 0;
  if (reg("sql_result_max", PLUGIN_VAR_LONGLONG | PLUGIN_VAR_UNSIGNED,
          "Largest result in bytes of a statement a routine runs (the "
          "server buffers it whole). Oracle: 1 MB.",
          nullptr, nullptr, &result_max, &g_sql_result_max))
    return true;
  ulonglong_check_arg_s row_max;
  row_max.def_val = 16 * kMiB;
  row_max.min_val = 1024;
  row_max.max_val = 1ULL << 40;
  row_max.blk_sz = 0;
  if (reg("sql_row_max", PLUGIN_VAR_LONGLONG | PLUGIN_VAR_UNSIGNED,
          "Largest row in bytes of a prepared statement on a server that "
          "cannot run it without a cursor (rows are then fetched one by "
          "one). Oracle: 1 MB.",
          nullptr, nullptr, &row_max, &g_sql_row_max))
    return true;
  ulonglong_check_arg_s call_results_max;
  call_results_max.def_val = 0;
  call_results_max.min_val = 0;
  call_results_max.max_val = 1ULL << 42;
  call_results_max.blk_sz = 0;
  if (reg("sql_call_results_max", PLUGIN_VAR_LONGLONG | PLUGIN_VAR_UNSIGNED,
          "Memory in bytes that the results of the statements a routine call "
          "keeps open (nested calls included) may hold in the server before "
          "another statement is refused. 0: four times mle.sql_result_max.",
          nullptr, nullptr, &call_results_max, &g_sql_call_results_max))
    return true;
  uint_check_arg_s statements_max;
  statements_max.def_val = 1024;
  statements_max.min_val = 1;
  statements_max.max_val = 1000000;
  statements_max.blk_sz = 0;
  if (reg("sql_statements_max", PLUGIN_VAR_INT | PLUGIN_VAR_UNSIGNED,
          "Most statements a routine call keeps open (as Oracle: 1024).",
          nullptr, nullptr, &statements_max, &g_sql_statements_max))
    return true;
  uint_check_arg_s statement_cache;
  statement_cache.def_val = 16;
  statement_cache.min_val = 0;
  statement_cache.max_val = 1024;
  statement_cache.blk_sz = 0;
  if (reg("sql_statement_cache", PLUGIN_VAR_INT | PLUGIN_VAR_UNSIGNED,
          "Most prepared statements a routine call keeps after their use, "
          "to run the same text again without preparing it (0: none).",
          nullptr, nullptr, &statement_cache, &g_sql_statement_cache))
    return true;
  uint_check_arg_s chunk_rows;
  chunk_rows.def_val = 1000;
  chunk_rows.min_val = 1;
  chunk_rows.max_val = 1000000;
  chunk_rows.blk_sz = 0;
  if (reg("sql_chunk_rows", PLUGIN_VAR_INT | PLUGIN_VAR_UNSIGNED,
          "Rows of a statement's result sent to the worker at a time (a "
          "chunk also ends at about 768 KB).",
          nullptr, nullptr, &chunk_rows, &g_sql_chunk_rows))
    return true;
  BOOL_CHECK_ARG(bool) exec_time;
  exec_time.def_val = false;
  if (reg("sql_exec_time", PLUGIN_VAR_BOOL,
          "Measure the server's execution time of each SQL statement a "
          "routine runs (what getExecutionTime() reports; two clock reads "
          "per statement). OFF: the time is reported as 0.",
          nullptr, nullptr, &exec_time, &g_sql_exec_time))
    return true;

#ifndef NDEBUG
  {  // a scope of its own: BOOL_CHECK_ARG defines a type
  BOOL_CHECK_ARG(bool) test_worker;
  test_worker.def_val = false;
  if (reg("debug_test_worker", PLUGIN_VAR_BOOL | PLUGIN_VAR_READONLY,
          "Debug builds: the language TEST, whose routines' bodies are message "
          "scripts of the scripted test worker (unittest/support/mle_test_worker), for "
          "tests of how MLE handles a worker that breaks the protocol. Set at "
          "startup only.",
          nullptr, nullptr, &test_worker, &g_debug_test_worker))
    return true;
  }
  {
  BOOL_CHECK_ARG(bool) no_use_cursor;
  no_use_cursor.def_val = false;
  if (reg("debug_no_use_cursor", PLUGIN_VAR_BOOL,
          "Debug builds: prepared statements of routines do not ask the "
          "server for the \"use_cursor\" attribute, as on a server without "
          "it: rows are fetched through a cursor, each up to "
          "mle.sql_row_max. For the tests of that path.",
          nullptr, nullptr, &no_use_cursor, &g_debug_no_use_cursor))
    return true;
  }
#endif

  STR_CHECK_ARG(languages) languages;
  languages.def_val = const_cast<char *>(kAllLanguageNames);
  if (reg("languages", PLUGIN_VAR_STR | PLUGIN_VAR_MEMALLOC,
          "Languages MLE runs: a list of JAVASCRIPT, PYTHON, JAVA (the JVM "
          "worker), JS (the V8 worker), CPYTHON (the CPython worker).",
          check_languages, update_languages, &languages, &g_languages))
    return true;
  /* A value from the command line or my.cnf is not checked by the server. */
  unsigned bits = 0;
  if (parse_languages(text(g_languages), &bits)) {
    g_language_bits = bits;
  } else {
    // Fails closed: a mistyped list must not enable what it meant to leave out.
    log_error("mle.languages '" + text(g_languages) +
              "' is invalid: no language is enabled until it is set to a "
              "list of JAVASCRIPT, PYTHON, JAVA, JS, CPYTHON.");
    g_language_bits = 0;
  }

  STR_CHECK_ARG(cgroup_base) cgroup_base;
  cgroup_base.def_val = const_cast<char *>("AUTO");
  // Paths (cgroup_base, dir, java_home, package_dir): READONLY and not
  // persistable: what mysqld runs and what workers read is set where mysqld
  // is started (my.cnf), not by SET PERSIST_ONLY from SQL.
  if (reg("cgroup_base",
          PLUGIN_VAR_STR | PLUGIN_VAR_MEMALLOC | PLUGIN_VAR_READONLY |
              PLUGIN_VAR_NOPERSIST,
          "cgroup v2 directory for the worker cgroups (memory and process "
          "limits): AUTO (the parent of mysqld's cgroup, if delegated), NONE "
          "or a path.",
          nullptr, nullptr, &cgroup_base, &g_cgroup_base))
    return true;

  g_default_dir = default_dir();
  STR_CHECK_ARG(dir) dir;
  dir.def_val = const_cast<char *>(g_default_dir.c_str());
  if (reg("dir", PLUGIN_VAR_STR | PLUGIN_VAR_MEMALLOC | PLUGIN_VAR_READONLY |
              PLUGIN_VAR_NOPERSIST,
          "Directory of the MLE files (mle_launcher, mle_worker, jars, Python "
          "venv); default <plugin_dir>/mle.",
          nullptr, nullptr, &dir, &g_dir))
    return true;

  STR_CHECK_ARG(java_home) java_home;
  java_home.def_val = const_cast<char *>("");
  if (reg("java_home",
          PLUGIN_VAR_STR | PLUGIN_VAR_MEMALLOC | PLUGIN_VAR_READONLY |
              PLUGIN_VAR_NOPERSIST,
          "GraalVM JDK 25 that runs the MLE workers; empty: <mle.dir>/jdk "
          "(package percona-mle-jdk).",
          nullptr, nullptr,
          &java_home, &g_java_home))
    return true;

  // Third-party packages (14 §3): installed by the DBA with mle_package on
  // the server host; routines can only read them.
  STR_CHECK_ARG(package_dir) package_dir;
  package_dir.def_val = const_cast<char *>("");
  if (reg("package_dir",
          PLUGIN_VAR_STR | PLUGIN_VAR_MEMALLOC | PLUGIN_VAR_READONLY |
              PLUGIN_VAR_NOPERSIST,
          "Directory of third-party packages for routines (js/node_modules, "
          "python/site-packages, java/*.jar), installed by the DBA with "
          "mle_package; empty: <mle.dir>/packages.",
          nullptr, nullptr, &package_dir, &g_package_dir))
    return true;

  return false;
}

void unregister_settings() {
  for (auto &r : g_registered) {
    if (!r.done) continue;
    if (!mysql_service_component_sys_variable_unregister->unregister_variable(
            kName, r.name))
      r.done = false;
  }
  g_languages = g_cgroup_base = g_dir = g_java_home = g_package_dir = g_pool_prewarm = nullptr;
}

std::string package_dir() {
  const std::string dir = text(g_package_dir);  // READONLY: never replaced
  return dir.empty() ? text(g_dir) + "/packages" : dir;
}

Settings current_settings() {
  Settings s;
  s.memory_max = g_memory_max;
  s.heap_max = g_heap_max;
  s.malloc_mmap_threshold = g_malloc_mmap_threshold;
  s.numpy_huge_pages = static_cast<uint32_t>(g_numpy_huge_pages);
  s.pool_size = g_pool_size;
  s.cpython_memory_max = g_cpython_memory_max;
  s.cpython_pool_size = g_cpython_pool_size;
  s.v8_memory_max = g_v8_memory_max;
  s.v8_heap_max = g_v8_heap_max;
  s.v8_pool_size = g_v8_pool_size;
  s.vector_threads = g_vector_threads;
  s.idle_trim_ms = g_idle_trim_ms;
  s.cgroup_base = text(g_cgroup_base);
  s.dir = text(g_dir);
  s.java_home = text(g_java_home);
  // The packaged runtime (21-packaging.md); in a build tree, a link to the build's JDK.
  if (s.java_home.empty()) s.java_home = s.dir + "/jdk";
  s.package_dir = text(g_package_dir);
  // A value set at startup was not checked: an invalid one means the default.
  if (!parse_prewarm(text(g_pool_prewarm), &s.pool_prewarm)) s.pool_prewarm = kPoolPrewarm;
  if (s.package_dir.empty()) s.package_dir = s.dir + "/packages";
  return s;
}

unsigned enabled_languages() {
  // TEST is not one of mle.languages: mle.debug_test_worker enables it.
  return (g_language_bits.load() | (test_worker_enabled() ? unsigned{kTest} : 0u)) & g_installed_bits.load();
}

bool test_worker_enabled() {
#ifndef NDEBUG
  return g_debug_test_worker;
#else
  return false;
#endif
}

bool debug_no_use_cursor() {
#ifndef NDEBUG
  return g_debug_no_use_cursor;
#else
  return false;
#endif
}

void set_installed_languages(unsigned bits) { g_installed_bits = bits; }

uint32_t max_workers() { return g_max_workers; }
size_t worker_cache_size() { return g_worker_cache_size; }
uint32_t worker_cache_timeout() { return g_worker_cache_timeout; }
size_t sql_result_max() { return static_cast<size_t>(g_sql_result_max); }
size_t sql_row_max() { return static_cast<size_t>(g_sql_row_max); }
size_t sql_call_results_max() {
  return static_cast<size_t>(g_sql_call_results_max != 0
                                 ? g_sql_call_results_max
                                 : 4 * g_sql_result_max);
}
size_t sql_statements_max() { return g_sql_statements_max; }
size_t sql_statement_cache() { return g_sql_statement_cache; }
uint32_t sql_chunk_rows() { return g_sql_chunk_rows; }
bool sql_exec_time() { return g_sql_exec_time; }
int spin_us() { return static_cast<int>(g_spin_us); }
int interrupt_grace_ms() { return static_cast<int>(g_interrupt_grace_ms); }
uint64_t timing_generation() {
  return g_timing_generation.load(std::memory_order_acquire);
}

unsigned language_bit(std::string_view name) {
  auto is = [&](const char *n) {
    return name.size() == strlen(n) &&
           strncasecmp(name.data(), n, name.size()) == 0;
  };
  if (is("JAVASCRIPT")) return kJavaScript;
  if (is("PYTHON")) return kPython;
  if (is("JAVA")) return kJava;
  if (is("JS")) return kJs;
  if (is("CPYTHON")) return kCPython;
  if (is("TEST") && test_worker_enabled()) return kTest;
  return 0;
}

const char *language_sql_name(unsigned bit) {
  switch (bit) {
    case kJavaScript:
      return "JAVASCRIPT";
    case kPython:
      return "PYTHON";
    case kJava:
      return "JAVA";
    case kJs:
      return "JS";
    case kCPython:
      return "CPYTHON";
    case kTest:
      return "TEST";
    default:
      return "";
  }
}

bool parse_languages(std::string_view text, unsigned *bits) {
  *bits = 0;
  if (text.empty()) return true;  // no language
  while (true) {
    const size_t comma = text.find(',');
    std::string_view item = text.substr(0, comma);
    while (!item.empty() && item.front() == ' ') item.remove_prefix(1);
    while (!item.empty() && item.back() == ' ') item.remove_suffix(1);
    const unsigned bit = language_bit(item);
    if (bit == 0) return false;
    *bits |= bit;
    if (comma == std::string_view::npos) break;
    text.remove_prefix(comma + 1);
  }
  return true;
}

bool parse_prewarm(std::string_view text, std::string *normalized) {
  static constexpr const char *kItems[] = {"js", "python", "numpy", "vectors"};
  constexpr size_t kCount = std::size(kItems);
  bool seen[kCount] = {};
  bool none = false;
  int items = 0;
  while (true) {
    const size_t comma = text.find(',');
    std::string_view item = text.substr(0, comma);
    while (!item.empty() && item.front() == ' ') item.remove_prefix(1);
    while (!item.empty() && item.back() == ' ') item.remove_suffix(1);
    std::string lower(item);
    for (char &c : lower) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    bool known = false;
    if (lower == "none") {
      none = known = true;
    } else {
      for (size_t i = 0; i < kCount; i++)
        if (lower == kItems[i]) seen[i] = known = true;
    }
    if (!known) return false;
    items++;
    if (comma == std::string_view::npos) break;
    text.remove_prefix(comma + 1);
  }
  if (none && items > 1) return false;  // none alone
  normalized->clear();
  for (size_t i = 0; i < kCount; i++) {
    if (!seen[i]) continue;
    if (!normalized->empty()) *normalized += ",";
    *normalized += kItems[i];
  }
  if (normalized->empty()) *normalized = "none";
  return true;
}

std::string language_names(unsigned bits) {
  std::string names;
  auto add = [&](unsigned bit, const char *name) {
    if ((bits & bit) == 0) return;
    if (!names.empty()) names += ",";
    names += name;
  };
  add(kJavaScript, "JavaScript");
  add(kPython, "Python");
  add(kJava, "Java");
  add(kJs, "JS");
  add(kCPython, "CPython");
  add(kTest, "Test");
  return names;
}

bool console_warnings(MYSQL_THD thd) {
  char buffer[16];
  void *value = buffer;
  size_t length = sizeof(buffer) - 1;
  if (mysql_service_mysql_system_variable_reader->get(thd, "SESSION", kName, "console",
                                                      &value, &length))
    return false;
  return length == 8 && strncasecmp(static_cast<const char *>(value), "WARNINGS", 8) == 0;
}

bool server_private_paths(std::vector<std::string> *paths) {
  // Read once (at INSTALL, or at boot for an installed component): they do
  // not change while mysqld runs, and later engine restarts come from SET
  // GLOBAL, which holds the system variables' lock the reader takes. The
  // first engine start reads them, so later ones never do.
  static std::mutex lock;
  static std::vector<std::string> known;
  static bool done = false;
  std::lock_guard<std::mutex> guard(lock);
  if (!done) {
    MYSQL_THD thd = nullptr;
    // GLOBAL values are read through the current THD. None (a component
    // manifest loads components before there is one): fail closed, workers
    // would see plugin_dir and datadir.
    if (mysql_service_mysql_current_thread_reader->get(&thd) || thd == nullptr)
      return false;
    for (const char *name : {"plugin_dir", "datadir"}) {
      char buffer[PATH_MAX];
      void *value = buffer;
      size_t length = sizeof buffer - 1;
      if (mysql_service_mysql_system_variable_reader->get(
              thd, "GLOBAL", "mysql_server", name, &value, &length) ||
          length == 0) {
        known.clear();
        return false;
      }
      known.emplace_back(static_cast<const char *>(value), length);
    }
    done = true;
  }
  *paths = known;
  return true;
}

}  // namespace mle::component
