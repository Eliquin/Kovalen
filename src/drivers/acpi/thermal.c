/*
 * thermal.c - the firmware's temperature sensors, the device list and the
 * backlight's levels, read on a thread of their own. See thermal.h.
 *
 * THREADS AND LOCKS
 *   "acpi thermal"  every AML evaluation of this file happens on it (or in
 *                   a KTEST's thermal_test_refresh, or once at boot in
 *                   thermal_start), under `read_lock` (a mutex: AML may
 *                   sleep)
 *   system calls    thermal_read / thermal_firmware_read: only
 *                   `state_lock` (a spinlock), never AML
 * `state_lock` guards what is published; it is never held while AML runs.
 * Only methods of aml.c's read-only list are evaluated (acpi_aml_eval_safe:
 * _TMP _CRT _STR _BCL _BQC, and _STA through the device walk).
 */
#include "drivers/acpi/thermal.h"
#include "drivers/acpi/aml_internal.h"
#include "drivers/acpi/battery.h"
#include "sched/thread.h"
#include "sync/spinlock.h"
#include "sync/mutex.h"
#include "sync/semaphore.h"
#include "drivers/timer.h"
#include "lib/klog.h"
#include "lib/format.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "accommon.h"
#include "acnamesp.h"

_Static_assert(HWINFO_FW_EVENT_NOTIFY == AML_EVENT_NOTIFY &&
               HWINFO_FW_EVENT_BUTTON == AML_EVENT_POWER_BUTTON &&
               HWINFO_FW_EVENT_GPE_OFF == AML_EVENT_GPE_OFF &&
               HWINFO_FW_EVENT_EC_QUERY == AML_EVENT_EC_QUERY,
               "HWINFO_FW_EVENT_* are aml.h's event kinds");
_Static_assert(HWINFO_AML_RUNNING == AML_RUNNING && HWINFO_AML_FAILED == AML_FAILED &&
               HWINFO_AML_OFF == AML_OFF && HWINFO_AML_NO_TABLES == AML_NO_TABLES,
               "HWINFO_AML_* are aml.h's states");
_Static_assert(HWINFO_FW_EVENTS_MAX == AML_EVENTS_KEPT, "every kept event fits");

#define PATH_MAX_AML 160

/* The DPTF sensor's _HID on each platform (Linux's int3403_thermal). */
static const char *const sensor_hids[] = {
    "INT3403", "INTC1043", "INTC1046", "INTC1062", "INTC10A1",
};

struct sensor_dev {
    char     path[PATH_MAX_AML];        /* full, for evaluating               */
    uint32_t fails_in_row;
    uint64_t next_try;                  /* uptime: not before (0: now)        */
    uint32_t hot_dk;                    /* a zone's _HOT; 0 none              */
    uint32_t critical_readings;         /* good readings at or above _CRT, in a row */
};

/*
 * CRITICAL AND HOT (ACPI 6.5 section 11.4.4 _CRT, 11.4.6 _HOT; G6).
 * At _CRT "OSPM must perform an emergency shutdown": a zone that reads at
 * or above its _CRT CRITICAL_READINGS times in a row (2 polls, about 2 s
 * apart - one bad reading must not switch a laptop off) starts the clean
 * shutdown through the power service (battery_shutdown_for, reason
 * THERMAL: the programs are asked to save, as for a low battery). At
 * _HOT the firmware asks for S4 (hibernation), which Kovalen does not
 * do: the zone is flagged HOT and one warning is logged per crossing.
 * Only readings that are temperatures count (thermal_value_ok: at most
 * 125 C), so a _CRT above 125 C is never reached by a believed reading.
 */
#define CRITICAL_READINGS 2
static bool shutdown_due;               /* read_lock: start it after the pass */

static bool running;

/* ---- what the thread keeps (read_lock) ---------------------------------------- */

static struct mutex read_lock = MUTEX_INIT(read_lock, "acpi thermal");
static struct sensor_dev devs[HWINFO_THERMAL_MAX];
static struct hwinfo_thermal_sensor work[HWINFO_THERMAL_MAX];
static uint32_t dev_count;
static bool truncated;
static uint64_t pass_count;
static char backlight_full_path[PATH_MAX_AML];  /* the display; "" none        */
static bool backlight_has_bqc;
static uint64_t bqc_read_at, devices_read_at;
/* When the level in fw.backlight_current was read (_BQC, or a _BCM that
 * took): its age is HWINFO_FIRMWARE's backlight_age_ms (state_lock). */
