/*
 * notthecookie.c - stands in for a NativeAOT runtime whose startup.cpp.o
 * is not the one tools/kovalen-dotnet-link knows: its read-only data holds
 * more than the 8-byte __security_cookie. `make csharp-check-test` puts it
 * in an archive named libRuntime.WorkstationGC.a and checks that the
 * wrapper refuses to link it rather than move the wrong data
 * (tools/kovalen_dotnet_cookie.c).
 */
#include <stdint.h>

const uint64_t __security_cookie = 0x2b992ddfa232;
const uint64_t not_the_cookie = 1;
