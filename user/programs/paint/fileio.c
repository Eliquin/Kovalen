/*
 * fileio.c - opening and saving pictures, and the clipboard.
 *
 * FORMATS: Paint OPENS every picture the gfx library reads (gfx/image.h:
 * BMP of every kind, PNG, JPEG - turned upright as its camera data says -
 * and the first frame of a GIF) and SAVES BMP: 24-bit (32-bit when the
 * picture has transparency), which every image program on every system
 * opens. A picture opened from another format is saved as a new BMP
 * file (main.c turns Save into Save as for it).
 *
 * OPENING reads the whole file into memory, asks the library for the
 * picture's size, checks it against Paint's limits BEFORE making the
 * picture, then decodes. A file can contain anything: every failure ends
 * with the old picture untouched and a sentence saying why.
 *
 * SAVING is safe, like Notepad's (and with the same steps):
 *   1. write the new file under a temporary name next to the target,
 *   2. move the old file (if any) aside to a backup name,
 *   3. rename the temporary file to the target's name,
 *   4. delete the backup.
 * A full disk, a removed disk or any other failure undoes what was done:
 * the old file is never lost or left half-written. The BMP is written
 * row by row through a 64 KiB buffer, so saving a 4000 x 3000 picture
 * needs no 36 MB copy of it.
 */
#include "paint.h"

int paint_save_fail_step;
enum gfx_image_format paint_last_format;

/* --------------------------------------------------------- messages -- */

const char *paint_error_text(int error)
{
    switch (error) {
    case -ENOENT:       return "The file or its folder doesn't exist.";
    case -EACCES:
    case -EPERM:        return "You don't have permission to do that.";
    case -ENOSPC:       return "The disk is full.";
    case -EROFS:        return "The disk is read-only.";
    case -EISDIR:       return "That is a folder, not a file.";
    case -ENOTDIR:      return "A part of the path is not a folder.";
    case -ENAMETOOLONG: return "The name is too long.";
    case -EFBIG:        return "The picture is too large.";
    case -ENOMEM:       return "There is not enough memory.";
    case -EIO:          return "The disk reported an error.";
    case -EINVAL:       return "The name is not valid.";
    case -ENODEV:       return "The disk is not there any more.";
    default:            return error_name(error);
    }
}

