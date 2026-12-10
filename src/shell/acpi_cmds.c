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
 *                      _UID _ADR _CRS _STR _CRT), e.g. 'acpi eval \_SB.BAT0._BST'
 *   acpi devices       the devices worth knowing about (battery, charger,
 *                      lid, buttons, EC, fans, thermal zones, backlight)
 *                      with their paths
 *   acpi events        the firmware's recent notifications
 *
 * Each can end in '> FILE' (or '>> FILE' to add to the end): the text goes
 * into that file instead of the screen - the whole tree is thousands of
 * lines, easier read and searched in Notepad.
 */
#include "shell/acpi_cmds.h"
#include "shell/common.h"
#include "shell/users.h"
#include "drivers/acpi/aml.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "mm/kheap.h"
#include <stdarg.h>

/* Where the text goes: the screen, or (with '> FILE') a growing buffer
 * written to the file at the end. */
static struct {
    bool to_file;
    char *text;
    size_t length, capacity;
    bool short_of_memory;
} sink;

#define SINK_MAX (8u << 20)             /* 8 MiB: far above any real tree */

static void out(const char *format, ...) KPRINTF_FORMAT(1, 2);
static void out(const char *format, ...)
{
    char piece[600];
    va_list args;
    va_start(args, format);
    size_t n = kvsnprintf(piece, sizeof piece, format, args);
    va_end(args);
    if (n >= sizeof piece)
        n = sizeof piece - 1;
    if (!sink.to_file) {
        kprintf("%s", piece);
        return;
    }
    if (sink.short_of_memory)
        return;
    if (sink.length + n + 1 > sink.capacity) {
        size_t want = sink.capacity ? sink.capacity * 2 : 64 * 1024;
        while (want < sink.length + n + 1)
            want *= 2;
        char *grown = want <= SINK_MAX ? krealloc(sink.text, want) : NULL;
        if (grown == NULL) {
            sink.short_of_memory = true;
            return;
        }
        sink.text = grown;
        sink.capacity = want;
    }
    memcpy(sink.text + sink.length, piece, n);
    sink.length += n;
    sink.text[sink.length] = '\0';
}

static void usage(void)
{
    out("Usage: acpi [tree [PATH] | devices | eval PATH | events] [> FILE]\n"
            "  acpi               the AML interpreter: state, objects, errors, EC\n"
            "  acpi tree [PATH]   the namespace (e.g. 'acpi tree \\_SB')\n"
            "  acpi eval PATH     a read-only method: _STA _BST _BIF _BIX _PSR _LID\n"
            "                     _BCL _BQC _TMP _HID _UID _ADR _CRS _STR _CRT\n"
            "                     (e.g. 'acpi eval \\_SB.PCI0.LPCB.EC0.BAT0._BST')\n"
            "  acpi devices       battery, charger, lid, buttons, EC, fans, thermal\n"
            "                     zones and backlight, with their paths\n"
            "  acpi events        the firmware's recent notifications\n"
            "  ... > FILE         into a file instead (>> adds), e.g.\n"
            "                     'acpi tree > /disk/acpi.txt', then open it in Notepad\n");
}

static void summary(void)
{
    struct aml_summary s;
    acpi_aml_summary(&s);
    out("AML interpreter: %s", acpi_aml_state_name(s.state));
    if (s.state == AML_FAILED)
        out(" (%s)", s.why);
    out("\n");
    if (s.state != AML_RUNNING)
        return;
    out("  ACPICA %x; started in %lu ms\n", s.version, s.init_ms);
    out("  AML: %lu objects, %lu methods, errors %lu (warnings %lu)\n", s.objects,
            s.methods, s.errors, s.warnings);
    if (s.sci_irq >= 0)
        out("  SCI: line %d, %lu interrupts; %lu GPE events\n", s.sci_irq, s.sci, s.gpes);
    else
        out("  SCI: not used (events polled)\n");
    out("  Notifications: %lu ('acpi events')\n", s.notifies);
    out("  Memory mappings: %lu made, %lu reused, %lu unmapped; %lu kept for reuse\n",
            s.maps_made, s.maps_reused, s.maps_unmapped, s.maps_kept);
    out("  Embedded controller: %s; %lu timeouts\n", s.ec[0] ? s.ec : "none",
            acpi_ec_timeouts());
}

