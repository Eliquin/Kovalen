/*
 * abi/program.h - what makes a file a Kovalen program, and what a program
 * finds on its stack when it starts. Shared by the kernel's loader
 * (proc/elf.c, proc/process.c), the user library's crt0 and linker
 * script (user/lib/crt0.asm, user/user.ld) and the musl port's start
 * files (user/musl/, docs/MUSL.md).
 *
 * THE KOVALEN MARK (PLAN.md section 5, "No foreign programs as they are")
 * Kovalen runs only programs built for Kovalen. Every program carries an
 * ELF note - a PT_NOTE segment holding the note
 *
 *     namesz = 8, descsz = 4, type = KOVALEN_NOTE_PROGRAM
 *     name   = "Kovalen\0"
 *     desc   = KOVALEN_NOTE_ABI (a 32-bit little-endian number)
 *
 * put there by Kovalen's start files (crt0 for the user library's
 * programs, crt1 of Kovalen's musl for ported ones). The loader refuses
 * every file without it (-ENOEXEC), so a program built for Linux, even a
 * static one that happens to fit Kovalen's memory layout, does not start:
 * the code that turns Linux system calls into Kovalen's lives in the C
 * library linked into a program, never in the kernel, and a file that was
 * not linked against it would hand Linux system call numbers to the
 * kernel. A program with an ABI number the kernel does not run - newer
 * than KOVALEN_NOTE_ABI, or older than KOVALEN_NOTE_ABI_MIN - is refused
 * too.
 *
 * THE ABI NUMBER IS THE APP INTERFACE'S VERSION (docs/APPS-SDK.md 1)
 * An app is linked statically: the system call numbers, the structures
 * and the window protocol it was built with are inside it for good.
 * Version N of that interface is frozen in src/abi/interface/vN.lock
 * (tools/app_interface.py, checked at every kernel build): an entry can
 * be added, never changed or taken away. A change that must break apps
 * is version N+1 - a new lock and KOVALEN_NOTE_ABI raised; the kernel
 * keeps running version N's programs until KOVALEN_NOTE_ABI_MIN is
 * raised past it (and the installer then says to update those apps). The mark is a promise by the build, not a signature: what
 * may RUN is still decided by execution control (S3) and verified boot.
 *
 * THE MINOR NUMBER: WHICH ADDITIONS (K889)
 * Additions to version N are frozen as vN.1, vN.2 ... (the locks beside
 * vN.lock). A program also carries, in the same PT_NOTE segment, a second
 * note
 *
 *     namesz = 8, descsz = 4, type = KOVALEN_NOTE_MINOR
 *     name   = "Kovalen\0"
 *     desc   = the M of the newest vN.M its start files were built with
 *
 * and the loader refuses (-ENOEXEC) a program of the kernel's newest
 * version N whose M is above KOVALEN_NOTE_ABI_MINOR: built for additions
 * this kernel doesn't have, it would otherwise start and see its new
 * calls fail one by one. A program of an older version runs whatever its
 * M (all of that version is frozen). A program with no minor note - every
 * one built before it existed - counts as M = 0 and runs as before. The
 * installer says "update Kovalen first" for the same case.
 *
 * THE INITIAL STACK (the System V ABI's, as on every Unix)
 *
 *   rsp ->  argc                                 (16-byte aligned)
 *           argv[0] ... argv[argc - 1], NULL
 *           envp[0] ... envp[envc - 1], NULL     (the environment,
 *                                                 proc/environment.h)
 *           auxv: (type, value) pairs ..., (AT_NULL, 0)
 *           ... the bytes the pointers above point at: the argument
 *           strings, AT_RANDOM's 16 bytes, the platform name, the
 *           program's path, and - when the program headers are not in
 *           any loaded segment - a copy of the program header table
 *
 * rdi = argc and rsi = argv as well, for the user library's crt0. The
 * auxiliary vector gives what a C library's start code needs; the types
 * are the System V ABI's numbers (the same as Linux's, which musl reads):
 *
 *   AT_PHDR, AT_PHENT, AT_PHNUM   the program headers in memory (where the
 *                                 TLS template, PT_TLS, is found)
 *   AT_PAGESZ                     4096
 *   AT_ENTRY                      the program's entry point
 *   AT_UID, AT_EUID, AT_GID, AT_EGID  who it runs as (always equal pairs:
 *                                 Kovalen has no set-user-id programs)
 *   AT_SECURE                     0
 *   AT_RANDOM                     16 unpredictable bytes (stack canaries,
 *                                 pointer guards, malloc's secrets)
 *   AT_HWCAP                      CPUID leaf 1's EDX (as Linux on x86-64)
 *   AT_HWCAP2                     0
 *   AT_CLKTCK                     100
 *   AT_PLATFORM                   "x86_64"
 *   AT_EXECFN                     the program's path
 *   AT_BASE, AT_FLAGS             0 (no dynamic linker)
 *   AT_MINSIGSTKSZ                the bytes the kernel's signal frame takes
 *                                 on this processor (abi/signal.h: the frame,
 *                                 the FPU image - larger with AVX and
 *                                 AVX-512 - and its alignment), as Linux
 *                                 gives it (K1244). A C library adds what its
 *                                 own handler glue needs (Kovalen's musl:
 *                                 sysconf(_SC_MINSIGSTKSZ), docs/MUSL.md)
 *   AT_KOVALEN_STACK              Kovalen's own: the size of the main
 *                                 stack in bytes (C libraries ignore types
 *                                 they don't know; Kovalen's musl reports
 *                                 it as RLIMIT_STACK)
 *
 * THE MAIN STACK'S SIZE (PLAN.md K232)
 * 256 KiB, unless the program's file asks for more in the size of its
 * PT_GNU_STACK program header - what the GNU linker writes for
 * `-z stack-size=N` (with Kovalen's musl: `-Wl,-z,stack-size=N`). At most
 * 64 MiB: a file asking for more is refused (-ENOEXEC). Less than 256 KiB
 * gets 256 KiB. The numbers are proc/process.h's USER_STACK_PAGES and
 * USER_STACK_MAX_PAGES.
 */