const char *path_base_name(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

/* ---------------------------------------------------------- opening -- */

static void too_large(char *detail, size_t size, const char *name, int64_t w, int64_t h)
{
    snprintf(detail, size,
             "%s is too large to edit (%ld x %ld pixels). Paint edits pictures of up to "
             "%d pixels on a side and %u million pixels in all.",
             name, (long)w, (long)h, PAINT_MAX_SIDE, PAINT_MAX_PIXELS / (1024 * 1024));
}

/* The decoder's pixels come from Paint's own allocator (which the
 * self-test can make fail), for a picture of the size gfx_image_info
 * gave. */
struct picture_memory {
    int32_t width, height;
    struct gfx_surface surface;
};

static void *picture_pixels(void *context, size_t bytes)
{
    struct picture_memory *m = context;
    if (bytes != (size_t)m->width * (size_t)m->height * 4 || m->surface.pixels != NULL ||
        paint_surface_alloc(&m->surface, m->width, m->height) < 0)
        return NULL;
    return m->surface.pixels;
}

int picture_load(const char *path, struct gfx_surface *out, int *bits, uint64_t *file_size,
                 char *detail, size_t detail_size)
{
    detail[0] = '\0';
    const char *name = path_base_name(path);
    struct file_info info;
    int err = file_stat(path, &info);
    if (err == 0 && info.type == FILE_TYPE_DIR)
        err = -EISDIR;
    if (err < 0) {
        snprintf(detail, detail_size, "Paint can't open %s. %s", name, paint_error_text(err));
        return err;
    }
    if (info.size > PAINT_MAX_FILE) {
        snprintf(detail, detail_size, "%s is too large to open (%lu MB).", name,
                 (unsigned long)(info.size >> 20));
        return -EFBIG;
    }
    if (info.size == 0) {
        snprintf(detail, detail_size, "Paint can't open %s: the file is empty.", name);
        return -EINVAL;
    }

    /* The whole file into memory (memory_map: returned to the system
     * at once when done, however big). */
    size_t size = (size_t)info.size;
    void *data = memory_map(size, &err);
    if (data == NULL) {
        snprintf(detail, detail_size, "Paint can't open %s. %s", name,
                 paint_error_text(-ENOMEM));
        return -ENOMEM;
    }
    int handle = file_open(path, FILE_READ);
    if (handle < 0) {
        memory_unmap(data);
        snprintf(detail, detail_size, "Paint can't open %s. %s", name, paint_error_text(handle));
        return handle;
    }
    size_t got = 0;
    while (got < size) {
        long n = file_read(handle, (char *)data + got, size - got);
        if (n < 0) {
            err = (int)n;
            break;
        }
        if (n == 0)
            break;                          /* it got shorter meanwhile */
        got += (size_t)n;
    }
    handle_close(handle);
    if (err < 0) {
        memory_unmap(data);
        snprintf(detail, detail_size, "Paint can't read %s. %s", name, paint_error_text(err));
        return err;
    }

    struct gfx_image_info img;
    int image_err = gfx_image_info(data, got, &img);
    if ((image_err == GFX_IMAGE_OK || image_err == GFX_IMAGE_TOO_LARGE) &&
        image_size_ok(img.width, img.height) < 0) {
        memory_unmap(data);
        too_large(detail, detail_size, name, img.width, img.height);
        return -EFBIG;
    }
    struct picture_memory memory = { .width = img.width, .height = img.height };
    struct gfx_surface picture;
    memset(&picture, 0, sizeof picture);
    if (image_err == GFX_IMAGE_OK) {
        struct gfx_decode_options options = {
            .alloc_pixels = picture_pixels, .alloc_context = &memory,
        };
        image_err = gfx_image_decode(data, got, &options, &picture, &img);
    }
    /* What the file says it is (even when its headers are cut short). */
    const char *kind = gfx_image_format_name(gfx_image_sniff(data, got));
    memory_unmap(data);
    if (image_err != GFX_IMAGE_OK) {
        gfx_surface_free(&memory.surface);
        if (image_err == GFX_IMAGE_UNKNOWN)
            snprintf(detail, detail_size,
                     "Paint can't open %s: it is not a picture Kovalen can read. Paint opens "
                     "BMP, PNG, JPEG and GIF pictures.", name);
        else if (image_err == GFX_IMAGE_NO_MEMORY)
            snprintf(detail, detail_size,
                     "There is not enough memory to open %s (%ld x %ld pixels).", name,
                     (long)img.width, (long)img.height);
        else if (image_err == GFX_IMAGE_TOO_LARGE)
            snprintf(detail, detail_size, "%s is too large to open.", name);
        else
            snprintf(detail, detail_size, "Paint can't open %s (a %s picture): %s.", name,
                     kind, gfx_image_error_name(image_err));
        return image_err == GFX_IMAGE_TOO_LARGE ? -EFBIG
             : image_err == GFX_IMAGE_NO_MEMORY ? -ENOMEM : -EINVAL;
    }
    image_flatten(&picture);
    *out = picture;
    *bits = img.format == GFX_FORMAT_BMP ? (img.bit_depth == 32 ? 32 : 24)
                                         : (img.has_alpha ? 32 : 24);
    *file_size = info.size;
    paint_last_format = img.format;
    return 0;
}

/* ----------------------------------------------------------- saving -- */

uint64_t picture_file_size(int32_t width, int32_t height, int bits)
{
    uint64_t row = ((uint64_t)width * (bits == 32 ? 4 : 3) + 3) & ~3ull;
    return 54 + row * (uint64_t)height;
}

static void put16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    put16(p, v);
    put16(p + 2, v >> 16);
}

static int write_all(int handle, const void *data, size_t length)
{
    const char *p = data;
    while (length > 0) {
        long n = file_write(handle, p, length);
        if (n < 0)
            return (int)n;
        if (n == 0)
            return -EIO;                    /* no progress: don't loop forever */
        p += n;
        length -= (size_t)n;
    }
    return 0;
}

