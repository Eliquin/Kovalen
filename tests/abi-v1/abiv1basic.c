/*
 * abiv1basic - an "old" v1 program (tests/abi-v1/abiv1.h says why): the
 * console, time, files, memory, a pipe, a child. Exit code: the number
 * of failed checks. Run by the kernel test
 * `abi_v1_old_binaries_still_run` (src/proc/abi_probe_test.c).
 */
#include "abiv1.h"

#define V1_PATH "/tmp/abiv1basic.txt"

int v1_main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    V1_CHECK("getpid", V1(V1_SYS_GETPID, 0, 0, 0, 0, 0) > 0);
    i64 t0 = V1(V1_SYS_UPTIME, 0, 0, 0, 0, 0);
    V1_CHECK("sleep", V1(V1_SYS_SLEEP, 2, 0, 0, 0, 0) == 0);
    V1_CHECK("uptime", V1(V1_SYS_UPTIME, 0, 0, 0, 0, 0) >= t0 + 2);

    i64 h = V1(V1_SYS_FILE_OPEN, V1_PATH, V1_FILE_WRITE | V1_FILE_CREATE | V1_FILE_TRUNCATE,
               0, 0, 0);
    V1_CHECK("file create", h >= 0);
    V1_CHECK("file write", V1(V1_SYS_FILE_WRITE, h, "version-1", 9, 0, 0) == 9);
    V1_CHECK("close", V1(V1_SYS_HANDLE_CLOSE, h, 0, 0, 0, 0) == 0);
    V1_CHECK("close twice", V1(V1_SYS_HANDLE_CLOSE, h, 0, 0, 0, 0) == -V1_EBADF);
    h = V1(V1_SYS_FILE_OPEN, V1_PATH, V1_FILE_READ, 0, 0, 0);
    char buf[16];
    V1_CHECK("file seek", V1(V1_SYS_FILE_SEEK, h, 8, 0, 0, 0) == 8);
    V1_CHECK("file read", V1(V1_SYS_FILE_READ, h, buf, sizeof buf, 0, 0) == 1 && buf[0] == '1');
    V1_CHECK("file end", V1(V1_SYS_FILE_READ, h, buf, sizeof buf, 0, 0) == 0);
    V1(V1_SYS_HANDLE_CLOSE, h, 0, 0, 0, 0);
    struct v1_file_info info;
    V1_CHECK("stat", V1(V1_SYS_FILE_STAT, V1_PATH, &info, 0, 0, 0) == 0 &&
             info.type == V1_FILE_TYPE_FILE && info.size == 9);
    V1_CHECK("delete", V1(V1_SYS_FILE_DELETE, V1_PATH, 0, 0, 0, 0) == 0);
    V1_CHECK("stat gone", V1(V1_SYS_FILE_STAT, V1_PATH, &info, 0, 0, 0) == -V1_ENOENT);
    V1_CHECK("bad pointer", V1(V1_SYS_FILE_STAT, (void *)16, &info, 0, 0, 0) == -V1_EFAULT);

    i64 m = V1(V1_SYS_MEMORY_MAP, 8192, 0, 0, 0, 0);
    V1_CHECK("memory map", m > 0 && (m & 4095) == 0);
    if (m > 0) {
        volatile u8 *p = (volatile u8 *)m;
        V1_CHECK("memory zeroed", p[0] == 0 && p[8191] == 0);
        p[8191] = 5;
        V1_CHECK("memory unmap", V1(V1_SYS_MEMORY_UNMAP, m, 0, 0, 0, 0) == 0);
    }

    i32 ends[2] = { -1, -1 };
    V1_CHECK("pipe", V1(V1_SYS_PIPE, V1_PIPE_CREATE, ends, 0, 0, 0) == 0);
    V1_CHECK("pipe write", V1(V1_SYS_FILE_WRITE, ends[1], "ab", 2, 0, 0) == 2);
    V1_CHECK("pipe read", V1(V1_SYS_FILE_READ, ends[0], buf, 2, 0, 0) == 2 && buf[1] == 'b');
    V1(V1_SYS_HANDLE_CLOSE, ends[1], 0, 0, 0, 0);
    V1_CHECK("pipe end", V1(V1_SYS_FILE_READ, ends[0], buf, 1, 0, 0) == 0);
    V1(V1_SYS_HANDLE_CLOSE, ends[0], 0, 0, 0, 0);

    const char *child[] = { "hello" };
    i64 pid = V1(V1_SYS_SPAWN, "hello", child, 1, 0, 0);
    i32 code = -1;
    V1_CHECK("spawn", pid > 0);
    V1_CHECK("wait", V1(V1_SYS_WAIT, pid, &code, 0, 0, 0) == pid && code == 0);
    V1_CHECK("wait again", V1(V1_SYS_WAIT, pid, &code, 0, 0, 0) == -V1_ECHILD);
    V1_CHECK("spawn missing", V1(V1_SYS_SPAWN, "abiv1-no-such", child, 1, 0, 0) == -V1_ENOENT);

    if (v1_failures == 0)
        v1_say("abiv1basic: a version 1 program still runs\n");
    return v1_failures;
}
