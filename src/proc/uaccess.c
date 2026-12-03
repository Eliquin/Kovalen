/*
 * uaccess.c - see uaccess.h.
 */
#include "proc/uaccess.h"
#include "arch/x86_64/user_mode.h"
#include "mm/vmm.h"
#include "lib/errno.h"

/* In user_entry.asm: the copies that may fault. */
long user_copy_raw(void *destination, const void *source, size_t count);
long user_strnlen_raw(const char *string, size_t max);

bool user_range_ok(uintptr_t address, size_t size)
{
    /* Written so that it can't overflow: address + size could wrap
     * around to a small number and look harmless. */
    return address < USER_SPACE_END && size <= USER_SPACE_END - address;
}

int copy_from_user(void *kernel_destination, const void *user_source, size_t size)
{
    if (!user_range_ok((uintptr_t)user_source, size))
        return -EFAULT;
    user_access_begin();
    long result = user_copy_raw(kernel_destination, user_source, size);
    user_access_end();
    return (int)result;
}

int copy_to_user(void *user_destination, const void *kernel_source, size_t size)
{
    if (!user_range_ok((uintptr_t)user_destination, size))
        return -EFAULT;
    user_access_begin();
    long result = user_copy_raw(user_destination, kernel_source, size);
    user_access_end();
    return (int)result;
}

long copy_string_from_user(char *kernel_destination, const char *user_source,
                           size_t capacity)
{
    if (capacity == 0)
        return -ENAMETOOLONG;
    uintptr_t address = (uintptr_t)user_source;
    if (address >= USER_SPACE_END)
        return -EFAULT;
    /* Don't let the length scan wander past the end of user space. */
    size_t max = capacity;
    if (max > USER_SPACE_END - address)
        max = USER_SPACE_END - address;

    user_access_begin();
    long length = user_strnlen_raw(user_source, max);
    long result = -EFAULT;
    if (length >= 0 && (size_t)length < max)        /* found the '\0' */
        result = user_copy_raw(kernel_destination, user_source, (size_t)length + 1);
    user_access_end();

    /* The string lives in USER memory: another thread of the same process
     * can change it between the length scan and the copy, so the copied
     * byte at [length] may no longer be '\0'. Terminate it ourselves - the
     * kernel must never trust a terminator it did not write. */
    if (result >= 0 && length >= 0 && (size_t)length < max)
        kernel_destination[length] = '\0';

    if (length < 0)
        return -EFAULT;
    if ((size_t)length == max)
        /* No '\0' found: either the string is too long, or it runs into
         * the end of user space (which makes it invalid). */
        return max < capacity ? -EFAULT : -ENAMETOOLONG;
    return result < 0 ? -EFAULT : length;
}
