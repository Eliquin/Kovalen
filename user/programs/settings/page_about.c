/*
 * page_about.c - About: what this computer and this Kovalen are.
 *
 * Where each fact comes from:
 *   kernel name,      the shell's `info` command, run once in the hidden
 *   build date,       shell (shell.c) when the page is first shown - no
 *   machine           system call tells them. Until it answers (a moment)
 *                     those rows show a spinner; the rest of the page is
 *                     there at once. model.c's info_version() and
 *                     transcript_field() pick the lines out.
 *   processor model   the CPUID instruction - any program may execute it
 *                     (leaves 0x80000002-4 hold the "brand string", as the
 *                     kernel's own boot screen shows it)
 *   cores             SYS_CPU_STATS: one entry per processor that runs
 *                     programs
 *   memory, programs, kernel log problems
 *                     SYS_SYSTEM_INFO (as the desktop's About box)
 *   screen            SYS_DISPLAY_INFO
 *   disks             SYS_DISK's DISK_LIST: how many, how big, which
 *   network           SYS_NET's NET_INFO: the first adapter's name
 *   sound             SYS_AUDIO's AUDIO_INFO: the codec, or "none"
 *   running for       the uptime clock
 *   this start        SYS_HWINFO's HWINFO_SYSTEM (version 3): Secure Boot
 *                     as the firmware said, the kernel's own check of the
 *                     boot files, and the boot menu entry's options
 *
 *   third-party       /res/licenses/INDEX.txt (tools/make_licenses.sh, PLAN.md
 *   licences          K259), read on each visit: one row per part, its
 *                     version and licence; Open shows its licence text in
 *                     Notepad
 *
 * All the values are put into words by compose() into one table; the
 * page is redrawn once a second only if a word changed (the uptime does,
 * a minute at a time after the first one). "Copy Details" puts the same
 * table on the clipboard as text ("Processor: ..."), for a bug report or
 * a forum question.
 */
#include "settingsapp.h"
#include "clipboard.h"

enum { ID_COPY = 1, ID_LICENCE };

/* The details table: labels fixed, values composed. */
enum {
    ROW_VERSION, ROW_KERNEL, ROW_MACHINE, ROW_PROCESSOR, ROW_CORES, ROW_MEMORY, ROW_SCREEN,
    ROW_DISKS, ROW_NETWORK, ROW_SOUND, ROW_UPTIME, ROW_PROGRAMS, ROW_LOG, ROW_COUNT
};
static const char *const labels[ROW_COUNT] = {
    "Kernel", "Built", "Machine", "Processor", "Processor cores", "Memory", "Screen",
    "Disks", "Network adapter", "Sound device", "Running for", "Programs", "Kernel log",
};
#define VALUE_MAX 96
static char values[ROW_COUNT][VALUE_MAX];

static char cpu_model[49];

/* What `info` said (filled in by info_done). */
enum info_state { INFO_NOT_ASKED, INFO_ASKING, INFO_KNOWN, INFO_FAILED };
static enum info_state info_state;
static char kernel_version[48], build_date[48], machine[48];
static uint64_t info_retry_at;      /* the shell was busy: try again then */

#define INFO_RETRY_MS 500

static void cpuid(uint32_t leaf, uint32_t out[4])
{
    __asm__ volatile ("cpuid" : "=a"(out[0]), "=b"(out[1]), "=c"(out[2]), "=d"(out[3])
                      : "a"(leaf), "c"(0));
}

static void read_cpu_model(void)
{
    uint32_t r[4];
    cpuid(0x80000000u, r);
    if (r[0] < 0x80000004u) {
        strlcpy(cpu_model, "x86-64 processor", sizeof cpu_model);
        return;
    }
    for (uint32_t i = 0; i < 3; i++) {
        cpuid(0x80000002u + i, r);
        memcpy(cpu_model + i * 16, r, 16);
    }
    cpu_model[48] = '\0';
    /* The string is often padded with spaces at the front: skip them. */
    size_t start = 0;
    while (cpu_model[start] == ' ')
        start++;
    memmove(cpu_model, cpu_model + start, strlen(cpu_model + start) + 1);
    size_t n = strlen(cpu_model);
    while (n > 0 && cpu_model[n - 1] == ' ')
        cpu_model[--n] = '\0';
    if (n == 0)
        strlcpy(cpu_model, "x86-64 processor", sizeof cpu_model);
}

/* ---- the values, in words ---- */

