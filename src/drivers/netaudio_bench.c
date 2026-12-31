/*
 * netaudio_bench.c - benchmarks of the network card, sound, input and
 * console drivers (src/drivers/net, src/drivers/audio, the PS/2 drivers,
 * screen.c). Step one of this part of G6 in the gardening pass (PLAN.md,
 * docs/BENCHMARKS.md): the "before" of every change to these drivers.
 *
 *   drivers.audio   mixer_render's cost for 1, 4 and 8 streams (44.1 kHz
 *                   stereo, resampled to 48 kHz: the common case of music);
 *                   how late the mixer thread wakes past its 5 ms deadline
 *                   (p50/p99/max) with the machine quiet and with every
 *                   processor busy, and the device underruns each time
 *                   (QEMU's intel-hda, or the null output without one)
 *   drivers.input   from a byte entering the PS/2 controller to its key
 *                   reaching the input hub's queue: the interrupt, the
 *                   routing by the status register, the scancode decoder
 *                   and input_report_key (ps2_inject: the controller's own
 *                   "as if the keyboard sent it" commands)
 *   drivers.screen  one character drawn (paint_cell and the cursor); one
 *                   line printed at the bottom (the scroll, in its own
 *                   update); 100 lines in one update; a 64x64 rectangle
 *                   filled; the whole screen copied to the framebuffer
 *                   (the console given back by a program); 10,000 lines
 *                   by kprintf, one call each (a log burst), as a value
 *   drivers.net     on QEMU's e1000: frames sent per second (ARP requests
 *                   to the user-mode network's gateway, which answers each
 *                   one), the answers received meanwhile and the
 *                   interrupts per received frame; and the copy of one
 *                   full-size frame out of DMA memory (netdev_receive's
 *                   bounce buffer)
 *
 * The console cases draw on the test machine's screen: what they print
 * is ordinary console text, and the screen goes on working as before.
 * The key used is Left Shift, pressed and released (no text, no
 * shortcut). Every case cleans up what it made (streams, threads, DMA
 * memory); one that cannot measure what it means to calls kbench_fail.
 */
#include "test/kbench.h"
#include "drivers/audio/audio.h"
#include "drivers/audio/mixer.h"
#include "drivers/keyboard.h"
#include "drivers/ps2.h"
#include "drivers/screen.h"
#include "drivers/timer.h"
#include "drivers/net/netdev.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "sched/thread.h"
#include "proc/object.h"
#include "mm/dma.h"
#include "mm/kheap.h"
#include "mm/memory.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"

/* ------------------------------------------------------ drivers.audio -- */

#define MIX_STREAMS_MAX   8
#define MIX_RING_FRAMES   44100         /* one second at the stream's rate  */
#define MIX_CHUNK         256           /* frames rendered per operation    */

struct mix_case {
    struct mixer mixer;
    struct mixer_stream *streams[MIX_STREAMS_MAX];
    unsigned count;
    int16_t *source;                    /* MIX_RING_FRAMES stereo frames   */
    int16_t out[MIX_CHUNK * 2];
};

static int kernel_copy(void *to, const void *from, size_t bytes)
{
    memcpy(to, from, bytes);
    return 0;
}

/* Keep every stream's ring at least half full, so render always mixes
 * real samples (an empty stream is silence: cheaper, and not the case). */
static void mix_top_up(struct mix_case *c)
{
    for (unsigned i = 0; i < c->count; i++) {
        struct mixer_stream *s = c->streams[i];
        size_t room = mixer_stream_room(s);
        if (room >= MIX_RING_FRAMES / 2)
            mixer_stream_put(s, c->source, room, kernel_copy);
    }
}

static void mix_render(void *arg, uint64_t n)
{
    struct mix_case *c = arg;
    for (uint64_t i = 0; i < n; i++) {
        mix_top_up(c);
        mixer_render(&c->mixer, c->out, MIX_CHUNK);
    }
}

static void mix_free(struct mix_case *c)
{
    for (unsigned i = 0; i < c->count; i++) {
        mixer_remove(c->streams[i]);
        mixer_stream_free(c->streams[i]);
        kfree(c->streams[i]);
    }
    kfree(c->source);
    kfree(c);
}

