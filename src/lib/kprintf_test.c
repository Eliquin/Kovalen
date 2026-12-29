/*
 * kprintf_test.c - tests for the formatting engine (via ksnprintf, which
 * uses exactly the same code as kprintf), and for kprintf_capture (K443).
 */
#include <stdint.h>
#include "lib/kprintf.h"
#include "lib/string.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "test/ktest.h"

/*
 * Our test strings deliberately include things GCC's format checker warns
 * about (e.g. "%5" at the very end). Tell GCC that's intentional here.
 */
#pragma GCC diagnostic ignored "-Wformat"
#pragma GCC diagnostic ignored "-Wformat-extra-args"
#pragma GCC diagnostic ignored "-Wformat-zero-length"
#pragma GCC diagnostic ignored "-Wformat-overflow"

KTEST(format_basic_conversions)
{
    char buf[128];
    ksnprintf(buf, sizeof buf, "%s %c %d %u %x %X %%", "hi", 'Z', -42, 42u, 255u, 255u);
    KCHECK_STR_EQ(buf, "hi Z -42 42 ff FF %");

    ksnprintf(buf, sizeof buf, "%s", (const char *)NULL);
    KCHECK_STR_EQ(buf, "(null)");

    ksnprintf(buf, sizeof buf, "%p", (void *)0xdeadbeef);
    KCHECK_STR_EQ(buf, "0xdeadbeef");

    ksnprintf(buf, sizeof buf, "plain text");
    KCHECK_STR_EQ(buf, "plain text");
}

KTEST(format_integer_limits)
{
    char buf[64];
    ksnprintf(buf, sizeof buf, "%d %d", 2147483647, (int)-2147483648);
    KCHECK_STR_EQ(buf, "2147483647 -2147483648");

    ksnprintf(buf, sizeof buf, "%lu", UINT64_MAX);
    KCHECK_STR_EQ(buf, "18446744073709551615");

    ksnprintf(buf, sizeof buf, "%ld", INT64_MIN);
    KCHECK_STR_EQ(buf, "-9223372036854775808");

    ksnprintf(buf, sizeof buf, "%lx", 0xfedcba9876543210ul);
    KCHECK_STR_EQ(buf, "fedcba9876543210");

    ksnprintf(buf, sizeof buf, "%zu %d %u", (size_t)12345, 0, 0u);
    KCHECK_STR_EQ(buf, "12345 0 0");
}

KTEST(format_width_padding_alignment)
{
    char buf[64];
    ksnprintf(buf, sizeof buf, "[%5d][%-5d][%05d]", 42, 42, 42);
    KCHECK_STR_EQ(buf, "[   42][42   ][00042]");

    ksnprintf(buf, sizeof buf, "[%05d][%-6s][%6s]", -42, "ab", "ab");
    KCHECK_STR_EQ(buf, "[-0042][ab    ][    ab]");

    ksnprintf(buf, sizeof buf, "[%016lx]", 0xbeeful);
    KCHECK_STR_EQ(buf, "[000000000000beef]");

    /* Width from an argument; a negative one means left-align. */
    ksnprintf(buf, sizeof buf, "[%*d][%*d]", 4, 7, -4, 7);
    KCHECK_STR_EQ(buf, "[   7][7   ]");

    /* A value wider than the width is never cut. */
    ksnprintf(buf, sizeof buf, "[%2d]", 12345);
    KCHECK_STR_EQ(buf, "[12345]");
}

KTEST(format_string_precision)
{
    char buf[64];
    ksnprintf(buf, sizeof buf, "[%.3s][%.10s][%-6.2s]", "abcdef", "ab", "xyz");
    KCHECK_STR_EQ(buf, "[abc][ab][xy    ]");

    /* Precision means "don't read past N chars": works on unterminated data. */
    const char not_terminated[3] = { 'a', 'b', 'c' };
    ksnprintf(buf, sizeof buf, "%.3s", not_terminated);
    KCHECK_STR_EQ(buf, "abc");
}

