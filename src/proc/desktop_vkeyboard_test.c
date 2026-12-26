/*
 * desktop_vkeyboard_test.c - the on-screen keyboard on a real desktop
 * (wm/protocol.h "THE ON-SCREEN KEYBOARD", desktop/vkeys.c, the Virtual
 * Keyboard app in user/programs/vkeyboard).
 *
 * ktuser is logged in and the desktop runs as them, as the session
 * manager has it. This test is the person: it moves the real pointer
 * (the kernel's input, as a mouse would) and clicks keys of the real
 * /bin/vkeyboard, which the desktop starts docked at the screen's bottom.
 *
 *   typing       `wmtest keys-target` has the keys; a click on the
 *                keyboard's space bar reaches it as a space, press and
 *                release, marked WM_INPUT_FROM_KEYBOARD - and it never
 *                loses the focus (a no-focus window takes no keys);
 *   the dock     while docked, a window as big as it may be is shorter
 *                by the dock; after the keyboard is killed it is as tall
 *                as before (the strip given back when the program dies);
 *   starting it  WM_KEYBOARD_START from a program in the background, from
 *                an agent and from root starts nothing; from the
 *                person's program right after their key press in it, it
 *                does (review of da97fe4);
 *   stillness    a key clicked within WM_KEYS_SETTLE_MS of the keyboard
 *                being raised is refused; a moment later it types;
 *   minimized    the docked keyboard minimized gives the strip back, and
 *                shown again takes it again;
 *   strangers    `wmtest keys-stranger` - not /bin/vkeyboard - is refused
 *                a no-focus window, and the keys and dock it sends
 *                through a plain one are refused "not the keyboard", no
 *                key typed; the same program run as an agent: refused
 *                too;
 *   no target    with a window of root's active, with the desktop's own
 *                Run box active, and with the system's root dialog open,
 *                a click on the space bar types nothing anywhere; with
 *                them gone, it types again.
 * The keyboard's own rules (sticky keys, hover, repeat, agents' presses
 * refused) are in `vkeyboard --selftest` (vkeyboard_test.c).
 *
 * The space bar's place: QEMU's screen is 1280 x 800 and the Pantheon
 * panel is at the top (ktuser's defaults), so the dock is the bottom
 * vk_dock_points(800) = 304 lines, the full width, and (500, 270) of it
 * is on the space bar - `vkeyboard --selftest` checks that this stays
 * true (test_docked_space_bar).
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/port.h"
#include "proc/cred.h"
#include "proc/programs.h"
#include "security/agents.h"
#include "session/homes.h"
#include "session/session.h"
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
#include "abi/stats.h"

#define TARGET_FILE   "/tmp/vk.target"
#define KEYS_FILE     "/tmp/vk.keys"
#define DONE_FILE     "/tmp/vk.done"
#define STRANGER_UP   "/tmp/vk.target.stranger"
#define STRANGER_DONE "/tmp/vk.done.stranger"
#define FIT_FILE      "/tmp/vk.fit"
#define START_UP      "/tmp/vk.start.up"
#define ROOT_NAME     "/tmp/vk.root"     /* a keys-target run as root      */
#define ROOT_UP       ROOT_NAME ".up"
#define ROOT_KEYS     ROOT_NAME ".keys"
#define ROOT_DONE     ROOT_NAME ".done"
#define KEYBOARD_CONF "/config/vkeyboard.conf"

#define DOCK_LINES    304               /* vk_dock_points(800 lines)       */
#define SPACE_X       500               /* in the docked window            */
#define SPACE_Y       270
/* keys-target's lines (KEY_SPACE is 41): typed by the keyboard (origin 1) */
#define SPACE_PRESS   "key 41 1 32 1\n"
#define SPACE_RELEASE "key 41 0 0 1\n"

/* A file the test's programs wait for (they only look whether it is there). */
static void put_mark(const char *path)
{
    struct vfs_file *f;
    if (vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f) == 0) {
        vfs_write(f, "done", 4);
        vfs_close(f);
    }
}

static void forget_files(void)
{
    static const char *const files[] = { TARGET_FILE, KEYS_FILE, DONE_FILE, STRANGER_UP,
                                         STRANGER_DONE, FIT_FILE, START_UP, ROOT_UP,
                                         ROOT_KEYS, ROOT_DONE };
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++)
        vfs_unlink(files[i]);
}

