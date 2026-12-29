/*
 * boot_info.c - ask Limine for information, and copy its answers.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "limine.h"
#include "arch/x86_64/cpu_info.h"
#include "boot/boot_info.h"
#include "lib/string.h"
#include "lib/kprintf.h"
#include "mm/pmm.h"           /* PMM_PHYS_LIMIT */
#include "mm/memory.h"        /* PAGE_SIZE, ALIGN_DOWN */
#include "arch/x86_64/probe.h"
#include "mm/vmm.h"           /* vmm_map_physical */
#include "drivers/screen.h"

/* ==========================================================================
 * LIMINE REQUESTS
 *
 * How do we ask the bootloader for things? We place special structures
 * ("requests") in our program. Each starts with a unique magic ID number.
 * Before starting us, Limine searches kernel.elf for these IDs, and for each
 * one it finds, it fills in the `response` field. It's like leaving a form
 * on the desk that the bootloader fills in before we arrive.
 *
 *   __attribute__((used))      : keep it even though no code seems to use it
 *   section(".limine_requests"): put it where Limine will look (linker.ld)
 *   volatile                   : Limine writes it, not our code, so the
 *                                compiler must not assume it's unchanged
 * ========================================================================== */

/* Which version of the Limine protocol we speak. */
__attribute__((used, section(".limine_requests")))
static volatile LIMINE_BASE_REVISION(3);

/* "Please set up a graphics framebuffer for me." */
__attribute__((used, section(".limine_requests")))
static volatile struct limine_framebuffer_request framebuffer_request = {
    .id = LIMINE_FRAMEBUFFER_REQUEST,
    .revision = 0,
};

/* "Please tell me which parts of RAM are free to use." */
__attribute__((used, section(".limine_requests")))
static volatile struct limine_memmap_request memmap_request = {
    .id = LIMINE_MEMMAP_REQUEST,
    .revision = 0,
};

/* "Where did you map all of physical RAM?" (see mm/memory.h) */
__attribute__((used, section(".limine_requests")))
static volatile struct limine_hhdm_request hhdm_request = {
    .id = LIMINE_HHDM_REQUEST,
    .revision = 0,
};

/* "Where in physical memory did you load the kernel?" (for mm/vmm.c) */
__attribute__((used, section(".limine_requests")))
static volatile struct limine_kernel_address_request kernel_address_request = {
    .id = LIMINE_KERNEL_ADDRESS_REQUEST,
    .revision = 0,
};

/* "What was written after `cmdline:` in limine.conf?" */
__attribute__((used, section(".limine_requests")))
static volatile struct limine_executable_cmdline_request cmdline_request = {
    .id = LIMINE_EXECUTABLE_CMDLINE_REQUEST,
    .revision = 0,
};

/* "Which files did you load for me (module_path: in limine.conf)?" */
__attribute__((used, section(".limine_requests")))
static volatile struct limine_module_request module_request = {
    .id = LIMINE_MODULE_REQUEST,
    .revision = 0,
};

/* "Give me my own ELF file, as it was on the disk." It still holds the
 * symbol table (function names), which the kernel image in memory does
 * not: crash reports use it to name the functions in a stack trace. */
