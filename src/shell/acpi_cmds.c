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
#include "drivers/acpi/acpi_report.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "mm/kheap.h"

static void usage(void)
{
    kprintf("Usage: acpi [tree [PATH] | devices | eval PATH | events | backlight] [> FILE]\n"
            "  acpi               the AML interpreter: state, objects, errors, EC\n"
            "  acpi tree [PATH]   the namespace (e.g. 'acpi tree \\_SB')\n"
            "  acpi eval PATH     a read-only method: _STA _BST _BIF _BIX _PSR _LID\n"
            "                     _BCL _BQC _TMP _HID _UID _ADR _CRS _STR _CRT\n"
            "                     (e.g. 'acpi eval \\_SB.PCI0.LPCB.EC0.BAT0._BST')\n"
            "  acpi devices       battery, charger, lid, buttons, EC, fans, thermal\n"
            "                     zones and backlight, with their paths\n"
            "  acpi events        the firmware's recent notifications\n"
            "  acpi backlight     how the screen's brightness could be set (reads only)\n"
            "  ... > FILE         into a file instead (>> adds), e.g.\n"
            "                     'acpi tree > /disk/acpi.txt', then open it in Notepad\n");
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

    enum acpi_report_part part;
    if (n == 0)
        part = ACPI_REPORT_SUMMARY;
    else if (strcmp(word, "tree") == 0)
        part = ACPI_REPORT_TREE;
    else if (strcmp(word, "devices") == 0 && path[0] == '\0')
        part = ACPI_REPORT_DEVICES;
    else if (strcmp(word, "eval") == 0 && path[0] != '\0')
        part = ACPI_REPORT_EVAL;
    else if (strcmp(word, "backlight") == 0 && path[0] == '\0')
        part = ACPI_REPORT_BACKLIGHT;
    else if (strcmp(word, "events") == 0 && path[0] == '\0')
        part = ACPI_REPORT_EVENTS;
    else {
        usage();
        return;
    }
    char *text;
    size_t text_length;
    int err = acpi_report(part, (part == ACPI_REPORT_TREE || part == ACPI_REPORT_EVAL) ? path
                                                                                    : NULL,
                          &text, &text_length);
    if (err < 0) {
        kprintf("acpi: not enough memory for all of it%s%s\n", file ? "; nothing was written to "
                : "", file ? file : "");
        return;
    }
    if (file == NULL)
        kprintf("%s", text);
    else
        shell_write_file("acpi", file, text, text_length, append, "");
    kfree(text);
}
