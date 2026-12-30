/*
 * fuzz - throws random system calls at the kernel.
 *
 *   fuzz [SEED [CALLS]]        default: a seed from the clock, 20000 calls
 *
 * syscalltest checks that each bad argument gets the RIGHT answer; this
 * checks something simpler over far more cases: whatever a program
 * passes, the kernel survives. Each call is a random system call number
 * (some out of range) with arguments drawn from a pool of nasty values -
 * kernel addresses, non-canonical addresses, unmapped pages, read-only
 * code, the very end of user space, huge sizes, random handles - mixed
 * with sensible ones (a real buffer, real paths), so the calls get past
 * the first checks and into the code behind them.
 *
 * Left out, because they would end the run rather than test anything:
 * exit, spawn (random programs might run forever), power, ending other
 * programs and logging out. SYS_DISK only looks (status, list, layout,
 * job, io): starting jobs is root's and refused anyway, but never risked.
 * SYS_SECURITY never allows or disallows a place (made a CHECK_EXEC).
 * Of SYS_NET's Wi-Fi operations only the read-only ones are made (status,
 * results, known networks, log): never a scan, a connection, a
 * disconnection, forgetting a network or switching the radio. Calls that
 * can wait get a zero timeout
 * (also SYS_NET's ping); sockets are all non-blocking and only reach
 * closed ports of this machine (shape_socket). Threads (shape_thread):
 * THREAD_EXIT is never made (it could end the run, or unmap the buffer),
 * and every new thread starts at fuzz_thread_entry, which only ends
 * itself - a random entry point would crash the whole program - while
 * its stack and FS base stay random, to test the kernel's checks. Futex
 * waits and joins get a zero timeout. SYS_SCHED suspends, resumes and
 * changes the priority only of this program (others' would be disturbed;
 * suspending itself is refused). THREAD_SET_TLS may get a random
 * address, but the fuzzer's own one is put back right after (printf
 * uses thread-local storage). Pipes are made non-blocking only, so no
 * read or write on one can wait; PIPE_SPAWN is left out (as spawn).
 * Signals: SIGPIPE is ignored for the whole run (a write to a pipe
 * whose reader is gone sends it), SIGNAL_ACTION never touches SIGPIPE
 * or SIGCHLD, SIGNAL_SEND / SEND_THREAD (and their _VALUE forms) send
 * only signal 0 or go to an id that does not exist, SEND_TREE and
 * SEND_ALL only signal 0, SIGNAL_WAIT only looks (a zero timeout), and
 * SIGNAL_SUSPEND (waits) and SIGNAL_RETURN
 * (no handler is running) are left out. File locks (SYS_LOCK) wait at
 * most 2 ms: a timeout of 0 would wait for ever behind a lock the
 * fuzzer itself took through another handle. SYS_FILE_SYNC is made as it
 * comes, with any handle: it only writes what is already cached.
 * suspending itself is refused). SYS_MEMORY (shape_memory) may only
 * change a scratch mapping made at the start, or name addresses that
 * are bad anyway (the kernel's, non-canonical, the program's own code,
 * which can't be changed): a random unmap or protect of the heap or the
 * stack would crash the run, not test the kernel. Its maps never replace
 * anything outside the scratch area, and are unmapped again at once.
 * Sound (shape_audio) is never loud and never touches the person's
 * volume: the master volume and mute are only read; the fuzzer's own
 * program volume is set to 0 at the start and only ever set to 0 again;
 * streams open and are set at volume 0; writes and drains never wait;
 * AUDIO_PLAY gets real samples only while the program volume is 0.
 *
 * Run it as an ordinary user: then it can damage nothing but its own
 * files in /tmp - the fz* ones, and any with a random name (see
 * remember_tmp) - which it deletes at the end. Exit code 0 = it got
 * through every call (the kernel test also checks the kernel is fine).
 * The seed is printed: the same seed makes the same calls again.
 */
