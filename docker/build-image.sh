#!/bin/bash
# Builds the percona-mle image (19-docker.md) from a release build of Percona
# Server (with the language router) and a release build of percona-mle
# against it: installs the server and the MLE install components (the
# packages' split, 21-packaging.md) into a staging directory, with the JDK as
# <mle dir>/jdk: the trimmed runtime of an MLE build with -DMLE_BUILD_JDK=ON,
# else a copy of the GraalVM JDK the build used (MLE_JAVA_HOME). Then runs
# docker build.
#
#   docker/build-image.sh [--tools] <server build> <mle build> [image tag]
#
# --tools also builds <image>-tools (mle_package with npm, Maven, GraalPy).
# MLE_SOURCE_URL (environment) sets the image's source label (the repository URL).
set -euo pipefail
TOOLS=no
if [ "${1:-}" = "--tools" ]; then TOOLS=yes; shift; fi
USAGE="usage: build-image.sh [--tools] <server build> <mle build> [image tag]"
SERVER=$(realpath "${1:?$USAGE}")
BUILD=$(realpath "${2:?$USAGE}")
TAG=${3:-percona-mle:dev}
HERE=$(dirname "$(realpath "$0")")
CTX=$(mktemp -d "${TMPDIR:-/tmp}/percona-mle.XXXXXX")
TOOLS_CTX=
trap 'rm -rf "$CTX" ${TOOLS_CTX:+"$TOOLS_CTX"}' EXIT

grep -q '^CMAKE_PROJECT_NAME:STATIC=percona-mle$' "$BUILD/CMakeCache.txt" ||
  { echo "build-image.sh: $BUILD is not a build of percona-mle" >&2; exit 1; }
grep -q '^WITH_LANG_ROUTER:BOOL=ON' "$SERVER/CMakeCache.txt" ||
  { echo "build-image.sh: $SERVER is not a server build with the language router" >&2; exit 1; }
JAVA_HOME_BUILD=$(sed -n 's/^MLE_JAVA_HOME:PATH=//p' "$BUILD/CMakeCache.txt")
MLE_DIR="$CTX/stage/lib/plugin/mle"

echo "Installing $SERVER and $BUILD into the image context"
for c in Server Client SharedLibraries; do
  cmake --install "$SERVER" --prefix "$CTX/stage" --component "$c" >> "$CTX/install.log"
done
for c in MleCommon MleCore MlePythonRuntime MlePython MleTools; do
  cmake --install "$BUILD" --prefix "$CTX/stage" --component "$c" >> "$CTX/install.log"
done
# The CPython worker (LANGUAGE CPYTHON), when the build has it (exp design note 62).
if grep -q '^MLE_CPYTHON:BOOL=ON' "$BUILD/CMakeCache.txt"; then
  cmake --install "$BUILD" --prefix "$CTX/stage" --component MleCPython >> "$CTX/install.log"
fi
# The V8 worker (LANGUAGE JS), when the build has it (exp design note 63).
if grep -q '^MLE_V8:BOOL=ON' "$BUILD/CMakeCache.txt"; then
  cmake --install "$BUILD" --prefix "$CTX/stage" --component MleV8 >> "$CTX/install.log"
fi
if grep -q '^MLE_BUILD_JDK:BOOL=ON' "$BUILD/CMakeCache.txt"; then
  cmake --install "$BUILD" --prefix "$CTX/stage" --component MleJdk >> "$CTX/install.log"
else
  echo "Adding the GraalVM JDK from $JAVA_HOME_BUILD (no -DMLE_BUILD_JDK=ON)"
  cp -a "$(realpath "$JAVA_HOME_BUILD")/." "$MLE_DIR/jdk/"
  rm -rf "$MLE_DIR/jdk/lib/src.zip" "$MLE_DIR/jdk/jmods"
fi
# Not needed in a server image.
rm -rf "$CTX/stage/mysql-test" "$CTX/stage/man" "$CTX/stage/docs" \
       "$CTX/stage/include" "$CTX/stage/lib/mysqlrouter" 2>/dev/null || true


cp "$HERE/Dockerfile" "$HERE/my.cnf" "$HERE/mle-entrypoint.sh" "$CTX/"
du -sh "$CTX/stage" "$MLE_DIR/jdk"
# Labels: the package version (0.1.0~rc1 -> 0.1.0-rc1), the commits of both builds' sources.
rev() {
  local r
  r=$(git -C "$1" rev-parse --short=12 HEAD 2>/dev/null) || { echo unknown; return; }
  git -C "$1" diff --quiet HEAD -- 2>/dev/null || r="$r-dirty"
  echo "$r"
}
MLE_SRC=$(sed -n 's/^CMAKE_HOME_DIRECTORY:INTERNAL=//p' "$BUILD/CMakeCache.txt")
SERVER_SRC=$(sed -n 's/^CMAKE_HOME_DIRECTORY:INTERNAL=//p' "$SERVER/CMakeCache.txt")
MLE_VERSION=$(sed -n 's/^SET(MLE_VERSION "\([^"]*\)".*/\1/p' "$MLE_SRC/cmake/packaging.cmake" | tr '~' '-')
docker build -t "$TAG" \
  --build-arg MLE_VERSION="${MLE_VERSION:-unknown}" \
  --build-arg MLE_REVISION="$(rev "$MLE_SRC")" \
  --build-arg SERVER_REVISION="$(rev "$SERVER_SRC")" \
  --build-arg MLE_CREATED="$(date -u +%Y-%m-%dT%H:%M:%SZ)" \
  --build-arg MLE_SOURCE_URL="${MLE_SOURCE_URL:-}" \
  "$CTX"

if [ "$TOOLS" = yes ]; then
  VERSION=$(sed -n 's:.*<graalvm.version>\(.*\)</graalvm.version>.*:\1:p' "$HERE/../worker/graalvm/pom.xml")
  # <name>-tools:<tag>. The tag follows the last colon of the last path
  # component (a colon before that is a registry's port); none: latest.
  case "${TAG##*/}" in
    *:*) TOOLS_TAG="${TAG%:*}-tools:${TAG##*:}" ;;
    *) TOOLS_TAG="$TAG-tools:latest" ;;
  esac
  TOOLS_CTX=$(mktemp -d "${TMPDIR:-/tmp}/percona-mle-tools.XXXXXX")
  cp "$HERE/Dockerfile.tools" "$HERE/graalpy" "$TOOLS_CTX/"
  docker build -t "$TOOLS_TAG" -f "$TOOLS_CTX/Dockerfile.tools" \
    --build-arg BASE="$TAG" --build-arg GRAALVM_VERSION="$VERSION" "$TOOLS_CTX"
fi
