/*
 * encoding.h - the text encodings Notepad reads and writes (K559): UTF-8
 * (with or without a byte order mark), UTF-16 little and big endian
 * (with their byte order mark) and Windows-1252 ("ANSI" in Windows 11's
 * Notepad). The editor always holds UTF-8; a file in another encoding is
 * decoded when opened and encoded again when saved (encoding.c).
 *
 * Pure - no system calls, no memory of its own - so Notepad, the host
 * test (tests/host/notepad_encoding_test.c) and the fuzzer
 * (tools/fuzz/notepad) run the same code.
 *
 * NOTHING IS LOST. Every file Notepad opens as text saves back byte for
 * byte in the encoding it was opened in:
 *   - UTF-8: bytes that aren't valid UTF-8 are kept as they are (shown
 *     as a replacement character).
 *   - UTF-16: a surrogate without its partner (not a character, but some
 *     programs write them) becomes the three bytes UTF-8 would give it
 *     (ED A0 80 - ED BF BF), which are not valid UTF-8 - shown as
 *     replacement characters - and is written back as the same 16 bits.
 *     A file of an odd length can't be UTF-16: encoding_detect never
 *     calls it that, and with a UTF-16 byte order mark Notepad opens it
 *     as the bytes it is (binary and read-only when it holds a zero
 *     byte, as such a file nearly always does).
 *   - Windows-1252: the five bytes it leaves undefined (81 8D 8F 90 9D)
 *     are read as the control characters U+0081 ... U+009D, as Windows
 *     does, and written back as the same bytes.
 * Text the target encoding can't hold (an emoji saved as Windows-1252,
 * bytes that aren't UTF-8 saved as UTF-16) is never dropped or replaced:
 * the encoder stops at it and says where, and Notepad refuses the save
 * with that place.
 */
#ifndef NOTEPAD_ENCODING_H
#define NOTEPAD_ENCODING_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

enum text_encoding {
    ENC_UTF8,               /* no byte order mark                         */
    ENC_UTF8_BOM,           /* EF BB BF first                             */
    ENC_UTF16LE,            /* FF FE first                                */
    ENC_UTF16BE,            /* FE FF first                                */
    ENC_CP1252,             /* Windows-1252, one byte a character         */
    ENC_COUNT
};

/* "UTF-8", "UTF-8 with BOM", "UTF-16 LE", "UTF-16 BE", "Windows-1252". */
const char *encoding_name(enum text_encoding e);
/* The byte order mark written first: its bytes in out[0..3), the count. */
size_t encoding_bom(enum text_encoding e, uint8_t out[3]);

/* Decode the character at text[0..length): its code point, and its length
 * in *size. An invalid or cut-off sequence is ONE byte long and decodes
 * to U+FFFD (the replacement character), so a loop always advances. */
uint32_t utf8_decode(const char *text, size_t length, size_t *size);

/*
 * What a file's bytes are. A byte order mark decides (its length in
 * *bom). Without one, UTF-16 only when every sign agrees: an even
 * length of at least 4, a zero byte on the same side of at least three in
 * four of the 16-bit units and of none on the other side, no unit that is zero,
 * no surrogate out of place, and every unit a character a text file has
 * (no other control characters than tab, line feed, carriage return and
 * form feed). Windows-1252 when the bytes are not UTF-8 and hold not one
 * multi-byte UTF-8 character (a Latin-1 or Windows letter on its own,
 * never a damaged UTF-8 file). Otherwise UTF-8.
 */
enum text_encoding encoding_detect(const uint8_t *data, size_t length, size_t *bom);

/* The most bytes encoding_decode can make of `length` bytes. */
size_t encoding_decoded_max(enum text_encoding e, size_t length);
/* Decode `length` bytes (after the byte order mark) into UTF-8 at `out`
 * (encoding_decoded_max bytes): its length, or -1 when the bytes can't be
 * that encoding (UTF-16 of an odd length). UTF-8 is copied as it is. */
long encoding_decode(enum text_encoding e, const uint8_t *in, size_t length, char *out);

/*
 * Encoding UTF-8 text a piece at a time (the editor's text comes in
 * pieces, and a character may be cut between two). For UTF-8 the bytes
 * pass as they are. `out` holds 2 * n + 4 bytes. Returns the bytes
 * written, or -1 at text the encoding can't hold: *bad is then its
 * offset in all the text given since encoder_start.
 */
struct text_encoder {
    enum text_encoding encoding;
    uint8_t  pending[4];            /* a character cut at a piece's end    */
    size_t   pending_count;
    uint64_t offset;                /* bytes given so far                  */
};
void encoder_start(struct text_encoder *e, enum text_encoding encoding);
long encoder_put(struct text_encoder *e, const char *in, size_t n, uint8_t *out, uint64_t *bad);
/* The end of the text: a character cut short there can't be written. */
long encoder_finish(struct text_encoder *e, uint8_t *out, uint64_t *bad);

/* The bytes `n` bytes of UTF-8 become in encoding `e`, without the byte
 * order mark. Counted by the bytes that start a character, so the text
 * may come in pieces cut anywhere (the sizes add up); exact for text the
 * encoding can hold (what can't be held can't be saved either). */
uint64_t encoding_size(enum text_encoding e, const char *text, size_t n);

#endif