#include "kovalen.h"
#include "abi/security.h"

static uint64_t state;

/* Where fuzzed threads start: end at once, touching neither the stack
 * nor FS (both are random values that the kernel merely checked). */
void fuzz_thread_entry(void);
__asm__(".text\n"
        ".global fuzz_thread_entry\n"
        "fuzz_thread_entry:\n"
        "    mov $71, %eax\n"          /* SYS_THREAD */
        "    mov $1, %edi\n"           /* THREAD_EXIT */
        "    xor %esi, %esi\n"         /* code 0 */
        "    xor %edx, %edx\n"         /* unmap nothing */
        "    syscall\n"
        "    ud2\n");
_Static_assert(SYS_THREAD == 71 && THREAD_EXIT == 1, "fuzz_thread_entry's numbers");

static uint64_t next(void)                  /* xorshift64* */
{
    state ^= state >> 12;
    state ^= state << 25;
    state ^= state >> 27;
    return state * 0x2545F4914F6CDD1Dull;
}

static uint64_t below(uint64_t n) { return next() % n; }

static uint8_t buffer[65536] __attribute__((aligned(4096)));

static const char *const paths[] = {
    "/tmp/fz", "/tmp/fz1", "/tmp/fzdir", "/tmp/fzdir/inner", "/tmp", "/",
    "/bin/hello", "/bin", "/home", "/home/root", "/disk", "/config",
    "/res/defaults/desktop.conf", "", ".", "..", "/tmp/../tmp/fz", "//tmp//fz",
    "/nonexistent/x", "fz_relative",
};

/* A value for one argument. */
static uint64_t argument(void)
{
    switch (below(24)) {
    case 0:  return 0;
    case 1:  return 1;
    case 2:  return (uint64_t)-1;
    case 3:  return below(8);
    case 4:  return below(64);                          /* handles, small sizes */
    case 5:  return (uint64_t)buffer;                   /* a real buffer */
    case 6:  return (uint64_t)buffer + below(sizeof buffer);
    case 7:  return (uint64_t)paths[below(sizeof paths / sizeof paths[0])];
    case 8:  return (uint64_t)paths[below(sizeof paths / sizeof paths[0])];
    case 9:  return 0xffffffff80000000ull + below(1u << 20);   /* the kernel */
    case 10: return 0xffff800000000000ull + below(1u << 30);   /* all of RAM */
    case 11: return 0x0000800000000000ull - below(64);         /* end of user space */
    case 12: return 0x0000900000000000ull;                     /* non-canonical */
    case 13: return 0x1000;                                     /* unmapped */
    case 14: return (uint64_t)&next;                            /* read-only code */
    case 15: return (uint64_t)buffer + sizeof buffer - below(16); /* runs off the end */
    case 16: return 1ull << below(64);                          /* a power of two */
    case 17: return sizeof buffer;
    case 18: return 0x7fffffff;
    case 19: return 0x80000000ull;
    case 20: return 4096;
    case 21: return 16;
    default: return next();
    }
}

/* Sometimes fill the buffer with garbage: it is passed as a struct. */
static void shape_thread(uint64_t n, uint64_t *a)
{
    if (n == SYS_THREAD) {
        if (a[0] == THREAD_EXIT)
            a[0] = THREAD_SELF;
        if (a[0] == THREAD_CREATE)
            a[1] = (uint64_t)(uintptr_t)fuzz_thread_entry;
        if (a[0] == THREAD_JOIN)
            a[3] = 0;                               /* never wait */
    } else if (n == SYS_FUTEX) {
        if (a[0] == FUTEX_WAIT)
            a[3] = below(2);                        /* 0 or 1 ms */
    } else {                                        /* SYS_SCHED */
        if (a[0] != SCHED_GET_PRIORITY)
            a[1] = below(2) ? 0 : (uint64_t)getpid();
        if (a[0] == SCHED_SET_PRIORITY && a[2] < PRIORITY_NORMAL)
            a[2] = PRIORITY_NORMAL;                 /* don't slow the run down */
    }
}

