/* nucleus.c: the 64-bit start of the hosted EKA2 kernel on arm64 (hosted-arm64, docs/hosted-eka2/arm64/plan.md 3.2).
 *
 * An ordinary LP64 static PIE, loaded high by Linux. In order:
 *   1. relocate itself (no dynamic loader: R_AARCH64_RELATIVE only);
 *   2. reserve the usable low interval [vm.mmap_min_addr, 4 GB) with one PROT_NONE mapping at a fixed address and
 *      refuse to start if it is not obtained exactly;
 *   3. load the kernel image (an ELF32 AArch64 ILP32 executable: given with --image PATH, or appended to this file
 *      with a trailer, see nu_find_image) at its own addresses inside the reservation;
 *   4. copy argv/envp below 4 GB, make a stack there, fill a nu_table and enter the image's entry point with
 *      w0 = the table's address. It never returns.
 * Every later mapping of the kernel goes through the table's map/unmap calls (one page bitmap over the low 4 GB):
 * Linux itself would place an mmap(0) above 4 GB, where ILP32 code cannot point.
 * C11, freestanding, no libc. Original work for qembian.
 */
#include <stdint.h>
#include <stddef.h>
#include "nu.h"
#include "nu_xlat.h"
#include "nu_sys.h"
#include "nu_check.h"
#include "nu_probe.h"

#pragma GCC visibility push(hidden)

#define NU_PAGE 4096u
#define NU_PAGES (uint32_t)(NU_LOW_TOP / NU_PAGE)

/* ---- freestanding helpers (the compiler may emit calls to these) ---- */
void *memcpy(void *d, const void *s, size_t n) { uint8_t *a = d; const uint8_t *b = s; while (n--) *a++ = *b++; return d; }
void *memset(void *d, int c, size_t n) { uint8_t *a = d; while (n--) *a++ = (uint8_t)c; return d; }
void *memmove(void *d, const void *s, size_t n)
{
	uint8_t *a = d; const uint8_t *b = s;
	if (a < b) while (n--) *a++ = *b++; else while (n--) a[n] = b[n];
	return d;
}
int memcmp(const void *x, const void *y, size_t n)
{
	const uint8_t *a = x, *b = y;
	for (; n; n--, a++, b++) if (*a != *b) return *a - *b;
	return 0;
}
static size_t nu_strlen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }

/* ---- output (fd 2), no buffering ---- */
static void nu_puts(const char *s) { nu_sys(NU_SYS_write, 2, s, nu_strlen(s), 0, 0, 0); }
static void nu_putx(uint64_t v)
{
	char b[19]; int i = 18; b[i] = 0;
	do { b[--i] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v && i > 2);
	b[--i] = 'x'; b[--i] = '0';
	nu_puts(b + i);
}
static __attribute__((noreturn)) void nu_die(const char *why, uint64_t v)
{
	nu_puts("NUCLEUS: "); nu_puts(why); nu_puts(" "); nu_putx(v); nu_puts("\n");
	for (;;) nu_sys(NU_SYS_exit_group, 127, 0, 0, 0, 0, 0);
}
/* a refusal with a stable code (nu_check.h): a sentence on fd 2, a probe line, exit NU_EXIT_BASE + code */
static __attribute__((noreturn)) void nu_fail(int code, int step, const char *check, const char *key, uint64_t v)
{
	nu_puts("NUCLEUS: ERROR "); nu_puts(nu_check_name(code)); nu_puts(": "); nu_puts(nu_check_text(code));
	if (key) { nu_puts(" ("); nu_puts(key); nu_puts(" "); nu_putx(v); nu_puts(")"); }
	nu_puts("\n");
	struct nu_pline l;
	nu_pl_begin(&l, step, check, "fail");
	nu_pl_str(&l, "code", nu_check_name(code));
	if (key) nu_pl_hex(&l, key, v);
	nu_pl_end(&l);
	for (;;) nu_sys(NU_SYS_exit_group, NU_EXIT_BASE + code, 0, 0, 0, 0, 0);
}

/* ---- the reservation and its page bitmap (1 bit per 4 KB page of the low 4 GB: 128 KB) ---- */
struct nu_lowmem {
	uint32_t lo;			/* reserve_lo */
	uint32_t alloc_lo, alloc_hi;	/* "anywhere" placement range */
	volatile int lock;
	uint64_t used[NU_PAGES / 64];
	/* the guest view (guest-base addressing, docs/hosted-eka2/arm64/perf-roadmap.md 1): every mapping of the user range
	 * [lo, 0xC0000000) appears again at mirror + addr (4 GB aligned: its low 32 bits are the guest address), so translated
	 * code addresses guest memory as [mirror, wA, uxtw] and the MMU refuses the kernel range. Anonymous user memory is
	 * the user memfd at offset = address (shared by both views); 0 = off (NUCLEUS_NOMIRROR=1) */
	uint64_t mirror;
	int ufd;
};

/* The lock of the low-memory map, held with the asynchronous signals blocked. Bug 2026-12-01 (Pixel, 808 translated):
 * the hosted kernel preempts a thread by parking it in a signal handler; a thread parked while holding this spin lock
 * never ran again, because the next nanothread spun on the lock and the scheduler only resumes the parked one when the
 * running one gives way in kernel terms: the boot froze in nu_map (perf: sched_yield). With the signals blocked the park
 * happens right after the unlock. The synchronous fault signals stay open. */
