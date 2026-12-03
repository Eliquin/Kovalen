/*
 * hello - the first user program: prints a greeting and what it knows
 * about itself. Everything here is done through system calls.
 */
#include "learnos.h"

int main(int argc, char **argv)
{
    printf("Hello from user mode! I am process %ld.\n", (long)getpid());
    printf("I was started with %d argument(s):", argc);
    for (int i = 0; i < argc; i++)
        printf(" \"%s\"", argv[i]);
    printf("\n");

    int64_t now;
    if (unix_time(&now) == 0)
        printf("Seconds since 1970: %ld; the system has been up %lu ms.\n",
               (long)now, (unsigned long)uptime_ms());

    /* Prove the memory allocator works. */
    char *message = malloc(64);
    if (message == NULL) {
        printf("malloc failed\n");
        return 1;
    }
    snprintf(message, 64, "This text lives in memory from malloc(), at %p.", message);
    puts(message);
    free(message);
    return 0;
}
