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

// The V8 worker's values (worker/v8/values.cc): DECIMAL text within MySQL's limits, TIME text,
// time zones, arguments to JavaScript and results back by Oracle's rules (as the JVM worker's
// JsOracle), the domains of docs/protocol.md §7.2 of what guest code gives, text that is not
// well-formed, the checks of §1 on the host's values (lengths and tags: protocol failures; domains:
// not checked) and Oracle's Invalid Date for zero dates. In an isolate of the distribution's V8.

#include <gtest/gtest.h>
#include <libplatform/libplatform.h>
#include <v8.h>

#include <array>
#include <cmath>
#include <cstring>
#include <memory>
#include <optional>
#include <vector>

#include "worker/v8/values.h"
#include "worker/v8/worker.h"

/** What ends the worker (worker/common/mailbox.cc) is an exception here, so that a test can see it. */
struct ProtocolFailure {
  std::string what;
};
void mle::common::protocol_failure(std::string_view what) { throw ProtocolFailure{std::string(what)}; }

namespace {

using mle::v8w::ConversionError;
using mle::v8w::decimal_text;
using mle::v8w::Options;
using mle::v8w::ParamType;
using mle::v8w::parse_time;
using mle::v8w::Reader;
using mle::v8w::Values;
using mle::v8w::Writer;
namespace w = mle::wire;

class V8Values : public ::testing::Test {
 protected:
  static void SetUpTestSuite() {
    s_platform = v8::platform::NewDefaultPlatform(1).release();
    v8::V8::InitializeICU();
    v8::V8::InitializePlatform(s_platform);
    v8::V8::Initialize();
  }

  void SetUp() override {
    m_allocator.reset(v8::ArrayBuffer::Allocator::NewDefaultAllocator());
    v8::Isolate::CreateParams p;
    p.array_buffer_allocator = m_allocator.get();
    m_iso = v8::Isolate::New(p);
    m_iso->Enter();
    m_scope.emplace(m_iso);
    m_ctx = v8::Context::New(m_iso);
    m_ctx->Enter();
    ASSERT_TRUE(m_opt.set_zone("Europe/Kyiv"));
    m_values = std::make_unique<Values>(m_iso, m_ctx, &m_opt);
  }

  void TearDown() override {
    m_values.reset();
    m_ctx->Exit();
    m_scope.reset();
    m_iso->Exit();
    m_iso->Dispose();
  }

  v8::Local<v8::Value> js(const char *src) {
    return v8::Script::Compile(m_ctx, v8::String::NewFromUtf8(m_iso, src).ToLocalChecked())
        .ToLocalChecked()
        ->Run(m_ctx)
        .ToLocalChecked();
  }
  std::string str(v8::Local<v8::Value> v) { return m_values->str(v); }

  /** v written as type t, then read back as a column. */
  std::string round_trip(const char *src, ParamType t) {
    std::array<std::byte, 4096> buf{};
    Writer wr(buf);
    m_values->write_as(wr, js(src), t);
    Reader r(std::span<const std::byte>(buf.data(), wr.size()), 0);
    const v8::Local<v8::Value> back = m_values->column(r, t);
    r.finish();
    return str(back);
  }

  /** The bytes of a value written as type t. */
  std::vector<std::byte> written(const char *src, ParamType t) {
    std::array<std::byte, 4096> buf{};
    Writer wr(buf);
    m_values->write_as(wr, js(src), t);
    return {buf.begin(), buf.begin() + wr.size()};
  }

  template <class... T>
  static std::vector<std::byte> bytes(T... b) {
    return {static_cast<std::byte>(b)...};
  }
  /** A message of a tag and a str. */
  static std::vector<std::byte> text_value(w::Tag tag, std::string_view text) {
    std::vector<std::byte> out(5 + text.size());
    Writer wr(out);
    EXPECT_TRUE(wr.put(static_cast<uint8_t>(tag)) && wr.str(text));
    return out;
  }

  static ParamType type(w::Tag tag, const char *name = "", bool is_unsigned = false) {
    ParamType t;
    t.tag = tag;
    t.type_name = name;
    t.is_unsigned = is_unsigned;
    return t;
  }