#define NU_SIG_KEEP ((1ull << (4 - 1)) | (1ull << (5 - 1)) | (1ull << (7 - 1)) | (1ull << (8 - 1)) | (1ull << (11 - 1)))
static uint64_t nu_lock(volatile int *l)
{
	uint64_t block = ~NU_SIG_KEEP, old = 0;
	nu_sys(NU_SYS_rt_sigprocmask, 0 /* SIG_BLOCK */, &block, &old, 8, 0, 0);
	while (__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE))
		nu_sys(NU_SYS_sched_yield, 0, 0, 0, 0, 0, 0);
	return old;
}
static void nu_unlock(volatile int *l, uint64_t old)
{
	__atomic_store_n(l, 0, __ATOMIC_RELEASE);
	nu_sys(NU_SYS_rt_sigprocmask, 2 /* SIG_SETMASK */, &old, 0, 8, 0, 0);
}

static int nu_test(const struct nu_lowmem *m, uint32_t pg) { return (m->used[pg / 64] >> (pg % 64)) & 1; }
static void nu_mark(struct nu_lowmem *m, uint32_t pg, uint32_t n, int v)
{
	for (; n; n--, pg++) {
		if (v) m->used[pg / 64] |= 1ull << (pg % 64);
		else m->used[pg / 64] &= ~(1ull << (pg % 64));
	}
}
static int nu_any_used(const struct nu_lowmem *m, uint32_t pg, uint32_t n)
{
	for (; n; n--, pg++) if (nu_test(m, pg)) return 1;
	return 0;
}
/* top-down first fit in [alloc_lo, alloc_hi): the first page of a free run of n pages, or 0 */
static uint32_t nu_find(const struct nu_lowmem *m, uint32_t n)
{
	uint32_t lo = m->alloc_lo / NU_PAGE, hi = m->alloc_hi / NU_PAGE, run = 0;
	for (uint32_t pg = hi; pg > lo; pg--) {
		if (nu_test(m, pg - 1)) { run = 0; continue; }
		if (++run == n) return pg - 1;
	}
	return 0;
}

static int nu_inside(const struct nu_lowmem *m, uint64_t a, uint64_t len)
{
	return len && !(a & (NU_PAGE - 1)) && a >= m->lo && a + len <= NU_LOW_TOP && a + len > a;
}

#define NU_USER_TOP 0xC0000000ull
static int nu_user(const struct nu_lowmem *m, uint64_t a, uint64_t len) { return m->mirror && a + len <= NU_USER_TOP; }

/* zero [a, a+len) of the user memfd (a hole: both views read zeros, the memory goes back); 0 or -errno */
static int64_t nu_punch(struct nu_lowmem *m, uint64_t a, uint64_t len)
{
	return nu_sys(NU_SYS_fallocate, m->ufd, 3 /* FALLOC_FL_PUNCH_HOLE | KEEP_SIZE */, a, len, 0, 0);
}

/* [a, a+len) of one view: PROT_NONE, nothing behind it (what an unmapped range is); 0 or -errno */
static int64_t nu_none(uint64_t a, uint64_t len)
{
	int64_t r = nu_sys(NU_SYS_mmap, a, len, NU_PROT_NONE, NU_MAP_PRIVATE | NU_MAP_ANONYMOUS | NU_MAP_NORESERVE | NU_MAP_FIXED,
	                   -1, 0);
	return r == (int64_t)a ? 0 : r < 0 ? r : NU_EINVAL;
}

/* review 2026-12-02: the two views must agree. A map whose mirror failed returned the low view's success (the kernel saw
 * the new mapping, translated code the old one). Now a failure after the low view changed puts both views back to
 * PROT_NONE and returns the error (a fixed mapping replaced what was there: that is gone either way); if even that fails
 * the views cannot be made to agree and the nucleus stops */
static int64_t nu_both_none(struct nu_lowmem *m, uint64_t addr, uint64_t len, int64_t err)
{
	if (nu_none(addr, len) || nu_none(m->mirror + addr, len))
		nu_die("map: the guest view and the kernel's disagree and cannot be reset", addr);
	return err;
}

/* the file's bytes [off, off + len) into the user memfd at addr (a short read past the end leaves the hole's zeros); 0 or
 * -errno (review 2026-12-02: a read error was taken for the end of the file, and pwrite64's result was ignored) */
static int64_t nu_fill(struct nu_lowmem *m, uint64_t addr, uint64_t len, int64_t fd, uint64_t off)
{
	static uint8_t buf[65536];
	for (uint64_t done = 0; done < len; ) {
		uint64_t want = len - done < sizeof buf ? len - done : sizeof buf;
		int64_t got = nu_sys(NU_SYS_pread64, fd, buf, want, off + done, 0, 0);
		if (got == -4 /* EINTR */)
			continue;
		if (got < 0)
			return got;
		if (got == 0)
			break;			/* past the end of the file: zeros (the hole) */
		for (int64_t put = 0; put < got; ) {
			int64_t w = nu_sys(NU_SYS_pwrite64, m->ufd, buf + put, got - put, addr + done + put, 0, 0);
			if (w == -4)
				continue;
			if (w <= 0)
				return w < 0 ? w : NU_EIO;
			put += w;
		}
		done += (uint64_t)got;
	}
	return 0;
}

