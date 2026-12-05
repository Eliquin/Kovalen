/*
 * process.c - creating, running, ending and cleaning up processes.
 * Read process.h first.
 *
 * LOCKING
 * `process_lock` protects the relationships between processes: the list
 * of all processes, parents and children, states and exit codes, and the
 * reference counts. Each process's memory has its own mutex (see
 * process_memory.c); its handle table has its own lock.
 */
#include "proc/process.h"
#include "proc/terminal.h"
#include "proc/uaccess.h"
#include "lib/klog.h"
#include "lib/elf_symbols.h"
#include "arch/x86_64/probe.h"
#include "fs/vfs.h"
#include "drivers/timer.h"
#include "proc/elf.h"
#include "proc/programs.h"
#include "proc/shm.h"
#include "sched/thread.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/user_mode.h"
#include "mm/vmm.h"
#include "mm/kheap.h"
#include "mm/memory.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/panic.h"
#include "lib/kprintf.h"
#include "lib/random.h"
#include "security/security.h"     /* S3/S4 hooks: exec policy, protection */

#define PROCESS_MAGIC 0x50524f4345535321ull     /* "PROCESS!" */

static struct spinlock process_lock = SPINLOCK_INIT("processes");
static struct list_node all_processes = LIST_INIT(all_processes);
static size_t           total_processes;     /* entries in all_processes */
static int64_t next_pid = 1;

/* The program that owns the keyboard (see process_set_foreground). */
static int64_t foreground_pid;
static struct wait_queue foreground_waiters =
    WAIT_QUEUE_INIT(foreground_waiters, "console foreground");

static void check_process(const struct process *p)
{
    if (p->magic != PROCESS_MAGIC)
        panic("process descriptor %p is corrupted", (const void *)p);
}

int64_t process_pid(const struct process *p)
{
    return p->pid;
}

struct process *process_current(void)
{
    struct thread *t = thread_current();
    return t ? t->process : NULL;
}

struct address_space *process_address_space(struct process *p)
{
    return p->space;
}

/* ------------------------------------------------------------ lifetime -- */

/* Drop a reference, process_lock held. Returns true if it was the last
 * one: the caller must then call free_process() after unlocking. */
/* A finished process whose exit code was collected is gone as far as
 * anyone can tell - even if its thread is still finishing its last steps
 * and holds the final reference for a moment longer. */
static bool visible(const struct process *p)
{
    return !(p->state == PROCESS_ZOMBIE && p->handle_released);
}

static bool put_locked(struct process *p)
{
    KASSERT(p->references > 0);
    if (--p->references > 0)
        return false;
    if (list_node_linked(&p->all_node)) {
        list_remove(&p->all_node);
        total_processes--;
    }
    return true;
}

/*
 * Free the descriptor. By now the process has exited (memory, handles and
 * address space are already gone) or never started. Must be safe with
 * interrupts off: the scheduler calls it (see process_thread_released).
 */
static void free_process(struct process *p)
{
    KASSERT(p->space == NULL);
    if (p->thread != NULL)
        thread_detach(p->thread);
    if (p->terminal != NULL)
        terminal_put(p->terminal);
    security_unprotect(p);      /* S4: no stale "protected" pointer */
    p->magic = 0;
    kfree(p);
}

void process_put(struct process *p)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    bool last = put_locked(p);
    spin_unlock_irqrestore(&process_lock, flags);
    if (last)
        free_process(p);
}

void process_thread_acquired(struct process *p)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    p->references++;
    spin_unlock_irqrestore(&process_lock, flags);
}

void process_thread_released(struct process *p)
{
    process_put(p);
}

/* ------------------------------------------------------------- starting -- */

