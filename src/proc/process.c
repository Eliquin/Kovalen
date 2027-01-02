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
#include "proc/port.h"
#include "fs/lock.h"
#include "proc/syscall_input.h"
#include "net/netaccess.h"
#include "proc/pipe.h"
#include "sched/rgroup.h"
#include "fs/diskservice.h"
#include "proc/accounts.h"
#include "proc/terminal.h"
#include "proc/handover.h"
#include "proc/console_mode.h"
#include "input/tty.h"              /* K1066: the console readers' gate */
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
#include "arch/x86_64/stacktrace.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/user_mode.h"
#include "mm/vmm.h"
#include "mm/kheap.h"
#include "mm/memory.h"
#include "sync/mutex.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/panic.h"
#include "lib/kprintf.h"
#include "lib/random.h"
#include "lib/format.h"
#include "abi/program.h"
#include "security/security.h"     /* S3/S4 hooks: exec policy, protection */
#include "security/apps.h"         /* installed apps by name */
#include "sched/poll.h"
#include "proc/signal.h"
#include "net/service.h"          /* the network service ending */
#include "drivers/power/power_model.h" /* power_share: the energy estimate */
#include "abi/hwinfo.h"
#include "security/agents.h"
#include "test/ktest.h"             /* ktest_is_running: a test-only helper */

#define PROCESS_MAGIC 0x50524f4345535321ull     /* "PROCESS!" */

static struct spinlock process_lock = SPINLOCK_INIT("processes");
static struct list_node all_processes = LIST_INIT(all_processes);
static size_t           total_processes;     /* entries in all_processes */
static int64_t next_pid = 1;
/* The shutdown's save has begun: no program starts any more (audit 13).
 * Read and set under process_lock, the lock a new process is added to
 * all_processes under: once process_spawns_close(true) returned, every
 * program there will ever be is in that list for the shutdown to stop. */
static bool spawns_closed;
/* Program threads in all processes (THREADS_MAX_TOTAL), under process_lock. */
static uint32_t         total_threads;
/*
 * K861: what each person's account holds (process.h, ACCOUNT_PROCESS_MAX),
 * and within it what each of its agents holds (AGENT_PROCESS_MAX: a
 * looping agent never takes the room its person needs for the desktop and
 * the session's restarts; K889 review). One entry per account (per agent)
 * with a process alive or a zombie - at most one per process, so
 * PROCESS_MAX_TOTAL entries are enough; a process keeps its entries'
 * indexes (account_slot, agent_slot), so a thread's start and end cost no
 * search. Under process_lock.
 */
struct use {
    uint32_t key;                       /* the uid, or the agent's id */
    uint16_t processes;                 /* 0: the entry is free */
    uint16_t threads;
};
static struct use account_uses[PROCESS_MAX_TOTAL];
static struct use agent_uses[PROCESS_MAX_TOTAL];

static bool account_counted(uint32_t uid)
{
    return uid >= ACCOUNT_SVC_PEOPLE_FIRST && uid <= ACCOUNT_SVC_PEOPLE_LAST;
}

/* process_lock held: `key`'s entry in `table`, or a free one taken for it
 * (its counts 0), or -1 if every entry is held. Normally there is always
 * one (one entry per live process at most), but entries whose processes
 * have gone linger while a thread of theirs is still leaving, so a full
 * table is refused (-EAGAIN for the spawn), never asserted (audit 7,
 * K966: a hostile load must not reach a KASSERT). */
static int use_slot_locked(struct use *table, uint32_t key)
{
    int free_slot = -1;
    /* An entry is free only with no process AND no thread counted: a
     * process's entry can lose its last process (put_locked) while one of
     * its threads is still on the way out (leave_locked, abandon). Taken
     * over then, the new owner's thread count was reset and that late
     * thread's exit was taken off it - its count fell below what it held
     * and finally wrapped, and every later start of that account answered
     * -EAGAIN (found by the full test run, 29 December 2026). */
    for (int i = 0; i < PROCESS_MAX_TOTAL; i++) {
        if (table[i].processes == 0 && table[i].threads == 0) {
            if (free_slot < 0)
                free_slot = i;
        } else if (table[i].key == key) {
            return i;
        }
    }
    if (free_slot < 0)
        return -1;
    table[free_slot].key = key;
    table[free_slot].threads = 0;
    return free_slot;
}

/* process_lock held: may a program of account `uid` (as agent `agent`, 0:
 * none) start with one thread? Its entries' indexes in *account_slot and
 * *agent_slot (-1: not counted), or -EAGAIN. */
static int account_may_spawn_locked(uint32_t uid, uint32_t agent, int *account_slot,
                                    int *agent_slot)
{
    *account_slot = *agent_slot = -1;
    if (!account_counted(uid))
        return 0;                       /* root and the system accounts */
    if (total_processes >= PROCESS_MAX_TOTAL - PROCESS_RESERVE ||
        total_threads >= THREADS_MAX_TOTAL - THREADS_RESERVE)
        return -EAGAIN;                 /* the rest is root's and the services' */
    int a = use_slot_locked(account_uses, uid);
    if (a < 0 || account_uses[a].processes >= ACCOUNT_PROCESS_MAX ||
        account_uses[a].threads >= ACCOUNT_THREADS_MAX)
        return -EAGAIN;
    int g = -1;
    if (agent != 0) {
        g = use_slot_locked(agent_uses, agent);
        if (g < 0 || agent_uses[g].processes >= AGENT_PROCESS_MAX ||
            agent_uses[g].threads >= AGENT_THREADS_MAX)
            return -EAGAIN;             /* (a taken entry stays free: counts 0) */
    }
    *account_slot = a;
    *agent_slot = g;
    return 0;
}

/* process_lock held: may process `p` start one more thread (K861)? */
static bool account_may_add_thread_locked(const struct process *p)
{
    if (p->account_slot < 0)
        return true;
    return account_uses[p->account_slot].threads < ACCOUNT_THREADS_MAX &&
           (p->agent_slot < 0 || agent_uses[p->agent_slot].threads < AGENT_THREADS_MAX) &&
           total_threads < THREADS_MAX_TOTAL - THREADS_RESERVE;
}

static void account_thread_added_locked(const struct process *p)
{
    if (p->account_slot >= 0)
        account_uses[p->account_slot].threads++;
    if (p->agent_slot >= 0)
        agent_uses[p->agent_slot].threads++;
}

static void account_thread_left_locked(const struct process *p)
{
    if (p->account_slot >= 0) {
        KASSERT(account_uses[p->account_slot].threads > 0);
        account_uses[p->account_slot].threads--;
    }
    if (p->agent_slot >= 0) {
        KASSERT(agent_uses[p->agent_slot].threads > 0);
        agent_uses[p->agent_slot].threads--;
    }
}

static void use_get(const struct use *table, uint32_t key, uint32_t *processes,
                    uint32_t *threads)
{
    *processes = *threads = 0;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    for (int i = 0; i < PROCESS_MAX_TOTAL; i++)
        if (table[i].processes > 0 && table[i].key == key) {
            *processes = table[i].processes;
            *threads = table[i].threads;
        }
    spin_unlock_irqrestore(&process_lock, flags);
}

/* Tests only: an entry whose last process went while one thread is still
 * leaving is not handed to another account; the thread's leaving is taken
 * off its own account. True when that held. */
bool process_test_use_entry_kept(void)
{
    KASSERT(ktest_is_running());
    static struct use t[PROCESS_MAX_TOTAL];
    memset(t, 0, sizeof t);
    int a = use_slot_locked(t, 5001);
    t[a].processes = 1;
    t[a].threads = 1;
    t[a].processes = 0;                 /* put_locked: the last process went */
    int b = use_slot_locked(t, 5002);   /* another account's first program */
    t[b].processes = 1;
    t[b].threads = 1;
    bool kept = a != b && t[a].key == 5001 && use_slot_locked(t, 5001) == a;
    t[a].threads--;                     /* the late thread leaves */
    return kept && t[b].threads == 1 && t[a].threads == 0 && use_slot_locked(t, 5003) == a;
}

/* Tests only (audit 7, K966): a table whose every entry is held (each by
 * a thread still leaving) refuses a new key instead of asserting; a key
 * it holds is still found. */
bool process_test_use_table_full_refuses(void)
{
    KASSERT(ktest_is_running());
    static struct use t[PROCESS_MAX_TOTAL];
    memset(t, 0, sizeof t);
    for (int i = 0; i < PROCESS_MAX_TOTAL; i++) {
        t[i].key = 7000 + (uint32_t)i;
        t[i].threads = 1;               /* process gone, a thread leaving */
    }
    return use_slot_locked(t, 6999) == -1 && use_slot_locked(t, 7005) == 5;
}

void process_account_use(uint32_t uid, uint32_t *processes, uint32_t *threads)
{
    use_get(account_uses, uid, processes, threads);
}

void process_agent_use(uint32_t agent, uint32_t *processes, uint32_t *threads)
{
    use_get(agent_uses, agent, processes, threads);
}

/* The program that owns the keyboard (see process_set_foreground), and
 * the program that handed it over with CONSOLE_FOREGROUND_SET (0: the
 * kernel did; see process_hand_foreground). Under process_lock. */
static int64_t foreground_pid;
static unsigned band_locked(const struct process *p);     /* K835, below */
static struct handover foreground_handed;   /* proc/handover.h */
static void foreground_process_ended(struct process *p);
static struct wait_queue foreground_waiters =
    WAIT_QUEUE_INIT(foreground_waiters, "console foreground");

/* Process 1 (SPAWN_INIT; process.h), under process_lock. It is set once
 * and never cleared - its end stops the kernel - except by the tests'
 * hook (process_init_test_hook). */
static struct process *init_process;
static void (*init_test_hook)(int exit_code);

static void check_process(const struct process *p)
{
    if (p->magic != PROCESS_MAGIC)
        panic("process descriptor %p is corrupted", (const void *)p);
}

int64_t process_pid(const struct process *p)
{
    return p->pid;
}

