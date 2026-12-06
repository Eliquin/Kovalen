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
 *             Overall / Per core switch, or a right-click on the graph);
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
 * Everything drawn here comes from the monitor (sample.c): this file only
 * lays out and draws, so a redraw never waits for the kernel. Each view
 * is described as data (struct view: title, graph, big numbers, facts)
 * and drawn by one function, so they all look and behave the same.
 * Parts are dropped, not squeezed into illegibility, when the window is
 * small: first the facts that don't fit, then the extra section (the
 * composition bar, the volumes), then the card list.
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

/* ------------------------------------------------------- the card list -- */

static void item_name(const struct perf_item *it, char *out, size_t size)
{
    const struct monitor *m = &app.monitor;
    switch (it->kind) {
    case PERF_CPU:    strlcpy(out, "CPU", size); break;
    case PERF_MEMORY: strlcpy(out, "Memory", size); break;
    case PERF_DISK:   snprintf(out, size, "Disk %u", it->index); break;
    case PERF_NET:
        if (it->index == 0 && m->adapter_count > 0)
            strlcpy(out, "Ethernet", size);     /* as Windows names the first */
        else if (it->index < m->adapter_count)
            snprintf(out, size, "Ethernet %u", it->index);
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
    if (!found && app.perf_selected < PERF_ITEMS_MAX && current[0] != '\0') {
        for (size_t i = 0; i < n && !found; i++)
            if (strncmp(current, "disk", 4) == 0 ? app.perf_items[i].kind == PERF_DISK
              : strncmp(current, "net", 3) == 0 ? app.perf_items[i].kind == PERF_NET
              : false) {
                pick = i;
                found = true;
            }
    }
    app.perf_selected = pick;
    if (app.hover_perf >= (int)n)
        app.hover_perf = -1;
}

/* ------------------------------------------------------------- layout -- */

static bool list_shown(const struct layout *l)
{
    return l->body.w >= 560;
}

static struct gfx_rect list_rect(const struct layout *l)
{
    if (!list_shown(l))
        return gfx_rect_make(l->body.x, l->body.y, 0, 0);
    int32_t w = l->body.w >= 820 ? LIST_WIDTH : 176;
    return gfx_rect_make(l->body.x + 8, l->body.y + 4, w, l->body.h - 12);
}

static size_t cards_visible(const struct layout *l)
{
    struct gfx_rect list = list_rect(l);
    size_t n = list.h > 0 ? (size_t)((list.h + CARD_GAP) / (CARD_HEIGHT + CARD_GAP)) : 0;
    return n > 0 ? n : 1;
}

static void clamp_list_scroll(const struct layout *l)
{
    size_t visible = cards_visible(l);
    size_t max = app.perf_count > visible ? app.perf_count - visible : 0;
    if (app.perf_scroll > max)
        app.perf_scroll = max;
}

static struct gfx_rect card_rect(const struct layout *l, size_t item)
{
    struct gfx_rect list = list_rect(l);
    int32_t row = (int32_t)item - (int32_t)app.perf_scroll;
    return gfx_rect_make(list.x, list.y + row * (CARD_HEIGHT + CARD_GAP), list.w, CARD_HEIGHT);
}

static struct gfx_rect detail_rect(const struct layout *l)
{
    struct gfx_rect list = list_rect(l);
    int32_t x = list.w > 0 ? list.x + list.w + 20 : l->body.x + 16;
    return gfx_rect_make(x, l->body.y + 4, l->body.x + l->body.w - 20 - x, l->body.h - 10);
}

/* ------------------------------------------------------------- cards -- */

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

/* The card's second line: the long form if it fits in `width`, else a
 * short one (a narrow list must not end in "..."). */
static void card_line(const struct perf_item *it, int32_t width, char *line, size_t size)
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
        if (gfx_text_width(fonts.normal, line) > width)
            snprintf(line, size, "%u%%", percent);
        return;
    }
    case PERF_MEMORY: {
        unsigned percent = (m->memory_permille + 5) / 10;
        format_bytes(m->memory_used, a, sizeof a);
        format_bytes(m->system.ram_managed, b, sizeof b);
        snprintf(line, size, "%s/%s (%u%%)", a, b, percent);
        if (gfx_text_width(fonts.normal, line) > width)
            snprintf(line, size, "%u%%", percent);
        return;
    }
    case PERF_DISK: {
        const struct disk_row *d = &m->disks[it->index];
        format_bytes_rate(d->read_rate, a, sizeof a);
        format_bytes_rate(d->write_rate, b, sizeof b);
        snprintf(line, size, "R %s  W %s", a, b);
        if (gfx_text_width(fonts.normal, line) > width)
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
        if (gfx_text_width(fonts.normal, line) > width)
            snprintf(line, size, "R %s", b);
        return;
    }
    case PERF_SOUND:
        strlcpy(line, (m->audio.flags & AUDIO_FLAG_PLAYING) ? "Playing" : "Idle", size);
        return;
    }
}

