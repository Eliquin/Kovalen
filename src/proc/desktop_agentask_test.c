/*
 * desktop_agentask_test.c - an agent's question on a real desktop (TK5b;
 * abi/agent.h AGENT_ASK, desktop/portal.c "AGENTS' QUESTIONS", portalk
 * agentask.c).
 *
 * As ktuser (a home, their own /config), with the desktop running as
 * them: their agent runs `agents ask "read FOLDER" "REASON"`, which waits
 * for the answer. This test is the person at the keyboard:
 *
 *   allow   the desktop shows the question (portalk agent ID); Shift+Tab
 *           (the last control: Allow) and Enter give the grant: `agents
 *           ask` ends 0 and the agent reads the folder.
 *   deny    Shift+Tab twice (Deny) and Enter: it ends 1, nothing given.
 *   never   with [agents] requests = "never" in their system settings,
 *           the desktop denies at once, with no window, saying the
 *           setting decided.
 *
 * The kernel's rules (who may answer, the quiet time, expiry, a stop)
 * are agents_test.c's; the window's own are `portalk --selftest`.
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/port.h"
#include "proc/cred.h"
#include "proc/programs.h"
#include "security/agents.h"
#include "session/homes.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "drivers/screen.h"
#include "input/input.h"
#include "fs/vfs.h"
#include "mm/kheap.h"
#include "lib/format.h"
#include "lib/kprintf.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "test/ktest.h"

#define SYSTEM_CONF "/config/system.conf"
#define ASK_DIR     "/tmp/ktask"

static void key(uint16_t code)
{
    input_report_key(code, true);
    thread_sleep_ms(20);
    input_report_key(code, false);
    thread_sleep_ms(60);
}

static void shift_tab(void)
{
    input_report_key(KEY_LEFT_SHIFT, true);
    thread_sleep_ms(20);
    key(KEY_TAB);
    input_report_key(KEY_LEFT_SHIFT, false);
    thread_sleep_ms(60);
}

static int portals_alive(void)
{
    static struct process_info list[256];
    size_t n = process_snapshot(list, 256);
    int alive = 0;
    for (size_t i = 0; i < n; i++)
        if (strcmp(list[i].name, "portalk") == 0 && list[i].state == PROCESS_ALIVE)
            alive++;
    return alive;
}

static bool portal_up(uint64_t ms)
{
    for (uint64_t waited = 0; waited < ms; waited += 100) {
        if (portals_alive() > 0)
            return true;
        thread_sleep_ms(100);
    }
    return false;
}

static int finish(struct process *p, uint64_t ms)
{
    if (p == NULL)
        return -1;
    int code = -1;
    if (process_wait(p, &code, false, timer_deadline_ms(ms)) != 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -1;
    }
    process_release(p);
    return code;
}

static void put_text(const char *path, const char *text)
{
    struct vfs_file *f;
    if (vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f) == 0) {
        vfs_write(f, text, strlen(text));
        vfs_close(f);
    }
    vfs_chown(path, UID_USER, GID_USERS);
}

static struct process *start_desktop(void)
{
    static const char *const argv[] = { "desktop" };
    struct process *p = NULL;
    input_reset_state();
    struct cred who = CRED_USER;
    if (process_spawn_as("desktop", argv, 1, NULL, "/", SPAWN_FOREGROUND, &who, &p) < 0)
        return NULL;
    for (int i = 0; i < 200; i++) {
        struct port *port = port_lookup("desktop");
        if (port != NULL) {
            kobject_put(&port->object);
            break;
        }
        thread_sleep_ms(50);
    }
    thread_sleep_ms(1000);
    return p;
}

static void stop_desktop(struct process *desktop)
{
    if (desktop == NULL)
        return;
    process_kill(desktop);
    int code = -1;
    process_wait(desktop, &code, false, timer_deadline_ms(5000));
    process_set_foreground(0);
    process_release(desktop);
    input_reset_state();
}

/* The agent's `agents ask` (it waits for the answer). */
static struct process *ask(uint32_t agent)
{
    static const char *const argv[] = { "agents", "ask", "read " ASK_DIR,
                                        "to read the test folder" };
    struct cred who = CRED_USER;
    struct process *p = NULL;
    if (process_spawn_agent("agents", argv, 4, NULL, "/", 0, &who, NULL, NULL, NULL, agent,
                            &p) < 0)
        return NULL;
    return p;
}