KTEST(format_never_overflows_buffer)
{
    char buf[8];
    memset(buf, 'X', sizeof buf);

    /* Returns the FULL length, writes at most size-1 chars plus '\0'. */
    size_t n = ksnprintf(buf, 5, "%s", "hello world");
    KCHECK_EQ(n, 11);
    KCHECK_STR_EQ(buf, "hell");
    KCHECK_EQ(buf[5], 'X');                 /* untouched beyond the limit */

    /* Size 0 writes nothing, but still reports the length. */
    buf[0] = 'Q';
    KCHECK_EQ(ksnprintf(buf, 0, "%d", 12345), 5);
    KCHECK_EQ(buf[0], 'Q');

    /* Exactly fitting text. */
    KCHECK_EQ(ksnprintf(buf, 4, "abc"), 3);
    KCHECK_STR_EQ(buf, "abc");
}

KTEST(format_bad_specifiers_are_printed_not_crashing)
{
    char buf[64];
    /* An unknown letter is printed unchanged, so the bug is visible. */
    ksnprintf(buf, sizeof buf, "a%qb");
    KCHECK_STR_EQ(buf, "a%qb");

    /* A '%' cut off at the end of the format. */
    ksnprintf(buf, sizeof buf, "end%5");
    KCHECK_STR_EQ(buf, "end%5");
}

KTEST(format_c99_flags_sizes_and_precision)
{
    char buf[64];
    /* Flags: every one consumes its argument correctly - the %s after
     * them still finds its string (it used to read the wrong argument). */
    ksnprintf(buf, sizeof buf, "%+d % d %+d|%s", 5, 5, -5, "ok");
    KCHECK_STR_EQ(buf, "+5  5 -5|ok");
    ksnprintf(buf, sizeof buf, "%#x %#X %#o %#x|%s", 255, 255, 8, 0, "ok");
    KCHECK_STR_EQ(buf, "0xff 0XFF 010 0|ok");
    /* Sizes: hh and h narrow, j/t/z are 64-bit. */
    ksnprintf(buf, sizeof buf, "%hhd %hhu %hd %hu|%s", 300, 300, 70000, 70000, "ok");
    KCHECK_STR_EQ(buf, "44 44 4464 4464|ok");
    ksnprintf(buf, sizeof buf, "%jd %td %zu|%s", (int64_t)-1, (int64_t)7, (size_t)9, "ok");
    KCHECK_STR_EQ(buf, "-1 7 9|ok");
    /* Integer precision = minimum digits; it overrides the 0 flag. */
    ksnprintf(buf, sizeof buf, "[%.3d][%5.3d][%-6.2x][%05.3d][%.0d]", 5, -5, 10, 7, 0);
    KCHECK_STR_EQ(buf, "[005][ -005][0a    ][  007][]");
    ksnprintf(buf, sizeof buf, "[%.*d][%.*d]", 4, 3, -1, 3);
    KCHECK_STR_EQ(buf, "[0003][3]");
}

KTEST(format_widths_are_capped)
{
    /* %*d with INT_MIN: -INT_MIN overflows an int. It must not wrap into
     * an endless padding loop: the width is capped at 4096. */
    char buf[32];
    size_t n = ksnprintf(buf, sizeof buf, "%*d", (int)0x80000000, 1);
    KCHECK_EQ(n, 4096);
    KCHECK_EQ(buf[0], '1');                     /* left-aligned (negative) */
    n = ksnprintf(buf, sizeof buf, "%99999999999d", 1);
    KCHECK_EQ(n, 4096);
    n = ksnprintf(buf, sizeof buf, "%.99999999999d", 1);
    KCHECK_EQ(n, 4096);
}

/* ------------------------------------------------ kprintf_capture (K443) -- */

/*
 * Before K443 the capture was plain shared variables: a second thread
 * starting (or stopping) a capture took over the first one's buffer and
 * count while it was printing. Here helper threads, spread over the CPUs,
 * start, print into and stop captures as fast as they can, and try to
 * stop captures that aren't theirs, while this thread does the same with
 * text it checks to the byte. Each capture must hold exactly its owner's
 * text, NUL-terminated, never past its buffer (a canary after it), and
 * the state must end free.
 *
 * K671: the helpers used to run a fixed 3000 rounds each. On 4 CPUs under
 * QEMU's TCG they used all of them up while this thread held the capture
 * over its slow serial prints (it takes the capture again the moment it
 * lets go), so no helper ever won and `won > 0` failed 3/3 - a test of
 * the emulator's speed, not of the capture. Now the helpers race until
 * this thread says stop, and this thread says it only after its own
 * rounds AND after the helpers have won at least CAPTURE_HELPER_WINS
 * captures with the capture otherwise free (or CAPTURE_SETTLE_MS have
 * passed, which is then a real failure: a free capture nobody can take).
 * Every round is still counted (won + refused == rounds).
 */