static void compose_disks(char *out, size_t size)
{
    static struct disk_info disks[DISK_MAX];
    long n = disk_list(disks, DISK_MAX);
    if (n < 0) {
        snprintf(out, size, "unknown (%s)", error_name((int)n));
        return;
    }
    if (n == 0) {
        strlcpy(out, "none", size);
        return;
    }
    if (n > DISK_MAX)
        n = DISK_MAX;
    uint64_t total = 0;
    for (long i = 0; i < n; i++)
        total += disks[i].sectors * (disks[i].sector_size ? disks[i].sector_size : 512);
    char amount[32];
    format_size(total, amount, sizeof amount);
    disks[0].name[DISK_NAME_MAX - 1] = '\0';
    if (n == 1)
        snprintf(out, size, "1 disk, %s (%s)", amount, disks[0].name);
    else
        snprintf(out, size, "%ld disks, %s in all", n, amount);
}

static void compose_network(char *out, size_t size)
{
    static struct net_adapter_info adapters[NET_ADAPTERS_MAX];
    long n = net_info(adapters, NET_ADAPTERS_MAX);
    if (n < 0) {
        snprintf(out, size, "unknown (%s)", error_name((int)n));
    } else if (n == 0) {
        strlcpy(out, "none Kovalen can drive", size);
    } else {
        adapters[0].name[NET_NAME_MAX - 1] = '\0';
        adapters[0].ifname[sizeof adapters[0].ifname - 1] = '\0';
        snprintf(out, size, "%s (%s)%s", adapters[0].name, adapters[0].ifname,
                 n > 1 ? " and more" : "");
    }
}

static void compose_sound(char *out, size_t size)
{
    struct audio_info info;
    int err = audio_info(&info);
    if (err == -ENODEV) {
        strlcpy(out, "none", size);
    } else if (err < 0) {
        snprintf(out, size, "unknown (%s)", error_name(err));
    } else {
        info.name[sizeof info.name - 1] = '\0';
        strlcpy(out, info.name[0] ? info.name : "Intel HDA", size);
    }
}

static const char *info_value(const char *known)
{
    switch (info_state) {
    case INFO_KNOWN:  return known[0] ? known : "unknown";
    case INFO_FAILED: return "unknown";
    default:          return "";        /* asking: a spinner is drawn */
    }
}

/* Every value, now. True if any of them changed. */
static bool compose(void)
{
    char fresh[ROW_COUNT][VALUE_MAX];
    memset(fresh, 0, sizeof fresh);     /* compared whole, below */
    /* The kernel's name ("Helium-166": an element, then the number of
     * commits - PLAN.md, "Versioning") and when it was built. */
    strlcpy(fresh[ROW_VERSION], info_value(kernel_version), VALUE_MAX);
    strlcpy(fresh[ROW_KERNEL], info_value(build_date), VALUE_MAX);
    strlcpy(fresh[ROW_MACHINE], info_value(machine), VALUE_MAX);
    strlcpy(fresh[ROW_PROCESSOR], cpu_model, VALUE_MAX);

    static struct cpu_stats stats[CPU_STATS_MAX];
    long cpus = cpu_stats(stats, CPU_STATS_MAX);
    if (cpus < 0)
        snprintf(fresh[ROW_CORES], VALUE_MAX, "unknown (%s)", error_name((int)cpus));
    else
        snprintf(fresh[ROW_CORES], VALUE_MAX, "%ld", cpus > 0 ? cpus : 1);

    struct system_info sys;
    if (system_info(&sys) == 0) {
        char total[32], available[32];
        format_size(sys.ram_managed, total, sizeof total);
        format_size(sys.ram_available, available, sizeof available);
        snprintf(fresh[ROW_MEMORY], VALUE_MAX, "%s (%s free)", total, available);
        snprintf(fresh[ROW_PROGRAMS], VALUE_MAX, "%u running", sys.processes);
        if (sys.log_warnings + sys.log_failures == 0)
            strlcpy(fresh[ROW_LOG], "No problems reported", VALUE_MAX);
        else
            snprintf(fresh[ROW_LOG], VALUE_MAX, "%u warning%s, %u failure%s ('log problems')",
                     sys.log_warnings, sys.log_warnings == 1 ? "" : "s", sys.log_failures,
                     sys.log_failures == 1 ? "" : "s");
    } else {
        strlcpy(fresh[ROW_MEMORY], "unknown", VALUE_MAX);
        strlcpy(fresh[ROW_PROGRAMS], "unknown", VALUE_MAX);
        strlcpy(fresh[ROW_LOG], "unknown", VALUE_MAX);
    }

    struct display_info screen;
    if (display_info(&screen) == 0)
        snprintf(fresh[ROW_SCREEN], VALUE_MAX, "%u \xC3\x97 %u pixels", screen.width,
                 screen.height);
    else
        strlcpy(fresh[ROW_SCREEN], "none", VALUE_MAX);

    compose_disks(fresh[ROW_DISKS], VALUE_MAX);
    compose_network(fresh[ROW_NETWORK], VALUE_MAX);
    compose_sound(fresh[ROW_SOUND], VALUE_MAX);
    format_duration(uptime_ms(), fresh[ROW_UPTIME], VALUE_MAX);

    bool changed = memcmp(fresh, values, sizeof values) != 0;
    memcpy(values, fresh, sizeof values);
    return changed;
}

