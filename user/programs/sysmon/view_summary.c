/*
 * view_summary.c - the Summary page: the verdict (Healthy / Attention /
 * Problem) with the reasons, what this computer is, and a few of the
 * sensors that matter most, right now.
 */
#include "sysmon.h"

static int64_t summary_total;           /* the page's height, last drawn */

static const struct sensor *find_sensor(const char *key)
{
    for (uint32_t i = 0; app.snap != NULL && i < app.snap->sensor_count; i++)
        if (strcmp(app.snap->sensors[i].key, key) == 0)
            return &app.snap->sensors[i];
    return NULL;
}

/* ----------------------------------------------------------- verdict -- */

static int32_t draw_verdict(struct gfx_surface *s, int32_t x, int32_t y, int32_t w, bool draw)
{
    const struct snapshot *snap = app.snap;
    unsigned counts[SEV_UNCHECKED + 1] = { 0 };
    for (uint32_t i = 0; i < snap->finding_count; i++)
        if (snap->findings[i].severity <= SEV_UNCHECKED)
            counts[snap->findings[i].severity]++;
    unsigned red = 0, amber = 0;
    for (uint32_t i = 0; i < snap->sensor_count; i++) {
        if (!snap->sensors[i].valid) continue;
        red += snap->sensors[i].status == STATUS_BAD;
        amber += snap->sensors[i].status == STATUS_WARN;
    }
    int32_t text_w = w - 76;
    int32_t h = 20 + 30 + 22 + 10;
    for (uint32_t i = 0; i < snap->finding_count; i++) {
        const struct finding *f = &snap->findings[i];
        if (f->severity != SEV_PROBLEM && f->severity != SEV_ATTENTION)
            continue;
        h += 22 + text_height(fonts.normal, text_w - 22, f->detail) + 8;
    }
    if (counts[SEV_PROBLEM] + counts[SEV_ATTENTION] == 0)
        h += 24;
    h += 12;
    if (!draw)
        return h;
    struct gfx_rect card = gfx_rect_make(x, y, w, h);
    look_card(s, card);
    enum verdict v = (enum verdict)snap->verdict;
    uint32_t color = v == VERDICT_PROBLEM ? LOOK_DANGER
                   : v == VERDICT_ATTENTION ? LOOK_WARNING : LOOK_GOOD;
    gfx_fill_circle(s, (float)x + 36.5f, (float)y + 42.5f, 16.0f, color);
    if (v == VERDICT_HEALTHY) {
        gfx_draw_line_smooth(s, (float)x + 29, (float)y + 43, (float)x + 34.5f, (float)y + 48.5f,
                             2.2f, LOOK_TEXT);
        gfx_draw_line_smooth(s, (float)x + 34.5f, (float)y + 48.5f, (float)x + 44.5f,
                             (float)y + 36.5f, 2.2f, LOOK_TEXT);
    } else {
        gfx_draw_line_smooth(s, (float)x + 36.5f, (float)y + 33, (float)x + 36.5f, (float)y + 45,
                             2.4f, LOOK_TEXT);
        gfx_fill_circle(s, (float)x + 36.5f, (float)y + 50.5f, 1.6f, LOOK_TEXT);
    }
    int32_t tx = x + 68;
    gfx_draw_text(s, fonts.title, tx, y + 18, verdict_name(v), LOOK_TEXT);
    char line[200];
    snprintf(line, sizeof line,
             "%u problem%s \xC2\xB7 %u need%s attention \xC2\xB7 %u check%s passed \xC2\xB7 "
             "%u cannot be checked yet \xC2\xB7 sensors: %u red, %u amber",
             counts[SEV_PROBLEM], counts[SEV_PROBLEM] == 1 ? "" : "s", counts[SEV_ATTENTION],
             counts[SEV_ATTENTION] == 1 ? "s" : "", counts[SEV_OK] + counts[SEV_INFO],
             counts[SEV_OK] + counts[SEV_INFO] == 1 ? "" : "s", counts[SEV_UNCHECKED], red, amber);
    gfx_draw_text_fit(s, fonts.normal, tx, y + 50, line, text_w, LOOK_TEXT_2);
    int32_t ry = y + 82;
    for (int pass = 0; pass < 2; pass++) {          /* problems first */
        enum severity want = pass == 0 ? SEV_PROBLEM : SEV_ATTENTION;
        for (uint32_t i = 0; i < snap->finding_count; i++) {
            const struct finding *f = &snap->findings[i];
            if (f->severity != want)
                continue;
            gfx_fill_circle(s, (float)tx + 5.5f, (float)ry + 9.5f, 4.5f, severity_color(want));
            snprintf(line, sizeof line, "%s: %s", f->area, f->title);
            gfx_draw_text_fit(s, fonts.bold, tx + 18, ry, line, text_w - 18, LOOK_TEXT);
            ry += 22;
            ry += gfx_draw_text_wrapped(s, fonts.normal, gfx_rect_make(tx + 18, ry, text_w - 22,
                                                                       400),
                                        f->detail, GFX_ALIGN_LEFT, LOOK_TEXT_2) + 8;
        }
    }
    if (counts[SEV_PROBLEM] + counts[SEV_ATTENTION] == 0)
        gfx_draw_text(s, fonts.normal, tx, ry, "Every check that can be made passed. "
                      "See Diagnostics for the full list.", LOOK_TEXT_2);
    return h;
}

