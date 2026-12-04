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

// Routine bodies as in CREATE ... AS $$ body $$ (P4-W3): Oracle's
// JavaScript form (named parameters, OUT/INOUT, per-call globalThis, await,
// Oracle's conversions and options, errors and positions), and the Python
// and Java body forms. Through mle::Worker and the JVM worker.

#include <gtest/gtest.h>

#include <cmath>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "unittest/support/jvm_test_util.h"

namespace mle_body_forms_unittest {

using namespace mle;
using namespace mle_test;
using wire::ParamMode;

struct P {
  std::string name;
  ParamMode mode;
  ParamType type;
};

ParamType ty(Tag tag, const std::string &name, bool is_unsigned = false) {
  ParamType t;
  t.tag = tag;
  t.type_name = name;
  t.is_unsigned = is_unsigned;
  return t;
}

const ParamType kInt = ty(Tag::kI64, "INT");
const ParamType kBigint = ty(Tag::kI64, "BIGINT");
const ParamType kVarchar = ty(Tag::kString, "VARCHAR");

Value dt(Tag tag, uint16_t y, uint8_t mo, uint8_t d, uint32_t h, uint8_t mi,
         uint8_t s) {
  Temporal t;
  t.year = y;
  t.month = mo;
  t.day = d;
  t.hour = h;
  t.minute = mi;
  t.second = s;
  return Value::temporal(tag, t);
}

class MleBodyForms : public ::testing::Test {
 protected:
  static void SetUpTestSuite() {
    LauncherConfig c;
    c.launcher_exe = MLE_LAUNCHER_EXE;
    c.classes = {jvm_class("body", "java,js,python")};
    std::string err;
    s_launcher = Launcher::start(c, &err).release();
    ASSERT_NE(s_launcher, nullptr) << err;
    auto w = s_launcher->acquire("body", &err);
    ASSERT_NE(w, nullptr) << err;
    s_host = new TestHost(std::move(w));
    ReadyMsg r;
    ASSERT_TRUE(s_host->wait_ready(&r, &err)) << err;
  }
  static void TearDownTestSuite() {
    delete s_host;
    delete s_launcher;
  }
  void TearDown() override { set_options({}); }

  static uint64_t next_id() { return ++s_id; }

  /** PREPAREs a body; returns the routine id, or 0 with *error. */
  static uint64_t prepare(const std::string &lang, const std::string &name,
                          const std::string &body, std::vector<P> params,
                          std::optional<ParamType> ret,
                          std::string *error = nullptr) {
    PrepareMsg p;
    p.routine_id = next_id();
    p.language = lang;
    p.name = name;
    p.source = body;
    for (auto &x : params) p.params.push_back({x.name, x.mode, x.type});
    p.returns = ret;
    ResultMsg res;
    const uint32_t s = s_host->prepare(p, &res);
    if (s != 0) {
      if (error) *error = error_of(res);
      return 0;
    }
    s_prepared[p.routine_id] = p;
    return p.routine_id;
  }

  static ResultMsg call(uint64_t id, const std::vector<Value> &args,
                        uint32_t *status = nullptr) {
    ResultMsg res;
    const uint32_t s = s_host->call(id, args, &res);
    if (status) *status = s;
    return res;
  }

  /** The return value of a call that must succeed. */
  static Value ret(uint64_t id, const std::vector<Value> &args) {
    uint32_t s;
    ResultMsg r = call(id, args, &s);
    EXPECT_EQ(s, 0u) << error_of(r);
    return r.ret ? *r.ret : Value();
  }

  /** Other options for the worker: OPTIONS goes only to a worker with
      nothing prepared (§9.8), so RESET first, as when another session takes
      the worker. What the worker did not take leaves it without options. */
  static Outcome try_options(const OptionsMsg &o, std::string *err,
                             Error *guest = nullptr) {
    EXPECT_EQ(s_host->worker.reset(err), Outcome::kOk) << *err;
    return s_host->options(o, err, guest);
  }

  /** try_options() that must succeed, and the routines prepared again. */
  static void set_options(const OptionsMsg &o) {
    std::string err;
    ASSERT_EQ(try_options(o, &err), Outcome::kOk) << err;
    for (const auto &[id, p] : s_prepared) {
      ResultMsg res;
      EXPECT_EQ(s_host->prepare(p, &res), 0u) << error_of(res);
    }
  }

  /** OPTIONS with one setting (Appendix B.2) and the default zone. */
  static OptionsMsg setting(const std::string &name, const std::string &value) {
    OptionsMsg o;
    o.settings = {{name, value}};
    return o;
  }

  /** A one-expression JS function returning type t: return (expr). */
  static uint64_t js_expr(const std::string &expr, const ParamType &t) {
    std::string err;
    const uint64_t id = prepare("js", "e", "return (" + expr + ");", {}, t, &err);
    EXPECT_NE(id, 0u) << expr << ": " << err;
    return id;
  }