static uint64_t bqc_good_at;
static struct aml_result scratch;
static uint64_t levels_scratch[256];

/* ---- what anyone may read (state_lock) ---------------------------------------- */

static struct spinlock state_lock = SPINLOCK_INIT("acpi thermal state");
static struct hwinfo_thermal published;
/* The parts of HWINFO_FIRMWARE that need AML: the device list, the
 * backlight. The rest is read when asked (counts and events: copies). */
static struct {
    uint32_t flags, device_count;
    struct hwinfo_fw_device devices[HWINFO_FW_DEVICES_MAX];
    uint32_t backlight_flags, backlight_count, backlight_ac, backlight_battery;
    uint32_t backlight_min, backlight_max, backlight_current;
    char     backlight_path[48];
    uint16_t backlight_levels[HWINFO_BACKLIGHT_LEVELS_MAX];
} fw;

static struct semaphore wake = SEMAPHORE_INIT(wake, 0, "acpi thermal");
static bool held;

bool thermal_running(void)
{
    return running;
}

/* ---- pure helpers ------------------------------------------------------------------- */

bool thermal_value_ok(uint64_t decikelvin)
{
    return decikelvin >= HWINFO_THERMAL_MIN_DK && decikelvin <= HWINFO_THERMAL_MAX_DK;
}

bool thermal_name_from_str(const uint8_t *bytes, size_t length, bool is_string, char *out,
                           size_t size)
{
    if (size == 0)
        return false;
    size_t n = 0;
    /* A Unicode buffer is UTF-16LE (ACPI 6.5, 6.1.10): keep the ASCII
     * ones, '?' for the rest. A string is bytes. Both end at a 0. */
    size_t step = is_string ? 1 : 2;
    for (size_t i = 0; i + step <= length && n + 1 < size; i += step) {
        uint16_t c = is_string ? bytes[i] : (uint16_t)(bytes[i] | (bytes[i + 1] << 8));
        if (c == 0)
            break;
        out[n++] = c >= 0x20 && c < 0x7F ? (char)c : '?';
    }
    while (n > 0 && out[n - 1] == ' ')
        n--;
    size_t start = 0;
    while (start < n && out[start] == ' ')
        start++;
    if (start > 0)
        memmove(out, out + start, n - start);
    n -= start;
    out[n] = '\0';
    return n > 0;
}

/* ---- reading -------------------------------------------------------------------------- */

static bool child_exists(const char *path, const char *name)
{
    char full[PATH_MAX_AML + 8];
    ksnprintf(full, sizeof full, "%s.%s", path, name);
    ACPI_HANDLE h;
    return ACPI_SUCCESS(AcpiGetHandle(NULL, full, &h));
}

static int eval_child(const char *path, const char *name, struct aml_result *r)
{
    char full[PATH_MAX_AML + 8];
    ksnprintf(full, sizeof full, "%s.%s", path, name);
    return acpi_aml_eval_safe(full, r);
}

/* The name: _STR if it has one (read_lock held). */
static void read_name(struct hwinfo_thermal_sensor *s, const char *path, uint32_t number)
{
    if (child_exists(path, "_STR") && eval_child(path, "_STR", &scratch) == 0) {
        const struct aml_element *v = &scratch.value;
        bool ok = false;
        if (v->type == AML_STRING)
            ok = thermal_name_from_str((const uint8_t *)v->string, sizeof v->string, true,
                                       s->name, sizeof s->name);
        else if (v->type == AML_BUFFER)
            ok = thermal_name_from_str(scratch.buffer,
                                       v->length < sizeof scratch.buffer ? v->length
                                                                         : sizeof scratch.buffer,
                                       false, s->name, sizeof s->name);
        if (ok) {
            s->flags |= HWINFO_THERMAL_NAMED;
            return;
        }
    }
    if (s->kind == HWINFO_THERMAL_ZONE) {
        /* "Zone TZ00": the last name in its path. */
        const char *last = strrchr(path, '.');
        last = last != NULL ? last + 1 : (path[0] == '\\' ? path + 1 : path);
        ksnprintf(s->name, sizeof s->name, "Zone %s", last);
    } else {
        ksnprintf(s->name, sizeof s->name, "Sensor %u", number);
    }
}

