/*
 * abiprobe - the app interface's version 1, as a program built for it
 * sees it (G4; docs/APPS-SDK.md section 1). The kernel test
 * `abi_v1_programs_still_work` runs it on every test run.
 *
 * WHY: v1.lock freezes the numbers and the layouts, but not what the
 * calls DO. This program checks the basic behaviour of the calls every
 * app relies on - results, errors, what a structure comes back with - so
 * a kernel change that keeps the numbers but changes the contract fails
 * here. RULE: checks are only ever ADDED to this file (a new one for a
 * contract that was always promised, or for an addition); an existing
 * check changes only with a new interface version.
 *
 * Exit code: the number of failed checks (0: all passed).
 *
 *   abiprobe            the behaviour checks (`abi_v1_programs_still_work`):
 *                       the first ones (G4), then every v1 call family in
 *                       turn with its main errors (G4b)
 *   abiprobe reserved   the rule for reserved fields and unused arguments
 *                       (APPS-SDK.md section 1, G4b): every call and
 *                       operation that the ABI says takes a 0 somewhere is
 *                       given a non-zero value there, one at a time, and
 *                       must answer -EINVAL. Run as root by
 *                       `abi_v1_reserved_fields_and_unused_arguments_are_refused`,
 *                       so that no permission check answers first.
 */
#include "kovalen.h"
#include "abi/security.h"

static int failures;

