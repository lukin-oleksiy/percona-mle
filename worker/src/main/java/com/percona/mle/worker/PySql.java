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
import com.percona.mle.api.MleSqlException;
import com.percona.mle.sql.Column;
import com.percona.mle.sql.Functions;
import com.percona.mle.sql.SqlOptions;
import java.math.BigDecimal;
import java.math.BigInteger;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.time.Duration;
import java.time.LocalDate;
import java.time.LocalDateTime;
import java.time.LocalTime;
import java.util.List;
import java.util.Map;
import org.graalvm.polyglot.Context;
import org.graalvm.polyglot.PolyglotException;
import org.graalvm.polyglot.Source;
import org.graalvm.polyglot.Value;
import org.graalvm.polyglot.proxy.ProxyExecutable;
import org.graalvm.polyglot.proxy.ProxyObject;

/**
 * The Python SQL API: Oracle's object model (the same Java core as JavaScript's) with snake_case
 * names (session.run_sql, result.fetch_one, row.get_field ...; the camelCase names work too) and
 * the globals session, mysql, SqlError, import_library and import_js in every Python routine.
 *
 * <p>Values: int (all integers, exact), float, decimal.Decimal (float with decimalType NUMBER),
 * str, bytes, JSON parsed (dict, list ...), datetime.date, datetime.datetime (DATETIME naive; TIMESTAMP
 * aware, in the zone of OPTIONS: Appendix B.4), datetime.timedelta (TIME), numpy.float32 arrays for VECTOR (array.array('f') without
 * numpy); NULL and a zero date are None (a Java null: "is None" holds, its type shows as
 * ForeignNone). Parameters: the same types (an aware datetime is a TIMESTAMP, a naive one a
 * DATETIME), plus bool, set (text), list/tuple/dict
 * (JSON; not for VECTOR columns), numpy arrays and array.array (VECTOR), bytearray/memoryview (bytes).
 */
final class PySql implements GuestSql.Lang {
  private final Options options;
  private final Value list;
  private final Value bigint;
  private final Value decimal;
  private final Value bytes;
  private final Value vector;
  private final Value json;
  private final Value date;
  private final Value datetime;
  private final Value timestamp;
  private final Value setZone;
  private final Value timedelta;
  private final Value kind;
  private final Value throwSql;
  private final Value throwError;

  /** Python libraries (Phase 6): a module from a body, cached per worker; a global binding. */
  final Value loadLibrary;
  final Value bind;

  private final Context context;

  PySql(Context c, Options options, ProxyExecutable library, ProxyExecutable importJs) {
    this.options = options;
    this.context = c;
    GuestSql.GSession session = new GuestSql.GSession(this);
    Map<String, Object> bridge = Map.of(
        "session", session,
        "rand", (ProxyExecutable) a -> Functions.rand(),
        "sleep", (ProxyExecutable) a -> Functions.sleep(a[0].asDouble()),
        "uuid", (ProxyExecutable) a -> Functions.uuid(),
        "isUUID", (ProxyExecutable) a -> Functions.isUUID(a[0].isNull() ? null : a[0].asString()),
        "arg", (ProxyExecutable) a -> new GuestSql.GArgument(this, a.length == 0 ? null : a[0]),
        "library", library,
        "importJs", importJs);
    Value h = c.eval(Source.create("python", PRELUDE)).execute(ProxyObject.fromMap(bridge));
    list = h.getHashValue("list");
    bigint = h.getHashValue("bigint");
    decimal = h.getHashValue("decimal");
    bytes = h.getHashValue("bytes");
    vector = h.getHashValue("vector");
    json = h.getHashValue("json");
    date = h.getHashValue("date");
    datetime = h.getHashValue("datetime");
    timestamp = h.getHashValue("timestamp");
    setZone = h.getHashValue("set_zone");
    timedelta = h.getHashValue("timedelta");
    kind = h.getHashValue("kind");
    throwSql = h.getHashValue("throw_sql");
    throwError = h.getHashValue("throw_error");
    loadLibrary = h.getHashValue("load_library");
    bind = h.getHashValue("bind");
  }

