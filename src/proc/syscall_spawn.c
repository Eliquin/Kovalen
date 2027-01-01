/*
 * syscall_spawn.c - SYS_SPAWN: a program starts another. The program name
 * and every argument are copied into the kernel before anything is
 * checked or used (syscall.c's rules); the child runs as its parent does,
 * in its parent's working directory, with its parent's standard-handle
 * redirections (abi/pipe.h) unless PIPE_SPAWN chose others.
 */
#include "proc/syscall_spawn.h"
#include "proc/process.h"
#include "proc/uaccess.h"
#include "abi/syscall.h"
#include "mm/memory.h"
#include "mm/pmm.h"
#include "lib/errno.h"
#include "lib/panic.h"
#include "lib/string.h"
#include "lib/kprintf.h"
#include "security/security.h"

int64_t spawn_from_user(uint64_t program, uint64_t argv, uint64_t argc,
                        const struct spawn_std *std)
{
    return spawn_from_user_with(program, argv, argc, std, NULL, NULL, 0, NULL, NULL, NULL,
                                NULL, NULL);
}

static int64_t spawn_core(uint64_t program, uint64_t argv, uint64_t argc,
                          const struct spawn_std *std, const char *cwd_in,
                          const struct cred *cred, unsigned flags,
                          const struct spawn_env *env, struct rgroup *group, uint32_t agent,
                          const struct spawn_log *log, const struct spawn_signals *signals,
                          struct process **held);

int64_t spawn_from_user_with(uint64_t program, uint64_t argv, uint64_t argc,
                             const struct spawn_std *std, const char *cwd_in,
                             const struct cred *cred, unsigned flags,
                             const struct spawn_env *env, struct rgroup *group,
                             const struct spawn_log *log, const struct spawn_signals *signals,
                             struct process **held)
{
    return spawn_core(program, argv, argc, std, cwd_in, cred, flags, env, group, AGENT_INHERIT,
                      log, signals, held);
}

int64_t spawn_from_user_agent(uint64_t program, uint64_t argv, uint64_t argc, const char *cwd,
                              const struct cred *cred, unsigned flags, uint32_t agent,
                              struct process **held)
{
    return spawn_core(program, argv, argc, NULL, cwd, cred, flags, NULL, NULL, agent, NULL,
                      NULL, held);
}

static int64_t spawn_core(uint64_t program, uint64_t argv, uint64_t argc,
                          const struct spawn_std *std, const char *cwd_in,
                          const struct cred *cred, unsigned flags,
                          const struct spawn_env *env, struct rgroup *group, uint32_t agent,
                          const struct spawn_log *log, const struct spawn_signals *signals,
                          struct process **held)
{
    if (argc > SPAWN_MAX_ARGS)
        return -E2BIG;

    char name[FILE_PATH_MAX];
    long length = copy_string_from_user(name, (const char *)program, sizeof name);
    if (length < 0)
        return length == -ENAMETOOLONG ? -ENOENT : length;

    /* Copy the argument pointers, then each string, into one kernel
     * buffer (strings) plus a pointer array. */
    uint64_t user_pointers[SPAWN_MAX_ARGS];
    if (argc > 0 && copy_from_user(user_pointers, (const void *)argv,
                                   argc * sizeof(uint64_t)) < 0)
        return -EFAULT;
    /* All strings fit in one page (checked at compile time). Take it
     * straight from the page allocator and use it through the direct map:
     * a 4 KiB kmalloc is a "large" block, which would map it (plus a guard
     * page) into the heap area and unmap it again, TLB flush included. */
    STATIC_ASSERT(SPAWN_MAX_ARG_BYTES <= PAGE_SIZE, "spawn arguments must fit in a page");
    phys_addr_t strings_page = pmm_alloc_page();
    if (strings_page == PHYS_NULL)
        return -ENOMEM;
    char *strings = phys_to_virt(strings_page);
    const char *pointers[SPAWN_MAX_ARGS];
    size_t used = 0;
    int64_t result = 0;
    for (size_t i = 0; i < argc && result == 0; i++) {
        long n = copy_string_from_user(strings + used, (const char *)user_pointers[i],
                                       SPAWN_MAX_ARG_BYTES - used);
        if (n < 0)
            result = n == -ENAMETOOLONG ? -E2BIG : n;
        else {
            pointers[i] = strings + used;
            used += (size_t)n + 1;
        }
    }

    if (result == 0) {
        struct process *child;
        struct process *me = process_current();
        char cwd[FILE_PATH_MAX];
        if (cwd_in != NULL)
            strlcpy(cwd, cwd_in, sizeof cwd);
        else
            process_get_cwd(me, cwd);
        result = process_spawn_signals(name, pointers, argc, me, cwd, flags, cred, std, env,
                                       group, agent, signals, &child);
        if (result == 0 && log != NULL) {
            /* The path it was started from and the kernel's copies of
             * its arguments: what runs, whatever the caller's memory
             * says by now (the log cleans control characters, and leaves
             * a secret argument out - `wifi connect NAME PASSWORD`'s:
             * security_argument_is_secret, review r3 finding 1). */
            char header[96];
            ksnprintf(header, sizeof header, "started as %.31s (process %ld), %u argument(s)",
                      log->subject, (long)child->pid, argc > 1 ? (unsigned)(argc - 1) : 0u);
            security_log_command(log->kind, log->uid, log->pid, log->subject, header, "run as",
                                 NULL, child->path, argc > 1 ? pointers + 1 : NULL,
                                 argc > 1 ? argc - 1 : 0);
        }
        if (result == 0) {
            result = child->pid;     /* the reference lives in our child list */
            if (held != NULL)
                *held = child;       /* SPAWN_HOLD: and one more, the caller's */
        }
    }
    pmm_free_page(strings_page);
    return result;
}

int64_t sys_spawn(uint64_t program, uint64_t argv, uint64_t argc, uint64_t a4, uint64_t a5)
{
    (void)a4; (void)a5;
    return spawn_from_user(program, argv, argc, NULL);
}