  static inline v8::Platform *s_platform = nullptr;
  std::unique_ptr<v8::ArrayBuffer::Allocator> m_allocator;
  v8::Isolate *m_iso = nullptr;
  std::optional<v8::HandleScope> m_scope;
  v8::Local<v8::Context> m_ctx;
  Options m_opt;
  std::unique_ptr<Values> m_values;
};

TEST_F(V8Values, DecimalText) {
  EXPECT_EQ(decimal_text("1e21", "DECIMAL").value(), "1000000000000000000000");
  EXPECT_EQ(decimal_text(" -0.50 ", "DECIMAL").value(), "-0.50");
  EXPECT_EQ(decimal_text("-0.0", "DECIMAL").value(), "0.0");
  EXPECT_EQ(decimal_text("1.5e-40", "DECIMAL").value(), "0");
  // more than 30 digits after the point: rounded half up
  EXPECT_EQ(decimal_text("0.1234567890123456789012345678905", "DECIMAL").value(),
            "0.123456789012345678901234567891");
  EXPECT_FALSE(decimal_text("12abc", "DECIMAL").has_value());
  EXPECT_FALSE(decimal_text("0x10", "DECIMAL").has_value());
  EXPECT_THROW(decimal_text("1e70", "DECIMAL(10,2)"), ConversionError);
}

TEST_F(V8Values, TimeText) {
  auto t = parse_time("-838:59:59.000000");
  ASSERT_TRUE(t.has_value());
  EXPECT_TRUE(t->negative);
  EXPECT_EQ(t->hour, 838u);
  EXPECT_EQ(mle::v8w::time_text(*parse_time("1:02:03.5")), "01:02:03.500000");
  EXPECT_FALSE(parse_time("10:60:00").has_value());
  EXPECT_FALSE(parse_time("10:00").has_value());
  EXPECT_FALSE(parse_time("12345:00:00").has_value());
}

TEST_F(V8Values, Zones) {
  Options o;
  EXPECT_TRUE(o.set_zone("+05:30"));
  EXPECT_EQ(o.epoch_ms(1970, 1, 1, 5, 30, 0, 0), 0);
  EXPECT_FALSE(o.set_zone("Mars/Olympus"));
  // offsets from -13:59 to +14:00, in the form +hh:mm only
  EXPECT_TRUE(o.set_zone("+14:00"));
  EXPECT_TRUE(o.set_zone("-13:59"));
  EXPECT_EQ(o.epoch_ms(1970, 1, 1, 0, 0, 0, 0), (13 * 60 + 59) * 60000.0);
  for (const char *bad : {"+14:01", "-14:00", "+5:30", "+05:60", "+0530", "+05:30x", "SYSTEM", ""})
    EXPECT_FALSE(o.set_zone(bad)) << bad;
  EXPECT_TRUE(o.set_zone("Europe/Kyiv"));
  // a local time in the spring gap moves forward (Java's atZone): 03:30 -> 04:30 EEST
  const double gap = o.epoch_ms(2026, 3, 29, 3, 30, 0, 0);
  int y;
  unsigned mo, d, h, mi, s, us;
  o.local(gap, &y, &mo, &d, &h, &mi, &s, &us);
  EXPECT_EQ(h, 4u);
  EXPECT_EQ(mi, 30u);
}

TEST_F(V8Values, ZoneIntervals) {
  // The cached offset interval (Appendix A) gives what a lookup of every value gives: local times
  // and instants every 10 minutes through 2026 in Kyiv, Lord Howe (a 30-minute shift) and a
  // fixed offset, each against an Options that has looked nothing up.
  for (const char *zone : {"Europe/Kyiv", "Australia/Lord_Howe", "+05:30"}) {
    Options cached;
    ASSERT_TRUE(cached.set_zone(zone));
    int differ = 0;
    constexpr int64_t kSteps = 366 * 24 * 6;
    // Forward through the year, then back, then by large strides.
    for (int64_t step = 0; step < 3 * kSteps; step++) {
      const int64_t minute = 10 * (step < kSteps ? step : step < 2 * kSteps ? 2 * kSteps - 1 - step : step * 7919 % kSteps);
      Options fresh;
      ASSERT_TRUE(fresh.set_zone(zone));
      const int64_t hour = minute / 60;
      const auto mi = static_cast<unsigned>(minute % 60);
      if (cached.epoch_ms(2026, 1, 1, hour, mi, 0, 0) != fresh.epoch_ms(2026, 1, 1, hour, mi, 0, 0)) differ++;
      const double ms = 1767225600000.0 + double(minute) * 60000;
      std::array<unsigned, 7> a{}, b{};
      int ya, yb;
      Options fresh2;
      ASSERT_TRUE(fresh2.set_zone(zone));
      cached.local(ms, &ya, &a[0], &a[1], &a[2], &a[3], &a[4], &a[5]);
      fresh2.local(ms, &yb, &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]);
      if (ya != yb || a != b) differ++;
    }
    EXPECT_EQ(differ, 0) << zone;
  }
  // The repeated hour after a cached summer time: its first occurrence (EEST); the hour after it
  // in winter time. Kyiv: 2026-10-25 04:00 EEST becomes 03:00 EET.
  Options o;
  ASSERT_TRUE(o.set_zone("Europe/Kyiv"));
  EXPECT_EQ(o.epoch_ms(2026, 10, 25, 2, 30, 0, 0), 1792884600000.0);       // 23:30 UTC, +3
  EXPECT_EQ(o.epoch_ms(2026, 10, 25, 3, 30, 0, 0), 1792888200000.0);       // 00:30 UTC, +3 (first)
  EXPECT_EQ(o.epoch_ms(2026, 10, 25, 4, 30, 0, 0), 1792895400000.0);       // 02:30 UTC, +2
  EXPECT_EQ(o.epoch_ms(2026, 10, 25, 3, 30, 0, 0), 1792888200000.0);       // after winter: still the first
  // Without OPTIONS: +00:00.
  Options none;
  EXPECT_EQ(none.epoch_ms(2026, 1, 1, 0, 0, 0, 0), 1767225600000.0);
}