  private static final String PRELUDE = """
      import array as _mle_array, datetime as _mle_dt, decimal as _mle_decimal, json as _mle_json
      import math as _mle_math, types as _mle_types

      class SqlError(Exception):
          \"""Oracle's SqlError(sql_state, message, error_number). Raised, MySQL raises it like
          SIGNAL; errors of SQL statements are SqlErrors too (code, sql_state, message).\"""
          def __init__(self, sql_state=None, message='', error_number=None):
              for n, v in (('sql_state', sql_state), ('error_number', error_number)):
                  if isinstance(v, float) and not _mle_math.isfinite(v):
                      raise TypeError('SqlError: ' + n + ' must be a finite number')
              if sql_state is None:
                  state = '45000'
              elif isinstance(sql_state, (int, float)) and not isinstance(sql_state, bool):
                  state = str(int(sql_state)).rjust(5, '0')
              else:
                  state = str(sql_state)
              self.message = '' if message is None else str(message)
              super().__init__(self.message)
              self.sql_state = state
              self.sqlState = state
              self.code = 1644 if error_number is None else int(error_number)
              self.row = None  # execute_many: the failing row (exp note 51)
              setattr(self, '$mle$sql', True)

          def __str__(self):
              return ('SqlError: Error code: %d Error state: %s Error message: %s'
                      % (self.code, self.sql_state, self.message))

      def _mle_sql_api(B):
          types = ('TINYINT', 'SMALLINT', 'MEDIUMINT', 'INT', 'BIGINT', 'BIT', 'FLOAT', 'DOUBLE', 'DECIMAL', 'JSON',
                   'STRING', 'BYTES', 'TIME', 'DATE', 'DATETIME', 'TIMESTAMP', 'SET', 'ENUM', 'GEOMETRY', 'VECTOR')
          ns = _mle_types.SimpleNamespace
          is_uuid = lambda v: B.isUUID(None if v is None else str(v))
          mysql = ns(
              rand=lambda: B.rand(), sleep=lambda s: B.sleep(float(s)), uuid=lambda: B.uuid(),
              is_uuid=is_uuid, isUUID=is_uuid, arg=lambda *v: B.arg(*v),
              IntegerType=ns(BIGINT='BIGINT', STRING='STRING', UNSAFE_BIGINT='UNSAFE_BIGINT',
                             UNSAFE_STRING='UNSAFE_STRING'),
              DecimalType=ns(STRING='STRING', NUMBER='NUMBER'),
              Type=ns(**{t: t for t in types}),
              SQLError=SqlError, SqlError=SqlError)
          # Database libraries (Phase 6): import_library('/db/lib') or ('db.lib') gives the
          # library's module (a Python module, or a JavaScript library's namespace).
          def import_library(path):
              p = str(path).strip('/').replace('/', '.')
              schema, _, name = p.partition('.')
              if not name:
                  raise ValueError("a library is '/schema/name' or 'schema.name', not %r" % path)
              return B.library(schema, name)

          # import_js('lodash'): npm packages (Phase 6) from Python.
          def import_js(name):
              return B.importJs(str(name))

          _mle_globals.update(session=B.session, mysql=mysql, SqlError=SqlError, import_library=import_library,
                              import_js=import_js)

          cache = {}

          def load_library(key, h, src):
              hit = cache.get(key)
              if hit is not None and hit[0] == h:
                  return hit[1]
              m = _mle_types.ModuleType(key)
              m.__dict__.update(_mle_globals)
              # Cached before it runs (as sys.modules): libraries that import each other get the
              # partly initialised module instead of recursing.
              cache[key] = (h, m)
              try:
                  exec(_mle_compile(_mle_ast.parse(src, key), key, key), m.__dict__)
              except BaseException:
                  del cache[key]
                  raise
              return m

          def bind(fn, name, value):
              # Body-form routines get fresh globals per call from a prepared dict (Phase 7).
              (fn.__mle_base__ if hasattr(fn, '__mle_base__') else fn.__globals__)[name] = value

          def throw_sql(code, state, message, row=-1, id=None):
              # id: of a statement's error as mysqld sent it; the routine hands the error back by it.
              e = SqlError(state, message, code)
              if row >= 0:
                  e.row = row
              if id:
                  setattr(e, '$mle$id', id)
              raise e

          def throw_error(message, type_error):
              raise (TypeError if type_error else RuntimeError)(message)

          def vector(s):
              data = s.encode('latin-1')
              try:
                  import numpy
                  return numpy.frombuffer(data, dtype=numpy.float32).copy()
              except ImportError:
                  return _mle_array.array('f', data)

          def floats(v):
              # A 1-dimensional sequence of numbers as float32 bytes (latin-1 text for Java).
              try:
                  import numpy
                  return numpy.asarray(v, dtype=numpy.float32).tobytes().decode('latin-1')
              except ImportError:
                  return _mle_array.array('f', v).tobytes().decode('latin-1')

          # TIMESTAMP (Appendix B.4): an aware datetime in the zone of OPTIONS, made when first
          # needed (zoneinfo reads the zone data): an offset is a fixed timezone, +00:00 is
          # timezone(timedelta(0)), a name is zoneinfo.ZoneInfo. The CPython worker makes the same
          # objects, so both print alike.
          zone = {'name': '+00:00', 'tz': None}
          epoch = _mle_dt.datetime(1970, 1, 1, tzinfo=_mle_dt.timezone.utc)
          one_us = _mle_dt.timedelta(microseconds=1)

          def set_zone(name):
              if zone['name'] != name:
                  zone['name'], zone['tz'] = name, None

          def tz():
              t = zone['tz']
              if t is None:
                  name = zone['name']
                  if name[:1] in ('+', '-'):
                      h, m = name[1:].split(':')
                      d = _mle_dt.timedelta(hours=int(h), minutes=int(m))
                      t = _mle_dt.timezone(-d if name[0] == '-' else d)
                  else:
                      import zoneinfo
                      t = zoneinfo.ZoneInfo(name)
                  zone['tz'] = t
              return t

          def timestamp(y, mo, d, h, mi, s, us, fold):
              # An instant as an aware datetime: its local fields (Java computes them in the zone of
              # OPTIONS) and fold, as datetime.fromtimestamp(t, tz) makes it. Built directly: an ISO
              # text to parse cost GraalPy more than the rest of a row (protocol-review.md §17).
              return _mle_dt.datetime(y, mo, d, h, mi, s, us, zone['tz'] or tz(), fold=fold)

          # A parameter as Java sees it: (kind, value). 0 None, 1 bool, 2 str, 3 int (64 bits),
          # 4 float, 5 big int (text), 7 VECTOR (float32 bytes as latin-1 text), 8 bytes (latin-1
          # text), 9 JSON text, 10 Decimal (text), 11 naive datetime, 12 date, 13 timedelta (us),
          # 14 time, 15 aware datetime (microseconds since the epoch: a TIMESTAMP).
          def kind(v):
              if v is None: return (0, None)
              if isinstance(v, bool): return (1, v)
              if isinstance(v, int): return (3, v) if -2**63 <= v < 2**63 else (5, str(v))
              if isinstance(v, float):
                  if not _mle_math.isfinite(v): raise TypeError('cannot bind ' + repr(v))
                  return (4, v)
              if isinstance(v, str): return (2, v)
              if isinstance(v, _mle_decimal.Decimal):
                  if not v.is_finite(): raise TypeError('cannot bind ' + str(v))
                  return (10, str(v))
              if isinstance(v, _mle_dt.datetime):
                  if v.utcoffset() is not None: return (15, (v - epoch) // one_us)
                  return (11, v.isoformat())
              if isinstance(v, _mle_dt.date): return (12, v.isoformat())
              if isinstance(v, _mle_dt.timedelta): return (13, (v.days * 86400 + v.seconds) * 1000000 + v.microseconds)
              if isinstance(v, _mle_dt.time): return (14, v.replace(tzinfo=None).isoformat())
              if isinstance(v, (bytes, bytearray, memoryview)): return (8, bytes(v).decode('latin-1'))
              if isinstance(v, _mle_array.array): return (7, floats(v))
              if type(v).__module__ == 'numpy':
                  if getattr(v, 'ndim', None) == 0: return kind(v.item())
                  if getattr(v, 'ndim', None) == 1: return (7, floats(v))
              if isinstance(v, (set, frozenset)): return (2, ','.join(map(str, v)))
              if isinstance(v, (list, tuple, dict)): return (9, _mle_json.dumps(v))
              raise TypeError('cannot bind a value of type ' + type(v).__name__)

          def timedelta(us):
              return _mle_dt.timedelta(microseconds=us)

          return {
              'list': lambda a: list(a), 'bigint': lambda s: int(s), 'decimal': _mle_decimal.Decimal,
              'bytes': lambda s: s.encode('latin-1'), 'vector': vector, 'json': _mle_json.loads,
              'date': _mle_dt.date, 'datetime': _mle_dt.datetime,
              'timestamp': timestamp, 'set_zone': set_zone, 'timedelta': timedelta, 'kind': kind, 'throw_sql': throw_sql, 'throw_error': throw_error,
              'load_library': load_library, 'bind': bind,
          }

      _mle_sql_api
      """;

