/*
 * aml.c - starting ACPICA at boot, and what the rest of the kernel asks
 * of it: evaluating, the namespace, the events. See aml.h.
 */
#include "drivers/acpi/aml_internal.h"
#include "drivers/driver_list.h"
#include "drivers/timer.h"
#include "boot/boot_info.h"
#include "drivers/acpi/battery.h"
#include "drivers/acpi/cstate.h"
#include "drivers/acpi/thermal.h"
#include "drivers/acpi/dgpu.h"
#include "abi/syscall.h"
#include "sync/spinlock.h"
#include "arch/x86_64/cpu.h"
#include "lib/klog.h"
#include "lib/format.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "accommon.h"
#include "acnamesp.h"
#include "acevents.h"
#include "acinterp.h"

static enum aml_state state;
static char failed_step[64];
static uint64_t object_count, method_count, init_ms;
static uint64_t gpe_count;

bool acpi_aml_running(void)
{
    return state == AML_RUNNING;
}

const char *acpi_aml_state_name(enum aml_state s)
{
    switch (s) {
    case AML_OFF:       return "off (acpi=noaml)";
    case AML_NO_TABLES: return "no ACPI tables";
    case AML_FAILED:    return "failed";
    case AML_RUNNING:   return "running";
    default:            return "not started";
    }
}

void aml_node_path(ACPI_HANDLE handle, char *out, size_t size)
{
    char name[256];
    ACPI_BUFFER buffer = { sizeof name, name };
    if (size == 0)
        return;
    if (handle == NULL || ACPI_FAILURE(AcpiGetName(handle, ACPI_FULL_PATHNAME_NO_TRAILING,
                                                    &buffer))) {
        strlcpy(out, "?", size);
        return;
    }
    strlcpy(out, name, size);
}

/* ---- events ------------------------------------------------------------------ */

static struct spinlock events_lock = SPINLOCK_INIT("acpi events ring");
static struct aml_event events[AML_EVENTS_KEPT];
static uint64_t event_sequence;

void aml_event_record(enum aml_event_kind kind, uint32_t value, const char *path)
{
    uint64_t now = timer_uptime_ms();
    uint64_t flags = spin_lock_irqsave(&events_lock);
    struct aml_event *e = &events[event_sequence % AML_EVENTS_KEPT];
    e->sequence = ++event_sequence;
    e->uptime_ms = now;
    e->kind = kind;
    e->value = value;
    strlcpy(e->path, path != NULL ? path : "", sizeof e->path);
    spin_unlock_irqrestore(&events_lock, flags);
    /* An EC event may be the battery's even without a Notify. */
    if (kind == AML_EVENT_EC_QUERY)
        battery_poke();
}

size_t acpi_aml_events(struct aml_event *out, size_t max)
{
    uint64_t flags = spin_lock_irqsave(&events_lock);
    uint64_t have = event_sequence < AML_EVENTS_KEPT ? event_sequence : AML_EVENTS_KEPT;
    if (have > max)
        have = max;
    for (uint64_t i = 0; i < have; i++)
        out[i] = events[(event_sequence - have + i) % AML_EVENTS_KEPT];
    spin_unlock_irqrestore(&events_lock, flags);
    return (size_t)have;
}

uint64_t acpi_aml_event_sequence(void)
{
    return __atomic_load_n(&event_sequence, __ATOMIC_ACQUIRE);
}

const char *acpi_aml_event_kind_name(enum aml_event_kind kind)
{
    switch (kind) {
    case AML_EVENT_NOTIFY:       return "notify";
    case AML_EVENT_POWER_BUTTON: return "power button";
    case AML_EVENT_GPE_OFF:      return "GPE off";
    case AML_EVENT_EC_QUERY:     return "EC query";
    default:                     return "?";
    }
}

const char *acpi_aml_notify_meaning(uint32_t value)
{
    switch (value) {
    case 0x00: return "bus check";
    case 0x01: return "device check";
    case 0x02: return "device wake";
    case 0x03: return "eject request";
    case 0x80: return "status changed";
    case 0x81: return "information changed";
    case 0x82: return "device-specific (0x82)";
    default:   return value >= 0x80 ? "device-specific" : "reserved";
    }
}

/* Is `handle` a device with this _HID? (Runs _HID if it is a method.) */
static bool device_is(ACPI_HANDLE handle, const char *hid)
{
    ACPI_DEVICE_INFO *info;
    if (ACPI_FAILURE(AcpiGetObjectInfo(handle, &info)))
        return false;
    bool match = (info->Valid & ACPI_VALID_HID) && strcmp(info->HardwareId.String, hid) == 0;
    ACPI_FREE(info);
    return match;
}

/* Every Notify() of the firmware (the "acpi notify" thread): recorded;
 * the battery's, the adapter's and the lid's wake the power service
 * (battery.h); a control-method power button pressed asks the person
 * (battery_power_button: "Shut down?", then a clean shutdown); a
 * processor's 0x80/0x81 goes to cstate.c (K258). */
static void notify_handler(ACPI_HANDLE device, UINT32 value, void *context)
{
    (void)context;
    char path[48];
    aml_node_path(device, path, sizeof path);
    __atomic_add_fetch(&aml_counters.notifies, 1, __ATOMIC_RELAXED);
    aml_event_record(AML_EVENT_NOTIFY, value, path);
    if (battery_notify(device, value))
        return;
    /* A processor's 0x80/0x81: P-state limit or C-states changed (K258). */
    if (acpi_cstate_notify(device, value))
        return;
    if (value == 0x80 && device_is(device, "PNP0C0C")) {
        aml_event_record(AML_EVENT_POWER_BUTTON, value, path);
        battery_power_button();
    }
}

