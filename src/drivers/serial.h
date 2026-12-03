/*
 * serial.h - the serial port (COM1), our debugging lifeline.
 * See serial.c for the explanation.
 */
#ifndef DRIVERS_SERIAL_H
#define DRIVERS_SERIAL_H

void serial_init(void);
void serial_putc(char c);
void serial_write(const char *text);

#endif