  // ------------------------------------------------------------ Lang

  @Override
  public Object list(List<?> elements) {
    return list.execute((Object) elements.toArray());
  }

  @Override
  public RuntimeException sqlError(MleSqlException e) {
    try {
      throwSql.execute(e.getErrorCode(), e.getSqlState(), e.getMessage(), e.getRow(),
          Dispatcher.guestErrorId(e));
    } catch (PolyglotException p) {
      return p;
    }
    return e;
  }

  @Override
  public RuntimeException error(RuntimeException e) {
    boolean type = e instanceof IllegalArgumentException || e instanceof Values.ConversionException;
    try {
      throwError.execute(String.valueOf(e.getMessage()), type);
    } catch (PolyglotException p) {
      return p;
    }
    return e;
  }

  /** A GPyRow (row['label'] works). */
  @Override
  public Object row(com.percona.mle.sql.Row row) {
    return new GuestSql.GPyRow(this, row);
  }

  /** snake_case (run_sql) as the API's camelCase (runSql); names starting with _ unchanged. */
  @Override
  public String member(String name) {
    if (name.indexOf('_') < 0 || name.startsWith("_")) return name;
    StringBuilder b = new StringBuilder(name.length());
    boolean up = false;
    for (int i = 0; i < name.length(); i++) {
      char ch = name.charAt(i);
      if (ch == '_') {
        up = true;
      } else {
        b.append(up ? Character.toUpperCase(ch) : ch);
        up = false;
      }
    }
    return b.toString();
  }

