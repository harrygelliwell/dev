#!/bin/sh
# Builds a private copy of the tree and runs the tests against it, so build/ (and a tbd
# running from it) stays untouched. Usage: tests/run.sh [unittest args, e.g. -k lfo]; without args all tests run in parallel
set -e
cd "$(dirname "$0")/.."
stage=${TB_ROOT:-${TMPDIR:-/tmp}/tty_beats_stage}
mkdir -p "$stage"
rm -rf "$stage/src" "$stage/plugins" "$stage/include" "$stage/tests" "$stage/projects" "$stage/.claude"
cp -a src plugins include tests projects samples .claude Makefile macros.tb "$stage/"
make -s -C "$stage"
export TB_ROOT="$stage"
make -s -C "$stage" build/unit
"$stage/build/unit"
cd "$stage/tests"
if [ $# -eq 0 ]; then exec python3 parallel.py; fi
exec python3 -m unittest discover -s . -t . "$@"
