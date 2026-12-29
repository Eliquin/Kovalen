/*
 * klog_test.c - tests for how klog lays out its messages (klog_render):
 * the tags, the indents, the word wrapping, and the colour codes; the
 * stream; and (G8c) the log as records - also through SYS_HWINFO - and
 * the stream under load from every CPU.
 */
#include "lib/kprintf.h"
#include "test/ktest.h"
#include "lib/klog.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "abi/hwinfo.h"
#include "proc/syscall_hwinfo.h"
#include "mm/kheap.h"
#include "sched/thread.h"
#include "arch/x86_64/smp.h"

KTEST(klog_tags_and_indents)
{
    char out[256];
    klog_render(KLOG_OK, "Timer ready", 0, false, out, sizeof out);
    KCHECK_STR_EQ(out, "[  OK  ] Timer ready");
    klog_render(KLOG_INFO, "x", 0, false, out, sizeof out);
    KCHECK_STR_EQ(out, "[ INFO ] x");
    klog_render(KLOG_WARN, "x", 0, false, out, sizeof out);
    KCHECK_STR_EQ(out, "[ WARN ] x");
    klog_render(KLOG_FAIL, "x", 0, false, out, sizeof out);
    KCHECK_STR_EQ(out, "[FAILED] x");
    /* A detail hangs under the message text, after a middle dot. */
    klog_render(KLOG_DETAIL, "more", 0, false, out, sizeof out);
    KCHECK_STR_EQ(out, "         \xC2\xB7 more");
    /* Runs of spaces collapse; leading/trailing spaces and newlines go. */
    klog_render(KLOG_OK, "  a   b \n c  ", 0, false, out, sizeof out);
    KCHECK_STR_EQ(out, "[  OK  ] a b c");
    /* An unknown level is shown as INFO rather than read out of bounds. */
    klog_render((enum klog_level)99, "x", 0, false, out, sizeof out);
    KCHECK_STR_EQ(out, "[ INFO ] x");
}

/* K887: the crash report renders a history slot whose writer an NMI may
 * have stopped mid-copy, so its text may have no '\0'. The render reads
 * at most the slot, never what lies behind it. */
KTEST(klog_crash_render_of_an_unterminated_slot_stays_in_the_slot)
{
    char text[KLOG_TEXT_MAX + 40];
    memset(text, 'a', KLOG_TEXT_MAX);                    /* the slot: no '\0' */
    memset(text + KLOG_TEXT_MAX, 'Z', 39);               /* the next slot */
    text[sizeof text - 1] = '\0';
    char out[400];
    klog_render_bounded(KLOG_INFO, text, KLOG_TEXT_MAX, out, sizeof out);
    KCHECK(strchr(out, 'Z') == NULL);
    size_t as = 0;
    for (const char *p = out; *p != '\0'; p++)
        as += *p == 'a';
    KCHECK_EQ(as, KLOG_TEXT_MAX - 1);                    /* as a kept text */
    /* A terminated text renders as klog_render does. */
    klog_render_bounded(KLOG_WARN, "disk  gone", KLOG_TEXT_MAX, out, sizeof out);
    KCHECK_STR_EQ(out, "[ WARN ] disk gone");
    klog_render_bounded(KLOG_OK, "abcdef", 3, out, sizeof out);
    KCHECK_STR_EQ(out, "[  OK  ] abc");
}

KTEST(klog_word_wrap)
{
    char out[256];
    /* Width 20: 9 columns of tag, 11 for the text. */
    klog_render(KLOG_OK, "one two three four", 20, false, out, sizeof out);
    KCHECK_STR_EQ(out, "[  OK  ] one two\n"
                       "         three four");
    /* A word that exactly fills the line stays on it. */
    klog_render(KLOG_OK, "abcdefghijk next", 20, false, out, sizeof out);
    KCHECK_STR_EQ(out, "[  OK  ] abcdefghijk\n"
                       "         next");
    /* A word longer than a whole line is cut into pieces. */
    klog_render(KLOG_OK, "abcdefghijklmnopqrstuvwxyz", 20, false, out, sizeof out);
    KCHECK_STR_EQ(out, "[  OK  ] abcdefghijk\n"
                       "         lmnopqrstuv\n"
                       "         wxyz");
    /* Details keep their deeper indent on every line. */
    klog_render(KLOG_DETAIL, "aaa bbb ccc", 20, false, out, sizeof out);
    KCHECK_STR_EQ(out, "         \xC2\xB7 aaa bbb\n"
                       "           ccc");
    /* UTF-8 counts characters, not bytes: "ééééé" is 5 wide and fits. */
    klog_render(KLOG_OK, "\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9 xy", 17, false,
                out, sizeof out);
    KCHECK_STR_EQ(out, "[  OK  ] \xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9 xy");
    /* Too narrow to wrap sensibly: no wrapping at all. */
    klog_render(KLOG_OK, "a b c d e f g h", 12, false, out, sizeof out);
    KCHECK_STR_EQ(out, "[  OK  ] a b c d e f g h");
}

