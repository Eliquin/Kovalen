#!/bin/sh
# tools/command_index.sh - kosh's index of the /bin commands and their
# groups (K1786), made at build time from the commands themselves.
#
#   tools/command_index.sh OUT.h user/commands/*.c
#
# Each user/commands/NAME.c is /bin/NAME and names its group in its own
# definition, in exactly one line of the form
#
#       .group = HELP_GROUP_FILES,
#
# (struct command, user/include/command.h; the groups: help_group.h).
# This reads that line from every command and writes a C table, sorted by
# name, that kosh's `help` and Tab completion read - so listing the
# groups costs no file and no program run. It refuses (exit 1, nothing
# written) a command with no group line, with two, or with a group that
# help_group.h doesn't define; the compiler checks the same line in the
# command itself, and kosh's --selftest checks on Kovalen that every
# command's --help says the group this index gives it.
#
# tests/host/command-index-test.sh checks this script's refusals.
set -eu

if [ $# -lt 2 ]; then
    echo "usage: $0 OUT.h user/commands/NAME.c..." >&2
    exit 2
fi
out=$1
shift
here=$(dirname "$0")
groups_header="$here/../user/include/help_group.h"
# The groups help_group.h defines (HELP_GROUP_NONE and _COUNT are not).
known=$(sed -n 's/^    HELP_GROUP_\([A-Z]*\),.*/\1/p' "$groups_header" | grep -v '^NONE$' || true)
if [ -z "$known" ]; then
    echo "$0: no groups found in $groups_header" >&2
    exit 1
fi

tmp="$out.new.$$"
trap 'rm -f "$tmp" "$tmp.rows"' EXIT
: > "$tmp.rows"
failed=0
for file in "$@"; do
    name=$(basename "$file" .c)
    case "$name" in
        *[!a-z0-9_-]*|'')
            echo "$file: a command's name is lower-case letters, digits, '-' and '_'" >&2
            failed=1
            continue ;;
    esac
    lines=$(grep -c '^[[:space:]]*\.group[[:space:]]*=' "$file" || true)
    if [ "$lines" -ne 1 ]; then
        echo "$file: needs exactly one '.group = HELP_GROUP_...,' line in its struct command (has $lines)" >&2
        failed=1
        continue
    fi
    group=$(sed -n 's/^[[:space:]]*\.group[[:space:]]*=[[:space:]]*HELP_GROUP_\([A-Z]*\),[[:space:]]*$/\1/p' "$file")
    if [ -z "$group" ] || ! printf '%s\n' "$known" | grep -qx "$group"; then
        echo "$file: its .group line names no group of help_group.h ($(printf '%s' "$known" | tr '\n' ' '))" >&2
        failed=1
        continue
    fi
    printf '%s %s\n' "$name" "$group" >> "$tmp.rows"
done
[ "$failed" -eq 0 ] || exit 1

count=$(wc -l < "$tmp.rows" | tr -d ' ')
{
    echo "/* Made by tools/command_index.sh from user/commands/NAME.c: do not edit."
    echo " * Each command's group, from its own .group line (K1786). */"
    echo "#define COMMAND_INDEX_COUNT $count"
    echo "static const struct command_index_entry command_index[COMMAND_INDEX_COUNT] = {"
    LC_ALL=C sort "$tmp.rows" | while read -r name group; do
        printf '    { "%s", HELP_GROUP_%s },\n' "$name" "$group"
    done
    echo "};"
} > "$tmp"
mv "$tmp" "$out"