/* The fixed power button (interrupt context): the work goes to a thread. */
static void power_button_work(void *context)
{
    (void)context;
    aml_event_record(AML_EVENT_POWER_BUTTON, 0, "fixed power button");
    battery_power_button();
}

static UINT32 power_button_event(void *context)
{
    (void)context;
    AcpiOsExecute(OSL_NOTIFY_HANDLER, power_button_work, NULL);
    return ACPI_INTERRUPT_HANDLED;
}

/*
 * GPE storms: every GPE is counted here (interrupt context, ACPICA's GPE
 * lock held: only counting and queueing). One of the FADT's GPEs firing
 * more than GPE_STORM_PER_SECOND times in a second is switched off from
 * the event thread, with a warning: a firmware bug must not take a CPU.
 *
 * Not for good (G6): a storm is often a passing state (a lid switch that
 * bounces, an EC that floods while a charger is plugged in), and a GPE
 * left off for the rest of the boot is a battery or a lid that is never
 * heard of again. So it is switched on again after GPE_BACKOFF_FIRST_MS,
 * and each time it storms again the pause doubles, up to
 * GPE_BACKOFF_MAX_MS: a GPE that storms all the time costs a burst of
 * 500 interrupts every 10 minutes, a passing storm costs 10 seconds of
 * events. The event thread (acpi_os.c's worker) asks aml_gpe_poll when
 * one is due.
 */
#define GPE_STORM_PER_SECOND 500
#define GPE_BACKOFF_FIRST_MS 10000ull
#define GPE_BACKOFF_MAX_MS   600000ull
static uint64_t gpe_window_start[256];
static uint32_t gpe_window_count[256];
static bool gpe_switched_off[256];      /* set in interrupt context, cleared by the thread */
static uint32_t gpe_storms[256];        /* how often each stormed (the thread's)           */
static uint64_t gpe_back_at[256];       /* uptime ms: switch it on again (0: not off)      */
static uint64_t gpe_next_due;           /* the earliest gpe_back_at, 0 none (the thread's) */
static uint64_t gpe_backoff_first_ms = GPE_BACKOFF_FIRST_MS;    /* tests shorten it */

static uint64_t gpe_backoff(uint32_t storms)
{
    uint64_t ms = gpe_backoff_first_ms;
    for (uint32_t i = 1; i < storms && ms < GPE_BACKOFF_MAX_MS; i++)
        ms *= 2;
    return ms < GPE_BACKOFF_MAX_MS ? ms : GPE_BACKOFF_MAX_MS;
}

/*
 * Switching a GPE off and on: AcpiMaskGpe, not AcpiSetGpe (K1054).
 * AcpiSetGpe(DISABLE) only clears the hardware enable bit; the GPE's
 * runtime EnableMask stays set, and after its next method ACPICA's
 * AcpiEvFinishGpe (evgpe.c, on the notify thread) enables it again with
 * ACPI_GPE_CONDITIONAL_ENABLE - the storm went on, uncounted, because
 * gpe_switched_off stops the counting. AcpiMaskGpe sets MaskForRun, which
 * AcpiHwLowSetGpe honours for every later enable until it is unmasked
 * (Linux's acpi_mask_gpe is the same call). gpe_masked remembers whether
 * the mask took, so only a GPE masked here is unmasked (ACPICA refuses an
 * unbalanced unmask). The event thread's only.
 */
static bool gpe_masked[256];

static void gpe_off_work(void *context)
{
    uint32_t gpe = (uint32_t)(uintptr_t)context;
    ACPI_STATUS masked = AcpiMaskGpe(NULL, gpe, TRUE);
    gpe_masked[gpe] = ACPI_SUCCESS(masked);
    if (ACPI_FAILURE(masked))
        klog_warn("ACPI: GPE 0x%x could not be masked (%s)", gpe,
                  AcpiFormatException(masked));
    aml_count_error();
    uint32_t storms = ++gpe_storms[gpe];
    uint64_t pause = gpe_backoff(storms);
    gpe_back_at[gpe] = timer_uptime_ms() + pause;
    if (gpe_next_due == 0 || gpe_back_at[gpe] < gpe_next_due)
        gpe_next_due = gpe_back_at[gpe];
    klog_warn("ACPI: GPE 0x%x fired more than %u times in a second; switched off for %lu s "
              "(storm %u)", gpe, GPE_STORM_PER_SECOND, pause / 1000, storms);
    aml_event_record(AML_EVENT_GPE_OFF, gpe, "");
}