  /** A dict of options; keys in camelCase or snake_case (pass_result_to_client). */
  @Override
  public SqlOptions options(Value v) {
    if (v == null || v.isNull()) return null;
    if (!v.hasHashEntries()) throw new IllegalArgumentException("options must be a dict");
    SqlOptions o = new SqlOptions();
    Value keys = v.getHashKeysIterator();
    while (keys.hasIteratorNextElement()) {
      Value k = keys.getIteratorNextElement();
      Value x = v.getHashValue(k);
      if (x.isNull()) continue;
      o.set(member(k.asString()), x.isBoolean() ? (Object) x.asBoolean() : x.isString() ? x.asString() : x.toString());
    }
    return o;
  }

  /** The session's decimal_type: DECIMAL as Decimal (string, the default) or as float (number). */
  @Override
  public SqlOptions defaults() {
    return new SqlOptions().decimalType(SqlOptions.DECIMAL_TYPES.get(options.decimalType));
  }

  // ------------------------------------------------------------ columns (numpy)

  private Value helper(String name) {
    return context.getBindings("python").getMember("_mle_helpers").getHashValue(name);
  }

  /**
   * fetch_columns (Phase 7, S-14): VECTOR columns as one n x d float32 numpy matrix, integer
   * and floating-point columns as numpy int64/float64 arrays (one copy each), other columns (or
   * columns with NULLs) as lists of Python values; a dict by column label. When the row count is
   * known (mysqld buffered the result) the arrays are allocated first and each chunk is copied
   * into them while it is decoded from the mailbox (exp note 44 step 3): no float[] per VECTOR.
   */
  @Override
  public Object columns(com.percona.mle.sql.SqlResult r, List<String> names) {
    long count = r.remainingRows();
    if (count < 0 || count > Integer.MAX_VALUE) return columnsOfRows(r, names);
    int n = (int) count;
    Map<Integer, ColumnBuilder> byIndex = new java.util.LinkedHashMap<>();
    for (String name : names) byIndex.computeIfAbsent(GuestSql.columnIndex(r, name), i -> new ColumnBuilder(r, i, n));
    ColumnBuilder[] builders = byIndex.values().toArray(new ColumnBuilder[0]);
    int[] at = new int[1];
    r.fetchRemainingRaw(row -> {
      if (at[0] >= n) throw new IllegalStateException("more rows than the result announced");
      for (ColumnBuilder b : builders) b.add(at[0], row[b.index]);
      at[0]++;
    });
    if (at[0] != n) throw new IllegalStateException("fewer rows than the result announced");
    Value dict = helper("dict").execute();
    for (String name : names) dict.putHashEntry(name, byIndex.get(GuestSql.columnIndex(r, name)).finish());
    return dict;
  }

