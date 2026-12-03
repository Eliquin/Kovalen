/*
 * ipcchild - the client half of ipctest (see ipctest.c).
 * argv[1] = the name of ipctest's port; argv[2] = "crash" to crash right
 * after looking it up.
 */
#include "learnos.h"

#define SHARED_BYTES (64 * 1024)

int main(int argc, char **argv)
{
    if (argc < 2)
        return 10;
    int server = port_lookup(argv[1]);
    if (server < 0)
        return 11;
    if (argc > 2 && strcmp(argv[2], "crash") == 0)
        return *(volatile int *)0;          /* page fault: the kernel ends us */

    /* Shared memory, filled with a pattern, sent with READ rights only. */
    int shm = shm_create(SHARED_BYTES);
    if (shm < 0)
        return 12;
    int err;
    uint32_t *pixels = shm_map(shm, MAP_READ | MAP_WRITE, &err);
    if (pixels == NULL)
        return 13;
    for (uint32_t i = 0; i < SHARED_BYTES / 4; i++)
        pixels[i] = i * 2654435761u;
    if (port_send(server, "memory", 6, shm, RIGHT_READ) < 0)
        return 14;

    /* Our own port, so the server can talk back. */
    int mine = port_create();
    if (mine < 0 || port_send(server, "port", 4, mine, RIGHT_SEND) < 0)
        return 15;

    for (;;) {
        uint32_t ping;
        struct port_message_info info;
        long size = port_receive(mine, &ping, sizeof ping, &info, 5000);
        if (size != sizeof ping)
            return 16;
        if (ping == 0xFFFFFFFFu)
            return 0;                       /* bye */
        pixels[0] = ping;                   /* visible to the server at once */
        uint32_t pong = ping + 1000000u;
        if (port_send(server, &pong, sizeof pong, NO_HANDLE, 0) < 0)
            return 17;
    }
}
