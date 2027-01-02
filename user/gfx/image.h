/*
 * image.h - reading pictures: BMP, PNG, JPEG and GIF, from memory.
 *
 * One entry point for every format. The format is recognised by the
 * first bytes of the data (its "magic number"), never by the file name,
 * so a PNG called photo.jpg still opens:
 *
 *     BM            BMP   (gfx/bmp.c)
 *     \x89PNG...    PNG   (gfx/png.c, with gfx/inflate.c for the zlib data)
 *     \xFF\xD8\xFF  JPEG  (gfx/jpeg.c, with gfx/exif.c for the camera data)
 *     GIF87a/89a    GIF   (gfx/gif.c)
 *
 * TYPICAL USE - a picture already in memory (a file read whole, the
 * cover art inside a music file, a download):
 *
 *     struct gfx_surface pic;
 *     struct gfx_image_info info;
 *     int err = gfx_image_decode(data, size, NULL, &pic, &info);
 *     if (err < 0) printf("%s\n", gfx_image_error_name(err));
 *     ...draw pic...
 *     gfx_image_free(&pic);
 *
 * or, for a small picture of at most 200 x 200 (a thumbnail, cover art) -
 * much faster for a big JPEG, which is decoded at 1/2, 1/4 or 1/8 size:
 *
 *     gfx_image_thumbnail(data, size, 200, 200, &pic, &info);
 *
 * gfx_image_info() only reads the headers (no pixels are decoded, nothing
 * is allocated): the size, the format, the bit depth, the frame count.
 * kovalen.h's gfx_image_load() does all of this with a file name.
 *
 * WHAT YOU GET
 * A surface in the gfx format (32-bit premultiplied 0xAARRGGBB), always
 * the picture as it is meant to be SEEN: a JPEG whose camera data says
 * "rotated 90 degrees" comes out upright (its width and height swapped),
 * unless the options say otherwise. For an animated GIF it is the first
 * frame; gfx/gif.h plays the others.
 *
 * SAFETY
 * The data can contain anything - a damaged download, a file made to
 * attack decoders. Every decoder checks every length against the data
 * really there, refuses a picture over GFX_IMAGE_MAX_SIDE pixels wide or
 * high (or GFX_IMAGE_MAX_PIXELS in all), or one whose decoding would need
 * more than GFX_IMAGE_MAX_MEMORY, BEFORE allocating anything for it,
 * stops every loop after a bounded amount of work (and a scan or frame
 * whose data has ended at once, so the work follows the data, not what a
 * header claims), and handles out of memory. A bad file gives an error, never a crash or a hang. The
 * self-test (imgview --selftest) throws flipped bits, cut-off files and
 * random garbage at each decoder.
 *
 * MEMORY
 * Unlike the drawing half of gfx, the decoders need working memory (a
 * PNG's unpacked rows, a progressive JPEG's coefficients). They take it
 * through two pairs of functions the program provides - kovalen.h's
 * malloc/free and memory_map for pixels (system.c) - so this code itself
 * makes no system calls and would compile anywhere.
 */
#ifndef GFX_IMAGE_H
#define GFX_IMAGE_H

#include "gfx/gfx.h"

/* The largest picture decoded, as in Paint: 8192 pixels on a side and
 * 32 million pixels (128 MB of surface) in all. */
#define GFX_IMAGE_MAX_SIDE    8192
#define GFX_IMAGE_MAX_PIXELS  (32u * 1024 * 1024)
/* The most memory one decode may take, its working memory and the
 * output's pixels together, worked out from the headers and checked
 * BEFORE anything is allocated (GFX_IMAGE_TOO_LARGE otherwise). The
 * default holds the costliest real picture inside the pixel limits (a
 * 32-megapixel progressive JPEG without subsampling, about 420 MB);
 * a thumbnail gets far less, since it never needs the whole picture
 * (a progressive JPEG decoded at 1/8 keeps one number per block). */
#define GFX_IMAGE_MAX_MEMORY      (512ull << 20)
#define GFX_THUMBNAIL_MAX_MEMORY  (128ull << 20)

enum gfx_image_format {
    GFX_FORMAT_UNKNOWN = 0,
    GFX_FORMAT_BMP,
    GFX_FORMAT_PNG,
    GFX_FORMAT_JPEG,
    GFX_FORMAT_GIF,
};