/* Build a new, empty process (not yet visible to anyone). */
static struct process *process_allocate(const char *name)
{
    struct process *p = kzalloc(sizeof *p);
    if (p == NULL)
        return NULL;
    p->space = vmm_space_create();
    if (p->space == NULL) {
        kfree(p);
        return NULL;
    }
    p->magic = PROCESS_MAGIC;
    strlcpy(p->name, name, sizeof p->name);
    strlcpy(p->cwd, "/", sizeof p->cwd);
    mutex_init(&p->memory_lock, "process memory");
    list_init(&p->regions);
    handle_table_init(&p->handles);
    list_init(&p->children);
    list_node_init(&p->sibling_node);
    list_node_init(&p->all_node);
    wait_queue_init(&p->exit_waiters, "process exit");
    p->state = PROCESS_ALIVE;
    p->references = 1;              /* the creator's */
    return p;
}

/* Undo process_allocate + whatever was mapped (spawn failed half-way). */
static void process_discard(struct process *p)
{
    security_unprotect(p);              /* S4: if SPAWN_PROTECTED marked it */
    process_free_all_memory(p);
    vmm_space_destroy(p->space);
    p->space = NULL;
    free_process(p);
}

/*
 * Put the arguments on the new program's stack:
 *
 *   p->stack_top    -> +---------------------------+
 *                      | "hello\0" "world\0" ...   |  the strings
 *                      +---------------------------+
 *                      | argv[0] argv[1] ... NULL  |  pointers to them
 *   initial rsp     -> +---------------------------+  (16-byte aligned)
 *
 * main() receives argc and argv in registers (rdi, rsi).
 */
static int push_arguments(struct process *p, const char *const *argv, size_t argc)
{
    if (argc > SPAWN_MAX_ARGS)
        return -E2BIG;
    size_t strings_size = 0;
    for (size_t i = 0; i < argc; i++)
        strings_size += strlen(argv[i]) + 1;
    if (strings_size > SPAWN_MAX_ARG_BYTES)
        return -E2BIG;

    uint64_t strings = ALIGN_DOWN(p->stack_top - strings_size, 8);
    uint64_t pointers = strings - (argc + 1) * sizeof(uint64_t);
    uint64_t rsp = ALIGN_DOWN(pointers, 16);
    if (pointers - rsp < 8)
        rsp -= 16;          /* keep a gap: nothing below argv is live data */

    uint64_t string_address = strings;
    for (size_t i = 0; i < argc; i++) {
        size_t length = strlen(argv[i]) + 1;
        int err = process_write_memory(p, string_address, argv[i], length);
        if (err == 0)
            err = process_write_memory(p, pointers + i * 8, &string_address, 8);
        if (err < 0)
            return err;
        string_address += length;
    }
    uint64_t null_pointer = 0;
    int err = process_write_memory(p, pointers + argc * 8, &null_pointer, 8);
    if (err < 0)
        return err;

    p->start_stack = rsp;
    p->start_argc = argc;
    p->start_argv = pointers;
    return 0;
}

/* The first code the new process's thread runs (still in the kernel). */
static int process_thread_main(void *argument)
{
    struct process *p = argument;
    /* Killed before it even started? Then don't. */
    process_return_to_user_check();
    user_enter(p->start_entry, p->start_stack, p->start_argc, p->start_argv);
}

/*
 * The command line a task manager shows: the arguments joined by spaces,
 * an argument with a space in it (or an empty one) in double quotes, so
 * `notepad "my notes.txt"` reads back the way it was meant. False if it
 * had to be cut to fit (`out` is always '\0'-terminated). Called before
 * the program runs: argv is the kernel's own copy (sys_spawn copied it).
 */
static bool join_command_line(const char *const *argv, size_t argc, char *out, size_t size)
{
    size_t used = 0;
    out[0] = '\0';
    for (size_t i = 0; i < argc; i++) {
        bool quote = argv[i][0] == '\0' || strchr(argv[i], ' ') != NULL;
        size_t need = strlen(argv[i]) + (quote ? 2 : 0) + (i > 0 ? 1 : 0);
        if (used + need + 1 > size)
            return false;               /* the last whole argument stays */
        used += (size_t)ksnprintf(out + used, size - used, "%s%s%s%s", i > 0 ? " " : "",
                                  quote ? "\"" : "", argv[i], quote ? "\"" : "");
    }
    return true;
}

int process_spawn(const char *program, const char *const *argv, size_t argc,
                  struct process *parent, struct process **out)
{
    return process_spawn_in(program, argv, argc, parent, parent ? parent->cwd : "/", out);
}