static void add_sensor(ACPI_HANDLE handle, uint32_t kind, uint32_t number)
{
    if (dev_count >= HWINFO_THERMAL_MAX) {
        truncated = true;
        return;
    }
    struct sensor_dev *d = &devs[dev_count];
    struct hwinfo_thermal_sensor *s = &work[dev_count];
    memset(d, 0, sizeof *d);
    memset(s, 0, sizeof *s);
    aml_node_path(handle, d->path, sizeof d->path);
    for (uint32_t i = 0; i < dev_count; i++)        /* a _CID and a _HID: once */
        if (strcmp(devs[i].path, d->path) == 0)
            return;
    strlcpy(s->path, d->path, sizeof s->path);
    s->kind = kind;
    if (!child_exists(d->path, "_TMP"))
        s->flags |= HWINFO_THERMAL_NO_TMP;
    read_name(s, d->path, number);
    if (kind == HWINFO_THERMAL_ZONE && child_exists(d->path, "_CRT") &&
        eval_child(d->path, "_CRT", &scratch) == 0 && scratch.value.type == AML_INTEGER &&
        scratch.value.integer > 2732 && scratch.value.integer <= 4732) {
        s->critical_dk = (uint32_t)scratch.value.integer;
        s->flags |= HWINFO_THERMAL_HAS_CRT;
    }
    if (kind == HWINFO_THERMAL_ZONE && child_exists(d->path, "_HOT") &&
        eval_child(d->path, "_HOT", &scratch) == 0 && scratch.value.type == AML_INTEGER &&
        scratch.value.integer > 2732 && scratch.value.integer <= 4732)
        d->hot_dk = (uint32_t)scratch.value.integer;
    dev_count++;
}

static ACPI_STATUS zone_found(ACPI_HANDLE handle, UINT32 level, void *context, void **ret)
{
    (void)level;
    (void)ret;
    uint32_t *zones = context;
    add_sensor(handle, HWINFO_THERMAL_ZONE, ++*zones);
    return AE_OK;
}

static ACPI_STATUS dptf_found(ACPI_HANDLE handle, UINT32 level, void *context, void **ret)
{
    (void)level;
    (void)ret;
    uint32_t *sensors = context;
    uint32_t before = dev_count;
    add_sensor(handle, HWINFO_THERMAL_INT3403, *sensors + 1);
    if (dev_count > before)
        ++*sensors;
    return AE_OK;
}

/* A good reading of a zone against its _HOT and _CRT (read_lock held). */
static void check_trip_points(struct sensor_dev *d, struct hwinfo_thermal_sensor *s, uint32_t v)
{
    if (d->hot_dk != 0) {
        bool hot = v >= d->hot_dk;
        if (hot && !(s->flags & HWINFO_THERMAL_HOT))
            klog_warn("ACPI thermal: %s at %u.%u C, at or above its _HOT (%u.%u C): the "
                      "firmware asks to hibernate, which Kovalen can't; at _CRT it shuts down",
                      s->path, (v - 2732) / 10, (v - 2732) % 10, (d->hot_dk - 2732) / 10,
                      (d->hot_dk - 2732) % 10);
        else if (!hot && (s->flags & HWINFO_THERMAL_HOT))
            klog_info("ACPI thermal: %s is below its _HOT again", s->path);
        s->flags = hot ? s->flags | HWINFO_THERMAL_HOT : s->flags & ~HWINFO_THERMAL_HOT;
    }
    if (!(s->flags & HWINFO_THERMAL_HAS_CRT) || s->critical_dk == 0)
        return;
    if (v < s->critical_dk) {
        if (d->critical_readings > 0)
            klog_info("ACPI thermal: %s is below its _CRT again", s->path);
        d->critical_readings = 0;
        s->flags &= ~HWINFO_THERMAL_CRITICAL;
        return;
    }
    s->flags |= HWINFO_THERMAL_CRITICAL;
    if (++d->critical_readings == 1)
        klog_warn("ACPI thermal: %s at %u.%u C, at or above its _CRT (%u.%u C): a clean "
                  "shutdown if the next reading says so too", s->path, (v - 2732) / 10,
                  (v - 2732) % 10, (s->critical_dk - 2732) / 10, (s->critical_dk - 2732) % 10);
    if (d->critical_readings == CRITICAL_READINGS)
        shutdown_due = true;
}

