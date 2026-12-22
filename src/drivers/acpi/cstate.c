/*
 * cstate.c - _OSC/_PDC and _CST of the processor objects. See cstate.h.
 */
#include "drivers/acpi/cstate.h"
#include "drivers/acpi/aml_internal.h"
#include "sync/mutex.h"
#include "lib/klog.h"
#include "lib/string.h"
#include "lib/errno.h"

#define PROCESSORS_MAX 64

/* 4077A616-290C-47BE-9EBD-D87058713953, as ToUUID lays it out. */
static const uint8_t processor_uuid[16] = {
    0x16, 0xA6, 0x77, 0x40, 0x0C, 0x29, 0xBE, 0x47,
    0x9E, 0xBD, 0xD8, 0x70, 0x58, 0x71, 0x39, 0x53,
};

uint32_t acpi_cstate_caps(bool mwait)
{
    uint32_t caps = ACPI_PDC_C_C1_HALT | ACPI_PDC_SMP_C1PT | ACPI_PDC_SMP_C2C3;
    if (mwait)
        caps |= ACPI_PDC_C_C1_FFH | ACPI_PDC_C_C2C3_FFH;
    return caps;
}

static bool has_method(ACPI_HANDLE handle, const char *name)
{
    ACPI_HANDLE child;
    return ACPI_SUCCESS(AcpiGetHandle(handle, (char *)name, &child));
}

static int tell(ACPI_HANDLE handle, uint32_t caps)
{
    if (has_method(handle, "_OSC")) {
        uint32_t words[2] = { 0, caps };        /* no query: the real thing */
        ACPI_OBJECT args[4] = {
            { .Buffer = { ACPI_TYPE_BUFFER, sizeof processor_uuid, (uint8_t *)processor_uuid } },
            { .Integer = { ACPI_TYPE_INTEGER, 1 } },
            { .Integer = { ACPI_TYPE_INTEGER, 2 } },
            { .Buffer = { ACPI_TYPE_BUFFER, sizeof words, (uint8_t *)words } },
        };
        ACPI_OBJECT_LIST list = { 4, args };
        ACPI_BUFFER result = { ACPI_ALLOCATE_BUFFER, NULL };
        ACPI_STATUS status = AcpiEvaluateObject(handle, "_OSC", &list, &result);
        if (ACPI_FAILURE(status)) {
            aml_count_error();
            return -EIO;
        }
        int rc = 1;
        const ACPI_OBJECT *o = result.Pointer;
        /* Bits 1-3 of the first word: failure, unknown UUID, unknown
         * revision. (Bit 4, "some capabilities masked", is fine.) */
        if (o != NULL && o->Type == ACPI_TYPE_BUFFER && o->Buffer.Length >= 4) {
            uint32_t first;
            memcpy(&first, o->Buffer.Pointer, 4);
            if (first & 0xE)
                rc = -EIO;
        }
        if (result.Pointer != NULL)
            ACPI_FREE(result.Pointer);
        return rc;
    }
    if (has_method(handle, "_PDC")) {
        uint32_t words[3] = { 1, 1, caps };     /* revision, count, caps */
        ACPI_OBJECT arg = { .Buffer = { ACPI_TYPE_BUFFER, sizeof words, (uint8_t *)words } };
        ACPI_OBJECT_LIST list = { 1, &arg };
        ACPI_STATUS status = AcpiEvaluateObject(handle, "_PDC", &list, NULL);
        if (ACPI_FAILURE(status)) {
            aml_count_error();
            return -EIO;
        }
        return 2;
    }
    return -ENOENT;
}

static int handle_of(const char *path, ACPI_HANDLE *out)
{
    if (!acpi_aml_running())
        return -ENODEV;
    if (path == NULL || path[0] == '\0' || strlen(path) > 200)
        return -EINVAL;
    ACPI_STATUS status = AcpiGetHandle(NULL, (char *)path, out);
    if (status == AE_NOT_FOUND)
        return -ENOENT;
    return ACPI_FAILURE(status) ? -EINVAL : 0;
}

int acpi_cstate_tell(const char *path, uint32_t caps)
{
    ACPI_HANDLE h;
    int rc = handle_of(path, &h);
    return rc < 0 ? rc : tell(h, caps);
}

