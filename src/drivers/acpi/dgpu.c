/*
 * dgpu.c - switching the discrete NVIDIA GPU off, the default since the
 * owner's Legion measurement (`dgpu=on` keeps it powered). See dgpu.h for
 * why and what; here is how.
 *
 * THE SEQUENCE (PCI Bus Power Management 1.2 section 5; ACPI 6.5 sections
 * 7.2 and 7.3; Linux does the same in drivers/pci/pci.c, pci_set_power_state
 * with D3cold, and drivers/acpi/power.c - read for the order, not copied):
 *   1. each NVIDIA function, highest function number first (function 0
 *      last: it governs the others on some devices): PMCSR's PowerState
 *      field to 3 (D3hot), wait 10 ms (the PM spec's D3hot delay), read it
 *      back. A function without a PM capability, or one that does not
 *      reach D3hot, stops the sequence: cutting the power of a device
 *      that is still in D0 is what the spec forbids.
 *   2. the root port above the GPU (the bridge whose secondary bus is the
 *      GPU's): its ACPI node is the device under the host bridge (PNP0A08
 *      or PNP0A03, matching _BBN) whose _ADR is (slot << 16 | function).
 *      The port to D3hot the same way, then its _PS3 if it has one.
 *   3. its _PR3, a package of references to power resources: each one's
 *      _OFF, in reverse order, if its _STA says it is on and no other
 *      device in the namespace names it in its _PR0 (a shared resource
 *      stays on; the spec's reference counting, for the one case we do);
 *      then its _STA must read 0.
 *   4. the functions are marked powered off for pci.c: never touched again.
 * There is no way back in this boot except _ON (the tests do it on the test
 * SSDT's fake port): Kovalen has no driver that would use the GPU.
 *
 * Every step logs; anything unexpected ends the sequence with a reason
 * (dgpu_last_report). AML errors are ACPICA's to log and count.
 */
#include "drivers/acpi/dgpu.h"
#include "drivers/acpi/aml_internal.h"
#include "drivers/pci.h"
#include "drivers/pci_msi.h"
#include "boot/boot_info.h"
#include "sched/thread.h"
#include "sync/mutex.h"
#include "lib/klog.h"
#include "lib/format.h"
#include "lib/string.h"
#include "lib/errno.h"

#define PCI_CAP_PM          0x01
#define PMCSR_STATE_MASK    0x0003u
#define PMCSR_PME_STATUS    0x8000u     /* write-1-to-clear: never written 1 */
#define D3HOT               3u
#define D3HOT_DELAY_MS      10
#define PR3_MAX             8           /* resources in one _PR3            */

static struct mutex lock = MUTEX_INIT(lock, "dgpu");
static struct dgpu_report report;

bool dgpu_off_requested(void)
{
    /* Off unless the command line says `dgpu=on` (dgpu.h, DEFAULT). The
     * old `dgpu=off` is still accepted and changes nothing. */
    return !boot_cmdline_has("dgpu=on");
}

void dgpu_last_report(struct dgpu_report *out)
{
    mutex_lock(&lock);
    *out = report;
    mutex_unlock(&lock);
}

size_t dgpu_hold_off(void)
{
    if (!dgpu_off_requested())
        return 0;
    size_t held = 0;
    for (size_t i = 0; i < pci_device_count(); i++) {
        const struct pci_device *d = pci_device_at(i);
        if (d->vendor_id != DGPU_VENDOR_NVIDIA)
            continue;
        pci_hold_off(d, true);
        held++;
        klog_info("dGPU: %02x:%02x.%u (NVIDIA %04x, %s) is kept from every driver (dgpu=on keeps it)",
                  d->bus, d->slot, d->function, d->device_id, pci_class_name(d));
    }
    if (held == 0)                      /* most machines, and every VM */
        klog_detail("dGPU: no NVIDIA function on the PCI bus: nothing to power off");
    return held;
}

/* ---- PCI power management -------------------------------------------------- */

/* d to D3hot through its PM capability; true if it reads D3hot after the
 * delay. */