/* One sensor's _TMP (read_lock held). */
static void read_sensor(uint32_t i, uint64_t now, bool force)
{
    struct sensor_dev *d = &devs[i];
    struct hwinfo_thermal_sensor *s = &work[i];
    if (s->flags & HWINFO_THERMAL_NO_TMP)
        return;
    if (!force && d->next_try != 0 && now < d->next_try)
        return;
    int rc = eval_child(d->path, "_TMP", &scratch);
    if (rc == -ENOENT) {
        s->flags = (s->flags & ~(HWINFO_THERMAL_VALID | HWINFO_THERMAL_FAILED |
                                 HWINFO_THERMAL_BAD_VALUE)) | HWINFO_THERMAL_NO_TMP;
        return;
    }
    if (rc != 0 || scratch.value.type != AML_INTEGER) {
        s->flags = (s->flags & ~(HWINFO_THERMAL_VALID | HWINFO_THERMAL_BAD_VALUE)) |
                   HWINFO_THERMAL_FAILED;
        s->failures++;
        if (d->fails_in_row < 16)
            d->fails_in_row++;
        uint64_t delay = (uint64_t)HWINFO_THERMAL_POLL_MS << d->fails_in_row;
        d->next_try = now + (delay > THERMAL_RETRY_MAX_MS ? THERMAL_RETRY_MAX_MS : delay);
        return;
    }
    d->fails_in_row = 0;
    d->next_try = 0;
    uint64_t v = scratch.value.integer;
    s->raw = (uint32_t)v;
    if (!thermal_value_ok(v)) {
        s->flags = (s->flags & ~(HWINFO_THERMAL_VALID | HWINFO_THERMAL_FAILED)) |
                   HWINFO_THERMAL_BAD_VALUE;
        return;
    }
    s->flags = (s->flags & ~(HWINFO_THERMAL_FAILED | HWINFO_THERMAL_BAD_VALUE)) |
               HWINFO_THERMAL_VALID;
    s->current_dk = (uint32_t)v;
    if (s->min_dk == 0 || v < s->min_dk)
        s->min_dk = (uint32_t)v;
    if (v > s->max_dk)
        s->max_dk = (uint32_t)v;
    s->reads++;
    s->updated_ms = now;
    check_trip_points(d, s, (uint32_t)v);
}

/* The device list, as `acpi devices` (it runs _STA). */
struct device_list {
    uint32_t count;
    bool truncated;
    struct hwinfo_fw_device devices[HWINFO_FW_DEVICES_MAX];
};
static struct device_list device_scratch;

static void device_found(const char *what, const char *path, void *context)
{
    struct device_list *l = context;
    if (l->count >= HWINFO_FW_DEVICES_MAX) {
        l->truncated = true;
        return;
    }
    struct hwinfo_fw_device *d = &l->devices[l->count++];
    strlcpy(d->kind, what, sizeof d->kind);
    strlcpy(d->path, path, sizeof d->path);
}

static void read_devices(void)
{
    memset(&device_scratch, 0, sizeof device_scratch);
    if (acpi_aml_devices_each(device_found, &device_scratch) < 0)
        return;
    uint64_t flags = spin_lock_irqsave(&state_lock);
    fw.flags = HWINFO_FW_DEVICES_READ |
               (device_scratch.truncated ? HWINFO_FW_DEVICES_TRUNCATED : 0);
    fw.device_count = device_scratch.count;
    memcpy(fw.devices, device_scratch.devices, sizeof fw.devices);
    spin_unlock_irqrestore(&state_lock, flags);
}

/* The first display with a _BCL (read_lock held, at start). */
static ACPI_STATUS bcl_found(ACPI_HANDLE handle, UINT32 level, void *context, void **ret)
{
    (void)level;
    (void)context;
    ACPI_NAMESPACE_NODE *node = AcpiNsValidateHandle(handle);
    ACPI_HANDLE parent;
    if (node == NULL || !ACPI_COMPARE_NAMESEG(node->Name.Ascii, "_BCL") ||
        ACPI_FAILURE(AcpiGetParent(handle, &parent)))
        return AE_OK;
    aml_node_path(parent, backlight_full_path, sizeof backlight_full_path);
    *ret = parent;
    return AE_CTRL_TERMINATE;
}