/* SYS_MEMORY: see the top. */
#define SCRATCH_PAGES 16
static uint8_t *scratch;
static struct memory_map_request request;

/* An address the kernel must refuse or that can't hurt this program. */
static uint64_t bad_address(void)
{
    static const uint64_t bad[] = {
        0, 1, 0x1000, 0xffffffff80000000ull, 0xffff800000000000ull,
        0x0000800000000000ull - 4096, 0x0000900000000000ull, (uint64_t)-4096,
    };
    switch (below(3)) {
    case 0:  return bad[below(sizeof bad / sizeof bad[0])];
    case 1:  return (uint64_t)&next;                /* code: never changed */
    default: return (uint64_t)buffer + below(4) * 4096;   /* the image too */
    }
}

/* Somewhere in the scratch area, and a length that stays inside it. */
static void scratch_range(uint64_t *address, uint64_t *length)
{
    uint64_t page = below(SCRATCH_PAGES);
    *address = (uint64_t)scratch + page * 4096 + (below(8) == 0 ? below(4096) : 0);
    uint64_t room = (SCRATCH_PAGES - page) * 4096;
    *length = below(8) == 0 ? argument() : 1 + below(room);
    if (*length > room && below(2))
        *length = room;                             /* sometimes too long: refused */
}

static void shape_memory(uint64_t *a)
{
    if (below(8) != 0)
        a[0] = below(MEMORY_SHM_SIZE + 2);            /* mostly real operations */
    bool in_scratch = scratch != NULL && below(4) != 0;
    if (a[0] == MEMORY_MAP) {
        if (below(4) == 0) {
            a[1] = bad_address();                   /* the request can't be read */
            if (a[1] == (uint64_t)&next || a[1] >= (uint64_t)buffer)
                a[1] = 0x1000;                      /* (readable: no garbage FIXED) */
            return;
        }
        request.protection = (uint32_t)(below(4) ? below(8) : argument());
        request.flags = (uint32_t)(below(4) ? below(MEMORY_MAP_FLAGS + 1) : argument());
        request.handle = (int64_t)(below(2) ? below(16) : argument());
        request.offset = below(2) ? below(4) * 4096 : argument();
        request.length = below(4) ? 1 + below(1u << 20) : argument();
        request.address = below(2) ? 0 : bad_address();
        if (request.flags & (MEMORY_FIXED | MEMORY_FIXED_NOREPLACE)) {
            if (in_scratch)
                scratch_range(&request.address, &request.length);
            else if (request.address == 0)
                request.address = bad_address();
            /* Never a fixed map over this program's own memory: only the
             * scratch area or addresses that are refused. */
            if (request.address >= (uint64_t)scratch &&
                request.address < (uint64_t)scratch + SCRATCH_PAGES * 4096) {
                uint64_t room = (uint64_t)scratch + SCRATCH_PAGES * 4096 - request.address;
                if (request.length > room)
                    request.length = room;
            }
        }
        a[1] = (uint64_t)&request;
        return;
    }
    if (in_scratch)
        scratch_range(&a[1], &a[2]);
    else
        a[1] = bad_address();
    if (a[0] == MEMORY_PROTECT && below(2))
        a[3] = below(8);
    if (a[0] == MEMORY_ADVISE && below(2))
        a[3] = below(MEMORY_ADVICE_DONT_NEED + 2);
}

static void stir_buffer(void)
{
    size_t at = below(sizeof buffer - 256);
    for (size_t i = 0; i < 256; i++)
        buffer[at + i] = (uint8_t)next();
}

static uint64_t number(const char *text)
{
    uint64_t value = 0;
    for (; *text >= '0' && *text <= '9'; text++)
        value = value * 10 + (uint64_t)(*text - '0');
    return value;
}

