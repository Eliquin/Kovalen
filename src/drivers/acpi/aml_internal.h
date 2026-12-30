/*
 * aml_internal.h - what the ACPICA glue files share (acpi_os.c, aml.c,
 * ec.c, events.c). Not for the rest of the kernel: that uses aml.h.
 */
#ifndef DRIVERS_ACPI_AML_INTERNAL_H
#define DRIVERS_ACPI_AML_INTERNAL_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "acpi.h"
#include "drivers/acpi/aml.h"

/* ---- safety bounds (aml.h explains them) ------------------------------ */

/* A While loop in AML gives up after this many seconds (ACPICA's
 * AcpiGbl_MaxLoopIterations is a time in seconds, despite its name). */
#define AML_LOOP_LIMIT_S        5
/* A wait AML asks to last "forever" (0xFFFF: an Acquire, a Wait, a
 * Serialized method, the Global Lock) gives up after this long, with
 * AE_TIME. ACPICA's own locks are never cut (acpi_os.c, K1053). */
#define AML_FOREVER_LIMIT_MS    30000
/* Error lines from ACPICA written to the kernel log; after that they are
 * only counted (a firmware bug in a GPE method could repeat forever). */
#define AML_LOG_LINES_MAX       200

/* ---- the OS layer (acpi_os.c) ----------------------------------------- */

/* Counted by acpi_os.c from ACPICA's own messages, and by the glue. */
struct aml_counters {
    uint64_t errors;            /* "ACPI Error", "ACPI Exception", BIOS errors */
    uint64_t warnings;
    uint64_t sci;               /* SCI interrupts that were ACPI's            */
    uint64_t gpes;              /* GPE events dispatched                      */
    uint64_t notifies;
    uint64_t deferred_dropped;  /* work that found its queue full             */
    uint64_t waits_cut;         /* "forever" waits AML asked for, cut          */
    uint64_t internal_waits_long; /* waits on ACPICA's own locks past the limit
                                   * (never cut: a warning, K1053)            */
    uint64_t ports_emulated;    /* AML's 0xCF8-0xCFF / 0x70-0x71 accesses done
                                 * whole under the kernel's locks (K1056)   */
    uint64_t ports_refused;     /* ...ones the pair could not have meant     */
    uint64_t ports_nmi_mask_dropped; /* CMOS index writes with bit 7 (the NMI
                                      * mask) set: written without it        */
    uint64_t lines_suppressed;  /* log lines over AML_LOG_LINES_MAX           */
    uint64_t maps_made;         /* AcpiOsMapMemory: new mappings made         */
    uint64_t maps_reused;       /* ...a kept one taken back instead (K281)    */
    uint64_t maps_unmapped;     /* mappings really unmapped (a shootdown each)*/
};
extern struct aml_counters aml_counters;

/* Count an error the glue saw itself (not through AcpiOsPrintf). */
void aml_count_error(void);

/* May the firmware's AML (a SystemMemory region, a register block) reach
 * [pa, pa + length)? Not RAM the kernel hands out, the kernel, the screen
 * or broken RAM (acpi_os.c, "AML KEPT OFF THE KERNEL'S MEMORY"): false,
 * logged the first time (`what` says what asked), counted. */
bool aml_os_memory_allowed(uint64_t pa, uint64_t length, const char *what);
uint64_t aml_os_memory_refused(void);

/* After AcpiInitializeSubsystem, before any AML runs: mark ACPICA's own
 * locks (the interpreter and namespace mutexes, the _OSI mutex, the
 * namespace reader/writer lock), whose "forever" waits are never cut
 * (acpi_os.c, K1053). False if one of them is missing. */
bool aml_os_mark_internal_mutexes(void);
/* Tests: the limit of a "forever" wait AML asks for, in ms (0: the
 * default AML_FOREVER_LIMIT_MS); and whether `m` is one of ACPICA's own
 * locks. */
void aml_os_test_forever_limit(uint32_t ms);
bool aml_os_test_mutex_is_internal(ACPI_MUTEX m);

/* Start the two worker threads behind AcpiOsExecute (one for GPE methods
 * and EC queries, one for notifications). Before AcpiEnableSubsystem. */
bool aml_os_start_workers(void);

/* Tests: AcpiOsWaitEventsComplete called from inside the events worker
 * (as a GPE method that removes a handler would): how long it waited, in
 * ms; -1 if the call could not be queued. */
int64_t aml_os_test_wait_from_worker(void);

/* The SCI's legacy line, once ACPICA installed its handler (-1: none). */
int aml_os_sci_irq(void);

/* ---- the EC (ec.c) ------------------------------------------------------ */

/* Called by the event worker while idle (ec.c polls the EC there, in case
 * its GPE never interrupts). Returns how long the worker may sleep before
 * the next poll: twice a second while the EC's events depend on it,
 * backing off to EC_POLL_MAX_MS while its GPE is seen to work. */
uint32_t aml_ec_poll(void);

/* The EC the ECDT names: its address space handler, before ACPI mode and
 * the objects' _REG (so firmware that reads the EC in _INI can). */
void aml_ec_probe_ecdt(void);
/* The EC device of the namespace (PNP0C09), and the EC's GPE. After
 * AcpiInitializeObjects. */
void aml_ec_probe_namespace(void);
/* "\_SB.PCI0.LPCB.EC0 ports 0x62/0x66 GPE 0x16", or "" without an EC. */
void aml_ec_describe(char *out, size_t size);

/* ---- events (aml.c) --------------------------------------------------- */

void aml_event_record(enum aml_event_kind kind, uint32_t value, const char *path);

/* The event thread, when idle: switch GPEs a storm switched off on again
 * once their pause is over (aml.c, GPE storms). Returns when it must be
 * called next (uptime ms), 0 if no GPE is off. Event thread only. */
uint64_t aml_gpe_poll(uint64_t now_ms);
/* Tests: `events` GPE events for `gpe` at once, as the interrupt would
 * count them, with the first pause `first_backoff_ms` (0: the default);
 * and what the storm logic thinks of `gpe` (true: switched off). */
void aml_gpe_test_storm(uint32_t gpe, uint32_t events, uint64_t first_backoff_ms);
bool aml_gpe_test_state(uint32_t gpe, uint32_t *storms, uint64_t *back_at);
/* Tests: one event for `gpe` through ACPICA's real GPE dispatch (aml.c:
 * the global handler, then AcpiEvGpeDispatch, under the GPE lock); false
 * if the GPE does not exist. And the GPE's hardware enable bit and its
 * mask, as ACPICA reports them. */
bool aml_gpe_test_dispatch(uint32_t gpe);
bool aml_gpe_test_hw(uint32_t gpe, bool *enabled, bool *masked);
/* The full path of a namespace node, cut to fit. */
void aml_node_path(ACPI_HANDLE handle, char *out, size_t size);

#endif