TEST_F(V8Values, EarlyYears) {
  // Years 0 to 99 keep their value (B.4: not 1900 to 1999), as arguments and back.
  m_opt.set_zone("+00:00");
  for (const uint16_t year : {uint16_t{0}, uint16_t{1}, uint16_t{50}, uint16_t{99}, uint16_t{100}}) {
    std::array<std::byte, 64> buf{};
    Writer wr(buf);
    mle::v8w::write_temporal(wr, mle::v8w::Temporal{w::Tag::kDate, year, 3, 4, 0, 0, 0, 0, false});
    Reader r(std::span<const std::byte>(buf.data(), wr.size()), 0);
    v8::Local<v8::Value> d = m_values->argument(r, type(w::Tag::kDate, "DATE"));
    const v8::Local<v8::Value> got =
        js("(d) => d.getUTCFullYear()").As<v8::Function>()->Call(m_ctx, v8::Undefined(m_iso), 1, &d).ToLocalChecked();
    EXPECT_EQ(got.As<v8::Number>()->Value(), year);
    std::array<std::byte, 64> back{};
    Writer bw(back);
    m_values->write_as(bw, d, type(w::Tag::kDate, "DATE"));
    Reader br(std::span<const std::byte>(back.data(), bw.size()), 0);
    br.get<uint8_t>();
    EXPECT_EQ(mle::v8w::read_temporal(br, w::Tag::kDate).year, year);
  }
  // A Date for DATE: rounded to the nearest second, then its local date (23:59:59.5 is the next day).
  std::array<std::byte, 64> buf{};
  Writer wr(buf);
  m_values->write_as(wr, js("new Date(Date.UTC(2024, 0, 1, 23, 59, 59, 500))"), type(w::Tag::kDate, "DATE"));
  Reader r(std::span<const std::byte>(buf.data(), wr.size()), 0);
  r.get<uint8_t>();
  EXPECT_EQ(mle::v8w::read_temporal(r, w::Tag::kDate).day, 2);
}

TEST_F(V8Values, Integers) {
  // BIGINT within 2^53: a number; beyond: a string (UNSAFE_STRING) or a BigInt (UNSAFE_BIGINT)
  EXPECT_EQ(round_trip("9007199254740991", type(w::Tag::kI64, "BIGINT")), "9007199254740991");
  EXPECT_EQ(round_trip("9007199254740993n", type(w::Tag::kI64, "BIGINT")), "9007199254740993");
  EXPECT_EQ(round_trip("2.5", type(w::Tag::kI64, "INT")), "3");     // Math.round
  EXPECT_EQ(round_trip("'  42 '", type(w::Tag::kI64, "INT")), "42");
  EXPECT_EQ(round_trip("true", type(w::Tag::kI64, "TINYINT")), "1");
  EXPECT_THROW(round_trip("128", type(w::Tag::kI64, "TINYINT")), ConversionError);
  EXPECT_THROW(round_trip("-1", type(w::Tag::kU64, "INT", true)), ConversionError);
  EXPECT_THROW(round_trip("'abc'", type(w::Tag::kI64, "INT")), ConversionError);
  EXPECT_THROW(round_trip("NaN", type(w::Tag::kI64, "INT")), ConversionError);
  m_opt.integer_type = mle::v8w::IntegerType::kUnsafeBigint;
  std::array<std::byte, 16> buf{};
  Writer wr(buf);
  ASSERT_TRUE(wr.put(uint8_t(w::Tag::kI64)) && wr.put(int64_t{1} << 60));
  Reader r(std::span<const std::byte>(buf.data(), wr.size()), 0);
  EXPECT_TRUE(m_values->column(r, type(w::Tag::kI64, "BIGINT"))->IsBigInt());
}

TEST_F(V8Values, Others) {
  EXPECT_EQ(round_trip("({a: [1, 'b']})", type(w::Tag::kJson)), "[object Object]");
  EXPECT_THROW(round_trip("42", type(w::Tag::kJson)), ConversionError);       // not a JSON document
  EXPECT_THROW(round_trip("'{bad'", type(w::Tag::kJson)), ConversionError);   // not JSON text
  EXPECT_EQ(round_trip("new Set(['a', 'b'])", type(w::Tag::kString, "SET")), "a,b");
  EXPECT_EQ(round_trip("new Set(['a', Symbol('b')])", type(w::Tag::kString, "SET")), "a,Symbol(b)");
  EXPECT_EQ(round_trip("new Float32Array([1, 2.5])", type(w::Tag::kVector)), "1,2.5");
  EXPECT_EQ(round_trip("[3, 4]", type(w::Tag::kVector)), "3,4");
  EXPECT_EQ(round_trip("new Uint8Array([104, 105])", type(w::Tag::kBytes)), "104,105");
  EXPECT_THROW(round_trip("'text'", type(w::Tag::kBytes)), ConversionError);
  EXPECT_EQ(round_trip("'-01:02:03'", type(w::Tag::kTime)), "-01:02:03");
  EXPECT_THROW(round_trip("'839:00:00'", type(w::Tag::kTime)), ConversionError);
  EXPECT_THROW(round_trip("Infinity", type(w::Tag::kF64)), ConversionError);
  EXPECT_EQ(round_trip("'1.5e3'", type(w::Tag::kF64)), "1500");
  EXPECT_EQ(round_trip("1e21", type(w::Tag::kDecimal, "DECIMAL")), "1000000000000000000000");
}

