/*
 * kovalen_dotnet_cookie.c - linked into every C# program for Kovalen by
 * tools/kovalen-dotnet-link (docs/CSHARP.md section 3, "The runtime's
 * cookie").
 *
 * Why: NativeAOT's runtime keeps its stack-guard value, __security_cookie,
 * in the program's read-only data. At start-up RhInitialize makes that
 * page writable with PalVirtualProtect (mprotect), writes a fresh value and
 * makes it read-only again. Kovalen does not let a program change the
 * protection of its own image (src/proc/process_memory.c, changeable():
 * the image stays as the loader made it), so the first call fails and the
 * runtime gives up with exit 255 and no message.
 *
 * What: the link wrapper takes the runtime's startup.cpp.o out of its
 * archive, moves its one-variable .rodata (the cookie, checked there) into
 * writable data, and points that object's PalVirtualProtect calls here.
 * For exactly the cookie (its address, 8 bytes) there is nothing to change
 * on Kovalen - the cookie is already writable - so the call succeeds; any
 * other range goes to the runtime's own PalVirtualProtect unchanged.
 *
 * The cost: the cookie stays writable after start-up instead of read-only.
 * A program that can already write anywhere could change it; the cookie
 * still gets a fresh value at every start. (musl's and glibc's stack
 * canaries live in writable thread-local storage the same way.) K648.
 */
#include <stddef.h>
#include <stdint.h>

/* The runtime's own (src/coreclr/nativeaot/Runtime/startup.cpp), hidden
 * but in this same static link. */
extern uint64_t __security_cookie __attribute__((visibility("hidden")));

/* PalVirtualProtect(void *, size_t, uint32_t) in the runtime's PalUnix.cpp:
 * returns non-zero on success. */
uint32_t _Z17PalVirtualProtectPvmj(void *address, size_t size, uint32_t protect);

uint32_t kovalen_cookie_protect(void *address, size_t size, uint32_t protect);

uint32_t kovalen_cookie_protect(void *address, size_t size, uint32_t protect)
{
    if ((uintptr_t)address == (uintptr_t)&__security_cookie && size == sizeof __security_cookie)
        return 1;                       /* writable data already: nothing to change */
    return _Z17PalVirtualProtectPvmj(address, size, protect);
}