/* ---- _CST ------------------------------------------------------------------ */

#define GAS_DESCRIPTOR      0x82    /* a Generic Register descriptor      */
#define SPACE_SYSTEM_IO     0x01
#define SPACE_FFH           0x7F
#define FFH_VENDOR_INTEL    0x01
#define FFH_CLASS_C1_HALT   0x01
#define FFH_CLASS_MWAIT     0x02

/* One _CST entry: Package { Buffer (the register), Integer type, Integer
 * latency (us), Integer power (mW) }. False: not one Kovalen uses. */
static bool parse_entry(const ACPI_OBJECT *e, struct idle_state *out)
{
    if (e->Type != ACPI_TYPE_PACKAGE || e->Package.Count < 4)
        return false;
    const ACPI_OBJECT *reg = &e->Package.Elements[0];
    const ACPI_OBJECT *type = &e->Package.Elements[1];
    const ACPI_OBJECT *latency = &e->Package.Elements[2];
    if (reg->Type != ACPI_TYPE_BUFFER || type->Type != ACPI_TYPE_INTEGER ||
        latency->Type != ACPI_TYPE_INTEGER)
        return false;
    const uint8_t *b = reg->Buffer.Pointer;
    if (b == NULL || reg->Buffer.Length < 15 || b[0] != GAS_DESCRIPTOR ||
        (uint32_t)(b[1] | b[2] << 8) < 12)
        return false;
    uint8_t space = b[3], width = b[4], offset = b[5];
    uint64_t address;
    memcpy(&address, b + 7, 8);
    uint64_t t = type->Integer.Value;
    if (t < 1 || t > 3 || latency->Integer.Value > 100000)
        return false;
    memset(out, 0, sizeof *out);
    out->acpi_type = (uint32_t)t;
    out->latency_us = (uint32_t)latency->Integer.Value;
    if (space == SPACE_FFH && width == FFH_VENDOR_INTEL && offset == FFH_CLASS_MWAIT) {
        if (address > 0xFF)
            return false;
        out->hint = (uint32_t)address;
    } else if ((space == SPACE_FFH && offset == FFH_CLASS_C1_HALT && t == 1) ||
               (space == SPACE_SYSTEM_IO && t == 1)) {
        out->hint = IDLE_HLT;           /* C1 is `hlt` */
    } else {
        return false;                   /* I/O-port C2/C3: not used (K202) */
    }
    cpu_idle_hint_name(out->hint, out->name, sizeof out->name);
    out->target_us = out->latency_us > 0 ? 2 * out->latency_us : 1;
    return true;
}

static int parse_cst(const ACPI_OBJECT *o, struct idle_table *out, uint32_t *skipped)
{
    memset(out, 0, sizeof *out);
    out->source = HWINFO_IDLE_CST;
    uint32_t left_out = 0;
    if (o == NULL || o->Type != ACPI_TYPE_PACKAGE || o->Package.Count < 2 ||
        o->Package.Elements[0].Type != ACPI_TYPE_INTEGER)
        return -EINVAL;
    uint64_t count = o->Package.Elements[0].Integer.Value;
    if (count > o->Package.Count - 1)
        count = o->Package.Count - 1;
    for (uint64_t i = 1; i <= count; i++) {
        struct idle_state s;
        if (out->count < IDLE_STATES_MAX && parse_entry(&o->Package.Elements[i], &s))
            out->states[out->count++] = s;
        else
            left_out++;
    }
    if (skipped != NULL)
        *skipped = left_out;
    return (int)out->count;
}

static int read_cst(ACPI_HANDLE handle, struct idle_table *out, uint32_t *skipped)
{
    memset(out, 0, sizeof *out);
    if (skipped != NULL)
        *skipped = 0;
    if (!has_method(handle, "_CST"))
        return -ENOENT;
    ACPI_BUFFER result = { ACPI_ALLOCATE_BUFFER, NULL };
    ACPI_STATUS status = AcpiEvaluateObject(handle, "_CST", NULL, &result);
    if (ACPI_FAILURE(status)) {
        aml_count_error();
        return -EIO;
    }
    int rc = parse_cst(result.Pointer, out, skipped);
    if (result.Pointer != NULL)
        ACPI_FREE(result.Pointer);
    return rc;
}

