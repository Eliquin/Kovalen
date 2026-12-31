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
 * MEMORY_SHM_SIZE only reads the size of an object the caller already
 * holds a handle to.
 */
#include "proc/syscall_memory.h"
#include "proc/process.h"
#include "proc/object.h"
#include "proc/shm.h"
#include "proc/uaccess.h"
#include "abi/memory.h"
#include "abi/syscall.h"
#include "fs/vfs.h"
#include "mm/memory.h"
#include "lib/errno.h"
#include "mm/compressed.h"
#include "lib/klog.h"

static void (*agent_map_hook)(struct process *p);

void memory_test_agent_map_hook(void (*hook)(struct process *p))
{
    __atomic_store_n(&agent_map_hook, hook, __ATOMIC_RELEASE);
}

/* For the test runner (src/test/ktest_knobs.c): switched off after every
 * test; true if it was still on. */
bool memory_test_agent_map_hook_disarm(void)
{
    return __atomic_exchange_n(&agent_map_hook, NULL, __ATOMIC_ACQ_REL) != NULL;
}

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
    /* Promised on touch: private anonymous memory only (abi/memory.h). */
    if ((flags & MEMORY_ON_TOUCH) && (shared || !(flags & MEMORY_ANONYMOUS)))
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
    /* An agent's program: the handle and the mapping in one step against
     * a revocation (process.h agent_map_lock; security/agents.c). */
    bool agent = !(flags & MEMORY_ANONYMOUS) && process_cred(p).agent != 0;
    if (!(flags & MEMORY_ANONYMOUS)) {
        if (request.offset & (PAGE_SIZE - 1))
            return -EINVAL;
        if (agent)
            mutex_lock(&p->agent_map_lock);
        int err = handle_get(&p->handles, handle_from_user((uint64_t)request.handle),
                             KOBJECT_FILE, 0, &object, &rights);
        if (err < 0) {
            if (agent)
                mutex_unlock(&p->agent_map_lock);
            return err == -EPERM ? -EACCES : err;
        }
        file = vfs_file_from_object(object);
        void (*hook)(struct process *) = __atomic_load_n(&agent_map_hook, __ATOMIC_ACQUIRE);
        if (agent && hook != NULL)
            hook(p);
    }
    uintptr_t address = 0;
    int err = process_map(p, &request, file, rights, &address);
    if (agent)
        mutex_unlock(&p->agent_map_lock);
    if (object != NULL)
        kobject_put(object);            /* the mapping holds its own */
    return err < 0 ? err : (int64_t)address;
}

/* The bytes a mapping of shared memory `handle` covers (whole pages). */
static int64_t memory_shm_size_op(struct process *p, uint64_t handle, uint64_t b, uint64_t c)
{
    if (b != 0 || c != 0)
        return -EINVAL;
    struct kobject *object;
    int err = handle_get(&p->handles, handle_from_user(handle), KOBJECT_SHM, 0, &object, NULL);
    if (err < 0)
        return err;
    int64_t bytes = (int64_t)(shm_from_object(object)->pages * PAGE_SIZE);
    kobject_put(object);
    return bytes;
}

int64_t sys_memory(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    struct process *p = process_current();
    /* The arguments abi/memory.h's table gives as 0 must be 0 (the ABI's
     * rule, docs/APPS-SDK.md "Reserved fields and unused arguments"):
     * room to give them a meaning later without old programs' leftovers
     * being read as one. Every library passes them as 0. */
    (void)d;                            /* past the table: ignored */
    switch (op) {
    case MEMORY_MAP:
        if (b != 0 || c != 0)
            return -EINVAL;
        return memory_map_op(p, a);
    case MEMORY_UNMAP:
        if (c != 0)
            return -EINVAL;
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
    case MEMORY_SHM_SIZE:
        return memory_shm_size_op(p, a, b, c);
    case MEMORY_POLICY:
        if (c != 0)
            return -EINVAL;
        if (a == MEMORY_POLICY_STRICT_GET)
            return b != 0 ? -EINVAL : (compressed_strict() ? 1 : 0);
        if (a == MEMORY_POLICY_STRICT_SET) {
            if (b > 1)
                return -EINVAL;
            struct cred who = process_cred(p);
            if (!cred_is_root(&who) || who.agent != 0)
                return -EPERM;
            if (compressed_strict() != (b == 1))
                klog(KLOG_INFO, "memory: strict promises turned %s by process %ld (%s), user %u",
                     b == 1 ? "on" : "off", (long)p->pid, p->name, (unsigned)who.uid);
            compressed_set_strict(b == 1);
            return 0;
        }
        return -EINVAL;
    default:
        return -EINVAL;
    }
}
