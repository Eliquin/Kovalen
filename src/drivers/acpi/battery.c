/*
 * battery.c - the power service: reading the batteries, the adapter and
 * the lid, and the kernel's power policy. See battery.h.
 *
 * THREADS AND LOCKS
 *   "acpi power"   the service's thread: every AML evaluation of this file
 *                  happens on it (or in a KTEST's battery_test_refresh),
 *                  under `refresh_lock` (a mutex: AML may sleep)
 *   notify thread  battery_notify / battery_poke / battery_power_button:
 *                  set a bit, wake the thread, nothing else
 *   system calls   battery_read and the SYS_POWER_POLICY operations: only
 *                  `state_lock` (a spinlock), never AML
 * `state_lock` guards `published` (the answer HWINFO_POWER copies), the
 * button, the lid setting and "fired"; it is never held while AML runs
 * or a shutdown starts.
 */
#include "drivers/acpi/battery.h"
#include "drivers/acpi/aml_internal.h"
#include "shell/power.h"
#include "arch/x86_64/cpu_power.h"
#include "session/session.h"
#include "sched/thread.h"
#include "sync/spinlock.h"
#include "sync/mutex.h"
#include "sync/semaphore.h"
#include "drivers/timer.h"
#include "abi/syscall.h"
#include "lib/klog.h"
#include "lib/format.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "drivers/power/power_meter.h"

#define UNKNOWN HWINFO_POWER_UNKNOWN

struct device {
    ACPI_HANDLE handle;
    char        path[40];
};

static bool running;
static struct device batteries[HWINFO_BATTERIES_MAX];
static uint32_t battery_count;
static struct device adapters[2];
static uint32_t adapter_count;
static struct device lid;
static bool lid_present;

/* ---- what the thread keeps (refresh_lock) ---------------------------------- */

static struct mutex refresh_lock = MUTEX_INIT(refresh_lock, "acpi power");
static struct battery_raw raws[HWINFO_BATTERIES_MAX];
static uint64_t info_read_at[HWINFO_BATTERIES_MAX];
static uint64_t status_read_at[HWINFO_BATTERIES_MAX];
static bool ac_online;
static bool lid_open = true;
static bool lid_known;
static uint64_t lid_closed_at;          /* a close waiting for its debounce: 0 none */
static struct battery_policy policy;
static uint64_t next_poll;

/* ---- what anyone may read (state_lock) ---------------------------------------- */

static struct spinlock state_lock = SPINLOCK_INIT("acpi power state");
static struct hwinfo_power published;
static uint32_t button_state;           /* HWINFO_POWER_BUTTON_*                */
static uint64_t button_sequence;
static uint64_t button_asked_at;
static bool button_shown;
static uint32_t lid_action = HWINFO_LID_SHUT_DOWN;
static uint32_t lid_login_uid;           /* the login "Do nothing" is for     */
static bool lid_login_in;               /* ... or nobody logged in (tests)    */
static uint32_t lid_closes;
static bool fired;
static uint32_t fired_reason;
static uint64_t refresh_count, event_count;

/* ---- waking the thread ------------------------------------------------------------- */

#define WANT_INFO   (1u << 0)           /* _BIX again (a Notify 0x81)           */
#define WANT_ALL    (1u << 1)           /* everything else                      */
#define WANT_POKE   (1u << 2)           /* an EC query: everything, rate-limited */

/*
 * An EC query (battery_poke) is not a Notify to one of our devices: the
 * EC raises queries for keys, fans and sensors too, some of them many
 * times a second, and each would read every battery method (each a few
 * EC transactions). So a poke reads at most once per POKE_MIN_MS; pokes
 * in between are merged into one reading at the end of the interval
 * (G6). A Notify to a battery, the adapter or the lid is still read at
 * once.
 */
