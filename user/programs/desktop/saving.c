/*
 * saving.c - the desktop's own choices (desktop.conf) saved without
 * holding up the screen (audit 15, r4 X5).
 *
 * The desktop's main loop draws every frame, the pointer included, so a
 * save on it freezes the screen for as long as the save takes: a read,
 * a merge, a write and a rename on what is often a USB stick, and before
 * that a wait for the domain's lock (lib/settings.c), which another
 * program - the Settings app, or any program of the account that keeps
 * the lock file open - can hold. The library waits up to 3 s for it.
 * And some choices change at the person's key rate (the brightness
 * arrows repeat about 30 times a second): one save each.
 *
 * So:
 *   - The desktop's settings objects wait at most DESK_LOCK_WAIT_MS for
 *     the lock (initk does the same, K148). A held lock fails the save
 *     with -EBUSY; the changes stay in memory and pending.
 *   - Choices that change often, or whose saving can't be reported to the
 *     person anyway, call desk_save_soon(): the save happens SAVE_DELAY_MS
 *     after the last change (at most SAVE_MAX_DELAY_MS after the first),
 *     from desk_save_tick() in the main loop - one save for a held key. A
 *     failed save is tried again every SAVE_RETRY_MS while changes are
 *     pending (logged once per failure kind), and once more at shut-down
 *     (desk_save_flush).
 *   - Choices whose failure is told to the person at once (the panel's
 *     lock and size, the icons' layout) still save directly, with the
 *     short lock wait.
 *
 * A save on another thread was considered: the settings object is not
 * shared safely between threads and every read of it is on the main
 * thread, so a copy would have to be made per save; with the short lock
 * wait and one save per burst, the main loop's cost is one small save.
 */
#include "desktop.h"

#define DESK_LOCK_WAIT_MS   100     /* the most a save waits for the lock     */
#define SAVE_DELAY_MS       500     /* after the last change                  */
#define SAVE_MAX_DELAY_MS   2000    /* after the first change, however many   */
#define SAVE_RETRY_MS       2000    /* a failed save, again                   */

static struct {
    bool     pending;
    uint64_t first;                 /* when the first unsaved change came     */
    uint64_t due;                   /* when to save                           */
    int      last_error;            /* the last failure logged (0: none)      */
    uint32_t saves;                 /* attempts (the self-test counts them)   */
} sv;

void desk_settings_init(void)
{
    settings_set_lock_wait(desktop.settings, DESK_LOCK_WAIT_MS);
    settings_set_lock_wait(desktop.system, DESK_LOCK_WAIT_MS);
}

void desk_save_soon(void)
{
    if (desktop.settings == NULL)
        return;                     /* no settings: kept until the desktop ends */
    uint64_t now = desktop.now;
    if (!sv.pending) {
        sv.pending = true;
        sv.first = now;
    }
    uint64_t due = now + SAVE_DELAY_MS;
    uint64_t latest = sv.first + SAVE_MAX_DELAY_MS;
    sv.due = due < latest ? due : latest;
}

static void save_now(void)
{
    sv.saves++;
    int err = settings_save(desktop.settings);
    if (err == 0) {
        sv.pending = false;
        if (sv.last_error != 0)
            printf("desktop: your settings are saved again\n");
        sv.last_error = 0;
        return;
    }
    if (err != sv.last_error)
        printf("desktop: can't save your settings (%s): kept, trying again\n",
               error_name(err));
    sv.last_error = err;
    sv.due = desktop.now + SAVE_RETRY_MS;
}

uint64_t desk_save_tick(void)
{
    if (!sv.pending)
        return UINT64_MAX;
    if (!settings_dirty(desktop.settings)) {
        sv.pending = false;         /* a direct save took them meanwhile */
        return UINT64_MAX;
    }
    if (desktop.now < sv.due)
        return sv.due - desktop.now;
    save_now();
    return sv.pending ? sv.due - desktop.now : UINT64_MAX;
}

void desk_save_flush(void)
{
    if (sv.pending && settings_dirty(desktop.settings))
        save_now();
    sv.pending = false;
}

/* ------------------------------------------------------------ selftest -- */

#define CHECK SELFTEST_CHECK

/*
 * `desktop --selftest saving` (audit 15, r4 X5), in /tmp: 30 changes at
 * key-repeat rate are one save, made SAVE_DELAY_MS after the last; a
 * steady stream is saved within SAVE_MAX_DELAY_MS; with the lock held by
 * someone else a save gives up within the short wait (not the library's
 * 3 s) and keeps the change, and is made once the lock is free.
 */
