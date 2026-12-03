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

import com.percona.mle.vectors.Matches;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import org.graalvm.polyglot.Value;

/**
 * JavaScript and Python vectors as float[] for the vector helper. Guest numbers are doubles, so
 * the host's own conversion to float[] fails for most of them (it must be lossless); these
 * round to float (integers beyond 2^53 too). numpy arrays are read in bulk (astype float32,
 * tobytes); a Float32Array in one copy of its bytes; a JavaScript array, a Python list or tuple
 * element by element; a Java float[] as it is.
 */
public final class GuestVectors {
  private GuestVectors() {}

  public static float[] vector(Object o, String what) {
    if (o instanceof float[] f) return f;
    Value v = value(o);
    if (v == null || v.isNull()) throw new IllegalArgumentException(what + " must not be null");
    if (v.isHostObject()) {
      Object h = v.asHostObject();
      if (h instanceof float[] hf) return hf;
      if (h instanceof double[] d) {
        float[] f = new float[d.length];
        for (int i = 0; i < d.length; i++) f[i] = (float) d[i];
        return f;
      }
    }
    int[] shape = numpyShape(v);
    if (shape != null) {
      if (shape.length != 1)
        throw new IllegalArgumentException(
            what + " must be one vector, not an array of " + shape.length + " dimensions");
      return numpyFloats(v, elements(shape[0], 1, what));
    }
    float[] typed = float32Array(v);
    if (typed != null) return typed;
    if (!v.hasArrayElements()) throw new IllegalArgumentException(what + " is not a vector: " + describe(v));
    long n = v.getArraySize();
    if (n > Integer.MAX_VALUE) throw new IllegalArgumentException(what + " is too long");
    float[] f = new float[(int) n];
    for (int i = 0; i < f.length; i++) f[i] = number(v.getArrayElement(i), what, i);
    return f;
  }

  public static float[][] matrix(Object o, String what) {
    if (o instanceof float[][] m) return m;
    Value v = value(o);
    if (v == null || v.isNull()) throw new IllegalArgumentException(what + " must not be null");
    if (v.isHostObject() && v.asHostObject() instanceof float[][] hm) return hm;
    int[] shape = numpyShape(v);
    if (shape != null) {
      if (shape.length != 2)
        throw new IllegalArgumentException(what + " must be an array of 2 dimensions, not " + shape.length);
      float[][] rows = numpyRows(v, shape[0], shape[1]);
      if (rows != null) return rows;
      float[] all = numpyFloats(v, elements(shape[0], shape[1], what));
      float[][] m = new float[shape[0]][];
      for (int i = 0; i < m.length; i++) m[i] = java.util.Arrays.copyOfRange(all, i * shape[1], (i + 1) * shape[1]);
      return m;
    }
    if (!v.hasArrayElements()) throw new IllegalArgumentException(what + " is not a list of vectors: " + describe(v));
    long n = v.getArraySize();
    if (n > Integer.MAX_VALUE) throw new IllegalArgumentException(what + " has too many vectors");
    float[][] m = new float[(int) n][];
    for (int i = 0; i < m.length; i++) m[i] = vector(v.getArrayElement(i), what + " row " + i);
    return m;
  }

  /**
   * A guest argument as a Value. The API's guest overloads take Object, not Value: a Java array a
   * routine got from the helper (VectorSet.vector, Clusters.centroid) then picks the float[]
   * overload (more specific), where float[] and Value were ambiguous to the host interop; guest
   * values still pick Object (exp note 53).
   */
  public static Value value(Object o) {
    if (o == null) return null;
    return o instanceof Value v ? v : Value.asValue(o);
  }

