/*
 * scene.c - the Task Manager headless on a made-up machine: its reference
 * pictures (user/include/golden.h; PLAN.md TK7) and the machine the
 * window's self-test drives (selftest.c, test_window). The self-test
 * hashes the pictures, so a change to the look is seen and looked at
 * (`taskmgr --selftest --golden-out DIR` saves them).
 *
 * Nothing here asks the kernel or the desktop: four processors with a
 * minute of history, 8 GiB of memory, one disk and one network adapter,
 * nine programs and two of the kernel's threads, seen by the user alice
 * (uid 1000), initk's services and two startup apps. The Task Manager's
 * own pid is fixed too (app.self_pid), so which row is "itself" never
 * depends on the run, and app.scene keeps every action away from the
 * system (main.c writes down what it would have done). The same state
 * gives the same picture on every run: the clock stands still
 * (app_now_ms, app_unix_time).
 */
#include "taskmgr.h"
#include "gfx/system.h"

#define SCENE_W   980               /* the window's default size (main.c) */
#define SCENE_H   660
#define SCENE_PID 108               /* "taskmgr" in the made-up table     */
#define MIB       (1024ull * 1024ull)

static void scene_row(size_t i, int64_t pid, int64_t parent, const char *name, uint32_t uid,
                      const char *user, uint32_t flags, uint32_t cpu, uint64_t memory,
                      uint32_t threads, uint32_t handles)
{
    struct proc_row *r = &app.monitor.rows[i];
    memset(r, 0, sizeof *r);
    r->pid = pid;
    r->parent_pid = parent;
    strlcpy(r->name, name, sizeof r->name);
    r->uid = uid;
    r->user = user;
    r->flags = flags | (PRIORITY_NORMAL << PROCESS_ENTRY_PRIORITY_SHIFT);
    r->cpu_permille = cpu;
    r->memory_bytes = memory;
    r->threads = threads;
    r->handles = handles;
    r->cpu_time_ms = 1000ull * (uint64_t)(pid - 100);
    r->start_ms = 2000ull * (uint64_t)(pid - 100);
    /* K835's bands as the kernel would give them: the services System,
     * the Task Manager (the window in use) In front, "spin" - a batch
     * job - Background, the rest Apps. */
    r->band_known = true;
    if (flags & (PROCESS_ENTRY_INIT | PROCESS_ENTRY_SERVICE))
        r->band = MEMORY_BAND_SYSTEM;
    else if (pid == SCENE_PID)
        r->band = MEMORY_BAND_FRONT;
    else if (strcmp(name, "spin") == 0)
        r->band = MEMORY_BAND_BACKGROUND;
    else
        r->band = MEMORY_BAND_APPS;
}

/* A smooth fixed curve: sample i between low and high. */
static uint64_t wave(uint32_t i, uint64_t low, uint64_t high)
{
    static const uint8_t shape[12] = { 0, 2, 5, 9, 12, 14, 15, 13, 10, 6, 3, 1 };
    return low + (high - low) * shape[i % 12] / 15;
}

static void scene_kthread(size_t k, uint64_t id, const char *name, uint64_t ns, uint32_t cpu,
                          uint8_t flags)
{
    struct kthread_row *t = &app.monitor.kthreads[k];
    memset(t, 0, sizeof *t);
    t->id = id;
    strlcpy(t->name, name, sizeof t->name);
    t->cpu_ns = ns;
    t->cpu_permille = cpu;
    t->cpu = -1;
    t->state = KERNEL_THREAD_WAITING;
    t->flags = flags;
}