/* The small graph on a card: the same histories as the big one. */
static void card_graph(struct gfx_surface *s, struct gfx_rect r, const struct perf_item *it)
{
    const struct monitor *m = &app.monitor;
    struct graph_series series[2];
    size_t count = 1;
    uint64_t scale = PERMILLE_MAX;
    switch (it->kind) {
    case PERF_CPU:
        series[0] = (struct graph_series){ &m->total_history, COLOR_CPU };
        break;
    case PERF_MEMORY:
        series[0] = (struct graph_series){ &m->memory_history, COLOR_MEMORY };
        break;
    case PERF_DISK: {
        const struct disk_row *d = &m->disks[it->index];
        series[0] = (struct graph_series){ &d->read_history, COLOR_DISK };
        series[1] = (struct graph_series){ &d->write_history, COLOR_DISK };
        count = 2;
        scale = disk_scale(d);
        break;
    }
    case PERF_NET: {
        static const struct ring empty;
        if (it->index >= m->adapter_count) {
            series[0] = (struct graph_series){ &empty, COLOR_NET };
            break;
        }
        const struct net_row *n = &m->adapters[it->index];
        series[0] = (struct graph_series){ &n->rx_history, COLOR_NET };
        series[1] = (struct graph_series){ &n->tx_history, COLOR_NET };
        count = 2;
        scale = net_scale(n);
        break;
    }
    case PERF_SOUND:
        series[0] = (struct graph_series){ &m->audio_history, COLOR_SOUND };
        scale = graph_scale(ring_max(&m->audio_history), 1000);
        break;
    }
    draw_graph(s, r, series, count, scale, false, m->samples, -1);
}

static void draw_card(struct gfx_surface *s, const struct layout *l, size_t i)
{
    struct gfx_rect r = card_rect(l, i);
    const struct perf_item *it = &app.perf_items[i];
    if (app.perf_selected == i)
        gfx_fill_round_rect(s, r, 8, COLOR_SELECTED);
    else if (app.hover_perf == (int)i)
        gfx_fill_round_rect(s, r, 8, COLOR_HOVER);
    struct gfx_rect spark = gfx_rect_make(r.x + 10, r.y + 12, 60, r.h - 24);
    card_graph(s, spark, it);
    char name[48], line[96];
    int32_t tx = spark.x + spark.w + 12, tw = r.x + r.w - tx - 8;
    item_name(it, name, sizeof name);
    card_line(it, tw, line, sizeof line);
    gfx_draw_text_in(s, fonts.medium, gfx_rect_make(tx, r.y + 12, tw, 20), name,
                     GFX_ALIGN_LEFT, COLOR_TEXT);
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(tx, r.y + 34, tw, 18), line,
                     GFX_ALIGN_LEFT, COLOR_TEXT_2);
}

/* --------------------------------------------------- a view, as data -- */

enum value_kind { VALUE_PERMILLE, VALUE_BYTES_RATE, VALUE_BITS_RATE };

#define STATS_MAX   8
#define FACTS_MAX   22
#define TEXT_W      64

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
    /* An extra section between the graph and the numbers. */
    int32_t (*extra_height)(int32_t width);
    void    (*extra_draw)(struct gfx_surface *s, struct gfx_rect r);
};

static struct view view;                /* rebuilt for every redraw */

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
    view.series[0] = (struct graph_series){ &m->total_history, COLOR_CPU };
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

/* Where each part of the composition bar was drawn (for its tooltip). */
static struct gfx_rect part_rects[MEM_PART_COUNT];
static uint64_t parts[MEM_PART_COUNT];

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

/* The legend's entries flow left to right, wrapping; one line is 20 px. */
static int32_t legend_layout(int32_t width, bool draw, struct gfx_surface *s, int32_t x0,
                             int32_t y0)
{
    int32_t x = 0, lines = 1;
    for (int p = 0; p < MEM_PART_COUNT; p++) {
        if (parts[p] == 0 && p != MEM_FREE)
            continue;
        char text[64], size[24];
        format_bytes(parts[p], size, sizeof size);
        snprintf(text, sizeof text, "%s %s", mem_part_name((enum mem_part)p), size);
        int32_t w = 16 + gfx_text_width(fonts.small, text) + 18;
        if (x > 0 && x + w > width) {
            x = 0;
            lines++;
        }
        if (draw) {
            int32_t ly = y0 + (lines - 1) * 20;
            gfx_fill_round_rect(s, gfx_rect_make(x0 + x, ly + 5, 10, 10), 2,
                                mem_part_color((enum mem_part)p));
            gfx_draw_text_in(s, fonts.small, gfx_rect_make(x0 + x + 16, ly, w - 16, 20), text,
                             GFX_ALIGN_LEFT, COLOR_TEXT_2);
        }
        x += w;
    }
    return lines * 20;
}

static int32_t memory_extra_height(int32_t width)
{
    if (!app.monitor.have_memory_stats)
        return 0;
    return 22 + 30 + 6 + legend_layout(width, false, NULL, 0, 0) + 6;
}