int acpi_cstate_read(const char *path, struct idle_table *out, uint32_t *skipped)
{
    ACPI_HANDLE h;
    int rc = handle_of(path, &h);
    if (rc < 0) {
        memset(out, 0, sizeof *out);
        return rc;
    }
    return read_cst(h, out, skipped);
}

/* ---- at boot, and when the firmware says the states changed ------------ */

struct processors {
    ACPI_HANDLE handles[PROCESSORS_MAX];
    uint32_t count;
};

static ACPI_STATUS processor_found(ACPI_HANDLE handle, UINT32 level, void *context, void **ret)
{
    (void)level;
    (void)ret;
    struct processors *p = context;
    for (uint32_t i = 0; i < p->count; i++)
        if (p->handles[i] == handle)
            return AE_OK;
    if (p->count < PROCESSORS_MAX)
        p->handles[p->count++] = handle;
    return AE_OK;
}

/*
 * The state the notifications work on (K258). `found` is written once,
 * by acpi_cstates_init, before `watching` is set; after that only read.
 * `source` (the processor whose _CST is in force, NULL: none yet) and the
 * re-reading itself are under state_lock, a mutex: evaluating _CST runs
 * AML, which may sleep. The notify worker (acpi_os.c) calls
 * acpi_cstate_notify one notification at a time; a burst (the firmware
 * notifies every processor, \_SB.PR00-PR19) is folded into one re-read:
 * the first sets `cst_pending` and queues the work behind the rest of the
 * burst, the others find it set.
 */
static struct processors found;
static volatile bool watching;
static struct mutex state_lock = MUTEX_INIT(state_lock, "acpi cstate");
static ACPI_HANDLE source;              /* under state_lock */
static ACPI_HANDLE boot_source;         /* under state_lock */
static ACPI_HANDLE test_object;         /* under state_lock: also watched */
static bool told_failed;                /* _OSC/_PDC failed: no _CST at all */
static volatile uint32_t cst_pending, ppc_pending;
static int64_t last_ppc = -2;           /* under state_lock: -1 none, -2 not read */
static struct acpi_cstate_counts counts;   /* under state_lock */

/* Read `h`'s _CST, keep what this processor can do. The usable count,
 * or the error (as acpi_cstate_read); `listed`: entries the firmware gave. */
static int read_filtered(ACPI_HANDLE h, struct idle_table *t, uint32_t *listed,
                         uint32_t *skipped)
{
    int rc = read_cst(h, t, skipped);
    if (rc < 0)
        return rc;
    *listed = t->count + *skipped;
    struct idle_features f;
    cpu_idle_features_now(&f);
    cpu_idle_filter(&f, t);
    return (int)t->count;
}

static bool same_table(const struct idle_table *a, const struct idle_table *b)
{
    if (a->count != b->count || a->source != b->source)
        return false;
    for (uint32_t i = 0; i < a->count && i < IDLE_STATES_MAX; i++)
        if (a->states[i].hint != b->states[i].hint ||
            a->states[i].latency_us != b->states[i].latency_us ||
            a->states[i].target_us != b->states[i].target_us ||
            a->states[i].acpi_type != b->states[i].acpi_type)
            return false;
    return true;
}

/* Notify 0x81 ("C-states changed"): read the _CST again and use it if it
 * is different. With no source yet (none at boot), look again for the
 * first processor that has one: firmware may add it on a change. Hostile
 * AML stays harmless: parse_cst checks every entry, and a _CST that
 * can't be read keeps the table in force (said once in the log). */
