/*
 * boot_info.h - everything the bootloader told us, in our own format.
 *
 * WHY COPY IT?
 * Limine's answers (the memory map, the command line, ...) are stored in
 * "bootloader reclaimable" memory. Once our own page tables and stack are
 * running, we give that memory back to the physical memory manager so it
 * isn't wasted - and from then on, Limine's data may be overwritten at any
 * time. So boot_info_collect() copies what we need into kernel variables
 * FIRST, and the rest of the kernel only ever uses this copy.
 *
 * This is also the ONLY part of the kernel that knows about Limine. If we
 * ever switched bootloaders, only src/boot/ would change.
 */
#ifndef BOOT_BOOT_INFO_H
#define BOOT_BOOT_INFO_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

enum boot_memory_type {
    BOOT_MEMORY_USABLE,                 /* free RAM                            */
    BOOT_MEMORY_RESERVED,               /* firmware/devices: never touch       */
    BOOT_MEMORY_ACPI_RECLAIMABLE,       /* ACPI tables (needed for power-off)  */
    BOOT_MEMORY_ACPI_NVS,               /* firmware storage: never touch       */
    BOOT_MEMORY_BAD,                    /* broken RAM                          */
    BOOT_MEMORY_BOOTLOADER_RECLAIMABLE, /* Limine's data: free after startup   */
    BOOT_MEMORY_KERNEL,                 /* our own kernel image                */
    BOOT_MEMORY_FRAMEBUFFER,            /* the screen's memory                 */
    BOOT_MEMORY_UNKNOWN,
};

/* Which kind of firmware started the bootloader. */
enum boot_firmware {
    BOOT_FIRMWARE_UNKNOWN,
    BOOT_FIRMWARE_BIOS,                 /* old-style PC BIOS                   */
    BOOT_FIRMWARE_UEFI32,
    BOOT_FIRMWARE_UEFI64,
};

struct boot_memory_region {
    uint64_t base;          /* physical address */
    uint64_t length;        /* bytes            */
    enum boot_memory_type type;
};

/* Limine gives every file it loads (each program in /bin, each picture in
 * /res) a memory map entry of its own, so this grows with the programs:
 * 128 overflowed at about 55 files; it is twice BOOT_MAX_MODULES. */
#define BOOT_MAX_MEMORY_REGIONS 512
#define BOOT_CMDLINE_MAX        256
/* Files the bootloader may load (the GNUmakefile's make_conf refuses a
 * limine.conf with more). Past it a file is dropped, counted in
 * modules_dropped and reported in the boot log; the boot goes on. 128 was
 * nearly reached by the test ISO with the musl programs (docs/MUSL.md). */
#define BOOT_MAX_MODULES        256
#define BOOT_MODULE_NAME_MAX    64

/*
 * A "module": a file the bootloader loaded into memory for us, listed with
 * `module_path:` in limine.conf. Until we have a disk driver (Stage 5),
 * this is how user programs get into the computer.
 */
#define BOOT_MODULE_FOLDER_MAX  48

struct boot_module {
    char     name[BOOT_MODULE_NAME_MAX];  /* the file name, without folders */
    char     folder[BOOT_MODULE_FOLDER_MAX]; /* the folder it was in, below
                                           * /boot: "bin" (programs), "res"
                                           * (pictures), "res/defaults"
                                           * (default settings)              */
    uint64_t physical;                    /* where it is in RAM             */
    uint64_t size;                        /* bytes                          */
};

/*
 * A piece of memory the UEFI firmware keeps for its "runtime services"
 * (the few functions it still offers after the boot, such as reading its
 * variables). boot/efi_vars.c maps exactly these, and only while it asks
 * the firmware whether Secure Boot is on.
 */
#define BOOT_MAX_EFI_RUNTIME    64

/*
 * Add the bootloader's file `path` ("/boot/bin/hello"), at `physical`,
 * `size` bytes, to modules[*count] (BOOT_MAX_MODULES entries). Returns
 * false, and counts it in *dropped, if the list is full or the name or
 * folder would not fit (a name is never cut short). boot_info.c's use;
 * public for the tests.
 */
bool boot_module_add(struct boot_module *modules, size_t *count, uint64_t *dropped,
                     const char *path, uint64_t physical, uint64_t size);

struct boot_efi_region {
    uint64_t physical;
    uint64_t pages;                       /* 4 KiB pages                    */
    uint64_t attribute;                   /* EFI_MEMORY_* (UC, RUNTIME, ...) */
    uint32_t type;                        /* EFI memory type (5 code, 6 data,
                                           * 11/12 device registers, ...)   */
};

struct boot_info {
    /* Physical RAM is visible at virtual address hhdm_offset + physical. */
    uint64_t hhdm_offset;

    /* Where the kernel image was loaded. */
    uint64_t kernel_physical_base;
    uint64_t kernel_virtual_base;