static bool file_exists(const char *path)
{
    struct file_info info;
    return vfs_stat(path, &info) == 0;
}

static bool wait_file(const char *path, uint64_t ms)
{
    for (uint64_t waited = 0; waited < ms && !file_exists(path); waited += 50)
        thread_sleep_ms(50);
    return file_exists(path);
}

/* A target's log, as text (empty when there is none). */
static char log_text[4096];

static const char *read_log_of(const char *path)
{
    log_text[0] = '\0';
    void *data = NULL;
    size_t size = 0;
    if (vfs_read_whole(path, sizeof log_text - 1, &data, &size) == 0) {
        memcpy(log_text, data, size);
        log_text[size] = '\0';
        kfree(data);
    }
    return log_text;
}

static const char *read_log(void)
{
    return read_log_of(KEYS_FILE);
}

static int count_lines(const char *text, const char *line)
{
    int n = 0;
    size_t len = strlen(line);
    for (const char *p = text; (p = strstr(p, line)) != NULL; p += len)
        n++;
    return n;
}

static int64_t read_number(const char *path)
{
    void *data = NULL;
    size_t size = 0;
    if (vfs_read_whole(path, 64, &data, &size) != 0)
        return -1;
    int64_t v = 0;
    const char *t = data;
    for (size_t i = 0; i < size && t[i] >= '0' && t[i] <= '9'; i++)
        v = v * 10 + (t[i] - '0');
    kfree(data);
    return v;
}

/* ------------------------------------------------- the pointer and keys -- */

static uint32_t held;

static void pointer_at(int32_t x, int32_t y)
{
    uint64_t w = screen_width(), h = screen_height();
    uint32_t range = (uint32_t)((w - 1) * (h - 1));
    input_report_position((uint32_t)((uint64_t)x * (h - 1)), (uint32_t)((uint64_t)y * (w - 1)),
                          range, 0, held);
    thread_sleep_ms(15);
}

static void click(int32_t x, int32_t y)
{
    pointer_at(x, y);
    thread_sleep_ms(150);
    held = BUTTON_LEFT;
    pointer_at(x, y);
    thread_sleep_ms(80);
    held = 0;
    pointer_at(x, y);
    thread_sleep_ms(600);               /* never a double click */
}

static void tap(uint16_t code)
{
    input_report_key(code, true);
    thread_sleep_ms(20);
    input_report_key(code, false);
    thread_sleep_ms(40);
}

/* The docked keyboard's space bar, on the screen. */
static void click_space(void)
{
    int32_t h = (int32_t)screen_height();
    click(SPACE_X, h - DOCK_LINES + SPACE_Y);
}

/* Press and let go where the pointer is, at once. */
static void press_here(int32_t x, int32_t y)
{
    held = BUTTON_LEFT;
    pointer_at(x, y);
    thread_sleep_ms(80);
    held = 0;
    pointer_at(x, y);
}

/* ------------------------------------------------------------ programs -- */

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

/* agent: run for that agent; AS_ROOT: run as root; 0: as ktuser. */
#define AS_ROOT 0xFFFFFFFFu

static struct process *run_wmtest(const char *const *argv, size_t argc, uint32_t agent)
{
    struct cred who = agent == AS_ROOT ? CRED_ROOT : CRED_USER;
    if (agent == AS_ROOT)
        agent = 0;
    struct process *p = NULL;
    int err = agent != 0
        ? process_spawn_agent("wmtest", argv, argc, NULL, "/", 0, &who, NULL, NULL, NULL,
                              agent, &p)
        : process_spawn_as("wmtest", argv, argc, NULL, "/", 0, &who, &p);
    return err < 0 ? NULL : p;
}

static int wmtest(const char *mode, const char *arg, uint32_t agent, uint64_t ms)
{
    const char *argv[] = { "wmtest", mode, arg };
    return finish(run_wmtest(argv, arg != NULL ? 3 : 2, agent), ms);
}

/* The pid of a running program called `name` (0: none). */
static int64_t running(const char *name)
{
    static struct process_info list[256];
    size_t n = process_snapshot(list, 256);
    for (size_t i = 0; i < n; i++)
        if (strcmp(list[i].name, name) == 0 && list[i].state == PROCESS_ALIVE)
            return list[i].pid;
    return 0;
}

