/*
 * init_client.c - asking initk, process 1, about the services; and
 * power(), which goes through it. See init_client.h.
 *
 * ONE ANSWER PORT PER CALL
 * The answer port is made for one request and closed after it. A port
 * kept between calls would hold on to a late answer (a call that timed
 * out) and hand it to the next call as if it were its own; a fresh port
 * can only ever hold the answer to this request.
 *
 * TRUSTING THE ANSWER
 * Only process 1 may publish the name "init" (the kernel refuses everyone
 * else), so the answer comes from initk. It is still checked like any
 * input: a program must not read past an array because a count was
 * wrong, nor print a name that doesn't end.
 */
#include "init_client.h"

/* Send and wait; *no_port is set when there is no port "init" at all
 * (so power() can tell "no initk" from initk's own answers). */
static int call(const struct init_request *rq, struct init_reply *reply, uint64_t timeout_ms,
                bool *no_port)
{
    *no_port = false;
    memset(reply, 0, sizeof *reply);
    int init = port_lookup(INIT_PORT_NAME);
    if (init < 0) {
        *no_port = init == -ENOENT;
        return init;
    }
    int answers = port_create();
    if (answers < 0) {
        handle_close(init);
        return answers;
    }
    /* initk may send on the attached port and must be able to close its
     * copy; it never gets RIGHT_RECEIVE (the kernel strips it anyway). */
    int err = port_send(init, rq, sizeof *rq, answers, RIGHT_SEND | RIGHT_TRANSFER);
    handle_close(init);
    if (err < 0) {
        handle_close(answers);
        return err;
    }
    /* Wait, again after a signal, until the deadline. */
    uint64_t start = uptime_ms();
    uint64_t deadline = timeout_ms >= TIMEOUT_FOREVER - start ? TIMEOUT_FOREVER
                      : start + timeout_ms;
    struct port_message_info info;
    long n;
    for (;;) {
        uint64_t left = TIMEOUT_FOREVER;
        if (deadline != TIMEOUT_FOREVER) {
            uint64_t now = uptime_ms();
            left = now < deadline ? deadline - now : 0;
        }
        n = port_receive(answers, reply, sizeof *reply, &info, left);
        if (n != -EINTR || left == 0)
            break;
    }
    handle_close(answers);
    if (n < 0) {
        memset(reply, 0, sizeof *reply);
        /* Interrupted at the deadline, or "nothing there" from the last
         * look: initk did not answer in time either way. */
        return n == -EINTR || n == -EAGAIN ? -ETIMEDOUT : (int)n;
    }
    if (info.handle >= 0)
        handle_close(info.handle);      /* an answer carries no handle */
    if ((size_t)n != sizeof *reply || reply->op != rq->op || reply->result > 0) {
        memset(reply, 0, sizeof *reply);
        return -EPROTO;
    }
    /* What the operation's answer holds must make sense. */
    if (reply->result == 0 && rq->op == INIT_MSG_LIST) {
        if (reply->count > INIT_LIST_PAGE || reply->count > reply->total) {
            memset(reply, 0, sizeof *reply);
            return -EPROTO;
        }
        for (uint32_t i = 0; i < reply->count; i++)
            reply->list[i].name[INIT_SERVICE_NAME_SIZE - 1] = '\0';
    }
    if (reply->result == 0 && rq->op == INIT_MSG_STATUS) {
        reply->status.name[sizeof reply->status.name - 1] = '\0';
        reply->status.description[sizeof reply->status.description - 1] = '\0';
        reply->status.why[sizeof reply->status.why - 1] = '\0';
        reply->status.user[sizeof reply->status.user - 1] = '\0';
    }
    if (reply->result == 0 && rq->op == INIT_MSG_LOG) {
        if (reply->count > 1 || (reply->count == 1 && reply->log.number < rq->arg) ||
            (reply->count == 1 && reply->log.number >= reply->total)) {
            memset(reply, 0, sizeof *reply);
            return -EPROTO;
        }
        reply->log.text[sizeof reply->log.text - 1] = '\0';
    }
    return reply->result;
}

int init_client_call(const struct init_request *rq, struct init_reply *reply,
                     uint64_t timeout_ms)
{
    bool no_port;
    return call(rq, reply, timeout_ms, &no_port);
}

