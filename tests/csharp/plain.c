/*
 * plain.c - a plain musl C program for csharp-check-test: it passes the
 * musl checks but has no NativeAOT code and no Kovalen.props settings, so
 * tools/csharp_check_program.sh must refuse it as a C# program.
 */
#include <stdio.h>

int main(void)
{
    puts("not C#");
    return 0;
}
