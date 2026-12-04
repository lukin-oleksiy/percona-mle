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
  @file component_mle/sql_results.cc

  SqlRunner (sql.h): result sets, rows and the replies that carry them.
*/

#include "component_mle/sql_internal.h"

namespace mle::component {

namespace {

/** A text of the result set's metadata, for a str field, into *out:
    repaired. */
void text_info(my_h_field f, const char *key, std::string *out) {
  const char *v = nullptr;
  if (mysql_service_mysql_stmt_resultset_metadata->field_info(f, key, &v) ||
      v == nullptr) {
    out->clear();
    return;
  }
  const std::string_view text(v);
  out->assign(text);
  // Names are ASCII as a rule: checked here, the full check only for others.
  if (!std::all_of(text.begin(), text.end(),
                   [](char c) { return static_cast<unsigned char>(c) < 0x80; }) &&
      !mle::is_valid_utf8(text))
    repair_utf8(out);
}

}  // namespace

// ------------------------------------------------------------- results

void SqlRunner::reply(uint64_t id, Statement &s, uint32_t max_rows,
                      uint64_t exec_us, SqlResultMsg *result) {
  *result = SqlResultMsg();
  uint32_t fields = 0;
  (void)mysql_service_mysql_stmt_resultset_metadata->field_count(s.h, &fields);
  if (s.to_client || fields == 0) {
    // A row count; or the server has sent every result of the execution to
    // the consumer of the statement that invoked the routine: one OK, and
    // the id goes home (§10.5).
    result->kind = SqlResultKind::kOk;
    result->exec_us = exec_us;
    (void)mysql_service_mysql_stmt_diagnostics->affected_rows(
        s.h, &result->affected_rows);
    (void)mysql_service_mysql_stmt_diagnostics->insert_id(s.h,
                                                          &result->insert_id);
    read_warnings(s.h, &result->warnings);
    if (!s.to_client) s.advance();
    if (!s.to_client && s.next_pending) {
      result->more_results = true;
      s.state = Statement::State::kNext;
    } else {
      send_home(id);  // may close s
    }
    return;
  }
  // §12: the host keeps the column limit; a worker may take more as a
  // violation.
  if (fields > mle::wire::kMaxColumns)
    return sql_error(result, ER_LANGUAGE_COMPONENT_INTERNAL,
                     "a result set of " + std::to_string(fields) +
                         " columns: MLE passes at most " +
                         std::to_string(mle::wire::kMaxColumns) +
                         " to routines");

  // A result set: its columns, then the first batch. A prepared id whose
  // set has exactly the columns sent last for the id sends none (§10.3).
  s.returns_rows = true;
  s.omit_columns = s.prepared && s.worker_has_columns && s.same_columns(fields);
  bool timestamps = false;
  if (s.omit_columns) {
    timestamps = std::find(s.readers.begin(), s.readers.end(),
                           Reader::kTimestamp) != s.readers.end();
    fields = 0;  // nothing to build
  } else {
    s.worker_has_columns = false;
    s.columns.clear();
    s.readers.clear();
    s.raw.clear();
    s.columns.reserve(fields);
    s.readers.reserve(fields);
  }
  for (uint32_t i = 0; i < fields; i++) {
    my_h_field f = nullptr;
    (void)mysql_service_mysql_stmt_resultset_metadata->fetch_field(s.h, i, &f);
    mle::Column &c = s.columns.emplace_back();
    text_info(f, "col_name", &c.name);
    text_info(f, "org_col_name", &c.org_name);
    text_info(f, "db_name", &c.schema);
    text_info(f, "table_name", &c.table);
    text_info(f, "org_table_name", &c.org_table);
    text_info(f, "charset_name", &c.charset);
    text_info(f, "collation_name", &c.collation);
    c.flags = number_info<uint>(f, "flags");
    const uint64_t type = number_info<uint64_t>(f, "type");
    const bool is_unsigned = number_info<bool>(f, "is_unsigned");
    const bool binary = c.charset == "binary";
    const auto raw_length = number_info<unsigned long>(f, "length");
    const auto length = static_cast<uint32_t>(raw_length);
    const uint32_t decimals = number_info<uint>(f, "decimals");
    c.type.is_unsigned = is_unsigned;
    c.type.type_name = sql_type_name(type);
    // As for a routine's parameters: text and bytes differ by the charset.
    if (binary) {
      if (c.type.type_name == "VARCHAR") c.type.type_name = "VARBINARY";
      if (c.type.type_name == "CHAR") c.type.type_name = "BINARY";
    } else if (c.type.type_name == "BLOB") {
      c.type.type_name = "TEXT";
    }
    Reader r;
    switch (type) {
      case MYSQL_SP_ARG_TYPE_NULL:
        r = Reader::kNull;
        c.type.tag = Tag::kNull;
        c.type.is_unsigned = false;
        break;
      case MYSQL_SP_ARG_TYPE_TINY:
      case MYSQL_SP_ARG_TYPE_SHORT:
      case MYSQL_SP_ARG_TYPE_INT24:
      case MYSQL_SP_ARG_TYPE_LONG:
      case MYSQL_SP_ARG_TYPE_YEAR:
      case MYSQL_SP_ARG_TYPE_BOOL:
        r = is_unsigned ? Reader::kUnsignedSmall : Reader::kSigned;
        c.type.tag = Tag::kI64;
        break;
      case MYSQL_SP_ARG_TYPE_LONGLONG:
        r = is_unsigned ? Reader::kUnsigned : Reader::kSigned;
        c.type.tag = is_unsigned ? Tag::kU64 : Tag::kI64;
        break;
      case MYSQL_SP_ARG_TYPE_BIT:
        r = Reader::kBit;
        c.type.tag = Tag::kU64;
        c.type.length = length;
        break;
      case MYSQL_SP_ARG_TYPE_FLOAT:
        r = Reader::kFloat;
        c.type.tag = Tag::kF32;
        break;
      case MYSQL_SP_ARG_TYPE_DOUBLE:
        r = Reader::kDouble;
        c.type.tag = Tag::kF64;
        break;
      case MYSQL_SP_ARG_TYPE_DECIMAL:
      case MYSQL_SP_ARG_TYPE_NEWDECIMAL:
        r = Reader::kDecimal;
        c.type.tag = Tag::kDecimal;
        c.type.scale = decimals;
        c.type.precision = decimal_precision(length, decimals, is_unsigned);
        break;
      case MYSQL_SP_ARG_TYPE_DATE:
      case MYSQL_SP_ARG_TYPE_NEWDATE:
        r = Reader::kDate;
        c.type.tag = Tag::kDate;
        break;
      case MYSQL_SP_ARG_TYPE_TIME:
      case MYSQL_SP_ARG_TYPE_TIME2:
        r = Reader::kTime;
        c.type.tag = Tag::kTime;
        c.type.scale = decimals <= 6 ? decimals : 0;
        break;
      case MYSQL_SP_ARG_TYPE_DATETIME:
      case MYSQL_SP_ARG_TYPE_DATETIME2:
        r = Reader::kDatetime;
        c.type.tag = Tag::kDatetime;
        c.type.scale = decimals <= 6 ? decimals : 0;
        break;
      case MYSQL_SP_ARG_TYPE_TIMESTAMP:
      case MYSQL_SP_ARG_TYPE_TIMESTAMP2:
        r = Reader::kTimestamp;
        c.type.tag = Tag::kTimestamp;
        c.type.scale = decimals <= 6 ? decimals : 0;
        timestamps = true;
        break;
      case MYSQL_SP_ARG_TYPE_JSON:
        r = Reader::kJson;
        c.type.tag = Tag::kJson;
        break;
      case MYSQL_SP_ARG_TYPE_VECTOR:
        r = Reader::kVector;
        c.type.tag = Tag::kVector;
        c.type.length = length / 4;
        break;
      default: {  // strings, BLOBs, ENUM, SET, GEOMETRY
        // ENUM and SET are text whatever their character set.
        const bool bytes = binary && type != MYSQL_SP_ARG_TYPE_ENUM &&
                           type != MYSQL_SP_ARG_TYPE_SET;
        r = bytes ? Reader::kBytes : Reader::kText;
        c.type.tag = bytes ? Tag::kBytes : Tag::kString;
        c.type.length = length;
        if (c.type.type_name.empty())
          c.type.type_name = bytes ? "VARBINARY" : "VARCHAR";
        break;
      }
    }
    s.readers.push_back(r);
    // Only a prepared id compares its next result's columns (same_columns).
    if (s.prepared)
      s.raw.push_back({type, raw_length, decimals, c.flags, is_unsigned});
  }
  s.state = Statement::State::kRows;
  s.columns_sent = false;
  s.pending = nullptr;
  s.all.clear();
  s.next = 0;
  s.total = mle::wire::kUnknownTotalRows;
  // The server gives a TIMESTAMP as local time in the session's zone.
  if (timestamps) {
    std::string name;
    const TimeZone *zone = m_zones->current(m_thd, &name);
    if (zone == nullptr)
      return sql_error(result, ER_LANGUAGE_COMPONENT_INTERNAL,
                       "cannot convert TIMESTAMP values: the session's time "
                       "zone '" + name + "' is not known to MLE");
    s.zone = *zone;
  }
  if (s.buffered) {
    // The server has all rows already: their handles give the count, which
    // lets a worker allocate the routine's array once.
    my_h_row row = nullptr;
    while (true) {
      if (mysql_service_mysql_stmt_result->fetch(s.h, &row))
        return statement_error(s, result);
      if (row == nullptr) break;
      s.all.push_back(row);
    }
    s.total = s.all.size();
  }
  // batch() may close (destroy) s: nothing touches it afterwards.
  batch(id, s, max_rows, exec_us, result);
}

bool SqlRunner::finish_result_set(uint64_t id, Statement &s) {
  s.advance();
  if (s.next_pending) {
    s.state = Statement::State::kNext;
    return true;
  }
  send_home(id);  // may close s
  return false;
}

namespace {

/** What reading a row needs. */
struct RowSource {
  const std::vector<Reader> &readers;
  TimeZone &zone;
  /** Set when a TIMESTAMP has no instant. */
  bool bad_timestamp = false;
};

mle::Temporal temporal_of(const mle_time &t) {
  mle::Temporal tm;
  tm.year = static_cast<uint16_t>(t.year);
  tm.month = static_cast<uint8_t>(t.month);
  tm.day = static_cast<uint8_t>(t.day);
  tm.hour = t.hour;
  tm.minute = static_cast<uint8_t>(t.minute);
  tm.second = static_cast<uint8_t>(t.second);
  tm.microsecond = static_cast<uint32_t>(t.second_part);
  tm.negative = t.neg;
  return tm;
}

uint64_t bit_value(std::string_view bytes) {
  uint64_t x = 0;  // big-endian bytes
  for (unsigned char c : bytes) x = (x << 8) | c;
  return x;
}

/** One row's values, each NULL or with exactly its column's tag; false on a
    getter failure or a TIMESTAMP without an instant. */
bool read_row(my_h_row row, RowSource &from, std::vector<Value> *out) {
  for (uint32_t i = 0; i < from.readers.size(); i++) {
    bool is_null = false;
    bool failed = false;
    Value v;
    switch (from.readers[i]) {
      case Reader::kNull:
        is_null = true;
        break;
      case Reader::kSigned: {
        int64_t x = 0;
        failed = mysql_service_mysql_stmt_get_integer->get(row, i, &x, &is_null);
        v = Value::i64(x);
        break;
      }
      case Reader::kUnsigned:
      case Reader::kUnsignedSmall: {
        uint64_t x = 0;
        failed = mysql_service_mysql_stmt_get_unsigned_integer->get(row, i, &x,
                                                                    &is_null);
        v = from.readers[i] == Reader::kUnsigned
                ? Value::u64(x)
                : Value::i64(static_cast<int64_t>(x));
        break;
      }
      case Reader::kFloat:
      case Reader::kDouble: {
        double x = 0;
        failed = mysql_service_mysql_stmt_get_double->get(row, i, &x, &is_null);
        v = from.readers[i] == Reader::kFloat
                ? Value::f32(static_cast<float>(x))
                : Value::f64(x);
        break;
      }
      case Reader::kDate:
      case Reader::kTime:
      case Reader::kDatetime:
      case Reader::kTimestamp: {
        mle_time t{};
        failed = mysql_service_mysql_stmt_get_time->get(row, i, &t, &is_null);
        if (failed || is_null) break;
        const mle::Temporal tm = temporal_of(t);
        if (from.readers[i] == Reader::kTimestamp) {
          int64_t at = 0;
          if (!from.zone.instant(tm, &at)) {
            from.bad_timestamp = true;
            return false;
          }
          v = Value::timestamp(at);
        } else {
          v = Value::temporal(from.readers[i] == Reader::kDate   ? Tag::kDate
                              : from.readers[i] == Reader::kTime ? Tag::kTime
                                                                 : Tag::kDatetime,
                              tm);
        }
        break;
      }
      default: {
        mysql_cstring_with_length s{nullptr, 0};
        failed = mysql_service_mysql_stmt_get_string->get(row, i, &s, &is_null);
        if (failed || is_null) break;
        if (from.readers[i] == Reader::kVector) {
          std::vector<float> f(s.length / sizeof(float));
          memcpy(f.data(), s.str, f.size() * sizeof(float));
          v = Value::vector(std::move(f));
          break;
        }
        std::string text(s.str, s.length);
        switch (from.readers[i]) {
          case Reader::kDecimal:
            v = Value::decimal(std::move(text));
            break;
          case Reader::kJson:
            v = Value::json(std::move(text));
            break;
          case Reader::kBytes:
            v = Value::bytes(std::move(text));
            break;
          case Reader::kBit:
            v = Value::u64(bit_value(text));
            break;
          default:
            v = Value::string(std::move(text));
        }
      }
    }
    if (failed) return false;
    out->push_back(is_null ? Value::null() : std::move(v));
  }
  return true;
}

/** One row, written as read_row's Values would be encoded (Writer::value),
    without them; false as read_row. The caller checks w->overflow(). */
bool write_row(my_h_row row, RowSource &from, mle::Writer *w) {
  for (uint32_t i = 0; i < from.readers.size(); i++) {
    bool is_null = false;
    bool failed = false;
    switch (from.readers[i]) {
      case Reader::kNull:
        is_null = true;
        break;
      case Reader::kSigned: {
        int64_t x = 0;
        failed = mysql_service_mysql_stmt_get_integer->get(row, i, &x, &is_null);
        if (!failed && !is_null) w->i64_value(x);
        break;
      }
      case Reader::kUnsigned:
      case Reader::kUnsignedSmall: {
        uint64_t x = 0;
        failed = mysql_service_mysql_stmt_get_unsigned_integer->get(row, i, &x,
                                                                    &is_null);
        if (failed || is_null) break;
        if (from.readers[i] == Reader::kUnsigned)
          w->u64_value(x);
        else
          w->i64_value(static_cast<int64_t>(x));
        break;
      }
      case Reader::kFloat:
      case Reader::kDouble: {
        double x = 0;
        failed = mysql_service_mysql_stmt_get_double->get(row, i, &x, &is_null);
        if (failed || is_null) break;
        if (from.readers[i] == Reader::kFloat)
          w->f32_value(static_cast<float>(x));
        else
          w->f64_value(x);
        break;
      }
      case Reader::kDate:
      case Reader::kTime:
      case Reader::kDatetime:
      case Reader::kTimestamp: {
        mle_time t{};
        failed = mysql_service_mysql_stmt_get_time->get(row, i, &t, &is_null);
        if (failed || is_null) break;
        const mle::Temporal tm = temporal_of(t);
        if (from.readers[i] == Reader::kTimestamp) {
          int64_t at = 0;
          if (!from.zone.instant(tm, &at)) {
            from.bad_timestamp = true;
            return false;
          }
          w->timestamp_value(at);
        } else {
          w->temporal_value(from.readers[i] == Reader::kDate   ? Tag::kDate
                            : from.readers[i] == Reader::kTime ? Tag::kTime
                                                               : Tag::kDatetime,
                            tm);
        }
        break;
      }
      default: {
        mysql_cstring_with_length s{nullptr, 0};
        failed = mysql_service_mysql_stmt_get_string->get(row, i, &s, &is_null);
        if (failed || is_null) break;
        const std::string_view text(s.str, s.length);
        switch (from.readers[i]) {
          case Reader::kVector:
            // The server's bytes, once, into the arena.
            w->vector_value(s.str,
                            static_cast<uint32_t>(s.length / sizeof(float)));
            break;
          case Reader::kDecimal:
            w->text_value(Tag::kDecimal, text);
            break;
          case Reader::kJson:
            w->text_value(Tag::kJson, text);
            break;
          case Reader::kBytes:
            w->text_value(Tag::kBytes, text);
            break;
          case Reader::kBit:
            w->u64_value(bit_value(text));
            break;
          default:
            w->text_value(Tag::kString, text);
        }
      }
    }
    if (failed) return false;
    if (is_null) w->null_value();
  }
  return true;
}

}  // namespace

void SqlRunner::batch(uint64_t id, Statement &s, uint32_t max_rows,
                      uint64_t exec_us, SqlResultMsg *result) {
  Batch b;
  b.max_rows = std::max<uint32_t>(max_rows, 1);
  b.exec_us = exec_us;
  b.first = !s.columns_sent;
  // The set's columns go with its first batch, unless the worker has them.
  b.columns = b.first && !s.omit_columns;
  // The statement has run (no cursor), so its warnings are final: they go
  // with the set's first batch, so that a worker has them before it reads
  // all rows, and with its last, which carries the complete list.
  read_warnings(s.h, &b.warnings);
  const auto row_error = [&] {
    if (b.bad_timestamp)
      return sql_error(result, ER_LANGUAGE_COMPONENT_INTERNAL,
                       "a TIMESTAMP value of the result cannot be converted "
                       "from the session's time zone");
    statement_error(s, result);
  };
  if (m_direct != nullptr) {
    switch (write_rows(id, s, b)) {
      case Direct::kWritten:
        // An ERROR instead (nothing was written): the room kept was short,
        // and the columns did not go either.
        if (m_direct->length == 0) {
          if (Statement *left = find(id)) left->worker_has_columns = false;
          sql_error(result, ER_LANGUAGE_COMPONENT_INTERNAL,
                    "an SQL result did not fit the room kept for it");
        }
        return;
      case Direct::kError:
        return row_error();
      case Direct::kNotHere:
        break;
    }
  }
  // One row, as Values: a batch of one row may be larger than the arena
  // (the message then goes in several chunks).
  *result = SqlResultMsg();
  result->kind = SqlResultKind::kRows;
  result->exec_us = exec_us;
  if (b.columns)
    result->columns = s.columns;
  else
    result->ncolumns = static_cast<uint32_t>(s.columns.size());
  result->total_rows = s.total;
  my_h_row row = s.pending;
  s.pending = nullptr;
  if (row == nullptr && s.next_row(&row)) return statement_error(s, result);
  bool more = false;
  if (row != nullptr) {
    RowSource from{s.readers, s.zone};
    if (!read_row(row, from, &result->rows)) {
      b.bad_timestamp = from.bad_timestamp;
      return row_error();
    }
    m_zones->learn(s.zone);
    // Whether another row follows; the server keeps this one until then.
    my_h_row next = nullptr;
    if (s.next_row(&next)) return statement_error(s, result);
    s.pending = next;
    more = next != nullptr;
  }
  s.columns_sent = true;
  if (b.columns) s.worker_has_columns = s.prepared;
  if (more) {
    result->more = true;
    if (s.buffered && b.first) result->warnings = std::move(b.warnings);
    return;
  }
  result->warnings = std::move(b.warnings);
  result->more_results = finish_result_set(id, s);
}

SqlRunner::Direct SqlRunner::write_rows(uint64_t id, Statement &s, Batch &b) {
  // Room for the warnings at the end of the batch is kept from the start.
  size_t tail = 1 + 1 + 4 + 8;
  for (const mle::Warning &x : b.warnings)
    tail += 4 + 4 + 4 + x.message.size();
  if (tail >= m_direct->capacity) return Direct::kNotHere;

  m_direct->posts_at_start = *m_direct->posts;
  mle::Writer w(m_direct->data, m_direct->capacity - tail);
  static const std::vector<mle::Column> kNoColumns;
  const size_t count_at =
      mle::put_rows_head(w, b.columns ? s.columns : kNoColumns, s.total);
  if (w.overflow()) return Direct::kNotHere;
  uint32_t rows = 0;
  bool more = false;
  RowSource from{s.readers, s.zone};
  while (true) {
    my_h_row row = s.pending;
    s.pending = nullptr;
    if (row == nullptr) {
      if (s.next_row(&row)) return Direct::kError;
      if (row == nullptr) break;
    }
    if (rows >= b.max_rows) {
      s.pending = row;
      more = true;
      break;
    }
    const size_t at = w.position();
    if (!write_row(row, from, &w)) {
      b.bad_timestamp = from.bad_timestamp;
      return Direct::kError;
    }
    if (w.overflow()) {
      w.set_position(at);
      s.pending = row;
      // The first row does not fit the arena with the head and the tail:
      // it goes alone, as Values.
      if (rows == 0) return Direct::kNotHere;
      more = true;
      break;
    }
    rows++;
  }
  w.patch_u32(count_at, rows);
  const bool with_warnings = !more || (s.buffered && b.first);
  m_zones->learn(s.zone);
  s.columns_sent = true;
  if (b.columns) s.worker_has_columns = s.prepared;
  // The set is complete: whether another result follows. This may close
  // (destroy) s.
  const bool more_results = !more && finish_result_set(id, s);
  w.set_capacity(m_direct->capacity);  // the tail's room
  static const std::vector<mle::Warning> kNone;
  mle::put_rows_tail(w, more, more_results, with_warnings ? b.warnings : kNone,
                     b.exec_us);
  if (w.overflow()) return Direct::kWritten;  // nothing written: the caller's error
  m_direct->length = w.position();
  m_direct->rows = rows;
  return Direct::kWritten;
}

}  // namespace mle::component
