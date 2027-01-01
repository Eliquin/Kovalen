/*
 * security.h - the user library's side of SYS_SECURITY (abi/security.h)
 * and of the login operations added with it (S3, S4, S10).
 *
 *   security_status(&s)               the security service, the store,
 *                                     execution control (anyone)
 *   security_places(list, max)        the places programs may run from
 *                                     besides /bin (anyone)
 *   security_allow(path, flags)       root: let programs run from there
 *   security_disallow(path)           root: not any more
 *   security_check_exec(path)         would a program there run? 0 or
 *                                     -EUNTRUSTED (anyone)
 *   security_events(list, max, after) root: the security log
 *   security_report(text)             add a line to the security log
 *   security_log_anchors(list, max)   root: where each log's chain began
 *                                     and ended in this boot (K439)
 *   security_random_fold()            the person: fold the random
 *                                     generator's pool into a new key now
 *                                     (-EAGAIN: once a second at most)
 *
 *   login_change(name, old, new)      the login screen: root's forced
 *                                     password change (S10)
 *   login_wait(name)                  the login and lock screens: ms to
 *                                     wait before `name` may be tried
 */
#ifndef USER_SECURITY_H
#define USER_SECURITY_H

#include "kovalen.h"
#include "abi/security.h"
#include "abi/agent.h"

static inline int security_status(struct security_status *out)
{ return (int)syscall2(SYS_SECURITY, SECURITY_STATUS, out); }
static inline long security_places(struct security_place *out, size_t max)
{ return (long)syscall3(SYS_SECURITY, SECURITY_PLACES, out, max); }
static inline int security_allow(const char *path, uint32_t flags)
{ return (int)syscall3(SYS_SECURITY, SECURITY_ALLOW, path, flags); }
static inline int security_disallow(const char *path)
{ return (int)syscall2(SYS_SECURITY, SECURITY_DISALLOW, path); }
static inline int security_check_exec(const char *path)
{ return (int)syscall2(SYS_SECURITY, SECURITY_CHECK_EXEC, path); }
static inline long security_events(struct security_event *out, size_t max, uint64_t after)
{ return (long)syscall4(SYS_SECURITY, SECURITY_EVENTS, out, max, after); }
static inline int security_report(const char *text)
{ return (int)syscall2(SYS_SECURITY, SECURITY_REPORT, text); }
static inline int security_random_fold(void)
{ return (int)syscall1(SYS_SECURITY, SECURITY_RANDOM_FOLD); }
/* root: the kernel's record of the logs' chains this boot (K439). */
static inline long security_log_anchors(struct security_log_anchor *out, size_t max)
{ return (long)syscall3(SYS_SECURITY, SECURITY_LOG_ANCHORS, out, max); }
/* Installed apps (abi/security.h; the installer is `kondensar install`). */
static inline int security_app_begin(const char *name, char *staging_out)
{ return (int)syscall3(SYS_SECURITY, SECURITY_APP_BEGIN, name, staging_out); }
static inline int security_app_commit(const char *name, const char *staging, const char *program)
{ return (int)syscall4(SYS_SECURITY, SECURITY_APP_COMMIT, name, staging, program); }
static inline int security_app_abort(const char *staging)
{ return (int)syscall2(SYS_SECURITY, SECURITY_APP_ABORT, staging); }
static inline int security_app_remove(const char *name)
{ return (int)syscall2(SYS_SECURITY, SECURITY_APP_REMOVE, name); }
static inline long security_apps(struct security_app *out, size_t max)
{ return (long)syscall3(SYS_SECURITY, SECURITY_APP_LIST, out, max); }
static inline long security_app_check(const char *name, char *out, size_t size)
{ return (long)syscall4(SYS_SECURITY, SECURITY_APP_CHECK, name, out, size); }
/* The protected service only (user/programs/securityk.c). */
static inline long security_service_wait(struct security_request *out, uint64_t timeout_ms)
{ return (long)syscall3(SYS_SECURITY, SECURITY_SERVICE_WAIT, out, timeout_ms); }
static inline int security_service_done(uint64_t id, int64_t result)
{ return (int)syscall3(SYS_SECURITY, SECURITY_SERVICE_DONE, id, result); }

/* Agents (abi/agent.h, docs/AGENTS.md; the program is `agents`). */
static inline int64_t agent_create(const char *name, uint32_t owner_uid)
{ return syscall3(SYS_SECURITY, AGENT_CREATE, name, owner_uid); }
static inline int agent_remove(uint32_t id)
{ return (int)syscall2(SYS_SECURITY, AGENT_REMOVE, id); }
static inline int64_t agent_grant(uint32_t id, const struct agent_grant *grant)
{ return syscall3(SYS_SECURITY, AGENT_GRANT, id, grant); }
static inline int agent_revoke(uint32_t id, uint32_t grant_id)
{ return (int)syscall3(SYS_SECURITY, AGENT_REVOKE, id, grant_id); }
static inline int64_t agent_spawn(uint32_t id, const struct agent_spawn *spawn)
{ return syscall3(SYS_SECURITY, AGENT_SPAWN, id, spawn); }
static inline int agent_pause(uint32_t id)
{ return (int)syscall2(SYS_SECURITY, AGENT_PAUSE, id); }
static inline int agent_resume(uint32_t id)
{ return (int)syscall2(SYS_SECURITY, AGENT_RESUME, id); }
static inline long agent_stop(uint32_t id)
{ return (long)syscall2(SYS_SECURITY, AGENT_STOP, id); }
static inline long agent_list(struct agent_info *out, size_t max)
{ return (long)syscall3(SYS_SECURITY, AGENT_LIST, out, max); }
static inline long agent_grants(uint32_t id, struct agent_grant *out, size_t max)
{ return (long)syscall4(SYS_SECURITY, AGENT_GRANTS, id, out, max); }
static inline long agent_records(uint32_t id, struct agent_record *out, size_t max,
                                 uint64_t after)
{ return (long)syscall5(SYS_SECURITY, AGENT_RECORDS, id, (uint64_t)(uintptr_t)out, max, after); }
static inline int agent_self(struct agent_info *out)
{ return (int)syscall2(SYS_SECURITY, AGENT_SELF, out); }
/* What Ctrl+Alt+Pause did (K434): root and the person logged in. */
static inline int agent_stop_key(struct agent_stop_key *out)
{ return (int)syscall2(SYS_SECURITY, AGENT_STOP_KEY, out); }
/* Asking the person (TK5b): an agent asks; the person (their desktop's
 * dialog, or `agents answer`) answers. */