static bool to_d3hot(const struct pci_device *d)
{
    uint8_t pm = pci_find_capability(d, PCI_CAP_PM);
    if (pm == 0) {
        klog_warn("dGPU: %02x:%02x.%u has no power management capability", d->bus, d->slot,
                  d->function);
        return false;
    }
    uint8_t at = (uint8_t)(pm + 4);
    uint16_t pmcsr = pci_read16(d, at);
    if (pmcsr == 0xFFFF)
        return false;                   /* gone */
    if ((pmcsr & PMCSR_STATE_MASK) != D3HOT)
        pci_write16(d, at, (uint16_t)((pmcsr & ~(PMCSR_STATE_MASK | PMCSR_PME_STATUS)) | D3HOT));
    thread_sleep_ms(D3HOT_DELAY_MS);
    uint16_t now = pci_read16(d, at);
    bool ok = now != 0xFFFF && (now & PMCSR_STATE_MASK) == D3HOT;
    klog_detail("dGPU: %02x:%02x.%u PMCSR %04x -> %04x: %s", d->bus, d->slot, d->function,
                pmcsr, now, ok ? "D3hot" : "did not reach D3hot");
    return ok;
}

/* The bridge whose secondary bus is `bus`; NULL if none. */
static const struct pci_device *bridge_above(uint8_t bus)
{
    for (size_t i = 0; i < pci_device_count(); i++) {
        const struct pci_device *b = pci_device_at(i);
        if (b->header_type == 1 && ((pci_read32(b, 0x18) >> 8) & 0xFF) == bus)
            return b;
    }
    return NULL;
}

/* ---- the root port's ACPI node ----------------------------------------------- */

static bool eval_integer(ACPI_HANDLE handle, const char *name, UINT64 *value)
{
    ACPI_OBJECT object;
    ACPI_BUFFER buffer = { sizeof object, &object };
    if (ACPI_FAILURE(AcpiEvaluateObjectTyped(handle, (char *)name, NULL, &buffer,
                                             ACPI_TYPE_INTEGER)))
        return false;
    *value = object.Integer.Value;
    return true;
}

struct port_search {
    const struct pci_device *port;
    ACPI_HANDLE found;
};

/* A host bridge: is it the port's bus, and which child has the port's _ADR? */
static ACPI_STATUS host_bridge_found(ACPI_HANDLE bridge, UINT32 level, void *context,
                                     void **ret)
{
    (void)level;
    (void)ret;
    struct port_search *s = context;
    if (s->found != NULL)
        return AE_OK;
    UINT64 bbn = 0;
    (void)eval_integer(bridge, "_BBN", &bbn);   /* none: bus 0 (ACPI 6.5 6.5.5) */
    if (bbn != s->port->bus)
        return AE_OK;
    UINT64 want = (UINT64)s->port->slot << 16 | s->port->function;
    ACPI_HANDLE child = NULL;
    for (int guard = 0; guard < 256; guard++) {
        if (ACPI_FAILURE(AcpiGetNextObject(ACPI_TYPE_DEVICE, bridge, child, &child)))
            break;
        UINT64 adr;
        if (eval_integer(child, "_ADR", &adr) && adr == want) {
            s->found = child;
            break;
        }
    }
    return AE_OK;
}

static ACPI_HANDLE port_node(const struct pci_device *port)
{
    struct port_search s = { port, NULL };
    AcpiGetDevices("PNP0A08", host_bridge_found, &s, NULL);
    if (s.found == NULL)
        AcpiGetDevices("PNP0A03", host_bridge_found, &s, NULL);
    return s.found;
}

/* ---- power resources ---------------------------------------------------------- */

/* Is `node` `ancestor` or below it? */
static bool is_under(ACPI_HANDLE node, ACPI_HANDLE ancestor)
{
    for (int depth = 0; node != NULL && depth < 64; depth++) {
        if (node == ancestor)
            return true;
        ACPI_HANDLE parent;
        if (ACPI_FAILURE(AcpiGetParent(node, &parent)))
            return false;
        node = parent;
    }
    return false;
}

/* The references of a package method or name (`what`, e.g. "_PR3") of
 * `device`, up to `max`: how many, -ENOENT if there is none, -EIO if it is
 * not a package of references. */
static int references(ACPI_HANDLE device, const char *what, ACPI_HANDLE *out, int max)
{
    ACPI_HANDLE h;
    if (ACPI_FAILURE(AcpiGetHandle(device, (char *)what, &h)))
        return -ENOENT;
    ACPI_BUFFER buffer = { ACPI_ALLOCATE_BUFFER, NULL };
    if (ACPI_FAILURE(AcpiEvaluateObject(device, (char *)what, NULL, &buffer)))
        return -EIO;
    const ACPI_OBJECT *p = buffer.Pointer;
    int n = 0, err = 0;
    if (p == NULL || p->Type != ACPI_TYPE_PACKAGE) {
        err = -EIO;
    } else {
        for (UINT32 i = 0; i < p->Package.Count; i++) {
            const ACPI_OBJECT *e = &p->Package.Elements[i];
            if (e->Type != ACPI_TYPE_LOCAL_REFERENCE || e->Reference.Handle == NULL) {
                err = -EIO;
                break;
            }
            if (n < max)
                out[n++] = e->Reference.Handle;
        }
    }
    ACPI_FREE(buffer.Pointer);
    return err != 0 ? err : n;
}

