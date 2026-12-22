/*
 * mpegts.c - is a file an MPEG transport stream? ".ts" names both those
 * (films, recordings) and TypeScript sources, so Files (kind_for) and
 * Search look at the file's first bytes, not only its name (K346). A file
 * of its own so Search links it without the rest of fileops.
 *
 * An MPEG transport stream starts with packets of 188 bytes, each opening
 * with the sync byte 0x47 ('G'); a Blu-ray one (.m2ts) puts a 4-byte time
 * before each, 192 in all. Three sync bytes in a row at that stride, and
 * a control byte among them (a stream's tables are full of zeros; text
 * has none), and it is one: a TypeScript source that happens to start
 * with 'G' and has 'G' 188 and 376 bytes on is still text.
 */
#include "fileops/fileops.h"

#define TS_PROBE_BYTES 576                  /* three 192-byte packets */

bool mpeg_ts_bytes(const uint8_t *data, size_t size)
{
    static const size_t strides[2][2] = { { 188, 0 }, { 192, 4 } };
    for (int k = 0; k < 2; k++) {
        size_t stride = strides[k][0], at = strides[k][1];
        if (size < at + 2 * stride + 1)
            continue;
        if (data[at] != 0x47 || data[at + stride] != 0x47 || data[at + 2 * stride] != 0x47)
            continue;
        for (size_t i = 0; i < at + 2 * stride + 1; i++)
            if (data[i] < 0x09)
                return true;
    }
    return false;
}

bool mpeg_ts_file(const char *path)
{
    int h = file_open(path, FILE_READ);
    if (h < 0)
        return false;
    uint8_t head[TS_PROBE_BYTES];
    size_t got = 0;
    while (got < sizeof head) {
        long n = file_read(h, head + got, sizeof head - got);
        if (n <= 0)
            break;                          /* an error or the end: what we have */
        got += (size_t)n;
    }
    handle_close(h);
    return mpeg_ts_bytes(head, got);
}
