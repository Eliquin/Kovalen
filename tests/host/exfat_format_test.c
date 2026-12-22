/*
 * exfat_format_test.c - the exFAT formatter (src/fs/exfat_format.c;
 * PLAN.md K492) on the build machine, with the sanitizers, judged by
 * exfatprogs' fsck.exfat.
 *
 * For volumes from the smallest the specification allows (1 MiB) to
 * 300 GiB, with Windows' cluster sizes and with chosen ones (512 bytes
 * to 32 MiB), it writes an image file through exfat_format_write and
 * then:
 *   - checks what the specification fixes, on its own: the boot region's
 *     fields and checksum, the backup equal to the main region, FatOffset
 *     >= 24, the FAT long enough, the heap after it and inside the
 *     volume, ClusterCount the most that fit, the up-case table's bytes
 *     and checksum (E619D30Dh), the bitmap's used bits, the root's
 *     entries, the FAT's chains;
 *   - runs `fsck.exfat -n` on it, which must find nothing wrong. Without
 *     fsck.exfat on the host (exfatprogs) this part is skipped with a
 *     note, and the run says so.
 * Images start sparse (a big one costs only what is written); a few start
 * full of 0xA5 bytes instead, as a used stick would be, so that nothing a
 * new volume reads can come from what was there.
 * It also checks the refusals (under 1 MiB, bad cluster sizes, too many
 * clusters for a chosen size, labels) and the cut-off order: a format
 * whose writes stop at any point leaves no "EXFAT" in sector 0 until the
 * very last write, and sector 0 is that last write.
 *
 *   build/host/exfat_format_test [DIRECTORY]   (default: build/host)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "fs/exfat_format.h"

/* exfat_format.c returns the kernel's error numbers (abi/errno.h), which
 * are Linux's: the host's <errno.h> names them. */

static int failures;

