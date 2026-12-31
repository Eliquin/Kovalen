/*
 * ps2_test.c - the PS/2 keyboard and mouse when the wire misbehaves: a
 * byte lost on the way (the mouse back in step at the next packet, the
 * keyboard at the next scancode, and no key pressed that nobody pressed),
 * a mouse packet that looks like a reset (0xAA 0x00) but isn't, and a
 * controller stuck with its buffer full (an interrupt storm), and its
 * recovery after a back-off, bounded (K1072).
 *
 * The streams are made up here with their real timing: a byte about a
 * millisecond after the one before inside a packet or scancode, packets
 * 10 ms apart (100 reports a second), key changes 20 ms apart. On QEMU's
 * real controller, ps2_inject delivers bytes through the interrupt.
 */
#include "test/ktest.h"
#include "drivers/ps2.h"
#include "drivers/mouse.h"
#include "drivers/keyboard.h"
#include "drivers/timer.h"
#include "input/scancode.h"
#include "sched/thread.h"
#include "mm/kheap.h"
#include "lib/string.h"

/* A small deterministic generator (the same streams on every run). */
static uint32_t next_random(uint32_t *state)
{
    *state = *state * 1664525u + 1013904223u;
    return *state >> 8;
}

/* -------------------------------------------------------- the mouse -- */

#define MOUSE_PACKETS 120

struct packet_case {
    uint8_t  bytes[MOUSE_PACKETS * 4];
    uint64_t times[MOUSE_PACKETS * 4];
    unsigned start[MOUSE_PACKETS];      /* first byte of each packet         */
    struct mouse_packet want[MOUSE_PACKETS];
    unsigned count;                     /* bytes                              */
};

/* Packets with movement -100..100 (bytes with bit 3 set in plenty: the
 * "first byte" test alone can't find the start) and every button. */
static void make_packets(struct packet_case *c, uint8_t id, uint32_t seed)
{
    unsigned size = id == MOUSE_ID_STANDARD ? 3 : 4;
    c->count = 0;
    for (unsigned k = 0; k < MOUSE_PACKETS; k++) {
        int dx = (int)(next_random(&seed) % 201) - 100;
        int dy = (int)(next_random(&seed) % 201) - 100;
        uint8_t buttons = (uint8_t)(next_random(&seed) & 7);
        int wheel = (int)(next_random(&seed) % 3) - 1;
        uint8_t b[4] = { (uint8_t)(0x08 | buttons | (dx < 0 ? 0x10 : 0) | (dy < 0 ? 0x20 : 0)),
                         (uint8_t)dx, (uint8_t)dy, (uint8_t)(-wheel) };
        if (id == MOUSE_ID_5BUTTONS)
            b[3] &= 0x0F;
        c->start[k] = c->count;
        for (unsigned i = 0; i < size; i++) {
            c->bytes[c->count] = b[i];
            c->times[c->count] = 1000 + 10 * k + i;   /* 1 ms a byte, 10 ms a packet */
            c->count++;
        }
        c->want[k] = (struct mouse_packet){
            .dx = dx, .dy = dy, .wheel = id == MOUSE_ID_STANDARD ? 0 : wheel,
            .buttons = (buttons & 1 ? BUTTON_LEFT : 0) | (buttons & 2 ? BUTTON_RIGHT : 0) |
                       (buttons & 4 ? BUTTON_MIDDLE : 0),
        };
    }
}

static bool same_packet(const struct mouse_packet *a, const struct mouse_packet *b)
{
    return a->dx == b->dx && a->dy == b->dy && a->wheel == b->wheel && a->buttons == b->buttons;
}

/*
 * Any one byte lost, in a 3-, a 4-byte (wheel) and a 5-button stream:
 * the packet it was in is gone, every other packet comes out exactly as
 * sent - so no button is ever reported that wasn't pressed, and the
 * parser is in step again at the very next packet.
 */