/* ---------------------------------------------------------- identity -- */

struct kv {
    char label[32];
    char value[160];
};

static size_t identity_rows(struct kv *rows, size_t max)
{
    const struct snapshot *snap = app.snap;
    const struct inventory *inv = app.inv;
    size_t n = 0;
#define ROW(l, ...) do { if (n < max) { strlcpy(rows[n].label, (l), sizeof rows[n].label); \
                         snprintf(rows[n].value, sizeof rows[n].value, __VA_ARGS__); n++; } \
                    } while (0)
    char a[48], b[48], c[48];
    if (inv != NULL && (inv->smbios.flags & HWINFO_SMBIOS_PRESENT)) {
        const struct hwinfo_smbios *sm = &inv->smbios;
        ROW("Computer", "%s %s (%s)", sm->system_manufacturer, sm->system_product,
            chassis_name(sm->chassis_type));
        if (sm->system_version[0] != '\0')
            ROW("Model", "%s", sm->system_version);
        ROW("Firmware", "%s %s, %s%s", sm->bios_vendor, sm->bios_version, sm->bios_date,
            inv->system.firmware == HWINFO_FIRMWARE_UEFI ? " (UEFI)"
            : inv->system.firmware == HWINFO_FIRMWARE_BIOS ? " (BIOS)" : "");
    } else if (inv != NULL) {
        ROW("Computer", "unavailable (%s)", inv->smbios_error[0] ? inv->smbios_error
                                            : inv->smbios.problem[0] ? inv->smbios.problem
                                            : "no SMBIOS table");
    }
    if (snap->cpu_brand[0] != '\0')
        ROW("Processor", "%s", snap->cpu_brand);
    else
        ROW("Processor", "unavailable (%s)", snap->cpu_error[0] ? snap->cpu_error : "not read");
    if (inv != NULL && inv->smbios.cpu_cores > 0)
        ROW("Cores", "%u cores, %u threads; %u processors in use", inv->smbios.cpu_cores,
            inv->smbios.cpu_threads, snap->cpus);
    else
        ROW("Cores", "%u processors in use", snap->cpus);
    if (snap->ratio_base > 0)
        ROW("Clocks", "base %u MHz, turbo up to %u MHz, lowest %u MHz", snap->ratio_base * 100,
            snap->ratio_turbo * 100, snap->ratio_min * 100);
    if (snap->tjmax > 0 || snap->tdp_mw > 0) {
        format_value(UNIT_WATT, snap->tdp_mw, a, sizeof a);
        format_value(UNIT_WATT, snap->pl1_mw, b, sizeof b);
        format_value(UNIT_WATT, snap->pl2_mw, c, sizeof c);
        ROW("Limits", "TjMax %d \xC2\xB0""C \xC2\xB7 TDP %s \xC2\xB7 PL1 %s \xC2\xB7 PL2 %s",
            snap->tjmax, snap->tdp_mw ? a : "?", snap->pl1_mw ? b : "off",
            snap->pl2_mw ? c : "off");
    }
    if (snap->microcode_valid)
        ROW("Microcode", "revision 0x%lx", (unsigned long)snap->microcode);
    format_bytes(snap->ram_total, a, sizeof a);
    if (inv != NULL && inv->smbios.memory_count > 0) {
        unsigned modules = 0, mts = 0;
        uint8_t type = 0;
        for (uint32_t i = 0; i < inv->smbios.memory_count && i < HWINFO_MEMORY_MAX; i++)
            if (inv->smbios.memory[i].size_mb > 0) {
                modules++;
                type = inv->smbios.memory[i].memory_type;
                mts = inv->smbios.memory[i].configured_mts ? inv->smbios.memory[i].configured_mts
                                                           : inv->smbios.memory[i].speed_mts;
            }
        if (mts > 0)
            snprintf(b, sizeof b, " at %u MT/s", mts);
        else
            b[0] = '\0';
        ROW("Memory", "%s usable \xC2\xB7 %u module%s %s%s, %u slot%s", a, modules,
            modules == 1 ? "" : "s", memory_type_name(type), b, inv->smbios.memory_slots,
            inv->smbios.memory_slots == 1 ? "" : "s");
    } else {
        ROW("Memory", "%s usable", a);
    }
    if (inv != NULL) {
        for (uint32_t i = 0; i < inv->nvme_count && i < NVME_MAX; i++) {
            format_bytes(inv->nvme[i].size_bytes, a, sizeof a);
            ROW(i == 0 ? "Storage" : "", "%s, %s (%s)", inv->nvme[i].model, a, inv->nvme[i].name);
        }
        unsigned others = 0;
        for (uint32_t i = 0; i < inv->disk_count; i++)
            others += inv->disks[i].bus != DISK_BUS_NVME;
        if (others > 0)
            ROW(inv->nvme_count == 0 ? "Storage" : "", "%u other disk%s (see Devices)", others,
                others == 1 ? "" : "s");
        if (inv->display.width > 0)
            ROW("Screen", "%u x %u pixels", inv->display.width, inv->display.height);
        for (uint32_t i = 0; i < inv->net_count && i < 4; i++)
            ROW(i == 0 ? "Network" : "", "%s (%s)", inv->net[i].name, inv->net[i].ifname);
        if (inv->wifi.device[0] != '\0')
            ROW("Wi-Fi", "%s: %s", inv->wifi.device, inv->wifi.message);
        if (inv->audio_present)
            ROW("Sound", "%s", inv->audio.name);
        const struct hwinfo_system *sy = &inv->system;
        if (sy->kernel_name[0] != '\0') {
            ROW("Kernel", "Kovalen %s, built %s", sy->kernel_name, sy->build_date);
            ROW("Started by", "%s %s", sy->bootloader, sy->bootloader_version);
            char boot_value[96], boot_detail[320];
            boot_security(sy, boot_value, sizeof boot_value, boot_detail, sizeof boot_detail);
            ROW("Boot security", "%s", boot_value);
            char options[HWINFO_BOOT_OPTIONS_MAX + 64];
            boot_options_text(sy, options, sizeof options);
            ROW("Boot options", "%s", options);
            char boot_time[96], desktop_time[96];
            boot_time_text(sy, boot_time, sizeof boot_time);
            ROW("Boot time", "%s", boot_time);
            desktop_time_text(sy, desktop_time, sizeof desktop_time);
            if (desktop_time[0] != '\0')
                ROW("Desktop", "%s", desktop_time);
        } else {
            ROW("Kernel", "unavailable (%s)", inv->system_error[0] ? inv->system_error : "not read");
        }
    }
    format_duration(snap->uptime_system_ms, a, sizeof a);
    ROW("Running for", "%s", a);
    ROW("Virtual machine", "%s", snap->hypervisor[0] ? snap->hypervisor : "no (real hardware)");
