/*
 * view_firmware.c - the Firmware page: what the firmware's ACPI code
 * (AML, run by ACPICA in the kernel) describes and says, read only - the
 * same as root's `acpi`, `acpi devices` and `acpi events`, for anyone
 * (HWINFO_FIRMWARE, abi/hwinfo.h says why nothing in it is root's).
 *
 *   The interpreter   running or why not, ACPICA's version, the namespace's
 *                     size, errors, the SCI, the EC
 *   Devices           what each device worth knowing is, and its path
 *   Recent events     the firmware's last notifications, newest first:
 *                     what changed (Notify 0x80 "status changed"), EC
 *                     queries (_Qxx), the power button
 * Nothing here evaluates a method: the kernel's thread did that (_STA for
 * the list), and the events are what the kernel recorded.
 */
#include "sysmon.h"


/* The interpreter card's lines. */
size_t firmware_summary_rows(const struct snapshot *snap, char rows[][2][120], size_t max)
{
    size_t n = 0;
#define LINE(l, ...) do { if (n < max) { strlcpy(rows[n][0], (l), sizeof rows[n][0]);   \
                          snprintf(rows[n][1], sizeof rows[n][1], __VA_ARGS__); n++; } } while (0)
    const struct hwinfo_firmware *f = &snap->firmware;
    if (!snap->firmware_valid) {
        LINE("Interpreter", "not reported by this kernel (no HWINFO_FIRMWARE)");
        return n;
    }
    switch (f->aml_state) {
    case HWINFO_AML_RUNNING:
        LINE("Interpreter", "running \xC2\xB7 ACPICA %x \xC2\xB7 started in %lu ms", f->aml_version,
             (unsigned long)f->init_ms);
        break;
    case HWINFO_AML_OFF:
        LINE("Interpreter", "off (the boot option acpi=noaml)");
        return n;
    case HWINFO_AML_FAILED:
        LINE("Interpreter", "failed to start (%s)", f->why[0] ? f->why : "see the log");
        return n;
    case HWINFO_AML_NO_TABLES:
        LINE("Interpreter", "no ACPI tables");
        return n;
    default:
        LINE("Interpreter", "not started");
        return n;
    }
    LINE("Namespace", "%lu objects, %lu methods", (unsigned long)f->objects,
         (unsigned long)f->methods);
    LINE("Errors", "%lu error%s, %lu warning%s (logged, never fatal)", (unsigned long)f->errors,
         f->errors == 1 ? "" : "s", (unsigned long)f->warnings, f->warnings == 1 ? "" : "s");
    if (f->sci_irq >= 0)
        LINE("SCI", "line %d \xC2\xB7 %lu interrupt%s, %lu GPE%s, %lu notification%s",
             f->sci_irq, (unsigned long)f->sci, f->sci == 1 ? "" : "s", (unsigned long)f->gpes,
             f->gpes == 1 ? "" : "s", (unsigned long)f->notifies, f->notifies == 1 ? "" : "s");
    else
        LINE("SCI", "none: events found by polling the EC \xC2\xB7 %lu notification%s",
             (unsigned long)f->notifies, f->notifies == 1 ? "" : "s");
    if (f->ec[0] != '\0')
        LINE("Embedded controller", "%s \xC2\xB7 %lu timeout%s", f->ec,
             (unsigned long)f->ec_timeouts, f->ec_timeouts == 1 ? "" : "s");
    else
        LINE("Embedded controller", "none");
#undef LINE
    return n;
}

/* A kernel string field as text: up to its NUL or the field's end, so a
 * field the kernel filled to the brim is never read past. */
static void field_text(char *out, size_t size, const char *field, size_t field_size)
{
    size_t n = strnlen(field, field_size);
    if (n >= size)
        n = size - 1;
    memcpy(out, field, n);
    out[n] = '\0';
}

