/*
 * stress - the Foundation's exit check (PLAN.md, v0.3 Foundation): all
 * the new kernel mechanisms at once, in two programs, checked for
 * correct results.
 *
 *   this program (4 worker threads)      its child, `stress --child` (4)
 *   -------------------------------      -------------------------------
 *   file:  writes a big file (1 GB by    consumer A, consumer B: take
 *          default), maps it shared,       frames out of the ring and
 *          checks and changes every page,  check each one
 *          syncs, reads changes back
 *   producer A, producer B: put frames   pipe reader: checks every byte
 *          into the ring                 sound: two streams at once
 *   pipe writer: a pattern into the
 *          child's standard input
 *   main thread: a window drawn at the screen's rate (frame callbacks)
 *
 * The ring is a shared memory object the child makes and sends over a
 * port; the producers and consumers meet on one lock and two condition
 * variables inside it - futexes keyed by the object, so they work across
 * the two programs. Every frame carries its number and a checksum: none
 * may be lost, doubled or damaged.
 *
 *   stress [--mb N] [--dir PATH] [--frames N] [--pipe-mb N]
 *          [--min-rate PERCENT] [--quiet] [--no-window]
 *
 * --mb: the file's size (default 1024), in --dir (default /disk: on a
 * disk, as the file must not fit in RAM). --min-rate: the share of the
 * screen's frames the window must get (default 50). --quiet: the sounds
 * at volume 0. Exit code 0 if everything checked out, else the number of
 * failed checks. The kernel's tests run it (proc/stress_test.c), and that
 * test also checks that no kernel memory is lost.
 */
#include "kovalen.h"
#include "wm/wm.h"
#include "gfx/gfx.h"

#define PAGE        4096u
#define MAGIC       0x5354524553534b56ull       /* "STRESSKV" */
#define SLOTS       16
#define FRAME_BYTES 3000
#define PRODUCERS   2
#define WAIT_MS     30000       /* longer than this for a frame: hung */

static int failures;

#define CHECK(cond) do {                                                    \
        if (!(cond)) {                                                      \
            printf("stress: FAILED line %d: %s\n", __LINE__, #cond);        \
            __atomic_add_fetch(&failures, 1, __ATOMIC_RELAXED);             \
        }                                                                   \
    } while (0)

/* -------------------------------------------------------- the ring -- */

struct slot {
    uint64_t seq;
    uint32_t check;
    uint8_t  data[FRAME_BYTES];
};

struct ring {
    uint64_t magic;
    mutex_t  lock;
    cond_t   not_empty, not_full;
    uint32_t head, count, producers_done;
    uint64_t produced, consumed, sum_in, sum_out;
    uint32_t bad_frames;            /* the child's findings */
    uint32_t child_failures;
    uint64_t pipe_bytes;
    uint64_t sound_frames[2];
    volatile uint32_t stop;         /* the parent: everything else is done */
    struct slot slots[SLOTS];
};

static uint32_t frame_check(uint64_t seq, const uint8_t *data)
{
    uint32_t h = 2166136261u ^ (uint32_t)seq ^ (uint32_t)(seq >> 32);
    for (size_t i = 0; i < FRAME_BYTES; i++)
        h = (h ^ data[i]) * 16777619u;
    return h;
}

static void frame_fill(uint64_t seq, uint8_t *data)
{
    uint32_t x = (uint32_t)seq * 2654435761u + 1;
    for (size_t i = 0; i < FRAME_BYTES; i++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        data[i] = (uint8_t)x;
    }
}

static uint8_t pipe_byte(uint64_t i)
{
    return (uint8_t)(i * 7 + (i >> 9) + (i >> 17));
}

/* --------------------------------------------------- the parent side -- */

static struct ring *ring;
static uint64_t frames_each = 3000;
static uint64_t file_mb = 1024;
static uint64_t pipe_mb = 8;
static const char *dir = "/disk";
static int pipe_out = -1;
static volatile bool file_done, producers_done, pipe_done;
static uint64_t file_ms;