static void scene_machine(void)
{
    memset(&app, 0, sizeof app);
    app.scene = true;
    app.self_pid = SCENE_PID;
    app.speed = SPEED_NORMAL;
    app.nav_expanded = true;
    app.columns = columns_default();
    app.sort_key = COLUMN_NAME;
    app.grouped = true;
    app.our_uid = 1000;
    app.our_uid_known = true;
    app.focus_header = -1;

    struct monitor *m = &app.monitor;
    size_t n = 0;
    uint32_t sys = PROCESS_ENTRY_SYSTEM;
    scene_row(n++, 101, 0, "initk", 0, "root", sys | PROCESS_ENTRY_INIT, 0, 2 * MIB, 1, 9);
    scene_row(n++, 102, 101, "securityk", 0, "root", sys | PROCESS_ENTRY_SERVICE, 2, 3 * MIB, 2,
              14);
    scene_row(n++, 103, 101, "netk", 100, "netk", sys | PROCESS_ENTRY_SERVICE, 11, 5 * MIB, 3,
              21);
    scene_row(n++, 104, 101, "sessionk", 0, "root", sys | PROCESS_ENTRY_SERVICE, 0, 2 * MIB, 1,
              8);
    scene_row(n++, 105, 104, "desktop", 1000, "alice", sys, 38, 96 * MIB, 4, 57);
    scene_row(n++, 106, 105, "files", 1000, "alice", sys, 4, 24 * MIB, 2, 31);
    scene_row(n++, 107, 105, "notepad", 1000, "alice", sys | PROCESS_ENTRY_FOREGROUND, 0,
              9 * MIB, 1, 12);
    scene_row(n++, 108, 105, "taskmgr", 1000, "alice", sys, 21, 14 * MIB, 1, 17);
    scene_row(n++, 109, 105, "spin", 1000, "alice", 0, 247, 1 * MIB, 1, 3);
    m->row_count = n;
    m->running = (uint32_t)n;
    /* Traffic (the Disk and Network columns, off by default): alice's
     * programs are told; the services', other accounts', are not (K14). */
    for (size_t i = 0; i < n; i++) {
        struct proc_row *r = &m->rows[i];
        r->io_known = r->io_rated = r->uid == app.our_uid;
    }
    m->rows[4].disk_rate = 2400 * 1024;         /* desktop: 2.3 MB/s, 120 Kbps */
    m->rows[4].net_rate = 15000;
    m->rows[5].disk_rate = 180 * 1024;          /* files */
    m->rows[8].net_rate = 900 * 1024;           /* spin: 7.4 Mbps */
    m->threads = 16;
    m->handles = 172;

    m->kthreads_known = true;
    m->kthread_count = 2;
    scene_kthread(0, 1, "net", 4200000000ull, 6, 0);
    scene_kthread(1, 2, "block-flush", 900000000ull, 0, KERNEL_THREAD_IDLE_WAIT);

    m->cpu_count = 4;
    static const uint16_t busy[4] = { 412, 188, 95, 263 };
    for (uint32_t c = 0; c < 4; c++) {
        m->cpus[c].index = c;
        m->cpus[c].apic_id = c;
        m->cpus[c].ticks_per_second = 1000;
        m->cpu_permille[c] = busy[c];
        for (uint32_t i = 0; i < HISTORY_LENGTH; i++)
            ring_push(&m->cpu_history[c], wave(i + 3 * c, 40, busy[c] + 150u));
    }
    for (uint32_t i = 0; i < HISTORY_LENGTH; i++)
        ring_push(&m->total_history, wave(i, 120, 420));
    m->total_permille = 240;
    strlcpy(m->cpu_brand, "Kovalen Test CPU @ 2.60GHz", sizeof m->cpu_brand);
    strlcpy(m->cpu_vendor, "GenuineIntel", sizeof m->cpu_vendor);
    m->cpu_base_mhz = 2600;
    m->cpu_mhz = 2594;
    m->sched.context_switches = 1843302;
    m->sched.threads = 41;
    m->sched.ipis = 52011;
    m->sched.tlb_shootdowns = 7340;
    m->sched.cpus = 4;
    m->sched.timer_hz = 1000;
    m->switch_rate = 2140;
    m->ipi_rate = 63;

    struct system_info *si = &m->system;
    si->uptime_ms = 3723000;            /* 1 h 2 min 3 s */
    si->ram_reported = 8192 * MIB;
    si->ram_managed = 8000 * MIB;
    si->ram_available = 5440 * MIB;
    si->ram_peak_used = 2900 * MIB;
    si->ram_reserved = 192 * MIB;
    si->kernel_heap = 64 * MIB;
    si->kernel_heap_peak = 71 * MIB;
    si->processes = (uint32_t)n;
    struct memory_stats *ms = &m->memory;
    ms->reported = si->ram_reported;
    ms->managed = si->ram_managed;
    ms->available = si->ram_available;
    ms->not_managed = si->ram_reported - si->ram_managed;
    ms->peak_used = si->ram_peak_used;
    ms->largest_free = 4096 * MIB;
    ms->programs = 160 * MIB;
    ms->shared = 310 * MIB;
    ms->file_cache = 1500 * MIB;
    ms->file_cache_dirty = 3 * MIB;
    ms->kernel_heap = 64 * MIB;
    ms->kernel_heap_used = 41 * MIB;
    ms->page_tables = 6 * MIB;
    ms->promised = 120 * MIB;
    ms->page_cache = 280 * MIB;
    m->have_memory_stats = true;
    m->memory_used = si->ram_managed - si->ram_available;
    m->memory_permille = (uint32_t)(m->memory_used * PERMILLE_MAX / si->ram_managed);
    for (uint32_t i = 0; i < HISTORY_LENGTH; i++)
        ring_push(&m->memory_history, wave(i / 4, 300, 340));

    m->disk_count = 1;
    struct disk_row *d = &m->disks[0];
    strlcpy(d->name, "nvme0", sizeof d->name);
    strlcpy(d->model, "Kovalen NVMe 512", sizeof d->model);
    d->sectors = 1000215216ull;
    d->bus = DISK_BUS_NVME;
    d->read_rate = 1200 * 1000;
    d->write_rate = 350 * 1000;
    d->have_rate = true;
    d->seen = true;
    for (uint32_t i = 0; i < HISTORY_LENGTH; i++) {
        ring_push(&d->read_history, wave(i, 0, 1500 * 1000));
        ring_push(&d->write_history, wave(i + 5, 0, 400 * 1000));
    }
    m->adapter_count = 1;
    struct net_row *a = &m->adapters[0];
    a->info.flags = NET_ADAPTER_LINK_UP;
    a->info.speed_mbps = 1000;
    strlcpy(a->info.ifname, "eth0", sizeof a->info.ifname);
    strlcpy(a->info.name, "Intel 82540EM (e1000)", sizeof a->info.name);
    strlcpy(a->info.driver, "e1000", sizeof a->info.driver);
    a->rx_rate = 840 * 1000;
    a->tx_rate = 96 * 1000;
    a->have_rate = true;
    a->seen = true;
    for (uint32_t i = 0; i < HISTORY_LENGTH; i++) {
        ring_push(&a->rx_history, wave(i + 2, 10 * 1000, 900 * 1000));
        ring_push(&a->tx_history, wave(i + 7, 5 * 1000, 120 * 1000));
    }
    m->samples = HISTORY_LENGTH;
    m->sample_ms = si->uptime_ms;
    processes_refresh_view();
    performance_refresh_items();
}