/* ---- `info`, asked once ---- */

static void info_done(bool finished, const char *answer)
{
    (void)answer;
    size_t length = 0;
    const char *text = shell_output(&length);
    if (finished && text != NULL && info_version(text, length, kernel_version,
                                                 sizeof kernel_version)) {
        transcript_field(text, length, "Built:", build_date, sizeof build_date);
        transcript_field(text, length, "Machine:", machine, sizeof machine);
        info_state = INFO_KNOWN;
    } else {
        info_state = INFO_FAILED;
    }
    compose();
    app_redraw();
}

static uint64_t work(uint64_t now)
{
    if (info_state != INFO_NOT_ASKED)
        return UINT64_MAX;
    if (now < info_retry_at)
        return info_retry_at;
    int err = shell_run("info", NULL, NULL, NULL, info_done);
    if (err == -EBUSY) {
        /* Another page's job (a keyboard layout, a password): after it. */
        info_retry_at = now + INFO_RETRY_MS;
        return info_retry_at;
    }
    if (err < 0) {
        info_state = INFO_FAILED;
        compose();
        app_redraw();
        return UINT64_MAX;
    }
    info_state = INFO_ASKING;
    app_redraw();
    return UINT64_MAX;
}

/* "This start": how the machine booted (read once per visit). */
static char boot_secure[96], boot_files[96], boot_policy[96];
static char boot_options[HWINFO_BOOT_OPTIONS_MAX + 32];

static void read_boot(void)
{
    static struct hwinfo_system sys;    /* ~3.5 KB: not on the stack */
    memset(&sys, 0, sizeof sys);
    long rc = hwinfo(HWINFO_SYSTEM, &sys, sizeof sys, 0);
    if (rc < 0) {
        strlcpy(boot_secure, "Not known", sizeof boot_secure);
        strlcpy(boot_files, "Not known", sizeof boot_files);
        strlcpy(boot_policy, "Not known", sizeof boot_policy);
        strlcpy(boot_options, "Not known", sizeof boot_options);
        return;
    }
    switch (sys.secure_boot) {
    case HWINFO_SECURE_BOOT_ON:
        strlcpy(boot_secure, sys.shim_validation == 0
                ? "On (but shim's own checks are switched off)"
                : sys.shim_validation < 0 ? "On (whether shim checked is not known)"
                : "On: the firmware checked the boot loader", sizeof boot_secure);
        break;
    case HWINFO_SECURE_BOOT_OFF:        strlcpy(boot_secure, "Off", sizeof boot_secure); break;
    case HWINFO_SECURE_BOOT_SETUP_MODE:
        strlcpy(boot_secure, "Off (setup mode: no platform key)", sizeof boot_secure);
        break;
    case HWINFO_SECURE_BOOT_NOT_UEFI:
        strlcpy(boot_secure, "None (started by a BIOS)", sizeof boot_secure);
        break;
    default:
        strlcpy(boot_secure, "Not known", sizeof boot_secure);
        break;
    }
    switch (sys.boot_hashes) {
    case HWINFO_BOOT_HASH_OK:
        snprintf(boot_files, sizeof boot_files, "All %u matched their hashes",
                 sys.boot_files_checked);
        break;
    case HWINFO_BOOT_HASH_FAILED:
        snprintf(boot_files, sizeof boot_files, "%u left out (changed or not listed)",
                 sys.boot_files_mismatched + sys.boot_files_unlisted);
        break;
    default:
        strlcpy(boot_files, "Not checked (no list of hashes)", sizeof boot_files);
        break;
    }
    /* The boot policy (src/boot/boot_policy.h; 0: an older kernel). */
    if (sys.boot_policy == HWINFO_BOOT_POLICY_DEVELOPMENT)
        strlcpy(boot_policy, sys.boot_would_rescue
                ? "Development build (a release build would have stopped)"
                : "Development build: changed files are left out", sizeof boot_policy);
    else if (sys.boot_policy != HWINFO_BOOT_POLICY_RELEASE)
        strlcpy(boot_policy, "Not known (an older kernel)", sizeof boot_policy);
    else if (sys.boot_policy_verdict == HWINFO_BOOT_VERDICT_MET)
        strlcpy(boot_policy, "Release: met", sizeof boot_policy);
    else if (sys.boot_policy_verdict == HWINFO_BOOT_VERDICT_DEGRADED)
        snprintf(boot_policy, sizeof boot_policy, "Release: met without %u optional file(s)",
                 sys.boot_files_left_out);
    else
        strlcpy(boot_policy, "Release: NOT met (rescue console)", sizeof boot_policy);
    sys.boot_options[sizeof sys.boot_options - 1] = '\0';
    if (sys.h.version < 3)
        strlcpy(boot_options, "Not known (an older kernel)", sizeof boot_options);
    else if (sys.boot_options[0] == '\0')
        strlcpy(boot_options, "None (the normal entry)", sizeof boot_options);
    else
        strlcpy(boot_options, sys.boot_options, sizeof boot_options);
}

