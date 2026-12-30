/* nvme.h - NVMe SSDs. See nvme.c. */
#ifndef DRIVERS_NVME_H
#define DRIVERS_NVME_H

#include <stddef.h>
#include <stdint.h>

/* Find NVMe controllers, set up namespace 1 of each as a block device
 * "nvmeN" (read-only unless the boot option "nvme=rw"), and read its
 * partitions. Returns how many disks were set up. */
size_t nvme_init(void);

/*
 * For the System Monitor (SYS_HWINFO) and the watchdog: disk `index` (0,
 * 1, ... in the order they were set up): identity from Identify, and its
 * health from the SMART / Health log page (0x02) and the newest Error
 * Information entry (0x01) - both read-only admin commands, read by the
 * disk's own health thread at most once a second (K1049). This never
 * waits for the disk: it copies the last reading, and when that is older
 * than a second asks for a new one and waits for it at most `wait_ms`
 * (0: not at all - the watchdog). health_ms says when the copy was read
 * (0: never yet); health_status is 0, an NVMe status, or -ETIMEDOUT
 * (not answered: the next query waits five minutes, and no reset is
 * made for it), -EIO (dead), -ENOMEM. -ENODEV past the last disk. With
 * wait_ms > 0 it may sleep, never longer than that.
 */
struct hwinfo_nvme;
#define NVME_DESCRIBE_WAIT_MS 2000          /* SYS_HWINFO's wait at most   */
int nvme_describe(size_t index, struct hwinfo_nvme *out, uint32_t wait_ms);

/* The SMART / Health page (512 bytes) into `out`'s health fields. Pure,
 * for the kernel tests and the host fuzzer. */
void nvme_parse_smart(const uint8_t page[512], struct hwinfo_nvme *out);

/* ---- what Identify says (pure: kernel tests, tools/fuzz/storage) ------ */

#include <stdbool.h>

#define NVME_MAX_TRANSFER     (128u * 1024)  /* the driver's bounce buffer */
#define NVME_POWER_STATES_MAX 32
#define NVME_APST_ENTRIES     32

/* One power state descriptor (Identify Controller, bytes 2048 + 32 i). */
struct nvme_power_state {
    uint16_t max_power;             /* units of 0.01 W, or 0.0001 W (scale) */
    bool     max_power_scale;
    bool     non_operational;       /* NOPS: no commands are run in it     */
    uint32_t entry_latency_us, exit_latency_us;
};

struct nvme_controller_id {
    uint16_t vendor, subsystem_vendor;
    char     serial[21], model[41], firmware[9];    /* printable, trimmed  */
    uint32_t max_transfer;          /* bytes per command: MDTS, at most the
                                       driver's 128 KiB                    */
    uint16_t warning_temp_k, critical_temp_k;       /* 0: not reported     */
    bool     apst;                  /* autonomous power state transitions  */
    uint32_t power_states;          /* 1..32 descriptors below             */
    struct nvme_power_state states[NVME_POWER_STATES_MAX];
};

/* Identify Controller (CNS 1, 4096 bytes, the device's choice in every
 * byte) into `out`, every field bounded. */
void nvme_parse_identify_controller(const uint8_t page[4096], struct nvme_controller_id *out);

struct nvme_namespace_id {
    uint64_t    blocks;             /* at most 2^52                        */
    uint32_t    block_shift;        /* 9..12                               */
    uint32_t    metadata_bytes;
    const char *why;                /* -ENODEV: the reason                */
};

/* Identify Namespace (CNS 0): its size and block format. 0, or -ENODEV
 * with `why` for a namespace the driver does not use (metadata with each
 * block, blocks not 512-4096 bytes, a format it doesn't list, size 0 or
 * past 2^52 blocks). */
int nvme_parse_identify_namespace(const uint8_t page[4096], struct nvme_namespace_id *out);

