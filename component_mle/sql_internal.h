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
  @file component_mle/sql_internal.h

  What the parts of SqlRunner (sql.h) share: the records of a statement and of a
  batch of rows, how a column is read, the helpers over the statement services.
  sql.cc: the statements a runner holds, their memory, kept statements and
  errors; sql_statements.cc: preparing and running a statement, binding its
  values; sql_results.cc: result sets, rows and replies. Only those include it.
*/

#ifndef MLE_COMPONENT_MLE_SQL_INTERNAL_H
#define MLE_COMPONENT_MLE_SQL_INTERNAL_H

#include "component_mle/sql.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cctype>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstring>

#include <mysql/components/component_implementation.h>
#include <mysql/components/services/bits/mysql_thd_attributes_bits.h>
#include <mysql/components/services/bits/stored_program_bits.h>
#include <mysql/components/services/mysql_runtime_error_service.h>
#include <mysql/components/services/mysql_statement_service.h>
#include <mysql/components/services/mysql_string.h>
#include <mysql/components/services/mysql_system_variable.h>
#include <mysql/components/services/mysql_thd_attributes.h>
#include <mysqld_error.h>

#include "component_mle/component.h"
#include "component_mle/routine.h"

extern REQUIRES_SERVICE_PLACEHOLDER(mysql_stmt_factory);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_string_converter);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_string_factory);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_system_variable_reader);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_stmt_execute);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_stmt_execute_direct);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_stmt_bind);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_stmt_result);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_stmt_resultset_metadata);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_stmt_metadata);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_stmt_diagnostics);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_stmt_attributes);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_stmt_get_string);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_stmt_get_integer);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_stmt_get_double);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_stmt_get_unsigned_integer);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_stmt_get_time);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_thd_attributes);

