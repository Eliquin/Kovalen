/*
 * kovalen_tcc_start.c - where Kovalen's tcc starts (user/musl/musl.mk).
 *
 * Kovalen runs static programs only: it has no dynamic linker, and its
 * loader refuses a program that asks for one (proc/elf.c: PT_INTERP,
 * PT_DYNAMIC). TinyCC links dynamically unless told -static, and has no
 * setting to make static its default. So TinyCC's own main() is renamed
 * tcc_main when it is built (objcopy --redefine-sym, its source
 * unchanged), and this main() calls it with "-static" put first: every
 * program tcc makes on Kovalen can run there. (With -c, -E or -run the
 * option changes nothing.)
 */
#include <stdlib.h>
#include <stdio.h>

int tcc_main(int argc, char **argv);

int main(int argc, char **argv)
{
    char **with = malloc(((size_t)argc + 2) * sizeof *with);
    if (with == NULL) {
        fputs("tcc: out of memory\n", stderr);
        return 1;
    }
    with[0] = argc > 0 ? argv[0] : "tcc";
    with[1] = "-static";
    for (int i = 1; i < argc; i++)
        with[i + 1] = argv[i];
    with[argc > 0 ? argc + 1 : 2] = NULL;
    return tcc_main(argc > 0 ? argc + 1 : 2, with);
}
