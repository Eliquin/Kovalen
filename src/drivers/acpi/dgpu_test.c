/*
 * dgpu_test.c - the dGPU power-off's ACPI half (dgpu.c, G6) on the test
 * SSDT's fake root port: \_SB.KPEG, whose _PR3 names the power resource
 * \_SB.KPG0 (on, as a firmware leaves a dGPU); its _ON/_OFF count in
 * \_SB.KTST.PGON/PGOF and its _STA follows them.
 *
 *   dgpu_port_power_switches_the_pr3_resources_off_and_on
 *       off: _OFF runs once and _STA reads 0; off again: nothing runs;
 *       on: _ON runs and _STA reads 1. A device without _PR3, an unknown
 *       path: refused.
 *   dgpu_without_an_nvidia_function_touches_nothing
 *       the test VM has no NVIDIA function (or `dgpu=on`): nothing is held off, no
 *       report.
 * The PCI half (PMCSR to D3hot, the root port's _ADR) needs an NVIDIA GPU:
 * the owner's Legion checks it (PLAN.md G6).
 */
#include "test/ktest.h"
#include "drivers/acpi/dgpu.h"
#include "drivers/acpi/aml.h"
#include "drivers/pci.h"
#include "lib/errno.h"

#define KPEG "\\_SB.KPEG"

static uint64_t ktst(const char *name)
{
    struct aml_result r;
    char path[24] = "\\_SB.KTST.";
    path[10] = name[0];
    path[11] = name[1];
    path[12] = name[2];
    path[13] = name[3];
    path[14] = '\0';
    if (acpi_aml_evaluate(path, NULL, 0, &r) != 0 || r.value.type != AML_INTEGER)
        return 0xDEAD;
    return r.value.integer;
}

KTEST(dgpu_port_power_switches_the_pr3_resources_off_and_on)
{
    if (!acpi_aml_running() || !acpi_aml_exists(KPEG))
        return;
    uint64_t on0 = ktst("PGON"), off0 = ktst("PGOF");
    KCHECK_EQ(ktst("PGST"), 1);                         /* left on, as firmware does */
    KCHECK_EQ(dgpu_port_power(KPEG, false), 1);
    KCHECK_EQ(ktst("PGST"), 0);
    KCHECK_EQ(ktst("PGOF"), off0 + 1);
    KCHECK_EQ(dgpu_port_power(KPEG, false), 1);         /* already off: no second _OFF */
    KCHECK_EQ(ktst("PGOF"), off0 + 1);
    KCHECK_EQ(dgpu_port_power(KPEG, true), 1);
    KCHECK_EQ(ktst("PGST"), 1);
    KCHECK_EQ(ktst("PGON"), on0 + 1);
    KCHECK_EQ(dgpu_port_power("\\_SB.KTST", false), (uint64_t)-ENOENT);   /* no _PR3 */
    KCHECK_EQ(dgpu_port_power("\\_SB.NONE", false), (uint64_t)-ENOENT);
}

KTEST(dgpu_without_an_nvidia_function_touches_nothing)
{
    /* Off is the default now, so this holds whenever the GPU is not
     * there (every test VM) or `dgpu=on` was given. */
    bool nvidia = false;
    for (size_t i = 0; i < pci_device_count(); i++)
        nvidia |= pci_device_at(i)->vendor_id == DGPU_VENDOR_NVIDIA;
    if (nvidia && dgpu_off_requested())
        return;
    for (size_t i = 0; i < pci_device_count(); i++) {
        KCHECK(!pci_held_off(pci_device_at(i)));
        KCHECK(!pci_powered_off(pci_device_at(i)));
    }
    struct dgpu_report r;
    dgpu_last_report(&r);
    KCHECK_EQ(r.functions, 0);
    KCHECK(!r.powered_off);
}
