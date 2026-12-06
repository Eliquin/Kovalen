/*
 * power.c - see power.h.
 */
#include "shell/power.h"
#include "shell/jobs.h"
#include "fs/storage.h"
#include "drivers/acpi.h"
#include "drivers/nvme.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/io.h"
#include "sched/thread.h"
#include "abi/syscall.h"
#include "lib/kprintf.h"
#include "lib/errno.h"

/* Set once: a second request while the first is running is refused. */
static bool shutting_down;

/* Stop programs (so their files are closed), write all data, unmount
 * every volume. */
static void save_everything(void)
{
    kprintf("Stopping programs...\n");
    jobs_stop_all();
    kprintf("Writing data to the disks...\n");
    int busy = storage_shutdown();
    if (busy > 0)
        kprintf("[warn] %d volume(s) still in use; their data was written anyway\n", busy);
    size_t clean = nvme_shutdown_all();
    if (clean > 0)
        kprintf("NVMe: %zu disk(s) shut down cleanly.\n", clean);
}

_Noreturn void power_off_now(void)
{
    __atomic_store_n(&shutting_down, true, __ATOMIC_RELAXED);
    save_everything();
    if (acpi_can_power_off()) {
        kprintf("Powering off.\n");
        acpi_power_off();
    }
    /* No ACPI (or it didn't work): stop here, the user flips the switch. */
    kprintf("It is now safe to turn off the computer.\n");
    interrupts_disable();
    for (;;)
        cpu_halt();
}

_Noreturn void power_restart_now(void)
{
    __atomic_store_n(&shutting_down, true, __ATOMIC_RELAXED);
    save_everything();
    kprintf("Restarting...\n");
    interrupts_disable();
    /*
     * Several ways to reset a PC, most standard first; each returns (or
     * falls through) only if it did not work:
     *  1. the ACPI reset register from the FADT (what modern firmware and
     *     VMware advertise; usually port 0xCF9);
     *  2. the keyboard controller pulsing the CPU's reset line: command
     *     0xFE on port 0x64. Strange but true, and it works on almost
     *     every PC and virtual machine - but machines without an 8042
     *     (many recent laptops, some VM configurations) ignore it;
     *  3. the chipset's reset control register, port 0xCF9: 0x02 selects
     *     a hard reset, then 0x06 also sets "go";
     *  4. a TRIPLE FAULT: an empty interrupt table, then an exception.
     *     The CPU cannot report the fault, nor the fault while reporting
     *     it, and shuts down - which every board turns into a reset.
     */
    acpi_reset();
    for (int i = 0; i < 100000 && (inb(0x64) & 2); i++)
        cpu_relax();
    outb(0x64, 0xFE);
    for (volatile uint32_t i = 0; i < 10000000u; i++)
        ;
    outb(0xCF9, 0x02);
    for (volatile uint32_t i = 0; i < 1000u; i++)
        ;
    outb(0xCF9, 0x06);
    for (volatile uint32_t i = 0; i < 10000000u; i++)
        ;
    static const struct __attribute__((packed)) {
        uint16_t limit;
        uint64_t base;
    } no_idt = { 0, 0 };
    __asm__ volatile ("lidt %0; int3" :: "m"(no_idt) : "memory");
    for (;;)
        cpu_halt();
}

static int power_thread(void *argument)
{
    if ((uintptr_t)argument == POWER_RESTART)
        power_restart_now();
    power_off_now();
}

int power_request(unsigned action)
{
    if (action != POWER_OFF && action != POWER_RESTART)
        return -EINVAL;
    if (__atomic_exchange_n(&shutting_down, true, __ATOMIC_ACQ_REL))
        return -EBUSY;
    struct thread *t = thread_create("power", power_thread, (void *)(uintptr_t)action);
    if (t == NULL) {
        __atomic_store_n(&shutting_down, false, __ATOMIC_RELEASE);
        return -ENOMEM;
    }
    thread_detach(t);
    return 0;
}
