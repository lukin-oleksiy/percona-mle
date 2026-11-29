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

package com.percona.mle.worker;

import com.percona.mle.api.MleJson;
import java.math.BigDecimal;
import java.math.BigInteger;
import java.math.RoundingMode;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.time.Instant;
import java.time.LocalDate;
import java.time.LocalDateTime;
import java.util.List;
import java.util.regex.Pattern;
import org.graalvm.polyglot.Context;
import org.graalvm.polyglot.Source;
import org.graalvm.polyglot.Value;

/**
 * JavaScript routines in Oracle MySQL's form (CREATE ... LANGUAGE JAVASCRIPT AS $$ body $$): the
 * body becomes a function whose parameters are the routine's parameters, with Oracle's value
 * conversions (MySQL manual, "JavaScript stored program data types").
 *
 * <p>The wrapper, all on the body's first line so that line numbers match the body:
 *
 * <pre>
 * (function($c){const $G=globalThis;return function $mle$routine($a0,..){"use strict";
 *   const globalThis=Object.create($G);let p0=$c.int($a0),..;const alias=$c.lib("s","lib");..
 *   const $r=(($c,$G)=>{BODY
 * })();return $r;}})
 * </pre>
 *
 * <p>A body that uses await is wrapped as {@code async function $mle$routine(..)} with
 * <code>const $r=await(async($c,$G)=&gt;{BODY</code>. The parameters $c and $G of the arrow
 * function shadow the converters and the real global object in the body.
 *
 * <ul>
 *   <li>globalThis is a fresh object per invocation (S-1): what a call stores there is gone
 *       afterwards; built-ins are reached as usual. Strict mode, as in Oracle.
 *   <li>Arguments are converted inside the wrapper ($c.*), so a call is one host-to-guest call.
 *   <li>The body runs in an arrow function: it can return early, and what it declares shadows the
 *       parameters (Oracle: "var x" in the body hides the parameter x). With OUT and INOUT
 *       parameters the wrapper returns [result, out1, ...]; OUT starts as null.
 *   <li>A body that uses await runs as an async function; the promise has settled when control
 *       returns to the host (pending jobs run then), and {@code settle} reads it.
 * </ul>
 */
final class JsOracle {
  private JsOracle() {}

  /** A prepared routine; prefix is the length of the wrapper text before the body on line 1. */
  record Routine(Value fn, Values.ParamType[] params, int[] outs, Values.ParamType ret, boolean async,
      int prefix, String name) {}

  private static final Pattern AWAIT = Pattern.compile("\\bawait\\b");

  /** The wrapper's argument names ($a0, $a1, ...). */
  private static final Pattern WRAPPER_ARGUMENT = Pattern.compile("\\$a[0-9]+");

  /** Reserved words of strict code, and await (an async body), arguments and eval (not bindable). */
  private static final java.util.Set<String> RESERVED = java.util.Set.of(
      "arguments", "await", "break", "case", "catch", "class", "const", "continue", "debugger", "default",
      "delete", "do", "else", "enum", "eval", "export", "extends", "false", "finally", "for", "function", "if",
      "implements", "import", "in", "instanceof", "interface", "let", "new", "null", "package", "private",
      "protected", "public", "return", "static", "super", "switch", "this", "throw", "true", "try", "typeof",
      "var", "void", "while", "with", "yield");

  /**
   * Why name cannot be a parameter of a body-form routine (§9.2), or null if it can: the wrapper's
   * own names, reserved words, and what is not an identifier (Unicode ID_Start and ID_Continue,
   * with $ and _). Never decided by compiling: names are spliced into the wrapper's source.
   */
  static String badParameterName(String name) {
    if (name.equals("$c") || name.equals("$G") || name.equals("$r") || name.equals("globalThis")
        || WRAPPER_ARGUMENT.matcher(name).matches() || RESERVED.contains(name))
      return "'" + name + "' cannot be the name of a JavaScript parameter";
    return identifier(name) ? null : "'" + name + "' is not a JavaScript identifier";
  }

  static boolean identifier(String s) {
    if (s.isEmpty()) return false;
    for (int i = 0; i < s.length(); ) {
      int cp = s.codePointAt(i);
      boolean ok = cp == '$' || cp == '_' || (i == 0 ? Character.isUnicodeIdentifierStart(cp)
          : cp == 0x200C || cp == 0x200D
              || (Character.isUnicodeIdentifierPart(cp) && !Character.isIdentifierIgnorable(cp)));
      if (!ok) return false;
      i += Character.charCount(cp);
    }
    return true;
  }