uint64_t aml_gpe_poll(uint64_t now)
{
    if (gpe_next_due == 0 || now < gpe_next_due)
        return gpe_next_due;
    uint64_t next = 0;
    for (uint32_t gpe = 0; gpe < 256; gpe++) {
        if (gpe_back_at[gpe] == 0)
            continue;
        if (now < gpe_back_at[gpe]) {
            if (next == 0 || gpe_back_at[gpe] < next)
                next = gpe_back_at[gpe];
            continue;
        }
        gpe_back_at[gpe] = 0;
        /* A fresh window, then let the interrupt handler count again. */
        gpe_window_count[gpe] = 0;
        gpe_window_start[gpe] = now;
        __atomic_store_n(&gpe_switched_off[gpe], false, __ATOMIC_RELEASE);
        if (!gpe_masked[gpe])
            continue;               /* the mask never took (logged then) */
        gpe_masked[gpe] = false;
        /* Unmasking enables it again only if it is in use and no
         * dispatch is under way (that dispatch's finish enables it). */
        ACPI_STATUS status = AcpiMaskGpe(NULL, gpe, FALSE);
        if (ACPI_FAILURE(status))
            klog_warn("ACPI: GPE 0x%x could not be switched on again (%s)", gpe,
                      AcpiFormatException(status));
        else
            klog_info("ACPI: GPE 0x%x switched on again after its storm", gpe);
    }
    gpe_next_due = next;
    return next;
}

static void global_event(UINT32 type, ACPI_HANDLE device, UINT32 number, void *context)
{
    (void)context;
    if (type != ACPI_EVENT_TYPE_GPE)
        return;
    __atomic_add_fetch(&gpe_count, 1, __ATOMIC_RELAXED);
    if (device != NULL || number >= 256 ||
        __atomic_load_n(&gpe_switched_off[number], __ATOMIC_ACQUIRE))
        return;
    uint64_t now = timer_uptime_ms();
    if (now - gpe_window_start[number] >= 1000) {
        gpe_window_start[number] = now;
        gpe_window_count[number] = 0;
    }
    if (++gpe_window_count[number] > GPE_STORM_PER_SECOND) {
        __atomic_store_n(&gpe_switched_off[number], true, __ATOMIC_RELEASE);
        if (ACPI_FAILURE(AcpiOsExecute(OSL_GPE_HANDLER, gpe_off_work,
                                       (void *)(uintptr_t)number)))
            __atomic_store_n(&gpe_switched_off[number], false, __ATOMIC_RELEASE);
    }
}

void aml_gpe_test_storm(uint32_t gpe, uint32_t events, uint64_t first_backoff_ms)
{
    gpe_backoff_first_ms = first_backoff_ms != 0 ? first_backoff_ms : GPE_BACKOFF_FIRST_MS;
    for (uint32_t i = 0; i < events; i++)
        global_event(ACPI_EVENT_TYPE_GPE, NULL, gpe, NULL);
}

/* Tests: one GPE event through ACPICA's real dispatch, as AcpiEvDetectGpe
 * does it once it found the GPE's status and enable bits set (evgpe.c):
 * under the GPE lock, the global handler (the storm count), then
 * AcpiEvGpeDispatch (disable, queue the _Lxx/_Exx method, whose finish
 * enables it again). Only the hardware status read is skipped: a test
 * machine cannot set a GPE status bit from software. */
bool aml_gpe_test_dispatch(uint32_t gpe)
{
    if (state != AML_RUNNING || gpe >= 256)
        return false;
    ACPI_CPU_FLAGS flags = AcpiOsAcquireLock(AcpiGbl_GpeLock);
    ACPI_GPE_EVENT_INFO *info = AcpiEvGetGpeEventInfo(NULL, gpe);
    bool ok = info != NULL;
    if (ok) {
        if (AcpiGbl_GlobalEventHandler != NULL)
            AcpiGbl_GlobalEventHandler(ACPI_EVENT_TYPE_GPE, NULL, gpe,
                                       AcpiGbl_GlobalEventHandlerContext);
        ok = AcpiEvGpeDispatch(NULL, info, gpe) == ACPI_INTERRUPT_HANDLED;
    }
    AcpiOsReleaseLock(AcpiGbl_GpeLock, flags);
    return ok;
}

/* Tests: is the GPE's enable bit set in the hardware register, and is it
 * masked (MaskForRun)? False for both if it does not exist. */
bool aml_gpe_test_hw(uint32_t gpe, bool *enabled, bool *masked)
{
    ACPI_EVENT_STATUS st = 0;
    *enabled = *masked = false;
    if (state != AML_RUNNING || ACPI_FAILURE(AcpiGetGpeStatus(NULL, gpe, &st)))
        return false;
    *enabled = (st & ACPI_EVENT_FLAG_ENABLE_SET) != 0;
    *masked = (st & ACPI_EVENT_FLAG_MASKED) != 0;
    return true;
}

bool aml_gpe_test_state(uint32_t gpe, uint32_t *storms, uint64_t *back_at)
{
    if (gpe >= 256)
        return false;
    *storms = gpe_storms[gpe];
    *back_at = gpe_back_at[gpe];
    return __atomic_load_n(&gpe_switched_off[gpe], __ATOMIC_ACQUIRE);
}

/* ---- counting the namespace ------------------------------------------------------ */

static ACPI_STATUS count_object(ACPI_HANDLE handle, UINT32 level, void *context, void **ret)
{
    (void)level;
    (void)context;
    (void)ret;
    ACPI_OBJECT_TYPE type;
    object_count++;
    if (ACPI_SUCCESS(AcpiGetType(handle, &type)) && type == ACPI_TYPE_METHOD)
        method_count++;
    return AE_OK;
}

/* ---- SystemMemory regions -------------------------------------------------------------- */