#undef ROW
    return n;
}

static int32_t draw_identity(struct gfx_surface *s, int32_t x, int32_t y, int32_t w, bool draw)
{
    static struct kv rows[32];
    size_t n = identity_rows(rows, 32);
    int32_t h = 48 + (int32_t)n * 24 + 10;
    if (!draw)
        return h;
    look_card(s, gfx_rect_make(x, y, w, h));
    gfx_draw_text(s, fonts.medium, x + 16, y + 14, "This computer", LOOK_TEXT);
    int32_t label_w = w > 480 ? 130 : 110;
    for (size_t i = 0; i < n; i++) {
        bool na = strncmp(rows[i].value, "unavailable", 11) == 0;
        draw_key_value(s, x + 16, y + 48 + (int32_t)i * 24, label_w, w - 32, rows[i].label,
                       rows[i].value, na ? COLOR_NONE : LOOK_TEXT);
    }
    return h;
}

/* ------------------------------------------------------------- tiles -- */

struct tile {
    const char *label;
    const char *key;
    const char *alternative;            /* if the first is missing */
};

static const struct tile tiles[] = {
    { "Processor temperature", "cpu.pkg.temp", "cpu.max.temp" },
    { "Processor power", "cpu.power.pkg", NULL },
    { "Processor clock", "cpu.clock.effective", NULL },
    { "Processor load", "load.total", NULL },
    { "Memory used", "mem.used", NULL },
    { "SSD temperature", "nvme0.temp", NULL },
    { "SSD life used", "nvme0.used", NULL },
    { "Wi-Fi signal", "wifi.signal", NULL },
};

