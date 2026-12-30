/*
 * aml.h - ACPI's AML, through ACPICA: the firmware's own description of
 * the machine, run as the firmware intends (PLAN.md, K step A).
 *
 * WHAT AML IS
 * Besides its fixed tables (drivers/acpi.c reads those), the firmware
 * ships byte code - AML, in the DSDT and SSDTs - describing devices the
 * tables can't: the battery, the AC adapter, the lid, the backlight, the
 * embedded controller (EC) behind them. Reading the battery means running
 * the firmware's \_SB...BAT0._BST method, which reads the EC's registers
 * through an "operation region". Kovalen runs it with ACPICA, Intel's
 * reference interpreter (src/drivers/acpica, BSD-3-Clause, unchanged), on
 * our OS layer (acpi_os.c).
 *
 * AT BOOT (acpi_aml_init, after the table code): ACPICA reads the tables
 * and builds its namespace; an EC named by the ECDT gets its handler;
 * ACPI mode is switched on (the SCI and the fixed events); every device's
 * _INI runs and every operation region's _REG; \_PIC(0) says we route
 * interrupts through the 8259; the EC of the namespace (PNP0C09) gets its
 * handler and GPE; Notify() reaches a handler that only records it
 * (acpi_aml_events); the GPEs with methods are enabled.
 *
 * SAFETY
 *   - the boot option `acpi=noaml` leaves all of this off: tables and
 *     power-off as before;
 *   - an AML error is logged and counted, never a panic;
 *   - a While loop stops after AML_LOOP_LIMIT_S seconds, a wait AML asks
 *     to last forever after AML_FOREVER_LIMIT_MS (ACPICA's own locks are
 *     never cut: that would let two threads into the interpreter), Sleep
 *     at 2 s and Stall at 255 us (ACPICA's own limits), an EC step after 500 ms;
 *   - a GPE that fires more than 500 times a second is switched off, and
 *     switched on again later, later each time it storms again;
 *   - AML never reaches RAM the kernel hands out, the kernel or the screen:
 *     a SystemMemory region (or a register block) there is refused;
 *   - AML's accesses to the port pairs the kernel shares (PCI
 *     configuration at 0xCF8/0xCFC, the CMOS at 0x70/0x71) are emulated,
 *     each data access done whole under the kernel's own lock (K1056);
 *   - no sleep method is run (_PTS, _WAK, S1-S4: Kovalen never sleeps);
 *     fans and thermal trip points are never written by Kovalen;
 *   - the kernel never touches an EC offset itself: only AML does.
 */
#ifndef DRIVERS_ACPI_AML_H
#define DRIVERS_ACPI_AML_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* Start it (see above). Needs the scheduler, the timer, interrupts on,
 * PCI scanned. Logs what it did; never fails the boot. */
void acpi_aml_init(void);

enum aml_state {
    AML_NOT_STARTED = 0,
    AML_OFF,                    /* acpi=noaml                                */
    AML_NO_TABLES,              /* no RSDP                                    */
    AML_FAILED,                 /* ACPICA refused to start (why says why)     */
    AML_RUNNING,
};

struct aml_summary {
    enum aml_state state;
    uint32_t version;           /* ACPICA's, e.g. 0x20260930                  */
    uint64_t objects, methods;  /* in the namespace (counted at boot)         */
    uint64_t errors, warnings;  /* ACPICA's messages, and the glue's          */
    uint64_t sci, gpes, notifies;
    int      sci_irq;           /* -1: the SCI is not used (events polled)    */
    uint64_t init_ms;           /* how long acpi_aml_init took                */
    char     why[64];           /* AML_FAILED: which step                     */
    char     ec[96];            /* the EC: "\_SB.PCI0.LPCB.EC0 ports 0x62/0x66 GPE 0x16", or "" */
    uint64_t maps_made;         /* physical memory mapped for ACPICA          */
    uint64_t maps_reused;       /* ...a kept mapping reused instead           */
    uint64_t maps_unmapped;     /* mappings unmapped (each a TLB shootdown)   */
    uint64_t maps_kept;         /* kept for reuse now                         */
    uint64_t memory_refused;    /* AML ranges refused: the kernel's memory    */
    uint64_t waits_cut;         /* "forever" waits AML asked for, cut at 30 s */
    uint64_t internal_waits_long; /* waits on ACPICA's own locks past 30 s
                                   * (never cut; K1053)                       */
    uint64_t ports_emulated;    /* AML's PCI-config/CMOS port pair accesses,
                                 * done whole under the kernel's locks (K1056) */
    uint64_t ports_refused;     /* ...ones the pair could not have meant      */
    uint64_t ports_nmi_mask_dropped; /* CMOS indexes with the NMI-mask bit    */
};
void acpi_aml_summary(struct aml_summary *out);
bool acpi_aml_running(void);
const char *acpi_aml_state_name(enum aml_state state);

