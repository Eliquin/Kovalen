/*
 * info - what this computer and this Kovalen are (G8d: the kernel
 * shell's `info`, as a program; HWINFO_CPU and HWINFO_SYSTEM, which
 * anyone may read). The kernel shell also printed where the kernel's
 * code is; a program is not told that (it would help an attacker more
 * than a person).
 */
#include "command.h"
#include "lib/errno.h"
#include "abi/hwinfo.h"

static struct command c = {
    .name = "info",
    .group = HELP_GROUP_SYSTEM,
    .usage = "info",
    .about = "Shows what this Kovalen is and the computer it runs on.",
    .options = COMMAND_JSON,
};

static struct hwinfo_cpu cpu;
static struct hwinfo_system sys;

static int selftest(void)
{
    int failures = 0;
    char out[2048];
    const char *plain[] = { "info" };
    COMMAND_CHECK(failures, command_run_capture(plain, 1, out, sizeof out) == 0 &&
                            command_contains(out, "Kovalen ") &&
                            command_contains(out, "CPU:") &&
                            command_contains(out, "Firmware:"), "the lines");
    const char *json[] = { "info", "--json" };
    COMMAND_CHECK(failures, command_run_capture(json, 2, out, sizeof out) == 0 &&
                            command_contains(out, "\"kernel\":\"") &&
                            command_contains(out, "\"processors\":"), "--json");
    printf("info selftest: %s\n", failures == 0 ? "passed" : "FAILED");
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
        return command_usage(&c, "info takes no arguments");
    long err = hwinfo(HWINFO_CPU, &cpu, sizeof cpu, 0);
    long err2 = hwinfo(HWINFO_SYSTEM, &sys, sizeof sys, 0);
    if (err < 0 || err2 < 0) {
        command_error(&c, (int)(err < 0 ? err : err2), "the kernel did not describe the "
                      "computer: %s", error_name((int)(err < 0 ? err : err2)));
        return command_end(&c);
    }
    const char *firmware = sys.firmware == HWINFO_FIRMWARE_UEFI ? "UEFI"
                         : sys.firmware == HWINFO_FIRMWARE_BIOS ? "BIOS" : "unknown";
    const char *machine = cpu.hypervisor[0] ? cpu.hypervisor : "real hardware";
    if (c.json) {
        json_string(&c, "kernel", sys.kernel_name);
        json_string(&c, "built", sys.build_date);
        json_string(&c, "cpu", cpu.brand[0] ? cpu.brand : cpu.vendor);
        json_string(&c, "vendor", cpu.vendor);
        json_uint(&c, "family", cpu.family);
        json_uint(&c, "model", cpu.model);
        json_uint(&c, "stepping", cpu.stepping);
        json_uint(&c, "processors", cpu.cpus);
        json_string(&c, "machine", machine);
        json_string(&c, "firmware", firmware);
        json_string(&c, "bootloader", sys.bootloader);
        json_string(&c, "bootloader_version", sys.bootloader_version);
        json_uint(&c, "screen_width", sys.framebuffer_width);
        json_uint(&c, "screen_height", sys.framebuffer_height);
        json_uint(&c, "ram_bytes", sys.memory_reported);
        json_uint(&c, "uptime_ms", uptime_ms());
        return command_end(&c);
    }
    char ram[24];
    command_size_text(sys.memory_reported, ram, sizeof ram);
    command_print(&c, "Kovalen %s\n", sys.kernel_name);
    command_print(&c, "Built:    %s\n", sys.build_date);
    command_print(&c, "CPU:      %s\n", cpu.brand[0] ? cpu.brand : cpu.vendor);
    command_print(&c, "          %s, family %u, model %u, stepping %u; %u processor(s)\n",
                  cpu.vendor, cpu.family, cpu.model, cpu.stepping, cpu.cpus);
    command_print(&c, "Memory:   %s\n", ram);
    command_print(&c, "Machine:  %s\n", machine);
    command_print(&c, "Firmware: %s, started by %s %s\n", firmware, sys.bootloader,
                  sys.bootloader_version);
    if (sys.framebuffer_present)
        command_print(&c, "Screen:   %u x %u pixels\n", sys.framebuffer_width,
                      sys.framebuffer_height);
    command_print(&c, "Uptime:   %lu s\n", (unsigned long)(uptime_ms() / 1000));
    return command_end(&c);
}
