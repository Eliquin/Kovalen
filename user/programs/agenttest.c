/*
 * agenttest - what a program running AS AN AGENT gets from the system
 * calls (the kernel test src/security/agents_test.c starts it with
 * AGENT_SPAWN's path, process_spawn_agent; docs/AGENTS.md).
 *
 *   agenttest check FOLDER OUTSIDE PID    the whole lot (exit code =
 *                                         failures): FOLDER is its read-
 *                                         write grant, OUTSIDE a folder it
 *                                         has none for (with a file x),
 *                                         PID a program of the person's
 *   agenttest child ID                    am I agent ID? (0 yes)
 *   agenttest hold FILE                   open FILE, read it again and
 *                                         again until the handle is taken
 *                                         away (a revocation): 0, or 1
 *                                         after 20 s
 *   agenttest parkhold FILE               park FILE's handle in its own
 *                                         port and take it back at once,
 *                                         then read it as hold does (K889:
 *                                         a revocation between the
 *                                         receive's check and install):
 *                                         0 taken away, 3 refused at the
 *                                         receive, 1 after 20 s
 *   agenttest losthold FILE               park FILE's handle in its own
 *                                         port; the kernel test makes the
 *                                         receive fail to tell the handle
 *                                         (-EFAULT, audit 7 K960: that
 *                                         path once kept the agent's map
 *                                         lock); then open FILE again and
 *                                         hold it as hold does: 0 taken
 *                                         away, 4 the receive didn't fail,
 *                                         2 error, 1 after 20 s
 *   agenttest accepthold PORT             listen on 127.0.0.1:PORT, accept
 *                                         one connection and hold it as
 *                                         hold does (K889: a revocation
 *                                         between accept's check and the
 *                                         handle's install): 0 taken
 *                                         away, 3 refused at the accept,
 *                                         1 after 20 s, 2 error
 *   agenttest map FILE                    map FILE (private, read-only),
 *                                         close its handle, read the
 *                                         mapping once, then wait until
 *                                         it is gone (a revocation, K430;
 *                                         looked at with MEMORY_SYNC,
 *                                         which says -ENOMEM for an
 *                                         address nothing maps, so the
 *                                         wait itself never faults): 0,
 *                                         or 1 after 20 s
 *   agenttest refusecall                  AGENT_SERVICE_REFUSED (K1433):
 *                                         exit code = its refusal, negated
 *   agenttest servicecheck                as a service of initk's: every
 *                                         malformed or unasked-for refusal
 *                                         record refused (exit = failures)
 */
#include "kovalen.h"
#include "security.h"

static int failures;

