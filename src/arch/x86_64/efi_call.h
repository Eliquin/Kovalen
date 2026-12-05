/*
 * efi_call.h - call a UEFI runtime service (efi_call.asm), recovering
 * from a fault inside the firmware instead of panicking.
 */
#ifndef ARCH_X86_64_EFI_CALL_H
#define ARCH_X86_64_EFI_CALL_H

#include <stdint.h>
#include <stdbool.h>

struct interrupt_frame;

#define EFI_CALL_FAULTED 0xFFFFFFFFFFFFFFFFull

/* Call `function` (Microsoft x64 convention) with five arguments. Returns
 * its EFI_STATUS, or EFI_CALL_FAULTED if it caused a CPU exception (then
 * efi_call_fault_vector/_rip/_address say which and where). Interrupts
 * must be off; efi_call_begin/efi_call_end bracket it. */
uint64_t efi_call_guarded(uint64_t function, uint64_t a1, uint64_t a2, uint64_t a3,
                          uint64_t a4, uint64_t a5);

/* Set by efi_vars.c around each call (one CPU, interrupts off). */
extern volatile bool efi_call_active;
extern volatile uint64_t efi_call_fault_vector, efi_call_fault_rip, efi_call_fault_address;

/* Called by the exception handler (idt.c) first: if a firmware call is
 * running, record the exception, point the saved RIP/RSP at the recovery
 * code and return true (the handler then returns to it). */
bool efi_call_recover(struct interrupt_frame *frame, uint64_t vector, uint64_t cr2);

#endif