  /** One column of fetch_columns, filled row by row: a numpy array while it can be, else a list. */
  private final class ColumnBuilder {
    private static final int UNDECIDED = 0, MATRIX = 1, LONGS = 2, DOUBLES = 3, LIST = 4;
    final int index;
    private final int n;
    private final com.percona.mle.sql.Column column;
    private final SqlOptions options;
    private int kind;
    private int dims;
    private Value array;
    private java.lang.foreign.MemorySegment m;
    private List<Object> values;

    ColumnBuilder(com.percona.mle.sql.SqlResult r, int index, int n) {
      this.index = index;
      this.n = n;
      this.column = r.getColumns().get(index);
      this.options = r.getOptions();
      this.kind = n == 0 ? LIST : UNDECIDED;
      if (n == 0) values = List.of();
    }

    @SuppressWarnings("restricted")  // the arrays' own memory, as numpy reports it
    void add(int k, Object v) {
      if (kind == UNDECIDED) start(v);
      switch (kind) {
        case MATRIX -> {
          java.lang.foreign.MemorySegment src = segment(v);
          if (src != null && src.byteSize() == dims * 4L) {
            java.lang.foreign.MemorySegment.copy(src, 0, m, (long) k * dims * 4, dims * 4L);
            return;
          }
        }
        case LONGS -> {
          if (v instanceof Long l) {
            m.setAtIndex(java.lang.foreign.ValueLayout.JAVA_LONG_UNALIGNED, k, l);
            return;
          }
        }
        case DOUBLES -> {
          if (v instanceof Double || v instanceof Float || v instanceof Long) {
            m.setAtIndex(java.lang.foreign.ValueLayout.JAVA_DOUBLE_UNALIGNED, k, ((Number) v).doubleValue());
            return;
          }
        }
        default -> {
          values.add(listValue(v));
          return;
        }
      }
      toList(k);  // a NULL, or another dimension: rare
      values.add(listValue(v));
    }

    /** The first row decides; without numpy, lists. */
    @SuppressWarnings("restricted")
    private void start(Object v) {
      try {
        if (segment(v) instanceof java.lang.foreign.MemorySegment s) {
          dims = (int) (s.byteSize() / 4);
          Value t = helper("numpy_matrix").execute(n, dims);
          m = java.lang.foreign.MemorySegment.ofAddress(t.getArrayElement(1).asLong()).reinterpret((long) n * dims * 4);
          array = t.getArrayElement(0);
          kind = MATRIX;
          return;
        }
        if (v instanceof Long || v instanceof Double || v instanceof Float) {
          boolean longs = v instanceof Long;
          Value t = helper("numpy_numbers").execute(n, longs ? "i" : "f");
          m = java.lang.foreign.MemorySegment.ofAddress(t.getArrayElement(1).asLong()).reinterpret(n * 8L);
          array = t.getArrayElement(0);
          kind = longs ? LONGS : DOUBLES;
          return;
        }
      } catch (PolyglotException e) {
        if (!String.valueOf(e.getMessage()).contains("No module named")) throw e;  // no numpy: lists
      }
      kind = LIST;
      values = new java.util.ArrayList<>(n);
    }

    /** The first k values, copied into the array so far, as a list from now on. */
    private void toList(int k) {
      values = new java.util.ArrayList<>(n);
      for (int j = 0; j < k; j++)
        values.add(listValue(switch (kind) {
          case MATRIX -> m.asSlice((long) j * dims * 4, dims * 4L).toArray(java.lang.foreign.ValueLayout.JAVA_FLOAT_UNALIGNED);
          case LONGS -> m.getAtIndex(java.lang.foreign.ValueLayout.JAVA_LONG_UNALIGNED, j);
          default -> m.getAtIndex(java.lang.foreign.ValueLayout.JAVA_DOUBLE_UNALIGNED, j);
        }));
      kind = LIST;
      array = null;
      m = null;
    }

    private Object listValue(Object v) {
      if (v instanceof java.lang.foreign.MemorySegment s) v = s.toArray(java.lang.foreign.ValueLayout.JAVA_FLOAT_UNALIGNED);
      return v == null ? null : value(v, column, options);
    }

    Object finish() {
      return kind == LIST ? list(values) : array;
    }
  }

