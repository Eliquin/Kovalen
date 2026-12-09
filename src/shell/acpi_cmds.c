/*
 * acpi_cmds.c - `acpi`: what the firmware's AML interpreter (ACPICA,
 * drivers/acpi/aml.h) knows. Root only (the shell's table says so, and
 * each part checks again): evaluating runs the firmware's code.
 *
 *   acpi               the interpreter: running or why not, the counts,
 *                      the EC, the SCI
 *   acpi tree [PATH]   the namespace below PATH (all of it without one)
 *   acpi eval PATH     evaluate one read-only method of a fixed list
 *                      (_STA _BST _BIF _BIX _PSR _LID _BCL _BQC _TMP _HID
 *                      _UID _ADR _CRS), e.g. 'acpi eval \_SB.BAT0._BST'
 *   acpi events        the firmware's recent notifications
 */
#include "shell/acpi_cmds.h"
#include "shell/users.h"
#include "drivers/acpi/aml.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"

static void usage(void)
{
    kprintf("Usage: acpi [tree [PATH] | eval PATH | events]\n"
            "  acpi               the AML interpreter: state, objects, errors, EC\n"
            "  acpi tree [PATH]   the namespace (e.g. 'acpi tree \\_SB')\n"
            "  acpi eval PATH     a read-only method: _STA _BST _BIF _BIX _PSR _LID\n"
            "                     _BCL _BQC _TMP _HID _UID _ADR _CRS\n"
            "                     (e.g. 'acpi eval \\_SB.PCI0.LPCB.EC0.BAT0._BST')\n"
            "  acpi events        the firmware's recent notifications\n");
}

static void summary(void)
{
    struct aml_summary s;
    acpi_aml_summary(&s);
    kprintf("AML interpreter: %s", acpi_aml_state_name(s.state));
    if (s.state == AML_FAILED)
        kprintf(" (%s)", s.why);
    kprintf("\n");
    if (s.state != AML_RUNNING)
        return;
    kprintf("  ACPICA %x; started in %lu ms\n", s.version, s.init_ms);
    kprintf("  AML: %lu objects, %lu methods, errors %lu (warnings %lu)\n", s.objects,
            s.methods, s.errors, s.warnings);
    if (s.sci_irq >= 0)
        kprintf("  SCI: line %d, %lu interrupts; %lu GPE events\n", s.sci_irq, s.sci, s.gpes);
    else
        kprintf("  SCI: not used (events polled)\n");
    kprintf("  Notifications: %lu ('acpi events')\n", s.notifies);
    kprintf("  Embedded controller: %s; %lu timeouts\n", s.ec[0] ? s.ec : "none",
            acpi_ec_timeouts());
}

static void print_line(const char *text, void *context)
{
    (void)context;
    kprintf("%s\n", text);
}

static void tree(const char *path)
{
    long n = acpi_aml_tree(path[0] ? path : NULL, print_line, NULL);
    if (n == -ENODEV)
        kprintf("acpi: the AML interpreter is not running\n");
    else if (n == -ENOENT)
        kprintf("acpi: no object %s\n", path);
    else
        kprintf("(%ld objects)\n", n);
}

static void eval(const char *path)
{
    if (path[0] == '\0') {
        usage();
        return;
    }
    struct aml_result r;
    int result = acpi_aml_eval_safe(path, &r);
    switch (result) {
    case 0: {
        char text[512];
        acpi_aml_result_text(&r, text, sizeof text);
        kprintf("%s = %s\n", path, text);
        break;
    }
    case -EPERM:
        kprintf("acpi: only these read-only methods, without arguments: _STA _BST _BIF _BIX "
                "_PSR _LID _BCL _BQC _TMP _HID _UID _ADR _CRS\n");
        break;
    case -ENODEV:
        kprintf("acpi: the AML interpreter is not running\n");
        break;
    case -ENOENT:
        kprintf("acpi: no object %s\n", path);
        break;
    default:
        kprintf("acpi: %s failed (see 'log problems')\n", path);
        break;
    }
}

static void events(void)
{
    struct aml_event list[AML_EVENTS_KEPT];
    size_t n = acpi_aml_events(list, AML_EVENTS_KEPT);
    if (n == 0) {
        kprintf("No notifications from the firmware yet.\n");
        return;
    }
    for (size_t i = 0; i < n; i++) {
        const struct aml_event *e = &list[i];
        kprintf("%6lu.%03lu s  %-13s %-28s", e->uptime_ms / 1000, e->uptime_ms % 1000,
                acpi_aml_event_kind_name(e->kind), e->path);
        if (e->kind == AML_EVENT_NOTIFY)
            kprintf(" 0x%02x %s", e->value, acpi_aml_notify_meaning(e->value));
        else if (e->kind != AML_EVENT_POWER_BUTTON)
            kprintf(" 0x%02x", e->value);
        kprintf("\n");
    }
}

void cmd_acpi(const char *args)
{
    if (!shell_is_root()) {
        kprintf("acpi: only root may use this (it runs the firmware's code)\n");
        return;
    }
    while (*args == ' ')
        args++;
    char word[16];
    size_t n = 0;
    while (args[n] != '\0' && args[n] != ' ' && n + 1 < sizeof word) {
        word[n] = args[n];
        n++;
    }
    word[n] = '\0';
    const char *rest = args + n;
    while (*rest == ' ')
        rest++;
    char path[208];
    strlcpy(path, rest, sizeof path);
    size_t length = strlen(path);
    while (length > 0 && path[length - 1] == ' ')
        path[--length] = '\0';
    if (n == 0)
        summary();
    else if (strcmp(word, "tree") == 0)
        tree(path);
    else if (strcmp(word, "eval") == 0)
        eval(path);
    else if (strcmp(word, "events") == 0 && path[0] == '\0')
        events();
    else
        usage();
}