/* Errors (all negative; 0 = success). */
enum {
    GFX_IMAGE_OK          = 0,
    GFX_IMAGE_UNKNOWN     = -1,     /* not a picture format we know         */
    GFX_IMAGE_TRUNCATED   = -2,     /* the data ends before the picture does */
    GFX_IMAGE_UNSUPPORTED = -3,     /* a valid file of a kind we can't read */
    GFX_IMAGE_TOO_LARGE   = -4,     /* over the size limits                 */
    GFX_IMAGE_CORRUPT     = -5,     /* inconsistent or damaged data         */
    GFX_IMAGE_NO_MEMORY   = -6,     /* not enough memory to decode it       */
    GFX_IMAGE_CANCELLED   = -7,     /* the progress function said stop      */
};

/* A short description of an error above ("the file is damaged"). */
const char *gfx_image_error_name(int error);

/* The format's name ("PNG") and the usual file extension ("png"). */
const char *gfx_image_format_name(enum gfx_image_format format);

/* What the first bytes say the data is (needs at most 12 bytes). */
enum gfx_image_format gfx_image_sniff(const void *data, size_t size);

struct gfx_image_info {
    enum gfx_image_format format;
    int32_t  width, height;         /* as shown (orientation applied)      */
    int32_t  stored_width, stored_height;   /* as in the file              */
    uint8_t  bit_depth;             /* bits per sample as stored: 1-16;
                                       palette pictures: bits per index    */
    uint8_t  channels;              /* 1 grey, 2 grey+alpha, 3 colour,
                                       4 colour+alpha or CMYK              */
    uint8_t  orientation;           /* EXIF 1-8; 1 = as stored             */
    bool     has_alpha;             /* some pixels may be transparent      */
    bool     palette;               /* colours from a table (PNG 3, GIF)   */
    bool     interlaced;            /* PNG Adam7, GIF interlaced rows      */
    bool     progressive;           /* JPEG progressive                    */
    bool     partial;               /* (decode) damaged: only part of the
                                       picture could be read; the rest is
                                       transparent or grey                 */
    uint32_t frame_count;           /* GIF frames; 1 for the others        */
    uint32_t loop_count;            /* GIF: 0 = forever                    */
    uint32_t duration_ms;           /* GIF: one round of the animation     */
    char     color[24];             /* "RGB", "Greyscale + alpha", "CMYK"  */
};

/* Read the headers only: the size, format and kind of the picture. Also
 * checks the size limits (GFX_IMAGE_TOO_LARGE). Allocates nothing. */
int gfx_image_info(const void *data, size_t size, struct gfx_image_info *info);

/* How to decode (all zero = the defaults; pass NULL for all defaults). */
struct gfx_decode_options {
    uint32_t max_side;              /* 0: GFX_IMAGE_MAX_SIDE               */
    uint32_t max_pixels;            /* 0: GFX_IMAGE_MAX_PIXELS             */
    uint8_t  scale_shift;           /* JPEG: decode at 1/2^n size (0-3),
                                       far faster; others: ignored         */
    bool     keep_orientation;      /* JPEG: don't turn the picture upright */
    bool     strict;                /* fail on a bad checksum or damaged
                                       data instead of showing what can be
                                       read (info.partial)                 */
    /* Called now and then with how far decoding is (0-1000); return
     * false to stop it (GFX_IMAGE_CANCELLED). May be NULL. */
    bool   (*progress)(void *context, uint32_t permille);
    void    *progress_context;
    /* Where the pixels go (NULL: gfx_pixels_alloc). Must give zeroed,
     * 4-byte aligned memory; gfx_image_free is then not for them. */
    void  *(*alloc_pixels)(void *context, size_t bytes);
    void    *alloc_context;
    /* 0: GFX_IMAGE_MAX_MEMORY. The most this decode may allocate, pixels
     * included; a picture that needs more is GFX_IMAGE_TOO_LARGE, found
     * from its headers before anything is allocated. */
    uint64_t max_memory;
};

/*
 * Decode the picture in data[0..size) into a new surface *out (free it
 * with gfx_image_free). *info (may be NULL) gets what gfx_image_info
 * gives, plus `partial`. On failure *out is empty and nothing is leaked.
 */
int gfx_image_decode(const void *data, size_t size, const struct gfx_decode_options *options,
                     struct gfx_surface *out, struct gfx_image_info *info);

/* A picture of at most max_w x max_h, keeping its shape (never made
 * bigger than it is): decoded at a reduced size when the format allows
 * it, then shrunk smoothly (every source pixel counts: no jagged
 * edges). info->width/height are the original's. */
int gfx_image_thumbnail(const void *data, size_t size, int32_t max_w, int32_t max_h,
                        struct gfx_surface *out, struct gfx_image_info *info);

