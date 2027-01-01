/*
 * commands_test.c - the shell's commands as programs (G8d stage 3;
 * user/commands, user/include/command.h).
 *
 * Each command checks itself with --selftest: it runs itself the way a
 * person would (its output captured through a pipe) in a folder of its
 * own under /tmp, and checks what it says, its JSON and its exit codes.
 * Here each one runs, and one more check covers what they share: --help,
 * a wrong option (exit 2), and --json on one that has none.
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/programs.h"
#include "proc/syscall_test_fault.h"
#include "proc/cred.h"
#include "fs/vfs.h"
#include "mm/kheap.h"
#include "drivers/timer.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "abi/syscall.h"
#include "abi/disk.h"
#include "abi/security.h"            /* SECURITY_APP_LIST (K1446) */
#include "block/block.h"
#include "fs/diskman.h"
#include "test/ktest.h"

static int run(const char *program, const char *const *argv, size_t argc)
{
    struct process *p;
    int err = process_spawn(program, argv, argc, NULL, &p);
    if (err < 0)
        return err;
    int code;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    return code;
}

#define RUN(...) ({                                                          \
    const char *run_argv_[] = { __VA_ARGS__ };                               \
    run(run_argv_[0], run_argv_, sizeof run_argv_ / sizeof run_argv_[0]);    \
})

#define SELFTEST(name)                                                       \
    KTEST(the_##name##_command_passes_its_selftest)                          \
    {                                                                        \
        KCHECK_EQ(RUN(#name, "--selftest"), 0);                              \
    }

SELFTEST(pwd)
SELFTEST(echo)
SELFTEST(ls)
SELFTEST(cat)
SELFTEST(touch)
SELFTEST(mkdir)
SELFTEST(rmdir)
SELFTEST(rm)
SELFTEST(cp)
SELFTEST(mv)
SELFTEST(ln)
SELFTEST(readlink)
SELFTEST(chmod)
SELFTEST(chown)
SELFTEST(du)
SELFTEST(clear)
SELFTEST(sleep)
SELFTEST(ps)
SELFTEST(kill)
SELFTEST(nice)
SELFTEST(suspend)
SELFTEST(resume)
SELFTEST(programs)
SELFTEST(whoami)
SELFTEST(id)
SELFTEST(uptime)
SELFTEST(panel)
SELFTEST(date)
SELFTEST(timezone)
SELFTEST(info)
SELFTEST(cpus)
SELFTEST(mem)
SELFTEST(random)
SELFTEST(battery)
SELFTEST(sensors)
SELFTEST(power)
SELFTEST(lspci)
SELFTEST(keymap)
SELFTEST(input)
SELFTEST(sync)
SELFTEST(reboot)
SELFTEST(shutdown)
SELFTEST(clip)
SELFTEST(lock)
SELFTEST(logout)
SELFTEST(su)
SELFTEST(sudo)
SELFTEST(passwd)
SELFTEST(homes)
SELFTEST(log)
SELFTEST(memtest)
SELFTEST(acpi)
SELFTEST(audio)
SELFTEST(camera)
SELFTEST(disk)
SELFTEST(fsck)
SELFTEST(bootcheck)
SELFTEST(crashes)
SELFTEST(df)
SELFTEST(eject)
SELFTEST(mount)
SELFTEST(profile)
SELFTEST(selftest)
SELFTEST(umount)
SELFTEST(users)
SELFTEST(transfer)
SELFTEST(status)
SELFTEST(find)

/*
 * K1448: the commands' answers to a failed call, with the test kernel's
 * fault switch (proc/syscall_test_fault.h) failing the call on cue - the
 * real services never fail so. Audit 16's K1440 fixes: L8, a failed
 * account list is said, never "no account"; L9, `homes attach` uses no
 * flags from a failed status read (the call's output poisoned, as stale
 * stack bytes would be: 0xA5 holds DISK_HOMES_ENCRYPTED); L12, a failed
 * DISK_STATUS is said, never read as a job's number.
 */
static char *fault_output;

static int run_to_file_as(const struct cred *who, const char *const *argv, size_t argc)
{
    kfree(fault_output);
    fault_output = NULL;
    struct vfs_file *out;
    int err = vfs_open("/tmp/ktfault.out", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &out);
    if (err < 0)
        return err;
    struct spawn_std std = {
        .object = { NULL, &out->object, &out->object },
        .rights = { 0, RIGHT_WRITE, RIGHT_WRITE },
    };
    struct cred as = *who;
    struct process *p;
    err = process_spawn_with(argv[0], argv, argc, NULL, "/", 0, &as, &std, &p);
    vfs_close(out);
    if (err < 0)
        return err;
    int code = -1;
    if (process_wait(p, &code, false, timer_deadline_ms(30000)) < 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -ETIMEDOUT;
    }
    process_release(p);
    void *data;
    size_t size;
    if (vfs_read_whole("/tmp/ktfault.out", 1 << 16, &data, &size) == 0) {
        fault_output = kmalloc(size + 1);
        if (fault_output != NULL) {
            memcpy(fault_output, data, size);
            fault_output[size] = '\0';
        }
        kfree(data);
    }
    vfs_unlink("/tmp/ktfault.out");
    return code;
}

static int run_to_file(const char *const *argv, size_t argc)
{
    struct cred root = CRED_ROOT;
    return run_to_file_as(&root, argv, argc);
}

static bool fault_said(const char *words)
{
    bool yes = fault_output != NULL && strstr(fault_output, words) != NULL;
    if (!yes)
        kprintf("it said:\n%s\n", fault_output != NULL ? fault_output : "(nothing)");
    return yes;
}

#define RUN_TO_FILE(...) ({                                                  \
    const char *argv_[] = { __VA_ARGS__ };                                   \
    run_to_file(argv_, sizeof argv_ / sizeof argv_[0]);                      \
})

#define RUN_TO_FILE_AS(who, ...) ({                                          \
    const char *argv_[] = { __VA_ARGS__ };                                   \
    run_to_file_as(who, argv_, sizeof argv_ / sizeof argv_[0]);             \
})