#define POKE_MIN_MS 1000
static bool poke_pending;               /* refresh_lock                         */
static uint64_t poke_read_at;           /* the last reading a poke asked for    */
static uint32_t wanted;
static struct semaphore wake = SEMAPHORE_INIT(wake, 0, "acpi power");
static bool held;                       /* battery_test_hold                    */

static void (*test_hook)(uint32_t reason);
static uint64_t lid_debounce_ms = LID_DEBOUNCE_MS;
static uint64_t button_ask_ms = BUTTON_ASK_MS;
static uint64_t button_shown_ms = BUTTON_SHOWN_MS;

static void want(uint32_t bits)
{
    __atomic_or_fetch(&wanted, bits, __ATOMIC_ACQ_REL);
    semaphore_up(&wake);
}

bool battery_running(void)
{
    return running;
}

/* ---- shutting down ----------------------------------------------------------------- */

static const char *reason_text(uint32_t reason)
{
    switch (reason) {
    case HWINFO_POWER_REASON_BATTERY: return "the battery is empty";
    case HWINFO_POWER_REASON_LID:     return "the lid was closed";
    case HWINFO_POWER_REASON_BUTTON:  return "the power button was pressed";
    case HWINFO_POWER_REASON_THERMAL: return "a thermal zone reached its critical temperature";
    default:                          return "?";
    }
}

/* Start the clean shutdown, once. Never with state_lock held. */
static void fire(uint32_t reason)
{
    uint64_t flags = spin_lock_irqsave(&state_lock);
    bool first = !fired;
    if (first) {
        fired = true;
        fired_reason = reason;
        published.shutdown_reason = reason;
        published.flags |= HWINFO_POWER_SHUTTING_DOWN;
        published.generation++;
    }
    void (*hook)(uint32_t) = test_hook;
    spin_unlock_irqrestore(&state_lock, flags);
    if (!first)
        return;
    if (hook != NULL) {
        klog_info("ACPI power: %s: a shutdown would start now (test)", reason_text(reason));
        hook(reason);
        return;
    }
    klog_info("ACPI power: %s: shutting down cleanly", reason_text(reason));
    const char *screen = reason == HWINFO_POWER_REASON_BATTERY ? "Battery empty: shutting down..."
                       : reason == HWINFO_POWER_REASON_LID     ? "Lid closed: shutting down..."
                       : reason == HWINFO_POWER_REASON_THERMAL ? "Too hot: shutting down..."
                                                               : NULL;
    int err = power_request_clean(POWER_OFF, screen, battery_shutdown_urgent(reason));
    if (err != 0 && err != -EBUSY)
        klog_warn("ACPI power: the shutdown could not be started (%d)", err);
}

/* An empty battery or a hot machine can't wait for the shutdown screen's
 * least time (shell/power.h): the power goes as soon as all is saved. A
 * closed lid or an unanswered power button holds it as usual. */
bool battery_shutdown_urgent(uint32_t reason)
{
    return reason == HWINFO_POWER_REASON_BATTERY || reason == HWINFO_POWER_REASON_THERMAL;
}

void battery_shutdown_for(uint32_t reason)
{
    fire(reason);
}

/* ---- the lid setting ---------------------------------------------------------------- */

/* The lid action in force (state_lock held): "Do nothing" only for the
 * login in force when it was set (root may set it for that login). */
static uint32_t lid_action_now(void)
{
    if (lid_action == HWINFO_LID_SHUT_DOWN)
        return HWINFO_LID_SHUT_DOWN;
    struct cred who;
    bool logged_in = session_user(NULL, 0, &who);
    bool same = logged_in ? lid_login_in && who.uid == lid_login_uid
                          : !lid_login_in;
    if (!same)
        lid_action = HWINFO_LID_SHUT_DOWN;      /* they left: back to the default */
    return lid_action;
}