static void memory_extra_draw(struct gfx_surface *s, struct gfx_rect r)
{
    gfx_draw_text_in(s, fonts.bold, gfx_rect_make(r.x, r.y, r.w, 20), "Memory composition",
                     GFX_ALIGN_LEFT, COLOR_TEXT);
    struct gfx_rect bar = gfx_rect_make(r.x, r.y + 22, r.w, 30);
    uint64_t total = 0;
    for (int p = 0; p < MEM_PART_COUNT; p++)
        total += parts[p];
    gfx_fill_rect(s, bar, COLOR_GRAPH);
    /* Each part as wide as its share, at least 2 px if not empty (so a
     * small part is still there to point at); the last takes the rest. */
    int32_t x = bar.x;
    for (int p = 0; p < MEM_PART_COUNT; p++) {
        part_rects[p] = gfx_rect_make(0, 0, 0, 0);
        if (parts[p] == 0 || total == 0)
            continue;
        int32_t w = (int32_t)((int64_t)bar.w * (int64_t)(parts[p] / 1024) /
                              (int64_t)(total / 1024 > 0 ? total / 1024 : 1));
        if (w < 2)
            w = 2;
        if (x + w > bar.x + bar.w || p == MEM_RESERVED)
            w = bar.x + bar.w - x;
        if (w <= 0)
            continue;
        struct gfx_rect part = gfx_rect_make(x, bar.y, w, bar.h);
        uint32_t color = mem_part_color((enum mem_part)p);
        gfx_fill_rect(s, part, app.graph.active && app.graph.id == -1 - p
                                   ? gfx_mix(color, 0xFFFFFFFFu, 0x40) : color);
        if (x > bar.x)
            gfx_draw_vline(s, x, bar.y, bar.h, COLOR_GRAPH);
        part_rects[p] = part;
        x += w;
    }
    gfx_draw_rect(s, bar, 1, COLOR_STROKE_STRONG);
    legend_layout(r.w, true, s, r.x, bar.y + bar.h + 6);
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
    view.series[0] = (struct graph_series){ &m->memory_history, COLOR_MEMORY };
    view.series_names[0] = "In use";
    view.series_count = 1;
    view.scale = PERMILLE_MAX;
    view.kind = VALUE_PERMILLE;
    if (m->have_memory_stats) {
        memory_composition(ms, parts);
        view.extra_height = memory_extra_height;
        view.extra_draw = memory_extra_draw;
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

/* -------------------------------------------------------------- disks -- */

static const struct disk_row *shown_disk;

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

#define VOLUME_ROW 30

static int32_t disk_extra_height(int32_t width)
{
    (void)width;
    if (shown_disk == NULL || shown_disk->volume_count == 0)
        return 0;
    return 22 + (int32_t)shown_disk->volume_count * VOLUME_ROW + 4;
}

static void disk_extra_draw(struct gfx_surface *s, struct gfx_rect r)
{
    const struct disk_row *d = shown_disk;
    gfx_draw_text_in(s, fonts.bold, gfx_rect_make(r.x, r.y, r.w, 20), "Volumes",
                     GFX_ALIGN_LEFT, COLOR_TEXT);
    int32_t name_w = r.w / 4 > 200 ? 200 : r.w / 4;
    int32_t text_w = r.w / 3 > 220 ? 220 : r.w / 3;
    for (size_t i = 0; i < d->volume_count; i++) {
        const struct volume_row *v = &d->volumes[i];
        int32_t y = r.y + 22 + (int32_t)i * VOLUME_ROW;
        char name[128], text[64], a[24], b[24];
        snprintf(name, sizeof name, "%s%s%s  %s", v->label[0] ? v->label : v->device,
                 v->mount[0] ? "  " : "", v->mount, v->kind);
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(r.x, y, name_w - 8, VOLUME_ROW - 6),
                         name, GFX_ALIGN_LEFT, COLOR_TEXT);
        struct gfx_rect bar = gfx_rect_make(r.x + name_w, y + 6, r.w - name_w - text_w - 8, 12);
        format_bytes(v->bytes, b, sizeof b);
        if (v->free_known && v->bytes > 0) {
            uint64_t used = v->bytes - v->free;
            gfx_fill_round_rect(s, bar, 4, COLOR_GRAPH);
            int32_t w = (int32_t)((int64_t)bar.w * (int64_t)(used / 1024) /
                                  (int64_t)(v->bytes / 1024 > 0 ? v->bytes / 1024 : 1));
            /* Nearly full (over 90%) turns red, as in Windows Explorer. */
            uint32_t color = used / 10 > v->bytes / 100 * 9 ? COLOR_DANGER : COLOR_DISK;
            if (w > 0)
                gfx_fill_round_rect(s, gfx_rect_make(bar.x, bar.y, w, bar.h), 4, color);
            gfx_draw_round_rect(s, bar, 4, 1, COLOR_STROKE_STRONG);
            format_bytes(v->free, a, sizeof a);
            snprintf(text, sizeof text, "%s free of %s", a, b);
        } else {
            gfx_draw_round_rect(s, bar, 4, 1, COLOR_STROKE);
            snprintf(text, sizeof text, "%s, free space unknown", b);
        }
        gfx_draw_text_in(s, fonts.small, gfx_rect_make(r.x + r.w - text_w, y, text_w,
                                                       VOLUME_ROW - 6),
                         text, GFX_ALIGN_RIGHT, COLOR_TEXT_2);
    }
}

static void build_disk(uint32_t index)
{
    const struct monitor *m = &app.monitor;
    if (index >= m->disk_count)
        return;
    const struct disk_row *d = &m->disks[index];
    shown_disk = d;
    char a[32], b[32];
    snprintf(view.title, sizeof view.title, "Disk %u (%s)", index, d->name);
    strlcpy(view.subtitle, d->model[0] ? d->model : bus_name(d->bus), sizeof view.subtitle);
    strlcpy(view.caption, "Transfer rate: read and write", sizeof view.caption);
    view.scale = disk_scale(d);
    format_bytes_rate(view.scale, view.top, sizeof view.top);
    view.series[0] = (struct graph_series){ &d->read_history, COLOR_DISK };
    view.series[1] = (struct graph_series){ &d->write_history, COLOR_DISK };
    view.series_names[0] = "Read";
    view.series_names[1] = "Write";
    view.series_count = 2;
    view.kind = VALUE_BYTES_RATE;
    view.extra_height = disk_extra_height;
    view.extra_draw = disk_extra_draw;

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
        view.series[0] = (struct graph_series){ &empty, COLOR_NET };
        view.series_names[0] = "Receive";
        view.series_count = 1;
        view.scale = 10000;
        view.kind = VALUE_BITS_RATE;
        STAT("Adapters", "0");
        if (m->net.unsupported > 0)
            FACT("Found but not supported:", "%s", m->net.unsupported_name[0]
                                                    ? m->net.unsupported_name : "an adapter");
        FACT("Why nothing shows:", "Kovalen drives Intel e1000/e1000e and Realtek");
        FACT("", "RTL8168 network cards; none is in this machine.");
        if (m->net_error != 0)
            FACT("Network status:", "unavailable (%s)", error_name(-m->net_error));
        return;
    }
    const struct net_row *n = &m->adapters[index];
    const struct net_adapter_info *in = &n->info;
    bool link = (in->flags & NET_ADAPTER_LINK_UP) != 0;
    bool gbps = in->speed_mbps >= 1000 && in->speed_mbps % 1000 == 0;
    snprintf(view.title, sizeof view.title, "Ethernet");
    strlcpy(view.subtitle, in->name[0] ? in->name : in->driver, sizeof view.subtitle);
    strlcpy(view.caption, "Throughput: receive and send", sizeof view.caption);
    view.scale = net_scale(n);
    format_bits_rate(view.scale, view.top, sizeof view.top);
    view.series[0] = (struct graph_series){ &n->rx_history, COLOR_NET };
    view.series[1] = (struct graph_series){ &n->tx_history, COLOR_NET };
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
    view.series[0] = (struct graph_series){ &m->audio_history, COLOR_SOUND };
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

/* ------------------------------------------------ hover and tooltips -- */

/* The graphs drawn this time, for the pointer to find (id: 0 the big
 * graph, 1 + i processor i's; the composition bar's parts are -1 - part). */
#define REGIONS_MAX (1 + CPU_STATS_MAX)
static struct {
    struct gfx_rect inner;
    int             id;
} regions[REGIONS_MAX];
static size_t region_count;

static void add_region(struct gfx_rect inner, int id)
{
    if (region_count < REGIONS_MAX) {
        regions[region_count].inner = inner;
        regions[region_count].id = id;
        region_count++;
    }
}

/* The rings a graph region shows. */
static size_t region_series(int id, struct graph_series *out, const char **names)
{
    const struct monitor *m = &app.monitor;
    if (id >= 1 && (size_t)(id - 1) < m->cpu_count) {
        out[0] = (struct graph_series){ &m->cpu_history[id - 1], COLOR_CPU };
        names[0] = "Utilization";
        return 1;
    }
    for (size_t i = 0; i < view.series_count; i++) {
        out[i] = view.series[i];
        names[i] = view.series_names[i];
    }
    return view.series_count;
}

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

static void draw_hover_tooltip(struct gfx_surface *s, struct gfx_rect bounds)
{
    const struct graph_hover *g = &app.graph;
    if (!g->active)
        return;
    static char lines[4][80];
    const char *ptrs[4];
    size_t n = 0;
    if (g->id < 0) {
        enum mem_part p = (enum mem_part)(-1 - g->id);
        uint64_t total = 0;
        for (int i = 0; i < MEM_PART_COUNT; i++)
            total += parts[i];
        char size[24];
        format_bytes(parts[p], size, sizeof size);
        uint32_t permille = total > 0 ? (uint32_t)(parts[p] * PERMILLE_MAX / total) : 0;
        char pct[16];
        format_permille(permille, pct, sizeof pct);
        snprintf(lines[n++], sizeof lines[0], "%s", mem_part_name(p));
        snprintf(lines[n++], sizeof lines[0], "%s (%s of the RAM)", size, pct);
        snprintf(lines[n++], sizeof lines[0], "%s", part_explanation(p));
    } else {
        struct graph_series series[2];
        const char *names[2];
        size_t count = region_series(g->id, series, names);
        if (count == 0 || g->index < 0 || (uint32_t)g->index >= series[0].history->count)
            return;
        if (g->id >= 1)
            snprintf(lines[n++], sizeof lines[0], "CPU %u",
                     app.monitor.cpus[g->id - 1].index);
        else
            snprintf(lines[n++], sizeof lines[0], "%s", view.title);
        for (size_t k = 0; k < count && n < 3; k++) {
            char value[24];
            format_value(view.kind, ring_get(series[k].history, (uint32_t)g->index), value,
                         sizeof value);
            snprintf(lines[n++], sizeof lines[0], "%s: %s", names[k], value);
        }
        ago_text(g->index, series[0].history->count, lines[n++], sizeof lines[0]);
    }
    for (size_t i = 0; i < n; i++)
        ptrs[i] = lines[i];
    draw_tooltip(s, bounds, g->x, g->y, ptrs, n);
}

/* ------------------------------------------------------------ drawing -- */

/* A label above a big value: Windows' way of showing the main numbers. */
static void draw_stat(struct gfx_surface *s, int32_t x, int32_t y, int32_t w,
                      const char *label, const char *value)
{
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(x, y, w - 8, 18), label, GFX_ALIGN_LEFT,
                     COLOR_TEXT_2);
    gfx_draw_text_in(s, fonts.value, gfx_rect_make(x, y + 18, w - 8, 28), value,
                     GFX_ALIGN_LEFT, COLOR_TEXT);
}