/* The APST table the driver gives a controller (nvme.c, POWER): from
 * each state, to the deepest non-operational state below it with entry +
 * exit latency at most `max_latency_us`, after 50 times that latency idle
 * (100 ms at least). Returns how many entries have a target (0: APST is
 * not used). */
uint32_t nvme_apst_table(const struct nvme_controller_id *c, uint32_t max_latency_us,
                         uint64_t table[NVME_APST_ENTRIES]);

/* ---- for the kernel tests (the first disk only) ----------------------- */

#include <stdint.h>
#include <stdbool.h>

struct nvme_interrupt_info {
    bool     present;               /* there is an NVMe disk               */
    int      mode;                  /* enum pci_msi_mode                   */
    unsigned vectors;
    bool     admin_irq, io_irq;     /* the queues wait for interrupts      */
    uint64_t admin_interrupts, io_interrupts;
    uint64_t commands;              /* sent since boot                     */
    uint64_t sleeps;                /* waits that slept (polled: 1 ms each;
                                       interrupts: until one came)         */
};
void nvme_test_interrupt_info(struct nvme_interrupt_info *out);

/* Switch the first disk's interrupts off and set them up again, the way
 * the boot did - with the proof's interrupt "lost" if `lose_proof`, so
 * the disk must fall back to polling. 0, or -ENODEV (no disk). */
int nvme_test_redo_interrupts(bool lose_proof);

/* The first disk's interrupts as pci_msi keeps them (NULL: no disk), and
 * its block device (to read past the block cache). */
struct pci_msi;
struct block_device;
struct pci_msi *nvme_test_msi(void);
struct block_device *nvme_test_block_device(void);

/*
 * Pretend hardware (nvme_test.c): a controller whose registers are `size`
 * bytes of RAM at `regs` (at least 0x2000), answered by a thread of the
 * test that plays the SSD. No PCI device (DMA addresses are physical), no
 * interrupts (polled), command time limit `timeout_ms` instead of 30 s /
 * 60 s; set up exactly as setup() does a real one (enable, Identify,
 * queues, APST), but not registered as a block device. NULL if setting up
 * failed. nvme_test_fake_stop switches it off and frees everything, what
 * resets kept included (pretend hardware never writes it).
 */
struct nvme;
struct nvme_fake_state {
    bool     dead;
    uint32_t resets;
    uint32_t kept_allocations;      /* memory kept by resets (6 each)      */
    bool     apst_on;
    uint64_t apst[NVME_APST_ENTRIES];
    uint64_t health_queries;        /* GET LOG PAGE commands sent          */
    uint32_t health_lost;           /* health pages left to the controller */
};
struct nvme *nvme_test_fake_start(volatile uint8_t *regs, size_t size, uint32_t timeout_ms);
struct block_device *nvme_test_fake_device(struct nvme *n);     /* its block ops */
void nvme_test_fake_state(struct nvme *n, struct nvme_fake_state *out);
void nvme_test_fake_stop(struct nvme *n);
/* List the pretend disk for nvme_describe (and so the watchdog) just
 * after the real disks (in place of one a failed test left), or take it
 * off: its index, or -EBUSY (it was not listed). nvme_test_fake_stop
 * takes it off. */
int  nvme_test_fake_list(struct nvme *n, bool on);
/* Its health query's limit, and the pause after one not answered (the
 * pause starts again from now). */
void nvme_test_fake_health_limits(struct nvme *n, uint32_t timeout_ms, uint32_t backoff_ms);
/* The health thread pauses `pause_ms` between deciding to read and taking
 * the disk's lock (0: no pause), so a test can shut the disk down there. */
void nvme_test_fake_health_pause(struct nvme *n, uint32_t pause_ms);
/* What the IOMMU does when it stops the device (K1050). */
void nvme_test_fake_iommu_stop(struct nvme *n);
/* nvme_shutdown on it: its lock stays taken, so afterwards only
 * nvme_describe and nvme_test_fake_stop may be used on it. */
int  nvme_test_fake_shutdown(struct nvme *n);

#endif
