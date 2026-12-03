/*
 * args - prints its arguments, one per line, and exits with argc as the
 * exit code. The kernel tests use it to check argument passing.
 * With "check" as argv[1], instead verifies argv[2..] are "alpha", "beta",
 * "" (empty) and a 200-character string of 'x', and returns 0 if so.
 */
#include "learnos.h"

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "check") == 0) {
        if (argc != 6 || strcmp(argv[2], "alpha") != 0 || strcmp(argv[3], "beta") != 0 ||
            argv[4][0] != '\0' || strlen(argv[5]) != 200 || argv[argc] != NULL)
            return 1;
        for (int i = 0; i < 200; i++)
            if (argv[5][i] != 'x')
                return 2;
        /* The stack must be 16-byte aligned for SSE code: check it. */
        if (((uintptr_t)__builtin_frame_address(0) & 15) != 0)
            return 3;
        return 0;
    }
    for (int i = 0; i < argc; i++)
        printf("argv[%d] = \"%s\"\n", i, argv[i]);
    return argc;
}