TEST_F(V8Values, OracleRules) {
  using mle::v8w::GuestThrew;
  const auto message = [this](const char *src, ParamType t) {
    try {
      written(src, t);
    } catch (const ConversionError &e) {
      return e.message;
    }
    return std::string("converted");
  };
  // Math.round: a half towards +Infinity, for a Number and for a string's number.
  for (const auto &[src, want] : {std::pair{"-2.5", "-2"}, {"2.5", "3"}, {"0.49999999999999994", "0"}, {"'-2.5'", "-2"},
                                  {"'-2.51'", "-3"}, {"'2.5'", "3"}, {"'-0.5'", "0"}})
    EXPECT_EQ(round_trip(src, type(w::Tag::kI64, "INT")), want) << src;
  // A Number below 2^64 is a BIGINT UNSIGNED; 2^64 is out of range.
  EXPECT_EQ(round_trip("1.8446744073709550e19", type(w::Tag::kU64, "BIGINT", true)), "18446744073709549568");
  EXPECT_EQ(message("2 ** 64", type(w::Tag::kU64, "BIGINT", true)),
            "Cannot convert value '18446744073709552000' to BIGINT UNSIGNED from MLE");
  // A BigInt as DOUBLE is cast; strings are decimal notation only.
  EXPECT_EQ(round_trip("2n ** 70n", type(w::Tag::kF64)), "1.1805916207174113e+21");
  EXPECT_THROW(written("10n ** 400n", type(w::Tag::kF64)), ConversionError);
  for (const char *bad : {"'1.5f'", "'2d'", "'0x10'", "'0x1p3'", "''", "'Infinity'"})
    EXPECT_THROW(written(bad, type(w::Tag::kF64)), ConversionError) << bad;
  // A symbol is String(symbol) as text and in messages.
  EXPECT_EQ(round_trip("Symbol('x')", type(w::Tag::kString, "TEXT")), "Symbol(x)");
  EXPECT_EQ(round_trip("Symbol()", type(w::Tag::kString, "TEXT")), "Symbol()");
  EXPECT_EQ(message("Symbol('x')", type(w::Tag::kI64, "BIGINT")), "Cannot convert value 'Symbol(x)' to BIGINT from MLE");
  // JSON by Oracle's JavaScript-to-JSON table.
  for (const char *none : {"({toJSON() {}})", "Symbol('x')", "(function () {})", "5", "true", "5n", "new Date(0)", "'{bad'"})
    EXPECT_THROW(written(none, type(w::Tag::kJson)), ConversionError) << none;
  const auto json = [this](const char *src) {
    const std::vector<std::byte> b = written(src, type(w::Tag::kJson));
    return std::string(reinterpret_cast<const char *>(b.data()) + 5, b.size() - 5);
  };
  EXPECT_EQ(json("new Set([1])"), "{}");
  EXPECT_EQ(json("({toJSON() { return '{\"a\": 1}' }})"), "{\"a\":1}");
  EXPECT_EQ(json("[Symbol('x'), 1]"), "[null,1]");
  EXPECT_EQ(json("({a: Symbol('x'), b: 1})"), "{\"b\":1}");
  EXPECT_EQ(json("'null'"), "null");
  // What guest code throws stays pending: GuestThrew.
  for (const auto &[src, t] : {std::pair{"({toJSON() { throw 1 }})", type(w::Tag::kJson)}, {"({a: 1n})", type(w::Tag::kJson)},
                               {"({toString() { throw 1 }})", type(w::Tag::kString, "TEXT")},
                               {"({toString() { throw 1 }})", type(w::Tag::kTime, "TIME")},
                               {"[{valueOf() { throw 1 }}]", type(w::Tag::kVector)}}) {
    v8::TryCatch tc(m_iso);
    EXPECT_THROW(written(src, t), GuestThrew) << src;
    EXPECT_TRUE(tc.HasCaught()) << src;
  }
  {
    v8::TryCatch tc(m_iso);
    std::array<std::byte, 64> buf{};
    Writer wr(buf);
    EXPECT_THROW(m_values->write_param(wr, js("({toJSON() { throw new Error('mine') }})")), GuestThrew);
    EXPECT_EQ(str(tc.Exception()), "Error: mine");
  }
  // A zero TIME has no sign.
  EXPECT_FALSE(parse_time("-00:00:00")->negative);
  EXPECT_TRUE(parse_time("-00:00:00.000001")->negative);
  // The GraalJS worker's messages.
  EXPECT_EQ(message("new Date(Date.UTC(10000, 0, 2))", type(w::Tag::kDatetime, "DATETIME")),
            "the year 10000 is out of range (0 to 9999)");
  EXPECT_EQ(message("new Date(Date.UTC(-5, 0, 2))", type(w::Tag::kDate, "DATE")), "the year -5 is out of range (0 to 9999)");
  EXPECT_EQ(message("new Date(Date.UTC(275000, 0, 2))", type(w::Tag::kDate, "DATE")),
            "the year 275000 is out of range (0 to 9999)");
  EXPECT_EQ(message("new Date(-1)", type(w::Tag::kTimestamp, "TIMESTAMP")),
            "TIMESTAMP value out of range: 1969-12-31T23:59:59.999Z");
  EXPECT_EQ(message("new Date(Date.UTC(10000, 0, 1))", type(w::Tag::kTimestamp, "TIMESTAMP")),
            "TIMESTAMP value out of range: +10000-01-01T00:00:00Z");
  EXPECT_EQ(message("1e101", type(w::Tag::kDecimal, "DECIMAL")), "value 1E+101 is out of range for DECIMAL");
  EXPECT_EQ(message("'1e2000000000'", type(w::Tag::kDecimal, "DECIMAL")), "value 1E+2000000000 is out of range for DECIMAL");
  EXPECT_EQ(message("'-1.5e70'", type(w::Tag::kDecimal, "DECIMAL")), "value -1.5E+70 is out of range for DECIMAL");
  EXPECT_EQ(message("[]", type(w::Tag::kVector)), "a VECTOR has 1 to 16383 dimensions, not 0");
  EXPECT_EQ(message("new Float32Array(16384)", type(w::Tag::kVector)), "a VECTOR has 1 to 16383 dimensions, not 16384");
  EXPECT_EQ(message("'839:00:00'", type(w::Tag::kTime, "TIME")), "TIME value out of range: PT839H");
  EXPECT_EQ(message("'-839:30:00.5'", type(w::Tag::kTime, "TIME")), "TIME value out of range: PT-839H-30M-0.5S");
}