int process_spawn_in(const char *program, const char *const *argv, size_t argc,
                     struct process *parent, const char *cwd, struct process **out)
{
    return process_spawn_flags(program, argv, argc, parent, cwd, 0, out);
}

int process_spawn_flags(const char *program, const char *const *argv, size_t argc,
                        struct process *parent, const char *cwd, unsigned flags_in,
                        struct process **out)
{
    return process_spawn_as(program, argv, argc, parent, cwd, flags_in, NULL, out);
}

struct cred process_cred(const struct process *p)
{
    return p->cred;                     /* set before it runs, never changed */
}

int process_spawn_as(const char *program, const char *const *argv, size_t argc,
                     struct process *parent, const char *cwd, unsigned flags_in,
                     const struct cred *cred_in, struct process **out)
{
    struct cred cred = cred_in != NULL ? *cred_in : cred_current();
    if ((flags_in & ~(SPAWN_FOREGROUND | SPAWN_PROTECTED)) != 0)
        return -EINVAL;
    /* "hello" means /bin/hello (the boot modules); anything with a '/'
     * must be a full path, e.g. /disk/tools/hello. */
    char path[FILE_PATH_MAX];
    if (strchr(program, '/') == NULL) {
        if (program[0] == '\0' || strlen(program) + 6 > sizeof path)
            return -ENOENT;
        strlcpy(path, "/bin/", sizeof path);
        strlcpy(path + 5, program, sizeof path - 5);
    } else if (vfs_join(cwd, program, path) < 0) {
        return -ENOENT;
    }
    /* Running a file needs r and x for the one who will run it. */
    struct file_info info;
    int err = vfs_stat(path, &info);
    if (err == 0 && info.type == FILE_TYPE_FILE)
        err = cred_check(&cred, &info, ACCESS_READ | ACCESS_EXEC);
    if (err < 0)
        return err;
    void *image;
    size_t image_size;
    /* S3: only from a trusted place (security/policy.c), read from the
     * same open file the check looked at. */
    err = exec_policy_load(path, PROGRAM_FILE_MAX, &image, &image_size);
    if (err < 0)
        return err == -EISDIR || err == -EFBIG ? -ENOEXEC : err;

    /* The process is called by the last part of the path. */
    const char *name = strrchr(path, '/') + 1;
    struct process *p = process_allocate(name);
    if (p == NULL) {
        kfree(image);
        return -ENOMEM;
    }

    strlcpy(p->cwd, cwd, sizeof p->cwd);
    strlcpy(p->path, path, sizeof p->path);
    p->command_line_cut = !join_command_line(argv, argc, p->command_line,
                                             sizeof p->command_line);
    p->cred = cred;
    /* Its console: its parent's, or the starting kernel thread's (a
     * terminal window's shell). Only the parent itself spawns its
     * children, so parent->terminal can't change under us. */
    p->terminal = parent != NULL ? parent->terminal : thread_current()->terminal;
    if (p->terminal != NULL)
        terminal_get(p->terminal);
    /* `path` is normalised, so "/bin/../disk/x" can't pass for /bin. */
    p->system_program = strncmp(path, "/bin/", 5) == 0;
    /* ASLR (process.h): where its stack and its mapped memory go. */
    uint64_t random[2];
    random_bytes(random, sizeof random);
    p->stack_top = USER_STACK_TOP - (random[0] % ASLR_STACK_PAGES) * PAGE_SIZE;
    p->map_base = USER_MAP_START + (random[1] % ASLR_MAP_PAGES) * PAGE_SIZE;
    err = elf_load(p, image, image_size, &p->start_entry);
    kfree(image);                       /* elf_load copied what it needs */
    if (err == 0)
        err = process_map_fixed(p, p->stack_top - USER_STACK_PAGES * PAGE_SIZE,
                                USER_STACK_PAGES, VMM_WRITE, REGION_STACK);
    if (err == 0)
        err = push_arguments(p, argv, argc);
    if (err == 0 && (flags_in & SPAWN_PROTECTED))
        err = security_protect(p);      /* S4: before its first instruction */
    if (err < 0) {
        process_discard(p);
        return err;
    }

    /* Make it known, then start its thread. Interrupts stay off from
     * here until p->thread is set, so the new thread can't run (or be
     * killed) before that. */
    uint64_t flags = spin_lock_irqsave(&process_lock);
    if (parent != NULL && parent->state != PROCESS_ALIVE) {
        spin_unlock_irqrestore(&process_lock, flags);
        process_discard(p);
        return -ESRCH;
    }
    if (total_processes >= PROCESS_MAX_TOTAL ||
        (parent != NULL && parent->child_count >= PROCESS_MAX_CHILDREN)) {
        spin_unlock_irqrestore(&process_lock, flags);
        process_discard(p);
        return -EAGAIN;
    }
    /* Pids are handed out and the process appended to all_processes in
     * the same critical section, so that list is always sorted by pid -
     * process_list() relies on it. */
    p->pid = next_pid++;
    p->start_ms = timer_uptime_ms();
    p->parent = parent;
    if (parent != NULL) {
        list_push_back(&parent->children, &p->sibling_node);
        parent->child_count++;
    }
    list_push_back(&all_processes, &p->all_node);
    total_processes++;
    /* SPAWN_FOREGROUND: it is the foreground BEFORE its first instruction.
     * Setting it after the spawn would be a race: a program that opens
     * the screen at once (the desktop) could ask before it was allowed,
     * and be refused. */
    int64_t old_foreground = foreground_pid;
    if (flags_in & SPAWN_FOREGROUND) {
        foreground_pid = p->pid;
        wait_queue_wake_all(&foreground_waiters);
    }
    spin_unlock(&process_lock);         /* interrupts remain off */

    struct thread *t = thread_create_for_process(name, process_thread_main, p, p);
    if (t == NULL) {
        spin_lock(&process_lock);
        if (flags_in & SPAWN_FOREGROUND)
            foreground_pid = old_foreground;
        list_remove(&p->sibling_node);
        if (parent != NULL)
            parent->child_count--;
        list_remove(&p->all_node);
        total_processes--;
        spin_unlock_irqrestore(&process_lock, flags);
        process_discard(p);
        return -ENOMEM;
    }
    p->thread = t;
    irq_restore(flags);

    *out = p;
    return 0;
}