struct shared_search {
    ACPI_HANDLE resource, port;
    bool shared;
    char who[48];
};

/* Does a device outside the port name the resource in its _PR0 (it needs
 * it on while in D0)? */
static ACPI_STATUS check_pr0(ACPI_HANDLE device, UINT32 level, void *context, void **ret)
{
    (void)level;
    (void)ret;
    struct shared_search *s = context;
    if (s->shared || is_under(device, s->port))
        return AE_OK;
    ACPI_HANDLE refs[PR3_MAX];
    int n = references(device, "_PR0", refs, PR3_MAX);
    for (int i = 0; i < n; i++) {
        if (refs[i] == s->resource) {
            s->shared = true;
            aml_node_path(device, s->who, sizeof s->who);
            return AE_CTRL_TERMINATE;
        }
    }
    return AE_OK;
}

static bool resource_on(ACPI_HANDLE resource, bool *on)
{
    UINT64 sta;
    if (!eval_integer(resource, "_STA", &sta))
        return false;
    *on = (sta & 1) != 0;
    return true;
}

/* The _PR3 resources of `port`: off (reverse order) or on (in order). */
static int port_power(ACPI_HANDLE port, bool on, uint32_t *count)
{
    ACPI_HANDLE res[PR3_MAX];
    int n = references(port, "_PR3", res, PR3_MAX);
    *count = n > 0 ? (uint32_t)n : 0;
    if (n < 0)
        return n;
    if (n == 0)
        return -ENOENT;
    int done = 0;
    for (int k = 0; k < n; k++) {
        ACPI_HANDLE r = on ? res[k] : res[n - 1 - k];
        char path[48];
        aml_node_path(r, path, sizeof path);
        bool is_on;
        if (!resource_on(r, &is_on)) {
            klog_warn("dGPU: power resource %s has no usable _STA", path);
            return -EIO;
        }
        if (is_on != on) {
            if (!on) {
                struct shared_search s = { .resource = r, .port = port };
                AcpiWalkNamespace(ACPI_TYPE_DEVICE, ACPI_ROOT_OBJECT, ACPI_UINT32_MAX, check_pr0,
                                  NULL, &s, NULL);
                if (s.shared) {
                    klog_warn("dGPU: power resource %s is also needed by %s (its _PR0): "
                              "left on", path, s.who);
                    return -EBUSY;
                }
            }
            ACPI_STATUS st = AcpiEvaluateObject(r, on ? "_ON" : "_OFF", NULL, NULL);
            if (ACPI_FAILURE(st)) {
                klog_warn("dGPU: %s.%s failed (%s)", path, on ? "_ON" : "_OFF",
                          AcpiFormatException(st));
                return -EIO;
            }
            if (!resource_on(r, &is_on) || is_on != on) {
                klog_warn("dGPU: power resource %s still reads %s after %s", path,
                          on ? "off" : "on", on ? "_ON" : "_OFF");
                return -EIO;
            }
        }
        klog_detail("dGPU: power resource %s is %s", path, on ? "on" : "off");
        done++;
    }
    return done;
}

int dgpu_port_power(const char *port_path, bool on)
{
    if (!acpi_aml_running())
        return -ENODEV;
    ACPI_HANDLE port;
    if (port_path == NULL || ACPI_FAILURE(AcpiGetHandle(NULL, (char *)port_path, &port)))
        return -ENOENT;
    uint32_t count;
    mutex_lock(&lock);
    int result = port_power(port, on, &count);
    mutex_unlock(&lock);
    return result;
}

/* ---- the whole sequence ---------------------------------------------------------- */

static void stop(const char *why)
{
    strlcpy(report.why, why, sizeof report.why);
    klog_warn("dGPU: not powered off: %s", why);
}