/* "Third-party licences": the index the build put on the stick. */
static struct licence_entry licences[LICENCE_MAX];
static int licence_count;
static int licence_error;           /* why the index couldn't be read, or 0 */

static void read_licences(void)
{
    static char text[16384];
    licence_count = 0;
    licence_error = 0;
    int h = file_open(LICENCE_INDEX_PATH, FILE_READ);
    if (h < 0) {
        licence_error = h;
        return;
    }
    long used = 0, n;
    while (used < (long)sizeof text &&
           (n = file_read(h, text + used, sizeof text - (size_t)used)) > 0)
        used += n;
    handle_close(h);
    licence_count = licence_index_parse(text, (size_t)used, licences, LICENCE_MAX);
    if (licence_count == 0)
        licence_error = -EINVAL;
}

/* Open part i's licence text in Notepad. A text kept inside an app
 * (TinyCC's, in Kovalen-apps' tcc.kapp) is there only once the app is
 * installed. */
static void open_licence(int i)
{
    if (i < 0 || i >= licence_count)
        return;
    const struct licence_entry *e = &licences[i];
    struct file_info info;
    int err = file_stat(e->text, &info);
    if (err < 0 && strncmp(e->text, "/InstalledApps/", 15) == 0)
        app_toast(false, "%s is not on this stick: its licence comes with its app, which "
                  "is not installed here.", e->name);
    else if (err < 0)
        app_toast(true, "%s's licence text (%s) can't be read: %s.", e->name, e->text,
                  error_name(err));
    else
        app_launch_with("notepad", e->text);
}

static void enter(void)
{
    read_boot();
    read_licences();
    if (cpu_model[0] == '\0')
        read_cpu_model();
    if (info_state == INFO_FAILED)
        info_state = INFO_NOT_ASKED;    /* try once more on each visit */
    compose();
    if (info_state == INFO_NOT_ASKED)
        app_work_soon();
}

static bool tick(void)
{
    return compose();
}

/* ---- drawing ---- */

#define LICENCE_ROW_H 52                /* a name, and its version and licence */

/* The Kovalen mark: the boot screen's blue, as a rounded tile with the
 * name's first letter. */
