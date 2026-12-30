/*
 * power.c - see power.h.
 */
#include "shell/power.h"
#include "shell/jobs.h"
#include "fs/storage.h"
#include "drivers/acpi.h"
#include "drivers/platform_reset.h"
#include "block/block.h"
#include "drivers/audio/audio.h"
#include "net/wifi/wifi.h"
#include "drivers/timer.h"
#include "drivers/screen.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/io.h"
#include "sched/thread.h"
#include "abi/syscall.h"
#include "lib/kprintf.h"
#include "lib/errno.h"
#include "lib/klog.h"
#include "lib/string.h"
#include "proc/port.h"
#include "abi/init.h"

/* Set once: a second request while the first is running is refused. */
static bool shutting_down;

/* How long "Shutting down..." or "Restarting..." stays on the screen at
 * least, so people see what the machine is doing. The saving happens
 * inside this time and counts towards it: the wait only adds what is
 * left, after every file is written. 2 s (owner, 30 December 2026: it
 * was 3 s; a setting for it was weighed and left out - not worth a
 * permanent app-interface entry). A shutdown that can't wait - the
 * battery empty, the machine too hot - doesn't hold the screen at all. */
static bool urgent_shutdown;
static uint64_t power_screen_until;

uint32_t power_screen_hold_for(bool urgent)
{
    return urgent ? 0 : POWER_SCREEN_MS;
}

static void hold_power_screen(void)
{
    while (timer_ticks() < power_screen_until)
        thread_sleep_ms(10);
}

/* Say goodbye to the access point (a deauthentication), so the router
 * frees our place at once instead of timing us out minutes later. */
static void wifi_goodbye(void)
{
    struct net_wifi_status s;
    wifi_get_status(&s);
    if (s.state < NET_WIFI_CONNECTING || wifi_disconnect() < 0)
        return;
    uint64_t deadline = timer_deadline_ms(500);
    do {
        thread_sleep_ms(10);
        wifi_get_status(&s);
    } while (s.state >= NET_WIFI_CONNECTING && timer_ticks() < deadline);
}

/* Silence first: a short fade of whatever still plays, then the
 * hardware mute, so the speakers don't pop when the power goes. */
static void audio_silence(void)
{
    if (audio_fade_out(30) >= 0)
        thread_sleep_ms(40);
    audio_set_mute(true);
}

/* A dark screen saying what is happening (the picture the desktop faded
 * to, so the hand-over is seamless). Then the screen goes quiet: the
 * serial log still gets every message. If a program has the screen,
 * this goes to the console's back buffer and appears when the screen
 * comes back. */
static void draw_power_screen(void *context)
{
    const char *text = context;
    if (screen_width() == 0)
        return;
    screen_use_whole_screen();
    screen_set_background(0x000000);
    screen_set_color(0xB0B0B0);
    screen_reset();
    const struct screen_text_style style = { .scale = 2, .color = 0xB0B0B0 };
    int64_t w = (int64_t)screen_text_width(text, 2);
    screen_draw_text(((int64_t)screen_width() - w) / 2,
                     ((int64_t)screen_height() - (int64_t)screen_cell_height() * 2) / 2,
                     text, &style);
    screen_set_quiet(true);
}

/* Ask the programs to stop (SIGTERM: they may save; the stubborn are
 * killed), then write all data, unmount every volume, and tell the
 * disks and the network the power is going. */
static void save_everything(const char *text)
{
    console_draw(draw_power_screen, (void *)text);
    power_screen_until =
        timer_deadline_ms(power_screen_hold_for(__atomic_load_n(&urgent_shutdown, __ATOMIC_ACQUIRE)));
    kprintf("Stopping programs...\n");
    jobs_stop_all();
    audio_silence();
    kprintf("Writing data to the disks...\n");
    int busy = storage_shutdown();
    if (busy > 0)
        kprintf("[warn] %d volume(s) still in use; their data was written anyway\n", busy);
    int clean = block_shutdown_all();
    if (clean > 0)
        kprintf("%d disk(s) told the power is going.\n", clean);
    wifi_goodbye();
    hold_power_screen();
}

/* power_request_clean's words for the shutdown screen (NULL: the usual). */
static const char *screen_text_override;
static bool clean_requested;

_Noreturn void power_off_now(void)
{
    __atomic_store_n(&shutting_down, true, __ATOMIC_RELAXED);
    const char *text = __atomic_load_n(&screen_text_override, __ATOMIC_ACQUIRE);
    save_everything(text != NULL ? text : "Shutting down...");
    if (acpi_can_power_off()) {
        kprintf("Powering off.\n");
        acpi_power_off();
    }
    /* No ACPI (or it didn't work): stop here, the user flips the switch. */
    screen_set_quiet(false);
    kprintf("It is now safe to turn off the computer.\n");
    interrupts_disable();
    for (;;)
        cpu_halt();
}

