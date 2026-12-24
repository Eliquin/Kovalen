/*
 * memory.c - mmap, munmap, mprotect, madvise and msync on Kovalen's
 * SYS_MEMORY (abi/memory.h), which was shaped for exactly this: the same
 * units, the same errors, memory given on demand.
 */
#include "kovalen_impl.h"

#define L_PROT_READ   1
#define L_PROT_WRITE  2
#define L_PROT_EXEC   4
#define L_MAP_SHARED  0x01
#define L_MAP_PRIVATE 0x02
#define L_MAP_SHARED_VALIDATE 0x03
#define L_MAP_TYPE    0x0f
#define L_MAP_FIXED   0x10
#define L_MAP_ANON    0x20
#define L_MAP_32BIT   0x40
#define L_MAP_HUGETLB 0x40000
#define L_MAP_FIXED_NOREPLACE 0x100000
#define L_MAP_STACK   0x20000
/* Accepted and needing nothing on Kovalen (memory is given on demand,
 * never locked, stacks are ordinary mappings): GROWSDOWN, DENYWRITE,
 * EXECUTABLE, LOCKED, NORESERVE, POPULATE, NONBLOCK, STACK, SYNC.
 * STACK on private anonymous memory does mean something:
 * MEMORY_ON_TOUCH (K586) - its pages are promised as they are touched,
 * not all at the mmap, which is what Linux's overcommit gives every
 * mapping. A touch whose page cannot be promised then ends the program
 * (abi/memory.h). musl's thread stacks ask for it (pthread_create, the
 * patch in user/musl/patches/). NORESERVE does NOT: everything but
 * stacks stays no-overcommit (owner, 23 December 2026), so a NORESERVE
 * mapping is promised whole at the mmap like any other. */
#define L_MAP_IGNORED (0x100 | 0x800 | 0x1000 | 0x2000 | 0x4000 | 0x8000 | 0x10000 | \
                       0x20000 | 0x80000)
#define PAGE 4096L

static long protection(long prot, unsigned *out)
{
	if (prot & ~(long)(L_PROT_READ | L_PROT_WRITE | L_PROT_EXEC))
		return -KE_INVAL;
	unsigned p = 0;
	if (prot & L_PROT_READ)
		p |= MEMORY_READ;
	if (prot & L_PROT_WRITE)
		p |= MEMORY_WRITE;
	if (prot & L_PROT_EXEC)
		p |= MEMORY_EXEC;       /* Kovalen refuses it: -EPERM (K92) */
	*out = p;
	return 0;
}

hidden long __kv_mmap(long address, long length, long prot, long flags, long fd, long offset)
{
	if (length <= 0 || (offset & (PAGE - 1)) || offset < 0)
		return -KE_INVAL;
	if (flags & (L_MAP_32BIT | L_MAP_HUGETLB))
		return -KE_INVAL;       /* neither can be given */
	if (flags & ~(long)(L_MAP_TYPE | L_MAP_FIXED | L_MAP_ANON | L_MAP_FIXED_NOREPLACE |
	                    L_MAP_IGNORED))
		return -KE_OPNOTSUPP;
	struct memory_map_request r = {
		.address = (uint64_t)address, .length = (uint64_t)length,
		.handle = -1, .offset = (uint64_t)offset,
	};
	long err = protection(prot, &r.protection);
	if (err < 0)
		return err;
	switch (flags & L_MAP_TYPE) {
	case L_MAP_SHARED:
	case L_MAP_SHARED_VALIDATE:
		r.flags = MEMORY_SHARED;
		break;
	case L_MAP_PRIVATE:
		r.flags = MEMORY_PRIVATE;
		break;
	default:
		return -KE_INVAL;
	}
	if (flags & L_MAP_FIXED_NOREPLACE)
		r.flags |= MEMORY_FIXED_NOREPLACE;
	else if (flags & L_MAP_FIXED)
		r.flags |= MEMORY_FIXED;
	if (flags & L_MAP_ANON) {
		r.flags |= MEMORY_ANONYMOUS;
		/* Promised on touch: always a mapping of its own (the arena's
		 * pages are promised when it takes them). */
		if ((r.flags & MEMORY_PRIVATE) && (flags & L_MAP_STACK))
			r.flags |= MEMORY_ON_TOUCH;
		/* Small private read/write memory comes from the arena
		 * (arena.c); when it is full, a mapping of its own. */
		if (r.flags == (MEMORY_PRIVATE | MEMORY_ANONYMOUS) && address == 0 &&
		    r.protection == (MEMORY_READ | MEMORY_WRITE)) {
			unsigned long got = __kv_arena_alloc((unsigned long)length);
			if (got != 0)
				return (long)got;
		}
	} else {
		unsigned long long e = __kv_fd_get(fd);
		if (e == 0)
			return -KE_BADF;
		if (KV_FD_KIND(e) != KV_FD_FILE)
			return -19;         /* ENODEV: pipes, sockets, the console */
		r.handle = KV_FD_HANDLE(e);
	}
	/* MAP_FIXED over arena pages: they leave the arena first, under its
	 * lock (arena.c), so no other thread is handed one of them while the
	 * kernel maps over it. (MAP_FIXED_NOREPLACE can't land on the arena:
	 * its chunks are mapped.) */
	if ((r.flags & MEMORY_FIXED) && !(address & (PAGE - 1))) {
		unsigned long start = (unsigned long)address;
		unsigned long end = (start + (unsigned long)length + PAGE - 1) &
		                    ~(unsigned long)(PAGE - 1);
		if (end > start && __kv_arena_touches(start, end))
			__kv_arena_foreign(start, end);
	}
	return __kv_err(KV2(SYS_MEMORY, MEMORY_MAP, &r));
}

