/*
 * kz_miniz.c - the two checksums miniz's engines may call, and the
 * engines themselves: miniz_tdef.c and miniz_tinfl.c are compiled as part
 * of this file, so the vendored files stay exactly as upstream has them
 * (miniz/VENDOR.txt) and the build needs no rule of their own.
 *
 * mz_crc32 is only used by tdefl's PNG writer and mz_adler32 only for
 * zlib streams; Kondensar uses neither, but they must link.
 */
#include "kz_internal.h"
#include "miniz/miniz.h"

mz_ulong mz_crc32(mz_ulong crc, const unsigned char *ptr, size_t buf_len)
{
    return crc32((uint32_t)crc, ptr, buf_len);
}

mz_ulong mz_adler32(mz_ulong adler, const unsigned char *ptr, size_t buf_len)
{
    uint32_t a = (uint32_t)(adler & 0xFFFF), b = (uint32_t)(adler >> 16);
    while (buf_len > 0) {
        size_t n = buf_len < 5552 ? buf_len : 5552;
        buf_len -= n;
        while (n--) {
            a += *ptr++;
            b += a;
        }
        a %= 65521;
        b %= 65521;
    }
    return (mz_ulong)(b << 16 | a);
}

#include "miniz/miniz_tinfl.c"
#include "miniz/miniz_tdef.c"
