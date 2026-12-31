/*
 * ps2.h - the PS/2 controller (the "8042"): the chip the keyboard and
 * the mouse are plugged into. See ps2.c.
 *
 * Port 1 is the keyboard, port 2 the mouse ("auxiliary device").
 *
 * HOW DRIVERS USE IT
 *   1. ps2_init() once.
 *   2. Each driver sets up its device by POLLING (ps2_command,
 *      ps2_receive) - interrupts are still off for both ports - and
 *      registers a byte handler with ps2_set_handler().
 *   3. ps2_start() turns both ports' interrupts on. From then on, every
 *      byte a device sends reaches its handler, in interrupt context.
 */
#ifndef DRIVERS_PS2_H
#define DRIVERS_PS2_H

#include <stdint.h>
#include <stdbool.h>

#define PS2_KEYBOARD 1
#define PS2_MOUSE    2

/* Replies of PS/2 devices. */
#define PS2_ACK              0xFA   /* "command received"                 */
#define PS2_RESEND           0xFE   /* "say that again"                   */
#define PS2_SELF_TEST_PASSED 0xAA

/* Find and set up the controller, both ports off and quiet. false if
 * there is no working controller. Needs the timer (interrupts on). */
bool ps2_init(void);
bool ps2_port_exists(int port);

/* Turn a port's clock on or off. While off, its device can't send. */
void ps2_port_enable(int port, bool on);

/* ---- polling, for driver initialisation (before ps2_start) --------- */

/* Send a byte to a device. 0 or -ETIMEDOUT. */
int  ps2_send(int port, uint8_t byte);
/* Wait for a byte from the device: the byte (0-255) or -ETIMEDOUT. */
int  ps2_receive(int port, uint32_t timeout_ms);
/* Send a command byte and wait for its ACK, resending when asked to.
 * 0, -EIO (the device refused) or -ETIMEDOUT. */
int  ps2_command(int port, uint8_t byte);
/* A command with one argument byte (e.g. "set sample rate", 100). */
int  ps2_command_arg(int port, uint8_t byte, uint8_t argument);

/* ---- interrupts ---------------------------------------------------- */

/* Who gets the bytes a port's device sends (in interrupt context). */
void ps2_set_handler(int port, void (*handler)(uint8_t byte));

/* Enable the interrupts of every port that has a handler, and its clock. */
void ps2_start(void);

/* Send a byte without waiting for the answer (it will arrive at the
 * handler). Usable in interrupt handlers. false if the controller stayed
 * busy. */
bool ps2_send_async(int port, uint8_t byte);

/* Tests and benchmarks: the controller delivers `byte` as if the device
 * on `port` had sent it (its interrupt included), once the byte before it
 * was read (bytes in a row arrive whole and in order, K435). false:
 * busy/absent. Not with ps2's lock held. */
bool ps2_inject(int port, uint8_t byte);

/* Tests (ps2.c, A STUCK CONTROLLER): replace the I/O port accesses (NULL,
 * NULL: the real ones again), run the interrupt handler once, see whether
 * the controller was declared stuck, and undo that (its interrupts on
 * again). And a port's byte handler, to put it back after a test. */
void ps2_test_use_ports(uint8_t (*in)(uint16_t port), void (*out)(uint16_t port, uint8_t value));
void ps2_test_interrupt(void);
bool ps2_test_stuck(void);
void ps2_test_unstick(void);
/* A STUCK CONTROLLER ... AND ITS RECOVERY (ps2.c, K1072): one look now,
 * as the recovery thread takes after its back-off (true: recovered; a
 * failed look counts against the episode's tries); whether the tries ran
 * out (stuck for good); recoveries since boot. ps2_test_unstick also
 * gives the tries back. */
bool ps2_test_recover_now(void);
/* Sets the episode's tries to `tries` and hands the recovery thread a
 * verdict, so it starts that try's back-off (1 s << tries) while nothing
 * is stuck: a test of a later episode cutting it short. */
void ps2_test_start_back_off(unsigned tries);
bool ps2_recovery_given_up(void);
uint64_t ps2_recoveries(void);
void (*ps2_handler(int port))(uint8_t byte);

#endif
