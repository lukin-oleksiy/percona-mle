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

package com.percona.mle.api;

import com.percona.mle.worker.SqlBridge;

/**
 * The host API for routines running in an MLE worker: the SQL session ({@link #session()}, Oracle's
 * SQL API, com.percona.mle.sql) and the polyglot context ({@link #context()}).
 */
public final class Mle {
  private Mle() {}

  /**
   * The session for SQL from Java routines (the calling session, its transaction, the routine's
   * privileges): Oracle's object model with Java values (Long, BigInteger (BIGINT UNSIGNED), Double,
   * Float (FLOAT), BigDecimal, String, byte[], MleJson, float[] for VECTOR, LocalDate, LocalDateTime
   * (DATETIME), Instant (TIMESTAMP), Duration (TIME)). Must be used on the routine's thread.
   * Errors are {@link MleSqlException}s.
   */
  public static com.percona.mle.sql.Session session() {
    return SqlBridge.javaSession();
  }

  /** A Python module (e.g. numpy) for Java routines: {@code Mle.importPython("numpy")}. */
  public static org.graalvm.polyglot.Value importPython(String module) {
    return SqlBridge.importPython(module);
  }

  /** An npm package installed by the DBA (CommonJS or ES module): {@code Mle.importJs("lodash")}. */
  public static org.graalvm.polyglot.Value importJs(String name) {
    return SqlBridge.importJs(name);
  }

  /**
   * A database library (CREATE LIBRARY) of any language, by {@code "schema.name"} or
   * {@code "/schema/name"}: a Python library as its module, a JavaScript library as its module
   * namespace, a Java library as its classes. As for the other languages' imports, a library of
   * another schema must be in the routine's USING clause. E.g.
   * {@code Mle.importLibrary("app.stats").invokeMember("mean", list)}.
   */
  public static org.graalvm.polyglot.Value importLibrary(String library) {
    return SqlBridge.importLibrary(library);
  }

  /**
   * The worker's polyglot Context (JS and Python), for calls from Java routines into the other
   * languages, e.g. {@code Mle.context().eval("python", "import numpy; numpy.dot")}. Must be used
   * on the routine's thread.
   */
  public static org.graalvm.polyglot.Context context() {
    return SqlBridge.context();
  }
}
