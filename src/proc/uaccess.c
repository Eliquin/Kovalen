/*
 * uaccess.c - see uaccess.h.
 */
#include "proc/uaccess.h"
#include "arch/x86_64/user_mode.h"
#include "mm/vmm.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "lib/elf_symbols.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "sched/preempt.h"

/* In user_entry.asm: the copies that may fault. */
long user_copy_raw(void *destination, const void *source, size_t count);
long user_touch_writable_raw(void *address);
long user_strnlen_raw(const char *string, size_t max);

/*
 * A copy that may sleep, called where sleeping is not allowed (see
 * uaccess.h): say so once per calling place, so the bug is found the
 * first time the code runs rather than when a page happens to be missing.
 */
#define WARNED_PLACES 16
static uintptr_t warned[WARNED_PLACES];

static void check_may_sleep(const char *what, uintptr_t caller)
{
    if (this_cpu_preempt_count() == 0 && interrupts_enabled())
        return;
    for (int i = 0; i < WARNED_PLACES; i++) {
        uintptr_t seen = __atomic_load_n(&warned[i], __ATOMIC_RELAXED);
        if (seen == caller)
            return;
        if (seen == 0 && __atomic_compare_exchange_n(&warned[i], &seen, caller, false,
                                                     __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            char name[96];
            elf_symbol_format(NULL, 0, caller, name, sizeof name);
            kprintf("uaccess: %s called with a spinlock held or interrupts off, "
                    "from %s: it fails for pages not yet in RAM\n", what, name);
            return;
        }
    }
}

bool user_range_ok(uintptr_t address, size_t size)
{
    /* Written so that it can't overflow: address + size could wrap
     * around to a small number and look harmless. */
    return address < USER_SPACE_END && size <= USER_SPACE_END - address;
}

/*
 * K93: memory a program made "no access" (MEMORY_NONE) stays mapped, only
 * without the user bit (mm/vmm.c) - so the kernel's own accesses would
 * still reach it, and a system call handed such an address would read or
 * write what the program itself can't. Any present page in the range
 * without VMM_USER refuses the copy (-EFAULT, as a program's own access
 * faults). Pages not mapped yet are left to the copy, which faults them
 * in as before. One lookup per page; the copies are mostly small.
 * (copy_from_user_atomic runs under spinlocks and is left as it was: the
 * futex word it reads is only compared, never handed back.)
 */
static bool range_has_no_access_page(uintptr_t address, size_t size)
{
    if (size == 0)
        return false;
    struct address_space *space = vmm_active_space();
    uintptr_t end = address + size;     /* user_range_ok: no wrap */
    for (uintptr_t page = address & ~(uintptr_t)(PAGE_SIZE - 1); page < end;
         page += PAGE_SIZE) {
        unsigned flags;
        if (vmm_query(space, page, NULL, &flags) && !(flags & VMM_USER))
            return true;
    }
    return false;
}

int copy_from_user_atomic(void *kernel_destination, const void *user_source, size_t size)
{
    if (!user_range_ok((uintptr_t)user_source, size))
        return -EFAULT;
    user_access_begin();
    long result = user_copy_raw(kernel_destination, user_source, size);
    user_access_end();
    return (int)result;
}

int copy_from_user_nosleep(void *kernel_destination, const void *user_source, size_t size)
{
    if (!user_range_ok((uintptr_t)user_source, size) ||
        range_has_no_access_page((uintptr_t)user_source, size))
        return -EFAULT;
    /* With preemption off, the fault handler refuses to sleep and fails
     * the copy instead (mm/fault.c), whatever lock the caller holds. */
    preempt_disable();
    user_access_begin();
    long result = user_copy_raw(kernel_destination, user_source, size);
    user_access_end();
    preempt_enable();
    return (int)result;
}

int user_fault_in_readable(const void *user_source, size_t size)
{
    uintptr_t address = (uintptr_t)user_source;
    if (!user_range_ok(address, size))
        return -EFAULT;
    if (size == 0)
        return 0;
    uintptr_t end = address + size;     /* user_range_ok: no wrap */
    /* One byte of each page: the first one's own byte, then each next
     * page's first. copy_from_user faults it in (or refuses a no-access
     * page, K93). */
    for (uintptr_t at = address; at < end;
         at = (at & ~(uintptr_t)(PAGE_SIZE - 1)) + PAGE_SIZE) {
        uint8_t byte;
        if (copy_from_user(&byte, (const void *)at, 1) < 0)
            return -EFAULT;
    }
    return 0;
}

int user_fault_in_writable(void *user_destination, size_t size)
{
    check_may_sleep("user_fault_in_writable", (uintptr_t)__builtin_return_address(0));
    uintptr_t address = (uintptr_t)user_destination;
    if (!user_range_ok(address, size) || range_has_no_access_page(address, size))
        return -EFAULT;
    uintptr_t end = address + size;     /* user_range_ok: no wrap */
    for (uintptr_t at = address; at < end;
         at = (at & ~(uintptr_t)(PAGE_SIZE - 1)) + PAGE_SIZE) {
        user_access_begin();
        long result = user_touch_writable_raw((void *)at);
        user_access_end();
        if (result < 0)
            return -EFAULT;
    }
    return 0;
}

int copy_from_user(void *kernel_destination, const void *user_source, size_t size)
{
    check_may_sleep("copy_from_user", (uintptr_t)__builtin_return_address(0));
    if (!user_range_ok((uintptr_t)user_source, size) ||
        range_has_no_access_page((uintptr_t)user_source, size))
        return -EFAULT;
    user_access_begin();
    long result = user_copy_raw(kernel_destination, user_source, size);
    user_access_end();
    return (int)result;
}

int copy_to_user(void *user_destination, const void *kernel_source, size_t size)
{
    check_may_sleep("copy_to_user", (uintptr_t)__builtin_return_address(0));
    if (!user_range_ok((uintptr_t)user_destination, size) ||
        range_has_no_access_page((uintptr_t)user_destination, size))
        return -EFAULT;
    user_access_begin();
    long result = user_copy_raw(user_destination, kernel_source, size);
    user_access_end();
    return (int)result;
}

long copy_string_from_user(char *kernel_destination, const char *user_source,
                           size_t capacity)
{
    check_may_sleep("copy_string_from_user", (uintptr_t)__builtin_return_address(0));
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
    user_access_end();
    /* K93 for strings too (audit 2): what the scan went over must all be
     * memory the program may read itself. Checked after the scan, which
     * is the only way to know the length; nothing of a no-access page is
     * copied or reported (the answer is -EFAULT whatever it held). */
    if (length >= 0 &&
        range_has_no_access_page(address, (size_t)length < max ? (size_t)length + 1 : max))
        return -EFAULT;
    long result = -EFAULT;
    if (length >= 0 && (size_t)length < max) {      /* found the '\0' */
        user_access_begin();
        result = user_copy_raw(kernel_destination, user_source, (size_t)length + 1);
        user_access_end();
    }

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

long copy_text_from_user(char *kernel_destination, const char *user_source, size_t size)
{
    check_may_sleep("copy_text_from_user", (uintptr_t)__builtin_return_address(0));
    if (size == 0)
        return 0;
    uintptr_t address = (uintptr_t)user_source;
    if (address >= USER_SPACE_END || size > USER_SPACE_END - address)
        return -EFAULT;
    user_access_begin();
    long length = user_strnlen_raw(user_source, size);
    user_access_end();
    if (length < 0)
        return -EFAULT;
    /* Up to and with the '\0', or `size` bytes without one: only what the
     * scan went over is checked and copied (K93 as for strings). */
    size_t take = (size_t)length < size ? (size_t)length + 1 : size;
    if (range_has_no_access_page(address, take))
        return -EFAULT;
    user_access_begin();
    long copied = user_copy_raw(kernel_destination, user_source, take);
    user_access_end();
    if (copied < 0)
        return -EFAULT;
    /* Another thread may have changed the bytes since the scan: the
     * length is the scan's, and the caller reads only that many. */
    return (size_t)length < size ? length : (long)size;
}
