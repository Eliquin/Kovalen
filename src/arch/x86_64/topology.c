/*
 * topology.c - see topology.h.
 */
#include "arch/x86_64/topology.h"
#include "lib/string.h"

static void cpuid_sub(uint32_t leaf, uint32_t sub, uint32_t *a, uint32_t *b, uint32_t *c,
                      uint32_t *d)
{
    __asm__ volatile ("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d) : "a"(leaf), "c"(sub));
}

uint8_t topology_bits_for(uint32_t count)
{
    uint8_t n = 0;
    while (n < 32 && (1ull << n) < count)
        n++;
    return n;
}

void topology_split(uint32_t apic_id, uint8_t smt_shift, uint8_t package_shift,
                    struct cpu_topology *out)
{
    if (smt_shift > 31)
        smt_shift = 31;
    if (package_shift > 31)
        package_shift = 31;
    if (package_shift < smt_shift)
        package_shift = smt_shift;
    out->apic_id = apic_id;
    out->smt_shift = smt_shift;
    out->package_shift = package_shift;
    out->thread = apic_id & ((1u << smt_shift) - 1u);
    uint8_t core_bits = (uint8_t)(package_shift - smt_shift);
    out->core = (apic_id >> smt_shift) & ((1u << core_bits) - 1u);
    out->package = package_shift >= 32 ? 0 : apic_id >> package_shift;
}

enum core_type topology_core_type(uint32_t leaf_1a_eax)
{
    switch (leaf_1a_eax >> 24) {
    case 0x40: return CORE_TYPE_PERFORMANCE;
    case 0x20: return CORE_TYPE_EFFICIENT;
    default:   return CORE_TYPE_OTHER;
    }
}

/* Leaf 0x1F or 0x0B: walk the levels. The SMT level's shift numbers the
 * thread; the last level's shift is everything below the package. */
static bool extended(uint32_t leaf, struct cpu_topology *out)
{
    uint32_t a, b, c, d;
    cpuid_sub(leaf, 0, &a, &b, &c, &d);
    if ((b & 0xFFFF) == 0)
        return false;                   /* the leaf isn't implemented */
    uint32_t apic_id = d;
    uint8_t smt_shift = 0, package_shift = 0;
    bool smt_seen = false;
    for (uint32_t sub = 0; sub < 8; sub++) {
        cpuid_sub(leaf, sub, &a, &b, &c, &d);
        uint32_t type = (c >> 8) & 0xFF;
        if (type == 0 || (b & 0xFFFF) == 0)
            break;
        uint8_t shift = (uint8_t)(a & 0x1F);
        if (type == 1) {                /* SMT */
            smt_shift = shift;
            smt_seen = true;
        }
        package_shift = shift;
    }
    if (!smt_seen)
        smt_shift = 0;
    topology_split(apic_id, smt_shift, package_shift, out);
    return true;
}

void topology_identify(struct cpu_topology *out)
{
    memset(out, 0, sizeof *out);
    uint32_t a, b, c, d;
    cpuid_sub(0, 0, &a, &b, &c, &d);
    uint32_t max_leaf = a;
    bool intel = b == 0x756E6547 && d == 0x49656E69 && c == 0x6C65746E;    /* GenuineIntel */

    if (max_leaf >= 0x1F && extended(0x1F, out))
        out->source = TOPOLOGY_LEAF_1F;
    else if (max_leaf >= 0x0B && extended(0x0B, out))
        out->source = TOPOLOGY_LEAF_0B;
    else if (max_leaf >= 1) {
        cpuid_sub(1, 0, &a, &b, &c, &d);
        uint32_t apic_id = b >> 24;
        uint32_t logical = (d & (1u << 28)) ? (b >> 16) & 0xFF : 1;    /* HTT */
        uint32_t cores = 1;
        if (intel && max_leaf >= 4) {
            uint32_t a4, b4, c4, d4;
            cpuid_sub(4, 0, &a4, &b4, &c4, &d4);
            if ((a4 & 0x1F) != 0)       /* a cache described: the field holds */
                cores = (a4 >> 26) + 1;
        }
        if (logical == 0)
            logical = 1;
        if (cores > logical)
            cores = logical;
        if (intel || logical == 1) {
            uint8_t package_shift = topology_bits_for(logical);
            uint8_t core_shift = topology_bits_for(cores);
            uint8_t smt_shift = package_shift >= core_shift ? package_shift - core_shift : 0;
            topology_split(apic_id, smt_shift, package_shift, out);
            out->source = TOPOLOGY_LEGACY;
        } else {
            /* Another vendor's older part: its core numbering is not in
             * these leaves. Each processor a core of its own. */
            topology_split(apic_id, 0, 0, out);
            out->core = apic_id;
            out->source = TOPOLOGY_ALONE;
        }
    } else {
        out->source = TOPOLOGY_ALONE;
    }

    out->core_type = CORE_TYPE_SAME;
    if (max_leaf >= 7) {
        cpuid_sub(7, 0, &a, &b, &c, &d);
        if ((d & (1u << 15)) && max_leaf >= 0x1A) {     /* a hybrid part */
            cpuid_sub(0x1A, 0, &a, &b, &c, &d);
            out->core_type = (uint8_t)topology_core_type(a);
        }
    }
}