int64_t process_parent_pid(const struct process *p)
{
    /* The parent changes when it ends (its children are adopted), so it
     * is read under the lock that adoption takes. */
    uint64_t flags = spin_lock_irqsave(&process_lock);
    int64_t pid = p->parent != NULL ? p->parent->pid : 0;
    spin_unlock_irqrestore(&process_lock, flags);
    return pid;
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

static uint64_t process_cpu_time_locked(const struct process *p);

/* The power kit: CPU time of programs freed since the last estimate
 * round that no round has counted yet (process lock). */
static uint64_t energy_ended_ns;

static bool put_locked(struct process *p)
{
    KASSERT(p->references > 0);
    if (--p->references > 0)
        return false;
    if (list_node_linked(&p->all_node)) {
        list_remove(&p->all_node);
        total_processes--;
        if (p->account_slot >= 0) {     /* K861: the account's entry */
            KASSERT(account_uses[p->account_slot].processes > 0);
            account_uses[p->account_slot].processes--;
        }
        if (p->agent_slot >= 0) {       /* and its agent's */
            KASSERT(agent_uses[p->agent_slot].processes > 0);
            agent_uses[p->agent_slot].processes--;
        }
        /* Its last stretch of CPU time leaves the estimate's view here:
         * counted, so its share is not handed to the others. */
        uint64_t cpu = process_cpu_time_locked(p);
        if (cpu > p->energy_mark_ns)
            energy_ended_ns += cpu - p->energy_mark_ns;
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
    signal_process_free(p);     /* K98: signals still queued for it */
    port_charge_release(&p->port_charge);  /* its count; messages keep theirs */
    env_free(&p->environment);
    if (p->rgroup != NULL) {    /* its promises were taken back with its memory */
        rgroup_member_leave(p->rgroup);
        rgroup_put(p->rgroup);
        p->rgroup = NULL;
    }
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

void process_get(struct process *p)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    KASSERT(p->references > 0);
    p->references++;
    spin_unlock_irqrestore(&process_lock, flags);
}

void process_with_lock(struct process *p, void (*fn)(struct process *p, void *context),
                       void *context)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    check_process(p);
    fn(p, context);
    spin_unlock_irqrestore(&process_lock, flags);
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
    p->cwd_lock = (struct spinlock)SPINLOCK_INIT("process cwd");
    rwsem_init(&p->memory_lock, "process memory");
    p->touch_lock = (struct spinlock)SPINLOCK_INIT("process touch promises");
    mutex_init(&p->agent_map_lock, "agent map");
    p->agent_senders_lock = (struct spinlock)SPINLOCK_INIT("process agent senders");
    p->account_slot = -1;               /* K861: counted at the spawn */
    p->agent_slot = -1;
    list_init(&p->regions);
    region_tree_init(&p->region_tree);
    handle_table_init(&p->handles);
    list_init(&p->children);
    list_node_init(&p->sibling_node);
    list_node_init(&p->all_node);
    wait_queue_init(&p->exit_waiters, "process exit");
    wait_queue_init(&p->child_waiters, "process children");
    list_init(&p->threads);
    wait_queue_init(&p->threads_changed, "process threads");
    wait_queue_init(&p->resume_waiters, "process suspended");
    p->priority = SCHED_PRIORITY_NORMAL;
    signal_process_init(p);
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
 * The new program's stack, laid out as the System V ABI says (abi/
 * program.h has the picture): argc, argv[] and NULL, envp[] (p's
 * environment) and NULL, the auxiliary vector, and above them the bytes
 * they point at.
 * Everything is built in a kernel buffer and written with one copy.
 * rdi = argc, rsi = argv as well (the user library's crt0 reads those).
 */
#define START_AUX_MAX 22                /* (type, value) pairs, AT_NULL included */

static int push_arguments(struct process *p, const char *const *argv, size_t argc,
                          const struct elf_info *elf, struct vfs_file *image)
{
    if (argc > SPAWN_MAX_ARGS)
        return -E2BIG;
    size_t strings_size = 0;
    for (size_t i = 0; i < argc; i++)
        strings_size += strlen(argv[i]) + 1;
    if (strings_size > SPAWN_MAX_ARG_BYTES)
        return -E2BIG;
    static const char platform[] = "x86_64";
    size_t path_size = strlen(p->path) + 1;
    /* The program headers, copied when no loaded segment holds them. At
     * most 64 entries of 56 bytes (elf.c). */
    size_t phdr_size = elf->phdr_address == 0 ? (size_t)elf->phdr_count * 56 : 0;
    const struct spawn_env *env = &p->environment;

    /* The data area, from the top down: environment, strings, path,
     * platform, random bytes, program headers (8-byte aligned). */
    size_t data_size = ALIGN_UP(strings_size + env->size + path_size + sizeof platform, 8) +
                       16 + phdr_size;
    size_t vector_words = 1 + (argc + 1) + (env->count + 1) + 2 * START_AUX_MAX;
    size_t total = ALIGN_UP(data_size + vector_words * 8, 16) + 16;
    uint64_t rsp = ALIGN_DOWN(p->stack_top - total, 16);
    uint64_t data = p->stack_top - data_size;        /* 8-byte aligned */
    uint8_t *buffer = kzalloc(p->stack_top - rsp);
    if (buffer == NULL)
        return -ENOMEM;
#define AT(address) (buffer + ((address) - rsp))

    uint64_t phdr_copy = data;
    uint64_t random_at = phdr_copy + phdr_size;
    uint64_t platform_at = random_at + 16;
    uint64_t path_at = platform_at + sizeof platform;
    uint64_t string_at = path_at + path_size;
    int err = 0;
    if (phdr_size > 0) {
        long n = vfs_pread(image, elf->phdr_offset, AT(phdr_copy), phdr_size);
        err = n < 0 ? (int)n : (size_t)n != phdr_size ? -ENOEXEC : 0;
    }
    random_bytes(AT(random_at), 16);
    memcpy(AT(platform_at), platform, sizeof platform);
    memcpy(AT(path_at), p->path, path_size);

    uint64_t *words = (uint64_t *)AT(rsp);
    size_t w = 0;
    words[w++] = argc;
    uint64_t argv_at = rsp + 8;
    for (size_t i = 0; i < argc; i++) {
        size_t length = strlen(argv[i]) + 1;
        memcpy(AT(string_at), argv[i], length);
        words[w++] = string_at;
        string_at += length;
    }
    words[w++] = 0;                     /* end of argv            */
    memcpy(AT(string_at), env->block, env->size);
    for (size_t at = 0; at < env->size;) {
        words[w++] = string_at + at;
        at += strlen(env->block + at) + 1;
    }
    words[w++] = 0;                     /* end of envp            */
    uint32_t eax, ebx, ecx, edx;
    cpuid(1, &eax, &ebx, &ecx, &edx);
    const uint64_t aux[][2] = {
        { AT_PHDR, elf->phdr_address != 0 ? elf->phdr_address : phdr_copy },
        { AT_PHENT, 56 }, { AT_PHNUM, elf->phdr_count }, { AT_PAGESZ, PAGE_SIZE },
        { AT_BASE, 0 }, { AT_FLAGS, 0 }, { AT_ENTRY, elf->entry },
        { AT_UID, p->cred.uid }, { AT_EUID, p->cred.uid },
        { AT_GID, p->cred.gid }, { AT_EGID, p->cred.gid }, { AT_SECURE, 0 },
        { AT_RANDOM, random_at }, { AT_HWCAP, edx }, { AT_HWCAP2, 0 }, { AT_CLKTCK, 100 },
        { AT_PLATFORM, platform_at }, { AT_EXECFN, path_at },
        { AT_MINSIGSTKSZ, signal_frame_size() },
        { AT_KOVALEN_STACK, elf->stack_pages * PAGE_SIZE }, { AT_NULL, 0 },
    };
    STATIC_ASSERT(sizeof aux / sizeof aux[0] <= START_AUX_MAX, "START_AUX_MAX");
    for (size_t i = 0; i < sizeof aux / sizeof aux[0]; i++) {
        words[w++] = aux[i][0];
        words[w++] = aux[i][1];
    }
#undef AT
    KASSERT(rsp + w * 8 <= data);
    if (err == 0)
        err = process_write_memory(p, rsp, buffer, p->stack_top - rsp);
    kfree(buffer);
    if (err < 0)
        return err;

    p->start_stack = rsp;
    p->start_argc = argc;
    p->start_argv = argv_at;
    return 0;
}

/* The first code the new process's thread runs (still in the kernel). */
static int process_thread_main(void *argument)
{
    struct process *p = argument;
    /* Killed before it even started? Then don't. */
    process_return_to_user_check(NULL);
    user_enter(p->start_entry, p->start_stack, p->start_argc, p->start_argv,
               thread_current()->fs_base);
}

/* The first code of a thread made with THREAD_CREATE (still in the
 * kernel): its start fields were filled in by process_thread_create. */
static int process_user_thread_main(void *argument)
{
    (void)argument;
    struct thread *t = thread_current();
    process_return_to_user_check(NULL); /* killed or suspended already? */
    user_enter(t->user_entry, t->user_stack, t->user_argument, 0, t->fs_base);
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
    char cwd[FILE_PATH_MAX] = "/";
    if (parent != NULL)
        process_get_cwd(parent, cwd);
    return process_spawn_in(program, argv, argc, parent, cwd, out);
}

void process_get_cwd(struct process *p, char out[FILE_PATH_MAX])
{
    uint64_t flags = spin_lock_irqsave(&p->cwd_lock);
    memcpy(out, p->cwd, FILE_PATH_MAX);
    spin_unlock_irqrestore(&p->cwd_lock, flags);
    out[FILE_PATH_MAX - 1] = '\0';
}

void process_set_cwd(struct process *p, const char *path)
{
    uint64_t flags = spin_lock_irqsave(&p->cwd_lock);
    strlcpy(p->cwd, path, sizeof p->cwd);
    spin_unlock_irqrestore(&p->cwd_lock, flags);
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
    return process_spawn_with(program, argv, argc, parent, cwd, flags_in, cred_in, NULL, out);
}

/*
 * Give the new process `p` its standard handles (abi/pipe.h): the ones
 * asked for, or its parent's redirected ones. Its table is still empty
 * and nobody else can reach it, so installing at 0, 1, 2 can't fail.
 */
bool process_std_inheritable(const struct process *p, int slot, const struct kobject *object,
                             uint32_t rights, uint32_t *child_rights)
{
    if (slot < 0 || slot > 2 || object == NULL)
        return false;
    bool input = slot == STD_INPUT;
    uint32_t direction = input ? RIGHT_READ : RIGHT_WRITE;
    if (object->type != KOBJECT_PIPE && object->type != KOBJECT_FILE)
        return false;
    if (object->type == KOBJECT_PIPE && pipe_is_write_end(object) == input)
        return false;                   /* input from a write end, or v.v. */
    if (!(rights & direction))
        return false;
    if (!(rights & RIGHT_TRANSFER) && p->std_installed[slot] != object)
        return false;                   /* may not leave this process */
    *child_rights = direction | (rights & RIGHT_TRANSFER);
    return true;
}

static void (*std_test_hook)(void);     /* tests (K990): after the take, before the install */

void process_test_std_hook(void (*hook)(void))
{
    __atomic_store_n(&std_test_hook, hook, __ATOMIC_RELEASE);
}

/* For the test runner (src/test/ktest_knobs.c): switched off after every
 * test; true if it was still on. */
bool process_test_std_hook_disarm(void)
{
    return __atomic_exchange_n(&std_test_hook, NULL, __ATOMIC_ACQ_REL) != NULL;
}

static void install_std_handles(struct process *p, struct process *parent,
                                const struct spawn_std *std)
{
    /* An agent's program (K990): how many of its grants were taken back
     * before the objects were taken from the parent's table (or the
     * caller's, pipe_spawn_std_get). A revocation's closing walks the
     * agent's programs; one that ran between the take and this install
     * closed the parent's copy and found this table still empty. Judged
     * again below, before the first instruction. */
    uint32_t agent = p->cred.agent;
    /* The count is a shortcut only for handles that were this agent's
     * already (judged as it took them). A parent of another account or
     * agent - a person's program calling AGENT_SPAWN while its own
     * standard handle is a redirected file - hands over handles no grant
     * of this agent ever judged: judged here, every one (audit 17 review
     * r2 M1, K1704). */
    bool counted = std != NULL ? std->counted && std->agent == agent
                 : parent == NULL || process_cred(parent).agent == agent;
    uint64_t before = agent == 0 ? 0
                    : std == NULL ? agent_revocations(agent)
                    : std->revocations;
    /* The judging and the install under the child's agent_map_lock, which
     * a revocation's closing takes to scan its table (agents.c close_in):
     * it either ran before (its count is seen) or sees the handle. */
    if (agent != 0) {
        void (*hook)(void) = __atomic_exchange_n(&std_test_hook, NULL, __ATOMIC_ACQ_REL);
        if (hook != NULL)
            hook();
        mutex_lock(&p->agent_map_lock);
    }
    for (int i = 0; i < 3; i++) {
        struct kobject *object = NULL;
        uint32_t rights = 0;
        if (std != NULL) {
            object = std->object[i];
            rights = std->rights[i];
            if (object != NULL)
                kobject_get(object);
        } else if (parent != NULL && (parent->std_redirected & (1u << i))) {
            uint32_t had = 0;
            if (handle_get(&parent->handles, i, KOBJECT_ANY, 0, &object, &had) < 0) {
                object = NULL;          /* the parent closed it: not passed on */
            } else if (!process_std_inheritable(parent, i, object, had, &rights)) {
                kobject_put(object);    /* something else in that slot now */
                object = NULL;
            }
        }
        if (object == NULL)
            continue;
        if (agent != 0 && agent_inherited_handle_check(agent, counted, before, object,
                                                       rights) < 0) {
            kobject_put(object);        /* its grant went as it started (recorded) */
            continue;
        }
        int h = handle_install_at(&p->handles, i, object, rights);
        KASSERT(h == i);
        p->std_redirected |= (uint8_t)(1u << i);
        p->std_installed[i] = object;
        kobject_put(object);
    }
    if (agent != 0)
        mutex_unlock(&p->agent_map_lock);
}

int process_spawn_with(const char *program, const char *const *argv, size_t argc,
                       struct process *parent, const char *cwd, unsigned flags_in,
                       const struct cred *cred_in, const struct spawn_std *std,
                       struct process **out)
{
    return process_spawn_env(program, argv, argc, parent, cwd, flags_in, cred_in, std,
                             NULL, out);
}

int process_spawn_env(const char *program, const char *const *argv, size_t argc,
                      struct process *parent, const char *cwd, unsigned flags_in,
                      const struct cred *cred_in, const struct spawn_std *std,
                      const struct spawn_env *env, struct process **out)
{
    return process_spawn_grouped(program, argv, argc, parent, cwd, flags_in, cred_in, std,
                                 env, NULL, out);
}

int process_spawn_grouped(const char *program, const char *const *argv, size_t argc,
                          struct process *parent, const char *cwd, unsigned flags_in,
                          const struct cred *cred_in, const struct spawn_std *std,
                          const struct spawn_env *env, struct rgroup *group,
                          struct process **out)
{
    return process_spawn_agent(program, argv, argc, parent, cwd, flags_in, cred_in, std, env,
                               group, AGENT_INHERIT, out);
}

/*
 * May a root task (SPAWN_ROOT_TASK) start this? Only the boot image's own
 * /bin program, on the root dialog's allow-list, with arguments its rules
 * allow - the same rules the dialog applies (abi/syscall.h), so a self-
 * start like `files FOLDER` passes and `kosh`, `lua` or `files --selftest`
 * do not. A refusal goes to the security log with its rule, the program
 * and its arguments (security_log_command: about 400 bytes of the line,
 * then its length and SHA-256); a process's first ROOT_TASK_REFUSALS_LOGGED
 * refusals so, then one count per ROOT_TASK_REFUSALS_EVERY.
 */
#define ROOT_TASK_REFUSALS_LOGGED 4     /* whole, per process */
#define ROOT_TASK_REFUSALS_EVERY  16    /* then one count per this many */
static int root_task_spawn_check(struct process *parent, const struct cred *cred,
                                 const struct vfs_file *image, const char *path,
                                 const char *const *argv, size_t argc)
{
    const char *name = strrchr(path, '/') + 1;
    const char *const *args = argc > 1 ? argv + 1 : NULL;
    size_t count = argc > 1 ? argc - 1 : 0;
    const char *rule = NULL;
    if (!exec_policy_boot_image(image))
        rule = "a program run as administrator may start only the system boot image's "
               "own /bin programs";
    if (rule == NULL)
        rule = login_root_program_rule(name);
    if (rule == NULL)
        rule = login_root_arguments_rule(name, args, (unsigned)count);
    if (rule == NULL)
        return 0;
    /* A loop of refused starts must not push the log's other entries out
     * of its ring: the first few whole, then a count now and then. Its
     * own threads may spawn at once, hence atomic. */
    uint32_t n = parent != NULL
                     ? __atomic_add_fetch(&parent->root_task_refusals, 1, __ATOMIC_RELAXED)
                     : 1;
    if (n > ROOT_TASK_REFUSALS_LOGGED) {
        if ((n - ROOT_TASK_REFUSALS_LOGGED) % ROOT_TASK_REFUSALS_EVERY == 0)
            security_event(SECURITY_EVENT_ROOT_DIALOG, parent->cred.uid, process_pid(parent),
                           parent->name, "refused %u more root-task starts (%u in all); the "
                           "last: %.40s", (unsigned)ROOT_TASK_REFUSALS_EVERY, (unsigned)n,
                           path);
        return -EPERM;
    }
    char header[96];
    ksnprintf(header, sizeof header, "a root task's start refused (as uid %u), %u argument(s)",
              (unsigned)cred->uid, (unsigned)count);
    security_log_command(SECURITY_EVENT_ROOT_DIALOG,
                         parent != NULL ? parent->cred.uid : cred_current().uid,
                         parent != NULL ? process_pid(parent) : 0,
                         parent != NULL ? parent->name : "kernel", header, "refused", rule,
                         path, args, count);
    return -EPERM;
}

/* Every spawn comes here. `shell_of` (NULL for all but
 * process_spawn_terminal_shell): the terminal window whose shell this is. */
static int spawn_core(const char *program, const char *const *argv, size_t argc,
                      struct process *parent, const char *cwd, unsigned flags_in,
                      const struct cred *cred_in, const struct spawn_std *std,
                      const struct spawn_env *env, struct rgroup *group, uint32_t agent_in,
                      struct terminal *shell_of, const struct spawn_signals *signals,
                      struct process **out)
{
    struct cred cred = cred_in != NULL ? *cred_in : cred_current();
    /*
     * ITS AGENT (security/agents.h, FR-04). Whatever the caller's cred
     * says, a program is its parent's agent (or the starting kernel
     * thread's): it can't be dropped by starting something, nor changed
     * by starting it "as" someone else. Only a caller that is no agent
     * may name one (AGENT_SPAWN; the kernel's tests); an agent's program
     * naming another is refused. The agent's program runs as its owner.
     */
    uint32_t inherited = parent != NULL ? parent->cred.agent : cred_current().agent;
    if (agent_in != AGENT_INHERIT && inherited != 0 && agent_in != inherited)
        return -EPERM;
    cred.agent = agent_in != AGENT_INHERIT ? agent_in : inherited;
    if (cred.agent != 0) {
        int refused = agent_spawn_check(&cred);
        if (refused < 0)
            return refused;
    }
    if ((flags_in & ~SPAWN_KNOWN_FLAGS) != 0)
        return -EINVAL;
    /* In the foreground and a background job at once: a mistake. */
    if ((flags_in & SPAWN_FOREGROUND) && (flags_in & SPAWN_BACKGROUND))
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
    /* Not a system program: an installed app of that name runs its
     * program (security/apps.h; the hash rule still decides). */
    if (err == -ENOENT && strchr(program, '/') == NULL && apps_program_path(program, path))
        err = vfs_stat(path, &info);
    if (err == 0 && info.type == FILE_TYPE_FILE)
        err = cred_check(&cred, &info, ACCESS_READ | ACCESS_EXEC);
    if (err < 0)
        return err;
    struct vfs_file *image;
    uint64_t image_size;
    /* S3: only from a trusted place (security/policy.c), mapped from the
     * same open file the check looked at, which nobody may write while
     * the program runs (K90). */
    err = exec_policy_open_image(path, PROGRAM_FILE_MAX, &image, &image_size);
    if (err < 0)
        return err == -EISDIR || err == -EFBIG ? -ENOEXEC : err;
    /* r and x again, on the file just opened: the path's check above may
     * have looked at another file if a rename came in between (G4
     * review). This one decides; the first only gives the early, clear
     * error for a missing program. */
    struct file_info opened;
    err = vfs_fstat(image, &opened);
    if (err == 0)
        err = cred_check(&cred, &opened, ACCESS_READ | ACCESS_EXEC);
    if (err < 0) {
        exec_policy_close_image(image);
        return err;
    }
    /* From here on the program is known by where it really is: the path
     * the image was opened at, symbolic links resolved (fs/vfs.h). A link
     * named "accountk" elsewhere is not /bin/accountk, and a link to
     * /bin/hello is /bin/hello. */
    strlcpy(path, image->path, sizeof path);
    /* K539: the root dialog's program is the boot image's own, judged on
     * the file just opened - never on the name asked for. */
    if ((flags_in & SPAWN_BOOT_IMAGE) && !exec_policy_boot_image(image)) {
        exec_policy_close_image(image);
        return -EPERM;
    }
    /* K539 final review: a root task's children are held to the root
     * dialog's own rules - else Task Manager or Files run as root could
     * start a shell, an interpreter or any program as root. Judged on the
     * file opened (links resolved), whoever's cred it will run with.
     * The dialog's own start (SPAWN_ROOT_TASK) was judged by the same
     * rules in session/rootrun.c before it got here. */
    bool root_task = (flags_in & SPAWN_ROOT_TASK) || (parent != NULL && parent->root_task);
    if (parent != NULL && parent->root_task) {
        err = root_task_spawn_check(parent, &cred, image, path, argv, argc);
        if (err < 0) {
            exec_policy_close_image(image);
            return err;
        }
    }

    /* The process is called by the last part of the path. */
    const char *name = strrchr(path, '/') + 1;
    struct process *p = process_allocate(name);
    if (p == NULL) {
        exec_policy_close_image(image);
        return -ENOMEM;
    }
    p->image_file = image;              /* closed with its memory */
    /* Its resource group: the one named, else its parent's (or none) -
     * set now, before its program is loaded and its stack mapped, so every
     * page promised to it is counted in the group that will take it back
     * (free_process leaves the group, also when the spawn fails). */
    struct rgroup *joining = group != NULL ? group : parent != NULL ? parent->rgroup : NULL;
    if (joining != NULL) {
        /* Past its process limit, or ending (K1430): nothing starts in it. */
        err = rgroup_member_join(joining);
        if (err < 0) {
            process_discard(p);         /* closes the image too */
            return err;
        }
        rgroup_hold(joining);
        p->rgroup = joining;
        /* Its handle limit: only the first slots of its table, from the
         * start (K1430). */
        uint32_t handles = __atomic_load_n(&joining->handle_limit, __ATOMIC_ACQUIRE);
        if (handles != 0 && handles < HANDLE_TABLE_SIZE)
            p->handles.usable = handles;
        p->handles.group = joining;
        /* Process 1 and the protected services are never killed, so their
         * group can't end them on a limit (review of K1430, L4). */
        if (flags_in & (SPAWN_INIT | SPAWN_PROTECTED | SPAWN_ACCOUNT_SERVICE)) {
            err = rgroup_join_unkillable(joining);
            if (err < 0) {
                process_discard(p);
                return err;
            }
        }
    }
    /* Its page tables count against it and that group from the first
     * (audit MM-3): set before anything is mapped. */
    process_memory_charge_tables(p);

    strlcpy(p->cwd, cwd, sizeof p->cwd);
    strlcpy(p->path, path, sizeof p->path);
    p->command_line_cut = !join_command_line(argv, argc, p->command_line,
                                             sizeof p->command_line);
    p->cred = cred;
    /* Its environment (proc/environment.h): given, its parent's, or its
     * account's default one. */
    if (env != NULL)
        err = env_valid(env->block, env->size, env->count) ? env_copy(env, &p->environment)
                                                           : -EINVAL;
    else if (parent != NULL && parent->cred.uid == cred.uid && parent->cred.gid == cred.gid)
        err = env_copy(&parent->environment, &p->environment);
    else
        err = env_default(&cred, &p->environment);
    if (err < 0) {
        process_discard(p);             /* closes the image too */
        return err;
    }
    /* Its console: the terminal window it is the shell of; none with
     * SPAWN_NO_TERMINAL; else its parent's, or the starting kernel
     * thread's (the kernel tests give a thread a terminal: thread.h).
     * Only the parent itself spawns its children, so parent->terminal
     * can't change under us. */
    p->terminal = shell_of != NULL                ? shell_of
                  : (flags_in & SPAWN_NO_TERMINAL) ? NULL
                  : parent != NULL                ? parent->terminal
                                                  : thread_current()->terminal;
    if (p->terminal != NULL)
        terminal_get(p->terminal);
    p->terminal_shell = shell_of != NULL;
    p->background = (flags_in & SPAWN_BACKGROUND) != 0;    /* K1066 */
    /* `path` is normalised, so "/bin/../disk/x" can't pass for /bin. */
    p->system_program = strncmp(path, "/bin/", 5) == 0;
    p->root_task = root_task;           /* never cleared (SPAWN_ROOT_TASK) */
    /* May it use the network (net/netaccess.h, FR-05): its app's
     * `network` line, read from the folder the hash rule just checked,
     * and its parent's refusal, which its children keep. */
    netaccess_spawn(p, parent, image);
    /* ASLR (process.h): where its stack and its mapped memory go. */
    uint64_t random[2];
    random_bytes(random, sizeof random);
    p->stack_top = USER_STACK_TOP - (random[0] % ASLR_STACK_PAGES) * PAGE_SIZE;
    p->map_base = USER_MAP_START + (random[1] % ASLR_MAP_PAGES) * PAGE_SIZE;
    struct elf_info *elf = kmalloc(sizeof *elf);
    err = elf != NULL ? elf_load_file(p, image, image_size, elf) : -ENOMEM;
    if (err == 0) {
        p->start_entry = elf->entry;
        /* Its main stack: the size its file asks for (process.h, THE MAIN
         * STACK'S SIZE), promised now, given RAM as it is touched. */
        err = process_map_fixed(p, p->stack_top - elf->stack_pages * PAGE_SIZE,
                                elf->stack_pages, VMM_WRITE, REGION_STACK);
    }
    if (err == 0)
        err = push_arguments(p, argv, argc, elf, image);
    kfree(elf);
    if (err == 0 && (flags_in & SPAWN_PROTECTED))
        err = security_protect(p);      /* S4: before its first instruction */
    /* The account service: only the boot image's accountk, by its name. */
    if (err == 0 && (flags_in & SPAWN_ACCOUNT_SERVICE) &&
        (!p->system_program || strcmp(p->path, "/bin/" ACCOUNTS_SERVICE_PROGRAM) != 0))
        err = -EPERM;
    /* The disk service likewise: only the boot image's diskk. */
    if (err == 0 && (flags_in & SPAWN_DISK_SERVICE) &&
        (!p->system_program || strcmp(p->path, "/bin/" DISK_SERVICE_PROGRAM) != 0))
        err = -EPERM;
    if (err < 0) {
        process_discard(p);
        return err;
    }

    /*
     * Its first thread is made now but started only after the process is
     * complete and known (thread_prepare_for_process). Starting it inside
     * the critical section below and relying on "interrupts are off" - as
     * this code once did - is not enough with several CPUs: another CPU
     * could pick the new thread up before p->thread and the thread list
     * were filled in.
     */
    p->priority = process_start_priority(parent != NULL ? process_priority(parent)
                                                        : SCHED_PRIORITY_NORMAL,
                                         p->cred.agent);
    struct thread *t = thread_prepare_for_process(name, process_thread_main, p, p, p->priority);
    if (t == NULL) {
        process_discard(p);
        return -ENOMEM;
    }
    signal_thread_init(t, NULL);        /* a new program: nothing blocked */
    /* K1242: posix_spawn's mask and ignored signals, before the process
     * is known to anyone (nothing can be sent to it yet). */
    if (signals != NULL)
        signal_spawn_apply(p, t, signals->blocked, signals->ignored);
    int account_slot = -1, agent_slot = -1;     /* K861 */

    uint64_t flags = spin_lock_irqsave(&process_lock);
    if (parent != NULL && (parent->state != PROCESS_ALIVE || parent->exiting))
        err = -ESRCH;
    else if ((flags_in & SPAWN_INIT) && init_process != NULL)
        err = -EBUSY;                   /* there is one process 1 */
    else if (spawns_closed)
        err = -ESHUTTINGDOWN;           /* the shutdown's save has begun (audit 13, K1106) */
    else if (total_processes >= PROCESS_MAX_TOTAL || total_threads >= THREADS_MAX_TOTAL ||
             (parent != NULL && parent->child_count >= PROCESS_MAX_CHILDREN))
        err = -EAGAIN;
    else if ((err = account_may_spawn_locked(cred.uid, cred.agent, &account_slot,
                                             &agent_slot)) < 0)
        ;                               /* K861: its account's share is used up */
    /* Its agent stopped or removed meanwhile: not started. Paused: it
     * starts held. Read here, under the process lock, because the agent's
     * pause and stop change its state first and then walk the processes
     * under this lock (security/agents.c): either this one is in the list
     * by then, or it sees the new state. */
    else if (cred.agent != 0 && (err = agent_spawn_check(&cred)) == 0 && agent_paused(cred.agent))
        p->agent_held = true;           /* K980: not undone by SCHED_RESUME */
    if (err < 0) {
        spin_unlock_irqrestore(&process_lock, flags);
        thread_discard_prepared(t);     /* drops its reference to p */
        process_discard(p);
        return err;
    }
    /* Pids are handed out and the process appended to all_processes in
     * the same critical section, so that list is always sorted by pid -
     * process_list() relies on it. */
    p->pid = next_pid++;
    p->handles.owner_pid = p->pid;      /* its POSIX locks (K237) */
    p->start_ms = timer_uptime_ms();
    p->parent = parent;
    /* K437: its parent's input family (process.h), kept for good. */
    p->input_family = parent != NULL ? parent->input_family : 0;
    p->input_family_pending = parent != NULL ? parent->input_family_pending : 0;
    p->group = parent != NULL && !(flags_in & SPAWN_NEW_GROUP) ? parent->group : p->pid;
    p->session_manager = (flags_in & SPAWN_SESSION_MANAGER) != 0;
    p->net_service = (flags_in & SPAWN_NET_SERVICE) != 0;
    p->account_service = (flags_in & SPAWN_ACCOUNT_SERVICE) != 0;
    p->disk_service = (flags_in & SPAWN_DISK_SERVICE) != 0;
    p->service = parent != NULL &&
                 (parent == init_process || (parent->service && !parent->session_manager));
    /* K835: agents start in the background band; a background job's
     * children stay there with it. */
    p->memory_band = p->cred.agent != 0 ||
                     (parent != NULL && parent->memory_band == MEMORY_BAND_BACKGROUND)
                   ? MEMORY_BAND_BACKGROUND : MEMORY_BAND_APPS;
    if (flags_in & SPAWN_INIT)
        init_process = p;
    if (flags_in & SPAWN_HOLD)
        p->references++;                /* the caller's, before anyone sees it */
    if (parent != NULL) {
        list_push_back(&parent->children, &p->sibling_node);
        parent->child_count++;
    }
    list_push_back(&all_processes, &p->all_node);
    total_processes++;
    p->account_slot = (int16_t)account_slot;
    p->agent_slot = (int16_t)agent_slot;
    if (account_slot >= 0)
        account_uses[account_slot].processes++;
    if (agent_slot >= 0)
        agent_uses[agent_slot].processes++;
    account_thread_added_locked(p);             /* its first thread, below */
    /* SPAWN_FOREGROUND: it is the foreground BEFORE its first instruction.
     * Setting it after the spawn would be a race: a program that opens
     * the screen at once (the desktop) could ask before it was allowed,
     * and be refused. */
    if (flags_in & SPAWN_FOREGROUND) {
        handover_give(&foreground_handed, &foreground_pid, p->pid, 0);
        wait_queue_wake_all(&foreground_waiters);
    }
    p->thread = t;
    list_push_back(&p->threads, &t->process_node);
    p->thread_count = 1;
    total_threads++;
    spin_unlock_irqrestore(&process_lock, flags);
    if (flags_in & SPAWN_FOREGROUND) {
        tty_gate_changed();                     /* K1066, as process_set_foreground */
        input_foreground_handed_over(p->pid);   /* as process_set_foreground */
    }

    /* Its standard handles, before its first instruction (its table can
     * only be reached through its own threads). */
    install_std_handles(p, parent, std);
    /* S4: the security service is up (security.h) - known by its pid
     * before its first instruction, so it can't end before it started. */
    if (flags_in & SPAWN_PROTECTED)
        security_service_started(p);
    /* A terminal's shell has the keyboard of its terminal before its
     * first instruction (as SPAWN_FOREGROUND on the screen): its first
     * console calls must not wait for a foreground nobody would give. */
    if (shell_of != NULL)
        terminal_shell_started(shell_of, p->pid);
    thread_start_prepared(t);

    *out = p;
    return 0;
}

int process_spawn_agent(const char *program, const char *const *argv, size_t argc,
                        struct process *parent, const char *cwd, unsigned flags_in,
                        const struct cred *cred_in, const struct spawn_std *std,
                        const struct spawn_env *env, struct rgroup *group, uint32_t agent_in,
                        struct process **out)
{
    return spawn_core(program, argv, argc, parent, cwd, flags_in, cred_in, std, env, group,
                      agent_in, NULL, NULL, out);
}

int process_spawn_signals(const char *program, const char *const *argv, size_t argc,
                          struct process *parent, const char *cwd, unsigned flags_in,
                          const struct cred *cred_in, const struct spawn_std *std,
                          const struct spawn_env *env, struct rgroup *group, uint32_t agent_in,
                          const struct spawn_signals *signals, struct process **out)
{
    return spawn_core(program, argv, argc, parent, cwd, flags_in, cred_in, std, env, group,
                      agent_in, NULL, signals, out);
}

int process_spawn_terminal_shell(const char *program, struct process *parent,
                                 const struct cred *cred, const char *cwd,
                                 struct terminal *terminal, struct process **out)
{
    KASSERT(parent != NULL && terminal != NULL);
    /* No standard handle of the window's (std given, all empty): the
     * shell's console is the terminal, even when the window's program
     * itself was started with its output in a pipe. */
    static const struct spawn_std none;
    const char *slash = strrchr(program, '/');
    const char *argv[] = { slash != NULL ? slash + 1 : program };
    /* SPAWN_HOLD: the caller's reference, taken before anyone (the
     * window's program waiting for any child, the shell ending at once)
     * could let the process go. */
    return spawn_core(program, argv, 1, parent, cwd, SPAWN_HOLD, cred, &none, NULL, NULL,
                      AGENT_INHERIT, terminal, NULL, out);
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
            : wait_queue_wait_idle(&p->exit_waiters, &process_lock, deadline);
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

bool process_claim_collect(struct process *p)
{
    check_process(p);
    uint64_t flags = spin_lock_irqsave(&process_lock);
    bool mine = p->state == PROCESS_ZOMBIE && !p->handle_released && !p->collecting;
    if (mine)
        p->collecting = true;
    spin_unlock_irqrestore(&process_lock, flags);
    return mine;
}

void process_unclaim_collect(struct process *p)
{
    check_process(p);
    uint64_t flags = spin_lock_irqsave(&process_lock);
    p->collecting = false;
    if (p->parent != NULL)
        wait_queue_wake_all(&p->parent->child_waiters);    /* collectable again */
    spin_unlock_irqrestore(&process_lock, flags);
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
    return process_kill_because(p, EXIT_KILLED);
}

int process_kill_because(struct process *p, int code)
{
    check_process(p);
    KASSERT(code != 0);
    uint64_t flags = spin_lock_irqsave(&process_lock);
    int result = -ESRCH;
    if (p == init_process && p->state == PROCESS_ALIVE) {
        result = -EPERM;                /* process 1: only the kernel's end */
    } else if (p->state == PROCESS_ALIVE && p->thread_count > 0) {
        /* The first reason stays (process.h): a later kill only wakes. */
        if (__atomic_load_n(&p->kill_exit_code, __ATOMIC_RELAXED) == 0)
            __atomic_store_n(&p->kill_exit_code, code, __ATOMIC_RELEASE);
        /* Every thread: the first to notice becomes the exiter (process.h). */
        list_for_each(node, &p->threads)
            thread_interrupt(list_entry(node, struct thread, process_node));
        result = 0;
    }
    spin_unlock_irqrestore(&process_lock, flags);
    return result;
}

/* The "vector" syscall_entry stores in a system call's frame
 * (user_entry.asm, SYSCALL_VECTOR). */
#define FRAME_SYSCALL_VECTOR INTERRUPT_FRAME_SYSCALL

/* One thread's state as process_report_threads takes it under the lock. */
struct thread_report {
    uint64_t          id;
    char              name[THREAD_NAME_MAX];
    char              waiting_on[32];
    enum thread_state state;
    uint64_t          vector, rax, rdi, rsi, rdx, rip;
    uint64_t          rbp;              /* 0: running, no trace */
};

/*
 * Copied under process_lock, printed after it (audit 7, K973): up to 256
 * threads' lines and stack traces went to the screen with the global lock
 * held and interrupts off, every other CPU spinning on it meanwhile.
 * The traces are walked afterwards from the saved frame pointers with
 * the fault-safe probes (stacktrace.c), so a thread that ran or ended
 * meanwhile gives a stale trace, never a fault.
 */
void process_report_threads(struct process *p)
{
    check_process(p);
    struct thread_report *r = kmalloc(PROCESS_MAX_THREADS * sizeof *r);
    if (r == NULL) {
        kprintf("Threads of process %ld (%s): no memory for the report\n", (long)p->pid,
                p->name);
        return;
    }
    size_t n = 0;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    uint32_t total = p->thread_count;
    list_for_each(node, &p->threads) {
        if (n == PROCESS_MAX_THREADS)
            break;
        struct thread *t = list_entry(node, struct thread, process_node);
        struct thread_report *e = &r[n++];
        struct wait_queue *queue = __atomic_load_n(&t->waiting_on, __ATOMIC_RELAXED);
        e->id = t->id;
        strlcpy(e->name, t->name, sizeof e->name);
        e->waiting_on[0] = '\0';
        if (queue != NULL && queue->name != NULL)
            strlcpy(e->waiting_on, queue->name, sizeof e->waiting_on);
        e->state = __atomic_load_n(&t->state, __ATOMIC_RELAXED);
        /* The frame at the top of its kernel stack is the program's, from
         * its last entry into the kernel (user_entry.asm builds it). */
        const struct interrupt_frame *frame =
            (const struct interrupt_frame *)(t->stack + t->stack_pages * PAGE_SIZE) - 1;
        e->vector = frame->vector;
        e->rax = frame->rax;
        e->rdi = frame->rdi;
        e->rsi = frame->rsi;
        e->rdx = frame->rdx;
        e->rip = frame->rip;
        /* context_switch saved r15..r12, rbx, rbp, rflags: rbp is the
         * sixth word from where its stack pointer stopped. */
        e->rbp = 0;
        if (e->state != THREAD_RUNNING &&
            probe_read_u64((const uint64_t *)t->saved_rsp + 5, &e->rbp) != 0)
            e->rbp = 0;
    }
    spin_unlock_irqrestore(&process_lock, flags);

    kprintf("Threads of process %ld (%s), %u of them:\n", (long)p->pid, p->name, total);
    for (size_t i = 0; i < n; i++) {
        const struct thread_report *e = &r[i];
        kprintf("  thread %lu '%s': %s%s%s\n", e->id, e->name, thread_state_name(e->state),
                e->waiting_on[0] != '\0' ? ", waiting on " : "", e->waiting_on);
        if (e->vector == FRAME_SYSCALL_VECTOR)
            kprintf("    in system call %lu (%#lx, %#lx, %#lx), from %#lx\n",
                    e->rax, e->rdi, e->rsi, e->rdx, e->rip);
        else
            kprintf("    last entry: vector %lu at %#lx\n", e->vector, e->rip);
        if (e->rbp != 0)
            stacktrace_print(e->rbp);
    }
    kfree(r);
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
    if (target->state != PROCESS_ALIVE || target->exiting)
        result = -ESRCH;                /* finished (exit code not collected),
                                         * or ending already (audit 7, K968) */
    else if (__atomic_load_n(&target->thread, __ATOMIC_ACQUIRE) == NULL)
        result = -EAGAIN;               /* process_spawn hasn't set it yet */
    else if (caller != NULL && !cred_is_root(&caller->cred) &&
             caller->cred.uid != target->cred.uid)
        result = -EPERM;                /* another user's program */
    else if (caller != NULL && !agent_may_touch(&caller->cred, &target->cred))
        result = -EPERM;                /* an agent: only its own programs */
    else if (caller != NULL && target->parent != caller && !in_foreground_locked(caller))
        result = -EPERM;
    else if (target == init_process || (caller != NULL && security_process_protected(target)))
        result = -EPERM;                /* process 1; S4: the security service, even for root */
    else if (target->ended_by == 0)
        target->ended_by = caller != NULL ? caller->pid : -1;   /* the first one counts */
    /* (Read under the lock; recorded after it: agents.h.) */
    bool agent_reach = result == -EPERM && caller != NULL &&
                       !agent_may_touch(&caller->cred, &target->cred);
    struct cred caller_cred = caller != NULL ? caller->cred : CRED_ROOT;
    spin_unlock_irqrestore(&process_lock, flags);
    if (agent_reach)
        agent_touch_refused(&caller_cred, pid, "an end");       /* K889 */

    /* A polite stop (K3): SIGTERM, a kill after the grace period. It can
     * still find the program finished (it exited in the meantime): then
     * -ESRCH, as above. */
    if (result == 0)
        result = signal_polite_stop(target, caller != NULL ? caller->pid : 0);
    if (result == 0 && caller != NULL)     /* root ending another's (finding 15) */
        signal_log_cross_account(caller, target, "asked to stop");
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

/*
 * Thread `t` leaves `p` for good (process_lock held): it will never run
 * program code again. Joiners (THREAD_JOIN, SYS_HANDLE_WAIT on its
 * handle) and an exiter waiting for the others are told.
 */
static void leave_locked(struct process *p, struct thread *t, int exit_code)
{
    KASSERT(t->process == p && list_node_linked(&t->process_node));
    list_remove(&t->process_node);
    p->thread_count--;
    total_threads--;
    account_thread_left_locked(p);
    p->ended_threads_ns += thread_cpu_time_ns(t);
    p->ended_wakeups += __atomic_load_n(&t->wakeups, __ATOMIC_RELAXED);
    p->ended_timer_wakeups += __atomic_load_n(&t->timer_wakeups, __ATOMIC_RELAXED);
    t->exit_code = exit_code;
    __atomic_store_n(&t->left_process, true, __ATOMIC_RELEASE);
    wait_queue_wake_all(&p->threads_changed);
    poll_notify(t);                     /* the thread handle's poll key */
    /* A signal for the whole program it would have taken: another may
     * (unless the program is ending). Its own queued ones go. */
    signal_thread_left_locked(p, t);
}

/*
 * Process 1 is ending (process.h): with the tests' hook, the hook hears
 * of it and process 1 is forgotten; otherwise the kernel stops. A crash
 * has printed its report already (process_crash, before process_exit);
 * the panic repeats where it was.
 */
static void init_ending(struct process *p, int exit_code)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    bool is_init = p == init_process;
    void (*hook)(int) = init_test_hook;
    if (is_init && hook != NULL)
        init_process = NULL;
    spin_unlock_irqrestore(&process_lock, flags);
    if (!is_init)
        return;
    if (hook != NULL) {
        hook(exit_code);
        return;
    }
    char trace[PROCESS_CRASH_TRACE_MAX];
    if (EXIT_IS_CRASH(exit_code) && process_last_crash(p->pid, trace, sizeof trace))
        panic("process 1 (%s) crashed (exception %d) at %s\n"
              "  Nothing supervises the services any more, and nothing can switch the\n"
              "  computer off cleanly: the kernel stops (docs/SERVICES.md section 2).",
              p->name, EXIT_CRASH_VECTOR(exit_code), trace);
    panic("process 1 (%s) ended with exit code %d\n"
          "  Nothing supervises the services any more, and nothing can switch the\n"
          "  computer off cleanly: the kernel stops (docs/SERVICES.md section 2).",
          p->name, exit_code);
}

/* Tests (K1560): called by an ending process right after it handed its
 * children on (process_exit, step 3), with no lock held. */
static void (*orphans_test_hook)(struct process *p);

void process_orphans_test_hook(void (*hook)(struct process *p))
{
    __atomic_store_n(&orphans_test_hook, hook, __ATOMIC_RELEASE);
}

bool process_orphans_test_hook_disarm(void)
{
    return __atomic_exchange_n(&orphans_test_hook, NULL, __ATOMIC_ACQ_REL) != NULL;
}

void process_exit(int exit_code)
{
    struct process *p = process_current();
    struct thread *self = thread_current();
    KASSERT(p != NULL);
    check_process(p);
    sched_assert_may_block();
    init_ending(p, exit_code);          /* process 1: the kernel stops */

    /*
     * 0. The exit group (process.h). If another thread is already ending
     *    the program, this one only leaves. Otherwise this thread is the
     *    exiter: it tells every other thread to stop and waits until they
     *    have all left - each passes through process_return_to_user_check
     *    and comes back here. The wait is not interruptible: a kill while
     *    we wait changes nothing, the program is ending already.
     */
    uint64_t flags = spin_lock_irqsave(&process_lock);
    if (p->exiting) {
        leave_locked(p, self, EXIT_KILLED);
        spin_unlock_irqrestore(&process_lock, flags);
        thread_exit(EXIT_KILLED);
    }
    p->exiting = true;
    list_for_each(node, &p->threads) {
        struct thread *t = list_entry(node, struct thread, process_node);
        if (t != self)
            thread_interrupt(t);
    }
    while (p->thread_count > 1)
        wait_queue_wait(&p->threads_changed, &process_lock, WAIT_FOREVER);
    spin_unlock_irqrestore(&process_lock, flags);
    /* A polite stop waiting to become a kill: not needed any more. */
    signal_process_exiting(p);
    /* Lines it logged over its rate limit, not reported yet (K144). */
    program_log_process_ended(p);
    /* S4: the security service is gone - requests waiting for it fail
     * now, not when its memory is freed. */
    if (security_process_protected(p) && !p->account_service)
        security_service_ended(p, exit_code);
    /* The account service is gone: requests in flight fail now. */
    if (p->account_service)
        accounts_service_ended(p);
    /* The network service is gone: its events stop (net/service.c). */
    if (p->net_service)
        net_service_process_ended(p);
    /* The disk service is gone: plugged sticks wait (fs/diskservice.c). */
    if (p->disk_service)
        disk_service_process_ended(p);

    /* A console mode it set (raw, no echo) goes back to the one before,
     * however it ended - before its parent (the shell) hears it ended. */
    console_mode_process_ended(p);
    /* A keyboard handed to it goes back to the shell that handed it over
     * (CONSOLE_FOREGROUND_SET) - also before the shell hears of the end,
     * so the shell can read its next line at once. */
    foreground_process_ended(p);
    /* Text it showed for the screen only (the recovery key) does not stay
     * for the next person to page back to (K1220). */
    if (__atomic_load_n(&p->secret_on_screen, __ATOMIC_ACQUIRE))
        console_forget_secrets();

    /* 1. Close every handle: ports it receives on die, objects it was the
     *    last user of are freed. */
    handle_table_close_all(&p->handles);
    vfs_lock_release_program(p);        /* POSIX locks left by a race (K237) */

    /* 2. Its memory. First leave its address space (we are running on
     *    it!), so that from now on the scheduler gives this thread the
     *    kernel's page tables. */
    flags = irq_save();
    struct address_space *space = p->space;
    p->space = NULL;
    vmm_activate(NULL);
    irq_restore(flags);
    process_free_all_memory(p);
    vmm_space_destroy(space);

    /* 3. Its children. With a process 1 they become its children: it
     *    collects them (SYS_WAIT, pid -1), and gets SIGCHLD now for those
     *    that already ended. Without one (or if this IS process 1, ending
     *    under the tests' hook) they carry on without a parent; nobody
     *    will collect their exit codes, so they are freed as soon as they
     *    finish. */
    struct list_node orphans = LIST_INIT(orphans);
    struct process *adopter = NULL;
    int64_t ended_child = 0;
    int ended_code = 0;
    flags = spin_lock_irqsave(&process_lock);
    struct process *init = init_process;
    if (init != NULL && init != p && init->state == PROCESS_ALIVE && !init->exiting)
        adopter = init;
    bool had_children = !list_empty(&p->children);
    /* K1066 (fresh review): its children's walk to the screen's
     * foreground goes through it now, and through the adopter after. Who
     * may read the screen changes only if either is in front; any other
     * exit (most of them) must not move the screen's gate, or every
     * waiting screen reader gets a spurious -ESTALE. */
    bool screen_front_changes = had_children &&
        (in_foreground_locked(p) || (adopter != NULL && in_foreground_locked(adopter)));
    while (!list_empty(&p->children)) {
        struct list_node *node = list_pop_front(&p->children);
        struct process *child = list_entry(node, struct process, sibling_node);
        p->child_count--;
        if (adopter == NULL) {
            /*
             * K1560: let it go HERE, under the lock, as process_release
             * would - never later from a list of our own. A terminal's
             * shell collects itself when it ends (step 4): ending at this
             * moment (we closed its terminal in step 1), it could release
             * itself while it sat on that list, or between our taking it
             * off and our release - and then we released a descriptor its
             * last reference had freed ("process descriptor ... is
             * corrupted", found by the system-call fuzzer). Marked
             * released now, it no longer collects itself; one it has
             * claimed already (collecting) is its claimer's to release.
             * Only our own threads could claim it otherwise (SYS_WAIT),
             * and they are all gone (step 0).
             */
            child->parent = NULL;
            if (child->collecting)
                continue;
            KASSERT(!child->handle_released);   /* released = off our list */
            child->handle_released = true;
            if (put_locked(child))
                list_push_back(&orphans, node); /* the last reference: freed below */
            continue;
        }
        child->parent = adopter;
        list_push_back(&adopter->children, node);
        adopter->child_count++;
        if (child->state == PROCESS_ZOMBIE) {
            ended_child = child->pid;
            ended_code = child->exit_code;
        }
    }
    if (adopter != NULL && ended_child != 0) {
        /* SIGCHLD first, under the same lock (see step 4). */
        signal_child_ended_locked(adopter, ended_child, ended_code);
        wait_queue_wake_all(&adopter->child_waiters);
    }
    spin_unlock_irqrestore(&process_lock, flags);
    /* K1066: its children's line to the foreground went through it, and
     * now doesn't: a console reader among them that already waits for
     * keys checks again whether it is still in front. */
    if (screen_front_changes)
        tty_gate_changed();
    if (had_children && p->terminal != NULL)
        terminal_gate_changed(p->terminal);     /* that terminal's own gate */
    /* Tests (K1560): every child is handed on by now. */
    void (*orphans_hook)(struct process *) = __atomic_load_n(&orphans_test_hook,
                                                             __ATOMIC_ACQUIRE);
    if (orphans_hook != NULL)
        orphans_hook(p);
    /* Orphans whose last reference we held: nobody else can reach them
     * (off every list, no references), so the list is ours alone. */
    struct list_node *node;
    while ((node = list_pop_front(&orphans)) != NULL)
        free_process(list_entry(node, struct process, sibling_node));

    /* 4. Become a zombie: record the exit code and tell anyone waiting -
     *    the parent also with SIGCHLD (ignored unless it has a handler).
     *    The SIGCHLD goes in the same hold of the lock (K280): sent after
     *    it, a parent on another processor could collect this child, go
     *    on, and block SIGCHLD for a later child before this one's
     *    arrived - then counting one SIGCHLD too many. It even goes
     *    before the state changes, which process_has_ended reads without
     *    the lock. */
    flags = spin_lock_irqsave(&process_lock);
    leave_locked(p, self, exit_code);
    p->exit_code = exit_code;
    p->end_ms = timer_uptime_ms();
    struct process *parent = p->parent;
    /* A terminal's shell is the kernel's to collect (below): its parent,
     * the window's program, did not start it and hears nothing. */
    if (parent != NULL && !p->terminal_shell)
        signal_child_ended_locked(parent, p->pid, exit_code);
    __atomic_store_n(&p->state, PROCESS_ZOMBIE, __ATOMIC_RELEASE);
    wait_queue_wake_all(&p->exit_waiters);
    if (parent != NULL)
        wait_queue_wake_all(&parent->child_waiters);
    spin_unlock_irqrestore(&process_lock, flags);
    poll_notify(p);                     /* process handles (SYS_PROCESS) */
    /* The terminal's shell: collected here, so a window that opens and
     * closes tabs all day never fills its child list with ended shells.
     * Claimed first, as SYS_WAIT does: a parent waiting for any child
     * (or process 1, after an adoption) may take it at the same moment,
     * and then that one lets it go. Our own thread's reference keeps the
     * descriptor until the scheduler frees the stack (step 5). */
    if (p->terminal_shell && process_claim_collect(p))
        process_release(p);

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

/* The last crash's place and callers, for the tests. */
static struct spinlock last_crash_lock = SPINLOCK_INIT("last crash");
static int64_t last_crash_pid;
static char    last_crash_trace[PROCESS_CRASH_TRACE_MAX];

bool process_last_crash(int64_t pid, char *trace, size_t size)
{
    uint64_t flags = spin_lock_irqsave(&last_crash_lock);
    bool found = pid == last_crash_pid && size > 0;
    if (found)
        ksnprintf(trace, size, "%s", last_crash_trace);
    spin_unlock_irqrestore(&last_crash_lock, flags);
    return found;
}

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
 * The caller of a function that has no frame of its own (K44).
 *
 * The frame-pointer chain only has the functions that ran "push rbp;
 * mov rbp, rsp". The compiler leaves that out of LEAF functions (ones
 * that call nothing - and GCC does so even with -fno-omit-frame-pointer),
 * and with shrink-wrapping it runs it only on the paths that make a
 * call. A crash is often in exactly such a function: then rbp still
 * describes its CALLER's frame, and the walk below would start with the
 * caller's caller - a thread crashing in the function given to
 * thread_create() listed nobody at all, since its caller is the start
 * function, whose frame ends the chain.
 *
 * In such a function nothing has been pushed (it has no frame to need),
 * so the word at rsp is its return address. It is believed only if it
 * really looks like one: an address inside the program, right after a
 * call instruction - a direct call to this very function, or an
 * indirect one (through a register or memory: function pointers). And
 * not when the function's first bytes are the frame set-up and it is
 * past them: then the chain already has it.
 */
static bool frameless_return_address(const struct process *p, const struct interrupt_frame *frame,
                                     uint64_t *out)
{
    const void *image;
    size_t image_size;
    struct elf_symbol here, there;     /* the crashed function, the caller */
    if (!program_find(p->name, &image, &image_size) ||
        !elf_symbol_lookup(image, image_size, frame->rip, &here))
        return false;
    uint8_t prologue[4];
    static const uint8_t frame_setup[4] = { 0x55, 0x48, 0x89, 0xe5 };  /* push rbp; mov rbp, rsp */
    if (here.offset >= 1 && copy_from_user(prologue, (const void *)here.start, 4) == 0 &&
        memcmp(prologue, frame_setup, 4) == 0)
        return false;

    uint64_t ret;
    if ((frame->rsp & 7) != 0 || frame->rsp >= USER_SPACE_END - 8 ||
        copy_from_user(&ret, (const void *)frame->rsp, sizeof ret) != 0 ||
        ret < 8 || ret >= USER_SPACE_END || !elf_symbol_lookup(image, image_size, ret, &there))
        return false;
    uint8_t before[7];                  /* the bytes just before it */
    if (copy_from_user(before, (const void *)(ret - 7), sizeof before) != 0)
        return false;
    /* call rel32: E8 and the distance from `ret` to the callee. */
    if (before[2] == 0xE8) {
        int32_t distance;
        memcpy(&distance, &before[3], sizeof distance);
        if (ret + (uint64_t)(int64_t)distance == here.start) {
            *out = ret;
            return true;
        }
    }
    /* call r/m64 (function pointers): FF, a ModRM byte with reg = 2, and
     * whatever address bytes the ModRM asks for. Where the FF would be
     * for each possible length, see if the bytes there make a call of
     * exactly that length. */
    for (int at = 5; at >= 0; at--) {
        if (before[at] != 0xFF)
            continue;
        uint8_t modrm = before[at + 1];
        uint8_t mod = modrm >> 6, rm = modrm & 7;
        if (((modrm >> 3) & 7) != 2)
            continue;
        int length;
        if (mod == 3)
            length = 2;                                 /* call reg            */
        else if (mod == 0 && rm == 5)
            length = 6;                                 /* call [rip+disp32]   */
        else if (rm == 4 && at + 2 > 6)
            continue;                                   /* SIB byte not here   */
        else if (mod == 0)
            length = rm == 4 ? ((before[at + 2] & 7) == 5 ? 7 : 3) : 2;
        else if (mod == 1)
            length = rm == 4 ? 4 : 3;                   /* + disp8             */
        else
            length = rm == 4 ? 7 : 6;                   /* + disp32            */
        if (at + length == 7) {
            *out = ret;
            return true;
        }
    }
    return false;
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
    /* With several threads, say which one: its id (THREAD_SELF). */
    char thread_text[48] = "";
    struct thread *self = thread_current();
    uint32_t threads = __atomic_load_n(&p->thread_count, __ATOMIC_RELAXED);
    if (threads > 1 || self != p->thread)
        ksnprintf(thread_text, sizeof thread_text, " in thread %lu (of %u)", self->id, threads);
    kprintf("\n[process %ld '%s' crashed%s: %s", p->pid, p->name, thread_text,
            exception_name(frame->vector));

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
    /* The chain ends where the program's first frame saved rbp = 0 with
     * a return address of 0: crt0 clears rbp before calling main, and
     * the kernel starts a SYS_THREAD thread with rbp = 0 and a zero
     * return address under its stack (syscall_thread.c), so a thread's
     * list ends with its start function, cleanly. */
    char trace[PROCESS_CRASH_TRACE_MAX];
    size_t used = (size_t)ksnprintf(trace, sizeof trace, "%s", where);
    uint64_t rbp = frame->rbp;
    uint64_t leaf_return = 0;
    frameless_return_address(p, frame, &leaf_return);
    for (int i = 0; i < USER_TRACE_FRAMES; i++) {
        uint64_t pair[2];               /* saved rbp, return address */
        if (leaf_return != 0) {
            /* The frameless function's caller first; rbp is that
             * caller's frame, walked next. */
            pair[1] = leaf_return;
            leaf_return = 0;
            char caller[96];
            user_symbol(p, pair[1] - 1, caller, sizeof caller);
            kprintf("\n  called from %p in %s", (void *)(pair[1] - 1), caller);
            if (used < sizeof trace)
                used += (size_t)ksnprintf(trace + used, sizeof trace - used, " < %s", caller);
            continue;
        }
        if (rbp == 0 || (rbp & 7) != 0 || rbp >= USER_SPACE_END ||
            copy_from_user(pair, (const void *)rbp, sizeof pair) != 0 || pair[1] == 0)
            break;
        char caller[96];
        user_symbol(p, pair[1] - 1, caller, sizeof caller);
        kprintf("\n  called from %p in %s", (void *)(pair[1] - 1), caller);
        if (used < sizeof trace)
            used += (size_t)ksnprintf(trace + used, sizeof trace - used, " < %s", caller);
        if (pair[0] <= rbp)
            break;                      /* not going up the stack: corrupted */
        rbp = pair[0];
    }
    kprintf("\n  only this program was ended]\n");

    klog_warn("Program '%s' (process %ld) crashed%s: %s at %s%s%s", p->name, p->pid,
              thread_text, exception_name(frame->vector), where, cause[0] ? "; " : "", cause);
    if (strchr(trace, '<') != NULL)
        klog_detail("Called from: %s", strchr(trace, '<') + 2);
    uint64_t flags = spin_lock_irqsave(&last_crash_lock);
    last_crash_pid = p->pid;
    memcpy(last_crash_trace, trace, sizeof trace);
    spin_unlock_irqrestore(&last_crash_lock, flags);

    process_exit(EXIT_CRASHED(frame->vector));
}

void process_return_to_user_check(struct interrupt_frame *frame)
{
    struct thread *t = thread_current();
    struct process *p = t->process;
    if (p == NULL)
        return;
    if (!t->stop_requested && !__atomic_load_n(&p->suspended, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&p->agent_held, __ATOMIC_ACQUIRE) &&
        !(t->signal_pending && frame != NULL) && !rgroup_throttled(p->rgroup) &&
        !rgroup_ending(p->rgroup))
        return;
    /* Both cases may sleep. The interrupt-return path calls us with
     * interrupts off (the interrupt itself is over by now); put them back
     * the way they were before going on to the program. */
    bool were_enabled = interrupts_enabled();
    interrupts_enable();
    if (!t->stop_requested) {
        /* Suspended (SCHED_SUSPEND): wait for SCHED_RESUME - or a kill,
         * which interrupts this wait. Held by its agent's pause: wait for
         * the agent's resume, which only the person gives (K980). */
        uint64_t flags = spin_lock_irqsave(&process_lock);
        while ((p->suspended || p->agent_held) && !t->stop_requested)
            wait_queue_wait_killable(&p->resume_waiters, &process_lock, WAIT_FOREVER);
        spin_unlock_irqrestore(&process_lock, flags);
    }
    /* Its resource group used its CPU share for this period: wait for the
     * next one (sched/rgroup.h). Here, in user mode's doorway, it holds
     * no lock and is in the middle of nothing in the kernel. */
    if (!t->stop_requested && rgroup_throttled(p->rgroup))
        rgroup_wait_for_period(p->rgroup);
    /* Its resource group passed a limit that ends it (K1430, END ON
     * LIMIT): the first member here kills every member - itself too -
     * with the kernel's authority; process 1 sees the service end and
     * asks the group which limit it was. */
    if (!t->stop_requested && rgroup_ending(p->rgroup) && rgroup_take_end(p->rgroup)) {
        struct cred kernel = CRED_ROOT;
        process_rgroup_kill(p->rgroup, &kernel, 0);
    }
    if (t->stop_requested) {
        int code = __atomic_load_n(&p->kill_exit_code, __ATOMIC_ACQUIRE);
        process_exit(code != 0 ? code : EXIT_KILLED);
    }
    /* Signals (proc/signal.h): run a handler, or end the program. */
    if (t->signal_pending && frame != NULL)
        signal_deliver(frame);
    if (!were_enabled)
        interrupts_disable();
}

/* ------------------------------------------------------------- threads -- */

int process_thread_add(struct process *p, uint64_t entry, uint64_t argument,
                       uint64_t stack_top, uint64_t tls, struct thread **out)
{
    check_process(p);
    struct thread *t = thread_prepare_for_process(p->name, process_user_thread_main, NULL, p,
                                                  process_priority(p));
    if (t == NULL)
        return -ENOMEM;
    t->user_entry = entry;
    t->user_stack = stack_top;
    t->user_argument = argument;
    t->fs_base = tls;
    signal_thread_init(t, thread_current());    /* its creator's mask */

    int err = 0;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    if (p->state != PROCESS_ALIVE || p->exiting)
        err = -ESRCH;
    else if (p->thread_count >= PROCESS_MAX_THREADS || total_threads >= THREADS_MAX_TOTAL ||
             !account_may_add_thread_locked(p))
        err = -EAGAIN;
    if (err == 0) {
        /* The priority is read again under the lock: process_set_priority
         * walks the thread list under it, so either it saw this thread or
         * this thread sees its new value. */
        t->priority = p->priority;
        list_push_back(&p->threads, &t->process_node);
        p->thread_count++;
        total_threads++;
        account_thread_added_locked(p);
    }
    spin_unlock_irqrestore(&process_lock, flags);
    if (err < 0) {
        thread_discard_prepared(t);
        return err;
    }
    *out = t;
    return 0;
}

void process_thread_start(struct thread *t)
{
    /* An exiter may already have interrupted it: then its first act
     * (process_user_thread_main) is to leave. */
    thread_start_prepared(t);
}

void process_thread_abandon(struct process *p, struct thread *t)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    list_remove(&t->process_node);
    p->thread_count--;
    total_threads--;
    account_thread_left_locked(p);
    /* Signals queued for it alone go with it (audit 7, K967: a record
     * keyed by the freed descriptor stayed, charged, until the program
     * ended - and a later thread at the same address inherited it). */
    signal_thread_left_locked(p, t);
    wait_queue_wake_all(&p->threads_changed);   /* an exiter may be counting */
    spin_unlock_irqrestore(&process_lock, flags);
    thread_discard_prepared(t);
}

void process_thread_exit(int exit_code)
{
    struct process *p = process_current();
    struct thread *self = thread_current();
    KASSERT(p != NULL);
    uint64_t flags = spin_lock_irqsave(&process_lock);
    if (!p->exiting && p->thread_count == 1) {
        /* The last thread: the program ends with this exit code - its low
         * 8 bits, as SYS_EXIT passes them: codes above 255 are the
         * kernel's own ("killed", "crashed"), never a program's to give
         * (G4 review: THREAD_EXIT passed them on whole). A joiner of a
         * thread that is not the last still sees the full value. */
        spin_unlock_irqrestore(&process_lock, flags);
        process_exit(exit_code & 0xff);
    }
    leave_locked(p, self, exit_code);
    spin_unlock_irqrestore(&process_lock, flags);
    thread_exit(exit_code);
}

int process_thread_join(struct process *p, struct thread *t, int *exit_code, uint64_t deadline)
{
    check_process(p);
    uint64_t flags = spin_lock_irqsave(&process_lock);
    int result = 0;
    while (!t->left_process) {
        if (deadline != WAIT_FOREVER && timer_ticks() >= deadline) {
            result = -ETIMEDOUT;
            break;
        }
        result = wait_queue_wait_interruptible(&p->threads_changed, &process_lock, deadline);
        if (result == -EINTR)
            break;
        result = 0;                     /* some thread left: look again */
    }
    if (result == 0 && exit_code != NULL)
        *exit_code = t->exit_code;
    spin_unlock_irqrestore(&process_lock, flags);
    return result;
}

uint32_t process_thread_count(struct process *p)
{
    check_process(p);
    uint64_t flags = spin_lock_irqsave(&process_lock);
    uint32_t count = p->state == PROCESS_ALIVE ? p->thread_count : 0;
    spin_unlock_irqrestore(&process_lock, flags);
    return count;
}

/* ---------------------------------------------- priorities, suspending -- */

uint8_t process_priority(struct process *p)
{
    check_process(p);
    uint64_t flags = spin_lock_irqsave(&process_lock);
    uint8_t priority = p->priority;
    spin_unlock_irqrestore(&process_lock, flags);
    return priority;
}

uint8_t process_start_priority(uint8_t parent_priority, uint32_t agent)
{
    /* K859: an agent's program never starts above NORMAL - not when a
     * service at a higher priority starts it for the agent (an agent
     * itself may only lower, and above NORMAL is a root person's). */
    if (agent != 0 && parent_priority > SCHED_PRIORITY_NORMAL)
        return SCHED_PRIORITY_NORMAL;
    return parent_priority;
}

int process_set_priority(struct process *p, uint8_t priority)
{
    return process_set_priority_checked(p, priority, false);
}

int process_set_priority_checked(struct process *p, uint8_t priority, bool only_lower)
{
    check_process(p);
    KASSERT(priority < SCHED_PRIORITY_LEVELS);
    uint64_t flags = spin_lock_irqsave(&process_lock);
    int result = -ESRCH;
    /* K859: "only lower" is compared with the priority as it is under the
     * same lock as the change: a person lowering it at the same instant
     * can't be undone by an agent that read the old value. */
    if (p->state == PROCESS_ALIVE && only_lower && priority > p->priority) {
        result = -EPERM;
    } else if (p->state == PROCESS_ALIVE) {
        p->priority = priority;
        list_for_each(node, &p->threads)
            thread_set_priority(list_entry(node, struct thread, process_node), priority);
        result = 0;
    }
    spin_unlock_irqrestore(&process_lock, flags);
    return result;
}

/*
 * THREAD_SET_NAME / THREAD_GET_NAME (K587; abi/thread.h). The thread is
 * looked up among p's own threads under process_lock, which keeps it
 * there (a thread leaves its program's list under the same lock), so an
 * id can never reach another program's thread, or a freed one.
 *
 * The readers of a name - crash reports (no lock: they must work with
 * damaged structures), the scheduler's lists (its own lock), the wake-up
 * list (process_lock) - copy the 32 bytes as text. Its last byte is '\0'
 * from the thread's start (kzalloc, then strlcpy of at most 31 bytes) and
 * is never written here, so a reader always finds the end of the text;
 * the bytes before it are stored one by one, so a reader on another CPU
 * may at worst see a mix of the old name and the new one for that moment:
 * text, never a run past the field.
 */
int process_thread_name(struct process *p, uint64_t tid, const char *set, char *get)
{
    check_process(p);
    KASSERT((set == NULL) != (get == NULL));
    struct thread *self = thread_current();
    uint64_t flags = spin_lock_irqsave(&process_lock);
    struct thread *t = NULL;
    if (tid == 0 || tid == self->id) {
        t = self->process == p ? self : NULL;
    } else {
        list_for_each(node, &p->threads) {
            struct thread *each = list_entry(node, struct thread, process_node);
            if (each->id == tid && each->state != THREAD_DEAD)
                t = each;
        }
    }
    if (t != NULL) {
        for (size_t i = 0; i + 1 < THREAD_NAME_MAX; i++) {
            if (set != NULL)
                __atomic_store_n(&t->name[i], set[i], __ATOMIC_RELAXED);
            else
                get[i] = __atomic_load_n(&t->name[i], __ATOMIC_RELAXED);
        }
        if (get != NULL)
            get[THREAD_NAME_MAX - 1] = '\0';
    }
    spin_unlock_irqrestore(&process_lock, flags);
    return t != NULL ? 0 : -ESRCH;
}

size_t process_thread_names(struct process *p, char (*out)[THREAD_NAME_MAX], size_t max)
{
    check_process(p);
    size_t n = 0;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    list_for_each(node, &p->threads) {
        struct thread *each = list_entry(node, struct thread, process_node);
        if (each->state == THREAD_DEAD || n == max)
            continue;
        for (size_t i = 0; i + 1 < THREAD_NAME_MAX; i++)
            out[n][i] = __atomic_load_n(&each->name[i], __ATOMIC_RELAXED);
        out[n][THREAD_NAME_MAX - 1] = '\0';
        n++;
    }
    spin_unlock_irqrestore(&process_lock, flags);
    return n;
}

int process_set_suspended(struct process *p, bool suspended)
{
    check_process(p);
    uint64_t flags = spin_lock_irqsave(&process_lock);
    int result = -ESRCH;
    if (p->state == PROCESS_ALIVE) {
        __atomic_store_n(&p->suspended, suspended, __ATOMIC_RELEASE);
        if (suspended) {
            /* Threads running on other CPUs right now stop at once (the
             * kick's interrupt returns through process_return_to_user_check);
             * the others stop the next time they would run program code. */
            list_for_each(node, &p->threads)
                thread_kick(list_entry(node, struct thread, process_node));
        } else {
            wait_queue_wake_all(&p->resume_waiters);
        }
        result = 0;
    }
    spin_unlock_irqrestore(&process_lock, flags);
    return result;
}

int process_set_agent_held(struct process *p, bool held)
{
    check_process(p);
    uint64_t flags = spin_lock_irqsave(&process_lock);
    int result = -ESRCH;
    /* A hold only while its agent still reads PAUSED, decided under the
     * process lock as spawn decides (audit 8 review): the pause walks the
     * programs outside the agent's state lock, so a stop and a new start
     * in between leave an ACTIVE agent whose program the walk would
     * otherwise hold for ever (its resume answers "not paused"). */
    if (held && p->state == PROCESS_ALIVE && !agent_paused(p->cred.agent))
        result = -EALREADY;
    else if (p->state == PROCESS_ALIVE) {
        __atomic_store_n(&p->agent_held, held, __ATOMIC_RELEASE);
        if (held) {
            list_for_each(node, &p->threads)
                thread_kick(list_entry(node, struct thread, process_node));
        } else {
            wait_queue_wake_all(&p->resume_waiters);
        }
        result = 0;
    }
    spin_unlock_irqrestore(&process_lock, flags);
    return result;
}

bool process_is_suspended(struct process *p)
{
    check_process(p);
    return __atomic_load_n(&p->suspended, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&p->agent_held, __ATOMIC_ACQUIRE);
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

size_t process_ending_count(void)
{
    size_t count = 0;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    list_for_each(node, &all_processes) {
        const struct process *p = list_entry(node, struct process, all_node);
        if (p->state == PROCESS_ALIVE &&
            (p->exiting || __atomic_load_n(&p->kill_exit_code, __ATOMIC_RELAXED) != 0))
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

/* The CPU time of `p` in ns (process lock held): that of the threads that
 * have left (added up as each left) plus that of the threads still in the
 * list, including a running one's current turn (sched.c). A thread in the
 * list has not left yet, so its descriptor is valid while we hold the
 * lock (it leaves under it). */
static uint64_t process_cpu_time_locked(const struct process *p)
{
    uint64_t ns = p->ended_threads_ns;
    list_for_each(tnode, &p->threads)
        ns += thread_cpu_time_ns(list_entry(tnode, struct thread, process_node));
    return ns;
}

uint64_t process_cpu_time_ns(struct process *p)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    uint64_t ns = process_cpu_time_locked(p);
    spin_unlock_irqrestore(&process_lock, flags);
    return ns;
}

/* ------------------------------------------------------ the power kit -- */

uint64_t process_energy_round(uint64_t energy_uj, uint64_t busy_ns, uint64_t *programs_ns,
                              uint64_t *ended_ns, uint64_t *whole_ns)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    /* Pass 1: each program's CPU time since the last round. Zombies too:
     * their time is final, and a last stretch may be in it. */
    uint64_t sum = 0;
    list_for_each(node, &all_processes) {
        struct process *p = list_entry(node, struct process, all_node);
        uint64_t cpu = process_cpu_time_locked(p);
        uint64_t d = cpu > p->energy_mark_ns ? cpu - p->energy_mark_ns : 0;
        p->energy_round_ns = d;
        if (cpu > p->energy_mark_ns)
            p->energy_mark_ns = cpu;
        sum += d;
    }
    uint64_t ended = energy_ended_ns;
    energy_ended_ns = 0;
    uint64_t whole = busy_ns > sum + ended ? busy_ns : sum + ended;
    /* Pass 2: the shares. */
    uint64_t given = 0;
    if (energy_uj != 0 && whole != 0) {
        list_for_each(node, &all_processes) {
            struct process *p = list_entry(node, struct process, all_node);
            uint64_t share = power_share(energy_uj, p->energy_round_ns, whole);
            p->energy_uj += share;
            if (p->rgroup != NULL)
                rgroup_charge_energy(p->rgroup, share);
            given += share;
        }
    }
    spin_unlock_irqrestore(&process_lock, flags);
    *programs_ns = sum;
    *ended_ns = ended;
    *whole_ns = whole;
    return given;
}

/* A process's threads' wake-ups, those that left included (lock held). */
static void wakeups_locked(const struct process *p, uint64_t *all, uint64_t *timer)
{
    uint64_t w = p->ended_wakeups, tw = p->ended_timer_wakeups;
    list_for_each(tnode, &p->threads) {
        const struct thread *t = list_entry(tnode, struct thread, process_node);
        w += __atomic_load_n(&t->wakeups, __ATOMIC_RELAXED);
        tw += __atomic_load_n(&t->timer_wakeups, __ATOMIC_RELAXED);
    }
    *all = w;
    *timer = tw;
}

void process_energy_snapshot(struct hwinfo_app_energy *out, uint32_t uid, bool all)
{
    /* The groups of the listed programs, by pointer while the lock is
     * held (each member holds a reference to its group). */
    struct rgroup *groups[HWINFO_GROUPS_MAX];
    uint32_t group_count = 0;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    list_for_each(node, &all_processes) {
        const struct process *p = list_entry(node, struct process, all_node);
        if (!visible(p))
            continue;
        out->total++;
        uint64_t cpu = process_cpu_time_locked(p), w, tw;
        wakeups_locked(p, &w, &tw);
        if (!all && p->cred.uid != uid) {
            out->others_uj += p->energy_uj;
            out->others_cpu_ns += cpu;
            out->others_wakeups += w;
            continue;
        }
        if (out->count == HWINFO_APPS_MAX) {
            out->h.flags |= HWINFO_FLAG_TRUNCATED;
            continue;
        }
        struct hwinfo_app_energy_entry *e = &out->apps[out->count++];
        e->pid = p->pid;
        e->uid = p->cred.uid;
        e->threads = p->thread_count;
        memcpy(e->name, p->name, sizeof e->name < sizeof p->name ? sizeof e->name : sizeof p->name);
        e->name[sizeof e->name - 1] = '\0';
        e->cpu_ns = cpu;
        e->energy_uj = p->energy_uj;
        e->wakeups = w;
        e->timer_wakeups = tw;
        if (p->rgroup != NULL) {
            e->group_id = p->rgroup->id;
            strlcpy(e->group, p->rgroup->name, sizeof e->group);
            uint32_t g = 0;
            while (g < group_count && groups[g] != p->rgroup)
                g++;
            if (g == group_count && group_count < HWINFO_GROUPS_MAX)
                groups[group_count++] = p->rgroup;
        }
    }
    for (uint32_t g = 0; g < group_count; g++) {
        struct rgroup_stats st;
        rgroup_get_stats(groups[g], &st);      /* atomic loads, no lock */
        struct hwinfo_group_energy *ge = &out->groups[g];
        ge->id = st.id;
        strlcpy(ge->name, groups[g]->name, sizeof ge->name);
        ge->energy_uj = st.energy_uj;
        ge->cpu_ns = st.cpu_ns;
        ge->members = st.members;
    }
    out->group_count = group_count;
    spin_unlock_irqrestore(&process_lock, flags);
}

size_t process_wakeup_threads(struct hwinfo_wakeup_thread *out, size_t max, uint32_t uid,
                              bool all, size_t *total, uint64_t *hidden,
                              uint64_t *hidden_timer)
{
    size_t count = 0, seen = 0;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    list_for_each(node, &all_processes) {
        const struct process *p = list_entry(node, struct process, all_node);
        if (!visible(p))
            continue;
        bool mine = all || p->cred.uid == uid;
        list_for_each(tnode, &p->threads) {
            const struct thread *t = list_entry(tnode, struct thread, process_node);
            uint64_t w = __atomic_load_n(&t->wakeups, __ATOMIC_RELAXED);
            uint64_t tw = __atomic_load_n(&t->timer_wakeups, __ATOMIC_RELAXED);
            seen++;
            if (!mine) {
                *hidden += w;
                *hidden_timer += tw;
                continue;
            }
            if (count == max)
                continue;
            struct hwinfo_wakeup_thread *e = &out[count++];
            e->tid = t->id;
            e->pid = p->pid;
            e->uid = p->cred.uid;
            e->flags = 0;
            e->wakeups = w;
            e->timer_wakeups = tw;
            /* "program: thread" - the thread's own name is often the
             * program's anyway. */
            ksnprintf(e->name, sizeof e->name, "%s", p->name);
            if (strcmp(t->name, p->name) != 0 && t->name[0] != '\0') {
                size_t n = strlen(e->name);
                if (n + 2 < sizeof e->name)
                    ksnprintf(e->name + n, sizeof e->name - n, ": %s", t->name);
            }
        }
    }
    spin_unlock_irqrestore(&process_lock, flags);
    *total = seen;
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
         * CPU time: see process_cpu_time_locked. A finished program still
         * reports the CPU time it used.
         */
        e->threads = alive ? p->thread_count : 0;
        e->cpu_time_ms = process_cpu_time_locked(p) / 1000000;
        e->start_ms = p->start_ms;
        e->flags = (p->system_program ? PROCESS_ENTRY_SYSTEM : 0) |
                   (in_foreground_locked(p) ? PROCESS_ENTRY_FOREGROUND : 0) |
                   (alive && (p->suspended || p->agent_held) ? PROCESS_ENTRY_SUSPENDED : 0) |
                   (p->service ? PROCESS_ENTRY_SERVICE : 0) |
                   (p == init_process ? PROCESS_ENTRY_INIT : 0) |
                   ((uint32_t)p->priority << PROCESS_ENTRY_PRIORITY_SHIFT);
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
        /* The path, the command line and the cwd only for its own
         * account (or root): the arguments can name files in a person's
         * home, or carry a token (audit 7, K965: they were everyone's,
         * while the cwd was hidden). The name, the account and the
         * numbers stay visible to all, as in PROCESS_LIST. path and
         * command_line never change after the spawn; the cwd is copied
         * under its own lock (a leaf lock: nothing is taken inside it). */
        if (asker->uid == UID_ROOT || asker->uid == p->cred.uid) {
            strlcpy(out->path, p->path, sizeof out->path);
            strlcpy(out->command_line, p->command_line, sizeof out->command_line);
            STATIC_ASSERT(sizeof out->cwd == FILE_PATH_MAX, "process_get_cwd copies a path");
            process_get_cwd((struct process *)p, out->cwd);
            out->file_read_bytes = __atomic_load_n(&p->io_bytes[PROCESS_IO_FILE_READ], __ATOMIC_RELAXED);
            out->file_written_bytes = __atomic_load_n(&p->io_bytes[PROCESS_IO_FILE_WRITTEN], __ATOMIC_RELAXED);
            out->net_received_bytes = __atomic_load_n(&p->io_bytes[PROCESS_IO_NET_RECEIVED], __ATOMIC_RELAXED);
            out->net_sent_bytes = __atomic_load_n(&p->io_bytes[PROCESS_IO_NET_SENT], __ATOMIC_RELAXED);
        } else {
            out->flags |= PROCESS_DETAIL_CWD_HIDDEN | PROCESS_DETAIL_IO_HIDDEN |
                          PROCESS_DETAIL_COMMAND_HIDDEN;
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
                      (p->root_task ? PROCESS_DETAIL_ROOT_TASK : 0) |
                      (p->command_line_cut && out->command_line[0] != '\0'
                           ? PROCESS_DETAIL_CUT : 0) |
                      (p->cred.agent != 0 ? PROCESS_DETAIL_AGENT : 0) |
                      (band_locked(p) << PROCESS_DETAIL_BAND_SHIFT);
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

void process_count_io(unsigned kind, int64_t bytes)
{
    struct process *p = process_current();
    if (p != NULL && bytes > 0 && kind < 4)
        __atomic_add_fetch(&p->io_bytes[kind], (uint64_t)bytes, __ATOMIC_RELAXED);
}

/* ------------------------------------------------- memory bands (K835) -- */

/* The program the person is using (PROCESS_SET_FRONT; 0 none). Under
 * process_lock (read lock-free for a glance). */
static int64_t front_pid;
/* When SIGMEMORY last went out (ms + 1; 0 never), and whether a sender
 * is still walking (its array is shared: one sender at a time, however
 * long it is held off the CPU). */
static uint64_t notice_ms;
static bool notice_busy;

/* The band p is in (process_lock held, or a glance). */
static unsigned band_locked(const struct process *p)
{
    if (p->service || p == init_process || security_process_protected(p))
        return MEMORY_BAND_SYSTEM;
    if (p->pid == __atomic_load_n(&front_pid, __ATOMIC_RELAXED))
        return MEMORY_BAND_FRONT;
    return p->memory_band;
}

/* Is `p` the process `pid` or started by it (process_lock held)? */
static bool descends_locked(const struct process *p, int64_t pid)
{
    for (; p != NULL; p = p->parent)
        if (p->pid == pid)
            return true;
    return false;
}

unsigned process_memory_band(const struct process *p)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    unsigned band = band_locked(p);
    spin_unlock_irqrestore(&process_lock, flags);
    return band;
}

void process_set_front(int64_t pid)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    __atomic_store_n(&front_pid, pid > 0 ? pid : 0, __ATOMIC_RELAXED);
    spin_unlock_irqrestore(&process_lock, flags);
}

int64_t process_front(void)
{
    return __atomic_load_n(&front_pid, __ATOMIC_RELAXED);
}

int process_set_memory_band(struct process *caller, int64_t pid, unsigned band)
{
    if (band != MEMORY_BAND_APPS && band != MEMORY_BAND_BACKGROUND)
        return -EINVAL;
    bool agent = caller->cred.agent != 0;
    if (band == MEMORY_BAND_APPS && agent)
        return -EACCES;             /* less likely to be ended: the person's */
    int result = -ESRCH;
    int agent_reach = 0;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    list_for_each(node, &all_processes) {
        struct process *p = list_entry(node, struct process, all_node);
        if (p->pid != (pid == 0 ? caller->pid : pid))
            continue;
        if (p->state != PROCESS_ALIVE)
            break;
        /* Who may: SIGNAL_SEND's rules (proc/signal.c may_send) - a band
         * decides who is ended first, so changing it is as strong as a
         * signal. Itself; else its account (or root), an agent only its
         * own agent's programs, and only a program it started or while it
         * is in the foreground (process_end's rule: Task Manager). */
        bool self = p == caller;
        if (!self && !cred_is_root(&caller->cred) && p->cred.uid != caller->cred.uid)
            result = -EPERM;        /* another account's */
        else if (!self && !agent_may_touch(&caller->cred, &p->cred))
            result = agent_reach = -EPERM;  /* an agent: its own programs only */
        else if (band_locked(p) == MEMORY_BAND_SYSTEM)
            result = -EPERM;        /* a service stays a service */
        else if (!self && !descends_locked(p, caller->pid) && !in_foreground_locked(caller))
            result = -EPERM;        /* not its own and not in the foreground */
        else {
            p->memory_band = (uint8_t)band;
            result = 0;
        }
        break;
    }
    spin_unlock_irqrestore(&process_lock, flags);
    if (agent_reach != 0)
        agent_touch_refused(&caller->cred, pid, "a memory band");   /* K889 */
    return result;
}

/* At most this many programs are signalled by one notice (the list is
 * walked under a spinlock; the signals are sent after it). */
#define NOTICE_MAX 256

bool process_memory_notice(void)
{
    uint64_t now = timer_uptime_ms() + 1;
    uint64_t last = __atomic_load_n(&notice_ms, __ATOMIC_RELAXED);
    if (last != 0 && now - last < 2000)
        return false;
    bool idle = false;
    if (!__atomic_compare_exchange_n(&notice_busy, &idle, true, false, __ATOMIC_ACQUIRE,
                                     __ATOMIC_RELAXED))
        return false;               /* another thread is sending it */
    if (!__atomic_compare_exchange_n(&notice_ms, &last, now, false, __ATOMIC_RELAXED,
                                     __ATOMIC_RELAXED)) {
        __atomic_store_n(&notice_busy, false, __ATOMIC_RELEASE);
        return false;               /* sent meanwhile */
    }
    /* Only the holder of notice_busy is here. */
    static struct process *targets[NOTICE_MAX];
    size_t count = 0;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    list_for_each(node, &all_processes) {
        struct process *p = list_entry(node, struct process, all_node);
        if (count == NOTICE_MAX)
            break;
        if (p->state == PROCESS_ALIVE && p->space != NULL &&
            band_locked(p) != MEMORY_BAND_SYSTEM) {
            p->references++;            /* process_get, under the lock held */
            targets[count++] = p;
        }
    }
    spin_unlock_irqrestore(&process_lock, flags);
    for (size_t i = 0; i < count; i++) {
        (void)signal_send_kernel(targets[i], SIGMEMORY, 0);    /* (finishing: -ESRCH) */
        process_put(targets[i]);
        targets[i] = NULL;
    }
    __atomic_store_n(&notice_busy, false, __ATOMIC_RELEASE);
    return true;
}

size_t process_compressed_list(struct stats_compressed_process *out, size_t max)
{
    size_t count = 0;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    list_for_each(node, &all_processes) {
        struct process *p = list_entry(node, struct process, all_node);
        size_t pages = __atomic_load_n(&p->compressed_pages, __ATOMIC_RELAXED);
        if (pages == 0 || p->state != PROCESS_ALIVE)
            continue;
        if (count == max)
            break;
        out[count].pid = p->pid;
        out[count].bytes = (uint64_t)pages * PAGE_SIZE;
        count++;
    }
    spin_unlock_irqrestore(&process_lock, flags);
    return count;
}

/* K851: one compressor at a time (it keeps each process's place). */
static struct mutex compress_lock = MUTEX_INIT(compress_lock, "memory compressor");

size_t process_compress_cold(struct process *p, size_t want, bool hard)
{
    mutex_lock(&compress_lock);
    size_t freed = process_compress_cold_locked(p, want, hard);
    mutex_unlock(&compress_lock);
    return freed;
}

size_t process_compress_memory(size_t want, bool hard)
{
    if (want == 0)
        return 0;
    mutex_lock(&compress_lock);
    /* Background first, then the apps, then the services, the app in
     * front last (K835's order of who gives way). */
    static const unsigned order[] = { MEMORY_BAND_BACKGROUND, MEMORY_BAND_APPS,
                                      MEMORY_BAND_SYSTEM, MEMORY_BAND_FRONT };
    static struct process *targets[NOTICE_MAX];
    size_t freed = 0;
    for (size_t o = 0; o < sizeof order / sizeof order[0] && freed < want; o++) {
        size_t count = 0;
        uint64_t flags = spin_lock_irqsave(&process_lock);
        list_for_each(node, &all_processes) {
            struct process *p = list_entry(node, struct process, all_node);
            if (count == NOTICE_MAX)
                break;
            if (p->state == PROCESS_ALIVE && p->space != NULL && band_locked(p) == order[o] &&
                __atomic_load_n(&p->private_pages, __ATOMIC_RELAXED) > 0) {
                p->references++;            /* process_get, under the lock held */
                targets[count++] = p;
            }
        }
        spin_unlock_irqrestore(&process_lock, flags);
        for (size_t i = 0; i < count; i++) {
            if (freed < want)
                freed += process_compress_cold_locked(targets[i], want - freed, hard);
            process_put(targets[i]);
            targets[i] = NULL;
        }
    }
    mutex_unlock(&compress_lock);
    return freed;
}

uint64_t process_memory_notice_age_ms(void)
{
    uint64_t last = __atomic_load_n(&notice_ms, __ATOMIC_RELAXED);
    return last == 0 ? UINT64_MAX : timer_uptime_ms() + 1 - last;
}

/*
 * Which program to end: the last band first, the biggest in it (its own
 * pages and its page tables - audit MM-3: a program made of tables alone
 * was never picked). Never a service (band SYSTEM): no program's memory
 * need ends one (K835).
 */
struct process *process_pick_out_of_memory_victim(const struct process *toucher)
{
    struct process *victim = NULL;
    size_t most = 0;
    unsigned victim_band = 0;
    bool root = cred_is_root(&toucher->cred);
    uint64_t flags = spin_lock_irqsave(&process_lock);
    list_for_each(node, &all_processes) {
        struct process *p = list_entry(node, struct process, all_node);
        if (p->state != PROCESS_ALIVE || p->space == NULL)
            continue;
        unsigned band = band_locked(p);
        if (band == MEMORY_BAND_SYSTEM)
            continue;               /* process 1, securityk, the services */
        if (!root && p->cred.uid != toucher->cred.uid)
            continue;               /* nobody's memory need ends another's */
        /* Its compressed pages count half (K851): ending it gives back
         * only their share of the pool, but they are still promised. */
        size_t pages = __atomic_load_n(&p->private_pages, __ATOMIC_RELAXED) +
                       __atomic_load_n(&p->table_pages, __ATOMIC_RELAXED) +
                       __atomic_load_n(&p->compressed_pages, __ATOMIC_RELAXED) / 2;
        if (victim == NULL || band > victim_band || (band == victim_band && pages > most)) {
            victim = p;
            most = pages;
            victim_band = band;
        }
    }
    /* A service that runs out itself is never protected from its own
     * growth: if it holds more than the program the bands would end, it
     * is the one ended (initk restarts it). Otherwise one leaking
     * service would end the person's programs one by one. */
    if (band_locked(toucher) == MEMORY_BAND_SYSTEM && toucher != init_process &&
        !security_process_protected(toucher) && toucher->state == PROCESS_ALIVE) {
        size_t own = __atomic_load_n(&toucher->private_pages, __ATOMIC_RELAXED) +
                     __atomic_load_n(&toucher->table_pages, __ATOMIC_RELAXED);
        if (victim == NULL || own >= most)
            victim = (struct process *)toucher;
    }
    if (victim != NULL) {
        KASSERT(victim->references > 0);
        victim->references++;           /* process_get, under the lock held */
    }
    spin_unlock_irqrestore(&process_lock, flags);
    return victim;
}

/* ------------------------------------------------------- the foreground -- */

void process_set_foreground(int64_t pid)
{
    process_hand_foreground(pid, 0);
}

void process_hand_foreground(int64_t pid, int64_t by)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    handover_give(&foreground_handed, &foreground_pid, pid, by);
    wait_queue_wake_all(&foreground_waiters);
    spin_unlock_irqrestore(&process_lock, flags);
    /* K1066: a console reader already waiting for keys checks again
     * whether it is still in front (after the change: input/tty.h). */
    tty_gate_changed();
    /* A hand-over by the person lifts the input's barrier (G8b H1;
     * proc/syscall_input.c), unless it is the barred program's own. */
    input_foreground_handed_over(pid);
}

/*
 * Is `p` inside job `job`'s tree on console `terminal` (NULL: the
 * screen's)? `p` is `job`, or `job` is an ancestor of it with no
 * background job of that console in between (K1066). A shell's
 * background job (SPAWN_BACKGROUND) is a child of the shell that holds
 * the foreground, so the plain walk up the tree used to count it - and
 * everything it starts - as foreground: `prog &` read the shell's next
 * lines and could grab the keyboard. The walk now stops at a background
 * job unless that job IS `job` (a job brought forward). Process lock held
 * (the parent links change only under it, when a parent ends).
 */
static bool in_job_locked(const struct process *p, int64_t job, const struct terminal *terminal)
{
    if (job == 0)
        return false;
    for (; p != NULL; p = p->parent) {
        if (p->pid == job)
            return true;
        if (p->background && p->terminal == terminal)
            return false;
    }
    return false;
}

/* Is `p`, or one of its ancestors (up to a background job: in_job_locked),
 * the screen console's foreground process? */
static bool in_foreground_locked(const struct process *p)
{
    return in_job_locked(p, foreground_pid, NULL);
}

bool process_in_job(struct process *p, int64_t job)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    bool result = in_job_locked(p, job, p->terminal);
    spin_unlock_irqrestore(&process_lock, flags);
    return result;
}

int64_t process_foreground(int64_t *handed_by)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    int64_t pid = foreground_pid;
    if (handed_by != NULL)
        *handed_by = handover_top(&foreground_handed);
    spin_unlock_irqrestore(&process_lock, flags);
    return pid;
}

