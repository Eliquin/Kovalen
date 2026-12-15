/*
 * msc_test.c - the USB disk driver's SCSI side (msc.c) against a scripted
 * drive: a transport (struct msc_transport) that answers each command
 * from a list written by the test, with no USB underneath.
 *
 * What is checked (G6, P1-1): a cache flush is "done" only when the drive
 * says so. Before G6 msc_flush returned 0 when the transport broke and on
 * every CHECK CONDITION, so block_sync could report data safe that was
 * still in a drive's cache. Now only ILLEGAL REQUEST (a bridge that does
 * not know SYNCHRONIZE CACHE) counts as success; a UNIT ATTENTION or a
 * transport reset is tried again; everything else is -EIO. And sense data
 * in either format (fixed, descriptor) gives the same key.
 */
#include "test/ktest.h"
#include "drivers/usb/msc.h"
#include "lib/string.h"
#include "lib/errno.h"

#define SCRIPT_MAX 8

/* One answer: what command() returns, and for a REQUEST SENSE the bytes
 * it sends. */
struct answer {
    int     result;                     /* 0, 1, -EIO, -ENODEV            */
    uint8_t sense[18];
    uint32_t sense_length;
};

struct drive {
    struct answer script[SCRIPT_MAX];
    unsigned count, next;
    uint8_t  opcodes[SCRIPT_MAX];       /* what was sent, in order        */
    bool     overrun;                   /* asked more than was scripted   */
    volatile bool gone;
};

static int scripted_command(void *context, const uint8_t *cdb, uint8_t cdb_length, bool in,
                            void *data, uint32_t length, uint32_t *actual)
{
    (void)cdb_length;
    struct drive *d = context;
    *actual = 0;
    if (d->next >= d->count) {
        d->overrun = true;
        return -EIO;
    }
    d->opcodes[d->next] = cdb[0];
    const struct answer *a = &d->script[d->next++];
    if (in && a->sense_length > 0) {
        uint32_t n = a->sense_length < length ? a->sense_length : length;
        memcpy(data, a->sense, n);
        *actual = n;
    }
    return a->result;
}

static void drive_init(struct drive *d, struct msc_transport *t)
{
    memset(d, 0, sizeof *d);
    memset(t, 0, sizeof *t);
    t->command = scripted_command;
    t->context = d;
    t->max_transfer = 65536;
    t->gone = &d->gone;
}

static void add(struct drive *d, int result)
{
    d->script[d->count++].result = result;
}

/* A REQUEST SENSE answer with `key`/`asc`, fixed format (0x70). */
static void add_sense(struct drive *d, uint8_t key, uint8_t asc)
{
    struct answer *a = &d->script[d->count++];
    a->result = 0;
    a->sense[0] = 0x70;
    a->sense[2] = key;
    a->sense[7] = 10;
    a->sense[12] = asc;
    a->sense_length = 18;
}

/* The same in descriptor format (0x72): key in byte 1, code in byte 2. */
static void add_descriptor_sense(struct drive *d, uint8_t key, uint8_t asc)
{
    struct answer *a = &d->script[d->count++];
    a->result = 0;
    a->sense[0] = 0x72;
    a->sense[1] = key;
    a->sense[2] = asc;
    a->sense_length = 8;
}

#define SYNC 0x35
#define SENSE 0x03