static int producer(void *arg)
{
    uint64_t id = (uint64_t)(uintptr_t)arg;
    static uint8_t buffers[PRODUCERS][FRAME_BYTES];
    uint8_t *buf = buffers[id];
    for (uint64_t i = 0; i < frames_each; i++) {
        uint64_t seq = id << 32 | i;
        frame_fill(seq, buf);
        uint32_t check = frame_check(seq, buf);
        mutex_lock(&ring->lock);
        while (ring->count == SLOTS) {
            if (cond_wait_timeout(&ring->not_full, &ring->lock, WAIT_MS) != 0 &&
                ring->count == SLOTS) {
                mutex_unlock(&ring->lock);
                printf("stress: producer %lu: the ring stayed full\n", (unsigned long)id);
                CHECK(false);
                return 1;
            }
        }
        struct slot *s = &ring->slots[(ring->head + ring->count) % SLOTS];
        s->seq = seq;
        s->check = check;
        memcpy(s->data, buf, FRAME_BYTES);
        ring->count++;
        ring->produced++;
        ring->sum_in += seq;
        cond_signal(&ring->not_empty);
        mutex_unlock(&ring->lock);
    }
    mutex_lock(&ring->lock);
    ring->producers_done++;
    cond_broadcast(&ring->not_empty);
    mutex_unlock(&ring->lock);
    return 0;
}

static int pipe_writer(void *unused)
{
    (void)unused;
    static uint8_t chunk[16384];
    uint64_t total = pipe_mb << 20;
    for (uint64_t at = 0; at < total;) {
        size_t n = sizeof chunk;
        if (n > total - at)
            n = (size_t)(total - at);
        for (size_t i = 0; i < n; i++)
            chunk[i] = pipe_byte(at + i);
        size_t done = 0;
        while (done < n) {
            long w = file_write(pipe_out, chunk + done, n - done);
            if (w <= 0) {
                printf("stress: pipe write: %s\n", error_name((int)w));
                CHECK(false);
                handle_close(pipe_out);
                pipe_out = -1;
                return 1;
            }
            done += (size_t)w;
        }
        at += n;
    }
    handle_close(pipe_out);             /* the child reads to the end */
    pipe_out = -1;
    return 0;
}

/* The big file: written, mapped shared, every page checked and changed,
 * synced, unmapped; then a sample of the changes read back with
 * file_read (through the cache or from the disk). */