static void bench_mixer_render(struct kbench_context *kb, unsigned streams)
{
    struct mix_case *c = kzalloc(sizeof *c);
    if (c == NULL) {
        kbench_fail(kb, "no memory for the mixer case");
        return;
    }
    mixer_init(&c->mixer);
    c->source = kmalloc(MIX_RING_FRAMES * 4);
    if (c->source == NULL) {
        kbench_fail(kb, "no memory for the samples");
        mix_free(c);
        return;
    }
    for (unsigned f = 0; f < MIX_RING_FRAMES; f++) {
        /* A quiet triangle, different in each channel: real arithmetic,
         * no saturation shortcuts. */
        int v = (int)(f % 200) - 100;
        c->source[2 * f] = (int16_t)(v * 30);
        c->source[2 * f + 1] = (int16_t)(-v * 20);
    }
    for (unsigned i = 0; i < streams; i++) {
        struct mixer_stream *s = kzalloc(sizeof *s);
        if (s == NULL || mixer_stream_init(s, AUDIO_FORMAT_S16, 2, 44100, MIX_RING_FRAMES) < 0) {
            kfree(s);
            kbench_fail(kb, "stream %u could not be made", i);
            mix_free(c);
            return;
        }
        mixer_add(&c->mixer, s);
        c->streams[c->count++] = s;
    }
    char label[48];
    ksnprintf(label, sizeof label, "mixer_render_%u_frames_%u_stream%s", MIX_CHUNK, streams,
              streams == 1 ? "" : "s");
    kbench_time(kb, label, mix_render, c);
    mix_free(c);
}

/* Load: a thread per processor that only computes, at normal priority. */
static volatile bool load_stop;

static int load_thread(void *unused)
{
    (void)unused;
    volatile uint64_t x = 0;
    while (!__atomic_load_n(&load_stop, __ATOMIC_RELAXED))
        for (int i = 0; i < 1000; i++)
            x = x * 6364136223846793005ull + 1442695040888963407ull;
    return 0;
}

#define JITTER_MS        2000
#define JITTER_LOAD_MAX  16

/* Play silence for JITTER_MS (so the device runs and the mixer has work)
 * and record how late each timed pass woke; with `load`, every processor
 * is kept busy meanwhile. */
static void bench_jitter(struct kbench_context *kb, bool load)
{
    struct audio_stream_config config = {
        .format = AUDIO_FORMAT_S16, .channels = 2, .rate = 48000,
        .buffer_ms = 500, .volume = 0,
    };
    struct kobject *stream = NULL;
    int err = audio_stream_open(&config, &stream);
    uint64_t *late = kmalloc(AUDIO_BENCH_SAMPLES * sizeof *late);
    int16_t *silence = kzalloc(4800 * 4);               /* 100 ms */
    struct thread *threads[JITTER_LOAD_MAX];
    unsigned started = 0;
    if (err < 0 || late == NULL || silence == NULL) {
        kbench_fail(kb, "no audio stream (%d) or no memory", err);
        goto done;
    }
    load_stop = false;
    if (load) {
        unsigned want = cpu_count() < JITTER_LOAD_MAX ? cpu_count() : JITTER_LOAD_MAX;
        for (; started < want; started++) {
            threads[started] = thread_create("kbench load", load_thread, NULL);
            if (threads[started] == NULL)
                break;
        }
    }
    uint64_t skipped_before;
    uint64_t underruns_before = audio_device_underruns(&skipped_before);
    audio_bench_lateness_start();
    uint64_t end = timer_uptime_ms() + JITTER_MS;
    while (timer_uptime_ms() < end) {
        while (audio_stream_write(stream, silence, 4800 * 4, 0, false) == 4800 * 4)
            ;
        thread_sleep_ms(20);
    }
    size_t n = audio_bench_lateness_take(late, AUDIO_BENCH_SAMPLES);
    uint64_t skipped_after;
    uint64_t underruns = audio_device_underruns(&skipped_after) - underruns_before;
    __atomic_store_n(&load_stop, true, __ATOMIC_RELAXED);
    for (unsigned i = 0; i < started; i++)
        thread_join(threads[i]);
    if (n < JITTER_MS / AUDIO_PERIOD_MS / 4) {
        kbench_fail(kb, "only %zu timed mixer passes in %u ms", n, JITTER_MS);
        goto done;
    }
    kbench_latency_begin(kb);
    for (size_t i = 0; i < n; i++)
        kbench_record(kb, late[i]);
    kbench_latency_end(kb, load ? "mixer_wake_late_busy" : "mixer_wake_late_quiet");
    kbench_value(kb, load ? "underruns_busy" : "underruns_quiet", "count", underruns);
    kbench_value(kb, load ? "underrun_frames_busy" : "underrun_frames_quiet", "frames",
                 skipped_after - skipped_before);
    if (load)
        kbench_value(kb, "load_threads", "count", started);
done:
    __atomic_store_n(&load_stop, true, __ATOMIC_RELAXED);
    if (stream != NULL) {
        audio_stream_flush(stream, 0);
        kobject_put(stream);
    }
    kfree(late);
    kfree(silence);
}

