/*
 * performance.c - the Performance page: how each resource of the machine
 * is used, now and over the last minute.
 *
 *   +-------------+----------------------------------------------------+
 *   | [~] CPU     |  CPU                     Intel(R) Core(TM) ...     |
 *   |     12%     |  % Utilization over 60 s      [Overall][Per core]  |
 *   | [~] Memory  |  +----------------------------------------------+  |
 *   |  1.2/2 GB   |  |   the graph, newest at the right               |  |
 *   | [~] Disk 0  |  +----------------------------------------------+  |
 *   | [~] Ethernet|  Utilization  Speed     Processes   Base speed: ...|
 *   | [~] Sound   |  12%          2.40 GHz  14          Cores: 4  ...  |
 *   +-------------+----------------------------------------------------+
 *
 * THE VIEWS (the cards on the left; Up/Down or a click switch)
 *   CPU       the whole machine or one graph per logical processor (the
 *             Overall / Per core tabs, or a right-click on the graph);
 *             utilization, measured speed, processes, threads, handles,
 *             up time, the processor's name, base speed, context switches
 *             and inter-processor interrupts per second.
 *   Memory    a graph of the memory in use, and the COMPOSITION BAR: the
 *             RAM split into programs, shared, kernel heap, page tables,
 *             other kernel memory, file cache, free and hardware-reserved
 *             (model.c's memory_composition makes the parts add up), with
 *             a legend and the numbers: in use, available, committed,
 *             cached, the largest free block...
 *   Disk N    one per disk: read and write speed (two lines on one graph),
 *             totals, errors, model, capacity, and each volume's used and
 *             free space as a bar.
 *   Ethernet  one per network adapter: receive and send in bits per
 *             second, totals in bytes and packets, drops and errors, the
 *             link, its address, mask, gateway, DNS server, MAC address,
 *             the DHCP lease, the driver. Without an adapter one card
 *             says so (and names an unsupported one if there is).
 *   Sound     when there is a sound device: how fast it is playing, its
 *             format, volume and output.
 *
 * Hovering a graph shows a tooltip with the exact values of the sample
 * under the pointer (and how long ago it was); hovering the composition
 * bar explains that part of the memory.
 *
 * Everything shown here comes from the monitor (sample.c): this file only
 * describes, so a frame never waits for the kernel. Each view is first
 * built as data (struct view: title, graph, big numbers, facts), then
 * described for kui by one function, so they all look and behave the
 * same. The numbers and facts are kui text (the meaning tree reads them:
 * a screen reader or an agent gets every figure as text); only the graphs
 * are painted (ui.c). Parts are dropped, not squeezed into illegibility,
 * when the window is small: first the facts that don't fit, then the
 * extra section (the composition bar, the volumes), then the card list.
 * The sizes are the page's, in points (view.c measures it).
 */
#include "taskmgr.h"

#define LIST_WIDTH      210
#define CARD_HEIGHT     64
#define CARD_GAP        4
#define TITLE_HEIGHT    44
#define CAPTION_HEIGHT  26
#define FOOT_HEIGHT     20
#define STAT_HEIGHT     52
#define FACT_HEIGHT     20
#define GRAPH_MIN       90
#define CORE_MIN_W      110
#define CORE_CELL_MIN_H 44
#define VOLUME_ROW      30

/* ------------------------------------------------------- the card list -- */

/* An adapter's title as Windows gives it (audit 17 L3): "Wi-Fi" for a
 * wireless one (NET_ADAPTER_WIRELESS), "Ethernet" for the rest; the
 * second of a kind "Ethernet 2", and so on. */
void adapter_title(uint32_t index, char *out, size_t size)
{
    const struct monitor *m = &app.monitor;
    bool wireless = (m->adapters[index].info.flags & NET_ADAPTER_WIRELESS) != 0;
    uint32_t same = 1;                  /* its place among its kind */
    for (uint32_t i = 0; i < index; i++)
        if (((m->adapters[i].info.flags & NET_ADAPTER_WIRELESS) != 0) == wireless)
            same++;
    const char *kind = wireless ? "Wi-Fi" : "Ethernet";
    if (same == 1)
        strlcpy(out, kind, size);
    else
        snprintf(out, size, "%s %u", kind, same);
}

static void item_name(const struct perf_item *it, char *out, size_t size)
{
    const struct monitor *m = &app.monitor;
    switch (it->kind) {
    case PERF_CPU:    strlcpy(out, "CPU", size); break;
    case PERF_MEMORY: strlcpy(out, "Memory", size); break;
    case PERF_DISK:   snprintf(out, size, "Disk %u", it->index); break;
    case PERF_NET:
        if (it->index < m->adapter_count)
            adapter_title(it->index, out, size);
        else
            strlcpy(out, "Network", size);
        break;
    case PERF_SOUND:  strlcpy(out, "Sound", size); break;
    }
}

/* The settings word of an item: "cpu", "memory", "disk:sata0",
 * "net:eth0", "sound" - names, not positions, so a disk added before it
 * doesn't move the choice. */
static void item_key(const struct perf_item *it, char *out, size_t size)
{
    const struct monitor *m = &app.monitor;
    switch (it->kind) {
    case PERF_CPU:    strlcpy(out, "cpu", size); break;
    case PERF_MEMORY: strlcpy(out, "memory", size); break;
    case PERF_DISK:
        snprintf(out, size, "disk:%s", it->index < m->disk_count ? m->disks[it->index].name
                                                                   : "");
        break;
    case PERF_NET:
        snprintf(out, size, "net:%s", it->index < m->adapter_count
                                          ? m->adapters[it->index].info.ifname : "");
        break;
    case PERF_SOUND:  strlcpy(out, "sound", size); break;
    }
}

/* What the settings asked for, until it exists (disks show up a moment
 * after the first sample). */
static char wanted_key[40];

const char *performance_item_key(void)
{
    static char key[40];
    if (app.perf_selected < app.perf_count)
        item_key(&app.perf_items[app.perf_selected], key, sizeof key);
    else
        strlcpy(key, "cpu", sizeof key);
    return key;
}

void performance_select_key(const char *key)
{
    strlcpy(wanted_key, key != NULL ? key : "", sizeof wanted_key);
    performance_refresh_items();
}

void performance_refresh_items(void)
{
    const struct monitor *m = &app.monitor;
    char current[40] = "";
    if (wanted_key[0] != '\0')
        strlcpy(current, wanted_key, sizeof current);
    else if (app.perf_selected < app.perf_count)
        item_key(&app.perf_items[app.perf_selected], current, sizeof current);

    size_t n = 0;
    app.perf_items[n++] = (struct perf_item){ PERF_CPU, 0 };
    app.perf_items[n++] = (struct perf_item){ PERF_MEMORY, 0 };
    for (size_t i = 0; i < m->disk_count && n < PERF_ITEMS_MAX; i++)
        app.perf_items[n++] = (struct perf_item){ PERF_DISK, (uint32_t)i };
    if (m->adapter_count == 0) {
        /* No adapter: one card that says so, rather than no card at all. */
        app.perf_items[n++] = (struct perf_item){ PERF_NET, NET_NONE };
    } else {
        for (size_t i = 0; i < m->adapter_count && n < PERF_ITEMS_MAX; i++)
            app.perf_items[n++] = (struct perf_item){ PERF_NET, (uint32_t)i };
    }
    if (m->audio_present && n < PERF_ITEMS_MAX)
        app.perf_items[n++] = (struct perf_item){ PERF_SOUND, 0 };
    app.perf_count = n;

    /* The same view as before (by name); if it went away, the first of
     * its kind, else CPU. */
    size_t pick = 0;
    bool found = false;
    for (size_t i = 0; i < n && !found; i++) {
        char key[40];
        item_key(&app.perf_items[i], key, sizeof key);
        if (strcmp(key, current) == 0) {
            pick = i;
            found = true;
        }
    }
    if (found && wanted_key[0] != '\0')
        wanted_key[0] = '\0';           /* got it */
    if (!found && current[0] != '\0') {
        for (size_t i = 0; i < n && !found; i++)
            if (strncmp(current, "disk", 4) == 0 ? app.perf_items[i].kind == PERF_DISK
              : strncmp(current, "net", 3) == 0 ? app.perf_items[i].kind == PERF_NET
              : false) {
                pick = i;
                found = true;
            }
    }
    app.perf_selected = pick;
}

kui_id performance_cards_id(void)
{
    static const char *const path[] = { "tm", "body", "content", "page", "performance",
                                        "cards" };
    return view_id(path, 6);
}

static uint64_t disk_scale(const struct disk_row *d)
{
    uint64_t r = ring_max(&d->read_history), w = ring_max(&d->write_history);
    return graph_scale(r > w ? r : w, 100 * 1000);         /* at least 100 KB/s */
}

