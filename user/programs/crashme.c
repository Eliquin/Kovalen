/*
 * crashme - crashes on purpose, in many different ways.
 *
 * Every one of these would bring down the whole machine if the KERNEL did
 * it. Done by a user program, the CPU reports an exception, the kernel
 * ends just this program ("crashed: Page fault" etc.) and everything else
 * keeps running. Try `run crashme pagefault`, then keep using the shell.
 *
 *   null        read from address 0
 *   write-code  write into the program's own code (read-only)
 *   exec-data   jump into the stack (not executable)
 *   kernel      read kernel memory (the upper half)
 *   kernel-jump jump into kernel code
 *   ud2         execute an invalid instruction
 *   divide      divide by zero
 *   cli         try to disable interrupts (privileged)
 *   hlt         try to halt the CPU (privileged)
 *   port        try to read an I/O port (privileged)
 *   cr3         try to read a control register (privileged)
 *   int3        breakpoint instruction (#BP: SIGTRAP, a crash without a handler)
 *   sgdt        ask where the kernel's descriptor table is (blocked by UMIP;
 *               on a CPU without UMIP it works: "did not crash")
 *   stack       endless recursion until the stack runs out
 *   noncanonical  use an address in the "hole" of x86_64 addresses
 *   abort       a failed assert() in the C library (a normal exit, code 134)
 *   badfree     free() a pointer malloc never returned (also an abort)
 *   overflow    write past the end of a malloc block (abort at free)
 */
#include "kovalen.h"

static volatile int zero = 0;
static volatile bool keep_going = true;     /* always true; hides the endless
                                               recursion from the compiler */

static int recurse(int depth)
{
    volatile char pad[256];
    pad[0] = (char)depth;
    if (!keep_going)
        return 0;
    return recurse(depth + 1) + pad[0];
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: crashme <mode>  (see user/programs/crashme.c for the list)\n");
        return 1;
    }
    const char *mode = argv[1];
    printf("crashme: %s\n", mode);

    if (strcmp(mode, "null") == 0)
        return *(volatile int *)(uintptr_t)zero;
    /* For the session's tests: say "ready" like the desktop, then crash. */
    if (strcmp(mode, "ready-null") == 0) {
        login_ready();
        return *(volatile int *)(uintptr_t)zero;
    }
    if (strcmp(mode, "write-code") == 0) {
        *(volatile uint8_t *)(uintptr_t)main = 0xC3;
        return 0;
    }
    if (strcmp(mode, "exec-data") == 0) {
        volatile uint8_t code[16] = { 0xC3 };          /* "ret", on the stack */
        ((void (*)(void))(uintptr_t)code)();
        return 0;
    }
    if (strcmp(mode, "kernel") == 0)
        return *(volatile int *)0xffffffff80000000ull;
    if (strcmp(mode, "kernel-jump") == 0) {
        ((void (*)(void))0xffffffff80001000ull)();
        return 0;
    }
    if (strcmp(mode, "ud2") == 0)
        __asm__ volatile ("ud2");
    if (strcmp(mode, "divide") == 0)
        return 10 / zero;
    if (strcmp(mode, "cli") == 0)
        __asm__ volatile ("cli");
    if (strcmp(mode, "hlt") == 0)
        __asm__ volatile ("hlt");
    if (strcmp(mode, "port") == 0) {
        uint8_t value;
        __asm__ volatile ("inb $0x60, %0" : "=a"(value));
        return value;
    }
    if (strcmp(mode, "cr3") == 0) {
        uint64_t value;
        __asm__ volatile ("mov %%cr3, %0" : "=r"(value));
        return (int)value;
    }
    if (strcmp(mode, "int3") == 0)
        __asm__ volatile ("int3");
    if (strcmp(mode, "sgdt") == 0) {
        struct __attribute__((packed)) { uint16_t limit; uint64_t base; } gdt;
        __asm__ volatile ("sgdt %0" : "=m"(gdt));
        printf("crashme: the GDT is at %p\n", (void *)gdt.base);
    }
    if (strcmp(mode, "stack") == 0)
        return recurse(0);
    if (strcmp(mode, "noncanonical") == 0)
        return *(volatile int *)0x0000900000000000ull;
    if (strcmp(mode, "abort") == 0)
        assert(zero == 1);
    if (strcmp(mode, "badfree") == 0) {
        static char not_from_malloc[64] __attribute__((aligned(16)));
        free(not_from_malloc + 32);
    }
    if (strcmp(mode, "overflow") == 0) {
        char *p = malloc(10);
        memset(p, 'A', 20);
        free(p);
    }
    printf("crashme: unknown mode, or it did not crash\n");
    return 1;
}