void dgpu_power_off(void)
{
    if (!dgpu_off_requested())
        return;
    mutex_lock(&lock);
    memset(&report, 0, sizeof report);
    /* The functions, highest number first; all on one bus (one GPU). */
    const struct pci_device *gpu[8];
    uint32_t n = 0;
    for (size_t i = 0; i < pci_device_count() && n < 8; i++) {
        const struct pci_device *d = pci_device_at(i);
        if (d->vendor_id == DGPU_VENDOR_NVIDIA && pci_held_off(d) && !pci_powered_off(d))
            gpu[n++] = d;
    }
    report.functions = n;
    if (n == 0) {
        mutex_unlock(&lock);
        return;                         /* dgpu_hold_off said so already */
    }
    for (uint32_t i = 1; i < n; i++) {
        if (gpu[i]->bus != gpu[0]->bus || gpu[i]->slot != gpu[0]->slot) {
            stop("its functions are not in one slot (more than one NVIDIA device)");
            mutex_unlock(&lock);
            return;
        }
    }
    for (uint32_t k = 0; k < n; k++) {
        /* By function number, highest first. */
        const struct pci_device *d = NULL;
        for (uint32_t i = 0; i < n; i++)
            if (gpu[i] != NULL && (d == NULL || gpu[i]->function > d->function))
                d = gpu[i];
        for (uint32_t i = 0; i < n; i++)
            if (gpu[i] == d)
                gpu[i] = NULL;
        if (to_d3hot(d))
            report.in_d3hot++;
    }
    if (report.in_d3hot != n) {
        stop("a function did not reach D3hot: its power is not cut");
        mutex_unlock(&lock);
        return;
    }
    /* Find them again (gpu[] was used up above). */
    const struct pci_device *first = NULL;
    for (size_t i = 0; i < pci_device_count() && first == NULL; i++) {
        const struct pci_device *d = pci_device_at(i);
        if (d->vendor_id == DGPU_VENDOR_NVIDIA && pci_held_off(d))
            first = d;
    }
    if (!acpi_aml_running()) {
        stop("in D3hot only: the AML interpreter is off, so the root port's _PR3 can't run");
        mutex_unlock(&lock);
        return;
    }
    const struct pci_device *port = bridge_above(first->bus);
    ACPI_HANDLE node = port != NULL ? port_node(port) : NULL;
    if (node == NULL) {
        stop(port == NULL ? "in D3hot only: no bridge above it"
                          : "in D3hot only: its root port has no ACPI node (_ADR)");
        mutex_unlock(&lock);
        return;
    }
    report.port_found = true;
    aml_node_path(node, report.port_path, sizeof report.port_path);
    klog_info("dGPU: its root port is %02x:%02x.%u, %s", port->bus, port->slot,
              port->function, report.port_path);
    ACPI_HANDLE pr3;
    if (ACPI_FAILURE(AcpiGetHandle(node, "_PR3", &pr3))) {
        stop("in D3hot only: its root port has no _PR3 (no D3cold)");
        mutex_unlock(&lock);
        return;
    }
    report.port_d3hot = to_d3hot(port);
    if (!report.port_d3hot) {
        stop("its root port did not reach D3hot: its power resources are left on");
        mutex_unlock(&lock);
        return;
    }
    ACPI_HANDLE ps3;
    if (ACPI_SUCCESS(AcpiGetHandle(node, "_PS3", &ps3))) {
        ACPI_STATUS st = AcpiEvaluateObject(node, "_PS3", NULL, NULL);
        if (ACPI_FAILURE(st)) {
            char why[96];
            ksnprintf(why, sizeof why, "its root port's _PS3 failed (%s)",
                      AcpiFormatException(st));
            stop(why);
            mutex_unlock(&lock);
            return;
        }
    }
    int off = port_power(node, false, &report.resources);
    if (off < 0) {
        char why[96];
        ksnprintf(why, sizeof why, "its root port's _PR3 resources were not all switched off (%s)",
                  error_name(off));
        stop(why);
        mutex_unlock(&lock);
        return;
    }
    report.resources_off = (uint32_t)off;
    /* Off: never touched again. */
    for (size_t i = 0; i < pci_device_count(); i++) {
        const struct pci_device *d = pci_device_at(i);
        if (d->vendor_id == DGPU_VENDOR_NVIDIA && pci_held_off(d))
            pci_set_powered_off(d, true);
    }
    report.powered_off = true;
    mutex_unlock(&lock);
    klog_ok("dGPU: powered off (D3cold): %u function(s) in D3hot, root port %s, %u power "
            "resource(s) off", report.functions, report.port_path, report.resources_off);
}
