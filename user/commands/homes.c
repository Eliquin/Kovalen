/*
 * homes - where the homes, the accounts and the settings are kept, and
 * encrypting them (G8d stage 4: the kernel shell's `homes`, as a program;
 * abi/disk.h DISK_HOMES_* and DISK_KEEP_*). Root only.
 *
 *   homes                       where they are; for encrypted homes the
 *                               volume and who has a key to it
 *   homes setup PARTITION       PARTITION becomes an encrypted volume
 *                               (AES-256-XTS, ext4 inside) and everything
 *                               moves in; confirmed by typing its name,
 *                               then root's password
 *   homes recovery-key          a new recovery key (the old one stops
 *                               working)
 *   homes release               /home and /config into memory until the
 *                               next login, so their disk can be changed
 *   homes attach                back onto the disk now
 *   homes stick                 can the stick Kovalen started from keep
 *                               them? (session/keepfiles.h)
 *   homes stick setup SIZE|all  a partition of SIZE after its boot
 *                               partitions, then the setup on it
 *   homes stick existing        the setup on the partition already there
 *   homes stick ask-again       the offer at root's login again
 *
 * The kernel decides everything (root only, never an agent, root's
 * password checked as at the login screen); this program only asks, says
 * what happens, and refuses early what the kernel would refuse anyway,
 * before anyone types a password. A setup runs in the kernel's background
 * job: Ctrl+C here stops the watching, not the setup.
 */
#include "command.h"

static struct command c = {
    .name = "homes",
    .group = HELP_GROUP_STORAGE,
    .usage = "homes\n"
             "homes setup PARTITION\n"
             "homes recovery-key\n"
             "homes release\n"
             "homes attach\n"
             "homes stick [setup SIZE|all | existing | ask-again]",
    .about = "Where the homes, the accounts and the settings are kept; root encrypts them "
             "on a partition, makes a new recovery key, or moves them off their disk and "
             "back.",
    .options = COMMAND_JSON | COMMAND_PREVIEW,
};

#define POLL_MS 200