#define CAPTURE_HELPERS     4
#define CAPTURE_MAIN_ROUNDS 200
#define CAPTURE_HELPER_WINS 256         /* won by the helpers before the end  */
#define CAPTURE_SETTLE_MS   10000       /* ... at most this long, after ours  */
#define CAPTURE_HELPER_MS   60000       /* a helper's own limit (never hang)  */
#define CAPTURE_CANARY      0x5A

struct capture_helper {
    unsigned index;
    char     text[32];
    char     canary[16];            /* must stay CAPTURE_CANARY */
    uint64_t won, refused, bad, rounds; /* won and rounds: atomic (read live) */
};

static bool capture_stop;           /* atomic: the helpers end their race */

static bool canary_intact(const char *canary, size_t size)
{
    for (size_t i = 0; i < size; i++)
        if ((uint8_t)canary[i] != CAPTURE_CANARY)
            return false;
    return true;
}

static int capture_helper(void *argument)
{
    struct capture_helper *h = argument;
    char expected[32];
    ksnprintf(expected, sizeof expected, "k443 helper %u\n", h->index);
    uint64_t give_up = timer_uptime_ms() + CAPTURE_HELPER_MS;
    for (uint64_t round = 0; !__atomic_load_n(&capture_stop, __ATOMIC_ACQUIRE); round++) {
        if (round % 16 == 0) {
            thread_yield();             /* interleave on one CPU too */
            if (timer_uptime_ms() >= give_up)
                break;                  /* the main thread checks the count */
        }
        __atomic_store_n(&h->rounds, h->rounds + 1, __ATOMIC_RELAXED);
        if (!kprintf_capture(h->text, sizeof h->text)) {
            h->refused++;
            /* Refused: our buffer is empty, and the owner's capture may
             * not be stopped by us. */
            if (h->text[0] != '\0' || kprintf_capture(NULL, 0))
                h->bad++;
            continue;
        }
        uint64_t won = h->won + 1;
        __atomic_store_n(&h->won, won, __ATOMIC_RELAXED);
        bool print = won % 64 == 1;     /* keep the serial log short */
        if (print)
            kprintf("k443 helper %u\n", h->index);
        if (!kprintf_capture(NULL, 0))
            h->bad++;
        if (strcmp(h->text, print ? expected : "") != 0)
            h->bad++;
        if (!canary_intact(h->canary, sizeof h->canary))
            h->bad++;
    }
    return 0;
}

static uint64_t capture_helpers_won(const struct capture_helper *helpers)
{
    uint64_t won = 0;
    for (unsigned i = 0; i < CAPTURE_HELPERS; i++)
        won += __atomic_load_n(&helpers[i].won, __ATOMIC_RELAXED);
    return won;
}

/* Starts a capture and ends without stopping it. */
static char left_behind[32];
static int capture_and_end(void *argument)
{
    (void)argument;
    return kprintf_capture(left_behind, sizeof left_behind) ? 0 : 1;
}

