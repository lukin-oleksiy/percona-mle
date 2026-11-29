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

package com.percona.mle.sql;

import com.percona.mle.api.MleSql;
import com.percona.mle.api.MleSqlException;
import com.percona.mle.worker.SqlBridge;
import java.util.ArrayList;
import java.util.List;

/**
 * SQL from a routine (Oracle's Session object; the JavaScript global {@code session}): statements
 * run in mysqld in the calling session and transaction, with the routine's privileges, and only
 * in stored procedures (functions and triggers: error 6120). Methods must be called on the
 * routine's thread, during a call; statements and results belong to the call that made them
 * (their states are kept by its {@link Statements}) and cannot be used by another.
 *
 * <p>One Session per language: its {@link ValueMapper} decides how values look. Options set with
 * {@link #setOptions} hold for the rest of the routine call that set them (not for nested calls).
 */
public final class Session {
  static final int EXECUTE = Statements.EXECUTE;
  static final int PREPARE = Statements.PREPARE;
  static final int EXECUTE_PREPARED = Statements.EXECUTE_PREPARED;
  static final int FETCH = Statements.FETCH;
  static final int NEXT_RESULT = Statements.NEXT_RESULT;
  static final int CLOSE = Statements.CLOSE;
  static final int TO_CLIENT = Statements.TO_CLIENT;

  private final ValueMapper mapper;
  /**
   * The session options of the routine calls in progress, by nesting depth, each with the call it
   * belongs to (SqlBridge.callScope()): a nested call's setOptions must not replace its caller's,
   * and a call must not see those of an earlier one (independent review C15).
   */
  private SqlOptions[] callOptions = new SqlOptions[4];
  private long[] callOptionsScope = new long[4];

  private SqlOptions callOptions() {
    int depth = SqlBridge.callDepth();
    return depth < callOptions.length && callOptionsScope[depth] == SqlBridge.callScope() ? callOptions[depth] : null;
  }
  /**
   * Generated savepoint names: one counter for the worker's three languages and a tag of the
   * process (pid and clock), so that the names of other workers in the same transaction differ too
   * (MySQL's SAVEPOINT replaces a savepoint of the same name).
   */
  private static final java.util.concurrent.atomic.AtomicLong savepoints = new java.util.concurrent.atomic.AtomicLong();

  /** The process's tag of generated savepoint names, made on first use. */
  private static final class SavepointTag {
    static final String TAG =
        Long.toHexString(ProcessHandle.current().pid()) + String.format("%08x", (int) System.nanoTime());
  }

  public Session(ValueMapper mapper) {
    this.mapper = mapper;
  }

  ValueMapper mapper() {
    return mapper;
  }

  MleSql.Reply request(int action, long id, String text, Object[] params, int flags, int maxRows) {
    return SqlBridge.requestRaw(action, id, text, params, flags, maxRows, mapper.vectorBuffers(), null);
  }

  /** The next rows of statement id into sink (not into the reply's rows). */
  MleSql.Reply fetchInto(long id, RowSink sink) {
    return SqlBridge.requestRaw(FETCH, id, null, null, 0, 0, mapper.vectorBuffers(), sink);
  }

  /** The options of a statement: o over this call's session options over the defaults. */
  SqlOptions effective(SqlOptions o) {
    SqlOptions base = callOptions();
    SqlOptions defaults = mapper instanceof Defaults d ? d.defaults() : new SqlOptions();
    SqlOptions merged = base == null ? defaults : base.over(defaults);
    return o == null ? merged.over(null) : o.over(merged);
  }

  /**
   * Options of a statement the API runs for itself (a user variable, a function call, OUT
   * values): its rows are for the API, never for the client, whatever the session's options say.
   */
  SqlOptions internal() {
    return effective(new SqlOptions().passResultToClient(false));
  }

  /** A mapper with default options (the session state's integer and decimal types). */
  public interface Defaults {
    SqlOptions defaults();
  }