KBENCH(drivers_audio)
{
    bench_mixer_render(kb, 1);
    bench_mixer_render(kb, 4);
    bench_mixer_render(kb, 8);
    kbench_value(kb, "null_output", "bool", audio_uses_null_output());
    bench_jitter(kb, false);
    bench_jitter(kb, true);
}

/* ------------------------------------------------------ drivers.input -- */

#define INPUT_SAMPLES 400
#define LEFT_SHIFT_MAKE  0x2A
#define LEFT_SHIFT_BREAK 0xAA

KBENCH(drivers_input)
{
    if (!ps2_port_exists(PS2_KEYBOARD)) {
        kbench_fail(kb, "no PS/2 keyboard to measure");
        return;
    }
    kbench_latency_begin(kb);
    unsigned lost = 0;
    for (unsigned i = 0; i < INPUT_SAMPLES; i++) {
        uint64_t before;
        keyboard_last_report_ns(&before);
        uint64_t start = timer_uptime_ns();
        if (!ps2_inject(PS2_KEYBOARD, i % 2 ? LEFT_SHIFT_BREAK : LEFT_SHIFT_MAKE)) {
            kbench_fail(kb, "the PS/2 controller stayed busy");
            break;
        }
        uint64_t deadline = start + 100000000ull;              /* 100 ms */
        uint64_t now_count, at = 0;
        for (;;) {
            at = keyboard_last_report_ns(&now_count);
            if (now_count != before || timer_uptime_ns() > deadline)
                break;
            cpu_relax();
        }
        if (now_count == before) {
            lost++;
            continue;
        }
        kbench_record(kb, at > start ? at - start : 0);
    }
    kbench_latency_end(kb, "ps2_byte_to_input_queue");
    if (lost > 0) {
        kbench_fail(kb, "%u of %u injected bytes never reached the hub", lost, INPUT_SAMPLES);
        ps2_inject(PS2_KEYBOARD, LEFT_SHIFT_BREAK);    /* leave Left Shift up */
    }
}

/* ----------------------------------------------------- drivers.screen -- */

static const char line_text[] = "kbench console line: the quick brown fox jumps over the dog\n";

struct screen_case {
    uint64_t n;
    unsigned lines;
};

static void draw_chars(void *arg)
{
    struct screen_case *c = arg;
    uint64_t width = screen_window_columns();
    screen_putc('\r');
    for (uint64_t i = 0, col = 0; i < c->n; i++) {
        screen_putc('x');
        if (++col + 1 >= width) {
            screen_putc('\r');
            col = 0;
        }
    }
    screen_putc('\r');                 /* no new line: no scroll measured */
}

static void bench_chars(void *arg, uint64_t n)
{
    struct screen_case c = { .n = n };
    (void)arg;
    console_locked(draw_chars, &c);
}

static void draw_lines(void *arg)
{
    struct screen_case *c = arg;
    for (unsigned l = 0; l < c->lines; l++)
        for (const char *p = line_text; *p; p++)
            screen_putc(*p);
}

