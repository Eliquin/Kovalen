#!/bin/sh
# build_commit.sh - the commit Kovalen is built from, for the build stamp
# (GNUmakefile, KERNEL_COMMIT): the short hash, with "+" after it if
# tracked files have changes not yet committed. Prints nothing without git.
c=$(git rev-parse --short=7 HEAD 2>/dev/null) || exit 0
if [ -n "$(git status --porcelain --untracked-files=no 2>/dev/null)" ]; then
    c="$c+"
fi
echo "$c"