/* a user-range mapping in both views; called with the lock held. Returns the low view's address or -errno */
static int64_t nu_map_user(struct nu_lowmem *m, uint64_t addr, uint64_t len, uint64_t prot, uint64_t flags, int64_t fd,
                           uint64_t off)
{
	if (fd >= 0 && (flags & NU_MAP_SHARED)) {
		/* a shared file (a process's local memory, an EXE's data, board RAM): the same file twice */
		int64_t r = nu_sys(NU_SYS_mmap, addr, len, prot, flags | NU_MAP_FIXED, fd, off);
		if (r != (int64_t)addr)
			return r;
		int64_t r2 = nu_sys(NU_SYS_mmap, m->mirror + addr, len, prot, NU_MAP_SHARED | NU_MAP_FIXED, fd, off);
		return r2 == (int64_t)(m->mirror + addr) ? r : nu_both_none(m, addr, len, r2 < 0 ? r2 : NU_EINVAL);
	}
	/* anonymous memory, or a private file mapping (the ROM: the kernel patches it after mapping, so a private mirror
	 * would not see the patches): the user memfd at offset = address, filled from the file. A hole that cannot be made
	 * would show the bytes of whatever was here before: an error */
	int64_t e = nu_punch(m, addr, len);
	if (e == 0 && fd >= 0)
		e = nu_fill(m, addr, len, fd, off);
	if (e) {
		nu_punch(m, addr, len);
		return e;
	}
	int64_t r = nu_sys(NU_SYS_mmap, addr, len, prot, NU_MAP_SHARED | NU_MAP_FIXED, m->ufd, addr);
	if (r != (int64_t)addr)
		return r;
	int64_t r2 = nu_sys(NU_SYS_mmap, m->mirror + addr, len, prot, NU_MAP_SHARED | NU_MAP_FIXED, m->ufd, addr);
	return r2 == (int64_t)(m->mirror + addr) ? r : nu_both_none(m, addr, len, r2 < 0 ? r2 : NU_EINVAL);
}

/* host call: map. addr 0 = anywhere; MAP_FIXED replaces; MAP_FIXED_NOREPLACE fails with EEXIST on a page in use */
static int64_t nu_map(uint64_t ctx, uint64_t addr, uint64_t len, uint64_t prot, uint64_t flags, int64_t fd, uint64_t off)
{
	struct nu_lowmem *m = (struct nu_lowmem *)ctx;
	len = (len + NU_PAGE - 1) & ~(uint64_t)(NU_PAGE - 1);
	if (!len || len > NU_LOW_TOP) return NU_EINVAL;
	uint32_t n = (uint32_t)(len / NU_PAGE);
	int noreplace = (flags & NU_MAP_FIXED_NOREPLACE) != 0;
	flags &= ~(uint64_t)NU_MAP_FIXED_NOREPLACE;
	uint64_t sigs = nu_lock(&m->lock);
	if (addr == 0 && !(flags & NU_MAP_FIXED)) {
		uint32_t pg = nu_find(m, n);
		if (!pg) { nu_unlock(&m->lock, sigs); return NU_ENOMEM; }
		addr = (uint64_t)pg * NU_PAGE;
	} else if (!nu_inside(m, addr, len)) {
		nu_unlock(&m->lock, sigs); return NU_EINVAL;
	} else if (noreplace && nu_any_used(m, (uint32_t)(addr / NU_PAGE), n)) {
		nu_unlock(&m->lock, sigs); return NU_EEXIST;
	}
	int64_t r = nu_user(m, addr, len) ? nu_map_user(m, addr, len, prot, flags, fd, off)
	                                  : nu_sys(NU_SYS_mmap, addr, len, prot, flags | NU_MAP_FIXED, fd, off);
	if (r == (int64_t)addr)
		nu_mark(m, (uint32_t)(addr / NU_PAGE), n, 1);
	else if (r >= 0)
		nu_die("map: Linux placed a fixed mapping elsewhere", (uint64_t)r);	/* cannot happen with MAP_FIXED */
	nu_unlock(&m->lock, sigs);
	return r;
}

/* host call: unmap = back to PROT_NONE (never a hole Linux could fill) */
static int64_t nu_unmap(uint64_t ctx, uint64_t addr, uint64_t len)
{
	struct nu_lowmem *m = (struct nu_lowmem *)ctx;
	len = (len + NU_PAGE - 1) & ~(uint64_t)(NU_PAGE - 1);
	if (!nu_inside(m, addr, len)) return NU_EINVAL;
	uint64_t sigs = nu_lock(&m->lock);
	int64_t r = nu_sys(NU_SYS_mmap, addr, len, NU_PROT_NONE,
	                   NU_MAP_PRIVATE | NU_MAP_ANONYMOUS | NU_MAP_NORESERVE | NU_MAP_FIXED, -1, 0);
	if (r == (int64_t)addr) {
		nu_mark(m, (uint32_t)(addr / NU_PAGE), (uint32_t)(len / NU_PAGE), 0);
		if (nu_user(m, addr, len)) {
			/* review 2026-12-02: a mirror left mapped would let translated code reach memory the kernel freed */
			if (nu_none(m->mirror + addr, len) && nu_none(m->mirror + addr, len))
				nu_die("unmap: the guest view keeps memory the kernel unmapped", addr);
			nu_punch(m, addr, len);		/* a failure keeps the memory, never shows it: the next map punches first */
		}
		r = 0;
	}
	nu_unlock(&m->lock, sigs);
	return r;
}