KTEST(kprintf_capture_keeps_one_owner_while_every_cpu_races_for_it)
{
    static struct capture_helper helpers[CAPTURE_HELPERS];
    struct thread *threads[CAPTURE_HELPERS];
    __atomic_store_n(&capture_stop, false, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < CAPTURE_HELPERS; i++) {
        memset(&helpers[i], 0, sizeof helpers[i]);
        helpers[i].index = i;
        memset(helpers[i].canary, CAPTURE_CANARY, sizeof helpers[i].canary);
        threads[i] = thread_create("k443 capture", capture_helper, &helpers[i]);
    }

    /* This thread: its own text, exactly, every time it wins. */
    static char text[48];
    char expected[48];
    uint64_t main_bad = 0, main_starved = 0, main_won = 0;
    for (int round = 0; round < CAPTURE_MAIN_ROUNDS; round++) {
        uint64_t give_up = timer_uptime_ms() + 5000;
        bool mine;
        while (!(mine = kprintf_capture(text, sizeof text)) && timer_uptime_ms() < give_up) {
            if (text[0] != '\0')
                main_bad++;
            thread_yield();
        }
        if (!mine) {
            main_starved++;
            continue;
        }
        main_won++;
        kprintf("k443 main %d\n", round);
        if (!kprintf_capture(NULL, 0))
            main_bad++;
        ksnprintf(expected, sizeof expected, "k443 main %d\n", round);
        if (strcmp(text, expected) != 0)
            main_bad++;
    }

    /* Our rounds are over: the capture is free now except for the
     * helpers, so they must win some (K671). Then they stop. */
    uint64_t settle_until = timer_uptime_ms() + CAPTURE_SETTLE_MS;
    while (capture_helpers_won(helpers) < CAPTURE_HELPER_WINS &&
           timer_uptime_ms() < settle_until)
        thread_sleep_ms(1);
    __atomic_store_n(&capture_stop, true, __ATOMIC_RELEASE);

    uint64_t won = 0, refused = 0, bad = 0, rounds = 0;
    bool all_started = true;
    for (unsigned i = 0; i < CAPTURE_HELPERS; i++) {
        if (threads[i] == NULL) {
            all_started = false;
            continue;
        }
        thread_join(threads[i]);
        won += helpers[i].won;
        refused += helpers[i].refused;
        bad += helpers[i].bad;
        rounds += helpers[i].rounds;
    }
    kprintf("  kprintf_capture race: helpers won %lu, refused %lu; main won %lu\n",
            won, refused, main_won);
    KCHECK(all_started);
    KCHECK_EQ(main_bad, 0);
    KCHECK_EQ(main_starved, 0);
    KCHECK_EQ(bad, 0);
    KCHECK_EQ(won + refused, rounds);
    KCHECK(won >= CAPTURE_HELPER_WINS);

    /* The state ends free: nobody's capture to stop, and a new one works. */
    KCHECK(!kprintf_capture(NULL, 0));
    KCHECK(kprintf_capture(text, sizeof text));
    KCHECK(kprintf_capture(NULL, 0));
}

KTEST(kprintf_capture_stays_inside_its_buffer_and_ends_with_its_thread)
{
    /* What doesn't fit is left out; the text stays NUL-terminated and the
     * bytes after the buffer are untouched. */
    static struct {
        char text[8];
        char canary[16];
    } small;
    memset(small.canary, CAPTURE_CANARY, sizeof small.canary);
    KCHECK(kprintf_capture(small.text, sizeof small.text));
    kprintf("0123456789abcdef\n");
    KCHECK(kprintf_capture(NULL, 0));
    KCHECK_STR_EQ(small.text, "0123456");
    KCHECK(canary_intact(small.canary, sizeof small.canary));

    /* Starting again moves the owner's capture to the new buffer. */
    static char first[32], second[32];
    KCHECK(kprintf_capture(first, sizeof first));
    kprintf("one\n");
    KCHECK(kprintf_capture(second, sizeof second));
    kprintf("two\n");
    KCHECK(kprintf_capture(NULL, 0));
    KCHECK_STR_EQ(first, "one\n");
    KCHECK_STR_EQ(second, "two\n");

    /* A thread that ends while capturing frees the capture: its buffer is
     * not written again, and the next start is not refused. */
    struct thread *t = thread_create("k443 leaver", capture_and_end, NULL);
    KCHECK(t != NULL);
    KCHECK_EQ(thread_join(t), 0);
    static char after[32];
    KCHECK(kprintf_capture(after, sizeof after));
    kprintf("after\n");
    KCHECK(kprintf_capture(NULL, 0));
    KCHECK_STR_EQ(after, "after\n");
    KCHECK_STR_EQ(left_behind, "");
}

/* The outside audit of src/lib: %n (which -Wformat accepts) consumed
 * nothing, so its pointer was taken as the next conversion's argument. */
KTEST(ksnprintf_takes_n_off_the_list_and_never_writes_it)
{
    char buf[32];
    int target = 7;
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat"
    ksnprintf(buf, sizeof buf, "%n|%d|%s", &target, 42, "ok");
#pragma GCC diagnostic pop
    KCHECK_STR_EQ(buf, "%n|42|ok");
    KCHECK_EQ(target, 7);
}