#define CHECK(cond, ...)                                                    \
    do {                                                                    \
        if (!(cond)) {                                                      \
            printf("FAILED %s:%d: %s: ", __FILE__, __LINE__, #cond);       \
            printf(__VA_ARGS__);                                            \
            printf("\n");                                                   \
            failures++;                                                     \
        }                                                                   \
    } while (0)

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static uint64_t rd64(const uint8_t *p) { return rd32(p) | (uint64_t)rd32(p + 4) << 32; }

/* ------------------------------------------------------ image files -- */

struct image {
    int fd;
    int writes;                 /* so far                               */
    int stop_after;             /* -1: never; else fail write number N  */
    uint64_t last_sector;       /* of the last write that went through  */
};

static int image_write(void *context, uint64_t sector, uint32_t count, const void *data)
{
    struct image *im = context;
    if (im->stop_after >= 0 && im->writes >= im->stop_after)
        return -EIO;     /* the power is gone */
    im->writes++;
    size_t size = (size_t)count * EXFAT_FORMAT_SECTOR;
    off_t at = (off_t)(sector * EXFAT_FORMAT_SECTOR);
    if (pwrite(im->fd, data, size, at) != (ssize_t)size)
        return -EIO;
    im->last_sector = sector;
    return 0;
}

static int image_flush(void *context)
{
    struct image *im = context;
    return fsync(im->fd) == 0 ? 0 : -EIO;
}

static uint32_t last_permille;
static void image_progress(void *context, uint32_t permille, const char *phase)
{
    (void)context;
    if (permille < last_permille || permille > 1000 || phase == NULL || phase[0] == '\0')
        failures++, printf("FAILED: progress went %u -> %u (%s)\n", last_permille, permille,
                           phase != NULL ? phase : "(null)");
    last_permille = permille;
}

/* An image of `sectors`: sparse, or full of 0xA5 with `dirty`. */
static int image_create(const char *path, uint64_t sectors, bool dirty)
{
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return -1;
    if (ftruncate(fd, (off_t)(sectors * EXFAT_FORMAT_SECTOR)) != 0) {
        close(fd);
        return -1;
    }
    if (dirty) {
        static uint8_t junk[1 << 16];
        memset(junk, 0xA5, sizeof junk);
        for (uint64_t at = 0; at < sectors * EXFAT_FORMAT_SECTOR; at += sizeof junk) {
            size_t n = sectors * EXFAT_FORMAT_SECTOR - at < sizeof junk
                           ? (size_t)(sectors * EXFAT_FORMAT_SECTOR - at) : sizeof junk;
            if (pwrite(fd, junk, n, (off_t)at) != (ssize_t)n) {
                close(fd);
                return -1;
            }
        }
    }
    return fd;
}

static int read_at(int fd, uint64_t byte, void *out, size_t size)
{
    return pread(fd, out, size, (off_t)byte) == (ssize_t)size ? 0 : -1;
}

/* ------------------------------------------------- our own reading -- */

/* Everything the specification fixes, read back from the image. */
static void verify(int fd, const struct exfat_format_plan *p, const char *label,
                   const char *what)
{
    static uint8_t region[12 * 512], backup[12 * 512];
    if (read_at(fd, 0, region, sizeof region) < 0 ||
        read_at(fd, 12 * 512, backup, sizeof backup) < 0) {
        CHECK(false, "%s: can't read the boot regions", what);
        return;
    }
    const uint8_t *b = region;
    CHECK(b[0] == 0xEB && b[1] == 0x76 && b[2] == 0x90, "%s: JumpBoot", what);
    CHECK(memcmp(b + 3, "EXFAT   ", 8) == 0, "%s: FileSystemName", what);
    bool zero = true;
    for (int i = 11; i < 64; i++)
        zero &= b[i] == 0;
    CHECK(zero, "%s: MustBeZero", what);
    uint64_t length = rd64(b + 0x48);
    uint32_t fat_offset = rd32(b + 0x50), fat_length = rd32(b + 0x54);
    uint32_t heap = rd32(b + 0x58), count = rd32(b + 0x5C), root = rd32(b + 0x60);
    uint32_t spc_shift = b[0x6D];
    uint64_t spc = 1ull << spc_shift;
    CHECK(length == p->volume_sectors, "%s: VolumeLength %llu", what, (unsigned long long)length);
    CHECK(length >= 2048, "%s: under 1 MiB", what);
    CHECK(fat_offset >= 24, "%s: FatOffset %u", what, fat_offset);
    CHECK((uint64_t)fat_length * 128 >= (uint64_t)count + 2, "%s: FatLength %u for %u clusters",
          what, fat_length, count);
    CHECK(heap >= fat_offset + fat_length, "%s: the heap overlaps the FAT", what);
    CHECK(heap + count * spc <= length, "%s: the heap runs past the volume", what);
    /* ClusterCount is the most that fit (3.1.9), unless capped. */
    CHECK(count == 0xFFFFFFF5u || (length - heap) / spc == count, "%s: ClusterCount %u", what,
          count);
    CHECK(count <= 0xFFFFFFF5u, "%s: too many clusters", what);
    CHECK(rd16(b + 0x68) == 0x0100, "%s: revision", what);
    CHECK(rd16(b + 0x6A) == 0, "%s: VolumeFlags", what);
    CHECK(b[0x6C] == 9 && spc_shift <= 16, "%s: shifts %u %u", what, b[0x6C], spc_shift);
    CHECK(b[0x6E] == 1 && b[0x6F] == 0x80, "%s: NumberOfFats / DriveSelect", what);
    CHECK(b[0x70] == (uint8_t)((uint64_t)p->used_clusters * 100 / count), "%s: PercentInUse",
          what);
    bool code = true;
    for (int i = 0x78; i < 0x1FE; i++)
        code &= b[i] == 0xF4;
    CHECK(code, "%s: BootCode is F4h", what);
    CHECK(b[510] == 0x55 && b[511] == 0xAA, "%s: BootSignature", what);
    for (int s = 1; s <= 8; s++)
        CHECK(rd32(region + s * 512 + 508) == 0xAA550000u, "%s: extended boot sector %d", what,
              s);
    uint32_t sum = exfat_boot_checksum(region);
    for (int i = 0; i < 512; i += 4)
        CHECK(rd32(region + 11 * 512 + i) == sum, "%s: boot checksum", what);
    CHECK(memcmp(region, backup, sizeof region) == 0, "%s: the backup differs", what);

    /* The up-case table, the root's entries, the bitmap, the FAT. */
    uint64_t cluster_bytes = spc * 512;
    uint64_t heap_byte = (uint64_t)heap * 512;
#define CLUSTER_AT(c) (heap_byte + (uint64_t)((c) - 2) * cluster_bytes)
    uint8_t entries[96];
    CHECK(read_at(fd, CLUSTER_AT(root), entries, sizeof entries) == 0, "%s: root", what);
    const uint8_t *e = entries;
    if (label != NULL && label[0] != '\0') {
        CHECK(e[0] == 0x83 && e[1] == strlen(label), "%s: label entry", what);
        for (size_t i = 0; i < strlen(label); i++)
            CHECK(rd16(e + 2 + i * 2) == (uint8_t)label[i], "%s: label char %zu", what, i);
        e += 32;
    }
    CHECK(e[0] == 0x81 && e[1] == 0, "%s: bitmap entry", what);
    uint32_t bitmap_cluster = rd32(e + 20);
    uint64_t bitmap_bytes = rd64(e + 24);
    CHECK(bitmap_bytes == ((uint64_t)count + 7) / 8, "%s: bitmap size", what);
    e += 32;
    CHECK(e[0] == 0x82, "%s: up-case entry", what);
    uint32_t upcase_cluster = rd32(e + 20);
    uint64_t upcase_bytes = rd64(e + 24);
    CHECK(upcase_bytes == 5836 && rd32(e + 4) == 0xE619D30Du, "%s: up-case size/checksum", what);
    static uint8_t table[5836];
    CHECK(read_at(fd, CLUSTER_AT(upcase_cluster), table, sizeof table) == 0, "%s: up-case", what);
    CHECK(exfat_table_checksum(table, sizeof table) == 0xE619D30Du, "%s: up-case bytes", what);
    /* The rest of the root's first entries: the end of the directory. */
    uint8_t after[32];
    CHECK(read_at(fd, CLUSTER_AT(root) + (uint64_t)(e + 32 - entries), after, 32) == 0 &&
          after[0] == 0, "%s: no end of directory after the entries", what);
    /* Bitmap: the used clusters set, the next clear. */
    uint8_t bits[16];
    CHECK(read_at(fd, CLUSTER_AT(bitmap_cluster), bits, sizeof bits) == 0, "%s: bitmap", what);
    for (uint32_t i = 0; i <= p->used_clusters && i < 128; i++) {
        bool set = bits[i / 8] & (1u << (i % 8));
        CHECK(set == (i < p->used_clusters), "%s: bitmap bit %u", what, i);
    }
    /* FAT: media, then the chains. */
    uint8_t fat[16];
    CHECK(read_at(fd, (uint64_t)fat_offset * 512, fat, 8) == 0 && rd32(fat) == 0xFFFFFFF8u &&
          rd32(fat + 4) == 0xFFFFFFFFu, "%s: FAT entries 0 and 1", what);
    uint32_t c = root;
    CHECK(read_at(fd, (uint64_t)fat_offset * 512 + c * 4ull, fat, 4) == 0 &&
          rd32(fat) == 0xFFFFFFFFu, "%s: the root's one cluster", what);
#undef CLUSTER_AT
}

/* `fsck.exfat -n IMAGE`: 0 clean, 1 found something, -1 not there. */
static const char *fsck_path;

static int run_fsck(const char *image, const char *what)
{
    if (fsck_path == NULL)
        return -1;
    char log[4200];
    snprintf(log, sizeof log, "%s.fsck.log", image);
    pid_t child = fork();
    if (child == 0) {
        int out = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (out >= 0) {
            dup2(out, 1);
            dup2(out, 2);
        }
        execl(fsck_path, fsck_path, "-n", image, (char *)NULL);
        _exit(127);
    }
    int status = 0;
    if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
        printf("FAILED: fsck.exfat finds %s not clean:\n", what);
        FILE *f = fopen(log, "r");
        char line[256];
        while (f != NULL && fgets(line, sizeof line, f) != NULL)
            printf("    %s", line);
        if (f != NULL)
            fclose(f);
        failures++;
        return 1;
    }
    unlink(log);
    return 0;
}