  /**
   * Whether a body uses await at its top level (Appendix B.7): a regex pre-filter, then a parse of
   * the body as a plain function in a module, where await is reserved, so that only an await
   * outside async functions fails. A body that fails to parse for another reason is taken as async,
   * as before; its compile reports the error.
   */
  static boolean topLevelAwait(Context c, String body) {
    if (!AWAIT.matcher(body).find()) return false;
    try {
      c.parse(Source.newBuilder("js", "function f(){" + body + "\n}", "await-check.mjs")
          .mimeType("application/javascript+module").buildLiteral());
      return false;
    } catch (org.graalvm.polyglot.PolyglotException e) {
      if (e.isInterrupted() || e.isCancelled() || e.isResourceExhausted()) throw e;
      return true;
    }
  }

  /** Name of the wrapper function around the body's arrow function; its frame
      is not counted against the frame limit (the arrow is the routine's). */
  static final String WRAPPER = "$mle$routine";

  /**
   * Converters used by the wrappers, written in JavaScript; $o holds the session options. Also
   * puts in Date.prototype.toString() and toTimeString() that stand in for Polyglot.DATE_STRINGS'
   * until one of them is first called (datesBridge makes those then, from GraalJS's methods as
   * they are here, before guest code runs).
   */
  static Value helpers(Context c) {
    return c.eval(Source.create("js", """
        (() => {
          const P = Date.prototype, dates = [P, P.toString, P.toTimeString, P.getTime];
          const standIn = {
            toString() { return h.datesBridge(dates, standIn).toString.call(this); },
            toTimeString() { return h.datesBridge(dates, standIn).toTimeString.call(this); },
          };
          // (Assignment keeps the properties' attributes: writable, configurable, not enumerable.)
          P.toString = standIn.toString;
          P.toTimeString = standIn.toTimeString;
          const $o = { int: 0, dec: 0 };
          const big = (a) => typeof a === 'string' || typeof a === 'number' ? BigInt(a) : a;
          const h = {
            $o,
            // Integers come as numbers when safe, else as strings (decided in Java).
            int: (a) => a === null ? null
                : $o.int === 3 ? big(a)
                : $o.int === 1 && typeof a === 'string' ? BigInt(a) : a,
            bit: (a) => a === null ? null : typeof a === 'string' ? BigInt(a) : a,
            dec: (a) => a === null ? null : $o.dec === 1 ? Number(a) : a,
            set: (a) => a === null ? null : new Set(a === '' ? [] : a.split(',')),
            bytes: (a) => a === null ? null : new Uint8Array(new ArrayBuffer(a)),
            vector: (a) => a === null ? null : new Float32Array(new ArrayBuffer(a)),
            json: (a) => a === null ? null : JSON.parse(a),
            date: (a) => a === null ? null : new Date(a),
            settle: (p) => {
              const s = { done: false, ok: false, v: undefined };
              Promise.resolve(p).then((v) => { s.done = true; s.ok = true; s.v = v; },
                                      (e) => { s.done = true; s.v = e; });
              return s;
            },
            rethrow: (e) => { throw e; },
            // USING (Phase 6): a JavaScript library is imported; others come from the host
            // (libBridge: a Python library's module).
            lib: function (s, n) { return this.libBridge(s, n); },
            str: (v) => String(v),
            // MySQL JSON from a JavaScript value, by Oracle's table (JavaScript stored program
            // data types): a string is JSON text (else an error); a scalar of another type is an
            // error; an object whose toJSON() gives a string is that JSON text (a Date's is not
            // JSON: an error), else it is stringified, and one that stringifies to nothing is an
            // error. undefined here means that error; what guest code throws passes through.
            json_text: (v) => {
              const text = (t) => { try { return JSON.stringify(JSON.parse(t)) } catch (e) { return undefined } };
              if (typeof v === 'string') return text(v);
              if (typeof v !== 'object') return undefined;
              if (typeof v.toJSON === 'function') {
                const r = v.toJSON('');
                return typeof r === 'string' ? text(r) : JSON.stringify(r);
              }
              return JSON.stringify(v);
            },
            set_text: (v) => v instanceof Set ? [...v].map(String).join(',') : undefined,
            // Oracle's Table 27.3: a Date, or a string cast to a Date. MySQL's literal forms
            // ('2024-01-31', '2024-01-31 10:00:00.5') are local time in the zone of OPTIONS (ECMAScript
            // reads a date-only string as UTC; a DATE west of UTC would be the day before).
            date_ms: (v) => {
              if (v instanceof Date) return v.getTime();
              if (typeof v !== 'string') return undefined;
              const m = /^(\\d{4}-\\d{2}-\\d{2})(?:[ T](\\d{2}:\\d{2})(?::(\\d{2})(?:\\.(\\d{1,9}))?)?)?$/.exec(v.trim());
              return (m === null ? new Date(v)
                  : new Date(m[1] + 'T' + (m[2] ?? '00:00') + ':' + (m[3] ?? '00') + '.'
                             + (m[4] ?? '').padEnd(3, '0').slice(0, 3))).getTime();
            },
            // YEAR (Table 27.3): a Date's year; a string's 4-digit year; else the integer rules.
            year: (v) => {
              if (v instanceof Date) return v.getFullYear();
              const m = typeof v === 'string' ? /(?<!\\d)\\d{4}(?!\\d)/.exec(v) : null;
              return m === null ? undefined : Number(m[0]);
            },
            // Host access to the bytes needs an ArrayBuffer (typed arrays have no buffer
            // elements in the polyglot API).
            buffer: (v) => v instanceof ArrayBuffer ? v
                : ArrayBuffer.isView(v) ? v.buffer.slice(v.byteOffset, v.byteOffset + v.byteLength) : undefined,
            floats: (v) => {
              const f = v instanceof Float32Array ? v
                  : Array.isArray(v) || (ArrayBuffer.isView(v) && !(v instanceof DataView)) ? Float32Array.from(v) : undefined;
              return f === undefined ? undefined : f.buffer.slice(f.byteOffset, f.byteOffset + f.byteLength);
            },
          };
          return h;
        })()
        """));
  }

