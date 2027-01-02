/*
 * fuzz_usb.c - fuzz what the USB drivers read from a device: the
 * configuration descriptor (drivers/usb/xhci.c, parse_configuration) and
 * the SCSI replies of a USB disk (drivers/usb/msc.c).
 *
 * A device on the bus describes itself, and a malicious one (PLAN threat
 * 2: a stick that is not what it says) may lie about every length, count
 * and endpoint. Input format:
 *
 *   u16 length, a configuration descriptor (what xhci.c parses), then a
 *   script of SCSI replies, one per command msc.c sends:
 *   u8 outcome (0 passed, 1 failed, 2 transport error, 3 unplugged),
 *   u16 length, that many bytes of reply data.
 *
 * xhci.c and msc.c are compiled here in full (#include), so their static
 * functions can be called; the hardware they would touch is never
 * reached - only the parsers and the disk logic run. Checked: endpoints
 * found must have context indexes the controller allows (2-31: never the
 * slot or endpoint 0), and a disk's size must not overflow.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "shim.h"
#include "lib/panic.h"

/* ---- stubs for what xhci.c and msc.c reference but never reach here -- */
#include "drivers/pci.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "mm/dma.h"
#include "input/input.h"

const struct pci_device *pci_find_class(uint8_t c, uint8_t s, uint8_t p, size_t n)
{
    (void)c; (void)s; (void)p; (void)n;
    return NULL;
}
void pci_enable(const struct pci_device *d, bool bus_master) { (void)d; (void)bus_master; }
void *vmm_map_physical(phys_addr_t p, size_t size, unsigned flags)
{
    (void)p; (void)size; (void)flags;
    return NULL;
}
void vmm_unmap_physical(void *virt, size_t size) { (void)virt; (void)size; }
/* (xhci_start_fake, for the kernel tests, sets up a controller: never here) */
void *dma_alloc_coherent(const struct pci_device *dev, size_t bytes, unsigned flags,
                         dma_addr_t *device_address)
{
    (void)dev; (void)bytes; (void)flags;
    *device_address = 0;
    return NULL;
}
void dma_free_coherent(void *virt, size_t bytes) { (void)virt; (void)bytes; }
phys_addr_t pmm_alloc_page_zeroed(void) { return 0; }
void pmm_free_page(phys_addr_t p) { (void)p; }
static uint64_t ticks;
uint64_t timer_ticks(void) { return ticks; }
uint64_t timer_deadline_ms(uint64_t ms) { return ticks + ms; }
void thread_sleep_ms(uint64_t ms) { ticks += ms; }
struct thread *thread_create(const char *name, int (*fn)(void *), void *arg)
{
    (void)name; (void)fn; (void)arg;
    return NULL;
}
void thread_detach(struct thread *t) { (void)t; }
/* The controller's wake-up (xhci_defaults): one thread, no interrupts. */
#include "sync/semaphore.h"
void semaphore_init(struct semaphore *s, uint64_t count, const char *name)
{
    (void)name;
    s->count = count;
}
/* No IOMMU here (K1050): nothing ever stops the controller. */
#include "drivers/iommu/iommu.h"
#include "lib/errno.h"
int iommu_on_stop(const struct pci_device *dev, iommu_stop_fn fn, void *context)
{
    (void)dev; (void)fn; (void)context;
    return -ENODEV;                                     /* not guarded */
}
void iommu_report_stop(int driver, const struct pci_device *pci, const char *name,
                       enum iommu_stop_reason why)
{
    (void)driver; (void)pci; (void)name; (void)why;
}
void input_devices_add(uint32_t devices) { (void)devices; }
void input_report_key(uint16_t key, bool pressed) { (void)key; (void)pressed; }
void input_report_motion(int32_t dx, int32_t dy, int32_t wheel, int32_t hwheel,
                         uint32_t buttons)
{
    (void)dx; (void)dy; (void)wheel; (void)hwheel; (void)buttons;
}
static bool usbdisk_rw;
bool boot_cmdline_has(const char *word)
{
    return usbdisk_rw && strcmp(word, "usbdisk=rw") == 0;
}
/* A disk that goes away and comes back (msc.c, K710): its waits, the
 * cache's sample and the device list are reached only through the fake
 * transport's -ENODEV here; the waits pass the time they would sleep. */