/* initk's answer, made up: ready, failed, stopped and left-out services. */
static void scene_services(void)
{
    static const struct {
        const char *name, *description, *user, *why;
        int64_t pid;
        uint8_t state, flags, boot;
        uint32_t restarts;
    } list[] = {
        { "securityk", "Who may do what: the rules and the checks", "root", "", 102,
          INIT_STATE_READY, INIT_SERVICE_CRITICAL | INIT_SERVICE_PROTECTED, INIT_BOOT_REQUIRED, 0 },
        { "accountk", "The accounts and the passwords", "accountk", "", 110,
          INIT_STATE_READY, INIT_SERVICE_CRITICAL | INIT_SERVICE_PROTECTED | INIT_SERVICE_ACCOUNTS,
          INIT_BOOT_REQUIRED, 0 },
        { "sessionk", "The login screen and the desktop", "root", "", 104,
          INIT_STATE_READY, INIT_SERVICE_CRITICAL | INIT_SERVICE_SESSION, INIT_BOOT_REQUIRED, 0 },
        { "netk", "DHCP and the Wi-Fi keys", "netk", "", 103, INIT_STATE_READY, INIT_SERVICE_NET,
          INIT_BOOT_ENABLED, 1 },
        { "diskk", "Mounts the disks as they come", "root", "crashed 3 times", 0,
          INIT_STATE_FAILED, 0, INIT_BOOT_ENABLED, 3 },
        { "printk", "Printing (none attached)", "printk", "", 0, INIT_STATE_STOPPED, 0,
          INIT_BOOT_DISABLED, 0 },
    };
    static struct service_row rows[sizeof list / sizeof list[0]];
    size_t n = sizeof list / sizeof list[0];
    for (size_t i = 0; i < n; i++) {
        struct service_row *r = &rows[i];
        memset(r, 0, sizeof *r);
        strlcpy(r->name, list[i].name, sizeof r->name);
        strlcpy(r->description, list[i].description, sizeof r->description);
        strlcpy(r->user, list[i].user, sizeof r->user);
        strlcpy(r->why, list[i].why, sizeof r->why);
        r->pid = list[i].pid;
        r->since_ms = 1500 + 700 * (uint64_t)i;
        r->restarts = list[i].restarts;
        r->state = list[i].state;
        r->flags = (uint8_t)(list[i].flags | (list[i].state == INIT_STATE_READY
                                                  ? INIT_SERVICE_WANTED : 0));
        r->boot = list[i].boot;
        r->detailed = true;
    }
    services_scene(rows, n);
}