static struct process *start_desktop(void)
{
    static const char *const argv[] = { "desktop" };
    struct process *p = NULL;
    input_reset_state();
    held = 0;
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

/* ---------------------------------------------------------------- tests -- */

KTEST(process_details_say_which_processes_run_for_an_agent)
{
    uint32_t id = 0;
    KCHECK_EQ(agent_create("ktvkeys", UID_USER, UID_ROOT, &id), 0);
    static const char *const argv[] = { "wmtest", "--no-such-mode" };
    struct cred who = CRED_USER;
    struct process *agent = NULL, *person = NULL;
    KCHECK_EQ(process_spawn_agent("wmtest", argv, 2, NULL, "/", 0, &who, NULL, NULL, NULL, id,
                                  &agent), 0);
    KCHECK_EQ(process_spawn_as("wmtest", argv, 2, NULL, "/", 0, &who, &person), 0);
    struct process_details d;
    struct cred asker = CRED_USER;
    if (agent != NULL) {
        KCHECK_EQ(process_get_details(process_pid(agent), &asker, &d), 0);
        KCHECK((d.flags & PROCESS_DETAIL_AGENT) != 0);
    }
    if (person != NULL) {
        KCHECK_EQ(process_get_details(process_pid(person), &asker, &d), 0);
        KCHECK((d.flags & PROCESS_DETAIL_AGENT) == 0);
    }
    finish(agent, 10000);
    finish(person, 10000);
    agent_remove(id, UID_ROOT);
}

KTEST(desktop_types_the_virtual_keyboards_keys_and_refuses_everyone_else)
{
    if (screen_width() != 1280 || screen_height() != 800) {
        /* The space bar's place is worked out for QEMU's screen. */
        kprintf("    (skipped: the screen is %lux%lu, not 1280x800)\n",
                (unsigned long)screen_width(), (unsigned long)screen_height());
        return;
    }
    char home[FILE_PATH_MAX];
    KCHECK_EQ(homes_session_begin("ktuser", UID_USER, home), 0);
    session_test_login("ktuser", CRED_USER);
    vfs_unlink(KEYBOARD_CONF);          /* the keyboard's defaults */
    forget_files();
    uint32_t agent = 0;
    KCHECK_EQ(agent_create("ktvkeys", UID_USER, UID_ROOT, &agent), 0);
    struct process *desktop = start_desktop();
    KCHECK(desktop != NULL);
    session_test_desktop_pid(desktop != NULL ? process_pid(desktop) : 0);

    /* The room before the dock. */
    KCHECK_EQ(wmtest("keys-fit", FIT_FILE, 0, 20000), 0);
    int64_t tall = read_number(FIT_FILE);
    KCHECK(tall > 400);

    /* The person's window, with the keys. */
    const char *target_argv[] = { "wmtest", "keys-target" };
    struct process *target = run_wmtest(target_argv, 2, 0);
    KCHECK(target != NULL);
    KCHECK(wait_file(TARGET_FILE, 10000));
    thread_sleep_ms(500);

    /* Starts that the person didn't ask for start nothing: from a program
     * in the background (the target has the keys, not it), from an agent
     * (it can't even reach the desktop) and from root. */
    KCHECK_EQ(wmtest("keys-start", "now", 0, 20000), 0);
    int from_agent = wmtest("keys-start", "now", agent, 20000);
    KCHECK(from_agent == 0 || from_agent == 4);
    int from_root = wmtest("keys-start", "now", AS_ROOT, 20000);
    KCHECK(from_root == 0 || from_root == 4);
    kprintf("    starts: agent %s, root %s - none taken\n",
            from_agent == 4 ? "can't reach the desktop" : "sent",
            from_root == 4 ? "can't reach the desktop" : "sent");
    thread_sleep_ms(2000);
    KCHECK_EQ(running("vkeyboard"), 0);

    /* The keyboard, docked, started by the desktop: asked from the
     * person's window right after their key press in it. */
    const char *start_argv[] = { "wmtest", "keys-start" };
    struct process *starter = run_wmtest(start_argv, 2, 0);
    KCHECK(starter != NULL);
    KCHECK(wait_file(START_UP, 10000));
    thread_sleep_ms(500);
    tap(KEY_K);
    KCHECK_EQ(finish(starter, 15000), 0);
    int64_t keyboard = 0;
    for (int i = 0; i < 100 && (keyboard = running("vkeyboard")) == 0; i++)
        thread_sleep_ms(100);
    KCHECK(keyboard != 0);
    thread_sleep_ms(2500);              /* opened, docked, told its target */

    /* Typing: a space, press and release, from the keyboard; the focus stays. */
    vfs_unlink(KEYS_FILE);
    click_space();
    thread_sleep_ms(500);
    const char *log = read_log();
    KCHECK_EQ(count_lines(log, SPACE_PRESS), 1);
    KCHECK_EQ(count_lines(log, SPACE_RELEASE), 1);
    KCHECK(strstr(log, "focus 0") == NULL);
    kprintf("    target got: %s\n", log);

    /* Stillness: the keyboard raised (asked again, by the person), and a
     * click on it a moment later - well within WM_KEYS_SETTLE_MS - types
     * nothing; after the wait it types. The pointer waits on the space
     * bar first, so the press comes right after the raise. */
    vfs_unlink(START_UP);
    starter = run_wmtest(start_argv, 2, 0);
    KCHECK(starter != NULL);
    KCHECK(wait_file(START_UP, 10000));
    thread_sleep_ms(500);
    int32_t space_y = (int32_t)screen_height() - DOCK_LINES + SPACE_Y;
    pointer_at(SPACE_X, space_y);
    thread_sleep_ms(300);
    vfs_unlink(KEYS_FILE);
    tap(KEY_K);                         /* keys-start asks: the keyboard is raised */
    thread_sleep_ms(250);               /* it has; the wait is 500 ms from then */
    press_here(SPACE_X, space_y);
    KCHECK_EQ(finish(starter, 15000), 0);
    thread_sleep_ms(300);
    log = read_log();
    KCHECK(strstr(log, "key 41 ") == NULL);
    thread_sleep_ms(1000);
    click_space();
    thread_sleep_ms(500);
    log = read_log();
    KCHECK_EQ(count_lines(log, SPACE_PRESS), 1);
    KCHECK_EQ(count_lines(log, SPACE_RELEASE), 1);
    KCHECK_EQ(running("vkeyboard"), keyboard);   /* raised, not a second one */

    /* The dock: a big window now fits above it. */
    vfs_unlink(FIT_FILE);
    KCHECK_EQ(wmtest("keys-fit", FIT_FILE, 0, 20000), 0);
    int64_t docked = read_number(FIT_FILE);
    KCHECK(docked > 0 && docked <= tall - DOCK_LINES + 8);
    kprintf("    room: %ld lines, docked %ld\n", (long)tall, (long)docked);

    /* Minimized, the docked keyboard keeps no strip; shown, it does again. */
    KCHECK_EQ(wmtest("keys-show", "minimize", 0, 20000), 0);
    thread_sleep_ms(800);
    vfs_unlink(FIT_FILE);
    KCHECK_EQ(wmtest("keys-fit", FIT_FILE, 0, 20000), 0);
    KCHECK_EQ(read_number(FIT_FILE), tall);
    KCHECK_EQ(wmtest("keys-show", "restore", 0, 20000), 0);
    thread_sleep_ms(800);
    vfs_unlink(FIT_FILE);
    KCHECK_EQ(wmtest("keys-fit", FIT_FILE, 0, 20000), 0);
    KCHECK_EQ(read_number(FIT_FILE), docked);
    thread_sleep_ms(500);

    /* A stranger: refused a no-focus window; its keys and dock refused. */
    vfs_unlink(KEYS_FILE);
    const char *stranger_argv[] = { "wmtest", "keys-stranger" };
    struct process *stranger = run_wmtest(stranger_argv, 2, 0);
    KCHECK(stranger != NULL);
    KCHECK(wait_file(STRANGER_UP, 10000));
    thread_sleep_ms(1500);
    put_mark(STRANGER_DONE);
    KCHECK_EQ(finish(stranger, 15000), 0);
    log = read_log();
    KCHECK(strstr(log, "key ") == NULL);
    vfs_unlink(STRANGER_UP);
    vfs_unlink(STRANGER_DONE);

    /* The same program as an agent: no window for it, or refused all the same. */
    int as_agent = wmtest("keys-stranger", NULL, agent, 20000);
    KCHECK(as_agent == 0 || as_agent == 3);
    kprintf("    as an agent: %s\n", as_agent == 0 ? "refused" : "no window for it");
    log = read_log();
    KCHECK(strstr(log, "key ") == NULL);
    thread_sleep_ms(800);

    /* A window of root's has the keys (`sudo files`): nothing typed into
     * it, nor anywhere else. */
    vfs_unlink(KEYS_FILE);
    const char *root_target_argv[] = { "wmtest", "keys-target", ROOT_NAME };
    struct process *root_target = run_wmtest(root_target_argv, 3, AS_ROOT);
    KCHECK(root_target != NULL);
    KCHECK(wait_file(ROOT_UP, 10000));
    thread_sleep_ms(800);
    click_space();
    thread_sleep_ms(500);
    KCHECK(strstr(read_log_of(ROOT_KEYS), "key ") == NULL);
    KCHECK(strstr(read_log_of(ROOT_KEYS), "focus 1") != NULL);   /* it had the keys */
    KCHECK(strstr(read_log(), "key ") == NULL);
    put_mark(ROOT_DONE);
    KCHECK_EQ(finish(root_target, 15000), 0);
    thread_sleep_ms(800);

    /* The desktop's own Run box has the keys: nothing typed. */
    vfs_unlink(KEYS_FILE);
    click_space();                      /* the target has the keys again: typed */
    thread_sleep_ms(500);
    KCHECK_EQ(count_lines(read_log(), SPACE_PRESS), 1);
    vfs_unlink(KEYS_FILE);
    input_report_key(KEY_LEFT_SUPER, true);
    thread_sleep_ms(30);
    tap(KEY_R);
    input_report_key(KEY_LEFT_SUPER, false);
    thread_sleep_ms(800);
    click_space();
    tap(KEY_ESCAPE);                    /* the Run box closes; the target has the keys again */
    thread_sleep_ms(800);
    log = read_log();
    KCHECK(strstr(log, "key 41 ") == NULL);
    KCHECK(strstr(log, "focus 0") != NULL && strstr(log, "focus 1") != NULL);
    click_space();
    thread_sleep_ms(500);
    log = read_log();
    KCHECK_EQ(count_lines(log, SPACE_PRESS), 1);
    KCHECK_EQ(count_lines(log, SPACE_RELEASE), 1);

    /* The root dialog is open: nothing typed, anywhere. */
    vfs_unlink(KEYS_FILE);
    const char *root_argv[] = { "wmtest", "root", "4", "ktuser", "delete" };
    struct process *asking = run_wmtest(root_argv, 5, 0);
    KCHECK(asking != NULL);
    for (int i = 0; i < 100 && portals_alive() == 0; i++)
        thread_sleep_ms(100);
    KCHECK(portals_alive() > 0);
    thread_sleep_ms(2000);
    click_space();
    log = read_log();
    KCHECK(strstr(log, "key 41 ") == NULL);
    tap(KEY_ESCAPE);                    /* cancelled: nothing done */
    KCHECK_EQ(finish(asking, 15000), 10);
    for (int i = 0; i < 100 && portals_alive() > 0; i++)
        thread_sleep_ms(100);
    thread_sleep_ms(1000);

    /* The keyboard dies: the dock is given back. */
    struct process *kp = process_find(keyboard);
    KCHECK(kp != NULL);
    if (kp != NULL) {
        process_kill(kp);
        process_put(kp);
    }
    for (int i = 0; i < 100 && running("vkeyboard") != 0; i++)
        thread_sleep_ms(100);
    KCHECK_EQ(running("vkeyboard"), 0);
    thread_sleep_ms(1000);
    vfs_unlink(FIT_FILE);
    KCHECK_EQ(wmtest("keys-fit", FIT_FILE, 0, 20000), 0);
    KCHECK_EQ(read_number(FIT_FILE), tall);

    put_mark(DONE_FILE);
    KCHECK_EQ(finish(target, 15000), 0);

    stop_desktop(desktop);
    session_test_desktop_pid(0);
    agent_remove(agent, UID_ROOT);
    forget_files();
    vfs_unlink(KEYBOARD_CONF);
    session_test_forget();
    homes_session_begin("root", UID_ROOT, home);
}
