/*
 * exif.c - the camera data in photos (EXIF). See gfx_image_exif in image.h.
 *
 * EXIF is a small TIFF file inside the JPEG's APP1 segment (after the six
 * bytes "Exif\0\0"), or inside a PNG's eXIf chunk. TIFF is a tree of
 * IFDs ("image file directories"): a count, then 12-byte entries of
 * (tag, type, count, value). A value that fits in 4 bytes is stored in
 * the entry itself; a bigger one (a text, a fraction) somewhere else in
 * the block, at an offset given in the entry. Numbers are little-endian
 * ("II", Intel) or big-endian ("MM", Motorola), as the header says.
 *
 * IFD0 describes the picture (camera make and model, orientation) and
 * points to two more IFDs: the EXIF IFD (exposure, aperture, ISO, the
 * date taken...) and the GPS IFD (latitude, longitude, altitude).
 *
 * Every offset is checked against the block, only those two pointers
 * are followed (no loops possible), and at most 512 entries are read per
 * directory: any junk is safe and quick.
 */
#include "gfx/decode.h"
#include "lib/string.h"

struct tiff {
    const uint8_t *data;
    size_t size;
    bool   big_endian;
};

static uint32_t u16(const struct tiff *t, size_t at)
{
    if (at + 2 > t->size)
        return 0;
    const uint8_t *p = t->data + at;
    return t->big_endian ? dec_be16(p) : dec_le16(p);
}

