/*
 * irq_vector.h - interrupt vectors handed out at run time, and the
 * interrupt counts of every device.
 *
 * WHY A VECTOR ALLOCATOR
 * A device that interrupts "by message" (MSI, MSI-X: drivers/pci_msi.h)
 * does not raise a wire: it writes a small message to the local APIC of
 * one CPU, and the message names the IDT VECTOR to run there. Wires had
 * fixed vectors (the 8259's 16 lines are 32-47); messages need numbers
 * given out while drivers start, and given back when one stops using
 * them. Vectors 64-239 are that pool (vectors.h). Each number is used on
 * ONE CPU at a time, so a number is enough to find the handler - simple,
 * and 176 vectors are far more than a laptop needs (an NVMe SSD with two
 * queues, a USB controller, Wi-Fi, two sound controllers, the IOMMU).
 *
 * WHICH CPU (steering)
 * A vector is given to the online CPU that has the fewest so far, so the
 * devices' interrupts spread over the processors instead of all landing
 * on processor 0, which already takes the 8259's (keyboard, PIT, AHCI,
 * the network cards' legacy lines). Every handler here only notes what
 * happened and wakes a thread - none of them cares which CPU it runs on.
 * A caller that needs processor 0 (because what it wakes must run
 * before the other CPUs start) asks for it. Without a local APIC that
 * accepts interrupts (a machine with no APIC, or one the firmware hid)
 * nothing is handed out at all: irq_vector_usable() says so.
 *
 * HANDLERS
 * A handler runs with interrupts off, on the CPU the vector belongs to,
 * like every interrupt handler (idt.h): it must be quick and must not
 * sleep. It is given the context pointer it was registered with. The
 * local APIC is told "done" (EOI) after it returns. Message interrupts
 * are edge-triggered: one message, one call, nothing to quieten.
 */
#ifndef ARCH_X86_64_IRQ_VECTOR_H
#define ARCH_X86_64_IRQ_VECTOR_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

typedef void (*irq_vector_handler_t)(void *context);

/* What kind of interrupt a counted source is (for the System Monitor). */
enum irq_kind {
    IRQ_KIND_LEGACY = 1,            /* a line of the 8259 PIC              */
    IRQ_KIND_MSI    = 2,
    IRQ_KIND_MSIX   = 3,
    IRQ_KIND_OTHER  = 4,            /* by message, not from a PCI function
                                       (the IOMMU's fault interrupt)       */
};

#define IRQ_NAME_MAX 32

/* Can vectors be handed out on this machine (is the boot CPU's local
 * APIC on and accepting interrupts)? False with a reason otherwise. */
bool irq_vector_usable(const char **reason);

/*
 * Take a free vector for `handler`. `name` (copied, cut to IRQ_NAME_MAX)
 * says whose it is, e.g. "nvme0 queue 1 (01:00.0)". cpu < 0: pick the
 * least used online CPU; else that CPU (it must be online). On success
 * *vector and *cpu say where it is, *apic_id the local APIC id a message
 * must name. 0, -ENOSPC (all taken), -ENODEV (no usable local APIC),
 * -EINVAL.
 */
int  irq_vector_alloc(const char *name, enum irq_kind kind, irq_vector_handler_t handler,
                      void *context, int cpu, uint8_t *vector, uint32_t *cpu_out,
                      uint32_t *apic_id);

/* Give it back. When this returns, the handler is not running anywhere
 * and will not be called again (an interrupt still on its way is counted
 * as stray and ignored). Must not be called from an interrupt handler. */
void irq_vector_free(uint8_t vector);

/* How many times it fired since it was allocated (0 for a free one). */
uint64_t irq_vector_count(uint8_t vector);

/* Messages that arrived on a dynamic vector nobody owns. */
uint64_t irq_vector_stray_count(void);

/* How many dynamic vectors are in use, and how many there are. */
size_t irq_vector_in_use(void);
size_t irq_vector_capacity(void);

/* ---- for idt.c only ---------------------------------------------------- */

/* Run the handler of a dynamic vector (interrupts off, inside
 * this_cpu_irq_enter); the caller sends the EOI. */
void irq_vector_dispatch(uint8_t vector);

/* Count one interrupt of 8259 line `irq` (0-15). */
void irq_vector_count_legacy(int irq);

/* ---- the counts, for the System Monitor ------------------------------- */

struct irq_stat {
    enum irq_kind kind;
    uint8_t  vector;                /* the IDT vector (legacy: 32 + line)  */
    uint8_t  line;                  /* legacy: the 8259 line, else 0xFF    */
    uint32_t cpu;                   /* the CPU it is delivered to          */
    uint64_t count;                 /* since boot (legacy) or since it was
                                       allocated (messages)                */
    char     name[IRQ_NAME_MAX];    /* whose (legacy: "IRQ n")             */
};

/*
 * A copy of every interrupt source that has fired or is allocated: the
 * 8259 lines that fired at least once, then every allocated vector.
 * Fills at most `max` entries and returns how many there are in all (so
 * a caller can see it needs a bigger array). Read-only, takes no lock a
 * caller could hold; callable from any thread (not from interrupt
 * handlers).
 */
size_t irq_stats_snapshot(struct irq_stat *out, size_t max);

#endif