/* `p` is ending: a foreground handed to it goes back to whoever handed it
 * over (on its terminal, or on the screen's console). */
static void foreground_process_ended(struct process *p)
{
    if (p->terminal != NULL) {
        /* The terminal's shell: the terminal hangs up (its window closes)
         * and whatever still runs in it is told (SIGHUP) - normally
         * nothing, a shell that ends stops its jobs first; but a shell
         * that crashed or was ended leaves them with no one to type to. */
        if (terminal_process_ended(p->terminal, p->pid) && p->terminal_shell)
            process_terminal_hang_up(p->terminal, p->pid);
        return;
    }
    uint64_t flags = spin_lock_irqsave(&process_lock);
    int64_t to = handover_ended(&foreground_handed, &foreground_pid, p->pid);
    bool back = to != 0;
    if (back)
        wait_queue_wake_all(&foreground_waiters);
    spin_unlock_irqrestore(&process_lock, flags);
    if (back) {
        tty_gate_changed();             /* K1066: readers look again */
        input_foreground_handed_over(to);
    }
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

void process_input_family_mark(struct process *p)
{
    check_process(p);
    uint64_t flags = spin_lock_irqsave(&process_lock);
    int64_t pid = p->pid;
    /* all_processes is sorted by pid and a parent's pid is below its
     * child's (pids only grow), so each parent is visited before its
     * children and one pass marks the whole tree. An adopter started
     * after the orphans it took (a process 1 started late, as the tests
     * do) breaks that order: a pass that still marked something is
     * repeated, until one marks nothing (marks only ever become `pid`,
     * so it ends; normally after the second pass). */
    bool changed = true;
    while (changed) {
        changed = false;
        list_for_each(node, &all_processes) {
            struct process *q = list_entry(node, struct process, all_node);
            if (q->input_family_pending != pid &&
                (q->pid == pid || (q->parent != NULL && q->parent->input_family_pending == pid))) {
                q->input_family_pending = pid;
                changed = true;
            }
        }
    }
    spin_unlock_irqrestore(&process_lock, flags);
}

void process_input_family_settle(struct process *p, bool grabbed)
{
    check_process(p);
    uint64_t flags = spin_lock_irqsave(&process_lock);
    int64_t pid = p->pid;
    /* Children spawned since the mark inherited it, and orphans keep it:
     * the list holds every live program, wherever its parent link is. */
    list_for_each(node, &all_processes) {
        struct process *q = list_entry(node, struct process, all_node);
        if (q->input_family_pending != pid)
            continue;
        if (grabbed)
            q->input_family = pid;
        q->input_family_pending = 0;
    }
    spin_unlock_irqrestore(&process_lock, flags);
}

bool process_in_input_family(struct process *p, int64_t pid)
{
    if (pid == 0)
        return false;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    bool found = false;
    for (const struct process *q = p; q != NULL && !found; q = q->parent)
        found = q->pid == pid || q->input_family == pid || q->input_family_pending == pid;
    spin_unlock_irqrestore(&process_lock, flags);
    return found;
}

bool process_at_keyboard(struct process *p)
{
    if (p == NULL)
        return false;
    struct terminal *t = p->terminal;      /* set at its start, never changed */
    if (t == NULL)
        return process_in_foreground(p);
    int64_t job = terminal_foreground(t, NULL);
    if (!process_in_job(p, job))        /* K1066: not a background job's */
        return false;
    struct process *window = process_find(terminal_owner(t));
    bool front = window != NULL && process_in_foreground(window);
    if (window != NULL)
        process_put(window);
    return front;
}

bool process_in_foreground(struct process *p)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    bool result = in_foreground_locked(p);
    spin_unlock_irqrestore(&process_lock, flags);
    return result;
}