/* The Overall / Per core switch of the CPU view. */
static struct gfx_rect toggle_rects[2];

static void draw_toggle(struct gfx_surface *s, int32_t right, int32_t y)
{
    static const char *const labels[2] = { "Overall", "Per core" };
    int32_t x = right;
    for (int i = 1; i >= 0; i--) {
        int32_t w = gfx_text_width(fonts.normal, labels[i]) + 24;
        x -= w;
        toggle_rects[i] = gfx_rect_make(x, y, w, 24);
        x -= 4;
    }
    for (int i = 0; i < 2; i++) {
        bool on = (i == 1) == app.cpu_per_core;
        unsigned flags = (on ? LOOK_ON : 0) | (app.hover_toggle == i ? LOOK_HOT : 0);
        look_tab(s, toggle_rects[i], labels[i], flags);
    }
}

/* One small graph per logical processor, in a grid filling `area`. */
static void draw_cores(struct gfx_surface *s, struct gfx_rect area)
{
    const struct monitor *m = &app.monitor;
    size_t cpus = m->cpu_count;
    if (cpus == 0)
        return;
    size_t columns = area.w / CORE_MIN_W > 0 ? (size_t)(area.w / CORE_MIN_W) : 1;
    if (columns > cpus)
        columns = cpus;
    /* Squarer cells: fewer columns while the rows would be too flat. */
    while (columns > 1) {
        size_t rows = (cpus + columns - 1) / columns;
        int32_t cell_h = (area.h - (int32_t)(rows - 1) * 6) / (int32_t)rows;
        int32_t cell_w = (area.w - (int32_t)(columns - 1) * 6) / (int32_t)columns;
        if (cell_h * 3 >= cell_w)
            break;
        columns--;
    }
    size_t rows = (cpus + columns - 1) / columns;
    int32_t cell_w = (area.w - (int32_t)(columns - 1) * 6) / (int32_t)columns;
    int32_t cell_h = (area.h - (int32_t)(rows - 1) * 6) / (int32_t)rows;
    if (cell_h < CORE_CELL_MIN_H / 2)
        cell_h = CORE_CELL_MIN_H / 2;
    for (size_t i = 0; i < cpus; i++) {
        struct gfx_rect cell = gfx_rect_make(area.x + (int32_t)(i % columns) * (cell_w + 6),
                                             area.y + (int32_t)(i / columns) * (cell_h + 6),
                                             cell_w, cell_h);
        int id = 1 + (int)i;
        struct graph_series series = { &m->cpu_history[i], COLOR_CPU };
        int hover = app.graph.active && app.graph.id == id ? app.graph.index : -1;
        draw_graph(s, cell, &series, 1, PERMILLE_MAX, cell_h >= 60, m->samples, hover);
        add_region(graph_inner(cell), id);
        char label[32], value[16];
        snprintf(label, sizeof label, "CPU %u", m->cpus[i].index);
        format_permille(m->cpu_permille[i], value, sizeof value);
        gfx_draw_text(s, fonts.small, cell.x + 5, cell.y + 3, label, COLOR_TEXT_2);
        gfx_draw_text_in(s, fonts.small, gfx_rect_make(cell.x, cell.y + 3, cell.w - 5, 14),
                         value, GFX_ALIGN_RIGHT, COLOR_TEXT_2);
    }
}