/*
 * The BMP: the 14-byte file header, the 40-byte BITMAPINFOHEADER (no
 * colour table, no compression), then the rows from the BOTTOM up (BMP's
 * usual order), each blue-green-red(-alpha) and padded to 4 bytes.
 */
static int write_bmp(int handle, const struct gfx_surface *img, int bits)
{
    static uint8_t buffer[64 * 1024];
    int32_t w = img->width, h = img->height;
    uint32_t bytes_pp = bits == 32 ? 4 : 3;
    uint32_t row_bytes = ((uint32_t)w * bytes_pp + 3) & ~3u;
    uint64_t total = picture_file_size(w, h, bits);
    uint8_t header[54];
    memset(header, 0, sizeof header);
    header[0] = 'B';
    header[1] = 'M';
    put32(header + 2, total > UINT32_MAX ? 0 : (uint32_t)total);
    put32(header + 10, 54);                 /* where the pixels start      */
    put32(header + 14, 40);                 /* BITMAPINFOHEADER            */
    put32(header + 18, (uint32_t)w);
    put32(header + 22, (uint32_t)h);        /* positive: bottom-up         */
    put16(header + 26, 1);                  /* planes                      */
    put16(header + 28, (uint16_t)bits);
    put32(header + 34, (uint32_t)((uint64_t)row_bytes * h));
    put32(header + 38, 3780);               /* 96 dots per inch, in metres */
    put32(header + 42, 3780);
    int err = write_all(handle, header, sizeof header);

    size_t used = 0;
    for (int32_t y = h - 1; y >= 0 && err == 0; y--) {
        if (used + row_bytes > sizeof buffer || row_bytes > sizeof buffer) {
            err = write_all(handle, buffer, used);
            used = 0;
        }
        /* A row wider than the buffer (over 21,000 pixels) can't happen:
         * PAINT_MAX_SIDE keeps rows under 32 KiB. */
        const uint32_t *src = img->pixels + (size_t)y * img->stride;
        uint8_t *p = buffer + used;
        for (int32_t x = 0; x < w; x++) {
            uint32_t c = src[x];
            *p++ = (uint8_t)c;
            *p++ = (uint8_t)(c >> 8);
            *p++ = (uint8_t)(c >> 16);
            if (bytes_pp == 4)
                *p++ = 0xFF;
        }
        while ((uint32_t)(p - (buffer + used)) < row_bytes)
            *p++ = 0;
        used += row_bytes;
        /* Self-test: "the disk filled up half-way". */
        if (paint_save_fail_step == 1 && y == h / 2)
            err = -ENOSPC;
    }
    if (err == 0 && used > 0)
        err = write_all(handle, buffer, used);
    return err;
}

static bool exists(const char *path)
{
    struct file_info info;
    return file_stat(path, &info) == 0;
}

/* A name next to `path` that doesn't exist yet: path + suffix + digit. */
static int sibling_name(const char *path, const char *suffix, char *out, size_t size)
{
    for (int i = 0; i < 100; i++) {
        size_t n = snprintf(out, size, "%s.%s%d", path, suffix, i);
        if (n >= size)
            return -ENAMETOOLONG;
        if (!exists(out))
            return 0;
    }
    return -EEXIST;
}

