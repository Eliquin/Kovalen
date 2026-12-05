/*
 * syscall_memory.c - SYS_MEMORY (78): mapping files and memory, changing
 * protection, syncing and advice (the contract is abi/memory.h).
 *
 * This file is the system call's front door: it copies the request in,
 * checks every argument as if the caller were hostile, looks the file
 * handle up with the rights it needs, and hands a clean request to
 * proc/process_memory.c, which owns the regions. Permissions: a program
 * can only ever change its OWN memory, and can only map a file through a
 * handle it holds - with no more rights than the handle (and the open
 * file) give: read to map at all, write for a writable shared mapping.
 */
#include "proc/syscall_memory.h"
#include "proc/process.h"
#include "proc/object.h"
#include "proc/uaccess.h"
#include "abi/memory.h"
#include "abi/syscall.h"
#include "fs/vfs.h"
#include "mm/memory.h"
#include "lib/errno.h"

static int64_t memory_map_op(struct process *p, uint64_t user_request)
{
    struct memory_map_request request;
    if (copy_from_user(&request, (const void *)user_request, sizeof request) < 0)
        return -EFAULT;
    uint32_t flags = request.flags;
    bool shared = (flags & MEMORY_SHARED) != 0, private = (flags & MEMORY_PRIVATE) != 0;
    if ((flags & ~MEMORY_MAP_FLAGS) || shared == private ||
        ((flags & MEMORY_FIXED) && (flags & MEMORY_FIXED_NOREPLACE)))
        return -EINVAL;
    if (request.protection & ~MEMORY_PROT_ALL)
        return -EINVAL;
    if (request.length == 0 || request.length > MEMORY_MAP_MAX_BYTES)
        return -EINVAL;
    if ((flags & (MEMORY_FIXED | MEMORY_FIXED_NOREPLACE)) &&
        (request.address & (PAGE_SIZE - 1)))
        return -EINVAL;

    struct vfs_file *file = NULL;
    uint32_t rights = 0;
    struct kobject *object = NULL;
    if (!(flags & MEMORY_ANONYMOUS)) {
        if (request.offset & (PAGE_SIZE - 1))
            return -EINVAL;
        int err = handle_get(&p->handles, handle_from_user((uint64_t)request.handle),
                             KOBJECT_FILE, 0, &object, &rights);
        if (err < 0)
            return err == -EPERM ? -EACCES : err;
        file = vfs_file_from_object(object);
    }
    uintptr_t address = 0;
    int err = process_map(p, &request, file, rights, &address);
    if (object != NULL)
        kobject_put(object);            /* the mapping holds its own */
    return err < 0 ? err : (int64_t)address;
}

int64_t sys_memory(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    (void)d;
    struct process *p = process_current();
    switch (op) {
    case MEMORY_MAP:
        return memory_map_op(p, a);
    case MEMORY_UNMAP:
        return process_unmap_range(p, (uintptr_t)a, (size_t)b);
    case MEMORY_PROTECT:
        if (c > UINT32_MAX)
            return -EINVAL;
        return process_protect(p, (uintptr_t)a, (size_t)b, (uint32_t)c);
    case MEMORY_SYNC:
        if (c & ~(uint64_t)MEMORY_SYNC_FLAGS)
            return -EINVAL;
        return process_sync(p, (uintptr_t)a, (size_t)b);
    case MEMORY_ADVISE:
        switch (c) {
        case MEMORY_ADVICE_NORMAL:
        case MEMORY_ADVICE_RANDOM:
        case MEMORY_ADVICE_SEQUENTIAL:
        case MEMORY_ADVICE_WILL_NEED:
            return process_check_range(p, (uintptr_t)a, (size_t)b);
        case MEMORY_ADVICE_DONT_NEED:
            return process_advise_dont_need(p, (uintptr_t)a, (size_t)b);
        default:
            return -EINVAL;
        }
    default:
        return -EINVAL;
    }
}