  /** A VECTOR value from a RowSink (float[] or the mailbox's bytes), or null for anything else. */
  private static java.lang.foreign.MemorySegment segment(Object v) {
    return v instanceof java.lang.foreign.MemorySegment s ? s
        : v instanceof float[] f ? java.lang.foreign.MemorySegment.ofArray(f) : null;
  }

  /** fetch_columns when the row count is not known (mysqld's cursor): rows first, then columns. */
  private Object columnsOfRows(com.percona.mle.sql.SqlResult r, List<String> names) {
    List<Object[]> rows = r.fetchRemainingRaw();
    int n = rows.size();
    Map<Integer, ColumnBuilder> byIndex = new java.util.HashMap<>();
    Value dict = helper("dict").execute();
    for (String name : names) {
      int i = GuestSql.columnIndex(r, name);
      ColumnBuilder b = byIndex.get(i);
      if (b == null) {
        b = new ColumnBuilder(r, i, n);
        for (int k = 0; k < n; k++) b.add(k, rows.get(k)[i]);
        byIndex.put(i, b);
      }
      dict.putHashEntry(name, b.finish());
    }
    return dict;
  }

  // ------------------------------------------------------------ values

  /**
   * A raw value as a Python value: int, float (FLOAT too), Decimal (float under decimalType
   * NUMBER), str, bytes, parsed JSON, a VECTOR's numpy array (array.array('f') without numpy),
   * date, datetime and timedelta (an aware datetime for TIMESTAMP, None for the zero one).
   */
  @Override
  public Object value(Object raw, Column c, SqlOptions o) {
    return switch (raw) {
      case null -> null;
      case Long l -> l;
      case BigInteger b -> bigint.execute(b.toString());
      case Float f -> (double) f;
      case Double d -> d;
      case BigDecimal d -> "NUMBER".equals(o.decimalType()) ? (Object) Double.parseDouble(d.toString())
          : decimal.execute(d.toPlainString());
      case String s -> s;
      case byte[] b -> bytes.execute(new String(b, StandardCharsets.ISO_8859_1));
      case MleJson j -> json.execute(j.text());
      case float[] f -> vectorValue(f);
      case Values.Temporal t -> temporal(t);
      // An aware datetime in the zone of OPTIONS; None for the zero timestamp.
      case Values.Timestamp t -> t.zero() ? null : timestamp(t);
      default -> raw;
    };
  }

  /** Reused numpy staging arrays for VECTOR values of rows, by dimensions (24 P1). */
  private final Map<Integer, Object[]> vectorStaging = new java.util.HashMap<>();
  private boolean noNumpy;

  /**
   * A VECTOR value of a row (24 P1): one memcpy into a staging array reused per dimensions, then
   * numpy's own copy() makes the row's array. Creating numpy arrays is the cost in GraalPy (copy()
   * is cheaper than numpy.empty()); nothing is retained, and the row's array is its own and
   * writable, as before. Without numpy: array.array('f') through the bytes, as before.
   */
  @SuppressWarnings("restricted")  // the staging array's own memory, as numpy reports it
  private Object vectorValue(float[] f) {
    if (!noNumpy) {
      Object[] s = vectorStaging.get(f.length);
      if (s == null) {
        if (vectorStaging.size() >= 64) vectorStaging.clear();  // many different dimensions
        Value t = helper("numpy_buffer").execute(f.length, false);
        if (t.isNull()) {
          noNumpy = true;
        } else {
          s = new Object[] {t.getArrayElement(0), java.lang.foreign.MemorySegment.ofAddress(
              t.getArrayElement(1).asLong()).reinterpret(f.length * 4L)};
          vectorStaging.put(f.length, s);
        }
      }
      if (s != null) {
        java.lang.foreign.MemorySegment.copy(java.lang.foreign.MemorySegment.ofArray(f), 0,
            (java.lang.foreign.MemorySegment) s[1], 0, f.length * 4L);
        return ((Value) s[0]).invokeMember("copy");
      }
    }
    ByteBuffer bb = ByteBuffer.allocate(f.length * 4).order(ByteOrder.LITTLE_ENDIAN);
    bb.asFloatBuffer().put(f);
    return vector.execute(new String(bb.array(), StandardCharsets.ISO_8859_1));
  }

  private Object temporal(Values.Temporal t) {
    if (t.tag() == Wire.T_TIME) {
      long us = ((t.hour() * 60 + t.minute()) * 60 + t.second()) * 1_000_000L + t.micro();
      return timedelta.execute(t.negative() ? -us : us);
    }
    return civil(t);
  }