/* ------------------------------------------------------------- waiting -- */

int process_wait(struct process *p, int *exit_code, bool interruptible, uint64_t deadline)
{
    check_process(p);
    uint64_t flags = spin_lock_irqsave(&process_lock);
    int result = 0;
    while (p->state != PROCESS_ZOMBIE) {
        if (deadline != WAIT_FOREVER && timer_ticks() >= deadline) {
            result = -ETIMEDOUT;
            break;
        }
        result = interruptible
            ? wait_queue_wait_interruptible(&p->exit_waiters, &process_lock, deadline)
            : wait_queue_wait(&p->exit_waiters, &process_lock, deadline);
        if (result == -EINTR)
            break;
        result = 0;             /* woken or timed out: look again */
    }
    if (result == 0 && exit_code != NULL)
        *exit_code = p->exit_code;
    spin_unlock_irqrestore(&process_lock, flags);
    return result;
}

void process_release(struct process *p)
{
    check_process(p);
    uint64_t flags = spin_lock_irqsave(&process_lock);
    if (p->handle_released)
        panic("process %ld: creator's handle released twice", p->pid);
    p->handle_released = true;
    if (list_node_linked(&p->sibling_node)) {
        list_remove(&p->sibling_node);  /* no longer the parent's child */
        if (p->parent != NULL)
            p->parent->child_count--;
    }
    p->parent = NULL;
    bool last = put_locked(p);
    spin_unlock_irqrestore(&process_lock, flags);
    if (last)
        free_process(p);
}

struct process *process_find(int64_t pid)
{
    struct process *found = NULL;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    list_for_each(node, &all_processes) {
        struct process *p = list_entry(node, struct process, all_node);
        if (p->pid == pid && visible(p)) {
            found = p;
            p->references++;
            break;
        }
    }
    spin_unlock_irqrestore(&process_lock, flags);
    return found;
}