static uint64_t net_scale(const struct net_row *a)
{
    uint64_t r = ring_max(&a->rx_history), t = ring_max(&a->tx_history);
    return graph_scale(r > t ? r : t, 10 * 1000);          /* at least 10 Kbps */
}

/* The card's second line: the long form if it fits in `width` points,
 * else a short one (a narrow list must not end in "..."). */
static void card_line(kui_ui *ui, const struct perf_item *it, int32_t width, char *line,
                      size_t size)
{
    const struct monitor *m = &app.monitor;
    char a[24], b[24];
    switch (it->kind) {
    case PERF_CPU: {
        unsigned percent = (m->total_permille + 5) / 10;
        format_mhz(m->cpu_mhz, a, sizeof a);
        if (a[0] != '\0')
            snprintf(line, size, "%u%%  %s", percent, a);
        else
            snprintf(line, size, "%u%%", percent);
        if (text_width_points(ui, KUI_F_BODY, line) > width)
            snprintf(line, size, "%u%%", percent);
        return;
    }
    case PERF_MEMORY: {
        unsigned percent = (m->memory_permille + 5) / 10;
        format_bytes(m->memory_used, a, sizeof a);
        format_bytes(m->system.ram_managed, b, sizeof b);
        snprintf(line, size, "%s/%s (%u%%)", a, b, percent);
        if (text_width_points(ui, KUI_F_BODY, line) > width)
            snprintf(line, size, "%u%%", percent);
        return;
    }
    case PERF_DISK: {
        const struct disk_row *d = &m->disks[it->index];
        format_bytes_rate(d->read_rate, a, sizeof a);
        format_bytes_rate(d->write_rate, b, sizeof b);
        snprintf(line, size, "R %s  W %s", a, b);
        if (text_width_points(ui, KUI_F_BODY, line) > width)
            snprintf(line, size, "%s", d->name);
        return;
    }
    case PERF_NET: {
        if (it->index >= m->adapter_count) {
            strlcpy(line, "No adapter", size);
            return;
        }
        const struct net_row *n = &m->adapters[it->index];
        if (!(n->info.flags & NET_ADAPTER_LINK_UP)) {
            strlcpy(line, "Not connected", size);
            return;
        }
        format_bits_rate(n->tx_rate, a, sizeof a);
        format_bits_rate(n->rx_rate, b, sizeof b);
        snprintf(line, size, "S %s  R %s", a, b);
        if (text_width_points(ui, KUI_F_BODY, line) > width)
            snprintf(line, size, "R %s", b);
        return;
    }
    case PERF_SOUND:
        strlcpy(line, (m->audio.flags & AUDIO_FLAG_PLAYING) ? "Playing" : "Idle", size);
        return;
    }
}

/* The series a card's small graph shows: the same histories as the big
 * one. Returns how many, and the scale. */
static size_t card_series(const struct perf_item *it, struct graph_series *series,
                          uint64_t *scale)
{
    static const struct ring empty;
    const struct monitor *m = &app.monitor;
    *scale = PERMILLE_MAX;
    switch (it->kind) {
    case PERF_CPU:
        series[0] = (struct graph_series){ &m->total_history, KUI_C_RESOURCE_CPU };
        return 1;
    case PERF_MEMORY:
        series[0] = (struct graph_series){ &m->memory_history, KUI_C_RESOURCE_MEMORY };
        return 1;
    case PERF_DISK: {
        if (it->index >= m->disk_count)
            break;
        const struct disk_row *d = &m->disks[it->index];
        series[0] = (struct graph_series){ &d->read_history, KUI_C_RESOURCE_DISK };
        series[1] = (struct graph_series){ &d->write_history, KUI_C_RESOURCE_DISK };
        *scale = disk_scale(d);
        return 2;
    }
    case PERF_NET: {
        if (it->index >= m->adapter_count)
            break;
        const struct net_row *n = &m->adapters[it->index];
        series[0] = (struct graph_series){ &n->rx_history, KUI_C_RESOURCE_NETWORK };
        series[1] = (struct graph_series){ &n->tx_history, KUI_C_RESOURCE_NETWORK };
        *scale = net_scale(n);
        return 2;
    }
    case PERF_SOUND:
        series[0] = (struct graph_series){ &m->audio_history, KUI_C_RESOURCE_SOUND };
        *scale = graph_scale(ring_max(&m->audio_history), 1000);
        return 1;
    }
    series[0] = (struct graph_series){ &empty, KUI_C_RESOURCE_NETWORK };
    return 1;
}

static void paint_spark(void *user, struct gfx_surface *s, struct gfx_rect r,
                        const struct kui_theme *theme, uint32_t scale)
{
    (void)scale;
    size_t i = (size_t)(uintptr_t)user;
    if (i >= app.perf_count)
        return;
    struct graph_series series[2];
    uint64_t top;
    size_t count = card_series(&app.perf_items[i], series, &top);
    draw_graph(s, r, theme, series, count, top, false, app.monitor.samples, -1);
}

static struct kui_painter spark_painters[PERF_ITEMS_MAX];

static void cards(kui_ui *ui, int32_t list_w, int32_t list_h)
{
    struct kui_range in;
    kui_list(ui, in, KUI_KEY("cards"), .width = KUI_FIXED(list_w), .height = KUI_FIXED(list_h),
             .count = (uint32_t)app.perf_count, .item_height = CARD_HEIGHT, .gap = CARD_GAP,
             .value = (int32_t)app.perf_selected, .msg = MSG_CARDS, .name = "Resources") {
        for (uint32_t i = in.first; i < in.first + in.count && i < app.perf_count; i++) {
            const struct perf_item *it = &app.perf_items[i];
            char name[48], line[96], label[160];
            item_name(it, name, sizeof name);
            card_line(ui, it, list_w - 90, line, sizeof line);
            snprintf(label, sizeof label, "%s, %s", name, line);
            spark_painters[i] = (struct kui_painter){
                .paint = paint_spark, .user = (void *)(uintptr_t)i,
                .version = app.monitor.samples };
            kui_item(ui, .value = (int32_t)i, KUI_KEY_N("card", i),
                     .checked = i == app.perf_selected, .classes = "perf-card", .name = label) {
                kui_row(ui, .width = KUI_GROW, .height = KUI_GROW,
                        .pad = { .left = 10, .right = 8, .top = 12 }, .gap = 12) {
                    kui_custom(ui, KUI_KEY("graph"), .width = KUI_FIXED(60),
                               .height = KUI_FIXED(CARD_HEIGHT - 24),
                               .painter = &spark_painters[i]);
                    kui_column(ui, .width = KUI_GROW, .gap = 2) {
                        kui_text(ui, name, KUI_KEY("name"), .width = KUI_GROW,
                                 .height = KUI_FIXED(20), .font = KUI_FONT(KUI_F_SUBTITLE));
                        kui_text(ui, line, KUI_KEY("line"), .width = KUI_GROW,
                                 .height = KUI_FIXED(18), .color = KUI_TOKEN(KUI_C_TEXT_2));
                    }
                }
            }
        }
    }
}

/* --------------------------------------------------- a view, as data -- */

enum value_kind { VALUE_PERMILLE, VALUE_BYTES_RATE, VALUE_BITS_RATE };

#define STATS_MAX   8
#define FACTS_MAX   22
#define TEXT_W      64

enum extra { EXTRA_NONE, EXTRA_MEMORY, EXTRA_VOLUMES };

struct view {
    char    title[48];
    char    subtitle[64];
    char    caption[64];                /* above the graph, left            */
    char    top[24];                    /* above the graph, right: scale    */
    struct graph_series series[2];
    const char *series_names[2];
    size_t  series_count;
    uint64_t scale;
    enum value_kind kind;
    bool    toggle;                     /* the CPU's Overall / Per core     */
    bool    per_core;                   /* the graph area is a grid of cores */
    struct { const char *label; char value[TEXT_W]; } stats[STATS_MAX];
    size_t  stat_count;
    struct { const char *label; char value[TEXT_W]; } facts[FACTS_MAX];
    size_t  fact_count;
    enum extra extra;                   /* between the graph and the numbers */
    const struct disk_row *disk;        /* EXTRA_VOLUMES: its volumes        */
};

/* Built for each frame of the page, and kept for the painters and the
 * tooltip, which run after the view (in the same frame). */
static struct view view;
static uint64_t parts[MEM_PART_COUNT];  /* the composition, for its bar      */

#define STAT(lbl, ...) do {                                                   \
        if (view.stat_count < STATS_MAX) {                                    \
            view.stats[view.stat_count].label = (lbl);                        \
            snprintf(view.stats[view.stat_count].value, TEXT_W, __VA_ARGS__); \
            view.stat_count++;                                                \
        }                                                                     \
    } while (0)
