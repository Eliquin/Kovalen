/*
 * keyboard.c - the PS/2 keyboard.
 *
 * WHAT THE DRIVER DOES
 *   - At boot: reset the keyboard, choose how fast held keys repeat,
 *     switch the LEDs off and let it send key codes.
 *   - In its interrupt handler: feed every byte to the scancode decoder
 *     (input/scancode.c) and report each key that went down or up to the
 *     input hub (input/input.c). That's all - the hub does the rest.
 *   - Light the Caps/Num/Scroll Lock LEDs when the hub asks, and set how
 *     fast held keys repeat when SYS_INPUT_CONFIG changes it.
 *
 * VMware and QEMU emulate a PS/2 keyboard even though your real keyboard
 * is USB. (A USB driver is MUCH more work - this is exactly why hobby
 * operating systems love PS/2.)
 *
 * THE LEDs, WITHOUT WAITING
 * Setting the LEDs is a two-byte conversation: we send 0xED, the keyboard
 * answers ACK (0xFA), we send the LED bits, it answers ACK again. The
 * answers arrive as INTERRUPTS, mixed with key codes, and the request
 * itself comes from inside the interrupt handler (the hub calls us when
 * Caps Lock is pressed). Waiting there is impossible, so it is a small
 * state machine instead: each ACK moves it one step. If the keyboard
 * never answers, a time limit puts it back to "idle" so a lost byte
 * can't block the LEDs forever.
 *
 * Setting the key repeat (0xF3 and the "typematic" byte) is the same
 * two-byte conversation, so it goes through the same state machine: a
 * conversation is about the LEDs or about the repeat (`conv_command`),
 * and whenever one ends the next wish, if any, starts.
 *
 * A LOST BYTE. A multi-byte scancode (E0 48, the Up arrow) is sent all at
 * once, about a millisecond a byte; separate key changes come much later.
 * So a prefix still waiting for its code after PREFIX_GAP_MS lost its
 * code on the way: it is dropped, and the next byte is read as the start
 * of a new scancode - instead of turning the next key into its E0 twin
 * (Enter into keypad Enter, Left Ctrl into Right Ctrl). A lost E0 itself
 * can't be noticed: its code then reads as the plain key of the same
 * place (Up as keypad 8), as on any PS/2 system.
 */
#include <stdint.h>
#include "drivers/keyboard.h"
#include "drivers/ps2.h"
#include "drivers/timer.h"
#include "input/input.h"
#include "input/scancode.h"
#include "sync/spinlock.h"
#include "lib/kprintf.h"
#include "lib/klog.h"

#define CMD_SET_LEDS        0xED
#define CMD_SET_TYPEMATIC   0xF3
#define CMD_ENABLE_SCANNING 0xF4
#define CMD_RESET           0xFF

/* Typematic byte: bits 5-6 = delay before repeating (1 = 500 ms),
 * bits 0-4 = repeat rate (4 = about 20 per second). */
#define TYPEMATIC_500MS_20HZ 0x24

uint8_t keyboard_typematic_byte(uint32_t delay_ms, uint32_t rate)
{
    uint32_t delay = (delay_ms + 125) / 250;            /* 250 ms steps     */
    delay = delay < 1 ? 0 : delay > 4 ? 3 : delay - 1;
    /* Rate code r repeats every (8 + (r & 7)) * 2^((r >> 3) & 3) * 4.17 ms
     * (30 per second at 0 ... 2 at 31): the one closest to 1000/rate ms. */
    if (rate == 0)
        rate = 1;
    uint32_t want = 100000u / rate;                     /* hundredths of ms */
    uint32_t best = 0, best_error = UINT32_MAX;
    for (uint32_t r = 0; r < 32; r++) {
        uint32_t period = (8 + (r & 7)) * (1u << ((r >> 3) & 3)) * 417;
        uint32_t error = period > want ? period - want : want - period;
        if (error < best_error) {
            best_error = error;
            best = r;
        }
    }
    return (uint8_t)(delay << 5 | best);
}

#define LED_SCROLL 0x01
#define LED_NUM    0x02
#define LED_CAPS   0x04

#define LED_TIMEOUT_MS 250

#define PREFIX_GAP_MS 10                /* A LOST BYTE                       */

static struct scancode_decoder decoder;
static uint64_t last_byte_ms;           /* when the decoder got its last byte */
static uint64_t reported_ns, reported_count;    /* keyboard_last_report_ns */

