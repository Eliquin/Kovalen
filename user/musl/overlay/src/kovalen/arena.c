/*
 * arena.c - the small-mapping arena behind mmap (docs/MUSL.md section 5.2).
 *
 * musl's malloc (mallocng) asks for its memory in many small anonymous
 * mappings - a group of slots is a few pages - and gives them back the
 * same way. Linux merges neighbouring anonymous mappings into one region;
 * Kovalen keeps every mapping as a region of its own, with a guard page
 * after it, and allows a program at most PROCESS_MAX_REGIONS (1024) of
 * them, a bound on the kernel memory one program can make it spend. A Lua
 * script holding 30 MB in small objects ran into that bound and said "not
 * enough memory" with RAM to spare.
 *
 * So small private read/write anonymous mappings (at most ARENA_MAX_PAGES,
 * no address asked) are cut from chunks of CHUNK_PAGES pages, each chunk
 * ONE Kovalen mapping, and a bitmap says which pages are handed out.
 * munmap of such pages gives their frames back (MEMORY_ADVICE_DONT_NEED:
 * the next user sees zeroes, as from a fresh mapping) and marks them free;
 * a chunk that is all free again is unmapped. What the arena gives up, on
 * purpose: no guard page between two small mappings, and a page touched
 * after its munmap reads zeroes instead of ending the program. Everything
 * else (bigger, shared, file, fixed, another protection) goes to the
 * kernel as before. A MAP_FIXED mapping laid over arena pages takes them
 * out of the arena for good ("foreign": their munmap goes to the kernel).
 * mprotect and madvise go to the kernel unchanged - but an mprotect of
 * arena pages is remembered ("protected"), and such a page gets read and
 * write back when it is unmapped (and, to be sure, before it is handed out
 * again), as a fresh mapping would have. Without that, a page a program
 * made a guard (PROT_NONE) and then unmapped came back from the next
 * small mmap still PROT_NONE, and malloc faulted writing to it: Rust's
 * standard library guards each thread's signal stack this way (K585,
 * Rust step 1). The kernel merges the pieces again once they are alike.
 */
#include "kovalen_impl.h"

#define APAGE_SHIFT 12
#define APAGE       4096UL
#define CHUNK_PAGES 512                         /* 2 MiB, one region      */
#define CHUNK_BYTES ((unsigned long)CHUNK_PAGES << APAGE_SHIFT)
#define CHUNK_WORDS (CHUNK_PAGES / 64)
#define ARENA_CHUNKS 128                        /* 256 MiB, the program's
                                                   private memory limit  */

struct chunk {
	unsigned long base;                     /* 0: slot unused         */
	unsigned free;
	uint64_t used[CHUNK_WORDS];
	uint64_t foreign[CHUNK_WORDS];
	uint64_t protected[CHUNK_WORDS];        /* mprotect touched it (K585) */
};

static struct chunk chunks[ARENA_CHUNKS];
static int arena_lock;

/* malloc is not async-signal-safe, so neither need this be: a plain
 * spin lock, no signal masking. */
static void take(void)
{
	while (__atomic_exchange_n(&arena_lock, 1, __ATOMIC_ACQUIRE))
		KV0(SYS_YIELD);
}

static void give(void)
{
	__atomic_store_n(&arena_lock, 0, __ATOMIC_RELEASE);
}

static int bit(const uint64_t *map, unsigned i)
{
	return (map[i / 64] >> (i % 64)) & 1;
}

static void set_bit(uint64_t *map, unsigned i, int on)
{
	if (on)
		map[i / 64] |= 1ull << (i % 64);
	else
		map[i / 64] &= ~(1ull << (i % 64));
}

/* Page i of c read and write again, if an mprotect changed it (K585).
 * Called with the lock held. */
static void unprotect(struct chunk *c, unsigned i)
{
	if (!bit(c->protected, i))
		return;
	KV4(SYS_MEMORY, MEMORY_PROTECT, c->base + ((unsigned long)i << APAGE_SHIFT), APAGE,
	    MEMORY_READ | MEMORY_WRITE);
	set_bit(c->protected, i, 0);
}

/* The first run of `pages` free pages in c, or -1. */
static int find_run(const struct chunk *c, unsigned pages)
{
	unsigned run = 0;
	for (unsigned i = 0; i < CHUNK_PAGES; i++) {
		if (bit(c->used, i)) {
			run = 0;
			continue;
		}
		if (++run == pages)
			return (int)(i + 1 - pages);
	}
	return -1;
}

static struct chunk *chunk_of(unsigned long address)
{
	for (int i = 0; i < ARENA_CHUNKS; i++) {
		unsigned long b = chunks[i].base;
		if (b != 0 && address >= b && address - b < CHUNK_BYTES)
			return &chunks[i];
	}
	return 0;
}