KTEST(klog_colors_and_limits)
{
    char out[256];
    klog_render(KLOG_OK, "fine", 0, true, out, sizeof out);
    KCHECK_STR_EQ(out, "\x1b[92m[  OK  ]\x1b[0m fine");
    klog_render(KLOG_WARN, "odd", 0, true, out, sizeof out);
    KCHECK_STR_EQ(out, "\x1b[93m[ WARN ]\x1b[0m\x1b[93m odd\x1b[0m");
    /* Colour codes take no room on screen: wrapping is the same. */
    klog_render(KLOG_WARN, "one two three", 20, true, out, sizeof out);
    KCHECK_STR_EQ(out, "\x1b[93m[ WARN ]\x1b[0m\x1b[93m one two\n"
                       "         three\x1b[0m");

    /* A small buffer is never overrun, and always ends with '\0'. */
    char small[12];
    memset(small, 'X', sizeof small);
    size_t n = klog_render(KLOG_OK, "a long message here", 0, false, small, sizeof small);
    KCHECK_EQ(n, sizeof small - 1);
    KCHECK_EQ(small[sizeof small - 1], '\0');
    KCHECK_STR_EQ(small, "[  OK  ] a ");
}

KTEST(klog_counts_and_history)
{
    struct klog_counts before, after;
    klog_get_counts(&before);
    klog_info("klog test: an info message");
    klog_detail("klog test: a detail (not counted)");
    klog_get_counts(&after);
    KCHECK_EQ(after.info, before.info + 1);
    KCHECK_EQ(after.ok, before.ok);
    KCHECK_EQ(after.warn, before.warn);
    KCHECK_EQ(after.fail, before.fail);
}

KTEST(klog_stream_gives_every_line_once_and_counts_what_it_missed)
{
    /* A reader at the end gets exactly the new lines, in order. */
    uint64_t pos = klog_stream_position();
    klog_info("ktest stream line one");
    klog_info("ktest stream line two");
    static char text[1024];
    uint64_t lost = 0;
    size_t n = klog_stream_read(&pos, text, sizeof text - 1, &lost);
    text[n] = '\0';
    KCHECK_EQ(lost, 0);
    const char *one = strstr(text, "ktest stream line one");
    const char *two = strstr(text, "ktest stream line two");
    KCHECK(one != NULL && two != NULL && one < two);
    KCHECK_EQ(pos, klog_stream_position());
    KCHECK_EQ(klog_stream_read(&pos, text, sizeof text, &lost), 0);

    /* A reader left far behind is moved to the oldest byte still there,
     * and told how much it missed. */
    uint64_t behind = 0;
    if (klog_stream_position() < KLOG_STREAM_SIZE + 100) {
        for (int i = 0; klog_stream_position() < KLOG_STREAM_SIZE + 100 && i < 4000; i++)
            klog_detail("ktest stream filler %d ......................................", i);
    }
    lost = 0;
    n = klog_stream_read(&behind, text, 16, &lost);
    KCHECK_EQ(n, 16);
    KCHECK_EQ(lost + 16, behind);
    KCHECK_EQ(behind, klog_stream_position() - KLOG_STREAM_SIZE + 16);
}

/* ------------------------------------------------------------- G8c -- */

/* The log as records (klog_entries): one sequence per message, the
 * source split from the text, a detail with its message's source, and
 * reading on from a sequence. */