KTEST(mouse_stream_with_a_lost_byte_resyncs_at_the_next_packet)
{
    static const uint8_t ids[3] = { MOUSE_ID_STANDARD, MOUSE_ID_WHEEL, MOUSE_ID_5BUTTONS };
    struct packet_case *c = kmalloc(sizeof *c);
    KCHECK(c != NULL);
    if (c == NULL)
        return;
    for (unsigned m = 0; m < 3; m++) {
        make_packets(c, ids[m], 77 + m);
        /* Every byte position of the first 10 packets, and a few later. */
        for (unsigned lost = 0; lost < c->count; lost += lost < 40 ? 1 : 37) {
            struct mouse_parser p;
            mouse_parser_init(&p, ids[m]);
            unsigned lost_packet = 0;
            while (lost_packet + 1 < MOUSE_PACKETS && c->start[lost_packet + 1] <= lost)
                lost_packet++;
            unsigned k = 0;                 /* the packet expected next */
            for (unsigned i = 0; i < c->count; i++) {
                if (i == lost)
                    continue;
                struct mouse_packet got;
                if (!mouse_parser_feed(&p, c->bytes[i], c->times[i], &got))
                    continue;
                if (k == lost_packet)
                    k++;                    /* that one can't come */
                KCHECK(k < MOUSE_PACKETS);
                if (!same_packet(&got, &c->want[k])) {
                    ktest_fail(ktest_ctx, __FILE__, __LINE__,
                               "mouse %u, byte %u lost: packet %u came out as %d,%d buttons %x "
                               "(sent %d,%d buttons %x)", ids[m], lost, k, got.dx, got.dy,
                               got.buttons, c->want[k].dx, c->want[k].dy, c->want[k].buttons);
                    kfree(c);
                    return;
                }
                k++;
            }
            KCHECK_EQ(k, MOUSE_PACKETS);    /* all the others, in order */
        }
    }
    kfree(c);
}

/* 0xAA 0x00 starts a reset report - or a real packet (right button, Y
 * negative and overflowed). Only silence after it makes it a reset. */
KTEST(mouse_reset_is_told_from_a_packet_by_the_silence_after_it)
{
    struct mouse_reset_watch w;
    memset(&w, 0, sizeof w);
    mouse_reset_watch_byte(&w, 0xAA, 0, 100);
    mouse_reset_watch_byte(&w, 0x00, 1, 100);
    KCHECK(!mouse_reset_watch_decide(&w, 120));         /* too early to tell */
    mouse_reset_watch_byte(&w, 0x05, 2, 101);           /* a third byte: a packet */
    KCHECK(!mouse_reset_watch_decide(&w, 300));

    mouse_reset_watch_byte(&w, 0xAA, 0, 400);
    mouse_reset_watch_byte(&w, 0x00, 1, 400);
    KCHECK(mouse_reset_watch_decide(&w, 460));          /* silence: a reset */
    KCHECK(!mouse_reset_watch_decide(&w, 600));         /* said once */

    /* Not at a packet's start, or not followed by 0x00: nothing. */
    mouse_reset_watch_byte(&w, 0xAA, 1, 700);
    mouse_reset_watch_byte(&w, 0x00, 2, 700);
    KCHECK(!mouse_reset_watch_decide(&w, 800));
    mouse_reset_watch_byte(&w, 0xAA, 0, 900);
    mouse_reset_watch_byte(&w, 0x01, 1, 900);
    KCHECK(!mouse_reset_watch_decide(&w, 1000));

    /* The real driver (QEMU's mouse): a real 0xAA 0x00 packet, its third
     * byte right behind it, is not taken for a reset. */
    if (!ps2_port_exists(PS2_MOUSE) || mouse_device_id() < 0)
        return;
    int id = mouse_device_id();
    uint64_t resets = mouse_resets_seen();
    KCHECK(ps2_inject(PS2_MOUSE, 0xAA));
    KCHECK(ps2_inject(PS2_MOUSE, 0x00));
    KCHECK(ps2_inject(PS2_MOUSE, 0x05));
    if (id != MOUSE_ID_STANDARD)
        KCHECK(ps2_inject(PS2_MOUSE, 0x00));
    thread_sleep_ms(150);
    KCHECK_EQ(mouse_resets_seen(), resets);
    KCHECK_EQ(mouse_device_id(), id);
    /* ... and 0xAA 0x00 followed by silence is. (QEMU's mouse wasn't
     * really reset: put the driver back the way it was.) */
    KCHECK(ps2_inject(PS2_MOUSE, 0xAA));
    KCHECK(ps2_inject(PS2_MOUSE, 0x00));
    uint64_t deadline = timer_deadline_ms(1000);
    while (mouse_resets_seen() == resets && timer_ticks() < deadline)
        thread_sleep_ms(5);
    KCHECK_EQ(mouse_resets_seen(), resets + 1);
    KCHECK_EQ(mouse_device_id(), MOUSE_ID_STANDARD);
    thread_sleep_ms(50);                    /* the ACK to "report again" */
    mouse_test_restore(id);
    KCHECK_EQ(mouse_device_id(), id);
}