  /**
   * A DATE or DATETIME as a Python date or naive datetime, built from its fields. A zero date, a
   * date with a zero month or day, an impossible date, and years before 1 (Python's dates start
   * with year 1) are None, as routine arguments and in rows (Appendix B.4: Oracle's Invalid Date).
   */
  Object civil(Values.Temporal t) {
    try {
      if (t.year() >= 1) {
        if (t.tag() == Wire.T_DATE) {
          LocalDate.of(t.year(), t.month(), t.day());  // a date Python can make (no exception there)
          return date.execute(t.year(), t.month(), t.day());
        }
        java.time.LocalDateTime.of(t.year(), t.month(), t.day(), (int) t.hour(), t.minute(), t.second(), t.micro() * 1000);
        return datetime.execute(t.year(), t.month(), t.day(), (int) t.hour(), t.minute(), t.second(), t.micro());
      }
    } catch (java.time.DateTimeException e) {
      // below
    }
    return null;
  }

  /** A TIMESTAMP (not the zero one) as an aware datetime in the zone of OPTIONS. */
  Object timestamp(Values.Timestamp t) {
    long micros = t.micros();
    long second = Math.floorDiv(micros, 1_000_000L);
    java.time.LocalDateTime l = options.times.localDateTime(second, 0);
    return timestamp.execute(l.getYear(), l.getMonthValue(), l.getDayOfMonth(), l.getHour(), l.getMinute(),
        l.getSecond(), (int) Math.floorMod(micros, 1_000_000L), options.times.fold(second) ? 1 : 0);
  }

  /** The zone Python has (set_zone's), so that the same one costs no call. */
  private String zoneName;

  /** The zone of OPTIONS for TIMESTAMPs (its tzinfo is made when first needed). */
  void zone(String name) {
    if (name.equals(zoneName)) return;
    setZone.execute(name);
    zoneName = name;
  }

  /**
   * A Python argument as a Java value to bind: None as null, bool as 1 or 0, int as Long or
   * BigInteger, float, Decimal, str, bytes-like as byte[], numpy arrays and array.array as float[],
   * list/tuple/dict as MleJson, and date, datetime (naive: LocalDateTime; aware: Instant), time and
   * timedelta as java.time values. Java values pass unchanged; a mysql.arg() value is refused.
   */
  @Override
  public Object param(Object v) {
    if (!(v instanceof Value x)) return v;  // a Java value
    if (x.isNull()) return null;
    if (x.isHostObject()) return x.asHostObject();
    if (x.isProxyObject() && x.asProxyObject() instanceof GuestSql.GArgument)
      throw new IllegalArgumentException("mysql.arg() values are for OUT and INOUT parameters of procedures");
    Value k = kind.execute(x);
    Value p = k.getArrayElement(1);
    return switch (k.getArrayElement(0).asInt()) {
      case 0 -> null;
      case 1 -> p.asBoolean() ? 1L : 0L;
      case 2 -> p.asString();
      case 3 -> p.asLong();
      case 4 -> p.asDouble();
      case 5 -> new BigInteger(p.asString());
      case 7 -> {
        byte[] b = p.asString().getBytes(StandardCharsets.ISO_8859_1);
        float[] f = new float[b.length / 4];
        ByteBuffer.wrap(b).order(ByteOrder.LITTLE_ENDIAN).asFloatBuffer().get(f);
        yield f;
      }
      case 8 -> p.asString().getBytes(StandardCharsets.ISO_8859_1);
      case 9 -> new MleJson(p.asString());
      case 10 -> new BigDecimal(p.asString());
      case 11 -> LocalDateTime.parse(p.asString());
      // An aware datetime is an instant: a TIMESTAMP; out of its range a DATETIME of its local
      // time in the OPTIONS zone (Values).
      case 15 -> {
        long us = p.asLong();
        yield java.time.Instant.ofEpochSecond(Math.floorDiv(us, 1_000_000L), Math.floorMod(us, 1_000_000L) * 1000L);
      }
      case 12 -> LocalDate.parse(p.asString());
      case 13 -> Duration.ofNanos(Math.multiplyExact(p.asLong(), 1000L));
      case 14 -> LocalTime.parse(p.asString());
      default -> throw new IllegalArgumentException("cannot bind " + x);
    };
  }
}