hidden long __kv_munmap(long address, long length)
{
	if ((address & (PAGE - 1)) || length <= 0)
		return -KE_INVAL;
	unsigned long end = ((unsigned long)address + (unsigned long)length + PAGE - 1) &
	                    ~(unsigned long)(PAGE - 1);
	if (end > (unsigned long)address && __kv_arena_touches((unsigned long)address, end))
		return __kv_arena_unmap((unsigned long)address, end);
	return __kv_err(KV3(SYS_MEMORY, MEMORY_UNMAP, address, length));
}

hidden long __kv_mprotect(long address, long length, long prot)
{
	unsigned p;
	long err = protection(prot & ~0x03000000L /* PROT_GROWSDOWN/UP */, &p);
	if (err < 0)
		return err;
	if (address & (PAGE - 1))
		return -KE_INVAL;
	if (length == 0)
		return 0;
	unsigned long end = ((unsigned long)address + (unsigned long)length + PAGE - 1) &
	                    ~(unsigned long)(PAGE - 1);
	if (end > (unsigned long)address && __kv_arena_touches((unsigned long)address, end))
		__kv_arena_protected((unsigned long)address, end);   /* K585 */
	return __kv_err(KV4(SYS_MEMORY, MEMORY_PROTECT, address, length, p));
}

#define L_MADV_NORMAL     0
#define L_MADV_RANDOM     1
#define L_MADV_SEQUENTIAL 2
#define L_MADV_WILLNEED   3
#define L_MADV_DONTNEED   4
#define L_MADV_FREE       8

hidden long __kv_madvise(long address, long length, long advice)
{
	unsigned a;
	switch (advice) {
	case L_MADV_NORMAL:     a = MEMORY_ADVICE_NORMAL; break;
	case L_MADV_RANDOM:     a = MEMORY_ADVICE_RANDOM; break;
	case L_MADV_SEQUENTIAL: a = MEMORY_ADVICE_SEQUENTIAL; break;
	case L_MADV_WILLNEED:   a = MEMORY_ADVICE_WILL_NEED; break;
	/* MADV_FREE ("may be dropped") is met by dropping at once. */
	case L_MADV_DONTNEED:
	case L_MADV_FREE:       a = MEMORY_ADVICE_DONT_NEED; break;
	default:
		/* Hints Kovalen has no use for (huge pages, dump, fork...):
		 * accepted, as advice may be ignored. */
		return (advice > 0 && advice < 128) ? 0 : -KE_INVAL;
	}
	if (address & (PAGE - 1))
		return -KE_INVAL;
	if (length == 0)
		return 0;
	return __kv_err(KV4(SYS_MEMORY, MEMORY_ADVISE, address, length, a));
}

#define L_MS_ASYNC      1
#define L_MS_INVALIDATE 2
#define L_MS_SYNC       4

hidden long __kv_msync(long address, long length, long flags)
{
	if (flags & ~(long)(L_MS_ASYNC | L_MS_INVALIDATE | L_MS_SYNC) ||
	    ((flags & L_MS_ASYNC) && (flags & L_MS_SYNC)) || (address & (PAGE - 1)))
		return -KE_INVAL;
	if (length == 0)
		return 0;
	unsigned f = MEMORY_SYNC_NOW | ((flags & L_MS_INVALIDATE) ? MEMORY_SYNC_INVALIDATE : 0);
	return __kv_err(KV4(SYS_MEMORY, MEMORY_SYNC, address, length, f));
}
