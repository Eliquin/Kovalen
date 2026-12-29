/*
 * mce.h - machine checks: the processor's own report of a hardware error
 * (K873). A machine check exception (#MC, vector 18) means the processor
 * found an error it could not correct - in a cache, the memory
 * controller, a bus. Without CR4.MCE set, such an error does not raise
 * #MC at all: the processor goes into the SHUTDOWN state (SDM vol. 3,
 * 15.10) and the machine resets with no word of why. This file turns
 * CR4.MCE on on every CPU and gives the #MC handler (idt.c) the
 * processor's error registers to print: IA32_MCG_STATUS and each bank's
 * IA32_MCi_STATUS, with its ADDR and MISC where the status says they hold
 * something.
 *
 * ONLY READS. The owner's rule allows writing only a few listed MSRs
 * (CLAUDE.md); the machine-check ones are not among them. So: the banks
 * are never cleared (an error stays in its bank, and the watchdog's poll
 * reports each status value once, drivers/sensors/watchdog.c), MCG_CTL
 * and MCi_CTL keep what the firmware set, there is no CMCI (it needs
 * MCi_CTL2) and MCG_STATUS.MCIP is never cleared - which is why #MC never
 * returns: a second #MC with MCIP still set would be a shutdown anyway.
 * What needs a write waits for the owner (PLAN.md).
 *
 * CR4.MCE without writing the banks first: the SDM's initialization
 * (15.8) sets MCG_CTL and MCi_CTL and clears MCi_STATUS before setting
 * CR4.MCE; the banks' enables and their reset state are the firmware's
 * job on these machines, and setting CR4.MCE raises nothing for an error
 * already logged (#MC is signalled when an error happens, not for what a
 * bank holds). It changes one thing: a new uncorrected error becomes a
 * report instead of a silent reset.
 */
#ifndef ARCH_X86_64_MCE_H
#define ARCH_X86_64_MCE_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define MSR_MCG_CAP     0x179
#define MSR_MCG_STATUS  0x17A
#define MSR_MC0_STATUS  0x401   /* bank i: STATUS 0x401 + 4i, ADDR +1, MISC +2 */

#define MCG_CAP_COUNT       0xFFull         /* banks                       */
#define MCG_STATUS_RIPV     (1ull << 0)     /* the saved RIP is safe to resume */
#define MCG_STATUS_EIPV     (1ull << 1)     /* the saved RIP is where it happened */
#define MCG_STATUS_MCIP     (1ull << 2)     /* a machine check in progress */

#define MCI_STATUS_VAL      (1ull << 63)
#define MCI_STATUS_OVER     (1ull << 62)
#define MCI_STATUS_UC       (1ull << 61)
#define MCI_STATUS_EN       (1ull << 60)
#define MCI_STATUS_MISCV    (1ull << 59)
#define MCI_STATUS_ADDRV    (1ull << 58)
#define MCI_STATUS_PCC      (1ull << 57)
#define MCI_STATUS_S        (1ull << 56)
#define MCI_STATUS_AR       (1ull << 55)

#define MCE_MAX_BANKS 32        /* MCG_CAP allows 255; real parts have < 32 */

/* One bank as read: its status, and ADDR/MISC only when the status says
 * they hold something (read otherwise, some processors fault). */
struct mce_bank {
    uint64_t status, addr, misc;
    bool     read;              /* the status could be read */
};

/* CPUID says the processor has machine checks and their banks (MCE, MCA). */
bool mce_supported(void);

/* Turn CR4.MCE on on this CPU (the boot CPU first, then each CPU as it
 * starts). The boot CPU's call logs what it found. */
void mce_init_boot(void);
void mce_init_cpu(void);

/* CPUs (bit = CPU index) where CR4.MCE is on, and those where the firmware
 * had already set it. */
uint64_t mce_enabled_cpus(void);
uint64_t mce_firmware_enabled_cpus(void);

/* The banks this CPU reports (MCG_CAP, at most MCE_MAX_BANKS); 0 without
 * MCA. Reads only. */
uint32_t mce_bank_count(void);
/* Bank `bank` of THIS CPU (reads only). */
void mce_read_bank(uint32_t bank, struct mce_bank *out);

/* The report's lines, pure for the tests: the global state, and one bank
 * (empty string for a bank with no valid error). Their lengths kept. */
size_t mce_describe_global(char *out, size_t size, uint64_t cap, uint64_t mcg_status);
size_t mce_describe_bank(char *out, size_t size, uint32_t bank, const struct mce_bank *b);

/* From the #MC handler (idt.c), after the exception's header: this CPU's
 * MCG_STATUS and every bank holding an error, printed without locks. */
void mce_print_report(void);

#endif