static void read_backlight_levels(void)
{
    void *found = NULL;
    AcpiWalkNamespace(ACPI_TYPE_METHOD, ACPI_ROOT_OBJECT, ACPI_UINT32_MAX, bcl_found, NULL,
                      NULL, &found);
    if (found == NULL || backlight_full_path[0] == '\0')
        return;
    backlight_has_bqc = child_exists(backlight_full_path, "_BQC");
    uint32_t total = 0;
    char full[PATH_MAX_AML + 8];
    ksnprintf(full, sizeof full, "%s._BCL", backlight_full_path);
    int rc = acpi_aml_eval_safe_integers(full, levels_scratch,
                                         sizeof levels_scratch / sizeof levels_scratch[0],
                                         &total);
    uint64_t flags = spin_lock_irqsave(&state_lock);
    fw.backlight_flags = HWINFO_BACKLIGHT_PRESENT;
    strlcpy(fw.backlight_path, backlight_full_path, sizeof fw.backlight_path);
    if (rc == 0 && total >= 3) {
        fw.backlight_flags |= HWINFO_BACKLIGHT_LEVELS;
        fw.backlight_ac = (uint32_t)levels_scratch[0];
        fw.backlight_battery = (uint32_t)levels_scratch[1];
        fw.backlight_count = total - 2;
        uint32_t have = total < 256 ? total : 256;
        uint32_t lo = 0xFFFFFFFFu, hi = 0;
        for (uint32_t i = 2; i < have; i++) {
            uint32_t v = (uint32_t)levels_scratch[i];
            lo = v < lo ? v : lo;
            hi = v > hi ? v : hi;
            if (i - 2 < HWINFO_BACKLIGHT_LEVELS_MAX)
                fw.backlight_levels[i - 2] = v > 0xFFFF ? 0xFFFF : (uint16_t)v;
        }
        fw.backlight_min = lo;
        fw.backlight_max = hi;
        if (total - 2 > HWINFO_BACKLIGHT_LEVELS_MAX)
            fw.backlight_flags |= HWINFO_BACKLIGHT_TRUNCATED;
    }
    spin_unlock_irqrestore(&state_lock, flags);
}

static void read_backlight_now(uint64_t now)
{
    if (!backlight_has_bqc)
        return;
    bqc_read_at = now;
    int rc = eval_child(backlight_full_path, "_BQC", &scratch);
    bool ok = rc == 0 && scratch.value.type == AML_INTEGER;
    if (rc == -EIO)
        backlight_has_bqc = false;      /* it fails: once in the log is enough */
    /*
     * K653: ACPICA short of memory for a moment (-ENOMEM: a test, or a
     * program, holding nearly all of it) says nothing about the firmware's
     * level. It used to come back as -EIO, which gave _BQC up until the
     * next boot (backlight_has_bqc false): "not reported by the firmware"
     * from then on (once in a full test run, after the page-cache test
     * took every page). Now the last good level stays,
     * and its age (backlight_age_ms) says how old it is; the next pass
     * reads again. A real failure (-EIO), a missing method or an answer
     * that is no number still clears it.
     */
    if (rc == -ENOMEM)
        return;
    uint64_t flags = spin_lock_irqsave(&state_lock);
    if (ok) {
        fw.backlight_flags |= HWINFO_BACKLIGHT_CURRENT;
        fw.backlight_current = (uint32_t)scratch.value.integer;
        bqc_good_at = now;
    } else {
        fw.backlight_flags &= ~HWINFO_BACKLIGHT_CURRENT;
    }
    spin_unlock_irqrestore(&state_lock, flags);
}

/* ---- the backlight's level, set through the firmware (_BCM) ----------------------- */

static bool bcm_usable;                 /* _BCM there and the levels read       */
static bool bcm_failed;                 /* it did not take: the caller dims     */
static int32_t bcm_pending = -1;        /* the level to set, -1 none (atomic)   */

uint32_t thermal_bcl_level_for(const uint16_t *levels, uint32_t count, uint32_t percent)
{
    if (count == 0)
        return 0;
    if (percent > 100)
        percent = 100;
    uint32_t hi = 0;
    for (uint32_t i = 0; i < count; i++)
        hi = levels[i] > hi ? levels[i] : hi;
    /* ACPI says the levels are percentages (6.5 B.6.2), but firmware that
     * lists its hardware's own steps (0-255, 0-1023...) is common: above
     * 100, `percent` is taken as a share of the highest level instead. */
    uint32_t target = hi > 100 ? (uint32_t)((uint64_t)percent * hi / 100) : percent;
    uint32_t best = hi, best_distance = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t v = levels[i];
        if (v == 0 && hi > 0)
            continue;                   /* never 0 when a level above it exists */
        uint32_t distance = v > target ? v - target : target - v;
        if (distance < best_distance) {
            best = v;
            best_distance = distance;
        }
    }
    return best;
}

/* The firmware's level for `percent` (state_lock held): the nearest of its
 * list, never 0 when there is a level above it - the screen stays lit. */