int battery_set_lid_action(uint32_t action)
{
    if (action != HWINFO_LID_SHUT_DOWN && action != HWINFO_LID_NOTHING)
        return -EINVAL;
    if (!running)
        return -ENODEV;
    struct cred who = { 0, 0, 0 };
    bool logged_in = session_user(NULL, 0, &who);
    uint64_t flags = spin_lock_irqsave(&state_lock);
    bool changed = lid_action != action;
    lid_action = action;
    lid_login_uid = logged_in ? who.uid : 0;
    lid_login_in = logged_in;
    published.lid_action = action;
    if (changed)
        published.generation++;
    spin_unlock_irqrestore(&state_lock, flags);
    if (changed)
        klog_info("ACPI power: closing the lid now %s", action == HWINFO_LID_NOTHING
                  ? "does nothing (this login)" : "shuts down");
    return 0;
}

/* ---- the power button ----------------------------------------------------------------- */

void battery_power_button(void)
{
    if (power_shutting_down())
        return;
    uint64_t now = timer_uptime_ms();
    uint64_t flags = spin_lock_irqsave(&state_lock);
    bool again = button_state == HWINFO_POWER_BUTTON_ASKING;
    if (!again && !fired) {
        button_state = HWINFO_POWER_BUTTON_ASKING;
        button_asked_at = now;
        button_shown = false;
        button_sequence++;
        published.button = button_state;
        published.button_sequence = button_sequence;
        published.generation++;
    }
    spin_unlock_irqrestore(&state_lock, flags);
    if (again) {
        klog_info("ACPI power: the power button was pressed again");
        fire(HWINFO_POWER_REASON_BUTTON);
        return;
    }
    klog_info("ACPI power: the power button was pressed: asking (%lu s)", button_ask_ms / 1000);
    if (running)
        semaphore_up(&wake);                    /* to time it out */
    else
        fire(HWINFO_POWER_REASON_BUTTON);       /* no thread to wait for an answer */
}

int battery_button_shown(void)
{
    uint64_t flags = spin_lock_irqsave(&state_lock);
    int result = button_state == HWINFO_POWER_BUTTON_ASKING ? 0 : -EALREADY;
    if (result == 0)
        button_shown = true;
    spin_unlock_irqrestore(&state_lock, flags);
    return result;
}

int battery_button_cancel(void)
{
    uint64_t flags = spin_lock_irqsave(&state_lock);
    int result = button_state == HWINFO_POWER_BUTTON_ASKING ? 0 : -EALREADY;
    if (result == 0) {
        button_state = HWINFO_POWER_BUTTON_NONE;
        published.button = button_state;
        published.generation++;
    }
    spin_unlock_irqrestore(&state_lock, flags);
    if (result == 0)
        klog_info("ACPI power: the power button's question was cancelled");
    return result;
}

/* The button's deadline, or 0 (state_lock not held). Fires it when due. */
static uint64_t button_check(uint64_t now)
{
    uint64_t flags = spin_lock_irqsave(&state_lock);
    uint64_t deadline = 0;
    bool due = false;
    if (button_state == HWINFO_POWER_BUTTON_ASKING) {
        deadline = button_asked_at + (button_shown ? button_ask_ms : button_shown_ms);
        due = now >= deadline;
    }
    bool shown = button_shown;
    spin_unlock_irqrestore(&state_lock, flags);
    if (due) {
        klog_info("ACPI power: %s", shown ? "nobody answered the power button's question"
                                          : "no desktop to ask: the power button shuts down");
        fire(HWINFO_POWER_REASON_BUTTON);
        return 0;
    }
    return deadline;
}

/* ---- notifications ---------------------------------------------------------------------- */

