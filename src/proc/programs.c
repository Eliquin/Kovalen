/*
 * programs.c - see programs.h.
 */
#include "proc/programs.h"
#include "boot/boot_info.h"
#include "mm/memory.h"
#include "lib/string.h"

/* Is module m in `folder`? (No folder at all counts as "bin".) */
static bool in_folder(const struct boot_module *m, const char *folder)
{
    if (m->folder[0] == '\0' || strcmp(m->folder, "boot") == 0)
        return strcmp(folder, BOOT_FOLDER_PROGRAMS) == 0;
    return strcmp(m->folder, folder) == 0;
}

/* The index-th module in `folder`, or NULL. */
static const struct boot_module *nth(const char *folder, size_t index)
{
    const struct boot_info *boot = boot_info();
    for (size_t i = 0; i < boot->module_count; i++) {
        const struct boot_module *m = &boot->modules[i];
        if (in_folder(m, folder) && index-- == 0)
            return m;
    }
    return NULL;
}

size_t boot_file_count(const char *folder)
{
    const struct boot_info *boot = boot_info();
    size_t count = 0;
    for (size_t i = 0; i < boot->module_count; i++)
        if (in_folder(&boot->modules[i], folder))
            count++;
    return count;
}

const char *boot_file_name(const char *folder, size_t index)
{
    const struct boot_module *m = nth(folder, index);
    return m != NULL ? m->name : NULL;
}

bool boot_file_find(const char *folder, const char *name, const void **data_out,
                    size_t *size_out)
{
    const struct boot_info *boot = boot_info();
    for (size_t i = 0; i < boot->module_count; i++) {
        const struct boot_module *m = &boot->modules[i];
        if (in_folder(m, folder) && strcmp(m->name, name) == 0) {
            *data_out = phys_to_virt(m->physical);
            *size_out = m->size;
            return true;
        }
    }
    return false;
}

size_t boot_module_total(void)
{
    return boot_info()->module_count;
}

const char *boot_module_folder(size_t index)
{
    const struct boot_info *boot = boot_info();
    if (index >= boot->module_count)
        return NULL;
    const struct boot_module *m = &boot->modules[index];
    return in_folder(m, BOOT_FOLDER_PROGRAMS) ? BOOT_FOLDER_PROGRAMS : m->folder;
}

const char *boot_module_name(size_t index)
{
    const struct boot_info *boot = boot_info();
    return index < boot->module_count ? boot->modules[index].name : NULL;
}

const void *boot_module_data(size_t index, size_t *size_out)
{
    const struct boot_info *boot = boot_info();
    *size_out = 0;
    if (index >= boot->module_count)
        return NULL;
    *size_out = boot->modules[index].size;
    return phys_to_virt(boot->modules[index].physical);
}

bool program_find(const char *name, const void **image_out, size_t *size_out)
{
    return boot_file_find(BOOT_FOLDER_PROGRAMS, name, image_out, size_out);
}

size_t program_count(void)
{
    return boot_file_count(BOOT_FOLDER_PROGRAMS);
}

const char *program_name(size_t index)
{
    return boot_file_name(BOOT_FOLDER_PROGRAMS, index);
}
