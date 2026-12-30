/*
 * idt.c - set up the Interrupt Descriptor Table (IDT) and handle interrupts.
 *
 * The IDT is a table with up to 256 entries. Entry N tells the CPU: "when
 * interrupt number N happens, jump to THIS address". We fill in entries
 * 0-239 with the stubs from interrupts.asm (vectors.h says who uses
 * which). All of them end up calling interrupt_handler() below, which
 * decides what to do based on the number.
 */
#include <stdint.h>
#include "arch/x86_64/idt.h"
#include "arch/x86_64/efi_call.h"
#include "abi/exceptions.h"
#include "lib/errno.h"
#include "arch/x86_64/gdt.h"
#include "arch/x86_64/pic.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/stacktrace.h"
#include "arch/x86_64/probe.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/vectors.h"
#include "arch/x86_64/smp.h"
#include "arch/x86_64/tlb.h"
#include "arch/x86_64/lapic.h"
#include "arch/x86_64/irq_vector.h"
#include "arch/x86_64/io.h"
#include "sync/spinlock.h"
#include "mm/vmm.h"
#include "mm/fault.h"
#include "sched/thread.h"
#include "proc/process.h"
#include "proc/signal.h"
#include "lib/kprintf.h"
#include "drivers/serial.h"
#include "drivers/sensors/watchdog.h"
#include "drivers/screen.h"
#include "boot/boot_info.h"
#include "lib/panic.h"
#include "lib/elf_symbols.h"
#include "lib/crash_report.h"
#include "arch/x86_64/mce.h"

/*
 * One IDT entry is 16 bytes. The handler address is split into three parts
 * (low 16 bits, middle 16 bits, high 32 bits) - again for backwards
 * compatibility with older CPUs.
 */
struct __attribute__((packed)) idt_entry {
    uint16_t offset_low;    /* handler address bits 0-15                      */
    uint16_t selector;      /* code segment to use: our kernel code (0x08)    */
    uint8_t  ist;           /* emergency stack number, 0 = don't switch       */
    uint8_t  type_attr;     /* entry type + who may trigger it (see below)    */
    uint16_t offset_mid;    /* handler address bits 16-31                     */
    uint32_t offset_high;   /* handler address bits 32-63                     */
    uint32_t zero;          /* reserved, must be 0                            */
};
STATIC_ASSERT(sizeof(struct idt_entry) == 16, "the CPU requires 16-byte IDT entries");

/* The structure for the LIDT instruction, just like for the GDT. */
struct __attribute__((packed)) idt_pointer {
    uint16_t limit;
    uint64_t base;
};

/* The table itself: 256 entries, but we only fill in those of vectors.h.
 * The rest stay "not present"; if one is ever triggered, the CPU raises a
 * general protection fault, which we DO handle and report. All CPUs share
 * this one table (it never changes after idt_init). */
static struct idt_entry idt[256];

/* The stub addresses, defined in interrupts.asm. */
extern uint64_t isr_stub_table[VECTOR_STUB_COUNT];
extern void isr_stub_spurious(void);

/* For each hardware IRQ (0-15): which C function to call, if any. */
static irq_handler_t irq_handlers[16];

/* Shared lines: up to 4 handlers each (see irq_register_shared). */
#define SHARED_PER_LINE      4
#define UNCLAIMED_LIMIT      10000   /* in a row, before the line is masked */
static struct {
    shared_irq_handler_t handler;
    void                *context;
} shared_handlers[16][SHARED_PER_LINE];
static uint32_t unclaimed_streak[16];
/* CPUs inside a line's exclusive handler now (it runs outside the lock):
 * irq_unregister waits for 0. */
static uint32_t exclusive_running[16];

/* Registering, unregistering and running the handlers of a line can
 * happen on different CPUs at once (the PIC's interrupts arrive on the
 * boot CPU, drivers may unregister anywhere): this lock keeps a handler
 * from being run while it is being removed. */
static struct spinlock handlers_lock = SPINLOCK_INIT("IRQ handlers");

bool in_interrupt(void)
{
    /* Per CPU (percpu.h): handlers run with interrupts off, so they never
     * nest on one CPU - but another CPU may be in one at the same time. */
    return this_cpu_irq_nesting() != 0;
}

/* Names for the CPU exceptions, for nice error messages. */

#define EXCEPTION_NMI           2
#define EXCEPTION_DOUBLE_FAULT  8
#define EXCEPTION_MACHINE_CHECK 18

const char *exception_name(uint64_t vector)
{
    return exception_name_of(vector);
}

static void set_entry(int number, uint64_t handler_address, uint8_t ist)
{
    struct idt_entry *e = &idt[number];
    e->offset_low  = handler_address & 0xFFFF;
    e->offset_mid  = (handler_address >> 16) & 0xFFFF;
    e->offset_high = (handler_address >> 32) & 0xFFFFFFFF;
    e->selector    = KERNEL_CODE_SELECTOR;
    e->ist         = ist;
    /*
     * 0x8E = 1000 1110:
     *   bit 7    = 1    present (this entry is valid)
     *   bits 5-6 = 00   ring 0: only the kernel may trigger it with "int"
     *   bits 0-3 = 1110 "interrupt gate": the CPU automatically disables
     *                   further interrupts while our handler runs
     */
    e->type_attr   = 0x8E;
    e->zero        = 0;
}

void idt_load(void)
{
    struct idt_pointer ptr = {
        .limit = sizeof(idt) - 1,
        .base  = (uint64_t)&idt,
    };
    __asm__ volatile ("lidt %0" : : "m"(ptr));
}

