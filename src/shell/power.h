/*
 * power.h - switching the computer off and restarting it, safely.
 *
 * "Safely" means: stop every program (so their files get closed), write
 * all cached data to the disks and unmount them, THEN cut the power or
 * reset. The shell's `shutdown` and `reboot` commands and the desktop's
 * Shut down button (SYS_POWER) all come here.
 */
#ifndef SHELL_POWER_H
#define SHELL_POWER_H

/* Do it now, in the calling thread. They never return. The caller must
 * not be a user process's thread: stopping every program would stop it. */
_Noreturn void power_off_now(void);
_Noreturn void power_restart_now(void);

/* Ask for it from anywhere (a system call): a kernel thread does the
 * work, so the program asking can be stopped like all the others.
 * `action` is POWER_OFF or POWER_RESTART (abi/syscall.h).
 * 0, -EINVAL (unknown action), -EBUSY (already shutting down), -ENOMEM. */
int power_request(unsigned action);

/*
 * The kernel shell's `shutdown` and `reboot`: while initk (process 1)
 * runs, it is asked first (INIT_MSG_POWER from the kernel, sender 0), so
 * the services stop in order; if it hasn't switched off within
 * POWER_INIT_GRACE_MS (it stops services for at most 60 s), or isn't
 * running, the kernel does it itself. Never returns.
 */
#define POWER_INIT_GRACE_MS 75000
_Noreturn void power_from_console(unsigned action);

#endif