/* A card's title with a note beside it. */
static void card_title(kui_ui *ui, const char *title, const char *note)
{
    kui_row(ui, KUI_KEY("head"), .width = KUI_GROW, .height = KUI_FIXED(32),
            .align_y = KUI_CENTER, .gap = 12) {
        kui_text(ui, title, KUI_KEY("title"), .font = KUI_FONT(KUI_F_SUBTITLE));
        if (note != NULL)
            kui_text(ui, note, KUI_KEY("note"), .width = KUI_GROW,
                     .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
    }
}

#define CARD_PAD .pad = { .left = 16, .right = 16, .top = 12, .bottom = 12 }

static void summary_card(kui_ui *ui, int32_t w)
{
    static char rows[8][2][120];
    size_t n = firmware_summary_rows(app.snap, rows, 8);
    view_card(ui, KUI_KEY("aml"), .width = KUI_GROW, .gap = 0, CARD_PAD,
             .name = "The firmware's code (AML)") {
        card_title(ui, "The firmware's code (AML)", NULL);
        for (size_t i = 0; i < n; i++)
            view_kv(ui, kui_key_n("row", i), w > 520 ? 160 : 130, rows[i][0], rows[i][1],
                    strncmp(rows[i][1], "not", 3) == 0 || strncmp(rows[i][1], "off", 3) == 0
                        ? KUI_C_DISABLED : KUI_C_TEXT);
    }
}

static void devices_card(kui_ui *ui, int32_t w)
{
    const struct hwinfo_firmware *f = &app.snap->firmware;
    uint32_t n = app.snap->firmware_valid ? f->device_count : 0;
    if (n > HWINFO_FW_DEVICES_MAX)
        n = HWINFO_FW_DEVICES_MAX;
    char note[80];
    snprintf(note, sizeof note, "%u present (their _STA)%s", n,
             (f->flags & HWINFO_FW_DEVICES_TRUNCATED) ? ", more than fit" : "");
    int32_t kind_w = w > 620 ? 220 : 170;
    view_card(ui, KUI_KEY("devices"), .width = KUI_GROW, .gap = 0, CARD_PAD,
             .name = "Firmware devices") {
        card_title(ui, "Devices", note);
        if (n == 0) {
            kui_text(ui, !app.snap->firmware_valid || f->aml_state != HWINFO_AML_RUNNING
                             ? "Not listed: the AML interpreter is not running."
                         : !(f->flags & HWINFO_FW_DEVICES_READ) ? "Not listed yet."
                                                                : "None worth listing.",
                     KUI_KEY("none"), .width = KUI_GROW, .color = KUI_TOKEN(KUI_C_DISABLED));
        }
        for (uint32_t i = 0; i < n; i++) {
            /* The kernel's strings, cut to their fields (outside data). */
            char kind[sizeof f->devices[i].kind + 1], path[sizeof f->devices[i].path + 1];
            field_text(kind, sizeof kind, f->devices[i].kind, sizeof f->devices[i].kind);
            field_text(path, sizeof path, f->devices[i].path, sizeof f->devices[i].path);
            kui_row(ui, KUI_KEY_N("device", i), .width = KUI_GROW, .height = KUI_FIXED(22)) {
                kui_text(ui, kind, KUI_KEY("kind"), .width = KUI_FIXED(kind_w),
                         .color = KUI_TOKEN(KUI_C_TEXT_2));
                kui_text(ui, path, KUI_KEY("path"), .width = KUI_GROW,
                         .font = KUI_FONT(KUI_F_MONO));
            }
        }
    }
}

static void events_card(kui_ui *ui, int32_t w)
{
    const struct snapshot *snap = app.snap;
    const struct hwinfo_firmware *f = &snap->firmware;
    uint32_t n = snap->firmware_valid ? f->event_count : 0;
    if (n > HWINFO_FW_EVENTS_MAX)
        n = HWINFO_FW_EVENTS_MAX;
    char note[80];
    snprintf(note, sizeof note, "the last %u of %lu since boot, newest first", n,
             (unsigned long)f->event_sequence);
    int32_t when_w = 110, path_w = w > 700 ? 250 : 180;
    view_card(ui, KUI_KEY("events"), .width = KUI_GROW, .gap = 0, CARD_PAD,
             .name = "Recent firmware events") {
        card_title(ui, "Recent firmware events", note);
        if (n == 0)
            kui_text(ui, "None since boot.", KUI_KEY("none"), .width = KUI_GROW,
                     .color = KUI_TOKEN(KUI_C_DISABLED));
        for (uint32_t k = 0; k < n; k++) {
            const struct hwinfo_fw_event *e = &f->events[n - 1 - k];
            char when[48], what[120], path[sizeof e->path + 1];
            uint64_t ago = snap->uptime_system_ms > e->uptime_ms
                               ? snap->uptime_system_ms - e->uptime_ms : 0;
            format_duration(ago, when, sizeof when);
            size_t wl = strlen(when);
            snprintf(when + wl, sizeof when - wl, " ago");
            fw_event_text(e, what, sizeof what);
            field_text(path, sizeof path, e->path, sizeof e->path);
            kui_row(ui, KUI_KEY_N("event", k), .width = KUI_GROW, .height = KUI_FIXED(22)) {
                kui_text(ui, when, KUI_KEY("when"), .width = KUI_FIXED(when_w),
                         .color = KUI_TOKEN(KUI_C_TEXT_3));
                kui_text(ui, path, KUI_KEY("path"), .width = KUI_FIXED(path_w),
                         .font = KUI_FONT(KUI_F_MONO));
                kui_text(ui, what, KUI_KEY("what"), .width = KUI_GROW,
                         .color = KUI_TOKEN(KUI_C_TEXT_2));
            }
        }
    }
}

void firmware_view(kui_ui *ui)
{
    if (app.snap == NULL) {
        view_note(ui, "Measuring...");
        return;
    }
    int32_t w = view_page_width();
    bool wide = w >= 980;
    int32_t lw = wide ? (w - 12) * 45 / 100 : w, rw = wide ? w - lw - 12 : w;
    kui_scroll(ui, KUI_KEY("firmware"), .width = KUI_GROW, .height = KUI_GROW) {
        if (wide) {
            kui_row(ui, KUI_KEY("two"), .width = KUI_GROW, .gap = 12, .pad = { .right = 12, .bottom = 8 }) {
                kui_column(ui, KUI_KEY("left"), .width = KUI_FIXED(lw), .gap = 12) {
                    summary_card(ui, lw);
                    devices_card(ui, lw);
                }
                kui_column(ui, KUI_KEY("right"), .width = KUI_GROW, .gap = 12)
                    events_card(ui, rw);
            }
        } else {
            kui_column(ui, KUI_KEY("one"), .width = KUI_GROW, .gap = 12, .pad = { .right = 12, .bottom = 8 }) {
                summary_card(ui, w);
                devices_card(ui, w);
                events_card(ui, w);
            }
        }
    }
}