static void reread_locked(void)
{
    if (told_failed || cpu_idle_halt_only())
        return;
    counts.rereads++;
    struct idle_table t;
    uint32_t listed = 0, skipped = 0;
    int rc = -ENOENT;
    ACPI_HANDLE from = source;
    if (from != NULL) {
        rc = read_filtered(from, &t, &listed, &skipped);
    } else {
        for (uint32_t i = 0; i < found.count && rc == -ENOENT; i++) {
            rc = read_filtered(found.handles[i], &t, &listed, &skipped);
            if (rc != -ENOENT)
                from = found.handles[i];
        }
    }
    char path[96] = "the processors";
    if (from != NULL)
        aml_node_path(from, path, sizeof path);
    if (rc < 0) {
        counts.failed++;
        if (rc != -ENOENT)
            klog_warn("CPU idle: %s._CST could not be read again after the firmware's "
                      "notice: the states in force stay", path);
        return;
    }
    if (rc == 0) {
        counts.failed++;
        klog_warn("CPU idle: %s._CST lists nothing usable now: the states in force stay",
                  path);
        return;
    }
    struct idle_table now;
    cpu_idle_table(&now);
    if (same_table(&now, &t)) {
        counts.unchanged++;
        return;
    }
    if (!cpu_idle_install(&t)) {
        counts.failed++;
        return;
    }
    counts.installed++;
    source = from;
    klog_info("CPU idle: the firmware changed its C-states: %s._CST lists %u, %u usable here",
              path, listed, t.count);
}

static void cst_work(void *context)
{
    (void)context;
    /* Cleared first: a notice that comes while we read queues another. */
    __atomic_store_n(&cst_pending, 0, __ATOMIC_SEQ_CST);
    mutex_lock(&state_lock);
    reread_locked();
    mutex_unlock(&state_lock);
}

/* Notify 0x80 ("performance capabilities changed"): the firmware's limit
 * on the P-states, _PPC (an index into _PSS; 0 the fastest). Kovalen
 * leaves the clock to the processor (HWP, cpu_power.h) and tells the
 * firmware nothing about P-states, so the limit is not followed: it is
 * read and logged when it changes, for the record (K258 says what
 * following it would need). */
static void ppc_work(void *context)
{
    (void)context;
    __atomic_store_n(&ppc_pending, 0, __ATOMIC_SEQ_CST);
    mutex_lock(&state_lock);
    counts.ppc_notices++;
    ACPI_HANDLE h = source != NULL ? source : found.count > 0 ? found.handles[0] : NULL;
    int64_t ppc = -1;
    if (h != NULL && has_method(h, "_PPC")) {
        ACPI_OBJECT obj;
        ACPI_BUFFER result = { sizeof obj, &obj };
        ACPI_STATUS st = AcpiEvaluateObjectTyped(h, "_PPC", NULL, &result, ACPI_TYPE_INTEGER);
        if (ACPI_SUCCESS(st))
            ppc = obj.Integer.Value > 0xFFFF ? 0xFFFF : (int64_t)obj.Integer.Value;
        else
            aml_count_error();
    }
    if (ppc != last_ppc) {
        char path[96] = "no processor";
        if (h != NULL)
            aml_node_path(h, path, sizeof path);
        if (ppc < 0)
            klog_detail("CPU power: the firmware's performance notice: %s has no _PPC", path);
        else
            klog_info("CPU power: the firmware's performance limit: %s._PPC = %lld (0: no limit); "
                      "not followed, the processor's own clock control (HWP) stays",
                      path, (long long)ppc);
        last_ppc = ppc;
    }
    counts.ppc = ppc;
    mutex_unlock(&state_lock);
}

static bool watched(ACPI_HANDLE device)
{
    for (uint32_t i = 0; i < found.count; i++)
        if (found.handles[i] == device)
            return true;
    mutex_lock(&state_lock);
    bool test = test_object != NULL && device == test_object;
    mutex_unlock(&state_lock);
    return test;
}

/* Run `fn` once for a burst: queued behind the notices already waiting,
 * or here if the queue is full. */
static void once_per_burst(volatile uint32_t *pending, void (*fn)(void *))
{
    if (__atomic_exchange_n(pending, 1, __ATOMIC_SEQ_CST) != 0)
        return;
    if (ACPI_FAILURE(AcpiOsExecute(OSL_NOTIFY_HANDLER, fn, NULL)))
        fn(NULL);
}

bool acpi_cstate_notify(void *device, uint32_t value)
{
    if (value != 0x80 && value != 0x81)
        return false;
    if (!__atomic_load_n(&watching, __ATOMIC_ACQUIRE) || !watched(device))
        return false;
    mutex_lock(&state_lock);
    counts.notices++;
    mutex_unlock(&state_lock);
    once_per_burst(value == 0x81 ? &cst_pending : &ppc_pending,
                   value == 0x81 ? cst_work : ppc_work);
    return true;
}

