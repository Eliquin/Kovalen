/*
 * fault.c - page faults on program memory: see fault.h.
 *
 * WHO FAULTS ON PROGRAM MEMORY
 *   1. The program itself (ring 3), touching a page of one of its regions
 *      for the first time, or writing to a copy-on-write page.
 *   2. The kernel, copying to or from program memory for a system call
 *      (copy_from_user and friends, proc/uaccess.c). Their copy
 *      instructions are in the exception table: if the page can't be
 *      given RAM, the copy fails with -EFAULT instead of crashing.
 * Any other kernel fault on a user address is a kernel bug (SMAP stops
 * the kernel touching program memory except through those copies) and is
 * left to the panic path.
 *
 * WHEN THE KERNEL MUST NOT SLEEP
 * Giving a page RAM may sleep: it takes the process's memory mutex, and a
 * file page may have to be read from a disk. A fault taken while the
 * kernel holds a spinlock, runs with interrupts off or handles an
 * interrupt must not sleep - the thread may not be switched out then. So
 * such a fault is REFUSED: nothing is mapped, and the copy fails through
 * the exception table with -EFAULT. Code that reads program memory under
 * a spinlock must be ready for that: it uses copy_from_user_atomic and,
 * on -EFAULT, drops the lock, touches the memory with an ordinary copy
 * (which may sleep and fault the page in) and tries again (sync/futex.c).
 *
 * OUT OF MEMORY
 * If no RAM can be found for a page, every program but the services is
 * first asked to give memory back (SIGMEMORY, at most once in 2 s; K835)
 * and given a quarter of a second. Then a program is ended: the last
 * memory band first (background, then the other apps, then the front
 * app - abi/process.h MEMORY BANDS), the biggest in it (K94: the most
 * private pages and tables), among those the toucher's account could end
 * itself; never a service (process_pick_out_of_memory_victim). If that is another program, it is
 * ended - with EXIT_OUT_OF_MEMORY too, never EXIT_KILLED, which says
 * someone asked (audit 16: sessionk took the desktop's end for the person
 * leaving) - and the touch tries again as its memory comes back (up to a
 * second). If the toucher is the biggest, or nothing came back, the
 * toucher is ended with EXIT_OUT_OF_MEMORY and a line in the log. From
 * ring 3 that happens at once, here. In a system call the copy fails
 * (-EFAULT) and the program is marked to end on its way back to user
 * mode, with no lock held.
 *
 * A PROMISE REFUSED AT TOUCH (MEMORY_ON_TOUCH, K586)
 * A page of a mapping promised on touch is promised at its first touch
 * (proc/process_memory.c). If the promise is refused (-EDQUOT: the
 * program's limit, its resource group's, or the machine has promised
 * all it has), the program asked for exactly that risk when it mapped:
 * it alone is ended, at once from ring 3 or on its way back from a
 * system call, with EXIT_OUT_OF_MEMORY and a line naming the cause. No
 * other program is ended for it - that would let one program's lazy
 * stacks break the promises every other program was given. A promise
 * that WAS given, whose page then finds no RAM (-ENOMEM), goes the
 * out-of-memory way above, as for any promised page. If a kill is
 * already pending, its reason is the exit code (the first one wins).
 * Process 1 can't be killed: a refused touch in its system call's copy
 * fails that call, and the log line is rate-limited. In its own code
 * (ring 3) there is no call to fail: it waits for RAM, ending the biggest
 * program its account may end each round, and is never ended itself
 * (audit MM-4: it used to be, which stopped the kernel).
 */
#include "mm/fault.h"
#include "mm/user_memory.h"
#include "mm/vmm.h"
#include "abi/memory.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/user_mode.h"
#include "proc/process.h"
#include "sched/thread.h"
#include "mm/memory.h"
#include "mm/reclaim.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "drivers/timer.h"

/* The page-fault error code (pushed by the CPU). */
#define PF_PRESENT   (1u << 0)  /* the page was present: a protection fault */
#define PF_WRITE     (1u << 1)
#define PF_USER      (1u << 2)
#define PF_RESERVED  (1u << 3)  /* a reserved bit set: broken page tables */
#define PF_FETCH     (1u << 4)  /* an instruction fetch                  */

/*
 * Process 1 out of memory in its own code (audit MM-4). It can't be
 * ended - that stops the kernel - and there is no system call to fail.
 * So it waits, and tries the touch again every 50 ms. Only when the
 * machine is short of RAM (-ENOMEM) is the biggest program its account
 * may end ended each round (never process 1 itself, never the security
 * service: the picker's rules). When its own limit refused (-EDQUOT: its
 * process limit or its group's), ending others frees nothing it may use,
 * so nobody is ended: it waits until its own memory shrinks or the limit
 * is raised (review of MM-4). The kernel stays up whatever happens; the
 * log says why process 1 is waiting, at most once every 10 seconds.
 */