/* Sockets get random arguments too, but never wait (every socket is
 * non-blocking) and never reach the network: connections and datagrams
 * only go to ports 1-9 of this machine, where nobody listens (ports
 * below 1024 are root's) - so each attempt ends at once with a reset and
 * nothing lingers in TIME_WAIT after the run. */
static void shape_socket(uint64_t *a)
{
    static struct socket_address nowhere;
    nowhere = (struct socket_address){ NET_IPV4(127, 0, 0, 1), (uint16_t)(1 + below(9)), 0 };
    if (below(16) != 0)
        a[0] = below(SOCKET_RANDOM + 2);        /* mostly real operations */
    switch (a[0]) {
    case SOCKET_CREATE:  a[2] = a[2] | SOCKET_NONBLOCK; break;
    case SOCKET_CONNECT: a[2] = (uint64_t)&nowhere; break;
    case SOCKET_SENDTO:  a[4] = (uint64_t)&nowhere; break;
    case SOCKET_SETOPT:
        if (a[2] == SOCKET_OPT_NONBLOCK)
            a[3] = 1;
        break;
    default: break;
    }
}

/* Sound: see the top. `quiet`: this program's volume is 0. */
static bool quiet;

static void shape_audio(uint64_t *a)
{
    static struct audio_stream_config config;
    if (below(2) == 0)
        a[0] = below(AUDIO_OP_END + 1);           /* mostly real operations */
    switch (a[0]) {
    case AUDIO_SET_VOLUME: case AUDIO_SET_MUTE:
        a[0] = AUDIO_INFO;
        break;
    case AUDIO_PLAY:
        if (!quiet)
            a[2] = 0;
        break;
    case AUDIO_STREAM_OPEN:
        if (quiet && below(4) == 0)
            break;                                  /* random: refused, or silent */
        config.format = (uint32_t)(below(4) ? 1 + below(2) : argument());
        config.channels = (uint32_t)(below(4) ? 1 + below(2) : argument());
        config.rate = (uint32_t)(below(4) ? 8000 + below(40001) : argument());
        config.buffer_ms = (uint32_t)(below(2) ? 0 : below(2100));
        config.volume = 0;
        config.flags = (uint32_t)below(8);
        config.reserved[0] = below(16) == 0 ? 1 : 0;
        a[1] = (uint64_t)&config;
        break;
    case AUDIO_STREAM_WRITE:
        a[4] &= ~(uint64_t)AUDIO_WRITE_WAIT;
        break;
    case AUDIO_STREAM_DRAIN:
        a[2] = below(2);                            /* 0 or 1 ms */
        break;
    case AUDIO_STREAM_VOLUME:
        a[2] = 0;
        break;
    case AUDIO_PROGRAM_VOLUME:
        a[1] = below(2) ? (uint64_t)getpid() : (1ull << 40) + below(1000);
        a[2] = 0;
        break;
    default:
        break;
    }
}

/* Delete `path` and, if it is a folder, everything in it. A symbolic link
 * is deleted itself: never followed, never chmod'ed (its target could be
 * anything the run's random bytes named). */
static void remove_tree(const char *path, int depth)
{
    struct file_info info;
    if (file_lstat(path, &info) == 0 && info.type == FILE_TYPE_LINK) {
        file_delete(path);
        return;
    }
    file_chmod(path, 0700);
    if (file_delete(path) == 0 || depth > 16)
        return;
    static char child[18][256];
    for (int pass = 0; pass < 4 && dir_delete(path) < 0; pass++) {
        /* (Listed again after each pass: deleting while listing may skip.) */
        int dir = file_open(path, FILE_READ | FILE_DIRECTORY);
        if (dir < 0)
            return;
        struct file_entry entry;
        while (dir_read(dir, &entry) == 1) {
            if (strcmp(entry.name, ".") == 0 || strcmp(entry.name, "..") == 0)
                continue;
            snprintf(child[depth], sizeof child[depth], "%s/%s", path, entry.name);
            remove_tree(child[depth], depth + 1);
        }
        handle_close(dir);
    }
}