static void draw_logo(struct gfx_surface *s, int32_t x, int32_t y, int32_t size)
{
    struct gfx_rect r = gfx_rect_make(x, y, size, size);
    gfx_draw_shadow(s, r, size / 4, 12, gfx_rgba(0, 0, 0, 0x70));
    /* A rounded tile with a top-to-bottom gradient: the tile is drawn in
     * 2-pixel bands, each clipped to its band in its own colour, so the
     * corners stay smooth (gfx_fill_gradient only fills rectangles). */
    struct gfx_rect saved = s->clip;
    for (int32_t band = 0; band < size; band += 2) {
        gfx_set_clip(s, gfx_rect_intersect(saved, gfx_rect_make(x, y + band, size, 2)));
        gfx_fill_round_rect(s, r, size / 4, gfx_mix(gfx_rgb(0x7A, 0xB2, 0xFF),
                                                    gfx_rgb(0x1F, 0x5F, 0xB0),
                                                    (uint32_t)(band * 255 / size)));
    }
    s->clip = saved;
    /* A "K" and a cursor block after it, drawn as strokes. */
    float u = (float)size / 16.0f;
    float lx = (float)x + 4.5f * u, ty = (float)y + 3.5f * u, by = (float)y + 12.0f * u;
    float my = (ty + by) / 2.0f;
    gfx_draw_line_smooth(s, lx, ty, lx, by, 1.8f * u, gfx_rgb(0xFF, 0xFF, 0xFF));
    gfx_draw_line_smooth(s, lx + 0.4f * u, my, lx + 4.2f * u, ty, 1.8f * u,
                         gfx_rgb(0xFF, 0xFF, 0xFF));
    gfx_draw_line_smooth(s, lx + 0.4f * u, my, lx + 4.2f * u, by, 1.8f * u,
                         gfx_rgb(0xFF, 0xFF, 0xFF));
    gfx_fill_round_rect(s, gfx_rect_make((int32_t)((float)x + 10.0f * u), (int32_t)(by - 1.3f * u),
                                         (int32_t)(2.6f * u), (int32_t)(2.2f * u)),
                        2, gfx_rgba(0xFF, 0xFF, 0xFF, 0xD0));
}

static int32_t draw(struct gfx_surface *s, struct gfx_rect area)
{
    int32_t x = area.x, w = area.w, y = area.y;

    /* The name, big, and Copy Details at its right. */
    struct gfx_rect hero = gfx_rect_make(x, y, w, 124);
    draw_card(s, hero);
    draw_logo(s, x + 26, y + 26, 72);
    int32_t bw = button_width("Copy Details");
    bool room = w >= 460;               /* else the button goes under the card */
    int32_t text_w = w - 140 - (room ? bw + CARD_PAD : 0);
    gfx_draw_text(s, fonts.large, x + 120, y + 26, OS_NAME, COLOR_TEXT);
    char version_line[80];
    if (info_state == INFO_KNOWN && kernel_version[0] != '\0')
        snprintf(version_line, sizeof version_line, "Kernel %s \xC2\xB7 x86-64", kernel_version);
    else
        strlcpy(version_line, "x86-64", sizeof version_line);
    gfx_draw_text(s, fonts.normal, x + 122, y + 26 + fonts.large->line_height + 2,
                  version_line, COLOR_TEXT_2);
    gfx_draw_text_wrapped(s, fonts.small, gfx_rect_make(x + 122, y + 84, text_w, 34),
                          "A small operating system written to learn how they work, every "
                          "part of it.", GFX_ALIGN_LEFT, COLOR_TEXT_3);
    struct gfx_rect copy = room ? gfx_rect_make(x + w - CARD_PAD - bw, y + 26, bw, LOOK_BUTTON_H)
                                : gfx_rect_make(x, y + hero.h + GAP_AFTER_CARD, bw,
                                                LOOK_BUTTON_H);
    ui_button(s, copy, ID_COPY, 0, "Copy Details", BUTTON_NORMAL, true);
    anchor_add("Copy Details", copy);
    y += hero.h + (room ? 0 : GAP_AFTER_CARD + LOOK_BUTTON_H) + GAP_SECTION;

    /* The details: a table, with spinners where `info` hasn't answered. */
    y = draw_heading(s, x, y, w, "This computer");
    const char *texts[ROW_COUNT];
    for (int i = 0; i < ROW_COUNT; i++)
        texts[i] = values[i];
    int32_t top = y;
    y = draw_table(s, x, y, w, labels, texts, ROW_COUNT);
    if (info_state == INFO_ASKING || info_state == INFO_NOT_ASKED) {
        static const int waiting[] = { ROW_VERSION, ROW_KERNEL, ROW_MACHINE };
        for (size_t i = 0; i < sizeof waiting / sizeof waiting[0]; i++)
            draw_spinner(s, (float)(x + w - CARD_PAD - 9),
                         (float)(top + waiting[i] * ROW_H + ROW_H / 2), 7.0f);
        app_animate();
    }
    y = draw_note(s, x, y, w,
                  "Memory is what Kovalen manages - a little less than the virtual machine "
                  "has, as the firmware and the kernel keep some. The Task Manager shows "
                  "what each program uses; in the Terminal, 'info', 'mem' and 'cpus' tell "
                  "more. Storage shows the disks' space.") + GAP_SECTION;

    /* How this start was checked. */
    y = draw_heading(s, x, y, w, "This start");
    anchor_add("Secure Boot", gfx_rect_make(x, y, w, ROW_H));
    const char *boot_labels[] = { "Secure Boot", "Boot files", "Boot policy", "Boot options" };
    const char *boot_values[] = { boot_secure, boot_files, boot_policy, boot_options };
    y = draw_table(s, x, y, w, boot_labels, boot_values, 4);
    y = draw_note(s, x, y, w, "Boot options are the boot menu entry's (safe mode, writing "
                  "to USB disks...). Docs: docs/SECURE_BOOT.md.") + GAP_SECTION;

    /* Other people's work on the stick, and the licence of each. */
    y = draw_heading(s, x, y, w, "Third-party licences");
    if (licence_count == 0) {
        struct gfx_rect card = gfx_rect_make(x, y, w, LICENCE_ROW_H);
        draw_card(s, card);
        draw_row(s, card, "The list of licences could not be read", LICENCE_INDEX_PATH,
                 error_name(licence_error));
        y += card.h + GAP_AFTER_CARD;
    } else {
        struct gfx_rect card = gfx_rect_make(x, y, w, licence_count * LICENCE_ROW_H);
        draw_card(s, card);
        int32_t bw = button_width("Open");
        for (int i = 0; i < licence_count; i++) {
            const struct licence_entry *e = &licences[i];
            int32_t ry = y + i * LICENCE_ROW_H;
            if (i > 0)
                draw_separator(s, x + 14, ry, w - 28);
            char detail[sizeof e->version + sizeof e->licence + 8];
            if (e->version[0] != '\0')
                snprintf(detail, sizeof detail, "%s \xC2\xB7 %s", e->version, e->licence);
            else
                strlcpy(detail, e->licence, sizeof detail);
            draw_row(s, gfx_rect_make(x, ry, w - bw - 24, LICENCE_ROW_H), e->name, detail, NULL);
            ui_button(s, gfx_rect_make(x + w - bw - 14, ry + (LICENCE_ROW_H - 30) / 2, bw, 30),
                      ID_LICENCE, i, "Open", BUTTON_NORMAL, true);
        }
        y += card.h + GAP_AFTER_CARD;
    }
    y = draw_note(s, x, y, w, "Kovalen is under the MIT licence; these parts of it are other "
                  "people's work, under their own. Open shows a licence's text in Notepad. "
                  "All of them are in /res/licenses, where INDEX.txt also says what each "
                  "part is used for and where its source comes from.");
    return y - area.y;
}