void acpi_cstate_counts(struct acpi_cstate_counts *out)
{
    mutex_lock(&state_lock);
    *out = counts;
    mutex_unlock(&state_lock);
}

int acpi_cstate_test_source(const char *path)
{
    ACPI_HANDLE h = NULL;
    if (path != NULL) {
        int rc = handle_of(path, &h);
        if (rc < 0)
            return rc;
    }
    mutex_lock(&state_lock);
    test_object = h;
    source = h != NULL ? h : boot_source;
    mutex_unlock(&state_lock);
    __atomic_store_n(&watching, true, __ATOMIC_RELEASE);
    return 0;
}

void acpi_cstates_init(void)
{
    if (!acpi_aml_running() || cpu_idle_halt_only())
        return;
    found.count = 0;
    AcpiWalkNamespace(ACPI_TYPE_PROCESSOR, ACPI_ROOT_OBJECT, ACPI_UINT32_MAX, processor_found,
                      NULL, &found, NULL);
    AcpiGetDevices("ACPI0007", processor_found, &found, NULL);
    if (found.count == 0) {
        klog_detail("CPU idle: no processor objects in the firmware's tables");
        return;
    }
    /* 1. Tell the firmware, every processor (each may load its tables). */
    uint32_t caps = acpi_cstate_caps(cpu_idle_mwait_usable());
    uint32_t told = 0, failed = 0;
    for (uint32_t i = 0; i < found.count; i++) {
        int rc = tell(found.handles[i], caps);
        if (rc > 0)
            told++;
        else if (rc == -EIO)
            failed++;
    }
    char path[96];
    aml_node_path(found.handles[0], path, sizeof path);
    mutex_lock(&state_lock);
    /* From here, Notify 0x80/0x81 from these processors is heard: one
     * that comes while we read below waits for state_lock and reads
     * again after us (K258). */
    __atomic_store_n(&watching, true, __ATOMIC_RELEASE);
    if (failed > 0) {
        told_failed = true;
        mutex_unlock(&state_lock);
        klog_warn("CPU idle: _OSC/_PDC failed on %u of %u processors: the firmware's _CST is "
                  "not used", failed, found.count);
        return;
    }
    if (told > 0)
        cpu_idle_firmware_told();
    /* 2. The first processor that has a _CST. */
    struct idle_table t;
    uint32_t skipped = 0;
    int rc = -ENOENT;
    ACPI_HANDLE from = NULL;
    for (uint32_t i = 0; i < found.count && rc == -ENOENT; i++) {
        rc = read_cst(found.handles[i], &t, &skipped);
        if (rc != -ENOENT) {
            from = found.handles[i];
            aml_node_path(from, path, sizeof path);
        }
    }
    if (rc == -ENOENT) {
        mutex_unlock(&state_lock);
        klog_detail("CPU idle: %u processor objects (%s ...), %s; no _CST", found.count, path,
                    told > 0 ? "told by _OSC/_PDC" : "no _OSC/_PDC");
        return;
    }
    /* The one whose _CST a notice reads again (also after a failed read:
     * the firmware may mend it). */
    source = boot_source = from;
    if (rc < 0) {
        mutex_unlock(&state_lock);
        klog_warn("CPU idle: %s._CST could not be read: CPUID's states stay", path);
        return;
    }
    /* 3. What this processor can do. */
    uint32_t listed = t.count;
    struct idle_features f;
    cpu_idle_features_now(&f);
    cpu_idle_filter(&f, &t);
    /* Installed under state_lock: a notice's re-read can't come between
     * this read and its install with an older table. */
    if (t.count > 0)
        cpu_idle_install(&t);
    mutex_unlock(&state_lock);
    klog_info("CPU idle: %s._CST lists %u state(s); %u usable here%s%s", path, listed + skipped,
              t.count, skipped > 0 ? " (I/O-port entries skipped)" : "",
              !f.arat ? " (no ARAT: nothing deeper than C1E)" : "");
    klog_detail("CPU power: %s %s _PPC and %s _PSS (the firmware's P-state limit; not "
                "followed: K258)", path, has_method(from, "_PPC") ? "has" : "has no",
                has_method(from, "_PSS") ? "a" : "no");
}
