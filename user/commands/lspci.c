/*
 * lspci - every PCI device: its address, ids, kind, maker, interrupt and
 * the driver that runs it (G8d: the kernel shell's `lspci`, as a program;
 * HWINFO_PCI, abi/hwinfo.h). Anyone may look.
 */
#include "command.h"

static struct command c = {
    .name = "lspci",
    .group = HELP_GROUP_HARDWARE,
    .usage = "lspci",
    .about = "Lists every PCI device: address, vendor and device ids, kind, maker, "
             "interrupt and driver.",
    .options = COMMAND_JSON,
};

static int show(void)
{
    static struct hwinfo_pci pci;             /* about 30 KiB: not on the stack */
    long n = hwinfo(HWINFO_PCI, &pci, sizeof pci, 0);
    if (n < 0) {
        command_error(&c, (int)n, "can't read the PCI devices");
        return 1;
    }
    uint32_t count = pci.count < HWINFO_PCI_MAX ? pci.count : HWINFO_PCI_MAX;
    if (c.json)
        json_array(&c, "devices");
    for (uint32_t i = 0; i < count; i++) {
        struct hwinfo_pci_device *d = &pci.devices[i];
        d->class_name[sizeof d->class_name - 1] = '\0';
        d->vendor_name[sizeof d->vendor_name - 1] = '\0';
        d->driver[sizeof d->driver - 1] = '\0';
        bool irq = d->irq_pin != 0 && d->irq_line != 0xFF;
        char address[16];
        snprintf(address, sizeof address, "%02x:%02x.%u", d->bus, d->slot, d->function);
        if (c.json) {
            char id[8];
            json_object(&c, NULL);
            json_string(&c, "address", address);
            snprintf(id, sizeof id, "%04x", d->vendor);
            json_string(&c, "vendor_id", id);
            snprintf(id, sizeof id, "%04x", d->device);
            json_string(&c, "device_id", id);
            json_string(&c, "kind", d->class_name);
            json_string(&c, "vendor", d->vendor_name);
            if (irq)
                json_uint(&c, "irq", d->irq_line);
            else
                json_null(&c, "irq");
            json_string(&c, "driver", d->driver);
            json_end_object(&c);
            continue;
        }
        command_print(&c, "  %s  %04x:%04x  %s (%s", address, d->vendor, d->device,
                      d->class_name, d->vendor_name[0] ? d->vendor_name : "unknown maker");
        if (irq)
            command_print(&c, ", IRQ %u", d->irq_line);
        command_print(&c, ")%s%s\n", d->driver[0] ? "  driver " : "", d->driver);
    }
    if (c.json)
        json_end_array(&c);
    else
        command_print(&c, "  %u device(s)\n", count);
    return 0;
}

/* Every machine Kovalen runs on, QEMU's included, has a host bridge. */
static int selftest(void)
{
    int failures = 0;
    static char out[16384];
    const char *plain[] = { "lspci" };
    COMMAND_CHECK(failures, command_run_capture(plain, 1, out, sizeof out) == 0 &&
                            command_contains(out, "00:00.0") &&
                            command_contains(out, "device(s)"),
                  "the list");
    const char *json[] = { "lspci", "--json" };
    COMMAND_CHECK(failures, command_run_capture(json, 2, out, sizeof out) == 0 &&
                            command_contains(out, "\"address\":\"00:00.0\""),
                  "--json");
    const char *extra[] = { "lspci", "-v" };
    COMMAND_CHECK(failures, command_run_capture(extra, 2, out, sizeof out) == 2, "usage");
    printf("lspci selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    if (argc > 1)
        return command_usage(&c, "lspci takes no arguments");
    show();
    return command_end(&c);
}
