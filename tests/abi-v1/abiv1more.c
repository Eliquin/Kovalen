/*
 * abiv1more - an "old" v1 program (tests/abi-v1/abiv1.h says why): the
 * rest of version 1's calls a program may make safely as an ordinary
 * account, beyond abiv1basic's and abiv1threads' (K889: the old-binary
 * check covered 19 calls). Time and the clock, yield, kill's refusal,
 * shared memory, ports with an attached handle, waiting on handles,
 * truncate, fstat, folders and their listing, rename, links, chmod, the
 * working folder, the filesystem's facts and sync, file sync, memory
 * protection, priorities, the system's facts and the program log.
 *
 * Every number and layout here is version 1's, copied from
 * src/abi/interface/v1.lock (never from today's headers); abiv1.h holds
 * the ones the first two programs used. Exit code: the number of failed
 * checks. Run by the kernel test `abi_v1_old_binaries_still_run`
 * (src/proc/abi_probe_test.c). PINNED like the others: never edit it,
 * add a new file.
 */
#include "abiv1.h"

/* System call numbers (v1.lock, syscall.h). */
#define V1_SYS_TIME          5
#define V1_SYS_KILL          9
#define V1_SYS_YIELD         10
#define V1_SYS_SHM_CREATE    14
#define V1_SYS_SHM_MAP       15
#define V1_SYS_PORT_CREATE   16
#define V1_SYS_PORT_PUBLISH  17
#define V1_SYS_PORT_LOOKUP   18
#define V1_SYS_PORT_SEND     19
#define V1_SYS_PORT_RECEIVE  20
#define V1_SYS_FILE_TRUNCATE 25
#define V1_SYS_FILE_FSTAT    26
#define V1_SYS_DIR_READ      27
#define V1_SYS_DIR_CREATE    29
#define V1_SYS_DIR_DELETE    31
#define V1_SYS_RENAME        32
#define V1_SYS_FS_SYNC       33
#define V1_SYS_FS_INFO       34
#define V1_SYS_CHDIR         35
#define V1_SYS_GETCWD        36
#define V1_SYS_HANDLE_WAIT   43
#define V1_SYS_SYSTEM_INFO   45
#define V1_SYS_CHMOD         49
#define V1_SYS_SCHED         74
#define V1_SYS_CLOCK         77
#define V1_SYS_MEMORY        78
#define V1_SYS_LINK          85
#define V1_SYS_LOG           87
#define V1_SYS_FILE_SYNC     91

/* Operations, flags and limits (v1.lock). */
#define V1_MAP_READ          1u         /* syscall.h */
#define V1_MAP_WRITE         2u
#define V1_RIGHT_READ        1u
#define V1_HANDLE_READABLE   1u
#define V1_HANDLE_HUNG_UP    2u
#define V1_PORT_NAME_MAX     32
#define V1_PORT_MESSAGE_MAX  256
#define V1_LINK_SYMLINK      0u
#define V1_LINK_READ         1u
#define V1_FILE_EXCLUSIVE    32u        /* file.h */
#define V1_FILE_DIRECTORY    64u
#define V1_FILE_TYPE_DIR     2u
#define V1_FILE_PATH_MAX     256
#define V1_MEMORY_PROTECT    2u         /* memory.h */
#define V1_MEMORY_READ       1u
#define V1_MEMORY_WRITE      2u
#define V1_SCHED_GET_PRIORITY 0u        /* thread.h */
#define V1_PRIORITY_NORMAL   2
#define V1_CLOCK_OP_GET      0u         /* clock.h */
#define V1_CLOCK_ID_REALTIME  0u
#define V1_CLOCK_ID_MONOTONIC 1u
#define V1_LOG_WRITE         1u         /* log.h */
#define V1_LOG_INFO          0u
#define V1_EEXIST    17                 /* errno.h */
#define V1_ENOTDIR   20
#define V1_ENOTEMPTY 39
#define V1_ESRCH     3
#define V1_ERANGE    34
#define V1_ETIMEDOUT 110
#define V1_EMSGSIZE  90

/* Layouts (v1.lock: sizes and offsets). */
struct v1_handle_wait {             /* 16 bytes */
    i32 handle;
    u32 wanted, ready, reserved;
};
struct v1_port_message_info {       /* 16 bytes */
    i64 sender_pid;
    i32 handle;
    u32 size;
};
struct v1_file_entry {              /* 296 bytes */
    char name[256];
    u32 type, attributes;
    u64 size;
    i64 modified;
    u32 mode, uid, gid, reserved;
};
struct v1_fs_info {                 /* 88 bytes */
    char type[16];
    char label[32];
    u64 total_bytes, free_bytes;
    u32 block_size, read_only;
    u8  rest[16];
};
struct v1_system_info {             /* 88 bytes */
    u64 uptime_ms, ram_reported, ram_managed, ram_available, ram_peak_used, ram_reserved;
    u64 kernel_heap, kernel_heap_peak, own_memory;
    u32 processes, log_warnings, log_failures, reserved;
};