TEST_F(V8Values, Dates) {
  // A DATETIME is local time in the session's zone: midnight in Kyiv is 22:00 UTC in winter.
  std::array<std::byte, 64> buf{};
  Writer wr(buf);
  mle::v8w::Temporal t{w::Tag::kDatetime, 2026, 1, 15, 0, 0, 0, 0, false};
  mle::v8w::write_temporal(wr, t);
  Reader r(std::span<const std::byte>(buf.data(), wr.size()), 0);
  ParamType dt = type(w::Tag::kDatetime, "DATETIME");
  v8::Local<v8::Value> d = m_values->argument(r, dt);
  ASSERT_TRUE(d->IsDate());
  EXPECT_EQ(str(js("(d) => d.toISOString()").As<v8::Function>()->Call(m_ctx, v8::Undefined(m_iso), 1, &d)
                    .ToLocalChecked()),
            "2026-01-14T22:00:00.000Z");
  // Oracle's rule: a zero date is an Invalid Date, as an argument and in a row; so is one with a
  // zero month or day, and a zero DATETIME
  const auto invalid = [this](const mle::v8w::Temporal &value, const char *name) {
    std::array<std::byte, 64> buf{};
    Writer wr(buf);
    mle::v8w::write_temporal(wr, value);
    const ParamType t = type(value.tag, name);
    Reader a(std::span<const std::byte>(buf.data(), wr.size()), 0), c(std::span<const std::byte>(buf.data(), wr.size()), 0);
    const v8::Local<v8::Value> as_argument = m_values->argument(a, t), in_row = m_values->column(c, t);
    return as_argument->IsDate() && std::isnan(as_argument.As<v8::Date>()->ValueOf()) && in_row->IsDate() &&
           std::isnan(in_row.As<v8::Date>()->ValueOf()) && a.left() == 0;
  };
  EXPECT_TRUE(invalid(mle::v8w::Temporal{w::Tag::kDate, 0, 0, 0, 0, 0, 0, 0, false}, "DATE"));
  EXPECT_TRUE(invalid(mle::v8w::Temporal{w::Tag::kDate, 2024, 0, 15, 0, 0, 0, 0, false}, "DATE"));
  EXPECT_TRUE(invalid(mle::v8w::Temporal{w::Tag::kDatetime, 0, 0, 0, 0, 0, 0, 0, false}, "DATETIME"));
  EXPECT_TRUE(invalid(mle::v8w::Temporal{w::Tag::kDate, 2024, 4, 0, 0, 0, 0, 0, false}, "DATE"));
  // year 0 with a month and a day is a date (as Java's LocalDate)
  EXPECT_FALSE(invalid(mle::v8w::Temporal{w::Tag::kDate, 0, 1, 1, 0, 0, 0, 0, false}, "DATE"));
  // An invalid date is the Date constructor's of its fields (Oracle): 2024-04-31 is 1 May, 31
  // February is 2 March (Kyiv: UTC+3 in summer, +2 in winter).
  const auto iso = [this](const mle::v8w::Temporal &value) {
    std::array<std::byte, 64> buf{};
    Writer wr(buf);
    mle::v8w::write_temporal(wr, value);
    Reader a(std::span<const std::byte>(buf.data(), wr.size()), 0);
    v8::Local<v8::Value> d = m_values->argument(a, type(value.tag, "DATETIME"));
    return str(js("(d) => d.toISOString()").As<v8::Function>()->Call(m_ctx, v8::Undefined(m_iso), 1, &d).ToLocalChecked());
  };
  EXPECT_EQ(iso({w::Tag::kDate, 2024, 4, 31, 0, 0, 0, 0, false}), "2024-04-30T21:00:00.000Z");
  EXPECT_EQ(iso({w::Tag::kDate, 2024, 2, 31, 0, 0, 0, 0, false}), "2024-03-01T22:00:00.000Z");
  EXPECT_EQ(iso({w::Tag::kDatetime, 2023, 12, 31, 23, 59, 59, 999999, false}), "2023-12-31T21:59:59.999Z");
  EXPECT_EQ(iso({w::Tag::kDatetime, 2023, 13, 32, 0, 0, 0, 0, false}), "2024-01-31T22:00:00.000Z");
  // results back: the session's local date-time (00:00 on 2 July in Kyiv), the same instant again
  std::array<std::byte, 64> back{};
  Writer bw(back);
  m_values->write_as(bw, js("new Date(Date.UTC(2026, 6, 1, 21, 0, 0))"), dt);
  Reader br(std::span<const std::byte>(back.data(), bw.size()), 0);
  const mle::v8w::Temporal stored = mle::v8w::read_temporal((br.get<uint8_t>(), br), w::Tag::kDatetime);
  EXPECT_EQ(stored.day, 2);
  EXPECT_EQ(stored.hour, 0u);
  Reader br2(std::span<const std::byte>(back.data(), bw.size()), 0);
  v8::Local<v8::Value> again = m_values->column(br2, dt);
  EXPECT_EQ(again.As<v8::Date>()->ValueOf(), 1782939600000.0);
}

