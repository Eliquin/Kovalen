#!/bin/sh
# kui_lua_notices.sh - the licence notices every app written in Lua
# carries (TK6; docs/APPS-SDK.md "Apps in Lua"). Its package holds kui-lua,
# the runner, as the app's program, and the runner is built from Lua and
# musl (both MIT, whose notices must go with every copy). Writes into OUT:
#
#   lua.txt    Lua's notice: the comment at the end of src/lua.h (Lua's
#              tarball has no licence file), as tools/make_licenses.sh
#              takes it for /res/licenses
#   musl.txt   musl's COPYRIGHT
#
# each under a header saying what it is and where it came from. The
# tarballs are the SHA-256-checked ones tools/fetch_lua.sh and
# tools/fetch_musl.sh fetch into external/.
#
# Usage: tools/kui_lua_notices.sh OUT
set -eu
[ $# -eq 1 ] || { echo "usage: $0 OUT" >&2; exit 2; }
OUT="$1"
EXTERNAL_DIR="${EXTERNAL_DIR:-external}"

value() {
    v="$(sed -n "s/^$2=\"\([^\"]*\)\".*/\1/p" "tools/$1" | head -n 1)"
    [ -n "$v" ] || { echo "kui_lua_notices: no $2 in tools/$1" >&2; exit 1; }
    printf '%s' "$v"
}
LUA_VERSION="$(value fetch_lua.sh VERSION)"
LUA_SHA="$(value fetch_lua.sh SHA256)"
MUSL_VERSION="$(value fetch_musl.sh VERSION)"
MUSL_SHA="$(value fetch_musl.sh SHA256)"
LUA_TAR="$EXTERNAL_DIR/lua-$LUA_VERSION.tar.gz"
MUSL_TAR="$EXTERNAL_DIR/musl-$MUSL_VERSION.tar.gz"
for t in "$LUA_TAR" "$MUSL_TAR"; do
    [ -s "$t" ] || { echo "kui_lua_notices: $t is missing (tools/fetch_*.sh fetch it)" >&2; exit 1; }
done

mkdir -p "$OUT"
line="----------------------------------------------------------------------"
{
    printf 'Lua %s - MIT\n' "$LUA_VERSION"
    printf 'In this app: its program, kui-lua (Kovalen UI'"'"'s Lua runner), runs\n'
    printf 'main.lua with Lua, built unchanged with musl.\n'
    printf 'Source: https://www.lua.org/ftp/lua-%s.tar.gz,\n' "$LUA_VERSION"
    printf 'SHA-256 %s;\nthe text is the notice at the end of src/lua.h\n' "$LUA_SHA"
    printf '%s\n\n' "$line"
    tar -xzOf "$LUA_TAR" "lua-$LUA_VERSION/src/lua.h" |
        sed -n '/^\* Copyright (C) .* Lua\.org/,/^\*\*\*\*\*/p' | sed '$d' |
        sed 's/^\* \{0,1\}//'
} > "$OUT/lua.txt.new"
{
    printf 'musl %s - MIT\n' "$MUSL_VERSION"
    printf 'In this app: the C library linked into its program, kui-lua (with\n'
    printf 'Kovalen'"'"'s overlay)\n'
    printf 'Source: https://musl.libc.org/releases/musl-%s.tar.gz,\n' "$MUSL_VERSION"
    printf 'SHA-256 %s\n' "$MUSL_SHA"
    printf '%s\n\n' "$line"
    tar -xzOf "$MUSL_TAR" "musl-$MUSL_VERSION/COPYRIGHT"
} > "$OUT/musl.txt.new"
# a notice that came out empty (a sed that matched nothing) is an error
for f in lua musl; do
    if [ "$(wc -l < "$OUT/$f.txt.new")" -lt 12 ]; then
        echo "kui_lua_notices: $f's notice came out empty" >&2
        exit 1
    fi
    mv -f "$OUT/$f.txt.new" "$OUT/$f.txt"
done