bool init_client_up(void)
{
    int init = port_lookup(INIT_PORT_NAME);
    if (init < 0)
        return false;
    handle_close(init);
    return true;
}

/* A request naming one service; the name checked first. */
static int named_request(uint32_t op, const char *name, struct init_request *rq)
{
    if (name == NULL || name[0] == '\0')
        return -EINVAL;
    if (strlen(name) >= INIT_SERVICE_NAME_SIZE)
        return -ENAMETOOLONG;
    if (!init_service_name_valid(name))
        return -EINVAL;
    memset(rq, 0, sizeof *rq);
    rq->op = op;
    strlcpy(rq->name, name, sizeof rq->name);
    return 0;
}

int init_client_list(struct init_service_brief *out, size_t max, size_t *total)
{
    if (out == NULL && max > 0)
        return -EINVAL;
    struct init_reply reply;
    struct init_request rq;
    size_t stored = 0, known = 0;
    /* Pages from index `stored` on, until all are read or `out` is full;
     * one page even when max is 0, to learn the total. A page that brings
     * nothing ends it (services can't vanish, but initk is not trusted to
     * be right about that). */
    do {
        memset(&rq, 0, sizeof rq);
        rq.op = INIT_MSG_LIST;
        rq.arg = (uint32_t)stored;
        int err = init_client_call(&rq, &reply, INIT_CLIENT_TIMEOUT_MS);
        if (err < 0)
            return err;
        known = reply.total;
        if (reply.count == 0)
            break;
        for (uint32_t i = 0; i < reply.count && stored < max; i++)
            out[stored++] = reply.list[i];
    } while (stored < max && stored < known);
    if (total != NULL)
        *total = known;
    return (int)stored;
}

int init_client_status(const char *name, struct init_service_status *out)
{
    if (out == NULL)
        return -EINVAL;
    struct init_request rq;
    int err = named_request(INIT_MSG_STATUS, name, &rq);
    if (err < 0)
        return err;
    struct init_reply reply;
    err = init_client_call(&rq, &reply, INIT_CLIENT_TIMEOUT_MS);
    if (err < 0)
        return err;
    *out = reply.status;
    return 0;
}

int init_client_control(uint32_t op, const char *name)
{
    if (op != INIT_MSG_START && op != INIT_MSG_STOP && op != INIT_MSG_RESTART &&
        op != INIT_MSG_ENABLE && op != INIT_MSG_DISABLE)
        return -EINVAL;
    struct init_request rq;
    int err = named_request(op, name, &rq);
    if (err < 0)
        return err;
    struct init_reply reply;
    return init_client_call(&rq, &reply, INIT_CLIENT_TIMEOUT_MS);
}

int init_client_log(const char *name, struct init_log_line *out, size_t max)
{
    if (out == NULL && max > 0)
        return -EINVAL;
    struct init_request rq;
    int err = named_request(INIT_MSG_LOG, name, &rq);
    if (err < 0)
        return err;
    /* From the oldest initk still has on; each answer says its number,
     * so lines logged meanwhile are neither skipped nor doubled. Keep the
     * last `max`. */
    size_t stored = 0;
    for (unsigned asked = 0; asked < 4 * INIT_LOG_KEPT; asked++) {
        struct init_reply reply;
        err = init_client_call(&rq, &reply, INIT_CLIENT_TIMEOUT_MS);
        if (err < 0)
            return err;
        if (reply.count == 0)
            break;
        if (max > 0) {
            if (stored == max) {
                memmove(out, out + 1, (max - 1) * sizeof *out);
                stored--;
            }
            out[stored++] = reply.log;
        }
        rq.arg = reply.log.number + 1;
    }
    return (int)stored;
}

static int power_request(unsigned action, bool *no_port)
{
    *no_port = false;
    if (action != POWER_OFF && action != POWER_RESTART)
        return -EINVAL;
    struct init_request rq;
    memset(&rq, 0, sizeof rq);
    rq.op = INIT_MSG_POWER;
    rq.arg = action;
    struct init_reply reply;
    return call(&rq, &reply, INIT_CLIENT_TIMEOUT_MS, no_port);
}