int process_kill(struct process *p)
{
    check_process(p);
    uint64_t flags = spin_lock_irqsave(&process_lock);
    int result = -ESRCH;
    if (p->state == PROCESS_ALIVE && p->thread != NULL) {
        thread_interrupt(p->thread);
        result = 0;
    }
    spin_unlock_irqrestore(&process_lock, flags);
    return result;
}

/* Is `p`, or one of its ancestors, the foreground process? (Below.) */
static bool in_foreground_locked(const struct process *p);

int process_end(struct process *caller, int64_t pid)
{
    /* The order of the checks is part of the contract (process.h):
     * "yourself" first (it is a mistake whatever the state), then "does it
     * exist", then "may you". */
    if (caller != NULL && pid == caller->pid)
        return -EINVAL;
    struct process *target = process_find(pid);     /* our own reference */
    if (target == NULL)
        return -ESRCH;
    check_process(target);

    uint64_t flags = spin_lock_irqsave(&process_lock);
    int result = 0;
    if (target->state != PROCESS_ALIVE)
        result = -ESRCH;                /* finished, exit code not collected */
    else if (__atomic_load_n(&target->thread, __ATOMIC_ACQUIRE) == NULL)
        result = -EAGAIN;               /* process_spawn hasn't set it yet */
    else if (caller != NULL && !cred_is_root(&caller->cred) &&
             caller->cred.uid != target->cred.uid)
        result = -EPERM;                /* another user's program */
    else if (caller != NULL && target->parent != caller && !in_foreground_locked(caller))
        result = -EPERM;
    else if (caller != NULL && security_process_protected(target))
        result = -EPERM;                /* S4: the security service, even for root */
    else if (target->ended_by == 0)
        target->ended_by = caller != NULL ? caller->pid : -1;   /* the first one counts */
    spin_unlock_irqrestore(&process_lock, flags);

    /* The same path as every other kill. It can still find the program
     * finished (it exited in the meantime): then -ESRCH, as above. */
    if (result == 0)
        result = process_kill(target);
    process_put(target);
    return result;
}

int64_t process_ended_by(struct process *p)
{
    check_process(p);
    uint64_t flags = spin_lock_irqsave(&process_lock);
    int64_t who = p->ended_by;
    spin_unlock_irqrestore(&process_lock, flags);
    return who;
}

/* ------------------------------------------------------------- ending -- */

void process_exit(int exit_code)
{
    struct process *p = process_current();
    KASSERT(p != NULL);
    check_process(p);
    sched_assert_may_block();

    /* 1. Close every handle: ports it receives on die, objects it was the
     *    last user of are freed. */
    handle_table_close_all(&p->handles);

    /* 2. Its memory. First leave its address space (we are running on
     *    it!), so that from now on the scheduler gives this thread the
     *    kernel's page tables. */
    uint64_t flags = irq_save();
    struct address_space *space = p->space;
    p->space = NULL;
    vmm_activate(NULL);
    irq_restore(flags);
    process_free_all_memory(p);
    vmm_space_destroy(space);

    /* 3. Its children carry on without a parent; nobody will collect
     *    their exit codes, so they are freed as soon as they finish. */
    struct list_node orphans = LIST_INIT(orphans);
    flags = spin_lock_irqsave(&process_lock);
    while (!list_empty(&p->children)) {
        struct list_node *node = list_pop_front(&p->children);
        list_push_back(&orphans, node);
    }
    spin_unlock_irqrestore(&process_lock, flags);
    struct list_node *node;
    while ((node = list_pop_front(&orphans)) != NULL)
        process_release(list_entry(node, struct process, sibling_node));

    /* 4. Become a zombie: record the exit code and tell anyone waiting. */
    flags = spin_lock_irqsave(&process_lock);
    p->exit_code = exit_code;
    p->state = PROCESS_ZOMBIE;
    wait_queue_wake_all(&p->exit_waiters);
    spin_unlock_irqrestore(&process_lock, flags);

    /* 5. End the thread. When the scheduler has freed its stack, it drops
     *    the thread's reference to this process (process_thread_released). */
    thread_exit(exit_code);
}