KTEST(commands_say_a_failed_call_and_use_nothing_it_left)
{
    /* L8: id, users and passwd with the account list failing. */
    syscall_test_fault_arm("id", SYS_ACCOUNT_LIST, SYSCALL_TEST_FAULT_ANY_OP, -EIO, 1, 0, 0);
    KCHECK_EQ(RUN_TO_FILE("id", "root"), 1);
    KCHECK(fault_said("can't list the accounts"));
    KCHECK(fault_output == NULL || strstr(fault_output, "no account") == NULL);
    KCHECK_EQ(syscall_test_fault_hits(), 1u);
    syscall_test_fault_arm("users", SYS_ACCOUNT_LIST, SYSCALL_TEST_FAULT_ANY_OP, -EIO, 1, 0, 0);
    KCHECK_EQ(RUN_TO_FILE("users", "--preview", "delete", "ktnobody"), 1);
    KCHECK(fault_said("can't list the accounts"));
    KCHECK(fault_output == NULL || strstr(fault_output, "no account") == NULL);
    syscall_test_fault_arm("passwd", SYS_ACCOUNT_LIST, SYSCALL_TEST_FAULT_ANY_OP, -EIO, 1, 0, 0);
    KCHECK_EQ(RUN_TO_FILE("passwd", "ktnobody"), 1);
    KCHECK(fault_said("can't list the accounts"));

    /* L9: the homes' status read fails, its output left poisoned. */
    syscall_test_fault_arm("homes", SYS_DISK, DISK_HOMES_STATUS, -EIO, 1, 2,
                           sizeof(struct disk_homes_status));
    KCHECK_EQ(RUN_TO_FILE("homes", "--preview", "attach"), 0);
    KCHECK(fault_said("Would put the homes back"));
    KCHECK(fault_output == NULL || strstr(fault_output, "root's password") == NULL);
    KCHECK_EQ(syscall_test_fault_hits(), 1u);

    /* L12: the disk service's status fails, poisoned: said, no job number. */
    syscall_test_fault_arm("disk", SYS_DISK, DISK_STATUS, -EIO, 1, 2,
                           sizeof(struct disk_status));
    KCHECK_EQ(RUN_TO_FILE("disk", "cancel"), 1);
    KCHECK(fault_said("can't ask the disk service for its jobs"));
    KCHECK_EQ(syscall_test_fault_hits(), 1u);
    syscall_test_fault_disarm();
    kfree(fault_output);
    fault_output = NULL;
}

/* L11: `disk name`'s refusals (a name too long, a disk without names)
 * end with exit 1, as every refusal, on scratch memory disks (nothing is
 * changed: the refusal comes before any job). */
static int scratch_table(const char *name, uint32_t table)
{
    struct disk_job job;
    struct disk_request r;
    memset(&r, 0, sizeof r);
    r.op = DISK_OP_NEW_TABLE;
    r.table = table;
    strlcpy(r.disk, name, sizeof r.disk);
    strlcpy(r.confirm, name, sizeof r.confirm);
    int err = diskman_run(&r, &job);
    if (err < 0)
        return err;
    memset(&r, 0, sizeof r);
    r.op = DISK_OP_CREATE;
    strlcpy(r.disk, name, sizeof r.disk);
    r.start = 2048;
    r.sectors = 8 * 2048;
    return diskman_run(&r, &job);
}