static int init_waits_for_memory(struct process *p, uint64_t address, bool write, bool fetch,
                                 int err)
{
    uint64_t logged_ms = 0;
    unsigned rounds = 0;
    while (err == -ENOMEM || err == -EDQUOT) {
        uint64_t now = timer_uptime_ms();
        if (logged_ms == 0 || now - logged_ms >= 10000) {
            kprintf("\n[process 1 '%s': %s for its page at %p; it waits for memory "
                    "(%u tries so far) - process 1 is never ended]\n", p->name,
                    err == -EDQUOT ? "its own memory limit (or its group's) leaves no room"
                                   : "no RAM",
                    (void *)address, rounds);
            logged_ms = now != 0 ? now : 1;
        }
        struct process *victim = err == -ENOMEM ? process_pick_out_of_memory_victim(p) : NULL;
        if (victim != NULL) {
            if (victim != p) {
                kprintf("\n[out of memory: ending process %ld '%s', the biggest, so that "
                        "process 1 can go on]\n", victim->pid, victim->name);
                user_memory_count_out_of_memory();
                /* Its own code, not EXIT_KILLED: nobody asked for this
                 * end, and a supervisor must not read it as one (audit
                 * 16: sessionk took it for the person leaving). */
                process_kill_because(victim, EXIT_OUT_OF_MEMORY);
            }
            process_put(victim);
        }
        thread_sleep_ms(50);
        rounds++;
        err = process_handle_fault(p, address, write, fetch);
    }
    return err;
}

/* The user-copy instructions (arch/x86_64/user_entry.asm). */
extern const uint64_t user_access_instructions[3];

bool mm_is_user_access_instruction(uint64_t rip)
{
    return rip == user_access_instructions[0] || rip == user_access_instructions[1] ||
           rip == user_access_instructions[2];
}

