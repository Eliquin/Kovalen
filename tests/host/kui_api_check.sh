#!/bin/sh
# kui_api_check.sh - the API 1.0 freeze, checked (make kui-host-test).
#
# tests/host/kui_api_1_0.c is the frozen record of kui's C interface
# (tools/kui_api_freeze.py wrote it when the owner froze the API on 23
# December 2026). This compiles it against today's headers: anything but
# an addition fails. Then it proves the check bites: three changes the
# freeze forbids are made in a copy of kui.h (a return type, an
# enumerator's value, a field's type), and each copy must fail to build;
# an addition (a new function, a new field at the end of a struct that
# starts with size) must still build.
set -eu
out="$1"
CC="gcc -std=gnu11 -Wall -Wextra -Werror -Wno-array-parameter -DKUI_HOST"
$CC -Isrc -Iuser/include -Iuser -c tests/host/kui_api_1_0.c -o "$out/kui_api_1_0.o"

copy() {    # $1: what; $2: sed expression applied to kui.h
    rm -f "$out/kui-api-copy/kui/"*
    mkdir -p "$out/kui-api-copy/kui"
    cp user/kui/theme.h user/kui/tokens.h "$out/kui-api-copy/kui/"
    sed "$2" user/kui/kui.h > "$out/kui-api-copy/kui/kui.h"
    if cmp -s user/kui/kui.h "$out/kui-api-copy/kui/kui.h"; then
        echo "kui_api_check: the change \"$1\" matched nothing in kui.h"; exit 1
    fi
}
build_copy() {
    $CC -I"$out/kui-api-copy" -Isrc -Iuser/include -Iuser -c tests/host/kui_api_1_0.c \
        -o "$out/kui-api-copy/x.o" 2>/dev/null
}
bites() {
    copy "$1" "$2"
    if build_copy; then
        echo "kui_api_check: the change \"$1\" was not caught"; exit 1
    fi
}
allowed() {
    copy "$1" "$2"
    if ! build_copy; then
        echo "kui_api_check: the addition \"$1\" was refused"; exit 1
    fi
}
bites "kui_version returns int"   's/^uint32_t kui_version(void);/int kui_version(void);/'
bites "KUI_ROW becomes 2"          's/^    KUI_ROW = 1,/    KUI_ROW = 2,/'
bites "kui_msg.value becomes int32_t" '/^struct kui_msg {/,/^};/s/^    int64_t  value;/    int32_t  value;/'
allowed "a new function"         's/^uint32_t kui_version(void);/&\nint kui_added_later(void);/'
allowed "a field added to kui_msg" '/^struct kui_msg {/,/^};/s/^};/    uint32_t added_later;\n};/'
rm -f "$out/kui-api-copy/kui/"* "$out/kui-api-copy/x.o"
echo "kui API 1.0: $(grep -c '^extern' tests/host/kui_api_1_0.c) functions and $(grep -c '^FROZEN' tests/host/kui_api_1_0.c) checks hold; 3 forbidden changes caught, 2 additions allowed"