static uint8_t buffer[EXFAT_FORMAT_BUFFER];

/* Format an image of `sectors` (clusters of `cluster_bytes`, 0: the
 * default) and judge it. Returns its plan's cluster size, 0 on failure. */
static uint32_t try_volume(const char *dir, uint64_t sectors, uint32_t cluster_bytes,
                           const char *label, bool dirty, uint32_t expect_cluster)
{
    char what[96], path[4096];
    snprintf(what, sizeof what, "%llu sectors, cluster %u%s",
             (unsigned long long)sectors, cluster_bytes, dirty ? ", old data" : "");
    snprintf(path, sizeof path, "%s/exfat-format-test.img", dir);
    struct exfat_format_plan plan;
    int err = exfat_format_plan(sectors, cluster_bytes, &plan);
    CHECK(err == 0, "%s: plan %d", what, err);
    if (err != 0)
        return 0;
    uint32_t got = 1u << plan.cluster_shift;
    CHECK(expect_cluster == 0 || got == expect_cluster, "%s: cluster %u, not %u", what, got,
          expect_cluster);
    int fd = image_create(path, sectors, dirty);
    CHECK(fd >= 0, "%s: can't make %s: %s", what, path, strerror(errno));
    if (fd < 0)
        return 0;
    struct image im = { .fd = fd, .stop_after = -1 };
    struct exfat_format_io io = { image_write, image_flush, image_progress, &im };
    last_permille = 0;
    err = exfat_format_write(&plan, label, 0x4B4F5645u, 2048, NULL, &io, buffer);
    CHECK(err == 0, "%s: write %d", what, err);
    CHECK(last_permille == 1000, "%s: progress ended at %u", what, last_permille);
    CHECK(im.last_sector == 0, "%s: the last write was sector %llu, not 0", what,
          (unsigned long long)im.last_sector);
    if (err == 0) {
        verify(fd, &plan, label, what);
        run_fsck(path, what);
    }
    close(fd);
    unlink(path);
    return got;
}

