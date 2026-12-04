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
  @file component_mle/sql_statements.cc

  SqlRunner (sql.h): preparing and running statements, binding their values.
*/

#include "component_mle/sql_internal.h"

namespace mle::component {

namespace {

template <typename T>
bool set_attribute(my_h_statement h, const char *name, const T &value) {
  return mysql_service_mysql_stmt_attributes->set(h, cstr(name), &value);
}

uint64_t now_us() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

}  // namespace

// ------------------------------------------------------------- statements

my_h_statement new_statement(bool to_client, size_t capacity,
                             bool prepared, bool *buffered) {
  my_h_statement h = nullptr;
  if (mysql_service_mysql_stmt_factory->init(&h)) return nullptr;
  // mle.debug_no_use_cursor: as if the server refused it (tests, C110).
  if (prepared && !to_client && (debug_no_use_cursor() || set_attribute(h, "use_cursor", false))) {
    capacity = sql_row_max();
    if (buffered != nullptr) *buffered = false;
  }
  // The value must be a mysql_cstring_with_length (a char* crashes). The
  // server converts every character value of a result to utf8mb4 and takes
  // text parameters as utf8mb4 (§7.1).
  const mysql_cstring_with_length utf8mb4 = cstr("utf8mb4");
  bool failed = set_attribute(h, "charset_name", utf8mb4) ||
                set_attribute(h, "buffer_capacity", capacity);
  if (to_client) failed = failed || set_attribute(h, "use_thd_protocol", true);
  if (failed) {
    (void)mysql_service_mysql_stmt_factory->close(h);
    return nullptr;
  }
  return h;
}

namespace {

/** The parameter markers (by index) that are the whole first argument of a
    CAST or a CONVERT: "?" right after "cast(" or "convert(" (any case,
    spaces and comments between), outside quotes and comments. A light scan
    of the text, done only for a statement that binds a TIME, DATETIME or
    TIMESTAMP (BindContext). */
std::vector<uint32_t> cast_markers(std::string_view sql) {
  std::vector<uint32_t> out;
  uint32_t marker = 0;
  std::string word;          // the identifier read last, in lower case
  char last = 0;             // the last significant character ('w': a word)
  bool after_cast = false;   // last is the '(' of a CAST or CONVERT
  const size_t n = sql.size();
  const auto skip_to = [&](size_t from, std::string_view end) {
    const size_t at = sql.find(end, from);
    return at == std::string_view::npos ? n : at + end.size();
  };
  for (size_t i = 0; i < n;) {
    const char c = sql[i];
    if (c == '\'' || c == '"' || c == '`') {
      for (i++; i < n; i++) {
        if (sql[i] == '\\' && c != '`') {
          i++;
        } else if (sql[i] == c) {
          if (i + 1 < n && sql[i + 1] == c) {
            i++;
          } else {
            break;
          }
        }
      }
      i++;
      last = 'x';
      after_cast = false;
      continue;
    }
    if (c == '#' || (c == '-' && i + 1 < n && sql[i + 1] == '-' &&
                     (i + 2 >= n || isspace(static_cast<unsigned char>(sql[i + 2]))))) {
      i = skip_to(i, "\n");
      continue;
    }
    if (c == '/' && i + 1 < n && sql[i + 1] == '*') {
      i = skip_to(i + 2, "*/");
      continue;
    }
    if (isspace(static_cast<unsigned char>(c))) {
      i++;
      continue;
    }
    if (isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '$') {
      word.clear();
      for (; i < n && (isalnum(static_cast<unsigned char>(sql[i])) ||
                       sql[i] == '_' || sql[i] == '$');
           i++)
        word += static_cast<char>(tolower(static_cast<unsigned char>(sql[i])));
      last = 'w';
      after_cast = false;
      continue;
    }
    if (c == '?') {
      if (after_cast) out.push_back(marker);
      marker++;
    }
    after_cast = c == '(' && last == 'w' && (word == "cast" || word == "convert");
    last = c;
    i++;
  }
  return out;
}

/** What binding needs beyond the values: the session's current zone, for
    TIMESTAMP values, read at the first one; the statement's text, for
    cast_markers(), scanned at the first TIME, DATETIME or TIMESTAMP (or
    the result of that scan, kept with a prepared statement). */
struct BindContext {
  MYSQL_THD thd;
  ZoneCache *zones;
  std::string_view sql;
  std::vector<uint32_t> *casts = nullptr;
  bool *casts_known = nullptr;
  TimeZone *zone = nullptr;
  bool zone_read = false;
  std::vector<uint32_t> own_casts;
  bool own_casts_known = false;
};

/** Whether the marker is the argument of a CAST or CONVERT to a character
    type. The server gives that marker a string type that it keeps whatever
    value is bound (an "inherited" type, Item_charset_conversion), and then
    formats a bound TIME or DATETIME with the string type's decimals, which
    no temporal value has: a debug server asserts (my_useconds_to_str), a
    release one reads outside an array, and a TIME becomes NULL. Such a
    value is bound as the text the server would make of it. Every other
    marker resolved as a string (SELECT ?, CONCAT(?)) is prepared again for
    a temporal value and keeps the value's type; the server does not tell
    the two apart, so the marker's place in the text does. Wanted: the
    server formats a temporal value of a parameter with the value's own
    decimals. */
bool string_marker(my_h_statement h, uint32_t index, BindContext &c) {
  if (c.casts == nullptr) {
    c.casts = &c.own_casts;
    c.casts_known = &c.own_casts_known;
  }
  if (!*c.casts_known) {
    *c.casts = cast_markers(c.sql);
    *c.casts_known = true;
  }
  if (!std::binary_search(c.casts->begin(), c.casts->end(), index)) return false;
  uint64_t type = 0;
  if (mysql_service_mysql_stmt_metadata->param_metadata(h, index, "type", &type))
    return false;
  constexpr uint64_t kStrings =
      MYSQL_SP_ARG_TYPE_VARCHAR | MYSQL_SP_ARG_TYPE_VAR_STRING |
      MYSQL_SP_ARG_TYPE_STRING | MYSQL_SP_ARG_TYPE_ENUM | MYSQL_SP_ARG_TYPE_SET |
      MYSQL_SP_ARG_TYPE_TINY_BLOB | MYSQL_SP_ARG_TYPE_MEDIUM_BLOB |
      MYSQL_SP_ARG_TYPE_LONG_BLOB | MYSQL_SP_ARG_TYPE_BLOB |
      MYSQL_SP_ARG_TYPE_JSON;
  return (type & kStrings) != 0;
}

/** "YYYY-MM-DD hh:mm:ss.ffffff", as the server writes a DATETIME parameter
    (with six decimals, its type DATETIME(6)). */
size_t datetime_text(const mle::Temporal &t, char *b, size_t n) {
  return static_cast<size_t>(snprintf(b, n, "%04u-%02u-%02u %02u:%02u:%02u.%06u",
                                      t.year, t.month, t.day, t.hour, t.minute,
                                      t.second, t.microsecond));
}

/** Binds value v to marker index; the server converts it to what the
    marker needs. */
bool bind_value(my_h_statement h, uint32_t index, const Value &v,
                BindContext &c) {
  auto bind = [&](bool is_null, uint64_t type, bool is_unsigned,
                  const void *data, unsigned long length) {
    return mysql_service_mysql_stmt_bind->bind_param(
        h, index, is_null, type, is_unsigned, data, length, nullptr, 0);
  };
  // A DATETIME (or a TIMESTAMP's local time) for a marker of a string.
  auto bind_datetime = [&](const mle::Temporal &t) {
    if (string_marker(h, index, c)) {
      char b[48];
      return bind(false, MYSQL_SP_ARG_TYPE_VARCHAR, false, b,
                  datetime_text(t, b, sizeof b));
    }
    mle_time m{};
    m.year = t.year;
    m.month = t.month;
    m.day = t.day;
    m.hour = t.hour;
    m.minute = t.minute;
    m.second = t.second;
    m.second_part = t.microsecond;
    m.time_type = MYSQL_TIMESTAMP_TYPE_DATETIME;
    return bind(false, MYSQL_SP_ARG_TYPE_DATETIME, false, &m, sizeof m);
  };
  switch (v.tag()) {
    case Tag::kNull:
      return bind(true, MYSQL_SP_ARG_TYPE_NULL, false, nullptr, 0);
    case Tag::kI64: {
      const int64_t x = v.as_i64();
      return bind(false, MYSQL_SP_ARG_TYPE_LONGLONG, false, &x, sizeof x);
    }
    case Tag::kU64: {
      const uint64_t x = v.as_u64();
      return bind(false, MYSQL_SP_ARG_TYPE_LONGLONG, true, &x, sizeof x);
    }
    case Tag::kF64:
    case Tag::kF32: {
      const double x = v.tag() == Tag::kF64 ? v.as_f64() : v.as_f32();
      return bind(false, MYSQL_SP_ARG_TYPE_DOUBLE, false, &x, sizeof x);
    }
    case Tag::kDecimal:
      return bind(false, MYSQL_SP_ARG_TYPE_NEWDECIMAL, false,
                  v.as_text().data(), v.as_text().size());
    case Tag::kString:
    case Tag::kJson:
      return bind(false, MYSQL_SP_ARG_TYPE_VARCHAR, false, v.as_text().data(),
                  v.as_text().size());
    case Tag::kBytes:
      return bind(false, MYSQL_SP_ARG_TYPE_BLOB, false, v.as_text().data(),
                  v.as_text().size());
    case Tag::kVector: {
      // A VECTOR binds as its binary floats.
      const auto &f = v.as_vector();
      return bind(false, MYSQL_SP_ARG_TYPE_BLOB, false, f.data(),
                  f.size() * sizeof(float));
    }
    case Tag::kTimestamp: {
      // An instant reaches the server as local time in the session's
      // current zone (§7.2): every expression then sees the session's local
      // time, as for a TIMESTAMP column (an instant in a repeated hour is
      // stored as its first occurrence).
      if (v.as_timestamp() != mle::wire::kZeroTimestamp) {
        if (!c.zone_read) {
          c.zone_read = true;
          c.zone = c.zones != nullptr ? c.zones->current(c.thd, nullptr) : nullptr;
        }
        if (mle::Temporal t; c.zone != nullptr && c.zone->local(v.as_timestamp(), &t))
          return bind_datetime(t);
      }
      // The zero timestamp; or a zone MLE does not know: UTC fields with a
      // zero displacement, which the server converts where it resolved a
      // temporal type.
      mle_time m{};
      m.time_type = MYSQL_TIMESTAMP_TYPE_DATETIME;
      if (v.as_timestamp() != mle::wire::kZeroTimestamp) {
        const mle::Temporal t = utc_fields(v.as_timestamp());
        m.year = t.year;
        m.month = t.month;
        m.day = t.day;
        m.hour = t.hour;
        m.minute = t.minute;
        m.second = t.second;
        m.second_part = t.microsecond;
        m.time_type = MYSQL_TIMESTAMP_TYPE_DATETIME_TZ;
        m.time_zone_displacement = 0;
      }
      return bind(false, MYSQL_SP_ARG_TYPE_DATETIME, false, &m, sizeof m);
    }
    case Tag::kDate:
    case Tag::kTime:
    case Tag::kDatetime: {
      const mle::Temporal &t = v.as_temporal();
      // The service drops mle_time::neg (convert_to_mysql_time, server
      // bug): a negative TIME is bound as text, the server converts it. So
      // is a TIME for a marker of a string (string_marker()).
      if (v.tag() == Tag::kTime && (t.negative || string_marker(h, index, c))) {
        // As the server writes a TIME parameter (TIME(6)).
        char b[48];
        const int len = snprintf(b, sizeof b, "%s%02u:%02u:%02u.%06u",
                                 t.negative ? "-" : "", t.hour, t.minute,
                                 t.second, t.microsecond);
        return bind(false, MYSQL_SP_ARG_TYPE_VARCHAR, false, b,
                    static_cast<unsigned long>(len));
      }
      mle_time m{};
      m.year = t.year;
      m.month = t.month;
      m.day = t.day;
      m.hour = t.hour;
      m.minute = t.minute;
      m.second = t.second;
      m.second_part = t.microsecond;
      m.neg = t.negative;
      uint64_t type = MYSQL_SP_ARG_TYPE_DATETIME;
      m.time_type = MYSQL_TIMESTAMP_TYPE_DATETIME;
      if (v.tag() == Tag::kDate) {
        type = MYSQL_SP_ARG_TYPE_DATE;
        m.time_type = MYSQL_TIMESTAMP_TYPE_DATE;
      } else if (v.tag() == Tag::kTime) {
        type = MYSQL_SP_ARG_TYPE_TIME;
        m.time_type = MYSQL_TIMESTAMP_TYPE_TIME;
      }
      if (v.tag() == Tag::kDatetime) return bind_datetime(t);
      return bind(false, type, false, &m, sizeof m);
    }
  }
  return true;
}

/** values[from, from + n) to markers 0..n-1. */
bool bind_values(my_h_statement h, const std::vector<Value> &values,
                 size_t from, size_t n, BindContext &c) {
  for (size_t i = 0; i < n; i++)
    if (bind_value(h, static_cast<uint32_t>(i), values[from + i], c)) return true;
  return false;
}

}  // namespace

bool SqlRunner::refused_here(SqlResultMsg *result) {
  // The server refuses statements in stored functions and triggers, but its
  // check for direct statements misses a function called by a trigger
  // (in_sub_stmt compared with ==, not as a mask); the prepared path checks
  // it right. Ask that path once per request (and again while it refuses,
  // so that each refusal is reported).
  if (m_context_checked && !m_refused) return false;
  m_context_checked = true;
  {
    Statement probe;
    probe.h = new_statement(false, 500);
    if (probe.h == nullptr) return false;
    const mysql_cstring_with_length text = cstr("DO 0");
    m_refused = mysql_service_mysql_stmt_execute->prepare(text, probe.h);
    if (m_refused) statement_error(probe, result);
  }  // closed while its error is in the diagnostics area (closing a failed
     // statement adds an error of its own to an empty one)
  if (m_refused) explain_refusal(result);
  return m_refused;
}

void SqlRunner::statement_failed(std::unique_ptr<Statement> s,
                                 SqlResultMsg *result) {
  statement_error(*s, result);
  s.reset();  // closed while its error is in the diagnostics area
  explain_refusal(result);
}

void SqlRunner::explain_refusal(SqlResultMsg *result) {
  if (result->kind != SqlResultKind::kError ||
      result->sql_errno != ER_STMT_EXECUTION_NOT_ALLOWED_WITHIN_SP_OR_TRG_OR_UDF)
    return;
  // The server's text names its statement interface ("Prepared Statement
  // Handle Interface"), which tells a routine's author nothing: the same
  // error, in their terms. It leaves the diagnostics area; handed back, it
  // is reported as the routine's error, with where it happened.
  clear_pending_error();
  result->message =
      "SQL statements are not allowed in stored functions and triggers: "
      "use a stored procedure";
}

void SqlRunner::execute_text(const mle::SqlMsg &request,
                             SqlResultMsg *result) {
  BindContext bind{m_thd, m_zones, request.statement};
  if (request.params.empty() && refused_here(result)) return;
  const bool changes = may_change_environment(request.statement);
  if (changes) forget_kept();
  const bool to_client =
      (request.flags & mle::wire::kPassResultToClient) != 0;
  const bool with_params = !request.params.empty();
  const bool keepable =
      with_params && !to_client && !changes && sql_statement_cache() != 0;
  // A one-shot prepared execution runs a kept statement of the same text if
  // there is one.
  const std::string shape =
      keepable ? value_shape(request.params, 0, request.params.size())
               : std::string();
  std::unique_ptr<Statement> s =
      keepable ? take_kept(request.statement, &shape) : nullptr;
  const bool kept = s != nullptr;
  if (too_many_statements(result) || over_budget(s.get(), result)) return;
  if (!kept) {
    s = std::make_unique<Statement>();
    // The server buffers the whole result (buffer_capacity bytes), with or
    // without parameters (no cursor: new_statement).
    s->h =
        new_statement(to_client, sql_result_max(), with_params, &s->buffered);
    if (s->h == nullptr)
      return sql_error(result, ER_LANGUAGE_COMPONENT_INTERNAL,
                       "cannot create a statement");
    s->to_client = to_client;
    s->changes_environment = changes;
  }
  if (keepable) {
    bind.casts = &s->casts;
    bind.casts_known = &s->casts_known;
  }
  const mysql_cstring_with_length text{request.statement.data(),
                                       request.statement.size()};
  const bool timed = sql_exec_time();
  const uint64_t t0 = timed ? now_us() : 0;
  bool failed;
  if (with_params) {
    failed = !kept && prepare_text(*s, request.statement);
    if (!failed) {
      if (!kept) {
        (void)mysql_service_mysql_stmt_metadata->param_count(s->h,
                                                             &s->param_count);
        if (keepable) s->keep_as(request.statement, m_generation, m_thd);
      }
      // A one-shot prepared execution: exactly one value per marker.
      if (request.params.size() != s->param_count)
        return sql_error(result, ER_WRONG_ARGUMENTS,
                         request.params.size() > s->param_count
                             ? "more values than parameter markers"
                             : "fewer values than parameter markers");
      if (keepable && s->shape.empty()) s->shape = shape;
      failed = bind_values(s->h, request.params, 0, request.params.size(), bind) ||
               mysql_service_mysql_stmt_execute->execute(s->h);
    }
  } else {
    failed = mysql_service_mysql_stmt_execute_direct->execute(text, s->h);
  }
  // A failed EXECUTE never gets its id.
  if (failed) return statement_failed(std::move(s), result);
  Statement &st = *s;
  st.budget = m_budget;
  st.open = true;
  m_budget->statements++;
  count_results(st);
  m_statements[request.stmt_id] = std::move(s);
  reply(request.stmt_id, st,
        request.max_rows != 0 ? request.max_rows : sql_chunk_rows(),
        timed ? now_us() - t0 : 0, result);
}

void SqlRunner::prepare(const mle::SqlMsg &request, SqlResultMsg *result) {
  if (too_many_statements(result)) return;
  const bool to_client =
      (request.flags & mle::wire::kPassResultToClient) != 0;
  const bool changes = may_change_environment(request.statement);
  const bool keepable = !to_client && !changes && sql_statement_cache() != 0;
  std::unique_ptr<Statement> s =
      keepable ? take_kept(request.statement, nullptr) : nullptr;
  if (s == nullptr) {
    s = std::make_unique<Statement>();
    s->h = new_statement(to_client, sql_result_max(), true, &s->buffered);
    if (s->h == nullptr)
      return sql_error(result, ER_LANGUAGE_COMPONENT_INTERNAL,
                       "cannot create a statement");
    s->to_client = to_client;
    s->changes_environment = changes;
    s->sql = request.statement;
    if (prepare_text(*s, request.statement))
      return statement_failed(std::move(s), result);
    (void)mysql_service_mysql_stmt_metadata->param_count(s->h, &s->param_count);
    if (keepable) s->keep_as(request.statement, m_generation, m_thd);
  }
  s->prepared = true;
  *result = SqlResultMsg();
  result->kind = SqlResultKind::kOk;
  result->param_count = s->param_count;
  s->budget = m_budget;
  s->open = true;
  m_budget->statements++;
  m_statements[request.stmt_id] = std::move(s);
}

void SqlRunner::execute_prepared(const mle::SqlMsg &request, Statement &s,
                                 SqlResultMsg *result) {
  BindContext bind{m_thd, m_zones, s.sql, &s.casts, &s.casts_known};
  if (s.changes_environment) forget_kept();
  // All pending results of the id go first; an ERROR from here on leaves it
  // IDLE.
  s.discard();
  if (request.params.size() != s.param_count)
    return sql_error(result, ER_WRONG_ARGUMENTS,
                     request.params.size() > s.param_count
                         ? "more values than parameter markers"
                         : "fewer values than parameter markers");
  if (over_budget(&s, result)) return;  // its own results go when it runs
  if (note_shape(s, request.params, 0, request.params.size(), result)) return;
  const bool timed = sql_exec_time();
  const uint64_t t0 = timed ? now_us() : 0;
  const bool failed =
      bind_values(s.h, request.params, 0, request.params.size(), bind) ||
      mysql_service_mysql_stmt_execute->execute(s.h);
  count_results(s);
  if (failed) return statement_error(s, result);
  reply(request.stmt_id, s,
        request.max_rows != 0 ? request.max_rows : sql_chunk_rows(),
        timed ? now_us() - t0 : 0, result);
}

void SqlRunner::execute_many(const mle::SqlMsg &request, Statement &s,
                             SqlResultMsg *result) {
  BindContext bind{m_thd, m_zones, s.sql, &s.casts, &s.casts_known};
  if (s.changes_environment) forget_kept();
  // The prepared statement once per row, in the caller's session and
  // transaction, without a round trip to the worker in between. It stops at
  // the first failing row; the rows before it stay executed (the
  // transaction is the caller's). In every ERROR failed_row is the number
  // of rows executed before it.
  s.discard();
  const auto refuse = [&](uint32_t sql_errno, const std::string &why) {
    sql_error(result, sql_errno, why);
    result->failed_row = 0;
  };
  if (s.to_client)
    return refuse(ER_WRONG_ARGUMENTS,
                  "executeMany cannot send results to the client");
  if (request.row_width == 0 || request.row_width != s.param_count ||
      request.params.size() % request.row_width != 0)
    return refuse(ER_WRONG_ARGUMENTS,
                  "each row of executeMany must have one value per parameter "
                  "marker, and the statement at least one marker (it has " +
                      std::to_string(s.param_count) + ")");
  if (s.returns_rows)
    return refuse(ER_WRONG_ARGUMENTS,
                  "executeMany runs statements that return no rows; this one "
                  "returns a result set");
  if (over_budget(&s, result) ||
      note_shape(s, request.params, 0, request.row_width, result)) {
    result->failed_row = 0;
    return;
  }
  // However it ends: the statement's earlier results are gone, and what it
  // holds now (a refused result set) is counted.
  struct Counted {
    SqlRunner *runner;
    Statement &statement;
    ~Counted() { runner->count_results(statement); }
  } counted{this, s};
  const uint32_t width = request.row_width;
  const size_t rows = request.params.size() / width;
  const bool timed = sql_exec_time();
  const uint64_t t0 = timed ? now_us() : 0;
  uint64_t affected = 0;
  for (size_t i = 0; i < rows; i++) {
    const auto failed_at_row = [&] {
      result->failed_row = static_cast<uint32_t>(i);
    };
    if (i > 0 && s.keepable && !s.mixed &&
        !same_shape(s.shape, request.params, i * width, width))
      s.mixed = true;
    if (bind_values(s.h, request.params, i * width, width, bind) ||
        mysql_service_mysql_stmt_execute->execute(s.h)) {
      statement_error(s, result);
      return failed_at_row();
    }
    // A row's execution can yield several results: their counts add up.
    while (true) {
      uint32_t fields = 0;
      (void)mysql_service_mysql_stmt_resultset_metadata->field_count(s.h,
                                                                     &fields);
      if (fields != 0) {
        // The row was executed, but it counts as failing.
        s.returns_rows = true;
        sql_error(result, ER_WRONG_ARGUMENTS,
                  "executeMany runs statements that return no rows; this one "
                  "returned a result set (the row was executed)");
        return failed_at_row();
      }
      uint64_t n = 0;
      (void)mysql_service_mysql_stmt_diagnostics->affected_rows(s.h, &n);
      affected += n;
      bool more = false;
      if (mysql_service_mysql_stmt_result->next_result(s.h, &more)) {
        statement_error(s, result);
        return failed_at_row();
      }
      if (!more) break;
    }
  }
  *result = SqlResultMsg();
  result->kind = SqlResultKind::kOk;
  result->affected_rows = affected;
  result->exec_us = timed ? now_us() - t0 : 0;
  if (rows > 0) {  // the last row's
    (void)mysql_service_mysql_stmt_diagnostics->insert_id(s.h,
                                                          &result->insert_id);
    read_warnings(s.h, &result->warnings);
  }
}

void SqlRunner::next_result(const mle::SqlMsg &request, Statement &s,
                            SqlResultMsg *result) {
  if (s.state == Statement::State::kRows) {
    // The rest of the current result set goes.
    my_h_row row = nullptr;
    while (!s.next_row(&row) && row != nullptr) {
    }
    s.pending = nullptr;
    s.all.clear();
    s.next = 0;
    s.advance();
    if (!s.next_pending) {
      *result = SqlResultMsg();
      result->kind = SqlResultKind::kEnd;
      send_home(request.stmt_id);
      return;
    }
  }
  s.next_pending = false;
  if (s.next_failed) {
    // Not the end of the results: the error the server gave for the next.
    s.next_failed = false;
    return statement_error(s, result);
  }
  reply(request.stmt_id, s,
        request.max_rows != 0 ? request.max_rows : sql_chunk_rows(), 0,
        result);
}

}  // namespace mle::component