static int open_as_agent(uint32_t agent, const char *path)
{
    struct cred saved = cred_set_current((struct cred){ UID_USER, GID_USERS, agent });
    struct vfs_file *file;
    int err = vfs_open(path, FILE_READ | FILE_DIRECTORY, &file);
    if (err == 0)
        vfs_close(file);
    cred_set_current(saved);
    return err;
}

static bool record_says(uint32_t id, const char *words)
{
    struct agent_record *r = kmalloc(sizeof *r * AGENT_RECORDS_KEPT);
    if (r == NULL)
        return false;
    long n = agent_records_copy(id, r, AGENT_RECORDS_KEPT, 0);
    bool found = false;
    for (long i = 0; i < n; i++)
        found |= strstr(r[i].detail, words) != NULL;
    kfree(r);
    return found;
}

KTEST(desktop_shows_an_agents_question_and_the_person_answers)
{
    if (screen_width() == 0)
        return;                         /* no screen on this machine */
    char home[FILE_PATH_MAX];
    KCHECK_EQ(homes_session_begin("ktuser", UID_USER, home), 0);
    void *before = NULL;
    size_t before_size = 0;
    bool had_conf = vfs_read_whole(SYSTEM_CONF, 64 * 1024, &before, &before_size) == 0;
    put_text(SYSTEM_CONF, "[agents]\nrequests = \"ask\"\n");
    vfs_mkdir(ASK_DIR);
    vfs_chown(ASK_DIR, UID_USER, GID_USERS);
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktask", UID_USER, UID_ROOT, &id), 0);
    struct process *desktop = start_desktop();
    KCHECK(desktop != NULL);

    /* Allow. */
    KCHECK_EQ(open_as_agent(id, ASK_DIR), -EACCES);
    struct process *asking = ask(id);
    KCHECK(asking != NULL);
    bool up = portal_up(10000);
    KCHECK(up);
    thread_sleep_ms(2500);              /* drawn, and Allow live (1 s) */
    shift_tab();
    key(KEY_ENTER);
    KCHECK_EQ(finish(asking, 15000), 0);
    KCHECK_EQ(open_as_agent(id, ASK_DIR), 0);
    KCHECK(record_says(id, "allowed by the person"));
    struct agent_info info;
    KCHECK_EQ(agent_info_get(id, &info), 0);
    KCHECK_EQ(info.grants, 1u);
    for (int i = 0; i < 50 && portals_alive() > 0; i++)
        thread_sleep_ms(100);
    KCHECK_EQ(portals_alive(), 0);
    if (info.grants > 0) {
        struct agent_grant *g = kmalloc(sizeof *g * AGENT_GRANTS_MAX);
        long n = g != NULL ? agent_grants_copy(id, g, AGENT_GRANTS_MAX) : 0;
        for (long i = 0; i < n; i++)
            agent_revoke(id, g[i].id, UID_ROOT);
        kfree(g);
    }

    /* Deny (a denial keeps it quiet a while: shortened here). */
    uint64_t quiet = agents_ask_quiet_ms;
    agents_ask_quiet_ms = 0;
    asking = ask(id);
    KCHECK(asking != NULL);
    KCHECK(portal_up(10000));
    thread_sleep_ms(2500);
    shift_tab();
    shift_tab();
    key(KEY_ENTER);
    KCHECK_EQ(finish(asking, 15000), 1);
    KCHECK_EQ(open_as_agent(id, ASK_DIR), -EACCES);
    KCHECK(record_says(id, "denied by the person"));

    /* Never: the setting answers, without a window. */
    put_text(SYSTEM_CONF, "[agents]\nrequests = \"never\"\n");
    thread_sleep_ms(3000);              /* the desktop's settings look (2 s) */
    asking = ask(id);
    KCHECK(asking != NULL);
    KCHECK_EQ(finish(asking, 15000), 1);
    KCHECK(record_says(id, "setting says agents may not ask"));
    KCHECK_EQ(portals_alive(), 0);
    agents_ask_quiet_ms = quiet;

    stop_desktop(desktop);
    agent_remove(id, UID_ROOT);
    vfs_rmdir(ASK_DIR);
    if (had_conf) {
        struct vfs_file *f;
        if (vfs_open(SYSTEM_CONF, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f) == 0) {
            vfs_write(f, before, before_size);
            vfs_close(f);
        }
        kfree(before);
    } else {
        vfs_unlink(SYSTEM_CONF);
    }
    homes_session_begin("root", UID_ROOT, home);    /* the tests' own session again */
}