namespace mle::component {

using mle::SqlRefusal;
using mle::SqlResultMsg;
using mle::Tag;
using mle::Value;
using mle::wire::SqlAction;
using mle::wire::SqlResultKind;

/** How a column's values are read (the getter must match the type: the
    string getter on a column that is not a string reports NULL) and which
    tag they are sent with (§7.3). */
enum class Reader {
  kNull,  // a column without a type: only NULLs
  kSigned,
  kUnsigned,  // BIGINT UNSIGNED: U64
  kUnsignedSmall,
  kFloat,
  kDouble,
  kDecimal,
  kText,
  kBytes,
  kJson,
  kBit,
  kVector,
  kDate,
  kTime,
  kDatetime,
  kTimestamp,
};

inline mysql_cstring_with_length cstr(const char *s) { return {s, strlen(s)}; }

template <typename T>
T number_info(my_h_field f, const char *key) {
  T v{};
  (void)mysql_service_mysql_stmt_resultset_metadata->field_info(f, key, &v);
  return v;
}

/** Forgets the error in the diagnostics area. */
void clear_diagnostics(MYSQL_THD thd);

/** The statement's warnings, at most as many as one list carries (§12);
    their messages may quote column bytes: repaired. */
void read_warnings(my_h_statement h, std::vector<mle::Warning> *warnings);

/** Whether running sql may change what a kept statement was prepared for
    (protocol.md Appendix A, "Statements within a call"): it begins, after
    spaces and comments, with SET, USE, EXECUTE, DROP or CALL (any case), or
    with an executable comment. The server restores sql_mode, the schema and
    the character sets when a routine it calls returns, but not the other
    variables the routine may set (div_precision_increment, ...). */
bool may_change_environment(std::string_view sql);

/** The kinds of values[from, from + n): a statement executed only with
    values of one shape is in the state a new preparation executed with them
    would be in (a marker whose type no context fixes takes it from the
    values of the first execution). */
std::string value_shape(const std::vector<Value> &values, size_t from,
                        size_t n);

bool same_shape(const std::string &shape, const std::vector<Value> &values,
                size_t from, size_t n);

#ifndef NDEBUG
/** The session's sql_mode and schema, for the debug check that a kept
    statement runs in the environment it was prepared in. */
std::string environment(MYSQL_THD thd);
#endif

/** A new statement handle with our attributes; nullptr on failure. A
    prepared one (parameters, PREPARE) runs without a cursor: execution
    collects the whole result, within `capacity`, with no temporary table
    and no row-by-row fetches, like a direct statement. A server without the
    statement service's "use_cursor" attribute keeps the cursor, rows up to
    mle.sql_row_max (*buffered = false). */
my_h_statement new_statement(bool to_client, size_t capacity,
                             bool prepared = false, bool *buffered = nullptr);

struct SqlRunner::Statement {
  my_h_statement h = nullptr;
  /** Prepared for an EXECUTE with params or a PREPARE, without
      PASS_RESULT_TO_CLIENT: parked when its id closes (SqlRunner::release),
      unless the runner's generation moved on since. */
  bool keepable = false;
  uint64_t generation = 0;
  /** Running it may change the session's environment
      (may_change_environment): never kept, and it ends the generation. */
  bool changes_environment = false;
  /** Counted in budget->statements: not while it is parked. */
  bool open = true;
  /** The value_shape() of its executions since it was prepared (empty:
      none yet), and whether one had another shape: then it is not kept. */
  std::string shape;
  bool mixed = false;
  /** A PREPARE took it from the kept ones, executed with values of `shape`:
      at its first execution with values of another shape it is prepared
      again, as a new PREPARE would be. */
  bool recheck = false;
#ifndef NDEBUG
  /** environment() when it was prepared. */
  std::string prepared_in;
#endif
  /** It was prepared for text (sql) in this generation and can be kept. */
  void keep_as(std::string_view text, uint64_t now,
               [[maybe_unused]] MYSQL_THD thd) {
    keepable = true;
    sql = text;
    generation = now;
#ifndef NDEBUG
    prepared_in = environment(thd);
#endif
  }
  /** Opened by PREPARE: at home in IDLE, kept until CLOSE or the end of the
      request. Else opened by EXECUTE: at home in CLOSED. */
  /** The statement's text (prepared ids), and its cast_markers() once a
      temporal value was bound. */
  std::string sql;
  std::vector<uint32_t> casts;
  bool casts_known = false;
  bool prepared = false;
  /** PASS_RESULT_TO_CLIENT, for the life of the id. */
  bool to_client = false;
  uint32_t param_count = 0;
  /** An id in the runner is IDLE, ROWS or NEXT (§10.1); a direct statement
      is never IDLE. */
  enum class State { kIdle, kRows, kNext } state = State::kIdle;
  /** NEXT: the following result is current in the server already. */
  bool next_pending = false;
  /** NEXT: moving to the following result failed; NEXT_RESULT reports it. */
  bool next_failed = false;
  /** An execution of it produced a result set (EXECUTE_MANY refuses it). */
  bool returns_rows = false;
  /** After a result: makes the next one current, if there is one. A
      failure counts as a next result, which NEXT_RESULT reports. */
  void advance() {
    bool more = false;
    next_failed = mysql_service_mysql_stmt_result->next_result(h, &more);
    if (next_failed || more) next_pending = true;
  }
  /** The current result set. */
  std::vector<mle::Column> columns;
  std::vector<Reader> readers;
  /** A prepared id: what the server said of each column when `columns` was
      made, compared with what it says at the next execution. */
  struct Raw {
    uint64_t type = 0;
    unsigned long length = 0;
    uint decimals = 0;
    uint flags = 0;
    bool is_unsigned = false;
  };
  std::vector<Raw> raw;
  /** A prepared id: `columns` are the columns sent last for the id, and the
      worker keeps them (§10.3). */
  bool worker_has_columns = false;
  /** The current set has exactly those columns: its first batch carries
      none. */
  bool omit_columns = false;
  /** Its columns went to the worker with an earlier batch. */
  bool columns_sent = false;
  /** The session's zone when the set has a TIMESTAMP column: a copy, for
      the set is read in the zone it was made in. */
  TimeZone zone;
  /** A row fetched but not sent yet (the server keeps it until the next
      fetch). */
  my_h_row pending = nullptr;
  /** The server holds the whole result (a direct statement, or a prepared
      one without a cursor): every row handle of the current result set is
      collected when it starts, so its row count is known, and stays valid
      until the statement is closed or run again. */
  bool buffered = true;
  std::vector<my_h_row> all;
  size_t next = 0;
  /** The current result set's row count, or that it is not known. */
  uint64_t total = mle::wire::kUnknownTotalRows;