int init_client_power(unsigned action)
{
    bool no_port;
    return power_request(action, &no_port);
}

/*
 * power() - see kovalen.h. initk decides and stops the services in order
 * before the machine goes off. Only when there is no initk at all (no
 * port "init": a rescue boot, the kernel's tests) does the program ask
 * the kernel itself; initk's own refusals (-EPERM, -EBUSY) stand.
 */
int power(unsigned action)
{
    bool no_port;
    int err = power_request(action, &no_port);
    if (err == -ENOENT && no_port)
        return power_syscall(action);
    return err;
}

/* ------------------------------------------------------------- words -- */

const char *init_state_text(uint8_t state)
{
    switch (state) {
    case INIT_STATE_STOPPED:  return "stopped";
    case INIT_STATE_STARTING: return "starting";
    case INIT_STATE_READY:    return "ready";
    case INIT_STATE_STOPPING: return "stopping";
    case INIT_STATE_WAITING:  return "waiting to restart";
    case INIT_STATE_FAILED:   return "failed";
    default:                  return "unknown";
    }
}

const char *init_boot_text(uint8_t boot)
{
    switch (boot) {
    case INIT_BOOT_ENABLED:  return "enabled";
    case INIT_BOOT_DISABLED: return "disabled";
    case INIT_BOOT_REQUIRED: return "required";
    default:                 return "unknown";
    }
}

const char *init_boot_list_text(uint8_t boot_list)
{
    switch (boot_list) {
    case INIT_BOOT_LIST_ENCRYPTED:
        return "With encrypted homes, root's list is read once they open at a boot's first "
               "login: until then the service starts, and is stopped then.";
    case INIT_BOOT_LIST_MEMORY:
        return "This won't last past this boot: there is no disk for the homes, so root's "
               "list is in memory and forgotten at shutdown.";
    case INIT_BOOT_LIST_LOCKED:
        return "This won't be kept: root's home is not open yet (the encrypted homes are "
               "locked), and the change is lost when they open.";
    default:
        return NULL;
    }
}

bool init_service_name_valid(const char *name)
{
    if (name == NULL)
        return false;
    size_t n = 0;
    for (; name[n] != '\0'; n++) {
        char c = name[n];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '-' || c == '_';
        if (!ok || n + 1 >= INIT_SERVICE_NAME_SIZE)
            return false;
    }
    return n > 0;
}

void init_flags_text(uint8_t flags, char *out, size_t size)
{
    static const struct { uint8_t flag; const char *text; } notes[] = {
        { INIT_SERVICE_CRITICAL,  "critical" },
        { INIT_SERVICE_PROTECTED, "protected" },
        { INIT_SERVICE_SESSION,   "session" },
        { INIT_SERVICE_NET,       "network service" },
        { INIT_SERVICE_ACCOUNTS,  "account service" },
        { INIT_SERVICE_LEFT_OUT,  "left out of this boot" },
    };
    if (size == 0)
        return;
    out[0] = '\0';
    size_t used = 0;
    for (size_t i = 0; i < sizeof notes / sizeof notes[0] && used < size - 1; i++) {
        if (!(flags & notes[i].flag))
            continue;
        size_t n = snprintf(out + used, size - used, "%s%s", used > 0 ? ", " : "", notes[i].text);
        used += n < size - used ? n : size - used - 1;     /* cut off: full */
    }
}

void init_since_text(uint64_t since_ms, char *out, size_t size)
{
    uint64_t s = since_ms / 1000;
    if (s < 60)
        snprintf(out, size, "%lu.%lu s after boot", (unsigned long)s,
                 (unsigned long)(since_ms % 1000 / 100));
    else if (s < 3600)
        snprintf(out, size, "%lu min %02lu s after boot", (unsigned long)(s / 60),
                 (unsigned long)(s % 60));
    else
        snprintf(out, size, "%lu h %02lu min after boot", (unsigned long)(s / 3600),
                 (unsigned long)(s / 60 % 60));
}

void init_last_exit_text(const struct init_service_status *status, char *out, size_t size)
{
    if (!(status->flags & INIT_SERVICE_EXITED))
        snprintf(out, size, "none yet");
    else
        describe_exit_code(status->last_exit, out, size);
}