#ifndef ABI_PROGRAM_H
#define ABI_PROGRAM_H

#define KOVALEN_NOTE_NAME       "Kovalen"   /* namesz 8, with its '\0'       */
#define KOVALEN_NOTE_NAME_SIZE  8u
#define KOVALEN_NOTE_PROGRAM    1u          /* the note's type               */
#define KOVALEN_NOTE_ABI        1u          /* the newest ABI this kernel runs */
#define KOVALEN_NOTE_ABI_MIN    1u          /* the oldest it still runs        */
#define KOVALEN_NOTE_SIZE       24u         /* header 12 + name 8 + desc 4   */
#define KOVALEN_NOTE_MINOR      2u          /* the second note's type        */
#define KOVALEN_NOTE_ABI_MINOR  7u          /* the newest vN.M (of KOVALEN_NOTE_ABI)
                                             * this kernel runs (K889)         */

/* Auxiliary vector types (System V ABI / Linux numbering). */
#define AT_NULL         0
#define AT_IGNORE       1
#define AT_PHDR         3
#define AT_PHENT        4
#define AT_PHNUM        5
#define AT_PAGESZ       6
#define AT_BASE         7
#define AT_FLAGS        8
#define AT_ENTRY        9
#define AT_UID          11
#define AT_EUID         12
#define AT_GID          13
#define AT_EGID         14
#define AT_PLATFORM     15
#define AT_HWCAP        16
#define AT_CLKTCK       17
#define AT_SECURE       23
#define AT_RANDOM       25
#define AT_HWCAP2       26
#define AT_EXECFN       31
#define AT_MINSIGSTKSZ  51          /* K1244: the kernel's signal frame size */
/* Kovalen's own type, far above any the System V ABI or Linux uses. */
#define AT_KOVALEN_STACK 0x4b56     /* "KV": the main stack's size in bytes */

#endif