/* The legend of a two-line graph: a short line of each colour + name. */
static void draw_series_legend(struct gfx_surface *s, int32_t cx, int32_t y)
{
    if (view.series_count < 2)
        return;
    int32_t w0 = gfx_text_width(fonts.small, view.series_names[0]);
    int32_t w1 = gfx_text_width(fonts.small, view.series_names[1]);
    int32_t total = 18 + w0 + 18 + 18 + w1;
    int32_t x = cx - total / 2;
    for (int k = 0; k < 2; k++) {
        uint32_t color = k == 0 ? view.series[0].color
                                : gfx_mix(view.series[1].color, 0xFFFFFFFFu, 0x60);
        gfx_draw_line_smooth(s, (float)x, (float)y + 9.5f, (float)x + 12.0f, (float)y + 9.5f,
                             k == 0 ? 2.5f : 1.5f, color);
        gfx_draw_text_in(s, fonts.small, gfx_rect_make(x + 18, y, 200, FOOT_HEIGHT),
                         view.series_names[k], GFX_ALIGN_LEFT, COLOR_TEXT_2);
        x += 18 + (k == 0 ? w0 : w1) + 18;
    }
}

static void draw_view(struct gfx_surface *s, struct gfx_rect d)
{
    const struct monitor *m = &app.monitor;
    /* How the height is shared: title, captions, graph, extra, numbers.
     * The numbers: big stats in rows of `per_row`, facts in a column to
     * the right when wide enough, else below the stats. */
    bool facts_right = d.w >= 640;
    int32_t stat_w = facts_right ? 150 : 140;
    int32_t stats_area_w = facts_right ? (d.w * 45 / 100 > 3 * stat_w ? 3 * stat_w
                                                                       : d.w * 45 / 100) : d.w;
    size_t per_row = (size_t)(stats_area_w / stat_w) > 0 ? (size_t)(stats_area_w / stat_w) : 1;
    stat_w = stats_area_w / (int32_t)per_row;
    size_t stat_rows = (view.stat_count + per_row - 1) / per_row;
    int32_t stats_h = (int32_t)stat_rows * STAT_HEIGHT;
    int32_t fixed = TITLE_HEIGHT + CAPTION_HEIGHT + FOOT_HEIGHT + 12;

    /* Below the stats there is room for the facts in two columns. */
    size_t fact_cols = !facts_right && d.w >= 480 ? 2 : 1;
    size_t facts_shown = view.fact_count;
    int32_t extra_h = view.extra_height != NULL ? view.extra_height(d.w) : 0;
    int32_t bottom_h;
    for (;;) {
        int32_t facts_h = (int32_t)((facts_shown + fact_cols - 1) / fact_cols) * FACT_HEIGHT;
        bottom_h = facts_right ? (stats_h > facts_h ? stats_h : facts_h) : stats_h + 8 + facts_h;
        if (d.h - fixed - extra_h - bottom_h >= GRAPH_MIN)
            break;
        if (facts_shown > 0)
            facts_shown--;              /* first the facts that don't fit */
        else if (extra_h > 0)
            extra_h = 0;                /* then the extra section */
        else
            break;
    }
    int32_t graph_h = d.h - fixed - extra_h - bottom_h;
    if (graph_h < 40)
        graph_h = 40;

    /* Title and subtitle. */
    int32_t title_w = gfx_text_width(fonts.large, view.title) + 24;
    gfx_draw_text_in(s, fonts.large, gfx_rect_make(d.x, d.y, title_w, 38), view.title,
                     GFX_ALIGN_LEFT, COLOR_TEXT);
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(d.x + title_w, d.y + 10, d.w - title_w, 24),
                     view.subtitle, GFX_ALIGN_RIGHT, COLOR_TEXT_2);
    int32_t y = d.y + TITLE_HEIGHT;

    /* Captions above the graph (the CPU's switch between them). */
    int32_t top_w = gfx_text_width(fonts.small, view.top) + 8;
    gfx_draw_text_in(s, fonts.small, gfx_rect_make(d.x, y, d.w / 2, CAPTION_HEIGHT),
                     view.caption, GFX_ALIGN_LEFT, COLOR_TEXT_2);
    gfx_draw_text_in(s, fonts.small, gfx_rect_make(d.x + d.w - top_w, y, top_w, CAPTION_HEIGHT),
                     view.top, GFX_ALIGN_RIGHT, COLOR_TEXT_2);
    toggle_rects[0] = toggle_rects[1] = gfx_rect_make(0, 0, 0, 0);
    if (view.toggle && m->cpu_count > 1)
        draw_toggle(s, d.x + d.w - top_w - 12, y);
    y += CAPTION_HEIGHT;

    /* The graph (or the grid of processors). */
    struct gfx_rect graph = gfx_rect_make(d.x, y, d.w, graph_h);
    region_count = 0;
    if (view.per_core) {
        draw_cores(s, graph);
    } else {
        int hover = app.graph.active && app.graph.id == 0 ? app.graph.index : -1;
        draw_graph(s, graph, view.series, view.series_count, view.scale, true, m->samples,
                   hover);
        add_region(graph_inner(graph), 0);
    }
    y += graph_h;
    gfx_draw_text_in(s, fonts.small, gfx_rect_make(d.x, y, d.w / 3, FOOT_HEIGHT),
                     "60 samples", GFX_ALIGN_LEFT, COLOR_TEXT_2);
    draw_series_legend(s, d.x + d.w / 2, y);
    gfx_draw_text_in(s, fonts.small, gfx_rect_make(d.x + d.w * 2 / 3, y, d.w / 3, FOOT_HEIGHT),
                     "0", GFX_ALIGN_RIGHT, COLOR_TEXT_2);
    y += FOOT_HEIGHT + 4;

    for (int p = 0; p < MEM_PART_COUNT; p++)
        part_rects[p] = gfx_rect_make(0, 0, 0, 0);
    if (extra_h > 0) {
        view.extra_draw(s, gfx_rect_make(d.x, y, d.w, extra_h));
        y += extra_h;
    }
    y += 8;

    /* The big numbers. */
    for (size_t i = 0; i < view.stat_count; i++)
        draw_stat(s, d.x + (int32_t)(i % per_row) * stat_w,
                  y + (int32_t)(i / per_row) * STAT_HEIGHT, stat_w, view.stats[i].label,
                  view.stats[i].value);
    /* The facts. */
    struct gfx_rect column = facts_right
        ? gfx_rect_make(d.x + stats_area_w + 24, y, d.w - stats_area_w - 24, bottom_h)
        : gfx_rect_make(d.x, y + stats_h + 8, d.w, bottom_h - stats_h - 8);
    /* Column by column (related facts stay together, read downwards);
     * each column's labels as wide as its widest one, at most half. */
    size_t per_col = (facts_shown + fact_cols - 1) / fact_cols;
    int32_t col_w = (column.w - (int32_t)(fact_cols - 1) * 24) / (int32_t)fact_cols;
    for (size_t c = 0; c < fact_cols; c++) {
        size_t first = c * per_col, last = first + per_col < facts_shown ? first + per_col
                                                                         : facts_shown;
        int32_t label_w = 0;
        for (size_t i = first; i < last; i++) {
            int32_t w = gfx_text_width(fonts.normal, view.facts[i].label) + 12;
            if (w > label_w)
                label_w = w;
        }
        if (label_w > col_w / 2 + 20)
            label_w = col_w / 2 + 20;
        int32_t x = column.x + (int32_t)c * (col_w + 24);
        for (size_t i = first; i < last; i++) {
            int32_t fy = column.y + (int32_t)(i - first) * FACT_HEIGHT;
            gfx_draw_text_in(s, fonts.normal, gfx_rect_make(x, fy, label_w - 6, FACT_HEIGHT),
                             view.facts[i].label, GFX_ALIGN_LEFT, COLOR_TEXT_2);
            gfx_draw_text_in(s, fonts.normal, gfx_rect_make(x + label_w, fy, col_w - label_w,
                                                            FACT_HEIGHT),
                             view.facts[i].value, GFX_ALIGN_LEFT, COLOR_TEXT);
        }
    }
    int32_t below = column.y + (int32_t)per_col * FACT_HEIGHT;
    if (facts_shown < view.fact_count && below + 16 <= d.y + d.h) {
        char more[64];
        snprintf(more, sizeof more, "%zu more in a taller window",
                 view.fact_count - facts_shown);
        gfx_draw_text_in(s, fonts.small, gfx_rect_make(d.x, below, d.w, 16), more,
                         GFX_ALIGN_RIGHT, COLOR_TEXT_3);
    }
}

