#!/bin/sh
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

# The MLE demos in Docker, for people: build the image, start a container for the demos, check that
# every demo works, show one. HOWTO.md (next to this script) explains each step.
#
#   demo.sh build <server build> <mle build>    build the image from release builds (docker/build-image.sh)
#   demo.sh load <percona-mle-dev.tar.gz>       or load an image saved with docker/publish.sh save
#   demo.sh start                               start the demo container (creates it on first use)
#   demo.sh reset                               a new container with empty data, then start
#   demo.sh check [N ...]                       run every demo (or those given) and check the results
#   demo.sh run N [--step]                      show demo N; --step: Enter runs each statement
#   demo.sh sql | root                          a mysql client in the container (application account | root)
#   demo.sh status | logs | stop | rm           as docker/run.sh
#
# Settings, from the environment (the defaults in brackets):
#   MLE_IMAGE   the image [percona-mle:dev]
#   MLE_NAME    the container [mle-demo]; its data is in the volume <name>-data
#   MLE_PORT    the port on this host [3310]
#   MLE_MEMORY  the container's memory limit [8g]
set -eu

HERE=$(dirname "$(realpath "$0")")
DOCKER_DIR=$(dirname "$HERE")
export MLE_IMAGE="${MLE_IMAGE:-percona-mle:dev}"
export MLE_NAME="${MLE_NAME:-mle-demo}"
export MLE_PORT="${MLE_PORT:-3310}"
export MLE_MEMORY="${MLE_MEMORY:-8g}"

die() { echo "demo.sh: $*" >&2; exit 1; }
usage() { sed -n '/^# The MLE demos/,/^set -eu/p' "$0" | sed -e '$d' -e 's/^# \{0,1\}//'; }
command -v docker >/dev/null 2>&1 || die "docker is not installed"

# numpy's huge pages (mle.numpy_huge_pages = AUTO) follow the host's THP defrag setting; the deck's numbers
# were measured with "defer". Only a note: the demos work either way, numpy is about a third slower without.
thp_note() {
  f=/sys/kernel/mm/transparent_hugepage/defrag
  [ -r $f ] || return 0
  d=$(sed -E 's/.*\[(.*)\].*/\1/' $f)
  case "$d" in
    defer|never) ;;
    *) echo "note: THP defrag is \"$d\" on this host: numpy runs without huge pages (HOWTO.md, \"Timings\")." ;;
  esac
}

case "${1:-}" in
build)
  [ $# -eq 3 ] || die "usage: demo.sh build <server build> <mle build>"
  exec "$DOCKER_DIR/build-image.sh" "$2" "$3" "$MLE_IMAGE"
  ;;
load)
  [ $# -eq 2 ] || die "usage: demo.sh load <percona-mle-dev.tar.gz>"
  # publish.sh save writes percona-mle-<tag>.sha256 next to the archives, one line per archive.
  sum="${2%.tar.gz}.sha256"
  if [ -f "$sum" ]; then
    (cd "$(dirname "$2")" && grep "  $(basename "$2")\$" "$(basename "$sum")" | sha256sum -c -) ||
      die "$2 does not match its checksum in $sum"
  fi
  docker load -i "$2"
  ;;
start)
  "$DOCKER_DIR/run.sh" start
  thp_note
  ;;
reset)
  "$DOCKER_DIR/run.sh" rm
  "$DOCKER_DIR/run.sh" start
  thp_note
  ;;
check)
  shift
  command -v python3 >/dev/null 2>&1 || die "python3 is needed"
  thp_note
  exec python3 "$HERE/demo.py" check "$@"
  ;;
run)
  shift
  [ $# -ge 1 ] || die "usage: demo.sh run N [--step]"
  command -v python3 >/dev/null 2>&1 || die "python3 is needed"
  exec python3 "$HERE/demo.py" run "$@"
  ;;
sql|root|status|logs|stop|rm)
  exec "$DOCKER_DIR/run.sh" "$@"
  ;;
-h|--help|help)
  usage
  ;;
*)
  usage >&2
  exit 1
  ;;
esac