static uint32_t bcm_level_for(uint32_t percent)
{
    uint32_t count = fw.backlight_count < HWINFO_BACKLIGHT_LEVELS_MAX ?
                     fw.backlight_count : HWINFO_BACKLIGHT_LEVELS_MAX;
    return thermal_bcl_level_for(fw.backlight_levels, count, percent);
}

bool thermal_backlight_settable(void)
{
    return running && bcm_usable && !__atomic_load_n(&bcm_failed, __ATOMIC_ACQUIRE);
}

int thermal_backlight_set(uint32_t percent)
{
    if (percent > 100)
        return -EINVAL;
    if (!thermal_backlight_settable())
        return -ENODEV;
    uint64_t flags = spin_lock_irqsave(&state_lock);
    uint32_t level = bcm_level_for(percent);
    spin_unlock_irqrestore(&state_lock, flags);
    __atomic_store_n(&bcm_pending, (int32_t)level, __ATOMIC_RELEASE);
    semaphore_up(&wake);                /* AML runs on the thread, never here */
    return 0;
}

/* The thread: the last level asked for, then _BQC to see that it took. */
static void set_backlight_pending(void)
{
    int32_t level = __atomic_exchange_n(&bcm_pending, -1, __ATOMIC_ACQ_REL);
    if (level < 0)
        return;
    char full[PATH_MAX_AML + 8];
    ksnprintf(full, sizeof full, "%s._BCM", backlight_full_path);
    uint64_t argument = (uint64_t)level;
    int rc = acpi_aml_evaluate(full, &argument, 1, &scratch);
    if (rc == -ENOMEM) {
        /* ACPICA short of memory for a moment says nothing about _BCM
         * (K653 review): no giving up on the firmware's way. The level
         * goes back to be tried again on the next pass - unless a newer
         * one was asked for meanwhile, which wins. */
        int32_t none = -1;
        __atomic_compare_exchange_n(&bcm_pending, &none, level, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE);
        return;
    }
    bool took = rc == 0;
    if (took && backlight_has_bqc && eval_child(backlight_full_path, "_BQC", &scratch) == 0 &&
        scratch.value.type == AML_INTEGER && scratch.value.integer != (uint64_t)level)
        took = false;
    if (!took) {
        __atomic_store_n(&bcm_failed, true, __ATOMIC_RELEASE);
        klog_warn("Backlight: the firmware's _BCM(%d) did not take (%d): brightness in software",
                  (int)level, rc);
        return;
    }
    uint64_t flags = spin_lock_irqsave(&state_lock);
    fw.backlight_flags |= HWINFO_BACKLIGHT_CURRENT;
    fw.backlight_current = (uint32_t)level;
    bqc_good_at = timer_uptime_ms();
    spin_unlock_irqrestore(&state_lock, flags);
}

/* Everything that is due: the sensors, the backlight's level, the device
 * list; then publish. */
static void pass(bool force)
{
    mutex_lock(&read_lock);
    uint64_t now = timer_uptime_ms();
    for (uint32_t i = 0; i < dev_count; i++)
        read_sensor(i, now, force);
    if (force || bqc_read_at == 0 || now - bqc_read_at >= THERMAL_BQC_EVERY_MS)
        read_backlight_now(now);
    if (devices_read_at == 0 || now - devices_read_at >= THERMAL_DEVICES_EVERY_MS) {
        devices_read_at = now ? now : 1;
        read_devices();
    }
    pass_count++;
    uint64_t flags = spin_lock_irqsave(&state_lock);
    bool changed = published.count != dev_count;
    for (uint32_t i = 0; !changed && i < dev_count; i++) {
        const struct hwinfo_thermal_sensor *a = &published.sensors[i], *b = &work[i];
        changed = a->flags != b->flags || a->current_dk != b->current_dk ||
                  a->min_dk != b->min_dk || a->max_dk != b->max_dk ||
                  a->failures != b->failures;
    }
    published.flags = HWINFO_THERMAL_SERVICE | (truncated ? HWINFO_THERMAL_TRUNCATED : 0);
    published.count = dev_count;
    published.poll_ms = HWINFO_THERMAL_POLL_MS;
    published.passes = pass_count;
    memcpy(published.sensors, work, sizeof published.sensors);
    if (changed)
        published.generation++;
    spin_unlock_irqrestore(&state_lock, flags);
    bool shut_down = shutdown_due;
    shutdown_due = false;
    mutex_unlock(&read_lock);
    /* Outside the lock: the shutdown asks the session, which may read
     * the temperatures (thermal_read) on its way. */
    if (shut_down) {
        klog_warn("ACPI thermal: a zone stayed at or above its critical temperature: "
                  "shutting down");
        battery_shutdown_for(HWINFO_POWER_REASON_THERMAL);
    }
}

