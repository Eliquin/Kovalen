/*
 * vmmouse.h - VMware's absolute pointer ("vmmouse"). See vmmouse.c.
 */
#ifndef DRIVERS_VMMOUSE_H
#define DRIVERS_VMMOUSE_H

#include <stdbool.h>

/* Are we in a virtual machine that offers it? Then switch it on, in
 * absolute mode. Call after the PS/2 mouse was reset. */
bool vmmouse_enable(void);

/* Is it on? (It switches itself off after an error.) */
bool vmmouse_active(void);

/* Fetch the queued pointer updates and report them to the input hub.
 * Called from the PS/2 mouse interrupt: VMware also sends a dummy PS/2
 * packet whenever it has news, so that we get an interrupt. */
void vmmouse_poll(void);

/* Back to the plain PS/2 mouse. */
void vmmouse_disable(void);

#endif