/* One line, each in its own update: the per-line cost of a log. */
static void bench_line_each(void *arg, uint64_t n)
{
    (void)arg;
    struct screen_case c = { .lines = 1 };
    for (uint64_t i = 0; i < n; i++)
        console_locked(draw_lines, &c);
}

/* 100 lines in one update: a program's output written at once. */
static void bench_lines_100(void *arg, uint64_t n)
{
    (void)arg;
    struct screen_case c = { .lines = 100 };
    for (uint64_t i = 0; i < n; i++)
        console_locked(draw_lines, &c);
}

static void fill_corner(void *arg)
{
    uint64_t *n = arg;
    for (uint64_t i = 0; i < *n; i++)
        screen_fill_rect(0, 0, 64, 64, (uint32_t)(0x203040 + (i & 0xF)));
}

static void bench_fill(void *arg, uint64_t n)
{
    (void)arg;
    console_locked(fill_corner, &n);
}

static void redraw_all(void *arg)
{
    uint64_t *n = arg;
    for (uint64_t i = 0; i < *n; i++) {
        if (!screen_console_detach())
            return;
        screen_console_attach();            /* copies the whole picture */
    }
}

static void bench_full_redraw(void *arg, uint64_t n)
{
    (void)arg;
    console_locked(redraw_all, &n);
}

KBENCH(drivers_screen)
{
    if (screen_width() == 0) {
        kbench_fail(kb, "no framebuffer console to measure");
        return;
    }
    if (screen_console_detached()) {
        kbench_fail(kb, "the console is lent to a program");
        return;
    }
    kbench_value(kb, "screen_width", "pixels", screen_width());
    kbench_value(kb, "screen_height", "pixels", screen_height());
    kbench_time(kb, "paint_char", bench_chars, NULL);
    kbench_time(kb, "line_scrolled_own_update", bench_line_each, NULL);
    kbench_time(kb, "lines_100_one_update", bench_lines_100, NULL);
    kbench_time(kb, "fill_rect_64x64", bench_fill, NULL);
    if (screen_can_detach())
        kbench_time(kb, "full_redraw", bench_full_redraw, NULL);
    uint64_t start = timer_uptime_ns();
    for (unsigned i = 0; i < 10000; i++)
        kprintf("kbench burst line %u: the quick brown fox jumps over the lazy dog\n", i);
    kbench_value(kb, "kprintf_burst_10k_lines", "ms", (timer_uptime_ns() - start) / 1000000);
}

/* -------------------------------------------------------- drivers.net -- */

#define NET_RUN_MS 1000

static struct netdev *find_e1000(void)
{
    for (size_t i = 0; i < netdev_count(); i++) {
        struct netdev *dev = netdev_at(i);
        if (dev != NULL && strcmp(dev->driver, "e1000") == 0)
            return dev;
    }
    return NULL;
}

/* An ARP request "who has 10.0.2.2" (QEMU's user-mode network's gateway,
 * which answers every one) from 10.0.2.15, the address it hands out. */
static size_t make_arp_request(const struct netdev *dev, uint8_t *frame)
{
    static const uint8_t sender_ip[4] = { 10, 0, 2, 15 }, target_ip[4] = { 10, 0, 2, 2 };
    memset(frame, 0, ETH_FRAME_MIN);
    memset(frame, 0xFF, 6);
    memcpy(frame + 6, dev->mac, 6);
    frame[12] = 0x08; frame[13] = 0x06;
    uint8_t *arp = frame + ETH_HEADER;
    arp[1] = 1;                         /* Ethernet */
    arp[2] = 0x08;                      /* IPv4 */
    arp[4] = 6; arp[5] = 4;
    arp[7] = 1;                         /* request */
    memcpy(arp + 8, dev->mac, 6);
    memcpy(arp + 14, sender_ip, 4);
    memcpy(arp + 24, target_ip, 4);
    return ETH_FRAME_MIN;
}

struct net_case {
    struct netdev *dev;
    uint8_t frame[ETH_FRAME_MIN];
    size_t length;
    uint64_t busy;                      /* -EAGAIN answers: the ring was full */
    int error;                          /* the first failed send, or 0    */
};

