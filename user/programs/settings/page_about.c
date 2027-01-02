/*
 * page_about.c - About and its two sub-pages, Software and Hardware:
 * what this Kovalen and this computer are. One set of facts, read here,
 * three views of it (so Copy Details always has all of it).
 *
 * Where each fact comes from:
 *   kernel name,      SYS_HWINFO's HWINFO_SYSTEM (the kernel's name, its
 *   build date        build date and commit) - asked directly, as `info`
 *                     asks; no shell scraped (audit 13)
 *   machine           SYS_HWINFO's HWINFO_CPU: the hypervisor, or real
 *                     hardware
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
 *   installed         when "Keep your files on this stick" set this stick
 *                     up - Kovalen's install: the creation time of the
 *                     encrypted volume's root (/vault, ext4, label
 *                     "Kovalen"), which ext4_mkfs stamps from the clock
 *                     when it makes it. Nothing new is written for it.
 *                     Without that volume, or made while the clock wasn't
 *                     known: "Not recorded", never a guess
 *   Kovalen name      the person's name for their Kovalen ([about] name in
 *                     the system settings; system_name_check has the
 *                     rule), typed and saved on this page; shown in its
 *                     hero, in Copy Details and in the desktop's About
 *                     box. It is the account's, as /config is: a name for
 *                     the whole computer (the login screen, the network)
 *                     needs a root-owned store (PLAN.md K898)
 *
 *   third-party       /res/licenses/INDEX.txt (tools/make_licenses.sh, PLAN.md
 *   licences          K259), read on each visit: one row per part, its
 *                     version and licence; Open shows its licence text in
 *                     Notepad
 *
 * All the values are put into words by compose() into one table, again
 * once a second (kui repaints only the words that changed). "Copy
 * Details" puts the whole table, this start included, on the clipboard as
 * text ("Processor: ..."), for a bug report or a forum question.
 */
#include "settingsapp.h"
#include "clipboard.h"
#include "calendar.h"

enum { ID_COPY = 1, ID_LICENCE, ID_OPEN, ID_NAME_TEXT, ID_NAME_SAVE };

/* What is in the name box, while it differs from the saved name. */
static char name_typed[SYSTEM_NAME_MAX * 2 + 1];
static bool name_editing;

/* The details table: labels fixed, values composed. */
enum {
    ROW_NAME, ROW_VERSION, ROW_KERNEL, ROW_INSTALLED, ROW_MACHINE, ROW_PROCESSOR, ROW_CORES,
    ROW_MEMORY, ROW_SCREEN, ROW_DISKS, ROW_NETWORK, ROW_SOUND, ROW_UPTIME, ROW_PROGRAMS,
    ROW_LOG, ROW_COUNT
};
static const char *const labels[ROW_COUNT] = {
    "Kovalen name", "Kernel", "Built", "Installed", "Machine", "Processor", "Processor cores",
    "Memory", "Screen", "Disks", "Network adapter", "Sound device", "Running for", "Programs",
    "Kernel log",
};
#define VALUE_MAX 96
static char values[ROW_COUNT][VALUE_MAX];

static char cpu_model[49];

/* The kernel and the machine (read_info): "" when the kernel could not
 * say (shown as "unknown"). */
static bool info_known;
static char kernel_version[48], build_date[48], machine[48];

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
    size_words(total, amount, sizeof amount);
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
    return known[0] ? known : "unknown";
}

/* When this stick was set up to keep files (the header says why that is
 * the install), in the person's date format. */
#define VAULT_FOLDER "/vault"           /* session/vault.h VAULT_PATH        */
#define VAULT_LABEL  "Kovalen"          /* what vault_setup formats it as    */
void about_installed_words(char *out, size_t size)
{
    struct fs_info fi;
    memset(&fi, 0, sizeof fi);
    struct file_info info;
    if (fs_info(VAULT_FOLDER, &fi) < 0 ||
        strncmp(fi.type, "ext4", sizeof fi.type) != 0 ||
        strncmp(fi.label, VAULT_LABEL, sizeof fi.label) != 0 ||
        file_stat(VAULT_FOLDER, &info) < 0) {
        strlcpy(out, "Not recorded (this stick doesn't keep files)", size);
        return;
    }
    if (info.created <= 0) {
        strlcpy(out, "Not recorded (the clock wasn't known when it was set up)", size);
        return;
    }
    struct date_time dt;
    time_from_unix(info.created, &dt);
    struct system_prefs p;
    app_system_prefs(&p);
    system_date_text(out, size, p.date_format, NULL, dt.year, dt.month, dt.day,
                     cal_month_name(dt.month), true);
}

