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

package com.percona.mle.internal;

import com.percona.mle.stats.Pca;
import com.percona.mle.vectors.Matches;
import java.lang.invoke.MethodHandles;

/**
 * Package-private members of {@code com.percona.mle.vectors} and {@code .stats} that another of the
 * library's packages needs, without making them public, where guests could call them ("shared
 * secrets", as in the JDK). Each class registers its makers in its static initializer, and a caller
 * here initializes the class first. Guests cannot look this package up ({@code
 * Polyglot.lookupAllowed}), and Java routines can neither compile against it nor load it ({@code
 * JavaRoutines}).
 */
public final class LibraryAccess {
  private LibraryAccess() {}

  /** {@code new Matches(index, score, ids, distance)}: the engine's results, unchecked, not copied. */
  public interface MatchesMaker {
    Matches make(int[] index, float[] score, long[] ids, boolean distance);
  }

  /** {@code Pca.ofRows(rows, k)}: the principal components of rows of float vectors. */
  public interface PcaMaker {
    Pca ofRows(float[][] rows, int k);
  }

  private static volatile MatchesMaker matches;
  private static volatile PcaMaker pca;

  /** Called once, by {@code Matches}' static initializer. */
  public static void register(MatchesMaker maker) {
    if (matches != null) throw new IllegalStateException("Matches' maker is registered already");
    matches = maker;
  }

  /** Called once, by {@code Pca}'s static initializer. */
  public static void register(PcaMaker maker) {
    if (pca != null) throw new IllegalStateException("Pca's maker is registered already");
    pca = maker;
  }

  public static Matches matches(int[] index, float[] score, long[] ids, boolean distance) {
    MatchesMaker m = matches;
    if (m == null) {
      initialize(Matches.class);
      m = matches;
    }
    return m.make(index, score, ids, distance);
  }

  public static Pca pcaOfRows(float[][] rows, int k) {
    PcaMaker p = pca;
    if (p == null) {
      initialize(Pca.class);
      p = pca;
    }
    return p.ofRows(rows, k);
  }

  private static void initialize(Class<?> c) {
    try {
      MethodHandles.lookup().ensureInitialized(c);
    } catch (IllegalAccessException e) {
      throw new IllegalStateException("cannot initialize " + c.getName(), e);
    }
  }
}