  /** The JavaScript converter of an argument of type t, or null if none is needed. */
  private static String converter(Values.ParamType t) {
    if (t.is("SET")) return "set";
    if (t.is("BIT")) return "bit";
    if (t.is("YEAR")) return null;
    return switch (t.tag()) {
      case Wire.T_I64, Wire.T_U64 -> "int";
      case Wire.T_DECIMAL -> "dec";
      case Wire.T_BYTES -> "bytes";
      case Wire.T_VECTOR -> "vector";
      case Wire.T_JSON -> "json";
      case Wire.T_DATE, Wire.T_DATETIME, Wire.T_TIMESTAMP -> "date";
      default -> null;
    };
  }

  /** Compiles a body; throws PolyglotException for syntax errors. */
  static Routine prepare(Context c, Value helpers, String name, String body, List<JavaRoutines.Param> params,
      Values.ParamType ret, java.net.URI uri, List<LibraryFileSystem.Import> imports) {
    int n = params.size();
    StringBuilder pre = new StringBuilder("(function($c){const $G=globalThis;return ");
    // USING (Phase 6): each library is bound to its name or alias, loaded synchronously (once per
    // generation, see LibraryFileSystem); only a body with await is async.
    boolean async = topLevelAwait(c, body);
    if (async) pre.append("async ");
    pre.append("function " + WRAPPER + "(");
    for (int i = 0; i < n; i++) pre.append(i == 0 ? "" : ",").append("$a").append(i);
    pre.append("){\"use strict\";const globalThis=Object.create($G);");
    Values.ParamType[] types = new Values.ParamType[n];
    int outCount = 0;
    for (int i = 0; i < n; i++) {
      JavaRoutines.Param p = params.get(i);
      types[i] = p.type();
      String conv = converter(p.type());
      String init = p.mode() == Wire.MODE_OUT ? "null"
          : conv == null ? "$a" + i : "$c." + conv + "($a" + i + ")";
      pre.append(i == 0 ? "let " : ",").append(p.name()).append('=').append(init);
      if (p.mode() != Wire.MODE_IN) outCount++;
    }
    if (n > 0) pre.append(';');
    int[] outs = new int[outCount];
    // The body runs in an arrow function: it may return early, and its own
    // declarations (Oracle's myfunc: "var x") shadow the parameters.
    for (LibraryFileSystem.Import i : imports)
      pre.append("const ").append(i.binding()).append("=$c.lib(").append(jsString(i.schema())).append(',')
          .append(jsString(i.name())).append(");");
    // $c (the converters, the library bridge) and $G (the real global object) are shadowed in
    // the body: it cannot change how other routines convert values, nor keep state in $G.
    pre.append("const $r=").append(async ? "await(async($c,$G)=>{" : "(($c,$G)=>{");
    StringBuilder post = new StringBuilder("\n");
    if (outCount == 0) {
      post.append("})();return $r;}})");
    } else {
      post.append("})();return[$r");
      for (int i = 0, k = 0; i < n; i++)
        if (params.get(i).mode() != Wire.MODE_IN) {
          outs[k++] = i;
          post.append(',').append(params.get(i).name());
        }
      post.append("];}})");
    }
    String text = pre + body + post;
    Polyglot.prefixes.put(uri, pre.length());  // also for the positions of syntax errors
    Value factory = c.eval(Source.newBuilder("js", text, name).uri(uri).buildLiteral());
    return new Routine(factory.execute(helpers), types, outs, ret, async, pre.length(), name);
  }

