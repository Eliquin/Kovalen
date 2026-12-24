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
 * Making a page read and write again can fail (a split at the program's
 * region cap, the kernel out of memory): such a page is never handed out
 * still protected - it stays out of circulation, marked used, and the
 * caller of the allocation maps memory of its own.
 *
 * Every range operation (munmap, MAP_FIXED, mprotect) walks the chunks
 * the range meets, not the range page by page: a range may be as big as
 * the address space (an mprotect of 2^50 bytes), and the lock is a spin
 * lock every other thread's malloc waits on.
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

/* Pages [first, first + pages) of c read and write again where an
 * mprotect changed them (K585), one call per run of such pages. 0, or the
 * kernel's error: then the pages of the run that failed keep their mark
 * (the caller must not hand them out). Called with the lock held. */
static long unprotect_run(struct chunk *c, unsigned first, unsigned pages)
{
	unsigned i = first, end = first + pages;
	while (i < end) {
		if (!bit(c->protected, i)) {
			i++;
			continue;
		}
		unsigned run = i;
		while (run < end && bit(c->protected, run))
			run++;
		long err = __kv_err(KV4(SYS_MEMORY, MEMORY_PROTECT,
		                        c->base + ((unsigned long)i << APAGE_SHIFT),
		                        (unsigned long)(run - i) << APAGE_SHIFT,
		                        MEMORY_READ | MEMORY_WRITE));
		if (err < 0)
			return err;
		for (unsigned k = i; k < run; k++)
			set_bit(c->protected, k, 0);
		i = run;
	}
	return 0;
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

/* The chunk holding `address`, or else the lowest one starting in
 * (address, end); 0 if neither. With the lock held. */
static struct chunk *next_chunk(unsigned long address, unsigned long end)
{
	struct chunk *best = 0;
	for (int i = 0; i < ARENA_CHUNKS; i++) {
		unsigned long b = chunks[i].base;
		if (b == 0)
			continue;
		if (address >= b && address - b < CHUNK_BYTES)
			return &chunks[i];
		if (b > address && b < end && (best == 0 || b < best->base))
			best = &chunks[i];
	}
	return best;
}

/* The pages of c inside [address, end): [*first, *last). */
static void clip_to(const struct chunk *c, unsigned long address, unsigned long end,
                    unsigned *first, unsigned *last)
{
	unsigned long from = address > c->base ? address : c->base;
	unsigned long to = end - c->base < CHUNK_BYTES ? end : c->base + CHUNK_BYTES;
	*first = (unsigned)((from - c->base) >> APAGE_SHIFT);
	*last = (unsigned)((to - c->base + APAGE - 1) >> APAGE_SHIFT);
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
		/* Never handed out still protected: if that can't be undone
		 * now, this run stays free and the next chunk is tried. */
		if (unprotect_run(c, (unsigned)at, pages) < 0)
			continue;
		for (unsigned k = 0; k < pages; k++)
			set_bit(c->used, (unsigned)at + k, 1);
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

/* munmap of [address, end) (page aligned, end > address) that touches the
 * arena. */
hidden long __kv_arena_unmap(unsigned long address, unsigned long end)
{
	long result = 0;
	take();
	unsigned long a = address;
	while (a < end) {
		struct chunk *c = next_chunk(a, end);
		unsigned long upto = c == 0 ? end : c->base > a ? c->base : a;
		if (upto > a) {
			/* Not the arena's: the kernel unmaps the run up to the
			 * next chunk (or the end). */
			long err = __kv_err(KV3(SYS_MEMORY, MEMORY_UNMAP, a, upto - a));
			if (err < 0)
				result = err;
			a = upto;
			continue;
		}
		unsigned first, last;
		clip_to(c, a, end, &first, &last);
		unsigned long base = c->base;
		for (unsigned i = first; i < last; i++) {
			unsigned long page = c->base + ((unsigned long)i << APAGE_SHIFT);
			if (bit(c->foreign, i)) {
				KV3(SYS_MEMORY, MEMORY_UNMAP, page, APAGE);
				continue;
			}
			if (!bit(c->used, i))
				continue;
			KV4(SYS_MEMORY, MEMORY_ADVISE, page, APAGE, MEMORY_ADVICE_DONT_NEED);
			/* A page that can't be made read and write again stays
			 * used: out of circulation (its RAM is given back all
			 * the same), never handed out protected. */
			if (unprotect_run(c, i, 1) < 0)
				continue;
			set_bit(c->used, i, 0);
			if (++c->free == CHUNK_PAGES) {
				/* All free (the rest of the range in it too):
				 * the whole chunk goes. */
				KV3(SYS_MEMORY, MEMORY_UNMAP, base, CHUNK_BYTES);
				__atomic_store_n(&c->base, 0, __ATOMIC_RELEASE);
				last = CHUNK_PAGES;
				break;
			}
		}
		unsigned long next = base + ((unsigned long)last << APAGE_SHIFT);
		a = next < end ? next : end;
	}
	give();
	return result;
}

/* A MAP_FIXED mapping is about to cover [address, end) (end > address):
 * its arena pages are the program's own from here on. Called BEFORE the
 * kernel maps (a free page marked only after could be handed to another
 * thread in between); if the mapping then fails they stay out of the
 * arena all the same - the kernel may have removed them already
 * (abi/memory.h: a failed MEMORY_FIXED leaves the range unmapped), and
 * a foreign page's munmap simply goes to the kernel. */
hidden void __kv_arena_foreign(unsigned long address, unsigned long end)
{
	take();
	unsigned long a = address & ~(APAGE - 1);
	struct chunk *c;
	while (a < end && (c = next_chunk(a, end)) != 0) {
		unsigned first, last;
		clip_to(c, a, end, &first, &last);
		for (unsigned i = first; i < last; i++) {
			if (!bit(c->used, i)) {
				set_bit(c->used, i, 1);
				c->free--;
			}
			set_bit(c->foreign, i, 1);
		}
		a = c->base + ((unsigned long)last << APAGE_SHIFT);
	}
	give();
}

/* An mprotect of [address, end) (end > address) that touches the arena,
 * about to go to the kernel: remember its arena pages, so they are made
 * read and write again before they are handed out again (K585). Marked
 * before the call: a mark too many costs one MEMORY_PROTECT later, a
 * mark missing would hand out a protected page. Foreign pages are the
 * program's own and are left alone. */
hidden void __kv_arena_protected(unsigned long address, unsigned long end)
{
	take();
	unsigned long a = address & ~(APAGE - 1);
	struct chunk *c;
	while (a < end && (c = next_chunk(a, end)) != 0) {
		unsigned first, last;
		clip_to(c, a, end, &first, &last);
		for (unsigned i = first; i < last; i++)
			if (!bit(c->foreign, i))
				set_bit(c->protected, i, 1);
		a = c->base + ((unsigned long)last << APAGE_SHIFT);
	}
	give();
}
