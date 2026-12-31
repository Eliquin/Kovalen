/*
 * abi_probe_test.c - programs built for the app interface's version 1
 * still get what it promised (user/programs/abiprobe.c; G4, G4b). The
 * probe checks behaviour - results and errors - that v1.lock can't: the
 * lock freezes numbers and layouts, this freezes what the calls do.
 *
 *   abi_v1_programs_still_work          every v1 call family: results,
 *                                       main errors (abiprobe)
 *   abi_v1_reserved_fields_and_unused_arguments_are_refused
 *                                       the reserved rule (APPS-SDK.md
 *                                       section 1), row by row
 *                                       (abiprobe reserved), as root so
 *                                       no permission check answers first
 *   abi_v1_old_binaries_still_run       programs built from pinned v1
 *                                       sources (tests/abi-v1/)
 *   abi_v1_era_abiprobe_still_passes    abiprobe as built while the
 *                                       interface was v1, from that
 *                                       commit (K463; tests/abi-v1/era.sh)
 *   agent_grants_refuse_reserved_fields the reserved rule for struct
 *                                       agent_grant (K462), which
 *                                       abiprobe can't reach (below)
 */
#include "test/ktest.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "drivers/timer.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "proc/port.h"
#include "abi/agent.h"
#include "lib/errno.h"
#include "drivers/serial.h"
#include "drivers/screen.h"
#include "drivers/scrollback.h"

/* Run `program` (abiprobe or the v1-era abiv1era) with `mode` (NULL:
 * the default checks) as `cred` (NULL: the kernel's own, root); its exit
 * code (the number of failed checks), -1 if it didn't start or hung, or
 * -ENOENT (with `missing_ok`) when it isn't on the image. */
static int run_program(const char *program, const char *mode, const struct cred *cred,
                       bool missing_ok)
{
    const char *argv[] = { program, mode };
    struct process *p = NULL;
    int err = process_spawn_as(program, argv, mode != NULL ? 2 : 1, NULL, "/", 0, cred, &p);
    if (err == -ENOENT && missing_ok)
        return -ENOENT;
    if (err != 0) {
        kprintf("(%s didn't start: %d) ", program, err);
        return -1;
    }
    int code = -1;
    if (process_wait(p, &code, false, timer_deadline_ms(60000)) != 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -1;
    }
    process_release(p);
    return code;
}

static int run_probe(const char *mode, const struct cred *cred)
{
    return run_program("abiprobe", mode, cred, false);
}

KTEST(abi_v1_programs_still_work)
{
    KCHECK_EQ(run_probe(NULL, NULL), 0);        /* failed checks, if any */
}

KTEST(abi_v1_reserved_fields_and_unused_arguments_are_refused)
{
    struct cred root = CRED_ROOT;
    KCHECK_EQ(run_probe("reserved", &root), 0);
}

/* K889: a handle PORT_RECEIVE installed but could not tell the program
 * about is closed again the normal way and the message consumed, nothing
 * left behind (abiprobe porthandle; the undo's own rules:
 * handle_table_test.c). */
KTEST(port_receive_closes_a_handle_it_could_not_report)
{
    port_test_fail_attached_info_copy(true);
    int failed = run_probe("porthandle", NULL);
    port_test_fail_attached_info_copy(false);
    KCHECK_EQ(failed, 0);
}

/*
 * The old-binary check: two programs built from tests/abi-v1/'s pinned
 * sources, which include nothing of today's tree - the numbers, layouts,
 * start code and linker script are version 1's, written out by hand - so
 * they behave like apps built when version 1 was new. Each one's exit
 * code is its number of failed checks.
 */
KTEST(abi_v1_old_binaries_still_run)
{
    static const char *const programs[] = { "abiv1basic", "abiv1threads", "abiv1more" };
    struct cred user = CRED_USER;
    for (size_t i = 0; i < sizeof programs / sizeof programs[0]; i++) {
        const char *argv[] = { programs[i] };
        struct process *p = NULL;
        int err = process_spawn_as(programs[i], argv, 1, NULL, "/", 0, &user, &p);
        KCHECK_EQ(err, 0);
        if (err != 0)
            continue;
        int code = -1;
        if (process_wait(p, &code, false, timer_deadline_ms(60000)) != 0) {
            process_kill(p);
            process_wait(p, &code, false, WAIT_FOREVER);
            code = -1;
        }
        process_release(p);
        KCHECK_EQ(code, 0);
    }
}