/* The same, with options: `progress` (cancel: GFX_IMAGE_CANCELLED),
 * `max_memory` (0: GFX_THUMBNAIL_MAX_MEMORY, the thumbnail's own pixels
 * included), `max_side`/`max_pixels` for the decoded picture and
 * `strict`. scale_shift, keep_orientation and alloc_pixels are the
 * thumbnail's to choose and are ignored. options may be NULL. */
int gfx_image_thumbnail_with(const void *data, size_t size, int32_t max_w, int32_t max_h,
                             const struct gfx_decode_options *options,
                             struct gfx_surface *out, struct gfx_image_info *info);

/* Free a surface made by the functions above. */
void gfx_image_free(struct gfx_surface *s);

/* ------------------------------------------------------------- helpers -- */

/*
 * Shrink src into dst (any sizes, dst smaller in both directions) by
 * averaging: each dst pixel is the mean of the src pixels it covers,
 * fractions weighted. The best quality there is for making a picture
 * smaller - nothing is skipped, so fine lines and text don't sparkle.
 * Works in place of gfx_blit_scaled when shrinking by more than 2x.
 */
void gfx_image_shrink(struct gfx_surface *dst, const struct gfx_surface *src);

/* Half the size, each pixel the mean of 2x2 (odd edges: of what there
 * is). dst must be (w+1)/2 x (h+1)/2. For a "mipmap" chain. */
void gfx_image_half(struct gfx_surface *dst, const struct gfx_surface *src);

/* Turn src into dst by one of the 8 EXIF orientations (1 = copy, 3 =
 * 180 degrees, 6 = 90 clockwise, 8 = 90 anticlockwise, 2/4/5/7 mirrored).
 * dst must have the oriented size (w and h swapped for 5-8). */
void gfx_image_orient(struct gfx_surface *dst, const struct gfx_surface *src,
                      int orientation);

/* -------------------------------------------------------- camera data -- */

/*
 * The EXIF data cameras and phones put into JPEG files: who made the
 * camera, when the picture was taken, how (exposure, aperture, ISO) and
 * where (GPS). Every field is optional; empty strings and zeros mean
 * "not in the file". Fractions are kept as numerator/denominator, as
 * stored, so nothing is rounded.
 */
struct gfx_exif {
    bool     present;               /* there was EXIF data at all          */
    uint8_t  orientation;           /* 1-8, 0 = not given                  */
    char     make[32];              /* "Canon"                             */
    char     model[48];             /* "Canon EOS 80D"                     */
    char     software[48];
    char     date_taken[20];        /* "2024:06:01 14:03:22"               */
    uint32_t exposure_num, exposure_den;    /* seconds: 1/250              */
    uint32_t fnumber_num, fnumber_den;      /* f/2.8 = 28/10               */
    uint32_t focal_num, focal_den;          /* millimetres                 */
    uint32_t focal_35mm;            /* equivalent focal length, mm         */
    uint32_t iso;
    int32_t  flash;                 /* -1 not given, else the EXIF value   */
    uint32_t pixel_width, pixel_height;     /* as the camera says          */
    bool     has_gps;
    int64_t  latitude_e7, longitude_e7;     /* degrees x 10^7, south/west < 0 */
    bool     has_altitude;
    int32_t  altitude_cm;           /* metres x 100, below sea level < 0   */
};

/* Find and read the EXIF data of a JPEG (or of a PNG's eXIf chunk).
 * true if there was any. Never allocates; any size of junk is safe. */
bool gfx_image_exif(const void *data, size_t size, struct gfx_exif *out);

/* The small JPEG a camera embedded in a JPEG's EXIF (IFD1), for quick
 * previews: true with *jpeg and *length pointing inside data, false if there
 * is none. Never allocates; any junk is safe. It carries no orientation
 * of its own: turn it by the main picture's. */
bool gfx_image_exif_thumbnail(const void *data, size_t size, const uint8_t **jpeg,
                              size_t *length);

/* Read a TIFF-structured EXIF block (what follows "Exif\0\0"). */
bool gfx_exif_parse(const void *tiff, size_t size, struct gfx_exif *out);

/* ------------------------------------------- what the program provides -- */

/*
 * The decoders' memory, implemented by the program's library (system.c
 * in Kovalen). Working memory may be uninitialised; pixel memory must be
 * zeroed (a picture starts transparent) and is freed by gfx_image_free.
 */
void *gfx_mem_alloc(size_t bytes);
void  gfx_mem_free(void *p);
void *gfx_pixels_alloc(size_t bytes);
void  gfx_pixels_free(void *p);

/*
 * For tests: make the n-th allocation from now (working or pixel memory)
 * fail, as if memory had run out; 0 = never. Counts down across calls.
 */
void gfx_image_fail_allocation(uint32_t n);

#endif