  static String jsString(String s) {
    // Control characters and the line separators end a string literal's line.
    StringBuilder b = new StringBuilder("\"");
    for (int i = 0; i < s.length(); i++) {
      char c = s.charAt(i);
      if (c == '\\' || c == '"') b.append('\\').append(c);
      else if (c < 0x20 || c == 0x7f || c == 0x2028 || c == 0x2029) b.append(String.format("\\u%04x", (int) c));
      else b.append(c);
    }
    return b.append('"').toString();
  }

  // ------------------------------------------------------------ arguments

  private static final long MAX_SAFE = (1L << 53) - 1;

  /** A neutral argument in the form the wrapper's converter takes. */
  static Object hostForm(Object v, Values.ParamType t, Options o) {
    return switch (v) {
      case null -> null;
      case Long l -> {
        if (t.is("YEAR")) yield l;
        if (t.is("BIT")) yield (l >= -MAX_SAFE && l <= MAX_SAFE) ? (Object) l : Long.toUnsignedString(l);
        if (o.integerType == Options.INT_STRING) yield l.toString();
        yield (l >= -MAX_SAFE && l <= MAX_SAFE) ? (Object) l : l.toString();
      }
      case BigInteger b -> b.toString();
      case BigDecimal d -> d.toPlainString();
      case MleJson j -> j.text();
      case byte[] b -> ByteBuffer.wrap(b);
      case Values.VectorRef ref -> {
        ByteBuffer bb = ByteBuffer.allocate(ref.dims() * 4).order(ByteOrder.LITTLE_ENDIAN);
        java.lang.foreign.MemorySegment.ofBuffer(bb).copyFrom(ref.data());
        yield bb;
      }
      case Values.Temporal tm -> switch (tm.tag()) {
        case Wire.T_TIME -> formatTime(tm);
        // Oracle's rules (Values.Temporal.jsMillis): a zero date is an invalid Date.
        default -> tm.jsMillis(o.times);
      };
      // An instant, as a Date is; the zero timestamp is an invalid Date.
      case Values.Timestamp ts -> ts.zero() ? Double.NaN : (double) ts.millis();
      default -> v;  // Double, Float, String
    };
  }

  private static String formatTime(Values.Temporal t) {
    return String.format("%s%02d:%02d:%02d%s", t.negative() ? "-" : "", t.hour(), t.minute(), t.second(),
        t.micro() == 0 ? "" : String.format(".%06d", t.micro()));
  }

  // ------------------------------------------------------------ results

  static Values.ConversionException cannot(Value v, Values.ParamType t, Value helpers) {
    String shown;
    try {
      shown = v.isString() ? v.asString() : helpers.getMember("str").execute(v).asString();
    } catch (RuntimeException e) {
      shown = String.valueOf(v);
    }
    return new Values.ConversionException(
        "Cannot convert value '" + shown + "' to " + t.shownName() + " from MLE");
  }

  /** Integer range of a SQL integer type: {min, max}. */
  private static BigInteger[] range(Values.ParamType t) {
    int bits = t.intBits() != 0 ? t.intBits() : 64;
    if (t.unsigned() || t.tag() == Wire.T_U64)
      return new BigInteger[] {BigInteger.ZERO, BigInteger.ONE.shiftLeft(bits).subtract(BigInteger.ONE)};
    return new BigInteger[] {BigInteger.ONE.shiftLeft(bits - 1).negate(),
        BigInteger.ONE.shiftLeft(bits - 1).subtract(BigInteger.ONE)};
  }

  private static final BigDecimal HALF = new BigDecimal("0.5");

  /** Decimal notation as JavaScript's Number() reads it: no hex, Infinity, NaN or suffixes. */
  private static final Pattern DECIMAL_LITERAL = Pattern.compile("[+-]?([0-9]+\\.?[0-9]*|\\.[0-9]+)([eE][+-]?[0-9]+)?");