bool battery_notify(void *device, uint32_t value)
{
    if (!running || device == NULL)
        return false;
    bool ours = false;
    uint32_t bits = WANT_ALL;
    for (uint32_t i = 0; i < battery_count; i++)
        if (batteries[i].handle == device) {
            ours = true;
            if (value == 0x81 || value == 0x00 || value == 0x01)
                bits |= WANT_INFO;
        }
    for (uint32_t i = 0; i < adapter_count; i++)
        ours |= adapters[i].handle == device;
    ours |= lid_present && lid.handle == device;
    if (ours) {
        __atomic_add_fetch(&event_count, 1, __ATOMIC_RELAXED);
        want(bits);
    }
    return ours;
}

void battery_poke(void)
{
    if (running) {
        __atomic_add_fetch(&event_count, 1, __ATOMIC_RELAXED);
        want(WANT_POKE);
    }
}

/* ---- reading the firmware ------------------------------------------------------------- */

static int eval_method(const struct device *d, const char *method, struct aml_result *out)
{
    char path[64];
    ksnprintf(path, sizeof path, "%s.%s", d->path, method);
    return acpi_aml_evaluate(path, NULL, 0, out);
}

static bool eval_integer(const struct device *d, const char *method, uint64_t *value)
{
    struct aml_result r;
    if (eval_method(d, method, &r) != 0 || r.value.type != AML_INTEGER)
        return false;
    *value = r.value.integer;
    return true;
}

/* aml_result is ~1.7 KiB: one, kept here, not on the stack. Used under
 * refresh_lock only. */
static struct aml_result scratch;

static void read_battery(uint32_t i, uint64_t now, bool info_wanted)
{
    struct battery_raw *raw = &raws[i];
    uint64_t sta = 0x1F;
    struct aml_result *r = &scratch;
    /* No _STA: present (ACPI's rule). A failed one: as before. */
    int err = eval_method(&batteries[i], "_STA", r);
    if (err == 0 && r->value.type == AML_INTEGER)
        sta = r->value.integer;
    else if (err != -ENOENT)
        sta = raw->present ? 0x1F : 0;
    bool present = (sta & 0x10) != 0;
    if (!present) {
        if (raw->present)
            klog_info("ACPI power: %s: no battery in the slot", batteries[i].path);
        memset(raw, 0, sizeof *raw);
        return;
    }
    if (!raw->present) {
        raw->present = true;
        info_wanted = true;                     /* a battery came */
    }
    if (info_wanted || !raw->have_info || now - info_read_at[i] >= BATTERY_INFO_EVERY_MS) {
        bool ok = eval_method(&batteries[i], "_BIX", r) == 0 &&
                  battery_parse_info(r, true, raw);
        if (!ok)
            ok = eval_method(&batteries[i], "_BIF", r) == 0 &&
                 battery_parse_info(r, false, raw);
        if (ok)
            info_read_at[i] = now;
    }
    bool ok = eval_method(&batteries[i], "_BST", r) == 0 && battery_parse_status(r, raw);
    raw->status_failed = !ok;
    if (ok)
        status_read_at[i] = now;
}

static void read_adapter(void)
{
    if (adapter_count == 0) {
        ac_online = false;
        return;
    }
    bool any_answer = false, online = false;
    for (uint32_t i = 0; i < adapter_count; i++) {
        uint64_t v;
        if (eval_integer(&adapters[i], "_PSR", &v)) {
            any_answer = true;
            online |= v != 0;
        }
    }
    if (any_answer && online != ac_online) {
        klog_info("ACPI power: the charger was %s", online ? "plugged in" : "unplugged");
        ac_online = online;
    }
}

/* The lid: a close starts the debounce; an open ends it. */
static void read_lid(uint64_t now)
{
    if (!lid_present)
        return;
    uint64_t v;
    if (!eval_integer(&lid, "_LID", &v))
        return;
    bool open = v != 0;
    if (!lid_known) {
        /* At start: how it is, not a change (a machine started with the
         * lid closed and an external screen keeps running). */
        lid_known = true;
        lid_open = open;
        return;
    }
    if (open == lid_open) {
        if (open)
            lid_closed_at = 0;
        return;
    }
    lid_open = open;
    if (!open) {
        lid_closed_at = now;
        uint64_t flags = spin_lock_irqsave(&state_lock);
        lid_closes++;
        spin_unlock_irqrestore(&state_lock, flags);
        klog_info("ACPI power: the lid was closed");
    } else {
        if (lid_closed_at != 0)
            klog_info("ACPI power: the lid was opened again within %lu ms: nothing done",
                      now - lid_closed_at);
        else
            klog_info("ACPI power: the lid was opened");
        lid_closed_at = 0;
    }
}

