/*
 * agent_limits_test.c - what an agent's program may not do with the
 * scheduler and the clock (audit 2: K859, K860).
 *
 * The audit found that an agent's program could raise a priority the
 * person lowered back to NORMAL. Here an agent's program (user/programs/
 * syscalltest.c, "agentlimits") checks from the inside that it may lower
 * its priority but not raise it again; it exits 0 when all held. (An
 * agent's program always runs as the agent's owner - agent_spawn_check -
 * so the clock's and HIGH's refusals for a root agent are a second wall
 * that no program can reach: there is nothing to run them as.)
 */
#include <stdint.h>
#include "test/ktest.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "security/agents.h"
#include "abi/process.h"
#include "lib/errno.h"
#include "drivers/timer.h"
#include "sched/wait.h"

KTEST(an_agent_only_lowers_its_programs_priority)
{
    static unsigned run;
    char name[16] = "ktlimits0";
    name[8] = (char)('0' + run++ % 10);     /* a removed name may stay taken a while */
    uint32_t agent = 0;
    KCHECK_EQ(agent_create(name, UID_USER, UID_ROOT, &agent), 0);
    if (agent == 0)
        return;
    struct cred user = { UID_USER, GID_USERS, 0 };
    const char *argv[] = { "syscalltest", "agentlimits" };
    struct process *p = NULL;
    int err = process_spawn_agent(argv[0], argv, 2, NULL, "/", 0, &user, NULL, NULL, NULL,
                                  agent, &p);
    KCHECK_EQ(err, 0);
    int code = -1;
    if (err == 0 && p != NULL) {
        if (process_wait(p, &code, false, timer_deadline_ms(20000)) < 0) {
            process_kill(p);
            process_wait(p, &code, false, WAIT_FOREVER);
            code = -1;
        }
        process_release(p);
    }
    KCHECK_EQ(code, 0);
    KCHECK_EQ(agent_remove(agent, UID_ROOT), 0);
}
