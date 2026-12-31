/*
 * cpu_info.c - identify the processor with CPUID. See cpu_info.h.
 *
 * CPUID "leaves" used here (the number goes in EAX):
 *   0x00000000  highest basic leaf; vendor string in EBX, EDX, ECX
 *   0x00000001  family/model/stepping (EAX), features (ECX, EDX),
 *               logical processor count (EBX bits 16-23)
 *   0x00000007  more features (EBX), subleaf 0
 *   0x40000000  hypervisor vendor string in EBX, ECX, EDX
 *   0x80000000  highest extended leaf
 *   0x80000001  extended features: NX, 1 GiB pages
 *   0x80000002-4  the brand string, 16 characters per leaf
 *   0x80000007  "invariant TSC"
 *   0x80000008  physical / virtual address widths
 * Every leaf is checked against the highest one the CPU reports before it
 * is used: asking for a leaf the CPU doesn't have returns garbage.
 */
#include "arch/x86_64/cpu_info.h"
#include "arch/x86_64/cpu.h"
#include "lib/string.h"

static struct cpu_info info;

const struct cpu_info *cpu_info(void)
{
    return &info;
}

/* Copy a register's 4 bytes as characters (CPUID strings are little-endian). */
static void put_register(char *out, uint32_t value)
{
    for (int i = 0; i < 4; i++)
        out[i] = (char)(value >> (8 * i));
}

/* "  Intel(R) Core(TM)  i7 " -> "Intel(R) Core(TM) i7": brand strings are
 * often padded with leading spaces and contain runs of spaces. */
static void tidy_spaces(char *s)
{
    char *out = s;
    bool space = true;                  /* drops leading spaces too */
    for (const char *in = s; *in; in++) {
        if (*in == ' ') {
            if (!space)
                *out++ = ' ';
            space = true;
        } else if ((unsigned char)*in >= 0x20 && (unsigned char)*in < 0x7F) {
            *out++ = *in;
            space = false;
        }
    }
    if (out > s && out[-1] == ' ')
        out--;
    *out = '\0';
}

void cpu_info_collect(void)
{
    uint32_t a, b, c, d;
    memset(&info, 0, sizeof info);

    cpuid(0, &a, &b, &c, &d);
    uint32_t max_basic = a;
    put_register(info.vendor + 0, b);
    put_register(info.vendor + 4, d);
    put_register(info.vendor + 8, c);
    info.vendor[12] = '\0';

    info.apic_ids_per_package = 1;
    if (max_basic >= 1) {
        cpuid(1, &a, &b, &c, &d);
        /* The displayed family/model add the "extended" fields for the
         * values that need them (Intel and AMD agree on this rule). */
        uint32_t base_family = (a >> 8) & 0xF, base_model = (a >> 4) & 0xF;
        info.family = base_family == 0xF ? base_family + ((a >> 20) & 0xFF) : base_family;
        info.model = (base_family == 0x6 || base_family == 0xF)
                     ? base_model | (((a >> 16) & 0xF) << 4) : base_model;
        info.stepping = a & 0xF;
        if ((d & (1u << 28)) && ((b >> 16) & 0xFF) > 0)   /* HTT: field valid */
            info.apic_ids_per_package = (b >> 16) & 0xFF;
        if (d & (1u << 4))  info.features |= CPU_FEATURE_TSC;
        if (d & (1u << 9))  info.features |= CPU_FEATURE_APIC;
        if (d & (1u << 26)) info.features |= CPU_FEATURE_SSE2;
        if (c & (1u << 0))  info.features |= CPU_FEATURE_SSE3;
        if (c & (1u << 9))  info.features |= CPU_FEATURE_SSSE3;
        if (c & (1u << 19)) info.features |= CPU_FEATURE_SSE4_1;
        if (c & (1u << 20)) info.features |= CPU_FEATURE_SSE4_2;
        if (c & (1u << 21)) info.features |= CPU_FEATURE_X2APIC;
        if (c & (1u << 23)) info.features |= CPU_FEATURE_POPCNT;
        if (c & (1u << 25)) info.features |= CPU_FEATURE_AES;
        if (c & (1u << 26)) info.features |= CPU_FEATURE_XSAVE;
        if (c & (1u << 28)) info.features |= CPU_FEATURE_AVX;
        if (c & (1u << 30)) info.features |= CPU_FEATURE_RDRAND;
        info.hypervisor = (c & (1u << 31)) != 0;
    }
    if (max_basic >= 7) {
        cpuid(7, &a, &b, &c, &d);
        if (b & (1u << 0))  info.features |= CPU_FEATURE_FSGSBASE;
        if (b & (1u << 5))  info.features |= CPU_FEATURE_AVX2;
        if (b & (1u << 18)) info.features |= CPU_FEATURE_RDSEED;
        if (b & (1u << 7))  info.features |= CPU_FEATURE_SMEP;
        if (b & (1u << 16)) info.features |= CPU_FEATURE_AVX512F;
        if (b & (1u << 20)) info.features |= CPU_FEATURE_SMAP;
    }

    if (info.hypervisor) {
        cpuid(0x40000000, &a, &b, &c, &d);
        put_register(info.hypervisor_vendor + 0, b);
        put_register(info.hypervisor_vendor + 4, c);
        put_register(info.hypervisor_vendor + 8, d);
        info.hypervisor_vendor[12] = '\0';
        tidy_spaces(info.hypervisor_vendor);    /* some pad with NULs/spaces */
    }

    cpuid(0x80000000, &a, &b, &c, &d);
    uint32_t max_extended = a;
    if (max_extended >= 0x80000001) {
        cpuid(0x80000001, &a, &b, &c, &d);
        if (d & (1u << 20)) info.features |= CPU_FEATURE_NX;
        if (d & (1u << 26)) info.features |= CPU_FEATURE_PAGE1GB;
    }
    if (max_extended >= 0x80000004) {
        for (uint32_t leaf = 0; leaf < 3; leaf++) {
            cpuid(0x80000002 + leaf, &a, &b, &c, &d);
            put_register(info.brand + leaf * 16 + 0, a);
            put_register(info.brand + leaf * 16 + 4, b);
            put_register(info.brand + leaf * 16 + 8, c);
            put_register(info.brand + leaf * 16 + 12, d);
        }
        info.brand[48] = '\0';
        tidy_spaces(info.brand);
    }
    if (max_extended >= 0x80000007) {
        cpuid(0x80000007, &a, &b, &c, &d);
        if (d & (1u << 8)) info.features |= CPU_FEATURE_INVTSC;
    }
    if (max_extended >= 0x80000008) {
        cpuid(0x80000008, &a, &b, &c, &d);
        info.physical_address_bits = a & 0xFF;
        info.virtual_address_bits = (a >> 8) & 0xFF;
    }
}