/*
 * The IDT from the very first instruction of kmain (K139). Limine leaves
 * the interrupt table undefined, so a fault before idt_init used to be a
 * triple fault: the machine restarted or froze with a black screen and no
 * word of what went wrong (the Legion, December 2026). Now the 32
 * exception vectors point at the usual stubs, in Limine's code segment
 * (our GDT isn't loaded yet), and interrupt_handler sends them to
 * early_exception() until idt_init replaces the table.
 */
static volatile bool early_mode;
static volatile int early_depth;

void idt_init_early(void)
{
    uint16_t cs;
    __asm__ volatile ("mov %%cs, %0" : "=r"(cs));
    for (int i = 0; i < 32; i++) {
        set_entry(i, isr_stub_table[i], 0);
        idt[i].selector = cs;
    }
    early_mode = true;
    idt_load();
}

bool idt_early_mode(void)
{
    return early_mode;
}

/* A fault before the real IDT: say what and where - on the serial port,
 * and on the screen, setting it up from Limine's answer if the kernel
 * hadn't yet - then stop. */
__attribute__((noreturn)) static void early_exception(const struct interrupt_frame *f,
                                                      uint64_t cr2)
{
    if (early_depth++ > 0) {
        /* Faulted while reporting: what's certain to work only. */
        serial_write("\n[early boot] another fault while reporting one; stopped\n");
        cpu_halt_forever();
    }
    if (screen_columns() == 0)
        boot_info_early_screen();
    kprintf_unlocked("\n\n[early boot] FATAL: %s (exception %lu) before the kernel's own "
                     "interrupt table was ready\n",
                     exception_name_of(f->vector), f->vector);
    kprintf_unlocked("  at rip %016lx  error code %lx  rsp %016lx\n", f->rip, f->error_code,
                     f->rsp);
    if (f->vector == EXCEPTION_PAGE_FAULT)
        kprintf_unlocked("  faulting address %016lx (%s, %s)\n", cr2,
                         f->error_code & 1 ? "a protection violation" : "a page not mapped",
                         f->error_code & 2 ? "writing" : "reading");
    kprintf_unlocked("  rax %016lx  rbx %016lx  rcx %016lx  rdx %016lx\n", f->rax, f->rbx,
                     f->rcx, f->rdx);
    kprintf_unlocked("  rsi %016lx  rdi %016lx  rbp %016lx\n", f->rsi, f->rdi, f->rbp);
    kprintf_unlocked("  Please photograph this screen: it says where the boot stopped.\n");
    cpu_halt_forever();
}

void idt_init(void)
{
    early_mode = false;
    for (int i = 0; i < VECTOR_STUB_COUNT; i++)
        set_entry(i, isr_stub_table[i], 0);
    set_entry(VECTOR_SPURIOUS, (uint64_t)isr_stub_spurious, 0);

    /* int3 may be used by programs (a breakpoint, as debuggers set it):
     * DPL 3, so it arrives as #BP (SIGTRAP, K95) instead of a #GP for
     * using a kernel-only gate. 0xEE = present, ring 3, interrupt gate. */
    idt[EXCEPTION_BREAKPOINT].type_attr = 0xEE;

    /* These three always run on their own emergency stack (see gdt.c). */
    set_entry(EXCEPTION_DOUBLE_FAULT,  isr_stub_table[EXCEPTION_DOUBLE_FAULT],  IST_DOUBLE_FAULT);
    set_entry(EXCEPTION_NMI,           isr_stub_table[EXCEPTION_NMI],           IST_NMI);
    set_entry(EXCEPTION_MACHINE_CHECK, isr_stub_table[EXCEPTION_MACHINE_CHECK], IST_MACHINE_CHECK);

    idt_load();
}

/* How many interrupts each legacy line delivered, and how many spurious
 * ones the PIC reported (the System Monitor's interrupt view). */
static uint64_t irq_counts[16];
static uint64_t spurious_irqs;

void idt_irq_counts(uint64_t counts[16], uint64_t *spurious, uint32_t *handled_mask)
{
    uint32_t mask = 0;
    uint64_t flags = spin_lock_irqsave(&handlers_lock);
    for (int i = 0; i < 16; i++) {
        counts[i] = __atomic_load_n(&irq_counts[i], __ATOMIC_RELAXED);
        bool handled = irq_handlers[i] != NULL;
        for (int k = 0; k < SHARED_PER_LINE; k++)
            handled |= shared_handlers[i][k].handler != NULL;
        if (handled)
            mask |= 1u << i;
    }
    spin_unlock_irqrestore(&handlers_lock, flags);
    *spurious = __atomic_load_n(&spurious_irqs, __ATOMIC_RELAXED);
    *handled_mask = mask;
}

int irq_try_register(int irq, irq_handler_t handler)
{
    KASSERT(irq >= 0 && irq < 16);
    KASSERT(handler != NULL);
    /* Looked at and taken in one hold of the lock: irq_register_shared
     * checks the exclusive slot under it too, so of two at once exactly
     * one wins (K876). */
    uint64_t flags = spin_lock_irqsave(&handlers_lock);
    bool available = irq_handlers[irq] == NULL;
    for (int i = 0; i < SHARED_PER_LINE; i++)
        available = available && shared_handlers[irq][i].handler == NULL;
    if (available)
        irq_handlers[irq] = handler;
    spin_unlock_irqrestore(&handlers_lock, flags);
    return available ? 0 : -EBUSY;
}

