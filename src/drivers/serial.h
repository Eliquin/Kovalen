/*
 * serial.h - the serial port (COM1), our debugging lifeline.
 * See serial.c for the explanation.
 */
#ifndef DRIVERS_SERIAL_H
#define DRIVERS_SERIAL_H

#include <stdint.h>

void serial_init(void);
void serial_putc(char c);
void serial_write(const char *text);
/* Bytes written to the UART since boot (a progress sign: lib/panic.c's
 * crash inside a crash waits while the first report is still writing). */
uint64_t serial_bytes_written(void);

#endif