int keyboard_decode(struct scancode_decoder *d, uint64_t *last_ms, uint8_t byte,
                    uint64_t now_ms, struct key_change out[2])
{
    if ((d->prefix != 0) && now_ms - *last_ms > PREFIX_GAP_MS)
        scancode_decoder_reset(d);      /* its code was lost: A LOST BYTE */
    *last_ms = now_ms;
    return scancode_decode(d, byte, out);
}

enum led_step { LED_IDLE, LED_WAIT_COMMAND_ACK, LED_WAIT_VALUE_ACK };

static struct spinlock led_lock = SPINLOCK_INIT("keyboard leds");
static enum led_step led_step;
static uint8_t  led_wanted;         /* what the LEDs should show          */
static uint8_t  led_shown;          /* what the keyboard last acknowledged */
static uint8_t  led_sending;        /* the value in flight                */
static uint8_t  conv_command;       /* CMD_SET_LEDS or CMD_SET_TYPEMATIC   */
static uint8_t  typematic_wanted;   /* the repeat to set ...               */
static bool     typematic_pending;  /* ... if not yet done                 */
static uint8_t  led_last_byte;      /* for a RESEND request               */
static uint8_t  led_retries;
static uint8_t  led_timeouts;       /* rounds in a row that got no answer */
static uint64_t led_started_ms;

/* After this many silent rounds in a row, stop retrying until the lock
 * keys change again (a keyboard without LEDs, or a KVM switch that
 * swallows the command, must not cost a retry on every key byte). */
#define LED_MAX_TIMEOUTS 3

/* Begin (or restart) a conversation: the key repeat if it is to be set,
 * else the LEDs. led_lock held. */
static void led_begin(void)
{
    conv_command = typematic_pending ? CMD_SET_TYPEMATIC : CMD_SET_LEDS;
    led_step = LED_WAIT_COMMAND_ACK;
    led_last_byte = conv_command;
    led_retries = 0;
    led_started_ms = timer_uptime_ms();
    if (!ps2_send_async(PS2_KEYBOARD, conv_command))
        led_step = LED_IDLE;            /* controller stuck: try next time */
}

/*
 * Has the running conversation gone unanswered too long? Then it is over:
 * retry from the start (a lost ACK must not leave the LEDs wrong, or the
 * state machine stuck "busy" so that no later change is ever sent).
 * led_lock held.
 */
static void led_check_timeout(void)
{
    if (led_step == LED_IDLE || timer_uptime_ms() - led_started_ms <= LED_TIMEOUT_MS)
        return;
    led_step = LED_IDLE;
    if (++led_timeouts < LED_MAX_TIMEOUTS)
        led_begin();
}

/* Called by the input hub when a lock key changes. */
static void keyboard_set_leds(uint32_t modifiers)
{
    uint8_t leds = 0;
    if (modifiers & MOD_SCROLL_LOCK)
        leds |= LED_SCROLL;
    if (modifiers & MOD_NUM_LOCK)
        leds |= LED_NUM;
    if (modifiers & MOD_CAPS_LOCK)
        leds |= LED_CAPS;

    uint64_t flags = spin_lock_irqsave(&led_lock);
    led_wanted = leds;
    led_timeouts = 0;                   /* a new wish: retries again allowed */
    led_check_timeout();
    if (led_step == LED_IDLE)
        led_begin();
    /* Otherwise the running conversation notices the new wish at its
     * end and starts another round. */
    spin_unlock_irqrestore(&led_lock, flags);
}

/* Is this byte an answer to our LED conversation? Then consume it. */
static bool led_answer(uint8_t byte)
{
    bool consumed = false;
    spin_lock(&led_lock);               /* interrupts are already off */
    led_check_timeout();                /* the keyboard forgot us: retry */

    if (led_step != LED_IDLE && byte == PS2_ACK) {
        consumed = true;
        if (led_step == LED_WAIT_COMMAND_ACK) {
            led_sending = conv_command == CMD_SET_TYPEMATIC ? typematic_wanted : led_wanted;
            led_last_byte = led_sending;
            led_step = LED_WAIT_VALUE_ACK;
            if (!ps2_send_async(PS2_KEYBOARD, led_sending))
                led_step = LED_IDLE;
        } else {
            led_step = LED_IDLE;
            led_timeouts = 0;           /* it answers: healthy again */
            if (conv_command == CMD_SET_TYPEMATIC) {
                if (led_sending == typematic_wanted)
                    typematic_pending = false;
            } else {
                led_shown = led_sending;
            }
            if (typematic_pending || led_wanted != led_shown)
                led_begin();            /* changed again meanwhile */
        }
    } else if (led_step != LED_IDLE && byte == PS2_RESEND) {
        consumed = true;
        if (led_retries++ < 3)
            ps2_send_async(PS2_KEYBOARD, led_last_byte);
        else
            led_step = LED_IDLE;
    }
    spin_unlock(&led_lock);
    return consumed;
}