static uint32_t u32(const struct tiff *t, size_t at)
{
    if (at + 4 > t->size)
        return 0;
    const uint8_t *p = t->data + at;
    return t->big_endian ? dec_be32(p)
                         : (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
}

struct entry {
    uint32_t tag, type, count;
    size_t   value;                 /* where the value is in the block    */
    bool     ok;                    /* the value lies inside the block    */
};

static struct entry read_entry(const struct tiff *t, size_t at)
{
    static const uint8_t type_size[13] = { 0, 1, 1, 2, 4, 8, 1, 1, 2, 4, 8, 4, 8 };
    struct entry e;
    e.tag = u16(t, at);
    e.type = u16(t, at + 2);
    e.count = u32(t, at + 4);
    uint64_t bytes = (uint64_t)(e.type < 13 ? type_size[e.type] : 0) * e.count;
    e.value = bytes <= 4 ? at + 8 : u32(t, at + 8);
    e.ok = bytes > 0 && e.value <= t->size && bytes <= t->size - e.value;
    return e;
}

/* An integer value (BYTE, SHORT or LONG), element i. */
static uint32_t entry_int(const struct tiff *t, const struct entry *e, uint32_t i)
{
    if (!e->ok || i >= e->count)
        return 0;
    switch (e->type) {
    case 1: case 7: return t->data[e->value + i];
    case 3: case 8: return u16(t, e->value + 2 * (size_t)i);
    case 4: case 9: return u32(t, e->value + 4 * (size_t)i);
    default:        return 0;
    }
}

/* A fraction (RATIONAL), element i. */
static void entry_fraction(const struct tiff *t, const struct entry *e, uint32_t i,
                           uint32_t *num, uint32_t *den)
{
    *num = *den = 0;
    if (!e->ok || i >= e->count || (e->type != 5 && e->type != 10))
        return;
    *num = u32(t, e->value + 8 * (size_t)i);
    *den = u32(t, e->value + 8 * (size_t)i + 4);
}

/* A text (ASCII), cut to fit and cleaned of control characters. */
static void entry_text(const struct tiff *t, const struct entry *e, char *out, size_t size)
{
    out[0] = '\0';
    if (!e->ok || e->type != 2)
        return;
    size_t n = 0;
    for (uint32_t i = 0; i < e->count && n + 1 < size; i++) {
        uint8_t c = t->data[e->value + i];
        if (c == 0)
            break;
        out[n++] = c < 32 || c == 127 ? '?' : (char)c;
    }
    while (n > 0 && out[n - 1] == ' ')
        n--;                                /* cameras pad with spaces */
    out[n] = '\0';
}

/* degrees, minutes, seconds (three fractions) -> degrees x 10^7. */
static bool gps_coordinate(const struct tiff *t, const struct entry *e, int64_t *out)
{
    if (!e->ok || e->count < 3 || e->type != 5)
        return false;
    static const int64_t per_degree[3] = { 1, 60, 3600 };
    int64_t total = 0;                       /* in 10^-7 degrees */
    for (uint32_t i = 0; i < 3; i++) {
        uint32_t num, den;
        entry_fraction(t, e, i, &num, &den);
        if (den == 0) {
            if (num != 0 || i == 0)
                return false;
            continue;                       /* "0/0": not given, count 0 */
        }
        total += (int64_t)num * 10000000 / ((int64_t)den * per_degree[i]);
    }
    *out = total;
    return true;
}

enum directory { IFD0, IFD_EXIF, IFD_GPS };

/* Read one directory's entries; returns the EXIF and GPS pointers of IFD0. */
static void read_directory(const struct tiff *t, size_t at, enum directory which,
                           struct gfx_exif *x, size_t *exif_ifd, size_t *gps_ifd)
{
    uint32_t count = u16(t, at);
    if (count > 512)
        count = 512;
    char lat_ref = 'N', lon_ref = 'E';
    bool have_lat = false, have_lon = false;
    int64_t lat = 0, lon = 0;
    for (uint32_t i = 0; i < count; i++) {
        size_t pos = at + 2 + 12 * (size_t)i;
        if (pos + 12 > t->size)
            break;
        struct entry e = read_entry(t, pos);
        uint32_t num, den;
        if (which == IFD0) {
            switch (e.tag) {
            case 0x010F: entry_text(t, &e, x->make, sizeof x->make); break;
            case 0x0110: entry_text(t, &e, x->model, sizeof x->model); break;
            case 0x0112: x->orientation = (uint8_t)entry_int(t, &e, 0); break;
            case 0x0131: entry_text(t, &e, x->software, sizeof x->software); break;
            case 0x0132:
                if (x->date_taken[0] == '\0')
                    entry_text(t, &e, x->date_taken, sizeof x->date_taken);
                break;
            case 0x8769: *exif_ifd = entry_int(t, &e, 0); break;
            case 0x8825: *gps_ifd = entry_int(t, &e, 0); break;
            }
        } else if (which == IFD_EXIF) {
            switch (e.tag) {
            case 0x829A: entry_fraction(t, &e, 0, &x->exposure_num, &x->exposure_den); break;
            case 0x829D: entry_fraction(t, &e, 0, &x->fnumber_num, &x->fnumber_den); break;
            case 0x8827: x->iso = entry_int(t, &e, 0); break;
            case 0x9003: entry_text(t, &e, x->date_taken, sizeof x->date_taken); break;
            case 0x9209: x->flash = (int32_t)entry_int(t, &e, 0); break;
            case 0x920A: entry_fraction(t, &e, 0, &x->focal_num, &x->focal_den); break;
            case 0xA002: x->pixel_width = entry_int(t, &e, 0); break;
            case 0xA003: x->pixel_height = entry_int(t, &e, 0); break;
            case 0xA405: x->focal_35mm = entry_int(t, &e, 0); break;
            }
        } else {
            switch (e.tag) {
            case 1: if (e.ok) lat_ref = (char)t->data[e.value]; break;
            case 2: have_lat = gps_coordinate(t, &e, &lat); break;
            case 3: if (e.ok) lon_ref = (char)t->data[e.value]; break;
            case 4: have_lon = gps_coordinate(t, &e, &lon); break;
            case 5: if (entry_int(t, &e, 0) == 1) x->altitude_cm = -1; break;
            case 6:
                entry_fraction(t, &e, 0, &num, &den);
                if (den != 0) {
                    int64_t cm = (int64_t)num * 100 / den;
                    x->has_altitude = true;
                    x->altitude_cm = (int32_t)(x->altitude_cm < 0 ? -cm : cm);
                }
                break;
            }
        }
    }
    if (which == IFD_GPS && have_lat && have_lon) {
        x->has_gps = true;
        x->latitude_e7 = lat_ref == 'S' ? -lat : lat;
        x->longitude_e7 = lon_ref == 'W' ? -lon : lon;
    }
    if (which == IFD_GPS && !x->has_altitude)
        x->altitude_cm = 0;
}

bool gfx_exif_parse(const void *data, size_t size, struct gfx_exif *out)
{
    memset(out, 0, sizeof *out);
    out->flash = -1;
    struct tiff t = { data, size, false };
    const uint8_t *d = data;
    if (size < 8)
        return false;
    if (d[0] == 'M' && d[1] == 'M')
        t.big_endian = true;
    else if (d[0] != 'I' || d[1] != 'I')
        return false;
    if (u16(&t, 2) != 42)
        return false;
    out->present = true;
    size_t exif_ifd = 0, gps_ifd = 0;
    read_directory(&t, u32(&t, 4), IFD0, out, &exif_ifd, &gps_ifd);
    if (exif_ifd != 0)
        read_directory(&t, exif_ifd, IFD_EXIF, out, NULL, NULL);
    if (gps_ifd != 0)
        read_directory(&t, gps_ifd, IFD_GPS, out, NULL, NULL);
    if (out->orientation > 8)
        out->orientation = 0;
    return true;
}

/* The EXIF block of a JPEG: an APP1 segment starting "Exif\0\0", among
 * the segments before the first scan. */
static bool jpeg_exif(const uint8_t *d, size_t n, struct gfx_exif *out)
{
    size_t pos = 2;
    while (pos + 4 <= n) {
        if (d[pos] != 0xFF) {
            pos++;                          /* not where a marker should be */
            continue;
        }
        uint8_t m = d[pos + 1];
        if (m == 0xFF) {
            pos++;
            continue;
        }
        if (m == 0xDA || m == 0xD9)
            return false;                   /* the pixels start: no EXIF */
        if (m == 0x01 || (m >= 0xD0 && m <= 0xD8)) {
            pos += 2;
            continue;
        }
        size_t len = dec_be16(d + pos + 2);
        if (len < 2 || len > n - pos - 2)
            return false;
        if (m == 0xE1 && len >= 8 && memcmp(d + pos + 4, "Exif\0\0", 6) == 0)
            return gfx_exif_parse(d + pos + 10, len - 8, out);
        pos += 2 + len;
    }
    return false;
}

static bool png_exif(const uint8_t *d, size_t n, struct gfx_exif *out)
{
    size_t pos = 8;
    while (pos + 12 <= n) {
        uint32_t len = dec_be32(d + pos);
        if (len > n - pos - 12)
            return false;
        if (memcmp(d + pos + 4, "eXIf", 4) == 0)
            return gfx_exif_parse(d + pos + 8, len, out);
        if (memcmp(d + pos + 4, "IDAT", 4) == 0 || memcmp(d + pos + 4, "IEND", 4) == 0)
            return false;
        pos += (size_t)len + 12;
    }
    return false;
}

bool gfx_image_exif(const void *data, size_t size, struct gfx_exif *out)
{
    memset(out, 0, sizeof *out);
    out->flash = -1;
    switch (gfx_image_sniff(data, size)) {
    case GFX_FORMAT_JPEG: return jpeg_exif(data, size, out);
    case GFX_FORMAT_PNG:  return png_exif(data, size, out);
    default:              return false;
    }
}