static void scratch_drop(struct block_device *disk)
{
    block_remove_partitions(disk);
    block_unregister(disk);
    ramdisk_destroy(disk);
}

KTEST(disk_name_refusals_end_with_exit_1)
{
    struct block_device *gpt = ramdisk_create("ktnmgpt", 64 * 2048);
    struct block_device *mbr = ramdisk_create("ktnmmbr", 64 * 2048);
    KCHECK(gpt != NULL && mbr != NULL);
    KCHECK_EQ(block_register(gpt), 0);
    KCHECK_EQ(block_register(mbr), 0);
    KCHECK_EQ(scratch_table("ktnmgpt", DISK_TABLE_GPT), 0);
    KCHECK_EQ(scratch_table("ktnmmbr", DISK_TABLE_MBR), 0);
    KCHECK_EQ(RUN_TO_FILE("disk", "name", "ktnmgptp1", "a-name-of-thirty-seven-characters-xxx"), 1);
    KCHECK(fault_said("at most 36 characters"));
    KCHECK_EQ(RUN_TO_FILE("disk", "name", "ktnmmbrp1", "x"), 1);
    KCHECK(fault_said("only GPT partitions have names"));
    /* A name that fits is no refusal (the check is not always-fail). */
    KCHECK_EQ(RUN_TO_FILE("disk", "--preview", "name", "ktnmgptp1", "fits"), 0);
    scratch_drop(gpt);
    scratch_drop(mbr);
    kfree(fault_output);
    fault_output = NULL;
}

/*
 * K1446 (audit 16, L4): kosh keeps the installed-apps list it fetched
 * (up to 57 KB through SECURITY_APP_LIST) for 2 s instead of asking for
 * it at every bare command and every Tab. The fault switch counts kosh's
 * calls (failing them changes nothing here: /bin's programs run either
 * way, and a failed answer is kept as a good one is): four commands in a
 * row ask once; a command more than 2 s later asks again, so a list kept
 * for ever would fail too.
 */
KTEST(kosh_keeps_the_installed_apps_list_it_fetched)
{
    syscall_test_fault_arm("kosh", SYS_SECURITY, SECURITY_APP_LIST, -EIO, 100, 0, 0);
    KCHECK_EQ(RUN_TO_FILE("kosh", "-c", "pwd; pwd; pwd; pwd"), 0);
    KCHECK_EQ(syscall_test_fault_hits(), 1u);
    syscall_test_fault_arm("kosh", SYS_SECURITY, SECURITY_APP_LIST, -EIO, 100, 0, 0);
    KCHECK_EQ(RUN_TO_FILE("kosh", "-c", "pwd; sleep 2.2; pwd"), 0);
    KCHECK_EQ(syscall_test_fault_hits(), 2u);
    syscall_test_fault_disarm();
    kfree(fault_output);
    fault_output = NULL;
}

KTEST(every_command_takes_help_and_refuses_what_it_does_not_take)
{
    KCHECK_EQ(RUN("ls", "--help"), 0);
    KCHECK_EQ(RUN("cp", "--help"), 0);
    KCHECK_EQ(RUN("ls", "-Z"), 2);              /* no such option         */
    KCHECK_EQ(RUN("echo", "--json"), 2);        /* echo gives no JSON     */
    KCHECK_EQ(RUN("ls", "--preview"), 2);       /* ls changes nothing     */
    KCHECK_EQ(RUN("cp", "only-one"), 2);        /* a missing argument     */
}

/*
 * K1787: find, run by a person (not root), over a tree with a folder it
 * may not read: that folder is said and counted, everything else still
 * listed, and the exit code is 1. Links are listed, never entered; -xdev:
 * /tmp searched from / is not entered (it is another volume), but /tmp
 * given as a PATH is.
 */
