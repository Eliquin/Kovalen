/*
 * percpu.c - the CPUs' own data (see percpu.h).
 */
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/cpu.h"
#include "lib/panic.h"

struct cpu boot_cpu = {
    .self = &boot_cpu,
    .index = 0,
};

/* Every CPU in use, by index. Entries are written once, by the boot CPU,
 * before the CPU they describe starts scheduling; read by anyone. */
static struct cpu *cpus[MAX_CPUS] = { &boot_cpu };
static volatile uint32_t count = 1;

void percpu_install(struct cpu *c)
{
    KASSERT(c->self == c);
    wrmsr(MSR_GS_BASE, (uint64_t)c);
    /* The "user" value that the first swapgs into a program hands over.
     * Programs start with GS base 0 (they never set it). */
    wrmsr(MSR_KERNEL_GS_BASE, 0);
}

uint32_t cpu_count(void)
{
    return count;
}

struct cpu *cpu_at(uint32_t index)
{
    return index < MAX_CPUS ? cpus[index] : NULL;
}

void percpu_register(struct cpu *c)
{
    KASSERT(c->index < MAX_CPUS && cpus[c->index] == NULL);
    cpus[c->index] = c;
    /* Publish the struct before the count that makes it visible. */
    __atomic_store_n(&count, c->index + 1 > count ? c->index + 1 : count, __ATOMIC_RELEASE);
}
