/*
 * power.c - see power.h.
 */
#include "shell/power.h"
#include "shell/jobs.h"
#include "fs/storage.h"
#include "drivers/acpi.h"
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
    /* The old keyboard controller can pulse the CPU's reset line: command
     * 0xFE on port 0x64. Strange but true, and it works on almost every PC
     * and virtual machine. Wait (briefly) until it is ready to listen. */
    for (int i = 0; i < 1000000 && (inb(0x64) & 2); i++)
        cpu_relax();
    outb(0x64, 0xFE);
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
