#!/usr/bin/env python3
# Copyright (c) 2026 Percona LLC and/or its affiliates. All rights reserved.
#
# This program is free software; you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation; version 2 of the License.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program; if not, write to the Free Software
# Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA
"""Runs the demos of docker/demo on a running container (docker/run.sh start made it), and checks them.

    demo.py run N [--step]       N-setup.sql as root (not shown), then N-demo.sql in one mysql session,
                                 shown as a terminal would; --step waits for Enter before each statement
    demo.py check [N ...]        every demo (or those given) without pauses; checks each statement's
                                 outcome; exit status 1 when one is not as expected

The container: MLE_NAME (default mle-demo). Needs python3 and docker; nothing else of this repository.

The demo file's format: blocks separated by blank lines; in a block, `-- text` lines before the
statement are comments, the rest is one statement. Directives (`--@`):
  hidden            run, not shown
  background        the statement runs while the next block (session2) is issued from a second
                    connection; @first_session there is the first connection's id
  session2          see background
  shell CMD         a command on the host ($NAME is the container)
  error             the statement is meant to fail (check: it must)
  expect REGEX      check: the output must match (several may be given)
  same KEY          check: the last column of the output's rows, in every block with the same KEY,
                    must hold one value (the same answer from every worker)
A statement without `error` must not fail.
"""
import argparse
import os
import re
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
TITLES = {
    1: "One function on every worker",
    2: "Polyglot on the JVM worker",
    3: "Vectors and the built-in library",
    4: "Errors at CREATE and at run time",
    5: "Misbehaving routines",
}
COLOR = sys.stdout.isatty() and os.environ.get("NO_COLOR") is None


def paint(text, code):
    return "\033[%sm%s\033[0m" % (code, text) if COLOR else text


def comment(t): return paint(t, "32")
def prompt(t): return paint(t, "1;35")
def dim(t): return paint(t, "2")
def red(t): return paint(t, "31")


class Client:
    """One mysql client session in the container: statements in, the client's output out."""

    # The marker between steps must not clear the warnings of the statement before it (a demo may show them
    # next): SHOW WARNINGS is a diagnostics statement, which leaves them alone.
    MARK = "SHOW WARNINGS LIMIT 0, 0"

    def __init__(self, name, user, password, database):
        # The password reaches the client through docker's environment, not its command line.
        self.p = subprocess.Popen(
            ["docker", "exec", "-i", "-e", "MYSQL_PWD", name, "sh", "-c",
             'exec mysql -u"$0" "$1" --table -vvv -n --force --default-character-set=utf8mb4 2>&1',
             user, database],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1,
            env=dict(os.environ, MYSQL_PWD=password))

    def send(self, sql):
        self.p.stdin.write(sql.rstrip() + "\n" + self.MARK + ";\n")
        self.p.stdin.flush()

    def read(self):
        """The output of the statement sent last, as the interactive client would show it."""
        lines, echo = [], False
        while True:
            line = self.p.stdout.readline()
            if not line:
                break
            line = line.rstrip("\n")
            if line == "--------------":
                echo = not echo
                continue
            if echo:
                if line.strip() == self.MARK:
                    while "Empty set" not in self.p.stdout.readline():
                        pass
                    break
                continue
            lines.append(re.sub(r"^(ERROR \d+ \(\w+\)) at line \d+:", r"\1:", line))
        while lines and not lines[-1].strip():
            lines.pop()
        while lines and not lines[0].strip():
            lines.pop(0)
        return lines

    def run(self, sql):
        self.send(sql)
        return self.read()

    def close(self):
        self.p.stdin.close()
        self.p.wait()


def blocks(path):
    """[(comments, directives, statement)] of a demo file."""
    text = open(path, encoding="utf-8").read()
    out = []
    for i, raw in enumerate(re.split(r"\n\s*\n", text.strip())):
        comments, flags, sql = [], [], []
        for line in raw.split("\n"):
            if line.startswith("--@"):
                flags.append(line[3:].strip())
            elif line.startswith("-- ") and not sql:
                comments.append(line)
            else:
                sql.append(line)
        if i == 0 and not sql:
            continue  # the file's header
        out.append((comments, flags, "\n".join(sql).strip()))
    return out


def flag(flags, name):
    """The arguments of every directive `name`."""
    return [f[len(name):].strip() for f in flags if f == name or f.startswith(name + " ")]


def label(name, key):
    return subprocess.check_output(
        ["docker", "container", "inspect", "-f", '{{index .Config.Labels "mle.%s"}}' % key, name], text=True).strip()


def cells(lines, last=False):
    """The values in the rows of a table the client printed (not its header); last: only the last column's."""
    rows = [l.strip().strip("|").split("|") for l in lines if l.startswith("|")][1:]
    return {c.strip() for row in rows for c in (row[-1:] if last else row)}


def setup(name, n, root_pw):
    with open(os.path.join(HERE, "%d-setup.sql" % n), encoding="utf-8") as f:
        r = subprocess.run(["docker", "exec", "-i", "-e", "MYSQL_PWD", name, "mysql", "-uroot", "--force"],
                           stdin=f, capture_output=True, text=True, env=dict(os.environ, MYSQL_PWD=root_pw))
    # 3529: a deprecation note of the setup's own statements, not a failure.
    errors = [l for l in r.stderr.splitlines() if l.startswith("ERROR") and "3529" not in l]
    if errors:
        raise RuntimeError("demo %d: the setup failed:\n  %s" % (n, "\n  ".join(errors[:10])))