static inline int64_t agent_ask(const struct agent_ask *ask)
{ return syscall2(SYS_SECURITY, AGENT_ASK, ask); }
static inline long agent_questions(struct agent_question *out, size_t max)
{ return (long)syscall3(SYS_SECURITY, AGENT_QUESTIONS, out, max); }
static inline int64_t agent_answer(uint32_t question, uint32_t answer, uint32_t duration_s)
{ return syscall4(SYS_SECURITY, AGENT_ANSWER, question, answer, duration_s); }

/* K1433: a system service's refusal of agent `agent`'s request (the agent
 * and pid as SYS_PORT_RECEIVE_WHO gave them for that message) into the
 * agent's action record: `what` was asked, `rule` decided, `result` is
 * what the service answered. Texts are cut to fit and made plain ASCII
 * (anything else a '?'), so the kernel's text rule always passes. 0, or
 * the kernel's refusal (abi/agent.h) - a service goes on either way. */
static inline void agent_refusal_text(char *out, size_t size, const char *in)
{
    size_t n = 0;
    for (; in != NULL && in[n] != '\0' && n + 1 < size; n++) {
        unsigned char c = (unsigned char)in[n];
        out[n] = c < 0x20 || c >= 0x7f ? '?' : (char)c;
    }
    if (n == 0)
        out[n++] = '?';
    out[n] = '\0';
}
static inline int agent_service_refused(uint32_t agent, int64_t pid, int32_t result,
                                        const char *what, const char *rule)
{
    struct agent_service_refusal r;
    memset(&r, 0, sizeof r);
    r.version = AGENT_REFUSAL_VERSION;
    r.agent = agent;
    r.pid = pid;
    r.result = result;
    agent_refusal_text(r.what, sizeof r.what, what);
    agent_refusal_text(r.rule, sizeof r.rule, rule);
    return (int)syscall2(SYS_SECURITY, AGENT_SERVICE_REFUSED, &r);
}

static inline int login_change(const char *name, const char *old_password,
                               const char *new_password)
{ return (int)syscall4(SYS_LOGIN, LOGIN_CHANGE, name, old_password, new_password); }
static inline int64_t login_wait(const char *name)
{ return syscall4(SYS_LOGIN, LOGIN_WAIT, name, 0, 0); }
/* The root dialog (portalk only, TK5c): start one program of the
 * kernel's list as root -> its pid (wait_child for its exit code). K1400:
 * root's password is asked on the kernel's secure screen, never here -
 * the request's password is empty, `ask` says who asked; -EINPROGRESS
 * while the secure screen asks: call again with the same bytes. */
static inline int64_t login_root_run(const struct login_root_ask *ask,
                                     struct login_root_run *request)
{ return syscall4(SYS_LOGIN, LOGIN_ROOT_RUN, ask, 0, request); }
/* The same with a version-2 request (K539: LOGIN_ROOT_JOB_PROGRAM starts
 * a boot-image /bin program as root, detached -> its pid, not ours to
 * wait for). `ask` may be NULL only for LOGIN_ROOT_JOB_REFUSED. */
static inline int64_t login_root_run2(const struct login_root_ask *ask,
                                      struct login_root_run2 *request)
{ return syscall4(SYS_LOGIN, LOGIN_ROOT_RUN, ask, 0, request); }
/* The secure screen only (K1400): the root request it was started for,
 * and the person's answer (root's password, or NULL: refused) to the
 * request numbered `request` (login_secure_root.request). */
static inline int64_t login_secure_root_info(struct login_secure_root *out)
{ return syscall4(SYS_LOGIN, LOGIN_SECURE_ROOT_INFO, 0, 0, out); }
static inline int64_t login_secure_root_answer(const char *password, uint64_t request)
{ return syscall4(SYS_LOGIN, LOGIN_SECURE_ROOT_ANSWER, 0, password, request); }
/* The same for a request that creates an account (K1401): its new
 * password, twice, with root's. */
static inline int64_t login_secure_root_answer_new(const struct login_root_new_password *fresh,
                                                   const char *password, uint64_t request)
{ return syscall4(SYS_LOGIN, LOGIN_SECURE_ROOT_ANSWER, fresh, password, request); }
/* The desktop names the portalk it started for a root dialog (K488):
 * only that one may call login_root_run (0: none). */
static inline int login_root_dialog(int64_t pid)
{ return (int)syscall4(SYS_LOGIN, LOGIN_ROOT_DIALOG, 0, 0, pid); }
/* The caller's own password (the logged-in person, not an agent). */
static inline int login_password(const char *old_password, const char *new_password)
{ return (int)syscall4(SYS_LOGIN, LOGIN_PASSWORD, 0, old_password, new_password); }

#endif