/* Called by the input hub when the key repeat changes (not in interrupt
 * context). */
static void keyboard_set_repeat(uint32_t delay_ms, uint32_t rate)
{
    uint64_t flags = spin_lock_irqsave(&led_lock);
    typematic_wanted = keyboard_typematic_byte(delay_ms, rate);
    typematic_pending = true;
    led_timeouts = 0;
    led_check_timeout();
    if (led_step == LED_IDLE)
        led_begin();
    spin_unlock_irqrestore(&led_lock, flags);
}

/* Every byte the keyboard sends (interrupt context). */
static void keyboard_byte(uint8_t byte)
{
    if (led_answer(byte))
        return;
    if (byte == PS2_ACK || byte == PS2_RESEND)
        return;                         /* a late answer: not a key */

    struct key_change changes[2];
    int count = keyboard_decode(&decoder, &last_byte_ms, byte, timer_uptime_ms(), changes);
    for (int i = 0; i < count; i++)
        input_report_key(changes[i].key, changes[i].pressed);
    if (count > 0) {
        /* For the benchmark (drivers.input): when a key last reached the
         * hub's queue. Two stores of a cached clock: no measurable cost. */
        __atomic_store_n(&reported_ns, timer_uptime_ns(), __ATOMIC_RELAXED);
        __atomic_fetch_add(&reported_count, 1, __ATOMIC_RELEASE);
    }
}

uint64_t keyboard_last_report_ns(uint64_t *count)
{
    *count = __atomic_load_n(&reported_count, __ATOMIC_ACQUIRE);
    return __atomic_load_n(&reported_ns, __ATOMIC_RELAXED);
}

bool keyboard_init(void)
{
    if (!ps2_port_exists(PS2_KEYBOARD))
        return false;
    ps2_port_enable(PS2_KEYBOARD, true);

    /* Reset: the keyboard answers ACK, runs its self test (up to about
     * half a second on real hardware) and reports 0xAA. A keyboard that
     * refuses the reset may still work, so this only gives a warning. */
    bool confirmed = false;
    if (ps2_command(PS2_KEYBOARD, CMD_RESET) == 0) {
        int result = ps2_receive(PS2_KEYBOARD, 1000);
        confirmed = result == PS2_SELF_TEST_PASSED;
        if (!confirmed)
            klog_warn("Keyboard: self test result %d", result);
    }
    if (!confirmed && ps2_command(PS2_KEYBOARD, CMD_ENABLE_SCANNING) == 0)
        confirmed = true;               /* it answers, so it is there */
    if (!confirmed) {
        ps2_port_enable(PS2_KEYBOARD, false);
        klog_warn("Keyboard: no answer on the PS/2 port");
        return false;
    }

    /* Nice to have; failures don't matter. */
    _Static_assert(INPUT_REPEAT_DELAY_DEFAULT == 500 && INPUT_REPEAT_RATE_DEFAULT == 20,
                   "the keyboard starts with the hub's default repeat");
    ps2_command_arg(PS2_KEYBOARD, CMD_SET_TYPEMATIC, TYPEMATIC_500MS_20HZ);
    ps2_command_arg(PS2_KEYBOARD, CMD_SET_LEDS, 0);
    ps2_command(PS2_KEYBOARD, CMD_ENABLE_SCANNING);

    ps2_port_enable(PS2_KEYBOARD, false);  /* ps2_start turns it back on */
    scancode_decoder_reset(&decoder);
    ps2_set_handler(PS2_KEYBOARD, keyboard_byte);
    input_set_led_handler(keyboard_set_leds);
    input_set_repeat_handler(keyboard_set_repeat);
    input_devices_add(INPUT_DEVICE_KEYBOARD);
    return true;
}