/*
 * What /tmp held before the run. A path argument may point into
 * `buffer`, and a call that creates something (FILE_CREATE, DIR_CREATE,
 * a rename) while the working folder is /tmp then makes /tmp/<whatever
 * the bytes there said>. The buffer's bytes are not only the random ones
 * stir_buffer puts there: earlier calls write their answers into it -
 * clock readings, counters, sensor values - which differ from run to
 * run, so even the same seed may or may not leave such a name behind.
 * The fixed names above can't catch it; everything in /tmp at the end
 * that was not there at the start is the run's, and goes too.
 */
#define TMP_KEPT_MAX 128
static char tmp_kept[TMP_KEPT_MAX][FILE_NAME_MAX];
static int tmp_kept_count;
static bool tmp_kept_known;         /* all of /tmp fitted in tmp_kept */

static bool dot_or_dotdot(const char *name)
{
    return strcmp(name, ".") == 0 || strcmp(name, "..") == 0;
}

static void remember_tmp(void)
{
    int dir = file_open("/tmp", FILE_READ | FILE_DIRECTORY);
    if (dir < 0)
        return;
    struct file_entry entry;
    tmp_kept_known = true;
    while (dir_read(dir, &entry) == 1) {
        if (dot_or_dotdot(entry.name))
            continue;
        if (tmp_kept_count == TMP_KEPT_MAX) {
            tmp_kept_known = false;     /* then only the fixed names go */
            break;
        }
        strlcpy(tmp_kept[tmp_kept_count++], entry.name, FILE_NAME_MAX);
    }
    handle_close(dir);
}

static bool kept_in_tmp(const char *name)
{
    for (int i = 0; i < tmp_kept_count; i++)
        if (strcmp(tmp_kept[i], name) == 0)
            return true;
    return false;
}

/* Delete whatever the run left in /tmp (as itself: only its own). */
static void remove_new_in_tmp(void)
{
    if (!tmp_kept_known) {
        printf("fuzz: /tmp was too full to remember; only the fixed names were removed\n");
        return;
    }
    static char found[16][FILE_NAME_MAX];
    static char path[FILE_PATH_MAX + 8];
    for (int pass = 0; pass < 8; pass++) {
        /* Collect first, delete after: deleting while listing may skip. */
        int dir = file_open("/tmp", FILE_READ | FILE_DIRECTORY);
        if (dir < 0)
            return;
        int count = 0;
        struct file_entry entry;
        while (count < 16 && dir_read(dir, &entry) == 1)
            if (!dot_or_dotdot(entry.name) && !kept_in_tmp(entry.name))
                strlcpy(found[count++], entry.name, FILE_NAME_MAX);
        handle_close(dir);
        if (count == 0)
            return;
        for (int i = 0; i < count; i++) {
            snprintf(path, sizeof path, "/tmp/%s", found[i]);
            remove_tree(path, 0);
        }
    }
}

/* K823: SYS_PORT_RECEIVE_WHO came after this program and slipped past
 * the zero timeout SYS_PORT_RECEIVE gets - a random timeout on the
 * fuzzer's own port then waited for ever, now and then. A new system
 * call must be looked at here first: can it wait, end the run, or touch
 * something outside the program? Give it its rule in main()'s switch,
 * then raise this number. */
_Static_assert(SYS_COUNT == 101, "a new system call: give it its rule in main() first");