#define FACT(lbl, ...) do {                                                   \
        if (view.fact_count < FACTS_MAX) {                                    \
            view.facts[view.fact_count].label = (lbl);                        \
            snprintf(view.facts[view.fact_count].value, TEXT_W, __VA_ARGS__); \
            view.fact_count++;                                                \
        }                                                                     \
    } while (0)

static void format_value(enum value_kind kind, uint64_t v, char *out, size_t size)
{
    switch (kind) {
    case VALUE_PERMILLE:   format_permille((uint32_t)(v > PERMILLE_MAX ? PERMILLE_MAX : v),
                                           out, size); break;
    case VALUE_BYTES_RATE: format_bytes_rate(v, out, size); break;
    case VALUE_BITS_RATE:  format_bits_rate(v, out, size); break;
    }
}

/* ------------------------------------------------------------- CPU -- */

static void build_cpu(void)
{
    const struct monitor *m = &app.monitor;
    char a[32], b[32];
    strlcpy(view.title, "CPU", sizeof view.title);
    strlcpy(view.subtitle, m->cpu_brand[0] ? m->cpu_brand : "x86-64", sizeof view.subtitle);
    view.toggle = true;
    view.per_core = app.cpu_per_core && m->cpu_count > 1;
    strlcpy(view.caption, view.per_core ? "% Utilization of each logical processor"
                                        : "% Utilization over 60 samples", sizeof view.caption);
    strlcpy(view.top, "100%", sizeof view.top);
    view.series[0] = (struct graph_series){ &m->total_history, KUI_C_RESOURCE_CPU };
    view.series_names[0] = "Utilization";
    view.series_count = 1;
    view.scale = PERMILLE_MAX;
    view.kind = VALUE_PERMILLE;

    format_permille(m->total_permille, a, sizeof a);
    STAT("Utilization", "%s", a);
    format_mhz(m->cpu_mhz, a, sizeof a);
    STAT("Speed", "%s", a[0] ? a : "-");
    STAT("Processes", "%u", m->running);
    format_count(m->threads, a, sizeof a);
    STAT("Threads", "%s", a);
    format_count(m->handles, a, sizeof a);
    STAT("Handles", "%s", a);
    format_uptime(m->system.uptime_ms, a, sizeof a);
    STAT("Up time", "%s", a);

    format_mhz(m->cpu_base_mhz, a, sizeof a);
    FACT("Base speed:", "%s", a[0] ? a : "not reported");
    FACT("Logical processors:", "%zu", m->cpu_count);
    FACT("Vendor:", "%s", m->cpu_vendor[0] ? m->cpu_vendor : "unknown");
    FACT("Virtual machine:", "%s", m->cpu_virtual ? "Yes" : "No");
    if (m->cpu_count > 0) {
        size_t busiest = 0;
        for (size_t i = 1; i < m->cpu_count; i++)
            if (m->cpu_permille[i] > m->cpu_permille[busiest])
                busiest = i;
        format_permille(m->cpu_permille[busiest], a, sizeof a);
        FACT("Busiest processor:", "CPU %u (%s)", m->cpus[busiest].index, a);
        FACT("Timer:", "%u Hz", m->cpus[0].ticks_per_second);
    }
    format_count(m->switch_rate, a, sizeof a);
    format_count(m->sched.context_switches, b, sizeof b);
    FACT("Context switches:", "%s/s", a);
    FACT("Switches in all:", "%s", b);
    format_count(m->ipi_rate, a, sizeof a);
    FACT("CPU-to-CPU IPIs:", "%s/s", a);
    format_count(m->sched.tlb_shootdowns, a, sizeof a);
    FACT("TLB shootdowns:", "%s", a);
    format_count(m->sched.threads, a, sizeof a);
    FACT("All threads:", "%s", a);
    if (m->cpu_error != 0)
        FACT("Processor counters:", "unavailable (%s)", error_name(-m->cpu_error));
    else if (m->total_history.count == 0)
        FACT("Measuring:", "until the next sample...");
}

/* ----------------------------------------------------------- memory -- */

static const char *part_explanation(enum mem_part p)
{
    switch (p) {
    case MEM_PROGRAMS:     return "Code, data, stacks and heaps of programs";
    case MEM_SHARED:       return "Shared between programs: window pictures...";
    case MEM_KERNEL_HEAP:  return "The kernel's own data (kmalloc)";
    case MEM_PAGE_TABLES:  return "Maps from program addresses to RAM";
    case MEM_KERNEL_OTHER: return "Kernel stacks, drivers' buffers, bitmaps";
    case MEM_FILE_CACHE:   return "Disk blocks and file pages kept in RAM to be fast";
    case MEM_FREE:         return "Not used: ready for anything";
    case MEM_RESERVED:     return "Firmware and devices: never handed out";
    case MEM_PART_COUNT:   break;
    }
    return "";
}

static void build_memory(void)
{
    const struct monitor *m = &app.monitor;
    const struct system_info *info = &m->system;
    const struct memory_stats *ms = &m->memory;
    char a[32], b[32];
    strlcpy(view.title, "Memory", sizeof view.title);
    format_bytes(info->ram_reported, a, sizeof a);
    snprintf(view.subtitle, sizeof view.subtitle, "%s RAM", a);
    strlcpy(view.caption, "Memory in use", sizeof view.caption);
    format_bytes(info->ram_managed, view.top, sizeof view.top);
    view.series[0] = (struct graph_series){ &m->memory_history, KUI_C_RESOURCE_MEMORY };
    view.series_names[0] = "In use";
    view.series_count = 1;
    view.scale = PERMILLE_MAX;
    view.kind = VALUE_PERMILLE;
    if (m->have_memory_stats) {
        memory_composition(ms, parts);
        view.extra = EXTRA_MEMORY;
    }

    format_bytes(m->memory_used, a, sizeof a);
    STAT("In use", "%s (%u%%)", a, (m->memory_permille + 5) / 10);
    format_bytes(info->ram_available, a, sizeof a);
    STAT("Available", "%s", a);
    /* Committed: what is in use, plus what programs were promised but
     * have not touched yet (RAM is given at the first touch, K94). */
    format_bytes(m->memory_used + (m->have_memory_stats ? ms->promised : 0), a, sizeof a);
    format_bytes(info->ram_managed, b, sizeof b);
    STAT("Committed", "%s/%s", a, b);
    if (m->have_memory_stats) {
        format_bytes(ms->file_cache + ms->page_cache, a, sizeof a);
        STAT("Cached", "%s", a);
        format_bytes(ms->largest_free, a, sizeof a);
        STAT("Largest free block", "%s", a);
    }
    format_bytes(info->ram_peak_used, a, sizeof a);
    STAT("Peak in use", "%s", a);

    format_bytes(info->ram_managed, a, sizeof a);
    FACT("Managed:", "%s", a);
    format_bytes(info->ram_reported, a, sizeof a);
    FACT("Installed:", "%s", a);
    format_bytes(info->ram_reserved, a, sizeof a);
    FACT("Hardware reserved:", "%s", a);
    if (m->have_memory_stats) {
        format_bytes(ms->programs, a, sizeof a);
        FACT("Programs:", "%s", a);
        format_bytes(ms->shared, a, sizeof a);
        FACT("Shared:", "%s", a);
        format_bytes(ms->kernel_heap_used, a, sizeof a);
        format_bytes(ms->kernel_heap, b, sizeof b);
        FACT("Kernel heap:", "%s of %s", a, b);
        format_bytes(ms->page_tables, a, sizeof a);
        FACT("Page tables:", "%s", a);
        format_bytes(ms->file_cache, a, sizeof a);
        format_bytes(ms->file_cache_dirty, b, sizeof b);
        FACT("File cache:", "%s", a);
        FACT("Not yet written:", "%s", b);
        format_bytes(ms->page_cache, a, sizeof a);
        FACT("Mapped files:", "%s", a);
        format_bytes(ms->promised, a, sizeof a);
        FACT("Promised, not touched:", "%s", a);
        format_count(ms->failed_allocations, a, sizeof a);
        FACT("Failed allocations:", "%s", a);
    }
    format_bytes(info->kernel_heap_peak, a, sizeof a);
    FACT("Heap peak:", "%s", a);
    if (m->system_error != 0)
        FACT("Memory figures:", "unavailable (%s)", error_name(-m->system_error));
}

/* The legend's entries flow left to right, wrapping, in `width` points:
 * which line each part goes on (-1: not shown); returns the lines. */
static int32_t legend_lines(kui_ui *ui, int32_t width, int line_of[MEM_PART_COUNT],
                            char text[MEM_PART_COUNT][64])
{
    int32_t x = 0, lines = 1;
    for (int p = 0; p < MEM_PART_COUNT; p++) {
        line_of[p] = -1;
        if (parts[p] == 0 && p != MEM_FREE)
            continue;
        char size[24];
        format_bytes(parts[p], size, sizeof size);
        snprintf(text[p], 64, "%s %s", mem_part_name((enum mem_part)p), size);
        int32_t w = 16 + text_width_points(ui, KUI_F_CAPTION, text[p]) + 18;
        if (x > 0 && x + w > width) {
            x = 0;
            lines++;
        }
        line_of[p] = lines - 1;
        x += w;
    }
    return lines;
}