static int selftest(void)
{
    int failures = 0;
    char out[4096];
    const char *status[] = { "homes", "--json" };
    int r = command_run_capture(status, 2, out, sizeof out);
    COMMAND_CHECK(failures, (r == 0 && command_contains(out, "\"encrypted\":")) ||
                            (r == 1 && command_contains(out, "only root")),
                  "status");
    const char *usage[] = { "homes", "setup" };
    COMMAND_CHECK(failures, command_run_capture(usage, 2, out, sizeof out) == 2, "usage");
    const char *odd[] = { "homes", "frobnicate" };
    COMMAND_CHECK(failures, command_run_capture(odd, 2, out, sizeof out) == 2, "unknown");
    const char *missing[] = { "homes", "setup", "ktnosuchdisk9" };
    r = command_run_capture(missing, 3, out, sizeof out);
    COMMAND_CHECK(failures, r == 1 && (command_contains(out, "no disk or partition") ||
                                       command_contains(out, "only root")),
                  "setup: no such partition (said before any prompt)");
    const char *size[] = { "homes", "stick", "setup", "lots" };
    r = command_run_capture(size, 4, out, sizeof out);
    COMMAND_CHECK(failures, r == 1 || r == 2, "stick setup: not a size");
    const char *preview[] = { "homes", "--preview", "--json", "release" };
    r = command_run_capture(preview, 4, out, sizeof out);
    COMMAND_CHECK(failures, (r == 0 && command_contains(out, "\"would\":\"release\"")) ||
                            (r == 1 && command_contains(out, "only root")),
                  "--preview release");
    /* Audit 16, M5: --json with standard output at the screen (here
     * inherited, not a pipe) is refused before any key or password: the
     * console's text reaches the serial port. Its words come on standard
     * error, read here through a pipe. */
    static const char *const key_jobs[][4] = {
        { "homes", "--json", "recovery-key", NULL },
        { "homes", "--json", "setup", "ktnosuchdisk9" },
        { "homes", "--json", "stick", "existing" },
    };
    /* Only where this test's own output is the screen (as in the kernel's
     * test); under a pipe the job would be allowed. Its input is an empty
     * pipe, so nothing can wait at the keyboard. */
    bool at_screen = !command_output_redirected();
    for (size_t j = 0; at_screen && j < sizeof key_jobs / sizeof key_jobs[0]; j++) {
        size_t argc = key_jobs[j][3] != NULL ? 4 : 3;
        int ends[2] = { -1, -1 }, none[2] = { -1, -1 }, code = -1;
        size_t got = 0;
        if (pipe_create(none, 0) == 0)
            handle_close(none[1]);      /* at once the end of the input */
        if (none[0] >= 0 && pipe_create(ends, 0) == 0) {
            struct process_spawn request = {
                .program = (uint64_t)(uintptr_t)key_jobs[j][0],
                .argv = (uint64_t)(uintptr_t)key_jobs[j],
                .argc = argc,
                .std = { none[0], PIPE_SPAWN_INHERIT, ends[1] },
                .uid = PROCESS_SPAWN_SAME_ACCOUNT,
                .gid = PROCESS_SPAWN_SAME_ACCOUNT,
            };
            struct process_spawned spawned;
            int64_t pid = process_spawn(&request, &spawned);
            handle_close(ends[1]);
            if (pid >= 0) {
                long n;
                while (got + 1 < sizeof out &&
                       (n = file_read(ends[0], out + got, sizeof out - 1 - got)) > 0)
                    got += (size_t)n;
                if (wait_child(pid, &code) < 0)
                    code = -1;
                handle_close(spawned.handle);
            }
            handle_close(ends[0]);
        }
        if (none[0] >= 0)
            handle_close(none[0]);
        out[got] = '\0';
        COMMAND_CHECK(failures, code == 1 && command_contains(out, "leave out --json"),
                      "--json at the screen: refused before the key");
    }
    printf("homes selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

/* The kernel's refusals common to every change, in words. */
static void refused(int err, const char *doing)
{
    if (err == -EPERM)
        command_error(&c, err, "only root can %s (try 'sudo homes ...')", doing);
    else if (err == -EACCES)
        command_error(&c, err, "refused: an agent never changes where the homes are "
                               "(docs/AGENTS.md)");
    else
        command_error(&c, err, "can't %s", doing);
}

static bool root_or_say(const char *doing)
{
    struct account_entry me;
    if (identity(&me) == 0 && me.uid == 0)
        return true;
    refused(-EPERM, doing);
    return false;
}

/* Root's password, typed. false: not typed (the reason written). */
static bool read_root_password(char *out, size_t size)
{
    int err = command_read_password("root's password: ", out, size);
    if (err == 0 && out[0] == '\0')
        err = -ECANCELED;
    if (err == -ENOTTY)
        command_error(&c, err, "a password is typed at the keyboard; it can't come from a "
                               "pipe or a file");
    else if (err == -ECANCELED)
        command_error(&c, err, "no password given; nothing was changed");
    else if (err < 0)
        command_error(&c, err, "can't read the password");
    if (err < 0)
        command_wipe(out, size);
    return err == 0;
}

/* The key itself goes to the screen only (review r3, finding 2): text
 * on the console is also copied to the serial port - a log anyone with a
 * cable, or the test host, reads. With --json it is in the JSON on
 * standard output - allowed only when that goes to a program (a pipe into
 * a password manager, say: the person chose that). json_key_allowed
 * refuses --json at the screen before any key is made (audit 16, M5: the
 * JSON line went through the console to the serial log). */

/* A job that hands out the recovery key, with --json: only into a pipe or
 * a file. At the screen it is refused, before the password is asked and
 * before a key exists - leaving out --json shows the key on the screen
 * only. True: go on. */
static bool json_key_allowed(void)
{
    if (!c.json || c.preview || command_output_redirected())
        return true;
    command_error(&c, -EPERM, "with --json the recovery key goes to standard output, and "
                  "here that is the screen, whose text the serial port copies: leave out "
                  "--json to see it on the screen only, or send the output to a program");
    return false;
}

static void show_recovery_key(const char *key)
{
    if (c.json) {
        json_string(&c, "recovery_key", key);
        return;
    }
    command_print(&c, "\nThe RECOVERY KEY - write it down and keep it somewhere safe, away "
                      "from this computer:\n\n    ");
    char line[160];
    snprintf(line, sizeof line, "%s\n", key);
    int err = command_print_secret(&c, line);
    command_wipe(line, sizeof line);
    if (err < 0) {
        command_error(&c, err, "the key could not be shown (%s): this program is not in "
                      "the foreground now. Make a new one with 'homes recovery-key' (this "
                      "one is not shown again)", error_name(err));
        return;
    }
    command_print(&c, "\nIt opens the encrypted homes if every password is forgotten (log in "
                      "as root\nwith it as the password). It is shown only now.\n");
    /* The kernel wipes it from the screen and the scrollback when this
     * program ends (K1220): wait until it is written down. Whatever ends
     * the wait (Enter, Ctrl+C, no keyboard) ends it the same way. */
    char typed[64];
    (void)command_read_password("Press Enter once it is written down: it is then wiped from the "
                                "screen and its scrollback. ", typed, sizeof typed);
    command_wipe(typed, sizeof typed);
    command_print(&c, "\n");
}

/* ------------------------------------------------------------ status -- */

/* The first name of a space-separated list, into `out`. */
static void first_name(const char *list, char *out, size_t size)
{
    size_t n = 0;
    while (list[n] != '\0' && list[n] != ' ' && n + 1 < size) {
        out[n] = list[n];
        n++;
    }
    out[n] = '\0';
}

static void say_missing_keys(const struct disk_homes_status *st)
{
    if (st->without_key[0] == '\0')
        return;
    char first[ACCOUNT_NAME_MAX];
    first_name(st->without_key, first, sizeof first);
    command_print(&c, "These accounts can't open the encrypted homes yet: %s%s. Set a new "
                      "password for each\nwith 'passwd %s' (they can change it after "
                      "logging in).\n", st->without_key,
                  (st->flags & DISK_HOMES_NAMES_CUT) ? " ..." : "", first);
}

/*
 * A setup's recovery key that was never handed out (K1447, audit 16 L10):
 * the setup finished while nothing followed it - its window closed, or
 * `homes setup` was ended - so the key, shown only once, is still waiting
 * in the kernel. Plain `homes` hands it out now, the same way the setup
 * would have: on the screen only, or inside --json when the output goes
 * to a program (as "pending_recovery_key"). The kernel hands the key over once and wipes it then, so
 * it is asked for only where it can really be shown: at the screen, the
 * foreground program (a screen-only write of nothing is allowed), or
 * --json into a pipe or file; `homes > FILE` without --json never takes
 * it. Only root may read it (and no agent); anyone else: nothing said.
 */
static void pending_recovery_key(void)
{
    bool redirected = command_output_redirected();
    if (c.json ? !redirected
               : redirected || syscall3(SYS_CONSOLE_WRITE, "", 0, CONSOLE_WRITE_SCREEN_ONLY) != 0)
        return;
    struct disk_keep_status ks;
    if (disk_keep_status(&ks) < 0)
        return;
    if (ks.state == DISK_KEEP_FINISHED && ks.recovery_key[0] != '\0') {
        if (c.json) {
            /* Its own name: "recovery_key" is already whether one exists. */
            json_string(&c, "pending_recovery_key", ks.recovery_key);
        } else {
            command_print(&c, "\nThe last 'homes setup' finished, but its recovery key was "
                              "never shown (what followed it\nended first). It is shown now, "
                              "this one time.\n");
            show_recovery_key(ks.recovery_key);
        }
    }
    command_wipe(&ks, sizeof ks);
}

static int status(void)
{
    struct disk_homes_status st;
    int err = disk_homes_status(&st);
    if (err < 0) {
        refused(err, "see where the homes are kept");
        return command_end(&c);
    }
    bool encrypted = st.flags & DISK_HOMES_ENCRYPTED, open = st.flags & DISK_HOMES_OPEN;
    if (c.json) {
        json_bool(&c, "released", st.flags & DISK_HOMES_RELEASED);
        if (st.flags & DISK_HOMES_ON_DISK)
            json_string(&c, "home", st.where);
        else
            json_null(&c, "home");
        json_bool(&c, "encrypted", encrypted);
        json_bool(&c, "open", open);
        json_bool(&c, "root_password_is_recovery_key", st.flags & DISK_HOMES_ROOT_IS_KEY);
        if (encrypted)
            json_string(&c, "device", st.device);
        if (open) {
            json_uint(&c, "bytes", st.data_bytes);
            json_bool(&c, "aes_ni", st.flags & DISK_HOMES_AES_NI);
            json_uint(&c, "iterations", st.iterations);
            json_uint(&c, "slots_used", st.slots_used);
            json_uint(&c, "slots", st.slots_max);
            json_bool(&c, "recovery_key", st.flags & DISK_HOMES_RECOVERY_KEY);
            json_string(&c, "with_key", st.with_key);
            json_string(&c, "without_key", st.without_key);
            json_bool(&c, "names_cut", st.flags & DISK_HOMES_NAMES_CUT);
        }
        pending_recovery_key();
        return command_end(&c);
    }
    if (st.flags & DISK_HOMES_RELEASED) {
        command_print(&c, "The homes are RELEASED ('homes release'): /home and /config are in "
                          "memory until\nthe next login; their disk is untouched. 'homes "
                          "attach' puts them back now.\n");
    } else if (encrypted && open) {
        char size[16];
        command_size_text(st.data_bytes, size, sizeof size);
        command_print(&c, "The homes, the accounts and the settings are ENCRYPTED, on %s "
                          "(%s):\n  /home is %s; the volume is open.\n", st.device, size,
                      (st.flags & DISK_HOMES_ON_DISK) ? st.where
                                                      : "(not yet: at the next login)");
        command_print(&c, "  AES-256-XTS%s; passwords through %u rounds of PBKDF2-SHA-256.\n",
                      (st.flags & DISK_HOMES_AES_NI) ? " (with the processor's AES-NI)"
                                                     : " (in software)",
                      st.iterations);
        command_print(&c, "  Key slots: %u of %u used%s.\n", st.slots_used, st.slots_max,
                      (st.flags & DISK_HOMES_RECOVERY_KEY) ? ", one of them the recovery key"
                                                           : "; NO recovery key");
        command_print(&c, "  Who opens it with their password: %s%s\n", st.with_key,
                      (st.flags & DISK_HOMES_NAMES_CUT) ? " ..." : "");
        say_missing_keys(&st);
    } else if (encrypted) {
        command_print(&c, "The homes are ENCRYPTED, on %s, and not open: the next login opens "
                          "them.\n", st.device);
    } else if (st.flags & DISK_HOMES_ON_DISK) {
        command_print(&c, "The homes are on a FAT32 disk, NOT encrypted: /home is %s.\n"
                          "Anyone with the disk in another computer can read them. 'homes "
                          "setup PARTITION'\nencrypts them ('homes --help' says more).\n",
                      st.where);
    } else {
        command_print(&c, "The homes and the accounts are in memory only: they are lost at "
                          "shutdown.\n'homes setup PARTITION' keeps them on a disk, encrypted, "
                          "and 'homes stick'\nsays whether the stick Kovalen started from "
                          "can.\n");
    }
    if (st.flags & DISK_HOMES_ROOT_IS_KEY)
        command_print(&c, "root's password is still the RECOVERY KEY (a login used it to open "
                          "the homes):\nchoose a new one with 'passwd'.\n");
    pending_recovery_key();
    return command_end(&c);
}

/* ------------------------------------------------ following a setup -- */

/* Follow the kernel's setup job to its end, a line per step. */
static int follow(void)
{
    char last[128] = "";
    for (;;) {
        struct disk_keep_status st;
        int err = disk_keep_status(&st);
        if (err < 0) {
            command_error(&c, err, "can't follow the setup (it goes on in the background; "
                                   "'homes' says where things are)");
            return command_end(&c);
        }
        if (st.state == DISK_KEEP_WORKING || st.state == DISK_KEEP_IDLE) {
            if (st.phase[0] != '\0' && strcmp(st.phase, last) != 0) {
                strlcpy(last, st.phase, sizeof last);
                if (!c.json)
                    command_print(&c, "  %s\n", st.phase);
                command_flush(&c);
            }
            command_wipe(&st, sizeof st);
            sleep_ms(POLL_MS);
            continue;
        }
        if (st.state == DISK_KEEP_FINISHED) {
            if (c.json) {
                json_bool(&c, "done", true);
                json_string(&c, "device", st.device);
                json_bool(&c, "moved_now", st.moved);
            } else {
                command_print(&c, "%s\n", st.message);
            }
            if (st.recovery_key[0] != '\0')
                show_recovery_key(st.recovery_key);
            else
                command_error(&c, -ENOKEY, "the recovery key was handed to another program "
                                           "already; 'homes recovery-key' makes a new one");
        } else {
            command_error(&c, st.result < 0 ? st.result : -EIO, "%s", st.message);
        }
        command_wipe(&st, sizeof st);
        return command_end(&c);
    }
}

/* ------------------------------------------------------------- setup -- */

static struct disk_layout layout;
static struct disk_info disks[DISK_MAX];

/* What the kernel would refuse about `name`, said before any prompt.
 * true: it may be set up. */
static bool partition_usable(const char *name)
{
    long n = disk_list(disks, DISK_MAX);
    if (n < 0) {
        command_error(&c, (int)n, "can't list the disks");
        return false;
    }
    for (long i = 0; i < n; i++) {
        if (strcmp(disks[i].name, name) == 0) {
            command_error(&c, -EISDIR, "%s is a whole disk; choose one of its partitions "
                                       "(Disks, or 'disk show %s')", name, name);
            return false;
        }
        if (disk_layout(disks[i].name, &layout) < 0)
            continue;
        for (uint32_t p = 0; p < layout.info.partition_count && p < DISK_PART_MAX; p++) {
            const struct disk_part *part = &layout.parts[p];
            if (strcmp(part->device, name) != 0)
                continue;
            if (disks[i].bus == DISK_BUS_NVME) {
                command_error(&c, -EPERM, "%s is on the computer's own SSD (NVMe), which "
                                          "Kovalen never changes; choose a partition on a "
                                          "USB stick or another disk", name);
                return false;
            }
            if (disks[i].flags & DISK_READ_ONLY) {
                command_error(&c, -EROFS, "%s can't be written (%s)", name,
                              disks[i].read_only_reason[0] ? disks[i].read_only_reason
                                                           : "read-only");
                return false;
            }
            if (part->mount[0] != '\0') {
                command_error(&c, -EBUSY, "%s is mounted at %s: unmount it first, or choose "
                                          "another", name, part->mount);
                return false;
            }
            return true;
        }
    }
    command_error(&c, -ENODEV, "there is no disk or partition '%s' (Disks lists them)", name);
    return false;
}

static int setup(const char *name)
{
    if (!json_key_allowed())
        return command_end(&c);
    if (!root_or_say("encrypt the homes"))
        return command_end(&c);
    struct disk_homes_status st;
    if (disk_homes_status(&st) == 0 && (st.flags & DISK_HOMES_ENCRYPTED)) {
        command_error(&c, -EEXIST, "the homes are encrypted already, on %s", st.device);
        return command_end(&c);
    }
    if (!partition_usable(name))
        return command_end(&c);
    if (c.preview) {
        if (c.json) {
            json_string(&c, "would", "setup");
            json_string(&c, "device", name);
        } else {
            command_print(&c, "Would ERASE %s, make it an encrypted volume and move the "
                              "homes, the accounts,\nthe settings and the logs into it.\n",
                          name);
        }
        return command_end(&c);
    }
    command_print(&c, "This ERASES EVERYTHING on %s and makes it an encrypted volume.\n"
                      "Then the homes, the accounts, the settings and the logs move into "
                      "it, and the old\ncopies are overwritten and deleted. From then on a "
                      "login opens it.\n", name);
    command_flush(&c);
    char prompt[96];
    safe_format(prompt, sizeof prompt, "Type the partition's name (%s) to continue, anything "
                                       "else to cancel: ", name);
    if (!command_confirm(&c, prompt, name))
        return command_end(&c);
    struct disk_homes_request req;
    memset(&req, 0, sizeof req);
    strlcpy(req.device, name, sizeof req.device);
    if (!read_root_password(req.password, sizeof req.password))
        return command_end(&c);
    int err = disk_homes_setup(&req);
    command_wipe(&req, sizeof req);
    if (err == -EACCES) {
        struct account_entry me;
        if (identity(&me) == 0 && me.uid == 0)
            command_error(&c, err, "that is not root's password; nothing was changed");
        else
            refused(err, "encrypt the homes");
    } else if (err == -EEXIST) {
        command_error(&c, err, "the homes are encrypted already ('homes' shows where)");
    } else if (err == -EBUSY) {
        command_error(&c, err, "a setup is running already ('homes' when it is done)");
    } else if (err == -ENODEV) {
        command_error(&c, err, "%s isn't there any more", name);
    } else if (err < 0) {
        refused(err, "encrypt the homes");
    } else {
        return follow();
    }
    return command_end(&c);
}

/* ------------------------------------------------------ recovery-key -- */

static int recovery_key(void)
{
    if (!json_key_allowed())
        return command_end(&c);
    if (!root_or_say("make a recovery key"))
        return command_end(&c);
    struct disk_homes_status st;
    if (disk_homes_status(&st) == 0 && !(st.flags & DISK_HOMES_OPEN)) {
        command_error(&c, -ENOENT, "there are no open encrypted homes to make a recovery key "
                                   "for");
        return command_end(&c);
    }
    if (c.preview) {
        if (c.json)
            json_string(&c, "would", "recovery-key");
        else
            command_print(&c, "Would make a new recovery key; the old one would stop "
                              "working.\n");
        return command_end(&c);
    }
    command_print(&c, "A new recovery key replaces the old one, which stops working.\n");
    command_flush(&c);
    struct disk_homes_request req;
    memset(&req, 0, sizeof req);
    if (!read_root_password(req.password, sizeof req.password))
        return command_end(&c);
    struct disk_homes_key key;
    int err = disk_homes_recovery(&req, &key);
    command_wipe(&req, sizeof req);
    if (err == -EACCES)
        command_error(&c, err, "that is not root's password; nothing was changed");
    else if (err == -ENOENT)
        command_error(&c, err, "there are no open encrypted homes to make a recovery key for");
    else if (err < 0)
        command_error(&c, err, "can't make a new recovery key; the old one still works");
    else
        show_recovery_key(key.key);
    command_wipe(&key, sizeof key);
    return command_end(&c);
}

/* ---------------------------------------------------- release, attach -- */

static int release(void)
{
    if (!root_or_say("release the homes"))
        return command_end(&c);
    /* Zeroed: a failed status read leaves nothing of the stack's in the
     * words below (audit 16, L9). */
    struct disk_homes_status st;
    memset(&st, 0, sizeof st);
    int err = disk_homes_status(&st);
    if (err < 0)
        memset(&st, 0, sizeof st);
    if (err == 0 && !(st.flags & DISK_HOMES_ON_DISK)) {
        command_error(&c, -ENOENT, "the homes are in memory already; no disk holds them");
        return command_end(&c);
    }
    if (c.preview) {
        if (c.json) {
            json_string(&c, "would", "release");
            json_string(&c, "home", err == 0 ? st.where : "");
        } else {
            command_print(&c, "Would move /home and /config off %s into memory until the "
                              "next login.\n", err == 0 ? st.where : "their disk");
        }
        return command_end(&c);
    }
    struct disk_homes_busy busy;
    memset(&busy, 0, sizeof busy);
    err = disk_homes_release(&busy);
    if (err == -EBUSY) {
        if (busy.programs[0] != '\0')
            command_error(&c, err, "these programs have files open in the homes: %s. Close "
                                   "them (or 'kill' them) and try again. Nothing was changed",
                          busy.programs);
        else
            command_error(&c, err, "the disk holding the homes is still in use. Nothing was "
                                   "changed");
    } else if (err == -ENOENT) {
        command_error(&c, err, "the homes are in memory already; no disk holds them");
    } else if (err < 0) {
        refused(err, "release the homes");
    } else if (c.json) {
        json_bool(&c, "released", true);
    } else {
        command_print(&c, "Your homes are now in memory; nothing is lost on the disk; they "
                          "come back at the\nnext login (or 'homes attach').\n");
        if (st.flags & DISK_HOMES_OPEN)
            command_print(&c, "The encrypted volume is locked: opening it again needs a "
                              "password.\n");
        command_print(&c, "The disk (%s) can be unmounted, resized or repartitioned now.\n"
                          "Until then, what you save in /home or /config stays in memory only "
                          "and is gone\nat the next login.\n",
                      st.where[0] != '\0' ? st.where : "that held them");
    }
    return command_end(&c);
}

static int attach(void)
{
    if (!root_or_say("attach the homes"))
        return command_end(&c);
    struct disk_homes_status st;
    memset(&st, 0, sizeof st);
    int err = disk_homes_status(&st);
    if (err < 0)
        memset(&st, 0, sizeof st);      /* L9: no flags from a failed read */
    if (err == 0 && !(st.flags & DISK_HOMES_RELEASED)) {
        command_error(&c, -EALREADY, "the homes were not released ('homes' shows where they "
                                     "are)");
        return command_end(&c);
    }
    if (c.preview) {
        if (c.json)
            json_string(&c, "would", "attach");
        else
            command_print(&c, "Would put the homes back on their disk now%s.\n",
                          (st.flags & DISK_HOMES_ENCRYPTED) ? " (root's password opens them)"
                                                           : "");
        return command_end(&c);
    }
    struct disk_homes_request req;
    memset(&req, 0, sizeof req);
    if (err == 0 && (st.flags & DISK_HOMES_ENCRYPTED)) {
        command_print(&c, "The homes are encrypted: root's password opens them (Enter alone: "
                          "at the next login).\n");
        command_flush(&c);
        int r = command_read_password("root's password: ", req.password, sizeof req.password);
        if (r < 0 && r != -ECANCELED) {
            command_wipe(&req, sizeof req);
            command_error(&c, r, "can't read the password; nothing was changed");
            return command_end(&c);
        }
    }
    err = disk_homes_attach(&req);
    command_wipe(&req, sizeof req);
    if (err == -EALREADY)
        command_error(&c, err, "the homes were not released ('homes' shows where they are)");
    else if (err == -ENOENT)
        command_error(&c, err, "the disk with the homes isn't here (mounted?). They stay in "
                               "memory; the next login looks again");
    else if (err == -ENOKEY)
        command_error(&c, err, "the homes are findable again but still locked; they open at "
                               "the next login");
    else if (err == -EACCES)
        command_error(&c, err, "that didn't open them (not root's password); they open at the "
                               "next login");
    else if (err < 0)
        command_error(&c, err, "can't put the homes back now; the next login does");
    else if (c.json)
        json_bool(&c, "attached", true);
    else if (disk_homes_status(&st) == 0 && (st.flags & DISK_HOMES_ON_DISK))
        command_print(&c, "The homes are back: /home is %s.\n", st.where);
    else
        command_print(&c, "The homes are still in memory; the next login looks again.\n");
    return command_end(&c);
}

/* ------------------------------------------------------- the stick -- */

static void stick_status(const struct disk_keep_info *k)
{
    char free[16], min[16], existing[16];
    command_size_text(k->free_sectors * DISK_SECTOR, free, sizeof free);
    command_size_text(k->min_sectors * DISK_SECTOR, min, sizeof min);
    command_size_text(k->existing_sectors * DISK_SECTOR, existing, sizeof existing);
    if (c.json) {
        static const char *const states[] = { "none", "free", "existing", "done" };
        json_string(&c, "state", k->state < 4 ? states[k->state] : "none");
        json_string(&c, "disk", k->disk);
        json_string(&c, "device", k->device);
        json_uint(&c, "free_bytes", k->free_sectors * DISK_SECTOR);
        json_uint(&c, "min_bytes", k->min_sectors * DISK_SECTOR);
        json_bool(&c, "read_only", k->flags & DISK_KEEP_READ_ONLY);
        json_bool(&c, "declined", k->flags & DISK_KEEP_DECLINED);
        json_string(&c, "why", k->why);
        return;
    }
    switch (k->state) {
    case DISK_KEEP_FREE:
        command_print(&c, "%s, the stick Kovalen started from, has %s free after its boot "
                          "partitions.\n'homes stick setup all' (or a SIZE of at least %s) "
                          "keeps the homes, the accounts\nand the settings there, encrypted. "
                          "Only that space after the boot partitions is\never written.\n",
                      k->disk, free, min);
        break;
    case DISK_KEEP_EXISTING:
        command_print(&c, "%s (%s, %s) is after the boot partitions of %s%s.\n'homes stick "
                          "existing' ERASES it and keeps the homes there, encrypted.\n",
                      k->device, existing, k->existing_what, k->disk,
                      (k->flags & DISK_KEEP_UNFINISHED) ? ": a setup that was cut short" : "");
        break;
    case DISK_KEEP_DONE:
        command_print(&c, "%s\n", k->why);
        return;
    default:
        command_print(&c, "The files can't be kept on a stick here: %s\n", k->why);
        return;
    }
    if (k->flags & DISK_KEEP_READ_ONLY)
        command_print(&c, "%s\n", k->why);
    if (k->flags & DISK_KEEP_DECLINED)
        command_print(&c, "Root's login doesn't offer it ('homes stick ask-again' does "
                          "again).\n");
}

/* "512M", "2G", "1T", "1048576K": whole MiB, in sectors. false: not a size. */
static bool parse_size(const char *word, uint64_t *sectors)
{
    uint64_t value = 0;
    size_t i = 0;
    for (; word[i] >= '0' && word[i] <= '9'; i++) {
        if (value > (UINT64_MAX - 9) / 10)
            return false;
        value = value * 10 + (uint64_t)(word[i] - '0');
    }
    if (i == 0)
        return false;
    uint64_t unit;
    switch (word[i]) {
    case 'K': case 'k': unit = 1024ull; break;
    case 'M': case 'm': unit = 1024ull * 1024; break;
    case 'G': case 'g': unit = 1024ull * 1024 * 1024; break;
    case 'T': case 't': unit = 1024ull * 1024 * 1024 * 1024; break;
    default: return false;
    }
    if (word[i + 1] != '\0' && !((word[i + 1] == 'B' || word[i + 1] == 'b') &&
                                 word[i + 2] == '\0'))
        return false;
    if (value > UINT64_MAX / unit)
        return false;
    uint64_t bytes = value * unit;
    uint64_t mib = 1024ull * 1024;
    if (bytes % mib != 0)
        return false;
    *sectors = bytes / DISK_SECTOR;
    return *sectors != 0;
}

static int stick_setup(const char *size_word, bool existing)
{
    if (!json_key_allowed())            /* it ends in follow(): the key */
        return command_end(&c);
    if (!root_or_say("set up the stick"))
        return command_end(&c);
    struct disk_keep_info k;
    int err = disk_keep_info(&k, false);
    if (err < 0) {
        refused(err, "look at the stick");
        return command_end(&c);
    }
    uint64_t sectors = 0;
    if (existing && k.state != DISK_KEEP_EXISTING) {
        command_error(&c, -ENODEV, "there is no partition to use after the boot partitions");
        return command_end(&c);
    }
    if (!existing && k.state != DISK_KEEP_FREE) {
        if (k.state == DISK_KEEP_EXISTING)
            command_error(&c, -EEXIST, "%s is there already ('homes stick existing' uses it)",
                          k.device);
        else
            command_error(&c, -ENODEV, "%s", k.why[0] ? k.why : "nothing can be set up here");
        return command_end(&c);
    }
    if (k.flags & DISK_KEEP_READ_ONLY) {
        command_error(&c, -EROFS, "%s", k.why);
        return command_end(&c);
    }
    if (!existing && strcmp(size_word, "all") != 0) {
        if (!parse_size(size_word, &sectors))
            return command_usage(&c, "'%s' isn't a size in whole MiB; say e.g. 512M, 2G or all",
                                 size_word);
        if (sectors < k.min_sectors || sectors > k.free_sectors) {
            char free[16], min[16];
            command_size_text(k.free_sectors * DISK_SECTOR, free, sizeof free);
            command_size_text(k.min_sectors * DISK_SECTOR, min, sizeof min);
            command_error(&c, -ENOSPC, "choose between %s and %s", min, free);
            return command_end(&c);
        }
    }
    char size[16];
    command_size_text((existing ? k.existing_sectors : sectors ? sectors : k.free_sectors) *
                      DISK_SECTOR, size, sizeof size);
    if (c.preview) {
        if (c.json) {
            json_string(&c, "would", existing ? "stick-existing" : "stick-setup");
            json_string(&c, "disk", k.disk);
            json_string(&c, "size", size);
        } else {
            command_print(&c, "Would %s %s on %s and keep the homes there, encrypted.\n",
                          existing ? "ERASE the partition of" : "make a partition of", size,
                          k.disk);
        }
        return command_end(&c);
    }
    if (existing)
        command_print(&c, "This ERASES EVERYTHING on %s (%s, %s) and makes it an encrypted "
                          "volume.\n", k.device, size, k.existing_what);
    else
        command_print(&c, "This makes a partition of %s on %s after its boot partitions (they "
                          "don't change)\nand makes it an encrypted volume.\n", size, k.disk);
    command_print(&c, "The homes, the accounts, the settings and the logs move into it; from "
                      "then on a\nlogin opens it.\n");
    command_flush(&c);
    char prompt[96];
    safe_format(prompt, sizeof prompt, "Type the disk's name (%s) to continue, anything else to "
                                       "cancel: ", k.disk);
    if (!command_confirm(&c, prompt, k.disk))
        return command_end(&c);
    struct disk_keep_request req;
    memset(&req, 0, sizeof req);
    req.sectors = sectors;
    req.use_existing = existing ? 1 : 0;
    if (!read_root_password(req.password, sizeof req.password))
        return command_end(&c);
    err = disk_keep_start(&req);
    command_wipe(&req, sizeof req);
    if (err == -EACCES)
        command_error(&c, err, "that is not root's password; nothing was changed");
    else if (err == -EBUSY)
        command_error(&c, err, "a setup is running already");
    else if (err < 0)
        refused(err, "set up the stick");
    else
        return follow();
    return command_end(&c);
}

static int stick(int argc, char **argv)
{
    if (argc == 2) {
        struct disk_keep_info k;
        int err = disk_keep_info(&k, false);
        if (err < 0)
            refused(err, "look at the stick");
        else
            stick_status(&k);
        return command_end(&c);
    }
    if (argc == 4 && strcmp(argv[2], "setup") == 0)
        return stick_setup(argv[3], false);
    if (argc == 3 && strcmp(argv[2], "existing") == 0)
        return stick_setup(NULL, true);
    if (argc == 3 && strcmp(argv[2], "ask-again") == 0) {
        if (c.preview) {
            if (c.json)
                json_string(&c, "would", "ask-again");
            else
                command_print(&c, "Would have root's next login offer it again.\n");
            return command_end(&c);
        }
        int err = disk_keep_choose(DISK_KEEP_ASK_AGAIN);
        if (err < 0)
            refused(err, "note that on the stick");
        else if (c.json)
            json_bool(&c, "ask_again", true);
        else
            command_print(&c, "Root's next login offers it again.\n");
        return command_end(&c);
    }
    return command_usage(&c, "homes stick [setup SIZE|all | existing | ask-again]");
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    if (argc == 1) {
        if (c.preview)
            return command_usage(&c, "looking changes nothing; --preview is for the changes");
        return status();
    }
    if (strcmp(argv[1], "setup") == 0 && argc == 3)
        return setup(argv[2]);
    if (strcmp(argv[1], "recovery-key") == 0 && argc == 2)
        return recovery_key();
    if (strcmp(argv[1], "release") == 0 && argc == 2)
        return release();
    if (strcmp(argv[1], "attach") == 0 && argc == 2)
        return attach();
    if (strcmp(argv[1], "stick") == 0)
        return stick(argc, argv);
    return command_usage(&c, "setup PARTITION, recovery-key, release, attach or stick ...");
}
