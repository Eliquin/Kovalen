#!/usr/bin/env bash
# =============================================================================
# make_tls_test_certs.sh - the certificates of the TLS tests (docs/TLS.md,
# src/net/e2e_test.c, tests/net-host.py).
#
# Made fresh at build time with the openssl command, never committed (no
# key goes into git): a test authority, and a server certificate for each
# thing kv_tls must accept or refuse. The authority's certificate becomes
# test-roots.pem, which only the test images carry (as /res/certs/
# test-roots.pem; GNUmakefile TEST_CERTS). The host helper serves each
# certificate from its own TLS port at 10.0.2.2, the host as QEMU's guest
# sees it, so the "good" ones name that address.
#
#   OUT/test-roots.pem        the test authority (trusted on test images)
#   OUT/NAME.pem, NAME.key    what the server for NAME sends, and its key:
#     good-rsa      RSA-2048, through an intermediate (the file holds the
#                   leaf and the intermediate, as a real server sends them)
#     good-ec       ECDSA P-256, signed by the authority itself
#     wrong-name    good, but for other.kovalen.test only
#     expired       valid in 2020 only
#     not-yet       valid from 2035
#     self-signed   signs itself
#     untrusted     signed by an authority that is in no root list
#     sha1          signed with SHA-1 (too weak: refused)
#     no-chain      signed by the intermediate, but sent without it
#
# Usage: tools/make_tls_test_certs.sh OUT_DIR
# =============================================================================
set -euo pipefail

if [ $# -ne 1 ]; then
    echo "usage: $0 OUT_DIR" >&2
    exit 2
fi
OUT="$1"
command -v openssl >/dev/null 2>&1 || { echo "make_tls_test_certs: openssl is needed" >&2; exit 2; }

work="$(mktemp -d "${TMPDIR:-/tmp}/kovalen-tls-test.XXXXXX")"
trap 'rm -rf "$work"' EXIT
mkdir -p "$OUT"

# A tiny `openssl ca` setup, so certificates can carry any dates.
ca_config() {   # ca_config NAME
    mkdir -p "$work/$1"
    : > "$work/$1/index.txt"
    printf '1000\n' > "$work/$1/serial"
    cat > "$work/$1/ca.cnf" <<EOF
[ ca ]
default_ca = this
[ this ]
dir = $work/$1
database = \$dir/index.txt
serial = \$dir/serial
new_certs_dir = \$dir
certificate = \$dir/ca.pem
private_key = \$dir/ca.key
default_md = sha256
policy = any
unique_subject = no
copy_extensions = none
[ any ]
commonName = supplied
[ server ]
basicConstraints = critical, CA:FALSE
keyUsage = critical, digitalSignature, keyEncipherment
extendedKeyUsage = serverAuth
subjectAltName = \$ENV::SAN
[ intermediate ]
basicConstraints = critical, CA:TRUE, pathlen:0
keyUsage = critical, keyCertSign, cRLSign
EOF
}

# An authority: new_ca NAME "Common Name"
new_ca() {
    ca_config "$1"
    openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -sha256 \
        -days 3650 -subj "/CN=$2" \
        -addext "basicConstraints=critical,CA:TRUE" \
        -addext "keyUsage=critical,keyCertSign,cRLSign" \
        -keyout "$work/$1/ca.key" -out "$work/$1/ca.pem" 2>/dev/null
}

# A key: new_key FILE rsa|ec
new_key() {
    if [ "$2" = rsa ]; then
        openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:2048 -out "$1" 2>/dev/null
    else
        openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-256 -out "$1" 2>/dev/null
    fi
}

# sign CA NAME KIND(rsa|ec) SAN EXTENSIONS [openssl ca options...]
sign() {
    local ca="$1" name="$2" kind="$3" san="$4" ext="$5"
    shift 5
    new_key "$work/$name.key" "$kind"
    openssl req -new -key "$work/$name.key" -subj "/CN=$name.kovalen.test" \
        -out "$work/$name.csr" 2>/dev/null
    SAN="$san" openssl ca -batch -config "$work/$ca/ca.cnf" -extensions "$ext" \
        -in "$work/$name.csr" -out "$work/$name.crt" -notext "$@" 2>"$work/$name.log" || {
        cat "$work/$name.log" >&2
        echo "make_tls_test_certs: couldn't sign $name" >&2
        exit 1
    }
}

GOOD_SAN="IP:10.0.2.2,DNS:tls.kovalen.test"

new_ca root "Kovalen Test Authority (test images only)"
new_ca other "An Authority Nobody Trusts"

# The intermediate, signed by the root, then usable as an authority.
sign root intermediate ec "DNS:unused.invalid" intermediate -days 3650
ca_config inter
cp "$work/intermediate.crt" "$work/inter/ca.pem"
cp "$work/intermediate.key" "$work/inter/ca.key"

sign inter good-rsa    rsa "$GOOD_SAN" server -days 825
sign root  good-ec     ec  "$GOOD_SAN" server -days 825
sign root  wrong-name  ec  "DNS:other.kovalen.test" server -days 825
sign root  expired     ec  "$GOOD_SAN" server -startdate 200101000000Z -enddate 201231000000Z
sign root  not-yet     ec  "$GOOD_SAN" server -startdate 350101000000Z -enddate 361231000000Z
sign other untrusted   ec  "$GOOD_SAN" server -days 825
sign root  sha1        rsa "$GOOD_SAN" server -days 825 -md sha1
sign inter no-chain    ec  "$GOOD_SAN" server -days 825

# The self-signed one has no authority at all.
new_key "$work/self-signed.key" ec
openssl req -x509 -key "$work/self-signed.key" -sha256 -days 825 \
    -subj "/CN=self-signed.kovalen.test" -addext "subjectAltName=$GOOD_SAN" \
    -out "$work/self-signed.crt" 2>/dev/null

# What each server sends: its certificate, and for good-rsa the
# intermediate after it (no-chain deliberately leaves it out).
for name in good-rsa good-ec wrong-name expired not-yet untrusted sha1 no-chain self-signed; do
    openssl x509 -in "$work/$name.crt" -out "$work/$name.pem"
    cp "$work/$name.key" "$OUT/$name.key.new"
    mv -f "$OUT/$name.key.new" "$OUT/$name.key"
done
openssl x509 -in "$work/intermediate.crt" >> "$work/good-rsa.pem"
for name in good-rsa good-ec wrong-name expired not-yet untrusted sha1 no-chain self-signed; do
    cp "$work/$name.pem" "$OUT/$name.pem"
done
openssl x509 -in "$work/root/ca.pem" -out "$OUT/test-roots.pem.new"
mv -f "$OUT/test-roots.pem.new" "$OUT/test-roots.pem"
echo "make_tls_test_certs: the test authority and 9 server certificates in $OUT"