void irq_register(int irq, irq_handler_t handler)
{
    /* Two drivers fighting over one IRQ line is a configuration bug. */
    if (irq_try_register(irq, handler) != 0)
        panic("IRQ %d: a second driver asked for a line that is taken", irq);
}

void irq_unregister(int irq, irq_handler_t handler)
{
    KASSERT(irq >= 0 && irq < 16);
    KASSERT(!in_interrupt());
    uint64_t flags = spin_lock_irqsave(&handlers_lock);
    KASSERT(irq_handlers[irq] == handler);
    irq_handlers[irq] = NULL;
    /* Not the mirror of irq_register, on purpose: that one leaves the
     * line masked for its driver to unmask once its device is ready
     * (drivers call pic_unmask). With no handler left, a masked line is
     * the only safe state - an interrupt on it would be answered by no
     * one - as irq_unregister_shared does for a shared line's last. */
    pic_mask(irq);
    spin_unlock_irqrestore(&handlers_lock, flags);
    /* A CPU that read the handler before it was cleared may still be in
     * it (it runs outside the lock): wait until it is out. */
    while (__atomic_load_n(&exclusive_running[irq], __ATOMIC_ACQUIRE) != 0)
        cpu_relax();
}

int irq_register_shared(int irq, shared_irq_handler_t handler, void *context)
{
    KASSERT(irq >= 0 && irq < 16 && handler != NULL);
    uint64_t flags = spin_lock_irqsave(&handlers_lock);
    int result = -EBUSY;
    if (irq_handlers[irq] == NULL) {
        for (int i = 0; i < SHARED_PER_LINE; i++) {
            if (shared_handlers[irq][i].handler == NULL) {
                shared_handlers[irq][i].context = context;
                shared_handlers[irq][i].handler = handler;
                unclaimed_streak[irq] = 0;
                result = 0;
                break;
            }
        }
    }
    spin_unlock_irqrestore(&handlers_lock, flags);
    if (result == 0)
        pic_unmask(irq);
    return result;
}

void irq_unregister_shared(int irq, shared_irq_handler_t handler, void *context)
{
    KASSERT(irq >= 0 && irq < 16);
    uint64_t flags = spin_lock_irqsave(&handlers_lock);
    bool any_left = false;
    for (int i = 0; i < SHARED_PER_LINE; i++) {
        if (shared_handlers[irq][i].handler == handler &&
            shared_handlers[irq][i].context == context)
            shared_handlers[irq][i].handler = NULL;
        else if (shared_handlers[irq][i].handler != NULL)
            any_left = true;
    }
    if (!any_left)
        pic_mask(irq);
    spin_unlock_irqrestore(&handlers_lock, flags);
}

/* Ask every handler on a shared line; mask the line if it's stuck. Called
 * with handlers_lock held. */
static void dispatch_shared(int irq)
{
    bool claimed = false;
    bool any = false;
    for (int i = 0; i < SHARED_PER_LINE; i++) {
        shared_irq_handler_t handler = shared_handlers[irq][i].handler;
        if (handler != NULL) {
            any = true;
            claimed |= handler(shared_handlers[irq][i].context);
        }
    }
    if (!any || claimed) {
        unclaimed_streak[irq] = 0;
        return;
    }
    if (++unclaimed_streak[irq] == UNCLAIMED_LIMIT) {
        pic_mask(irq);
        kprintf_unlocked("\n[warn] IRQ %d keeps firing but no driver claims it; "
                         "masked it (its devices continue without interrupts)\n", irq);
    }
}

/*
 * Explain a page fault. The error code's bits answer questions:
 *   bit 0: was the page present?    (0 = page not mapped at all)
 *   bit 1: was it a write?          (0 = read)
 *   bit 2: from user mode?          (0 = kernel)
 *   bit 3: a reserved bit set in a page table entry (corrupted tables)
 *   bit 4: an instruction fetch?    (= tried to EXECUTE non-executable memory)
 *   bit 5: protection keys          (we don't use them)
 * CR2 holds the address it tried to use; we also say what lives there.
 */
static void explain_page_fault(uint64_t error_code, uint64_t address)
{
    char region[128];
    crash_describe_address(address, region, sizeof region);
    kprintf_unlocked("  cause: %s %s of %p (%s)\n",
                     (error_code & 0x4) ? "user-mode" : "kernel",
                     (error_code & 0x10) ? "instruction fetch"
                         : (error_code & 0x2) ? "write" : "read",
                     (void *)address,
                     (error_code & 0x1) ? "page protection violation" : "page not mapped");
    kprintf_unlocked("  that address is %s\n", region);
    if (error_code & 0x8)
        kprintf_unlocked("  >>> a page table entry has RESERVED bits set: the page tables\n"
                         "  >>> themselves are corrupted.\n");
    /* The kernel touching user memory directly (not through uaccess.c's
     * checked copies) is stopped by SMAP; running user code, by SMEP. */
    if (!(error_code & 0x4) && address < USER_SPACE_END && address >= PAGE_SIZE &&
        (error_code & 0x1))
        kprintf_unlocked("  >>> the kernel used a user address directly: %s\n",
                         (error_code & 0x10) ? "SMEP forbids running user code"
                                             : "use copy_from_user/copy_to_user (SMAP)");
    if ((error_code & 0x10) && !(error_code & 0x4) && address >= USER_SPACE_END)
        kprintf_unlocked("  >>> jumped to non-executable memory: a bad function pointer\n"
                         "  >>> or a smashed return address?\n");
}

/*
 * The error code of a general protection fault, invalid TSS, segment not
 * present or stack fault: 0, or the SELECTOR that caused it:
 *   bit 0: external event   bits 1-2: table (0 GDT, 1 IDT, 2 LDT, 3 IDT)
 *   bits 3-15: index in that table
 */
