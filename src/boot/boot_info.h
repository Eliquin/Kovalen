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
#define BOOT_MAX_MEMORY_REGIONS 1024
/* The most memory map entries ever walked (a real map has a few hundred at
 * most; UEFI maps of 8192 entries are far past any machine seen). */
#define BOOT_MEMMAP_WALK_MAX    8192
#define BOOT_CMDLINE_MAX        256
/* Files the bootloader may load (the GNUmakefile's make_conf refuses a
 * limine.conf with more). Past it a file is dropped, counted in
 * modules_dropped and reported in the boot log; the boot goes on. 128 was
 * nearly reached by the test ISO with the musl programs (docs/MUSL.md);
 * 256 by the shell's commands, one program each in /bin (G8d stage 3,
 * the owner's choice, 21 December 2026). */
#define BOOT_MAX_MODULES        512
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

/* ---- the checks of the bootloader's answers (boot_input.c) ------------
 * Pure functions: boot_info.c's use, public for the kernel tests and the
 * host fuzzer (tools/fuzz/boot). */

/* The physical address space: 52 bits is the most x86-64 can address
 * (Intel SDM vol. 3, 4.1.4: MAXPHYADDR is at most 52). It is the ceiling
 * of every limit below, and the limit itself only when the processor
 * does not say its own (CPUID 0x80000008). The same as PMM_PHYS_LIMIT. */
#define BOOT_PHYSICAL_LIMIT (1ull << 52)
#define BOOT_EFI_PAGE       4096ull     /* UEFI's page, whatever ours is   */

/* NULL if `path` is a canonical file path, else why not: no control
 * characters (below 0x20, 0x7F), no empty part ("//"), no "." or ".."
 * part, not ending in '/'. One leading '/' is allowed. */
const char *boot_module_path_problem(const char *path);

/*
 * The physical address limit every check below is made against (K467):
 * 2^bits for the processor's MAXPHYADDR (CPUID 0x80000008 EAX[7:0],
 * cpu_info()->physical_address_bits); BOOT_PHYSICAL_LIMIT when it is 0
 * (the leaf is missing), below 32 or above 52 (impossible on x86-64, so
 * not trusted). The Legion's i7-10870H says 39 bits (512 GiB): nothing
 * real - RAM, a module, firmware code - can lie above it, and an address
 * there would make the processor fault (a reserved bit in a page table
 * entry, SDM vol. 3, 4.5).
 *
 * Each check takes the limit as `limit`, so they stay pure; 0 or
 * anything above BOOT_PHYSICAL_LIMIT counts as BOOT_PHYSICAL_LIMIT.
 * boot_info.c works it out once (boot_info()->physical_limit).
 */
uint64_t boot_physical_limit_of(uint32_t bits);

/*
 * Add the bootloader's file `path` ("/boot/bin/hello"), at `physical`,
 * `size` bytes, to modules[*count] (BOOT_MAX_MODULES entries). Returns
 * false, counts it in *dropped and sets *why (if `why` isn't NULL) if
 * the list is full, the path is not canonical (boot_module_path_problem)
 * or the name or folder would not fit (a name is never cut short).
 */
bool boot_module_add(struct boot_module *modules, size_t *count, uint64_t *dropped,
                     const char *path, uint64_t physical, uint64_t size, const char **why);

/* A loaded file at direct-map `address`, `size` bytes: its physical
 * address in *physical and NULL, or why it can't be used (below the
 * direct map, or reaching past `limit`). */
const char *boot_module_location(uint64_t address, uint64_t size, uint64_t hhdm_offset,
                                 uint64_t limit, uint64_t *physical);

/* NULL if a graphics mode Limine describes - direct-map `address`,
 * `width` x `height` pixels, `pitch` bytes per row - can be drawn to,
 * else why not: no size, a row shorter than its pixels, a frame below the
 * direct map or reaching past `limit` (checked by division and
 * subtraction, so no product wraps). The boot's own screen and the
 * early-fault report use this one rule (the outside audit of src/boot:
 * the early report once drew to a mode the boot had refused). */
const char *boot_framebuffer_problem(uint64_t address, uint64_t width, uint64_t height,
                                     uint64_t pitch, uint64_t hhdm_offset, uint64_t limit);

/* A memory map entry, checked once when it is copied: */
enum boot_region_fix {
    BOOT_REGION_KEPT,           /* as it was                              */
    BOOT_REGION_CLAMPED,        /* *length cut to end at `limit` (it ran
                                 * past it, or past 2^64): the RAM beyond
                                 * is RAM the processor can't address    */
    BOOT_REGION_DROPPED,        /* no length, or it starts at or past
                                 * `limit`                               */
};
enum boot_region_fix boot_memory_region_fix(uint64_t base, uint64_t *length, uint64_t limit);

/* NULL if a UEFI runtime descriptor (its PhysicalStart and NumberOfPages)
 * can be mapped, else why not: no pages, not 4 KiB aligned, or reaching
 * past `limit` (so pages * 4096 and physical + length never overflow for
 * one that is kept). */
const char *boot_efi_region_problem(uint64_t physical, uint64_t pages, uint64_t limit);