/*
 * The mappings of physical memory ACPICA gave back are kept for reuse - a
 * few, of ACPI and device memory only (acpi_os.c, "MAPPINGS KEPT FOR
 * REUSE"; PLAN.md K281). acpi_os_release_kept_mappings unmaps them all
 * and says how many; acpi_os_keep_mappings(false) releases them and keeps
 * none from then on (the tests measure both ways), and returns what was
 * set before. acpi_os_kept_mappings: how many are kept now.
 */
size_t acpi_os_release_kept_mappings(void);
bool acpi_os_keep_mappings(bool allowed);
size_t acpi_os_kept_mappings(void);

/* The \_S5 values through the interpreter (the method or package the
 * firmware has). False if AML is not running or there is none. */
bool acpi_aml_s5(uint16_t *type_a, uint16_t *type_b);

/* Switch off through ACPICA (S5, without _PTS). Interrupts must be on
 * (it evaluates \_S5 first). Returns only if that did not work; the
 * caller then tries the old way (drivers/acpi.c). */
void acpi_aml_power_off(void);

/* ---- evaluating ----------------------------------------------------------- */

enum aml_type {
    AML_NONE = 0, AML_INTEGER, AML_STRING, AML_BUFFER, AML_PACKAGE, AML_REFERENCE, AML_OTHER,
};

#define AML_RESULT_ELEMENTS 24
#define AML_STRING_MAX      48

struct aml_element {
    enum aml_type type;
    uint64_t integer;           /* AML_INTEGER                                */
    char     string[AML_STRING_MAX];    /* AML_STRING, or a reference's path  */
    uint32_t length;            /* AML_BUFFER / AML_PACKAGE: how many         */
};

struct aml_result {
    struct aml_element value;   /* the result itself                          */
    size_t   count;             /* AML_PACKAGE: elements below (at most
                                   AML_RESULT_ELEMENTS; value.length has all) */
    struct aml_element elements[AML_RESULT_ELEMENTS];
    uint8_t  buffer[64];        /* AML_BUFFER: its first bytes                */
};

/*
 * Evaluate `path` (e.g. "\_SB.BAT0._BST") with up to 7 integer
 * arguments. For the kernel's own callers: no allowlist (the shell's
 * `acpi eval` uses acpi_aml_eval_safe). 0, -ENODEV (AML not running),
 * -ENOENT (no such object), -EINVAL (bad path), -EIO (the AML failed:
 * logged and counted), -ENOMEM (ACPICA ran out of memory on the way,
 * finding the object or running it: it says nothing about the method -
 * the same call may work a moment later; K653).
 */
int acpi_aml_evaluate(const char *path, const uint64_t *args, unsigned count,
                      struct aml_result *out);

/* Only a read-only method of a fixed list, with no arguments (aml.c's
 * allowlist: _STA _BST _BIF _BIX _PSR _LID _BCL _BQC _TMP _HID _UID _ADR
 * _CRS _STR _CRT _HOT). -EPERM for anything else. */
int  acpi_aml_eval_safe(const char *path, struct aml_result *out);
/* The same, for a method that answers integers - a package of them (all
 * its elements, e.g. a _BCL of 103 levels) or one: up to `max` into out,
 * and *count says how many there are. -EINVAL if it answers anything
 * else (or a package with something else in it). */
int  acpi_aml_eval_safe_integers(const char *path, uint64_t *out, size_t max,
                                 uint32_t *count);
bool acpi_aml_eval_allowed(const char *path);
/* Is there an object at `path` ("\\_SB.PCI0.GFX0.DD1F._BCM")? Runs no AML
 * (a namespace lookup); false when the interpreter is not running. */
bool acpi_aml_exists(const char *path);

/* A result as one line of text ("0x1F", "Package(4) { 0x0, 0x10CC, ... }"). */
void acpi_aml_result_text(const struct aml_result *r, char *out, size_t size);