/* host call: the protection of [addr, addr+len) in both views (the kernel's mprotect of user memory) */
int64_t nu_protect(uint64_t ctx, uint64_t addr, uint64_t len, uint64_t prot)
{
	struct nu_lowmem *m = (struct nu_lowmem *)ctx;
	int64_t r = nu_sys(NU_SYS_mprotect, addr, len, prot, 0, 0, 0);
	if (r == 0 && nu_user(m, addr, len))
		r = nu_sys(NU_SYS_mprotect, m->mirror + addr, len, prot, 0, 0, 0);
	return r;
}

/* host call: the pages of [addr, addr+len) read as zeros again and give their memory back (decommit) */
static int64_t nu_discard(uint64_t ctx, uint64_t addr, uint64_t len)
{
	struct nu_lowmem *m = (struct nu_lowmem *)ctx;
	if (nu_user(m, addr, len))
		return nu_punch(m, addr, len);	/* both views read zeros, or the error (review 2026-12-02: it was ignored) */
	int64_t r = nu_sys(NU_SYS_madvise, addr, len, 4 /* MADV_DONTNEED */, 0, 0, 0);
	/* a Linux without CONFIG_ADVISE_SYSCALLS (the test VM's: madvise is -ENOSYS) never zeroed a kernel-side discard (the
	 * error was ignored until 2026-12-02, then it stopped the kernel at the first decommit). Fresh anonymous pages over
	 * the range give the same zeros for the private anonymous memory a discard is for; PROT_NONE, as the caller sets next
	 * (lxwin32.cpp VirtualFree) */
	if (r == NU_ENOSYS)
		r = nu_none(addr, len);
	return r;
}

static int64_t nu_query(uint64_t ctx, uint64_t addr)
{
	struct nu_lowmem *m = (struct nu_lowmem *)ctx;
	if (addr < m->lo || addr >= NU_LOW_TOP) return NU_EINVAL;
	return nu_test(m, (uint32_t)(addr / NU_PAGE));
}

/* host call for the P0 crossing test (tests/a64/t_crossing.c): keeps 64-bit values in callee-saved x19-x28 and
 * in d8-d15 while it spins (signals arrive meanwhile), calls back into the ILP32 image in the middle (cb(cb_arg)
 * with a 32-bit argument), and returns a+b+(cb result) if every register survived, else -1. Returns -2 if b is
 * the spin count 0 (bad call). Written in C with the values forced into registers. */
typedef uint32_t (*nu_cb)(uint32_t);
static int64_t nu_probe(uint64_t ctx, uint64_t a, uint64_t b, uint64_t cb, uint64_t cb_arg)
{
	(void)ctx;
	if (!b) return -2;
	register uint64_t r19 __asm__("x19") = 0x1919191919191919ull ^ a;
	register uint64_t r23 __asm__("x23") = 0x2323232323232323ull ^ a;
	register uint64_t r28 __asm__("x28") = 0x2828282828282828ull ^ a;
	/* d8/d15 by bit pattern through inline asm: the nucleus is built -mgeneral-regs-only (no FP in its C); the callee's
	 * d8/d15 are saved first and restored at the end, as AAPCS64 wants */
	const uint64_t k8 = 0x7e5a5a5a5a5a5a5aull ^ a, k15 = 0x81a5a5a5a5a5a5a5ull ^ a;
	uint64_t s8, s15, v8, v15;
	__asm__ volatile("fmov %0, d8\n fmov %1, d15\n fmov d8, %2\n fmov d15, %3" : "=&r"(s8), "=&r"(s15) : "r"(k8), "r"(k15));
	uint64_t res = 0;
	for (uint64_t i = 0; i < b; i++) {
		__asm__ volatile("" : "+r"(r19), "+r"(r23), "+r"(r28));
		if (i == b / 2 && cb)
			res = ((nu_cb)cb)((uint32_t)cb_arg);	/* LP64 -> ILP32 call on the same (low) stack */
	}
	__asm__ volatile("fmov %0, d8\n fmov %1, d15\n fmov d8, %2\n fmov d15, %3" : "=&r"(v8), "=&r"(v15) : "r"(s8), "r"(s15));
	int ok = r19 == (0x1919191919191919ull ^ a) && r23 == (0x2323232323232323ull ^ a) &&
	         r28 == (0x2828282828282828ull ^ a) && v8 == k8 && v15 == k15;
	return ok ? (int64_t)(a + b + res) : -1;
}

/* ---- ELF32 (AArch64 ILP32) image loading ---- */
typedef struct { uint8_t ident[16]; uint16_t type, machine; uint32_t version, entry, phoff, shoff, flags;
                 uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx; } nu_ehdr32;
typedef struct { uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align; } nu_phdr32;
enum { NU_PT_LOAD = 1, NU_EM_AARCH64 = 183 };