/*
 * ACPICA's own SystemMemory handler, with one check in front of its setup:
 * when a region is first used (ACPI_REGION_ACTIVATE), its whole range must
 * be memory the AML may reach (acpi_os.c, "AML KEPT OFF THE KERNEL'S
 * MEMORY"); otherwise the region is refused and the method that uses it
 * fails.
 *
 * HOW IT IS PUT IN FRONT. Not as an OS handler of our own: ACPICA calls a
 * handler's DEACTIVATE (which unmaps the region's windows) on a deleted
 * region only for the DEFAULT handlers (utdelete.c) - every method-local
 * region would leak its mappings. So ACPICA's default handlers are
 * installed early (AcpiEvInstallRegionHandlers, which AcpiLoadTables calls
 * again harmlessly), before any AML runs, and only the setup function of
 * the root's SystemMemory handler object is replaced by this wrapper.
 */
static ACPI_STATUS memory_region_setup(ACPI_HANDLE handle, UINT32 function, void *context,
                                       void **region_context)
{
    if (function == ACPI_REGION_ACTIVATE) {
        const ACPI_OPERAND_OBJECT *region = (const ACPI_OPERAND_OBJECT *)handle;
        if (region == NULL ||
            !aml_os_memory_allowed(region->Region.Address, region->Region.Length,
                                   "SystemMemory region"))
            return AE_AML_ILLEGAL_ADDRESS;
    }
    return AcpiEvSystemMemoryRegionSetup(handle, function, context, region_context);
}

static ACPI_STATUS guard_system_memory(void)
{
    ACPI_STATUS status = AcpiEvInstallRegionHandlers();
    if (ACPI_FAILURE(status))
        return status;
    ACPI_OPERAND_OBJECT *root = AcpiNsGetAttachedObject(AcpiGbl_RootNode);
    ACPI_OPERAND_OBJECT *handler = root != NULL
        ? AcpiEvFindRegionHandler(ACPI_ADR_SPACE_SYSTEM_MEMORY, root->CommonNotify.Handler)
        : NULL;
    if (handler == NULL || handler->AddressSpace.Setup != AcpiEvSystemMemoryRegionSetup)
        return AE_NOT_EXIST;            /* not ACPICA's default: refuse to guess */
    handler->AddressSpace.Setup = memory_region_setup;
    return AE_OK;
}

/* ---- boot ------------------------------------------------------------------------------ */

static bool step(ACPI_STATUS status, const char *what)
{
    if (ACPI_SUCCESS(status))
        return true;
    ksnprintf(failed_step, sizeof failed_step, "%s: %s", what, AcpiFormatException(status));
    state = AML_FAILED;
    aml_count_error();
    klog_warn("ACPI: the AML interpreter did not start (%s); tables and power-off as before",
              failed_step);
    return false;
}

/* The _OSI strings Linux answers yes to besides ACPICA's Windows list:
 * the optional features. Not "Linux" (firmware takes untested paths for
 * it), nor Linux's own driver strings. */
static const char *const osi_features[] = {
    "Module Device", "Processor Device", "3.0 _SCP Extensions", "Processor Aggregator Device",
};

static void aml_start(void);

void acpi_aml_init(void)
{
    aml_start();
    /* dgpu=off (dgpu.h): the NVIDIA GPU's power, with the AML if it runs
     * (its root port's _PR3), in D3hot only without it. */
    dgpu_power_off();
}

