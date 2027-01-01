#!/bin/sh
# tests/host/command-index-test.sh - help's index of the commands (K1786):
# every /bin command (user/commands/NAME.c) names exactly one known group,
# the index made from them lists each one, and tools/command_index.sh
# refuses a command without a group, with two, or with an unknown one.
# (That each command ANSWERS --help with exit 0 and the same group is
# checked on Kovalen, by kosh's --selftest: the commands run only there.)
#
#   tests/host/command-index-test.sh SCRATCH_DIR
set -eu

scratch=${1:?usage: $0 SCRATCH_DIR}
mkdir -p "$scratch"
tool=tools/command_index.sh
fail() { echo "command-index-test: $*" >&2; exit 1; }

# 1. The real commands: one index entry each, every group known.
"$tool" "$scratch/index.h" user/commands/*.c || fail "the real commands were refused"
commands=$(ls user/commands/*.c | wc -l | tr -d ' ')
entries=$(grep -c '^    { "' "$scratch/index.h" || true)
[ "$entries" -eq "$commands" ] || fail "$entries index entries for $commands commands"
grep -q "^#define COMMAND_INDEX_COUNT $commands\$" "$scratch/index.h" || fail "the count"
for file in user/commands/*.c; do
    name=$(basename "$file" .c)
    grep -q "^    { \"$name\", HELP_GROUP_[A-Z]* },\$" "$scratch/index.h" ||
        fail "$name is not in the index"
done
# Sorted by name (kosh looks names up by halves).
sed -n 's/^    { "\([^"]*\)".*/\1/p' "$scratch/index.h" > "$scratch/names"
LC_ALL=C sort -c "$scratch/names" || fail "the index is not sorted"
# Every group in use is one help_group.h defines.
sed -n 's/.*HELP_GROUP_\([A-Z]*\) },$/\1/p' "$scratch/index.h" | sort -u > "$scratch/used"
sed -n 's/^    HELP_GROUP_\([A-Z]*\),.*/\1/p' user/include/help_group.h | grep -v '^NONE$' \
    | sort -u > "$scratch/known"
[ -z "$(comm -23 "$scratch/used" "$scratch/known")" ] || fail "a group help_group.h lacks"

# 2. The refusals: nothing is written, exit 1, the file named.
mkdir -p "$scratch/bad"
printf 'static struct command c = {\n    .name = "x",\n};\n' > "$scratch/bad/none.c"
printf '    .group = HELP_GROUP_FILES,\n    .group = HELP_GROUP_USERS,\n' > "$scratch/bad/two.c"
printf '    .group = HELP_GROUP_NETWORKS,\n' > "$scratch/bad/unknown.c"
printf '    .group = HELP_GROUP_NONE,\n' > "$scratch/bad/zero.c"
printf '    .group = HELP_GROUP_FILES,\n' > "$scratch/bad/BadName.c"
for bad in none two unknown zero BadName; do
    rm -f "$scratch/out.h"
    if "$tool" "$scratch/out.h" "$scratch/bad/$bad.c" 2> "$scratch/err"; then
        fail "$bad.c was taken"
    fi
    [ ! -e "$scratch/out.h" ] || fail "$bad.c: an index was written"
    grep -q "$bad.c" "$scratch/err" || fail "$bad.c: the refusal doesn't name the file"
done
# A good one beside a bad one: still refused as a whole.
printf '    .group = HELP_GROUP_FILES,\n' > "$scratch/bad/good.c"
if "$tool" "$scratch/out.h" "$scratch/bad/good.c" "$scratch/bad/none.c" 2> /dev/null; then
    fail "a bad command beside a good one was taken"
fi
# And the good one alone is taken.
"$tool" "$scratch/out.h" "$scratch/bad/good.c" || fail "a good command was refused"
grep -q '{ "good", HELP_GROUP_FILES },' "$scratch/out.h" || fail "the good entry"

echo "command-index-test: $commands commands, each in one known group; 6 refusals checked"