TEST_F(V8Values, Timestamps) {
  // A TIMESTAMP is an instant in microseconds, whatever the session's zone (§7.2).
  const ParamType ts = type(w::Tag::kTimestamp, "TIMESTAMP");
  const std::vector<std::byte> jan = bytes(0x0B, 0x00, 0x20, 0x21, 0x10, 0xD7, 0x0D, 0x06, 0x00);  // the spec's vector
  Reader r(jan);
  EXPECT_EQ(m_values->argument(r, ts).As<v8::Date>()->ValueOf(), 1704067200000.0);
  EXPECT_EQ(written("new Date(Date.UTC(2024, 0, 1))", ts), jan);
  EXPECT_EQ(round_trip("new Date(0)", ts), str(js("new Date(0)")));
  EXPECT_THROW(written("new Date(-1)", ts), ConversionError);
  EXPECT_THROW(written("new Date(Date.UTC(10000, 0, 1))", ts), ConversionError);
  EXPECT_THROW(written("new Date(NaN)", ts), ConversionError);
  // A string is cast to a Date (Oracle's Table 27.3; MVP review JVML-4): one with an offset is
  // that instant whatever the zone; one that is no date stays an error.
  EXPECT_EQ(written("'2024-01-01T00:00:00Z'", ts), jan);
  EXPECT_THROW(written("'not a date'", ts), ConversionError);
  // Oracle's rule: the zero timestamp (the spec's vector) is an Invalid Date, as an argument and
  // in a row
  const std::vector<std::byte> zero = bytes(0x0B, 0, 0, 0, 0, 0, 0, 0, 0x80);
  Reader z(zero);
  const v8::Local<v8::Value> as_argument = m_values->argument(z, ts);
  ASSERT_TRUE(as_argument->IsDate());
  EXPECT_TRUE(std::isnan(as_argument.As<v8::Date>()->ValueOf()));
  EXPECT_EQ(z.left(), 0u);
  Reader z2(zero);
  EXPECT_TRUE(std::isnan(m_values->column(z2, ts).As<v8::Date>()->ValueOf()));
  // The host keeps the domain (§1): a value outside it is some Date, not a failure.
  const std::vector<std::byte> negative = bytes(0x0B, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF);
  Reader n(negative);
  EXPECT_TRUE(m_values->argument(n, ts)->IsDate());
}

TEST_F(V8Values, Text) {
  // Ill-formed UTF-8 of the server's data is repaired: one U+FFFD per maximal subpart (§7.1).
  const std::vector<std::byte> ill = text_value(w::Tag::kString, "a\xF0\x80\x80z\xC3");
  Reader r(ill);
  const v8::Local<v8::Value> s = m_values->argument(r, type(w::Tag::kString, "TEXT"));
  EXPECT_EQ(mle::v8w::utf8(m_iso, s), "a\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBDz\xEF\xBF\xBD");
  // Guest text: an unpaired surrogate becomes U+FFFD in data, and is refused in code and names.
  EXPECT_EQ(mle::v8w::utf8(m_iso, js("'a\\uD800b\\uDFFF'")), "a\xEF\xBF\xBD" "b\xEF\xBF\xBD");
  EXPECT_EQ(mle::v8w::utf8(m_iso, js("'\\uD83D\\uDE00'")), "\xF0\x9F\x98\x80");
  EXPECT_FALSE(mle::v8w::utf8_exact(m_iso, js("'SELECT \\uD800'").As<v8::String>()).has_value());
  EXPECT_FALSE(mle::v8w::utf8_exact(m_iso, js("'\\uDE00\\uD83D'").As<v8::String>()).has_value());
  EXPECT_EQ(mle::v8w::utf8_exact(m_iso, js("'gr\\u00FC\\u00DF \\uD83D\\uDE00'").As<v8::String>()).value(),
            "gr\xC3\xBC\xC3\x9F \xF0\x9F\x98\x80");
  // A U+FFFD of the text itself is no repair.
  EXPECT_EQ(mle::v8w::utf8_exact(m_iso, js("'a\\uFFFD\\u0100'").As<v8::String>()).value(), "a\xEF\xBF\xBD\xC4\x80");
  // Into a message in one pass; with less room than three bytes a unit, by its exact length.
  std::vector<std::byte> buf;
  Writer grown(buf, 4 + 8);
  ASSERT_TRUE(mle::v8w::write_utf8(m_iso, grown, js("'\\u0100\\uD800\\u00FC\\u0041'").As<v8::String>()));
  EXPECT_EQ(grown.size(), 12u);
  EXPECT_EQ(std::string(reinterpret_cast<const char *>(buf.data()) + 4, 8), "\xC4\x80\xEF\xBF\xBD\xC3\xBC" "A");
  std::vector<std::byte> small;
  Writer full(small, 4 + 7);
  EXPECT_FALSE(mle::v8w::write_utf8(m_iso, full, js("'\\u0100\\uD800\\u00FC\\u0041'").As<v8::String>()));
  EXPECT_EQ(full.size(), 0u);
  // A string longer than the one-pass bound (16 MiB of UTF-8).
  std::vector<std::byte> big;
  Writer large(big, 64U << 20);
  ASSERT_TRUE(mle::v8w::write_utf8(m_iso, large, js("'\\u0100'.repeat(9 << 20)").As<v8::String>()));
  EXPECT_EQ(large.size(), 4 + (18U << 20));
}