static void explain_selector_error(uint64_t error_code)
{
    if (error_code == 0) {
        kprintf_unlocked("  cause: no segment involved - e.g. a non-canonical address,\n"
                         "  a privileged instruction, or a bad bit in a control register\n");
        return;
    }
    static const char *const tables[] = { "GDT", "IDT", "LDT", "IDT" };
    unsigned table = (unsigned)(error_code >> 1) & 3;
    unsigned index = (unsigned)(error_code >> 3) & 0x1FFF;
    kprintf_unlocked("  cause: selector 0x%lx = %s entry %u%s", error_code, tables[table], index,
                     (error_code & 1) ? ", during an external event" : "");
    if (table == 1 || table == 3)
        kprintf_unlocked(" (interrupt vector %u)", index);
    kprintf_unlocked("\n");
}

/* The bytes of the instruction at `rip` (read safely): with these, an
 * "invalid opcode" can be looked up in the CPU manual. */
static void print_code_bytes(uint64_t rip)
{
    kprintf_unlocked("  code at RIP:");
    for (int i = 0; i < 2; i++) {
        uint64_t word;
        if (probe_read_u64((const void *)(rip + (uint64_t)i * 8), &word) != 0) {
            kprintf_unlocked(" (unreadable)");
            break;
        }
        for (int b = 0; b < 8; b++)
            kprintf_unlocked(" %02lx", (word >> (b * 8)) & 0xFF);
    }
    kprintf_unlocked("\n");
}

/* A CPU exception in the kernel: print a full report and stop. */
__attribute__((noreturn)) static void handle_exception(struct interrupt_frame *f,
                                                       uint64_t cr2)
{
    panic_begin();

    uint64_t n = f->vector;
    char where[96];
    elf_symbol_format(NULL, 0, f->rip, where, sizeof where);
    kprintf_unlocked("\n%s CPU EXCEPTION %lu: %s\n", CRASH_REPORT_MARKER, n, exception_name(n));
    kprintf_unlocked("  at %p in %s\n", (void *)f->rip, where);
    kprintf_unlocked("  in thread '%s'%s\n", thread_current_name(),
                     in_interrupt() ? ", inside an interrupt handler" : "");

    switch (n) {
    case EXCEPTION_PAGE_FAULT:
        explain_page_fault(f->error_code, cr2);
        break;
    case EXCEPTION_GENERAL_PROTECTION:
    case 10:    /* invalid TSS          */
    case 11:    /* segment not present  */
    case 12:    /* stack-segment fault  */
        explain_selector_error(f->error_code);
        break;
    case EXCEPTION_DOUBLE_FAULT:
        kprintf_unlocked("  (often caused by a stack overflow or a corrupted stack pointer)\n");
        break;
    case EXCEPTION_MACHINE_CHECK:
        /* The processor's own error report (K873): MCG_STATUS and the
         * banks, read only. */
        mce_print_report();
        break;
    default:
        break;
    }
    if ((n == EXCEPTION_PAGE_FAULT || n == EXCEPTION_DOUBLE_FAULT) &&
        vmm_is_guard_page(cr2))
        kprintf_unlocked("  >>> %p is a GUARD PAGE: a kernel stack overflowed, or code\n"
                         "  >>> ran past the end of a memory block.\n", (void *)cr2);
    if (n == 6)     /* invalid opcode: show what the CPU refused */
        print_code_bytes(f->rip);

    kprintf_unlocked("  RIP=%016lx  RSP=%016lx  RFLAGS=%016lx\n", f->rip, f->rsp, f->rflags);
    kprintf_unlocked("  RAX=%016lx  RBX=%016lx  RCX=%016lx\n", f->rax, f->rbx, f->rcx);
    kprintf_unlocked("  RDX=%016lx  RSI=%016lx  RDI=%016lx\n", f->rdx, f->rsi, f->rdi);
    kprintf_unlocked("  RBP=%016lx  R8 =%016lx  R9 =%016lx\n", f->rbp, f->r8, f->r9);
    kprintf_unlocked("  R10=%016lx  R11=%016lx  R12=%016lx\n", f->r10, f->r11, f->r12);
    kprintf_unlocked("  R13=%016lx  R14=%016lx  R15=%016lx\n", f->r13, f->r14, f->r15);
    kprintf_unlocked("  CR2=%016lx  CR3=%016lx  CS=%lx SS=%lx error code=%lx\n\n",
                     cr2, read_cr3(), f->cs, f->ss, f->error_code);

    /* The functions that led to the faulting instruction. */
    stacktrace_print(f->rbp);

    panic_finish();
}

/* Unclaimed NMIs let go (interrupt_handler), for the watchdog's report. */
static uint64_t unclaimed_nmis;

/* Of those, the ones that came while a program ran: they return to it
 * through interrupt_paranoid's VERW (spec.h; a test counts them). */
static uint64_t user_nmis;

uint64_t idt_user_nmis(void)
{
    return __atomic_load_n(&user_nmis, __ATOMIC_RELAXED);
}

uint64_t idt_unclaimed_nmis(void)
{
    return __atomic_load_n(&unclaimed_nmis, __ATOMIC_RELAXED);
}

/* More unclaimed NMIs than this between two rounds of the watchdog
 * thread is a flood (a stuck source, a device writing NMI messages): fatal,
 * not a silent hang of the CPU it starves (review of audit 3). A round is
 * about a second; a real system sees a handful in a boot. */