int process_wait_for_foreground(struct process *p, uint64_t *gate)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    int result = 0;
    for (;;) {
        /* The gate's number BEFORE the check (K1066): a change after the
         * check moves it on, and the read that follows sees that. */
        if (gate != NULL)
            *gate = tty_gate_generation();
        if (in_foreground_locked(p))
            break;
        result = wait_queue_wait_interruptible(&foreground_waiters, &process_lock,
                                               WAIT_FOREVER);
        if (result == -EINTR)
            break;
        result = 0;
    }
    spin_unlock_irqrestore(&process_lock, flags);
    return result;
}

/* ------------------------------------------------ process 1 and groups -- */

bool process_is_init(const struct process *p)
{
    return p != NULL && __atomic_load_n(&init_process, __ATOMIC_ACQUIRE) == p;
}

struct process *process_init_get(void)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    struct process *p = init_process;
    if (p != NULL)
        p->references++;
    spin_unlock_irqrestore(&process_lock, flags);
    return p;
}

void process_spawns_close(bool closed)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    spawns_closed = closed;
    spin_unlock_irqrestore(&process_lock, flags);
}

bool process_spawns_closed(void)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    bool closed = spawns_closed;
    spin_unlock_irqrestore(&process_lock, flags);
    return closed;
}

bool process_unstoppable(const struct process *p)
{
    return process_is_init(p) || security_process_protected(p);
}

