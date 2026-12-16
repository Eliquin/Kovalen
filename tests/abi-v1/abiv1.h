/*
 * abiv1.h - version 1 of the app interface, written out by hand for the
 * old-binary check (tests/abi-v1/build.sh, G4b; docs/APPS-SDK.md
 * section 1).
 *
 * WHY A COPY: these programs stand for apps built long ago. An app built
 * then carries the numbers and layouts it was compiled with, whatever
 * src/abi/ says today. So they include nothing of today's tree - not
 * src/abi/, not the user library, not its crt0 or linker script - only
 * this file, with every number and layout as version 1 froze it
 * (src/abi/interface/v1.lock has each one). A kernel that broke v1 breaks
 * them, even if the headers were changed along with it.
 *
 * PINNED: tests/abi-v1/SHA256SUMS holds every file's hash, and build.sh
 * refuses to build a file that differs. Never edit a file here: add a new
 * one (and its line) for a new check. Only a new interface version (v2)
 * may retire them.
 */
#ifndef ABIV1_H
#define ABIV1_H

typedef unsigned long      u64;
typedef long               i64;
typedef unsigned int       u32;
typedef int                i32;
typedef unsigned char      u8;

/* System call numbers (abi/syscall.h, v1). */
#define V1_SYS_EXIT          0
#define V1_SYS_CONSOLE_WRITE 1
#define V1_SYS_SLEEP         3
#define V1_SYS_UPTIME        4
#define V1_SYS_GETPID        6
#define V1_SYS_SPAWN         7
#define V1_SYS_WAIT          8
#define V1_SYS_MEMORY_MAP    11
#define V1_SYS_MEMORY_UNMAP  12
#define V1_SYS_HANDLE_CLOSE  13
#define V1_SYS_FILE_OPEN     21
#define V1_SYS_FILE_READ     22
#define V1_SYS_FILE_WRITE    23
#define V1_SYS_FILE_SEEK     24
#define V1_SYS_FILE_STAT     28
#define V1_SYS_FILE_DELETE   30
#define V1_SYS_THREAD        71
#define V1_SYS_FUTEX         72
#define V1_SYS_PIPE          75

/* abi/file.h */
#define V1_FILE_READ     1u
#define V1_FILE_WRITE    2u
#define V1_FILE_CREATE   4u
#define V1_FILE_TRUNCATE 8u
#define V1_FILE_TYPE_FILE 1u
struct v1_file_info {               /* 56 bytes */
    u32 type, attributes;
    u64 size;
    i64 modified, created;
    u32 mode, uid, gid, links;
};

/* abi/thread.h */
#define V1_THREAD_CREATE 0u
#define V1_THREAD_EXIT   1u
#define V1_THREAD_JOIN   2u
#define V1_FUTEX_WAIT    0u
#define V1_FUTEX_WAKE    1u

/* abi/pipe.h */
#define V1_PIPE_CREATE   0u

/* abi/errno.h (negated by the kernel) */
#define V1_ENOENT 2
#define V1_EBADF  9
#define V1_EAGAIN 11
#define V1_EFAULT 14
#define V1_EINVAL 22
#define V1_ECHILD 10

#define V1_TIMEOUT_FOREVER (~0ul)

static inline i64 v1_call(u64 n, u64 a, u64 b, u64 c, u64 d, u64 e)
{
    i64 r;
    register u64 r10 __asm__("r10") = d;
    register u64 r8 __asm__("r8") = e;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8)
                     : "rcx", "r11", "memory");
    return r;
}
#define V1(n, a, b, c, d, e) \
    v1_call((n), (u64)(a), (u64)(b), (u64)(c), (u64)(d), (u64)(e))

static u64 v1_strlen(const char *s)
{
    u64 n = 0;
    while (s[n] != '\0')
        n++;
    return n;
}

static void v1_say(const char *s)
{
    V1(V1_SYS_CONSOLE_WRITE, s, v1_strlen(s), 0, 0, 0);
}

static int v1_failures;
#define V1_CHECK(name, cond)                                             \
    do {                                                                 \
        if (!(cond)) {                                                   \
            v1_say("abiv1: FAILED ");                                    \
            v1_say(name);                                                \
            v1_say("\n");                                                \
            v1_failures++;                                               \
        }                                                                \
    } while (0)

/* The program's start (what crt0 did in v1: argc in rdi, argv in rsi),
 * and the Kovalen mark with ABI 1 (abi/program.h). */
int v1_main(int argc, char **argv);
__asm__(".text\n"
        ".global _start\n"
        "_start:\n"
        "    xor %ebp, %ebp\n"
        "    call v1_main\n"
        "    mov %eax, %edi\n"
        "    xor %eax, %eax\n"          /* V1_SYS_EXIT */
        "    syscall\n"
        "    ud2\n"
        ".section .note.kovalen, \"a\", @note\n"
        ".balign 4\n"
        ".long 8, 4, 1\n"
        ".asciz \"Kovalen\"\n"
        ".long 1\n"
        ".text\n");

#endif
