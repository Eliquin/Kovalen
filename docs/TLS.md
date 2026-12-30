# TLS on Kovalen

How Kovalen's programs reach the encrypted web (PLAN.md G7c, owner,
15-16 December 2026). Read with `user/include/kv_tls.h` (the interface)
and `user/musl/tls/kv_tls.c` (the code).

## 1. What it is

- **Mbed TLS 3.6.8**, the 3.6 long-term-support branch (Apache-2.0,
  maintained by Trusted Firmware, with published security advisories),
  ported unchanged. It was chosen over BearSSL, which stops at TLS 1.2 and
  has had no release since 2018 (PLAN.md section 7, rule 6).
- **kv_tls**, Kovalen's small layer on top of it (`kv_tls.h`): connect,
  read, write, close, the connection's details, and one error per kind of
  refusal, with a sentence that names the rule that refused.
- **`fetch https://`** is its first user (also `wget` in the shell).
  Apps get it through the app SDK (`KV_TLS_LIBS`, docs/APPS-SDK.md).

TLS runs **in the program**, never in the kernel: `libkvtls.a` is a
user-space library built with Kovalen's musl. It reaches the kernel only
through musl and Kovalen's sockets (`sockets.h`). No new kernel code or
system call came with it.

## 2. Where it comes from

| Piece | Fetched by | Pinned by | Kept in |
|---|---|---|---|
| Mbed TLS 3.6.8 release tarball | `tools/fetch_mbedtls.sh` | SHA-256 (the release asset; its files were compared one by one with git tag v3.6.8) | `external/` (not in git) |
| Mozilla's root certificates (curl's extraction of 2026-12-03, 113 roots) | `tools/fetch_cacerts.sh` | SHA-256 (as curl.se publishes it) | `external/`, then `/boot/res/certs/roots.pem` |
| The TLS tests' authority and server certificates | `tools/make_tls_test_certs.sh` (openssl, at build time) | made fresh | `build/tls-test/`, never committed |

`user/musl/mbedtls.mk` unpacks the tarball and compiles `library/*.c`
as they are, with our configuration
(`user/musl/tls/kovalen_mbedtls_config.h`). The repository keeps only
that configuration, kv_tls and the build files.

**Following advisories.** When Mbed TLS publishes an advisory for 3.6,
the fix is taken by raising `VERSION` and `SHA256` in
`tools/fetch_mbedtls.sh`. Until then the advisory is a debt row in
PLAN.md. The same applies to the root list: when Mozilla distrusts an
authority, `tools/fetch_cacerts.sh` moves to the next date at once.

## 3. What is allowed

The configuration file replaces Mbed TLS's default, so anything not
switched on there is not compiled in at all.

- **Versions:** TLS 1.3 and TLS 1.2, client only. No SSL 3 or TLS 1.0/1.1,
  no renegotiation (not compiled), no compression.
- **Suites** (`kv_tls.c: suites`): TLS 1.3's AES-128-GCM, AES-256-GCM and
  ChaCha20-Poly1305. TLS 1.2 is limited to ECDHE with ECDSA or RSA, using
  AES-GCM or ChaCha20-Poly1305. Every suite has forward secrecy. There is
  no CBC and no RSA key exchange.
- **Groups:** X25519, P-256, P-384, P-521.
- **Certificates:** Mbed TLS's default profile: SHA-256 or better, RSA of
  2048 bits or more, the curves above. A SHA-1-signed chain is refused.
  SHA-1 is compiled in for one reason only: three of Mozilla's roots sign
  themselves with it, and Mbed TLS can't even parse a certificate whose
  signature algorithm it lacks. A root's own signature is never checked,
  and no signature that is checked may use SHA-1 (the profile, and the
  signature algorithms we offer, which have none). The first test run
  found this: `tlstest unit` checks that all 113 roots parse.

## 4. Trust: the rules no program can change

1. **The chain must lead to a root in `/res/certs/roots.pem`.** The file
   is on the boot image, so it is hash checked at boot like every boot
   file. If it has been changed on the stick, it is left out, and then
   every connection is refused with "no root certificates". No program
   can add a root.
2. **The certificate must name the host asked for** (DNS name or IP
   address in subjectAltName).
3. **There is no switch to skip either check.** `kv_tls.h` has no option
   for it, and the shared Mbed TLS configuration is set to
   `VERIFY_REQUIRED` once, inside the library.
4. **The dates are checked against the wall clock.** If the clock isn't
   set, or reads earlier than the root list's date, kv_tls refuses before
   it touches the network and says *the clock is wrong* (with the date it
   read and `date set ...`). It never reports a vague "certificate not
   valid".
5. **A connection that is cut is not an end.** Over TLS, a body that runs
   "until the server closes" must end with TLS's close message. A TCP
   close without it is `KV_TLS_E_TRUNCATED`, and `fetch` deletes the
   partial file, so nobody can shorten a download into looking complete.
6. **No downgrade by redirect:** `fetch` refuses a redirect from
   `https://` to `http://`.

The test images also carry `/res/certs/test-roots.pem`: the test servers'
own authority, made at build time. Only images that carry the test
programs get it (GNUmakefile `TEST_CERTS`), and under `/res` it can only
come from the hash-checked boot image. A release stick has no such file
and no hash for one.