bool process_describe_current(char *out, size_t size)
{
    /* Called from crash reports: every pointer is checked, and the magic
     * number is read with a fault-safe probe (the descriptor may be gone). */
    struct thread *t = thread_current_checked();
    if (t == NULL || t->process == NULL)
        return false;
    const struct process *p = t->process;
    uint64_t magic;
    if ((uint64_t)p < 0xffff800000000000ull || probe_read_u64(&p->magic, &magic) != 0 ||
        magic != PROCESS_MAGIC)
        return false;
    ksnprintf(out, size, "'%.*s' (process %ld)", (int)sizeof p->name, p->name, p->pid);
    return true;
}

/* How many of a crashed program's callers its report lists. */
#define USER_TRACE_FRAMES 8

/* "main+0x1a" for an address in the program, from its file's symbol
 * table (the boot module it was loaded from; lib/elf_symbols.h). */
static void user_symbol(const struct process *p, uint64_t address, char *out, size_t size)
{
    const void *image;
    size_t image_size;
    if (program_find(p->name, &image, &image_size))
        elf_symbol_format(image, image_size, address, out, size);
    else
        ksnprintf(out, size, "?");
}

/*
 * Explain what the program did wrong, in words, then end it:
 *
 *   [process 4 'imgview' crashed: Page fault
 *     reading from address 0x14 (a NULL pointer (+0x14): a missing check for NULL)
 *     at 0x401a2c in view+0x3c
 *     called from 0x4012f0 in open_current+0x80
 *     called from 0x401100 in main+0x50
 *    only this program was ended]
 *
 * The same summary goes to the kernel log (`log problems`, and the serial
 * port with a time stamp), so a crash is never just a message that
 * scrolled away.
 */
void process_crash(const struct interrupt_frame *frame, uint64_t fault_address)
{
    struct process *p = process_current();
    KASSERT(p != NULL);

    char where[96];
    user_symbol(p, frame->rip, where, sizeof where);
    kprintf("\n[process %ld '%s' crashed: %s", p->pid, p->name, exception_name(frame->vector));

    char cause[192] = "";
    if (frame->vector == 14) {
        uint64_t address = fault_address;
        uint64_t e = frame->error_code;
        char region[128];
        if (address < PAGE_SIZE)
            ksnprintf(region, sizeof region, "a NULL pointer (+0x%lx)", address);
        else if (address >= 0xffff800000000000ull)
            ksnprintf(region, sizeof region, "kernel memory - not allowed");
        else if (address >= USER_SPACE_END)
            ksnprintf(region, sizeof region, "not a valid address at all");
        else
            ksnprintf(region, sizeof region, "%s",
                      (e & 1) ? "not allowed there (read-only or not executable)"
                              : "nothing mapped there");
        ksnprintf(cause, sizeof cause, "%s address %p (%s)",
                  (e & 0x10) ? "executing code at" : (e & 2) ? "writing to" : "reading from",
                  (void *)address, region);
        kprintf("\n  %s", cause);
    }
    kprintf("\n  at %p in %s (rsp=%p)", (void *)frame->rip, where, (void *)frame->rsp);

    /* Its callers: the frame-pointer chain (user programs are compiled
     * with frame pointers, like the kernel), read with copy_from_user, so
     * a smashed stack ends the list instead of causing a second fault. */
    uint64_t rbp = frame->rbp;
    for (int i = 0; i < USER_TRACE_FRAMES; i++) {
        uint64_t pair[2];               /* saved rbp, return address */
        if (rbp == 0 || (rbp & 7) != 0 || rbp >= USER_SPACE_END ||
            copy_from_user(pair, (const void *)rbp, sizeof pair) != 0 || pair[1] == 0)
            break;
        char caller[96];
        user_symbol(p, pair[1] - 1, caller, sizeof caller);
        kprintf("\n  called from %p in %s", (void *)(pair[1] - 1), caller);
        if (pair[0] <= rbp)
            break;                      /* not going up the stack: corrupted */
        rbp = pair[0];
    }
    kprintf("\n  only this program was ended]\n");

    klog_warn("Program '%s' (process %ld) crashed: %s at %s%s%s", p->name, p->pid,
              exception_name(frame->vector), where, cause[0] ? "; " : "", cause);

    process_exit(EXIT_CRASHED(frame->vector));
}

