/*
 * raw.c - a C function making a raw Linux system call, linked into a C#
 * program for csharp-check-test (user/csharp/csharp.mk): the check
 * (tools/csharp_check_program.sh) must refuse the program and name this
 * function. Never shipped, never run.
 */
long raw_linux_getpid(void)
{
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(39L) : "rcx", "r11", "memory");
    return r;
}