/* Where part p is drawn in a bar `w` pixels wide: each part as wide as
 * its share, at least 2 pixels if not empty (so a small part is still
 * there to point at); the last takes the rest. False if it has none. */
static bool part_span(int p, int32_t w, int32_t *x0, int32_t *width)
{
    uint64_t total = 0;
    for (int i = 0; i < MEM_PART_COUNT; i++)
        total += parts[i];
    int32_t x = 0;
    for (int i = 0; i < MEM_PART_COUNT; i++) {
        if (parts[i] == 0 || total == 0)
            continue;
        int32_t pw = (int32_t)((int64_t)w * (int64_t)(parts[i] / 1024) /
                               (int64_t)(total / 1024 > 0 ? total / 1024 : 1));
        if (pw < 2)
            pw = 2;
        if (x + pw > w || i == MEM_RESERVED)
            pw = w - x;
        if (pw <= 0)
            continue;
        if (i == p) {
            *x0 = x;
            *width = pw;
            return true;
        }
        x += pw;
    }
    return false;
}

static void paint_parts(void *user, struct gfx_surface *s, struct gfx_rect bar,
                        const struct kui_theme *theme, uint32_t scale)
{
    (void)user;
    (void)scale;
    uint32_t ground = kui_theme_color(theme, KUI_C_EDITOR);
    gfx_fill_rect(s, bar, ground);
    for (int p = 0; p < MEM_PART_COUNT; p++) {
        int32_t x, w;
        if (!part_span(p, bar.w, &x, &w))
            continue;
        uint32_t color = mem_part_color(theme, (enum mem_part)p);
        bool hot = app.graph.id == GRAPH_PARTS && app.graph.part == p;
        gfx_fill_rect(s, gfx_rect_make(bar.x + x, bar.y, w, bar.h),
                      hot ? gfx_mix(color, 0xFFFFFFFFu, 0x40) : color);
        if (x > 0)
            gfx_draw_vline(s, bar.x + x, bar.y, bar.h, ground);
    }
    gfx_draw_rect(s, bar, 1, kui_theme_color(theme, KUI_C_CARD_BORDER));
}

static void paint_swatch(void *user, struct gfx_surface *s, struct gfx_rect r,
                         const struct kui_theme *theme, uint32_t scale)
{
    gfx_fill_round_rect(s, r, (int32_t)(2 * scale / 100),
                        mem_part_color(theme, (enum mem_part)(uintptr_t)user));
}

static struct kui_painter parts_painter, swatches[MEM_PART_COUNT];

static int32_t memory_extra_height(kui_ui *ui, int32_t width)
{
    int line_of[MEM_PART_COUNT];
    char text[MEM_PART_COUNT][64];
    return 22 + 30 + 6 + legend_lines(ui, width, line_of, text) * 20 + 6;
}

static void memory_extra(kui_ui *ui, int32_t width, uint64_t version)
{
    int line_of[MEM_PART_COUNT];
    char text[MEM_PART_COUNT][64];
    int32_t lines = legend_lines(ui, width, line_of, text);
    kui_text(ui, "Memory composition", KUI_KEY("heading"), .width = KUI_GROW,
             .height = KUI_FIXED(22), .font = KUI_FONT(KUI_F_STRONG));
    parts_painter = (struct kui_painter){ .paint = paint_parts, .version = version };
    kui_custom(ui, KUI_KEY("bar"), .width = KUI_GROW, .height = KUI_FIXED(30),
               .painter = &parts_painter, .msg = MSG_PARTS, .flags = KUI_TRACK,
               .name = "Memory composition bar");
    kui_box(ui, .height = KUI_FIXED(6));
    for (int32_t l = 0; l < lines; l++)
        kui_row(ui, KUI_KEY_N("legend", (uint64_t)l), .width = KUI_GROW,
                .height = KUI_FIXED(20), .gap = 18) {
            for (int p = 0; p < MEM_PART_COUNT; p++) {
                if (line_of[p] != l)
                    continue;
                swatches[p] = (struct kui_painter){ .paint = paint_swatch,
                                                    .user = (void *)(uintptr_t)p, .version = 1 };
                kui_row(ui, KUI_KEY_N("part", (uint64_t)p), .gap = 6, .align_y = KUI_CENTER,
                        .height = KUI_GROW) {
                    kui_custom(ui, .width = KUI_FIXED(10), .height = KUI_FIXED(10),
                               .painter = &swatches[p]);
                    kui_text(ui, text[p], .font = KUI_FONT(KUI_F_CAPTION),
                             .color = KUI_TOKEN(KUI_C_TEXT_2));
                }
            }
        }
    kui_box(ui, .height = KUI_FIXED(6));
}

/* -------------------------------------------------------------- disks -- */

static const char *bus_name(uint32_t bus)
{
    switch (bus) {
    case DISK_BUS_SATA:   return "SATA";
    case DISK_BUS_NVME:   return "NVMe";
    case DISK_BUS_USB:    return "USB";
    case DISK_BUS_MEMORY: return "RAM disk";
    default:              return "Other";
    }
}

static int32_t volumes_height(void)
{
    if (view.disk == NULL || view.disk->volume_count == 0)
        return 0;
    return 22 + (int32_t)view.disk->volume_count * VOLUME_ROW + 4;
}

static void volumes(kui_ui *ui, int32_t width)
{
    const struct disk_row *d = view.disk;
    kui_text(ui, "Volumes", KUI_KEY("heading"), .width = KUI_GROW, .height = KUI_FIXED(22),
             .font = KUI_FONT(KUI_F_STRONG));
    int32_t name_w = width / 4 > 200 ? 200 : width / 4;
    int32_t text_wd = width / 3 > 220 ? 220 : width / 3;
    for (size_t i = 0; i < d->volume_count; i++) {
        const struct volume_row *v = &d->volumes[i];
        char name[128], text[64], a[24], b[24];
        snprintf(name, sizeof name, "%s%s%s  %s", v->label[0] ? v->label : v->device,
                 v->mount[0] ? "  " : "", v->mount, v->kind);
        format_bytes(v->bytes, b, sizeof b);
        bool known = v->free_known && v->bytes > 0;
        int32_t permille = 0;
        if (known) {
            format_bytes(v->free, a, sizeof a);
            snprintf(text, sizeof text, "%s free of %s", a, b);
            uint64_t used = v->bytes - v->free;
            permille = (int32_t)((used / 1024) * 1000 /
                                 (v->bytes / 1024 > 0 ? v->bytes / 1024 : 1));
        } else {
            snprintf(text, sizeof text, "%s, free space unknown", b);
        }
        kui_row(ui, KUI_KEY_N("volume", i), .width = KUI_GROW, .height = KUI_FIXED(VOLUME_ROW),
                .gap = 8) {
            kui_text(ui, name, KUI_KEY("name"), .width = KUI_FIXED(name_w - 8),
                     .height = KUI_FIXED(VOLUME_ROW - 6));
            /* Nearly full (over 90%) turns red, as in Windows Explorer. */
            kui_column(ui, .width = KUI_GROW, .pad = { .top = 6 }) {
                if (known)
                    kui_progress(ui, KUI_KEY("used"), .width = KUI_GROW, .value = permille,
                                 .max = 1000, .danger_at = 900, .name = text);
                else
                    kui_box(ui, .width = KUI_GROW, .height = KUI_FIXED(12), .radius = 4,
                            .border = KUI_TOKEN(KUI_C_SEPARATOR));
            }
            kui_text(ui, text, KUI_KEY("free"), .width = KUI_FIXED(text_wd),
                     .height = KUI_FIXED(VOLUME_ROW - 6), .text_align = KUI_END,
                     .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_2));
        }
    }
    kui_box(ui, .height = KUI_FIXED(4));
}

