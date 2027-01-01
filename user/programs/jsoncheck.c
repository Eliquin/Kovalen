/*
 * jsoncheck - for the kernel's tests only (TEST_ONLY_PROGRAMS): is a file
 * one whole JSON object with the keys a command's documented schema
 * promises (K1785, docs/JSON_OUTPUT.md)?
 *
 *   jsoncheck FILE [KEY...]
 *
 * The file (at most 1 MiB) must be exactly one JSON object and a line end
 * (RFC 8259's grammar, read strictly by json_whole: user/lib/json_write.c,
 * the same code the host test checks), and each KEY must appear in it as
 * a key ("KEY":). Exit 0 when it is so; 1 with the reason when not; 2 for
 * a wrong command line. The kernel test src/proc/json_output_test.c runs
 * each command with --json into a file and this on it, so the check of
 * the output runs on Kovalen, on what the command really printed.
 */
#include "kovalen.h"
#include "json_write.h"

#define MAX_SIZE (1u << 20)

int main(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: jsoncheck FILE [KEY...]\n");
        return 2;
    }
    int f = file_open(argv[1], FILE_READ);
    if (f < 0) {
        printf("jsoncheck: can't open %s: %s\n", argv[1], error_name(-f));
        return 1;
    }
    char *text = malloc(MAX_SIZE + 1);
    if (text == NULL) {
        handle_close(f);
        printf("jsoncheck: out of memory\n");
        return 1;
    }
    size_t size = 0;
    for (;;) {
        long n = file_read(f, text + size, MAX_SIZE - size);
        if (n < 0) {
            printf("jsoncheck: can't read %s: %s\n", argv[1], error_name((int)-n));
            handle_close(f);
            free(text);
            return 1;
        }
        if (n == 0)
            break;
        size += (size_t)n;
        if (size == MAX_SIZE) {
            char more;
            if (file_read(f, &more, 1) != 0) {
                printf("jsoncheck: %s is larger than 1 MiB\n", argv[1]);
                handle_close(f);
                free(text);
                return 1;
            }
            break;
        }
    }
    handle_close(f);
    text[size] = '\0';
    int result = 0;
    if (strlen(text) != size) {
        printf("jsoncheck: %s holds a NUL byte\n", argv[1]);
        result = 1;
    } else if (size < 3 || text[0] != '{' || text[size - 1] != '\n' || text[size - 2] != '}') {
        printf("jsoncheck: %s is not one object and a line end\n", argv[1]);
        result = 1;
    } else if (!json_whole(text)) {
        printf("jsoncheck: %s is not valid JSON\n", argv[1]);
        result = 1;
    }
    for (int i = 2; i < argc && result == 0; i++) {
        char needle[96];
        if (snprintf(needle, sizeof needle, "\"%s\":", argv[i]) >= (int)sizeof needle) {
            printf("jsoncheck: the key %s is too long\n", argv[i]);
            result = 2;
        } else if (strstr(text, needle) == NULL) {
            printf("jsoncheck: %s has no key %s\n", argv[1], argv[i]);
            result = 1;
        }
    }
    if (result != 0)
        printf("jsoncheck: it was:\n%.2000s\n", text);
    free(text);
    return result;
}
