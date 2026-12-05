#!/usr/bin/env bash
# =============================================================================
# make_signing_key.sh - make the owner's Secure Boot key (the "MOK").
#
#   tools/secureboot/make_signing_key.sh [folder] [name on the certificate]
#
# Makes, in the folder (default: keys/ in the repository, which git
# ignores):
#   kovalen-mok.key   the PRIVATE key (RSA 2048, PEM, readable only by you).
#                     Whoever has it can make the laptop boot their code
#                     once this key is enrolled. Never commit it, never put
#                     it on the boot stick. docs/SECURE_BOOT.md, "Keeping
#                     the key", lists ways to keep it.
#   kovalen-mok.crt   the certificate (public, PEM): what the build signs
#                     with, next to the key
#   kovalen-mok.cer   the same certificate in DER, the format MokManager
#                     enrolls (the build also puts it on the stick as
#                     /KOVALEN.CER)
#
# Then build with
#   make KOVALEN_SIGNING_KEY=keys/kovalen-mok.key KOVALEN_SIGNING_CERT=keys/kovalen-mok.crt
# (or leave the files in keys/: make finds them there by itself).
#
# shim accepts RSA 2048 keys with SHA-256 signatures; the certificate is
# marked for code signing only. It is valid for 10 years; shim does not
# check certificate dates, so an expired one keeps working until the
# owner replaces it.
#
# It refuses to overwrite an existing key: a new key means enrolling again
# at the blue MokManager screen.
# =============================================================================
set -euo pipefail

DIR="${1:-keys}"
NAME="${2:-Kovalen owner key ($(hostname 2>/dev/null || echo build) $(date -u +%Y-%m-%d))}"
KEY="$DIR/kovalen-mok.key"
CRT="$DIR/kovalen-mok.crt"
CER="$DIR/kovalen-mok.cer"

command -v openssl >/dev/null 2>&1 || { echo "make_signing_key: openssl is needed" >&2; exit 2; }
if [ -e "$KEY" ] || [ -e "$CRT" ]; then
    echo "make_signing_key: $KEY or $CRT already exists - not overwritten." >&2
    echo "  (A new key must be enrolled again in MokManager. Move the old one away first" >&2
    echo "   if that is really what you want.)" >&2
    exit 1
fi

mkdir -p "$DIR"
chmod 700 "$DIR"
umask 077
openssl req -new -x509 -newkey rsa:2048 -nodes -sha256 -days 3650 \
    -subj "/CN=${NAME//\//-}/" \
    -addext "basicConstraints=critical,CA:FALSE" \
    -addext "keyUsage=critical,digitalSignature" \
    -addext "extendedKeyUsage=codeSigning" \
    -keyout "$KEY" -out "$CRT" 2>/dev/null
chmod 600 "$KEY"
chmod 644 "$CRT"
openssl x509 -in "$CRT" -outform DER -out "$CER"
chmod 644 "$CER"

echo "Made the owner's Secure Boot key:"
echo "  $KEY   PRIVATE - keep it safe, never share or commit it"
echo "  $CRT   certificate (for the build)"
echo "  $CER   certificate for MokManager"
echo "Its fingerprint (MokManager shows it when you enroll; check they match):"
openssl x509 -in "$CRT" -noout -fingerprint -sha1 | sed 's/^/  /'
openssl x509 -in "$CRT" -noout -fingerprint -sha256 | sed 's/^/  /'
echo "Now build: make   (keys/ is used by itself), and see docs/SECURE_BOOT.md."