static void aml_start(void)
{
    if (boot_cmdline_has("acpi=noaml")) {
        state = AML_OFF;
        klog_info("ACPI: the AML interpreter is off (acpi=noaml): tables and power-off as before");
        return;
    }
    if (boot_info()->acpi_rsdp_physical == 0) {
        state = AML_NO_TABLES;
        return;
    }
    uint64_t start = timer_uptime_ms();

    /* The bounds (aml.h): loops in seconds; the rest in acpi_os.c. */
    AcpiGbl_MaxLoopIterations = AML_LOOP_LIMIT_S;
    /* Tolerate what Windows tolerates (an implicit return value, a read
     * of an uninitialised local), as Linux does. */
    AcpiGbl_EnableInterpreterSlack = TRUE;

    if (!step(AcpiInitializeSubsystem(), "initialising"))
        return;
    /* ACPICA's own locks exist now, and no AML has run: mark them, so
     * their "forever" waits are never cut (acpi_os.c, K1053). */
    if (!step(aml_os_mark_internal_mutexes() ? AE_OK : AE_NOT_EXIST,
              "finding ACPICA's own locks"))
        return;
    if (!step(AcpiInitializeTables(NULL, 32, FALSE), "reading the tables"))
        return;
    for (size_t i = 0; i < sizeof osi_features / sizeof osi_features[0]; i++)
        AcpiInstallInterface((char *)osi_features[i]);
    if (!step(guard_system_memory(), "checking SystemMemory regions"))
        return;
    if (!step(AcpiLoadTables(), "loading the DSDT and SSDTs"))
        return;
    if (!aml_os_start_workers()) {
        step(AE_NO_MEMORY, "starting its threads");
        return;
    }
    aml_ec_probe_ecdt();
    if (!step(AcpiEnableSubsystem(ACPI_FULL_INITIALIZATION), "switching to ACPI mode"))
        return;
    if (!step(AcpiInitializeObjects(ACPI_FULL_INITIALIZATION), "initialising the devices"))
        return;

    /* Interrupts go through the 8259 (PIC mode): tell the firmware, so
     * its _PRT and _CRS answers match. Not every firmware has \_PIC. */
    ACPI_OBJECT pic_argument = { .Integer = { ACPI_TYPE_INTEGER, 0 } };
    ACPI_OBJECT_LIST pic_arguments = { 1, &pic_argument };
    ACPI_STATUS pic = AcpiEvaluateObject(NULL, "\\_PIC", &pic_arguments, NULL);
    if (ACPI_FAILURE(pic) && pic != AE_NOT_FOUND)
        klog_warn("ACPI: \\_PIC failed (%s)", AcpiFormatException(pic));

    aml_ec_probe_namespace();
    AcpiInstallNotifyHandler(ACPI_ROOT_OBJECT, ACPI_ALL_NOTIFY, notify_handler, NULL);
    AcpiInstallGlobalEventHandler(global_event, NULL);
    /* The power button: a fixed event, unless the FADT says it is a
     * device (PNP0C0C), whose Notify the handler above sees. */
    if (!(AcpiGbl_FADT.Flags & ACPI_FADT_POWER_BUTTON))
        AcpiInstallFixedEventHandler(ACPI_EVENT_POWER_BUTTON, power_button_event, NULL);
    /* Every GPE that has a method (_Lxx, _Exx) may now interrupt. */
    AcpiUpdateAllGpes();

    AcpiWalkNamespace(ACPI_TYPE_ANY, ACPI_ROOT_OBJECT, ACPI_UINT32_MAX, count_object, NULL,
                      NULL, NULL);
    init_ms = timer_uptime_ms() - start;
    state = AML_RUNNING;
    klog_ok("ACPI AML interpreter (ACPICA %x): %lu objects, %lu methods", ACPI_CA_VERSION,
            object_count, method_count);
    klog_detail("Started in %lu ms; %lu error(s)", init_ms, aml_counters.errors);
    if (aml_os_sci_irq() >= 0)
        klog_detail("SCI on line %d", aml_os_sci_irq());
    else
        klog_detail("No SCI: the EC is polled; other events are not seen");
    uint16_t a, b;
    if (acpi_aml_s5(&a, &b))
        klog_detail("\\_S5: sleep type %u/%u (through the interpreter)", a, b);
    /* The batteries, the charger, the lid and the power policy. */
    battery_start();
    /* The processors' idle states (_OSC/_PDC, then _CST). */
    acpi_cstates_init();
    /* The temperatures, the device list, the backlight (read only). */
    thermal_start();
}

void acpi_aml_summary(struct aml_summary *out)
{
    memset(out, 0, sizeof *out);
    out->state = state;
    out->version = ACPI_CA_VERSION;
    out->objects = object_count;
    out->methods = method_count;
    out->errors = __atomic_load_n(&aml_counters.errors, __ATOMIC_RELAXED);
    out->warnings = __atomic_load_n(&aml_counters.warnings, __ATOMIC_RELAXED);
    out->sci = __atomic_load_n(&aml_counters.sci, __ATOMIC_RELAXED);
    out->gpes = __atomic_load_n(&gpe_count, __ATOMIC_RELAXED);
    out->notifies = __atomic_load_n(&aml_counters.notifies, __ATOMIC_RELAXED);
    out->sci_irq = state == AML_RUNNING ? aml_os_sci_irq() : -1;
    out->init_ms = init_ms;
    out->maps_made = __atomic_load_n(&aml_counters.maps_made, __ATOMIC_RELAXED);
    out->maps_reused = __atomic_load_n(&aml_counters.maps_reused, __ATOMIC_RELAXED);
    out->maps_unmapped = __atomic_load_n(&aml_counters.maps_unmapped, __ATOMIC_RELAXED);
    out->maps_kept = acpi_os_kept_mappings();
    out->memory_refused = aml_os_memory_refused();
    out->waits_cut = __atomic_load_n(&aml_counters.waits_cut, __ATOMIC_RELAXED);
    out->internal_waits_long =
        __atomic_load_n(&aml_counters.internal_waits_long, __ATOMIC_RELAXED);
    out->ports_emulated = __atomic_load_n(&aml_counters.ports_emulated, __ATOMIC_RELAXED);
    out->ports_refused = __atomic_load_n(&aml_counters.ports_refused, __ATOMIC_RELAXED);
    out->ports_nmi_mask_dropped =
        __atomic_load_n(&aml_counters.ports_nmi_mask_dropped, __ATOMIC_RELAXED);
    strlcpy(out->why, failed_step, sizeof out->why);
    if (state == AML_RUNNING)
        aml_ec_describe(out->ec, sizeof out->ec);
}

/* ---- power-off ------------------------------------------------------------------------ */

bool acpi_aml_s5(uint16_t *type_a, uint16_t *type_b)
{
    UINT8 a, b;
    if (state != AML_RUNNING || ACPI_FAILURE(AcpiGetSleepTypeData(ACPI_STATE_S5, &a, &b)))
        return false;
    *type_a = a;
    *type_b = b;
    return true;
}

