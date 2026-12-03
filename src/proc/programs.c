/*
 * programs.c - see programs.h.
 */
#include "proc/programs.h"
#include "boot/boot_info.h"
#include "mm/memory.h"
#include "lib/string.h"

bool program_find(const char *name, const void **image_out, size_t *size_out)
{
    const struct boot_info *boot = boot_info();
    for (size_t i = 0; i < boot->module_count; i++) {
        const struct boot_module *m = &boot->modules[i];
        if (strcmp(m->name, name) == 0) {
            *image_out = phys_to_virt(m->physical);
            *size_out = m->size;
            return true;
        }
    }
    return false;
}

size_t program_count(void)
{
    return boot_info()->module_count;
}

const char *program_name(size_t index)
{
    const struct boot_info *boot = boot_info();
    return index < boot->module_count ? boot->modules[index].name : NULL;
}