static void build_disk(uint32_t index)
{
    const struct monitor *m = &app.monitor;
    if (index >= m->disk_count)
        return;
    const struct disk_row *d = &m->disks[index];
    view.disk = d;
    char a[32], b[32];
    snprintf(view.title, sizeof view.title, "Disk %u (%s)", index, d->name);
    strlcpy(view.subtitle, d->model[0] ? d->model : bus_name(d->bus), sizeof view.subtitle);
    strlcpy(view.caption, "Transfer rate: read and write", sizeof view.caption);
    view.scale = disk_scale(d);
    format_bytes_rate(view.scale, view.top, sizeof view.top);
    view.series[0] = (struct graph_series){ &d->read_history, KUI_C_RESOURCE_DISK };
    view.series[1] = (struct graph_series){ &d->write_history, KUI_C_RESOURCE_DISK };
    view.series_names[0] = "Read";
    view.series_names[1] = "Write";
    view.series_count = 2;
    view.kind = VALUE_BYTES_RATE;
    view.extra = EXTRA_VOLUMES;

    format_bytes_rate(d->read_rate, a, sizeof a);
    STAT("Read speed", "%s", a);
    format_bytes_rate(d->write_rate, a, sizeof a);
    STAT("Write speed", "%s", a);
    format_bytes(d->sectors_read * DISK_SECTOR, a, sizeof a);
    STAT("Read in all", "%s", a);
    format_bytes(d->sectors_written * DISK_SECTOR, a, sizeof a);
    STAT("Written in all", "%s", a);

    format_bytes(d->sectors * DISK_SECTOR, a, sizeof a);
    format_count(d->sectors, b, sizeof b);
    FACT("Capacity:", "%s", a);
    FACT("Sectors:", "%s", b);
    FACT("Model:", "%s", d->model[0] ? d->model : "unknown");
    FACT("Connected by:", "%s", bus_name(d->bus));
    FACT("Device:", "/dev/%s", d->name);
    if (d->flags & DISK_READ_ONLY)
        FACT("Read only:", "Yes%s%s", d->read_only_reason[0] ? " - " : "",
             d->read_only_reason);
    else
        FACT("Read only:", "No");
    FACT("Removable:", "%s", (d->flags & DISK_REMOVABLE) ? "Yes" : "No");
    format_count(d->io_errors, a, sizeof a);
    FACT("Errors:", "%s", a);
    FACT("Volumes:", "%zu", d->volume_count);
    if (m->disk_error != 0)
        FACT("Disk counters:", "unavailable (%s)", error_name(-m->disk_error));
}

/* ------------------------------------------------------------ network -- */

static void build_network(uint32_t index)
{
    const struct monitor *m = &app.monitor;
    char a[32], b[32];
    static const struct ring empty;
    if (index >= m->adapter_count) {
        /* The empty state: no graph to speak of, just what is known. */
        strlcpy(view.title, "Network", sizeof view.title);
        strlcpy(view.subtitle, "No network adapter", sizeof view.subtitle);
        strlcpy(view.caption, "Throughput", sizeof view.caption);
        strlcpy(view.top, "10 Kbps", sizeof view.top);
        view.series[0] = (struct graph_series){ &empty, KUI_C_RESOURCE_NETWORK };
        view.series_names[0] = "Receive";
        view.series_count = 1;
        view.scale = 10000;
        view.kind = VALUE_BITS_RATE;
        STAT("Adapters", "0");
        if (m->net.unsupported > 0)
            FACT("Found but not supported:", "%s", m->net.unsupported_name[0]
                                                    ? m->net.unsupported_name : "an adapter");
        FACT("Why nothing shows:", "Kovalen drives Intel e1000/e1000e and Realtek");
        FACT("", "RTL8168 network cards and Intel Wi-Fi (iwlwifi);");
        FACT("", "none is in this machine.");
        if (m->net_error != 0)
            FACT("Network status:", "unavailable (%s)", error_name(-m->net_error));
        return;
    }
    const struct net_row *n = &m->adapters[index];
    const struct net_adapter_info *in = &n->info;
    bool link = (in->flags & NET_ADAPTER_LINK_UP) != 0;
    bool gbps = in->speed_mbps >= 1000 && in->speed_mbps % 1000 == 0;
    adapter_title(index, view.title, sizeof view.title);
    strlcpy(view.subtitle, in->name[0] ? in->name : in->driver, sizeof view.subtitle);
    strlcpy(view.caption, "Throughput: receive and send", sizeof view.caption);
    view.scale = net_scale(n);
    format_bits_rate(view.scale, view.top, sizeof view.top);
    view.series[0] = (struct graph_series){ &n->rx_history, KUI_C_RESOURCE_NETWORK };
    view.series[1] = (struct graph_series){ &n->tx_history, KUI_C_RESOURCE_NETWORK };
    view.series_names[0] = "Receive";
    view.series_names[1] = "Send";
    view.series_count = 2;
    view.kind = VALUE_BITS_RATE;

    format_bits_rate(n->tx_rate, a, sizeof a);
    STAT("Send", "%s", a);
    format_bits_rate(n->rx_rate, a, sizeof a);
    STAT("Receive", "%s", a);
    format_bytes(in->tx_bytes, a, sizeof a);
    STAT("Sent in all", "%s", a);
    format_bytes(in->rx_bytes, a, sizeof a);
    STAT("Received in all", "%s", a);

    FACT("Interface:", "%s", in->ifname);
    FACT("Driver:", "%s (%s)", in->driver, (in->flags & NET_ADAPTER_INTERRUPTS)
                                             ? "interrupts" : "polling");
    FACT("PCI address:", "%s", in->location);
    if (link)
        FACT("Link:", "%u %s, %s duplex",
             gbps ? in->speed_mbps / 1000 : in->speed_mbps, gbps ? "Gbps" : "Mbps",
             (in->flags & NET_ADAPTER_FULL_DUPLEX) ? "full" : "half");
    else
        FACT("Link:", "None (no cable)");
    format_ipv4(in->ipv4, a, sizeof a);
    format_ipv4(in->netmask, b, sizeof b);
    FACT("IPv4 address:", "%s", a);
    FACT("Subnet mask:", "%s", b);
    format_ipv4(in->gateway, a, sizeof a);
    FACT("Default gateway:", "%s", a);
    format_ipv4(in->dns, a, sizeof a);
    FACT("DNS server:", "%s", a);
    if (in->flags & NET_ADAPTER_DHCP) {
        format_duration(in->lease_seconds, a, sizeof a);
        FACT("DHCP lease:", "%s left", a);
    } else {
        FACT("DHCP lease:", "%s", (in->flags & NET_ADAPTER_IPV4) ? "none (fixed address)"
                                                                  : "none yet");
    }
    if (in->flags & NET_ADAPTER_MAC_HIDDEN)
        strlcpy(a, "(root only)", sizeof a);
    else
        format_mac(in->mac, a, sizeof a);
    FACT("MAC address:", "%s", a);
    format_count(in->tx_packets, a, sizeof a);
    format_count(in->rx_packets, b, sizeof b);
    FACT("Packets sent:", "%s", a);
    FACT("Packets received:", "%s", b);
    format_count(in->tx_dropped, a, sizeof a);
    format_count(in->rx_dropped, b, sizeof b);
    FACT("Dropped:", "%s out, %s in", a, b);
    format_count(in->rx_errors, a, sizeof a);
    FACT("Receive errors:", "%s", a);
    FACT("Link changes:", "%lu", (unsigned long)in->link_changes);
}

/* -------------------------------------------------------------- sound -- */

static void build_sound(void)
{
    const struct monitor *m = &app.monitor;
    const struct audio_info *au = &m->audio;
    char a[32];
    strlcpy(view.title, "Sound", sizeof view.title);
    strlcpy(view.subtitle, au->name[0] ? au->name : "Sound device", sizeof view.subtitle);
    strlcpy(view.caption, "Data played", sizeof view.caption);
    view.scale = graph_scale(ring_max(&m->audio_history), 1000);
    format_bytes_rate(view.scale, view.top, sizeof view.top);
    view.series[0] = (struct graph_series){ &m->audio_history, KUI_C_RESOURCE_SOUND };
    view.series_names[0] = "Played";
    view.series_count = 1;
    view.kind = VALUE_BYTES_RATE;

    format_bytes_rate(m->audio_rate, a, sizeof a);
    STAT("Playing", "%s", a);
    STAT("Volume", "%u%%%s", au->volume, (au->flags & AUDIO_FLAG_MUTED) ? " (muted)" : "");
    format_bytes(au->played_bytes, a, sizeof a);
    STAT("Played in all", "%s", a);

    FACT("Output:", "%s", au->output[0] ? au->output : "unknown");
    FACT("Format:", "%u Hz, %u-bit, %u channel%s", au->sample_rate, au->bits, au->channels,
         au->channels == 1 ? "" : "s");
    FACT("State:", "%s", (au->flags & AUDIO_FLAG_PLAYING) ? "Playing" : "Idle");
    format_bytes(au->queued_bytes, a, sizeof a);
    FACT("Waiting to play:", "%s", a);
    format_bytes(au->buffer_bytes, a, sizeof a);
    FACT("Buffer:", "%s", a);
    FACT("Volume control:", "%s", (au->flags & AUDIO_FLAG_HW_VOLUME)
                                      ? "the codec's amplifier" : "in software");
}