int picture_save(const struct gfx_surface *img, const char *path, int bits, char *detail,
                 size_t detail_size)
{
    detail[0] = '\0';
    const char *name = path_base_name(path);
    int err = path[0] == '\0' || name[0] == '\0' ? -EINVAL : 0;
    bool replacing = false;
    if (err == 0) {
        struct file_info info;
        int r = file_stat(path, &info);
        if (r == 0) {
            replacing = true;
            if (info.type == FILE_TYPE_DIR)
                err = -EISDIR;
            else if (info.attributes & FILE_ATTR_READ_ONLY)
                err = -EPERM;
        } else if (r != -ENOENT) {
            err = r;
        }
    }

    /* 1. The new picture into a new file. */
    char temp[FILE_PATH_MAX], backup[FILE_PATH_MAX];
    int handle = -1;
    if (err == 0)
        err = sibling_name(path, "paint-tmp", temp, sizeof temp);
    if (err == 0) {
        /* EXCLUSIVE: never write into a file that appeared meanwhile. */
        handle = file_open(temp, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE);
        if (handle < 0)
            err = handle;
    }
    if (err < 0) {
        snprintf(detail, detail_size, "Paint can't save %s. %s", name, paint_error_text(err));
        return err;
    }
    err = write_bmp(handle, img, bits);
    int close_err = handle_close(handle);
    if (err == 0 && close_err < 0)
        err = close_err;
    /* 1b. ...on the disk before any name changes: otherwise a rename can
     * reach the disk first (the cache writes back later) and a power cut
     * leaves the picture's name over a short or empty file. */
    if (err == 0)
        err = paint_save_fail_step == 4 ? -EIO : fs_sync_path(temp);
    if (err < 0) {
        file_delete(temp);
        snprintf(detail, detail_size, "Paint can't save %s. %s %s", name,
                 paint_error_text(err), replacing ? "The file was not changed." : "");
        return err;
    }

    if (replacing) {
        /* 2. The old file aside... */
        err = sibling_name(path, "paint-old", backup, sizeof backup);
        if (err == 0)
            err = paint_save_fail_step == 2 ? -EIO : file_rename(path, backup);
        if (err < 0) {
            file_delete(temp);
            snprintf(detail, detail_size, "Paint can't save %s. %s The file was not changed.",
                     name, paint_error_text(err));
            return err;
        }
        /* 3. ...the new one in its place... */
        err = paint_save_fail_step == 3 ? -EIO : file_rename(temp, path);
        if (err < 0) {
            int restored = file_rename(backup, path);
            file_delete(temp);
            if (restored == 0)
                snprintf(detail, detail_size,
                         "Paint can't save %s. %s The file was not changed.", name,
                         paint_error_text(err));
            else
                snprintf(detail, detail_size,
                         "Paint can't save %s. %s The old version is safe in %s.", name,
                         paint_error_text(err), backup);
            return err;
        }
    } else {
        err = paint_save_fail_step == 3 ? -EIO : file_rename(temp, path);
        if (err < 0) {
            file_delete(temp);
            snprintf(detail, detail_size, "Paint can't save %s. %s", name,
                     paint_error_text(err));
            return err;
        }
    }

    /* "Saved" should mean on the disk: the new name too - and before the
     * old file's space is given back (FAT frees a deleted file's clusters
     * in a sector written before the directory's: deleted in the same
     * write-back as the renames, a power cut could leave the name over
     * freed clusters). */
    err = fs_sync_path(path);
    if (err < 0) {
        snprintf(detail, detail_size, "%s was written, but the disk reported an error while "
                 "storing it. %s", name, paint_error_text(err));
        return err;
    }
    /* 4. ...and the old one gone. A leftover backup (if it can't be
     * deleted) is untidy, not harmful: the save succeeded. */
    if (replacing)
        file_delete(backup);
    return 0;
}

/* -------------------------------------------------------- clipboard -- */

int clipboard_put_picture(const struct gfx_surface *img)
{
    size_t size = gfx_bmp_encoded_size(img->width, img->height, false);
    if (size == 0 || size > CLIPBOARD_ITEM_MAX)
        return -EFBIG;
    void *bmp = paint_malloc(size);
    if (bmp == NULL)
        return -ENOMEM;
    int64_t n = gfx_bmp_encode(img, gfx_surface_rect(img), false, bmp, size);
    int err = n < 0 ? -EINVAL : clipboard_put_image(bmp, (size_t)n);
    free(bmp);
    return err;
}

int clipboard_get_picture(struct gfx_surface *out)
{
    size_t size = 0;
    int err = 0;
    void *bmp = clipboard_get_image(&size, &err);
    if (bmp == NULL)
        return err < 0 ? err : -ENOENT;
    struct gfx_bmp_info info;
    if (gfx_bmp_info(bmp, size, &info) != GFX_BMP_OK) {
        free(bmp);
        return -EINVAL;
    }
    err = image_size_ok(info.width, info.height);
    if (err == 0)
        err = paint_surface_alloc(out, info.width, info.height);
    if (err == 0 && gfx_bmp_decode(bmp, size, out) != GFX_BMP_OK) {
        gfx_surface_free(out);
        err = -EINVAL;
    }
    free(bmp);
    if (err == 0)
        image_flatten(out);
    return err;
}