/* The lid closed long enough? Returns its deadline, or 0. */
static uint64_t lid_check(uint64_t now)
{
    if (lid_closed_at == 0 || lid_open)
        return 0;
    uint64_t deadline = lid_closed_at + lid_debounce_ms;
    if (now < deadline)
        return deadline;
    lid_closed_at = 0;
    uint64_t flags = spin_lock_irqsave(&state_lock);
    uint32_t action = lid_action_now();
    spin_unlock_irqrestore(&state_lock, flags);
    if (action == HWINFO_LID_NOTHING) {
        klog_info("ACPI power: the lid stays closed; set to do nothing");
        return 0;
    }
    fire(HWINFO_POWER_REASON_LID);
    return 0;
}

/* ---- one pass ------------------------------------------------------------------------------ */

static const char *warning_text(uint32_t w)
{
    switch (w) {
    case HWINFO_POWER_WARN_LOW:      return "battery low";
    case HWINFO_POWER_WARN_VERY_LOW: return "battery very low";
    case HWINFO_POWER_WARN_EMPTY:    return "battery empty";
    default:                         return "none";
    }
}

/* Everything once: read (unless only timers are due), decide, publish.
 * Returns when the thread must look again at the latest. */
static uint64_t refresh(bool read_firmware)
{
    mutex_lock(&refresh_lock);
    uint64_t now = timer_uptime_ms();
    uint32_t bits = __atomic_exchange_n(&wanted, 0, __ATOMIC_ACQ_REL);
    /* An "empty" reading waiting for its confirmation: the second reading
     * is due when the confirmation time is up. */
    uint64_t confirm_ms = policy.confirm_ms ? policy.confirm_ms : BATTERY_CONFIRM_MS;
    bool confirm_due = policy.empty_since != 0 && now >= policy.empty_since + confirm_ms;
    /* Pokes: at most one reading per POKE_MIN_MS (see WANT_POKE). */
    if (bits & WANT_POKE)
        poke_pending = true;
    bool poke_due = poke_pending && (poke_read_at == 0 || now - poke_read_at >= POKE_MIN_MS);
    bool reading = read_firmware || (bits & ~WANT_POKE) != 0 || poke_due || now >= next_poll ||
                   confirm_due;
    if (reading) {                      /* any reading answers the pokes so far */
        poke_pending = false;
        poke_read_at = now;
    }
    if (reading) {
        for (uint32_t i = 0; i < battery_count; i++)
            read_battery(i, now, (bits & WANT_INFO) != 0);
        read_adapter();
        read_lid(now);
        __atomic_add_fetch(&refresh_count, 1, __ATOMIC_RELAXED);
    }

    /* The answer. */
    struct hwinfo_power p;
    memset(&p, 0, sizeof p);
    p.flags = HWINFO_POWER_SERVICE;
    if (adapter_count > 0)
        p.flags |= HWINFO_POWER_AC_PRESENT;
    if (ac_online)
        p.flags |= HWINFO_POWER_AC_ONLINE;
    if (lid_present)
        p.flags |= HWINFO_POWER_LID_PRESENT;
    if (lid_present && lid_open)
        p.flags |= HWINFO_POWER_LID_OPEN;
    p.battery_count = battery_count;
    bool critical = false;
    for (uint32_t i = 0; i < battery_count; i++) {
        struct hwinfo_battery *b = &p.batteries[i];
        battery_compute(&raws[i], ac_online, b);
        strlcpy(b->path, batteries[i].path, sizeof b->path);
        b->updated_ms = status_read_at[i];
        if (b->state == HWINFO_POWER_STATE_DISCHARGING &&
            (b->flags & (HWINFO_BAT_CRITICAL | HWINFO_BAT_BELOW_LOW)))
            critical = true;
    }
    battery_total(&p);
    p.warn_low = BATTERY_WARN_LOW / 10;
    p.warn_very_low = BATTERY_WARN_VERY_LOW / 10;
    p.shutdown_at = BATTERY_SHUTDOWN_AT / 10;

    /* The low-battery policy. */
    struct battery_input in = {
        .known = p.percent != UNKNOWN,
        .percent = p.percent,
        .discharging = p.state == HWINFO_POWER_STATE_DISCHARGING && !ac_online,
        .critical = critical,
    };
    /* The processor's profile: Power saver while on the battery, when the
     * person wants that (arch/x86_64/cpu_power.h). */
    cpu_power_set_on_battery(in.discharging);
    uint64_t confirm_at = 0;
    enum battery_action action = BATTERY_NOTHING;
    if (reading)
        action = battery_policy_step(&policy, &in, now);
    switch (action) {
    case BATTERY_WARN:
        klog_warn("ACPI power: %s (%u.%u %%)", warning_text(policy.warning), p.percent / 10,
                  p.percent % 10);
        break;
    case BATTERY_CANCEL:
        klog_info("ACPI power: on AC: the low-battery warning ends");
        break;
    case BATTERY_CONFIRM: {
        static uint64_t said_for;            /* one line per "empty" spell */
        confirm_at = policy.empty_since + (policy.confirm_ms ? policy.confirm_ms
                                                             : BATTERY_CONFIRM_MS);
        if (said_for != policy.empty_since)
            klog_info("ACPI power: the battery reads empty; checking again");
        said_for = policy.empty_since;
        break;
    }
    default:
        break;
    }

    /* Publish (the policy's parts and the counters too). */
    uint64_t flags = spin_lock_irqsave(&state_lock);
    p.warning = policy.warning;
    p.warning_sequence = policy.sequence;
    p.button = button_state;
    p.button_sequence = button_sequence;
    p.lid_action = lid_action_now();
    p.lid_closes = lid_closes;
    p.shutdown_reason = fired ? fired_reason : HWINFO_POWER_REASON_NONE;
    if (fired)
        p.flags |= HWINFO_POWER_SHUTTING_DOWN;
    p.refreshes = refresh_count;
    p.events = event_count;
    p.generation = published.generation;
    /* A new generation when anything a person could see changed (not the
     * counters or the reading's time). */
    struct hwinfo_power a = published, b = p;
    a.refreshes = b.refreshes = a.events = b.events = 0;
    for (uint32_t i = 0; i < HWINFO_BATTERIES_MAX; i++)
        a.batteries[i].updated_ms = b.batteries[i].updated_ms = 0;
    if (memcmp(&a, &b, sizeof a) != 0)
        p.generation++;
    published = p;
    spin_unlock_irqrestore(&state_lock, flags);

    if (action == BATTERY_SHUT_DOWN) {
        klog_warn("ACPI power: the battery is empty (%s): shutting down",
                  in.critical ? "the firmware says critical" : "2 %");
        fire(HWINFO_POWER_REASON_BATTERY);
    }

    /* When to look again. */
    if (reading) {
        uint64_t every = in.discharging ? BATTERY_POLL_DISCHARGING_MS : BATTERY_POLL_OTHER_MS;
        if (in.discharging && in.known && p.percent <= BATTERY_WARN_VERY_LOW + 20)
            every = 10000;                       /* near the end: closer */
        next_poll = now + every;
        power_meter_battery(&p, (uint32_t)every);    /* the power kit's meter */
    }
    uint64_t next = next_poll;
    if (poke_pending && poke_read_at + POKE_MIN_MS < next)
        next = poke_read_at + POKE_MIN_MS;
    uint64_t lid_at = lid_check(now);
    if (lid_at != 0 && lid_at < next)
        next = lid_at;
    if (confirm_at != 0 && confirm_at < next)
        next = confirm_at;
    mutex_unlock(&refresh_lock);
    uint64_t button_at = button_check(timer_uptime_ms());
    if (button_at != 0 && button_at < next)
        next = button_at;
    return next;
}