  Object[] params(Object[] values) {
    if (values == null || values.length == 0) return null;
    Object[] p = new Object[values.length];
    for (int i = 0; i < p.length; i++) p[i] = mapper.param(values[i]);
    return p;
  }

  // ------------------------------------------------------------ statements

  /** A simple statement (no parameter markers), run with {@link SqlExecute#execute()}. */
  public SqlExecute sql(String sql) {
    return sql(sql, null);
  }

  public SqlExecute sql(String sql, SqlOptions options) {
    return new SqlExecute(this, sql, effective(options));
  }

  /**
   * Runs a statement; with parameters as a one-shot prepared statement. Null with
   * passResultToClient (the results went to the client).
   */
  public SqlResult runSql(String sql, Object... params) {
    return run(sql, params, effective(null));
  }

  public SqlResult runSql(String sql, Object[] params, SqlOptions options) {
    return run(sql, params, effective(options));
  }

  SqlResult run(String sql, Object[] params, SqlOptions o) {
    long id = SqlBridge.newStatementId();
    Object[] values = params(params);
    MleSql.Reply r = request(EXECUTE, id, sql, values, o.passResultToClient() ? TO_CLIENT : 0, 0);
    return o.passResultToClient() ? null
        : new SqlResult(this, id, true, true, o, r);
  }

  /** Runs a statement for its effect; its results are dropped. */
  void exec(String sql, Object... params) {
    long id = SqlBridge.newStatementId();
    MleSql.Reply r = request(EXECUTE, id, sql, params(params), 0, 0);
    if (r.moreRows() || r.moreResults()) request(CLOSE, id, null, null, 0, 0);
  }

  /** The raw first column of each row of an internal query (catalog lookups). */
  List<Object> column(String sql, Object... params) {
    long id = SqlBridge.newStatementId();
    MleSql.Reply r = request(EXECUTE, id, sql, params, 0, 0);
    List<Object> values = new ArrayList<>();
    while (true) {
      for (Object[] row : r.rows()) values.add(row[0]);
      if (!r.moreRows()) break;
      r = request(FETCH, id, null, null, 0, 0);
    }
    if (r.moreResults()) request(CLOSE, id, null, null, 0, 0);
    return values;
  }

  public PreparedStatement prepare(String sql) {
    return prepare(sql, null);
  }

  /**
   * Prepares sql, executes it once per row ({@link PreparedStatement#executeMany}) and deallocates
   * it (exp note 51).
   */
  public SqlResult executeMany(String sql, List<?> rows) {
    return executeMany(sql, rows, null);
  }

  /** executeMany with statement options (batchRewrite: false runs the rows one statement each). */
  public SqlResult executeMany(String sql, List<?> rows, SqlOptions options) {
    PreparedStatement p = prepare(sql, new SqlOptions().passResultToClient(false).over(options));
    try {
      return p.executeMany(rows);
    } finally {
      p.deallocate();
    }
  }

  /**
   * Whether the sql_mode is strict: only then a multi-row INSERT fails like its rows one by one
   * (without it, it writes implicit defaults where a single-row INSERT fails, NULL in a NOT NULL
   * column; MVP review JVML-3). A routine runs in the mode it was created with. Once per batch.
   */
  boolean strictMode() {
    List<Object> m = column("SELECT @@SESSION.sql_mode");
    String v = m.isEmpty() ? "" : String.valueOf(m.get(0));
    return v.contains("STRICT_TRANS_TABLES") || v.contains("STRICT_ALL_TABLES");
  }

  /** Engine lookups of exp note 52, by schema and table: kept for the worker (a lookup costs ~0.3 ms). */
  private final java.util.Map<String, Boolean> innodb = new java.util.HashMap<>();