#define EXPECT(call, expected)                                                 \
    do {                                                                       \
        int64_t got_ = (int64_t)(call);                                        \
        if (got_ != (int64_t)(expected)) {                                     \
            printf("agenttest: FAILED line %d: %s = %ld, expected %ld\n",      \
                   __LINE__, #call, (long)got_, (long)(expected));             \
            failures++;                                                        \
        }                                                                      \
    } while (0)

/* A decimal number (no sign). */
static int64_t number(const char *s)
{
    int64_t v = 0;
    for (; *s >= '0' && *s <= '9'; s++)
        v = v * 10 + (*s - '0');
    return v;
}

static int try_open(const char *path, unsigned flags)
{
    int h = file_open(path, flags);
    if (h < 0)
        return h;
    handle_close(h);
    return 0;
}

static int check(const char *folder, const char *outside, int64_t person_pid)
{
    char path[FILE_PATH_MAX], other[FILE_PATH_MAX];
    struct file_info info;
    struct agent_info me;
    EXPECT(agent_self(&me), 0);
    /* Its folder: everything. */
    snprintf(path, sizeof path, "%s/made-by-agent", folder);
    int h = file_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    EXPECT(h >= 0, 1);
    if (h >= 0) {
        EXPECT(file_write(h, "hello", 5), 5);
        handle_close(h);
    }
    EXPECT(try_open(path, FILE_READ), 0);
    EXPECT(file_stat(folder, &info), 0);
    EXPECT(try_open(folder, FILE_READ | FILE_DIRECTORY), 0);
    /* The system's programs: readable, not writable. */
    EXPECT(try_open("/bin/hello", FILE_READ), 0);
    EXPECT(try_open("/bin/hello", FILE_WRITE) < 0, 1);
    /* Outside: nothing, however spelled. */
    snprintf(other, sizeof other, "%s/x", outside);
    EXPECT(try_open(other, FILE_READ), -EACCES);
    EXPECT(file_stat(other, &info), -EACCES);
    EXPECT(try_open(outside, FILE_READ | FILE_DIRECTORY), -EACCES);
    /* A volume's free space: through its grant (and the system's
     * programs), not elsewhere - even on the same volume (K430). */
    struct fs_info space;
    EXPECT(fs_info(folder, &space), 0);
    EXPECT(fs_info("/bin", &space), 0);
    EXPECT(fs_info(outside, &space), -EACCES);
    /* FOLDER/../NAME/x, NAME being OUTSIDE's last part (the two are
     * side by side in the test). */
    const char *last = strrchr(outside, '/');
    snprintf(other, sizeof other, "%s/..%s/x", folder, last != NULL ? last : "/");
    EXPECT(try_open(other, FILE_READ), -EACCES);
    snprintf(other, sizeof other, "%s/new", outside);
    EXPECT(try_open(other, FILE_WRITE | FILE_CREATE), -EACCES);
    snprintf(other, sizeof other, "%s/moved", outside);
    EXPECT(file_rename(path, other), -EACCES);
    EXPECT(try_open("/tmp", FILE_READ | FILE_DIRECTORY), -EACCES);
    /* Confined lookups (K3) from its folder: inside works, out never. */
    int base = file_open(folder, FILE_READ | FILE_DIRECTORY);
    EXPECT(base >= 0, 1);
    if (base >= 0) {
        EXPECT(dir_create_beneath(base, "bn-agent"), 0);
        EXPECT(dir_delete_beneath(base, "bn-agent"), 0);
        snprintf(other, sizeof other, "..%s/x", last != NULL ? last : "/");
        EXPECT(file_open_beneath(base, other, FILE_READ), -EXDEV);
        EXPECT(file_open_beneath(base, outside, FILE_READ), -EXDEV);
        handle_close(base);
    }
    /* Relative paths start from where it was started: its folder. */
    EXPECT(try_open("made-by-agent", FILE_READ), 0);
    EXPECT(chdir(outside), -EACCES);
    EXPECT(file_delete(path), 0);
    /* No lot outside its grants: the clipboard, the services, sockets. */
    struct clipboard_info clip;
    EXPECT(syscall1(SYS_CLIPBOARD_INFO, &clip), -EACCES);
    EXPECT(port_lookup("init"), -EACCES);
    EXPECT(socket_create(SOCKET_STREAM, 0), -EACCES);
    /* The console (G8b): it may write to it, not read what the person
     * types there, nor change its mode (Ctrl+C, echo). */
    char key;
    EXPECT(console_read_timeout(&key, 1, 1), -EACCES);
    struct console_mode mode;
    EXPECT(console_mode(CONSOLE_MODE_GET, &mode), 0);
    EXPECT(console_mode(CONSOLE_MODE_SET, &mode), -EACCES);
    EXPECT(console_mode(CONSOLE_MODE_SET_FLUSH, &mode), -EACCES);
    /* Nor the keyboard itself, nor the rest of SYS_INPUT_CONFIG. Who
     * has it, only as its state (K437): no other program's pid, agent or
     * name, nor the console's dropped count. */
    struct input_owner owner;
    memset(&owner, 0xAB, sizeof owner);
    EXPECT(input_owner_get(&owner), 0);
    EXPECT(owner.version, INPUT_OWNER_VERSION);
    EXPECT(owner.size, (uint32_t)sizeof owner);
    EXPECT(owner.pid, 0);
    EXPECT(owner.agent, 0u);
    EXPECT(owner.barred_pid, 0);
    EXPECT(owner.console_dropped, 0u);
    EXPECT(owner.name[0], '\0');
    EXPECT((owner.flags & ~(uint32_t)(INPUT_OWNER_GRAB | INPUT_OWNER_SECURE | INPUT_OWNER_HOLD |
                                       INPUT_OWNER_BARRED)), 0u);
    struct input_config config;
    EXPECT(syscall2(SYS_INPUT_CONFIG, INPUT_CONFIG_GET, &config), -EACCES);
    EXPECT(syscall1(SYS_INPUT_OPEN, 0), -EACCES);
    /* Nor sound, the microphone above all: every op of SYS_AUDIO, the
     * microphone's (AUDIO_CAPTURE_OPEN up) included, is refused whatever
     * the arguments - it never records, asks, answers, un-mutes or
     * forgets. */
    for (uint64_t op = 0; op <= AUDIO_OP_END; op++) {
        long got = syscall5(SYS_AUDIO, op, 0, 0, 0, 0);
        if (got != -EACCES) {
            printf("agenttest: FAILED: SYS_AUDIO op %lu = %ld, expected -EACCES\n",
                   (unsigned long)op, got);
            failures++;
        }
    }
    /* It changes no agent, itself included. */
    EXPECT(agent_create("agenttest-x", AGENT_OWNER_SELF), -EPERM);
    EXPECT(agent_stop(me.id), -EPERM);
    /* Nor does it watch the stop key (K434). */
    struct agent_stop_key stop_key;
    EXPECT(agent_stop_key(&stop_key), -EPERM);
    struct agent_grant g;
    EXPECT(agent_grant_parse("read /", &g), true);
    EXPECT(agent_grant(me.id, &g), -EPERM);
    /* The person's other programs are not its to end. */
    EXPECT(signal_send(person_pid, 0), -EPERM);
    EXPECT(process_end(person_pid), -EACCES);   /* not in its lot at all */
    /* Its children are it too, and can't be otherwise. */
    char id_text[16];
    snprintf(id_text, sizeof id_text, "%u", me.id);
    const char *argv[] = { "agenttest", "child", id_text };
    int64_t pid = spawn("/bin/agenttest", argv, 3);
    EXPECT(pid > 0, 1);
    if (pid > 0) {
        int code = -1;
        EXPECT(wait_child(pid, &code), pid);
        EXPECT(code, 0);
    }
    /* Its records: what it was refused is there. */
    static struct agent_record records[AGENT_RECORDS_KEPT];
    long n = agent_records(me.id, records, AGENT_RECORDS_KEPT, 0);
    bool refusal = false;
    for (long i = 0; i < n; i++)
        refusal |= records[i].kind == AGENT_RECORD_FILE && records[i].result == -EACCES;
    EXPECT(refusal, true);
    /* The root dialog's call and the password change are the person's:
     * the agent's lot refuses all of SYS_LOGIN (-EACCES, recorded,
     * security/agents.c) before session.c - whose own check, an agent
     * gets -EPERM, is the second gate (TK5c). */
    struct login_root_run run;
    memset(&run, 0, sizeof run);
    run.version = LOGIN_ROOT_RUN_VERSION;
    run.argc = 2;
    for (int i = 0; i < 3; i++)
        run.std[i] = PIPE_SPAWN_INHERIT;
    snprintf(run.program, sizeof run.program, "settings");
    snprintf(run.args[0], sizeof run.args[0], "--delete-account");
    snprintf(run.args[1], sizeof run.args[1], "ktuser");
    EXPECT(login_root_run(NULL, &run), -EACCES);
    /* K1400: nor answer a root request on the secure screen, or read it:
     * only the person's keys on the kernel's own secure screen do. */
    EXPECT(login_secure_root_answer("toor", 1), -EACCES);
    EXPECT(login_secure_root_answer(NULL, 1), -EACCES);
    static struct login_secure_root shown_root;
    EXPECT(login_secure_root_info(&shown_root), -EACCES);
    /* K539: nor version 2's "run this program as root", however good the
     * request: agents never ask for it. */
    static struct login_root_run2 run2;
    memset(&run2, 0, sizeof run2);
    run2.version = LOGIN_ROOT_RUN_VERSION2;
    run2.job = LOGIN_ROOT_JOB_PROGRAM;
    run2.argc = 1;
    for (int i = 0; i < 3; i++)
        run2.std[i] = PIPE_SPAWN_INHERIT;
    snprintf(run2.program, sizeof run2.program, "/bin/spin");
    snprintf(run2.args[0], sizeof run2.args[0], "sleep");
    EXPECT(login_root_run2(NULL, &run2), -EACCES);
    run2.job = LOGIN_ROOT_JOB_LIST;
    snprintf(run2.program, sizeof run2.program, "settings");
    EXPECT(login_root_run2(NULL, &run2), -EACCES);
    EXPECT(login_password("old", "newer"), -EACCES);
    printf("agenttest: %d failure(s)\n", failures);
    return failures;
}

static int hold(const char *file)
{
    int h = file_open(file, FILE_READ);
    if (h < 0) {
        printf("agenttest hold: %s: %s\n", file, error_name(h));
        return 2;
    }
    char byte;
    for (int i = 0; i < 2000; i++) {
        long n = file_read(h, &byte, 1);
        if (n == -EBADF)
            return 0;                   /* taken away */
        file_seek(h, 0, SEEK_SET);
        sleep_ms(10);
    }
    return 1;
}

/* Audit 6: a file handle parked in a port queue while a revocation runs
 * must not come back: the receive gets the message without it. */
static int park(const char *file)
{
    int h = file_open(file, FILE_READ);
    if (h < 0) {
        printf("agenttest park: %s: %s\n", file, error_name(h));
        return 2;
    }
    int port = port_create();
    if (port < 0 || port_send(port, "x", 1, h, RIGHT_READ | RIGHT_TRANSFER) < 0) {
        printf("agenttest park: can't park the handle\n");
        return 2;
    }
    handle_close(h);                    /* only the queue holds it now */
    sleep_ms(1500);                     /* the grant is taken back meanwhile */
    char byte;
    struct port_message_info info;
    long n = port_receive(port, &byte, 1, &info, 0);
    if (n != 1) {
        printf("agenttest park: the message is gone (%ld)\n", n);
        return 2;
    }
    return info.handle == NO_HANDLE ? 0 : 1;
}

static int parkhold(const char *file)
{
    int h = file_open(file, FILE_READ);
    if (h < 0) {
        printf("agenttest parkhold: %s: %s\n", file, error_name(h));
        return 2;
    }
    int port = port_create();
    if (port < 0 || port_send(port, "x", 1, h, RIGHT_READ | RIGHT_TRANSFER) < 0) {
        printf("agenttest parkhold: can't park the handle\n");
        return 2;
    }
    handle_close(h);
    char byte;
    struct port_message_info info;
    long n = port_receive(port, &byte, 1, &info, 0);
    if (n != 1) {
        printf("agenttest parkhold: the message is gone (%ld)\n", n);
        return 2;
    }
    if (info.handle == NO_HANDLE)
        return 3;                       /* refused at the receive */
    for (int i = 0; i < 2000; i++) {
        if (file_read(info.handle, &byte, 1) == -EBADF)
            return 0;                   /* taken away */
        file_seek(info.handle, 0, SEEK_SET);
        sleep_ms(10);
    }
    return 1;
}

static int losthold(const char *file)
{
    int h = file_open(file, FILE_READ);
    if (h < 0) {
        printf("agenttest losthold: %s: %s\n", file, error_name(h));
        return 2;
    }
    int port = port_create();
    if (port < 0 || port_send(port, "x", 1, h, RIGHT_READ | RIGHT_TRANSFER) < 0) {
        printf("agenttest losthold: can't park the handle\n");
        return 2;
    }
    handle_close(h);
    char byte;
    struct port_message_info info;
    long n = port_receive(port, &byte, 1, &info, 0);
    if (n != -EFAULT) {
        printf("agenttest losthold: the receive answered %ld\n", n);
        return 4;
    }
    /* The open takes the agent's map lock again: it must be free. */
    return hold(file);
}

static int accepthold(uint16_t port)
{
    int l = socket_create(SOCKET_STREAM, 0);
    if (l < 0 || socket_bind(l, 0x7F000001u, port) < 0 || socket_listen(l, 4) < 0) {
        printf("agenttest accepthold: can't listen on port %u (%d)\n", port, l);
        return 2;
    }
    int c = socket_accept(l, NULL);
    if (c == -EACCES)
        return 3;                       /* refused at the accept */
    if (c < 0) {
        printf("agenttest accepthold: accept: %s\n", error_name(c));
        return 2;
    }
    struct socket_address a;
    for (int i = 0; i < 2000; i++) {
        if (socket_name(c, true, &a) == -EBADF)
            return 0;                   /* taken away */
        sleep_ms(10);
    }
    return 1;
}

static int map(const char *file)
{
    int h = file_open(file, FILE_READ);
    if (h < 0) {
        printf("agenttest map: %s: %s\n", file, error_name(h));
        return 2;
    }
    int err;
    volatile const char *m = memory_map_ex(NULL, 4096, MEMORY_READ, MEMORY_PRIVATE, h, 0, &err);
    handle_close(h);                    /* the mapping alone stays */
    if (m == NULL) {
        printf("agenttest map: can't map %s: %s\n", file, error_name(err));
        return 2;
    }
    if (m[0] != 'm') {
        printf("agenttest map: the mapping doesn't show the file\n");
        return 3;
    }
    for (int i = 0; i < 2000; i++) {
        if (memory_sync((void *)m, 4096, MEMORY_SYNC_NOW) == -ENOMEM)
            return 0;                   /* ended */
        sleep_ms(10);
    }
    return 1;
}

/* K1: a message says which account and agent sent it, as the kernel
 * knows them; the old 16-byte receive writes no more than before.
 * Returns 0 if all is right, else the number of the first wrong check. */
static int port_who(uint32_t expect_uid)
{
    struct agent_info me;
    uint32_t my_agent = agent_self(&me) == 0 ? me.id : 0;
    int port = port_create();
    if (port < 0)
        return 10;
    char data[8] = "who?";
    if (port_send(port, data, 4, NO_HANDLE, 0) < 0)
        return 11;
    struct { struct port_message_who who; uint32_t canary; } w;
    memset(&w, 0xA5, sizeof w);
    char got[8];
    if (port_receive_who(port, got, sizeof got, &w.who, 1000) != 4)
        return 12;
    if (w.who.sender_pid != getpid() || w.who.handle != NO_HANDLE || w.who.size != 4)
        return 13;
    if (w.who.sender_uid != expect_uid)
        return 14;
    if (w.who.sender_agent != my_agent)
        return 15;
    if (w.canary != 0xA5A5A5A5u)
        return 16;
    /* The old call: 16 bytes, nothing past them. */
    if (port_send(port, data, 4, NO_HANDLE, 0) < 0)
        return 17;
    struct { struct port_message_info info; uint64_t canary; } o;
    memset(&o, 0xA5, sizeof o);
    if (port_receive(port, got, sizeof got, &o.info, 1000) != 4)
        return 18;
    if (o.info.sender_pid != getpid() || o.canary != 0xA5A5A5A5A5A5A5A5ull)
        return 19;
    /* A bad info pointer: refused, the message stays for the next try. */
    if (port_send(port, data, 4, NO_HANDLE, 0) < 0)
        return 20;
    if (port_receive_who(port, got, sizeof got, (struct port_message_who *)8, 1000) != -EFAULT)
        return 21;
    if (port_receive_who(port, got, sizeof got, &w.who, 0) != 4)
        return 22;
    handle_close(port);
    return 0;
}

/* "refusecall": AGENT_SERVICE_REFUSED from whatever this program is (K1433).
 * The exit code is the refusal, negated (0: it was taken). */
static int refusecall(void)
{
    int r = agent_service_refused(1, 1, -EACCES, "a request", "a rule");
    return r < 0 ? -r : 0;
}

/* "servicecheck": run by initk as a service, so it may make the call -
 * but only for an agent's message it took: every one of these is refused
 * (K1433). Exit code = failures. */
static int servicecheck(void)
{
    struct agent_service_refusal r;
    memset(&r, 0, sizeof r);
    r.version = AGENT_REFUSAL_VERSION;
    r.agent = 1;
    r.pid = 1;
    r.result = -EACCES;
    strlcpy(r.what, "a request", sizeof r.what);
    strlcpy(r.rule, "a rule", sizeof r.rule);
    /* The well-formed one: no such message taken. */
    EXPECT(syscall2(SYS_SECURITY, AGENT_SERVICE_REFUSED, &r), -ENOENT);
    r.version = 2;
    EXPECT(syscall2(SYS_SECURITY, AGENT_SERVICE_REFUSED, &r), -EINVAL);
    r.version = AGENT_REFUSAL_VERSION;
    r.reserved = 1;
    EXPECT(syscall2(SYS_SECURITY, AGENT_SERVICE_REFUSED, &r), -EINVAL);
    r.reserved = 0;
    r.result = 0;
    EXPECT(syscall2(SYS_SECURITY, AGENT_SERVICE_REFUSED, &r), -EINVAL);
    r.result = -5000;
    EXPECT(syscall2(SYS_SECURITY, AGENT_SERVICE_REFUSED, &r), -EINVAL);
    r.result = -EACCES;
    strlcpy(r.what, "a\nforged line", sizeof r.what);
    EXPECT(syscall2(SYS_SECURITY, AGENT_SERVICE_REFUSED, &r), -EINVAL);
    strlcpy(r.what, "a request", sizeof r.what);
    memset(r.rule, 'x', sizeof r.rule);         /* no '\0' */
    EXPECT(syscall2(SYS_SECURITY, AGENT_SERVICE_REFUSED, &r), -EINVAL);
    r.rule[0] = '\0';                           /* empty */
    EXPECT(syscall2(SYS_SECURITY, AGENT_SERVICE_REFUSED, &r), -EINVAL);
    EXPECT(syscall2(SYS_SECURITY, AGENT_SERVICE_REFUSED, 1), -EFAULT);
    printf("agenttest servicecheck: %d failure(s)\n", failures);
    return failures;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "refusecall") == 0)
        return refusecall();
    if (argc == 2 && strcmp(argv[1], "servicecheck") == 0)
        return servicecheck();
    if (argc == 3 && strcmp(argv[1], "port") == 0)
        return port_who((uint32_t)number(argv[2]));
    if (argc == 5 && strcmp(argv[1], "check") == 0)
        return check(argv[2], argv[3], number(argv[4]));
    if (argc == 3 && strcmp(argv[1], "child") == 0) {
        struct agent_info me;
        if (agent_self(&me) < 0)
            return 1;
        /* Not an agent of its own choosing: the same one. */
        return me.id == (uint32_t)number(argv[2]) ? 0 : 1;
    }
    if (argc == 3 && strcmp(argv[1], "hold") == 0)
        return hold(argv[2]);
    if (argc == 3 && strcmp(argv[1], "map") == 0)
        return map(argv[2]);
    if (argc == 3 && strcmp(argv[1], "parkhold") == 0)
        return parkhold(argv[2]);
    if (argc == 3 && strcmp(argv[1], "park") == 0)
        return park(argv[2]);
    if (argc == 3 && strcmp(argv[1], "losthold") == 0)
        return losthold(argv[2]);
    if (argc == 3 && strcmp(argv[1], "accepthold") == 0)
        return accepthold((uint16_t)number(argv[2]));
    printf("Usage: agenttest check FOLDER OUTSIDE PID | child ID | hold FILE | map FILE | "
           "park FILE | parkhold FILE | losthold FILE | accepthold PORT | port UID | refusecall | "
           "servicecheck\n");
    return 2;
}