static int64_t nu_pread(int fd, void *b, uint64_t n, uint64_t off)
{
	uint64_t done = 0;
	while (done < n) {
		int64_t r = nu_sys(NU_SYS_pread64, fd, (uint8_t *)b + done, n - done, off + done, 0, 0);
		if (r <= 0) return -1;
		done += (uint64_t)r;
	}
	return (int64_t)done;
}

/* load the image at file offset base; returns its entry point; fills [*lo, *hi) */
static uint32_t nu_load(struct nu_lowmem *m, int fd, uint64_t base, uint32_t *lo, uint32_t *hi)
{
	nu_ehdr32 eh;
	if (nu_pread(fd, &eh, sizeof eh, base) < 0) nu_die("image: cannot read the ELF header at", base);
	if (memcmp(eh.ident, "\177ELF", 4) || eh.ident[4] != 1 /* ELFCLASS32 */ || eh.ident[5] != 1 ||
	    eh.machine != NU_EM_AARCH64 || eh.phentsize != sizeof(nu_phdr32) || eh.phnum > 16)
		nu_die("image: not an ELF32 AArch64 (ILP32) executable, machine", eh.machine);
	nu_phdr32 ph[16];
	if (nu_pread(fd, ph, eh.phnum * sizeof ph[0], base + eh.phoff) < 0) nu_die("image: program headers", eh.phoff);
	*lo = 0xffffffffu; *hi = 0;
	for (int i = 0; i < eh.phnum; i++) {
		if (ph[i].type != NU_PT_LOAD || !ph[i].memsz) continue;
		uint32_t a = ph[i].vaddr & ~(NU_PAGE - 1), e = (ph[i].vaddr + ph[i].memsz + NU_PAGE - 1) & ~(NU_PAGE - 1);
		if (e <= a) nu_die("image: segment wraps at", ph[i].vaddr);
		/* writable first; the bytes are read in, then the segment gets its own protection */
		int64_t r = nu_map((uint64_t)m, a, e - a, NU_PROT_READ | NU_PROT_WRITE,
		                   NU_MAP_PRIVATE | NU_MAP_ANONYMOUS | NU_MAP_FIXED_NOREPLACE, -1, 0);
		if (r != a) nu_die("image: cannot map a segment at", a);
		if (ph[i].filesz && nu_pread(fd, (void *)(uintptr_t)ph[i].vaddr, ph[i].filesz, base + ph[i].offset) < 0)
			nu_die("image: cannot read a segment at", ph[i].vaddr);
		int prot = (ph[i].flags & 4 ? NU_PROT_READ : 0) | (ph[i].flags & 2 ? NU_PROT_WRITE : 0) |
		           (ph[i].flags & 1 ? NU_PROT_EXEC : 0);
		if (nu_sys(NU_SYS_mprotect, a, e - a, prot, 0, 0, 0)) nu_die("image: mprotect", a);
		if (a < *lo) *lo = a;
		if (e > *hi) *hi = e;
	}
	if (!*hi) nu_die("image: no loadable segment", 0);
	return eh.entry;
}

/* The image: --image PATH, else appended to this executable: [nucleus][image ELF][trailer: "NUIMAGE1" + u64 offset]. */
static int nu_find_image(int argc, char **argv, uint64_t *base, int *skip)
{
	*skip = 0;
	if (argc >= 3 && !memcmp(argv[1], "--image", 8)) {
		*skip = 2;
		*base = 0;
		return (int)nu_sys(NU_SYS_openat, NU_AT_FDCWD, argv[2], 0, 0, 0, 0);
	}
	int fd = (int)nu_sys(NU_SYS_openat, NU_AT_FDCWD, "/proc/self/exe", 0, 0, 0, 0);
	if (fd < 0) return fd;
	int64_t end = nu_sys(NU_SYS_lseek, fd, 0, 2 /* SEEK_END */, 0, 0, 0);
	struct { char magic[8]; uint64_t off; } t;
	if (end < 16 || nu_pread(fd, &t, 16, (uint64_t)end - 16) < 0 || memcmp(t.magic, "NUIMAGE1", 8)) return -2;
	*base = t.off;
	return fd;
}

static int NuMinAddrErr;	/* why /proc/sys/vm/mmap_min_addr could not be read (-errno), 0 = read (the probe reports it) */
static uint32_t nu_read_min_addr(void)
{
	char b[32];
	int fd = (int)nu_sys(NU_SYS_openat, NU_AT_FDCWD, "/proc/sys/vm/mmap_min_addr", 0, 0, 0, 0);
	if (fd < 0) { NuMinAddrErr = fd; return 0; }
	int64_t n = nu_sys(NU_SYS_read, fd, b, sizeof b - 1, 0, 0, 0);
	nu_sys(NU_SYS_close, fd, 0, 0, 0, 0, 0);
	uint64_t v = 0;
	for (int64_t i = 0; i < n && b[i] >= '0' && b[i] <= '9'; i++) v = v * 10 + (uint64_t)(b[i] - '0');
	return n > 0 && v < 0x00400000u ? (uint32_t)v : 0;
}

