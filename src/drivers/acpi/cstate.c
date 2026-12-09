/*
 * cstate.c - _OSC/_PDC and _CST of the processor objects. See cstate.h.
 */
#include "drivers/acpi/cstate.h"
#include "drivers/acpi/aml_internal.h"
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
        return false;                   /* I/O-port C2/C3: not used (K197) */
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

/* ---- at boot ------------------------------------------------------------------ */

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

static struct processors found;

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
    if (failed > 0) {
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
    for (uint32_t i = 0; i < found.count && rc == -ENOENT; i++) {
        rc = read_cst(found.handles[i], &t, &skipped);
        if (rc != -ENOENT)
            aml_node_path(found.handles[i], path, sizeof path);
    }
    if (rc == -ENOENT) {
        klog_detail("CPU idle: %u processor objects (%s ...), %s; no _CST", found.count, path,
                    told > 0 ? "told by _OSC/_PDC" : "no _OSC/_PDC");
        return;
    }
    if (rc < 0) {
        klog_warn("CPU idle: %s._CST could not be read: CPUID's states stay", path);
        return;
    }
    /* 3. What this processor can do. */
    uint32_t listed = t.count;
    struct idle_features f;
    cpu_idle_features_now(&f);
    cpu_idle_filter(&f, &t);
    klog_info("CPU idle: %s._CST lists %u state(s); %u usable here%s%s", path, listed + skipped,
              t.count, skipped > 0 ? " (I/O-port entries skipped)" : "",
              !f.arat ? " (no ARAT: nothing deeper than C1E)" : "");
    if (t.count > 0)
        cpu_idle_install(&t);
}
