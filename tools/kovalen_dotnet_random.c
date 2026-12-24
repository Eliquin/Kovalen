/*
 * kovalen_dotnet_random.c - the random bytes of .NET's runtime on Kovalen,
 * linked into every C# program by tools/kovalen-dotnet-link in place of
 * the runtime's own minipal random.c.o (docs/CSHARP.md section 2.4, "The
 * runtime's random bytes").
 *
 * Why: .NET's minipal reads /dev/urandom for its random bytes. Kovalen has
 * no /dev/urandom (its one strong source is the kernel's generator behind
 * getrandom, K466), so minipal's secure call failed and its other call
 * fell back to lrand48 seeded with time(NULL) - the time in seconds. Every
 * C# program started in the same second then had the same string hash
 * seed (hash flooding protection gone) and the same Random.Shared
 * sequence; the kernel test that compares two runs caught it.
 *
 * What: both of minipal's functions read musl's getrandom, which Kovalen's
 * musl sends to the kernel's generator (SOCKET_RANDOM) and which waits
 * until that generator is seeded, as every Kovalen program's random bytes
 * do. The secure one reports a failure as minipal does (-1); the other has
 * no way to report one, so a failure there - which getrandom never gives
 * for a valid buffer - ends the program rather than hand out predictable
 * bytes.
 *
 * The link wrapper checks that the runtime's random.c.o defines exactly
 * these two functions before it leaves it out.
 */
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/random.h>

int32_t minipal_get_cryptographically_secure_random_bytes(uint8_t *buffer, int32_t length);
void minipal_get_non_cryptographically_secure_random_bytes(uint8_t *buffer, int32_t length);

int32_t kovalen_random_fill(uint8_t *buffer, int32_t length);

/* Fill buffer[0, length) from the kernel's generator; 0, or -1 on failure.
 * Also used for the runtime's stack-guard cookie
 * (tools/kovalen_dotnet_cookie.c), and its name is what the link wrapper
 * looks for in the linked program. */
int32_t kovalen_random_fill(uint8_t *buffer, int32_t length)
{
    if (length < 0 || (length > 0 && buffer == NULL))
        return -1;
    int32_t done = 0;
    while (done < length) {
        ssize_t got = getrandom(buffer + done, (size_t)(length - done), 0);
        if (got > 0)
            done += (int32_t)got;
        else if (got < 0 && errno == EINTR)
            continue;               /* a signal while waiting for the seed */
        else
            return -1;
    }
    return 0;
}

int32_t minipal_get_cryptographically_secure_random_bytes(uint8_t *buffer, int32_t length)
{
    return kovalen_random_fill(buffer, length);
}

void minipal_get_non_cryptographically_secure_random_bytes(uint8_t *buffer, int32_t length)
{
    if (kovalen_random_fill(buffer, length) != 0)
        abort();                    /* never predictable bytes instead */
}