static int thermal_thread(void *argument)
{
    (void)argument;
    for (;;) {
        semaphore_down_timeout(&wake, HWINFO_THERMAL_POLL_MS);
        while (semaphore_trydown(&wake))
            ;
        if (__atomic_load_n(&held, __ATOMIC_ACQUIRE))
            continue;
        set_backlight_pending();
        pass(false);
    }
    return 0;
}

void thermal_start(void)
{
    if (!acpi_aml_running() || running)
        return;
    mutex_lock(&read_lock);
    uint32_t zones = 0, sensors = 0;
    AcpiWalkNamespace(ACPI_TYPE_THERMAL, ACPI_ROOT_OBJECT, ACPI_UINT32_MAX, zone_found, NULL,
                      &zones, NULL);
    for (size_t i = 0; i < sizeof sensor_hids / sizeof sensor_hids[0]; i++)
        AcpiGetDevices((char *)sensor_hids[i], dptf_found, &sensors, NULL);
    read_backlight_levels();
    bcm_usable = (fw.backlight_flags & HWINFO_BACKLIGHT_LEVELS) && fw.backlight_count > 0 &&
                 backlight_full_path[0] != '\0' && child_exists(backlight_full_path, "_BCM");
    running = true;
    mutex_unlock(&read_lock);
    /* Read once now, so the first answer (and the boot log) has them. */
    pass(true);
    struct thread *t = thread_create("acpi thermal", thermal_thread, NULL);
    if (t == NULL)
        klog_warn("ACPI thermal: no thread: the temperatures are read only at boot");
    else
        thread_detach(t);
    if (dev_count == 0) {
        klog_detail("ACPI thermal: no thermal zone or sensor (the processor's own are read "
                    "from its registers)");
    } else {
        klog_ok("ACPI thermal: %u zone%s, %u sensor%s%s", zones, zones == 1 ? "" : "s",
                sensors, sensors == 1 ? "" : "s", truncated ? " (more than fit)" : "");
        struct hwinfo_thermal p;
        thermal_read(&p);
        for (uint32_t i = 0; i < p.count; i++) {
            const struct hwinfo_thermal_sensor *s = &p.sensors[i];
            if (s->flags & HWINFO_THERMAL_VALID)
                klog_detail("%s (%s): %d.%u C", s->path, s->name,
                            ((int)s->current_dk - 2732) / 10,
                            (unsigned)(((int)s->current_dk - 2732) < 0
                                           ? (2732 - (int)s->current_dk) % 10
                                           : ((int)s->current_dk - 2732) % 10));
            else
                klog_detail("%s (%s): not read (%s)", s->path, s->name,
                            (s->flags & HWINFO_THERMAL_NO_TMP)      ? "no _TMP"
                            : (s->flags & HWINFO_THERMAL_FAILED)    ? "_TMP failed"
                            : (s->flags & HWINFO_THERMAL_BAD_VALUE) ? "an impossible value"
                                                                     : "?");
        }
    }
    if (fw.backlight_flags & HWINFO_BACKLIGHT_PRESENT)
        klog_detail("Backlight %s: %u levels %u-%u%s, %s", fw.backlight_path,
                    fw.backlight_count, fw.backlight_min, fw.backlight_max,
                    (fw.backlight_flags & HWINFO_BACKLIGHT_LEVELS) ? "" : " (_BCL failed)",
                    bcm_usable ? "_BCM there" : "no _BCM");
}

/* ---- the answers ----------------------------------------------------------------------- */

void thermal_read(struct hwinfo_thermal *out)
{
    uint64_t flags = spin_lock_irqsave(&state_lock);
    *out = published;
    spin_unlock_irqrestore(&state_lock, flags);
    if (!running)
        memset(out, 0, sizeof *out);
}

static struct aml_event events_scratch[AML_EVENTS_KEPT];
static struct spinlock events_scratch_lock = SPINLOCK_INIT("acpi thermal events");

