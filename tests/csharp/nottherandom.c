/*
 * nottherandom.c - stands in for a NativeAOT runtime whose minipal
 * random.c.o is not the one tools/kovalen-dotnet-link knows: it defines a
 * third function besides the two the wrapper replaces. `make
 * csharp-check-test` puts it in an archive named libaotminipal.a and
 * checks that the wrapper refuses to link it rather than leave a function
 * out (tools/kovalen_dotnet_random.c).
 */
#include <stdint.h>

int32_t minipal_get_cryptographically_secure_random_bytes(uint8_t *buffer, int32_t length);
void minipal_get_non_cryptographically_secure_random_bytes(uint8_t *buffer, int32_t length);
int32_t minipal_get_something_else(void);

int32_t minipal_get_cryptographically_secure_random_bytes(uint8_t *buffer, int32_t length)
{
    (void)buffer;
    return length >= 0 ? 0 : -1;
}

void minipal_get_non_cryptographically_secure_random_bytes(uint8_t *buffer, int32_t length)
{
    (void)buffer;
    (void)length;
}

int32_t minipal_get_something_else(void)
{
    return 4;
}