/* NULL if the UEFI memory map itself - `size` bytes at `physical` - lies
 * wholly below `limit` (the processor's physical address limit, as
 * above), so
 * that the direct map's physical + offset and a mapping of it are real
 * addresses; else why not: empty, starting at or past the limit, or
 * reaching past it (by subtraction: physical + size is never computed, so
 * a size near UINT64_MAX can't wrap around to look small). G3c. */
const char *boot_efi_map_problem(uint64_t physical, uint64_t size, uint64_t limit);

/*
 * Make a memory map's entries of different types stop overlapping
 * (K882): the stricter type wins. Free RAM (USABLE) loses to every other
 * type, the bootloader's memory (given out after the boot) to every type
 * but free RAM; two entries both never given out are left as they are.
 * The losing entry is cut back; when the stricter one sits inside it, it
 * becomes two pieces - with no room for the second (`max` entries in
 * all), that piece is not used and its bytes are added to *lost (RAM
 * lost, never RAM given out twice). Entries cut to nothing are dropped,
 * and the map ends sorted by address. Returns the overlaps cut. Before,
 * pmm panicked on a free/bootloader overlap and missed a free/reserved
 * one altogether.
 */
size_t boot_memory_map_trim(struct boot_memory_region *map, size_t *count, size_t max,
                            uint64_t *lost);

/*
 * NULL if `size` bytes at `physical` (an address the bootloader handed
 * over: the screen's memory, a loaded file, a firmware table) can be what
 * the bootloader says they are, else why not (K882): reaching past
 * `limit` (as above), or overlapping an entry of `map` the kernel would
 * give out as free RAM (USABLE) or that is BAD - the page allocator would
 * then hand the screen, a program file or the ACPI root to whoever asked
 * next. Entries of the other types (reserved, ACPI, the bootloader's,
 * "kernel and modules", framebuffer), and addresses no entry covers (the
 * BIOS area, device memory), are fine. `size` 0 checks one byte. Every
 * entry of `map` ends at or below `limit` (boot_memory_region_fix).
 */
const char *boot_range_map_problem(const struct boot_memory_region *map, size_t count,
                                   uint64_t physical, uint64_t size, uint64_t limit);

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

    /* The processor's physical address limit (boot_physical_limit_of),
     * worked out once by boot_info_collect: every check of the
     * bootloader's and the firmware's answers uses it (K467). */
    uint64_t physical_limit;

    /* The memory map. Every entry kept ends at or below physical_limit
     * (boot_memory_region_fix). */
    struct boot_memory_region memory[BOOT_MAX_MEMORY_REGIONS];
    size_t   memory_count;
    uint64_t memory_dropped;    /* entries beyond the limit (should be 0) */
    uint64_t memory_invalid;    /* entries with no length or past the
                                 * physical limit: dropped or cut short   */
    uint64_t memory_overlaps;   /* overlaps of different types cut back
                                 * (boot_memory_map_trim; should be 0)    */
    uint64_t memory_overlap_lost; /* bytes not used for want of a slot    */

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
    uint64_t modules_dropped;           /* files refused (any reason)      */
    char     modules_drop_reason[112];  /* the first one: its path and why */

    /* Physical address of the ACPI RSDP (the root of the firmware's
     * hardware tables, needed to power off); 0 if the bootloader found
     * none. */
    uint64_t acpi_rsdp_physical;

    /* Physical addresses of the SMBIOS entry points (32-bit "_SM_" and
     * 64-bit "_SM3_"); 0 if the bootloader found none. */
    uint64_t smbios_entry32_physical;
    uint64_t smbios_entry64_physical;
    /* A firmware table address refused (boot_range_map_problem; then 0
     * above): the first one and why, for the boot log (K882). */
    char     tables_problem[112];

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
    uint64_t efi_runtime_invalid;       /* runtime descriptors refused
                                         * (boot_efi_region_problem)       */
    char     efi_runtime_invalid_first[96]; /* the first one, and why      */
    uint64_t efi_map_leftover;          /* bytes after the last whole
                                         * descriptor: not read (G3c)      */
    char     efi_map_problem[96];       /* why the EFI map was not read    */
};

/*
 * Copy everything from the bootloader's answers. Called once, very early,
 * after cpu_info_collect (its physical address width is the limit the
 * answers are checked against, K467).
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
/* Read a UEFI memory map (`map_size` bytes of `desc_size`-byte
 * descriptors) into `into`'s efi_runtime list and counters, every read a
 * probe; each runtime descriptor checked (boot_efi_region_problem).
 * False, and nothing kept, if any of it can't be read. For
 * boot_info_collect_efi_runtime and the tests (made-up maps). */
bool boot_efi_map_read(struct boot_info *into, const uint8_t *map, uint64_t map_size,
                       uint64_t desc_size);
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

/* The value of the first "key=value" word on `cmdline`, into out[size]:
 * true if the word is there ("key=" alone gives ""). A value too long is
 * cut to size - 1 characters (still true): a caller that accepts only
 * short values (a number) refuses it then by its length or form. */
bool boot_cmdline_value(const char *cmdline, const char *key, char *out, size_t size);

/* Copy a command line into out[size]. If it doesn't fit, the word that
 * would be cut is dropped whole: half an option could be a different one
 * ("nvme=rwx" -> "nvme=rw"). Returns the length kept. */
size_t boot_cmdline_copy(char *out, size_t size, const char *in);

const char *boot_memory_type_name(enum boot_memory_type type);
const char *boot_firmware_name(enum boot_firmware firmware);

#endif