static int file_worker(void *unused)
{
    (void)unused;
    uint64_t start = uptime_ms();
    char path[FILE_PATH_MAX];
    snprintf(path, sizeof path, "%s/stress.dat", dir);
    uint64_t pages = (file_mb << 20) / PAGE;
    size_t length = (size_t)(pages * PAGE);
    static uint8_t chunk[16 * PAGE];

    int h = file_open(path, FILE_READ | FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (h < 0) {
        printf("stress: can't create %s: %s\n", path, error_name(h));
        CHECK(false);
        return 1;
    }
    for (uint64_t p = 0; p < pages;) {
        uint64_t n = pages - p < 16 ? pages - p : 16;
        for (uint64_t i = 0; i < n; i++) {
            uint8_t *page = chunk + i * PAGE;
            memset(page, (int)((p + i) & 0xFF), PAGE);
            ((uint64_t *)page)[0] = (p + i) ^ MAGIC;
            ((uint64_t *)page)[1] = 0;
        }
        long w = file_write(h, chunk, n * PAGE);
        if (w != (long)(n * PAGE)) {
            printf("stress: writing %s: %s\n", path, w < 0 ? error_name((int)w) : "short");
            CHECK(false);
            handle_close(h);
            file_delete(path);
            return 1;
        }
        p += n;
    }
    printf("stress: file: %lu MB written in %lu ms\n", (unsigned long)file_mb,
           (unsigned long)(uptime_ms() - start));

    int err = 0;
    uint8_t *map = memory_map_ex(NULL, length, MEMORY_READ | MEMORY_WRITE, MEMORY_SHARED, h,
                                 0, &err);
    CHECK(map != NULL);
    if (map != NULL) {
        uint64_t bad = 0;
        for (uint64_t p = 0; p < pages; p++) {
            uint64_t *word = (uint64_t *)(map + p * PAGE);
            if (word[0] != (p ^ MAGIC) || word[1] != 0 ||
                map[p * PAGE + PAGE - 1] != (uint8_t)p)
                bad++;
            word[1] = ~p;               /* the change to find again */
        }
        if (bad)
            printf("stress: file: %lu pages wrong in the mapping\n", (unsigned long)bad);
        CHECK(bad == 0);
        CHECK(memory_sync(map, length, MEMORY_SYNC_NOW) == 0);
        CHECK(memory_unmap_range(map, length) == 0);
    } else {
        printf("stress: can't map %s: %s\n", path, error_name(err));
    }

    /* Every 97th page and the last, read back. */
    uint64_t bad = 0;
    for (uint64_t p = 0; p < pages; p = p + 97 < pages || p == pages - 1 ? p + 97 : pages - 1) {
        uint64_t words[2] = { 0, 0 };
        if (file_seek(h, (int64_t)(p * PAGE), SEEK_SET) != (int64_t)(p * PAGE) ||
            file_read(h, words, sizeof words) != (long)sizeof words ||
            words[0] != (p ^ MAGIC) || words[1] != ~p)
            bad++;
    }
    if (bad)
        printf("stress: file: %lu pages read back wrong\n", (unsigned long)bad);
    CHECK(bad == 0);
    handle_close(h);
    CHECK(file_delete(path) == 0);
    file_ms = uptime_ms() - start;
    printf("stress: file: %lu MB mapped, checked, changed and read back in %lu ms\n",
           (unsigned long)file_mb, (unsigned long)file_ms);
    return 0;
}

/* --------------------------------------------------- the child side -- */

static int consumer(void *arg)
{
    (void)arg;
    static uint8_t buffers[2][FRAME_BYTES];
    uint8_t *buf = buffers[(uintptr_t)arg & 1];
    for (;;) {
        mutex_lock(&ring->lock);
        while (ring->count == 0 && ring->producers_done < PRODUCERS) {
            if (cond_wait_timeout(&ring->not_empty, &ring->lock, WAIT_MS) != 0 &&
                ring->count == 0 && ring->producers_done < PRODUCERS) {
                ring->child_failures++;
                mutex_unlock(&ring->lock);
                printf("stress --child: no frame for %u s\n", WAIT_MS / 1000);
                return 1;
            }
        }
        if (ring->count == 0) {
            mutex_unlock(&ring->lock);
            return 0;
        }
        struct slot *s = &ring->slots[ring->head];
        uint64_t seq = s->seq;
        uint32_t check = s->check;
        memcpy(buf, s->data, FRAME_BYTES);
        ring->head = (ring->head + 1) % SLOTS;
        ring->count--;
        ring->consumed++;
        ring->sum_out += seq;
        cond_signal(&ring->not_full);
        mutex_unlock(&ring->lock);
        if (frame_check(seq, buf) != check) {
            mutex_lock(&ring->lock);
            ring->bad_frames++;
            mutex_unlock(&ring->lock);
        }
    }
}

static int pipe_reader(void *unused)
{
    (void)unused;
    static uint8_t chunk[8192];
    uint64_t at = 0, bad = 0;
    for (;;) {
        long n = file_read(0, chunk, sizeof chunk);
        if (n <= 0) {
            if (n < 0) {
                printf("stress --child: pipe read: %s\n", error_name((int)n));
                bad++;
            }
            break;
        }
        for (long i = 0; i < n; i++)
            if (chunk[i] != pipe_byte(at + (uint64_t)i))
                bad++;
        at += (uint64_t)n;
    }
    mutex_lock(&ring->lock);
    ring->pipe_bytes = at;
    if (bad) {
        printf("stress --child: %lu pipe bytes wrong\n", (unsigned long)bad);
        ring->child_failures++;
    }
    mutex_unlock(&ring->lock);
    return 0;
}

static bool quiet;

/* Two streams at once - two tones - until the parent says stop. */
static int sound(void *unused)
{
    (void)unused;
    enum { RATE = 48000, CHUNK = 960 };             /* 20 ms */
    static int16_t tone[2][CHUNK * 2];
    int streams[2];
    for (int s = 0; s < 2; s++) {
        streams[s] = audio_stream_open_simple(2, RATE);
        if (streams[s] < 0) {
            printf("stress --child: can't open a sound stream: %s\n", error_name(streams[s]));
            mutex_lock(&ring->lock);
            ring->child_failures++;
            mutex_unlock(&ring->lock);
            for (int t = 0; t < s; t++)
                handle_close(streams[t]);
            return 1;
        }
        if (quiet)
            audio_stream_volume(streams[s], 0, false);
        /* A square-ish wave: 400 Hz and 600 Hz, quiet. */
        unsigned period = RATE / (s == 0 ? 400 : 600);
        for (int i = 0; i < CHUNK; i++) {
            int16_t v = (int16_t)((unsigned)i % period < period / 2 ? 1500 : -1500);
            tone[s][2 * i] = tone[s][2 * i + 1] = v;
        }
    }
    uint64_t written[2] = { 0, 0 };
    while (!ring->stop) {
        for (int s = 0; s < 2; s++) {
            long w = audio_stream_write(streams[s], tone[s], sizeof tone[s], AUDIO_WRITE_WAIT);
            if (w != (long)sizeof tone[s]) {
                printf("stress --child: sound write: %ld\n", w);
                mutex_lock(&ring->lock);
                ring->child_failures++;
                mutex_unlock(&ring->lock);
                ring->stop = 1;
                break;
            }
            written[s] += CHUNK;
        }
    }
    for (int s = 0; s < 2; s++) {
        struct audio_stream_status st;
        if (audio_stream_status(streams[s], &st) == 0) {
            mutex_lock(&ring->lock);
            ring->sound_frames[s] = st.written_frames;
            if (st.written_frames != written[s])
                ring->child_failures++;
            mutex_unlock(&ring->lock);
        }
        audio_stream_flush(streams[s], 20);
        handle_close(streams[s]);
    }
    return 0;
}

static int child_main(const char *port_name)
{
    int shm = shm_create(sizeof(struct ring));
    if (shm < 0) {
        printf("stress --child: shm_create: %s\n", error_name(shm));
        return 1;
    }
    int err = 0;
    ring = shm_map(shm, MAP_READ | MAP_WRITE, &err);
    if (ring == NULL) {
        printf("stress --child: shm_map: %s\n", error_name(err));
        return 1;
    }
    memset(ring, 0, sizeof *ring);
    ring->magic = MAGIC;
    int port = -1;
    for (int i = 0; i < 100 && (port = port_lookup(port_name)) < 0; i++)
        sleep_ms(20);
    if (port < 0 || port_send(port, "ring", 4, shm, RIGHT_READ | RIGHT_WRITE) < 0) {
        printf("stress --child: can't reach %s\n", port_name);
        return 1;
    }
    thread_t t[4];
    int started = 0;
    started += thread_create(&t[0], consumer, (void *)0) == 0;
    started += thread_create(&t[1], consumer, (void *)1) == 0;
    started += thread_create(&t[2], pipe_reader, NULL) == 0;
    started += thread_create(&t[3], sound, NULL) == 0;
    if (started != 4) {
        printf("stress --child: only %d threads started\n", started);
        ring->child_failures++;
        ring->stop = 1;
    }
    for (int i = 0; i < started; i++)
        thread_join(t[i], NULL);
    return (int)ring->child_failures;
}

/* ------------------------------------------------------- the window -- */

static void draw_bar(struct gfx_surface *s, int y, uint64_t done, uint64_t total,
                     uint32_t colour)
{
    int w = s->width - 20;
    gfx_fill_rect(s, gfx_rect_make(10, y, w, 16), gfx_rgb(0x20, 0x20, 0x20));
    if (total)
        gfx_fill_rect(s, gfx_rect_make(10, y, (int)((uint64_t)w * (done > total ? total : done) /
                                                  total), 16), colour);
}

static void draw(struct wm_window *w, uint64_t frame)
{
    struct gfx_surface *s = wm_window_surface(w);
    gfx_clear(s, gfx_rgb(0x10, 0x30, 0x50));
    draw_bar(s, 10, ring->consumed, frames_each * PRODUCERS, gfx_rgb(0x40, 0xC0, 0x40));
    draw_bar(s, 36, ring->pipe_bytes ? pipe_mb : 0, pipe_mb, gfx_rgb(0x40, 0x80, 0xE0));
    draw_bar(s, 62, file_done, 1, gfx_rgb(0xE0, 0xA0, 0x40));
    /* Something moving every frame. */
    int x = (int)(frame * 4 % (uint64_t)(s->width - 20));
    gfx_fill_rect(s, gfx_rect_make(10 + x, 90, 10, 10), gfx_rgb(0xFF, 0xFF, 0xFF));
    wm_window_present(w, NULL, 0);
}

/* ------------------------------------------------------------- main -- */

static uint64_t number(const char *s)
{
    uint64_t v = 0;
    while (*s >= '0' && *s <= '9')
        v = v * 10 + (uint64_t)(*s++ - '0');
    return v;
}

int main(int argc, char **argv)
{
    unsigned min_rate = 50;
    bool window = true;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--child") == 0 && i + 1 < argc) {
            quiet = i + 2 < argc && strcmp(argv[i + 2], "--quiet") == 0;
            return child_main(argv[i + 1]);
        } else if (strcmp(argv[i], "--mb") == 0 && i + 1 < argc) {
            file_mb = number(argv[++i]);
        } else if (strcmp(argv[i], "--dir") == 0 && i + 1 < argc) {
            dir = argv[++i];
        } else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            frames_each = number(argv[++i]);
        } else if (strcmp(argv[i], "--pipe-mb") == 0 && i + 1 < argc) {
            pipe_mb = number(argv[++i]);
        } else if (strcmp(argv[i], "--min-rate") == 0 && i + 1 < argc) {
            min_rate = (unsigned)number(argv[++i]);
        } else if (strcmp(argv[i], "--quiet") == 0) {
            quiet = true;
        } else if (strcmp(argv[i], "--no-window") == 0) {
            window = false;
        } else {
            printf("usage: stress [--mb N] [--dir PATH] [--frames N] [--pipe-mb N]\n"
                   "              [--min-rate PERCENT] [--quiet] [--no-window]\n");
            return 1;
        }
    }
    if (file_mb == 0 || frames_each == 0 || pipe_mb == 0) {
        printf("stress: sizes must be at least 1\n");
        return 1;
    }
    uint64_t start = uptime_ms();
    printf("stress: a %lu MB file in %s, %lu frames through the ring, %lu MB through a pipe\n",
           (unsigned long)file_mb, dir, (unsigned long)(frames_each * PRODUCERS),
           (unsigned long)pipe_mb);

    /* The window first: it must be there before the machine gets busy. */
    struct wm_window *w = NULL;
    uint64_t period = 0;
    if (window) {
        int err = 0;
        w = wm_window_open("Stress", 320, 110, 0, "app", &err);
        if (w == NULL) {
            printf("stress: can't open a window: %s (--no-window runs without)\n",
                   error_name(err));
            return 1;
        }
        period = wm_frame_period_ns();
        CHECK(period > 0);
        CHECK(wm_window_animate(w, true) == 0);
    }

    /* The child, its standard input our pipe; it sends us the ring. */
    char port_name[32];
    snprintf(port_name, sizeof port_name, "stress.%ld", (long)getpid());
    int port = port_create();
    CHECK(port >= 0 && port_publish(port, port_name) == 0);
    int ends[2];
    if (pipe_create(ends, 0) != 0) {
        printf("stress: can't make a pipe\n");
        return 1;
    }
    const char *child_argv[] = { "stress", "--child", port_name, quiet ? "--quiet" : NULL };
    int64_t child = spawn_with("stress", child_argv, quiet ? 4 : 3, ends[0],
                               PIPE_SPAWN_INHERIT, PIPE_SPAWN_INHERIT);
    handle_close(ends[0]);
    pipe_out = ends[1];
    if (child < 0) {
        printf("stress: can't start the child: %s\n", error_name((int)child));
        return 1;
    }
    char message[8];
    struct port_message_info info;
    long got = port_receive(port, message, sizeof message, &info, 10000);
    if (got != 4 || info.sender_pid != child || info.handle == NO_HANDLE) {
        printf("stress: the child sent no ring\n");
        kill(child);
        return 1;
    }
    int err = 0;
    ring = shm_map(info.handle, MAP_READ | MAP_WRITE, &err);
    if (ring == NULL || ring->magic != MAGIC) {
        printf("stress: can't map the ring: %s\n", error_name(err));
        kill(child);
        return 1;
    }

    thread_t t[4];
    int started = 0;
    started += thread_create(&t[0], file_worker, NULL) == 0;
    started += thread_create(&t[1], producer, (void *)0) == 0;
    started += thread_create(&t[2], producer, (void *)1) == 0;
    started += thread_create(&t[3], pipe_writer, NULL) == 0;
    CHECK(started == 4);

    /* Draw while they work: one frame per callback. The workers are
     * joined in order; the window keeps going until all are done. */
    uint64_t frames = 0, draw_start = uptime_ns(), first_frame = 0, last_frame = 0;
    int joined = 0;
    while (joined < started) {
        if (w != NULL) {
            struct wm_event e;
            int r = wm_wait_event(&e, 50);
            if (r == 1 && e.type == WM_EVENT_FRAME && e.window == w) {
                if (frames == 0)
                    first_frame = e.frame.time_ns;
                last_frame = e.frame.time_ns;
                frames++;
                draw(w, e.frame.frame);
            }
        } else {
            sleep_ms(50);
        }
        while (joined < started && thread_join_timeout(t[joined], NULL, 1) == 0)
            joined++;
        file_done = joined >= 1;
    }
    (void)draw_start;
    ring->stop = 1;
    int child_code = -1;
    wait_child(child, &child_code);
    uint64_t elapsed = uptime_ms() - start;

    printf("stress: ring: %lu frames in, %lu out, %u damaged\n", (unsigned long)ring->produced,
           (unsigned long)ring->consumed, ring->bad_frames);
    CHECK(ring->produced == frames_each * PRODUCERS);
    CHECK(ring->consumed == ring->produced);
    CHECK(ring->sum_out == ring->sum_in);
    CHECK(ring->bad_frames == 0);
    printf("stress: pipe: %lu bytes through\n", (unsigned long)ring->pipe_bytes);
    CHECK(ring->pipe_bytes == pipe_mb << 20);
    printf("stress: sound: %lu and %lu frames written to two streams at once\n",
           (unsigned long)ring->sound_frames[0], (unsigned long)ring->sound_frames[1]);
    CHECK(ring->sound_frames[0] > 0 && ring->sound_frames[1] > 0);
    if (child_code != 0)
        printf("stress: the child found %d problem(s)\n", child_code);
    CHECK(child_code == 0);
    if (w != NULL) {
        uint64_t span = last_frame - first_frame;
        uint64_t screen = span / period;
        unsigned rate = screen ? (unsigned)((frames - 1) * 100 / screen) : 0;
        printf("stress: window: %lu frames drawn over %lu ms, %u%% of the screen's %lu\n",
               (unsigned long)frames, (unsigned long)(span / 1000000), rate,
               (unsigned long)screen);
        CHECK(frames >= 2);
        CHECK(rate >= min_rate);
        wm_window_close(w);
    }
    handle_close(port);
    printf("stress: %s in %lu ms\n", failures ? "FAILED" : "passed", (unsigned long)elapsed);
    return failures;
}