/* The ring full for this long: the card stopped sending (K1070: the loop
 * used to spin for ever, and `make bench` hung with it). */
#define NET_STUCK_MS 2000

static void bench_send(void *arg, uint64_t n)
{
    struct net_case *c = arg;
    for (uint64_t i = 0; i < n && c->error == 0; i++) {
        int err = netdev_transmit_waiting(c->dev, c->frame, c->length, NET_STUCK_MS, &c->busy);
        if (err < 0)
            c->error = err;
    }
}

struct copy_case {
    uint8_t *dma;
    uint8_t out[ETH_FRAME_MAX];
};

static void bench_copy(void *arg, uint64_t n)
{
    struct copy_case *c = arg;
    for (uint64_t i = 0; i < n; i++) {
        memcpy(c->out, c->dma, ETH_FRAME_MAX);
        __asm__ volatile("" : : "r"(c->out) : "memory");
    }
}

KBENCH(drivers_net)
{
    struct net_case *c = kzalloc(sizeof *c);
    struct copy_case *copy = kzalloc(sizeof *copy);
    phys_addr_t phys;
    if (c == NULL || copy == NULL) {
        kbench_fail(kb, "no memory");
        goto done;
    }
    copy->dma = dma_alloc_coherent(NULL, PAGE_SIZE, 0, &phys);
    if (copy->dma == NULL) {
        kbench_fail(kb, "no DMA memory");
        goto done;
    }
    memset(copy->dma, 0x5A, PAGE_SIZE);
    kbench_time(kb, "rx_copy_1514_bytes", bench_copy, copy);

    c->dev = find_e1000();
    if (c->dev == NULL || !c->dev->link_up) {
        kbench_fail(kb, "no e1000 with its link up");
        goto done;
    }
    c->length = make_arp_request(c->dev, c->frame);
    kbench_time(kb, "e1000_send_arp", bench_send, c);
    if (c->error != 0) {
        kbench_fail(kb, "the e1000 stopped sending (%s)",
                    c->error == -ETIMEDOUT ? "its ring stayed full for 2 s" : "a send failed");
        goto done;
    }

    /* A second of sending as fast as the ring allows: frames out, the
     * gateway's answers in, and the interrupts they cost. */
    struct netdev *dev = c->dev;
    uint64_t tx0 = __atomic_load_n(&dev->tx_packets, __ATOMIC_RELAXED);
    uint64_t rx0 = __atomic_load_n(&dev->rx_packets, __ATOMIC_RELAXED);
    uint64_t irq0 = __atomic_load_n(&dev->interrupts, __ATOMIC_RELAXED);
    uint64_t start = timer_uptime_ms();
    while (timer_uptime_ms() - start < NET_RUN_MS && c->error == 0)
        bench_send(c, 64);
    if (c->error != 0) {
        kbench_fail(kb, "the e1000 stopped sending (%s)",
                    c->error == -ETIMEDOUT ? "its ring stayed full for 2 s" : "a send failed");
        goto done;
    }
    thread_sleep_ms(50);                /* the last answers */
    uint64_t ms = timer_uptime_ms() - start;
    uint64_t tx = __atomic_load_n(&dev->tx_packets, __ATOMIC_RELAXED) - tx0;
    uint64_t rx = __atomic_load_n(&dev->rx_packets, __ATOMIC_RELAXED) - rx0;
    uint64_t irqs = __atomic_load_n(&dev->interrupts, __ATOMIC_RELAXED) - irq0;
    kbench_value(kb, "e1000_tx_packets_per_s", "packets/s", tx * 1000 / (ms ? ms : 1));
    kbench_value(kb, "e1000_rx_packets_per_s", "packets/s", rx * 1000 / (ms ? ms : 1));
    kbench_value(kb, "e1000_interrupts_per_1000_rx", "count", rx ? irqs * 1000 / rx : 0);
    kbench_value(kb, "e1000_tx_ring_full", "count", c->busy);
done:
    if (copy != NULL && copy->dma != NULL)
        dma_free_coherent(copy->dma, PAGE_SIZE);
    kfree(copy);
    kfree(c);
}
