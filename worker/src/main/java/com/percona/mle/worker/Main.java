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

/**
 * Entry of the MLE JVM worker, called by mle_worker (JNI) after the lockdown.
 *
 * <p>System properties: mle.spin (spin iterations before sleeping on the futex, default 2000),
 * mle.prewarm (comma list of java, js, context, python, numpy: loaded before READY; vectors: the
 * vector helper, warmed up after READY while idle), mle.python.venv. READY's worker_class is
 * always "jvm" (Dispatcher).
 */
public final class Main {
  private Main() {}

  public static void run() {
    long t0 = System.nanoTime();
    Console console = new Console();
    try {
      Mailbox mb = Mailbox.open(Integer.getInteger("mle.spin", 2000));
      // A region of a major version this worker does not implement: a failed READY, then exit (§2, §14).
      if (mb.version >>> 16 != Wire.VERSION_MAJOR) {
        Dispatcher.readyOtherMajor(mb);
        Runtime.getRuntime().halt(1);
      }
      console.install();
      Options options = new Options();
      Values.options = options;
      Polyglot polyglot = new Polyglot(console, options);
      Control control = new Control(Thread.currentThread(), polyglot);
      control.start();
      JavaRoutines java = new JavaRoutines();
      Dispatcher d = new Dispatcher(mb, java, polyglot, console, control, options);
      SqlBridge.dispatcher = d;
      int status = Wire.OK;
      String info;
      try {
        String prewarm = System.getProperty("mle.prewarm", "");
        if (prewarm.contains("java")) java.prewarm();
        // js: the context with JavaScript set up; context: the shared engine and context only, each
        // language set up on its first use (exp note 68).
        if (prewarm.contains("js") && Polyglot.JS) polyglot.jsContext().eval("js", "1");
        else if (prewarm.contains("context")) polyglot.context();
        // mle.pool_prewarm (15 §2): python, or numpy (Python and numpy).
        if (prewarm.contains("python") || prewarm.contains("numpy")) polyglot.prewarmPython(prewarm.contains("numpy"));
        // Starting leaves garbage and a grown heap; a worker often waits in the pool, so give
        // the memory back now (with the small-heap settings of the worker class), and what
        // starting freed into malloc's arenas (exp note 69).
        MemoryWatch.idleGc();
        System.gc();
        Native.mallocTrim();
        info = "ready in " + (System.nanoTime() - t0) / 1_000_000 + " ms";
      } catch (Throwable t) {
        status = Wire.INTERNAL;
        // The causes too (an ExceptionInInitializerError says little by itself); the stack
        // goes to stderr (mysqld's error log with MLE_WORKER_STDERR=1).
        StringBuilder why = new StringBuilder("start failed: ").append(t);
        for (Throwable c = t.getCause(); c != null && c != c.getCause(); c = c.getCause())
          why.append("; caused by ").append(c);
        info = why.toString();
        t.printStackTrace();
      }
      // From here on the mle-memory thread writes the statistics while calls run (and watches
      // the memory); this thread writes them only when idle (READY, after RESET, idle trims).
      if (status == Wire.OK) MemoryWatch.start(mb);
      d.ready(status, info);
      // A worker that cannot serve exits after its failed READY (§2 step 5).
      if (status != Wire.OK) Runtime.getRuntime().halt(1);
      // mle.pool_prewarm=vectors (exp note 35): the vector helper's kernels, after READY and
      // only while no request comes, so a session never waits for more than one step (~70 ms).
      // A worker started for a waiting session gets its first request at once (the grace
      // below) and skips it; a pool worker warms up while it waits in the pool.
      if (System.getProperty("mle.prewarm", "").contains("vectors")
          && !mb.awaitPending(50_000_000L) && VectorWarmup.run(mb::pending)) {
        MemoryWatch.idleGc();
        System.gc();  // as after starting: the warm-up's garbage, before waiting in the pool
        Native.mallocTrim();
      }
      d.loop();
    } catch (Throwable t) {
      console.log().println("mle worker: fatal: " + t);
      t.printStackTrace(console.log());
      Runtime.getRuntime().halt(1);
    }
  }
}
