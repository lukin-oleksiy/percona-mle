#!/bin/sh
# Javadoc of the JVM worker for mle_docs (docs/CMakeLists.txt): package-private and private members too, with the
# worker's dependencies on the class path. Doclint's findings go to <out>/warnings.log; the target documents, it
# does not gate, so only javadoc's own failure fails it.
#   javadoc.sh <javadoc> <out dir> <source dir> <dependency jar dir>
set -u
javadoc=$1 out=$2 src=$3 deps=$4
rm -rf "$out" && mkdir -p "$out" || exit 1
if ! "$javadoc" -quiet -d "$out" -sourcepath "$src" -subpackages com.percona.mle -classpath "$deps/*" \
    -private -encoding UTF-8 -docencoding UTF-8 -charset UTF-8 \
    -doctitle 'Percona MLE: the JVM worker' -windowtitle 'Percona MLE' \
    -Xdoclint:all,-missing -Xmaxwarns 10000 -Xmaxerrs 10000 \
    --add-modules jdk.incubator.vector >"$out/warnings.log" 2>&1; then
  echo "mle_docs: javadoc failed, see $out/warnings.log" >&2
  exit 1
fi