/* A format cut off after each of its first writes, and near its end: no
 * "EXFAT" in sector 0 until the last write. */
static void cut_off(const char *dir)
{
    char path[4096];
    snprintf(path, sizeof path, "%s/exfat-format-cut.img", dir);
    const uint64_t sectors = 8 * 2048;              /* 8 MiB */
    struct exfat_format_plan plan;
    CHECK(exfat_format_plan(sectors, 0, &plan) == 0, "cut: plan");
    /* How many writes a whole format makes. */
    int fd = image_create(path, sectors, true);
    CHECK(fd >= 0, "cut: image");
    if (fd < 0)
        return;
    struct image whole = { .fd = fd, .stop_after = -1 };
    struct exfat_format_io io = { image_write, image_flush, NULL, &whole };
    CHECK(exfat_format_write(&plan, "CUT", 1, 0, NULL, &io, buffer) == 0, "cut: whole");
    close(fd);
    for (int stop = 0; stop < whole.writes; stop++) {
        fd = image_create(path, sectors, true);
        if (fd < 0)
            break;
        struct image im = { .fd = fd, .stop_after = stop };
        struct exfat_format_io cut = { image_write, image_flush, NULL, &im };
        int err = exfat_format_write(&plan, "CUT", 1, 0, NULL, &cut, buffer);
        uint8_t name[8];
        CHECK(err == -EIO, "cut after %d: %d", stop, err);
        CHECK(read_at(fd, 3, name, 8) == 0 && memcmp(name, "EXFAT   ", 8) != 0,
              "cut after %d of %d writes: sector 0 says exFAT", stop, whole.writes);
        close(fd);
    }
    unlink(path);
}