/* ----------------------------------------------------- the keyboard -- */

#define KEY_CODES 60

struct key_stream {
    uint8_t  bytes[KEY_CODES * 2];
    uint64_t times[KEY_CODES * 2];
    unsigned code_of[KEY_CODES * 2];    /* which scancode each byte belongs to */
    unsigned count;
};

/* Presses and releases of plain and E0 keys (not Pause: its bytes are
 * Left Ctrl and Num Lock behind an E1, which no timing can tell apart). */
static void make_keys(struct key_stream *k)
{
    static const uint8_t plain[] = { 0x02, 0x10, 0x1C, 0x1D, 0x1E, 0x2A, 0x35, 0x38, 0x39,
                                     0x48, 0x4B, 0x50 };
    static const uint8_t extended[] = { 0x1C, 0x1D, 0x35, 0x38, 0x48, 0x4B, 0x4D, 0x50,
                                        0x53, 0x5B };
    uint32_t seed = 4242;
    k->count = 0;
    for (unsigned c = 0; c < KEY_CODES; c++) {
        bool e0 = next_random(&seed) & 1;
        uint8_t code = e0 ? extended[next_random(&seed) % sizeof extended]
                          : plain[next_random(&seed) % sizeof plain];
        if (next_random(&seed) & 1)
            code |= 0x80;                   /* a release */
        uint64_t t = 1000 + 20 * c;
        if (e0) {
            k->code_of[k->count] = c;
            k->times[k->count] = t;
            k->bytes[k->count++] = 0xE0;
        }
        k->code_of[k->count] = c;
        k->times[k->count] = t + 1;
        k->bytes[k->count++] = code;
    }
}

/* What a fresh decoder makes of `n` bytes from `from`. */
static int decode_alone(const uint8_t *bytes, unsigned n, struct key_change *out)
{
    struct scancode_decoder d;
    scancode_decoder_reset(&d);
    int total = 0;
    for (unsigned i = 0; i < n; i++)
        total += scancode_decode(&d, bytes[i], out + total);
    return total;
}

/*
 * Any one byte lost: the key change it belonged to is lost - or, when the
 * byte was an E0 prefix, comes out as the plain key of the same place (Up
 * as keypad 8; unavoidable) - and every other change comes out exactly:
 * a prefix whose code was lost is dropped after its gap, so it never
 * turns the next key into another one.
 */
KTEST(keyboard_stream_with_a_lost_byte_has_no_phantom_keys)
{
    struct key_stream *k = kmalloc(sizeof *k);
    struct key_change *want = kmalloc(sizeof *want * KEY_CODES * 2);
    KCHECK(k != NULL && want != NULL);
    if (k == NULL || want == NULL) {
        kfree(k);
        kfree(want);
        return;
    }
    make_keys(k);
    for (unsigned lost = 0; lost < k->count; lost++) {
        /* The expected changes: each scancode alone, the lost one as the
         * rest of its bytes alone would decode. */
        unsigned wanted = 0;
        for (unsigned i = 0; i < k->count;) {
            unsigned j = i;
            uint8_t code[2];
            unsigned n = 0;
            while (j < k->count && k->code_of[j] == k->code_of[i]) {
                if (j != lost)
                    code[n++] = k->bytes[j];
                j++;
            }
            bool damaged = lost >= i && lost < j;
            if (!damaged || k->bytes[lost] == 0xE0)
                wanted += (unsigned)decode_alone(code, n, want + wanted);
            i = j;
        }
        struct scancode_decoder d;
        scancode_decoder_reset(&d);
        uint64_t last = 0;
        unsigned got_count = 0;
        for (unsigned i = 0; i < k->count; i++) {
            if (i == lost)
                continue;
            struct key_change got[2];
            int n = keyboard_decode(&d, &last, k->bytes[i], k->times[i], got);
            for (int e = 0; e < n; e++, got_count++) {
                if (got_count >= wanted || got[e].key != want[got_count].key ||
                    got[e].pressed != want[got_count].pressed) {
                    ktest_fail(ktest_ctx, __FILE__, __LINE__,
                               "byte %u (0x%02x) lost: change %u is key %u %s, not the one "
                               "sent", lost, k->bytes[lost], got_count, got[e].key,
                               got[e].pressed ? "down" : "up");
                    kfree(k);
                    kfree(want);
                    return;
                }
            }
        }
        KCHECK_EQ(got_count, wanted);
    }
    kfree(k);
    kfree(want);
}