static int power_thread(void *argument)
{
    (void)argument;
    for (;;) {
        if (__atomic_load_n(&held, __ATOMIC_ACQUIRE)) {
            semaphore_down_timeout(&wake, 1000);
            button_check(timer_uptime_ms());
            continue;
        }
        uint64_t next = refresh(false);
        uint64_t now = timer_uptime_ms();
        if (next > now)
            semaphore_down_timeout(&wake, next - now);
        while (semaphore_trydown(&wake))
            ;
    }
    return 0;
}

/* ---- finding the devices ----------------------------------------------------------------- */

struct found {
    struct device *list;
    uint32_t *count;
    uint32_t max;
};

static ACPI_STATUS found_device(ACPI_HANDLE handle, UINT32 level, void *context, void **ret)
{
    (void)level;
    (void)ret;
    struct found *f = context;
    if (*f->count >= f->max)
        return AE_OK;
    struct device *d = &f->list[(*f->count)++];
    d->handle = handle;
    aml_node_path(handle, d->path, sizeof d->path);
    return AE_OK;
}

void battery_start(void)
{
    if (!acpi_aml_running() || running)
        return;
    struct found f = { batteries, &battery_count, HWINFO_BATTERIES_MAX };
    AcpiGetDevices("PNP0C0A", found_device, &f, NULL);
    f = (struct found){ adapters, &adapter_count, 2 };
    AcpiGetDevices("ACPI0003", found_device, &f, NULL);
    uint32_t lids = 0;
    f = (struct found){ &lid, &lids, 1 };
    AcpiGetDevices("PNP0C0D", found_device, &f, NULL);
    lid_present = lids > 0;
    running = true;
    published.flags = HWINFO_POWER_SERVICE;
    /* Read once now, so the first answer (and the boot log) has them. */
    refresh(true);
    struct thread *t = thread_create("acpi power", power_thread, NULL);
    if (t == NULL) {
        klog_warn("ACPI power: no thread: battery, lid and charger are read only at boot");
    } else {
        thread_detach(t);
    }
    struct hwinfo_power p;
    battery_read(&p, true);
    if (battery_count == 0 && adapter_count == 0 && !lid_present) {
        klog_detail("ACPI power: no battery, AC adapter or lid");
        return;
    }
    klog_ok("ACPI power: %u batter%s, %u AC adapter%s%s", battery_count,
            battery_count == 1 ? "y" : "ies", adapter_count, adapter_count == 1 ? "" : "s",
            lid_present ? ", a lid" : "");
    for (uint32_t i = 0; i < battery_count; i++) {
        const struct hwinfo_battery *b = &p.batteries[i];
        if (!(b->flags & HWINFO_BAT_PRESENT)) {
            klog_detail("%s: no battery in the slot", b->path);
            continue;
        }
        if (b->percent != UNKNOWN)
            klog_detail("%s: %u.%u %%, %s%s", b->path, b->percent / 10, b->percent % 10,
                        battery_state_name(b->state),
                        (b->flags & HWINFO_BAT_BIX) ? "" : " (_BIF)");
        else
            klog_detail("%s: charge unknown, %s", b->path, battery_state_name(b->state));
    }
    if (adapter_count > 0)
        klog_detail("Charger %s", ac_online ? "plugged in" : "unplugged");
    if (lid_present)
        klog_detail("Lid %s", lid_open ? "open" : "closed");
}

