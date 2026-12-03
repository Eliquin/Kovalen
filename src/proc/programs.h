/*
 * programs.h - the programs the system can run.
 *
 * Until LearnOS has a disk driver and a file system (Stage 5), programs
 * are files the bootloader loads into memory along with the kernel
 * ("modules", listed in limine.conf). This file finds them by name.
 */
#ifndef PROC_PROGRAMS_H
#define PROC_PROGRAMS_H

#include <stddef.h>
#include <stdbool.h>

/* Find a program by name. Its bytes are read-only. */
bool program_find(const char *name, const void **image_out, size_t *size_out);

/* For listing them: names 0 .. program_count() - 1. */
size_t      program_count(void);
const char *program_name(size_t index);

#endif
