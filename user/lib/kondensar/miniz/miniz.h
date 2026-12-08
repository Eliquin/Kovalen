/*
 * miniz.h - Kovalen's own short version of miniz's top header.
 *
 * Upstream's miniz.h declares the zlib-style API and the ZIP archive API
 * too; Kondensar uses only the raw DEFLATE engines (tdefl and tinfl) and
 * does its own zip, tar and gzip handling, so this header gives just what
 * miniz_tdef.c and miniz_tinfl.c need: the configuration, the level and
 * strategy numbers, and the two checksums (../kz_miniz.c).
 *
 * The vendored files beside it (miniz_common.h, miniz_tdef.[ch],
 * miniz_tinfl.[ch], LICENSE) are upstream's, unchanged: VENDOR.txt has
 * the release and every file's SHA-256, and tools/fetch_miniz.sh --check
 * checks them. Only this file, miniz_export.h, VENDOR.txt and compat/ are
 * Kovalen's.
 */
#pragma once

#define MINIZ_NO_STDIO
#define MINIZ_NO_TIME
#define MINIZ_NO_ARCHIVE_APIS
#define MINIZ_NO_ZLIB_APIS
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES

#define MINIZ_X86_OR_X64_CPU 1
#define MINIZ_LITTLE_ENDIAN 1
/* 0: miniz reads unaligned words through casts when it is 1, which is
 * undefined behaviour (the sanitizers stop at it); byte reads instead. */
#define MINIZ_USE_UNALIGNED_LOADS_AND_STORES 0
#define MINIZ_HAS_64BIT_REGISTERS 1

#include <stddef.h>
#include "miniz_export.h"

typedef unsigned long mz_ulong;

enum {
    MZ_DEFAULT_STRATEGY = 0,
    MZ_FILTERED = 1,
    MZ_HUFFMAN_ONLY = 2,
    MZ_RLE = 3,
    MZ_FIXED = 4
};

enum {
    MZ_NO_COMPRESSION = 0,
    MZ_BEST_SPEED = 1,
    MZ_BEST_COMPRESSION = 9,
    MZ_UBER_COMPRESSION = 10,
    MZ_DEFAULT_LEVEL = 6,
    MZ_DEFAULT_COMPRESSION = -1
};

#define MZ_ADLER32_INIT (1)
#define MZ_CRC32_INIT (0)
mz_ulong mz_adler32(mz_ulong adler, const unsigned char *ptr, size_t buf_len);
mz_ulong mz_crc32(mz_ulong crc, const unsigned char *ptr, size_t buf_len);

#include "miniz_common.h"
#include "miniz_tdef.h"
#include "miniz_tinfl.h"