/* ---- the answer ---------------------------------------------------------------------------- */

void battery_read(struct hwinfo_power *out, bool root)
{
    uint64_t now = timer_uptime_ms();
    uint64_t flags = spin_lock_irqsave(&state_lock);
    *out = published;
    out->lid_action = running ? lid_action_now() : HWINFO_LID_SHUT_DOWN;
    if (button_state == HWINFO_POWER_BUTTON_ASKING) {
        uint64_t end = button_asked_at + button_ask_ms;
        out->button_seconds = now >= end ? 0 : (uint32_t)((end - now + 999) / 1000);
    }
    spin_unlock_irqrestore(&state_lock, flags);
    if (!running)
        memset(out, 0, sizeof *out);
    if (!root) {
        bool masked = false;
        for (uint32_t i = 0; i < HWINFO_BATTERIES_MAX; i++) {
            masked |= out->batteries[i].serial[0] != '\0';
            memset(out->batteries[i].serial, 0, sizeof out->batteries[i].serial);
        }
        if (masked)
            out->h.flags |= HWINFO_FLAG_MASKED;
    }
}

const char *battery_state_name(uint32_t state)
{
    switch (state) {
    case HWINFO_POWER_STATE_DISCHARGING: return "discharging";
    case HWINFO_POWER_STATE_CHARGING:    return "charging";
    case HWINFO_POWER_STATE_FULL:        return "full";
    case HWINFO_POWER_STATE_IDLE:        return "plugged in, not charging";
    default:                             return "no battery";
    }
}