  /**
   * Whether schema.table (schema null: the current database, the running routine's schema) is an
   * InnoDB base table (exp note 52: a failing multi-row statement must leave nothing behind). Looked
   * up once per worker and table; fresh: look up again (before replaying a failed chunk, in case the
   * table changed engine since).
   */
  boolean innodb(String schema, String table, boolean fresh) {
    String s = schema != null ? schema : SqlBridge.routineSchema();
    String key = s == null ? null : s + '\0' + table;
    Boolean b = key == null || fresh ? null : innodb.get(key);
    if (b == null) {
      List<Object> e = column("SELECT ENGINE FROM information_schema.TABLES WHERE TABLE_SCHEMA = COALESCE(?, DATABASE()) "
          + "AND TABLE_NAME = ? AND TABLE_TYPE = 'BASE TABLE'", schema, table);
      b = e.size() == 1 && "InnoDB".equalsIgnoreCase(String.valueOf(e.get(0)));
      if (key != null) innodb.put(key, b);
    }
    return b;
  }

  /**
   * Why a failed multi-row INSERT into schema.table must not be run again row by row, or null when
   * it may: the failed statement left nothing behind only if the table is an InnoDB base table
   * (still), is not hidden by a temporary table of that name (which information_schema does not
   * show; a MEMORY or MyISAM one keeps the rows before the failing one), and has no trigger (a
   * trigger's writes to non-transactional tables stay and would be repeated). Runs on the failure
   * path only (independent review C5, C62). Triggers are seen as the routine's account sees them:
   * information_schema shows them to accounts with the TRIGGER privilege on the table, so without
   * it a table's triggers are not known here and the chunk is replayed.
   */
  String replayable(String schema, String table) {
    String name = (schema == null ? "" : quote(schema) + ".") + quote(table);
    try {
      long id = SqlBridge.newStatementId();
      MleSql.Reply r = SqlBridge.requestRaw(EXECUTE, id, "SHOW CREATE TABLE " + name, null, 0, 0, false, null);
      if (r.moreRows() || r.moreResults()) request(CLOSE, id, null, null, 0, 0);
      if (r.rows().isEmpty() || String.valueOf(r.rows().get(0)[1]).startsWith("CREATE TEMPORARY"))
        return "the table is a temporary one";
    } catch (MleSqlException e) {
      return "the table's definition cannot be read";
    }
    if (!innodb(schema, table, true)) return "the table is not an InnoDB table";
    List<Object> n = column("SELECT COUNT(*) FROM information_schema.TRIGGERS WHERE EVENT_OBJECT_SCHEMA = "
        + "COALESCE(?, DATABASE()) AND EVENT_OBJECT_TABLE = ?", schema, table);
    if (n.size() != 1 || ((Number) n.get(0)).longValue() != 0) return "the table has triggers";
    return null;
  }

  private static String quote(String identifier) {
    return '`' + identifier.replace("`", "``") + '`';
  }

  /** A row of a batch as values: an Object[] or a List (guest rows arrive as Object[]). */
  Object[] row(Object row) {
    if (row instanceof Object[] a) return a;
    if (row instanceof List<?> l) return l.toArray();
    throw new IllegalArgumentException("a row of executeMany must be a list of values, not " + row);
  }

  public PreparedStatement prepare(String sql, SqlOptions options) {
    SqlOptions o = effective(options);
    long id = SqlBridge.newStatementId();
    MleSql.Reply r = request(PREPARE, id, sql, null, o.passResultToClient() ? TO_CLIENT : 0, 0);
    return new PreparedStatement(this, id, sql, o, r.parameterCount());
  }

  /**
   * Sets defaults for the statements of the rest of this routine call. Oracle: "Options not
   * specified assume their default values": they replace an earlier call's (no merge).
   */
  public void setOptions(SqlOptions options) {
    int depth = SqlBridge.callDepth();
    if (depth >= callOptions.length) {
      callOptions = java.util.Arrays.copyOf(callOptions, depth + 4);
      callOptionsScope = java.util.Arrays.copyOf(callOptionsScope, depth + 4);
    }
    callOptions[depth] = options;
    callOptionsScope[depth] = SqlBridge.callScope();
  }

  public Object getOption(String name) {
    return effective(null).get(name);
  }

  // ------------------------------------------------------------ schemas