/* The namespace below `path` (NULL or "\" for all), one line per object:
 * its full path, type, and for a method its argument count. Calls `line`
 * for each; returns how many, or -ENODEV / -ENOENT. Runs no AML. */
long acpi_aml_tree(const char *path, void (*line)(const char *text, void *context),
                   void *context);

/* The devices worth knowing about, one line each: what it is and its path
 * ("battery                \_SB.PCI0.LPCB.EC0.BAT0"). Batteries, AC
 * adapters, the lid, power and sleep buttons, embedded controllers, fans,
 * thermal zones and displays with a backlight (_BCL). Present devices only
 * (their _STA). Returns how many, or -ENODEV. */
long acpi_aml_devices(void (*line)(const char *text, void *context), void *context);
/* The same devices, one call each with what it is and its path
 * (HWINFO_FIRMWARE's list, thermal.c). */
long acpi_aml_devices_each(void (*found)(const char *what, const char *path, void *context),
                           void *context);

/* ---- what the firmware told us -------------------------------------------- */

enum aml_event_kind {
    AML_EVENT_NOTIFY = 1,       /* Notify(device, value)                      */
    AML_EVENT_POWER_BUTTON,     /* the fixed power button, or a PNP0C0C 0x80  */
    AML_EVENT_GPE_OFF,          /* a GPE switched off: it fired too often     */
    AML_EVENT_EC_QUERY,         /* the EC asked for _Qxx (value = xx)         */
};

struct aml_event {
    uint64_t sequence;          /* 1, 2, 3, ... since boot                    */
    uint64_t uptime_ms;
    enum aml_event_kind kind;
    uint32_t value;
    char     path[48];
};

#define AML_EVENTS_KEPT 32

/* The last events (oldest first), at most `max`; returns how many. */
size_t acpi_aml_events(struct aml_event *out, size_t max);
const char *acpi_aml_event_kind_name(enum aml_event_kind kind);
/* What a Notify value means for a device (0x80 "status changed", ...). */
const char *acpi_aml_notify_meaning(uint32_t value);
/* The sequence number of the newest event (0: none yet). */
uint64_t acpi_aml_event_sequence(void);

/* ---- the embedded controller (ec.c) ------------------------------------------ */

/* The EC's ports, for a test that stands in for the hardware. */
struct acpi_ec_io {
    uint8_t (*read)(void *context, uint16_t port);
    void    (*write)(void *context, uint16_t port, uint8_t value);
    void    *context;
};

/* Tests: drive the EC protocol through `io` for the device at `path`
 * (its EmbeddedControl regions get the handler; their _REG runs). Ports
 * are the usual 0x62/0x66 as seen by `io`. One at a time. */
int  acpi_ec_test_attach(const char *path, const struct acpi_ec_io *io);
/* Run the EC's queries now, as its GPE would (the test EC has none). */
void acpi_ec_test_poll(void);
void acpi_ec_test_detach(void);
/* EC transactions that timed out, since boot. */
uint64_t acpi_ec_timeouts(void);
/* The EC circuit breaker (ec.c): how often it took the EC for hung, and
 * how many accesses failed at once while it was paused. */
void acpi_ec_breaker_stats(uint64_t *trips, uint64_t *failed_fast);
/* How long the event worker sleeps before it looks at the EC again, after
 * a look that took `current_ms`: EC_POLL_MIN_MS (500) without a GPE or
 * when the look found an event the GPE had not announced (`missed`),
 * else twice as long, up to EC_POLL_MAX_MS (8000). Pure. */
uint32_t acpi_ec_poll_interval(uint32_t current_ms, bool has_gpe, bool missed);
/* Tests: the breaker's pause (0: the default, 30 s); returns the old. */
uint64_t acpi_ec_test_breaker_ms(uint64_t ms);

/* Tests (acpi_os.c): while on, every AcpiOsAllocate made by the CALLING
 * thread fails (no other thread's, never in an interrupt), so an
 * evaluation it makes ends with AE_NO_MEMORY - memory running short, on
 * demand (K653). Off again with false. */
void acpi_os_test_fail_allocations(bool on);
/* The KTEST runner, after each test: switches it off; true if a test had
 * left it on (that test then fails). */
bool acpi_os_test_fail_allocations_left(void);

#endif
