#!/bin/sh
# Context for the perform skill: the reference comes from the binary itself (so it is never stale),
# followed by the live state. Always exits 0, so a missing tbd does not abort the skill.
cd "$(dirname "$0")/../../.." || exit 0

echo "# Reference (build/tbd --context)"
echo
# an old tbd would take --context for a project file and start up, so look at its usage first
if [ -x build/tbd ] && build/tbd --help 2>&1 | grep -q -- --context; then
    build/tbd --context 2>/dev/null || echo "(build/tbd --context failed)"
else
    echo "build/tbd is missing or too old (no --context): the user has to run make."
    echo "Until then: build/tb help, build/tb plugin list, build/tb samples."
fi

echo
echo "# Current state (build/tb status)"
echo
echo '```'
build/tb status 2>&1 || echo "tbd is not running. The user starts it: build/tbd projects/demo.tb"
echo '```'
exit 0