hidden unsigned long __kv_arena_alloc(unsigned long length)
{
	if (length == 0 || length > ((unsigned long)ARENA_MAX_PAGES << APAGE_SHIFT))
		return 0;
	unsigned pages = (unsigned)((length + APAGE - 1) >> APAGE_SHIFT);
	unsigned long got = 0;
	struct chunk *empty = 0;
	take();
	for (int i = 0; i < ARENA_CHUNKS && got == 0; i++) {
		struct chunk *c = &chunks[i];
		if (c->base == 0) {
			if (empty == 0)
				empty = c;
			continue;
		}
		if (c->free < pages)
			continue;
		int at = find_run(c, pages);
		if (at < 0)
			continue;
		for (unsigned k = 0; k < pages; k++) {
			unprotect(c, (unsigned)at + k);
			set_bit(c->used, (unsigned)at + k, 1);
		}
		c->free -= pages;
		got = c->base + ((unsigned long)at << APAGE_SHIFT);
	}
	if (got == 0 && empty != 0) {
		struct memory_map_request r = {
			.length = CHUNK_BYTES, .handle = -1,
			.protection = MEMORY_READ | MEMORY_WRITE,
			.flags = MEMORY_PRIVATE | MEMORY_ANONYMOUS,
		};
		long base = KV2(SYS_MEMORY, MEMORY_MAP, &r);
		if (base > 0) {
			for (int w = 0; w < CHUNK_WORDS; w++)
				empty->used[w] = empty->foreign[w] = empty->protected[w] = 0;
			for (unsigned k = 0; k < pages; k++)
				set_bit(empty->used, k, 1);
			empty->free = CHUNK_PAGES - pages;
			__atomic_store_n(&empty->base, (unsigned long)base, __ATOMIC_RELEASE);
			got = (unsigned long)base;
		}
	}
	give();
	return got;     /* 0: no room; the caller maps on its own */
}

/* Does [address, end) touch the arena? Read without the lock: a chunk
 * can't come or go under pages the program itself is unmapping or
 * mapping over. */
hidden int __kv_arena_touches(unsigned long address, unsigned long end)
{
	for (int i = 0; i < ARENA_CHUNKS; i++) {
		unsigned long b = __atomic_load_n(&chunks[i].base, __ATOMIC_ACQUIRE);
		if (b != 0 && address < b + CHUNK_BYTES && end > b)
			return 1;
	}
	return 0;
}

/* munmap of [address, end) (page aligned) that touches the arena. */
hidden long __kv_arena_unmap(unsigned long address, unsigned long end)
{
	long result = 0;
	take();
	unsigned long a = address;
	while (a < end) {
		struct chunk *c = chunk_of(a);
		if (c == 0) {
			/* Not the arena's: the kernel unmaps the run up to the
			 * next chunk (or the end). */
			unsigned long b = a + APAGE;
			while (b < end && chunk_of(b) == 0)
				b += APAGE;
			long err = __kv_err(KV3(SYS_MEMORY, MEMORY_UNMAP, a, b - a));
			if (err < 0)
				result = err;
			a = b;
			continue;
		}
		unsigned i = (unsigned)((a - c->base) >> APAGE_SHIFT);
		if (bit(c->foreign, i)) {
			KV3(SYS_MEMORY, MEMORY_UNMAP, a, APAGE);
		} else if (bit(c->used, i)) {
			unprotect(c, i);
			KV4(SYS_MEMORY, MEMORY_ADVISE, a, APAGE, MEMORY_ADVICE_DONT_NEED);
			set_bit(c->used, i, 0);
			if (++c->free == CHUNK_PAGES) {
				KV3(SYS_MEMORY, MEMORY_UNMAP, c->base, CHUNK_BYTES);
				__atomic_store_n(&c->base, 0, __ATOMIC_RELEASE);
			}
		}
		a += APAGE;
	}
	give();
	return result;
}

/* A MAP_FIXED mapping now covers [address, end): its arena pages are the
 * program's own from here on. */
hidden void __kv_arena_foreign(unsigned long address, unsigned long end)
{
	take();
	for (unsigned long a = address & ~(APAGE - 1); a < end; a += APAGE) {
		struct chunk *c = chunk_of(a);
		if (c == 0)
			continue;
		unsigned i = (unsigned)((a - c->base) >> APAGE_SHIFT);
		if (!bit(c->used, i)) {
			set_bit(c->used, i, 1);
			c->free--;
		}
		set_bit(c->foreign, i, 1);
	}
	give();
}

/* An mprotect of [address, end) that touches the arena, about to go to
 * the kernel: remember its arena pages, so they are made read and write
 * again when they are unmapped (K585). Foreign pages are the program's
 * own and are left alone. */
hidden void __kv_arena_protected(unsigned long address, unsigned long end)
{
	take();
	for (unsigned long a = address & ~(APAGE - 1); a < end; a += APAGE) {
		struct chunk *c = chunk_of(a);
		if (c == 0)
			continue;
		unsigned i = (unsigned)((a - c->base) >> APAGE_SHIFT);
		if (!bit(c->foreign, i))
			set_bit(c->protected, i, 1);
	}
	give();
}
