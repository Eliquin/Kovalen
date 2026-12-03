/*
 * abi/exceptions.h - the names of the CPU exceptions (interrupt vectors
 * 0-31). Shared by the kernel (crash reports) and the user library
 * (describing why a child process crashed: see EXIT_CRASHED in
 * abi/syscall.h).
 */
#ifndef ABI_EXCEPTIONS_H
#define ABI_EXCEPTIONS_H

#include <stdint.h>

#define EXCEPTION_DIVIDE             0
#define EXCEPTION_BREAKPOINT         3
#define EXCEPTION_INVALID_OPCODE     6
#define EXCEPTION_DEVICE_UNAVAILABLE 7
#define EXCEPTION_GENERAL_PROTECTION 13
#define EXCEPTION_PAGE_FAULT         14
#define EXCEPTION_SIMD_FLOATING      19

static inline const char *exception_name_of(uint64_t vector)
{
    static const char *const names[32] = {
        "Divide by zero", "Debug", "Non-maskable interrupt", "Breakpoint",
        "Overflow", "Bound range exceeded", "Invalid opcode", "Device not available",
        "Double fault", "Coprocessor segment overrun", "Invalid TSS",
        "Segment not present", "Stack-segment fault", "General protection fault",
        "Page fault", "Reserved", "x87 floating point", "Alignment check",
        "Machine check", "SIMD floating point", "Virtualization", "Control protection",
        "Reserved", "Reserved", "Reserved", "Reserved", "Reserved", "Reserved",
        "Hypervisor injection", "VMM communication", "Security", "Reserved",
    };
    return vector < 32 ? names[vector] : "Unknown exception";
}

#endif