/* Describe the selected view (into `view`). */
static void build_view_of_selection(void)
{
    memset(&view, 0, sizeof view);
    const struct perf_item *it = app.perf_selected < app.perf_count
                               ? &app.perf_items[app.perf_selected] : NULL;
    if (it == NULL || it->kind == PERF_CPU) {
        build_cpu();
        return;
    }
    switch (it->kind) {
    case PERF_MEMORY: build_memory(); break;
    case PERF_DISK:   build_disk(it->index); break;
    case PERF_NET:    build_network(it->index); break;
    case PERF_SOUND:  build_sound(); break;
    case PERF_CPU:    break;
    }
    if (view.series_count == 0) {       /* a disk that just went away */
        memset(&view, 0, sizeof view);
        build_cpu();
    }
}

/* ----------------------------------------------------------- the graphs -- */

/* The processors' grid in `area` (pixels): cell i's rectangle. Squarer
 * cells: fewer columns while the rows would be too flat. */
static struct gfx_rect core_cell(struct gfx_rect area, size_t i, uint32_t scale)
{
    size_t cpus = app.monitor.cpu_count;
    int32_t gap = kui_scaled(6, scale), min_w = kui_scaled(CORE_MIN_W, scale);
    size_t columns = area.w / min_w > 0 ? (size_t)(area.w / min_w) : 1;
    if (columns > cpus)
        columns = cpus;
    while (columns > 1) {
        size_t rows = (cpus + columns - 1) / columns;
        int32_t cell_h = (area.h - (int32_t)(rows - 1) * gap) / (int32_t)rows;
        int32_t cell_w = (area.w - (int32_t)(columns - 1) * gap) / (int32_t)columns;
        if (cell_h * 3 >= cell_w)
            break;
        columns--;
    }
    if (columns == 0)
        columns = 1;
    size_t rows = (cpus + columns - 1) / columns;
    if (rows == 0)
        rows = 1;
    int32_t cell_w = (area.w - (int32_t)(columns - 1) * gap) / (int32_t)columns;
    int32_t cell_h = (area.h - (int32_t)(rows - 1) * gap) / (int32_t)rows;
    if (cell_h < kui_scaled(CORE_CELL_MIN_H / 2, scale))
        cell_h = kui_scaled(CORE_CELL_MIN_H / 2, scale);
    return gfx_rect_make(area.x + (int32_t)(i % columns) * (cell_w + gap),
                         area.y + (int32_t)(i / columns) * (cell_h + gap), cell_w, cell_h);
}

static int hover_of(enum graph_id id, int core)
{
    if (app.graph.id != id || (id == GRAPH_CORES && app.graph.core != core))
        return -1;
    return app.graph.index;
}

static void paint_main(void *user, struct gfx_surface *s, struct gfx_rect r,
                       const struct kui_theme *theme, uint32_t scale)
{
    (void)user;
    (void)scale;
    draw_graph(s, r, theme, view.series, view.series_count, view.scale, true,
               app.monitor.samples, hover_of(GRAPH_MAIN, 0));
}

static void paint_cores(void *user, struct gfx_surface *s, struct gfx_rect area,
                        const struct kui_theme *theme, uint32_t scale)
{
    (void)user;
    const struct monitor *m = &app.monitor;
    const struct gfx_font *small = kui_theme_font(theme, KUI_F_CAPTION, scale);
    uint32_t ink = kui_theme_color(theme, KUI_C_TEXT_2);
    for (size_t i = 0; i < m->cpu_count; i++) {
        struct gfx_rect cell = core_cell(area, i, scale);
        struct graph_series series = { &m->cpu_history[i], KUI_C_RESOURCE_CPU };
        draw_graph(s, cell, theme, &series, 1, PERMILLE_MAX, cell.h >= kui_scaled(60, scale),
                   m->samples, hover_of(GRAPH_CORES, (int)i));
        if (small == NULL)
            continue;
        char label[32], value[16];
        snprintf(label, sizeof label, "CPU %u", m->cpus[i].index);
        format_permille(m->cpu_permille[i], value, sizeof value);
        int32_t in = kui_scaled(5, scale), top = kui_scaled(3, scale);
        gfx_draw_text(s, small, cell.x + in, cell.y + top, label, ink);
        gfx_draw_text_in(s, small, gfx_rect_make(cell.x, cell.y + top, cell.w - in,
                                                 kui_scaled(14, scale)),
                         value, GFX_ALIGN_RIGHT, ink);
    }
}

/* The legend of a two-line graph: a short line of each colour. */
static void paint_legend_line(void *user, struct gfx_surface *s, struct gfx_rect r,
                              const struct kui_theme *theme, uint32_t scale)
{
    size_t k = (size_t)(uintptr_t)user;
    if (k >= view.series_count)
        return;
    uint32_t color = kui_theme_color(theme, view.series[k].color);
    if (k > 0)
        color = gfx_mix(color, 0xFFFFFFFFu, 0x60);
    float y = (float)r.y + (float)r.h / 2.0f;
    gfx_draw_line_smooth(s, (float)r.x, y, (float)(r.x + r.w), y,
                         (k == 0 ? 2.5f : 1.5f) * (float)scale / 100.0f, color);
}

static struct kui_painter main_painter, cores_painter, legend_painters[2];

/* What changes the graphs' pictures: a new sample, or the pointer on
 * another sample or part. */
static uint64_t graphs_version(void)
{
    return (app.monitor.samples << 24) ^ ((uint64_t)app.graph.id << 20) ^
           ((uint64_t)(app.graph.core & 0xFF) << 12) ^ ((uint64_t)(app.graph.part & 0xF) << 8) ^
           (uint64_t)(app.graph.index & 0xFF) ^ (app.cpu_per_core ? 1ull << 63 : 0);
}

/* ---------------------------------------------------------- the detail -- */

static void caption_row(kui_ui *ui, int32_t w)
{
    const struct monitor *m = &app.monitor;
    int32_t top_w = text_width_points(ui, KUI_F_CAPTION, view.top) + 8;
    kui_row(ui, KUI_KEY("caption"), .width = KUI_GROW, .height = KUI_FIXED(CAPTION_HEIGHT)) {
        kui_text(ui, view.caption, KUI_KEY("what"), .width = KUI_FIXED(w / 2),
                 .height = KUI_GROW, .font = KUI_FONT(KUI_F_CAPTION),
                 .color = KUI_TOKEN(KUI_C_TEXT_2));
        kui_box(ui, .width = KUI_GROW);
        if (view.toggle && m->cpu_count > 1) {
            /* Overall / Per core: Windows' tabs over the graph. */
            static const char *const labels[2] = { "Overall", "Per core" };
            kui_row(ui, KUI_KEY("toggle"), .gap = 4, .height = KUI_FIXED(24),
                    .name = "Graph") {
                for (int i = 0; i < 2; i++)
                    kui_tab(ui, labels[i], KUI_KEY_N("tab", (uint64_t)i),
                            .width = KUI_FIXED(text_width_points(ui, KUI_F_STRONG, labels[i]) +
                                               30),
                            .height = KUI_FIXED(24),
                            .checked = (i == 1) == app.cpu_per_core,
                            .msg = i == 1 ? MSG_CPU_CORES : MSG_CPU_OVERALL,
                            .tooltip = i == 1 ? "One graph per logical processor"
                                              : "The whole processor");
            }
            kui_box(ui, .width = KUI_FIXED(12));
        }
        kui_text(ui, view.top, KUI_KEY("scale"), .width = KUI_FIXED(top_w), .height = KUI_GROW,
                 .text_align = KUI_END, .font = KUI_FONT(KUI_F_CAPTION),
                 .color = KUI_TOKEN(KUI_C_TEXT_2));
    }
}

static void foot_row(kui_ui *ui, int32_t w)
{
    kui_row(ui, KUI_KEY("foot"), .width = KUI_GROW, .height = KUI_FIXED(FOOT_HEIGHT),
            .align_y = KUI_CENTER) {
        kui_text(ui, "60 samples", KUI_KEY("samples"), .width = KUI_FIXED(w / 3),
                 .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_2));
        kui_row(ui, KUI_KEY("legend"), .width = KUI_GROW, .align_x = KUI_CENTER,
                .align_y = KUI_CENTER, .gap = 6) {
            for (size_t k = 0; view.series_count >= 2 && k < 2; k++) {
                legend_painters[k] = (struct kui_painter){
                    .paint = paint_legend_line, .user = (void *)(uintptr_t)k,
                    .version = (uint64_t)view.series[k].color + 1 };
                if (k > 0)
                    kui_box(ui, .width = KUI_FIXED(12));
                kui_custom(ui, .width = KUI_FIXED(12), .height = KUI_FIXED(4),
                           .painter = &legend_painters[k]);
                kui_text(ui, view.series_names[k], .font = KUI_FONT(KUI_F_CAPTION),
                         .color = KUI_TOKEN(KUI_C_TEXT_2));
            }
        }
        kui_text(ui, "0", KUI_KEY("zero"), .width = KUI_FIXED(w / 3), .text_align = KUI_END,
                 .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_2));
    }
}