/* Describe the selected view (into `view`). */
static void build_view_of_selection(void)
{
    memset(&view, 0, sizeof view);
    shown_disk = NULL;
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
    if (view.series_count == 0)         /* a disk that just went away */
        build_cpu();
}

void performance_draw(struct gfx_surface *s, const struct layout *l)
{
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, l->body);
    gfx_fill_rect(s, l->body, COLOR_PANEL);
    if (list_shown(l)) {
        clamp_list_scroll(l);
        struct gfx_rect list = list_rect(l);
        s->clip = gfx_rect_intersect(saved, list);
        size_t visible = cards_visible(l);
        for (size_t i = app.perf_scroll; i < app.perf_count && i <= app.perf_scroll + visible; i++)
            draw_card(s, l, i);
        s->clip = gfx_rect_intersect(saved, l->body);
        if (app.perf_count > visible) {
            /* More cards than fit: a slim bar shows where we are. */
            int32_t track_h = list.h;
            int32_t h = (int32_t)((int64_t)track_h * (int64_t)visible / (int64_t)app.perf_count);
            int32_t ty = list.y + (int32_t)((int64_t)(track_h - h) * (int64_t)app.perf_scroll /
                                            (int64_t)(app.perf_count - visible));
            gfx_fill_round_rect(s, gfx_rect_make(list.x + list.w + 3, ty, 4, h), 2,
                                gfx_rgba(0xFF, 0xFF, 0xFF, 0x50));
        }
        gfx_draw_vline(s, list.x + list.w + 9, list.y, list.h, COLOR_STROKE);
    }
    struct gfx_rect d = detail_rect(l);
    s->clip = gfx_rect_intersect(saved, d);
    build_view_of_selection();
    if (d.w > 60 && d.h > 60)
        draw_view(s, d);
    /* The tooltip may reach over the card list. */
    s->clip = gfx_rect_intersect(saved, l->body);
    draw_hover_tooltip(s, l->body);
    s->clip = saved;
}