bool process_is_service(const struct process *p)
{
    return p != NULL && p->service;
}

bool process_may_record_service_refusals(const struct process *p)
{
    if (p == NULL || p->cred.agent != 0)
        return false;
    if (p == init_process)
        return true;
    if (!p->system_program)
        return false;
    /* p->path is set once, before the process runs: no lock needed. */
    return p->service || strcmp(p->path, "/bin/transferk") == 0;
}

void process_agent_message_taken(struct process *p, uint32_t agent, int64_t pid)
{
    if (agent == 0)
        return;
    uint64_t flags = spin_lock_irqsave(&p->agent_senders_lock);
    uint32_t i = p->agent_senders_next++ % PROCESS_AGENT_SENDERS;
    p->agent_senders[i].agent = agent;
    p->agent_senders[i].pid = pid;
    spin_unlock_irqrestore(&p->agent_senders_lock, flags);
}

bool process_agent_message_use(struct process *p, uint32_t agent, int64_t pid)
{
    if (agent == 0)
        return false;
    bool found = false;
    uint64_t flags = spin_lock_irqsave(&p->agent_senders_lock);
    for (uint32_t i = 0; i < PROCESS_AGENT_SENDERS && !found; i++) {
        if (p->agent_senders[i].agent == agent && p->agent_senders[i].pid == pid) {
            p->agent_senders[i].agent = 0;      /* one record per message */
            found = true;
        }
    }
    spin_unlock_irqrestore(&p->agent_senders_lock, flags);
    return found;
}

