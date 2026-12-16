/*
 * kovalen_mbedtls_config.h - what of Mbed TLS 3.6 Kovalen builds, and why
 * (PLAN.md G7c, docs/TLS.md).
 *
 * Mbed TLS is built with -DMBEDTLS_CONFIG_FILE pointing here, so this file
 * REPLACES its default mbedtls_config.h: everything not switched on below is
 * off. The aim is a small, auditable client:
 *
 *   - TLS 1.3 and TLS 1.2, client side only. No SSL 3, TLS 1.0 or 1.1, no
 *     renegotiation, no compression, no CBC suites, no RSA key exchange
 *     (every suite has forward secrecy: ECDHE, or TLS 1.3's (EC)DHE).
 *   - AES-GCM (with the processor's AES-NI) and ChaCha20-Poly1305.
 *   - Certificates signed with RSA (PKCS#1 v1.5 and PSS) or ECDSA, over
 *     SHA-256/384/512; X25519, P-256, P-384 and P-521 for key exchange.
 *   - One source of randomness: the kernel's READY generator, through
 *     getrandom (kv_tls.c: mbedtls_hardware_poll), never Mbed TLS's own
 *     guesses at the platform's sources.
 *   - Threads: PSA's global state is locked with pthreads, so two threads
 *     of a program may each have their own connection.
 *
 * The host's fuzzers (tools/fuzz/tls) build Mbed TLS with this same file,
 * so they test exactly what Kovalen ships.
 */
#ifndef KOVALEN_MBEDTLS_CONFIG_H
#define KOVALEN_MBEDTLS_CONFIG_H

/* --- the platform --- */
#define MBEDTLS_HAVE_ASM
#define MBEDTLS_HAVE_TIME             /* time(): musl's CLOCK_REALTIME, the RTC */
#define MBEDTLS_HAVE_TIME_DATE        /* gmtime_r: certificate validity dates */
#define MBEDTLS_FS_IO                 /* the root store is read from a file */
#define MBEDTLS_THREADING_C
#define MBEDTLS_THREADING_PTHREAD
#define MBEDTLS_PLATFORM_C

/* Randomness: no platform entropy of Mbed TLS's own (it would try
 * /dev/urandom or Linux's getrandom by number); our one strong source is
 * mbedtls_hardware_poll (kv_tls_random.c), which fails closed while the
 * kernel's generator isn't ready. */
#define MBEDTLS_NO_PLATFORM_ENTROPY
#define MBEDTLS_ENTROPY_HARDWARE_ALT
#define MBEDTLS_ENTROPY_C
#define MBEDTLS_CTR_DRBG_C

/* --- symmetric ciphers and hashes --- */
#define MBEDTLS_AES_C
#define MBEDTLS_AESNI_C               /* used when CPUID has AES-NI and PCLMUL */
#define MBEDTLS_GCM_C
#define MBEDTLS_CHACHA20_C
#define MBEDTLS_POLY1305_C
#define MBEDTLS_CHACHAPOLY_C
#define MBEDTLS_CIPHER_C
#define MBEDTLS_MD_C
/* SHA-1 only so that certificates SIGNED with it can be parsed: three of
 * Mozilla's roots sign themselves with it, and a root's own signature is
 * never checked. Every signature that IS checked must be SHA-256 or better
 * (Mbed TLS's default certificate profile; the TLS tests' "sha1" server is
 * refused), and no suite or signature algorithm we offer uses SHA-1. */
#define MBEDTLS_SHA1_C
#define MBEDTLS_SHA224_C              /* SHA-256's code builds both */
#define MBEDTLS_SHA256_C
#define MBEDTLS_SHA384_C
#define MBEDTLS_SHA512_C
#define MBEDTLS_HKDF_C

/* --- public keys --- */
#define MBEDTLS_BIGNUM_C
#define MBEDTLS_OID_C
#define MBEDTLS_ASN1_PARSE_C
#define MBEDTLS_ASN1_WRITE_C
#define MBEDTLS_BASE64_C
#define MBEDTLS_PEM_PARSE_C
#define MBEDTLS_PK_C
#define MBEDTLS_PK_PARSE_C
#define MBEDTLS_RSA_C
#define MBEDTLS_PKCS1_V15
#define MBEDTLS_PKCS1_V21             /* RSA-PSS: TLS 1.3 signs with it */
#define MBEDTLS_ECP_C
#define MBEDTLS_ECP_NIST_OPTIM
#define MBEDTLS_ECP_DP_SECP256R1_ENABLED
#define MBEDTLS_ECP_DP_SECP384R1_ENABLED
#define MBEDTLS_ECP_DP_SECP521R1_ENABLED
#define MBEDTLS_ECP_DP_CURVE25519_ENABLED
#define MBEDTLS_ECDH_C
#define MBEDTLS_ECDSA_C

/* --- certificates --- */
#define MBEDTLS_X509_USE_C
#define MBEDTLS_X509_CRT_PARSE_C
/* RSA-PSS signatures in certificates AND in the handshake: TLS 1.3 signs
 * with PSS only, so without this no TLS 1.3 server with an RSA key would
 * be reachable (the first QEMU run found it: the server's alert 40). */
#define MBEDTLS_X509_RSASSA_PSS_SUPPORT

/* --- PSA, which TLS 1.3 is built on --- */
#define MBEDTLS_PSA_CRYPTO_C
#define MBEDTLS_USE_PSA_CRYPTO

/* --- TLS --- */
#define MBEDTLS_SSL_TLS_C
#define MBEDTLS_SSL_CLI_C
#define MBEDTLS_SSL_PROTO_TLS1_2
#define MBEDTLS_SSL_PROTO_TLS1_3
#define MBEDTLS_SSL_TLS1_3_COMPATIBILITY_MODE   /* through middleboxes (RFC 8446 D.4) */
#define MBEDTLS_SSL_TLS1_3_KEY_EXCHANGE_MODE_EPHEMERAL_ENABLED
#define MBEDTLS_KEY_EXCHANGE_ECDHE_RSA_ENABLED
#define MBEDTLS_KEY_EXCHANGE_ECDHE_ECDSA_ENABLED
#define MBEDTLS_SSL_SERVER_NAME_INDICATION
#define MBEDTLS_SSL_ALPN
#define MBEDTLS_SSL_EXTENDED_MASTER_SECRET
#define MBEDTLS_SSL_ENCRYPT_THEN_MAC
#define MBEDTLS_SSL_KEEP_PEER_CERTIFICATE        /* `fetch -v` shows who it is */
/* Records up to TLS's full 16 KiB each way: a server may send them, and
 * nothing tells it to send less (max_fragment_length is rarely honoured). */
#define MBEDTLS_SSL_IN_CONTENT_LEN   16384
#define MBEDTLS_SSL_OUT_CONTENT_LEN  16384

/* --- messages and checks --- */
#define MBEDTLS_ERROR_C
#define MBEDTLS_VERSION_C
#define MBEDTLS_SELF_TEST             /* the tlsselftest program, test ISO only */


#endif