  /** name quoted as an identifier: `name`, with backticks doubled. */
  public static String quoteName(String name) {
    return "`" + name.replace("`", "``") + "`";
  }

  boolean schemaExists(String name) {
    return !column("SELECT 1 FROM information_schema.SCHEMATA WHERE SCHEMA_NAME = ?", name).isEmpty();
  }

  /** The schema; error 1049 if it does not exist. */
  public Schema getSchema(String name) {
    if (!schemaExists(name)) throw new MleSqlException(1049, "42000", "Unknown database '" + name + "'");
    return new Schema(this, name);
  }

  public List<Schema> getSchemas() {
    List<Schema> list = new ArrayList<>();
    for (Object n : column("SELECT SCHEMA_NAME FROM information_schema.SCHEMATA ORDER BY SCHEMA_NAME"))
      list.add(new Schema(this, (String) n));
    return list;
  }

  /** The current database (in a routine: the routine's), or null if none. */
  public Schema getDefaultSchema() {
    Object n = column("SELECT DATABASE()").get(0);
    return n == null ? null : new Schema(this, (String) n);
  }

  public Schema createSchema(String name) {
    exec("CREATE DATABASE " + quoteName(name));
    return new Schema(this, name);
  }

  public void dropSchema(String name) {
    exec("DROP DATABASE " + quoteName(name));
  }

  /** A stored function or procedure of schema; error 1305 if it does not exist. */
  Routine routine(String schema, String name, boolean procedure) {
    String type = procedure ? "PROCEDURE" : "FUNCTION";
    if (column("SELECT 1 FROM information_schema.ROUTINES WHERE ROUTINE_SCHEMA = ? AND ROUTINE_NAME = ? "
        + "AND ROUTINE_TYPE = ?", schema, name, type).isEmpty())
      throw new MleSqlException(1305, "42000", type + " " + schema + "." + name + " does not exist");
    return new Routine(this, schema, name, procedure);
  }

  // ------------------------------------------------------------ transactions

  public void startTransaction() {
    exec("START TRANSACTION");
  }

  public void commit() {
    exec("COMMIT");
  }

  public void rollback() {
    exec("ROLLBACK");
  }

  /** A savepoint with a generated name ({@code TxSp1_<tag>}, {@code TxSp2_<tag>}, ...); returns the name. */
  public String setSavepoint() {
    return setSavepoint("TxSp" + savepoints.incrementAndGet() + "_" + SavepointTag.TAG);
  }

  /** SAVEPOINT name; returns the name. */
  public String setSavepoint(String name) {
    exec("SAVEPOINT " + quoteName(savepointName(name)));
    return name;
  }

  /** ROLLBACK TO SAVEPOINT name. */
  public void rollbackTo(String name) {
    exec("ROLLBACK TO SAVEPOINT " + quoteName(savepointName(name)));
  }

  /** RELEASE SAVEPOINT name. */
  public void releaseSavepoint(String name) {
    exec("RELEASE SAVEPOINT " + quoteName(savepointName(name)));
  }

  private static String savepointName(String name) {
    if (name == null || name.isEmpty()) throw new IllegalArgumentException("the savepoint name must not be empty");
    return name;
  }

  /** The autocommit system variable (1 or 0). */
  public long autocommit() {
    return ((Number) column("SELECT @@autocommit").get(0)).longValue();
  }

  public void autocommit(boolean on) {
    exec(on ? "SET autocommit = 1" : "SET autocommit = 0");
  }

  // ------------------------------------------------------------ user variables

  /** The user variable @name (null if not set). */
  public Object getVariable(String name) {
    SqlResult r = run("SELECT @" + quoteName(name), null, internal());
    return r.fetchOne().get(0);
  }

  /** Sets the user variable @name (creates it if needed). */
  public void setVariable(String name, Object value) {
    long id = SqlBridge.newStatementId();
    request(EXECUTE, id, "SET @" + quoteName(name) + " = ?", new Object[] {mapper.param(value)}, 0, 0);
  }
}
