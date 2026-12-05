/*
 * boot_info.c - ask Limine for information, and copy its answers.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "limine.h"
#include "boot/boot_info.h"
#include "lib/string.h"
#include "lib/kprintf.h"
#include "mm/pmm.h"           /* PMM_PHYS_LIMIT */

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

/* Markers so Limine knows exactly where the requests begin and end. */
__attribute__((used, section(".limine_requests_start")))
static volatile LIMINE_REQUESTS_START_MARKER;

__attribute__((used, section(".limine_requests_end")))
static volatile LIMINE_REQUESTS_END_MARKER;

/* ========================================================================= */

static struct boot_info info;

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

const char *boot_info_collect(void)
{
    if (!LIMINE_BASE_REVISION_SUPPORTED)
        return "Limine base revision 3 is not supported by this bootloader";

    /* --- essentials: without these we cannot run at all --- */
    if (hhdm_request.response == NULL)
        return "the bootloader did not provide the higher-half direct map";
    info.hhdm_offset = hhdm_request.response->offset;

    if (kernel_address_request.response == NULL)
        return "the bootloader did not report the kernel's load address";
    info.kernel_physical_base = kernel_address_request.response->physical_base;
    info.kernel_virtual_base = kernel_address_request.response->virtual_base;

    if (memmap_request.response == NULL)
        return "the bootloader did not provide a memory map";
    struct limine_memmap_response *map = memmap_request.response;
    for (uint64_t i = 0; i < map->entry_count; i++) {
        if (info.memory_count == BOOT_MAX_MEMORY_REGIONS) {
            info.memory_dropped++;
            continue;
        }
        struct boot_memory_region *r = &info.memory[info.memory_count++];
        r->base = map->entries[i]->base;
        r->length = map->entries[i]->length;
        r->type = convert_type(map->entries[i]->type);
    }

    /*
     * --- optional: the screen. Only 32-bit pixels laid out 0x00RRGGBB are
     * usable (everything that draws - the console, the display calls,
     * the programs - writes them directly). Anything else is refused WITH
     * the reason, so the log can say why there is no picture.
     */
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
        } else if (fb->width == 0 || fb->height == 0 || fb->width > UINT64_MAX / 4 ||
                   fb->pitch < fb->width * 4 || fb->pitch > UINT64_MAX / fb->height ||
                   (uint64_t)fb->address < info.hhdm_offset ||
                   fb->pitch * fb->height > PMM_PHYS_LIMIT ||
                   (uint64_t)fb->address - info.hhdm_offset >
                       PMM_PHYS_LIMIT - fb->pitch * fb->height) {
            /* Checked without overflowing: width*4 and pitch*height must
             * fit, and the whole screen must lie in addressable memory. */
            ksnprintf(info.framebuffer_problem, sizeof info.framebuffer_problem,
                      "the graphics mode's size is impossible (%lux%lu, %lu bytes per row)",
                      fb->width, fb->height, fb->pitch);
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
        info.kernel_file_physical = (uint64_t)file->address - info.hhdm_offset;
        info.kernel_file_size = file->size;
    }

    /* --- optional: modules (user programs) --- */
    if (module_request.response != NULL) {
        struct limine_module_response *mods = module_request.response;
        for (uint64_t i = 0; i < mods->module_count; i++) {
            struct limine_file *file = mods->modules[i];
            if (info.module_count == BOOT_MAX_MODULES || file->path == NULL) {
                info.modules_dropped++;
                continue;
            }
            /* Split "/boot/res/defaults/desktop.conf" into the name
             * "desktop.conf" and the folder below /boot, "res/defaults"
             * (bootfs shows deeper folders as subdirectories). A path
             * outside /boot keeps everything before the name. */
            const char *path = file->path;
            if (strncmp(path, "/boot/", 6) == 0)
                path += 6;
            else if (path[0] == '/')
                path++;
            const char *name = path;
            for (const char *c = path; *c; c++)
                if (*c == '/')
                    name = c + 1;
            struct boot_module *m = &info.modules[info.module_count];
            size_t folder_length = name > path ? (size_t)(name - 1 - path) : 0;
            if (folder_length >= sizeof m->folder || strlen(name) >= sizeof m->name) {
                info.modules_dropped++;         /* never cut a name short */
                continue;
            }
            info.module_count++;
            strlcpy(m->name, name, sizeof m->name);
            memcpy(m->folder, path, folder_length);
            m->folder[folder_length] = '\0';
            m->physical = (uint64_t)file->address - info.hhdm_offset;
            m->size = file->size;
        }
    }

    /* ACPI. With base revision 3 Limine gives a physical address; older
     * revisions gave a direct-map pointer. Accept either. */
    if (rsdp_request.response != NULL) {
        uint64_t address = (uint64_t)rsdp_request.response->address;
        info.acpi_rsdp_physical = address >= info.hhdm_offset ? address - info.hhdm_offset
                                                              : address;
    }

    /* SMBIOS: physical addresses as for the RSDP (either form accepted). */
    if (smbios_request.response != NULL) {
        uint64_t e32 = (uint64_t)smbios_request.response->entry_32;
        uint64_t e64 = (uint64_t)smbios_request.response->entry_64;
        if (e32 != 0)
            info.smbios_entry32_physical = e32 >= info.hhdm_offset ? e32 - info.hhdm_offset : e32;
        if (e64 != 0)
            info.smbios_entry64_physical = e64 >= info.hhdm_offset ? e64 - info.hhdm_offset : e64;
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

/*
 * Options switch protections OFF ("nvme=rw" lets the kernel write to the
 * SSD), so a command line too long for our copy must not be cut in the
 * middle of a word: "nvme=rwx" cut after seven characters would read as
 * "nvme=rw". The cut word is dropped instead - an option lost is the safe
 * direction.
 */
size_t boot_cmdline_copy(char *out, size_t size, const char *in)
{
    if (size == 0)
        return 0;
    size_t length = strlcpy(out, in, size);
    if (length < size)
        return length;                      /* it all fitted */
    size_t kept = size - 1;
    if (in[kept] != ' ') {                  /* the cut is inside a word */
        while (kept > 0 && out[kept - 1] != ' ')
            kept--;
    }
    out[kept] = '\0';
    return kept;
}

bool boot_cmdline_contains(const char *cmdline, const char *word)
{
    const char *p = cmdline;
    size_t word_len = strlen(word);

    while (*p) {
        while (*p == ' ')
            p++;
        const char *start = p;
        while (*p && *p != ' ')
            p++;
        if ((size_t)(p - start) == word_len && word_len > 0 &&
            strncmp(start, word, word_len) == 0)
            return true;
    }
    return false;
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

void boot_info_set_screen_problem(const char *problem)
{
    info.framebuffer_present = false;
    strlcpy(info.framebuffer_problem, problem, sizeof info.framebuffer_problem);
}