void thermal_firmware_read(struct hwinfo_firmware *out)
{
    struct aml_summary sum;
    acpi_aml_summary(&sum);
    out->aml_state = sum.state;
    out->aml_version = sum.version;
    out->objects = sum.objects;
    out->methods = sum.methods;
    out->errors = sum.errors;
    out->warnings = sum.warnings;
    out->sci = sum.sci;
    out->gpes = sum.gpes;
    out->notifies = sum.notifies;
    out->ec_timeouts = acpi_ec_timeouts();
    out->init_ms = sum.init_ms;
    out->sci_irq = sum.sci_irq;
    strlcpy(out->why, sum.why, sizeof out->why);
    strlcpy(out->ec, sum.ec, sizeof out->ec);
    /* The events: a copy of aml.c's ring (its own spinlock). */
    uint64_t flags = spin_lock_irqsave(&events_scratch_lock);
    size_t n = acpi_aml_events(events_scratch, AML_EVENTS_KEPT);
    for (size_t i = 0; i < n && i < HWINFO_FW_EVENTS_MAX; i++) {
        struct hwinfo_fw_event *e = &out->events[i];
        e->sequence = events_scratch[i].sequence;
        e->uptime_ms = events_scratch[i].uptime_ms;
        e->kind = events_scratch[i].kind;
        e->value = events_scratch[i].value;
        strlcpy(e->path, events_scratch[i].path, sizeof e->path);
    }
    spin_unlock_irqrestore(&events_scratch_lock, flags);
    out->event_count = (uint32_t)(n < HWINFO_FW_EVENTS_MAX ? n : HWINFO_FW_EVENTS_MAX);
    out->event_sequence = acpi_aml_event_sequence();
    flags = spin_lock_irqsave(&state_lock);
    out->flags = fw.flags;
    out->device_count = fw.device_count;
    memcpy(out->devices, fw.devices, sizeof out->devices);
    out->backlight_flags = fw.backlight_flags;
    out->backlight_count = fw.backlight_count;
    out->backlight_ac = fw.backlight_ac;
    out->backlight_battery = fw.backlight_battery;
    out->backlight_min = fw.backlight_min;
    out->backlight_max = fw.backlight_max;
    out->backlight_current = fw.backlight_current;
    out->backlight_age_ms = 0;
    if (fw.backlight_flags & HWINFO_BACKLIGHT_CURRENT) {
        uint64_t age = timer_uptime_ms() - bqc_good_at;
        out->backlight_age_ms = age > UINT32_MAX ? UINT32_MAX : (uint32_t)age;
    }
    memcpy(out->backlight_path, fw.backlight_path, sizeof out->backlight_path);
    memcpy(out->backlight_levels, fw.backlight_levels, sizeof out->backlight_levels);
    spin_unlock_irqrestore(&state_lock, flags);
}

/* ---- for the KTESTs ------------------------------------------------------------------- */

void thermal_test_hold(bool hold)
{
    if (hold) {
        __atomic_store_n(&held, true, __ATOMIC_RELEASE);
        mutex_lock(&read_lock);         /* a pass running now ends first */
        mutex_unlock(&read_lock);
    } else {
        __atomic_store_n(&held, false, __ATOMIC_RELEASE);
        semaphore_up(&wake);
    }
}

void thermal_test_refresh(void)
{
    if (running)
        pass(true);
}

int32_t thermal_test_bcm_step(int32_t level, bool *gave_up)
{
    bool was = __atomic_load_n(&bcm_failed, __ATOMIC_ACQUIRE);
    __atomic_store_n(&bcm_pending, level, __ATOMIC_RELEASE);
    set_backlight_pending();
    *gave_up = __atomic_load_n(&bcm_failed, __ATOMIC_ACQUIRE);
    __atomic_store_n(&bcm_failed, was, __ATOMIC_RELEASE);
    return __atomic_exchange_n(&bcm_pending, -1, __ATOMIC_ACQ_REL);
}

void thermal_test_read_backlight(void)
{
    if (!running)
        return;
    mutex_lock(&read_lock);
    read_backlight_now(timer_uptime_ms());
    mutex_unlock(&read_lock);
}

bool thermal_test_sensor(const char *path, struct hwinfo_thermal_sensor *out)
{
    static struct hwinfo_thermal p;
    static struct mutex test_lock = MUTEX_INIT(test_lock, "thermal test");
    mutex_lock(&test_lock);
    thermal_read(&p);
    bool found = false;
    for (uint32_t i = 0; i < p.count && !found; i++)
        if (strcmp(p.sensors[i].path, path) == 0) {
            *out = p.sensors[i];
            found = true;
        }
    mutex_unlock(&test_lock);
    return found;
}