def demo(name, n, show=True, step=False):
    """Runs demo n; returns the list of failed checks."""
    root_pw, user, app_pw = label(name, "root-password"), label(name, "app-user"), label(name, "app-password")
    if show:
        print(paint("Demo %d: %s" % (n, TITLES[n]), "1"), dim("(setup ...)"), flush=True)
    setup(name, n, root_pw)
    failed, same = [], {}
    one = Client(name, user, app_pw, user)
    first_session = cells(one.run("SELECT CONNECTION_ID() AS id;")).pop()
    pending = None  # (the statement in the background, its directives)

    def out(lines):
        if show:
            for line in lines:
                print(red(line) if line.startswith("ERROR") else line)

    def verify(sql, flags, lines):
        what = sql.split("\n")[0][:70]
        is_error = any(l.startswith("ERROR") for l in lines)
        if is_error and not flag(flags, "error"):
            failed.append("demo %d: failed: %s\n    %s" % (n, what, next(l for l in lines if l.startswith("ERROR"))))
        if flag(flags, "error") and not is_error:
            failed.append("demo %d: did not fail as it should: %s" % (n, what))
        text = "\n".join(lines)
        for rx in flag(flags, "expect"):
            if not re.search(rx, text):
                failed.append("demo %d: no match for /%s/ in the output of: %s" % (n, rx, what))
        for key in flag(flags, "same"):
            values = cells(lines, last=True)
            same.setdefault(key, []).append((what, values))

    for comments, flags, sql in blocks(os.path.join(HERE, "%d-demo.sql" % n)):
        if flag(flags, "hidden"):
            verify(sql, flags, one.run(sql))
            continue
        if show:
            print()
            for c in comments:
                print(comment(c))
        if not sql and not flag(flags, "shell"):
            continue
        if step:
            input(dim("[Enter]"))
        shell = flag(flags, "shell")
        if shell:
            if show:
                print(prompt("$ ") + shell[0])
            r = subprocess.run(shell[0], shell=True, capture_output=True, text=True, env=dict(os.environ, NAME=name))
            lines = (r.stdout + r.stderr).rstrip().split("\n")
            out(lines)
            verify(shell[0], flags, lines)
            continue
        if flag(flags, "background"):
            if show:
                print(prompt("mysql> ") + sql.replace("\n", "\n    -> "))
                print(dim("(running; session 2 acts in 2 s)"))
            one.send(sql)
            pending = (sql, flags, time.time())
            time.sleep(2.0)
            continue
        if flag(flags, "session2"):
            sql = sql.replace("@first_session", first_session)
            if show:
                print(paint("session 2> ", "1;33") + sql)
            r = subprocess.run(["docker", "exec", "-e", "MYSQL_PWD", name, "mysql", "-u" + user, "-e", sql],
                               capture_output=True, text=True, env=dict(os.environ, MYSQL_PWD=app_pw))
            lines = [r.stderr.strip() or "Query OK, 0 rows affected"]
            out(lines)
            verify(sql, flags, lines)
            if pending:
                bg_sql, bg_flags, t0 = pending
                lines = one.read()
                if show:
                    print(dim("(session 1, after %.1f s)" % (time.time() - t0)))
                out(lines)
                verify(bg_sql, bg_flags, lines)
                pending = None
            continue
        if show:
            print(prompt("mysql> ") + sql.replace("\n", "\n    -> "))
        lines = one.run(sql)
        out(lines)
        verify(sql, flags, lines)
    one.close()
    for key, got in same.items():
        values = set().union(*(v for _, v in got))
        if len(values) != 1:
            failed.append("demo %d: not the same answer (%s): %s" % (
                n, key, "; ".join("%s -> %s" % (w[:40], ",".join(sorted(v))) for w, v in got)))
    return failed


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("run", help="run one demo, shown as a terminal would")
    r.add_argument("demo", type=int, choices=sorted(TITLES))
    r.add_argument("--step", action="store_true", help="wait for Enter before each statement")
    c = sub.add_parser("check", help="run demos without pauses and check their outcomes")
    c.add_argument("demos", type=int, nargs="*", choices=sorted(TITLES))
    c.add_argument("-v", "--verbose", action="store_true", help="also show the demos' output")
    a = ap.parse_args()
    name = os.environ.get("MLE_NAME", "mle-demo")
    try:
        if subprocess.run(["docker", "container", "inspect", "-f", "{{.State.Running}}", name],
                          capture_output=True, text=True).stdout.strip() != "true":
            sys.exit("demo.py: the container %s is not running (demo.sh start)" % name)
        if a.cmd == "run":
            failed = demo(name, a.demo, show=True, step=a.step)
            for f in failed:
                print(red("CHECK: " + f), file=sys.stderr)
            return
        failed = []
        for n in a.demos or sorted(TITLES):
            t = time.time()
            got = demo(name, n, show=a.verbose)
            print("demo %d (%s): %s, %.0f s" % (n, TITLES[n], "FAILED" if got else "ok", time.time() - t), flush=True)
            failed += got
        for f in failed:
            print(red("  " + f))
        sys.exit(1 if failed else 0)
    except RuntimeError as e:
        sys.exit("demo.py: %s" % e)
    except KeyboardInterrupt:
        sys.exit(130)


if __name__ == "__main__":
    main()