#define NMI_FLOOD_LIMIT 10000
static uint64_t flood_round, flood_count;

/* An NMI no handler claimed: harmless unless the chipset's NMI status
 * (port 0x61, the legacy "NMI status and control" register every PCH
 * keeps) says a bus error (SERR#, bit 7, routed to NMI when bit 2 is 0)
 * or an I/O channel check (IOCHK#, bit 6, when bit 3 is 0) raised it -
 * those stay fatal, as hardware errors. A status bit whose NMI is
 * disabled is a latched note, not this NMI's cause (review of audit 3). */
bool idt_nmi_reason_is_error(uint8_t reason)
{
    bool serr = (reason & 0x80) && !(reason & 0x04);
    bool iochk = (reason & 0x40) && !(reason & 0x08);
    return serr || iochk;
}

static bool nmi_unclaimed_is_harmless(void)
{
    if (idt_nmi_reason_is_error(inb(0x61)))
        return false;
    /* Counted per watchdog round (an atomic read; several CPUs may race
     * on the two words, which only blurs the count a little). */
    uint64_t round = watchdog_rounds();
    if (__atomic_load_n(&flood_round, __ATOMIC_RELAXED) != round) {
        __atomic_store_n(&flood_round, round, __ATOMIC_RELAXED);
        __atomic_store_n(&flood_count, 0, __ATOMIC_RELAXED);
    }
    if (__atomic_add_fetch(&flood_count, 1, __ATOMIC_RELAXED) > NMI_FLOOD_LIMIT)
        return false;
    __atomic_add_fetch(&unclaimed_nmis, 1, __ATOMIC_RELAXED);
    return true;
}


/*
 * K872: the iretq back to a program faulted (interrupts.asm,
 * iretq_to_user). It can: a return address outside the canonical lower
 * half is a #GP on the iretq itself, in ring 0, with the program's GS
 * already loaded (interrupt_common took the kernel's back). The program
 * is at fault, not the kernel, so the fault becomes the program's: the
 * iretq's own frame - still on this stack, where the fault's saved RSP
 * points - replaces the hardware part of this one, whose registers are
 * already the program's (interrupt_return had popped them). From here it
 * is an ordinary fault in ring 3 at that address: a SIGSEGV handler, or
 * the program ends. (Linux's fixup_bad_iret does the same.) Nothing makes
 * such a return address today: a system call refuses to return to one
 * (syscall_dispatch), a signal handler's or restored context's is checked
 * (signal.c), a thread's start too (syscall_thread.c); this is the net
 * under all of them.
 */
extern const char iretq_to_user[];      /* interrupts.asm */
static uint64_t bad_iret_fixups;

uint64_t idt_bad_iret_fixups(void)
{
    return __atomic_load_n(&bad_iret_fixups, __ATOMIC_RELAXED);
}

static void bad_iret_becomes_the_programs(struct interrupt_frame *frame)
{
    const uint64_t *iret = (const uint64_t *)frame->rsp;   /* rip cs rflags rsp ss */
    frame->rip = iret[0];
    frame->cs = iret[1];
    frame->rflags = iret[2];
    frame->rsp = iret[3];
    frame->ss = iret[4];
    KASSERT((frame->cs & 3) == 3);
    /* The selectors are the kernel's own, never the program's: the right
     * ones from here on, so a later return (to a crash handler of the
     * program's) can't fault on them again. */
    frame->cs = USER_CODE_SELECTOR;
    frame->ss = USER_DATA_SELECTOR;
    __atomic_add_fetch(&bad_iret_fixups, 1, __ATOMIC_RELAXED);
}

/*
 * Every interrupt but the NMI (and the NMI's own handling, through
 * handle_nmi below). Interrupts are switched off while we are in here
 * (interrupt gate, see above), so we do not have to worry about being
 * interrupted again.
 */
_Static_assert(sizeof(struct interrupt_frame) % 16 == 0,
               "the interrupt frame keeps the stack 16-aligned for C");