## 5. Randomness

Mbed TLS's own search for entropy is switched off
(`MBEDTLS_NO_PLATFORM_ENTROPY`). Its one source is
`mbedtls_hardware_poll` (`kv_tls_random.c`), which reads `getrandom`.
musl's Kovalen layer answers that from the kernel's READY generator
(`SOCKET_RANDOM`, `random_bytes_secure`, G4): it hands out only bytes the
generator has earned. Before the generator is ready (a moment after boot
on a machine with no CPU source), getrandom waits a second and then
fails. PSA (Mbed TLS's crypto core) then doesn't start, and kv_tls says
*"the system's random generator isn't ready yet"*. It fails closed and
never uses weaker numbers. The next connection tries again. Mbed TLS's
CTR_DRBG is seeded only from this source, and reseeded from it.

## 6. Errors

Every failure is one `KV_TLS_E_*` (or `-errno` from the network) and a
sentence in the caller's `why` buffer. For example:

    fetch: 10.0.2.2's certificate isn't signed by any authority in
    /res/certs/roots.pem (the rule: the chain must lead to a trusted root)

`fetch` exits with 6 when TLS itself refused (the certificate, the clock,
the generator, the server's TLS). It exits with 1 for a network error.
When a chain is both untrusted and wrong in other ways, the untrusted
complaint comes first, because the others are moot then.

## 7. Using it in a program

    #include "kv_tls.h"
    char why[KV_TLS_WHY_MAX];
    struct kv_tls *t;
    if (kv_tls_connect(&t, "example.org", 443, 10000, why, sizeof why) < 0) {
        show(why);                    /* already says which rule refused */
        return;
    }
    kv_tls_write_all(t, request, length);
    long n = kv_tls_read(t, buffer, sizeof buffer);   /* 0: closed properly */
    kv_tls_close(t);

Link with `KV_TLS_LIBS` (in this repository, `user/musl/mbedtls.mk`; for
apps, `build/app-sdk.mk`). One connection belongs to one thread at a
time. Different threads may each have their own connections.

## 8. Tests

- **`tlstest unit`** (on Kovalen, test image): the clock rule at its
  edges, the words for every error, bad host names refused before the
  network, the random hook, and the shipped root list (every certificate
  parses with our build, and kv_tls trusts them all).
- **`tlsselftest`**: Mbed TLS's own known-answer self-test, unchanged,
  for every algorithm we build, run on Kovalen.
- **The end-to-end test** (`src/net/e2e_test.c` with `tests/net-host.py`):
  the host serves one TLS server per case, and the guest must
  - connect to TLS 1.3 (RSA chain through an intermediate), TLS 1.2 with
    ECDSA, and TLS 1.2 with ChaCha20;
  - download 3 MB with `fetch https://` (SHA-256 checked);
  - finish a body that ends with TLS's close, and fail one that is merely
    cut, leaving no file behind;
  - refuse a redirect from https to http;
  - refuse, each for its own reason, a wrong name, expired, not yet
    valid, self-signed, an unknown authority, SHA-1, a missing
    intermediate, CBC-only, TLS 1.1 only (when the host's OpenSSL can
    still serve it), and a server that doesn't speak TLS at all.
- **Fuzzers** (`make fuzz-tls`, quick in `make test`; tools/fuzz/tls):
  Mbed TLS's own client, certificate and public-key harnesses built with
  OUR configuration, plus `kvtls`, which runs kv_tls.c unchanged over a
  fake socket of hostile bytes in pieces of any size.
- **The cost** (`tlstest bench`, printed by the end-to-end test): the
  average and worst time of a full handshake, and MB/s of a 3 MB
  download, for TLS 1.3 and TLS 1.2.

## 9. Open, and what needs the Legion

- On the Legion (Secure Boot on): `fetch https://` from real sites over
  Wi-Fi (real chains, RSA and ECDSA, OCSP-stapled servers), the
  handshake time and MB/s with AES-NI, and `fetch` right after boot while
  the generator may still be warming up.
- No revocation checking (CRL/OCSP) yet, and BSD-socket programs can't
  use kv_tls yet: PLAN.md K477, K479.
- No session resumption, on purpose (K478, measured 30 December 2026):
  in QEMU (no KVM, 4 CPUs) a full TLS 1.3 handshake (RSA-2048 chain,
  X25519) took 34 ms on average (worst 91 ms) and TLS 1.2 (ECDSA P-256)
  38 ms (worst 90 ms). A TLS 1.3 resumption keeps the X25519 exchange
  (forward secrecy) and the same single round trip, so it would save
  only the certificate chain's check, a part of those 34 ms; and no
  Kovalen program reconnects to the same server often: `fetch` makes one
  connection a run, and keeping tickets between runs would mean a secret
  per person on disk. Reopen when a program makes many connections to
  one server (BSD sockets on kv_tls, K479).
- Measured in QEMU only (16 December 2026): a full handshake 37 ms on
  average (TLS 1.3, RSA-2048 chain, X25519; worst 94 ms) and 41 ms
  (TLS 1.2, ECDSA P-256); a 3 MB download at 16-17 MB/s. The Legion's
  numbers replace these.