  /** The current result set's next row (nullptr at its end): a collected
      handle, else the server's fetch; true on a server failure. */
  bool next_row(my_h_row *row) {
    if (next < all.size()) {
      *row = all[next++];
      return false;
    }
    // Collected ones used up: the server's fetch says the end (a buffered
    // result), or gives the cursor's next row.
    return mysql_service_mysql_stmt_result->fetch(h, row);
  }

  /** Whether the result set the server has now, of `fields` columns, has
      exactly the columns `columns` was made from. Nothing is allocated. */
  bool same_columns(uint32_t fields) const {
    if (fields != columns.size() || fields != raw.size()) return false;
    for (uint32_t i = 0; i < fields; i++) {
      my_h_field f = nullptr;
      if (mysql_service_mysql_stmt_resultset_metadata->fetch_field(h, i, &f))
        return false;
      const Raw &was = raw[i];
      if (number_info<uint64_t>(f, "type") != was.type ||
          number_info<unsigned long>(f, "length") != was.length ||
          number_info<uint>(f, "decimals") != was.decimals ||
          number_info<uint>(f, "flags") != was.flags ||
          number_info<bool>(f, "is_unsigned") != was.is_unsigned)
        return false;
      // The texts kept are the server's, unless they had to be repaired:
      // those never compare equal, and the columns are sent again.
      const auto same = [f](const char *key, const std::string &kept) {
        const char *v = nullptr;
        if (mysql_service_mysql_stmt_resultset_metadata->field_info(f, key, &v) ||
            v == nullptr)
          return kept.empty();
        return kept == v;
      };
      const mle::Column &c = columns[i];
      if (!same("col_name", c.name) || !same("org_col_name", c.org_name) ||
          !same("db_name", c.schema) || !same("table_name", c.table) ||
          !same("org_table_name", c.org_table) ||
          !same("charset_name", c.charset) ||
          !same("collation_name", c.collation))
        return false;
    }
    return true;
  }

  /** Forgets every result it has: IDLE. */
  void discard() {
    state = State::kIdle;
    next_pending = false;
    next_failed = false;
    columns_sent = false;
    pending = nullptr;
    all.clear();
    next = 0;
  }

  /** The bytes its buffered results hold in the server, and the open
      statement itself, counted in *budget once it has an id. */
  size_t held = 0;
  SqlBudget *budget = nullptr;

  ~Statement() {
    if (budget != nullptr) {
      budget->results_held -= held;
      if (open) budget->statements--;
    }
    if (h != nullptr) (void)mysql_service_mysql_stmt_factory->close(h);
  }
};

/** One batch of rows being made. */
struct SqlRunner::Batch {
  uint32_t max_rows = 1;
  uint64_t exec_us = 0;
  /** The result set's first batch. */
  bool first = false;
  /** The batch carries the set's columns. */
  bool columns = false;
  /** The statement's warnings so far. */
  std::vector<mle::Warning> warnings;
  /** A TIMESTAMP could not be turned into an instant. */
  bool bad_timestamp = false;
};

}  // namespace mle::component

#endif  // MLE_COMPONENT_MLE_SQL_INTERNAL_H
