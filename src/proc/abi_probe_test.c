/*
 * abi_probe_test.c - programs built for the app interface's version 1
 * still get what it promised (user/programs/abiprobe.c; G4). The probe
 * checks behaviour - results and errors - that v1.lock can't: the lock
 * freezes numbers and layouts, this freezes what the calls do.
 */
#include "test/ktest.h"
#include "proc/process.h"
#include "drivers/timer.h"
#include "lib/kprintf.h"

KTEST(abi_v1_programs_still_work)
{
    const char *argv[] = { "abiprobe" };
    struct process *p = NULL;
    int err = process_spawn_flags("abiprobe", argv, 1, NULL, "/", 0, &p);
    KCHECK_EQ(err, 0);
    if (err != 0)
        return;
    int code = -1;
    KCHECK_EQ(process_wait(p, &code, false, timer_deadline_ms(60000)), 0);
    process_release(p);
    KCHECK_EQ(code, 0);                         /* failed checks, if any */
}