KTEST(klog_entries_give_sequence_source_and_text)
{
    KCHECK_EQ(klog_source_length("Timer: 1000 Hz"), 5);
    KCHECK_EQ(klog_source_length("PS/2 mouse: none"), 10);
    KCHECK_EQ(klog_source_length("files[12] uid 1000: can't list"), 18);
    KCHECK_EQ(klog_source_length("no source here"), 0);
    KCHECK_EQ(klog_source_length(": empty"), 0);
    KCHECK_EQ(klog_source_length("Time:12"), 0);        /* "source: ", with the space */
    KCHECK_EQ(klog_source_length("a very long name that is not a source at all: x"), 0);

    struct klog_entries_info info;
    struct klog_entry none;
    klog_entries(UINT64_MAX, &none, 1, &info);
    uint64_t first = info.next;
    klog_info("KtestSrc: the first line");
    klog_detail("a detail of it");
    klog_warn("no source in this one");
    static struct klog_entry got[8];
    size_t n = klog_entries(first, got, 8, &info);
    KCHECK_EQ(n, 3);
    KCHECK_EQ(info.next, first + 3);
    KCHECK(info.first_kept >= 1 && info.first_kept <= first);
    if (n == 3) {
        KCHECK_EQ(got[0].sequence, first);
        KCHECK_EQ(got[1].sequence, first + 1);
        KCHECK_EQ(got[2].sequence, first + 2);
        KCHECK_EQ(got[0].level, KLOG_INFO);
        KCHECK_STR_EQ(got[0].source, "KtestSrc");
        KCHECK_STR_EQ(got[0].text, "the first line");
        KCHECK_EQ(got[1].level, KLOG_DETAIL);
        KCHECK_STR_EQ(got[1].source, "KtestSrc");          /* its message's */
        KCHECK_STR_EQ(got[1].text, "a detail of it");
        KCHECK_EQ(got[2].level, KLOG_WARN);
        KCHECK_STR_EQ(got[2].source, "");
        KCHECK_STR_EQ(got[2].text, "no source in this one");
        KCHECK(got[0].time_ms <= got[2].time_ms);
        KCHECK((got[0].flags & KLOG_ENTRY_CUT) == 0);
    }
    /* From the second on; and nothing past the end. */
    KCHECK_EQ(klog_entries(first + 1, got, 8, &info), 2);
    KCHECK_EQ(got[0].sequence, first + 1);
    KCHECK_EQ(klog_entries(first + 3, got, 8, &info), 0);
    /* A text longer than the history keeps: marked cut. */
    static char longer[300];
    memset(longer, 'y', sizeof longer - 1);
    klog_info("%s", longer);
    KCHECK_EQ(klog_entries(first + 3, got, 8, &info), 1);
    KCHECK(got[0].flags & KLOG_ENTRY_CUT);
    KCHECK_EQ(strlen(got[0].text), KLOG_TEXT_MAX - 1);
}

/* K444: klog_from's source is the record's as given - characters the
 * "Name: " rule doesn't take, a message that looks like a source, a
 * source longer than a record holds - and the line reads as before. */
KTEST(klog_from_gives_the_record_its_source_exactly)
{
    struct klog_entries_info info;
    struct klog_entry none;
    klog_entries(UINT64_MAX, &none, 1, &info);
    uint64_t first = info.next;
    uint64_t position = klog_stream_position();
    klog_from(KLOG_INFO, "odd (app)+[7] uid 5", "Timer: %s", "not the source");
    klog_from(KLOG_DETAIL, "KtestDet", "its own");
    klog_from(KLOG_WARN, "a source name longer than the thirty-one bytes kept", "short");
    klog_detail("inherits the long one");
    static struct klog_entry got[8];
    size_t n = klog_entries(first, got, 8, &info);
    KCHECK_EQ(n, 4);
    if (n == 4) {
        KCHECK_STR_EQ(got[0].source, "odd (app)+[7] uid 5");
        KCHECK_STR_EQ(got[0].text, "Timer: not the source");
        KCHECK_EQ(got[1].level, KLOG_DETAIL);
        KCHECK_STR_EQ(got[1].source, "KtestDet");
        KCHECK_STR_EQ(got[1].text, "its own");
        KCHECK_EQ(strlen(got[2].source), KLOG_SOURCE_MAX - 1);
        KCHECK(strncmp(got[2].source, "a source name longer", 20) == 0);
        KCHECK_STR_EQ(got[2].text, "short");     /* the whole source left out */
        KCHECK(strncmp(got[3].source, "a source name longer", 20) == 0);
        KCHECK_STR_EQ(got[3].text, "inherits the long one");
    }
    /* On the serial port (the stream), as a klog line with a source. */
    static char text[1024];
    size_t length = klog_stream_read(&position, text, sizeof text - 1, NULL);
    text[length] = '\0';
    KCHECK(strstr(text, "odd (app)+[7] uid 5: Timer: not the source") != NULL);
    /* klog's own rule is unchanged. */
    klog_entries(UINT64_MAX, &none, 1, &info);
    first = info.next;
    klog_info("KtestRule: a line");
    KCHECK_EQ(klog_entries(first, got, 8, &info), 1);
    KCHECK_STR_EQ(got[0].source, "KtestRule");
    KCHECK_STR_EQ(got[0].text, "a line");
}

