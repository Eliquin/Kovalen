/*
 * ktest_knobs.c - every fault-injection switch and test hook, switched off
 * after each test (ktest.h: ktest_knobs_disarm).
 *
 * WHY
 * A failed KCHECK returns from its test at once, past the line that
 * switches its fault off again. Audit 13 found what that does: the
 * accounts store test arms a million failing reads of the accounts file
 * and checks something; if the check fails, every later accounts, login,
 * su and session test fails too, for no fault of its own - one bug shows
 * up as dozens. A hook left pointing at a finished test's stack is worse:
 * the next call through it runs on freed memory. So the runner (and the
 * benchmark runner) switches every one of them off after each test, and
 * a test that left one on is failed, naming it - a passing test that
 * forgets its own clean-up is a bug in that test.
 *
 * ADDING ONE
 * A new test switch gets a `..._disarm(void)` next to its setter (off
 * again; true if it was on) and a line in the table below. State that a
 * test file owns itself (a pretend battery, a RAM disk with a power-cut
 * wrapper) is put back by that file with ktest_at_end instead (ktest.h).
 *
 * Not here on purpose: accounts_test_mode and keepfiles_test_mode (the
 * whole test run works in them: kernel.c and their test files switch
 * them on for good), and the per-file-system ramfs_fail_allocations
 * (only on RAM file systems a test made and frees itself).
 */
#include "test/ktest.h"
#include "lib/string.h"
#include "lib/format.h"
#include "security/security.h"
#include "proc/port.h"
#include "proc/process.h"
#include "proc/syscall_file.h"
#include "proc/syscall_memory.h"
#include "proc/syscall_display.h"
#include "drivers/iommu/iommu.h"
#include "drivers/audio/audio.h"
#include "drivers/audio/capture.h"
#include "drivers/audio/hda.h"
#include "net/wifi/wifi.h"
#include "net/inet.h"
#include "shell/recover_cmds.h"
#include "shell/fsck_cmds.h"
#include "shell/complete.h"
#include "mm/dma.h"
#include "fs/vfs.h"
#include "session/session.h"
#include "session/homes.h"
#include "session/secure.h"
#include "proc/syscall_test_fault.h"

static bool port_attached_info_copy_disarm(void)
{
    bool was = port_test_fail_attached_info_copy_pending();
    if (was)
        port_test_fail_attached_info_copy(false);
    return was;
}

static bool dma_hook_disarm(void)
{
    return dma_set_test_hook(NULL) != NULL;
}

/* The execution-control override back to "none" (the boot option
 * decides). Only an override left OPEN counts as left on: "closed" is
 * what a test image has anyway (no execpolicy=off on its command line),
 * and many tests close it at their end. */
static bool exec_policy_open_disarm(void)
{
    return exec_policy_test_override(-1) == 1;
}

static const struct {
    const char *name;
    bool (*disarm)(void);
} knobs[] = {
    { "security_store_test_fail_reads",      security_store_test_fail_reads_disarm },
    { "port_test_fail_attached_info_copy",   port_attached_info_copy_disarm },
    { "port_test_agent_receive_hook",        port_test_agent_receive_hook_disarm },
    { "sock_test_agent_accept_hook",         sock_test_agent_accept_hook_disarm },
    { "file_test_agent_open_hook",           file_test_agent_open_hook_disarm },
    { "memory_test_agent_map_hook",          memory_test_agent_map_hook_disarm },
    { "process_test_std_hook",               process_test_std_hook_disarm },
    { "process_init_test_hook",              process_init_test_hook_disarm },
    { "process_orphans_test_hook",           process_orphans_test_hook_disarm },
    { "display_test_present_fault_hook",     display_test_present_fault_hook_disarm },
    { "session_secure_test_stop_hook",       session_secure_test_stop_hook_disarm },
    { "session_test_delete_hook",            session_test_delete_hook_disarm },
    { "homes_test_retire_hook",              homes_test_retire_hook_disarm },
    { "exec_policy_test_open (left open)",   exec_policy_open_disarm },
    { "exec_policy_test_allow_hook",         exec_policy_test_allow_hook_disarm },
    { "iommu_test_fail_lockdown",            iommu_test_fail_lockdown_disarm },
    { "audio_test_inject_stream_errors",     audio_test_inject_stream_errors_disarm },
    { "audio_test_slow_jack_sense",          audio_test_slow_jack_sense_disarm },
    { "hda_test_slow_verbs",                 hda_test_slow_verbs_disarm },
    { "capture_test_slow_mic_jack",          capture_test_slow_mic_jack_disarm },
    { "capture_test_inject_errors",          capture_test_inject_errors_disarm },
    { "wifi_test_set_reconnect_pause",       wifi_test_reconnect_pause_disarm },
    { "recover_test_faults",                 recover_test_faults_disarm },
    { "fsck_test_after_unmount",             fsck_test_after_unmount_disarm },
    { "shell_test_rescue",                   shell_test_rescue_disarm },
    { "dma_set_test_hook",                   dma_hook_disarm },
    { "vfs_beneath_set_test_hook",           vfs_beneath_test_hook_disarm },
    { "syscall_test_fault_arm",              syscall_test_fault_disarm },
};

size_t ktest_knobs_disarm(char *names, size_t size)
{
    size_t on = 0, used = 0;
    if (size > 0)
        names[0] = '\0';
    for (size_t i = 0; i < sizeof knobs / sizeof knobs[0]; i++) {
        if (!knobs[i].disarm())
            continue;                   /* every one is switched off, on or not */
        on++;
        if (used + 1 >= size)
            continue;
        int n = ksnprintf(names + used, size - used, "%s%s", used ? ", " : "", knobs[i].name);
        if (n < 0 || (size_t)n >= size - used) {
            names[used] = '\0';
            used = size;                /* full: the count still says how many */
            continue;
        }
        used += (size_t)n;
    }
    return on;
}
