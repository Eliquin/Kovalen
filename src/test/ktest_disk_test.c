/*
 * ktest_disk_test.c - the power-cut wrapper of the tests' disks
 * (src/test/ktest_disk.c) keeps each disk's state apart (audit 13).
 *
 * The wrapper had one state for all disks. A disk a failed test left
 * wrapped (or that ktest_volume_drop kept because it was still in use)
 * went on writing through it after the next test wrapped another, smaller
 * disk: its sector numbers indexed the new disk's bitmap past its end (a
 * heap overrun), its old contents were saved as the new disk's, and the
 * new disk's rewind wrote them onto it. Here: disk A wrapped and marked,
 * left wrapped; disk B (64 sectors) wrapped after it; A written at sector
 * 1000. A's write must land on A only, B's rewind must find nothing of
 * A's, and wrapping a disk twice is refused.
 *
 * And the wrapper is never freed under a disk still registered (review
 * r1): a flusher write may already have found it. powercut_detach
 * refuses that, loudly, and keeps the wrapper.
 */
#include "test/ktest.h"
#include "test/ktest_disk.h"
#include "block/block.h"
#include "lib/errno.h"
#include "lib/string.h"

static struct block_device *disk_a, *disk_b;

/* Unwrapped and freed whatever the checks said (the disks were never
 * registered: nothing else holds them). */
static void drop_disks(void *unused)
{
    (void)unused;
    struct block_device **disks[] = { &disk_a, &disk_b };
    for (size_t i = 0; i < 2; i++) {
        if (*disks[i] == NULL)
            continue;
        powercut_detach(*disks[i]);
        ramdisk_destroy(*disks[i]);
        *disks[i] = NULL;
    }
}

KTEST(powercut_keeps_each_disks_state_apart)
{
    static uint8_t data[512], back[512];
    disk_a = ramdisk_create("ktpcA", 2048);
    disk_b = ramdisk_create("ktpcB", 64);
    KCHECK(ktest_at_end(drop_disks, NULL));
    KCHECK(disk_a != NULL && disk_b != NULL);

    KCHECK_EQ(powercut_attach(disk_a), 0);
    KCHECK_EQ(powercut_attach(disk_a), -EBUSY);     /* one wrapper per disk */
    KCHECK(powercut_attached(disk_a));
    powercut_mark();                                /* A's sectors saved from now on */
    KCHECK_EQ(powercut_attach(disk_b), 0);          /* A stays wrapped, as if leaked */

    memset(data, 0xA5, sizeof data);
    KCHECK_EQ(disk_a->ops->write(disk_a, 1000, 1, data), 0);
    KCHECK_EQ(disk_a->ops->read(disk_a, 1000, 1, back), 0);
    KCHECK(memcmp(back, data, sizeof back) == 0);
    /* B (the disk the calls act on now) saved nothing: its rewind puts
     * nothing of A's on it. */
    KCHECK_EQ(powercut_rewind(), 0);
    KCHECK_EQ(disk_b->ops->read(disk_b, 0, 1, back), 0);
    static const uint8_t zero[512];
    KCHECK(memcmp(back, zero, sizeof back) == 0);
    KCHECK_EQ(powercut_requests(), 0);              /* B's count, not A's */

    /* A's own state still works: its write was counted and saved. */
    powercut_detach(disk_b);
    KCHECK(!powercut_attached(disk_b));
    KCHECK_EQ(powercut_rewind(), -ENODEV);          /* nothing wrapped last now */
    powercut_detach(disk_a);
    KCHECK(!powercut_attached(disk_a));
    KCHECK_EQ(disk_a->ops->read(disk_a, 1000, 1, back), 0);
    KCHECK(memcmp(back, data, sizeof back) == 0);   /* the write stayed (no rewind) */
}

/* The rewind of a disk wrapped on its own still puts it back. */
KTEST(powercut_rewind_puts_one_disk_back)
{
    static uint8_t data[512], back[512];
    disk_a = ramdisk_create("ktpcA", 256);
    KCHECK(ktest_at_end(drop_disks, NULL));
    KCHECK(disk_a != NULL);
    KCHECK_EQ(powercut_attach(disk_a), 0);
    powercut_mark();
    memset(data, 0x5A, sizeof data);
    KCHECK_EQ(disk_a->ops->write(disk_a, 200, 1, data), 0);
    KCHECK_EQ(powercut_requests(), 1);
    KCHECK_EQ(powercut_rewind(), 0);
    KCHECK_EQ(disk_a->ops->read(disk_a, 200, 1, back), 0);
    static const uint8_t zero[512];
    KCHECK(memcmp(back, zero, sizeof back) == 0);
}

/* A registered disk can't be unwrapped (its wrapper stays, working);
 * once unregistered, it can. */
static void unregister_a(void *unused)
{
    (void)unused;
    if (disk_a != NULL && block_registered(disk_a))
        block_unregister(disk_a);
}

KTEST(powercut_detach_refuses_a_disk_still_registered)
{
    static uint8_t data[512], back[512];
    disk_a = ramdisk_create("ktpcR", 256);
    KCHECK(ktest_at_end(drop_disks, NULL));
    KCHECK(ktest_at_end(unregister_a, NULL));      /* runs first */
    KCHECK(disk_a != NULL);
    disk_a->ejected = true;
    KCHECK_EQ(block_register(disk_a), 0);
    KCHECK(block_registered(disk_a));
    KCHECK_EQ(powercut_attach(disk_a), 0);
    KCHECK_EQ(powercut_detach(disk_a), -EBUSY);
    KCHECK(powercut_attached(disk_a));              /* kept, and still works */
    memset(data, 0x3C, sizeof data);
    KCHECK_EQ(disk_a->ops->write(disk_a, 10, 1, data), 0);
    KCHECK_EQ(powercut_requests(), 1);
    KCHECK_EQ(block_unregister(disk_a), 0);
    KCHECK(!block_registered(disk_a));
    KCHECK_EQ(powercut_detach(disk_a), 0);
    KCHECK(!powercut_attached(disk_a));
    KCHECK_EQ(disk_a->ops->read(disk_a, 10, 1, back), 0);
    KCHECK(memcmp(back, data, sizeof back) == 0);
}