/* Every value, now. True if any of them changed. */
static bool compose(void)
{
    char fresh[ROW_COUNT][VALUE_MAX];
    memset(fresh, 0, sizeof fresh);     /* compared whole, below */
    /* The kernel's name ("Helium-166": an element, then the number of
     * commits - PLAN.md, "Versioning") and when it was built. */
    struct system_prefs prefs;
    app_system_prefs(&prefs);
    strlcpy(fresh[ROW_NAME], prefs.name[0] != '\0' ? prefs.name : "None (it is called Kovalen)",
            VALUE_MAX);
    about_installed_words(fresh[ROW_INSTALLED], VALUE_MAX);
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
        size_words(sys.ram_managed, total, sizeof total);
        size_words(sys.ram_available, available, sizeof available);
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

/* ---- the kernel and the machine, asked once ---- */

static void read_info(void)
{
    static struct hwinfo_system sys;    /* ~3.5 KB: not on the stack */
    static struct hwinfo_cpu cpu;
    memset(&sys, 0, sizeof sys);
    memset(&cpu, 0, sizeof cpu);
    kernel_version[0] = build_date[0] = machine[0] = '\0';
    long rc = hwinfo(HWINFO_SYSTEM, &sys, sizeof sys, 0);
    if (rc >= 0) {
        sys.kernel_name[sizeof sys.kernel_name - 1] = '\0';
        sys.build_date[sizeof sys.build_date - 1] = '\0';
        sys.build_commit[sizeof sys.build_commit - 1] = '\0';
        strlcpy(kernel_version, sys.kernel_name, sizeof kernel_version);
        snprintf(build_date, sizeof build_date, "%s%s%s", sys.build_date,
                 sys.build_commit[0] ? ", commit " : "", sys.build_commit);
    }
    long rc2 = hwinfo(HWINFO_CPU, &cpu, sizeof cpu, 0);
    if (rc2 >= 0) {
        cpu.hypervisor[sizeof cpu.hypervisor - 1] = '\0';
        strlcpy(machine, cpu.hypervisor[0] ? cpu.hypervisor : "real hardware", sizeof machine);
    }
    /* Asked again on the next visit only if the kernel could not answer. */
    info_known = rc >= 0 && rc2 >= 0;
}

void about_kernel_facts(char *version, char *built, char *machine_out, size_t size)
{
    read_info();
    strlcpy(version, kernel_version, size);
    strlcpy(built, build_date, size);
    strlcpy(machine_out, machine, size);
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
static int licence_more;            /* whole entries past LICENCE_MAX      */
static bool licence_cut;            /* the index is longer than is read    */
static int licence_error;           /* why the index couldn't be read, or 0 */

static void read_licences(void)
{
    static char text[LICENCE_INDEX_MAX];
    licence_count = licence_more = 0;
    licence_cut = false;
    licence_error = 0;
    int h = file_open(LICENCE_INDEX_PATH, FILE_READ);
    if (h < 0) {
        licence_error = h;
        return;
    }
    long used = 0, n = 0;
    while (used < (long)sizeof text &&
           (n = file_read(h, text + used, sizeof text - (size_t)used)) > 0)
        used += n;
    if (n < 0) {
        /* A read error is not the end of the file: nothing half shown. */
        handle_close(h);
        licence_error = (int)n;
        return;
    }
    if (used == (long)sizeof text) {
        char one;
        licence_cut = file_read(h, &one, 1) != 0;   /* more there, or an error */
    }
    handle_close(h);
    licence_count = licence_index_parse(text, (size_t)used, licences, LICENCE_MAX, &licence_more);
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
        app_launch_with("/bin/notepad", e->text);
}

static void enter(void)
{
    read_boot();
    read_licences();
    if (cpu_model[0] == '\0')
        read_cpu_model();
    if (!info_known)
        read_info();
    compose();
}

static bool tick(void)
{
    return compose();
}

/* ---- the views ---- */

/* The Kovalen mark: the boot screen's blue, as a rounded tile with a "K"
 * and a cursor block (a painter, drawn at the element's size). */
static void paint_logo(void *user, struct gfx_surface *s, struct gfx_rect r,
                       const struct kui_theme *theme, uint32_t scale)
{
    (void)user;
    (void)theme;
    (void)scale;
    int32_t size = r.w < r.h ? r.w : r.h;
    int32_t x = r.x + (r.w - size) / 2, y = r.y + (r.h - size) / 2;
    struct gfx_rect tile = gfx_rect_make(x, y, size, size);
    /* A rounded tile with a top-to-bottom gradient: the tile is drawn in
     * 2-pixel bands, each clipped to its band in its own colour, so the
     * corners stay smooth (gfx_fill_gradient only fills rectangles). */
    struct gfx_rect saved = s->clip;
    for (int32_t band = 0; band < size; band += 2) {
        gfx_set_clip(s, gfx_rect_intersect(saved, gfx_rect_make(x, y + band, size, 2)));
        gfx_fill_round_rect(s, tile, size / 4, gfx_mix(gfx_rgb(0x7A, 0xB2, 0xFF),
                                                       gfx_rgb(0x1F, 0x5F, 0xB0),
                                                       (uint32_t)(band * 255 / size)));
    }
    s->clip = saved;
    float u = (float)size / 16.0f;
    float lx = (float)x + 4.5f * u, ty = (float)y + 3.5f * u, by = (float)y + 12.0f * u;
    float my = (ty + by) / 2.0f;
    gfx_draw_line_smooth(s, lx, ty, lx, by, 1.8f * u, gfx_rgb(0xFF, 0xFF, 0xFF));
    gfx_draw_line_smooth(s, lx + 0.4f * u, my, lx + 4.2f * u, ty, 1.8f * u,
                         gfx_rgb(0xFF, 0xFF, 0xFF));
    gfx_draw_line_smooth(s, lx + 0.4f * u, my, lx + 4.2f * u, by, 1.8f * u,
                         gfx_rgb(0xFF, 0xFF, 0xFF));
    gfx_fill_round_rect(s, gfx_rect_make((int32_t)((float)x + 10.0f * u),
                                         (int32_t)(by - 1.3f * u), (int32_t)(2.6f * u),
                                         (int32_t)(2.2f * u)),
                        2, gfx_rgba(0xFF, 0xFF, 0xFF, 0xD0));
}

static const struct kui_painter logo_painter = { .paint = paint_logo, .version = 1 };

/* Rows of the table by their numbers. */
static void rows(kui_ui *ui, const char *key, const int *which, int count)
{
    part_card_open(ui, key);
    for (int i = 0; i < count; i++) {
        int r = which[i];
        if (i > 0)
            part_line(ui);
        part_value(ui, labels[r], NULL, values[r]);
    }
    part_close(ui);
}

static void view_name(kui_ui *ui, const struct system_prefs *p)
{
    part_heading(ui, "Name");
    part_card_open_flags(ui, "name", KUI_PERSON_ONLY);
    part_row_open(ui, "Kovalen name", "Your name for this Kovalen: up to 32 letters");
    const char *shown = name_editing ? name_typed : p->name;
    kui_field(ui, shown, .key = kui_key("ctl"), .name = "Kovalen name",
                .width = KUI_FIXED(220), .msg = PM(ID_NAME_TEXT));
    char check[SYSTEM_NAME_MAX + 1];
    bool ok = system_name_check(shown, check) == NULL;
    kui_button(ui, "Save", .key = kui_key("save"), .msg = PM(ID_NAME_SAVE),
               .name = "Save the Kovalen name",
               .flags = name_editing && ok && strcmp(check, p->name) != 0 ? 0 : KUI_DISABLED);
    part_close(ui);
    if (name_editing && !ok) {
        part_line(ui);
        part_status(ui, system_name_check(shown, check), DOT_WARNING);
    }
    part_close(ui);
    part_note(ui, "Shown here and in the desktop's About box, and copied with the details. "
                  "It is yours: another account names its Kovalen itself.");
}

static void view_about(kui_ui *ui)
{
    struct system_prefs prefs;
    app_system_prefs(&prefs);
    char version_line[80];
    if (kernel_version[0] != '\0')
        snprintf(version_line, sizeof version_line, "Kernel %s, x86-64", kernel_version);
    else
        strlcpy(version_line, "x86-64", sizeof version_line);
    kui_row(ui, .key = part_anchor_key("Copy Details"), .width = KUI_GROW, .gap = 20,
            .align_y = KUI_CENTER, .background = KUI_TOKEN(KUI_C_CARD),
            .border = KUI_TOKEN(KUI_C_CARD_BORDER), .radius = 8,
            .pad = { .left = 24, .right = 16, .top = 20, .bottom = 20 }, .name = OS_NAME) {
        kui_custom(ui, .painter = &logo_painter, .width = KUI_FIXED(72),
                   .height = KUI_FIXED(72), .name = "Kovalen");
        kui_column(ui, .width = KUI_GROW, .gap = 4) {
            kui_text(ui, prefs.name[0] != '\0' ? prefs.name : OS_NAME,
                     .font = KUI_FONT(KUI_F_DISPLAY));
            if (prefs.name[0] != '\0')
                kui_text(ui, OS_NAME, .color = KUI_TOKEN(KUI_C_TEXT_2));
            kui_text(ui, version_line, .color = KUI_TOKEN(KUI_C_TEXT_2));
            kui_text(ui, "An operating system for people and AI, written from the kernel up.",
                     .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3),
                     .flags = KUI_WRAP, .width = KUI_GROW);
        }
        kui_button(ui, "Copy Details", .key = kui_key("copy"), .msg = PM(ID_COPY),
                   .name = "Copy the details to the clipboard");
    }
    view_name(ui, &prefs);
    part_heading(ui, "At a glance");
    static const int glance[] = { ROW_PROCESSOR, ROW_MEMORY, ROW_SCREEN, ROW_UPTIME };
    rows(ui, "glance", glance, 4);
    part_card_open(ui, "more");
    part_action(ui, "Software", "The kernel, how this start was checked, the licences",
                "Open", ID_OPEN, 0, PART_NORMAL, true);
    part_line(ui);
    part_action(ui, "Hardware", "The processor, memory, screen, disks, network and sound",
                "Open", ID_OPEN, 1, PART_NORMAL, true);
    part_close(ui);
    part_note(ui, "Copy Details puts every fact on these pages on the clipboard as text, for "
                  "a bug report or a question.");
}

static void view_software(kui_ui *ui)
{
    part_heading(ui, "Kovalen");
    static const int which[] = { ROW_VERSION, ROW_KERNEL, ROW_INSTALLED, ROW_UPTIME,
                                 ROW_PROGRAMS, ROW_LOG };
    rows(ui, "kernel", which, 6);
    part_note(ui, "The kernel's name is an element and the number of changes it has had. "
                  "Installed is when Keep files set this stick up to keep your files. In "
                  "the Terminal, 'info' and 'log problems' tell more.");

    /* How this start was checked. */
    part_heading(ui, "This start");
    const char *const boot_labels[] = { "Secure Boot", "Boot files", "Boot policy",
                                        "Boot options" };
    const char *const boot_values[] = { boot_secure, boot_files, boot_policy, boot_options };
    part_table(ui, "boot", boot_labels, boot_values, 4);
    part_note(ui, "Boot options are the boot menu entry's (safe mode, writing to USB "
                  "disks...). Docs: docs/SECURE_BOOT.md.");

    /* Other people's work on the stick, and the licence of each. */
    part_heading(ui, "Third-party licences");
    part_card_open(ui, "licences");
    if (licence_count == 0)
        part_value(ui, "The list of licences could not be read", LICENCE_INDEX_PATH,
                   error_name(licence_error));
    for (int i = 0; i < licence_count; i++) {
        const struct licence_entry *e = &licences[i];
        if (i > 0)
            part_line(ui);
        char detail[sizeof e->version + sizeof e->licence + 8];
        if (e->version[0] != '\0')
            snprintf(detail, sizeof detail, "%s, %s", e->version, e->licence);
        else
            strlcpy(detail, e->licence, sizeof detail);
        part_action(ui, e->name, detail, "Open", ID_LICENCE, i, PART_NORMAL, true);
    }
    if (licence_more > 0 || licence_cut) {
        char more[96];
        if (licence_cut)
            snprintf(more, sizeof more, "The list is longer than Settings reads");
        else
            snprintf(more, sizeof more, "%d more part%s, not listed here", licence_more,
                     licence_more == 1 ? "" : "s");
        part_line(ui);
        part_value(ui, more, "Every one is in " LICENCE_INDEX_PATH, NULL);
    }
    part_close(ui);
    part_note(ui, "Kovalen is under the MIT licence; these parts of it are other people's "
                  "work, under their own. Open shows a licence's text in Notepad. All of them "
                  "are in /res/licenses, where INDEX.txt also says what each part is used "
                  "for and where its source comes from.");
}

static void view_hardware(kui_ui *ui)
{
    part_heading(ui, "This computer");
    static const int which[] = { ROW_MACHINE, ROW_PROCESSOR, ROW_CORES, ROW_MEMORY,
                                 ROW_SCREEN, ROW_DISKS, ROW_NETWORK, ROW_SOUND };
    rows(ui, "hardware", which, 8);
    part_note(ui, "Memory is what Kovalen manages: a little less than the computer has, as "
                  "the firmware and the kernel keep some. The Task Manager shows what each "
                  "program uses; System Monitor has every device; in the Terminal, 'mem' and "
                  "'cpus' tell more. Storage shows the disks' space.");
}

/* "Label: value" lines, for the clipboard: everything, boot included. */
static void copy_details(void)
{
    char text[(ROW_COUNT + 4) * (VALUE_MAX + 24) + HWINFO_BOOT_OPTIONS_MAX + 16];
    size_t used = 0;
    for (int i = 0; i < ROW_COUNT && used < sizeof text; i++) {
        int n = snprintf(text + used, sizeof text - used, "%s: %s\n", labels[i],
                         values[i][0] ? values[i] : "(not known yet)");
        if (n < 0)
            break;
        used += (size_t)n;
    }
    const char *const boot_labels[] = { "Secure Boot", "Boot files", "Boot policy",
                                        "Boot options" };
    const char *const boot_values[] = { boot_secure, boot_files, boot_policy, boot_options };
    for (int i = 0; i < 4 && used < sizeof text; i++) {
        int n = snprintf(text + used, sizeof text - used, "%s: %s\n", boot_labels[i],
                         boot_values[i]);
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

static void save_name(void)
{
    struct system_prefs p;
    app_system_prefs(&p);
    char name[SYSTEM_NAME_MAX + 1];
    const char *why = system_name_check(name_typed, name);
    if (why != NULL) {
        app_toast(true, "That name can't be used: %s", why);
        return;
    }
    memcpy(p.name, name, sizeof p.name);
    if (app_save_system(&p)) {
        name_editing = false;
        compose();
        app_toast(false, name[0] != '\0' ? "Your Kovalen is called \"%s\" now."
                                         : "The name is cleared: it is called Kovalen.", name);
    }
}

static void update(int id, int value, const struct kui_msg *m)
{
    if (id == ID_NAME_TEXT) {
        if (m == NULL)
            return;
        if (!part_text(m, name_typed, sizeof name_typed))
            name_typed[sizeof name_typed - 1] = '\0';   /* cut: the check says too long */
        name_editing = true;
        if (m->value == KUI_EDIT_SUBMIT)
            save_name();
        return;
    }
    if (id == ID_NAME_SAVE) {
        save_name();
        return;
    }
    if (id == ID_COPY)
        copy_details();
    else if (id == ID_LICENCE)
        open_licence(value);
    else if (id == ID_OPEN)
        app_show_page(value == 0 ? "about/software" : "about/hardware");
}

const struct page page_about = {
    .name = "About",
    .key = "about",
    .aliases = "system|info",
    .keywords = "Copy Details|At a glance|Software|Hardware|Version=Software|"
                "System=At a glance|Kovalen name|Computer name=Kovalen name|"
                "Rename=Kovalen name|Name=Kovalen name",
    .icon = ICON_ABOUT,
    .enter = enter,
    .view = view_about,
    .update = update,
    .tick = tick,
};

const struct page page_software = {
    .name = "Software",
    .key = "about/software",
    .aliases = "software|licences|licenses",
    .keywords = "Kernel|Version=Kernel|Built|Build=Built|Installed|Install date=Installed|"
                "Running for|Uptime=Running for|"
                "Programs|Kernel log|Secure Boot|Boot options|Boot files|Boot policy|"
                "This start|Third-party licences|Licences=Third-party licences|"
                "Licenses=Third-party licences|Open source=Third-party licences|"
                "Copyright=Third-party licences",
    .icon = ICON_SOFTWARE,
    .enter = enter,
    .view = view_software,
    .update = update,
    .tick = tick,
};

const struct page page_hardware = {
    .name = "Hardware",
    .key = "about/hardware",
    .aliases = "hardware|specs",
    .keywords = "This computer|Machine|Virtual machine=Machine|Processor|CPU=Processor|"
                "Cores=Processor cores|Processor cores|Memory|RAM=Memory|Screen|"
                "Resolution=Screen|Disks|Network adapter|Sound device",
    .icon = ICON_HARDWARE,
    .enter = enter,
    .view = view_hardware,
    .update = update,
    .tick = tick,
};