/* SYS_HWINFO's HWINFO_LOG_ENTRIES: the same records in the ABI's form,
 * for root only. */
KTEST(hwinfo_log_entries_answer_for_root_only)
{
    struct hwinfo_log_entries *a = kmalloc(sizeof *a);
    KCHECK(a != NULL);
    if (a == NULL)
        return;
    struct klog_entries_info info;
    struct klog_entry none;
    klog_entries(UINT64_MAX, &none, 1, &info);
    uint64_t first = info.next;
    klog_ok("KtestHw: over the system call");
    KCHECK_EQ(hwinfo_fill(HWINFO_LOG_ENTRIES, first, false, a), -EPERM);
    KCHECK_EQ(hwinfo_fill(HWINFO_LOG_ENTRIES, first, true, a), 0);
    KCHECK_EQ(a->h.size, sizeof *a);
    KCHECK_EQ(a->h.version, 1);
    KCHECK(a->count >= 1);
    KCHECK_EQ(a->entries[0].sequence, first);
    KCHECK_EQ(a->entries[0].level, HWINFO_LOG_OK);
    KCHECK_STR_EQ(a->entries[0].source, "KtestHw");
    KCHECK_STR_EQ(a->entries[0].text, "over the system call");
    KCHECK(a->next > first);
    /* From 0: the oldest kept first, at most a page of them, in order. */
    KCHECK_EQ(hwinfo_fill(HWINFO_LOG_ENTRIES, 0, true, a), 0);
    KCHECK_EQ(a->count, HWINFO_LOG_ENTRIES_MAX);
    KCHECK_EQ(a->entries[0].sequence, a->first_kept);
    for (uint32_t i = 1; i < a->count; i++)
        KCHECK(a->entries[i].sequence > a->entries[i - 1].sequence);
    kfree(a);
}

/*
 * The stream under load from every CPU (G8c: stream_written atomic): 4
 * threads log STRESS_LINES numbered lines each while a reader follows the
 * stream position. The reader's position only ever grows and never passes
 * the end; each writer's numbers come in order; and every line is either
 * read or counted in `lost` - nothing goes missing silently.
 */
#define STRESS_WRITERS 4
#define STRESS_LINES   150

static int stress_done;

static int stress_writer(void *argument)
{
    unsigned w = (unsigned)(uintptr_t)argument;
    for (unsigned n = 0; n < STRESS_LINES; n++)
        klog_detail("klogstress w=%u n=%u", w, n);
    __atomic_add_fetch(&stress_done, 1, __ATOMIC_RELEASE);
    return 0;
}

struct stress_reader {
    uint64_t position, lost, bytes;
    unsigned next[STRESS_WRITERS];      /* the number each writer is at */
    unsigned seen;
    bool backwards, past_end, out_of_order;
    char carry[256];
    size_t carried;
};

/* One whole line of the stream: a stress line updates its writer. */
static void stress_line(struct stress_reader *r, const char *line)
{
    const char *at = strstr(line, "klogstress w=");
    if (at == NULL)
        return;
    at += 13;
    unsigned w = 0, n = 0;
    while (*at >= '0' && *at <= '9')
        w = w * 10 + (unsigned)(*at++ - '0');
    if (strncmp(at, " n=", 3) != 0 || w >= STRESS_WRITERS)
        return;
    at += 3;
    while (*at >= '0' && *at <= '9')
        n = n * 10 + (unsigned)(*at++ - '0');
    /* With nothing lost, exactly the next one; with losses, later ones. */
    if (n < r->next[w] || (r->lost == 0 && n != r->next[w]))
        r->out_of_order = true;
    r->next[w] = n + 1;
    r->seen++;
}

static void stress_read(struct stress_reader *r)
{
    static char chunk[2048];
    uint64_t before = r->position;
    size_t n = klog_stream_read(&r->position, chunk, sizeof chunk, &r->lost);
    if (r->position < before)
        r->backwards = true;
    if (r->position > klog_stream_position())
        r->past_end = true;
    r->bytes += n;
    for (size_t i = 0; i < n; i++) {
        if (chunk[i] != '\n') {
            if (r->carried < sizeof r->carry - 1)
                r->carry[r->carried++] = chunk[i];
            continue;
        }
        r->carry[r->carried] = '\0';
        stress_line(r, r->carry);
        r->carried = 0;
    }
}

