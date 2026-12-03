/*
 * greet - an interactive program: reads lines from the keyboard until you
 * type "quit" (or press Ctrl+C, which the shell turns into a kill).
 */
#include "learnos.h"

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    char name[64];
    for (;;) {
        printf("What's your name? (\"quit\" to stop) ");
        long length = readline(name, sizeof name);
        if (length < 0)
            return 1;                   /* killed while waiting */
        if (strcmp(name, "quit") == 0)
            return 0;
        if (length == 0)
            continue;
        printf("Hello, %s! Your name has %ld letters.\n", name, length);
    }
}