/* "Label: value" lines, for the clipboard. */
static void copy_details(void)
{
    char text[ROW_COUNT * (VALUE_MAX + 24) + 16];
    size_t used = 0;
    for (int i = 0; i < ROW_COUNT && used < sizeof text; i++) {
        int n = snprintf(text + used, sizeof text - used, "%s: %s\n", labels[i],
                         values[i][0] ? values[i] : "(not known yet)");
        if (n < 0)
            break;
        used += (size_t)n;
    }
    if (used > sizeof text - 1)
        used = sizeof text - 1;
    int err = clipboard_put_text(text, used);
    if (err < 0)
        app_toast(true, "The details could not be copied: %s.", error_name(err));
    else
        app_toast(false, "The details are on the clipboard.");
}

static void activate(int id, int value)
{
    if (id == ID_COPY)
        copy_details();
    else if (id == ID_LICENCE)
        open_licence(value);
    app_redraw();
}

const struct page page_about = {
    .name = "About",
    .key = "about",
    .keywords = "Copy Details|Version=Kernel|Kernel|Built|Build=Built|Machine|"
                "Virtual machine=Machine|Processor|CPU=Processor|Cores=Processor cores|"
                "Memory|RAM=Memory|Screen|Resolution=Screen|Disks|Network adapter|"
                "Sound device|Uptime=Running for|Running for|Programs|Kernel log|"
                "System=This computer|Secure Boot|Boot options=Secure Boot|"
                "Boot files=Secure Boot|This start=Secure Boot|Third-party licences|"
                "Licences=Third-party licences|Licenses=Third-party licences|"
                "Open source=Third-party licences|Copyright=Third-party licences",
    .icon = ICON_ABOUT,
    .enter = enter,
    .draw = draw,
    .activate = activate,
    .tick = tick,
    .work = work,
};
