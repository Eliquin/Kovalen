/*
 * sysmon_app_test.c - runs the System Monitor's own tests and its report.
 *
 * The System Monitor (user/programs/sysmon/) keeps its arithmetic in
 * model.c, apart from its window: `sysmon --selftest` checks range
 * classification, statistics, ring buffers, value and report formatting,
 * malformed kernel answers and the snapshot hand-over between its two
 * threads; the exit code is the number of failed checks. `sysmon --report
 * PATH` takes two real samples through SYS_HWINFO and writes the whole
 * report, which is then read back here: it must name the kernel, the
 * verdict, the processor, the test SSDT's battery and the honest "not
 * read yet" for the chipset, the fans "controlled by the firmware", and
 * the test SSDT's thermal sensors and backlight.
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/programs.h"
#include "fs/vfs.h"
#include "lib/string.h"
#include "mm/kheap.h"
#include "test/ktest.h"

static int run(const char *program, const char *const *argv, size_t argc)
{
    struct process *p;
    int err = process_spawn(program, argv, argc, NULL, &p);
    if (err < 0)
        return err;
    int code;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    return code;
}

#define RUN(...) ({                                                          \
    const char *run_argv_[] = { __VA_ARGS__ };                               \
    run(run_argv_[0], run_argv_, sizeof run_argv_ / sizeof run_argv_[0]);    \
})

KTEST(the_sysmon_app_passes_its_selftest)
{
    const void *image;
    size_t size;
    KCHECK(program_find("sysmon", &image, &size));
    /* With the host disk there, its reference pictures are saved for a
     * person to see (user/include/golden.h; tests/run-tests.sh). */
    if (vfs_mounted_at("/disk") != NULL)
        KCHECK_EQ(RUN("sysmon", "--selftest", "--golden-out", "/disk/Kovalen Golden"), 0);
    else
        KCHECK_EQ(RUN("sysmon", "--selftest"), 0);
}

KTEST(the_sysmon_app_refuses_unknown_arguments)
{
    KCHECK_EQ(RUN("sysmon", "--no-such-option"), 2);
    KCHECK_EQ(RUN("sysmon", "--report", "/tmp/a", "extra"), 2);
    KCHECK_EQ(RUN("sysmon", "--json", "extra"), 2);
}

/* `sysmon --json`: what it sees for programs and agents (two samples a
 * second apart, then one object in the /bin commands' shape). */
KTEST(the_sysmon_app_gives_json)
{
    KCHECK_EQ(RUN("sysmon", "--json"), 0);
}

KTEST(the_sysmon_app_writes_a_report)
{
    static const char path[] = "/tmp/sysmon-test-report.txt";
    KCHECK_EQ(RUN("sysmon", "--report", path), 0);
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(path, FILE_READ, &f), 0);
    size_t cap = 256 * 1024;
    char *text = kmalloc(cap);
    KCHECK(text != NULL);
    if (text == NULL) {
        vfs_close(f);
        return;
    }
    long n = vfs_read(f, text, cap - 1);
    vfs_close(f);
    KCHECK(n > 1000);
    text[n > 0 ? n : 0] = '\0';
    KCHECK(strstr(text, "Kovalen System Monitor report") != NULL);
    KCHECK(strstr(text, "Kernel:       Helium-") != NULL);
    KCHECK(strstr(text, "Verdict") != NULL);
    /* The boot options (version 3): the test ISO starts with "selftest
     * ktest.not=csharp spinlock_timeout=6 usbdisk=rw sata=rw" (the end
     * kept, tests/limine-test.conf), the known ones said in words
     * (`make test-one` adds "ktest=..." between them, so the two ends are
     * checked). */
    KCHECK(strstr(text, "Boot options: writing to USB disks; writing to SATA disks; "
                        "the kernel's self-tests (selftest ") != NULL);
    KCHECK(strstr(text, " usbdisk=rw sata=rw)\n") != NULL);
    /* The drivers, as they reported themselves (HWINFO_DRIVERS). */
    KCHECK(strstr(text, "\nDrivers") != NULL);
    KCHECK(strstr(text, " drivers: ") != NULL);
    KCHECK(strstr(text, "  ahci ") != NULL);
    KCHECK(strstr(text, "\nServices") != NULL);
    KCHECK(strstr(text, "Processor") != NULL);
    KCHECK(strstr(text, "controlled by the firmware") != NULL);
    /* The firmware's sensors (HWINFO_THERMAL): the test SSDT's INT3403
     * sensor by its _STR, and its thermal zone; the firmware view
     * (HWINFO_FIRMWARE): the interpreter, the backlight's _BCL. */
    KCHECK(strstr(text, "\nTemperatures\n") != NULL);
    KCHECK(strstr(text, "Test CPU sensor") != NULL);
    KCHECK(strstr(text, "\\_TZ.KTZ0") != NULL);
    KCHECK(strstr(text, "\nFirmware (ACPI)\n") != NULL);
    KCHECK(strstr(text, "Interpreter           running") != NULL);
    KCHECK(strstr(text, "\\_SB.KGFX.KLCD") != NULL);
    /* The test SSDT's battery, through the kernel's power service. */
    KCHECK(strstr(text, "Battery 1:") != NULL && strstr(text, "KTEST-BAT") != NULL);
    KCHECK(strstr(text, "Devices") != NULL);
    /* The kernel watchdog and every interrupt source (abi/hwinfo.h). */
    KCHECK(strstr(text, "Kernel watchdog") != NULL);
    KCHECK(strstr(text, "Looked ") != NULL);
    KCHECK(strstr(text, "Interrupts by source") != NULL);
    KCHECK(strstr(text, "lists only the legacy lines") == NULL);
    kfree(text);
    vfs_unlink(path);
}

/* `sysmon --print PARTS` (the shell's hw and boot): each part the shell
 * offers prints and ends with 0; an unknown part is a usage error. */
KTEST(the_sysmon_app_prints_single_parts)
{
    KCHECK_EQ(RUN("sysmon", "--print", "boot"), 0);
    KCHECK_EQ(RUN("sysmon", "--print", "board,drivers,usb"), 0);
    KCHECK_EQ(RUN("sysmon", "--print", "watchdog,interrupts,devices"), 0);
    KCHECK_EQ(RUN("sysmon", "--print", "disks"), 0);
    KCHECK_EQ(RUN("sysmon", "--print", "thermal,power,firmware"), 0);
    KCHECK_EQ(RUN("sysmon", "--print", "nonsense"), 2);
    KCHECK_EQ(RUN("sysmon", "--print", "boot,"), 0);
}