_Noreturn void power_restart_now(void)
{
    __atomic_store_n(&shutting_down, true, __ATOMIC_RELAXED);
    save_everything("Restarting...");
    kprintf("Restarting...\n");
    /* Every way a PC offers, in one chain shared with the NMI watchdog
     * (drivers/platform_reset.c, K1052). */
    platform_reset_now();
}

static int power_thread(void *argument)
{
    if ((uintptr_t)argument == POWER_RESTART)
        power_restart_now();
    power_off_now();
}

int power_request(unsigned action)
{
    if (action != POWER_OFF && action != POWER_RESTART)
        return -EINVAL;
    if (__atomic_exchange_n(&shutting_down, true, __ATOMIC_ACQ_REL))
        return -EBUSY;
    struct thread *t = thread_create("power", power_thread, (void *)(uintptr_t)action);
    if (t == NULL) {
        __atomic_store_n(&shutting_down, false, __ATOMIC_RELEASE);
        return -ENOMEM;
    }
    thread_detach(t);
    return 0;
}

/* Hand the request to initk's port, as the kernel (sender 0). 0 if it was
 * delivered; -ENOENT: no initk. */
static int ask_init(unsigned action)
{
    struct port *port = port_lookup(INIT_PORT_NAME);
    if (port == NULL)
        return -ENOENT;
    struct init_request request;
    memset(&request, 0, sizeof request);
    request.op = INIT_MSG_POWER;
    request.arg = action;
    int err = port_send(port, &request, sizeof request, 0, NULL, 0);
    kobject_put(&port->object);
    return err;
}

void power_from_console(unsigned action)
{
    int err = ask_init(action);
    if (err == 0) {
        kprintf("initk is stopping the services...\n");
        thread_sleep_ms(POWER_INIT_GRACE_MS);
        klog_fail("Power: initk did not %s within %d s; the kernel does it",
                  action == POWER_RESTART ? "restart" : "switch off",
                  POWER_INIT_GRACE_MS / 1000);
    } else if (err != -ENOENT) {
        klog_warn("Power: can't ask initk (%s); the kernel does it", error_name(err));
    }
    if (action == POWER_RESTART)
        power_restart_now();
    power_off_now();
}

/* power_request_clean's thread: power_from_console's steps, except that
 * the last one goes through power_request, so it never runs a second
 * shutdown beside one that initk (or anyone) already started. */
static int clean_thread(void *argument)
{
    unsigned action = (unsigned)(uintptr_t)argument;
    int err = ask_init(action);
    if (err == 0) {
        thread_sleep_ms(POWER_INIT_GRACE_MS);
        if (__atomic_load_n(&shutting_down, __ATOMIC_ACQUIRE))
            return 0;                           /* initk did it */
        klog_fail("Power: initk did not %s within %d s; the kernel does it",
                  action == POWER_RESTART ? "restart" : "switch off",
                  POWER_INIT_GRACE_MS / 1000);
    } else if (err != -ENOENT) {
        klog_warn("Power: can't ask initk (%s); the kernel does it", error_name(err));
    }
    err = power_request(action);
    if (err != 0 && err != -EBUSY) {
        /* No thread for it: this one does it. */
        if (action == POWER_RESTART)
            power_restart_now();
        power_off_now();
    }
    return 0;
}

int power_request_clean(unsigned action, const char *screen_text, bool urgent)
{
    if (action != POWER_OFF && action != POWER_RESTART)
        return -EINVAL;
    /* Urgent counts even when a shutdown is already on its way (the lid
     * closed, then the battery ran out): the screen isn't held then. Set
     * before the busy check, so the running shutdown sees it in time. */
    if (urgent)
        __atomic_store_n(&urgent_shutdown, true, __ATOMIC_RELEASE);
    if (__atomic_load_n(&shutting_down, __ATOMIC_ACQUIRE) ||
        __atomic_exchange_n(&clean_requested, true, __ATOMIC_ACQ_REL))
        return -EBUSY;
    if (screen_text != NULL && action == POWER_OFF)
        __atomic_store_n(&screen_text_override, screen_text, __ATOMIC_RELEASE);
    struct thread *t = thread_create("power-clean", clean_thread, (void *)(uintptr_t)action);
    if (t == NULL) {
        __atomic_store_n(&clean_requested, false, __ATOMIC_RELEASE);
        return -ENOMEM;
    }
    thread_detach(t);
    return 0;
}

bool power_shutting_down(void)
{
    return __atomic_load_n(&shutting_down, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&clean_requested, __ATOMIC_ACQUIRE);
}
