/*
 * spin - a program that never ends on its own: for testing `kill`.
 *
 *   spin          burn CPU forever (shows that a busy program can't freeze
 *                 the system: the timer interrupt preempts it)
 *   spin sleep    sleep forever (a kill must wake it up)
 *   spin read     wait for keyboard input forever
 *   spin port     wait for a message on a port forever
 *   spin N        burn CPU for N milliseconds, then exit with code 0
 */
#include "learnos.h"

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
    } else if (strcmp(mode, "port") == 0) {
        int port = port_create();
        char buffer[16];
        struct port_message_info info;
        for (;;)
            port_receive(port, buffer, sizeof buffer, &info, TIMEOUT_FOREVER);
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