_Static_assert(sizeof(struct v1_handle_wait) == 16, "v1");
_Static_assert(sizeof(struct v1_port_message_info) == 16, "v1");
_Static_assert(sizeof(struct v1_file_entry) == 296, "v1");
_Static_assert(__builtin_offsetof(struct v1_file_entry, type) == 256, "v1");
_Static_assert(__builtin_offsetof(struct v1_file_entry, size) == 264, "v1");
_Static_assert(sizeof(struct v1_fs_info) == 88, "v1");
_Static_assert(__builtin_offsetof(struct v1_fs_info, total_bytes) == 48, "v1");
_Static_assert(sizeof(struct v1_system_info) == 88, "v1");
_Static_assert(__builtin_offsetof(struct v1_system_info, processes) == 72, "v1");

#define DIR   "/tmp/abiv1more"
#define FILE1 DIR "/a"
#define FILE2 DIR "/b"
#define LINK1 DIR "/l"

static int v1_streq(const char *a, const char *b)
{
    while (*a != '\0' && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static void time_and_clock(void)
{
    i64 seconds = 0;
    V1_CHECK("time", V1(V1_SYS_TIME, &seconds, 0, 0, 0, 0) == 0 && seconds > 946684800);
    V1_CHECK("time bad pointer", V1(V1_SYS_TIME, 16, 0, 0, 0, 0) == -V1_EFAULT);
    i64 a = 0, b = 0;
    V1_CHECK("clock", V1(V1_SYS_CLOCK, V1_CLOCK_OP_GET, V1_CLOCK_ID_MONOTONIC, &a, 0, 0) == 0);
    V1(V1_SYS_SLEEP, 1, 0, 0, 0, 0);
    V1_CHECK("clock moves", V1(V1_SYS_CLOCK, V1_CLOCK_OP_GET, V1_CLOCK_ID_MONOTONIC, &b, 0, 0)
                            == 0 && b >= a + 1000000);
    V1_CHECK("clock real", V1(V1_SYS_CLOCK, V1_CLOCK_OP_GET, V1_CLOCK_ID_REALTIME, &a, 0, 0)
                           == 0 && a / 1000000000 > 946684800);
    V1_CHECK("yield", V1(V1_SYS_YIELD, 0, 0, 0, 0, 0) == 0);
    V1_CHECK("kill not a child", V1(V1_SYS_KILL, 999999, 0, 0, 0, 0) == -V1_ESRCH);
    V1_CHECK("priority", V1(V1_SYS_SCHED, V1_SCHED_GET_PRIORITY, 0, 0, 0, 0)
                         == V1_PRIORITY_NORMAL);
}

static void memory_and_ports(void)
{
    i64 m = V1(V1_SYS_MEMORY_MAP, 8192, 0, 0, 0, 0);
    V1_CHECK("map", m > 0);
    if (m > 0) {
        V1_CHECK("protect", V1(V1_SYS_MEMORY, V1_MEMORY_PROTECT, m, 4096, V1_MEMORY_READ, 0)
                            == 0);
        V1_CHECK("protect back", V1(V1_SYS_MEMORY, V1_MEMORY_PROTECT, m, 4096,
                                    V1_MEMORY_READ | V1_MEMORY_WRITE, 0) == 0);
        ((volatile u8 *)m)[0] = 1;
        V1(V1_SYS_MEMORY_UNMAP, m, 0, 0, 0, 0);
    }
    i64 shm = V1(V1_SYS_SHM_CREATE, 8192, 0, 0, 0, 0);
    V1_CHECK("shm create", shm >= 0);
    i64 at = V1(V1_SYS_SHM_MAP, shm, V1_MAP_READ | V1_MAP_WRITE, 0, 0, 0);
    V1_CHECK("shm map", at > 0);
    if (at > 0) {
        ((volatile u8 *)at)[8191] = 9;
        V1(V1_SYS_MEMORY_UNMAP, at, 0, 0, 0, 0);
    }
    V1_CHECK("shm empty", V1(V1_SYS_SHM_CREATE, 0, 0, 0, 0, 0) == -V1_EINVAL);

    i64 port = V1(V1_SYS_PORT_CREATE, 0, 0, 0, 0, 0);
    V1_CHECK("port create", port >= 0);
    char name[V1_PORT_NAME_MAX] = "abiv1more-";
    i64 pid = V1(V1_SYS_GETPID, 0, 0, 0, 0, 0);
    u64 n = v1_strlen(name);
    char digits[20];
    int d = 0;
    do {
        digits[d++] = (char)('0' + pid % 10);
        pid /= 10;
    } while (pid > 0 && d < 20);
    while (d > 0 && n + 1 < sizeof name)
        name[n++] = digits[--d];
    name[n] = '\0';
    V1_CHECK("port publish", V1(V1_SYS_PORT_PUBLISH, port, name, 0, 0, 0) == 0);
    i64 send = V1(V1_SYS_PORT_LOOKUP, name, 0, 0, 0, 0);
    V1_CHECK("port lookup", send >= 0);
    V1_CHECK("port lookup missing", V1(V1_SYS_PORT_LOOKUP, "abiv1more-none", 0, 0, 0, 0)
                                    == -V1_ENOENT);
    V1_CHECK("port send", V1(V1_SYS_PORT_SEND, send, "v1", 2, shm, V1_RIGHT_READ) == 0);
    struct v1_handle_wait w = { .handle = (i32)port, .wanted = V1_HANDLE_READABLE };
    V1_CHECK("handle wait", V1(V1_SYS_HANDLE_WAIT, &w, 1, 1000, 0, 0) == 1 &&
                            (w.ready & V1_HANDLE_READABLE));
    char buf[V1_PORT_MESSAGE_MAX];
    struct v1_port_message_info info;
    V1_CHECK("port receive", V1(V1_SYS_PORT_RECEIVE, port, buf, sizeof buf, &info, 0) == 2 &&
                             buf[0] == 'v' && info.size == 2 && info.handle >= 0);
    if (info.handle >= 0)
        V1_CHECK("received handle", V1(V1_SYS_HANDLE_CLOSE, info.handle, 0, 0, 0, 0) == 0);
    V1_CHECK("port empty", V1(V1_SYS_PORT_RECEIVE, port, buf, sizeof buf, &info, 0)
                           == -V1_ETIMEDOUT);
    V1_CHECK("port too big", V1(V1_SYS_PORT_SEND, send, buf, V1_PORT_MESSAGE_MAX + 1, -1, 0)
                             == -V1_EMSGSIZE);
    V1(V1_SYS_HANDLE_CLOSE, port, 0, 0, 0, 0);
    w = (struct v1_handle_wait){ .handle = (i32)send };
    V1_CHECK("hung up", V1(V1_SYS_HANDLE_WAIT, &w, 1, 0, 0, 0) == 1 &&
                        (w.ready & V1_HANDLE_HUNG_UP));
    V1(V1_SYS_HANDLE_CLOSE, send, 0, 0, 0, 0);
    V1(V1_SYS_HANDLE_CLOSE, shm, 0, 0, 0, 0);
}

static void files_and_folders(void)
{
    V1(V1_SYS_FILE_DELETE, FILE2, 0, 0, 0, 0);
    V1(V1_SYS_FILE_DELETE, LINK1, 0, 0, 0, 0);
    V1(V1_SYS_DIR_DELETE, DIR, 0, 0, 0, 0);
    V1_CHECK("dir create", V1(V1_SYS_DIR_CREATE, DIR, 0, 0, 0, 0) == 0);
    V1_CHECK("dir exists", V1(V1_SYS_DIR_CREATE, DIR, 0, 0, 0, 0) == -V1_EEXIST);
    i64 h = V1(V1_SYS_FILE_OPEN, FILE1, V1_FILE_READ | V1_FILE_WRITE | V1_FILE_CREATE, 0, 0, 0);
    V1_CHECK("create", h >= 0);
    V1_CHECK("exclusive", V1(V1_SYS_FILE_OPEN, FILE1, V1_FILE_WRITE | V1_FILE_CREATE |
                                                      V1_FILE_EXCLUSIVE, 0, 0, 0) == -V1_EEXIST);
    V1_CHECK("write", V1(V1_SYS_FILE_WRITE, h, "0123456789", 10, 0, 0) == 10);
    V1_CHECK("truncate", V1(V1_SYS_FILE_TRUNCATE, h, 4, 0, 0, 0) == 0);
    struct v1_file_info fi;
    V1_CHECK("fstat", V1(V1_SYS_FILE_FSTAT, h, &fi, 0, 0, 0) == 0 && fi.size == 4 &&
                      fi.type == V1_FILE_TYPE_FILE);
    V1_CHECK("file sync", V1(V1_SYS_FILE_SYNC, h, 0, 0, 0, 0) == 0);
    V1(V1_SYS_HANDLE_CLOSE, h, 0, 0, 0, 0);
    V1_CHECK("rename", V1(V1_SYS_RENAME, FILE1, FILE2, 0, 0, 0) == 0);
    V1_CHECK("renamed away", V1(V1_SYS_FILE_STAT, FILE1, &fi, 0, 0, 0) == -V1_ENOENT);
    V1_CHECK("chmod", V1(V1_SYS_CHMOD, FILE2, 0600, 0, 0, 0) == 0);
    V1_CHECK("chmod seen", V1(V1_SYS_FILE_STAT, FILE2, &fi, 0, 0, 0) == 0 &&
                           (fi.mode & 0777) == 0600);
    V1_CHECK("symlink", V1(V1_SYS_LINK, V1_LINK_SYMLINK, "b", LINK1, 0, 0) == 0);
    char target[16];
    V1_CHECK("readlink", V1(V1_SYS_LINK, V1_LINK_READ, LINK1, target, sizeof target, 0) == 1 &&
                         target[0] == 'b' && target[1] == '\0');
    V1_CHECK("readlink short", V1(V1_SYS_LINK, V1_LINK_READ, LINK1, target, 1, 0)
                               == -V1_ERANGE);

    h = V1(V1_SYS_FILE_OPEN, DIR, V1_FILE_READ | V1_FILE_DIRECTORY, 0, 0, 0);
    V1_CHECK("open folder", h >= 0);
    struct v1_file_entry e;
    int entries = 0, saw_b = 0;
    while (h >= 0 && entries < 10 && V1(V1_SYS_DIR_READ, h, &e, 0, 0, 0) == 1) {
        entries++;
        if (v1_streq(e.name, "b") && e.type == V1_FILE_TYPE_FILE && e.size == 4)
            saw_b = 1;
    }
    V1_CHECK("list", entries == 2 && saw_b);
    V1(V1_SYS_HANDLE_CLOSE, h, 0, 0, 0, 0);
    V1_CHECK("not a folder", V1(V1_SYS_FILE_OPEN, FILE2, V1_FILE_READ | V1_FILE_DIRECTORY,
                                0, 0, 0) == -V1_ENOTDIR);
    V1_CHECK("not empty", V1(V1_SYS_DIR_DELETE, DIR, 0, 0, 0, 0) == -V1_ENOTEMPTY);

    char cwd[V1_FILE_PATH_MAX];
    V1_CHECK("getcwd", V1(V1_SYS_GETCWD, cwd, sizeof cwd, 0, 0, 0) > 0);
    V1_CHECK("chdir", V1(V1_SYS_CHDIR, DIR, 0, 0, 0, 0) == 0);
    char here[V1_FILE_PATH_MAX];
    V1_CHECK("getcwd moved", V1(V1_SYS_GETCWD, here, sizeof here, 0, 0, 0) ==
                             (i64)v1_strlen(DIR) && v1_streq(here, DIR));
    V1_CHECK("getcwd short", V1(V1_SYS_GETCWD, here, 4, 0, 0, 0) == -V1_ERANGE);
    V1_CHECK("relative", V1(V1_SYS_FILE_STAT, "b", &fi, 0, 0, 0) == 0 && fi.size == 4);
    V1_CHECK("chdir back", V1(V1_SYS_CHDIR, cwd, 0, 0, 0, 0) == 0);
    V1_CHECK("chdir file", V1(V1_SYS_CHDIR, FILE2, 0, 0, 0, 0) == -V1_ENOTDIR);
    struct v1_fs_info fs;
    V1_CHECK("fs info", V1(V1_SYS_FS_INFO, "/tmp", &fs, 0, 0, 0) == 0 && fs.total_bytes > 0);
    V1_CHECK("fs sync", V1(V1_SYS_FS_SYNC, 0, 0, 0, 0, 0) == 0);

    V1_CHECK("delete link", V1(V1_SYS_FILE_DELETE, LINK1, 0, 0, 0, 0) == 0);
    V1_CHECK("delete file", V1(V1_SYS_FILE_DELETE, FILE2, 0, 0, 0, 0) == 0);
    V1_CHECK("delete folder", V1(V1_SYS_DIR_DELETE, DIR, 0, 0, 0, 0) == 0);
    V1_CHECK("folder gone", V1(V1_SYS_FILE_STAT, DIR, &fi, 0, 0, 0) == -V1_ENOENT);
}

static void the_system(void)
{
    struct v1_system_info si;
    V1_CHECK("system info", V1(V1_SYS_SYSTEM_INFO, &si, 0, 0, 0, 0) == 0 &&
                            si.uptime_ms > 0 && si.processes >= 1 && si.ram_managed > 0);
    V1_CHECK("log", V1(V1_SYS_LOG, V1_LOG_WRITE, V1_LOG_INFO, "abiv1more: a v1 line", 20, 0)
                    == 20);
    V1_CHECK("log bad level", V1(V1_SYS_LOG, V1_LOG_WRITE, 9, "x", 1, 0) == -V1_EINVAL);
}

int v1_main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    time_and_clock();
    memory_and_ports();
    files_and_folders();
    the_system();
    if (v1_failures == 0)
        v1_say("abiv1more: a version 1 program still runs\n");
    return v1_failures;
}