/* -------------------------------------------------------------- input -- */

static void select_item(const struct layout *l, size_t i)
{
    if (i >= app.perf_count)
        return;
    app.perf_selected = i;
    app.graph.active = false;
    if (l != NULL) {
        size_t visible = cards_visible(l);
        if (i < app.perf_scroll)
            app.perf_scroll = i;
        else if (i >= app.perf_scroll + visible)
            app.perf_scroll = i - visible + 1;
    }
}

/* What the pointer is over in the graphs: true if that changed. */
static bool update_graph_hover(const struct input_event *e)
{
    struct graph_hover h = { .active = false, .index = -1, .id = 0 };
    for (size_t i = 0; i < region_count && !h.active; i++) {
        if (!gfx_rect_contains(regions[i].inner, e->x, e->y))
            continue;
        struct graph_series series[2];
        const char *names[2];
        if (region_series(regions[i].id, series, names) == 0)
            continue;
        int index = graph_index_at(e->x, regions[i].inner.x, regions[i].inner.w,
                                   series[0].history->count);
        if (index < 0)
            continue;
        h = (struct graph_hover){ true, regions[i].inner, index, e->x, e->y, regions[i].id };
    }
    for (int p = 0; p < MEM_PART_COUNT && !h.active; p++)
        if (gfx_rect_contains(part_rects[p], e->x, e->y))
            h = (struct graph_hover){ true, part_rects[p], 0, e->x, e->y, -1 - p };
    bool changed = h.active != app.graph.active ||
                   (h.active && (h.id != app.graph.id || h.index != app.graph.index ||
                                 h.x != app.graph.x || h.y != app.graph.y));
    app.graph = h;
    return changed;
}