/* copy argv/envp strings and pointer arrays (32-bit) into low memory */
static uint32_t nu_copy_strings(struct nu_lowmem *m, char **v, int n, uint32_t *out_count)
{
	uint64_t bytes = (uint64_t)(n + 1) * 4;
	for (int i = 0; i < n; i++) bytes += nu_strlen(v[i]) + 1;
	int64_t a = nu_map((uint64_t)m, 0, bytes, NU_PROT_READ | NU_PROT_WRITE, NU_MAP_PRIVATE | NU_MAP_ANONYMOUS, -1, 0);
	if (a < 0) nu_die("cannot allocate low memory for arguments", (uint64_t)-a);
	uint32_t *ptrs = (uint32_t *)(uintptr_t)a;
	char *s = (char *)(ptrs + n + 1);
	for (int i = 0; i < n; i++) {
		size_t l = nu_strlen(v[i]) + 1;
		memcpy(s, v[i], l);
		ptrs[i] = (uint32_t)(uintptr_t)s;
		s += l;
	}
	ptrs[n] = 0;
	*out_count = (uint32_t)n;
	return (uint32_t)a;
}

static struct nu_lowmem TheLowmem;	/* the process's one reservation: reached by the host calls through nu_table.ctx */
static struct nu_table TheTable;
uint64_t nu_guest_base(void) { return TheLowmem.mirror; }

extern void nu_enter(uint64_t entry, uint64_t arg, uint64_t sp) __attribute__((noreturn));	/* start-a64.S */

/* a decimal number (the environment's sizes: XLAT_STORE_MB); stops at the first non-digit */
static uint64_t nu_dec(const char *s)
{
	uint64_t v = 0;
	while (*s >= '0' && *s <= '9') v = v * 10 + (uint64_t)(*s++ - '0');
	return v;
}

/* the store's disk budget by default (XLAT_STORE_MB; 0 = no limit) [inferred: the 808's boot plus a day of apps filled
 * 166 MB on the Pixel with the unit table capped at 1024 modules; 1 GB leaves room for Qt-sized modules] */
#define NU_STORE_MB_DEFAULT 1024u

static const uint32_t KStackSize = 0x40000;	/* the initial thread's stack (the kernel makes its own later) */

