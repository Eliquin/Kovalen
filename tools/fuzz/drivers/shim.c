/*
 * shim.c - the little of "the kernel" the driver fuzzers' code calls
 * (tools/fuzz/drivers/fuzz.mk): a clock that moves on its own, sleeping as
 * moving the clock, DMA memory as page-aligned heap memory (its "physical
 * address" is its address), the Wi-Fi log and the station layer's driver
 * hooks as no-ops (or prints with FUZZ_VERBOSE), the PCI and MSI calls of
 * the Wi-Fi transport as a device without MSI, and the parts of the Wi-Fi
 * driver the fuzzers don't build (the restart, in iwl_pcie.c) refusing.
 *
 * Nothing here decides anything a parser checks: every value the code
 * under test reads from "the device" comes from the fuzzer's input.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include "drivers/net/iwl/iwl.h"
#include "drivers/pci.h"
#include "drivers/pci_msi.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "mm/dma.h"
#include "net/wifi/wifi_log.h"
#include "lib/errno.h"

static bool verbose(void)
{
    static int cached = -1;
    if (cached < 0)
        cached = getenv("FUZZ_VERBOSE") != NULL;
    return cached;
}

/* ------------------------------------------------------------ the clock -- */

static uint64_t clock_ms = 1000;

uint64_t timer_uptime_ms(void)   { return clock_ms++; }
uint64_t timer_ticks(void)       { return clock_ms++; }
uint64_t timer_deadline_ms(uint64_t ms) { return clock_ms + ms; }
void     thread_sleep_ms(uint64_t ms)   { clock_ms += ms ? ms : 1; }

/* ------------------------------------------------------------ DMA memory -- */

void *dma_alloc_coherent(const struct pci_device *dev, size_t bytes, unsigned flags,
                         phys_addr_t *phys)
{
    (void)dev; (void)flags;
    size_t size = (bytes + 4095) & ~(size_t)4095;
    void *p = aligned_alloc(4096, size ? size : 4096);
    if (p == NULL)
        return NULL;
    memset(p, 0, size ? size : 4096);
    *phys = (phys_addr_t)(uintptr_t)p;
    return p;
}

void dma_free_coherent(void *virt, size_t bytes)
{
    (void)bytes;
    free(virt);
}

/* ------------------------------------------------------- PCI and MSI -- */

uint16_t pci_read16(const struct pci_device *d, uint8_t offset) { (void)d; (void)offset; return 0; }
void pci_write16(const struct pci_device *d, uint8_t offset, uint16_t value)
{
    (void)d; (void)offset; (void)value;
}

int pci_msi_enable(struct pci_msi *m, const struct pci_device *d,
                   const struct pci_msi_request *r, const char **why)
{
    (void)m; (void)d; (void)r;
    *why = "no MSI in the fuzzer";
    return -ENODEV;
}
void pci_msi_disable(struct pci_msi *m) { (void)m; }
uint64_t pci_msi_count(const struct pci_msi *m, unsigned index) { (void)m; (void)index; return 0; }
void pci_msi_describe(const struct pci_msi *m, char *out, size_t size)
{
    (void)m;
    snprintf(out, size, "nothing");
}
void pci_msi_explain(const struct pci_msi *m, char *out, size_t size)
{
    (void)m;
    snprintf(out, size, "nothing");     /* no device to read back here */
}

bool netdev_wait_reg32(volatile void *reg, uint32_t mask, uint32_t value, uint32_t timeout_ms)
{
    (void)timeout_ms;
    return (*(volatile uint32_t *)reg & mask) == value;
}

/* ------------------------------------------------------ the Wi-Fi log -- */

void wifi_log(enum klog_level level, const char *format, ...)
{
    if (!verbose())
        return;
    va_list a;
    va_start(a, format);
    fprintf(stderr, "[wifi %d] ", (int)level);
    vfprintf(stderr, format, a);
    fputc('\n', stderr);
    va_end(a);
}

void wifi_trace(const char *format, ...)
{
    if (!verbose())
        return;
    va_list a;
    va_start(a, format);
    fprintf(stderr, "[wifi] ");
    vfprintf(stderr, format, a);
    fputc('\n', stderr);
    va_end(a);
}

/* -------------------------------------- the station layer's driver hooks -- */

uint64_t fuzz_frames_delivered;

void wifi_hw_rx(struct wifi_hw *hw, const uint8_t *frame, size_t length, int signal_dbm,
                unsigned channel)
{
    (void)hw; (void)signal_dbm; (void)channel;
    /* Touch every byte: a frame pointer or length that is wrong shows here. */
    uint8_t sum = 0;
    for (size_t i = 0; i < length; i++)
        sum ^= frame[i];
    fuzz_frames_delivered += sum | 1;
}
void wifi_hw_scan_done(struct wifi_hw *hw, bool aborted) { (void)hw; (void)aborted; }
void wifi_hw_lost(struct wifi_hw *hw) { (void)hw; }
void wifi_hw_set_mac(struct wifi_hw *hw, const uint8_t mac[6]) { (void)hw; (void)mac; }
void wifi_hw_kick(struct wifi_hw *hw) { (void)hw; }
void wifi_hw_radio_switch(struct wifi_hw *hw, bool off) { (void)hw; (void)off; }
void wifi_hw_status(struct wifi_hw *hw, bool problem, bool firmware_missing,
                    const char *format, ...)
{
    (void)hw; (void)problem; (void)firmware_missing; (void)format;
}

/* ----------------------------- the Wi-Fi driver's parts not built here -- */

int  iwl_start_device(struct iwl *d) { (void)d; return -EIO; }
bool iwl_stop_device(struct iwl *d) { (void)d; return true; }
int  iwl_restart_device(struct iwl *d) { d->fw_error = false; return -EIO; }
void iwl_restart_log_clear(struct iwl_restart_log *log) { memset(log, 0, sizeof *log); }