#include "sched/wait.h"
#include "lib/errno.h"
void wait_queue_init(struct wait_queue *queue, const char *name) { (void)queue; (void)name; }
int wait_queue_wait(struct wait_queue *queue, struct spinlock *lock, uint64_t deadline)
{
    (void)queue; (void)lock;
    if (deadline != WAIT_FOREVER && deadline > ticks)
        ticks = deadline;
    return -ETIMEDOUT;
}
size_t wait_queue_wake_all(struct wait_queue *queue) { (void)queue; return 0; }
size_t block_sample_clean(struct block_device *disk, struct block_sample *out, size_t max)
{
    (void)disk; (void)out; (void)max;
    return 0;
}
bool block_has_unwritten(struct block_device *disk) { (void)disk; return false; }
bool block_in_use(struct block_device *dev) { (void)dev; return false; }
bool block_shutting_down(void) { return false; }
void block_mark_lost(struct block_device *dev, uint64_t blocks) { (void)dev; (void)blocks; }
void block_changed(void) {}
struct block_device *block_get(const char *name) { (void)name; return NULL; }
void block_put(struct block_device *dev) { (void)dev; }
void storage_hotplug(void) {}
int storage_forget(struct block_device *disk) { (void)disk; return 0; }
bool block_exists(const char *name) { (void)name; return false; }
int block_register(struct block_device *dev) { (void)dev; return 0; }
int block_scan_partitions(struct block_device *disk) { (void)disk; return 0; }
void block_log_partitions(struct block_device *disk) { (void)disk; }
/* The driver's write check (block.c): fuzzed sticks are never the boot
 * stick, so only a writable disk may be written. */
bool block_driver_may_write(const struct block_device *disk, uint64_t lba, size_t count)
{
    (void)lba; (void)count;
    return !disk->read_only;
}
size_t ksnprintf(char *out, size_t size, const char *format, ...);
/* Reached only from the controller's thread, the kernel tests' pretend
 * controller and the benchmarks (xhci.c's non-static functions keep them
 * linked), never from the parsers fuzzed here. */
#include "sync/semaphore.h"
#include "sync/spinlock.h"
#include "drivers/usb/hid.h"
int semaphore_down_timeout(struct semaphore *s, uint64_t ms) { (void)s; ticks += ms; return -1; }
/* Waking the controller's thread (a camera restart, K715): one thread here. */
void semaphore_up(struct semaphore *s) { (void)s; }
bool semaphore_trydown(struct semaphore *s) { (void)s; return false; }
uint64_t timer_uptime_ns(void) { return ticks * 1000000; }
void spin_lock_contended(struct spinlock *lock) { (void)lock; abort(); }   /* one thread: never contended */
bool spin_tickets = true;          /* the kernel's choice of lock kind (sync/spinlock.c) */
void preempt_count_underflow(void) { abort(); }
void sched_preempt(void) {}
void hid_boot_keyboard(struct hid_layout *out) { memset(out, 0, sizeof *out); }
void hid_decode(const struct hid_layout *layout, struct hid_state *state,
                const uint8_t *report, size_t length)
{
    (void)layout; (void)state; (void)report; (void)length;
}
void hid_tick(struct hid_state *state) { (void)state; }
void hid_boot_mouse(struct hid_layout *out) { memset(out, 0, sizeof *out); }
/* No report descriptor is believed here: the HID parser has its own
 * fuzzer (fuzz_hid.c); the boot layout is used instead. */
bool hid_parse(const uint8_t *descriptor, size_t length, struct hid_layout *out)
{
    (void)descriptor; (void)length; memset(out, 0, sizeof *out);
    return false;
}
uint64_t timer_ticks_to_ms(uint64_t t) { return t; }   /* a tick is 1 ms here */
void block_will_wait(void) {}                           /* no flusher to hand on */
void hid_release_all(struct hid_state *state) { (void)state; }
/* A camera (uvc.c) is started from the controller's thread only, never
 * from the parsers fuzzed here; its descriptors have their own fuzzer
 * (tools/fuzz/drivers/fuzz_uvc.c). */
#include "drivers/usb/usb_video.h"
struct uvc_camera *uvc_attach(struct usbv *v, uint8_t *config, size_t length, uint8_t speed,
                              uint16_t vendor, uint16_t product, uint8_t port)
{
    (void)v; (void)config; (void)length; (void)speed; (void)vendor; (void)product; (void)port;
    return NULL;
}
void uvc_detach(struct uvc_camera *camera, bool broken) { (void)camera; (void)broken; }
bool uvc_has_video(const uint8_t *config, size_t length)
{
    (void)config; (void)length;
    return false;
}

#include "drivers/usb/xhci.c"
#include "drivers/usb/msc.c"

/* ------------------------------------------------- the fake transport -- */

static const uint8_t *script;
static size_t script_left;
static unsigned commands;