KTEST(klog_stream_stress_from_every_cpu)
{
    static struct stress_reader r;
    memset(&r, 0, sizeof r);
    __atomic_store_n(&stress_done, 0, __ATOMIC_RELAXED);
    r.position = klog_stream_position();
    uint64_t start = r.position;
    struct thread *writers[STRESS_WRITERS];
    for (unsigned w = 0; w < STRESS_WRITERS; w++)
        writers[w] = thread_create("klog stress", stress_writer, (void *)(uintptr_t)w);
    for (unsigned w = 0; w < STRESS_WRITERS; w++)
        KCHECK(writers[w] != NULL);
    /* Follow the stream while they write, then read what is left. */
    while (__atomic_load_n(&stress_done, __ATOMIC_ACQUIRE) < STRESS_WRITERS) {
        stress_read(&r);
        thread_yield();
    }
    for (unsigned w = 0; w < STRESS_WRITERS; w++)
        if (writers[w] != NULL)
            thread_join(writers[w]);
    while (r.position < klog_stream_position())
        stress_read(&r);
    KCHECK(!r.backwards);
    KCHECK(!r.past_end);
    KCHECK(!r.out_of_order);
    /* Every byte since the start was read or counted lost. */
    KCHECK_EQ(r.bytes + r.lost, r.position - start);
    if (r.lost == 0) {
        KCHECK_EQ(r.seen, STRESS_WRITERS * STRESS_LINES);
        for (unsigned w = 0; w < STRESS_WRITERS; w++)
            KCHECK_EQ(r.next[w], STRESS_LINES);
    }
    unsigned cpus = 0;                  /* smp_online_cpus is a mask of them */
    for (uint64_t mask = smp_online_cpus(); mask != 0; mask &= mask - 1)
        cpus++;
    klog_info("klog stress: %u line(s) read, %lu byte(s) lost, on %u CPU(s)", r.seen,
              r.lost, cpus);
}

/* The outside audit of src/lib: a message logged while klog_entries reads
 * a full ring took the ring's oldest slot with the newest sequence; the
 * reader then moved its order check to it and dropped every older entry
 * after it. Now that one waits for the next read and the rest come. */
static void log_once_mid_read(size_t i)
{
    if (i == 0)
        klog_info("KtestMid: logged during a read");
}

KTEST(klog_entries_keep_the_ring_when_a_line_lands_mid_read)
{
    for (int i = 0; i < 400; i++)       /* more than the ring holds: wrapped */
        klog_detail("KtestFill: line %d", i);
    static struct klog_entry got[400];
    struct klog_entries_info info;
    size_t plain = klog_entries(0, got, 400, &info);
    klog_test_between_entries(log_once_mid_read);
    size_t n = klog_entries(0, got, 400, &info);
    klog_test_between_entries(NULL);
    kprintf("  quiet read %zu entries, with a line mid-read %zu\n", plain, n);
    KCHECK(plain > 100);
    KCHECK(n + 1 >= plain);             /* at most the overwritten oldest lost */
    for (size_t i = 1; i < n; i++)
        KCHECK(got[i].sequence > got[i - 1].sequence);
    if (n > 0)
        KCHECK(got[n - 1].sequence < info.next);
    /* The line from mid-read comes at the next read from where it left. */
    size_t more = klog_entries(n > 0 ? got[n - 1].sequence + 1 : 0, got, 400, &info);
    bool seen = false;
    for (size_t i = 0; i < more; i++)
        if (strcmp(got[i].source, "KtestMid") == 0)
            seen = true;
    KCHECK(seen);
}

/* K887: the lib benchmark records its lines into a log book of its own:
 * the kernel's history and stream are exactly as they were. */
KTEST(klog_benchmark_book_leaves_the_kernels_log_alone)
{
    struct klog_entries_info before, after;
    struct klog_entry one;
    (void)klog_entries(UINT64_MAX, &one, 1, &before);
    uint64_t stream_before = klog_stream_position();
    struct klog_book *book = klog_bench_book_new();
    KCHECK(book != NULL);
    if (book == NULL)
        return;
    for (unsigned i = 0; i < 1000; i++)
        klog_bench_line(book, KLOG_INFO, "Bench: one log line, number %u", i);
    klog_bench_book_free(book);
    (void)klog_entries(UINT64_MAX, &one, 1, &after);
    KCHECK_EQ(after.next, before.next);
    KCHECK_EQ(after.first_kept, before.first_kept);
    KCHECK_EQ(klog_stream_position(), stream_before);
}