  static inline Launcher *s_launcher = nullptr;
  static inline TestHost *s_host = nullptr;
  static inline uint64_t s_id = 0;
  /** The routines prepared so far, for set_options(). */
  static inline std::map<uint64_t, PrepareMsg> s_prepared;
};

// ---------------------------------------------------------------- JavaScript

TEST_F(MleBodyForms, JsFunctionBody) {
  const uint64_t id = prepare("js", "add", "return a + b",
                              {{"a", ParamMode::kIn, kInt},
                               {"b", ParamMode::kIn, kInt}},
                              kBigint);
  ASSERT_NE(id, 0u);
  EXPECT_EQ(ret(id, {Value::i64(2), Value::i64(40)}), Value::i64(42));
}

TEST_F(MleBodyForms, JsProcedureOutAndInout) {
  std::string err;
  const uint64_t id = prepare("js", "proc",
                              "if (b !== null) throw new Error('OUT must start as null');\n"
                              "b = a * 2;\n"
                              "c = c + '!';\n"
                              "if (a > 0) return;\n"
                              "c = 'not reached';",
                              {{"a", ParamMode::kIn, kInt},
                               {"b", ParamMode::kOut, kInt},
                               {"c", ParamMode::kInOut, kVarchar}},
                              std::nullopt, &err);
  ASSERT_NE(id, 0u) << err;
  uint32_t s;
  ResultMsg r = call(id, {Value::i64(21), Value::i64(7), Value::string("hi")}, &s);
  ASSERT_EQ(s, 0u) << error_of(r);
  ASSERT_EQ(r.out_params.size(), 2u);
  EXPECT_EQ(r.out_params[0].first, 1u);
  EXPECT_EQ(r.out_params[0].second, Value::i64(42));
  EXPECT_EQ(r.out_params[1].first, 2u);
  EXPECT_EQ(r.out_params[1].second, Value::string("hi!"));
}

TEST_F(MleBodyForms, JsGlobalThisIsPerCall) {
  const uint64_t id = prepare(
      "js", "g",
      "globalThis.n = (globalThis.n ?? 0) + 1;\n"
      "return globalThis.n + ':' + typeof globalThis.Math + ':' + typeof JSON;",
      {}, kVarchar);
  ASSERT_NE(id, 0u);
  EXPECT_EQ(ret(id, {}), Value::string("1:object:object"));
  EXPECT_EQ(ret(id, {}), Value::string("1:object:object"));
  // Nothing leaked into the real global object either.
  const uint64_t other = js_expr("typeof n", kVarchar);
  EXPECT_EQ(ret(other, {}), Value::string("undefined"));
}

TEST_F(MleBodyForms, JsStrictMode) {
  const uint64_t id = prepare("js", "s", "undeclared = 5;\nreturn 1;", {}, kInt);
  ASSERT_NE(id, 0u);
  uint32_t s;
  ResultMsg r = call(id, {}, &s);
  EXPECT_EQ(s, u(Outcome::kGuestError));
  EXPECT_NE(error_of(r).find("ReferenceError"), std::string::npos) << error_of(r);
}

TEST_F(MleBodyForms, JsAwait) {
  const uint64_t f = prepare("js", "aw",
                             "const v = await Promise.resolve(a);\nreturn v + 1;",
                             {{"a", ParamMode::kIn, kInt}}, kInt);
  ASSERT_NE(f, 0u);
  EXPECT_EQ(ret(f, {Value::i64(41)}), Value::i64(42));

  const uint64_t p = prepare("js", "awp", "b = await Promise.resolve(a * 3);",
                             {{"a", ParamMode::kIn, kInt},
                              {"b", ParamMode::kOut, kInt}},
                             std::nullopt);
  ASSERT_NE(p, 0u);
  uint32_t s;
  ResultMsg r = call(p, {Value::i64(5), Value::null()}, &s);
  ASSERT_EQ(s, 0u) << error_of(r);
  ASSERT_EQ(r.out_params.size(), 1u);
  EXPECT_EQ(r.out_params[0].second, Value::i64(15));

  const uint64_t bad = prepare("js", "awe", "await null;\nthrow new Error('boom');",
                               {}, kInt);
  ASSERT_NE(bad, 0u);
  r = call(bad, {}, &s);
  EXPECT_EQ(s, u(Outcome::kGuestError));
  EXPECT_EQ(error_of(r), "Error: boom");
}

TEST_F(MleBodyForms, JsIntegerTypeOption) {
  const uint64_t id = prepare("js", "it", "return typeof a + ':' + String(a);",
                              {{"a", ParamMode::kIn, kBigint}}, kVarchar);
  ASSERT_NE(id, 0u);
  const Value small = Value::i64(5);
  const Value big = Value::i64(int64_t{1} << 60);
  // Oracle's default UNSAFE_STRING: Number when safe, else String.
  EXPECT_EQ(ret(id, {small}), Value::string("number:5"));
  EXPECT_EQ(ret(id, {big}), Value::string("string:1152921504606846976"));
  set_options(setting("integer_type", "unsafe_bigint"));
  EXPECT_EQ(ret(id, {small}), Value::string("number:5"));
  EXPECT_EQ(ret(id, {big}), Value::string("bigint:1152921504606846976"));
  set_options(setting("integer_type", "bigint"));
  EXPECT_EQ(ret(id, {small}), Value::string("bigint:5"));
  set_options(setting("integer_type", "string"));
  EXPECT_EQ(ret(id, {small}), Value::string("string:5"));
  // BIGINT UNSIGNED beyond 2^63.
  const uint64_t u = prepare("js", "iu", "return typeof a + ':' + String(a);",
                             {{"a", ParamMode::kIn, ty(Tag::kU64, "BIGINT", true)}},
                             kVarchar);
  set_options({});
  EXPECT_EQ(ret(u, {Value::u64(UINT64_MAX)}),
            Value::string("string:18446744073709551615"));
}

TEST_F(MleBodyForms, JsDecimalTypeOption) {
  const uint64_t id = prepare("js", "dt", "return typeof a + ':' + String(a);",
                              {{"a", ParamMode::kIn, ty(Tag::kDecimal, "DECIMAL")}},
                              kVarchar);
  ASSERT_NE(id, 0u);
  EXPECT_EQ(ret(id, {Value::decimal("1.50")}), Value::string("string:1.50"));
  set_options(setting("decimal_type", "number"));
  EXPECT_EQ(ret(id, {Value::decimal("1.50")}), Value::string("number:1.5"));
}

TEST_F(MleBodyForms, JsSetEnumYearBit) {
  const uint64_t id = prepare(
      "js", "st",
      "return [a instanceof Set, a.size, a.has('c'), typeof e, typeof y, typeof b].join(':');",
      {{"a", ParamMode::kIn, ty(Tag::kString, "SET")},
       {"e", ParamMode::kIn, ty(Tag::kString, "ENUM")},
       {"y", ParamMode::kIn, ty(Tag::kI64, "YEAR")},
       {"b", ParamMode::kIn, ty(Tag::kU64, "BIT", true)}},
      kVarchar);
  ASSERT_NE(id, 0u);
  EXPECT_EQ(ret(id, {Value::string("a,c"), Value::string("x"), Value::i64(2024),
                     Value::u64(5)}),
            Value::string("true:2:true:string:number:number"));
  const uint64_t empty = prepare("js", "se", "return a.size;",
                                 {{"a", ParamMode::kIn, ty(Tag::kString, "SET")}}, kInt);
  EXPECT_EQ(ret(empty, {Value::string("")}), Value::i64(0));
  EXPECT_EQ(ret(js_expr("new Set(['x', 'y'])", ty(Tag::kString, "SET")), {}),
            Value::string("x,y"));
}

TEST_F(MleBodyForms, JsDatesInTheSessionTimeZone) {
  OptionsMsg o;
  o.time_zone = "+02:00";
  set_options(o);
  const uint64_t id = prepare("js", "d", "return a.toISOString();",
                              {{"a", ParamMode::kIn, ty(Tag::kDatetime, "DATETIME")}},
                              kVarchar);
  ASSERT_NE(id, 0u);
  EXPECT_EQ(ret(id, {dt(Tag::kDatetime, 2024, 1, 2, 3, 4, 5)}),
            Value::string("2024-01-02T01:04:05.000Z"));
  EXPECT_EQ(ret(js_expr("new Date(Date.UTC(2024, 0, 2, 1, 4, 5))",
                        ty(Tag::kDatetime, "DATETIME")),
                {}),
            dt(Tag::kDatetime, 2024, 1, 2, 3, 4, 5));
  EXPECT_EQ(ret(js_expr("new Date(Date.UTC(2024, 0, 2, 23, 0, 0))",
                        ty(Tag::kDate, "DATE")),
                {}),
            dt(Tag::kDate, 2024, 1, 3, 0, 0, 0));
  o.time_zone = "Europe/Kyiv";
  set_options(o);
  EXPECT_EQ(ret(id, {dt(Tag::kDatetime, 2024, 1, 2, 3, 4, 5)}),
            Value::string("2024-01-02T01:04:05.000Z"));  // Kyiv: +02:00
  // A zone the worker does not know: GUEST_ERROR with the marker
  // MLE-TimeZone, and the worker has no options in force, as before (§9.8).
  o.time_zone = "Mars/Olympus";
  std::string err;
  Error guest;
  EXPECT_EQ(try_options(o, &err, &guest), Outcome::kGuestError);
  EXPECT_EQ(guest.language, wire::kLanguageTimeZone);
  EXPECT_NE(err.find("unknown time zone"), std::string::npos) << err;
  EXPECT_FALSE(s_host->worker.options_in_force());
  // A value the worker does not accept for a setting it knows: MLE-Option;
  // a name it does not know is ignored.
  EXPECT_EQ(try_options(setting("integer_type", "roman"), &err, &guest),
            Outcome::kGuestError);
  EXPECT_EQ(guest.language, wire::kLanguageOption);
  EXPECT_FALSE(s_host->worker.options_in_force());
  set_options(setting("zz.unknown_setting", "1"));
}

// Date.prototype.toString() names the zone as V8 does (Appendix B.4): ICU's
// long name for standard or daylight saving time, as the zone is named today;
// before 1970 and after 2038 daylight saving time as in an equivalent year
// (V8's DateCache). The names below are V8's (node 24, one process per time).
TEST_F(MleBodyForms, JsDateStringsNameTheZoneAsV8) {
  const uint64_t id = prepare(
      "js", "zn",
      "return a.map((t) => { const d = new Date(t), s = d.toString(), u = d.toTimeString();"
      " return s.slice(s.indexOf('(')) + (u.slice(u.indexOf('(')) === s.slice(s.indexOf('(')) ? '' : '!'); })"
      ".join('|');",
      {{"a", ParamMode::kIn, ty(Tag::kJson, "JSON")}}, kVarchar);
  ASSERT_NE(id, 0u);
  struct Case {
    const char *zone, *times, *want;
  };
  for (const Case &c : std::vector<Case>{
           {"Europe/Vilnius", "[1719835200000, 1704110400000, 0, -4499965298921, 8640000000000000]",
            "(Eastern European Summer Time)|(Eastern European Standard Time)|"
            "(Eastern European Standard Time)|(Eastern European Summer Time)|"
            "(Eastern European Summer Time)"},
           {"Europe/Moscow", "[1325419200000, 678283200000, 1719835200000]",
            "(Moscow Standard Time)|(Moscow Summer Time)|(Moscow Standard Time)"},
           {"Europe/Dublin", "[1931554337963, 1719835200000, 0, 182630298659]",
            "(Greenwich Mean Time)|(Irish Standard Time)|(Greenwich Mean Time)|"
            "(Irish Standard Time)"},
           {"America/New_York", "[1719835200000, 1704110400000]",
            "(Eastern Daylight Time)|(Eastern Standard Time)"},
           {"Asia/Tokyo", "[-660000000000]", "(Japan Standard Time)"},
           {"+05:30", "[1719835200000]", "(GMT+05:30)"},
           {"-13:00", "[1719835200000]", "(GMT-13:00)"},
           {"+00:00", "[1719835200000]", "(Coordinated Universal Time)"}}) {
    OptionsMsg o;
    o.time_zone = c.zone;
    set_options(o);
    EXPECT_EQ(ret(id, {Value::json(c.times)}), Value::string(c.want)) << c.zone;
  }
  // The whole text, with an offset of seconds (local mean time) as V8 shows it.
  OptionsMsg o;
  o.time_zone = "Europe/Vilnius";
  set_options(o);
  EXPECT_EQ(ret(js_expr("new Date(-1e13).toString() + ' | ' + new Date(NaN).toTimeString()", kVarchar), {}),
            Value::string("Mon Feb 10 1653 07:54:36 GMT+0141 (Eastern European Standard Time) | Invalid Date"));
}

// Text the worker sends is well-formed UTF-8 (§7.1): an unpaired surrogate
// becomes U+FFFD, a '?' stays; short and long strings, ASCII, Latin-1 and
// others (the JVM worker encodes each form its own way).
TEST_F(MleBodyForms, JsStringsRepairedToUtf8) {
  const std::string fffd = "\xEF\xBF\xBD", e = "\xC3\xA9", zh = "\xE4\xB8\xAD", pair = "\xF0\x9F\x98\x80";
  auto rep = [](const std::string &x, int n) {
    std::string r;
    for (int i = 0; i < n; i++) r += x;
    return r;
  };
  struct Case {
    std::string expr, want;
  };
  for (const Case &c : std::vector<Case>{
           {"'a?b'", "a?b"},
           {"'a?\\uD800b'", "a?" + fffd + "b"},
           {"'?'.repeat(40) + '\\uDC00'", rep("?", 40) + fffd},
           {"'x?'.repeat(40)", rep("x?", 40)},
           {"'\\u00e9?'.repeat(40)", rep(e + "?", 40)},
           {"'\\u4e2d?'.repeat(40) + '\\uD83D\\uDE00'", rep(zh + "?", 40) + pair},
           {"'\\u4e2d'.repeat(40) + '\\uDE00\\uD83D' + 'x'.repeat(40)", rep(zh, 40) + fffd + fffd + rep("x", 40)},
           {"'a'.repeat(100) + '\\uD800'", rep("a", 100) + fffd}}) {
    EXPECT_EQ(ret(js_expr(c.expr, kVarchar), {}), Value::string(c.want)) << c.expr;
  }
}

TEST_F(MleBodyForms, JsIntegerResults) {
  struct Case {
    const char *expr;
    std::optional<int64_t> want;  // nullopt: NULL
  };
  for (const Case &c : std::vector<Case>{{"2.5", 3},
                                         {"-2.5", -2},
                                         {"'42'", 42},
                                         {"' 7 '", 7},
                                         {"true", 1},
                                         {"10n", 10},
                                         {"null", std::nullopt},
                                         {"undefined", std::nullopt}}) {
    const Value v = ret(js_expr(c.expr, kInt), {});
    EXPECT_EQ(v, c.want ? Value::i64(*c.want) : Value::null()) << c.expr;
  }
  for (const char *bad :
       {"NaN", "Infinity", "2147483648", "'abc'", "({})", "[1]"}) {
    uint32_t s;
    ResultMsg r = call(js_expr(bad, kInt), {}, &s);
    EXPECT_EQ(s, u(Outcome::kGuestError)) << bad;
    ASSERT_TRUE(r.error) << bad;
    EXPECT_EQ(r.error->language, "MLE-Type") << bad;
  }
  ResultMsg r = call(js_expr("NaN", kInt), {});
  EXPECT_EQ(error_of(r), "Cannot convert value 'NaN' to INT from MLE");
  const ParamType tiny = ty(Tag::kI64, "TINYINT", true);
  EXPECT_EQ(ret(js_expr("255", tiny), {}), Value::u64(255));  // unsigned types
  for (const char *bad : {"256", "-1"}) {
    uint32_t s;
    call(js_expr(bad, tiny), {}, &s);
    EXPECT_EQ(s, u(Outcome::kGuestError)) << bad;
  }
}

TEST_F(MleBodyForms, JsOtherResults) {
  const ParamType json = ty(Tag::kJson, "JSON");
  EXPECT_EQ(ret(js_expr("({a: 1, b: [true]})", json), {}),
            Value::json("{\"a\":1,\"b\":[true]}"));
  EXPECT_EQ(ret(js_expr("'{\"x\": 2}'", json), {}), Value::json("{\"x\":2}"));
  // Oracle: a string that toJSON() gives is JSON text; one that is not
  // (a Date's) fails the conversion.
  EXPECT_EQ(ret(js_expr("({toJSON() { return '\"me\"'; }})", json), {}),
            Value::json("\"me\""));
  for (const char *bad : {"({toJSON() { return 'me'; }})", "new Date(0)", "5"}) {
    uint32_t s;
    const ResultMsg r = call(js_expr(bad, json), {}, &s);
    EXPECT_EQ(s, u(Outcome::kGuestError)) << bad;
    ASSERT_TRUE(r.error.has_value()) << bad;
    EXPECT_EQ(r.error->language, wire::kLanguageType) << bad;
  }
  const ParamType blob = ty(Tag::kBytes, "BLOB");
  EXPECT_EQ(ret(js_expr("new Uint8Array([1, 2, 255])", blob), {}),
            Value::bytes(std::string("\x01\x02\xff", 3)));
  const ParamType dbl = ty(Tag::kF64, "DOUBLE");
  EXPECT_EQ(ret(js_expr("0.5", dbl), {}), Value::f64(0.5));
  EXPECT_EQ(ret(js_expr("'1e3'", dbl), {}), Value::f64(1000));
  // A BigInt for DOUBLE is its nearest double, in both JavaScript workers (Appendix B.7).
  EXPECT_EQ(ret(js_expr("10n", dbl), {}), Value::f64(10));
  const ParamType dec = ty(Tag::kDecimal, "DECIMAL");
  EXPECT_EQ(ret(js_expr("0.1", dec), {}), Value::decimal("0.1"));
  EXPECT_EQ(ret(js_expr("'12.345'", dec), {}), Value::decimal("12.345"));
  EXPECT_EQ(ret(js_expr("({toString() { return 'obj'; }})", kVarchar), {}),
            Value::string("obj"));
  EXPECT_EQ(ret(js_expr("12.5", kVarchar), {}), Value::string("12.5"));
  EXPECT_EQ(ret(js_expr("'01:02:03.5'", ty(Tag::kTime, "TIME")), {}).tag(),
            Tag::kTime);
  EXPECT_EQ(ret(js_expr("new Float32Array([1, 2])", ty(Tag::kVector, "VECTOR")), {}),
            Value::vector({1, 2}));
  for (const auto &[expr, t] : std::vector<std::pair<std::string, ParamType>>{
           {"5", json},
           {"true", json},
           {"'not json'", json},
           {"10n", json},
           {"'abc'", blob},
           {"NaN", dbl},
           {"'x'", dec},
           {"'now'", ty(Tag::kDate, "DATE")}}) {
    uint32_t s;
    ResultMsg r = call(js_expr(expr, t), {}, &s);
    EXPECT_EQ(s, u(Outcome::kGuestError)) << expr;
    EXPECT_TRUE(r.error && r.error->language == "MLE-Type") << expr << ": " << error_of(r);
  }
}

TEST_F(MleBodyForms, JsErrorPositions) {
  // Line 1: the wrapper text before the body is not counted.
  const uint64_t one = prepare("js", "pos1", "null.foo;", {}, std::nullopt);
  ASSERT_NE(one, 0u);
  ResultMsg r = call(one, {});
  ASSERT_TRUE(r.error);
  EXPECT_NE(r.error->message.find("TypeError"), std::string::npos) << r.error->message;
  ASSERT_FALSE(r.error->stack.empty());
  EXPECT_EQ(r.error->stack[0].file, "pos1");
  EXPECT_EQ(r.error->stack[0].line, 1u);
  EXPECT_EQ(r.error->stack[0].column, 1u);
  EXPECT_GE(r.error->stack[0].end_column, r.error->stack[0].column);

  const uint64_t two = prepare("js", "pos2",
                               "let x = 1;\nfunction inner() { return null.bar; }\nreturn inner();",
                               {}, kInt);
  ASSERT_NE(two, 0u);
  r = call(two, {});
  ASSERT_TRUE(r.error);
  ASSERT_GE(r.error->stack.size(), 2u);
  EXPECT_EQ(r.error->stack[0].function, "inner");
  EXPECT_EQ(r.error->stack[0].line, 2u);
  EXPECT_EQ(r.error->stack[0].column, 27u);
  EXPECT_EQ(r.error->stack[1].line, 3u);
}

TEST_F(MleBodyForms, JsCompileErrors) {
  std::string err;
  // As Oracle's (GraalJS) messages: name:line:column (from 0), the line, a caret.
  EXPECT_EQ(prepare("js", "syn", "let x = 1;\nreturn x +;", {}, kInt, &err), 0u);
  EXPECT_EQ(err,
            "SyntaxError: syn:2:10 Expected an operand but found ;\n"
            "return x +;\n"
            "          ^\n");
  // On the first line, the wrapper before the body does not show.
  EXPECT_EQ(prepare("js", "syn1", "return +;", {}, kInt, &err), 0u);
  EXPECT_EQ(err,
            "SyntaxError: syn1:1:8 Expected an operand but found ;\n"
            "return +;\n"
            "        ^\n");
  EXPECT_EQ(prepare("js", "bad", "return 1;", {{"a-b", ParamMode::kIn, kInt}},
                    kInt, &err),
            0u);
  EXPECT_NE(err.find("not a JavaScript identifier"), std::string::npos) << err;
}

TEST_F(MleBodyForms, JsParameterNames) {
  // §9.2: any JavaScript identifier (Unicode ID_Start, ID_Continue), refused only when it is not
  // one, is a reserved word, or is a name of the wrapper's code (MVP review JVML-13, CONF-6).
  std::string err;
  const uint64_t ok = prepare("js", "uni", "return gr\xC3\xB6\xC3\x9F" "e + \xC2\xB5 + a\xE2\x80\xBF" "b;",
                              {{"gr\xC3\xB6\xC3\x9F" "e", ParamMode::kIn, kInt},
                               {"\xC2\xB5", ParamMode::kIn, kInt},
                               {"a\xE2\x80\xBF" "b", ParamMode::kIn, kInt}},
                              kInt, &err);
  ASSERT_NE(ok, 0u) << err;
  EXPECT_EQ(ret(ok, {Value::i64(1), Value::i64(2), Value::i64(3)}), Value::i64(6));
  for (const std::string name : {"$c", "$G", "$r", "$a0", "$a12", "globalThis", "let", "eval", "await"}) {
    EXPECT_EQ(prepare("js", "w", "return 1;", {{name, ParamMode::kIn, kInt}}, kInt, &err), 0u) << name;
    EXPECT_NE(err.find("cannot be the name of a JavaScript parameter"), std::string::npos) << name << ": " << err;
  }
  for (const std::string name : {"a=f()", "a\xE2\x82\xAC" "b", "1a", "a b", "a\xE2\x80\xA8" "b"}) {
    EXPECT_EQ(prepare("js", "n", "return 1;", {{name, ParamMode::kIn, kInt}}, kInt, &err), 0u) << name;
    EXPECT_NE(err.find("is not a JavaScript identifier"), std::string::npos) << name << ": " << err;
  }
  // Wrapper-like names that are not the wrapper's: ordinary parameters.
  const uint64_t near = prepare("js", "near", "return $a + $ab + $c1;",
                                {{"$a", ParamMode::kIn, kInt}, {"$ab", ParamMode::kIn, kInt},
                                 {"$c1", ParamMode::kIn, kInt}},
                                kInt, &err);
  ASSERT_NE(near, 0u) << err;
  EXPECT_EQ(ret(near, {Value::i64(1), Value::i64(2), Value::i64(3)}), Value::i64(6));
}

TEST_F(MleBodyForms, JsAwaitOnlyAtTheTopLevel) {
  // Appendix B.7: await in a comment, a string or a nested async function leaves the body a
  // plain function (a returned promise is not awaited); await at its top level makes it async.
  std::string err;
  const uint64_t plain = prepare("js", "plain",
                                 "// await\nconst f = async () => { await null };\n"
                                 "return Promise.resolve('await ' + typeof f);",
                                 {}, kVarchar, &err);
  ASSERT_NE(plain, 0u) << err;
  EXPECT_EQ(ret(plain, {}), Value::string("[object Promise]"));
  const uint64_t top = prepare("js", "top", "if (true) { return await Promise.resolve('x'); }", {}, kVarchar, &err);
  ASSERT_NE(top, 0u) << err;
  EXPECT_EQ(ret(top, {}), Value::string("x"));
}

TEST_F(MleBodyForms, JsIllFormedStringArgumentRepaired) {
  // §7.1: each maximal subpart of ill-formed UTF-8 becomes one U+FFFD, also for an encoded
  // surrogate, which Java's own decoder makes one U+FFFD of (MVP review CONF-4).
  std::string err;
  const uint64_t f = prepare("js", "cps", "return [...s].map((c) => c.codePointAt(0).toString(16)).join(' ');",
                             {{"s", ParamMode::kIn, kVarchar}}, kVarchar, &err);
  ASSERT_NE(f, 0u) << err;
  struct Case {
    std::string bytes, want;
  };
  for (const Case &c : std::vector<Case>{
           {"a\xED\xA0\x80" "b", "61 fffd fffd fffd 62"},
           {"\xED\xA0\xBD\xED\xB8\x80", "fffd fffd fffd fffd fffd fffd"},
           {"\xED\xA0" "A", "fffd fffd 41"},
           {"\xED\x9F\xBF", "d7ff"},
           {"\xF0\x80\x80", "fffd fffd fffd"},
           {"\xE1\x80" "A", "fffd 41"},
           {"\xC3\xA9\xF0\x9F\x98\x80\xFF", "e9 1f600 fffd"},
           {"plain", "70 6c 61 69 6e"}}) {
    EXPECT_EQ(ret(f, {Value::string(c.bytes)}), Value::string(c.want)) << c.want;
  }
}

TEST_F(MleBodyForms, JsBodyDeclarationsShadowParameters) {
  // Oracle's myfunc: "var x" in the body hides the parameter x (NaN).
  const uint64_t id = prepare("js", "myfunc", "\n  var x\n\n  return 2*x\n",
                              {{"x", ParamMode::kIn, kInt}}, kInt);
  ASSERT_NE(id, 0u);
  ResultMsg r = call(id, {Value::i64(10)});
  EXPECT_EQ(error_of(r), "Cannot convert value 'NaN' to INT from MLE");
  // let/const of a parameter's name is allowed too (a new scope).
  const uint64_t shadow = prepare("js", "sh", "let a = 5; return a;",
                                  {{"a", ParamMode::kIn, kInt}}, kInt);
  ASSERT_NE(shadow, 0u);
  EXPECT_EQ(ret(shadow, {Value::i64(1)}), Value::i64(5));
}

TEST_F(MleBodyForms, JsFrameLimit) {
  // Oracle: at most 1000 frames of routine code; the routine's own frame
  // counts, the worker's helpers do not.
  const uint64_t id = prepare("js", "recursive_sum",
                              "function sum(n) { return n <= 0 ? 0 : n + sum(n - 1); }\n"
                              "return sum(a);",
                              {{"a", ParamMode::kIn, kInt}}, kBigint);
  ASSERT_NE(id, 0u);
  EXPECT_EQ(ret(id, {Value::i64(998)}), Value::i64(998 * 999 / 2));  // 1000 frames
  uint32_t s;
  ResultMsg r = call(id, {Value::i64(999)}, &s);
  EXPECT_EQ(s, u(Outcome::kGuestError));
  EXPECT_EQ(error_of(r), "Maximum frame limit of 1000 exceeded. Frames on stack: 1001.");
  ASSERT_TRUE(r.error);
  EXPECT_EQ(r.error->language, "js");
  // The count starts again with each call.
  EXPECT_EQ(ret(id, {Value::i64(998)}), Value::i64(998 * 999 / 2));
  // Oracle's recursive_sum: sum(1000) recurses to sum(1); 1000 frames + 1.
  const uint64_t oracle = prepare("js", "recursive_sum",
                                  "function sum(n) { if (n <= 1) return n; return n + sum(--n); }\n"
                                  "return sum(my_num);",
                                  {{"my_num", ParamMode::kIn, kInt}}, kInt);
  ASSERT_NE(oracle, 0u);
  EXPECT_EQ(ret(oracle, {Value::i64(100)}), Value::i64(5050));
  r = call(oracle, {Value::i64(1000)}, &s);
  EXPECT_EQ(error_of(r), "Maximum frame limit of 1000 exceeded. Frames on stack: 1001.");
  // With OUT parameters the routine is still one frame.
  const uint64_t out = prepare("js", "rs_out",
                               "function sum(k) { return k <= 0 ? 0 : k + sum(k - 1); }\nr = sum(a);",
                               {{"a", ParamMode::kIn, kInt}, {"r", ParamMode::kOut, kBigint}},
                               std::nullopt);
  ASSERT_NE(out, 0u);
  EXPECT_EQ(call(out, {Value::i64(998), Value::null()}, &s).out_params.size(), 1u);
  r = call(out, {Value::i64(999), Value::null()}, &s);
  EXPECT_EQ(error_of(r), "Maximum frame limit of 1000 exceeded. Frames on stack: 1001.");
  r = call(id, {Value::i64(5000)}, &s);
  EXPECT_EQ(error_of(r), "Maximum frame limit of 1000 exceeded. Frames on stack: 1001.");
}

// ---------------------------------------------------------------- Python

TEST_F(MleBodyForms, PythonFunctionBody) {
  const uint64_t id = prepare("python", "padd", "return a + b",
                              {{"a", ParamMode::kIn, kInt},
                               {"b", ParamMode::kIn, kInt}},
                              kBigint);
  ASSERT_NE(id, 0u);
  EXPECT_EQ(ret(id, {Value::i64(2), Value::i64(40)}), Value::i64(42));
}

TEST_F(MleBodyForms, PythonIndentedBodies) {
  // As written in SQL: "AS $$ return a $$" or an indented block.
  const uint64_t one = prepare("python", "p1", " return a + 1 ",
                               {{"a", ParamMode::kIn, kInt}}, kInt);
  ASSERT_NE(one, 0u);
  EXPECT_EQ(ret(one, {Value::i64(1)}), Value::i64(2));
  const uint64_t block = prepare("python", "p2",
                                 "\n    x = a * 2\n    if x > 0:\n        return x\n    return 0\n",
                                 {{"a", ParamMode::kIn, kInt}}, kInt);
  ASSERT_NE(block, 0u);
  EXPECT_EQ(ret(block, {Value::i64(21)}), Value::i64(42));
}

TEST_F(MleBodyForms, PythonOutAndInout) {
  std::string err;
  const uint64_t id = prepare("python", "pproc",
                              "assert b is None\n"
                              "a = a + 1\n"
                              "b = a * 2\n"
                              "c = c + '!'\n"
                              "if a > 0:\n"
                              "    return\n"
                              "c = 'not reached'",
                              {{"a", ParamMode::kIn, kInt},
                               {"b", ParamMode::kOut, kInt},
                               {"c", ParamMode::kInOut, kVarchar}},
                              std::nullopt, &err);
  ASSERT_NE(id, 0u) << err;
  uint32_t s;
  ResultMsg r = call(id, {Value::i64(20), Value::null(), Value::string("hi")}, &s);
  ASSERT_EQ(s, 0u) << error_of(r);
  ASSERT_EQ(r.out_params.size(), 2u);
  EXPECT_EQ(r.out_params[0].second, Value::i64(42));
  EXPECT_EQ(r.out_params[1].second, Value::string("hi!"));
}

TEST_F(MleBodyForms, PythonErrorsKeepBodyLines) {
  std::string err;
  EXPECT_EQ(prepare("python", "psyn", "x = 1\nreturn (", {}, kInt, &err), 0u);
  EXPECT_EQ(err, "SyntaxError: '(' was never closed (psyn, line 2)");
  const uint64_t id = prepare("python", "pdiv", "x = 1\nreturn x / 0", {}, kInt);
  ASSERT_NE(id, 0u);
  ResultMsg r = call(id, {});
  ASSERT_TRUE(r.error);
  EXPECT_NE(r.error->message.find("ZeroDivisionError"), std::string::npos);
  ASSERT_FALSE(r.error->stack.empty());
  EXPECT_EQ(r.error->stack[0].file, "pdiv");
  EXPECT_EQ(r.error->stack[0].line, 2u);
}

// ---------------------------------------------------------------- Java

TEST_F(MleBodyForms, JavaMethodBody) {
  std::string err;
  const uint64_t id = prepare("java", "jadd", "return a + b;",
                              {{"a", ParamMode::kIn, kInt},
                               {"b", ParamMode::kIn, kBigint}},
                              kBigint, &err);
  ASSERT_NE(id, 0u) << err;
  EXPECT_EQ(ret(id, {Value::i64(2), Value::i64(40)}), Value::i64(42));
  const uint64_t nul = prepare("java", "jnull", "return a == null ? -1 : a;",
                               {{"a", ParamMode::kIn, kInt}}, kInt, &err);
  ASSERT_NE(nul, 0u) << err;
  EXPECT_EQ(ret(nul, {Value::null()}), Value::i64(-1));
  const uint64_t types = prepare(
      "java", "jtypes",
      "return d.add(BigDecimal.ONE) + \"|\" + t.getYear() + \"|\" + v.length;",
      {{"d", ParamMode::kIn, ty(Tag::kDecimal, "DECIMAL")},
       {"t", ParamMode::kIn, ty(Tag::kDatetime, "DATETIME")},
       {"v", ParamMode::kIn, ty(Tag::kVector, "VECTOR")}},
      kVarchar, &err);
  ASSERT_NE(types, 0u) << err;
  EXPECT_EQ(ret(types, {Value::decimal("1.5"), dt(Tag::kDatetime, 2024, 1, 2, 3, 4, 5),
                        Value::vector({1, 2, 3})}),
            Value::string("2.5|2024|3"));
}

TEST_F(MleBodyForms, JavaOutAndInout) {
  std::string err;
  const uint64_t id = prepare("java", "jproc",
                              "if (b[0] != null) throw new IllegalStateException();\n"
                              "b[0] = a * 2;\n"
                              "c[0] = c[0] + \"!\";",
                              {{"a", ParamMode::kIn, kInt},
                               {"b", ParamMode::kOut, kInt},
                               {"c", ParamMode::kInOut, kVarchar}},
                              std::nullopt, &err);
  ASSERT_NE(id, 0u) << err;
  uint32_t s;
  ResultMsg r = call(id, {Value::i64(21), Value::i64(9), Value::string("hi")}, &s);
  ASSERT_EQ(s, 0u) << error_of(r);
  ASSERT_EQ(r.out_params.size(), 2u);
  EXPECT_EQ(r.out_params[0].second, Value::i64(42));
  EXPECT_EQ(r.out_params[1].second, Value::string("hi!"));
}

TEST_F(MleBodyForms, JavaClassForm) {
  const std::string src =
      "import java.util.*;\n"
      "public class Geo {\n"
      "  public static double helper(double x) { return x * x; }\n"
      "  public static double other(double a, double b) { return -1; }\n"
      "  public static double Dist(double a, double b) {\n"
      "    return Math.sqrt(helper(a) + helper(b));\n"
      "  }\n"
      "}";
  std::string err;
  const ParamType dbl = ty(Tag::kF64, "DOUBLE");
  const uint64_t id = prepare("java", "dist", src,
                              {{"a", ParamMode::kIn, dbl}, {"b", ParamMode::kIn, dbl}},
                              dbl, &err);
  ASSERT_NE(id, 0u) << err;
  EXPECT_EQ(ret(id, {Value::f64(3), Value::f64(4)}), Value::f64(5));
  // Two candidates and none named like the routine.
  EXPECT_EQ(prepare("java", "nomatch", src,
                    {{"a", ParamMode::kIn, dbl}, {"b", ParamMode::kIn, dbl}}, dbl,
                    &err),
            0u);
  EXPECT_NE(err.find("name the entry method like the routine"), std::string::npos)
      << err;
}

TEST_F(MleBodyForms, JavaErrorsNameTheRoutine) {
  std::string err;
  EXPECT_EQ(prepare("java", "jsyn", "return a +;", {{"a", ParamMode::kIn, kInt}},
                    kInt, &err),
            0u);
  // The column counts from the start of the body (javac: from 1).
  EXPECT_EQ(err, "jsyn:1:11: illegal start of expression");

  const uint64_t id = prepare("java", "jthrow",
                              "int x = 1;\nthrow new IllegalStateException(\"bad \" + x);",
                              {}, kInt, &err);
  ASSERT_NE(id, 0u) << err;
  ResultMsg r = call(id, {});
  ASSERT_TRUE(r.error);
  EXPECT_NE(r.error->message.find("bad 1"), std::string::npos);
  ASSERT_FALSE(r.error->stack.empty());
  EXPECT_EQ(r.error->stack[0].file, "jthrow");
  EXPECT_EQ(r.error->stack[0].function, "");
  EXPECT_EQ(r.error->stack[0].line, 2u);
}

}  // namespace mle_body_forms_unittest