static void facts(kui_ui *ui, int32_t width, size_t shown, size_t columns)
{
    size_t per_col = (shown + columns - 1) / columns;
    int32_t col_w = (width - (int32_t)(columns - 1) * 24) / (int32_t)columns;
    kui_row(ui, KUI_KEY("facts"), .width = KUI_FIXED(width), .gap = 24) {
        for (size_t c = 0; c < columns; c++) {
            /* Column by column (related facts stay together, read
             * downwards); the labels as wide as the widest, at most half. */
            size_t first = c * per_col;
            size_t last = first + per_col < shown ? first + per_col : shown;
            int32_t label_w = 0;
            for (size_t i = first; i < last; i++) {
                int32_t lw = text_width_points(ui, KUI_F_BODY, view.facts[i].label) + 12;
                if (lw > label_w)
                    label_w = lw;
            }
            if (label_w > col_w / 2 + 20)
                label_w = col_w / 2 + 20;
            kui_column(ui, KUI_KEY_N("column", c), .width = KUI_FIXED(col_w)) {
                for (size_t i = first; i < last; i++)
                    kui_row(ui, KUI_KEY_N("fact", i), .width = KUI_GROW,
                            .height = KUI_FIXED(FACT_HEIGHT), .align_y = KUI_CENTER) {
                        kui_text(ui, view.facts[i].label, KUI_KEY("label"),
                                 .width = KUI_FIXED(label_w),
                                 .color = KUI_TOKEN(KUI_C_TEXT_2));
                        kui_text(ui, view.facts[i].value, KUI_KEY("value"), .width = KUI_GROW);
                    }
            }
        }
    }
}

static void detail(kui_ui *ui, int32_t dw, int32_t dh)
{
    const struct monitor *m = &app.monitor;
    build_view_of_selection();
    /* How the height is shared: title, captions, graph, extra, numbers.
     * The numbers: big stats in rows of `per_row`, facts in a column to
     * the right when wide enough, else below the stats. */
    bool facts_right = dw >= 640;
    int32_t stat_w = facts_right ? 150 : 140;
    int32_t stats_area_w = facts_right ? (dw * 45 / 100 > 3 * stat_w ? 3 * stat_w
                                                                     : dw * 45 / 100) : dw;
    size_t per_row = (size_t)(stats_area_w / stat_w) > 0 ? (size_t)(stats_area_w / stat_w) : 1;
    stat_w = stats_area_w / (int32_t)per_row;
    size_t stat_rows = (view.stat_count + per_row - 1) / per_row;
    int32_t stats_h = (int32_t)stat_rows * STAT_HEIGHT;
    int32_t fixed = TITLE_HEIGHT + CAPTION_HEIGHT + FOOT_HEIGHT + 12;

    size_t fact_cols = !facts_right && dw >= 480 ? 2 : 1;
    size_t facts_shown = view.fact_count;
    int32_t extra_h = view.extra == EXTRA_MEMORY ? memory_extra_height(ui, dw)
                    : view.extra == EXTRA_VOLUMES ? volumes_height() : 0;
    int32_t bottom_h;
    for (;;) {
        int32_t facts_h = (int32_t)((facts_shown + fact_cols - 1) / fact_cols) * FACT_HEIGHT;
        bottom_h = facts_right ? (stats_h > facts_h ? stats_h : facts_h) : stats_h + 8 + facts_h;
        if (dh - fixed - extra_h - bottom_h >= GRAPH_MIN)
            break;
        if (facts_shown > 0)
            facts_shown--;              /* first the facts that don't fit */
        else if (extra_h > 0)
            extra_h = 0;                /* then the extra section */
        else
            break;
    }
    int32_t graph_h = dh - fixed - extra_h - bottom_h;
    if (graph_h < 40)
        graph_h = 40;
    uint64_t version = graphs_version();

    kui_column(ui, KUI_KEY("detail"), .width = KUI_FIXED(dw), .height = KUI_FIXED(dh),
               .flags = KUI_CLIP, .name = view.title) {
        int32_t title_w = text_width_points(ui, KUI_F_DISPLAY, view.title) + 24;
        kui_row(ui, KUI_KEY("title"), .width = KUI_GROW, .height = KUI_FIXED(TITLE_HEIGHT)) {
            kui_text(ui, view.title, KUI_KEY("name"), .width = KUI_FIXED(title_w),
                     .height = KUI_FIXED(38), .font = KUI_FONT(KUI_F_DISPLAY));
            kui_column(ui, .width = KUI_GROW, .pad = { .top = 10 }) {
                kui_text(ui, view.subtitle, KUI_KEY("subtitle"), .width = KUI_GROW,
                         .height = KUI_FIXED(24), .text_align = KUI_END,
                         .color = KUI_TOKEN(KUI_C_TEXT_2));
            }
        }
        caption_row(ui, dw);
        if (view.per_core) {
            cores_painter = (struct kui_painter){ .paint = paint_cores, .version = version };
            kui_custom(ui, KUI_KEY("cores"), .width = KUI_GROW, .height = KUI_FIXED(graph_h),
                       .painter = &cores_painter, .msg = MSG_CORES, .flags = KUI_TRACK,
                       .name = "Each logical processor's utilization");
        } else {
            main_painter = (struct kui_painter){ .paint = paint_main, .version = version };
            kui_custom(ui, KUI_KEY("graph"), .width = KUI_GROW, .height = KUI_FIXED(graph_h),
                       .painter = &main_painter, .msg = MSG_GRAPH, .flags = KUI_TRACK,
                       .name = view.caption);
        }
        foot_row(ui, dw);
        kui_box(ui, .height = KUI_FIXED(4));
        if (extra_h > 0)
            kui_column(ui, KUI_KEY("extra"), .width = KUI_GROW, .height = KUI_FIXED(extra_h)) {
                if (view.extra == EXTRA_MEMORY)
                    memory_extra(ui, dw, version);
                else
                    volumes(ui, dw);
            }
        kui_box(ui, .height = KUI_FIXED(8));

        /* The big numbers, then the facts beside or below them. */
        kui_row(ui, KUI_KEY("numbers"), .width = KUI_GROW, .height = KUI_FIXED(bottom_h),
                .gap = 24) {
            kui_column(ui, KUI_KEY("stats"), .width = KUI_FIXED(facts_right ? stats_area_w
                                                                              : dw),
                       .gap = 8) {
                kui_column(ui, .width = KUI_GROW) {
                    for (size_t r = 0; r < stat_rows; r++)
                        kui_row(ui, KUI_KEY_N("row", r), .width = KUI_GROW,
                                .height = KUI_FIXED(STAT_HEIGHT)) {
                            for (size_t i = r * per_row;
                                 i < (r + 1) * per_row && i < view.stat_count; i++)
                                kui_column(ui, KUI_KEY_N("stat", i), .width = KUI_FIXED(stat_w),
                                           .pad = { .right = 8 },
                                           .name = view.stats[i].label) {
                                    kui_text(ui, view.stats[i].label, KUI_KEY("label"),
                                             .width = KUI_GROW, .height = KUI_FIXED(18),
                                             .color = KUI_TOKEN(KUI_C_TEXT_2));
                                    kui_text(ui, view.stats[i].value, KUI_KEY("value"),
                                             .width = KUI_GROW, .height = KUI_FIXED(28),
                                             .font_size = 20);
                                }
                        }
                }
                if (!facts_right)
                    facts(ui, dw, facts_shown, fact_cols);
            }
            if (facts_right)
                facts(ui, dw - stats_area_w - 24, facts_shown, 1);
        }
        size_t per_col = (facts_shown + fact_cols - 1) / fact_cols;
        int32_t below = (int32_t)per_col * FACT_HEIGHT + (facts_right ? 0 : stats_h + 8);
        if (facts_shown < view.fact_count && below + 16 <= bottom_h + 16) {
            char more[64];
            snprintf(more, sizeof more, "%zu more in a taller window",
                     view.fact_count - facts_shown);
            kui_text(ui, more, KUI_KEY("more"), .width = KUI_GROW, .height = KUI_FIXED(16),
                     .text_align = KUI_END, .font = KUI_FONT(KUI_F_CAPTION),
                     .color = KUI_TOKEN(KUI_C_TEXT_3));
        }
        (void)m;
    }
}

