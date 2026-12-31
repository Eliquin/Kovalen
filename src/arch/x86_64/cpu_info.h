/*
 * cpu_info.h - what kind of processor is this?
 *
 * The CPUID instruction answers questions about the processor: who made
 * it, its marketing name ("Intel(R) Core(TM) i7-7700K CPU @ 4.20GHz"),
 * its family/model numbers, and which optional instruction-set features
 * it has. We ask once at boot (cpu_info_collect) and keep the answers, so
 * the boot log, the `info` command and drivers can look them up cheaply.
 *
 * A HYPERVISOR (VMware, QEMU/KVM, Hyper-V, ...) sets CPUID bit "hypervisor
 * present" and answers an extra question (leaf 0x40000000) with its name.
 * That is how a guest OS knows it runs in a virtual machine.
 */
#ifndef ARCH_X86_64_CPU_INFO_H
#define ARCH_X86_64_CPU_INFO_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* Optional features, one bit each (see cpu_info_feature_names). */
enum cpu_feature {
    CPU_FEATURE_SSE2     = 1u << 0,
    CPU_FEATURE_SSE3     = 1u << 1,
    CPU_FEATURE_SSSE3    = 1u << 2,
    CPU_FEATURE_SSE4_1   = 1u << 3,
    CPU_FEATURE_SSE4_2   = 1u << 4,
    CPU_FEATURE_POPCNT   = 1u << 5,
    CPU_FEATURE_AES      = 1u << 6,
    CPU_FEATURE_AVX      = 1u << 7,
    CPU_FEATURE_AVX2     = 1u << 8,
    CPU_FEATURE_AVX512F  = 1u << 9,
    CPU_FEATURE_RDRAND   = 1u << 10,
    CPU_FEATURE_NX       = 1u << 11,     /* no-execute pages                 */
    CPU_FEATURE_SMEP     = 1u << 12,     /* kernel can't run user code       */
    CPU_FEATURE_SMAP     = 1u << 13,     /* kernel can't read user memory    */
    CPU_FEATURE_PAGE1GB  = 1u << 14,     /* 1 GiB pages                      */
    CPU_FEATURE_APIC     = 1u << 15,     /* local interrupt controller       */
    CPU_FEATURE_X2APIC   = 1u << 16,
    CPU_FEATURE_TSC      = 1u << 17,     /* time-stamp counter               */
    CPU_FEATURE_INVTSC   = 1u << 18,     /* ... at a constant rate           */
    CPU_FEATURE_XSAVE    = 1u << 19,
    CPU_FEATURE_FSGSBASE = 1u << 20,
    CPU_FEATURE_RDSEED   = 1u << 21,     /* the entropy source itself        */
};

struct cpu_info {
    char     vendor[13];          /* "GenuineIntel", "AuthenticAMD", ...      */
    char     brand[49];           /* marketing name, spaces trimmed; or ""    */
    uint32_t family, model, stepping;
    uint32_t features;            /* enum cpu_feature bits                    */
    /* CPUID leaf 1 EBX[23:16] (1 if HTT is clear): the APIC ids a package
     * RESERVES, rounded up to a power of two - 16 on the Legion's 12-thread
     * i7-10750H. Not a processor count (K1076): the count is the CPUs that
     * started, boot_log_processors and smp_topology_count. */
    uint32_t apic_ids_per_package;
    uint32_t physical_address_bits;  /* how much RAM it can address        */
    uint32_t virtual_address_bits;
    bool     hypervisor;          /* running inside a virtual machine         */
    char     hypervisor_vendor[13];  /* "VMwareVMware", "KVMKVMKVM", ...      */
};

/* Ask the CPU. Called once, early at boot; cheap and always succeeds. */
void cpu_info_collect(void);

/* The answers (all zero / empty before cpu_info_collect). */
const struct cpu_info *cpu_info(void);

/* A friendly hypervisor name: "VMware", "QEMU/KVM", ... or the raw vendor
 * string; NULL on real hardware. */
const char *cpu_hypervisor_name(void);

/*
 * The names of the features present, separated by spaces, written into
 * `out` (always '\0'-terminated, cut short if it doesn't fit). Returns
 * the length written.
 */
size_t cpu_info_feature_names(char *out, size_t size);

#endif
