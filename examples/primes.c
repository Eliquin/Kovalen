/* primes.c - finds every prime below a limit (sieve of Eratosthenes)
 * and times it.
 *   run tcc primes.c -o primes      (then:  run primes 1000000) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

int main(int argc, char **argv)
{
    long limit = argc > 1 ? atol(argv[1]) : 1000000;
    if (limit < 2) {
        printf("give a limit of 2 or more\n");
        return 1;
    }
    char *composite = calloc((size_t)limit + 1, 1);
    if (composite == NULL) {
        printf("not enough memory for %ld numbers\n", limit);
        return 1;
    }
    clock_t start = clock();
    for (long i = 2; i * i <= limit; i++)
        if (!composite[i])
            for (long j = i * i; j <= limit; j += i)
                composite[j] = 1;
    long count = 0, last = 0;
    for (long i = 2; i <= limit; i++)
        if (!composite[i]) {
            count++;
            last = i;
        }
    double ms = (double)(clock() - start) * 1000.0 / CLOCKS_PER_SEC;

    printf("Primes below %ld: %ld\n", limit, count);
    printf("The largest one: %ld\n", last);
    printf("The first ten:  ");
    for (long i = 2, shown = 0; shown < 10; i++)
        if (!composite[i]) {
            printf(" %ld", i);
            shown++;
        }
    printf("\nTime: %.1f ms on Kovalen\n", ms);
    free(composite);
    return 0;
}