bool mm_page_fault(struct interrupt_frame *frame, uint64_t address)
{
    bool from_user = (frame->cs & 3) == 3;
    uint64_t error = frame->error_code;
    if (address >= USER_SPACE_END || (error & PF_RESERVED))
        return false;
    struct process *p = process_current();
    if (p == NULL)
        return false;                   /* a kernel thread: no program memory */
    if (!from_user) {
        if (!mm_is_user_access_instruction(frame->rip))
            return false;               /* not a user copy: a kernel bug, or a
                                         * probe/MSR fixup (audit MM-17) */
        if (!(frame->rflags & RFLAGS_IF) || this_cpu_preempt_count() != 0 ||
            this_cpu_irq_nesting() != 0) {
            user_memory_count_refused_atomic();
            return false;               /* may not sleep: fail the copy */
        }
    }
    if (p->space == NULL || p->space != vmm_active_space())
        return false;

    /* The CPU leaves RFLAGS.AC (set by the copy for SMAP) as it was; the
     * saved flags restore it when the copy runs again. Until then this
     * thread may sleep and others run: no user access allowed here. */
    user_access_end();
    interrupts_enable();
    int err = process_handle_fault(p, address, (error & PF_WRITE) != 0,
                                   (error & PF_FETCH) != 0);
    /* A page table can't reclaim for itself (it is charged under the
     * space's lock: audit MM-3), so short of RAM give clean cache pages
     * back here, with nothing held, and try once more before anything is
     * ended. */
    if (err == -ENOMEM && reclaim_clean_memory(32, RECLAIM_MAY_WAIT) > 0)
        err = process_handle_fault(p, address, (error & PF_WRITE) != 0,
                                   (error & PF_FETCH) != 0);
    /* Then programs' cold pages are compressed (K851): a few
     * microseconds to bring one back beats a program ended. */
    if (err == -ENOMEM && process_compress_memory(32, false) > 0)
        err = process_handle_fault(p, address, (error & PF_WRITE) != 0,
                                   (error & PF_FETCH) != 0);
    /* Still none: the pages programs used lately go too (K845 keeps them
     * otherwise) - a page read back again beats a program warned or
     * ended - and any page not used since its bit was cleared is
     * compressed. */
    if (err == -ENOMEM && reclaim_clean_memory(32, RECLAIM_HARD) > 0)
        err = process_handle_fault(p, address, (error & PF_WRITE) != 0,
                                   (error & PF_FETCH) != 0);
    if (err == -ENOMEM && process_compress_memory(32, true) > 0)
        err = process_handle_fault(p, address, (error & PF_WRITE) != 0,
                                   (error & PF_FETCH) != 0);
    if (err == -ENOMEM) {
        /* K835: first ask every program but the services to give back
         * what it can (SIGMEMORY), and give them a quarter of a second
         * after the notice - whoever sent it (this fault, another one, or
         * the memory keeper) - before anything is ended. */
        process_memory_notice();
        for (int i = 0; i < 6 && err == -ENOMEM && process_memory_notice_age_ms() < 250; i++) {
            thread_sleep_ms(50);
            err = process_handle_fault(p, address, (error & PF_WRITE) != 0,
                                       (error & PF_FETCH) != 0);
        }
    }
    if (err == -ENOMEM) {
        struct process *victim = process_pick_out_of_memory_victim(p);
        if (victim != NULL && victim != p) {
            kprintf("\n[out of memory: ending process %ld '%s', the biggest (%lu KiB), so "
                    "that process %ld '%s' can go on]\n", victim->pid, victim->name,
                    (uint64_t)__atomic_load_n(&victim->private_pages, __ATOMIC_RELAXED) *
                        (PAGE_SIZE / 1024), p->pid, p->name);
            user_memory_count_out_of_memory();
            process_kill_because(victim, EXIT_OUT_OF_MEMORY);   /* (see above) */
            for (int i = 0; i < 50 && err == -ENOMEM; i++) {
                thread_sleep_ms(20);
                err = process_handle_fault(p, address, (error & PF_WRITE) != 0,
                                           (error & PF_FETCH) != 0);
            }
        }
        if (victim != NULL)
            process_put(victim);
    }
    if ((err == -ENOMEM || err == -EDQUOT) && from_user && process_is_init(p)) {
        /* Process 1 in its own code: there is no call to fail, and ending
         * it stops the kernel. It waits for RAM instead (audit MM-4). */
        user_memory_count_out_of_memory();
        err = init_waits_for_memory(p, address, (error & PF_WRITE) != 0,
                                    (error & PF_FETCH) != 0, err);
    }
    if (err == -ENOMEM || err == -EDQUOT) {
        user_memory_count_out_of_memory();
        /* Mark it ended for this reason, unless a kill is pending already,
         * whose reason is kept (process_kill_because). Process 1 refuses
         * (-EPERM): it can't be killed, so a refused touch in its system
         * call's copy only fails that call (-EFAULT), each time it
         * happens. Process 1 may use on-touch memory (a musl initk's
         * thread stacks), so this is not an assertion; its log line is
         * rate-limited instead, so a retrying init can't flood the log. */
        int killed = process_kill_because(p, EXIT_OUT_OF_MEMORY);
        if (killed == -EPERM && !from_user) {
            static uint64_t init_logged_ms;     /* atomic; 0: never */
            static uint64_t init_quiet;         /* lines not written meanwhile */
            uint64_t now = timer_uptime_ms() + 1;
            uint64_t last = __atomic_load_n(&init_logged_ms, __ATOMIC_RELAXED);
            if (last != 0 && now - last < 10000) {
                __atomic_add_fetch(&init_quiet, 1, __ATOMIC_RELAXED);
            } else if (__atomic_compare_exchange_n(&init_logged_ms, &last, now, false,
                                                   __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                kprintf("\n[process 1 '%s': its page at %p could not be %s; process 1 "
                        "is not ended, the system call fails (%lu more like this not "
                        "logged)]\n", p->name, (void *)address,
                        err == -EDQUOT ? "promised" : "given RAM",
                        (uint64_t)__atomic_exchange_n(&init_quiet, 0, __ATOMIC_RELAXED));
            }
            interrupts_disable();
            return false;
        }
        if (err == -EDQUOT)
            kprintf("\n[process %ld '%s' is out of memory: its page at %p (mapped to be "
                    "promised on touch) could not be promised - its limit, its group's, or "
                    "the machine's; ending it]\n", p->pid, p->name, (void *)address);
        else
            kprintf("\n[process %ld '%s' is out of memory: no RAM left for its page at %p; "
                    "ending it]\n", p->pid, p->name, (void *)address);
        err = -ENOMEM;
        if (from_user) {
            /* The first reason: a pending kill's, else this one. */
            int code = __atomic_load_n(&p->kill_exit_code, __ATOMIC_ACQUIRE);
            process_exit(killed == 0 && code != 0 ? code : EXIT_OUT_OF_MEMORY);
        }
        /* Otherwise it ends on the way back to ring 3, with the code
         * process_kill_because kept. */
    } else if (err == -EACCES) {
        /* Mapped, but not for this kind of access. The page may never
         * have been present: say "protection" for the crash report. */
        frame->error_code |= PF_PRESENT;
    } else if (err == -EIO) {
        kprintf("\n[process %ld '%s': its page at %p could not be read (the file it maps, "
                "or its compressed copy, is damaged)]\n", p->pid, p->name, (void *)address);
    }
    if (err == 0 && from_user)
        process_return_to_user_check(frame);    /* killed while we waited? signals */
    interrupts_disable();
    return err == 0;
}