static int fake_command(void *context, const uint8_t *cdb, uint8_t cdb_length, bool in,
                        void *data, uint32_t length, uint32_t *actual)
{
    (void)context; (void)cdb; (void)cdb_length;
    *actual = 0;
    if (++commands > 2000)
        panic("more than 2000 SCSI commands for one disk: a retry loop without end?");
    if (script_left < 3)
        return -ENODEV;                 /* the script ran out: unplugged */
    uint8_t outcome = script[0];
    size_t n = (size_t)script[1] | (size_t)script[2] << 8;
    script += 3;
    script_left -= 3;
    if (n > script_left)
        n = script_left;
    if (in && data != NULL) {
        /* A device may send less than asked, never more: the transport
         * (xhci.c's bulk) caps it at the buffer's length. */
        size_t copy = n < length ? n : length;
        memcpy(data, script, copy);
        *actual = (uint32_t)copy;
    } else if (!in) {
        *actual = length;
    }
    script += n;
    script_left -= n;
    switch (outcome & 3) {
    case 0:  return 0;
    case 1:  return 1;
    case 2:  return -EIO;
    default: return -ENODEV;
    }
}

static void check_endpoints(const struct usb_device *d)
{
    for (size_t i = 0; i < d->hid_count; i++) {
        uint8_t dci = d->hid[i].dci;
        if (dci < 2 || dci > 31)
            panic("HID endpoint with device context index %u", dci);
        /* One context, one endpoint: never set up twice. */
        for (size_t j = 0; j < i; j++)
            if (d->hid[j].dci == dci)
                panic("two HID interfaces share context index %u", dci);
        if (d->msc && (d->bulk_in.dci == dci || d->bulk_out.dci == dci))
            panic("a HID and a bulk endpoint share context index %u", dci);
    }
    if (d->hid_count > MAX_HID)
        panic("too many HID interfaces");
    if (d->msc) {
        if (d->bulk_in.dci < 2 || d->bulk_in.dci > 31 || d->bulk_out.dci < 2 ||
            d->bulk_out.dci > 31 || d->bulk_in.dci == d->bulk_out.dci)
            panic("bulk endpoints with context indexes %u / %u", d->bulk_in.dci,
                  d->bulk_out.dci);
        if (!(d->bulk_in.address & 0x80) || (d->bulk_out.address & 0x80))
            panic("bulk endpoints in the wrong direction");
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 2)
        return 0;
    size_t length = (size_t)data[0] | (size_t)data[1] << 8;
    if (length > size - 2)
        length = size - 2;
    if (length > PAGE_SIZE)
        length = PAGE_SIZE;             /* xhci.c reads at most a page */

    /* The configuration descriptor, as attach() parses it. */
    uint8_t *config = malloc(length ? length : 1);
    if (config == NULL)
        return 0;
    memcpy(config, data + 2, length);
    static struct usb_device d;
    memset(&d, 0, sizeof d);
    parse_configuration(&d, config, length);
    free(config);
    check_endpoints(&d);

    /* The disk: probe it with the scripted replies, then read and write. */
    script = data + 2 + length;
    script_left = size - 2 - length;
    commands = 0;
    usbdisk_rw = script_left > 0 && (script[0] & 0x80);
    bool gone = false;
    struct msc_transport t = {
        .command = fake_command, .context = NULL, .max_transfer = MSC_PAGES * PAGE_SIZE,
        .gone = &gone, .vendor = 0x1234, .product = 0x5678,
    };
    /* The input's start read as a string descriptor too: the serial
     * number parser (bounded by bLength, what was asked and its first 0
     * unit) must keep within its buffers whatever it says. */
    xhci_string_serial(data, size < 255 ? size : 255, &t.serial);
    if (t.serial.length > MSC_SERIAL_BYTES || t.serial.length % 2 != 0 ||
        strlen(t.serial.text) >= MSC_SERIAL_MAX)
        panic("a serial number out of bounds");
    struct msc_disk *disk = disk_new();
    if (disk == NULL)
        return 0;
    disk->t = &t;
    if (probe_identity(disk, "fuzz") && register_new(disk, "fuzz")) {
        struct block_device *dev = &disk->dev;
        if (dev->sectors == 0 || dev->sectors / (disk->block_size / SECTOR_SIZE) != disk->blocks)
            panic("the disk's size overflowed: %lu blocks of %u", (unsigned long)disk->blocks,
                  disk->block_size);
        static uint8_t buffer[64 * 1024];
        uint64_t last = dev->sectors - 1;
        uint64_t spots[] = { 0, 1, 7, 8, last, last > 8 ? last - 7 : 0 };
        for (size_t i = 0; i < sizeof spots / sizeof spots[0]; i++) {
            size_t count = i == 0 && dev->sectors >= 128 ? 128 : 1;
            dev->ops->read(dev, spots[i], count, buffer);
            if (!dev->read_only)
                dev->ops->write(dev, spots[i], count, buffer);
            else if (dev->ops->write(dev, spots[i], 1, buffer) != -EROFS)
                panic("a read-only USB disk accepted a write");
        }
        dev->ops->flush(dev);
        list_remove(&disk->node);       /* register_new put it on the list */
    }
    disk_free(disk);
    return 0;
}