void process_init_test_hook(void (*hook)(int exit_code))
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    init_test_hook = hook;
    spin_unlock_irqrestore(&process_lock, flags);
}

/* For the test runner (src/test/ktest_knobs.c): switched off after every
 * test; true if it was still on. */
bool process_init_test_hook_disarm(void)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    bool was = init_test_hook != NULL;
    init_test_hook = NULL;
    spin_unlock_irqrestore(&process_lock, flags);
    return was;
}

void process_init_test_forget(void)
{
    uint64_t flags = spin_lock_irqsave(&process_lock);
    init_process = NULL;
    spin_unlock_irqrestore(&process_lock, flags);
}

int process_wait_any(struct process *me, uint64_t deadline, struct process **child)
{
    check_process(me);
    uint64_t flags = spin_lock_irqsave(&process_lock);
    int result;
    for (;;) {
        if (list_empty(&me->children)) {
            result = -ECHILD;
            break;
        }
        struct process *found = NULL;
        list_for_each(node, &me->children) {
            struct process *c = list_entry(node, struct process, sibling_node);
            if (c->state == PROCESS_ZOMBIE && !c->collecting) {
                found = c;
                break;
            }
        }
        if (found != NULL) {
            found->references++;
            *child = found;
            result = 0;
            break;
        }
        if (deadline != WAIT_FOREVER && timer_ticks() >= deadline) {
            result = -ETIMEDOUT;
            break;
        }
        result = wait_queue_wait_interruptible(&me->child_waiters, &process_lock, deadline);
        if (result == -EINTR)
            break;
    }
    spin_unlock_irqrestore(&process_lock, flags);
    return result;
}