TEST_F(V8Values, Domains) {
  using mle::v8w::Temporal;
  using mle::v8w::valid_decimal;
  using mle::v8w::valid_temporal;
  for (const char *good : {"0", "-0", "007", "-12.50", "1.0"}) EXPECT_TRUE(valid_decimal(good)) << good;
  for (const char *bad : {"", "-", "+1", "1.", ".5", "1e3", "1.2.3", " 1", "1 "}) EXPECT_FALSE(valid_decimal(bad)) << bad;
  EXPECT_TRUE(valid_decimal(std::string(100, '9')));
  EXPECT_FALSE(valid_decimal(std::string(101, '9')));
  EXPECT_TRUE(valid_temporal(Temporal{w::Tag::kDate, 0, 0, 0, 0, 0, 0, 0, false}));
  EXPECT_TRUE(valid_temporal(Temporal{w::Tag::kDate, 9999, 12, 31, 0, 0, 0, 0, false}));
  EXPECT_FALSE(valid_temporal(Temporal{w::Tag::kDate, 2024, 13, 1, 0, 0, 0, 0, false}));
  EXPECT_FALSE(valid_temporal(Temporal{w::Tag::kDate, 2024, 1, 1, 1, 0, 0, 0, false}));
  EXPECT_TRUE(valid_temporal(Temporal{w::Tag::kTime, 0, 0, 0, 838, 59, 59, 0, true}));
  EXPECT_FALSE(valid_temporal(Temporal{w::Tag::kTime, 0, 0, 0, 838, 59, 59, 1, false}));
  EXPECT_FALSE(valid_temporal(Temporal{w::Tag::kTime, 0, 0, 1, 1, 0, 0, 0, false}));
  EXPECT_FALSE(valid_temporal(Temporal{w::Tag::kDatetime, 2024, 1, 1, 24, 0, 0, 0, false}));
  EXPECT_FALSE(valid_temporal(Temporal{w::Tag::kDatetime, 2024, 1, 1, 0, 0, 0, 0, true}));
  // The spec's vectors: DATE 2024-02-29, TIME -01:02:03.5, DECIMAL "-12.50".
  EXPECT_EQ(written("'-01:02:03.5'", type(w::Tag::kTime, "TIME")),
            bytes(0x09, 0, 0, 0, 0, 1, 0, 0, 0, 2, 3, 0x20, 0xA1, 0x07, 0x00, 0x01));
  EXPECT_EQ(written("'-12.50'", type(w::Tag::kDecimal, "DECIMAL")),
            bytes(0x05, 6, 0, 0, 0, 0x2D, 0x31, 0x32, 0x2E, 0x35, 0x30));
  m_opt.set_zone("+00:00");
  EXPECT_EQ(written("new Date(Date.UTC(2024, 1, 29))", type(w::Tag::kDate, "DATE")),
            bytes(0x08, 0xE8, 0x07, 0x02, 0x1D, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0));
  // A VECTOR has 1 to 16383 dimensions; its elements are padded to 16 bytes from the body's start.
  EXPECT_THROW(written("[]", type(w::Tag::kVector)), ConversionError);
  EXPECT_THROW(written("new Float32Array(16384)", type(w::Tag::kVector)), ConversionError);
  const std::vector<std::byte> v = written("new Float32Array([1, 2])", type(w::Tag::kVector));
  EXPECT_EQ(v.size(), 24u);
  EXPECT_EQ(v[16], std::byte{0});
  EXPECT_EQ(v[19], std::byte{0x3F});
  // -0.0 is kept; any bit pattern is accepted from the host.
  EXPECT_EQ(written("-0", type(w::Tag::kF64)), bytes(0x03, 0, 0, 0, 0, 0, 0, 0, 0x80));
  const std::vector<std::byte> nan = bytes(0x03, 1, 0, 0, 0, 0, 0, 0xF0, 0x7F);
  Reader r(nan);
  EXPECT_TRUE(std::isnan(m_values->argument(r, type(w::Tag::kF64)).As<v8::Number>()->Value()));
}