void process_return_to_user_check(void)
{
    struct thread *t = thread_current();
    if (t->process != NULL && t->stop_requested) {
        interrupts_enable();
        process_exit(EXIT_KILLED);
    }
}

/* ---------------------------------------------------------- statistics -- */

size_t process_count(void)
{
    size_t count = 0;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    list_for_each(node, &all_processes) {
        const struct process *p = list_entry(node, struct process, all_node);
        if (visible(p) && p->state == PROCESS_ALIVE)
            count++;
    }
    spin_unlock_irqrestore(&process_lock, flags);
    return count;
}

size_t process_snapshot(struct process_info *out, size_t max)
{
    size_t count = 0;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    list_for_each(node, &all_processes) {
        if (count == max)
            break;
        const struct process *p = list_entry(node, struct process, all_node);
        if (!visible(p))
            continue;
        struct process_info *info = &out[count++];
        info->pid = p->pid;
        info->parent_pid = p->parent ? p->parent->pid : 0;
        memcpy(info->name, p->name, sizeof info->name);
        info->state = p->state;
        info->exit_code = p->exit_code;
        info->memory_pages = p->private_pages;
        info->handles = handle_count((struct handle_table *)&p->handles);
        info->uid = p->cred.uid;
    }
    spin_unlock_irqrestore(&process_lock, flags);
    return count;
}

size_t process_list(struct process_entry *out, size_t max, int64_t after_pid)
{
    size_t count = 0;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    list_for_each(node, &all_processes) {
        if (count == max)
            break;
        const struct process *p = list_entry(node, struct process, all_node);
        if (p->pid <= after_pid || !visible(p))
            continue;
        struct process_entry *e = &out[count++];
        memset(e, 0, sizeof *e);        /* no stale kernel bytes reach a program */
        e->pid = p->pid;
        e->parent_pid = p->parent ? p->parent->pid : 0;
        strlcpy(e->name, p->name, sizeof e->name);
        bool alive = p->state == PROCESS_ALIVE;
        e->state = alive ? PROCESS_ENTRY_RUNNING : PROCESS_ENTRY_FINISHED;
        e->exit_code = alive ? 0 : p->exit_code;
        /* Read without the memory mutex (we can't sleep under a spinlock):
         * a word-sized value, at worst a moment old - fine for statistics. */
        e->memory_bytes = (uint64_t)__atomic_load_n(&p->private_pages, __ATOMIC_RELAXED)
                          * PAGE_SIZE;
        e->handles = (uint32_t)handle_count((struct handle_table *)&p->handles);
        /*
         * CPU time: the ticks charged to its thread. The thread descriptor
         * stays valid while the process is in all_processes - the process
         * holds the thread's handle until free_process(), which runs only
         * after the process has left the list (under this lock). So even a
         * finished program still reports the CPU time it used. The pointer
         * itself is NULL for a moment during process_spawn.
         * LearnOS runs exactly one thread per program.
         */
        const struct thread *t = __atomic_load_n(&p->thread, __ATOMIC_ACQUIRE);
        e->threads = alive && t != NULL ? 1 : 0;
        e->cpu_time_ms = t != NULL
            ? timer_ticks_to_ms(__atomic_load_n(&t->cpu_ticks, __ATOMIC_RELAXED)) : 0;
        e->start_ms = p->start_ms;
        e->flags = (p->system_program ? PROCESS_ENTRY_SYSTEM : 0) |
                   (in_foreground_locked(p) ? PROCESS_ENTRY_FOREGROUND : 0);
        e->uid = p->cred.uid;
    }
    spin_unlock_irqrestore(&process_lock, flags);
    return count;
}