void acpi_aml_power_off(void)
{
    UINT8 a, b;
    if (state != AML_RUNNING || ACPI_FAILURE(AcpiGetSleepTypeData(ACPI_STATE_S5, &a, &b)))
        return;
    /* What AcpiEnterSleepStatePrep would set - without its _PTS and _SST
     * (no sleep methods: the owner's decision). */
    AcpiGbl_SleepTypeA = a;
    AcpiGbl_SleepTypeB = b;
    uint64_t flags = irq_save();
    ACPI_STATUS status = AcpiEnterSleepState(ACPI_STATE_S5);
    irq_restore(flags);
    klog_warn("ACPI: power-off through ACPICA did not work (%s); trying the old way",
              AcpiFormatException(status));
}

/* ---- evaluating --------------------------------------------------------------------------- */

static const char *const safe_methods[] = {
    "_STA", "_BST", "_BIF", "_BIX", "_PSR", "_LID", "_BCL", "_BQC", "_TMP", "_HID", "_UID",
    "_ADR", "_CRS", "_STR", "_CRT", "_HOT",
};

bool acpi_aml_exists(const char *path)
{
    if (path == NULL || path[0] != '\\' || !acpi_aml_running())
        return false;
    ACPI_HANDLE h;
    return ACPI_SUCCESS(AcpiGetHandle(NULL, (ACPI_STRING)path, &h));
}

bool acpi_aml_eval_allowed(const char *path)
{
    if (path == NULL)
        return false;
    size_t length = strlen(path);
    if (length < 4 || length > 200)
        return false;
    const char *last = path + length - 4;
    if (last != path && last[-1] != '.' && last[-1] != '\\' && last[-1] != '^')
        return false;
    for (size_t i = 0; i < sizeof safe_methods / sizeof safe_methods[0]; i++)
        if (memcmp(last, safe_methods[i], 4) == 0)
            return true;
    return false;
}

static void copy_element(const ACPI_OBJECT *o, struct aml_element *e)
{
    memset(e, 0, sizeof *e);
    switch (o->Type) {
    case ACPI_TYPE_INTEGER:
        e->type = AML_INTEGER;
        e->integer = o->Integer.Value;
        break;
    case ACPI_TYPE_STRING:
        e->type = AML_STRING;
        e->length = o->String.Length;
        strlcpy(e->string, o->String.Pointer != NULL ? o->String.Pointer : "",
                sizeof e->string);
        break;
    case ACPI_TYPE_BUFFER:
        e->type = AML_BUFFER;
        e->length = o->Buffer.Length;
        break;
    case ACPI_TYPE_PACKAGE:
        e->type = AML_PACKAGE;
        e->length = o->Package.Count;
        break;
    case ACPI_TYPE_LOCAL_REFERENCE:
        e->type = AML_REFERENCE;
        aml_node_path(o->Reference.Handle, e->string, sizeof e->string);
        break;
    default:
        e->type = AML_OTHER;
        e->integer = o->Type;
        break;
    }
}

/* AcpiGetHandle's failure as an errno: it allocates (the path's internal
 * form), so memory short for a moment is -ENOMEM, not a bad path (K653). */
static int handle_error(ACPI_STATUS status)
{
    if (status == AE_NOT_FOUND)
        return -ENOENT;
    return status == AE_NO_MEMORY ? -ENOMEM : -EINVAL;
}

int acpi_aml_evaluate(const char *path, const uint64_t *args, unsigned count,
                      struct aml_result *out)
{
    memset(out, 0, sizeof *out);
    if (state != AML_RUNNING)
        return -ENODEV;
    if (path == NULL || path[0] == '\0' || strlen(path) > 200 || count > 7)
        return -EINVAL;
    ACPI_HANDLE handle;
    ACPI_STATUS status = AcpiGetHandle(NULL, (char *)path, &handle);
    if (ACPI_FAILURE(status))
        return handle_error(status);
    ACPI_OBJECT objects[7];
    for (unsigned i = 0; i < count; i++) {
        objects[i].Type = ACPI_TYPE_INTEGER;
        objects[i].Integer.Value = args[i];
    }
    ACPI_OBJECT_LIST list = { count, objects };
    ACPI_BUFFER result = { ACPI_ALLOCATE_BUFFER, NULL };
    status = AcpiEvaluateObject(handle, NULL, count > 0 ? &list : NULL, &result);
    if (ACPI_FAILURE(status)) {
        aml_count_error();
        klog_warn("ACPI: %s failed (%s)", path, AcpiFormatException(status));
        /* Memory short for a moment is not the method failing (K653). */
        return status == AE_NO_MEMORY ? -ENOMEM : -EIO;
    }
    const ACPI_OBJECT *o = result.Pointer;
    if (o == NULL || result.Length == 0) {
        out->value.type = AML_NONE;
    } else {
        copy_element(o, &out->value);
        if (o->Type == ACPI_TYPE_PACKAGE) {
            for (UINT32 i = 0; i < o->Package.Count && i < AML_RESULT_ELEMENTS; i++)
                copy_element(&o->Package.Elements[i], &out->elements[i]);
            out->count = o->Package.Count < AML_RESULT_ELEMENTS ? o->Package.Count
                                                                 : AML_RESULT_ELEMENTS;
        } else if (o->Type == ACPI_TYPE_BUFFER) {
            size_t n = o->Buffer.Length < sizeof out->buffer ? o->Buffer.Length
                                                              : sizeof out->buffer;
            memcpy(out->buffer, o->Buffer.Pointer, n);
        }
    }
    if (result.Pointer != NULL)
        ACPI_FREE(result.Pointer);
    return 0;
}