__attribute__((noreturn)) void nu_main(uint64_t *sp)
{
	int argc = (int)sp[0];
	char **argv = (char **)(sp + 1), **envp = argv + argc + 1;
	int envc = 0;
	while (envp[envc]) envc++;
	const uint64_t *auxv = (const uint64_t *)(envp + envc + 1);
	/* --preflight: the host checks and the probe's steps 1-7 (the image found and loaded), then exit 0: the Android
	 * app runs this before every boot (docs/hosted-eka2/android/plan.md M0) */
	int preflight = argc >= 2 && !memcmp(argv[1], "--preflight", 12);
	if (preflight) { argc--; argv++; }
	int probe_fd = -1;
	uint32_t flags = 0;
	int nomirror = 0;
	const char *store = 0;
	uint64_t store_mb = NU_STORE_MB_DEFAULT;
	uint32_t boot_s = 0;
	for (int i = 0; i < envc; i++)
		if (!memcmp(envp[i], "NUCLEUS_TRACE=", 14)) flags |= NU_F_TRACE;
		else if (!memcmp(envp[i], "XLAT_STORE=", 11)) store = envp[i] + 11;
		else if (!memcmp(envp[i], "XLAT_STORE_MB=", 14)) store_mb = nu_dec(envp[i] + 14);
		else if (!memcmp(envp[i], "XLAT_STORE_BOOT_S=", 18)) boot_s = (uint32_t)nu_dec(envp[i] + 18);
		else if (!memcmp(envp[i], "NUCLEUS_NOMIRROR=1", 18)) nomirror = 1;
		else if (!memcmp(envp[i], "PROBE_FD=", 9) && envp[i][9]) probe_fd = (int)nu_dec(envp[i] + 9);
	nu_probe_set_fd(probe_fd, preflight || (flags & NU_F_TRACE));
	int probing = nu_probe_on();

	/* 1. the host: page size, CPU (nu_check.h); refused before anything is mapped */
	struct nu_hostinfo hi;
	nu_auxv_read(auxv, &hi);
	/* NUCLEUS_FAKE_PAGESZ=N (tests/nu_check_test.py): pretend the kernel's pages are N bytes. It can only make the check
	 * refuse (a value of 4096 is ignored), never let a 16 KB kernel through */
	for (int i = 0; i < envc; i++)
		if (!memcmp(envp[i], "NUCLEUS_FAKE_PAGESZ=", 20) && nu_dec(envp[i] + 20) != 4096) hi.pagesz = nu_dec(envp[i] + 20);
	uint32_t min = nu_read_min_addr();
	if (probing) {
		struct { char f[6][65]; } un;
		memset(&un, 0, sizeof un);
		nu_sys(NU_SYS_uname, &un, 0, 0, 0, 0, 0);
		struct nu_pline l;
		nu_pl_begin(&l, 1, "start", "ok");
		nu_pl_dec(&l, "pagesz", hi.pagesz);
		nu_pl_hex(&l, "hwcap", hi.hwcap);
		nu_pl_hex(&l, "hwcap2", hi.hwcap2);
		nu_pl_dec(&l, "uid", hi.uid);
		nu_pl_str(&l, "release", un.f[2]);
		nu_pl_str(&l, "machine", un.f[4]);
		if (NuMinAddrErr) nu_pl_dec(&l, "min_addr_unreadable", (uint64_t)-NuMinAddrErr);
		else nu_pl_dec(&l, "min_addr", min);
		nu_pl_end(&l);
	}
	int hc = nu_host_check(&hi);
	if (hc) nu_fail(hc, 1, "host", hc == NU_CHECK_PAGESIZE ? "pagesz" : hc == NU_CHECK_NO_FP ? "hwcap" : 0,
	                hc == NU_CHECK_PAGESIZE ? hi.pagesz : hi.hwcap);
	if (probing) {
		struct nu_pline l;
		nu_pl_begin(&l, 1, "host", "ok");
		nu_pl_end(&l);
		nu_probe_maps();	/* 2. what is below 4 GB before the reservation */
	}
	if (store)
		nu_xlat_store_dir(store, store_mb, boot_s);

	/* 2. the reservation */
	struct nu_lowmem *m = &TheLowmem;
	if (!min) min = 0x10000u;	/* /proc not mounted: Linux's usual default; the mmap below checks it */
	m->lo = (min + NU_PAGE - 1) & ~(NU_PAGE - 1);
	int64_t r = nu_sys(NU_SYS_mmap, m->lo, NU_LOW_TOP - m->lo, NU_PROT_NONE,
	                   NU_MAP_PRIVATE | NU_MAP_ANONYMOUS | NU_MAP_NORESERVE | NU_MAP_FIXED_NOREPLACE, -1, 0);
	if (r != (int64_t)m->lo)
		nu_fail(NU_CHECK_RESERVE, 2, "reserve", "from", m->lo);	/* something is mapped there already: no way to run */
	/* the guest view: 4 GB at a 4 GB-aligned address (8 GB reserved, the aligned middle kept), and the user memfd */
	if (!nomirror) {
		int64_t v = nu_sys(NU_SYS_mmap, 0, 2 * NU_LOW_TOP, NU_PROT_NONE, NU_MAP_PRIVATE | NU_MAP_ANONYMOUS | NU_MAP_NORESERVE,
		                   -1, 0);
		int64_t fd = nu_sys(NU_SYS_memfd_create, "qembian-user", 1 /* MFD_CLOEXEC */, 0, 0, 0, 0);
		if (v < 0 && v > -4096) nu_fail(NU_CHECK_VIEW, 2, "view", "err", (uint64_t)-v);
		if (fd < 0) nu_fail(NU_CHECK_MEMFD, 3, "memfd", "err", (uint64_t)-fd);
		int64_t tr = nu_sys(NU_SYS_ftruncate, fd, NU_USER_TOP, 0, 0, 0, 0);
		if (tr < 0) nu_fail(NU_CHECK_MEMFD, 3, "memfd", "ftruncate", (uint64_t)-tr);
		m->mirror = ((uint64_t)v + NU_LOW_TOP - 1) & ~(NU_LOW_TOP - 1);
		m->ufd = (int)fd;
	}
	if (probing) {
		struct nu_pline l;
		nu_pl_begin(&l, 2, "reserve", "ok");
		nu_pl_hex(&l, "lo", m->lo);
		nu_pl_hex(&l, "view", m->mirror);
		nu_pl_end(&l);
		/* 3-6: the user memfd in both views, a thread, signals, generated code; the test ranges are in the user window,
		 * PROT_NONE again afterwards (the kernel's local window starts at 0x01000000 and is mapped on demand) */
		int pc = nu_probe_memfd((uint64_t)m, nu_map, nu_unmap, m->mirror, 0x3e000000u);
		if (!pc) pc = nu_probe_runtime(store, 0x3e100000u);
		if (pc) nu_fail(pc, 6, "probe", 0, 0);
	}

	/* 3. the image */
	uint64_t base;
	int skip;
	int fd = nu_find_image(argc, argv, &base, &skip);
	if (fd < 0) nu_fail(NU_CHECK_IMAGE, 7, "image", "err", (uint64_t)-fd);
	uint32_t ilo, ihi;
	m->alloc_lo = 0; m->alloc_hi = 0;
	uint32_t entry = nu_load(m, fd, base, &ilo, &ihi);
	nu_sys(NU_SYS_close, fd, 0, 0, 0, 0, 0);
	if (probing) {
		struct nu_pline l;
		nu_pl_begin(&l, 7, "image", "ok");
		nu_pl_hex(&l, "lo", ilo);
		nu_pl_hex(&l, "hi", ihi);
		nu_pl_hex(&l, "entry", entry);
		nu_pl_end(&l);
	}
	if (preflight) {
		struct nu_pline l;
		nu_pl_begin(&l, 7, "preflight", "ok");
		nu_pl_end(&l);
		for (;;) nu_sys(NU_SYS_exit_group, 0, 0, 0, 0, 0, 0);
	}
	/* "anywhere" = above the image, below the top page (as Linux's 32-bit layout: top-down under its stack) */
	m->alloc_lo = ihi;
	m->alloc_hi = 0xffff0000u;
	if (m->alloc_lo >= m->alloc_hi) nu_die("the image leaves no room above it, ends at", ihi);

	/* 4. stack, arguments, table */
	int64_t st = nu_map((uint64_t)m, 0, KStackSize, NU_PROT_READ | NU_PROT_WRITE, NU_MAP_PRIVATE | NU_MAP_ANONYMOUS, -1, 0);
	if (st < 0) nu_die("cannot allocate the initial stack", (uint64_t)-st);
	struct nu_table *t = &TheTable;
	t->magic = NU_TABLE_MAGIC;
	t->version = NU_TABLE_VERSION;
	t->size = sizeof *t;
	t->page_size = NU_PAGE;
	t->reserve_lo = m->lo;
	t->alloc_lo = m->alloc_lo;
	t->alloc_hi = m->alloc_hi;
	t->image_lo = ilo;
	t->image_hi = ihi;
	t->stack_lo = (uint32_t)st;
	t->stack_hi = (uint32_t)st + KStackSize;
	uint32_t n;
	/* argv[0] stays; --image PATH is dropped */
	char *av[64];
	int ac = 0;
	for (int i = 0; i < argc && ac < 64; i++)
		if (i == 0 || i > skip) av[ac++] = argv[i];
	t->argv = nu_copy_strings(m, av, ac, &n);
	t->argc = n;
	t->envp = nu_copy_strings(m, envp, envc, &n);
	t->flags = flags;
	t->ctx = (uint64_t)m;
	t->map = (uint64_t)&nu_map;
	t->unmap = (uint64_t)&nu_unmap;
	t->query = (uint64_t)&nu_query;
	t->probe = (uint64_t)&nu_probe;
	t->xlat_init = (uint64_t)&nu_xlat_init;
	t->xlat_thread = (uint64_t)&nu_xlat_thread;
	t->xlat_run = (uint64_t)&nu_xlat_run;
	t->xlat_signal = (uint64_t)&nu_xlat_signal;
	t->xlat_invalidate = (uint64_t)&nu_xlat_invalidate;
	t->xlat_stop = (uint64_t)&nu_xlat_stop;
	t->xlat_thread_free = (uint64_t)&nu_xlat_thread_free;
	t->xlat_stats = (uint64_t)&nu_xlat_stats;
	t->xlat_flush = (uint64_t)&nu_xlat_flush;
	t->protect = (uint64_t)&nu_protect;
	t->discard = (uint64_t)&nu_discard;
	t->guest_base = m->mirror;
	/* the table itself must be addressable by the image: a copy below 4 GB */
	int64_t tl = nu_map((uint64_t)m, 0, sizeof *t, NU_PROT_READ | NU_PROT_WRITE, NU_MAP_PRIVATE | NU_MAP_ANONYMOUS, -1, 0);
	if (tl < 0) nu_die("cannot allocate the table", (uint64_t)-tl);
	memcpy((void *)(uintptr_t)tl, t, sizeof *t);
	if (flags & NU_F_TRACE) {
		nu_puts("NUCLEUS: reserved from "); nu_putx(m->lo); nu_puts(", image "); nu_putx(ilo); nu_puts("-"); nu_putx(ihi);
		nu_puts(", entry "); nu_putx(entry); nu_puts(", table "); nu_putx((uint64_t)tl); nu_puts(", nucleus at ");
		nu_putx((uint64_t)&nu_main); nu_puts("\n");
	}
	nu_enter(entry, (uint64_t)tl, (uint64_t)st + KStackSize);
}