KTEST(usb_flush_counts_only_what_the_drive_confirms)
{
    struct drive d;
    struct msc_transport t;
    bool no_sync;

    /* Passed: done. */
    drive_init(&d, &t);
    add(&d, 0);
    no_sync = false;
    KCHECK_EQ(msc_test_flush(&t, &no_sync), 0);
    KCHECK_EQ(d.next, 1u);
    KCHECK_EQ(d.opcodes[0], SYNC);

    /* CHECK CONDITION, MEDIUM ERROR (3/0x0C, a write of its cache failed):
     * -EIO, never done. (Before G6: 0.) */
    drive_init(&d, &t);
    add(&d, 1);
    add_sense(&d, 0x3, 0x0C);
    no_sync = false;
    KCHECK_EQ(msc_test_flush(&t, &no_sync), -EIO);
    KCHECK(!no_sync);
    KCHECK_EQ(d.opcodes[1], SENSE);

    /* NOT READY: -EIO too. */
    drive_init(&d, &t);
    add(&d, 1);
    add_sense(&d, 0x2, 0x04);
    no_sync = false;
    KCHECK_EQ(msc_test_flush(&t, &no_sync), -EIO);

    /* No sense data at all after the failure: -EIO. */
    drive_init(&d, &t);
    add(&d, 1);
    add(&d, -EIO);
    no_sync = false;
    KCHECK_EQ(msc_test_flush(&t, &no_sync), -EIO);
    KCHECK(!d.overrun);

    /* The transport broke three times: -EIO. (Before G6: 0.) */
    drive_init(&d, &t);
    add(&d, -EIO);
    add(&d, -EIO);
    add(&d, -EIO);
    no_sync = false;
    KCHECK_EQ(msc_test_flush(&t, &no_sync), -EIO);
    KCHECK(!d.overrun);

    /* Broke once, then passed: done (the retry flushed). */
    drive_init(&d, &t);
    add(&d, -EIO);
    add(&d, 0);
    no_sync = false;
    KCHECK_EQ(msc_test_flush(&t, &no_sync), 0);

    /* Unplugged: -EIO at once. */
    drive_init(&d, &t);
    add(&d, -ENODEV);
    no_sync = false;
    KCHECK_EQ(msc_test_flush(&t, &no_sync), -EIO);
    KCHECK_EQ(d.next, 1u);

    /* UNIT ATTENTION (the drive was reset: the command did not run), then
     * passed: done. */
    drive_init(&d, &t);
    add(&d, 1);
    add_sense(&d, 0x6, 0x29);
    add(&d, 0);
    no_sync = false;
    KCHECK_EQ(msc_test_flush(&t, &no_sync), 0);
    KCHECK_EQ(d.next, 3u);
    KCHECK_EQ(d.opcodes[2], SYNC);

    /* A bridge that doesn't know the command (ILLEGAL REQUEST, 5/0x20):
     * not an error, and not asked again. */
    drive_init(&d, &t);
    add(&d, 1);
    add_sense(&d, 0x5, 0x20);
    no_sync = false;
    KCHECK_EQ(msc_test_flush(&t, &no_sync), 0);
    KCHECK(no_sync);
    drive_init(&d, &t);
    KCHECK_EQ(msc_test_flush(&t, &no_sync), 0);
    KCHECK_EQ(d.next, 0u);              /* nothing sent */

    /* The same, its sense in descriptor format (0x72): the key comes from
     * byte 1. (Byte 2 there is the ASC, 0x20 - read as a key it would be
     * 0, "no sense".) */
    drive_init(&d, &t);
    add(&d, 1);
    add_descriptor_sense(&d, 0x5, 0x20);
    no_sync = false;
    KCHECK_EQ(msc_test_flush(&t, &no_sync), 0);
    KCHECK(no_sync);

    /* A MEDIUM ERROR in descriptor format: -EIO. */
    drive_init(&d, &t);
    add(&d, 1);
    add_descriptor_sense(&d, 0x3, 0x0C);
    no_sync = false;
    KCHECK_EQ(msc_test_flush(&t, &no_sync), -EIO);
}

KTEST(usb_sense_data_parses_both_formats)
{
    uint8_t asc = 0xEE;
    uint8_t fixed[18] = { 0x70, 0, 0x06, 0, 0, 0, 0, 10, 0, 0, 0, 0, 0x28 };
    KCHECK_EQ(msc_parse_sense(fixed, 18, &asc), 6);
    KCHECK_EQ(asc, 0x28);
    fixed[0] = 0xF1;                    /* deferred, "valid" bit set */
    KCHECK_EQ(msc_parse_sense(fixed, 13, &asc), 6);
    /* Too short to hold the ASC: refused, not read past what came. */
    KCHECK_EQ(msc_parse_sense(fixed, 12, &asc), -1);

    uint8_t descriptor[8] = { 0x72, 0x02, 0x3A, 0x00 };
    KCHECK_EQ(msc_parse_sense(descriptor, 8, &asc), 2);
    KCHECK_EQ(asc, 0x3A);
    descriptor[0] = 0x73;
    KCHECK_EQ(msc_parse_sense(descriptor, 3, &asc), 2);
    KCHECK_EQ(msc_parse_sense(descriptor, 2, &asc), -1);

    uint8_t other[18] = { 0x7F, 0, 0x05 };
    KCHECK_EQ(msc_parse_sense(other, 18, &asc), -1);
    KCHECK_EQ(msc_parse_sense(other, 0, &asc), -1);
}
