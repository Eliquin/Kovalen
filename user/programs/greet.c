/*
 * greet - an interactive program: reads lines from the keyboard until you
 * type "quit" (or press Ctrl+C, which the shell turns into a kill).
 */
#include "kovalen.h"

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    char name[64];
    for (;;) {
        printf("What's your name? (\"quit\" to stop) ");
        long length = readline(name, sizeof name);
        if (length == -EPIPE) {         /* Ctrl+D: the user is done */
            printf("\n");
            return 0;
        }
        if (length < 0)
            return 1;                   /* killed while waiting */
        if (strcmp(name, "quit") == 0)
            return 0;
        if (length == 0)
            continue;
        /* Count characters, not bytes: in UTF-8, 'é' takes two bytes,
         * and only the first of them is not a "continuation" byte. */
        long letters = 0;
        for (long i = 0; i < length; i++)
            if (((unsigned char)name[i] & 0xC0) != 0x80)
                letters++;
        printf("Hello, %s! Your name has %ld letters.\n", name, letters);
    }
}