void performance_view(kui_ui *ui)
{
    int32_t w = app.body_w, h = app.body_h;
    if (w <= 0 || h <= 0)
        return;                         /* not measured yet */
    bool list = w >= 560;
    int32_t list_w = w >= 820 ? LIST_WIDTH : 176;
    int32_t x = list ? 8 + list_w + 20 : 16;
    int32_t dw = w - 20 - x, dh = h - 10;
    kui_row(ui, KUI_KEY("performance"), .width = KUI_GROW, .height = KUI_GROW,
            .pad = { .left = list ? 8 : 16, .top = 4 }) {
        if (list) {
            cards(ui, list_w, h - 12);
            kui_box(ui, .width = KUI_FIXED(9));
            kui_box(ui, .width = KUI_FIXED(1), .height = KUI_FIXED(h - 12),
                    .background = KUI_TOKEN(KUI_C_SEPARATOR));
            kui_box(ui, .width = KUI_FIXED(10));
        }
        if (dw > 60 && dh > 60)
            detail(ui, dw, dh);
    }
}

/* ------------------------------------------------ hover and tooltips -- */

/* "12 s ago": samples are one update interval apart (the current one; a
 * change of speed makes older points approximate - fine for a tooltip). */
static void ago_text(int index, uint32_t count, char *out, size_t size)
{
    uint64_t step = speed_interval_ms(app.speed);
    if (step == 0)
        step = 1000;
    uint64_t back = (uint64_t)(count - 1 - (uint32_t)index);
    if (back == 0) {
        strlcpy(out, "latest sample", size);
        return;
    }
    char d[24];
    format_duration(back * step / 1000, d, sizeof d);
    snprintf(out, size, "%s ago", d);
}

void performance_tooltip(kui_ui *ui)
{
    const struct graph_hover *g = &app.graph;
    if (g->id == GRAPH_NONE)
        return;
    char lines[4][80];
    size_t n = 0;
    if (g->id == GRAPH_PARTS) {
        if (g->part < 0 || g->part >= MEM_PART_COUNT)
            return;
        enum mem_part p = (enum mem_part)g->part;
        uint64_t total = 0;
        for (int i = 0; i < MEM_PART_COUNT; i++)
            total += parts[i];
        char size[24], pct[16];
        format_bytes(parts[p], size, sizeof size);
        format_permille(total > 0 ? (uint32_t)(parts[p] * PERMILLE_MAX / total) : 0, pct,
                        sizeof pct);
        snprintf(lines[n++], sizeof lines[0], "%s", mem_part_name(p));
        snprintf(lines[n++], sizeof lines[0], "%s (%s of the RAM)", size, pct);
        snprintf(lines[n++], sizeof lines[0], "%s", part_explanation(p));
    } else {
        const struct monitor *m = &app.monitor;
        struct graph_series series[2];
        const char *names[2];
        size_t count;
        if (g->id == GRAPH_CORES) {
            if (g->core < 0 || (size_t)g->core >= m->cpu_count)
                return;
            series[0] = (struct graph_series){ &m->cpu_history[g->core], KUI_C_RESOURCE_CPU };
            names[0] = "Utilization";
            count = 1;
            snprintf(lines[n++], sizeof lines[0], "CPU %u", m->cpus[g->core].index);
        } else {
            count = view.series_count;
            for (size_t k = 0; k < count; k++) {
                series[k] = view.series[k];
                names[k] = view.series_names[k];
            }
            snprintf(lines[n++], sizeof lines[0], "%s", view.title);
        }
        if (count == 0 || g->index < 0 || (uint32_t)g->index >= series[0].history->count)
            return;
        for (size_t k = 0; k < count && n < 3; k++) {
            char value[24];
            format_value(view.kind, ring_get(series[k].history, (uint32_t)g->index), value,
                         sizeof value);
            snprintf(lines[n++], sizeof lines[0], "%s: %s", names[k], value);
        }
        ago_text(g->index, series[0].history->count, lines[n++], sizeof lines[0]);
    }
    /* Beside the pointer (kui keeps a layer in the window). */
    kui_layer(ui, KUI_KEY("graph-tip"), .variant = KUI_LAYER_TOOLTIP,
              .placement = KUI_PLACE_AT, .at_x = g->x + 16, .at_y = g->y + 16) {
        for (size_t i = 0; i < n; i++)
            kui_text(ui, lines[i], KUI_KEY_N("line", i),
                     .font = KUI_FONT(i == 0 ? KUI_F_STRONG : KUI_F_BODY),
                     .color = KUI_TOKEN(i == 0 ? KUI_C_TEXT : KUI_C_TEXT_2));
    }
}

/* -------------------------------------------------------------- input -- */

static void select_item(size_t i)
{
    if (i >= app.perf_count)
        return;
    app.perf_selected = i;
    app.graph.id = GRAPH_NONE;
}

/* The pointer at (x, y) in element `id` (pixels in it): which sample or
 * part it is on. */
static void hover_at(enum graph_id id, kui_id element, const struct kui_msg *m)
{
    kui_ui *ui = kui_app_ui(app.kui);
    struct gfx_rect r;
    if (!kui_rect_of(ui, element, &r)) {
        app.graph.id = GRAPH_NONE;
        return;
    }
    struct graph_hover h = { .id = GRAPH_NONE, .index = -1, .core = -1, .part = -1,
                             .x = r.x + m->x, .y = r.y + m->y };
    struct gfx_rect local = gfx_rect_make(0, 0, r.w, r.h);
    if (id == GRAPH_PARTS) {
        for (int p = 0; p < MEM_PART_COUNT; p++) {
            int32_t x0, w;
            if (part_span(p, r.w, &x0, &w) && m->x >= x0 && m->x < x0 + w) {
                h.id = GRAPH_PARTS;
                h.part = p;
            }
        }
    } else if (id == GRAPH_CORES) {
        uint32_t scale = kui_scale(ui);
        for (size_t i = 0; i < app.monitor.cpu_count; i++) {
            struct gfx_rect inner = graph_inner(core_cell(local, i, scale));
            if (!gfx_rect_contains(inner, m->x, m->y))
                continue;
            int index = graph_index_at(m->x, inner.x, inner.w, app.monitor.cpu_history[i].count);
            if (index >= 0) {
                h.id = GRAPH_CORES;
                h.core = (int)i;
                h.index = index;
            }
        }
    } else {
        struct gfx_rect inner = graph_inner(local);
        uint32_t count = view.series_count > 0 ? view.series[0].history->count : 0;
        if (gfx_rect_contains(inner, m->x, m->y)) {
            int index = graph_index_at(m->x, inner.x, inner.w, count);
            if (index >= 0) {
                h.id = GRAPH_MAIN;
                h.index = index;
            }
        }
    }
    app.graph = h;
}

bool performance_update(const struct kui_msg *m)
{
    switch (m->msg) {
    case MSG_CARDS:
        if (m->what == KUI_WHAT_MENU) {
            if (m->value >= 0)
                select_item((size_t)m->value);
            app_open_menu(MENU_GRAPH, m->x, m->y);
        } else if (m->what == KUI_WHAT_ACTIVATE) {
            /* Enter (or a double-click) on the CPU: Overall <-> Per core. */
            if (app.perf_selected < app.perf_count &&
                app.perf_items[app.perf_selected].kind == PERF_CPU)
                app.cpu_per_core = !app.cpu_per_core;
        } else if (m->value >= 0) {
            select_item((size_t)m->value);
        }
        return true;
    case MSG_GRAPH:
    case MSG_CORES:
    case MSG_PARTS: {
        enum graph_id id = m->msg == MSG_GRAPH ? GRAPH_MAIN
                         : m->msg == MSG_CORES ? GRAPH_CORES : GRAPH_PARTS;
        if (m->what == KUI_WHAT_HOVER || m->what == KUI_WHAT_DRAG)
            hover_at(id, m->element, m);
        else if (m->what == KUI_WHAT_LEAVE)
            app.graph.id = GRAPH_NONE;
        else if (m->what == KUI_WHAT_MENU) {
            app.graph.id = GRAPH_NONE;
            app_open_menu(MENU_GRAPH, m->x, m->y);
        }
        return true;
    }
    default:
        return false;
    }
}

bool performance_key(int32_t key, uint32_t mods)
{
    if (mods != 0)
        return false;
    switch (key) {
    case KUI_KEY_UP:
        if (app.perf_selected > 0)
            select_item(app.perf_selected - 1);
        return true;
    case KUI_KEY_DOWN:
        select_item(app.perf_selected + 1);
        return true;
    case KUI_KEY_HOME:
        select_item(0);
        return true;
    case KUI_KEY_END:
        if (app.perf_count > 0)
            select_item(app.perf_count - 1);
        return true;
    case ' ':
    case KUI_KEY_ENTER:
        /* The CPU view's switch: Overall <-> Per core. */
        if (app.perf_selected < app.perf_count &&
            app.perf_items[app.perf_selected].kind == PERF_CPU &&
            app.monitor.cpu_count > 1) {
            app.cpu_per_core = !app.cpu_per_core;
            app.graph.id = GRAPH_NONE;
            return true;
        }
        return false;
    default:
        return false;
    }
}