/* ------------------------------------------------ a stuck controller -- */

static unsigned storm_bytes;

static uint8_t stuck_in(uint16_t port)
{
    return port == 0x64 ? 0x01 : 0x1C;      /* output full, for ever; Enter */
}

static void stuck_out(uint16_t port, uint8_t value)
{
    (void)port; (void)value;
}

static void count_byte(uint8_t byte)
{
    (void)byte;
    storm_bytes++;
}

/*
 * A controller whose buffer never empties: the interrupt would come back
 * for ever, each time with the same "key". After 64 reads it is declared
 * stuck - its interrupts masked, nothing more passed on - and the machine
 * goes on (here: a thousand interrupts more cost nothing).
 */
KTEST(ps2_interrupt_storm_with_output_full_stuck_is_stopped)
{
    if (!ps2_port_exists(PS2_KEYBOARD))
        return;                             /* no controller to pretend with */
    void (*keyboard)(uint8_t) = ps2_handler(PS2_KEYBOARD);
    storm_bytes = 0;
    ps2_set_handler(PS2_KEYBOARD, count_byte);
    ps2_test_use_ports(stuck_in, stuck_out);
    for (int i = 0; i < 1000; i++)
        ps2_test_interrupt();
    bool stuck = ps2_test_stuck();
    unsigned passed = storm_bytes;
    ps2_test_use_ports(NULL, NULL);
    ps2_set_handler(PS2_KEYBOARD, keyboard);
    ps2_test_unstick();
    KCHECK(stuck);
    KCHECK(passed <= 64);                   /* bounded, not a thousand */
    KCHECK(!ps2_test_stuck());
    /* The real controller works again afterwards. */
    uint64_t before;
    keyboard_last_report_ns(&before);
    KCHECK(ps2_inject(PS2_KEYBOARD, 0xAA));  /* Left Shift up: harmless */
    uint64_t deadline = timer_deadline_ms(500), now_count = before;
    while (now_count == before && timer_ticks() < deadline) {
        keyboard_last_report_ns(&now_count);
        thread_sleep_ms(1);
    }
    KCHECK(now_count != before);
}

/* Did a key report reach the hub within 500 ms of injecting `byte`? */
static bool keyboard_answers(uint8_t byte)
{
    uint64_t before, now_count;
    keyboard_last_report_ns(&before);
    if (!ps2_inject(PS2_KEYBOARD, byte))
        return false;
    uint64_t deadline = timer_deadline_ms(500);
    now_count = before;
    while (now_count == before && timer_ticks() < deadline) {
        keyboard_last_report_ns(&now_count);
        thread_sleep_ms(1);
    }
    return now_count != before;
}

/* Make the controller stuck: the storm, with the made-up ports. */
static bool storm(void)
{
    ps2_test_use_ports(stuck_in, stuck_out);
    for (int i = 0; i < 200; i++)
        ps2_test_interrupt();
    return ps2_test_stuck();
}

/*
 * K1072: the "stuck" verdict is no longer for good. While the controller
 * still reports without end, each look fails and counts, and after five
 * the verdict stays (bounded: no endless retrying). Once it is quiet, the
 * recovery thread finds it so after its back-off (1 s, then 2 s ...) and
 * gives the keyboard and mouse their interrupts back.
 */
