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
  @file component_mle/sql.cc

  SqlRunner (sql.h): the statements a runner holds, their memory, kept statements;
  errors, held and propagated. The other parts: sql_statements.cc, sql_results.cc.
*/

#include "component_mle/sql_internal.h"

namespace mle::component {

namespace {

/** The kind of value a marker is bound with, as far as the server derives
    the marker's type from it when it prepares a statement again for its
    values (Item_param's source type, signedness and character set): the
    value's tag, with tags bound alike merged; a negative TIME is bound as
    text. A DECIMAL marker's precision does not depend on the value. */
char value_kind(const Value &v) {
  switch (v.tag()) {
    case Tag::kF32:
      return static_cast<char>(Tag::kF64);
    case Tag::kJson:
      return static_cast<char>(Tag::kString);
    case Tag::kVector:
      return static_cast<char>(Tag::kBytes);
    case Tag::kTimestamp:
      return static_cast<char>(Tag::kDatetime);
    case Tag::kTime:
      return static_cast<char>(v.as_temporal().negative ? Tag::kString
                                                        : Tag::kTime);
    default:
      return static_cast<char>(v.tag());
  }
}

}  // namespace

void clear_diagnostics(MYSQL_THD thd) {
  uint16_t empty = STATUS_DA_EMPTY;
  (void)mysql_service_mysql_thd_attributes->set(thd, "da_status", &empty);
}

void read_warnings(my_h_statement h, std::vector<mle::Warning> *warnings) {
  uint32_t n = 0;
  (void)mysql_service_mysql_stmt_diagnostics->num_warnings(h, &n);
  n = std::min(n, mle::wire::kMaxWarnings);
  for (uint32_t i = 0; i < n; i++) {
    my_h_warning w = nullptr;
    if (mysql_service_mysql_stmt_diagnostics->get_warning(h, i, &w)) break;
    mle::Warning warning;
    mysql_cstring_with_length msg{"", 0};
    (void)mysql_service_mysql_stmt_diagnostics->warning_level(w, &warning.level);
    (void)mysql_service_mysql_stmt_diagnostics->warning_code(w, &warning.code);
    (void)mysql_service_mysql_stmt_diagnostics->warning_message(w, &msg);
    warning.message.assign(msg.str, msg.length);
    repair_utf8(&warning.message);
    warnings->push_back(std::move(warning));
  }
}

bool may_change_environment(std::string_view sql) {
  const size_t n = sql.size();
  size_t i = 0;
  while (i < n) {
    const auto c = static_cast<unsigned char>(sql[i]);
    if (isspace(c)) {
      i++;
    } else if (c == '#' || (c == '-' && i + 1 < n && sql[i + 1] == '-' &&
                            (i + 2 >= n || isspace(static_cast<unsigned char>(
                                               sql[i + 2]))))) {
      const size_t end = sql.find('\n', i);
      i = end == std::string_view::npos ? n : end + 1;
    } else if (c == '/' && i + 1 < n && sql[i + 1] == '*') {
      if (sql.substr(i + 2, 1) == "!" || sql.substr(i + 2, 2) == "M!")
        return true;
      const size_t end = sql.find("*/", i + 2);
      i = end == std::string_view::npos ? n : end + 2;
    } else {
      break;
    }
  }
  size_t end = i;
  while (end < n && isalpha(static_cast<unsigned char>(sql[end]))) end++;
  const std::string_view word = sql.substr(i, end - i);
  const auto is = [word](std::string_view keyword) {
    return word.size() == keyword.size() &&
           std::equal(word.begin(), word.end(), keyword.begin(),
                      [](char a, char b) {
                        return toupper(static_cast<unsigned char>(a)) == b;
                      });
  };
  return is("SET") || is("USE") || is("EXECUTE") || is("DROP") || is("CALL");
}

std::string value_shape(const std::vector<Value> &values, size_t from,
                        size_t n) {
  std::string out(n, '\0');
  for (size_t i = 0; i < n; i++) out[i] = value_kind(values[from + i]);
  return out;
}

bool same_shape(const std::string &shape, const std::vector<Value> &values,
                size_t from, size_t n) {
  if (shape.size() != n) return false;
  for (size_t i = 0; i < n; i++)
    if (shape[i] != value_kind(values[from + i])) return false;
  return true;
}

#ifndef NDEBUG
std::string environment(MYSQL_THD thd) {
  std::string out;
  std::array<char, 4096> mode{};
  void *value = mode.data();
  size_t length = mode.size() - 1;
  if (!mysql_service_mysql_system_variable_reader->get(
          thd, "SESSION", "mysql_server", "sql_mode", &value, &length))
    out.assign(static_cast<const char *>(value), length);
  out += '|';
  my_h_string schema = nullptr;
  if (!mysql_service_mysql_thd_attributes->get(thd, "schema", &schema) &&
      schema != nullptr) {
    std::array<char, 4 * 64 + 1> buf{};
    if (!mysql_service_mysql_string_converter->convert_to_buffer(
            schema, buf.data(), buf.size(), "utf8mb4"))
      out += buf.data();
    mysql_service_mysql_string_factory->destroy(schema);
  }
  return out;
}
#endif

void sql_error(SqlResultMsg *result, uint32_t sql_errno,
               const std::string &message) {
  *result = SqlResultMsg();
  result->kind = SqlResultKind::kError;
  result->sql_errno = sql_errno;
  result->sqlstate = "HY000";
  result->message = message;
}

void refusal_error(SqlRefusal why, const char *no_sql, SqlResultMsg *error) {
  error->sqlstate = "HY000";
  switch (why) {
    case SqlRefusal::kInterrupted:
      error->sql_errno = ER_QUERY_INTERRUPTED;
      error->sqlstate = "70100";
      error->message = "Query execution was interrupted";
      return;
    case SqlRefusal::kPreparing:
      error->sql_errno = ER_LANGUAGE_COMPONENT_INTERNAL;
      error->message = no_sql;
      return;
    case SqlRefusal::kRequestTooLarge:
      error->sql_errno = ER_LANGUAGE_COMPONENT_INTERNAL;
      error->message =
          "the SQL statements in progress in this session hold too much "
          "memory for this one (its text and parameter values)";
      return;
    case SqlRefusal::kNonFiniteParameter:
      error->sql_errno = ER_WRONG_ARGUMENTS;
      error->message =
          "a parameter is a number that is not finite (NaN or an infinity)";
      return;
    case SqlRefusal::kReplyTooLarge:
      error->sql_errno = ER_LANGUAGE_COMPONENT_INTERNAL;
      error->message = "the result is larger than MLE allows";
      return;
  }
}

SqlRunner::SqlRunner(MYSQL_THD thd, SqlBudget *budget, ZoneCache *zones)
    : m_thd(thd), m_budget(budget), m_zones(zones) {}

SqlRunner::~SqlRunner() {
  m_statements.clear();
  m_kept.clear();
}

SqlRunner::Statement *SqlRunner::find(uint64_t id) {
  const auto it = m_statements.find(id);
  return it == m_statements.end() ? nullptr : it->second.get();
}

void SqlRunner::close(uint64_t id) {
  if (const auto it = m_statements.find(id); it != m_statements.end())
    release(it);
}

void SqlRunner::release(
    std::map<uint64_t, std::unique_ptr<Statement>>::iterator it) {
  std::unique_ptr<Statement> s = std::move(it->second);
  m_statements.erase(it);
  const size_t most = sql_statement_cache();
  if (!s->keepable || s->mixed || s->changes_environment ||
      s->generation != m_generation || most == 0 || s->budget == nullptr)
    return;  // closed here
  // Parked: no id, no results for a worker; what the server still holds for
  // it stays counted until it runs again or is closed.
  s->discard();
  s->prepared = false;
  s->worker_has_columns = false;
  s->returns_rows = false;
  s->budget->statements--;
  s->open = false;
  m_kept.push_back(std::move(s));
  if (m_kept.size() > most) m_kept.erase(m_kept.begin(), m_kept.end() - most);
}

std::unique_ptr<SqlRunner::Statement> SqlRunner::take_kept(
    std::string_view sql, const std::string *shape) {
  for (auto it = m_kept.end(); it != m_kept.begin();) {
    --it;
    if ((*it)->sql != sql ||
        (shape != nullptr && !(*it)->shape.empty() && (*it)->shape != *shape))
      continue;
    std::unique_ptr<Statement> s = std::move(*it);
    m_kept.erase(it);
    s->recheck = shape == nullptr && !s->shape.empty();
    // A change of sql_mode or the schema that may_change_environment() did
    // not see.
    assert(s->prepared_in == environment(m_thd));
    return s;
  }
  return nullptr;
}

bool SqlRunner::note_shape(Statement &s, const std::vector<Value> &values,
                           size_t from, size_t n, SqlResultMsg *result) {
  if (!s.keepable) return false;
  if (s.recheck) {
    s.recheck = false;
    if (!same_shape(s.shape, values, from, n)) {
      if (prepare_text(s, s.sql)) {
        s.keepable = false;
        statement_error(s, result);
        return true;
      }
      s.shape.clear();
    }
  }
  if (s.shape.empty())
    s.shape = value_shape(values, from, n);
  else if (!s.mixed && !same_shape(s.shape, values, from, n))
    s.mixed = true;
  return false;
}

void SqlRunner::forget_kept() {
  m_kept.clear();
  m_generation++;
}

bool SqlRunner::prepare_text(Statement &s, std::string_view sql) {
  const mysql_cstring_with_length text{sql.data(), sql.size()};
  if (!mysql_service_mysql_stmt_execute->prepare(text, s.h)) return false;
  // Kept statements count in the server's max_prepared_stmt_count: at that
  // bound they go, and the statement is prepared once more.
  uint64_t err_no = 0;
  if (m_kept.empty() ||
      mysql_service_mysql_stmt_diagnostics->error_number(s.h, &err_no) ||
      err_no != ER_MAX_PREPARED_STMT_COUNT_REACHED)
    return true;
  m_kept.clear();
  if (mysql_service_mysql_stmt_execute->prepare(text, s.h)) return true;
  // The first attempt's error must not stay in the caller's diagnostics
  // area.
  clear_diagnostics(m_thd);
  return false;
}

void SqlRunner::send_home(uint64_t id) {
  const auto it = m_statements.find(id);
  if (it == m_statements.end()) return;
  if (it->second->prepared)
    it->second->discard();
  else
    release(it);
}

bool SqlRunner::over_budget(const Statement *except, SqlResultMsg *result) {
  const auto others = [&] {
    return m_budget->results_held - (except != nullptr ? except->held : 0);
  };
  // The results of kept statements go first.
  while (others() >= sql_call_results_max() && !m_kept.empty())
    m_kept.erase(m_kept.begin());
  if (others() < sql_call_results_max()) return false;
  sql_error(result, ER_LANGUAGE_COMPONENT_INTERNAL,
            "the results of the open statements hold too much memory "
            "(mle.sql_call_results_max): read or close them first");
  return true;
}

bool SqlRunner::too_many_statements(SqlResultMsg *result) {
  if (m_budget->statements < sql_statements_max()) return false;
  sql_error(result, ER_LANGUAGE_COMPONENT_INTERNAL,
            "too many open statements (mle.sql_statements_max)");
  return true;
}

void SqlRunner::count_results(Statement &s) {
  // What the server really holds for all results of the execution (rows,
  // metadata, overhead). A statement keeps its results until it is closed
  // or executed again, read or not; mysqld's memory for them is outside the
  // worker's limits, so the session has a budget for it. A server without
  // the attribute: not counted (each result is still bounded by
  // mle.sql_result_max).
  size_t now = 0;
#ifdef MYSQL_STMT_ATTR_RESULT_MEMORY
  if (!s.to_client &&
      mysql_service_mysql_stmt_attributes->get(
          s.h, cstr(MYSQL_STMT_ATTR_RESULT_MEMORY), &now))
    now = 0;
#endif
  if (s.budget == nullptr) return;
  s.budget->results_held += now - s.held;
  s.held = now;
}

void SqlRunner::clear_pending_error() {
  if (!m_pending) return;
  clear_diagnostics(m_thd);
  m_pending = false;
}

void SqlRunner::statement_error(Statement &s, SqlResultMsg *result) {
  uint64_t err_no = 0;
  mysql_cstring_with_length msg{"", 0}, state{"", 0};
  if (mysql_service_mysql_stmt_diagnostics->error_number(s.h, &err_no) ||
      mysql_service_mysql_stmt_diagnostics->error(s.h, &msg) ||
      mysql_service_mysql_stmt_diagnostics->sqlstate(s.h, &state) ||
      err_no == 0 || err_no > mle::wire::kMaxSqlErrno) {
    sql_error(result, ER_LANGUAGE_COMPONENT_INTERNAL,
              "the statement failed without diagnostics");
    return;
  }
  *result = SqlResultMsg();
  result->kind = SqlResultKind::kError;
  result->sql_errno = static_cast<uint32_t>(err_no);
  result->sqlstate.assign(state.str, state.length);
  if (result->sqlstate.size() != 5 || !mle::is_valid_sqlstate(result->sqlstate))
    result->sqlstate = "HY000";
  // The server's message can quote column bytes.
  result->message.assign(msg.str, msg.length);
  repair_utf8(&result->message);
  // The error is in the caller's diagnostics area now.
  m_pending = true;
  m_pending_id = m_error_id;
}

void SqlRunner::handle(const mle::SqlMsg &request, SqlResultMsg *result,
                       mle::DirectReply *direct, uint64_t error_id) {
  // The worker sent another message: it went on after an error it got, so
  // that error must not stay in the caller's diagnostics area.
  clear_pending_error();
  struct Scope {
    mle::DirectReply **slot;
    ~Scope() { *slot = nullptr; }
  } scope{&m_direct};
  m_direct = direct;
  m_error_id = error_id;
  const uint64_t id = request.stmt_id;
  Statement *const s = find(id);

  // Rule 1: CLOSE closes, whatever the state. Rule 2: an action that is not
  // allowed in the id's state gets an ERROR and changes nothing.
  const auto not_allowed = [&](const char *why) {
    sql_error(result, ER_LANGUAGE_COMPONENT_INTERNAL, why);
    if (request.action == SqlAction::kExecuteMany) result->failed_row = 0;
  };
  switch (request.action) {
    case SqlAction::kClose:
      close(id);
      *result = SqlResultMsg();
      result->kind = SqlResultKind::kOk;
      return;
    case SqlAction::kExecute:
      if (s != nullptr) return not_allowed("the statement id is in use");
      execute_text(request, result);
      break;
    case SqlAction::kPrepare:
      if (s != nullptr) return not_allowed("the statement id is in use");
      prepare(request, result);
      break;
    case SqlAction::kExecutePrepared:
      if (s == nullptr || !s->prepared)
        return not_allowed("no prepared statement with this id");
      execute_prepared(request, *s, result);
      break;
    case SqlAction::kExecuteMany:
      if (s == nullptr || !s->prepared)
        return not_allowed("no prepared statement with this id");
      execute_many(request, *s, result);
      break;
    case SqlAction::kFetch:
      if (s == nullptr || s->state != Statement::State::kRows)
        return not_allowed("no rows to fetch for this statement id");
      batch(id, *s,
            request.max_rows != 0 ? request.max_rows : sql_chunk_rows(), 0,
            result);
      break;
    case SqlAction::kNextResult:
      // Nothing to move to: END, and the id stays as it is.
      if (s == nullptr || s->state == Statement::State::kIdle) {
        *result = SqlResultMsg();
        result->kind = SqlResultKind::kEnd;
        return;
      }
      next_result(request, *s, result);
      break;
  }

  // Rule 3: an ERROR to an allowed action, whatever its reason, sends the id
  // home. (The statement may be closed by now: only the id is used.)
  const bool written = direct != nullptr && direct->length > 0;
  if (!written && result->kind == SqlResultKind::kError) {
    send_home(id);
    if (request.action == SqlAction::kExecuteMany &&
        result->failed_row == mle::wire::kNoRow)
      result->failed_row = 0;
  }
}

void SqlRunner::refused(SqlRefusal why, bool ran, SqlAction action,
                        uint64_t stmt_id, SqlResultMsg *error) {
  if (action == SqlAction::kClose) {
    close(stmt_id);
    return;
  }
  refusal_error(why, "SQL cannot run while a routine is loaded", error);
  // A reply that is replaced never reaches the worker: nor do the columns
  // it carried.
  if (ran)
    if (Statement *s = find(stmt_id)) s->worker_has_columns = false;
  // The reply is an ERROR: by rule 3 if the action ran or is allowed in the
  // id's state (the id goes home, its results are discarded), else by rule
  // 2 (nothing changes).
  switch (action) {
    case SqlAction::kExecute:
    case SqlAction::kPrepare:
      // Allowed only for an id that is CLOSED; an ERROR leaves it CLOSED,
      // also when the statement was opened meanwhile.
      if (ran) close(stmt_id);
      return;
    case SqlAction::kExecutePrepared:
    case SqlAction::kExecuteMany:
      if (const Statement *s = find(stmt_id); s != nullptr && s->prepared)
        send_home(stmt_id);
      return;
    case SqlAction::kFetch:
      if (const Statement *s = find(stmt_id);
          ran || (s != nullptr && s->state == Statement::State::kRows))
        send_home(stmt_id);
      return;
    case SqlAction::kNextResult:
      send_home(stmt_id);  // allowed in every state
      return;
    case SqlAction::kClose:
      return;
  }
}

// ------------------------------------------------------------- errors

void SqlRunner::call_succeeded() { clear_pending_error(); }

bool SqlRunner::propagates(const mle::HeldError &held) {
  // The error the server left in the diagnostics area is the one the ERROR
  // with this id was made from.
  if (m_pending && held.error_id == m_pending_id) return true;
  clear_pending_error();
  return false;
}

bool signal_error(MYSQL_THD thd, uint32_t sql_errno, const std::string &state,
                  const std::string &text) {
  // SIGNAL's rules: a 5-character SQLSTATE, an error number 1..65535. Class
  // 00 is no condition and class 01 a warning: neither fails a statement.
  if (state.size() != 5 || !mle::is_valid_sqlstate(state) ||
      state.compare(0, 2, "00") == 0 || state.compare(0, 2, "01") == 0 ||
      sql_errno < 1 || sql_errno > mle::wire::kMaxSqlErrno)
    return false;
  // The message as a hex literal: no quoting or escaping rules apply (also
  // under NO_BACKSLASH_ESCAPES), any bytes are safe in the statement text.
  // MESSAGE_TEXT takes 128 characters: a longer text is cut (whole UTF-8
  // characters) rather than losing the error's number to a failed SIGNAL.
  size_t length = 0;
  for (size_t chars = 0; length < text.size(); chars++) {
    if (chars == 128) break;
    length++;
    while (length < text.size() &&
           (static_cast<unsigned char>(text[length]) & 0xC0) == 0x80)
      length++;
  }
  static const char kHex[] = "0123456789ABCDEF";
  std::string message;
  for (unsigned char c : std::string_view(text).substr(0, length)) {
    message.push_back(kHex[c >> 4]);
    message.push_back(kHex[c & 15]);
  }
  const std::string statement =
      "SIGNAL SQLSTATE '" + state + "' SET MESSAGE_TEXT = " +
      (message.empty() ? std::string("''") : "_utf8mb4 X'" + message + "'") +
      ", MYSQL_ERRNO = " + std::to_string(sql_errno);
  bool raised = false;
  {
    my_h_statement h = new_statement(false, 500);
    if (h == nullptr) return false;
    if (mysql_service_mysql_stmt_execute_direct->execute(
            {statement.data(), statement.size()}, h)) {
      uint64_t err_no = 0;
      mysql_cstring_with_length msg{"", 0};
      (void)mysql_service_mysql_stmt_diagnostics->error_number(h, &err_no);
      (void)mysql_service_mysql_stmt_diagnostics->error(h, &msg);
      // The refusal of SQL in a function has the same number as the error
      // a routine got for its own statement: the message tells them apart.
      raised = err_no == sql_errno &&
               (err_no != ER_STMT_EXECUTION_NOT_ALLOWED_WITHIN_SP_OR_TRG_OR_UDF ||
                std::string_view(msg.str, msg.length) ==
                    std::string_view(text).substr(0, length));
    }
    // Closed while its error is in the diagnostics area.
    (void)mysql_service_mysql_stmt_factory->close(h);
  }
  // In a function SQL is not allowed, so SIGNAL is not either; or the
  // SIGNAL itself failed: the caller reports the error another way.
  if (!raised) clear_diagnostics(thd);
  return raised;  // if raised, the SIGNAL's error is in the diagnostics area
}

}  // namespace mle::component