#define CHECK(cond)                                                             \
    do {                                                                        \
        if (!(cond)) {                                                          \
            printf("abiprobe: FAILED line %d: %s\n", __LINE__, #cond);          \
            failures++;                                                         \
        }                                                                       \
    } while (0)

#define PROBE_FILE "/tmp/abiprobe.txt"

static volatile uint32_t futex_word;

static int thread_body(void *arg)
{
    __atomic_store_n(&futex_word, 1, __ATOMIC_RELEASE);
    futex_wake(&futex_word, 1);
    return (int)(intptr_t)arg + 1;
}

/* ------------------------------------------- every family (G4b) -- */
/*
 * One block per system call family of version 1, in the numbers' order:
 * a call that works, with what it promises, and its main errors. Raw
 * system calls throughout, so a change in the user library can't hide a
 * change in the kernel. Runs as root (the kernel starts it), so the
 * root-only calls answer; the -EPERM of a refused caller is in the
 * families' own tests.
 */
#define FAMILY_DIR  "/tmp/abiprobe.d"
#define SC5(n, a, b, c, d, e) \
    syscall5((n), (uint64_t)(a), (uint64_t)(b), (uint64_t)(c), (uint64_t)(d), (uint64_t)(e))

static void check_console_and_time(void)
{
    CHECK(syscall2(SYS_CONSOLE_WRITE, "", 0) == 0);
    CHECK(syscall2(SYS_CONSOLE_WRITE, (void *)0x10, 4) == -EFAULT);
    char c;
    CHECK(syscall4(SYS_CONSOLE_READ, &c, 0, CONSOLE_READ_TIMEOUT, 0) == 0);   /* 0 bytes */
    struct console_info ci;
    CHECK(syscall1(SYS_CONSOLE_INFO, &ci) == 0 && ci.columns > 0 && ci.rows > 0);
    CHECK(syscall1(SYS_CONSOLE_INFO, (void *)0x10) == -EFAULT);
    struct console_mode cm;
    CHECK(syscall3(SYS_CONSOLE_MODE, CONSOLE_MODE_GET, &cm, 0) == 0);
    CHECK((cm.flags & ~CONSOLE_MODE_FLAGS) == 0);
    CHECK(syscall3(SYS_CONSOLE_MODE, 99, &cm, 0) == -EINVAL);
    uint64_t up = (uint64_t)syscall0(SYS_UPTIME);
    CHECK(syscall1(SYS_SLEEP, 1) == 0);
    CHECK((uint64_t)syscall0(SYS_UPTIME) >= up + 1);
    int64_t seconds = 0;
    CHECK(syscall1(SYS_TIME, &seconds) == 0 && seconds > 946684800);  /* after 2000 */
    CHECK(syscall1(SYS_TIME, (void *)0x10) == -EFAULT);
    CHECK(syscall0(SYS_YIELD) == 0);
    CHECK(syscall0(SYS_GETPID) > 0);
    /* SYS_CLOCK: the monotonic clock goes forward, a relative sleep. */
    uint64_t a = 0, b = 0, res = 0;
    CHECK(syscall3(SYS_CLOCK, CLOCK_OP_GET, CLOCK_ID_MONOTONIC, &a) == 0);
    CHECK(SC5(SYS_CLOCK, CLOCK_OP_SLEEP, CLOCK_ID_MONOTONIC, 0, 1000000, 0) == 0);
    CHECK(syscall3(SYS_CLOCK, CLOCK_OP_GET, CLOCK_ID_MONOTONIC, &b) == 0 && b >= a + 1000000);
    CHECK(syscall3(SYS_CLOCK, CLOCK_OP_RESOLUTION, CLOCK_ID_REALTIME, &res) == 0 && res > 0);
    CHECK(syscall3(SYS_CLOCK, CLOCK_OP_GET, CLOCK_ID_COUNT, &a) == -EINVAL);
    CHECK(SC5(SYS_CLOCK, CLOCK_OP_SLEEP, CLOCK_ID_THREAD_CPU, 0, 1, 0) == -EINVAL);
    CHECK(syscall3(SYS_CLOCK, CLOCK_OP_GET, CLOCK_ID_MONOTONIC, (void *)0x10) == -EFAULT);
    struct clock_zone zone;
    CHECK(syscall2(SYS_CLOCK, CLOCK_OP_ZONE, &zone) == 0);
    CHECK(zone.offset_minutes >= CLOCK_ZONE_MIN_MINUTES &&
          zone.offset_minutes <= CLOCK_ZONE_MAX_MINUTES);
}

static void check_handles_shm_ports(void)
{
    /* Shared memory: made, sized, mapped, and its rights. */
    int shm = (int)syscall1(SYS_SHM_CREATE, 8192);
    CHECK(shm >= 0);
    CHECK(syscall2(SYS_MEMORY, MEMORY_SHM_SIZE, shm) == 8192);
    int64_t at = syscall2(SYS_SHM_MAP, shm, MAP_READ | MAP_WRITE);
    CHECK(at > 0);
    if (at > 0) {
        ((volatile uint8_t *)(uintptr_t)at)[8191] = 7;
        CHECK(syscall1(SYS_MEMORY_UNMAP, at) == 0);
    }
    CHECK(syscall1(SYS_SHM_CREATE, 0) == -EINVAL);
    /* Ports: publish, look up, send with a handle, receive it. */
    int port = (int)syscall0(SYS_PORT_CREATE);
    CHECK(port >= 0);
    char name[PORT_NAME_MAX];
    snprintf(name, sizeof name, "abiprobe-%ld", (long)syscall0(SYS_GETPID));
    CHECK(syscall2(SYS_PORT_PUBLISH, port, name) == 0);
    CHECK(syscall2(SYS_PORT_PUBLISH, port, name) == -EBUSY);      /* published already */
    int send = (int)syscall1(SYS_PORT_LOOKUP, name);
    CHECK(send >= 0);
    CHECK(syscall1(SYS_PORT_LOOKUP, "abiprobe-no-such-port") == -ENOENT);
    CHECK(SC5(SYS_PORT_SEND, send, "ping", 4, shm, RIGHT_READ) == 0);
    struct handle_wait w = { .handle = port, .wanted = HANDLE_READABLE };
    CHECK(syscall3(SYS_HANDLE_WAIT, &w, 1, 1000) == 1 && (w.ready & HANDLE_READABLE));
    char buf[PORT_MESSAGE_MAX];
    struct port_message_info info;
    CHECK(SC5(SYS_PORT_RECEIVE, port, buf, sizeof buf, &info, 0) == 4);
    CHECK(memcmp(buf, "ping", 4) == 0 && info.size == 4 &&
          info.sender_pid == syscall0(SYS_GETPID) && info.handle >= 0);
    if (info.handle >= 0) {
        CHECK(syscall2(SYS_SHM_MAP, info.handle, MAP_READ | MAP_WRITE) == -EPERM);
        CHECK(syscall1(SYS_HANDLE_CLOSE, info.handle) == 0);
    }
    CHECK(SC5(SYS_PORT_RECEIVE, port, buf, sizeof buf, &info, 0) == -ETIMEDOUT); /* 0: look */
    CHECK(SC5(SYS_PORT_SEND, send, buf, PORT_MESSAGE_MAX + 1, NO_HANDLE, 0) == -EMSGSIZE);
    CHECK(syscall1(SYS_HANDLE_CLOSE, port) == 0);
    w = (struct handle_wait){ .handle = send };
    CHECK(syscall3(SYS_HANDLE_WAIT, &w, 1, 0) == 1 && (w.ready & HANDLE_HUNG_UP));
    w = (struct handle_wait){ .handle = 9999 };
    CHECK(syscall3(SYS_HANDLE_WAIT, &w, 1, 0) == 1 && (w.ready & HANDLE_INVALID));
    CHECK(syscall1(SYS_HANDLE_CLOSE, send) == 0);
    CHECK(syscall1(SYS_HANDLE_CLOSE, shm) == 0);
    CHECK(syscall1(SYS_HANDLE_CLOSE, shm) == -EBADF);
}

static void check_files_and_folders(void)
{
    syscall1(SYS_FILE_DELETE, FAMILY_DIR "/b");
    syscall1(SYS_FILE_DELETE, FAMILY_DIR "/c");
    syscall1(SYS_FILE_DELETE, FAMILY_DIR "/l");
    syscall1(SYS_DIR_DELETE, FAMILY_DIR);
    CHECK(syscall1(SYS_DIR_CREATE, FAMILY_DIR) == 0);
    CHECK(syscall1(SYS_DIR_CREATE, FAMILY_DIR) == -EEXIST);
    int h = (int)syscall2(SYS_FILE_OPEN, FAMILY_DIR "/a", FILE_READ | FILE_WRITE | FILE_CREATE);
    CHECK(h >= 0);
    CHECK(syscall2(SYS_FILE_OPEN, FAMILY_DIR "/a", FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE)
          == -EEXIST);
    CHECK(syscall4(SYS_FILE_PWRITE, h, "0123456789", 10, 0) == 10);
    char buf[16];
    CHECK(syscall4(SYS_FILE_PREAD, h, buf, 4, 6) == 4 && memcmp(buf, "6789", 4) == 0);
    CHECK(syscall3(SYS_FILE_SEEK, h, 0, SEEK_CUR) == 0);        /* pread/pwrite: untouched */
    CHECK(syscall3(SYS_FILE_SEEK, h, -2, SEEK_END) == 8);
    CHECK(syscall3(SYS_FILE_READ, h, buf, sizeof buf) == 2);
    CHECK(syscall3(SYS_FILE_SEEK, h, -1, SEEK_SET) == -EINVAL);
    CHECK(syscall2(SYS_FILE_TRUNCATE, h, 5) == 0);
    struct file_info fi;
    CHECK(syscall2(SYS_FILE_FSTAT, h, &fi) == 0 && fi.size == 5 && fi.type == FILE_TYPE_FILE);
    CHECK(syscall1(SYS_FILE_SYNC, h) == 0);
    CHECK(syscall4(SYS_FILE_PREAD, h, buf, 1, 1ull << 63) == -EINVAL);
    /* Locks: a shared lock, what is in the way of an exclusive one. */
    struct file_lock lk = { .type = FILE_LOCK_SHARED };
    CHECK(syscall3(SYS_LOCK, FILE_LOCK_TRY, h, &lk) == 0);
    int h2 = (int)syscall2(SYS_FILE_OPEN, FAMILY_DIR "/a", FILE_READ | FILE_WRITE);
    CHECK(h2 >= 0);
    struct file_lock q = { .type = FILE_LOCK_EXCLUSIVE };
    CHECK(syscall3(SYS_LOCK, FILE_LOCK_TRY, h2, &q) == -EAGAIN);
    CHECK(syscall3(SYS_LOCK, FILE_LOCK_QUERY, h2, &q) == 0 && q.type == FILE_LOCK_SHARED &&
          q.pid == syscall0(SYS_GETPID));
    lk.type = FILE_LOCK_UNLOCK;
    CHECK(syscall3(SYS_LOCK, FILE_LOCK_TRY, h, &lk) == 0);
    q.type = FILE_LOCK_EXCLUSIVE;
    CHECK(syscall3(SYS_LOCK, FILE_LOCK_TRY, h2, &q) == 0);
    syscall1(SYS_HANDLE_CLOSE, h2);
    CHECK(syscall1(SYS_HANDLE_CLOSE, h) == 0);
    /* Names: rename, replace, links. */
    CHECK(syscall2(SYS_RENAME, FAMILY_DIR "/a", FAMILY_DIR "/b") == 0);
    CHECK(syscall2(SYS_FILE_STAT, FAMILY_DIR "/a", &fi) == -ENOENT);
    h = (int)syscall2(SYS_FILE_OPEN, FAMILY_DIR "/c", FILE_WRITE | FILE_CREATE);
    CHECK(h >= 0 && syscall3(SYS_FILE_WRITE, h, "new", 3) == 3);
    syscall1(SYS_HANDLE_CLOSE, h);
    CHECK(syscall2(SYS_FILE_REPLACE, FAMILY_DIR "/c", FAMILY_DIR "/b") == 0);
    CHECK(syscall2(SYS_FILE_STAT, FAMILY_DIR "/b", &fi) == 0 && fi.size == 3);
    CHECK(syscall2(SYS_FILE_REPLACE, FAMILY_DIR, "/tmp/abiprobe-elsewhere") == -EISDIR);
    CHECK(syscall4(SYS_LINK, LINK_SYMLINK, "b", FAMILY_DIR "/l", 0) == 0);
    CHECK(syscall4(SYS_LINK, LINK_READ, FAMILY_DIR "/l", buf, sizeof buf) == 1 && buf[0] == 'b');
    CHECK(syscall4(SYS_LINK, LINK_READ, FAMILY_DIR "/l", buf, 1) == -ERANGE);
    CHECK(syscall4(SYS_LINK, LINK_READ, FAMILY_DIR "/l", buf, 0) == -EINVAL);  /* as documented */
    CHECK(syscall4(SYS_LINK, LINK_LSTAT, FAMILY_DIR "/l", &fi, 0) == 0 &&
          fi.type == FILE_TYPE_LINK);
    CHECK(syscall2(SYS_FILE_STAT, FAMILY_DIR "/l", &fi) == 0 && fi.type == FILE_TYPE_FILE);
    CHECK(syscall2(SYS_FILE_OPEN, FAMILY_DIR "/l", FILE_READ | FILE_NOFOLLOW) == -ELOOP);
    CHECK(syscall4(SYS_LINK, LINK_READ, FAMILY_DIR "/b", buf, sizeof buf) == -EINVAL);
    /* Folders: list, the working folder. */
    h = (int)syscall2(SYS_FILE_OPEN, FAMILY_DIR, FILE_READ | FILE_DIRECTORY);
    CHECK(h >= 0);
    struct file_entry e;
    int entries = 0;
    while (h >= 0 && syscall2(SYS_DIR_READ, h, &e) == 1)
        entries++;
    CHECK(entries == 2);                                    /* b and l */
    syscall1(SYS_HANDLE_CLOSE, h);
    CHECK(syscall2(SYS_FILE_OPEN, FAMILY_DIR "/b", FILE_READ | FILE_DIRECTORY) == -ENOTDIR);
    CHECK(syscall1(SYS_DIR_DELETE, FAMILY_DIR) == -ENOTEMPTY);
    char cwd[FILE_PATH_MAX];
    CHECK(syscall2(SYS_GETCWD, cwd, sizeof cwd) > 0);
    CHECK(syscall1(SYS_CHDIR, FAMILY_DIR) == 0);
    CHECK(syscall2(SYS_FILE_STAT, "b", &fi) == 0);
    CHECK(syscall2(SYS_GETCWD, buf, 4) == -ERANGE);
    CHECK(syscall1(SYS_CHDIR, cwd) == 0);
    CHECK(syscall1(SYS_CHDIR, FAMILY_DIR "/b") == -ENOTDIR);
    /* Owners and modes (root may). */
    CHECK(syscall2(SYS_CHMOD, FAMILY_DIR "/b", 0600) == 0);
    CHECK(syscall2(SYS_FILE_STAT, FAMILY_DIR "/b", &fi) == 0 && (fi.mode & 0777) == 0600);
    CHECK(syscall3(SYS_CHOWN, FAMILY_DIR "/b", 0, 0) == 0);
    struct fs_info fs;
    CHECK(syscall2(SYS_FS_INFO, "/tmp", &fs) == 0 && fs.total_bytes > 0);
    CHECK(syscall0(SYS_FS_SYNC) == 0);
    CHECK(syscall1(SYS_FILE_DELETE, FAMILY_DIR "/l") == 0);
    CHECK(syscall1(SYS_FILE_DELETE, FAMILY_DIR "/b") == 0);
    CHECK(syscall1(SYS_FILE_DELETE, FAMILY_DIR) == -EISDIR);
    CHECK(syscall1(SYS_DIR_DELETE, FAMILY_DIR) == 0);
}

static void check_system_and_people(void)
{
    struct system_info si;
    CHECK(syscall1(SYS_SYSTEM_INFO, &si) == 0 && si.processes > 0 && si.ram_managed > 0);
    static struct process_entry list[PROCESS_LIST_MAX];
    int64_t n = syscall2(SYS_PROCESS_LIST, list, PROCESS_LIST_MAX);
    CHECK(n > 0);
    bool found = false;
    for (int64_t i = 0; i < n; i++)
        found |= list[i].pid == syscall0(SYS_GETPID);
    CHECK(found);
    struct cpu_stats cpus[4];
    CHECK(syscall2(SYS_CPU_STATS, cpus, 4) > 0);
    struct account_entry me;
    CHECK(syscall1(SYS_IDENTITY, &me) == 0 && me.uid == 0 && strcmp(me.name, "root") == 0);
    static struct account_entry accounts[ACCOUNT_LIST_MAX];
    CHECK(syscall2(SYS_ACCOUNT_LIST, accounts, ACCOUNT_LIST_MAX) > 0);
    struct login_info li;
    CHECK(syscall4(SYS_LOGIN, LOGIN_INFO, 0, 0, &li) == 0);
    CHECK(syscall4(SYS_LOGIN, LOGIN_TRY, "root", "x", &li) == -EPERM);  /* not the login screen */
    struct memory_stats ms;
    CHECK(syscall2(SYS_STATS, STATS_MEMORY, &ms) == 0);
    struct process_details pd;
    CHECK(syscall3(SYS_STATS, STATS_PROCESS, syscall0(SYS_GETPID), &pd) == 0);
    CHECK(syscall3(SYS_STATS, STATS_PROCESS, 999999, &pd) == -ESRCH);
    struct security_status ss;
    CHECK(syscall2(SYS_SECURITY, SECURITY_STATUS, &ss) == 0);
    CHECK(syscall2(SYS_SECURITY, SECURITY_CHECK_EXEC, "/bin/hello") == 0);
    CHECK(syscall2(SYS_SECURITY, SECURITY_CHECK_EXEC, "/tmp/abiprobe-no-such") == -ENOENT);
    CHECK(syscall4(SYS_LOG, LOG_WRITE, LOG_INFO, "abiprobe: a line", 16) == 16);
    CHECK(syscall4(SYS_LOG, LOG_WRITE, 9, "x", 1) == -EINVAL);
    /* A '\0' ends the text: nothing after it is read (K889), so text that
     * ends just before a no-access page is taken whole, not -EFAULT. */
    char *two = memory_map_ex(NULL, 8192, MEMORY_READ | MEMORY_WRITE,
                              MEMORY_PRIVATE | MEMORY_ANONYMOUS, -1, 0, NULL);
    CHECK(two != NULL);
    if (two != NULL) {
        CHECK(memory_protect(two + 4096, 4096, MEMORY_NONE) == 0);
        static const char line[] = "abiprobe: at a page end";
        char *at = two + 4096 - sizeof line;
        for (size_t i = 0; i < sizeof line; i++)
            at[i] = line[i];
        CHECK(syscall4(SYS_LOG, LOG_WRITE, LOG_INFO, at, 200) == (int64_t)sizeof line - 1);
        two[4095] = 'x';                /* no '\0' before the page: a fault */
        CHECK(syscall4(SYS_LOG, LOG_WRITE, LOG_INFO, two + 4096 - 4, 200) == -EFAULT);
        memory_unmap_range(two, 8192);
    }
    CHECK(syscall4(SYS_INIT, INIT_LOG, 0, "x", 1) == -EPERM);   /* process 1 only */
    CHECK(syscall3(SYS_SESSION, SESSION_DESKTOP, 0, 0) == -EPERM); /* sessionk only */
    CHECK(syscall2(SYS_SCHED, SCHED_GET_PRIORITY, 0) == PRIORITY_NORMAL);
    CHECK(syscall2(SYS_SCHED, SCHED_SUSPEND, 0) == -EINVAL);    /* itself */
    CHECK(syscall2(SYS_SCHED, SCHED_GET_PRIORITY, 999999) == -ESRCH);
}

static void check_devices(void)
{
    /* What a program may ask about the hardware without owning it. */
    struct input_state is;
    CHECK(syscall1(SYS_INPUT_STATE, &is) == 0);
    struct input_config ic;
    CHECK(syscall2(SYS_INPUT_CONFIG, INPUT_CONFIG_GET, &ic) == 0);
    CHECK(ic.pointer_speed >= INPUT_SPEED_MIN && ic.pointer_speed <= INPUT_SPEED_MAX);
    /* Why a call would be refused (K436): this program is not the secure
     * screen, so the rule, its number and its words come back; and the
     * real call is refused by that very rule. */
    struct input_explain ie;
    CHECK(input_explain(INPUT_EXPLAIN_OPEN_SECURE, &ie) == 0);
    CHECK(ie.version == INPUT_EXPLAIN_VERSION && ie.size == sizeof ie);
    CHECK(ie.result == -EPERM && ie.reason == INPUT_REASON_NOT_SECURE_SCREEN);
    CHECK(strstr(ie.text, "secure screen") != NULL);
    CHECK(syscall1(SYS_INPUT_OPEN, INPUT_OPEN_SECURE) == -EPERM);
    /* SYS_INPUT_READ's count, checked before the handle (syscall.h). */
    struct input_event ev;
    CHECK(syscall4(SYS_INPUT_READ, -1, &ev, 0, 0) == 0);
    CHECK(syscall4(SYS_INPUT_READ, -1, &ev, (1u << 20) + 1, 0) == -EFAULT);
    CHECK(input_explain(77, &ie) == -EINVAL);
    struct display_info di;
    int64_t r = syscall1(SYS_DISPLAY_INFO, &di);
    CHECK(r == 0 || r == -ENODEV);
    struct audio_info ai;
    r = syscall2(SYS_AUDIO, AUDIO_INFO, &ai);
    CHECK(r == 0 || r == -ENODEV);
    CHECK(r != 0 || ai.volume <= AUDIO_VOLUME_MAX);
    CHECK(syscall2(SYS_AUDIO, AUDIO_SET_VOLUME, AUDIO_VOLUME_MAX + 1) == -EINVAL ||
          r == -ENODEV);
    struct net_status ns;
    CHECK(syscall2(SYS_NET, NET_STATUS, &ns) == 0);
    static struct volume_device vols[8];
    CHECK(syscall3(SYS_VOLUME, VOLUME_LIST, vols, 8) >= 0);
    CHECK(syscall3(SYS_VOLUME, VOLUME_EJECT, "/tmp", 0) == -EINVAL);    /* not ejectable */
    struct disk_status ds;
    CHECK(syscall2(SYS_DISK, DISK_STATUS, &ds) == 0);
    struct clipboard_item item = { .format = CLIPBOARD_TEXT, .data = (uint64_t)(uintptr_t)"abc",
                                   .size = 3 };
    int64_t seq = syscall3(SYS_CLIPBOARD_SET, &item, 1, 0);
    CHECK(seq > 0);
    struct clipboard_info cinfo;
    CHECK(syscall1(SYS_CLIPBOARD_INFO, &cinfo) == 0 && (uint64_t)seq == cinfo.sequence &&
          (cinfo.formats & (1u << CLIPBOARD_TEXT)));
    char text[8];
    uint64_t got_seq = 0;
    CHECK(syscall4(SYS_CLIPBOARD_GET, CLIPBOARD_TEXT, text, sizeof text, &got_seq) == 3 &&
          memcmp(text, "abc", 3) == 0 && got_seq == (uint64_t)seq);
    CHECK(syscall1(SYS_CLIPBOARD_CLEAR, (uint64_t)seq + 1) == -EAGAIN);
    CHECK(syscall1(SYS_CLIPBOARD_CLEAR, (uint64_t)seq) == 0);
    CHECK(syscall4(SYS_CLIPBOARD_GET, CLIPBOARD_TEXT, text, sizeof text, 0) == -ENOENT);
}

static void check_sockets(void)
{
    /* UDP over the loopback: one socket sends to the other. */
    int a = (int)syscall3(SYS_SOCKET, SOCKET_CREATE, SOCKET_DATAGRAM, 0);
    int b = (int)syscall3(SYS_SOCKET, SOCKET_CREATE, SOCKET_DATAGRAM, SOCKET_NONBLOCK);
    CHECK(a >= 0 && b >= 0);
    struct socket_address any = { .address = NET_IPV4(127, 0, 0, 1) }, where;
    CHECK(syscall3(SYS_SOCKET, SOCKET_BIND, b, &any) == 0);
    CHECK(syscall4(SYS_SOCKET, SOCKET_NAME, b, &where, 0) == 0 && where.port != 0);
    char buf[8];
    CHECK(syscall4(SYS_SOCKET, SOCKET_RECV, b, buf, sizeof buf) == -EAGAIN);
    CHECK(SC5(SYS_SOCKET, SOCKET_SENDTO, a, "hi", 2, &where) == 2);
    struct handle_wait w = { .handle = b, .wanted = HANDLE_READABLE };
    CHECK(syscall3(SYS_HANDLE_WAIT, &w, 1, 2000) == 1);
    struct socket_datagram d;
    CHECK(SC5(SYS_SOCKET, SOCKET_RECV_DATAGRAM, b, buf, 1, &d) == 1 &&
          d.length == 2 && (d.flags & SOCKET_DATAGRAM_TRUNCATED));
    CHECK(syscall4(SYS_SOCKET, SOCKET_NAME, b, &where, 1) == -ENOTCONN);
    CHECK(syscall3(SYS_SOCKET, SOCKET_CREATE, 99, 0) == -EINVAL);
    CHECK(syscall1(SYS_HANDLE_CLOSE, a) == 0 && syscall1(SYS_HANDLE_CLOSE, b) == 0);
}

static volatile int signal_seen;
static void on_usr1(int signal, struct signal_info *info, struct signal_context *context)
{
    (void)info;
    (void)context;
    signal_seen = signal;
}

static void check_signals_processes_memory(void)
{
    /* Signals: block, send to ourselves, pending, take it with a handler. */
    uint64_t set = 1ull << (SIGUSR1 - 1), old = 0, pending = 0;      /* bit n - 1 */
    CHECK(syscall4(SYS_SIGNAL, SIGNAL_MASK, SIGNAL_BLOCK, &set, &old) == 0);
    CHECK(syscall3(SYS_SIGNAL, SIGNAL_SEND, syscall0(SYS_GETPID), SIGUSR1) == 0);
    CHECK(syscall2(SYS_SIGNAL, SIGNAL_PENDING, &pending) == 0 && (pending & set));
    CHECK(signal_handle(SIGUSR1, on_usr1, 0) == 0);
    CHECK(syscall4(SYS_SIGNAL, SIGNAL_MASK, SIGNAL_UNBLOCK, &set, 0) == 0);
    CHECK(signal_seen == SIGUSR1);
    CHECK(syscall3(SYS_SIGNAL, SIGNAL_SEND, 999999, 0) == -ESRCH);
    CHECK(syscall3(SYS_SIGNAL, SIGNAL_SEND, syscall0(SYS_GETPID), SIGNAL_MAX + 1) == -EINVAL);
    struct signal_action ign = { .handler = SIGNAL_IGNORE };
    CHECK(syscall4(SYS_SIGNAL, SIGNAL_ACTION, SIGKILL, &ign, 0) == -EINVAL);
    CHECK(syscall4(SYS_SIGNAL, SIGNAL_ACTION, SIGUSR1, &ign, 0) == 0);
    /* A child: its handle, its status after it ended, the kill rules. */
    const char *argv[] = { "hello" };
    int64_t pid = syscall3(SYS_SPAWN, "hello", argv, 1);
    CHECK(pid > 0);
    int h = (int)syscall2(SYS_PROCESS, PROCESS_OPEN, pid);
    CHECK(h >= 0);
    int code = -1;
    CHECK(syscall3(SYS_WAIT, pid, &code, 0) == pid && code == 0);
    struct process_status st;
    CHECK(syscall3(SYS_PROCESS, PROCESS_STATUS, h, &st) == 0 &&
          st.state == PROCESS_STATUS_ENDED && st.exit_code == 0 && st.pid == pid);
    syscall1(SYS_HANDLE_CLOSE, h);
    CHECK(syscall2(SYS_PROCESS, PROCESS_OPEN, 999999) == -ESRCH);
    CHECK(syscall1(SYS_KILL, 999999) == -ESRCH);       /* own children only */
    CHECK(syscall1(SYS_PROCESS_END, syscall0(SYS_GETPID)) == -EINVAL);
    CHECK(syscall3(SYS_WAIT, -1, &code, WAIT_NO_HANG) == -ECHILD);
    /* A resource group: made, its stats, a child in it. */
    struct process_rgroup_limits lim = { .cpu_permille = 500 };
    memcpy(lim.name, "abiprobe", 9);
    int g = (int)syscall2(SYS_PROCESS, PROCESS_RGROUP_CREATE, &lim);
    CHECK(g >= 0);
    struct process_rgroup_stats rs;
    CHECK(syscall3(SYS_PROCESS, PROCESS_RGROUP_STATS, g, &rs) == 0);
    lim.cpu_permille = PROCESS_RGROUP_CPU_MAX + 1;
    lim.name[0] = '\0';
    CHECK(syscall3(SYS_PROCESS, PROCESS_RGROUP_LIMITS, g, &lim) == -EINVAL);
    syscall1(SYS_HANDLE_CLOSE, g);
    /* SYS_MEMORY: map, protect, advise, sync, unmap; and its errors. */
    struct memory_map_request req = { .length = 8192, .protection = MEMORY_READ | MEMORY_WRITE,
                                      .flags = MEMORY_PRIVATE | MEMORY_ANONYMOUS, .handle = -1 };
    int64_t at = syscall2(SYS_MEMORY, MEMORY_MAP, &req);
    CHECK(at > 0 && (at & 4095) == 0);
    if (at > 0) {
        ((volatile uint8_t *)(uintptr_t)at)[100] = 1;
        CHECK(syscall4(SYS_MEMORY, MEMORY_PROTECT, at, 4096, MEMORY_READ) == 0);
        CHECK(syscall4(SYS_MEMORY, MEMORY_ADVISE, at, 8192, MEMORY_ADVICE_DONT_NEED) == 0);
        CHECK(syscall4(SYS_MEMORY, MEMORY_PROTECT, at + 1, 4096, MEMORY_READ) == -EINVAL);
        CHECK(syscall3(SYS_MEMORY, MEMORY_UNMAP, at, 8192) == 0);
    }
    req.flags = MEMORY_ANONYMOUS;                       /* neither PRIVATE nor SHARED */
    CHECK(syscall2(SYS_MEMORY, MEMORY_MAP, &req) == -EINVAL);
    req.flags = MEMORY_PRIVATE | MEMORY_ANONYMOUS;
    req.length = 0;
    CHECK(syscall2(SYS_MEMORY, MEMORY_MAP, &req) == -EINVAL);
    CHECK(syscall2(SYS_MEMORY, MEMORY_MAP, (void *)0x10) == -EFAULT);
    /* SYS_PIPE: flags, what is waiting. */
    int ends[2];
    CHECK(syscall3(SYS_PIPE, PIPE_CREATE, ends, PIPE_NONBLOCK) == 0);
    CHECK(syscall2(SYS_PIPE, PIPE_GET_FLAGS, ends[0]) == PIPE_NONBLOCK);
    char c;
    CHECK(syscall3(SYS_FILE_READ, ends[0], &c, 1) == -EAGAIN);
    CHECK(syscall3(SYS_FILE_WRITE, ends[1], "xyz", 3) == 3);
    CHECK(syscall2(SYS_PIPE, PIPE_AVAILABLE, ends[0]) == 3);
    CHECK(syscall2(SYS_PIPE, PIPE_GET_FLAGS, 9999) == -EBADF);
    syscall1(SYS_HANDLE_CLOSE, ends[0]);
    /* No reader: SIGPIPE (which would end us, as on Linux), or with it
     * ignored, -EPIPE. */
    CHECK(signal_ignore(SIGPIPE) == 0);
    CHECK(syscall3(SYS_FILE_WRITE, ends[1], "x", 1) == -EPIPE);
    CHECK(signal_default(SIGPIPE) == 0);
    syscall1(SYS_HANDLE_CLOSE, ends[1]);
}

/* ------------------------------------------------- the reserved rule -- */
/*
 * One row per place the ABI says "0": the call, its five arguments, and
 * what is non-zero in it. Everything else in the row is a valid call, so
 * the only reason to refuse it is the rule. Where a call that is wrongly
 * taken would change something (a volume, the clock's zone, an input
 * setting), the row passes the values in force, so it changes nothing.
 *
 * Handles and addresses made at run time are named by tokens (Z_*) and
 * filled in just before the call. Rows that need a struct point at one
 * of the static requests below, filled in by reserved_prepare().
 */
#define Z_TOKEN         0x5a5a5a5a00000000ull
#define Z_SHM           (Z_TOKEN | 1)       /* a shared memory handle        */
#define Z_PIPE_READ     (Z_TOKEN | 2)       /* a pipe's read end             */
#define Z_FILE          (Z_TOKEN | 3)       /* a file open for read + write  */
#define Z_UDP           (Z_TOKEN | 4)       /* a UDP socket                  */
#define Z_STREAM        (Z_TOKEN | 5)       /* a sound stream                */
#define Z_RGROUP        (Z_TOKEN | 6)       /* a resource group              */
#define Z_PAGE          (Z_TOKEN | 7)       /* a fresh page of our own       */
#define Z_SELF          (Z_TOKEN | 8)       /* our pid                       */
#define Z_VOLUME        (Z_TOKEN | 9)       /* the master volume now         */
#define Z_MUTE          (Z_TOKEN | 10)      /* muted now (0/1)               */
#define Z_PORT          (Z_TOKEN | 11)      /* a message port of our own     */
#define Z_PAGE2         (Z_TOKEN | 12)      /* a spare page, for MEMORY_UNMAP's
                                               control to unmap (K462)       */
#define Z_TOKENS        13

#define P(x)            ((uint64_t)(uintptr_t)(x))
#define ZPATH           "/tmp/abiprobe-zero.txt"
#define ZLINK           "/tmp/abiprobe-zero.lnk"
#define ZREAD           "/tmp/abiprobe-zero.rd"     /* a symbolic link kept for the run */

static uint8_t z_out[16384] __attribute__((aligned(64)));   /* any answer */
static struct handle_wait z_wait;
static struct clipboard_item z_clip, z_clip_ok;
static struct console_mode z_console;
static struct display_frame z_frame;
/* A handle number nobody has: SYS_DISPLAY_PRESENT checks the frame before
 * the handle, so the row needs no display, and its control is -EBADF. */
#define Z_NO_HANDLE     0x7fff
static struct file_lock z_lock;
static int32_t z_ends[2];
static struct pipe_spawn z_pipe_spawn;
static struct process_spawn z_spawn;
static struct process_spawn_env z_rspawn;
static struct process_rgroup_limits z_rgroup, z_rlimits;
static struct process_spawned z_spawned;
static struct signal_action z_action_reserved, z_action_flags;
static struct signal_stack z_altstack;
static struct memory_map_request z_map_ok, z_map_flags;
static struct clock_zone z_zone;
static struct audio_stream_config z_stream_ok, z_stream_reserved, z_stream_flags;
static struct input_config z_input_reserved, z_input_flags;
static struct input_explain z_input_explain;           /* K436 */
static struct socket_address z_bind, z_to;
static struct net_fw_explain z_explain_reserved, z_explain_flags;
static struct net_fw_rule2 z_rule;
static struct net_wifi_known z_known;
static struct net_fw_network z_network;
static struct disk_keep_request z_keep;
static struct net_wifi_connect z_connect_reserved, z_connect_flags;
static struct net_fw_rule z_fw_reserved, z_fw_reserved2, z_fw_remove;
static struct thread_create z_thread_flags, z_thread_reserved;
static const char *const z_hello[] = { "hello" };
static uint8_t z_stack[16384] __attribute__((aligned(16)));

/* A control row's thread: it ends at once (no TLS, so only system calls). */
__attribute__((noreturn)) static void z_thread_entry(void *argument)
{
    (void)argument;
    syscall3(SYS_THREAD, THREAD_EXIT, 0, 0);
    __builtin_unreachable();
}
static const char *const z_env[] = { "A=1" };
static uint64_t z_tokens[Z_TOKENS];

/*
 * A row: the call with the rule broken in one place, and how to mend it.
 * `arg` >= 0: argument a[arg] is the non-zero one, `good` its valid value
 * (0, or the flags without the unknown bit). `arg` < 0: the request's
 * field at `field` (`width` bytes) is, and `good` is its valid value.
 * The mended call is made too (the CONTROL): it must NOT be -EINVAL, or
 * the row's -EINVAL proved nothing. Rows whose mended call would change
 * the system for good go without a control (`control` false), each
 * saying why where it stands (K462). Those are the only ones: a row whose
 * control was merely awkward got one, made harmless (a spare page to
 * unmap, a network to forget that was never Home).
 */
struct zero_case {
    const char *what;
    uint32_t    number;
    uint64_t    a[5];
    int8_t      arg;
    uint8_t     width;
    bool        control;
    uint64_t    good;
    void       *field;
};

#define ZA(what, nr, k, good, ...) \
    { what, nr, { __VA_ARGS__ }, k, 0, true, good, NULL }
#define ZF(what, nr, fld, good, ...) \
    { what, nr, { __VA_ARGS__ }, -1, sizeof(fld), true, good, &(fld) }
#define ZA_NOCTL(what, nr, k, good, ...) \
    { what, nr, { __VA_ARGS__ }, k, 0, false, good, NULL }
#define ZF_NOCTL(what, nr, fld, good, ...) \
    { what, nr, { __VA_ARGS__ }, -1, sizeof(fld), false, good, &(fld) }

static const struct zero_case zero_cases[] = {
    /* abi/syscall.h */
    ZA("SYS_WAIT flags", SYS_WAIT, 2, 0, (uint64_t)-1, 0, 1u << 5),
    ZA("SYS_SHM_MAP flags", SYS_SHM_MAP, 1, MAP_READ, Z_SHM, MAP_READ | (1u << 9)),
    ZA("SYS_PORT_SEND attach rights", SYS_PORT_SEND, 4, RIGHT_READ,
       Z_PORT, P(z_out), 4, Z_SHM, RIGHT_READ | (1u << 9)),
    ZF("SYS_HANDLE_WAIT reserved", SYS_HANDLE_WAIT, z_wait.reserved, 0, P(&z_wait), 1, 0),
    ZF("SYS_CLIPBOARD_SET item reserved", SYS_CLIPBOARD_SET, z_clip.reserved, 0, P(&z_clip), 1, 0),
    ZA("SYS_CLIPBOARD_SET flags", SYS_CLIPBOARD_SET, 2, 0, P(&z_clip_ok), 1, 1u << 5),
    ZA("SYS_CONSOLE_READ flags", SYS_CONSOLE_READ, 2, CONSOLE_READ_TIMEOUT,
       P(z_out), 0, CONSOLE_READ_TIMEOUT | (1u << 5), 0),     /* 0 bytes: no wait */
    ZA("SYS_CONSOLE_MODE GET handle", SYS_CONSOLE_MODE, 2, 0, CONSOLE_MODE_GET, P(z_out), 3),
    /* No control: mended, a program that isn't in its console's
     * foreground (we run with none) waits until it is - for ever here. */
    ZF_NOCTL("SYS_CONSOLE_MODE SET reserved", SYS_CONSOLE_MODE, z_console.reserved, 0,
             CONSOLE_MODE_SET, P(&z_console), 0),
    ZA("SYS_INPUT_OPEN flags", SYS_INPUT_OPEN, 0, 0, 1u << 5),
    ZA("SYS_DISPLAY_OPEN flags", SYS_DISPLAY_OPEN, 0, 0, 1u << 5, P(z_out)),
    ZF("SYS_DISPLAY_PRESENT frame reserved", SYS_DISPLAY_PRESENT, z_frame.reserved, 0,
       Z_NO_HANDLE, P(&z_frame), 0, 0),                                         /* K462 */
    ZA("SYS_FILE_OPEN flags", SYS_FILE_OPEN, 1, FILE_READ, P(ZPATH), FILE_READ | (1u << 12)),
    ZA("LINK_SYMLINK c", SYS_LINK, 3, 0, LINK_SYMLINK, P("x"), P(ZLINK), 1),
    ZA("LINK_HARD c", SYS_LINK, 3, 0, LINK_HARD, P(ZPATH), P(ZLINK), 1),
    ZA("LINK_LSTAT c", SYS_LINK, 3, 0, LINK_LSTAT, P(ZPATH), P(z_out), 1),
    /* K461: the registers past an operation's arguments, for the calls
     * APPS-SDK.md lists as refusing them (the others ignore them). */
    ZA("LINK_SYMLINK a5", SYS_LINK, 4, 0, LINK_SYMLINK, P("x"), P(ZLINK), 0, 1),
    ZA("LINK_HARD a5", SYS_LINK, 4, 0, LINK_HARD, P(ZPATH), P(ZLINK), 0, 1),
    ZA("LINK_LSTAT a5", SYS_LINK, 4, 0, LINK_LSTAT, P(ZPATH), P(z_out), 0, 1),
    ZA("LINK_READ a5", SYS_LINK, 4, 0, LINK_READ, P(ZREAD), P(z_out), sizeof z_out, 1),
    ZF("FILE_LOCK_TRY flags", SYS_LOCK, z_lock.reserved, 0, FILE_LOCK_TRY, Z_FILE, P(&z_lock)),
    /* abi/pipe.h */
    ZA("PIPE_CREATE flags", SYS_PIPE, 2, 0, PIPE_CREATE, P(z_ends), 1u << 5),
    ZA("PIPE_SET_FLAGS flags", SYS_PIPE, 2, 0, PIPE_SET_FLAGS, Z_PIPE_READ, 1u << 5),
    ZF("PIPE_SPAWN flags", SYS_PIPE, z_pipe_spawn.flags, 0, PIPE_SPAWN, P(&z_pipe_spawn)),
    /* abi/process.h */
    ZF("PROCESS_SPAWN flags", SYS_PROCESS, z_spawn.flags, 0, PROCESS_SPAWN, P(&z_spawn),
       P(&z_spawned)),
    ZF("PROCESS_RGROUP_CREATE reserved", SYS_PROCESS, z_rgroup.reserved, 0,
       PROCESS_RGROUP_CREATE, P(&z_rgroup)),
    ZF("PROCESS_RGROUP_LIMITS reserved", SYS_PROCESS, z_rlimits.reserved, 0,
       PROCESS_RGROUP_LIMITS, Z_RGROUP, P(&z_rlimits)),
    ZF("PROCESS_RGROUP_SPAWN envp", SYS_PROCESS, z_rspawn.envp, 0,
       PROCESS_RGROUP_SPAWN, P(&z_rspawn), Z_RGROUP, P(&z_spawned)),
    /* abi/thread.h */
    ZF("THREAD_CREATE_EX flags", SYS_THREAD, z_thread_flags.flags, 0,
       THREAD_CREATE_EX, P(&z_thread_flags)),
    ZF("THREAD_CREATE_EX reserved", SYS_THREAD, z_thread_reserved.reserved, 0,
       THREAD_CREATE_EX, P(&z_thread_reserved)),
    ZA("FUTEX_WAIT_NS flags", SYS_FUTEX, 4, 0, FUTEX_WAIT_NS, P(z_out), 1, 0, 1ull << 36),
    ZA("FUTEX_REQUEUE compare bits", SYS_FUTEX, 4, 0, FUTEX_REQUEUE, P(z_out), 0, P(z_out + 64),
       2ull << 32),
    /* abi/signal.h */
    ZF("SIGNAL_ACTION reserved", SYS_SIGNAL, z_action_reserved.reserved, 0,
       SIGNAL_ACTION, SIGUSR1, P(&z_action_reserved), 0),
    ZF("SIGNAL_ACTION flags", SYS_SIGNAL, z_action_flags.flags, 0,
       SIGNAL_ACTION, SIGUSR1, P(&z_action_flags), 0),
    ZF("SIGNAL_ALTSTACK flags", SYS_SIGNAL, z_altstack.flags, 0,
       SIGNAL_ALTSTACK, P(&z_altstack), 0),
    /* abi/memory.h */
    ZA("MEMORY_MAP b", SYS_MEMORY, 2, 0, MEMORY_MAP, P(&z_map_ok), 1, 0),
    ZA("MEMORY_MAP c", SYS_MEMORY, 3, 0, MEMORY_MAP, P(&z_map_ok), 0, 1),
    ZF("MEMORY_MAP flags", SYS_MEMORY, z_map_flags.flags, MEMORY_PRIVATE | MEMORY_ANONYMOUS,
       MEMORY_MAP, P(&z_map_flags), 0, 0),
    ZA("MEMORY_UNMAP c", SYS_MEMORY, 3, 0, MEMORY_UNMAP, Z_PAGE2, 4096, 1),
    ZA("MEMORY_PROTECT protection", SYS_MEMORY, 3, MEMORY_READ | MEMORY_WRITE,
       MEMORY_PROTECT, Z_PAGE, 4096, MEMORY_READ | MEMORY_WRITE | (1u << 5)),
    ZA("MEMORY_SYNC flags", SYS_MEMORY, 3, 0, MEMORY_SYNC, Z_PAGE, 4096, 1u << 5),
    ZA("MEMORY_ADVISE advice", SYS_MEMORY, 3, MEMORY_ADVICE_NORMAL, MEMORY_ADVISE, Z_PAGE, 4096, 99),
    ZA("MEMORY_SHM_SIZE b", SYS_MEMORY, 2, 0, MEMORY_SHM_SIZE, Z_SHM, 1, 0),
    ZA("MEMORY_SHM_SIZE c", SYS_MEMORY, 3, 0, MEMORY_SHM_SIZE, Z_SHM, 0, 1),
    /* abi/clock.h */
    ZA("CLOCK_OP_SLEEP flags", SYS_CLOCK, 2, 0, CLOCK_OP_SLEEP, CLOCK_ID_MONOTONIC, 1u << 5, 0, 0),
    /* No control: mended, the zone would be marked chosen by the person
     * and written to disk (clock_set_zone), for good. */
    ZF_NOCTL("CLOCK_OP_SET_ZONE reserved", SYS_CLOCK, z_zone.reserved, 0,
             CLOCK_OP_SET_ZONE, P(&z_zone)),
    /* abi/audio.h: "an argument an op doesn't use must be 0" */
    ZA("AUDIO_INFO b", SYS_AUDIO, 2, 0, AUDIO_INFO, P(z_out), 1, 0),
    ZA("AUDIO_INFO c", SYS_AUDIO, 3, 0, AUDIO_INFO, P(z_out), 0, 1),
    ZA("AUDIO_SET_VOLUME b", SYS_AUDIO, 2, 0, AUDIO_SET_VOLUME, Z_VOLUME, 1, 0),
    ZA("AUDIO_SET_MUTE c", SYS_AUDIO, 3, 0, AUDIO_SET_MUTE, Z_MUTE, 0, 1),
    ZA("AUDIO_PLAY c", SYS_AUDIO, 3, 0, AUDIO_PLAY, P(z_out), 4, 1),
    ZA("AUDIO_STOP a", SYS_AUDIO, 1, 0, AUDIO_STOP, 1, 0, 0),
    ZA("AUDIO_FADE_OUT b", SYS_AUDIO, 2, 0, AUDIO_FADE_OUT, 0, 1, 0),
    ZA("AUDIO_STREAM_OPEN b", SYS_AUDIO, 2, 0, AUDIO_STREAM_OPEN, P(&z_stream_ok), 1, 0),
    ZF("AUDIO_STREAM_OPEN reserved", SYS_AUDIO, z_stream_reserved.reserved[1], 0,
       AUDIO_STREAM_OPEN, P(&z_stream_reserved), 0, 0),
    ZF("AUDIO_STREAM_OPEN flags", SYS_AUDIO, z_stream_flags.flags, 0,
       AUDIO_STREAM_OPEN, P(&z_stream_flags), 0, 0),
    ZA("AUDIO_STREAM_WRITE d", SYS_AUDIO, 4, 0, AUDIO_STREAM_WRITE, Z_STREAM, P(z_out), 4, 1u << 5),
    ZA("AUDIO_STREAM_PAUSE c", SYS_AUDIO, 3, 0, AUDIO_STREAM_PAUSE, Z_STREAM, 0, 1),
    ZA("AUDIO_STREAM_FLUSH c", SYS_AUDIO, 3, 0, AUDIO_STREAM_FLUSH, Z_STREAM, 0, 1),
    ZA("AUDIO_STREAM_DRAIN c", SYS_AUDIO, 3, 0, AUDIO_STREAM_DRAIN, Z_STREAM, 0, 1),
    ZA("AUDIO_STREAM_VOLUME d", SYS_AUDIO, 4, 0, AUDIO_STREAM_VOLUME, Z_STREAM, 100, 0, 1),
    ZA("AUDIO_STREAM_STATUS c", SYS_AUDIO, 3, 0, AUDIO_STREAM_STATUS, Z_STREAM, P(z_out), 1),
    ZA("AUDIO_PROGRAMS c", SYS_AUDIO, 3, 0, AUDIO_PROGRAMS, P(z_out), 4, 1),
    ZA("AUDIO_PROGRAM_VOLUME d", SYS_AUDIO, 4, 0, AUDIO_PROGRAM_VOLUME, Z_SELF, 100, 0, 1),
    ZA("AUDIO_INFO b", SYS_AUDIO, 2, 0, AUDIO_INFO, P(z_out), 1),       /* K461 */
    ZA("AUDIO_INFO d", SYS_AUDIO, 4, 0, AUDIO_INFO, P(z_out), 0, 0, 1),
    /* abi/stats.h */
    ZA("STATS_MEMORY b", SYS_STATS, 2, 0, STATS_MEMORY, P(z_out), 1),
    ZA("STATS_SCHED b", SYS_STATS, 2, 0, STATS_SCHED, P(z_out), 1),
    ZA("STATS_MEMORY a4", SYS_STATS, 3, 0, STATS_MEMORY, P(z_out), 0, 1),       /* K461 */
    ZA("STATS_MEMORY a5", SYS_STATS, 4, 0, STATS_MEMORY, P(z_out), 0, 0, 1),
    /* abi/hwinfo.h: "a non-zero unused argument or index" */
    ZA("HWINFO_SYSTEM index", SYS_HWINFO, 3, 0, HWINFO_SYSTEM, P(z_out), sizeof z_out, 1),
    ZA("HWINFO_SYSTEM a5", SYS_HWINFO, 4, 0,                                   /* K461 */
       HWINFO_SYSTEM, P(z_out), sizeof z_out, 0, 1),
    /* abi/volume.h (K461): the fourth and fifth registers */
    ZA("VOLUME_LIST a4", SYS_VOLUME, 3, 0, VOLUME_LIST, P(z_out), 8, 1),
    ZA("VOLUME_LIST a5", SYS_VOLUME, 4, 0, VOLUME_LIST, P(z_out), 8, 0, 1),
    /* SYS_ACCOUNT (abi/syscall.h, G8d stage 4): the fifth register, and an
     * op with high bits that must not alias a real one */
    ZA("ACCOUNT_STATUS a5", SYS_ACCOUNT, 4, 0,
       ACCOUNT_STATUS, 0, P(z_out), sizeof(struct account_status), 1),
    ZA("ACCOUNT_STATUS op high bits", SYS_ACCOUNT, 0, ACCOUNT_STATUS,
       ACCOUNT_STATUS | (1ull << 32), 0, P(z_out), sizeof(struct account_status)),
    /* abi/disk.h */
    ZA("DISK_STATUS b", SYS_DISK, 2, 0, DISK_STATUS, P(z_out), 1),
    ZA("DISK_REFRESH a", SYS_DISK, 1, 0, DISK_REFRESH, 1, 0),
    ZA("DISK_REFRESH b", SYS_DISK, 2, 0, DISK_REFRESH, 0, 1),
    ZA("DISK_CANCEL b", SYS_DISK, 2, 0, DISK_CANCEL, 999999, 1),
    /* No controls: mended, the first answers "Keep files on this stick?"
     * for this boot (later logins aren't asked); the second would start
     * setting the stick up. */
    ZA_NOCTL("DISK_KEEP_CHOOSE b", SYS_DISK, 2, 0, DISK_KEEP_CHOOSE, DISK_KEEP_NOT_NOW, 1),
    ZF_NOCTL("DISK_KEEP_START reserved", SYS_DISK, z_keep.reserved, 0,
             DISK_KEEP_START, P(&z_keep)),
    ZA("DISK_KEEP_STATUS b", SYS_DISK, 2, 0, DISK_KEEP_STATUS, P(z_out), 1),
    ZA("DISK_STATUS a4", SYS_DISK, 3, 0, DISK_STATUS, P(z_out), 0, 1),         /* K461 */
    ZA("DISK_STATUS a5", SYS_DISK, 4, 0, DISK_STATUS, P(z_out), 0, 0, 1),
    /* abi/input.h */
    ZF("INPUT_CONFIG_SET reserved", SYS_INPUT_CONFIG, z_input_reserved.reserved, 0,
       INPUT_CONFIG_SET, P(&z_input_reserved)),
    ZF("INPUT_CONFIG_SET flags", SYS_INPUT_CONFIG, z_input_flags.flags, 0,
       INPUT_CONFIG_SET, P(&z_input_flags)),
    ZA("INPUT_CONFIG_GET a3", SYS_INPUT_CONFIG, 2, 0, INPUT_CONFIG_GET, P(z_out), 1), /* K461 */
    ZA("INPUT_CONFIG_GET a5", SYS_INPUT_CONFIG, 4, 0, INPUT_CONFIG_GET, P(z_out), 0, 0, 1),
    ZF("INPUT_CONFIG_EXPLAIN reserved", SYS_INPUT_CONFIG, z_input_explain.reserved, 0,
       INPUT_CONFIG_EXPLAIN, P(&z_input_explain)),                              /* K436 */
    /* abi/socket.h */
    ZA("SOCKET_CREATE flags", SYS_SOCKET, 2, 0, SOCKET_CREATE, SOCKET_DATAGRAM, 1u << 5),
    ZF("SOCKET_BIND reserved", SYS_SOCKET, z_bind.reserved, 0, SOCKET_BIND, Z_UDP, P(&z_bind)),
    ZF("SOCKET_SENDTO reserved", SYS_SOCKET, z_to.reserved, 0,
       SOCKET_SENDTO, Z_UDP, P(z_out), 1, P(&z_to)),
    ZF("SOCKET_CONNECT reserved", SYS_SOCKET, z_to.reserved, 0, SOCKET_CONNECT, Z_UDP, P(&z_to)),
    /* abi/net.h */
    ZA("NET_WIFI_LOG flags", SYS_NET, 3, 0, NET_WIFI_LOG, P(z_out), sizeof z_out, 1u << 7),
    ZF("NET_WIFI_KNOWN_SET flags", SYS_NET, z_known.flags, 0, NET_WIFI_KNOWN_SET, P(&z_known)),
    /* No controls: mended, Wi-Fi would leave the network it is on to look
     * for one called "abiprobe-none". */
    ZF_NOCTL("NET_WIFI_CONNECT reserved", SYS_NET, z_connect_reserved.reserved[7], 0,
             NET_WIFI_CONNECT, P(&z_connect_reserved)),
    ZF_NOCTL("NET_WIFI_CONNECT flags", SYS_NET, z_connect_flags.flags, 0,
             NET_WIFI_CONNECT, P(&z_connect_flags)),
    ZF("NET_FW_ADD reserved", SYS_NET, z_fw_reserved.reserved, 0, NET_FW_ADD, P(&z_fw_reserved)),
    ZF("NET_FW_ADD reserved2", SYS_NET, z_fw_reserved2.reserved2, 0,
       NET_FW_ADD, P(&z_fw_reserved2)),
    ZF("NET_FW_REMOVE reserved", SYS_NET, z_fw_remove.reserved, 0, NET_FW_REMOVE, P(&z_fw_remove)),
    ZF("NET_FW_NETWORK_SET reserved", SYS_NET, z_network.reserved[7], 0,
       NET_FW_NETWORK_SET, P(&z_network)),
    ZF("NET_FW_EXPLAIN reserved", SYS_NET, z_explain_reserved.reserved, 0,
       NET_FW_EXPLAIN, P(&z_explain_reserved)),
    ZF("NET_FW_EXPLAIN flags", SYS_NET, z_explain_flags.flags, 0,
       NET_FW_EXPLAIN, P(&z_explain_flags)),
    ZF("NET_FW_RULE_ADD reserved", SYS_NET, z_rule.reserved[15], 0, NET_FW_RULE_ADD, P(&z_rule)),
    /* abi/syscall.h, SYS_POWER_POLICY: these two take no argument */
    /* Mended: -EALREADY, no question is asked (-ENODEV without AML). */
    ZA("POWER_POLICY_BUTTON_SHOWN a", SYS_POWER_POLICY, 1, 0, POWER_POLICY_BUTTON_SHOWN, 1),
    ZA("POWER_POLICY_BUTTON_CANCEL a", SYS_POWER_POLICY, 1, 0, POWER_POLICY_BUTTON_CANCEL, 1),
    ZA("POWER_POLICY_BUTTON_CANCEL d", SYS_POWER_POLICY, 4, 0,                 /* K461 */
       POWER_POLICY_BUTTON_CANCEL, 0, 0, 0, 1),
    /* abi/clock.h (K461): CLOCK_OP_ZONE takes only its pointer */
    ZA("CLOCK_OP_ZONE d", SYS_CLOCK, 4, 0, CLOCK_OP_ZONE, P(z_out), 0, 0, 1),
    /* abi/security.h; no controls: the mended call would trust /tmp */
    ZA_NOCTL("SECURITY_ALLOW flags", SYS_SECURITY, 2, 0, SECURITY_ALLOW, P("/tmp"), 1u << 5),
    /* Audit 6: high bits were cut off, not refused */
    ZA_NOCTL("SECURITY_ALLOW flags high bits", SYS_SECURITY, 2, 0, SECURITY_ALLOW, P("/tmp"),
             1ull << 32),
    ZA("LOGIN_INFO op high bits", SYS_LOGIN, 0, LOGIN_INFO,
       LOGIN_INFO | (1ull << 32), 0, 0, P(z_out)),
    /* K461; the mended call would fold the person's randomness in */
    ZA_NOCTL("SECURITY_RANDOM_FOLD d", SYS_SECURITY, 4, 0, SECURITY_RANDOM_FOLD, 0, 0, 0, 1),
};

/* Fill in the requests: each valid but for its one non-zero place. */
static bool reserved_prepare(void)
{
    int fd = file_open(ZPATH, FILE_READ | FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    file_delete(ZREAD);                 /* left by an earlier run, if any */
    if (syscall4(SYS_LINK, LINK_SYMLINK, "x", ZREAD, 0) != 0) {
        printf("abiprobe reserved: can't make the link %s\n", ZREAD);
        return false;
    }
    int ends[2];
    int error = 0;
    void *page = memory_map_ex(NULL, 4096, MEMORY_READ | MEMORY_WRITE,
                               MEMORY_PRIVATE | MEMORY_ANONYMOUS, -1, 0, &error);
    void *page2 = memory_map_ex(NULL, 4096, MEMORY_READ | MEMORY_WRITE,
                                MEMORY_PRIVATE | MEMORY_ANONYMOUS, -1, 0, &error);
    if (fd < 0 || pipe_create(ends, 0) != 0 || page == NULL || page2 == NULL) {
        printf("abiprobe reserved: can't set up (file %d, page %p, %p)\n", fd, page, page2);
        return false;
    }
    z_tokens[Z_PAGE2 & 0xff] = P(page2);
    /* The frame must be the screen's size, or it is -EINVAL for that. */
    struct display_info screen;
    memset(&screen, 0, sizeof screen);
    syscall1(SYS_DISPLAY_INFO, &screen);
    z_frame = (struct display_frame){ .pixels = (const uint32_t *)z_out, .width = screen.width,
                                      .height = screen.height, .stride = screen.width,
                                      .reserved = 1 };
    z_tokens[Z_SHM & 0xff] = (uint64_t)shm_create(4096);
    z_tokens[Z_PIPE_READ & 0xff] = (uint64_t)ends[0];
    z_tokens[Z_FILE & 0xff] = (uint64_t)fd;
    z_tokens[Z_UDP & 0xff] = (uint64_t)socket_create(SOCKET_DATAGRAM, 0);
    z_tokens[Z_PAGE & 0xff] = P(page);
    z_tokens[Z_SELF & 0xff] = (uint64_t)getpid();
    struct audio_info info;
    memset(&info, 0, sizeof info);
    syscall2(SYS_AUDIO, AUDIO_INFO, &info);
    z_tokens[Z_VOLUME & 0xff] = info.volume;
    z_tokens[Z_MUTE & 0xff] = (info.flags & AUDIO_FLAG_MUTED) ? 1 : 0;

    z_wait = (struct handle_wait){ .handle = ends[0], .wanted = HANDLE_READABLE, .reserved = 1 };
    z_clip_ok = (struct clipboard_item){ .format = CLIPBOARD_TEXT, .data = P("abc"), .size = 3 };
    z_clip = z_clip_ok;
    z_clip.reserved = 1;
    z_console = (struct console_mode){ .flags = CONSOLE_MODE_DEFAULT, .min = 1, .reserved = 1 };
    z_lock = (struct file_lock){ .type = FILE_LOCK_SHARED, .reserved = 1u << 5 };  /* unknown */
    z_pipe_spawn = (struct pipe_spawn){ .program = P("hello"), .argv = P(z_hello), .argc = 1,
                                        .std = { PIPE_SPAWN_INHERIT, PIPE_SPAWN_INHERIT,
                                                 PIPE_SPAWN_INHERIT }, .flags = 1 };
    z_spawn = (struct process_spawn){ .program = P("hello"), .argv = P(z_hello), .argc = 1,
                                      .std = { PIPE_SPAWN_INHERIT, PIPE_SPAWN_INHERIT,
                                               PIPE_SPAWN_INHERIT },
                                      .flags = 1u << 8, .uid = PROCESS_SPAWN_SAME_ACCOUNT,
                                      .gid = PROCESS_SPAWN_SAME_ACCOUNT };
    z_rspawn.spawn = z_spawn;
    z_rspawn.spawn.flags = 0;
    z_rspawn.envp = P(z_env);           /* without PROCESS_SPAWN_ENVIRONMENT */
    z_rspawn.envc = 0;
    struct process_rgroup_limits ok = { .cpu_permille = 1000 };
    memcpy(ok.name, "abiprobe", 9);
    z_tokens[Z_RGROUP & 0xff] = (uint64_t)syscall2(SYS_PROCESS, PROCESS_RGROUP_CREATE, &ok);
    z_rgroup = (struct process_rgroup_limits){ .cpu_permille = 1000, .reserved = 1 };
    z_rlimits = z_rgroup;
    z_action_reserved = (struct signal_action){ .handler = SIGNAL_IGNORE, .reserved = 1 };
    z_action_flags = (struct signal_action){ .handler = SIGNAL_IGNORE, .flags = 1u << 9 };
    z_altstack = (struct signal_stack){ .base = P(z_out), .size = sizeof z_out,
                                        .flags = 1u << 4 };
    z_map_ok = (struct memory_map_request){ .length = 4096, .protection = MEMORY_READ,
                                            .flags = MEMORY_PRIVATE | MEMORY_ANONYMOUS,
                                            .handle = -1 };
    z_map_flags = z_map_ok;
    z_map_flags.flags |= 1u << 9;
    syscall2(SYS_CLOCK, CLOCK_OP_ZONE, &z_zone);
    z_zone.flags = 0;
    z_zone.reserved = 1;
    z_stream_flags = (struct audio_stream_config){ .format = AUDIO_FORMAT_S16, .channels = 2,
                                                   .rate = 48000, .volume = 100,
                                                   .flags = 1u << 5 };
    z_stream_reserved = z_stream_flags;
    z_stream_reserved.flags = 0;
    z_stream_reserved.reserved[1] = 1;
    z_stream_ok = z_stream_reserved;
    z_stream_ok.reserved[1] = 0;
    z_tokens[Z_STREAM & 0xff] = (uint64_t)syscall2(SYS_AUDIO, AUDIO_STREAM_OPEN, &z_stream_ok);
    syscall2(SYS_INPUT_CONFIG, INPUT_CONFIG_GET, &z_input_reserved);
    z_input_flags = z_input_reserved;
    z_input_reserved.reserved = 1;
    z_input_flags.flags |= 1u << 5;
    z_input_explain = (struct input_explain){ .question = INPUT_EXPLAIN_CONFIGURE, .reserved = 1 };
    z_bind = (struct socket_address){ .address = NET_IPV4(127, 0, 0, 1), .reserved = 1 };
    z_to = (struct socket_address){ .address = NET_IPV4(127, 0, 0, 1), .port = 9, .reserved = 1 };
    z_explain_reserved = (struct net_fw_explain){ .direction = NET_FW_IN,
                                                  .protocol = NET_FW_PROTO_TCP, .port = 80,
                                                  .peer = NET_IPV4(10, 0, 2, 2), .reserved = 1 };
    z_explain_flags = z_explain_reserved;
    z_explain_flags.reserved = 0;
    z_explain_flags.flags = 1u << 9;
    z_rule = (struct net_fw_rule2){ .action = NET_FW_BLOCK, .direction = NET_FW_IN,
                                    .protocol = NET_FW_PROTO_TCP, .port_first = 65001,
                                    .port_last = 65001, .profiles = NET_FW_PROFILE_ALL };
    z_rule.reserved[15] = 1;
    /* A saved network nobody has: mended, the answer is -ENOENT. */
    z_known = (struct net_wifi_known){ .ssid = "abiprobe-none", .ssid_len = 13,
                                       .flags = 1u << 20 };
    z_connect_reserved = (struct net_wifi_connect){ .ssid = "abiprobe-none", .ssid_len = 13 };
    z_connect_flags = z_connect_reserved;
    z_connect_reserved.reserved[7] = 1;
    z_connect_flags.flags = 1u << 9;
    z_fw_reserved = (struct net_fw_rule){ .protocol = NET_FW_PROTO_TCP, .port_first = 65002,
                                          .port_last = 65002 };
    z_fw_reserved2 = z_fw_reserved;
    z_fw_remove = z_fw_reserved;
    z_fw_reserved.reserved = 1;
    z_fw_reserved2.reserved2 = 1;
    z_fw_remove.port_first = z_fw_remove.port_last = 65003;   /* never added */
    z_fw_remove.reserved = 1;
    z_tokens[Z_PORT & 0xff] = (uint64_t)syscall0(SYS_PORT_CREATE);
    /* Forget a network that was never Home: mended, -ENOENT, and nothing
     * is written (K462: marking it Home would save it in firewall.conf). */
    z_network = (struct net_fw_network){ .gateway_mac = { 2, 0, 0, 0, 0, 1 },
                                         .profile = NET_FW_PROFILE_PUBLIC };
    z_network.reserved[7] = 1;
    z_keep = (struct disk_keep_request){ .reserved = 1 };      /* password "" */
    z_thread_flags = (struct thread_create){ .entry = P(z_thread_entry),
                                             .stack_top = P(z_stack + sizeof z_stack),
                                             .flags = 1 };
    z_thread_reserved = z_thread_flags;
    z_thread_reserved.flags = 0;
    z_thread_reserved.reserved = 1;
    /* The handles (tokens 1-6 and the port): each must have been made,
     * or its rows would fail for that instead. */
    bool made = true;
    for (int i = 1; i <= (int)(Z_PORT & 0xff); i += (i == (int)(Z_RGROUP & 0xff)) ? 5 : 1) {
        if ((int64_t)z_tokens[i] < 0) {
            printf("abiprobe reserved: handle token %d not made (%ld)\n", i, (long)z_tokens[i]);
            made = false;
        }
    }
    return made;
}

static uint64_t reserved_argument(uint64_t value)
{
    if ((value & ~0xffull) == Z_TOKEN && (value & 0xff) < Z_TOKENS)
        return z_tokens[value & 0xff];
    return value;
}

/* Set the row's non-zero place to `value`. */
static void reserved_set(const struct zero_case *c, uint64_t a[5], uint64_t value)
{
    if (c->arg >= 0) {
        a[c->arg] = value;
        return;
    }
    switch (c->width) {
    case 1: *(uint8_t *)c->field = (uint8_t)value; break;
    case 2: *(uint16_t *)c->field = (uint16_t)value; break;
    case 4: *(uint32_t *)c->field = (uint32_t)value; break;
    default: *(uint64_t *)c->field = value; break;
    }
}

static uint64_t reserved_get(const struct zero_case *c, const uint64_t a[5])
{
    if (c->arg >= 0)
        return a[c->arg];
    switch (c->width) {
    case 1: return *(uint8_t *)c->field;
    case 2: return *(uint16_t *)c->field;
    case 4: return *(uint32_t *)c->field;
    default: return *(uint64_t *)c->field;
    }
}

/* A call that was taken (the control, or a row wrongly taken): undo what
 * it made, so the next rows and the system after us are as before.
 * Children it started are collected at the end. */
static void reserved_undo(const struct zero_case *c, int64_t r)
{
    if (r < 0)
        return;
    uint64_t op = c->a[0];
    if (c->number == SYS_SHM_MAP || (c->number == SYS_MEMORY && op == MEMORY_MAP))
        memory_unmap((void *)(uintptr_t)r);
    else if (c->number == SYS_INPUT_OPEN || c->number == SYS_DISPLAY_OPEN ||
             c->number == SYS_FILE_OPEN || (c->number == SYS_SOCKET && op == SOCKET_CREATE) ||
             (c->number == SYS_AUDIO && op == AUDIO_STREAM_OPEN) ||
             (c->number == SYS_PROCESS && op == PROCESS_RGROUP_CREATE))
        handle_close((int)r);
    else if (c->number == SYS_PROCESS && (op == PROCESS_SPAWN || op == PROCESS_RGROUP_SPAWN))
        handle_close(z_spawned.handle);
    else if (c->number == SYS_NET && op == NET_FW_RULE_ADD)
        syscall2(SYS_NET, NET_FW_RULE_REMOVE, r);
    else if (c->number == SYS_NET && op == NET_FW_ADD) {
        struct net_fw_rule rule = *(const struct net_fw_rule *)(uintptr_t)c->a[1];
        rule.reserved = 0;
        rule.reserved2 = 0;
        syscall2(SYS_NET, NET_FW_REMOVE, &rule);
    }
    else if (c->number == SYS_PIPE && op == PIPE_CREATE) {
        handle_close(z_ends[0]);
        handle_close(z_ends[1]);
    } else if (c->number == SYS_LINK && op != LINK_LSTAT && op != LINK_READ)
        file_delete(ZLINK);
    else if (c->number == SYS_SIGNAL && op == SIGNAL_ALTSTACK) {
        struct signal_stack off = { .flags = SIGNAL_STACK_DISABLE };
        syscall3(SYS_SIGNAL, SIGNAL_ALTSTACK, &off, 0);
    }
}

static int mode_reserved(void)
{
    if (!reserved_prepare())
        return 1;
    int refused = 0, controls = 0;
    size_t rows = sizeof zero_cases / sizeof zero_cases[0];
    for (size_t i = 0; i < rows; i++) {
        const struct zero_case *c = &zero_cases[i];
        uint64_t a[5];
        for (int k = 0; k < 5; k++)
            a[k] = reserved_argument(c->a[k]);
        int64_t r = syscall5(c->number, a[0], a[1], a[2], a[3], a[4]);
        if (r == -EINVAL) {
            refused++;
        } else {
            printf("abiprobe: FAILED reserved rule: %s -> %ld (%s), not -EINVAL\n", c->what,
                   (long)r, r < 0 ? error_name(-r) : "taken");
            failures++;
            reserved_undo(c, r);
        }
        if (!c->control)
            continue;
        /* The control: the same call with the place mended. */
        uint64_t bad = reserved_get(c, a);
        reserved_set(c, a, c->good);
        r = syscall5(c->number, a[0], a[1], a[2], a[3], a[4]);
        reserved_set(c, a, bad);
        if (r == -EINVAL) {
            printf("abiprobe: FAILED reserved rule: %s mended is -EINVAL too: the row proves "
                   "nothing\n", c->what);
            failures++;
        } else {
            controls++;
        }
        reserved_undo(c, r);
    }
    /* Children a spawn row (or its control) started. */
    int code;
    while (wait_child(-1, &code) > 0)
        ;
    /* Nothing left in /tmp (RAM for every later program; the kernel's test
     * run fails a test that leaves names there, K654). The file is closed
     * first: an open file can't be deleted by any of its names, so ZPATH
     * and the hard link a control made as ZLINK both stayed before. */
    handle_close((int)z_tokens[Z_FILE & 0xff]);
    file_delete(ZLINK);
    file_delete(ZPATH);
    file_delete(ZREAD);
    struct file_info left;
    if (file_stat(ZPATH, &left) != -ENOENT || syscall4(SYS_LINK, LINK_LSTAT, ZLINK, &left, 0) !=
        -ENOENT || syscall4(SYS_LINK, LINK_LSTAT, ZREAD, &left, 0) != -ENOENT) {
        printf("abiprobe reserved: FAILED: its files stay in /tmp\n");
        failures++;
    }
    printf("abiprobe reserved: %d of %d rows refused as the rule says; %d controls taken\n",
           refused, (int)rows, controls);
    return failures;
}

/* "porthandle": the kernel test has made this program's next receive of
 * a handle fail to say which handle it is (K889). The receive answers
 * -EFAULT, the handle it installed closed again the normal way (another
 * thread may have used the number meanwhile: its close callbacks must
 * run) and the message consumed - nothing is left in the table, nothing
 * comes back on the next receive. */
static int mode_porthandle(void)
{
    int port = (int)syscall0(SYS_PORT_CREATE);
    int shm = (int)syscall1(SYS_SHM_CREATE, 4096);
    char name[PORT_NAME_MAX];
    snprintf(name, sizeof name, "abiprobe-ph-%ld", (long)syscall0(SYS_GETPID));
    CHECK(port >= 0 && shm >= 0 && syscall2(SYS_PORT_PUBLISH, port, name) == 0);
    int send = (int)syscall1(SYS_PORT_LOOKUP, name);
    CHECK(send >= 0);
    /* The lowest free handle number: the one an install takes. */
    int probe = (int)syscall0(SYS_PORT_CREATE);
    CHECK(probe >= 0 && syscall1(SYS_HANDLE_CLOSE, probe) == 0);
    CHECK(SC5(SYS_PORT_SEND, send, "pong", 4, shm, RIGHT_READ) == 0);
    char buf[16];
    struct port_message_info info;
    CHECK(SC5(SYS_PORT_RECEIVE, port, buf, sizeof buf, &info, 0) == -EFAULT);
    CHECK(syscall1(SYS_HANDLE_CLOSE, probe) == -EBADF);     /* not left in the table */
    CHECK(SC5(SYS_PORT_RECEIVE, port, buf, sizeof buf, &info, 0) == -ETIMEDOUT);
    /* The port still works: the next message, handle and all. */
    CHECK(SC5(SYS_PORT_SEND, send, "ping", 4, shm, RIGHT_READ) == 0);
    info.handle = -1;
    CHECK(SC5(SYS_PORT_RECEIVE, port, buf, sizeof buf, &info, 0) == 4);
    CHECK(memcmp(buf, "ping", 4) == 0 && info.handle == probe);
    if (info.handle >= 0)
        CHECK(syscall1(SYS_HANDLE_CLOSE, info.handle) == 0);
    syscall1(SYS_HANDLE_CLOSE, send);
    syscall1(SYS_HANDLE_CLOSE, shm);
    syscall1(SYS_HANDLE_CLOSE, port);
    return failures;
}

/* `abiprobe screen-only` (review r3, finding 2; abi_probe_test.c):
 * SYS_CONSOLE_WRITE's flags. Unknown bits are refused; then 2000 bytes
 * written with CONSOLE_WRITE_SCREEN_ONLY. Exit 0: all written, 1: -EPERM
 * (not the foreground program), 2: anything else, 3: an unknown flag was
 * taken. The kernel test counts what reached the serial port. */
static int mode_screen_only(void)
{
    if (syscall3(SYS_CONSOLE_WRITE, "", 0, 1u << 7) != -EINVAL)
        return 3;
    static char text[2000];
    for (size_t i = 0; i < sizeof text; i++)
        text[i] = (i % 50 == 49) ? '\n' : 'S';
    long n = syscall3(SYS_CONSOLE_WRITE, text, sizeof text, CONSOLE_WRITE_SCREEN_ONLY);
    return n == (long)sizeof text ? 0 : n == -EPERM ? 1 : 2;
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "screen-only") == 0)
        return mode_screen_only();
    if (argc > 1 && strcmp(argv[1], "reserved") == 0)
        return mode_reserved();
    if (argc > 1 && strcmp(argv[1], "porthandle") == 0)
        return mode_porthandle();
    /* Processes and time. */
    CHECK(getpid() > 0);
    uint64_t t0 = uptime_ns();
    CHECK(sleep_ms(2) == 0);
    CHECK(uptime_ns() - t0 >= 2000000);

    /* Files: create, write, read back, stat, errors. */
    int h = file_open(PROBE_FILE, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(h >= 0);
    CHECK(file_write(h, "abiprobe", 8) == 8);
    CHECK(handle_close(h) == 0);
    CHECK(handle_close(h) == -EBADF);                    /* closed is gone */
    h = file_open(PROBE_FILE, FILE_READ);
    char buf[16];
    CHECK(h >= 0 && file_read(h, buf, sizeof buf) == 8 && memcmp(buf, "abiprobe", 8) == 0);
    CHECK(file_read(h, buf, sizeof buf) == 0);           /* the end */
    CHECK(file_seek(h, 3, 0) == 3);
    CHECK(file_write(h, "x", 1) == -EPERM);              /* opened for reading */
    handle_close(h);
    struct file_info info;
    CHECK(file_stat(PROBE_FILE, &info) == 0 && info.type == FILE_TYPE_FILE && info.size == 8);
    CHECK(file_delete(PROBE_FILE) == 0);
    CHECK(file_stat(PROBE_FILE, &info) == -ENOENT);
    CHECK(file_open("/no/such/thing", FILE_READ) == -ENOENT);
    CHECK(file_read(9999, buf, 1) == -EBADF);

    /* Memory: map, use, protect, unmap; bad arguments. */
    int err = 0;
    uint8_t *m = memory_map(8192, &err);
    CHECK(m != NULL && err == 0);
    if (m != NULL) {
        m[0] = 1;
        m[8191] = 2;
        CHECK(m[0] == 1 && m[8191] == 2);
        CHECK(memory_protect(m, 4096, MEMORY_READ) == 0);
        CHECK(memory_unmap(m) == 0);
    }
    CHECK(memory_protect((void *)0x1001, 4096, MEMORY_READ) == -EINVAL);   /* unaligned */

    /* Pipes. */
    int ends[2];
    CHECK(pipe_create(ends, 0) == 0);
    CHECK(file_write(ends[1], "pq", 2) == 2);
    CHECK(file_read(ends[0], buf, 2) == 2 && buf[0] == 'p' && buf[1] == 'q');
    handle_close(ends[1]);
    CHECK(file_read(ends[0], buf, 1) == 0);              /* writer gone: the end */
    handle_close(ends[0]);

    /* Threads and futexes. */
    thread_t t;
    CHECK(thread_create(&t, thread_body, (void *)(intptr_t)41) == 0);
    while (__atomic_load_n(&futex_word, __ATOMIC_ACQUIRE) == 0)
        futex_wait(&futex_word, 0, 1000);
    int code = 0;
    CHECK(thread_join(t, &code) == 0 && code == 42);

    /* Children: spawn, wait, exit codes. */
    const char *hello[] = { "hello" };
    int64_t pid = spawn("hello", hello, 1);
    CHECK(pid > 0);
    code = -1;
    CHECK(wait_child(pid, &code) == pid && code == 0);
    CHECK(spawn("no-such-program", hello, 1) == -ENOENT);
    CHECK(wait_child(pid, &code) == -ECHILD);            /* collected once */

    /* Random bytes: some, and the limit. */
    uint8_t r1[32], r2[32];
    CHECK(socket_random(r1, sizeof r1) == 0 && socket_random(r2, sizeof r2) == 0);
    CHECK(memcmp(r1, r2, sizeof r1) != 0);
    CHECK(socket_random(r1, SOCKET_RANDOM_MAX + 1) == -EINVAL);

    /* Version 1 of HWINFO_SYSTEM: the size it knew, answered as such. */
    static uint8_t sys[HWINFO_SYSTEM_V1_SIZE];
    CHECK(hwinfo(HWINFO_SYSTEM, sys, sizeof sys, 0) >= 0);
    CHECK(((struct hwinfo_header *)sys)->version == 1);

    /* K461: the other half of the rule - a call not listed as refusing
     * them ignores the registers past its arguments (musl's thread start
     * code relies on it for SYS_THREAD). */
    CHECK(syscall5(SYS_GETPID, 1, 2, 3, 4, 5) == getpid());
    uint64_t now_ns = 0;
    CHECK(syscall5(SYS_CLOCK, CLOCK_OP_GET, CLOCK_ID_MONOTONIC, P(&now_ns), 7, 7) == 0 &&
          now_ns > 0);

    /* G4b: every family. */
    check_console_and_time();
    check_handles_shm_ports();
    check_files_and_folders();
    check_system_and_people();
    check_devices();
    check_sockets();
    check_signals_processes_memory();

    if (failures == 0)
        printf("abiprobe: version 1 behaves as promised\n");
    return failures;
}