  /** JavaScript or Python integers (array, list, numpy array) or a Java long[] / int[] as long[]. */
  public static long[] longs(Object o, String what) {
    Value v = value(o);
    if (v == null || v.isNull()) throw new IllegalArgumentException(what + " must not be null");
    if (v.isHostObject()) {
      Object h = v.asHostObject();
      if (h instanceof long[] l) return l.clone();
      if (h instanceof int[] i) {
        long[] l = new long[i.length];
        for (int j = 0; j < i.length; j++) l[j] = i[j];
        return l;
      }
    }
    Value a = numpyShape(v) != null ? v.invokeMember("tolist") : v;
    if (!a.hasArrayElements()) throw new IllegalArgumentException(what + " is not an array: " + describe(v));
    long n = a.getArraySize();
    if (n > Integer.MAX_VALUE - 8) throw new IllegalArgumentException(what + " is too long");
    long[] l = new long[(int) n];
    for (int i = 0; i < l.length; i++) {
      Value e = a.getArrayElement(i);
      if (e.fitsInLong()) l[i] = e.asLong();
      else if (e.isNumber() && e.fitsInDouble() && e.asDouble() == Math.rint(e.asDouble())
          && Math.abs(e.asDouble()) < 0x1p53)
        l[i] = (long) e.asDouble();
      else
        throw new IllegalArgumentException(what + ": element " + i + " is not an integer: " + describe(e));
    }
    return l;
  }

  /** A JavaScript or Python array of Matches (or a Java Matches[]). */
  public static Matches[] matchesArray(Object o) {
    if (o instanceof Matches[] m) return m;
    Value v = value(o);
    if (v == null || v.isNull()) throw new IllegalArgumentException("the lists must not be null");
    if (v.isHostObject() && v.asHostObject() instanceof Matches[] hm) return hm;
    if (!v.hasArrayElements()) throw new IllegalArgumentException("the lists must be an array of Matches");
    long n = v.getArraySize();
    if (n > Integer.MAX_VALUE - 8) throw new IllegalArgumentException("the array of lists is too long");
    Matches[] m = new Matches[(int) n];
    for (int i = 0; i < m.length; i++) {
      Value e = v.getArrayElement(i);
      if (!e.isHostObject() || !(e.asHostObject() instanceof Matches x))
        throw new IllegalArgumentException("list " + i + " is not a Matches: " + describe(e));
      m[i] = x;
    }
    return m;
  }

  /** rows x columns as an int, or a clear error (a float[] holds at most 2^31 - 1 elements). */
  private static int elements(int rows, int columns, String what) {
    long n = (long) rows * columns;
    if (rows < 0 || columns < 0 || n > Integer.MAX_VALUE - 8)
      throw new IllegalArgumentException(what + " is too large: " + rows + " x " + columns + " elements");
    return (int) n;
  }

  /**
   * A JavaScript Float32Array: one copy of its bytes (as Polyglot's VECTOR conversion), not one
   * interop call per element. Null for anything else.
   */
  private static float[] float32Array(Value v) {
    if (!v.hasArrayElements() || !v.hasMember("buffer")) return null;
    Value meta = v.getMetaObject();
    if (meta == null || !"Float32Array".equals(meta.getMetaSimpleName())) return null;
    Value buffer = v.getMember("buffer");
    long[] range = typedArrayBytes(v, buffer, 4);
    if (range == null) return null;
    byte[] raw = new byte[(int) range[1]];
    buffer.readBuffer(range[0], raw, 0, raw.length);
    float[] f = new float[raw.length / 4];
    ByteBuffer.wrap(raw).order(ByteOrder.nativeOrder()).asFloatBuffer().get(f);
    return f;
  }

  /**
   * {byteOffset, byteLength} of a typed array v over buffer when its bytes can be copied in one
   * read, else null (the caller then reads element by element): the two are the guest's own
   * properties (a routine can redefine them), so they must be integers that lie inside the buffer
   * and hold whole elements of elementSize bytes.
   */
  public static long[] typedArrayBytes(Value v, Value buffer, int elementSize) {
    if (buffer == null || !buffer.hasBufferElements()) return null;
    Value bo = v.getMember("byteOffset"), bl = v.getMember("byteLength");
    if (bo == null || bl == null || !bo.fitsInLong() || !bl.fitsInLong()) return null;
    long offset = bo.asLong(), length = bl.asLong();
    if (offset < 0 || length < 0 || length > Integer.MAX_VALUE - 8 || length % elementSize != 0
        || offset > buffer.getBufferSize() - length)
      return null;
    return new long[] {offset, length};
  }