static void handle_interrupt(struct interrupt_frame *frame)
{
    /* FIRST: a CPU woken from a lazy sleep forgets the translations that
     * changed meanwhile, before this handler touches anything that may
     * have been unmapped (tlb.h, LAZY CPUS). One load when it wasn't. */
    tlb_lazy_leave();

    /* The C calling rules want RSP 16-aligned at the call. The CPU aligns
     * the stack before pushing an interrupt frame in 64-bit mode (Intel
     * SDM vol. 3, 6.14.2), and interrupts.asm then pushes the frame below,
     * a multiple of 16; the frame starts at RSP. A stub that ever pushes
     * an odd count stops here, loudly (the outside review of src/arch). */
    KASSERT(((uintptr_t)frame & 15) == 0);

    uint64_t n = frame->vector;

    /* The iretq back to a program faulted (K872, above). Only the
     * ordinary entry looks for it (interrupt_common): the paranoid
     * vectors arrive with GS as it was, and an NMI just before that
     * iretq is a normal NMI. Ordinary interrupts are off there. */
    if ((frame->cs & 3) == 0 && frame->rip == (uint64_t)iretq_to_user &&
        n != EXCEPTION_NMI && n != EXCEPTION_DOUBLE_FAULT && n != EXCEPTION_MACHINE_CHECK) {
        if (n >= 32)
            panic("interrupt %lu with interrupts on at the return to a program", n);
        bad_iret_becomes_the_programs(frame);
    }

    if (n < 32) {
        /* A panic on another CPU stops this one with an NMI (smp.c): halt
         * here, quietly - the report is being printed over there. On the
         * CPU printing it, an NMI (the HPET watchdog's, once a second) is
         * ignored: halting there cut the report off (audit 3). The HPET's
         * is not answered, so it isn't re-armed (its 32-bit comparator
         * matches again only when the counter wraps, minutes later, and
         * that one is ignored too). */
        if (n == EXCEPTION_NMI && panic_in_progress()) {
            if (panic_here())
                return;
            cpu_halt_forever();
        }
        /* The watchdog asking a CPU stuck with interrupts off where it
         * is (K127): noted, and back to whatever it was doing. */
        if (n == EXCEPTION_NMI && watchdog_nmi(frame->rip))
            return;
        /* An NMI nobody claims: two that came together are delivered as
         * one, or one arrives after its handler already ran (a watcher's
         * and the HPET's at once), or the platform sent one. Unless the
         * chipset says a bus or memory error caused it (port 0x61: SERR
         * bit 7, IOCHK bit 6), counted and let go - the watchdog thread
         * reports new ones. It used to stop the machine (audit 3). */
        if (n == EXCEPTION_NMI && nmi_unclaimed_is_harmless()) {
            if ((frame->cs & 3) == 3)
                __atomic_add_fetch(&user_nmis, 1, __ATOMIC_RELAXED);
            return;
        }

        /* The faulting address, read NOW: CR2 is overwritten by the next
         * page fault anywhere - after interrupts come back on, a fault in
         * another thread (or a fixed-up one in the kernel) would replace
         * it, and the report would name the wrong address. */
        uint64_t cr2 = n == EXCEPTION_PAGE_FAULT ? read_cr2() : 0;

        /* Before idt_init (K139): a probe's fault still goes to its fixup;
         * anything else is reported as it is and stops the boot. */
        if (early_mode) {
            uint64_t fixup = (n == EXCEPTION_PAGE_FAULT || n == EXCEPTION_GENERAL_PROTECTION)
                                 ? extable_find_fixup(frame->rip) : 0;
            if (fixup != 0) {
                frame->rip = fixup;
                return;
            }
            early_exception(frame, cr2);
        }

        /* A fault inside the UEFI firmware while the boot asks it whether
         * Secure Boot is on (boot/efi_vars.c): the firmware's bug, not
         * ours. Return to the caller with an error instead of panicking. */
        if (efi_call_recover(frame, n, cr2))
            return;

        /* Program memory is given on demand (mm/fault.c): a page touched
         * for the first time, or a copy-on-write. Handled there, the
         * access simply runs again. */
        if (n == EXCEPTION_PAGE_FAULT && mm_page_fault(frame, cr2))
            return;

        /*
         * Was it a fault in one of the "risky" instructions that are
         * allowed to fault (see probe.asm)? Then don't crash: continue at
         * its fixup code, which reports the error to the caller. Only for
         * kernel code (CS ring 0) and memory faults.
         */
        if ((n == EXCEPTION_PAGE_FAULT || n == EXCEPTION_GENERAL_PROTECTION) &&
            (frame->cs & 3) == 0) {
            uint64_t fixup = extable_find_fixup(frame->rip);
            if (fixup != 0) {
                frame->rip = fixup;
                return;
            }
        }

        /*
         * An exception in a USER PROGRAM (the saved CS has privilege level
         * 3): the program did something illegal. That's the program's
         * problem, not the kernel's: end the process, keep everything
         * else running. (NMI and machine check are hardware events, not
         * the program's fault; they stay fatal. A double fault too: its
         * saved CS:RIP are undefined (SDM vol. 3, 6.15), so a ring-3 CS
         * there proves nothing - and it runs on its own small stack,
         * where nothing may sleep; audit 3.)
         */
        if ((frame->cs & 3) == 3 && n != EXCEPTION_NMI && n != EXCEPTION_MACHINE_CHECK &&
            n != EXCEPTION_DOUBLE_FAULT) {
            interrupts_enable();
            /* Unless the program catches it (K95): a handler for SIGSEGV,
             * SIGFPE, SIGILL... runs instead (proc/signal.c). */
            if (signal_fault(frame, cr2)) {
                process_return_to_user_check(frame);
                interrupts_disable();
                return;
            }
            process_crash(frame, cr2);
        }

        /*
         * A CPU exception in the KERNEL. In a real OS, some of these are
         * normal (a page fault might just mean "load this page from
         * disk"). In Kovalen every exception in the kernel is a bug, so
         * we report it and stop.
         */
        handle_exception(frame, n == EXCEPTION_DOUBLE_FAULT ? read_cr2() : cr2);
    }

    if (n >= 32 && n < 48) {
        int irq = (int)(n - 32);

        /* An electrical glitch can make the PIC signal an IRQ that isn't
         * real. pic.c recognises those; they must be ignored. */
        if (pic_is_spurious(irq)) {
            __atomic_fetch_add(&spurious_irqs, 1, __ATOMIC_RELAXED);
            return;
        }
        __atomic_fetch_add(&irq_counts[irq], 1, __ATOMIC_RELAXED);

        irq_vector_count_legacy(irq);       /* for irq_stats_snapshot */
        this_cpu_irq_enter();
        raw_spin_lock(&handlers_lock);      /* interrupts are off here */
        irq_handler_t handler = irq_handlers[irq];
        if (handler == NULL)
            dispatch_shared(irq);
        else
            __atomic_add_fetch(&exclusive_running[irq], 1, __ATOMIC_ACQUIRE);
        raw_spin_unlock(&handlers_lock);
        /* An exclusive handler runs outside the lock (it may take others,
         * e.g. the scheduler's); irq_unregister waits for it to finish. */
        if (handler != NULL) {
            handler(frame);
            __atomic_sub_fetch(&exclusive_running[irq], 1, __ATOMIC_RELEASE);
        }

        /* Tell the interrupt controller we are done (see pic.c). This
         * must happen BEFORE a possible thread switch below: the other
         * thread may run for a long time, and until the EOI the PIC
         * delivers no more interrupts of this kind - not even the timer. */
        pic_send_eoi(irq);
        this_cpu_irq_exit();

        /*
         * PREEMPTION. If the handler decided another thread should run
         * (the timer ended the time slice, or the keyboard woke a waiting
         * thread), switch now. This thread's registers stay saved on its
         * stack in `frame`; when the scheduler switches back to it, we
         * return from here and "iretq" continues it exactly where it was
         * interrupted - it never notices it was paused.
         */
        sched_irq_exit();

        /* Going back to a user program? If it was killed meanwhile, end
         * it now instead; a signal for it is delivered into `frame`
         * (proc/signal.h). */
        if ((frame->cs & 3) == 3)
            process_return_to_user_check(frame);
        return;
    }

    /* The local APIC's vectors (lapic.c, smp.c): the same shape as an
     * IRQ - count it, handle it (each handler sends its own EOI), then
     * maybe switch threads. The spurious vector needs nothing at all. */
    if (n == VECTOR_SPURIOUS)
        return;
    if (n == VECTOR_LAPIC_TIMER || n == VECTOR_RESCHEDULE || n == VECTOR_TLB_SHOOTDOWN) {
        this_cpu_irq_enter();
        if (n == VECTOR_LAPIC_TIMER)
            smp_timer_interrupt(frame);
        else if (n == VECTOR_RESCHEDULE)
            smp_reschedule_interrupt();
        else
            smp_tlb_interrupt();
        this_cpu_irq_exit();
        sched_irq_exit();
        if ((frame->cs & 3) == 3)
            process_return_to_user_check(frame);     /* kill, suspend, signals */
        return;
    }

    /* Interrupts by message (MSI, MSI-X, the IOMMU's faults): the vector
     * names its handler (irq_vector.c). Edge-triggered, so the EOI simply
     * follows the handler. */
    if (n >= VECTOR_DYNAMIC_FIRST && n <= VECTOR_DYNAMIC_LAST) {
        this_cpu_irq_enter();
        irq_vector_dispatch((uint8_t)n);
        lapic_eoi();
        this_cpu_irq_exit();
        sched_irq_exit();
        if ((frame->cs & 3) == 3)
            process_return_to_user_check(frame);
        return;
    }

    /* Only the vectors of vectors.h have entries, so this can't happen
     * unless the IDT or the assembly stubs are broken. */
    panic("interrupt with impossible vector %lu", n);
}