KTEST(ps2_stuck_controller_recovers_after_a_back_off_and_gives_up_bounded)
{
    if (!ps2_port_exists(PS2_KEYBOARD))
        return;                             /* no controller to pretend with */
    void (*keyboard)(uint8_t) = ps2_handler(PS2_KEYBOARD);
    ps2_set_handler(PS2_KEYBOARD, count_byte);

    /* Still reporting: every look fails, the fifth gives up. */
    bool stuck = storm();
    bool looks_failed = true;
    for (unsigned i = 0; i < 5; i++)
        looks_failed = looks_failed && !ps2_test_recover_now();
    bool given_up = ps2_recovery_given_up();
    bool still_stuck = ps2_test_stuck();
    ps2_test_use_ports(NULL, NULL);
    ps2_test_unstick();
    KCHECK(stuck);
    KCHECK(looks_failed);
    KCHECK(given_up);
    KCHECK(still_stuck);
    KCHECK(!ps2_recovery_given_up());       /* unstick gave the tries back */

    /* Stuck again, then the controller goes quiet (the real ports back):
     * the thread recovers it by itself, within its back-off. */
    uint64_t recovered_before = ps2_recoveries();
    stuck = storm();
    ps2_test_use_ports(NULL, NULL);
    ps2_set_handler(PS2_KEYBOARD, keyboard);
    uint64_t deadline = timer_deadline_ms(8000);   /* 1 s, or 1 + 2 s after a failed look */
    while (ps2_test_stuck() && timer_ticks() < deadline)
        thread_sleep_ms(10);
    bool recovered = !ps2_test_stuck();
    uint64_t recovered_after = ps2_recoveries();
    bool answers = recovered && keyboard_answers(0xAA);  /* Left Shift up: harmless */
    ps2_test_unstick();                     /* whatever happened: as it was */
    KCHECK(stuck);
    KCHECK(recovered);
    KCHECK(recovered_after > recovered_before);
    KCHECK(answers);
    KCHECK(!ps2_test_stuck());
}

/*
 * The full make test of 31 December 2026 (no-AML run): the recovery
 * thread's back-off was a plain sleep of up to 16 s, so a back-off left
 * over from an earlier episode held back the first look of the next one,
 * and a stuck controller stayed stuck long past its 1 s. Now a new
 * episode (here: the unstick, then a fresh storm) cuts it short.
 */
KTEST(ps2_a_new_episode_does_not_wait_out_an_old_back_off)
{
    if (!ps2_port_exists(PS2_KEYBOARD))
        return;
    void (*keyboard)(uint8_t) = ps2_handler(PS2_KEYBOARD);
    ps2_set_handler(PS2_KEYBOARD, count_byte);
    ps2_test_unstick();
    ps2_test_start_back_off(4);             /* 16 s (1 s << 4) */
    thread_sleep_ms(50);                    /* the thread is in it now */
    ps2_test_unstick();                     /* that episode is over */
    bool stuck = storm();                   /* a new one: 1 s */
    ps2_test_use_ports(NULL, NULL);         /* and the controller is quiet */
    ps2_set_handler(PS2_KEYBOARD, keyboard);
    uint64_t deadline = timer_deadline_ms(3000);
    while (ps2_test_stuck() && timer_ticks() < deadline)
        thread_sleep_ms(10);
    bool recovered = !ps2_test_stuck();
    ps2_test_unstick();
    KCHECK(stuck);
    KCHECK(recovered);
}

/* A controller that has gone quiet: status says nothing waits. */
static uint8_t quiet_in(uint16_t port)
{
    return port == 0x64 ? 0x00 : 0x00;
}

/*
 * A controller that FLAPS (fresh review of K1072): it recovers, then
 * sticks again at once, over and over. Each recovery uses one of the
 * episode's looks, so after at most five it stays off for good - not a
 * cycle of phantom bytes and log lines without end.
 */
KTEST(ps2_flapping_controller_ends_stuck_for_good_after_bounded_recoveries)
{
    if (!ps2_port_exists(PS2_KEYBOARD))
        return;                             /* no controller to pretend with */
    void (*keyboard)(uint8_t) = ps2_handler(PS2_KEYBOARD);
    ps2_set_handler(PS2_KEYBOARD, count_byte);
    ps2_test_unstick();                     /* a fresh episode */
    uint64_t before = ps2_recoveries();
    unsigned cycles = 0;
    bool given_up = false;
    for (; cycles < 20 && !given_up; cycles++) {
        if (!storm())                       /* sticks (again) */
            break;
        ps2_test_use_ports(quiet_in, stuck_out);
        bool recovered = ps2_test_recover_now();
        given_up = ps2_recovery_given_up();
        if (!recovered && !given_up)
            break;                          /* (unexpected: checked below) */
    }
    /* The last storm, after the looks are used up: no recovery left. */
    bool final_stuck = storm();
    bool final_given_up = ps2_recovery_given_up();
    uint64_t recovered = ps2_recoveries() - before;
    ps2_test_use_ports(NULL, NULL);
    ps2_set_handler(PS2_KEYBOARD, keyboard);
    ps2_test_unstick();
    KCHECK(final_stuck);
    KCHECK(final_given_up);
    KCHECK(recovered <= 5);
    KCHECK(cycles <= 6);
    KCHECK(!ps2_test_stuck());
}