/* The OEM Parameters given are kept, and counted in the checksum. */
static void keeps_oem(const char *dir)
{
    char path[4096];
    snprintf(path, sizeof path, "%s/exfat-format-oem.img", dir);
    struct exfat_format_plan plan;
    CHECK(exfat_format_plan(4096, 0, &plan) == 0, "oem: plan");
    int fd = image_create(path, 4096, false);
    CHECK(fd >= 0, "oem: image");
    if (fd < 0)
        return;
    uint8_t oem[512];
    for (int i = 0; i < 512; i++)
        oem[i] = (uint8_t)(i * 7 + 1);
    struct image im = { .fd = fd, .stop_after = -1 };
    struct exfat_format_io io = { image_write, image_flush, NULL, &im };
    CHECK(exfat_format_write(&plan, NULL, 1, 0, oem, &io, buffer) == 0, "oem: write");
    uint8_t region[12 * 512], backup[512];
    CHECK(read_at(fd, 0, region, sizeof region) == 0 &&
          memcmp(region + 9 * 512, oem, 512) == 0, "oem: main region");
    CHECK(read_at(fd, 21 * 512, backup, 512) == 0 && memcmp(backup, oem, 512) == 0,
          "oem: backup region");
    CHECK(rd32(region + 11 * 512) == exfat_boot_checksum(region), "oem: checksum");
    verify(fd, &plan, NULL, "oem");
    close(fd);
    unlink(path);
}