/* ---- for the KTESTs ------------------------------------------------------------------------- */

void battery_test_hook(void (*hook)(uint32_t reason))
{
    uint64_t flags = spin_lock_irqsave(&state_lock);
    test_hook = hook;
    fired = false;
    fired_reason = HWINFO_POWER_REASON_NONE;
    spin_unlock_irqrestore(&state_lock, flags);
}

void battery_test_hold(bool hold)
{
    if (hold) {
        __atomic_store_n(&held, true, __ATOMIC_RELEASE);
        /* Wait for a pass that is running now to end. */
        mutex_lock(&refresh_lock);
        mutex_unlock(&refresh_lock);
    } else {
        __atomic_store_n(&held, false, __ATOMIC_RELEASE);
        want(WANT_ALL | WANT_INFO);
    }
}

void battery_test_refresh(void)
{
    if (!running)
        return;
    __atomic_or_fetch(&wanted, WANT_ALL | WANT_INFO, __ATOMIC_ACQ_REL);
    refresh(true);
}

void battery_test_reset(void)
{
    mutex_lock(&refresh_lock);
    memset(&policy, 0, sizeof policy);
    lid_closed_at = 0;
    lid_known = false;
    lid_open = true;
    mutex_unlock(&refresh_lock);
    uint64_t flags = spin_lock_irqsave(&state_lock);
    button_state = HWINFO_POWER_BUTTON_NONE;
    lid_action = HWINFO_LID_SHUT_DOWN;
    fired = false;
    fired_reason = HWINFO_POWER_REASON_NONE;
    published.flags &= ~HWINFO_POWER_SHUTTING_DOWN;
    published.generation++;
    spin_unlock_irqrestore(&state_lock, flags);
}

void battery_test_times(uint64_t lid_ms, uint64_t button_ms, uint64_t shown_ms,
                        uint64_t confirm_ms)
{
    lid_debounce_ms = lid_ms ? lid_ms : LID_DEBOUNCE_MS;
    button_ask_ms = button_ms ? button_ms : BUTTON_ASK_MS;
    button_shown_ms = shown_ms ? shown_ms : BUTTON_SHOWN_MS;
    mutex_lock(&refresh_lock);
    policy.confirm_ms = confirm_ms;
    mutex_unlock(&refresh_lock);
}