/*
 * K463: the stronger old-binary check. abiv1era is abiprobe built from
 * the last commit whose interface was v1 alone (8b49635, before
 * v1.1.lock), by that tree's own headers, library, start code and linker
 * script (tests/abi-v1/era.sh) - an app built while v1 was new, not a
 * header written out by hand. Its default checks and the reserved rule
 * must still pass on today's kernel, as they did on that day's. It is on
 * the image only when the build had the commit (a full clone, or
 * KOVALEN_ABI_V1_FETCH=1); without it this says it was skipped, and why.
 */
KTEST(abi_v1_era_abiprobe_still_passes)
{
    int code = run_program("abiv1era", NULL, NULL, true);
    if (code == -ENOENT) {
        kprintf("(skipped: abiv1era is not on this image - the build's git history lacked "
                "the v1-era commit; see tests/abi-v1/era.sh) ");
        return;
    }
    KCHECK_EQ(code, 0);                         /* failed checks, if any */
    struct cred root = CRED_ROOT;
    KCHECK_EQ(run_program("abiv1era", "reserved", &root, false), 0);
}

/*
 * K462: struct agent_grant's reserved fields. A grant is given to an
 * agent of a person's account (AGENT_GRANT, AGENT_ASK); abiprobe has
 * neither, so this checks the one check both calls make,
 * agent_grant_valid (security/agents.c: grant_prepare and agent_ask), row
 * by row with a control as abiprobe does: each grant is valid with its
 * reserved place 0 and refused with it set.
 */
KTEST(agent_grants_refuse_reserved_fields)
{
    static struct agent_grant folder, net, g;
    memset(&folder, 0, sizeof folder);
    folder.kind = AGENT_GRANT_FOLDER;
    folder.rights = AGENT_RIGHT_READ;
    strlcpy(folder.path, "/home", sizeof folder.path);
    memset(&net, 0, sizeof net);
    net.kind = AGENT_GRANT_NET;
    net.protocol = NET_FW_PROTO_TCP;
    net.port_first = net.port_last = 443;
    const struct agent_grant *kinds[] = { &folder, &net };
    for (int k = 0; k < 2; k++) {
        KCHECK(agent_grant_valid(kinds[k]));            /* the control */
        for (int place = 0; place < 4; place++) {
            g = *kinds[k];
            if (place == 0)
                g.reserved0 = 1;
            else
                g.reserved[place - 1] = 1u << 31;
            KCHECK(!agent_grant_valid(&g));
        }
    }
}

/* Review r3, finding 2: /bin/homes printed the recovery key with
 * SYS_CONSOLE_WRITE, which copies the console's text to the serial port.
 * CONSOLE_WRITE_SCREEN_ONLY keeps it off the serial port; only the
 * foreground program may use it; unknown flag bits are refused. */
/* Does a line of the console's scrollback hold `length` `ch` in a row? */
static bool scrollback_holds_run(uint32_t ch, unsigned length)
{
    uint64_t count = screen_scrollback_count();
    for (uint64_t back = 1; back <= count; back++) {
        const struct sb_cell *line = screen_scrollback_line(back);
        if (line == NULL)
            break;
        unsigned run = 0;
        for (uint64_t i = 0; i < screen_columns(); i++) {
            run = sb_cell_char(line[i]) == ch ? run + 1 : 0;
            if (run >= length)
                return true;
        }
    }
    return false;
}

KTEST(console_write_screen_only_keeps_text_off_the_serial_port)
{
    const char *argv[] = { "abiprobe", "screen-only" };
    struct process *p;
    /* In the background: refused, nothing shown. */
    KCHECK_EQ(process_spawn_as("abiprobe", argv, 2, NULL, "/", 0, NULL, &p), 0);
    int code = -1;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    KCHECK_EQ(code, 1);

    /* In the foreground: 2000 bytes on the screen, one short note on the
     * serial port (other kernel lines may come meanwhile: far below the
     * text's size all the same). */
    uint64_t serial_before = serial_bytes_written();
    KCHECK_EQ(process_spawn_as("abiprobe", argv, 2, NULL, "/", SPAWN_FOREGROUND, NULL, &p), 0);
    code = -1;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    process_set_foreground(0);          /* the test owns the console again */
    KCHECK_EQ(code, 0);
    KCHECK(serial_bytes_written() - serial_before < 1000);
    /* K1220: its end wiped that text from the screen and the scrollback -
     * the screen's lines go in (as `clear`) and no line holds a run of
     * its 49 'S'. */
    kprintf("\f");
    KCHECK(!scrollback_holds_run('S', 40));
}
