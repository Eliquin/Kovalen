/*
 * inflate.h - unpacking DEFLATE data (zlib, PNG, ZIP, gzip).
 *
 * DEFLATE (RFC 1951) is the compression inside PNG pictures, ZIP and gzip
 * files. It combines two old ideas:
 *
 *   - LZ77: instead of repeating bytes seen recently, say "copy 12 bytes
 *     from 300 bytes back" (a length and a distance);
 *   - Huffman codes: frequent symbols (literal bytes, lengths, distances)
 *     get short bit patterns, rare ones long patterns.
 *
 * The data is a series of blocks, each one of three kinds: STORED (plain
 * bytes), FIXED Huffman (codes from the standard) or DYNAMIC Huffman (the
 * block starts with its own code tables, themselves Huffman-coded).
 * zlib (RFC 1950) wraps a DEFLATE stream in a 2-byte header and an
 * Adler-32 checksum of the unpacked data, checked here.
 *
 * Everything is checked: a code table that makes no sense, a distance
 * reaching before the start, a length running past the output, data
 * that ends early. Each step consumes input or produces output, and the
 * output has a fixed maximum, so no input can make it loop forever.
 *
 * TWO WAYS TO CALL IT
 *   gfx_inflate        into a buffer you give, when the unpacked size is
 *                      known (a PNG's rows): nothing is allocated.
 *   gfx_inflate_alloc  into memory it allocates and grows (up to a limit
 *                      you set), when the size is not known.
 */
#ifndef GFX_INFLATE_H
#define GFX_INFLATE_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* Flags. */
#define GFX_INFLATE_ZLIB   0x1      /* a zlib stream (header + Adler-32)     */

/* Results (negative are errors). */
enum {
    GFX_INFLATE_OK        = 0,
    GFX_INFLATE_FULL      = 1,      /* the output filled up before the end of
                                       the data (what was unpacked is good) */
    GFX_INFLATE_TRUNCATED = -1,     /* the data ends in the middle          */
    GFX_INFLATE_CORRUPT   = -2,     /* not valid DEFLATE / zlib data        */
    GFX_INFLATE_CHECKSUM  = -3,     /* all unpacked, but Adler-32 is wrong  */
    GFX_INFLATE_NO_MEMORY = -4,     /* (gfx_inflate_alloc)                  */
    GFX_INFLATE_TOO_LARGE = -5,     /* (gfx_inflate_alloc) over max_size    */
};

/*
 * Unpack in[0..in_size) into out[0..out_size). *out_length (may be NULL)
 * gets the number of bytes produced - also on failure, so a caller can
 * use the good part of damaged data. *in_used (may be NULL) gets the
 * bytes of input consumed (the stream may be followed by other data).
 */
int gfx_inflate(const void *in, size_t in_size, void *out, size_t out_size,
                size_t *out_length, size_t *in_used, unsigned flags);

/* The same into new memory (gfx_mem_alloc; free with gfx_mem_free),
 * at most max_size bytes. On error *out is NULL. */
int gfx_inflate_alloc(const void *in, size_t in_size, size_t max_size, void **out,
                      size_t *out_length, unsigned flags);

/* The Adler-32 checksum of data (start with 1). */
uint32_t gfx_adler32(uint32_t adler, const void *data, size_t size);

/* The CRC-32 used by PNG, ZIP and gzip (start with 0). */
uint32_t gfx_crc32(uint32_t crc, const void *data, size_t size);

#endif
