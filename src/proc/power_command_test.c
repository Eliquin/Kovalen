/*
 * power_command_test.c - `power PROFILE` and `power battery-saver on|off`
 * keep what they set (K207; user/commands/power.c, "KEPT"): saved in the
 * caller's own /config/desktop.conf, [power] profile and saver_on_battery,
 * as Settings > Power saves them, so the desktop hands them to the kernel
 * at the next login. Never into another account's settings: an account
 * whose /config this is not (root through sudo in someone's session, or
 * here another account in root's) changes the running profile only.
 *
 * The profile set is the one already chosen, so the machine's profile
 * does not change under the other tests.
 */
#include <stdint.h>
#include "test/ktest.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "proc/syscall_hwinfo.h"
#include "session/homes.h"            /* CONFIG_PATH */
#include "session/session.h"
#include "fs/vfs.h"
#include "abi/hwinfo.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/kprintf.h"

#define PERSON "ktpower"
#define DESKTOP_CONF CONFIG_PATH "/desktop.conf"

/* `power` with `args` as `who`: its exit code, or the spawn error. */
static int power_as(struct cred who, const char *a, const char *b)
{
    const char *argv[] = { "power", a, b };
    struct process *p;
    int err = process_spawn_as("power", argv, b != NULL ? 3 : 2, NULL, "/", 0, &who, &p);
    if (err < 0)
        return err;
    int code = -1;
    if (process_wait(p, &code, false, timer_deadline_ms(20000)) < 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -1;
    }
    process_release(p);
    return code;
}

/* The person's desktop.conf, '\0'-ended, into `out` ("" if there is none). */
static void read_conf(char *out, size_t size)
{
    void *data;
    size_t n;
    out[0] = '\0';
    if (vfs_read_whole(DESKTOP_CONF, size - 1, &data, &n) < 0)
        return;
    memcpy(out, data, n);
    out[n] = '\0';
    kfree(data);
}

KTEST(the_power_command_keeps_its_choice_in_the_callers_own_settings)
{
    static const char *const words[HWINFO_PROFILE_COUNT] = {
        [HWINFO_PROFILE_SAVER] = "saver",
        [HWINFO_PROFILE_BALANCED] = "balanced",
        [HWINFO_PROFILE_PERFORMANCE] = "performance",
    };
    struct hwinfo_power *p = kzalloc(sizeof *p);
    KCHECK(p != NULL);
    if (p == NULL)
        return;
    KCHECK_EQ(hwinfo_fill(HWINFO_POWER, 0, true, p), 0);
    uint32_t chosen = p->cpu.profile_chosen;
    bool saver = p->cpu.saver_on_battery != 0;
    kfree(p);
    KCHECK(chosen < HWINFO_PROFILE_COUNT);
    if (chosen >= HWINFO_PROFILE_COUNT)
        return;

    /* The tests' session is root's: /config is root's Settings. Its
     * desktop.conf as it is now, to put back. */
    void *old = NULL;
    size_t old_size = 0;
    bool had = vfs_read_whole(DESKTOP_CONF, 64 * 1024, &old, &old_size) == 0;
    vfs_unlink(DESKTOP_CONF);
    static char after_other[512], after_root[512], after_saver[512];
    /* Another account, logged in (so the kernel takes it from them), in a
     * session whose /config is not theirs: set, never written there. */
    session_test_login(PERSON, CRED_USER);
    int as_other = power_as(CRED_USER, words[chosen], NULL);
    session_test_forget();
    read_conf(after_other, sizeof after_other);
    /* Root in root's own session: taken and kept, as Settings keeps it. */
    int as_root = power_as(CRED_ROOT, words[chosen], NULL);
    read_conf(after_root, sizeof after_root);
    int saver_set = power_as(CRED_ROOT, "battery-saver", saver ? "on" : "off");
    read_conf(after_saver, sizeof after_saver);
    /* Put desktop.conf back as it was. */
    vfs_unlink(DESKTOP_CONF);
    int put_back = 0;
    if (had) {
        struct vfs_file *f;
        put_back = vfs_open(DESKTOP_CONF, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
        if (put_back == 0) {
            long n = vfs_write(f, old, old_size);
            vfs_close(f);
            put_back = n == (long)old_size ? 0 : -1;
        }
        kfree(old);
    }

    char want[64], want_saver[64];
    ksnprintf(want, sizeof want, "profile = \"%s\"", words[chosen]);
    ksnprintf(want_saver, sizeof want_saver, "saver_on_battery = %s", saver ? "true" : "false");
    kprintf("(profile %s) ", words[chosen]);
    KCHECK_EQ(put_back, 0);
    KCHECK_EQ(as_other, 0);
    KCHECK_STR_EQ(after_other, "");
    KCHECK_EQ(as_root, 0);
    KCHECK(strstr(after_root, "[power]") != NULL);
    KCHECK(strstr(after_root, want) != NULL);
    KCHECK_EQ(saver_set, 0);
    KCHECK(strstr(after_saver, want) != NULL);
    KCHECK(strstr(after_saver, want_saver) != NULL);
}