  private static float number(Value e, String what, int i) {
    if (e.isNumber() && e.fitsInDouble()) return (float) e.asDouble();
    if (e.isNumber() && e.fitsInLong()) return (float) e.asLong();  // an integer beyond 2^53: rounded
    if (e.isNumber() && e.fitsInBigInteger()) return e.asBigInteger().floatValue();
    if (e.canInvokeMember("item")) {  // a numpy scalar
      Value x = e.invokeMember("item");
      if (x.isNumber() && x.fitsInDouble()) return (float) x.asDouble();
    }
    throw new IllegalArgumentException(what + ": element " + i + " is not a number: " + describe(e));
  }

  /** The shape of a numpy array, or null. */
  public static int[] numpyShape(Value v) {
    if (v.isHostObject() || !v.hasMember("tobytes") || !v.hasMember("dtype") || !v.hasMember("shape")) return null;
    Value s = v.getMember("shape");
    if (!s.hasArrayElements()) return null;
    int[] shape = new int[(int) s.getArraySize()];
    for (int i = 0; i < shape.length; i++) {
      Value x = s.getArrayElement(i);
      if (!x.fitsInInt()) return null;
      shape[i] = x.asInt();
    }
    return shape;
  }

  /**
   * A 2-D numpy array's rows as float32, read from its buffer about 1 MiB at a time straight into
   * the rows: no flat copy of the whole array, and no 2 GiB limit (MVP review API-3). Null without
   * a buffer of the expected size.
   */
  private static float[][] numpyRows(Value v, int rows, int cols) {
    if (rows < 0 || cols < 0) return null;
    Value a = v.getMember("dtype").getMember("str").asString().equals("<f4") ? v : v.invokeMember("astype", "<f4");
    Value bytes = a.invokeMember("tobytes");
    long rowBytes = 4L * cols;
    if (!bytes.hasBufferElements() || bytes.getBufferSize() != rowBytes * rows) return null;
    float[][] m = new float[rows][cols];
    if (rowBytes == 0) return m;
    int per = (int) Math.max(1, Math.min(rows, (1L << 20) / rowBytes));
    byte[] chunk = new byte[(int) (per * rowBytes)];
    for (int r = 0; r < rows; r += per) {
      int nr = Math.min(per, rows - r);
      int len = (int) (nr * rowBytes);
      bytes.readBuffer(r * rowBytes, chunk, 0, len);
      java.nio.FloatBuffer fb = ByteBuffer.wrap(chunk, 0, len).order(ByteOrder.LITTLE_ENDIAN).asFloatBuffer();
      for (int i = 0; i < nr; i++) fb.get(m[r + i]);
    }
    return m;
  }

  /** A numpy array's n elements as float32, in C order. */
  private static float[] numpyFloats(Value v, int n) {
    Value a = v.getMember("dtype").getMember("str").asString().equals("<f4") ? v : v.invokeMember("astype", "<f4");
    Value bytes = a.invokeMember("tobytes");
    float[] f = new float[n];
    if (bytes.hasBufferElements() && bytes.getBufferSize() == 4L * n && n <= (Integer.MAX_VALUE - 8) / 4) {
      byte[] raw = new byte[4 * n];
      bytes.readBuffer(0, raw, 0, raw.length);
      ByteBuffer.wrap(raw).order(ByteOrder.LITTLE_ENDIAN).asFloatBuffer().get(f);
      return f;
    }
    Value flat = a.invokeMember("ravel").invokeMember("tolist");  // no buffer: element by element
    for (int i = 0; i < n; i++) f[i] = number(flat.getArrayElement(i), "the array", i);
    return f;
  }

  private static String describe(Value v) {
    String s = v.toString();
    return s.length() > 60 ? s.substring(0, 60) + "..." : s;
  }
}
