/*
 * view_summary.c - the Summary page: the verdict (Healthy / Attention /
 * Problem) with the reasons, what this computer is, and a few of the
 * sensors that matter most, right now.
 */
#include "sysmon.h"

static const struct sensor *find_sensor(const char *key)
{
    for (uint32_t i = 0; app.snap != NULL && i < app.snap->sensor_count; i++)
        if (strcmp(app.snap->sensors[i].key, key) == 0)
            return &app.snap->sensors[i];
    return NULL;
}

/* ----------------------------------------------------------- verdict -- */

static struct mark_paint verdict_mark;

static void verdict_card(kui_ui *ui)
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
    enum verdict v = (enum verdict)snap->verdict;
    verdict_painter(&verdict_mark, v);
    char line[240];
    snprintf(line, sizeof line,
             "%u problem%s \xC2\xB7 %u need%s attention \xC2\xB7 %u check%s passed \xC2\xB7 "
             "%u cannot be checked yet \xC2\xB7 sensors: %u red, %u amber",
             counts[SEV_PROBLEM], counts[SEV_PROBLEM] == 1 ? "" : "s", counts[SEV_ATTENTION],
             counts[SEV_ATTENTION] == 1 ? "s" : "", counts[SEV_OK] + counts[SEV_INFO],
             counts[SEV_OK] + counts[SEV_INFO] == 1 ? "" : "s", counts[SEV_UNCHECKED], red, amber);
    char name[64];
    snprintf(name, sizeof name, "Verdict: %s", verdict_name(v));
    view_card(ui, KUI_KEY("verdict"), .width = KUI_GROW, .name = name,
             .pad = { .left = 20, .right = 16, .top = 18, .bottom = 14 }) {
        kui_row(ui, KUI_KEY("in"), .width = KUI_GROW, .gap = 20) {
            kui_custom(ui, KUI_KEY("mark"), .width = KUI_FIXED(34), .height = KUI_FIXED(34),
                       .painter = &verdict_mark.painter, .name = verdict_name(v));
            kui_column(ui, KUI_KEY("text"), .width = KUI_GROW, .gap = 2) {
                kui_text(ui, verdict_name(v), KUI_KEY("word"), .width = KUI_GROW,
                         .height = KUI_FIXED(28), .font = KUI_FONT(KUI_F_TITLE));
                kui_text(ui, line, KUI_KEY("counts"), .width = KUI_GROW, .flags = KUI_WRAP,
                         .pad = { .bottom = 8 }, .color = KUI_TOKEN(KUI_C_TEXT_2));
                /* The reasons, problems first. */
                for (int pass = 0; pass < 2; pass++) {
                    enum severity want = pass == 0 ? SEV_PROBLEM : SEV_ATTENTION;
                    for (uint32_t i = 0; i < snap->finding_count; i++) {
                        const struct finding *f = &snap->findings[i];
                        if (f->severity != want)
                            continue;
                        snprintf(line, sizeof line, "%s: %s", f->area, f->title);
                        kui_row(ui, KUI_KEY_N("reason", i), .width = KUI_GROW,
                                .align_y = KUI_CENTER, .gap = 9, .pad = { .top = 2 }) {
                            view_dot(ui, kui_key("dot"), severity_token(want));
                            kui_text(ui, line, KUI_KEY("title"), .width = KUI_GROW,
                                     .font = KUI_FONT(KUI_F_STRONG));
                        }
                        kui_text(ui, f->detail, KUI_KEY_N("detail", i), .width = KUI_GROW,
                                 .flags = KUI_WRAP, .pad = { .left = 18, .bottom = 6 },
                                 .color = KUI_TOKEN(KUI_C_TEXT_2));
                    }
                }
                if (counts[SEV_PROBLEM] + counts[SEV_ATTENTION] == 0)
                    kui_text(ui, "Every check that can be made passed. See Diagnostics for the "
                             "full list.", KUI_KEY("all-good"), .width = KUI_GROW,
                             .flags = KUI_WRAP, .color = KUI_TOKEN(KUI_C_TEXT_2));
            }
        }
    }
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

