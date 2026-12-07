/*
 * driver_list_test.c - the drivers' list (driver_list.h): what a driver
 * reports turns into the right state, device names come and go in order,
 * and SYS_HWINFO HWINFO_DRIVERS gives what this machine's drivers did.
 * The bookkeeping tests use the RTL8168 entry (QEMU has no such card) and
 * put it back as it was.
 */
#include "test/ktest.h"
#include "drivers/driver_list.h"
#include "proc/syscall_hwinfo.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/kprintf.h"
#include "lib/errno.h"

#define SPARE DRIVER_RTL8168

KTEST(driver_list_states_follow_what_the_driver_reports)
{
    struct hwinfo_driver e;
    driver_list_test_reset(SPARE);
    driver_list_entry(SPARE, &e);
    KCHECK_STR_EQ(e.name, "rtl8168");
    KCHECK_EQ(e.kind, HWINFO_DRIVER_NETWORK);
    KCHECK_EQ(e.state, HWINFO_DRIVER_UNUSED);

    driver_fail(SPARE, "00:1c.0", "the link never came up");
    driver_list_entry(SPARE, &e);
    KCHECK_EQ(e.state, HWINFO_DRIVER_FAILED);
    KCHECK_EQ(e.failures, 1u);
    KCHECK_STR_EQ(e.message, "00:1c.0: the link never came up");

    /* A second card that works: running, the failure still told. */
    driver_attach(SPARE, "00:1d.0");
    driver_list_entry(SPARE, &e);
    KCHECK_EQ(e.state, HWINFO_DRIVER_RUNNING);
    KCHECK_EQ(e.devices, 1u);
    KCHECK_STR_EQ(e.device[0], "00:1d.0");
    KCHECK(e.since_ms != 0);
    KCHECK_EQ(e.failures, 1u);

    driver_detach(SPARE, "00:1d.0");
    driver_list_entry(SPARE, &e);
    KCHECK_EQ(e.state, HWINFO_DRIVER_FAILED);
    KCHECK_EQ(e.devices, 0u);

    driver_list_test_reset(SPARE);
    driver_off(SPARE, "rtl=off on the command line");
    driver_list_entry(SPARE, &e);
    KCHECK_EQ(e.state, HWINFO_DRIVER_OFF);
    KCHECK_STR_EQ(e.message, "rtl=off on the command line");
    driver_list_test_reset(SPARE);
}

KTEST(driver_list_keeps_device_names_in_order_as_they_come_and_go)
{
    struct hwinfo_driver e;
    driver_list_test_reset(SPARE);
    char name[16];
    for (int i = 0; i < 10; i++) {                  /* more than it keeps by name */
        ksnprintf(name, sizeof name, "dev%d", i);
        driver_attach(SPARE, name);
    }
    driver_list_entry(SPARE, &e);
    KCHECK_EQ(e.devices, 10u);
    KCHECK_STR_EQ(e.device[0], "dev0");
    KCHECK_STR_EQ(e.device[3], "dev3");
    driver_detach(SPARE, "dev1");                   /* one in the middle */
    driver_detach(SPARE, "dev9");                   /* one not kept by name */
    driver_list_entry(SPARE, &e);
    KCHECK_EQ(e.devices, 8u);
    KCHECK_STR_EQ(e.device[0], "dev0");
    KCHECK_STR_EQ(e.device[1], "dev2");
    KCHECK_STR_EQ(e.device[3], "dev4");
    /* A long name is cut, never overflows. */
    driver_list_test_reset(SPARE);
    driver_attach(SPARE, "a-very-long-device-name-that-does-not-fit");
    driver_list_entry(SPARE, &e);
    KCHECK_EQ(strlen(e.device[0]), sizeof e.device[0] - 1);
    driver_detach(SPARE, "nothing-by-that-name");   /* still counted down */
    driver_list_entry(SPARE, &e);
    KCHECK_EQ(e.devices, 0u);
    driver_detach(SPARE, "again");                  /* never below zero */
    driver_list_entry(SPARE, &e);
    KCHECK_EQ(e.devices, 0u);
    KCHECK_EQ(driver_named("rtl8168"), DRIVER_RTL8168);
    KCHECK_EQ(driver_named("no-such-driver"), DRIVER_COUNT);
    driver_list_test_reset(SPARE);
}

static const struct hwinfo_driver *find(const struct hwinfo_drivers *all, const char *name)
{
    for (uint32_t i = 0; i < all->count; i++)
        if (strcmp(all->drivers[i].name, name) == 0)
            return &all->drivers[i];
    return NULL;
}

KTEST(hwinfo_drivers_tells_what_this_machines_drivers_did)
{
    struct hwinfo_drivers *all = kzalloc(sizeof *all);
    KCHECK(all != NULL);
    if (all == NULL)
        return;
    KCHECK_EQ(hwinfo_fill(HWINFO_DRIVERS, 0, false, all), 0);
    KCHECK_EQ(all->count, (uint32_t)DRIVER_COUNT);
    /* The test machine: a serial port, ACPI, a SATA disk with FAT32 on it. */
    const struct hwinfo_driver *d = find(all, "serial");
    KCHECK(d != NULL && d->state == HWINFO_DRIVER_RUNNING);
    d = find(all, "acpi");
    KCHECK(d != NULL && d->state == HWINFO_DRIVER_RUNNING);
    d = find(all, "ahci");
    KCHECK(d != NULL && d->state == HWINFO_DRIVER_RUNNING && d->devices >= 1);
    KCHECK(d->device[0][2] == ':' && d->device[0][5] == '.');      /* "00:1f.2" */
    d = find(all, "fat32");
    KCHECK(d != NULL && d->state == HWINFO_DRIVER_RUNNING);
    bool disk = false;
    for (size_t i = 0; i < d->devices && i < HWINFO_DRIVER_DEVICES_MAX; i++)
        disk |= strcmp(d->device[i], "/disk") == 0;
    KCHECK(disk);
    /* Every entry names itself and says what it is for. */
    for (uint32_t i = 0; i < all->count; i++) {
        KCHECK(all->drivers[i].name[0] != '\0');
        KCHECK(all->drivers[i].what[0] != '\0');
        KCHECK(all->drivers[i].kind >= HWINFO_DRIVER_STORAGE &&
               all->drivers[i].kind <= HWINFO_DRIVER_FILE_SYSTEM);
    }
    kfree(all);
    /* The system call takes only user memory. */
    struct hwinfo_header h;
    KCHECK_EQ(sys_hwinfo(HWINFO_DRIVERS, (uint64_t)(uintptr_t)&h, sizeof h, 0, 0), -EFAULT);
}
