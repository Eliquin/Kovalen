/*
 * user_return_test.c - a return to a program at an address that is not
 * canonical can't hurt the kernel (K872).
 *
 * A `syscall` in the last two bytes of user space leaves RCX, its return
 * address, at USER_SPACE_END: the first non-canonical address. An iretq
 * there faults - in ring 0, after the swapgs, on the program's GS - and
 * that used to have no fixup. Two guards now: syscall_dispatch refuses
 * such a call before running it (the program ends), and a fault on the
 * iretq into a program becomes the program's own fault (idt.c).
 *
 * No program can make either happen (nothing executable is mapped above
 * its image, and every start or return address it gives is checked), so
 * the tests build the case from the kernel: `spin sleep` as the host, an
 * executable page mapped straight into its top page with `syscall` in its
 * last two bytes, and a thread of it started there; then a thread whose
 * very first iretq faults. That is the hardware's answer to a return
 * address that isn't canonical on Intel CPUs, but QEMU's emulator lets
 * such an iretq through (and faults at the fetch, an ordinary page
 * fault), so the test makes the iretq fault with a bad SS instead
 * (user_enter's test hook): the same #GP at the same instruction. The
 * first program ends with SIGSEGV, the second crashes with #GP; the
 * kernel stands, each guard counted once.
 */
#include "test/ktest.h"
#include "arch/x86_64/idt.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "sched/thread.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "mm/memory.h"
#include "abi/syscall.h"
#include "abi/exceptions.h"
#include "drivers/timer.h"
#include "abi/signal.h"
#include "lib/string.h"

#define TOP_PAGE (USER_SPACE_END - PAGE_SIZE)

/* Start `spin sleep` and, in it, a thread at `entry` whose stack is in
 * the top page; the program's exit code (or a negative test error). With
 * `syscall_page`, the top page is mapped executable first with `syscall`
 * (0F 05) in its last two bytes. */
static int run_from_the_top(uint64_t entry, bool syscall_page)
{
    const char *argv[] = { "spin", "sleep" };
    struct cred user = CRED_USER;
    struct process *p;
    if (process_spawn_as(argv[0], argv, 2, NULL, "/", 0, &user, &p) < 0)
        return -1000;
    int result = 0;
    phys_addr_t frame = pmm_alloc_page_zeroed();
    if (frame == PHYS_NULL) {
        result = -1001;
    } else {
        uint8_t *code = phys_to_virt(frame);
        if (syscall_page) {
            code[PAGE_SIZE - 2] = 0x0F;
            code[PAGE_SIZE - 1] = 0x05;
        }
        /* No region holds it: the address space frees the frame with its
         * tables when the program ends (vmm_space_destroy). */
        if (vmm_map_page(process_address_space(p), TOP_PAGE, frame,
                         VMM_USER | (syscall_page ? VMM_EXEC : 0)) != 0) {
            pmm_free_page(frame);
            result = -1002;
        }
    }
    struct thread *t = NULL;
    if (result == 0 && process_thread_add(p, entry, 0, USER_SPACE_END - 64, 0, &t) != 0)
        result = -1003;
    if (result == 0) {
        process_thread_start(t);
        thread_detach(t);
    }
    int code = -1004;
    if (result == 0 && process_wait(p, &code, false, timer_deadline_ms(20000)) < 0)
        code = -1005;
    if (result != 0 || code == -1005) {
        process_kill(p);
        int ignored;
        process_wait(p, &ignored, false, WAIT_FOREVER);
    }
    process_release(p);
    return result != 0 ? result : code;
}

KTEST(a_system_call_at_the_end_of_user_space_ends_only_its_program)
{
    uint64_t refused = syscall_refused_at_the_edge();
    uint64_t fixed = idt_bad_iret_fixups();
    KCHECK_EQ(run_from_the_top(USER_SPACE_END - 2, true), EXIT_SIGNALED(SIGSEGV));
    /* Refused before it ran: no iretq to the bad address was tried. */
    KCHECK_EQ(syscall_refused_at_the_edge(), refused + 1);
    KCHECK_EQ(idt_bad_iret_fixups(), fixed);
}

/* user_entry.asm's test hook: a thread starting at this address leaves
 * through an iretq that faults (a bad SS). */
extern uint64_t user_enter_test_bad_ss_at;

KTEST(a_faulting_iretq_into_a_program_becomes_the_programs_fault)
{
    uint64_t refused = syscall_refused_at_the_edge();
    uint64_t fixed = idt_bad_iret_fixups();
    /* user_enter's frame goes out through iretq_to_user, which refuses
     * it with #GP - in ring 0, after the swapgs. That becomes an ordinary
     * crash of the program (#GP), as if it had faulted itself. Only a
     * thread starting at TOP_PAGE gets the bad SS; no other program
     * starts there. */
    __atomic_store_n(&user_enter_test_bad_ss_at, TOP_PAGE, __ATOMIC_SEQ_CST);
    int code = run_from_the_top(TOP_PAGE, false);
    __atomic_store_n(&user_enter_test_bad_ss_at, ~0ull, __ATOMIC_SEQ_CST);
    KCHECK_EQ(code, EXIT_CRASHED(EXCEPTION_GENERAL_PROTECTION));
    KCHECK_EQ(idt_bad_iret_fixups(), fixed + 1);
    KCHECK_EQ(syscall_refused_at_the_edge(), refused);
}