__attribute__((used, section(".limine_requests")))
static volatile struct limine_kernel_file_request kernel_file_request = {
    .id = LIMINE_KERNEL_FILE_REQUEST,
    .revision = 0,
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_rsdp_request rsdp_request = {
    .id = LIMINE_RSDP_REQUEST,
    .revision = 0,
};

/* "Who are you?" - the bootloader's name and version, for the boot log. */
/* The SMBIOS entry points (the firmware's inventory, for the System
 * Monitor: drivers/sensors/smbios_source.c). */
__attribute__((used, section(".limine_requests")))
static volatile struct limine_smbios_request smbios_request = {
    .id = LIMINE_SMBIOS_REQUEST,
    .revision = 0,
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_bootloader_info_request bootloader_info_request = {
    .id = LIMINE_BOOTLOADER_INFO_REQUEST,
    .revision = 0,
};

/* "Did BIOS or UEFI firmware start you?" - also only for the boot log. */
__attribute__((used, section(".limine_requests")))
static volatile struct limine_firmware_type_request firmware_type_request = {
    .id = LIMINE_FIRMWARE_TYPE_REQUEST,
    .revision = 0,
};

/* UEFI: the firmware's system table, and its memory map (for the regions
 * its runtime services use). Only read to ask whether Secure Boot is on
 * (boot/efi_vars.c). Limine leaves both out on BIOS. */
__attribute__((used, section(".limine_requests")))
static volatile struct limine_efi_system_table_request efi_system_table_request = {
    .id = LIMINE_EFI_SYSTEM_TABLE_REQUEST,
    .revision = 0,
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_efi_memmap_request efi_memmap_request = {
    .id = LIMINE_EFI_MEMMAP_REQUEST,
    .revision = 0,
};

/* Markers so Limine knows exactly where the requests begin and end. */
__attribute__((used, section(".limine_requests_start")))
static volatile LIMINE_REQUESTS_START_MARKER;

__attribute__((used, section(".limine_requests_end")))
static volatile LIMINE_REQUESTS_END_MARKER;

/* ========================================================================= */

static struct boot_info info;

/* The firmware tables' fixed parts, as far as the kernel reads them before
 * checking their own lengths: ACPI 6.5 5.2.5.3 (the RSDP, 36 bytes), the
 * SMBIOS 3.7 entry points (31 and 24 bytes), UEFI 2.10 4.3 (the system
 * table: 120 bytes on x86-64). */
#define RSDP_SIZE         36
#define SMBIOS32_SIZE     31
#define SMBIOS64_SIZE     24
#define EFI_ST_SIZE       120

/* A firmware table's physical address as the bootloader gave it, or 0 if
 * it can't be (boot_range_map_problem): the first refusal is kept for the
 * boot log, the rest only refused (K882). */
static uint64_t table_address(const char *what, uint64_t physical, uint64_t size)
{
    const char *why = boot_range_map_problem(info.memory, info.memory_count, physical, size,
                                             info.physical_limit);
    if (why == NULL)
        return physical;
    if (info.tables_problem[0] == '\0')
        ksnprintf(info.tables_problem, sizeof info.tables_problem, "%s at %#lx is %s", what,
                  physical, why);
    return 0;
}

const struct boot_info *boot_info(void)
{
    return &info;
}

static enum boot_memory_type convert_type(uint64_t limine_type)
{
    switch (limine_type) {
    case LIMINE_MEMMAP_USABLE:                 return BOOT_MEMORY_USABLE;
    case LIMINE_MEMMAP_RESERVED:               return BOOT_MEMORY_RESERVED;
    case LIMINE_MEMMAP_ACPI_RECLAIMABLE:       return BOOT_MEMORY_ACPI_RECLAIMABLE;
    case LIMINE_MEMMAP_ACPI_NVS:               return BOOT_MEMORY_ACPI_NVS;
    case LIMINE_MEMMAP_BAD_MEMORY:             return BOOT_MEMORY_BAD;
    case LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE: return BOOT_MEMORY_BOOTLOADER_RECLAIMABLE;
    case LIMINE_MEMMAP_KERNEL_AND_MODULES:     return BOOT_MEMORY_KERNEL;
    case LIMINE_MEMMAP_FRAMEBUFFER:            return BOOT_MEMORY_FRAMEBUFFER;
    default:                                   return BOOT_MEMORY_UNKNOWN;
    }
}

/*
 * The EFI memory map is in bootloader memory (given back later): keep the
 * regions marked EFI_MEMORY_RUNTIME, which the firmware still uses after
 * the boot. Each descriptor (UEFI spec 7.2, EFI_MEMORY_DESCRIPTOR) is
 * desc_size bytes: Type (u32) at 0, PhysicalStart at 8, NumberOfPages at
 * 24, Attribute at 32.
 */
#define EFI_MEMORY_RUNTIME_BIT (1ull << 63)

/* Read 8 bytes the firmware's map may or may not let us read (K139). */
static bool peek(const uint8_t *address, uint64_t *value)
{
    return probe_read_u64(address, value) == 0;
}

static void efi_map_forget(struct boot_info *into)
{
    into->efi_map_leftover = 0;
    into->efi_runtime_count = 0;
    into->efi_runtime_dropped = 0;
    into->efi_runtime_invalid = 0;
    into->efi_runtime_invalid_first[0] = '\0';
}

/* Copy the runtime regions out of the map at `map` (boot_info.h). A
 * descriptor that can't be mapped as it says - not page aligned, no
 * pages, a length that overflows or reaches past the physical address
 * space - is left out and counted: efi_vars.c then maps only regions
 * whose every address is real, and a map with nothing usable left reads
 * as "Secure Boot: unknown", never a crash. */
bool boot_efi_map_read(struct boot_info *into, const uint8_t *map, uint64_t map_size,
                       uint64_t desc_size)
{
    efi_map_forget(into);
    if (desc_size < 40)
        return false;                   /* the fields read below: 40 bytes */
    /* A size that is not a whole number of descriptors: the part after the
     * last whole one is not a descriptor and is not read - but counted,
     * and the boot log says so (G3c: it was skipped without a word). */
    uint64_t leftover = map_size % desc_size;
    for (uint64_t offset = 0; offset <= map_size && desc_size <= map_size - offset;
         offset += desc_size) {
        const uint8_t *d = map + offset;
        uint64_t type, physical, pages, attribute;
        if (!peek(d, &type) || !peek(d + 8, &physical) || !peek(d + 24, &pages) ||
            !peek(d + 32, &attribute)) {
            efi_map_forget(into);
            return false;
        }
        if (!(attribute & EFI_MEMORY_RUNTIME_BIT))
            continue;
        const char *why = boot_efi_region_problem(physical, pages, into->physical_limit);
        if (why != NULL) {
            if (into->efi_runtime_invalid++ == 0)
                ksnprintf(into->efi_runtime_invalid_first, sizeof into->efi_runtime_invalid_first,
                          "%s (type %lu at %#lx, %lu pages)", why, type & 0xffffffffu, physical,
                          pages);
            continue;
        }
        if (into->efi_runtime_count == BOOT_MAX_EFI_RUNTIME) {
            into->efi_runtime_dropped++;
            continue;
        }
        struct boot_efi_region *r = &into->efi_runtime[into->efi_runtime_count++];
        r->physical = physical;
        r->pages = pages;
        r->attribute = attribute;
        r->type = (uint32_t)type;
    }
    into->efi_map_leftover = leftover;
    return true;
}

/*
 * Copy the runtime regions. Called by kmain once the CPU tables are
 * loaded and virtual memory works (not from boot_info_collect, K139): on
 * the Lenovo Legion 5 the EFI map is in memory the direct map leaves out,
 * so reading it faulted, and a fault before the interrupt table exists is
 * a black screen with no message. Now every read is a probe, and a map
 * outside the direct map is mapped on its own; one we still can't read
 * becomes one warning and "Secure Boot: unknown".
 */
void boot_info_collect_efi_runtime(void)
{
    if (info.firmware != BOOT_FIRMWARE_UEFI64)
        return;
    struct limine_efi_system_table_response *st = efi_system_table_request.response;
    uint64_t address = 0;
    if (st != NULL && peek((const uint8_t *)&st->address, &address) && address != 0)
        info.efi_system_table_physical =
            table_address("the UEFI system table", address >= info.hhdm_offset
                              ? address - info.hhdm_offset : address, EFI_ST_SIZE);
    struct limine_efi_memmap_response *m = efi_memmap_request.response;
    if (m == NULL)
        return;
    uint64_t map_address, map_size, desc_size;
    if (!peek((const uint8_t *)&m->memmap, &map_address) ||
        !peek((const uint8_t *)&m->memmap_size, &map_size) ||
        !peek((const uint8_t *)&m->desc_size, &desc_size)) {
        strlcpy(info.efi_map_problem, "the boot loader's answer could not be read",
                sizeof info.efi_map_problem);
        return;
    }
    if (map_address == 0 || desc_size < 40 || desc_size > 4096 || map_size / desc_size > 4096) {
        ksnprintf(info.efi_map_problem, sizeof info.efi_map_problem,
                  "an impossible map (%lu bytes, %lu per entry)", map_size, desc_size);
        return;
    }
    /* Limine gives a direct-map address; an old one gave a physical one. */
    uint64_t physical_map = map_address >= info.hhdm_offset ? map_address - info.hhdm_offset
                                                            : map_address;
    /* Where it is, before the direct map is read there or a mapping made
     * (G3c): wholly inside what this processor can address. */
    const char *where = boot_efi_map_problem(physical_map, map_size, info.physical_limit);
    if (where != NULL) {
        ksnprintf(info.efi_map_problem, sizeof info.efi_map_problem,
                  "%s (%lu bytes at physical %#lx)", where, map_size, physical_map);
        return;
    }
    if (boot_efi_map_read(&info, (const uint8_t *)(physical_map + info.hhdm_offset), map_size,
                          desc_size))
        return;
    /* The Legion: the map lies in memory the direct map leaves out (Limine
     * maps only some memory types there). Map it on its own and try again. */
    void *mapped = vmm_map_physical(physical_map, map_size, 0);
    bool read = mapped != NULL && boot_efi_map_read(&info, mapped, map_size, desc_size);
    if (mapped != NULL)
        vmm_unmap_physical(mapped, map_size);
    if (!read)
        ksnprintf(info.efi_map_problem, sizeof info.efi_map_problem,
                  "the map at physical %#lx could not be read%s", physical_map,
                  mapped == NULL ? " (no mapping)" : "");
}

/*
 * Keep every module's memory out of what is given back after the boot.
 *
 * Normally Limine puts each file it loads in a memory map entry of its own
 * ("kernel and modules"), which the kernel never frees. But a file loaded
 * with a hash in limine.conf (verified boot, docs/SECURE_BOOT.md) lands in
 * BOOTLOADER-RECLAIMABLE memory in Limine 9: pmm_reclaim() would hand the
 * programs' pages out again while bootfs still reads programs from them.
 * So the pages of each module are cut out of any entry that will be
 * freed, and marked as kernel memory. Pieces of the same kind next to
 * each other are joined again, so the map grows by at most two entries
 * per run of modules. Without room to split, the whole entry stays
 * reserved: some RAM is lost, never a program.
 */
static bool will_be_freed(enum boot_memory_type type)
{
    return type == BOOT_MEMORY_USABLE || type == BOOT_MEMORY_BOOTLOADER_RECLAIMABLE;
}

static void join_kernel_pieces(void)
{
    size_t out = 0;
    for (size_t i = 0; i < info.memory_count; i++) {
        struct boot_memory_region *r = &info.memory[i];
        if (out > 0 && r->type == BOOT_MEMORY_KERNEL &&
            info.memory[out - 1].type == BOOT_MEMORY_KERNEL &&
            info.memory[out - 1].base + info.memory[out - 1].length == r->base) {
            info.memory[out - 1].length += r->length;
            continue;
        }
        info.memory[out++] = *r;
    }
    info.memory_count = out;
}

static void reserve_range(uint64_t start, uint64_t end)
{
    for (size_t i = 0; i < info.memory_count; i++) {
        struct boot_memory_region *r = &info.memory[i];
        uint64_t r_end = r->base + r->length;
        if (!will_be_freed(r->type) || r_end <= start || r->base >= end)
            continue;
        uint64_t cut_start = start > r->base ? start : r->base;
        uint64_t cut_end = end < r_end ? end : r_end;
        size_t pieces = (cut_start > r->base) + 1 + (cut_end < r_end);
        if (info.memory_count + pieces - 1 > BOOT_MAX_MEMORY_REGIONS) {
            r->type = BOOT_MEMORY_KERNEL;   /* no room: keep all of it */
            continue;
        }
        struct boot_memory_region before = { r->base, cut_start - r->base, r->type };
        struct boot_memory_region middle = { cut_start, cut_end - cut_start, BOOT_MEMORY_KERNEL };
        struct boot_memory_region after = { cut_end, r_end - cut_end, r->type };
        memmove(&info.memory[i + pieces], &info.memory[i + 1],
                (info.memory_count - i - 1) * sizeof info.memory[0]);
        info.memory_count += pieces - 1;
        size_t at = i;
        if (before.length > 0)
            info.memory[at++] = before;
        info.memory[at++] = middle;
        if (after.length > 0)
            info.memory[at++] = after;
        i = at - 1;
    }
}

static void reserve_module_memory(void)
{
    for (size_t m = 0; m < info.module_count; m++) {
        const struct boot_module *mod = &info.modules[m];
        if (mod->size == 0 || mod->physical > UINT64_MAX - PAGE_SIZE ||
            mod->size > UINT64_MAX - PAGE_SIZE - mod->physical)
            continue;
        reserve_range(ALIGN_DOWN(mod->physical, PAGE_SIZE),
                      ALIGN_DOWN(mod->physical + mod->size + PAGE_SIZE - 1, PAGE_SIZE));
        join_kernel_pieces();
    }
}

const char *boot_info_collect(void)
{
    if (!LIMINE_BASE_REVISION_SUPPORTED)
        return "Limine base revision 3 is not supported by this bootloader";

    /* --- essentials: without these we cannot run at all --- */
    if (hhdm_request.response == NULL)
        return "the bootloader did not provide the higher-half direct map";
    info.hhdm_offset = hhdm_request.response->offset;

    /* The processor's own physical address limit, once, for every check
     * below and the runtime regions' later (K467). kmain has run
     * cpu_info_collect before this; if it hadn't, the bits read 0 and
     * the limit is the architecture's 52 bits, the old behaviour. */
    info.physical_limit = boot_physical_limit_of(cpu_info()->physical_address_bits);

    if (kernel_address_request.response == NULL)
        return "the bootloader did not report the kernel's load address";
    info.kernel_physical_base = kernel_address_request.response->physical_base;
    info.kernel_virtual_base = kernel_address_request.response->virtual_base;

    if (memmap_request.response == NULL)
        return "the bootloader did not provide a memory map";
    struct limine_memmap_response *map = memmap_request.response;
    if (map->entries == NULL && map->entry_count > 0)
        return "the bootloader's memory map has no entries";
    /* Never more entries walked than BOOT_MEMMAP_WALK_MAX: a damaged count
     * whose entries past the real array read as NULL or refused would
     * otherwise walk (and fault) far past it - the table's own limit
     * below only counts the entries kept (the fresh review of audit 4). */
    uint64_t walk = map->entry_count;
    if (walk > BOOT_MEMMAP_WALK_MAX) {
        info.memory_dropped += walk - BOOT_MEMMAP_WALK_MAX;
        walk = BOOT_MEMMAP_WALK_MAX;
    }
    for (uint64_t i = 0; i < walk; i++) {
        if (info.memory_count == BOOT_MAX_MEMORY_REGIONS) {
            /* The rest are counted, not walked: a damaged count near 2^64
             * would otherwise spin here for ever, with no fault to report
             * (the outside audit of src/boot). */
            info.memory_dropped += walk - i;
            break;
        }
        if (map->entries[i] == NULL) {
            info.memory_invalid++;
            continue;
        }
        uint64_t base = map->entries[i]->base, length = map->entries[i]->length;
        /* Checked here, once: from now on every entry's base + length is
         * a real address (reserve_range, pmm_setup and the log rely on
         * it). A firmware's map with an entry that wraps or runs past the
         * physical address space loses only that part of it. */
        enum boot_region_fix fix = boot_memory_region_fix(base, &length, info.physical_limit);
        if (fix != BOOT_REGION_KEPT)
            info.memory_invalid++;
        if (fix == BOOT_REGION_DROPPED)
            continue;
        struct boot_memory_region *r = &info.memory[info.memory_count++];
        r->base = base;
        r->length = length;
        r->type = convert_type(map->entries[i]->type);
    }
    /* Entries of different types that overlap (a broken firmware map):
     * the stricter type wins, before anything reads the map (K882). */
    info.memory_overlaps = boot_memory_map_trim(info.memory, &info.memory_count,
                                                BOOT_MAX_MEMORY_REGIONS,
                                                &info.memory_overlap_lost);

    /*
     * --- optional: the screen. Only 32-bit pixels laid out 0x00RRGGBB are
     * usable (everything that draws - the console, the display calls,
     * the programs - writes them directly). Anything else is refused WITH
     * the reason, so the log can say why there is no picture.
     */
    const char *why;
    if (framebuffer_request.response == NULL ||
        framebuffer_request.response->framebuffer_count == 0) {
        strlcpy(info.framebuffer_problem, "the bootloader set up no graphics mode",
                sizeof info.framebuffer_problem);
    } else {
        struct limine_framebuffer *fb = framebuffer_request.response->framebuffers[0];
        bool xrgb = fb->red_mask_size == 8 && fb->red_mask_shift == 16 &&
                    fb->green_mask_size == 8 && fb->green_mask_shift == 8 &&
                    fb->blue_mask_size == 8 && fb->blue_mask_shift == 0;
        if (fb->memory_model != LIMINE_FRAMEBUFFER_RGB || fb->bpp != 32 || !xrgb) {
            ksnprintf(info.framebuffer_problem, sizeof info.framebuffer_problem,
                      "the graphics mode is %lux%lu with %u bits per pixel%s; "
                      "only 32-bit RGB is supported",
                      fb->width, fb->height, (unsigned)fb->bpp,
                      fb->bpp == 32 ? " in another colour order" : "");
        } else if (boot_framebuffer_problem((uint64_t)fb->address, fb->width, fb->height,
                                            fb->pitch, info.hhdm_offset,
                                            info.physical_limit) != NULL) {
            /* Checked without overflowing: width*4 and pitch*height must
             * fit, and the whole screen must lie in memory the processor
             * can address. */
            ksnprintf(info.framebuffer_problem, sizeof info.framebuffer_problem,
                      "the graphics mode's size is impossible (%lux%lu, %lu bytes per row)",
                      fb->width, fb->height, fb->pitch);
        } else if ((why = boot_range_map_problem(info.memory, info.memory_count,
                                                 (uint64_t)fb->address - info.hhdm_offset,
                                                 fb->pitch * fb->height,
                                                 info.physical_limit)) != NULL) {
            /* (pitch * height fits: boot_framebuffer_problem checked it.)
             * The screen's memory where the map says free RAM: drawing
             * there would scribble over whatever the kernel put there. */
            ksnprintf(info.framebuffer_problem, sizeof info.framebuffer_problem,
                      "the graphics memory at %#lx is %s",
                      (uint64_t)fb->address - info.hhdm_offset, why);
        } else {
            info.framebuffer_present = true;
            /* Limine gives a direct-map address; we store the physical one,
             * because our own page tables will decide how it's mapped. */
            info.framebuffer_physical = (uint64_t)fb->address - info.hhdm_offset;
            info.framebuffer_width = fb->width;
            info.framebuffer_height = fb->height;
            info.framebuffer_pitch = fb->pitch;
            /* The EDID lives in bootloader memory that is given back
             * later: copy its 128-byte base block now. */
            if (fb->edid != NULL && fb->edid_size >= sizeof info.framebuffer_edid &&
                (uint64_t)fb->edid >= info.hhdm_offset) {
                memcpy(info.framebuffer_edid, fb->edid, sizeof info.framebuffer_edid);
                info.framebuffer_edid_present = true;
            }
        }
    }

    /* --- optional: the command line --- */
    if (cmdline_request.response != NULL && cmdline_request.response->cmdline != NULL)
        boot_cmdline_copy(info.cmdline, sizeof info.cmdline,
                          cmdline_request.response->cmdline);

    /* --- optional: the kernel's ELF file (for symbol names) --- */
    if (kernel_file_request.response != NULL &&
        kernel_file_request.response->kernel_file != NULL) {
        struct limine_file *file = kernel_file_request.response->kernel_file;
        /* Where it is must be real memory, or it is treated as not given
         * (size 0): verified_boot.c hashes these bytes, and a release boot
         * then stops, its own file unchecked. */
        uint64_t physical;
        if (boot_module_location((uint64_t)file->address, file->size, info.hhdm_offset,
                                 info.physical_limit, &physical) == NULL &&
            boot_range_map_problem(info.memory, info.memory_count, physical, file->size,
                                   info.physical_limit) == NULL) {
            info.kernel_file_physical = physical;
            info.kernel_file_size = file->size;
        }
        info.boot_media_type = file->media_type;
        info.boot_partition_index = file->partition_index;
        info.boot_mbr_disk_id = file->mbr_disk_id;
        memcpy(info.boot_gpt_disk_uuid, &file->gpt_disk_uuid, 16);
        memcpy(info.boot_gpt_part_uuid, &file->gpt_part_uuid, 16);
    }

    /* --- optional: modules (user programs) --- */
    if (module_request.response != NULL) {
        struct limine_module_response *mods = module_request.response;
        for (uint64_t i = 0; i < mods->module_count; i++) {
            struct limine_file *file = mods->modules[i];
            uint64_t physical = 0;
            why = boot_module_location((uint64_t)file->address, file->size,
                                       info.hhdm_offset, info.physical_limit, &physical);
            /* Where it is must be what Limine loads files into, not free
             * RAM the kernel would hand out and overwrite (K882). */
            if (why == NULL)
                why = boot_range_map_problem(info.memory, info.memory_count, physical,
                                             file->size, info.physical_limit);
            if (why != NULL)
                info.modules_dropped++;
            else if (boot_module_add(info.modules, &info.module_count, &info.modules_dropped,
                                     file->path, physical, file->size, &why))
                continue;
            /* The first refusal, with its path, for the boot log (kernel.c):
             * one line, however many follow. */
            if (info.modules_drop_reason[0] == '\0') {
                ksnprintf(info.modules_drop_reason, sizeof info.modules_drop_reason, "%.48s: %s",
                          file->path != NULL ? file->path : "(no path)", why);
                /* The path may be why: never print its control characters
                 * (an escape sequence would reach the console as is). */
                for (char *c = info.modules_drop_reason; *c; c++)
                    if ((unsigned char)*c < 0x20 || *c == 0x7F)
                        *c = '?';
            }
        }
    }

    reserve_module_memory();

    /* ACPI. With base revision 3 Limine gives a physical address; older
     * revisions gave a direct-map pointer. Accept either. */
    if (rsdp_request.response != NULL) {
        uint64_t address = (uint64_t)rsdp_request.response->address;
        info.acpi_rsdp_physical = table_address("the ACPI RSDP",
                                                address >= info.hhdm_offset
                                                    ? address - info.hhdm_offset : address,
                                                RSDP_SIZE);
    }

    /* SMBIOS: physical addresses as for the RSDP (either form accepted). */
    if (smbios_request.response != NULL) {
        uint64_t e32 = (uint64_t)smbios_request.response->entry_32;
        uint64_t e64 = (uint64_t)smbios_request.response->entry_64;
        if (e32 != 0)
            info.smbios_entry32_physical =
                table_address("the SMBIOS entry point", e32 >= info.hhdm_offset
                                  ? e32 - info.hhdm_offset : e32, SMBIOS32_SIZE);
        if (e64 != 0)
            info.smbios_entry64_physical =
                table_address("the SMBIOS 3 entry point", e64 >= info.hhdm_offset
                                  ? e64 - info.hhdm_offset : e64, SMBIOS64_SIZE);
    }

    /* --- optional: who started us (only shown in the boot log) --- */
    strlcpy(info.bootloader_name, "unknown bootloader", sizeof info.bootloader_name);
    if (bootloader_info_request.response != NULL) {
        struct limine_bootloader_info_response *b = bootloader_info_request.response;
        if (b->name != NULL)
            strlcpy(info.bootloader_name, b->name, sizeof info.bootloader_name);
        if (b->version != NULL)
            strlcpy(info.bootloader_version, b->version, sizeof info.bootloader_version);
    }
    info.firmware = BOOT_FIRMWARE_UNKNOWN;
    if (firmware_type_request.response != NULL) {
        switch (firmware_type_request.response->firmware_type) {
        case LIMINE_FIRMWARE_TYPE_X86BIOS: info.firmware = BOOT_FIRMWARE_BIOS;    break;
        case LIMINE_FIRMWARE_TYPE_UEFI32:  info.firmware = BOOT_FIRMWARE_UEFI32;  break;
        case LIMINE_FIRMWARE_TYPE_UEFI64:  info.firmware = BOOT_FIRMWARE_UEFI64;  break;
        default:                           break;
        }
    }

    /* UEFI's runtime services (Secure Boot state): later, in
     * boot_info_collect_efi_runtime(), once a fault can be survived. */

    return NULL;
}

const char *boot_firmware_name(enum boot_firmware firmware)
{
    switch (firmware) {
    case BOOT_FIRMWARE_BIOS:    return "BIOS (legacy)";
    case BOOT_FIRMWARE_UEFI32:  return "UEFI (32-bit)";
    case BOOT_FIRMWARE_UEFI64:  return "UEFI (64-bit)";
    case BOOT_FIRMWARE_UNKNOWN: break;
    }
    return "unknown firmware";
}

bool boot_cmdline_has(const char *word)
{
    return boot_cmdline_contains(info.cmdline, word);
}

const char *boot_memory_type_name(enum boot_memory_type type)
{
    switch (type) {
    case BOOT_MEMORY_USABLE:                 return "usable";
    case BOOT_MEMORY_RESERVED:               return "reserved";
    case BOOT_MEMORY_ACPI_RECLAIMABLE:       return "ACPI reclaimable";
    case BOOT_MEMORY_ACPI_NVS:               return "ACPI NVS";
    case BOOT_MEMORY_BAD:                    return "bad memory";
    case BOOT_MEMORY_BOOTLOADER_RECLAIMABLE: return "bootloader";
    case BOOT_MEMORY_KERNEL:                 return "kernel";
    case BOOT_MEMORY_FRAMEBUFFER:            return "framebuffer";
    case BOOT_MEMORY_UNKNOWN:                break;
    }
    return "unknown";
}

void boot_info_forget_module(size_t index)
{
    if (index >= info.module_count)
        return;
    memmove(&info.modules[index], &info.modules[index + 1],
            (info.module_count - index - 1) * sizeof info.modules[0]);
    info.module_count--;
    memset(&info.modules[info.module_count], 0, sizeof info.modules[0]);
}

void boot_info_set_screen_problem(const char *problem)
{
    info.framebuffer_present = false;
    strlcpy(info.framebuffer_problem, problem, sizeof info.framebuffer_problem);
}

/*
 * The screen for a report before the kernel set it up (K139: a fault
 * early in the boot, idt.c). Straight from Limine's answer, every read a
 * probe: what can't be read or isn't plain 32-bit RGB means no screen,
 * and the report goes to the serial port only.
 */
bool boot_info_early_screen(void)
{
    /* The boot already looked at this mode and refused it: no screen. */
    if (info.framebuffer_problem[0] != '\0')
        return false;
    uint64_t response = 0, count = 0, list = 0, fb = 0, hhdm_response = 0, hhdm = 0;
    if (!peek((const uint8_t *)&framebuffer_request.response, &response) || response == 0)
        return false;
    const struct limine_framebuffer_response *r = (const void *)response;
    if (!peek((const uint8_t *)&r->framebuffer_count, &count) || count == 0 ||
        !peek((const uint8_t *)&r->framebuffers, &list) || list == 0 ||
        !peek((const uint8_t *)list, &fb) || fb == 0)
        return false;
    const struct limine_framebuffer *f = (const void *)fb;
    uint64_t address, width, height, pitch, bpp_word;
    if (!peek((const uint8_t *)&f->address, &address) ||
        !peek((const uint8_t *)&f->width, &width) ||
        !peek((const uint8_t *)&f->height, &height) ||
        !peek((const uint8_t *)&f->pitch, &pitch) ||
        !peek((const uint8_t *)&f->bpp, &bpp_word))
        return false;
    if ((bpp_word & 0xffff) != 32 || address == 0)
        return false;
    /* The boot's own rule (above), with the direct map's offset read the
     * same careful way; the processor's limit may not be known yet, so
     * the widest one any x86-64 processor has. */
    if (!peek((const uint8_t *)&hhdm_request.response, &hhdm_response) || hhdm_response == 0 ||
        !peek((const uint8_t *)&((const struct limine_hhdm_response *)hhdm_response)->offset,
              &hhdm) ||
        boot_framebuffer_problem(address, width, height, pitch, hhdm, PMM_PHYS_LIMIT) != NULL)
        return false;
    return screen_init((void *)address, width, height, pitch);
}