/* Two startup apps: one that started at the last login, one switched
 * off that never did. */
static void scene_startup(void)
{
    static struct startup_entry list[2];
    memset(list, 0, sizeof list);
    strlcpy(list[0].id, "notepad", sizeof list[0].id);
    strlcpy(list[0].name, "Notepad", sizeof list[0].name);
    strlcpy(list[0].program, "notepad", sizeof list[0].program);
    list[0].enabled = true;
    list[0].last_start = 1798761600 - 3600;
    strlcpy(list[0].last_result, "started", sizeof list[0].last_result);
    list[0].last_ok = true;
    list[0].last_pid = 107;
    list[0].impact = STARTUP_IMPACT_LOW;
    strlcpy(list[1].id, "music", sizeof list[1].id);
    strlcpy(list[1].name, "Music", sizeof list[1].name);
    strlcpy(list[1].program, "music", sizeof list[1].program);
    startup_scene(list, 2);
}

void scene_step(kui_app *a, uint64_t now_ms)
{
    struct kui_event none = { .size = sizeof none };
    kui_app_tick(a, now_ms);            /* timers (app_focus_later's) */
    kui_app_event(a, &none);            /* the messages, to update     */
    kui_app_frame(a, SCENE_W, SCENE_H);
}

/* The made-up machine, before the window: what a scene shows is set
 * between this and scene_start (a view is described again only for a
 * message, so state set later shows at the next one). */
static void scene_prepare(void)
{
    dialog_close();                     /* none left over from a scene before */
    scene_machine();
    scene_services();
    scene_startup();
}

static int scene_start(kui_app **out)
{
    *out = NULL;
    struct kui_app_def def = taskmgr_app_def(SCENE_W, SCENE_H);
    int r = kui_app_create(&def, out);
    if (r < 0) {
        memset(&app, 0, sizeof app);
        return r;
    }
    r = kui_app_frame(*out, SCENE_W, SCENE_H);
    if (r < 0) {
        scene_close(*out);
        *out = NULL;
    }
    return r;
}

