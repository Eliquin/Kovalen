/*
 * kovalen_dotnet_cookie.c - linked into every C# program for Kovalen by
 * tools/kovalen-dotnet-link (docs/CSHARP.md section 2.4, "The runtime's
 * cookie").
 *
 * Why: NativeAOT's runtime keeps the stack-guard value its compiled code
 * checks (functions with stackalloc buffers), __security_cookie, in the
 * program's read-only data. At start-up RhInitialize makes that page
 * writable with PalVirtualProtect (mprotect), writes a new value - upstream
 * that is minipal_lowres_ticks(), a millisecond tick count, guessable -
 * and makes the page read-only again. Kovalen does not let a program
 * change the protection of its own image (src/proc/process_memory.c,
 * changeable(): the image stays as the loader made it), so the first call
 * failed and the runtime gave up with exit 255 and no message.
 *
 * What: the link wrapper takes the runtime's startup.cpp.o out of its
 * archive, moves its one-variable .rodata (the cookie, checked there) into
 * writable data, and points that object's PalVirtualProtect calls here.
 * For exactly the cookie (its address, 8 bytes) there is no protection to
 * change on Kovalen - it is writable already - so both calls succeed; any
 * other range goes to the runtime's own PalVirtualProtect unchanged.
 *
 * The value: RhInitialize's second call (back to read-only) comes right
 * after it stored its tick count, so here the cookie is overwritten with
 * 8 bytes from the kernel's generator (getrandom, waiting for its seed as
 * every Kovalen program's random bytes do). RhInitialize is main()'s first
 * call and no managed code has run yet (InitializeModules, which starts
 * it, comes after), so no frame holds the old value. If the generator
 * can't answer, the call fails and the runtime stops at start - never a
 * guessable cookie.
 *
 * The cost: the cookie stays writable after start-up instead of
 * read-only, next to other writable globals; a program that can already
 * write anywhere could change it (musl's and glibc's stack canaries live
 * in writable thread-local storage the same way). K648.
 */
#include <stddef.h>
#include <stdint.h>

/* The runtime's own (src/coreclr/nativeaot/Runtime/startup.cpp), hidden
 * but in this same static link. */
extern uint64_t __security_cookie __attribute__((visibility("hidden")));

/* PalVirtualProtect(void *, size_t, uint32_t) in the runtime's PalUnix.cpp:
 * returns non-zero on success. */
uint32_t _Z17PalVirtualProtectPvmj(void *address, size_t size, uint32_t protect);

/* tools/kovalen_dotnet_random.c: 0, or -1 if the generator failed. */
int32_t kovalen_random_fill(uint8_t *buffer, int32_t length);

uint32_t kovalen_cookie_protect(void *address, size_t size, uint32_t protect);
uint64_t kovalen_cookie_value(void);

/* tools/kovalen_dotnet_gc.c: the GC has read its settings. */
void kovalen_gc_range_read(void);

/* PalVirtualProtect's protections (the runtime's PalRedhawk.h). */
#define KV_PAGE_READONLY 0x02u

uint32_t kovalen_cookie_protect(void *address, size_t size, uint32_t protect)
{
    if ((uintptr_t)address != (uintptr_t)&__security_cookie || size != sizeof __security_cookie)
        return _Z17PalVirtualProtectPvmj(address, size, protect);
    /* RhInitialize calls InitializeGC before this step, so the GC range
     * kovalen_dotnet_gc.c put in the environment has been read: it goes
     * now, before any managed code or child process could see it. */
    kovalen_gc_range_read();
    if (protect == KV_PAGE_READONLY) {
        /* "Done writing": the cookie gets its real value. */
        uint64_t fresh;
        if (kovalen_random_fill((uint8_t *)&fresh, (int32_t)sizeof fresh) != 0)
            return 0;               /* RhInitialize fails: the program stops */
        __security_cookie = fresh;
    }
    return 1;                       /* writable data already: nothing to change */
}

/* The cookie, for cstests' check that two starts differ (src/proc/
 * csharp_test.c); a program reading its own memory learns nothing new. */
uint64_t kovalen_cookie_value(void)
{
    return __security_cookie;
}
