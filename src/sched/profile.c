/*
 * profile.c - the sampling profiler. See profile.h.
 */
#include "sched/profile.h"
#include "sched/thread.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/percpu.h"
#include "proc/process.h"
#include "drivers/timer.h"
#include "sync/mutex.h"
#include "mm/kheap.h"
#include "lib/elf_symbols.h"
#include "lib/kprintf.h"
#include "lib/errno.h"
#include "lib/string.h"

#define SAMPLES_MAX 65536               /* 2 MiB: 8 processors for 8 s     */

struct sample {
    uint64_t rip;
    uint16_t cpu;
    uint8_t  user, idle;
    char     program[20];               /* a program's samples: its name   */
};

static struct sample *samples;
static uint64_t next_sample;            /* atomic: the next slot to fill  */
static bool active;                     /* atomic                         */
static struct mutex profile_lock = MUTEX_INIT(profile_lock, "profiler");

void profile_sample(const struct interrupt_frame *frame)
{
    if (!__atomic_load_n(&active, __ATOMIC_ACQUIRE))
        return;
    uint64_t i = __atomic_fetch_add(&next_sample, 1, __ATOMIC_RELAXED);
    if (i >= SAMPLES_MAX)
        return;                         /* counted as dropped at the end  */
    struct sample *s = &samples[i];
    struct cpu *c = this_cpu();
    struct thread *t = thread_current();
    s->rip = frame->rip;
    s->cpu = (uint16_t)this_cpu_index();
    s->user = (frame->cs & 3) == 3;
    s->idle = t != NULL && c != NULL && t == c->idle;
    s->program[0] = '\0';
    if (s->user && t != NULL && t->process != NULL)
        strlcpy(s->program, t->process->name, sizeof s->program);
}

/* Add `samples` to `name` in list[*count] (linear: a few hundred names). */
static void count_name(struct profile_entry *list, size_t *count, size_t max,
                       const char *name, size_t length)
{
    if (length >= sizeof list[0].name)
        length = sizeof list[0].name - 1;
    for (size_t i = 0; i < *count; i++)
        if (strncmp(list[i].name, name, length) == 0 && list[i].name[length] == '\0') {
            list[i].samples++;
            return;
        }
    if (*count == max)
        return;                         /* (the rest under "other")       */
    memcpy(list[*count].name, name, length);
    list[*count].name[length] = '\0';
    list[*count].samples = 1;
    (*count)++;
}

static void top(struct profile_entry *list, size_t count, struct profile_entry *out,
                size_t *out_count)
{
    *out_count = 0;
    for (size_t k = 0; k < PROFILE_TOP && k < count; k++) {
        size_t best = count;
        for (size_t i = 0; i < count; i++)
            if (list[i].samples > 0 && (best == count || list[i].samples > list[best].samples))
                best = i;
        if (best == count)
            break;
        out[(*out_count)++] = list[best];
        list[best].samples = 0;
    }
}

#define NAMES_MAX 512

int profile_run(uint64_t ms, struct profile_result *out)
{
    if (ms == 0 || ms > PROFILE_SECONDS_MAX * 1000ull)
        return -EINVAL;
    if (!mutex_trylock(&profile_lock))
        return -EBUSY;
    int err = 0;
    struct profile_entry *names = NULL;
    samples = kmalloc(SAMPLES_MAX * sizeof *samples);
    names = kmalloc(2 * NAMES_MAX * sizeof *names);
    if (samples == NULL || names == NULL) {
        err = -ENOMEM;
        goto out;
    }
    __atomic_store_n(&next_sample, 0, __ATOMIC_RELAXED);
    uint64_t start = timer_uptime_ms();
    __atomic_store_n(&active, true, __ATOMIC_RELEASE);
    thread_sleep_ms(ms);
    __atomic_store_n(&active, false, __ATOMIC_RELEASE);
    /* A timer interrupt that saw `active` just before may still be
     * writing its sample: wait out one tick on every processor. */
    thread_sleep_ms(3);

    memset(out, 0, sizeof *out);
    out->ms = timer_uptime_ms() - start;
    uint64_t taken = __atomic_load_n(&next_sample, __ATOMIC_RELAXED);
    size_t n = taken > SAMPLES_MAX ? SAMPLES_MAX : (size_t)taken;
    out->dropped = taken - n;
    struct profile_entry *kernel = names, *user = names + NAMES_MAX;
    size_t kernel_count = 0, user_count = 0;
    uint64_t cpus_seen = 0;
    for (size_t i = 0; i < n; i++) {
        const struct sample *s = &samples[i];
        out->samples++;
        if (s->cpu < 64)
            cpus_seen |= 1ull << s->cpu;
        if (s->idle) {
            out->idle++;
        } else if (s->user) {
            out->user++;
            const char *p = s->program[0] ? s->program : "?";
            count_name(user, &user_count, NAMES_MAX, p, strnlen(p, sizeof s->program));
        } else {
            out->kernel++;
            struct elf_symbol sym;
            if (kernel_symbol_lookup(s->rip, &sym))
                count_name(kernel, &kernel_count, NAMES_MAX, sym.name, sym.name_length);
            else
                count_name(kernel, &kernel_count, NAMES_MAX, "?", 1);
        }
    }
    for (; cpus_seen != 0; cpus_seen &= cpus_seen - 1)
        out->cpus++;                    /* (no popcount helper in the kernel) */
    top(kernel, kernel_count, out->kernel_top, &out->kernel_count);
    top(user, user_count, out->user_top, &out->user_count);
out:
    kfree(samples);
    samples = NULL;
    kfree(names);
    mutex_unlock(&profile_lock);
    return err;
}

static unsigned percent_tenths(uint64_t part, uint64_t whole)
{
    return whole ? (unsigned)(part * 1000 / whole) : 0;
}

static void print_list(const char *title, const struct profile_entry *list, size_t count,
                       uint64_t whole)
{
    kprintf("%s\n", title);
    if (count == 0)
        kprintf("    (none)\n");
    for (size_t i = 0; i < count; i++) {
        unsigned p = percent_tenths(list[i].samples, whole);
        kprintf("  %3u.%u%%  %6lu  %s\n", p / 10, p % 10, (unsigned long)list[i].samples,
                list[i].name);
    }
}

void profile_print(const struct profile_result *r)
{
    unsigned idle = percent_tenths(r->idle, r->samples);
    unsigned kern = percent_tenths(r->kernel, r->samples);
    unsigned user = percent_tenths(r->user, r->samples);
    kprintf("%lu samples in %lu ms on %u processor(s)%s\n", (unsigned long)r->samples,
            (unsigned long)r->ms, r->cpus, r->dropped ? " (some dropped: too many)" : "");
    kprintf("  idle %u.%u%%, kernel %u.%u%%, programs %u.%u%%\n", idle / 10, idle % 10,
            kern / 10, kern % 10, user / 10, user % 10);
    print_list("Kernel functions (of all samples):", r->kernel_top, r->kernel_count, r->samples);
    print_list("Programs (of all samples):", r->user_top, r->user_count, r->samples);
}