static void refusals(void)
{
    struct exfat_format_plan p;
    CHECK(exfat_format_plan(2047, 0, &p) == -ENOSPC, "under 1 MiB");
    CHECK(exfat_format_plan(2048, 0, &p) == 0, "1 MiB exactly");
    CHECK(exfat_format_plan(1 << 20, 3000, &p) == -EINVAL, "cluster not a power of two");
    CHECK(exfat_format_plan(1 << 20, 256, &p) == -EINVAL, "cluster under a sector");
    CHECK(exfat_format_plan(1 << 20, 64u << 20, &p) == -EINVAL, "cluster over 32 MiB");
    /* 4 TiB in 512-byte clusters: 2^33 clusters, too many. */
    CHECK(exfat_format_plan(1ull << 33, 512, &p) == -EINVAL, "too many clusters");
    /* The default grows the cluster instead: 1 PiB in 128 KiB clusters
     * would be 2^33 too. */
    CHECK(exfat_format_plan(1ull << 41, 0, &p) == 0 && p.cluster_shift > 17 &&
          p.cluster_count <= 0xFFFFFFF5u, "1 PiB: cluster 2^%u", p.cluster_shift);
    /* 32 MiB clusters on 1 MiB: no room. */
    CHECK(exfat_format_plan(2048, 32u << 20, &p) == -ENOSPC, "no room");
    CHECK(exfat_format_plan(1 << 20, 0, NULL) == -EINVAL, "no plan");
    CHECK(exfat_format_label_ok(NULL) && exfat_format_label_ok("") &&
          exfat_format_label_ok("Photos 2026") && exfat_format_label_ok("%'-_@~`!(){"),
          "good labels");
    CHECK(!exfat_format_label_ok("Photos 20261") && !exfat_format_label_ok("a/b") &&
          !exfat_format_label_ok("a:b") && !exfat_format_label_ok("a*") &&
          !exfat_format_label_ok("\t") && !exfat_format_label_ok("caf\xc3\xa9") &&
          !exfat_format_label_ok("a|b") && !exfat_format_label_ok("a\"b"), "bad labels");
    CHECK(exfat_format_plan(1 << 20, 0, &p) == 0, "plan");
    struct image im = { .fd = -1, .stop_after = -1 };
    struct exfat_format_io io = { image_write, image_flush, NULL, &im };
    CHECK(exfat_format_write(&p, "a?", 1, 0, NULL, &io, buffer) == -EINVAL, "label refused");
    CHECK(im.writes == 0, "a refused label wrote");
    struct exfat_format_io no_flush = { image_write, NULL, NULL, &im };
    CHECK(exfat_format_write(&p, NULL, 1, 0, NULL, &no_flush, buffer) == -EINVAL, "no flush");
}

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : "build/host";
    static const char *const places[] = { "/sbin/fsck.exfat", "/usr/sbin/fsck.exfat",
                                          "/usr/bin/fsck.exfat", "/bin/fsck.exfat" };
    for (size_t i = 0; i < sizeof places / sizeof places[0] && fsck_path == NULL; i++)
        if (access(places[i], X_OK) == 0)
            fsck_path = places[i];

    uint16_t raw[EXFAT_UPCASE_ENTRIES];
    for (uint32_t i = 0; i < EXFAT_UPCASE_ENTRIES; i++)
        raw[i] = exfat_recommended_upcase[i];
    CHECK(exfat_table_checksum((const uint8_t *)raw, sizeof raw) == EXFAT_UPCASE_CHECKSUM,
          "the compiled up-case table");
    CHECK(raw['a'] == 'A' && raw['z'] == 'Z' && raw['A'] == 'A' && raw[0xE9] == 0xC9,
          "the table's first mappings");

    refusals();
    const uint64_t MIB = 2048, GIB = 2048 * 1024;
    /* Windows' sizes, and its boundaries. */
    try_volume(dir, 2048, 0, "TINY", true, 4096);               /* 1 MiB, the smallest */
    try_volume(dir, 7 * MIB + 5, 0, "SEVEN", true, 4096);       /* not a whole cluster */
    try_volume(dir, 64 * MIB, 0, NULL, false, 4096);            /* 1 MiB alignment from here */
    try_volume(dir, 256 * MIB - 1, 0, "Last 4K", false, 4096);
    try_volume(dir, 256 * MIB, 0, "First 32K", false, 32768);
    try_volume(dir, 32 * GIB - 1, 0, "Last 32K", false, 32768);
    try_volume(dir, 32 * GIB, 0, "BIG STICK", false, 131072);
    try_volume(dir, 300 * GIB + 3, 0, "Archive", false, 131072);
    /* Chosen sizes: the smallest and the largest cluster. */
    try_volume(dir, 64 * MIB, 512, "SMALL", true, 512);          /* 131000 clusters */
    try_volume(dir, 4 * GIB, 32u << 20, "HUGE", false, 32u << 20);
    try_volume(dir, 100 * MIB, 65536, "abc DEF", false, 65536);
    cut_off(dir);
    keeps_oem(dir);

    if (fsck_path == NULL)
        printf("note: no fsck.exfat (exfatprogs) on this machine: the volumes were checked "
               "against the specification here, but not by fsck.exfat\n");
    if (failures != 0) {
        printf("exfat format: %d check(s) FAILED\n", failures);
        return 1;
    }
    printf("exfat format: 11 volumes from 1 MiB to 300 GiB well-formed%s; cut-off formats "
           "leave no volume; OEM parameters kept; the refusals hold\n",
           fsck_path != NULL ? " and clean for fsck.exfat" : "");
    return 0;
}