int scene_open(kui_app **out)
{
    scene_prepare();
    return scene_start(out);
}

void scene_close(kui_app *a)
{
    if (a != NULL)
        kui_app_destroy(a);
    memset(&app, 0, sizeof app);
}

int taskmgr_scene(int which, struct gfx_surface *out)
{
    memset(out, 0, sizeof *out);
    if (gfx_surface_alloc(out, SCENE_W, SCENE_H) < 0) {
        memset(out, 0, sizeof *out);
        return -ENOMEM;
    }
    scene_prepare();
    switch (which) {
    case TASKMGR_SCENE_PROCESSES:
    case TASKMGR_SCENE_CONTRAST:
    case TASKMGR_SCENE_TEXT_150:
        app.selected_pid = 107;         /* notepad */
        break;
    case TASKMGR_SCENE_MENU:
        app.selected_pid = 109;         /* spin, its menu open */
        app_open_menu(MENU_PROCESS, 360, 260);
        break;
    case TASKMGR_SCENE_CPU:
        app.page = PAGE_PERFORMANCE;
        app.perf_selected = 0;
        break;
    case TASKMGR_SCENE_MEMORY:
        app.page = PAGE_PERFORMANCE;
        app.perf_selected = 1;
        break;
    case TASKMGR_SCENE_SERVICES:
        app.page = PAGE_SERVICES;
        strlcpy(app.service_selected, "diskk", sizeof app.service_selected);
        break;
    case TASKMGR_SCENE_TRAFFIC:         /* Disk and Network shown, by Network */
        app.columns |= COLUMN_BIT(COLUMN_DISK) | COLUMN_BIT(COLUMN_NETWORK);
        app.sort_key = COLUMN_NETWORK;
        app.sort_descending = true;
        app.selected_pid = 109;
        break;
    case TASKMGR_SCENE_RUN:             /* Run new task, a command typed */
        app.selected_pid = 107;
        dialog_run_task();
        break;
    default:
        break;
    }
    kui_app *a = NULL;
    int r = scene_start(&a);
    if (r < 0) {
        gfx_surface_free(out);
        return r;
    }
    kui_ui *ui = kui_app_ui(a);
    if (which == TASKMGR_SCENE_CONTRAST || which == TASKMGR_SCENE_TEXT_150) {
        /* what the runner does when the desktop says high contrast is
         * on, or the text size is 150% */
        struct kui_choices k = *kui_get_choices(ui);
        if (which == TASKMGR_SCENE_CONTRAST)
            k.high_contrast = true;
        else
            k.text_size = 150;
        int f = kui_app_follow(a, &k, NULL);    /* the scale, or -errno */
        if (f < 0) {
            scene_close(a);
            gfx_surface_free(out);
            return f;
        }
    }
    if (which == TASKMGR_SCENE_MENU) {
        /* the keys on Properties, as the old picture has them */
        scene_step(a, 1000);
        kui_id menu = kui_child_id(app_root_id(), kui_key_n("menu", app.menu_generation));
        kui_act(ui, kui_child_id(menu, kui_key_n("act", ACT_PROPERTIES)), KUI_ACT_FOCUS,
                KUI_SOURCE_PERSON, 0);
    }
    if (which == TASKMGR_SCENE_RUN) {
        scene_step(a, 1000);
        static const char typed[] = "notepad /home/alice/todo.txt";
        kui_act_text(ui, dialog_field_id(), typed, sizeof typed - 1, KUI_SOURCE_PERSON, 0);
    }
    scene_step(a, 1000);
    scene_step(a, 1000);                /* a size a page measured, laid out */
    kui_paint(ui, out, true);
    scene_close(a);
    return 0;
}