static void identity_card(kui_ui *ui, int32_t width)
{
    static struct kv rows[32];
    size_t n = identity_rows(rows, 32);
    int32_t label_w = width > 480 ? 130 : 110;
    view_card(ui, KUI_KEY("computer"), .width = KUI_GROW, .gap = 0, .name = "This computer",
             .pad = { .left = 16, .right = 16, .top = 12, .bottom = 12 }) {
        kui_text(ui, "This computer", KUI_KEY("title"), .width = KUI_GROW,
                 .height = KUI_FIXED(32), .font = KUI_FONT(KUI_F_SUBTITLE));
        for (size_t i = 0; i < n; i++) {
            bool na = strncmp(rows[i].value, "unavailable", 11) == 0;
            view_kv(ui, kui_key_n("row", i), label_w, rows[i].label, rows[i].value,
                    na ? KUI_C_DISABLED : KUI_C_TEXT);
        }
    }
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

static struct spark_paint tile_sparks[sizeof tiles / sizeof tiles[0]];

static void tile(kui_ui *ui, size_t i)
{
    const struct sensor *sen = find_sensor(tiles[i].key);
    if (sen == NULL && tiles[i].alternative != NULL)
        sen = find_sensor(tiles[i].alternative);
    char value[96], name[160];
    enum status st = sen != NULL && sen->valid ? (enum status)sen->status : STATUS_NONE;
    if (sen == NULL)
        strlcpy(value, "not present here", sizeof value);
    else if (sen->valid)
        format_value((enum unit)sen->unit, sen->value, value, sizeof value);
    else
        snprintf(value, sizeof value, "unavailable (%s)", sen->reason);
    snprintf(name, sizeof name, "%s: %s%s%s", tiles[i].label, value,
             st != STATUS_NONE ? ", " : "", st != STATUS_NONE ? status_name(st) : "");
    view_card(ui, KUI_KEY_N("tile", i), .width = KUI_GROW, .height = KUI_FIXED(92), .gap = 2,
             .name = name, .pad = { .left = 14, .right = 14, .top = 10, .bottom = 10 }) {
        kui_row(ui, KUI_KEY("top"), .width = KUI_GROW, .align_y = KUI_CENTER) {
            kui_text(ui, tiles[i].label, KUI_KEY("label"), .width = KUI_GROW,
                     .color = KUI_TOKEN(KUI_C_TEXT_2));
            if (sen != NULL && sen->valid)
                view_dot(ui, kui_key("dot"), status_token(st));
        }
        if (sen == NULL || !sen->valid) {
            kui_text(ui, value, KUI_KEY("value"), .width = KUI_GROW, .flags = KUI_WRAP,
                     .pad = { .top = 6 },
                     .font = KUI_FONT(sen == NULL ? KUI_F_BODY : KUI_F_CAPTION),
                     .color = KUI_TOKEN(KUI_C_DISABLED));
        } else {
            kui_text(ui, value, KUI_KEY("value"), .width = KUI_GROW, .height = KUI_FIXED(30),
                     .font = KUI_FONT(KUI_F_TITLE));
            if (sen->spark_count >= 2) {
                spark_painter(&tile_sparks[i], sen->spark, sen->spark_count,
                              st == STATUS_NONE ? KUI_C_ACCENT_HOVER : status_token(st),
                              app.snap->seq);
                kui_custom(ui, KUI_KEY("spark"), .width = KUI_GROW, .height = KUI_FIXED(20),
                           .painter = &tile_sparks[i].painter);
            }
        }
    }
}

static void tiles_block(kui_ui *ui, int32_t width)
{
    int32_t cols = width >= 640 ? 4 : width >= 320 ? 2 : 1;
    size_t count = sizeof tiles / sizeof tiles[0];
    kui_column(ui, KUI_KEY("now"), .width = KUI_GROW, .gap = 0, .name = "Right now") {
        view_heading(ui, kui_key("title"), "Right now");
        kui_grid(ui, KUI_KEY("tiles"), .width = KUI_GROW, .columns = (uint8_t)cols, .gap = 10) {
            for (size_t i = 0; i < count; i++)
                tile(ui, i);
        }
    }
}

/* -------------------------------------------------------------- page -- */

void summary_view(kui_ui *ui)
{
    if (app.snap == NULL) {
        view_note(ui, "Measuring...");
        return;
    }
    int32_t w = view_page_width();
    bool wide = w >= 980;
    int32_t left_w = wide ? (w - 12) * 52 / 100 : w;
    int32_t right_w = wide ? w - left_w - 12 : w;
    kui_scroll(ui, KUI_KEY("summary"), .width = KUI_GROW, .height = KUI_GROW) {
        kui_column(ui, KUI_KEY("in"), .width = KUI_GROW, .gap = 12, .pad = { .right = 12, .bottom = 8 }) {
            verdict_card(ui);
            if (wide) {
                kui_row(ui, KUI_KEY("two"), .width = KUI_GROW, .gap = 12) {
                    kui_column(ui, KUI_KEY("left"), .width = KUI_FIXED(left_w))
                        identity_card(ui, left_w);
                    kui_column(ui, KUI_KEY("right"), .width = KUI_GROW)
                        tiles_block(ui, right_w);
                }
            } else {
                tiles_block(ui, w);
                identity_card(ui, w);
            }
        }
    }
}