/*
 * NESTED NMIS (K876). The CPU takes no new NMI until the handler of the
 * current one ends with iretq - but ANY iretq counts: a fault fixed up
 * inside the NMI's handling (a probe while a panic report is printed, a
 * code byte that can't be read) returns with iretq too, and from then on
 * the next NMI - the HPET watchdog's, once a second - is let in. Its
 * stack is the TSS's NMI slot, the same top the first NMI started from:
 * its frame would land on the first one's frames, and the report being
 * printed returns into garbage.
 *
 * So each CPU has two NMI stacks (ist_tops[1] and percpu.h
 * nmi_nested_top), and a first NMI points the slot at the one it is NOT
 * on, for good: the slot is never put back (an NMI may still come after
 * the put-back, while the first one's registers are popped and before its
 * iretq). An NMI that comes in the middle runs on the other stack and
 * does only what needs no fixup: during a panic it halts this CPU or
 * returns (as the first one would), otherwise it is counted and let go
 * (idt_nested_nmis). It ends with iretq before a third can come, so that
 * stack is free again for the next; the next first NMI, once the first
 * has ended, starts there and points the slot back.
 *
 * "In the middle" is told two ways: nmi_depth, kept up by the first NMI
 * until interrupts.asm has popped nothing yet but is about to (the asm
 * drops it, from the word handle_nmi returns), and, for the stretch from
 * there to the iretq, the interrupted address: nmi_exit_window to
 * nmi_exit_window_end (interrupts.asm). (Linux solves the same with a
 * copy of the frame, a "nested" flag on the NMI stack and the same kind
 * of address check; two stacks are simpler here.)
 *
 * An NMI let go this way is lost: a second real NMI (a SERR or IOCHK from
 * the chipset, the HPET watchdog's outside a panic) that comes while the
 * first is handled is only counted. The first one's handler looks at every
 * source anyway (handle_interrupt), and the watchdog's comes again a
 * second later; nothing waits for a reply to it (K876). An NMI that comes
 * in the exit stretch of a machine check (the same asm) is let go the
 * same way.
 */
static uint64_t nested_nmis;

uint64_t idt_nested_nmis(void)
{
    return __atomic_load_n(&nested_nmis, __ATOMIC_RELAXED);
}

/* The test of the above (idt_nmi_nest_test): armed for one CPU, its NMI
 * makes a fixed-up fault and sends itself a second NMI; both frames'
 * addresses are noted. 0: not armed; else the CPU's index + 1. */
static uint32_t nest_test_cpu;
static uint32_t nest_test_mode;         /* NEST_IN_HANDLER or NEST_IN_EXIT */
enum { NEST_IN_HANDLER = 1, NEST_IN_EXIT = 2 };
static uintptr_t nest_outer, nest_inner;