int64_t process_group(const struct process *p)
{
    return p->group;                    /* set before it is visible, never changed */
}

size_t process_group_count(int64_t group)
{
    size_t count = 0;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    list_for_each(node, &all_processes) {
        struct process *p = list_entry(node, struct process, all_node);
        if (p->group == group && p->state == PROCESS_ALIVE)
            count++;
    }
    spin_unlock_irqrestore(&process_lock, flags);
    return count;
}

size_t process_group_signal(int64_t group, int signal, int64_t sender_pid)
{
    /*
     * The members are picked under the lock (a reference each), then
     * signalled without it (sending takes the lock itself, and SIGKILL
     * interrupts threads). In pieces, so the stack holds the list: a
     * group that grows meanwhile gets its new members in the next piece,
     * and a pid is never signalled twice, because each piece starts after
     * the last pid of the one before (all_processes is sorted by pid).
     */
    enum { PIECE = 16 };
    size_t signalled = 0;
    int64_t after = 0;
    for (;;) {
        struct process *members[PIECE];
        size_t n = 0;
        uint64_t flags = spin_lock_irqsave(&process_lock);
        list_for_each(node, &all_processes) {
            struct process *p = list_entry(node, struct process, all_node);
            if (p->pid <= after || p->group != group || p->state != PROCESS_ALIVE)
                continue;
            if (p == init_process)
                continue;
            /* S4: the protected security service hears only process 1,
             * which started it and stops it at shutdown (initk refuses
             * anyone's request to stop it). Not root, not the kernel's
             * own callers: the kernel stops it its own way. */
            if (security_process_protected(p) &&
                (init_process == NULL || sender_pid != init_process->pid))
                continue;
            if (p->thread == NULL)
                continue;               /* process_spawn hasn't finished it */
            p->references++;
            members[n++] = p;
            if (n == PIECE)
                break;
        }
        spin_unlock_irqrestore(&process_lock, flags);
        for (size_t i = 0; i < n; i++) {
            struct process *p = members[i];
            after = p->pid;
            if (signal != 0 && !signal_default_ignores(signal)) {
                flags = spin_lock_irqsave(&process_lock);
                if (p->ended_by == 0)
                    p->ended_by = sender_pid != 0 ? sender_pid : -1;
                spin_unlock_irqrestore(&process_lock, flags);
            }
            if (signal_send_kernel(p, signal, sender_pid) == 0)
                signalled++;
            process_put(p);
        }
        if (n < PIECE)
            break;
    }
    return signalled;
}