int acpi_aml_eval_safe(const char *path, struct aml_result *out)
{
    memset(out, 0, sizeof *out);
    if (!acpi_aml_eval_allowed(path))
        return -EPERM;
    if (state != AML_RUNNING)
        return -ENODEV;
    /* A method that wants arguments is not one of these: refused, not
     * guessed at. */
    ACPI_HANDLE handle;
    ACPI_STATUS status = AcpiGetHandle(NULL, (char *)path, &handle);
    if (ACPI_FAILURE(status))
        return handle_error(status);
    ACPI_NAMESPACE_NODE *node = AcpiNsValidateHandle(handle);
    if (node != NULL && node->Type == ACPI_TYPE_METHOD && node->Object != NULL &&
        node->Object->Method.ParamCount > 0)
        return -EPERM;
    return acpi_aml_evaluate(path, NULL, 0, out);
}

int acpi_aml_eval_safe_integers(const char *path, uint64_t *out, size_t max, uint32_t *count)
{
    *count = 0;
    if (!acpi_aml_eval_allowed(path))
        return -EPERM;
    if (state != AML_RUNNING)
        return -ENODEV;
    ACPI_HANDLE handle;
    ACPI_STATUS status = AcpiGetHandle(NULL, (char *)path, &handle);
    if (ACPI_FAILURE(status))
        return handle_error(status);
    ACPI_NAMESPACE_NODE *node = AcpiNsValidateHandle(handle);
    if (node != NULL && node->Type == ACPI_TYPE_METHOD && node->Object != NULL &&
        node->Object->Method.ParamCount > 0)
        return -EPERM;
    ACPI_BUFFER result = { ACPI_ALLOCATE_BUFFER, NULL };
    status = AcpiEvaluateObject(handle, NULL, NULL, &result);
    if (ACPI_FAILURE(status)) {
        aml_count_error();
        klog_warn("ACPI: %s failed (%s)", path, AcpiFormatException(status));
        /* Memory short for a moment is not the method failing (K653). */
        return status == AE_NO_MEMORY ? -ENOMEM : -EIO;
    }
    int rc = 0;
    const ACPI_OBJECT *o = result.Pointer;
    if (o == NULL || result.Length == 0) {
        rc = -EINVAL;
    } else if (o->Type == ACPI_TYPE_INTEGER) {
        if (max > 0)
            out[0] = o->Integer.Value;
        *count = 1;
    } else if (o->Type == ACPI_TYPE_PACKAGE) {
        for (UINT32 i = 0; i < o->Package.Count; i++) {
            if (o->Package.Elements[i].Type != ACPI_TYPE_INTEGER) {
                rc = -EINVAL;
                break;
            }
            if (i < max)
                out[i] = o->Package.Elements[i].Integer.Value;
        }
        if (rc == 0)
            *count = o->Package.Count;
    } else {
        rc = -EINVAL;
    }
    if (result.Pointer != NULL)
        ACPI_FREE(result.Pointer);
    return rc;
}

static size_t element_text(const struct aml_element *e, char *out, size_t size)
{
    switch (e->type) {
    case AML_INTEGER:   return ksnprintf(out, size, "0x%lX", e->integer);
    case AML_STRING:    return ksnprintf(out, size, "\"%s\"", e->string);
    case AML_BUFFER:    return ksnprintf(out, size, "Buffer(%u)", e->length);
    case AML_PACKAGE:   return ksnprintf(out, size, "Package(%u)", e->length);
    case AML_REFERENCE: return ksnprintf(out, size, "Reference(%s)", e->string);
    case AML_NONE:      return ksnprintf(out, size, "(nothing)");
    default:            return ksnprintf(out, size, "(type %lu)", e->integer);
    }
}

void acpi_aml_result_text(const struct aml_result *r, char *out, size_t size)
{
    if (size == 0)
        return;
    size_t used = element_text(&r->value, out, size);
    if (r->value.type == AML_PACKAGE && used < size) {
        used += ksnprintf(out + used, size - used, " {");
        for (size_t i = 0; i < r->count && used < size; i++) {
            used += ksnprintf(out + used, size - used, "%s ", i == 0 ? "" : ",");
            if (used < size)
                used += element_text(&r->elements[i], out + used, size - used);
        }
        if (used < size)
            used += ksnprintf(out + used, size - used, "%s }",
                              r->count < r->value.length ? ", ..." : "");
    } else if (r->value.type == AML_BUFFER && used < size) {
        used += ksnprintf(out + used, size - used, " {");
        size_t n = r->value.length < sizeof r->buffer ? r->value.length : sizeof r->buffer;
        for (size_t i = 0; i < n && used < size; i++)
            used += ksnprintf(out + used, size - used, " %02x", r->buffer[i]);
        if (used < size)
            ksnprintf(out + used, size - used, "%s }", n < r->value.length ? " ..." : "");
    }
}

/* ---- the namespace ----------------------------------------------------------------------- */

struct tree_walk {
    void (*line)(const char *text, void *context);
    void *context;
    long count;
};