KTEST(find_reports_an_unreadable_folder_and_searches_the_rest)
{
    KCHECK_EQ(RUN_TO_FILE("kosh", "-c",
                          "rm -r -f /tmp/ktfind; mkdir /tmp/ktfind /tmp/ktfind/open "
                          "/tmp/ktfind/locked && touch /tmp/ktfind/a.txt "
                          "/tmp/ktfind/open/b.txt /tmp/ktfind/locked/secret.txt && "
                          "chmod 755 /tmp/ktfind /tmp/ktfind/open && "
                          "chmod 700 /tmp/ktfind/locked"), 0);
    struct cred user = CRED_USER;
    KCHECK_EQ(RUN_TO_FILE_AS(&user, "find", "/tmp/ktfind", "-name", "*.txt"), 1);
    KCHECK(fault_said("/tmp/ktfind/a.txt\n"));
    KCHECK(fault_said("/tmp/ktfind/open/b.txt\n"));
    KCHECK(fault_said("/tmp/ktfind/locked"));            /* said, with why */
    KCHECK(fault_said("1 problem above; everything else was searched"));
    KCHECK(fault_output == NULL || strstr(fault_output, "secret.txt") == NULL);
    /* Root may read it all: exit 0, the secret listed. */
    KCHECK_EQ(RUN_TO_FILE("find", "/tmp/ktfind", "-type", "f"), 0);
    KCHECK(fault_said("/tmp/ktfind/locked/secret.txt\n"));
    /* Another volume below a PATH is listed, not entered (/tmp under /). */
    KCHECK_EQ(RUN_TO_FILE("find", "/", "-maxdepth", "3", "-name", "ktfind"), 0);
    KCHECK(fault_output == NULL || strstr(fault_output, "/tmp/ktfind") == NULL);
    KCHECK_EQ(RUN_TO_FILE("find", "/tmp", "-maxdepth", "1", "-name", "ktfind"), 0);
    KCHECK(fault_said("/tmp/ktfind\n"));
    KCHECK_EQ(RUN_TO_FILE("rm", "-r", "/tmp/ktfind"), 0);
    kfree(fault_output);
    fault_output = NULL;
}

/*
 * K1785: status as a person sees it - every paragraph, and the person's
 * own programs only (root's kosh that ran the line is not the person's).
 */
KTEST(status_prints_memory_processors_storage_uptime_and_the_callers_programs)
{
    uint64_t start = timer_uptime_ms();
    KCHECK_EQ(RUN_TO_FILE("status"), 0);
    uint64_t took = timer_uptime_ms() - start;
    kprintf("status took %lu ms (250 of them the processor sample)\n", (unsigned long)took);
    KCHECK(fault_said("Memory: "));
    KCHECK(fault_said("Processors: "));
    KCHECK(fault_said("(measured over 250 ms)"));
    KCHECK(fault_said("Storage"));
    KCHECK(fault_said("Up for "));
    KCHECK(fault_said("Your programs (root): "));
    KCHECK(took < 5000);
    struct cred user = CRED_USER;
    KCHECK_EQ(RUN_TO_FILE_AS(&user, "status"), 0);
    KCHECK(fault_said("Your programs ("));
    KCHECK(fault_output == NULL || strstr(fault_output, "Your programs (root)") == NULL);
    /* The person's list holds no program of root's (initk, the services). */
    KCHECK(fault_output == NULL || strstr(fault_output, " initk ") == NULL);
    kfree(fault_output);
    fault_output = NULL;
}

/*
 * K1786: help by group, each form, and what plain `help` costs: the same
 * kosh line with and without it, timed (the index is compiled into kosh;
 * only /bin is read, once).
 */
KTEST(help_lists_the_commands_by_group_each_form)
{
    KCHECK_EQ(RUN_TO_FILE("kosh", "-c", "help"), 0);
    KCHECK(fault_said("Commands by group"));
    KCHECK(fault_said("  files       "));
    KCHECK(fault_said("  processes   kill nice ps resume suspend\n"));
    KCHECK(fault_said(" status "));
    KCHECK_EQ(RUN_TO_FILE("kosh", "-c", "help storage"), 0);
    KCHECK(fault_said("storage: disks and volumes"));
    KCHECK(fault_said(" df "));
    KCHECK_EQ(RUN_TO_FILE("kosh", "-c", "help status"), 0);
    KCHECK(fault_said("Usage: status"));
    KCHECK(fault_said("Group: system"));
    KCHECK_EQ(RUN_TO_FILE("kosh", "-c", "help --all"), 0);
    KCHECK(fault_said("Other programs in /bin"));
    KCHECK_EQ(RUN_TO_FILE("kosh", "-c", "help no-such-thing"), 1);
    KCHECK(fault_said("no command, group or built-in called no-such-thing"));
    /* The cost: ten of each, so the timer's tick doesn't decide. */
    uint64_t start = timer_uptime_ms();
    for (int i = 0; i < 10; i++)
        RUN_TO_FILE("kosh", "-c", "exit 0");
    uint64_t bare = timer_uptime_ms() - start;
    start = timer_uptime_ms();
    for (int i = 0; i < 10; i++)
        RUN_TO_FILE("kosh", "-c", "help");
    uint64_t with_help = timer_uptime_ms() - start;
    kprintf("help: 10 x 'kosh -c help' %lu ms, 10 x 'kosh -c exit 0' %lu ms\n",
            (unsigned long)with_help, (unsigned long)bare);
    kfree(fault_output);
    fault_output = NULL;
}