/* interrupts.asm: the stretch of the NMI's exit after nmi_depth dropped,
 * and its test's switch (read and cleared by the asm). */
extern const char nmi_exit_window[], nmi_exit_window_end[];
uint8_t nmi_exit_window_test;

static bool in_exit_window(const struct interrupt_frame *frame)
{
    return (frame->cs & 3) == 0 && frame->rip >= (uint64_t)nmi_exit_window &&
           frame->rip < (uint64_t)nmi_exit_window_end;
}

static bool on_ist_stack(uint64_t top, const void *at)
{
    return (uintptr_t)at < top && (uintptr_t)at >= top - IST_STACK_SIZE;
}

static void nested_nmi(struct interrupt_frame *frame)
{
    if (panic_in_progress()) {
        if (panic_here())
            return;
        cpu_halt_forever();
    }
    __atomic_add_fetch(&nested_nmis, 1, __ATOMIC_RELAXED);
    if (__atomic_load_n(&nest_outer, __ATOMIC_ACQUIRE) != 0)
        __atomic_store_n(&nest_inner, (uintptr_t)frame, __ATOMIC_RELEASE);
}

/* The armed test's first NMI: a fault fixed up (iretq: NMIs are let in
 * again), then an NMI to itself, which arrives nested; wait for it. */
static bool nest_test_outer(struct interrupt_frame *frame)
{
    uint32_t me = this_cpu_index() + 1;
    if (__atomic_load_n(&nest_test_cpu, __ATOMIC_ACQUIRE) != me)
        return false;
    __atomic_store_n(&nest_test_cpu, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&nest_outer, (uintptr_t)frame, __ATOMIC_RELEASE);
    if (nest_test_mode == NEST_IN_EXIT) {
        /* No fault here: NMIs stay blocked, so the NMI sent now waits -
         * until the asm's iretq to itself in the exit stretch. */
        lapic_send_nmi(lapic_id());
        __atomic_store_n(&nmi_exit_window_test, 1, __ATOMIC_RELEASE);
        return true;
    }
    uint64_t ignored;
    (void)probe_read_u64((const void *)USER_SPACE_END, &ignored);   /* #GP, fixed up */
    lapic_send_nmi(lapic_id());
    for (uint64_t spins = 0; spins < (1ull << 26) &&
                             __atomic_load_n(&nest_inner, __ATOMIC_ACQUIRE) == 0; spins++)
        cpu_relax();
    return true;
}

/* Returns the depth word interrupts.asm drops just before it pops the
 * first NMI's registers (NULL: nothing to drop). */
static uint32_t *handle_nmi(struct interrupt_frame *frame)
{
    /* GS is the kernel's here: interrupt_paranoid made sure. Only this
     * CPU writes its depth and its TSS slot, and the CPU reads the slot
     * in program order with its own stores when the next NMI comes. */
    struct cpu *c = this_cpu();
    if (++c->nmi_depth > 1 || in_exit_window(frame)) {
        nested_nmi(frame);
        c->nmi_depth--;
        return NULL;
    }
    /* The next NMI, nested or not, starts on the other stack. */
    c->tss.ist[IST_NMI - 1] =
        on_ist_stack(c->ist_tops[1], frame) ? c->nmi_nested_top : c->ist_tops[1];
    if (!nest_test_outer(frame))
        handle_interrupt(frame);
    return &c->nmi_depth;
}

static void nest_test(uint32_t mode, uintptr_t *outer, uintptr_t *inner)
{
    __atomic_store_n(&nest_outer, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&nest_inner, 0, __ATOMIC_RELAXED);
    nest_test_mode = mode;
    uint64_t flags = irq_save();        /* stay on this CPU */
    __atomic_store_n(&nest_test_cpu, this_cpu_index() + 1, __ATOMIC_RELEASE);
    lapic_send_nmi(lapic_id());
    for (uint64_t spins = 0; spins < (1ull << 26) &&
                             __atomic_load_n(&nest_outer, __ATOMIC_ACQUIRE) == 0; spins++)
        cpu_relax();
    /* In the exit stretch the second NMI comes after the first one's
     * handler returned: wait for it too. */
    for (uint64_t spins = 0; spins < (1ull << 26) &&
                             __atomic_load_n(&nest_outer, __ATOMIC_ACQUIRE) != 0 &&
                             __atomic_load_n(&nest_inner, __ATOMIC_ACQUIRE) == 0; spins++)
        cpu_relax();
    __atomic_store_n(&nest_test_cpu, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&nmi_exit_window_test, 0, __ATOMIC_RELAXED);
    irq_restore(flags);
    *outer = __atomic_load_n(&nest_outer, __ATOMIC_ACQUIRE);
    *inner = __atomic_load_n(&nest_inner, __ATOMIC_ACQUIRE);
    __atomic_store_n(&nest_outer, 0, __ATOMIC_RELEASE);
}

void idt_nmi_nest_test(uintptr_t *outer, uintptr_t *inner)
{
    nest_test(NEST_IN_HANDLER, outer, inner);
}

void idt_nmi_exit_window_test(uintptr_t *outer, uintptr_t *inner)
{
    nest_test(NEST_IN_EXIT, outer, inner);
}

/* Called from interrupts.asm for EVERY interrupt. What it returns is
 * looked at only by interrupt_paranoid (handle_nmi above). */
uint32_t *interrupt_handler(struct interrupt_frame *frame)
{
    if (frame->vector == EXCEPTION_NMI)
        return handle_nmi(frame);
    handle_interrupt(frame);
    return NULL;
}
