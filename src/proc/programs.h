/*
 * programs.h - the files the bootloader loaded: programs and resources.
 *
 * The bootloader loads files into memory along with the kernel
 * ("modules", listed in limine.conf). They come from two folders of the
 * boot image, and stay in their folder:
 *
 *     /boot/bin/   the programs          -> shown as /bin  (fs/bootfs.c)
 *     /boot/res/   pictures and the like -> shown as /res
 *
 * So every computer has the programs and the desktop's icons, even
 * without a disk. Modules not in a folder count as programs.
 */
#ifndef PROC_PROGRAMS_H
#define PROC_PROGRAMS_H

#include <stddef.h>
#include <stdbool.h>

#define BOOT_FOLDER_PROGRAMS  "bin"
#define BOOT_FOLDER_RESOURCES "res"
#define BOOT_FOLDER_DEFAULTS  "res/defaults"   /* default settings (/res/defaults) */

/* The files of one folder: index 0 .. boot_file_count(folder) - 1. */
size_t      boot_file_count(const char *folder);
const char *boot_file_name(const char *folder, size_t index);
/* Find a file by name; its bytes are read-only. */
bool boot_file_find(const char *folder, const char *name, const void **data_out,
                    size_t *size_out);

/* The same for programs (folder "bin"). */
/*
 * Every module, whatever its folder - for bootfs, which shows a folder and
 * all the folders below it ("res" and "res/defaults"). boot_module_folder()
 * is the folder as the other functions here see it: modules loaded
 * straight from /boot count as "bin".
 */
size_t      boot_module_total(void);
const char *boot_module_folder(size_t index);
const char *boot_module_name(size_t index);
const void *boot_module_data(size_t index, size_t *size_out);

bool        program_find(const char *name, const void **image_out, size_t *size_out);
size_t      program_count(void);
const char *program_name(size_t index);

#endif