const char *cpu_hypervisor_name(void)
{
    static const struct { const char *vendor, *name; } known[] = {
        { "VMwareVMware", "VMware" },
        { "KVMKVMKVM",    "KVM" },
        { "TCGTCGTCGTCG", "QEMU" },
        { "Microsoft Hv", "Hyper-V" },
        { "VBoxVBoxVBox", "VirtualBox" },
        { "XenVMMXenVMM", "Xen" },
        { "bhyve bhyve",  "bhyve" },
    };
    if (!info.hypervisor)
        return NULL;
    for (size_t i = 0; i < sizeof known / sizeof known[0]; i++)
        if (strcmp(info.hypervisor_vendor, known[i].vendor) == 0)
            return known[i].name;
    return info.hypervisor_vendor[0] != '\0' ? info.hypervisor_vendor : "unknown hypervisor";
}

size_t cpu_info_feature_names(char *out, size_t size)
{
    static const struct { uint32_t bit; const char *name; } names[] = {
        { CPU_FEATURE_SSE2, "SSE2" },       { CPU_FEATURE_SSE3, "SSE3" },
        { CPU_FEATURE_SSSE3, "SSSE3" },     { CPU_FEATURE_SSE4_1, "SSE4.1" },
        { CPU_FEATURE_SSE4_2, "SSE4.2" },   { CPU_FEATURE_POPCNT, "POPCNT" },
        { CPU_FEATURE_AES, "AES" },         { CPU_FEATURE_AVX, "AVX" },
        { CPU_FEATURE_AVX2, "AVX2" },       { CPU_FEATURE_AVX512F, "AVX-512" },
        { CPU_FEATURE_RDRAND, "RDRAND" },   { CPU_FEATURE_RDSEED, "RDSEED" },
        { CPU_FEATURE_XSAVE, "XSAVE" },
        { CPU_FEATURE_NX, "NX" },           { CPU_FEATURE_SMEP, "SMEP" },
        { CPU_FEATURE_SMAP, "SMAP" },       { CPU_FEATURE_PAGE1GB, "1G-pages" },
        { CPU_FEATURE_APIC, "APIC" },       { CPU_FEATURE_X2APIC, "x2APIC" },
        { CPU_FEATURE_TSC, "TSC" },         { CPU_FEATURE_INVTSC, "invariant-TSC" },
        { CPU_FEATURE_FSGSBASE, "FSGSBASE" },
    };
    if (size == 0)
        return 0;
    size_t length = 0;
    out[0] = '\0';
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        if (!(info.features & names[i].bit))
            continue;
        size_t n = strlen(names[i].name);
        size_t needed = n + (length > 0 ? 1 : 0);
        if (length + needed >= size)
            break;                      /* doesn't fit: stop cleanly */
        if (length > 0)
            out[length++] = ' ';
        memcpy(out + length, names[i].name, n);
        length += n;
        out[length] = '\0';
    }
    return length;
}