int saving_selftest(void)
{
    char root[FILE_PATH_MAX];
    snprintf(root, sizeof root, "/tmp/desktop-saving-%lld", (long long)getpid());
    CHECK(dir_create(root) == 0, "made %s", root);
    struct settings *saved_settings = desktop.settings, *saved_system = desktop.system;
    desktop.settings = settings_open_in(root, "desktop");
    desktop.system = NULL;
    CHECK(desktop.settings != NULL, "settings in %s", root);
    if (desktop.settings == NULL)
        return 1;
    desk_settings_init();

    /* 30 key repeats, 33 ms apart: nothing saved meanwhile, one after. */
    uint64_t t = uptime_ms();
    memset(&sv, 0, sizeof sv);
    for (int i = 0; i < 30; i++) {
        desktop.now = t + (uint64_t)i * 33;
        settings_set_int(desktop.settings, "display", "brightness", 10 + i);
        desk_save_soon();
        desk_save_tick();
    }
    /* (30 x 33 ms is under SAVE_MAX_DELAY_MS: still waiting.) */
    CHECK(sv.saves == 0 && sv.pending, "no save during the repeats (%u)", sv.saves);
    desktop.now = t + 29 * 33 + SAVE_DELAY_MS;
    CHECK(desk_save_tick() == UINT64_MAX && sv.saves == 1 && !sv.pending,
          "one save after the last repeat (%u)", sv.saves);
    struct settings *check = settings_open_in(root, "desktop");
    CHECK(check != NULL && settings_get_int(check, "display", "brightness", 0) == 39,
          "the last value is in the file");
    settings_close(check);

    /* A steady stream is still saved within SAVE_MAX_DELAY_MS. */
    sv.saves = 0;
    for (uint64_t ms = 0; ms <= SAVE_MAX_DELAY_MS + 100; ms += 50) {
        desktop.now = t + 10000 + ms;
        settings_set_int(desktop.settings, "display", "brightness", (int64_t)(ms % 100));
        desk_save_soon();
        desk_save_tick();
    }
    CHECK(sv.saves >= 1, "a steady stream is saved at least every %d ms (%u saves)",
          SAVE_MAX_DELAY_MS, sv.saves);
    desktop.now += SAVE_DELAY_MS;
    desk_save_tick();

    /* The lock held by someone else: a short wait, the change kept. */
    char lock[FILE_PATH_MAX];
    snprintf(lock, sizeof lock, "%s/desktop.conf.lock", root);
    int held = file_open(lock, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE);
    CHECK(held >= 0, "holding the lock: %s", held < 0 ? error_name(held) : "yes");
    sv.saves = 0;
    desktop.now = t + 20000;
    settings_set_int(desktop.settings, "display", "brightness", 77);
    desk_save_soon();
    desktop.now += SAVE_DELAY_MS;
    uint64_t before = uptime_ms();
    uint64_t again = desk_save_tick();
    uint64_t took = uptime_ms() - before;
    CHECK(took < 1000, "a save with the lock held gave up after %llu ms (the screen waits "
          "for it)", (unsigned long long)took);
    CHECK(sv.saves == 1 && sv.pending && settings_dirty(desktop.settings) &&
          again == SAVE_RETRY_MS, "the change is kept and tried again in %llu ms",
          (unsigned long long)again);
    if (held >= 0)
        handle_close(held);
    desktop.now += SAVE_RETRY_MS;
    CHECK(desk_save_tick() == UINT64_MAX && !sv.pending && sv.saves == 2,
          "saved once the lock is free");
    check = settings_open_in(root, "desktop");
    CHECK(check != NULL && settings_get_int(check, "display", "brightness", 0) == 77,
          "the kept value is in the file");
    settings_close(check);

    /* A direct save meanwhile: nothing left for the tick. */
    settings_set_int(desktop.settings, "display", "brightness", 5);
    desk_save_soon();
    CHECK(settings_save(desktop.settings) == 0, "a direct save");
    sv.saves = 0;
    desktop.now += SAVE_DELAY_MS;
    CHECK(desk_save_tick() == UINT64_MAX && sv.saves == 0, "nothing saved twice");

    /* K1321: the calendar's snoozes kept in desktop.conf */
    calendar_snoozes_selftest(desktop.settings);

    settings_close(desktop.settings);
    desktop.settings = saved_settings;
    desktop.system = saved_system;
    struct op_report r;
    report_init(&r);
    delete_tree(root, &r, NULL);
    int failures = selftest_failures();
    if (failures == 0)
        printf("desktop selftest: the saving checks passed\n");
    return failures > 100 ? 100 : failures;
}