int process_get_details(int64_t pid, const struct cred *asker, struct process_details *out)
{
    memset(out, 0, sizeof *out);        /* no stale kernel bytes reach a program */
    int result = -ESRCH;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    list_for_each(node, &all_processes) {
        const struct process *p = list_entry(node, struct process, all_node);
        if (p->pid != pid || !visible(p))
            continue;
        out->pid = p->pid;
        out->parent_pid = p->parent ? p->parent->pid : 0;
        /* path and command_line never change after the spawn. */
        strlcpy(out->path, p->path, sizeof out->path);
        strlcpy(out->command_line, p->command_line, sizeof out->command_line);
        /* The cwd only for its own account (or root). Only the process
         * itself changes it (SYS_CHDIR), without this lock: the copy may
         * catch it half-way, but it is always within the array and ends in
         * a '\0' - at worst a mix of the old and the new folder's name. */
        if (asker->uid == UID_ROOT || asker->uid == p->cred.uid) {
            memcpy(out->cwd, p->cwd, sizeof out->cwd);
            out->cwd[sizeof out->cwd - 1] = '\0';
        } else {
            out->flags |= PROCESS_DETAIL_CWD_HIDDEN;
        }
        /* Word-sized counters read without the memory mutex (we can't
         * sleep under a spinlock): a moment old at worst. */
        size_t private_pages = __atomic_load_n(&p->private_pages, __ATOMIC_RELAXED);
        size_t mapped_pages = __atomic_load_n(&p->mapped_pages, __ATOMIC_RELAXED);
        out->private_bytes = (uint64_t)private_pages * PAGE_SIZE;
        out->shared_bytes = mapped_pages > private_pages
                          ? (uint64_t)(mapped_pages - private_pages) * PAGE_SIZE : 0;
        out->regions = __atomic_load_n(&p->region_count, __ATOMIC_RELAXED);
        out->uid = p->cred.uid;
        out->gid = p->cred.gid;
        out->flags |= (p->state != PROCESS_ALIVE ? PROCESS_DETAIL_FINISHED : 0) |
                      (p->system_program ? PROCESS_DETAIL_SYSTEM : 0) |
                      (p->terminal != NULL ? PROCESS_DETAIL_TERMINAL : 0) |
                      (p->command_line_cut ? PROCESS_DETAIL_CUT : 0);
        out->children = p->child_count;
        out->ended_by = p->ended_by;
        result = 0;
        break;
    }
    spin_unlock_irqrestore(&process_lock, flags);
    return result;
}

size_t process_private_pages_total(void)
{
    size_t total = 0;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    list_for_each(node, &all_processes) {
        const struct process *p = list_entry(node, struct process, all_node);
        total += __atomic_load_n(&p->private_pages, __ATOMIC_RELAXED);
    }
    spin_unlock_irqrestore(&process_lock, flags);
    return total;
}

/* ------------------------------------------------------- the foreground -- */

void process_set_foreground(int64_t pid)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    foreground_pid = pid;
    wait_queue_wake_all(&foreground_waiters);
    spin_unlock_irqrestore(&process_lock, flags);
}

/* Is `p`, or one of its ancestors, the foreground process? */
static bool in_foreground_locked(const struct process *p)
{
    for (; p != NULL; p = p->parent)
        if (p->pid == foreground_pid)
            return true;
    return false;
}

bool process_descends_from(struct process *p, int64_t pid)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    bool found = false;
    for (const struct process *q = p; q != NULL && !found; q = q->parent)
        found = q->pid == pid;
    spin_unlock_irqrestore(&process_lock, flags);
    return found;
}

bool process_in_foreground(struct process *p)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    bool result = in_foreground_locked(p);
    spin_unlock_irqrestore(&process_lock, flags);
    return result;
}

int process_wait_for_foreground(struct process *p)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    int result = 0;
    while (!in_foreground_locked(p)) {
        result = wait_queue_wait_interruptible(&foreground_waiters, &process_lock,
                                               WAIT_FOREVER);
        if (result == -EINTR)
            break;
        result = 0;
    }
    spin_unlock_irqrestore(&process_lock, flags);
    return result;
}