int main(int argc, char **argv)
{
    uint64_t seed = argc > 1 ? number(argv[1]) : uptime_ms() * 2654435761u;
    uint64_t calls = argc > 2 ? number(argv[2]) : 20000;
    if (seed == 0)
        seed = 1;
    state = seed;
    printf("fuzz: seed %lu, %lu calls\n", (unsigned long)seed, (unsigned long)calls);
    uint64_t my_tls;
    __asm__ volatile ("mov %%fs:0, %0" : "=r"(my_tls));
    signal_ignore(SIGPIPE);
    file_delete("/tmp/fz");
    remember_tmp();
    int scratch_error;
    scratch = memory_map_ex(NULL, SCRATCH_PAGES * 4096, MEMORY_READ | MEMORY_WRITE,
                            MEMORY_PRIVATE | MEMORY_ANONYMOUS, -1, 0, &scratch_error);
    /* A silent stream makes this program known to the mixer; then its
     * volume can be set to 0 for the whole run (see shape_audio). */
    struct audio_stream_config silent = { AUDIO_FORMAT_S16, 2, 48000, 0, 0, 0, { 0, 0 } };
    int silent_stream = audio_stream_open(&silent);
    quiet = silent_stream >= 0 && audio_program_volume(getpid(), 0, false) == 0;

    for (uint64_t i = 0; i < calls; i++) {
        if (below(8) == 0)
            stir_buffer();
        uint64_t n = below(SYS_COUNT + 4);
        if (below(64) == 0)
            n = next();                                 /* far out of range */
        uint64_t a[5];
        for (int k = 0; k < 5; k++)
            a[k] = argument();

        switch (n) {
        case SYS_EXIT: case SYS_SPAWN: case SYS_POWER:
        case SYS_PROCESS_END: case SYS_CONSOLE_READ:
            continue;
        case SYS_CONSOLE_WRITE:  a[1] &= 3; break;      /* checked, but not 64 KiB of noise */
        case SYS_TERMINAL_WRITE: a[2] &= 3; break;
        case SYS_SLEEP:          a[0] = below(3); break;
        case SYS_WAIT:           a[2] |= WAIT_NO_HANG; break;
        case SYS_PORT_RECEIVE:                       /* and its _WHO form (K823: */
        case SYS_PORT_RECEIVE_WHO: a[4] = 0; break;  /* without it, a wait forever) */
        case SYS_INPUT_READ:     a[3] = 0; break;
        case SYS_HANDLE_WAIT:    a[2] = 0; break;
        case SYS_LOGIN:          a[0] = a[0] == LOGIN_LOGOUT ? LOGIN_INFO : a[0]; break;
        case SYS_NET:                                /* a ping: don't wait */
            a[2] = 0;
            if (below(4) == 0)                       /* the Wi-Fi ops: looking only */
                a[0] = NET_WIFI_STATUS + below(NET_WIFI_LOG - NET_WIFI_STATUS + 1);
            if (a[0] == NET_WIFI_SCAN || a[0] == NET_WIFI_CONNECT ||
                a[0] == NET_WIFI_DISCONNECT || a[0] == NET_WIFI_FORGET ||
                a[0] == NET_WIFI_ENABLE)
                a[0] = NET_WIFI_STATUS;
            break;
        case SYS_VOLUME:         a[0] = VOLUME_LIST; break;  /* never eject the test disk */
        case SYS_CLIPBOARD_HISTORY:                  /* looking only: never the person's
                                                        history changed or cleared */
            a[0] = below(2) == 0 ? CLIPBOARD_HISTORY_CONFIG_GET : CLIPBOARD_HISTORY_LIST;
            break;
        case SYS_POWER_POLICY:   a[0] = POWER_POLICY_BUTTON_CANCEL; break; /* never the lid */
        case SYS_INPUT_CONFIG:   a[0] = INPUT_CONFIG_GET; break; /* never swap the buttons */
        case SYS_CONSOLE_MODE:                       /* looking only: a SET waits */
            a[0] = below(2) == 0 ? CONSOLE_MODE_GET : CONSOLE_MODE_GET_TERMINAL;
            break;                                   /* for the foreground       */
        case SYS_STATS:          a[0] = below(4); break;     /* read-only: mostly real ops */
        case SYS_HWINFO:                                     /* read-only: mostly real ops */
            a[0] = below(HWINFO_OP_COUNT + 1);
            if (below(2) == 0)
                a[3] = below(3);                             /* an NVMe disk index */
            if (below(2) == 0)
                a[4] = 0;
            break;
        case SYS_DISK: {                                     /* looking only, never a job */
            static const uint64_t looks[] = { DISK_STATUS, DISK_LIST, DISK_LAYOUT, DISK_JOB,
                                              DISK_IO };
            a[0] = looks[below(5)];
            break;
        }
        case SYS_SOCKET:         shape_socket(a); break;
        case SYS_SECURITY:                           /* never change the policy */
            /* ALLOW/DISALLOW are root's and refused anyway, but a run as
             * root must not leave /tmp allowed. The service's own calls
             * are refused to anyone but securityk; a zero timeout all
             * the same, in case. */
            if (a[0] == SECURITY_ALLOW || a[0] == SECURITY_DISALLOW)
                a[0] = SECURITY_CHECK_EXEC;
            if (a[0] == SECURITY_SERVICE_WAIT)
                a[2] = 0;
            break;
        case SYS_CLOCK:                              /* never a long sleep */
            if (below(2) == 0)
                a[0] = below(3);                    /* mostly real operations */
            if (below(2) == 0)
                a[1] = below(CLOCK_ID_COUNT + 1);
            if (a[0] == CLOCK_OP_SET || a[0] == CLOCK_OP_SET_ZONE)
                a[0] = CLOCK_OP_ZONE;               /* root's, and never a test's */
            if (a[0] == CLOCK_OP_SLEEP) {
                /* At most 0.2 ms from now, or an absolute moment long
                 * past (the clocks are far beyond 200000 ns by now). */
                a[2] &= CLOCK_SLEEP_ABSOLUTE | (below(8) == 0 ? 6 : 0);
                a[3] = below(200000);
            }
            break;
        case SYS_PROCESS:                            /* looking only, never a start or a signal */
            if (below(2) == 0)
                a[0] = below(PROCESS_GROUP_COUNT + 2);  /* mostly real operations */
            if (a[0] == PROCESS_SPAWN || a[0] == PROCESS_GROUP_SIGNAL)
                a[0] = PROCESS_GROUP_COUNT;
            if (a[0] == PROCESS_OPEN && below(2) == 0)
                a[1] = below(64);                       /* a pid that may exist */
            break;
        case SYS_LOCK:                               /* file locks: a wait never lasts */
            if (below(2) == 0)
                a[0] = below(4);                    /* mostly real operations */
            if (below(2) == 0)
                a[1] = below(16);                   /* a handle that may be a file */
            if (a[0] == FILE_LOCK_WAIT)
                a[3] = 1 + below(2);                /* 1-2 ms, never 0 (no limit) */
            break;
        case SYS_PIPE:
            if (below(2) == 0)
                a[0] = below(5);                    /* mostly real operations */
            if (a[0] == PIPE_SPAWN)
                a[0] = PIPE_AVAILABLE;
            if (a[0] == PIPE_CREATE || a[0] == PIPE_SET_FLAGS)
                a[2] |= PIPE_NONBLOCK;              /* never waits */
            break;
        case SYS_SIGNAL:
            if (below(2) == 0)
                a[0] = below(7);
            if (a[0] == SIGNAL_SUSPEND || a[0] == SIGNAL_RETURN)
                a[0] = SIGNAL_PENDING;
            if (a[0] == SIGNAL_ACTION && (a[1] == SIGPIPE || a[1] == SIGCHLD))
                a[1] = SIGUSR1;
            if (a[0] == SIGNAL_SEND_TREE || a[0] == SIGNAL_SEND_ALL)
                a[1] = 0;                           /* only "who is there" */
            if (a[0] == SIGNAL_WAIT)
                a[3] = 0;                           /* only looks */
            if (a[0] == SIGNAL_SEND || a[0] == SIGNAL_SEND_THREAD ||
                a[0] == SIGNAL_SEND_VALUE || a[0] == SIGNAL_SEND_THREAD_VALUE) {
                if (below(2) == 0)
                    a[2] = 0;                       /* "may I": sends nothing */
                else
                    a[1] = (1ull << 40) + below(1000);  /* nobody has this id */
            }
            break;
        case SYS_LINK:                               /* links only in /tmp */
            /* Mostly real operations; a new name (symlink, hard link)
             * either one of the run's own in /tmp or random bytes - in
             * the working folder at worst, like any other create, and
             * removed at the end with what else the run left there. */
            if (below(2) == 0)
                a[0] = below(LINK_OP_COUNT + 1);
            if ((a[0] == LINK_SYMLINK || a[0] == LINK_HARD) && below(2) == 0) {
                static const char *const own[] = { "/tmp/fzl", "/tmp/fz1", "/tmp/fz" };
                a[2] = (uint64_t)own[below(3)];
            }
            if (a[0] == LINK_HARD && below(2) == 0)
                a[1] = (uint64_t)"/tmp/fz";
            break;
        case SYS_MEMORY:         shape_memory(a); break;
        case SYS_AUDIO:          shape_audio(a); break;
        case SYS_MEMORY_UNMAP:                       /* the old call: same rule */
            a[0] = below(2) && scratch ? (uint64_t)scratch + below(SCRATCH_PAGES) * 4096
                                       : bad_address();
            break;
        case SYS_THREAD: case SYS_FUTEX: case SYS_SCHED:
            if (below(2) == 0)
                a[0] = below(8);                    /* mostly real operations */
            shape_thread(n, a);
            break;
        default: break;
        }
        int64_t result = syscall5(n, a[0], a[1], a[2], a[3], a[4]);
        /* A thread made: let its handle go, or the table fills up with
         * them and every later call that needs a handle just fails. */
        if (n == SYS_THREAD && a[0] == THREAD_CREATE && result >= 0)
            syscall2(SYS_THREAD, THREAD_DETACH, result);
        /* Our own thread-local storage back (printf uses it). */
        if (n == SYS_THREAD && a[0] == THREAD_SET_TLS)
            syscall2(SYS_THREAD, THREAD_SET_TLS, my_tls);
        /* A new mapping outside the scratch area: give it back at once
         * (it would hold its promise of RAM, or a file open). */
        if ((n == SYS_MEMORY && a[0] == MEMORY_MAP) || n == SYS_MEMORY_MAP) {
            /* (A map that worked had its request read: ours.) */
            uint64_t length = n == SYS_MEMORY_MAP ? a[0] : request.length;
            bool scratch_map = result >= (int64_t)(uint64_t)scratch &&
                               result < (int64_t)((uint64_t)scratch + SCRATCH_PAGES * 4096);
            if (result > 0 && !scratch_map)
                syscall3(SYS_MEMORY, MEMORY_UNMAP, result, length);
        }
    }

    /* Tidy up what it may have made (as itself: only its own). */
    chdir("/");
    for (int h = 0; h < 256; h++)
        syscall1(SYS_HANDLE_CLOSE, h);
    /* Files or folders, perhaps chmod'ed to nothing, perhaps nested (a
     * relative mkdir after a chdir into one of them): whole trees. */
    static const char *const made[] = {
        "/tmp/fzdir", "/tmp/fz", "/tmp/fz1", "/tmp/fz_relative", "/tmp/fzl",
    };
    for (size_t i = 0; i < sizeof made / sizeof made[0]; i++)
        remove_tree(made[i], 0);
    remove_new_in_tmp();
    printf("fuzz: survived %lu calls\n", (unsigned long)calls);
    return 0;
}