    /* The kernel's ELF file (with its symbol table); size 0 if not given.
     * CAREFUL: it is in bootloader-reclaimable memory, valid only until
     * pmm_reclaim() - lib/elf_symbols.c copies what it needs before. */
    uint64_t kernel_file_physical;
    uint64_t kernel_file_size;

    /* The disk the kernel file was read from, as the bootloader saw it:
     * which stick Kovalen started from (block/bootdisk.c). 0s if unknown. */
    uint32_t boot_media_type;            /* 0 disk, 1 optical, 2 network    */
    uint32_t boot_partition_index;       /* 1-based; 0 = the whole disk     */
    uint32_t boot_mbr_disk_id;
    uint8_t  boot_gpt_disk_uuid[16];
    uint8_t  boot_gpt_part_uuid[16];

    /* The memory map. */
    struct boot_memory_region memory[BOOT_MAX_MEMORY_REGIONS];
    size_t   memory_count;
    uint64_t memory_dropped;    /* entries beyond the limit (should be 0) */

    /* The screen, if the bootloader set one up. */
    bool     framebuffer_present;
    uint64_t framebuffer_physical;
    uint64_t framebuffer_width;     /* pixels                  */
    uint64_t framebuffer_height;    /* pixels                  */
    uint64_t framebuffer_pitch;     /* bytes per row           */
    /* If there is no usable screen: why, in words (for the log). */
    char     framebuffer_problem[128];
    /* The screen's EDID base block (what the monitor says about itself:
     * its timings, so its refresh rate), if the bootloader had one. Only
     * copied here; proc/syscall_display.c reads it. */
    bool     framebuffer_edid_present;
    uint8_t  framebuffer_edid[128];

    /* The text after "cmdline:" in limine.conf. */
    char cmdline[BOOT_CMDLINE_MAX];

    /* Files loaded by the bootloader. Their memory is of type "kernel and
     * modules", which is never reclaimed, so it stays valid forever. */
    struct boot_module modules[BOOT_MAX_MODULES];
    size_t   module_count;
    uint64_t modules_dropped;

    /* Physical address of the ACPI RSDP (the root of the firmware's
     * hardware tables, needed to power off); 0 if the bootloader found
     * none. */
    uint64_t acpi_rsdp_physical;

    /* Physical addresses of the SMBIOS entry points (32-bit "_SM_" and
     * 64-bit "_SM3_"); 0 if the bootloader found none. */
    uint64_t smbios_entry32_physical;
    uint64_t smbios_entry64_physical;

    /* Who started us: for the boot log only, never needed to run. */
    char bootloader_name[32];           /* "Limine"                         */
    char bootloader_version[32];        /* "9.3.4", or "" if not reported    */
    enum boot_firmware firmware;

    /* UEFI only (0 / none on BIOS): the firmware's system table and the
     * memory its runtime services live in (boot/efi_vars.c). */
    uint64_t efi_system_table_physical;
    struct boot_efi_region efi_runtime[BOOT_MAX_EFI_RUNTIME];
    size_t   efi_runtime_count;
    uint64_t efi_runtime_dropped;       /* regions beyond the limit        */
    char     efi_map_problem[96];       /* why the EFI map was not read    */
};

/*
 * Copy everything from the bootloader's answers. Called once, very early.
 * On a fatal problem (unsupported bootloader, no direct map) it returns a
 * message describing it; otherwise NULL.
 */
const char *boot_info_collect(void);

/* The copied information. Valid after boot_info_collect(). */
const struct boot_info *boot_info(void);

/* Take module `index` out of the list, as if the bootloader had never
 * loaded it (boot/verified_boot.c: a file whose hash is wrong must never
 * be used). Only during the boot, before anything else reads the list. */
void boot_info_forget_module(size_t index);
/* The UEFI runtime regions and system table (for boot/efi_vars.c), read
 * with fault-safe probes. kmain calls it after vmm_init (K139). */
void boot_info_collect_efi_runtime(void);
/* Set up the screen straight from Limine's answer, for a fault reported
 * before the kernel did (K139); false: no usable screen. */
bool boot_info_early_screen(void);

/* The screen turned out unusable after all (screen_init refused it):
 * record why, and that there is none. */
void boot_info_set_screen_problem(const char *problem);

/* Is `word` one of the space-separated words on the kernel command line? */
bool boot_cmdline_has(const char *word);

/* The same for any command line text (boot_cmdline_has uses it; the
 * tests try it on their own lines). */
bool boot_cmdline_contains(const char *cmdline, const char *word);

/* Copy a command line into out[size]. If it doesn't fit, the word that
 * would be cut is dropped whole: half an option could be a different one
 * ("nvme=rwx" -> "nvme=rw"). Returns the length kept. */
size_t boot_cmdline_copy(char *out, size_t size, const char *in);

const char *boot_memory_type_name(enum boot_memory_type type);
const char *boot_firmware_name(enum boot_firmware firmware);

#endif
