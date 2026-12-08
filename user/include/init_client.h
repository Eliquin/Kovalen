/*
 * init_client.h - asking initk, process 1, about the services
 * (docs/SERVICES.md section 6, abi/init.h).
 *
 *   struct init_service_brief list[64];
 *   size_t total;
 *   int n = init_client_list(list, 64, &total);
 *   int err = init_client_control(INIT_MSG_RESTART, "netd");
 *
 * Every request is one message to the port named "init", with a port of
 * our own attached for the answer; the answer is checked (its size, that
 * it answers the operation asked, counts within their arrays, strings
 * ending inside their fields) before anything of it is used. Each call
 * makes its own answer port and closes it again, on every path, so a
 * late answer to a call that timed out can never be taken for the answer
 * to the next one.
 *
 * ERRORS
 * Besides initk's own answers (reply.result: -EPERM not allowed, -ENOENT
 * no such service, -EINVAL a bad request or a service left out of this
 * boot, -EBUSY shutting down, -EALREADY nothing to do), the calls here
 * give:
 *   -ENOENT     no port "init": initk is not running (no process 1, as in
 *               a rescue boot or the kernel's tests). Use init_client_up()
 *               when the two -ENOENTs must be told apart.
 *   -ETIMEDOUT  initk did not answer in time
 *   -EPROTO     the answer broke the protocol (size, operation, counts)
 *   -EINVAL / -ENAMETOOLONG   a request that can't be right (a bad name,
 *               an unknown power action), refused before it is sent
 */
#ifndef USER_INIT_CLIENT_H
#define USER_INIT_CLIENT_H

#include "kovalen.h"
#include "abi/init.h"

/* How long the helpers wait for initk's answer. It answers from its event
 * loop, so this is only reached when it is stuck. */
#define INIT_CLIENT_TIMEOUT_MS  3000

/* Send `rq` and wait at most `timeout_ms` for the answer, into *reply.
 * Returns reply->result (0 or initk's negative error), or a negative
 * error of the call itself (see above). On an error of the call itself
 * *reply is zeroed. */
int init_client_call(const struct init_request *rq, struct init_reply *reply,
                     uint64_t timeout_ms);

/* True if the port "init" exists now (initk is running). */
bool init_client_up(void);

/* Every service, page by page, into out[0..max): returns how many were
 * stored, or a negative error; *total (may be NULL) gets how many initk
 * has, which can be more than max. max may be 0 to learn the total. */
int init_client_list(struct init_service_brief *out, size_t max, size_t *total);

/* One service in detail. 0 or a negative error. */
int init_client_status(const char *name, struct init_service_status *out);

/* INIT_MSG_START, INIT_MSG_STOP or INIT_MSG_RESTART for service `name`
 * (root only); INIT_MSG_ENABLE or INIT_MSG_DISABLE (root only: whether it
 * starts at the next boot, K148). 0 or a negative error. */
int init_client_control(uint32_t op, const char *name);

/* Service `name`'s last lines (INIT_MSG_LOG, root only): at most `max`,
 * the newest, oldest first. Returns how many, or a negative error. */
int init_client_log(const char *name, struct init_log_line *out, size_t max);

/* Ask initk to switch off (POWER_OFF) or restart (POWER_RESTART). 0 means
 * initk has begun stopping the services; this program is stopped with the
 * rest a moment later. power() (kovalen.h) is this with a fallback for a
 * system without initk. */
int init_client_power(unsigned action);

/* ---------------------------------------------------- words, for people -- */

/* "stopped", "starting", "ready", "stopping", "waiting to restart",
 * "failed"; "unknown" for a number this program doesn't know. */
const char *init_state_text(uint8_t state);

/* Whether it starts at boot (INIT_BOOT_*): "enabled", "disabled",
 * "required" (the system needs it: it can't be disabled); "unknown". */
const char *init_boot_text(uint8_t boot);

/* Whether a change at boot will last (INIT_BOOT_LIST_*, STATUS's
 * boot_list), said plainly: NULL when it simply counts from the next boot
 * on; else "With encrypted homes, root's list is read once they open at
 * a boot's first login: until then the service starts." and the like. */
const char *init_boot_list_text(uint8_t boot_list);

/* A service name initk could have: 1 to 31 letters, digits, '-' and '_'
 * (docs/SERVICES.md section 4). */
bool init_service_name_valid(const char *name);

/* The notes for a service's flags, comma separated: "critical, protected,
 * session, left out of this boot"; "" when none applies. */
void init_flags_text(uint8_t flags, char *out, size_t size);

/* A moment as time since boot: "12.3 s after boot", "4 min 07 s after
 * boot", "2 h 05 min after boot". */
void init_since_text(uint64_t since_ms, char *out, size_t size);

/* How the service's last run ended: describe_exit_code()'s words ("exit
 * code 3", "killed", "crashed: page fault", ...), or "none yet" when it
 * has not ended a run (no INIT_SERVICE_EXITED). */
void init_last_exit_text(const struct init_service_status *status, char *out, size_t size);

#endif
