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
/* A wait ACPICA asks to last "forever" (0xFFFF: a mutex, an Acquire, a
 * Wait) gives up after this long, with AE_TIME. */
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
    uint64_t waits_cut;         /* "forever" waits that hit the limit         */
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
/* The full path of a namespace node, cut to fit. */
void aml_node_path(ACPI_HANDLE handle, char *out, size_t size);

#endif
