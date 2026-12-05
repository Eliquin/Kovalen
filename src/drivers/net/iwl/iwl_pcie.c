/*
 * iwl_pcie.c - the Intel Wi-Fi (AX201) driver's entry point. The driver
 * itself follows in the next change; until then no card is claimed and
 * the AX201 is reported as present but unsupported, as before.
 */
#include "drivers/net/netdev.h"
#include "drivers/pci.h"

int iwl_probe(const struct pci_device *pci)
{
    (void)pci;
    return 0;
}