bool performance_pointer(const struct layout *l, const struct input_event *e)
{
    bool changed = false;
    bool pressed = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool right = (e->changed & BUTTON_RIGHT) && (e->buttons & BUTTON_RIGHT);

    int hover = -1;
    if (list_shown(l) && gfx_rect_contains(list_rect(l), e->x, e->y)) {
        size_t visible = cards_visible(l);
        for (size_t i = app.perf_scroll; i < app.perf_count && i < app.perf_scroll + visible; i++)
            if (gfx_rect_contains(card_rect(l, i), e->x, e->y))
                hover = (int)i;
        if (e->wheel != 0) {
            if (e->wheel > 0)
                app.perf_scroll = app.perf_scroll > (size_t)e->wheel
                                ? app.perf_scroll - (size_t)e->wheel : 0;
            else
                app.perf_scroll += (size_t)(-e->wheel);
            clamp_list_scroll(l);
            changed = true;
        }
    }
    if (hover != app.hover_perf) {
        app.hover_perf = hover;
        changed = true;
    }
    int toggle = gfx_rect_contains(toggle_rects[0], e->x, e->y) ? 0
               : gfx_rect_contains(toggle_rects[1], e->x, e->y) ? 1 : -1;
    if (toggle != app.hover_toggle) {
        app.hover_toggle = toggle;
        changed = true;
    }
    if (update_graph_hover(e))
        changed = true;

    if (pressed && hover >= 0 && (size_t)hover != app.perf_selected) {
        select_item(l, (size_t)hover);
        changed = true;
    }
    if (pressed && toggle >= 0 && app.cpu_per_core != (toggle == 1)) {
        app.cpu_per_core = toggle == 1;
        app.graph.active = false;
        changed = true;
    }
    if (right && gfx_rect_contains(detail_rect(l), e->x, e->y)) {
        app.graph.active = false;
        open_graph_menu(e->x, e->y);
        changed = true;
    }
    return changed;
}

bool performance_key(const struct input_event *e)
{
    switch (e->key) {
    case KEY_UP:
        if (app.perf_selected > 0)
            select_item(NULL, app.perf_selected - 1);
        break;
    case KEY_DOWN:
        select_item(NULL, app.perf_selected + 1);
        break;
    case KEY_HOME:
        select_item(NULL, 0);
        break;
    case KEY_END:
        if (app.perf_count > 0)
            select_item(NULL, app.perf_count - 1);
        break;
    case KEY_SPACE:
    case KEY_ENTER:
    case KEY_KP_ENTER:
        /* The CPU view's switch: Overall <-> Per core. */
        if (app.perf_selected < app.perf_count &&
            app.perf_items[app.perf_selected].kind == PERF_CPU) {
            app.cpu_per_core = !app.cpu_per_core;
            break;
        }
        return false;
    default:
        return false;
    }
    /* Keep the selected card in sight (the list's size is the window's). */
    if (app.perf_selected < app.perf_scroll)
        app.perf_scroll = app.perf_selected;
    struct gfx_surface *s = app.window != NULL ? wm_window_surface(app.window) : NULL;
    if (s != NULL) {
        struct layout l;
        layout_compute(s, &l);
        select_item(&l, app.perf_selected);
    }
    return true;
}