static void print_line(const char *text, void *context)
{
    (void)context;
    out("%s\n", text);
}

static void tree(const char *path)
{
    long n = acpi_aml_tree(path[0] ? path : NULL, print_line, NULL);
    if (n == -ENODEV)
        out("acpi: the AML interpreter is not running\n");
    else if (n == -ENOENT)
        out("acpi: no object %s\n", path);
    else
        out("(%ld objects)\n", n);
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
        out("%s = %s\n", path, text);
        break;
    }
    case -EPERM:
        out("acpi: only these read-only methods, without arguments: _STA _BST _BIF _BIX "
                "_PSR _LID _BCL _BQC _TMP _HID _UID _ADR _CRS _STR _CRT\n");
        break;
    case -ENODEV:
        out("acpi: the AML interpreter is not running\n");
        break;
    case -ENOENT:
        out("acpi: no object %s\n", path);
        break;
    default:
        out("acpi: %s failed (see 'log problems')\n", path);
        break;
    }
}

static void devices(void)
{
    long n = acpi_aml_devices(print_line, NULL);
    if (n == -ENODEV)
        out("acpi: the AML interpreter is not running\n");
    else if (n == 0)
        out("No battery, charger, lid, buttons, EC, fans, thermal zones or backlight found.\n");
    else
        out("(%ld devices; 'acpi tree PATH' shows one, 'acpi eval PATH._STA' and others read it)\n",
            n);
}

static void events(void)
{
    struct aml_event list[AML_EVENTS_KEPT];
    size_t n = acpi_aml_events(list, AML_EVENTS_KEPT);
    if (n == 0) {
        out("No notifications from the firmware yet.\n");
        return;
    }
    for (size_t i = 0; i < n; i++) {
        const struct aml_event *e = &list[i];
        out("%6lu.%03lu s  %-13s %-28s", e->uptime_ms / 1000, e->uptime_ms % 1000,
                acpi_aml_event_kind_name(e->kind), e->path);
        if (e->kind == AML_EVENT_NOTIFY)
            out(" 0x%02x %s", e->value, acpi_aml_notify_meaning(e->value));
        else if (e->kind != AML_EVENT_POWER_BUTTON)
            out(" 0x%02x", e->value);
        out("\n");
    }
}

void cmd_acpi(const char *args)
{
    if (!shell_is_root()) {
        kprintf("acpi: only root may use this (it runs the firmware's code)\n");
        return;
    }
    /* '> FILE' or '>> FILE' at the end (paths in the namespace have no '>'). */
    char line[SHELL_LINE_MAX];
    strlcpy(line, args, sizeof line);
    char *redirect = strchr(line, '>');
    bool append = false;
    const char *file = NULL;
    if (redirect != NULL) {
        append = redirect[1] == '>';
        file = redirect + (append ? 2 : 1);
        *redirect = '\0';
        while (*file == ' ')
            file++;
        char *end = (char *)file + strlen(file);
        while (end > file && end[-1] == ' ')
            *--end = '\0';
        if (*file == '\0' || strchr(file, '>') != NULL || strchr(file, ' ') != NULL) {
            kprintf("acpi: '> FILE' needs one file name (e.g. 'acpi tree > /disk/acpi.txt')\n");
            return;
        }
    }
    args = line;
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

    sink.to_file = file != NULL;
    sink.text = NULL;
    sink.length = sink.capacity = 0;
    sink.short_of_memory = false;
    if (n == 0)
        summary();
    else if (strcmp(word, "tree") == 0)
        tree(path);
    else if (strcmp(word, "devices") == 0 && path[0] == '\0')
        devices();
    else if (strcmp(word, "eval") == 0)
        eval(path);
    else if (strcmp(word, "events") == 0 && path[0] == '\0')
        events();
    else
        usage();
    if (sink.to_file) {
        sink.to_file = false;
        if (sink.short_of_memory)
            kprintf("acpi: not enough memory for all of it; %s was not written\n", file);
        else
            shell_write_file("acpi", file, sink.text ? sink.text : "", sink.length, append, "");
        kfree(sink.text);
        sink.text = NULL;
    }
}