static ACPI_STATUS tree_object(ACPI_HANDLE handle, UINT32 level, void *context, void **ret)
{
    (void)level;
    (void)ret;
    struct tree_walk *w = context;
    char path[160], text[200];
    aml_node_path(handle, path, sizeof path);
    ACPI_OBJECT_TYPE type = ACPI_TYPE_ANY;
    AcpiGetType(handle, &type);
    size_t used = ksnprintf(text, sizeof text, "%s  %s", path, AcpiUtGetTypeName(type));
    if (type == ACPI_TYPE_METHOD) {
        ACPI_NAMESPACE_NODE *node = AcpiNsValidateHandle(handle);
        if (node != NULL && node->Object != NULL && used < sizeof text)
            ksnprintf(text + used, sizeof text - used, " (%u argument%s)",
                      node->Object->Method.ParamCount,
                      node->Object->Method.ParamCount == 1 ? "" : "s");
    }
    w->line(text, w->context);
    w->count++;
    return AE_OK;
}

long acpi_aml_tree(const char *path, void (*line)(const char *text, void *context),
                   void *context)
{
    if (state != AML_RUNNING)
        return -ENODEV;
    ACPI_HANDLE start = ACPI_ROOT_OBJECT;
    if (path != NULL && path[0] != '\0' && strcmp(path, "\\") != 0) {
        if (strlen(path) > 200 || ACPI_FAILURE(AcpiGetHandle(NULL, (char *)path, &start)))
            return -ENOENT;
    }
    struct tree_walk w = { line, context, 0 };
    if (start != ACPI_ROOT_OBJECT)
        tree_object(start, 0, &w, NULL);
    AcpiWalkNamespace(ACPI_TYPE_ANY, start, ACPI_UINT32_MAX, tree_object, NULL, &w, NULL);
    return w.count;
}

/* ---- acpi devices: the objects worth knowing about ---------------------- */

static const struct {
    const char *hid;
    const char *what;
} device_kinds[] = {
    { "PNP0C0A",  "battery" },
    { "ACPI0003", "AC adapter (charger)" },
    { "PNP0C0D",  "lid" },
    { "PNP0C0C",  "power button" },
    { "PNP0C0E",  "sleep button" },
    { "PNP0C09",  "embedded controller" },
    { "PNP0C0B",  "fan" },
    { "INT3400",  "Intel thermal framework" },
    { "INT3403",  "Intel thermal sensor" },
    { "INTC1043", "Intel thermal sensor" },     /* the same, Tiger Lake on (thermal.c) */
    { "INTC1046", "Intel thermal sensor" },
    { "INTC1062", "Intel thermal sensor" },
    { "INTC10A1", "Intel thermal sensor" },
    { "PNP0C14",  "WMI (vendor extras)" },
    { "PNP0C02",  NULL },               /* motherboard resources: too many */
};

struct each_walk {
    void (*found)(const char *what, const char *path, void *context);
    void *context;
    long count;
};

struct device_walk {
    const char *what;
    struct each_walk *w;
};

static ACPI_STATUS device_found(ACPI_HANDLE handle, UINT32 level, void *context, void **ret)
{
    (void)level;
    (void)ret;
    struct device_walk *d = context;
    char path[160];
    aml_node_path(handle, path, sizeof path);
    d->w->found(d->what, path, d->w->context);
    d->w->count++;
    return AE_OK;
}

static ACPI_STATUS thermal_found(ACPI_HANDLE handle, UINT32 level, void *context, void **ret)
{
    struct device_walk d = { "thermal zone", context };
    return device_found(handle, level, &d, ret);
}

/* A _BCL method: its device is a display with a backlight. */
static ACPI_STATUS backlight_found(ACPI_HANDLE handle, UINT32 level, void *context, void **ret)
{
    (void)level;
    (void)ret;
    ACPI_NAMESPACE_NODE *node = AcpiNsValidateHandle(handle);
    if (node == NULL || !ACPI_COMPARE_NAMESEG(node->Name.Ascii, "_BCL"))
        return AE_OK;
    ACPI_HANDLE parent;
    if (ACPI_FAILURE(AcpiGetParent(handle, &parent)))
        return AE_OK;
    struct device_walk d = { "display backlight", context };
    return device_found(parent, 0, &d, NULL);
}

long acpi_aml_devices_each(void (*found)(const char *what, const char *path, void *context),
                           void *context)
{
    if (state != AML_RUNNING)
        return -ENODEV;
    struct each_walk w = { found, context, 0 };
    for (size_t i = 0; i < sizeof device_kinds / sizeof device_kinds[0]; i++) {
        if (device_kinds[i].what == NULL)
            continue;
        struct device_walk d = { device_kinds[i].what, &w };
        /* Present ones only: AcpiGetDevices checks _STA. */
        AcpiGetDevices((char *)device_kinds[i].hid, device_found, &d, NULL);
    }
    AcpiWalkNamespace(ACPI_TYPE_THERMAL, ACPI_ROOT_OBJECT, ACPI_UINT32_MAX, thermal_found,
                      NULL, &w, NULL);
    AcpiWalkNamespace(ACPI_TYPE_METHOD, ACPI_ROOT_OBJECT, ACPI_UINT32_MAX, backlight_found,
                      NULL, &w, NULL);
    return w.count;
}

static void device_line(const char *what, const char *path, void *context)
{
    struct tree_walk *w = context;
    char text[220];
    ksnprintf(text, sizeof text, "%-22s %s", what, path);
    w->line(text, w->context);
    w->count++;
}

long acpi_aml_devices(void (*line)(const char *text, void *context), void *context)
{
    struct tree_walk w = { line, context, 0 };
    long n = acpi_aml_devices_each(device_line, &w);
    return n < 0 ? n : w.count;
}