size_t process_terminal_hang_up(struct terminal *terminal, int64_t except)
{
    /* As process_group_signal: picked under the lock in pieces sorted by
     * pid, signalled without it. A program in a terminal is never process
     * 1 or the protected security service (both start without one), but
     * neither is ever signalled from here, whatever happens. */
    enum { PIECE = 16 };
    size_t signalled = 0;
    int64_t after = 0;
    for (;;) {
        struct process *members[PIECE];
        size_t n = 0;
        uint64_t flags = spin_lock_irqsave(&process_lock);
        list_for_each(node, &all_processes) {
            struct process *p = list_entry(node, struct process, all_node);
            if (p->pid <= after || p->terminal != terminal || p->pid == except ||
                p->state != PROCESS_ALIVE || p->exiting || p->thread == NULL)
                continue;
            if (p == init_process || security_process_protected(p))
                continue;
            p->references++;
            members[n++] = p;
            if (n == PIECE)
                break;
        }
        spin_unlock_irqrestore(&process_lock, flags);
        for (size_t i = 0; i < n; i++) {
            after = members[i]->pid;
            if (signal_send_kernel(members[i], SIGHUP, 0) == 0)
                signalled++;
            process_put(members[i]);
        }
        if (n < PIECE)
            break;
    }
    return signalled;
}

size_t process_rgroup_kill(const struct rgroup *g, const struct cred *who, int64_t sender_pid)
{
    /* As process_group_signal: picked under the lock in pieces sorted by
     * pid, killed without it. Only processes `who` may signal (its own
     * account's, or any for root); never process 1 or the protected
     * security service, whoever asks. */
    enum { PIECE = 16 };
    size_t killed = 0;
    int64_t after = 0;
    for (;;) {
        struct process *members[PIECE];
        size_t n = 0;
        uint64_t flags = spin_lock_irqsave(&process_lock);
        list_for_each(node, &all_processes) {
            struct process *p = list_entry(node, struct process, all_node);
            if (p->pid <= after || p->rgroup != g || p->state != PROCESS_ALIVE)
                continue;
            if (p == init_process || security_process_protected(p) || p->thread == NULL)
                continue;
            if (!cred_is_root(who) && p->cred.uid != who->uid)
                continue;
            if (!agent_may_touch(who, &p->cred))
                continue;                       /* an agent: its own only */
            p->references++;
            members[n++] = p;
            if (n == PIECE)
                break;
        }
        spin_unlock_irqrestore(&process_lock, flags);
        for (size_t i = 0; i < n; i++) {
            struct process *p = members[i];
            after = p->pid;
            flags = spin_lock_irqsave(&process_lock);
            if (p->ended_by == 0)
                p->ended_by = sender_pid != 0 ? sender_pid : -1;
            spin_unlock_irqrestore(&process_lock, flags);
            if (signal_send_kernel(p, SIGKILL, sender_pid) == 0)
                killed++;
            process_put(p);
        }
        if (n < PIECE)
            break;
    }
    return killed;
}

size_t process_agent_hold(uint32_t agent, int64_t after, struct process **out, size_t max)
{
    size_t n = 0;
    uint64_t flags = spin_lock_irqsave(&process_lock);
    list_for_each(node, &all_processes) {
        struct process *p = list_entry(node, struct process, all_node);
        if (n == max)
            break;
        if (p->pid <= after || p->cred.agent != agent || p->state != PROCESS_ALIVE ||
            p->thread == NULL)
            continue;
        p->references++;
        out[n++] = p;
    }
    spin_unlock_irqrestore(&process_lock, flags);
    return n;
}

void process_status_get(struct process *p, struct process_status *out)
{
    check_process(p);
    memset(out, 0, sizeof *out);
    uint64_t flags = spin_lock_irqsave(&process_lock);
    out->pid = p->pid;
    out->group = p->group;
    out->parent_pid = p->parent != NULL ? p->parent->pid : 0;
    out->ended_by = p->ended_by;
    out->start_ms = p->start_ms;
    out->end_ms = p->state == PROCESS_ZOMBIE ? p->end_ms : 0;
    out->state = p->state == PROCESS_ZOMBIE ? PROCESS_STATUS_ENDED : PROCESS_STATUS_RUNNING;
    out->exit_code = p->state == PROCESS_ZOMBIE ? p->exit_code : 0;
    out->uid = p->cred.uid;
    out->gid = p->cred.gid;
    spin_unlock_irqrestore(&process_lock, flags);
}

bool process_has_ended(struct process *p)
{
    return __atomic_load_n(&p->state, __ATOMIC_ACQUIRE) == PROCESS_ZOMBIE;
}