static int32_t draw_tiles(struct gfx_surface *s, int32_t x, int32_t y, int32_t w, bool draw)
{
    int32_t cols = w >= 640 ? 4 : w >= 320 ? 2 : 1;
    int32_t gap = 10, tw = (w - gap * (cols - 1)) / cols, th = 92;
    size_t count = sizeof tiles / sizeof tiles[0];
    int32_t rows = (int32_t)((count + (size_t)cols - 1) / (size_t)cols);
    int32_t h = 34 + rows * (th + gap);
    if (!draw)
        return h;
    gfx_draw_text(s, fonts.medium, x + 2, y + 4, "Right now", LOOK_TEXT);
    for (size_t i = 0; i < count; i++) {
        int32_t cx = x + (int32_t)(i % (size_t)cols) * (tw + gap);
        int32_t cy = y + 34 + (int32_t)(i / (size_t)cols) * (th + gap);
        struct gfx_rect r = gfx_rect_make(cx, cy, tw, th);
        look_card(s, r);
        const struct sensor *sen = find_sensor(tiles[i].key);
        if (sen == NULL && tiles[i].alternative != NULL)
            sen = find_sensor(tiles[i].alternative);
        gfx_draw_text_fit(s, fonts.normal, cx + 14, cy + 10, tiles[i].label, tw - 40, LOOK_TEXT_2);
        char text[96];
        if (sen == NULL) {
            gfx_draw_text_fit(s, fonts.normal, cx + 14, cy + 38, "not present here", tw - 28,
                              COLOR_NONE);
            continue;
        }
        enum status st = sen->valid ? (enum status)sen->status : STATUS_NONE;
        draw_status_dot(s, cx + tw - 18, cy + 18, st);
        if (sen->valid) {
            format_value((enum unit)sen->unit, sen->value, text, sizeof text);
            gfx_draw_text_fit(s, fonts.title, cx + 14, cy + 32, text, tw - 28, LOOK_TEXT);
            if (sen->spark_count >= 2)
                draw_sparkline(s, gfx_rect_make(cx + 14, cy + 62, tw - 28, 20), sen->spark,
                               sen->spark_count,
                               st == STATUS_NONE ? LOOK_ACCENT_HOVER : status_color(st));
        } else {
            snprintf(text, sizeof text, "unavailable (%s)", sen->reason);
            gfx_draw_text_wrapped(s, fonts.small, gfx_rect_make(cx + 14, cy + 36, tw - 28, 50),
                                  text, GFX_ALIGN_LEFT, COLOR_NONE);
        }
    }
    return h;
}

/* -------------------------------------------------------------- page -- */

void summary_draw(struct gfx_surface *s, const struct layout *l)
{
    if (app.snap == NULL) {
        gfx_draw_text_in(s, fonts.normal, l->body, "Measuring...", GFX_ALIGN_CENTER, LOOK_TEXT_3);
        return;
    }
    struct gfx_rect b = l->body;
    int32_t x = b.x + 12, w = b.w - 24;
    bool wide = w >= 980;
    int32_t left_w = wide ? (w - 12) * 52 / 100 : w;
    int32_t right_w = wide ? w - left_w - 12 : w;
    int32_t verdict_h = draw_verdict(s, x, 0, w, false);
    int32_t id_h = draw_identity(s, x, 0, left_w, false);
    int32_t tiles_h = draw_tiles(s, x, 0, right_w, false);
    summary_total = verdict_h + 12 + (wide ? (id_h > tiles_h ? id_h : tiles_h)
                                           : tiles_h + 12 + id_h) + 8;
    scroll_by(&app.summary_scroll, 0, summary_total, b.h);
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, b);
    int32_t y = b.y - (int32_t)app.summary_scroll;
    draw_verdict(s, x, y, w, true);
    y += verdict_h + 12;
    if (wide) {
        draw_identity(s, x, y, left_w, true);
        draw_tiles(s, x + left_w + 12, y, right_w, true);
    } else {
        draw_tiles(s, x, y, w, true);
        draw_identity(s, x, y + tiles_h + 12, w, true);
    }
    s->clip = saved;
}

bool summary_pointer(const struct layout *l, const struct input_event *e)
{
    return page_scroll_pointer(&app.summary_scroll, summary_total, l, e);
}