/* ---- self-relocation (called from _start before anything reads a pointer-valued global) ---- */
typedef struct { int64_t tag; uint64_t val; } nu_dyn;
typedef struct { uint64_t off, info; int64_t addend; } nu_rela;
enum { NU_DT_NULL = 0, NU_DT_RELA = 7, NU_DT_RELASZ = 8, NU_DT_RELR = 36, NU_DT_RELRSZ = 35, NU_R_AARCH64_RELATIVE = 1027 };

void nu_relocate(uint64_t base, const nu_dyn *dyn)
{
	uint64_t rela = 0, relasz = 0, relr = 0, relrsz = 0;
	for (; dyn->tag != NU_DT_NULL; dyn++) {
		if (dyn->tag == NU_DT_RELA) rela = dyn->val;
		else if (dyn->tag == NU_DT_RELASZ) relasz = dyn->val;
		else if (dyn->tag == NU_DT_RELR) relr = dyn->val;
		else if (dyn->tag == NU_DT_RELRSZ) relrsz = dyn->val;
	}
	for (const nu_rela *r = (const nu_rela *)(base + rela); relasz >= sizeof *r; r++, relasz -= sizeof *r) {
		if ((uint32_t)r->info != NU_R_AARCH64_RELATIVE)
			for (;;) nu_sys(NU_SYS_exit_group, 126, 0, 0, 0, 0, 0);	/* only relative relocations exist here */
		*(uint64_t *)(base + r->off) = base + (uint64_t)r->addend;
	}
	/* DT_RELR (packed relative relocations), for linkers that emit them */
	uint64_t *where = 0;
	for (const uint64_t *e = (const uint64_t *)(base + relr); relrsz >= 8; e++, relrsz -= 8) {
		if (!(*e & 1)) {
			where = (uint64_t *)(base + *e);
			*where++ += base;
		} else {
			uint64_t bits = *e >> 1;
			for (int i = 0; bits; i++, bits >>= 1)
				if (bits & 1) where[i] += base;
			where += 63;
		}
	}
}
