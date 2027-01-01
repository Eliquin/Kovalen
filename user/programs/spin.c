/*
 * spin - a program that never ends on its own: for testing `kill`.
 *
 *   spin          burn CPU forever (shows that a busy program can't freeze
 *                 the system: the timer interrupt preempts it)
 *   spin sleep    sleep forever (a kill must wake it up)
 *   spin read     wait for keyboard input forever
 *   spin echo     read the console forever and print what came, as
 *                 "spin got: ..." (K1066: a background job must not get
 *                 the shell's lines; termtest kosh-background)
 *   spin port     wait for a message on a port forever
 *   spin N        burn CPU for N milliseconds, then exit with code 0
 *   spin flood    write to its output without end and without a newline
 *                 (initk must still keep up with everything else)
 *   spin flood-init  send initk requests without end (the same)
 *   spin ready    say "ready" like the desktop (LOGIN_READY), then sleep
 *                 forever: a desktop that works and is left alone, for
 *                 the session manager's tests
 *   spin alive MS N  say INIT_MSG_ALIVE to initk every MS milliseconds, N
 *                 times, then go silent and sleep forever: a service
 *                 that hangs, for initk's watchdog
 *   spin log      print a line and write one to the kernel log (SYS_LOG),
 *                 from itself and from a child, then sleep forever: what
 *                 initk keeps of a service (INIT_MSG_LOG)
 *   spin tree N   start N copies of `spin sleep`, then sleep forever: a
 *                 big process table and a tree of programs (for the Task
 *                 Manager's End process tree, and to see that it stays
 *                 smooth with a hundred programs)
 *   spin grow MS  take 1 MiB more memory (touched) every MS milliseconds,
 *                 for ever; a refusal is said, and it keeps asking - a
 *                 leaking service, for the memory limit (K1430)
 *   spin handles N  open N pipes (two handles each), say how many it got,
 *                 then sleep forever - for the files limit (K1430)
 */
#include "kovalen.h"
#include "abi/init.h"

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "busy";
    int64_t ms;

    if (strcmp(mode, "sleep") == 0) {
        for (;;)
            sleep_ms(1000000);
    } else if (strcmp(mode, "read") == 0) {
        for (;;)
            getchar();
    } else if (strcmp(mode, "echo") == 0) {
        for (;;) {
            char text[128];
            long n = console_read(text, sizeof text - 1);
            if (n < 0)
                return 1;               /* interrupted or the window gone */
            text[n] = '\0';
            printf("spin got: %s\n", text);
        }
    } else if (strcmp(mode, "port") == 0) {
        int port = port_create();
        char buffer[16];
        struct port_message_info info;
        for (;;)
            port_receive(port, buffer, sizeof buffer, &info, TIMEOUT_FOREVER);
    } else if (strcmp(mode, "flood") == 0) {
        static char text[4096];
        memset(text, 'x', sizeof text);
        for (;;)
            file_write(1, text, sizeof text);
    } else if (strcmp(mode, "flood-init") == 0) {
        struct init_request rq;
        memset(&rq, 0, sizeof rq);
        rq.op = INIT_MSG_LIST;          /* no answer port: nothing comes back */
        for (;;) {
            int init = port_lookup(INIT_PORT_NAME);
            if (init < 0) {
                sleep_ms(10);
                continue;
            }
            for (int k = 0; k < 100000; k++)
                port_send(init, &rq, sizeof rq, NO_HANDLE, 0);
            handle_close(init);
        }
    } else if (strcmp(mode, "ready") == 0) {
        long err = login_ready();
        if (err < 0)
            printf("spin: LOGIN_READY refused (%s)\n", error_name((int)-err));
        for (;;)
            sleep_ms(1000000);
    } else if (strcmp(mode, "alive") == 0) {
        int64_t every = 0, times = 0;
        if (argc < 4 || !parse_int(argv[2], &every) || every <= 0 ||
            !parse_int(argv[3], &times) || times < 0) {
            printf("usage: spin alive MS N\n");
            return 2;
        }
        struct init_request rq;
        memset(&rq, 0, sizeof rq);
        rq.op = INIT_MSG_ALIVE;
        for (int64_t k = 0; k < times; k++) {
            int init = port_lookup(INIT_PORT_NAME);
            if (init >= 0) {
                port_send(init, &rq, sizeof rq, NO_HANDLE, 0);
                handle_close(init);
            }
            sleep_ms((uint64_t)every);
        }
        printf("spin: silent now\n");
        for (;;)
            sleep_ms(1000000);
    } else if (strcmp(mode, "log") == 0) {
        printf("spin: a printed line\n");
        program_log(LOG_WARNING, "spin: a logged line from %ld", (long)getpid());
        const char *child[2] = { "spin", "log-child" };
        spawn("spin", child, 2);        /* same group: the service's too */
        for (;;)
            sleep_ms(1000000);
    } else if (strcmp(mode, "log-child") == 0) {
        program_log(LOG_INFO, "spin: a logged line from the child");
        return 0;
    } else if (strcmp(mode, "tree") == 0) {
        int64_t count = 0;
        if (argc < 3 || !parse_int(argv[2], &count) || count < 0) {
            printf("usage: spin tree N\n");
            return 2;
        }
        const char *child[2] = { "spin", "sleep" };
        int64_t started = 0;
        for (; started < count; started++) {
            int64_t pid = spawn("spin", child, 2);
            if (pid < 0) {
                printf("spin: started %ld, then: %s\n", (long)started, error_name((int)-pid));
                break;
            }
        }
        printf("spin: %ld sleeping children started\n", (long)started);
        for (;;)
            sleep_ms(1000000);
    } else if (strcmp(mode, "grow") == 0) {
        int64_t every = 0;
        if (argc < 3 || !parse_int(argv[2], &every) || every <= 0) {
            printf("usage: spin grow MS\n");
            return 2;
        }
        bool said = false;
        for (;;) {
            char *more = malloc(1u << 20);
            if (more != NULL)
                memset(more, 1, 1u << 20);      /* really used, not only promised */
            else if (!said) {
                printf("spin: no more memory\n");
                said = true;
            }
            sleep_ms((uint64_t)every);
        }
    } else if (strcmp(mode, "handles") == 0) {
        int64_t count = 0;
        if (argc < 3 || !parse_int(argv[2], &count) || count < 0) {
            printf("usage: spin handles N\n");
            return 2;
        }
        int64_t got = 0;
        for (; got < count; got++) {
            int ends[2];
            int err = pipe_create(ends, 0);
            if (err < 0) {
                printf("spin: %ld pipes, then: %s\n", (long)got, error_name(-err));
                break;
            }
        }
        printf("spin: %ld pipes open\n", (long)got);
        for (;;)
            sleep_ms(1000000);
    } else if (parse_int(mode, &ms) && ms >= 0) {
        uint64_t end = uptime_ms() + (uint64_t)ms;
        volatile uint64_t counter = 0;
        while (uptime_ms() < end)
            counter++;
        return 0;
    }
    volatile uint64_t counter = 0;
    for (;;)
        counter++;
}
