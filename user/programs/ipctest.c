/*
 * ipctest - two processes talking: message ports and shared memory.
 *
 * This is exactly how the user-mode window manager (Stage 8) will work:
 *   - the server publishes a port under a well-known name
 *   - a client looks it up, and sends messages to it
 *   - big data (a window's pixels) goes through shared memory; only the
 *     HANDLE to it travels in a message
 *   - the client attaches its own port, so the server can answer
 *
 * ipctest is the "server"; it starts ipcchild as the client. Exit code 0
 * means every step worked.
 */
#include "learnos.h"

#define SHARED_BYTES (64 * 1024)
#define ROUNDS       200

static int fail(const char *what, long value)
{
    printf("ipctest: FAILED: %s (%ld: %s)\n", what, value,
           value < 0 ? error_name((int)-value) : "-");
    return 1;
}

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    bool verbose = argc > 1;

    /* 1. A port with a unique name. */
    char name[PORT_NAME_MAX];
    snprintf(name, sizeof name, "ipctest-%ld", (long)getpid());
    int port = port_create();
    if (port < 0)
        return fail("port_create", port);
    int err = port_publish(port, name);
    if (err < 0)
        return fail("port_publish", err);

    /* 2. Start the client, telling it the name. */
    const char *child_argv[] = { "ipcchild", name };
    int64_t child = spawn("ipcchild", child_argv, 2);
    if (child < 0)
        return fail("spawn ipcchild", child);

    /* 3. First message: the shared memory. */
    char message[PORT_MESSAGE_MAX];
    struct port_message_info info;
    long size = port_receive(port, message, sizeof message, &info, 5000);
    if (size < 0)
        return fail("receive shared memory", size);
    if (info.sender_pid != child || info.handle < 0 || size != 6 ||
        memcmp(message, "memory", 6) != 0)
        return fail("first message has the wrong contents", size);
    int shm = info.handle;

    uint32_t *pixels = shm_map(shm, MAP_READ | MAP_WRITE, &err);
    if (pixels != NULL || err != -EPERM)
        return fail("mapping read-only shared memory writable must be refused", err);
    pixels = shm_map(shm, MAP_READ, &err);
    if (pixels == NULL)
        return fail("shm_map", err);
    for (uint32_t i = 0; i < SHARED_BYTES / 4; i++)
        if (pixels[i] != i * 2654435761u)
            return fail("shared memory contents", (long)i);

    /* 4. Second message: the client's own port, for our answers. */
    size = port_receive(port, message, sizeof message, &info, 5000);
    if (size < 0)
        return fail("receive reply port", size);
    if (info.handle < 0 || size != 4 || memcmp(message, "port", 4) != 0)
        return fail("second message has the wrong contents", size);
    int reply = info.handle;

    /* 5. Ping-pong: each round is two messages and two thread switches. */
    uint64_t start = uptime_ms();
    for (int round = 0; round < ROUNDS; round++) {
        uint32_t ping = (uint32_t)round;
        err = port_send(reply, &ping, sizeof ping, NO_HANDLE, 0);
        if (err < 0)
            return fail("send ping", err);
        uint32_t pong;
        size = port_receive(port, &pong, sizeof pong, &info, 5000);
        if (size != sizeof pong || pong != ping + 1000000u)
            return fail("pong", size);
        /* The client wrote to shared memory before answering. */
        if (pixels[0] != ping)
            return fail("shared memory update not visible", (long)pixels[0]);
    }
    uint64_t elapsed = uptime_ms() - start;
    if (verbose)
        printf("ipctest: %d round trips in %lu ms\n", ROUNDS, (unsigned long)elapsed);

    /* 6. Goodbye; the client exits with 0. */
    uint32_t bye = 0xFFFFFFFFu;
    err = port_send(reply, &bye, sizeof bye, NO_HANDLE, 0);
    if (err < 0)
        return fail("send bye", err);
    int code;
    if (wait_child(child, &code) != child || code != 0)
        return fail("client exit code", code);

    /* 7. The client is gone, and with it its port: sending fails cleanly. */
    err = port_send(reply, &bye, sizeof bye, NO_HANDLE, 0);
    if (err != -EPIPE)
        return fail("sending to a dead port must give EPIPE", err);
    /* Its shared memory lives on while we have it mapped. */
    if (pixels[1] != 2654435761u)
        return fail("shared memory after the client exited", (long)pixels[1]);

    /* 8. A client that crashes mid-conversation: we just time out. */
    const char *crash_argv[] = { "ipcchild", name, "crash" };
    child = spawn("ipcchild", crash_argv, 3);
    if (child < 0)
        return fail("spawn crashing ipcchild", child);
    size = port_receive(port, message, sizeof message, &info, 200);
    if (size != -ETIMEDOUT)
        return fail("receive from a crashed client must time out", size);
    if (wait_child(child, &code) != child || !EXIT_IS_CRASH(code))
        return fail("the crashing client's exit code", code);

    memory_unmap(pixels);
    handle_close(shm);
    handle_close(reply);
    handle_close(port);
    if (verbose)
        printf("ipctest: passed\n");
    return 0;
}