  /** JavaScript's Math.round of a finite number: the nearest integer, a half towards +Infinity. */
  static BigInteger mathRound(double d) {
    double floor = Math.floor(d);
    BigInteger b = new BigDecimal(floor).toBigInteger();
    return d - floor >= 0.5 ? b.add(BigInteger.ONE) : b;  // d - floor is exact
  }

  private static boolean isJsSpace(char c) {
    return c == 0x20 || (c >= 0x09 && c <= 0x0d) || c == 0xa0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200a)
        || c == 0x2028 || c == 0x2029 || c == 0x202f || c == 0x205f || c == 0x3000 || c == 0xfeff;
  }

  /** s without the white space and line terminators that JavaScript's Number() strips. */
  static String jsTrim(String s) {
    int a = 0, b = s.length();
    while (a < b && isJsSpace(s.charAt(a))) a++;
    while (b > a && isJsSpace(s.charAt(b - 1))) b--;
    return s.substring(a, b);
  }

  /** The number a string holds in decimal notation (JavaScript white space around it allowed), or null. */
  private static BigDecimal decimalLiteral(String s) {
    String text = jsTrim(s);
    if (!DECIMAL_LITERAL.matcher(text).matches()) return null;
    try {
      return new BigDecimal(text);
    } catch (NumberFormatException e) {
      return null;  // an exponent beyond int
    }
  }

  private static boolean isBigInt(Value v) {
    Value meta = v.getMetaObject();
    return meta != null && "bigint".equals(meta.getMetaSimpleName());
  }

  /** A JavaScript result (or OUT value) as a Java value of the SQL type t (Oracle's rules). */
  static Object toJava(Value v, Values.ParamType t, Options o, Value h) {
    if (v == null || v.isNull()) return null;  // null and undefined
    // Fast paths first: the common results need no meta object (a slow call).
    switch (t.tag()) {
      case Wire.T_I64, Wire.T_U64 -> {
        if (v.fitsInLong() && !t.is("SET")) {
          long l = v.asLong();  // a Number with an integral value, or a BigInt
          if (t.typeName().isEmpty() || t.is("BIGINT")) {
            if (!t.unsigned() && t.tag() == Wire.T_I64) return l;
            if (l >= 0) return l;
          }
          BigInteger[] r = range(t);
          BigInteger b = BigInteger.valueOf(l);
          if (b.compareTo(r[0]) < 0 || b.compareTo(r[1]) > 0) throw cannot(v, t, h);
          return l;
        }
      }
      case Wire.T_STRING -> {
        if (v.isString() && !t.is("SET")) return v.asString();
      }
      case Wire.T_F64, Wire.T_F32 -> {
        // A Number, or a BigInt that is exactly a double: the value either way (MVP review JVML-14).
        if (v.fitsInDouble()) {
          double d = v.asDouble();
          if (!Double.isFinite(d)) throw cannot(v, t, h);
          return d;
        }
      }
      case Wire.T_DECIMAL -> {
        // An integral Number or a BigInt in long range: the same BigDecimal as by its text.
        if (v.fitsInLong()) return BigDecimal.valueOf(v.asLong());
      }
      default -> {}
    }
    if (t.is("SET") || t.is("ENUM")) {
      // Oracle's Table 27.7: a string for either, a Set for SET (its members, comma-separated);
      // anything else is a conversion error (MVP review JVML-11).
      if (v.isString()) return v.asString();
      if (t.is("SET")) {
        Value s = h.getMember("set_text").execute(v);
        if (s.isString()) return s.asString();
      }
      throw cannot(v, t, h);
    }
    if (t.is("YEAR")) {
      Value y = h.getMember("year").execute(v);
      if (!y.isNull()) v = y;
    }
    switch (t.tag()) {
      case Wire.T_I64, Wire.T_U64 -> {
        BigInteger b;
        if (v.isBoolean()) {
          b = v.asBoolean() ? BigInteger.ONE : BigInteger.ZERO;
        } else if (v.isNumber() && v.fitsInBigInteger()) {
          b = v.asBigInteger();  // integral Numbers and BigInts
        } else if (v.isNumber() && v.fitsInDouble()) {
          double d = v.asDouble();
          if (!Double.isFinite(d)) throw cannot(v, t, h);
          b = mathRound(d);
        } else if (v.isString()) {
          // "Parse as number and round to Integer": rounded as Math.round rounds.
          BigDecimal d = decimalLiteral(v.asString());
          // A value far outside every range is not expanded (1e999999999 would be a billion digits).
          if (d == null || d.precision() - d.scale() > 40) throw cannot(v, t, h);
          BigDecimal floor = d.setScale(0, RoundingMode.FLOOR);
          b = floor.toBigInteger();
          if (d.subtract(floor).compareTo(HALF) >= 0) b = b.add(BigInteger.ONE);
        } else {
          throw cannot(v, t, h);
        }
        BigInteger[] r = range(t);
        if (b.compareTo(r[0]) < 0 || b.compareTo(r[1]) > 0) throw cannot(v, t, h);
        return b.bitLength() < 64 ? (Object) b.longValue() : b;
      }
      case Wire.T_F64, Wire.T_F32 -> {
        double d;
        if (v.isBoolean()) d = v.asBoolean() ? 1 : 0;
        else if (v.isNumber() && isBigInt(v)) d = v.asBigInteger().doubleValue();  // nearest; Infinity is out of range
        else if (v.isNumber() && v.fitsInDouble()) d = v.asDouble();
        else if (v.isString()) {
          String text = jsTrim(v.asString());
          if (!DECIMAL_LITERAL.matcher(text).matches()) throw cannot(v, t, h);
          d = Double.parseDouble(text);
        } else throw cannot(v, t, h);
        if (!Double.isFinite(d)) throw cannot(v, t, h);
        return d;
      }
      case Wire.T_DECIMAL -> {
        try {
          if (v.isBoolean()) return v.asBoolean() ? BigDecimal.ONE : BigDecimal.ZERO;
          if (v.isNumber() && isBigInt(v)) return new BigDecimal(v.asBigInteger());
          if (v.isNumber() || v.isString()) {
            if (v.isNumber() && v.fitsInDouble() && !Double.isFinite(v.asDouble())) throw cannot(v, t, h);
            String s = v.isString() ? jsTrim(v.asString()) : h.getMember("str").execute(v).asString();
            return new BigDecimal(s);
          }
        } catch (NumberFormatException e) {
          throw cannot(v, t, h);
        }
        throw cannot(v, t, h);
      }
      case Wire.T_STRING -> {
        return v.isString() ? v.asString() : h.getMember("str").execute(v).asString();
      }
      case Wire.T_JSON -> {
        // An exception of guest code (a toJSON that throws, a BigInt in a container) passes
        // through as it is.
        Value s = h.getMember("json_text").execute(v);
        if (s.isNull()) throw cannot(v, t, h);
        return new MleJson(s.asString());
      }
      case Wire.T_BYTES -> {
        Value u = h.getMember("buffer").execute(v);
        if (u.isNull()) throw cannot(v, t, h);
        byte[] b = new byte[Math.toIntExact(u.getBufferSize())];
        u.readBuffer(0, b, 0, b.length);
        return b;
      }
      case Wire.T_VECTOR -> {
        Value f = h.getMember("floats").execute(v);
        if (f.isNull()) throw cannot(v, t, h);
        long bytes = f.getBufferSize();
        byte[] raw = new byte[Math.toIntExact(bytes)];
        f.readBuffer(0, raw, 0, raw.length);
        float[] out = new float[raw.length / 4];
        ByteBuffer.wrap(raw).order(ByteOrder.LITTLE_ENDIAN).asFloatBuffer().get(out);
        return out;
      }
      case Wire.T_DATE, Wire.T_DATETIME, Wire.T_TIMESTAMP -> {
        Value ms = h.getMember("date_ms").execute(v);
        if (ms.isNull() || !Double.isFinite(ms.asDouble())) throw cannot(v, t, h);
        if (t.tag() == Wire.T_TIMESTAMP) return Instant.ofEpochMilli((long) ms.asDouble());
        long millis = (long) ms.asDouble();
        // A DATE keeps the Date's value with the time part rounded off to the closest second
        // (Oracle's Table 27.3), so 23:59:59.5 is the next day.
        if (t.tag() == Wire.T_DATE) millis = Math.floorDiv(millis + 500, 1000L) * 1000L;
        LocalDateTime dt = o.times.localDateTime(Math.floorDiv(millis, 1000L), (int) Math.floorMod(millis, 1000L) * 1_000_000);
        return t.tag() == Wire.T_DATE ? dt.toLocalDate() : dt;
      }
      case Wire.T_TIME -> {
        return Polyglot.parseTime(v.isString() ? v.asString() : h.getMember("str").execute(v).asString(), t);
      }
      default -> throw cannot(v, t, h);
    }
  }
}
