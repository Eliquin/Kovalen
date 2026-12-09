/*
 * hw_cmds.c - see hw_cmds.h.
 */
#include "shell/hw_cmds.h"
#include "shell/jobs.h"
#include "shell/common.h"
#include "lib/kprintf.h"
#include "lib/format.h"
#include "lib/string.h"

static const char *const parts[] = {
    "board", "drivers", "usb", "devices", "disks", "sensors", "watchdog", "interrupts",
    "thermal", "power", "firmware", "all",
};

bool shell_hw_part_known(const char *part)
{
    for (size_t i = 0; i < sizeof parts / sizeof parts[0]; i++)
        if (strcmp(part, parts[i]) == 0)
            return true;
    return false;
}

static void print_parts(const char *list)
{
    char line[SHELL_LINE_MAX];
    ksnprintf(line, sizeof line, "sysmon --print %s", list);
    cmd_run(line);
}

void cmd_hw(const char *args)
{
    while (*args == ' ')
        args++;
    char part[16];
    size_t n = 0;
    while (args[n] != '\0' && args[n] != ' ' && n + 1 < sizeof part) {
        part[n] = args[n];
        n++;
    }
    part[n] = '\0';
    if (n == 0)
        strlcpy(part, "board", sizeof part);
    if (!shell_hw_part_known(part) || args[n] != '\0') {
        kprintf("Usage: hw [PART]   the hardware, as the System Monitor sees it\n"
                "  board       computer, firmware, processor, memory slots (the default)\n"
                "  drivers     every driver: what it drives, running or not, and why\n"
                "  usb         USB devices;  devices: every device (PCI, USB, NVMe, ...)\n"
                "  sensors     temperatures, clock speeds, power (takes a second)\n"
                "  watchdog    throttling, machine checks, lockups, hung threads\n"
                "  interrupts  interrupts by source, per second\n"
                "  thermal     every temperature (processor, the firmware's sensors), the fans\n"
                "  power       battery, power drawn, charger, lid, backlight levels\n"
                "  firmware    ACPI: the interpreter, its devices, recent firmware events\n"
                "  all         the System Monitor's whole report\n");
        return;
    }
    print_parts(part);
}

void cmd_boot(const char *args)
{
    while (*args == ' ')
        args++;
    if (*args != '\0') {
        kprintf("Usage: boot   Secure Boot and the boot check, the boot policy, the boot "
                "options, the boot steps' times ('bootcheck' checks the files again)\n");
        return;
    }
    print_parts("boot");
}