TEST_F(V8Values, Malformed) {
  const auto fails = [this](const std::vector<std::byte> &message, w::Tag tag = w::Tag::kString) {
    Reader r(message);
    try {
      m_values->argument(r, type(tag));
      r.finish();
    } catch (const ProtocolFailure &) {
      return true;
    }
    return false;
  };
  EXPECT_TRUE(fails(bytes(6, 10, 0)));                    // a string of 10: cut
  EXPECT_TRUE(fails(bytes(99)));                          // an unknown tag
  EXPECT_TRUE(fails(bytes(0, 0)));                        // a trailing byte
  EXPECT_FALSE(fails(bytes(0)));
  // A value under a type of another tag is decoded and converted by its own tag, not compared
  // with the type (§1 item 2).
  EXPECT_FALSE(fails(bytes(1, 5, 0, 0, 0, 0, 0, 0, 0), w::Tag::kString));
  EXPECT_FALSE(fails(bytes(1, 5, 0, 0, 0, 0, 0, 0, 0), w::Tag::kI64));
  EXPECT_FALSE(fails(text_value(w::Tag::kString, "x"), w::Tag::kJson));
  {
    const std::vector<std::byte> five = bytes(1, 5, 0, 0, 0, 0, 0, 0, 0), x = text_value(w::Tag::kString, "{x");
    Reader a(five), b(x);
    const v8::Local<v8::Value> number = m_values->argument(a, type(w::Tag::kString)),
                               text = m_values->column(b, type(w::Tag::kJson));  // not parsed as JSON
    EXPECT_TRUE(number->IsNumber() && number.As<v8::Number>()->Value() == 5);
    EXPECT_TRUE(text->IsString() && str(text) == "{x");
  }
  // a VECTOR longer than the message; its padding cut
  EXPECT_TRUE(fails(bytes(13, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x80, 0x3F), w::Tag::kVector));
  EXPECT_TRUE(fails(bytes(13, 1, 0, 0, 0, 0, 0), w::Tag::kVector));
  // What the host guarantees is not checked (§1): domains, padding bytes and the value of a bool.
  // Such a value is read to its end and gives some JavaScript value.
  EXPECT_FALSE(fails(text_value(w::Tag::kDecimal, "1e5"), w::Tag::kDecimal));
  EXPECT_FALSE(fails(bytes(13, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0), w::Tag::kVector));  // no dimensions
  std::vector<std::byte> v = bytes(13, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x80, 0x3F);
  EXPECT_FALSE(fails(v, w::Tag::kVector));
  v[7] = std::byte{1};  // a padding byte that is not zero
  EXPECT_FALSE(fails(v, w::Tag::kVector));
  Reader padded(v);
  const v8::Local<v8::Value> one = m_values->argument(padded, type(w::Tag::kVector));
  ASSERT_TRUE(one->IsFloat32Array());
  EXPECT_EQ(str(one), "1");
  // a DATE with a time (the time is not a DATE's), a bool that is 2
  EXPECT_FALSE(fails(bytes(8, 0xE8, 0x07, 2, 29, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0), w::Tag::kDate));
  EXPECT_FALSE(fails(bytes(8, 0xE8, 0x07, 2, 29, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2), w::Tag::kDate));
  // a DATETIME with a clock time outside its domain rolls over, here beyond a Date's range: an
  // Invalid Date
  const std::vector<std::byte> late_value = bytes(10, 0xE8, 0x07, 2, 29, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 0, 0, 0, 0);
  Reader late(late_value);
  EXPECT_TRUE(std::isnan(m_values->argument(late, type(w::Tag::kDatetime)).As<v8::Date>()->ValueOf()));
  // a count beyond the bytes left
  const std::vector<std::byte> list = bytes(5, 0, 0, 0, 1);
  Reader r(list);
  EXPECT_THROW(r.count(100, 1), ProtocolFailure);
  Reader r2(list);
  EXPECT_THROW(r2.count(4, 0x100), ProtocolFailure);
}

}  // namespace

// The DBA's package files that api.js's require() may look at (MVP doc review): below the package
// directory only, as package_file always checked; the directory checks once took any path that
// merely began with it.
TEST(V8PackagePaths, OnlyBelowThePackageDirectory) {
  using mle::v8w::package_path_allowed;
  const std::string p = "/var/lib/mle/packages/js";
  EXPECT_TRUE(package_path_allowed(p, p + "/node_modules/a/index.js", false));
  EXPECT_TRUE(package_path_allowed(p, p + "/node_modules", true));
  EXPECT_TRUE(package_path_allowed(p, p, true));
  EXPECT_FALSE(package_path_allowed(p, p, false));
  EXPECT_FALSE(package_path_allowed(p, p + "-other/x.js", false));
  EXPECT_FALSE(package_path_allowed(p, p + "-other", true));
  EXPECT_FALSE(package_path_allowed(p, p + "/../secret.js", false));
  EXPECT_FALSE(package_path_allowed(p, p + "/a/..", true));
  EXPECT_FALSE(package_path_allowed("", "/x", true));
}

int main(int argc, char **argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
