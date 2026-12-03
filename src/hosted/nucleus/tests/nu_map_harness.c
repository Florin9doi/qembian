/* nu_map_harness.c: the nucleus's two-view memory calls under failing system calls (review 2026-12-02; tests/
 * nucleus_map_test.py). nucleus.c and nu_xlat.c are included with every nu_sys() routed through hook(), which fails the
 * one call a case names. A freestanding static arm64 program run under qemu-aarch64. The checks read memory through the
 * kernel (write() from it into a pipe: -EFAULT = not readable; read() into it: -EFAULT = not writable), so a wrong
 * protection is an answer, not a crash. Prints "case NAME ok|FAIL ..." lines and "failures N". Original work for qembian */
#define NU_SYS_HOOK hook
#include "../nucleus.c"
#include "../nu_xlat.c"

static int64_t FailNr = -1, FailAddr = -1, FailRet, ShortWrites;
static int Fails;
static int64_t hook(int64_t n, int64_t a, int64_t b, int64_t c, int64_t d, int64_t e, int64_t f)
{
	if (n == FailNr && (FailAddr < 0 || a == FailAddr)) {
		FailNr = -1;
		return FailRet;
	}
	if (n == NU_SYS_pwrite64 && ShortWrites && c > 1)
		c = c / 2;	/* pwrite64 writes half each time: the caller must loop */
	return nu_sys6(n, a, b, c, d, e, f);
}

static void say(const char *s) { nu_sys6(NU_SYS_write, 1, (int64_t)s, (int64_t)nu_strlen(s), 0, 0, 0); }
static void sayx(uint64_t v)
{
	char b[19]; int i = 18; b[i] = 0;
	do { b[--i] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v && i > 2);
	say(b + i);
}

static int Pipe[2];
static int readable(uint64_t a) { int64_t r = nu_sys6(NU_SYS_write, Pipe[1], (int64_t)a, 1, 0, 0, 0); char c; if (r == 1) nu_sys6(NU_SYS_read, Pipe[0], (int64_t)&c, 1, 0, 0, 0); return r == 1; }
static int writable(uint64_t a)
{
	char c = 0;
	nu_sys6(NU_SYS_write, Pipe[1], (int64_t)&c, 1, 0, 0, 0);
	int64_t r = nu_sys6(NU_SYS_read, Pipe[0], (int64_t)a, 1, 0, 0, 0);
	if (r != 1)
		nu_sys6(NU_SYS_read, Pipe[0], (int64_t)&c, 1, 0, 0, 0);
	return r == 1;
}

static void check(const char *name, int ok, uint64_t v)
{
	say("case "); say(name); say(ok ? " ok\n" : " FAIL ");
	if (!ok) { sayx(v); say("\n"); Fails++; }
}

#define LO 0x10000000ull
#define MIRROR 0x2000000000ull
static struct nu_lowmem M;
static uint32_t QueryRights = XG_PAGE_READ | XG_PAGE_WRITE;
static uint32_t query(uint32_t a) { (void)a; return QueryRights; }

static int64_t file_with(const char *name, uint8_t v, uint64_t size)
{
	int64_t fd = nu_sys6(NU_SYS_memfd_create, (int64_t)name, 0, 0, 0, 0, 0);
	nu_sys6(NU_SYS_ftruncate, fd, (int64_t)size, 0, 0, 0, 0);
	static uint8_t buf[4096];
	for (uint32_t i = 0; i < sizeof buf; i++)
		buf[i] = (uint8_t)(v + i);
	for (uint64_t o = 0; o < size; o += sizeof buf)
		nu_sys6(NU_SYS_pwrite64, fd, (int64_t)buf, sizeof buf, (int64_t)o, 0, 0);
	return fd;
}

static int both_none(uint64_t a) { return !readable(a) && !readable(MIRROR + a); }

void harness_main(void)
{
	nu_sys6(59 /* pipe2 */, (int64_t)Pipe, 0, 0, 0, 0, 0);
	M.lo = (uint32_t)LO;
	M.alloc_lo = (uint32_t)LO;
	M.alloc_hi = 0x20000000u;
	M.mirror = MIRROR;
	M.ufd = (int)nu_sys6(NU_SYS_memfd_create, (int64_t)"nu-user", 0, 0, 0, 0, 0);
	nu_sys6(NU_SYS_ftruncate, M.ufd, 0x100000000ll, 0, 0, 0, 0);
	nu_sys6(NU_SYS_mmap, (int64_t)MIRROR, 0x100000000ll, 0, NU_MAP_PRIVATE | NU_MAP_ANONYMOUS | NU_MAP_NORESERVE | NU_MAP_FIXED, -1, 0);
	uint64_t ctx = (uint64_t)&M, rw = NU_PROT_READ | NU_PROT_WRITE;
	uint64_t A = LO + 0x100000;

	/* a plain anonymous map: both views */
	int64_t r = nu_map(ctx, A, 0x3000, rw, NU_MAP_PRIVATE | NU_MAP_ANONYMOUS | NU_MAP_FIXED, -1, 0);
	*(volatile uint32_t *)A = 0x1234;
	check("map_both_views", r == (int64_t)A && *(volatile uint32_t *)(MIRROR + A) == 0x1234, (uint64_t)r);

	/* the mirror's mmap fails: an error, both views without access (was: success, the mirror still the old mapping) */
	FailNr = NU_SYS_mmap; FailAddr = (int64_t)(MIRROR + A); FailRet = NU_ENOMEM;
	r = nu_map(ctx, A, 0x3000, rw, NU_MAP_PRIVATE | NU_MAP_ANONYMOUS | NU_MAP_FIXED, -1, 0);
	check("regression_map_mirror_failure_is_an_error", r == NU_ENOMEM && both_none(A) && both_none(A + 0x2000), (uint64_t)r);

	/* a shared file whose mirror fails: the same */
	int64_t sf = file_with("shared", 7, 0x2000);
	FailNr = NU_SYS_mmap; FailAddr = (int64_t)(MIRROR + A); FailRet = NU_ENOMEM;
	r = nu_map(ctx, A, 0x2000, rw, NU_MAP_SHARED | NU_MAP_FIXED, sf, 0);
	check("regression_shared_map_mirror_failure_is_an_error", r == NU_ENOMEM && both_none(A), (uint64_t)r);

	/* a private file map whose read fails: an error, not zeros (was: a read error taken for the end of the file) */
	int64_t pf = file_with("private", 3, 0x2000);
	nu_map(ctx, A, 0x2000, rw, NU_MAP_PRIVATE | NU_MAP_ANONYMOUS | NU_MAP_FIXED, -1, 0);
	*(volatile uint32_t *)A = 0x5555;
	FailNr = NU_SYS_pread64; FailAddr = -1; FailRet = NU_EIO;
	r = nu_map(ctx, A, 0x2000, NU_PROT_READ, NU_MAP_PRIVATE | NU_MAP_FIXED, pf, 0);
	check("regression_file_read_error_is_an_error", r == NU_EIO, (uint64_t)r);

	/* short writes into the memfd: every byte still arrives (was: one pwrite64, its count ignored) */
	ShortWrites = 1;
	r = nu_map(ctx, A, 0x2000, NU_PROT_READ, NU_MAP_PRIVATE | NU_MAP_FIXED, pf, 0);
	ShortWrites = 0;
	int same = r == (int64_t)A;
	for (uint32_t i = 0; same && i < 0x2000; i++)
		same = ((volatile uint8_t *)A)[i] == (uint8_t)(3 + (i & 0xfff)) &&
		       ((volatile uint8_t *)(MIRROR + A))[i] == (uint8_t)(3 + (i & 0xfff));
	check("regression_short_writes_complete", same, (uint64_t)r);

	/* unmap: both views lose access */
	r = nu_unmap(ctx, A, 0x2000);
	check("unmap_both_views", r == 0 && both_none(A), (uint64_t)r);

	/* the translator's protect: the mirror of the second page fails; every page goes back to writable in both views
	 * (was: page 1 read-only, page 2 read-only in the low view only) */
	nu_map(ctx, A, 0x3000, rw, NU_MAP_PRIVATE | NU_MAP_ANONYMOUS | NU_MAP_FIXED, -1, 0);
	struct nu_xlat x;
	memset(&x, 0, sizeof x);
	x.mem_ctx = ctx;
	x.query = query;
	FailNr = NU_SYS_mprotect; FailAddr = (int64_t)(MIRROR + A + 0x1000); FailRet = NU_ENOMEM;
	int32_t pr = h_protect(&x, (uint32_t)A, 0x3000, 0);
	int all_w = 1;
	for (uint64_t p = A; p < A + 0x2000; p += 0x1000)
		all_w = all_w && writable(p) && writable(MIRROR + p);
	check("regression_protect_all_or_nothing", pr == NU_ENOMEM && all_w, (uint64_t)pr);

	/* and a restore whose mirror fails: every page back to read-only */
	pr = h_protect(&x, (uint32_t)A, 0x3000, 0);
	FailNr = NU_SYS_mprotect; FailAddr = (int64_t)(MIRROR + A + 0x1000); FailRet = NU_ENOMEM;
	pr = h_protect(&x, (uint32_t)A, 0x3000, 1);
	int all_ro = 1;
	for (uint64_t p = A; p < A + 0x2000; p += 0x1000)
		all_ro = all_ro && readable(p) && !writable(p) && !writable(MIRROR + p);
	check("regression_restore_all_or_nothing", pr == NU_ENOMEM && all_ro, (uint64_t)pr);

	/* a kernel-side discard (above the user window) on a Linux without madvise (the test VM's: -ENOSYS): the pages read
	 * zeros afterwards (was: the error, and the kernel stopped at its first decommit; before that, never zeroed) */
	uint64_t K = 0xD0000000ull;
	r = nu_map(ctx, K, 0x2000, rw, NU_MAP_PRIVATE | NU_MAP_ANONYMOUS | NU_MAP_FIXED, -1, 0);
	*(volatile uint32_t *)K = 0x7777;
	*(volatile uint32_t *)(K + 0x1000) = 0x7777;
	FailNr = NU_SYS_madvise; FailAddr = (int64_t)K; FailRet = NU_ENOSYS;
	int64_t dr = nu_discard(ctx, K, 0x2000);
	int64_t pr2 = nu_sys6(NU_SYS_mprotect, (int64_t)K, 0x2000, (int64_t)rw, 0, 0, 0);
	check("regression_kernel_discard_without_madvise_zeroes", r == (int64_t)K && dr == 0 && pr2 == 0 &&
	      *(volatile uint32_t *)K == 0 && *(volatile uint32_t *)(K + 0x1000) == 0, (uint64_t)dr);
	/* any other madvise error stays an error */
	FailNr = NU_SYS_madvise; FailAddr = (int64_t)K; FailRet = NU_EINVAL;
	dr = nu_discard(ctx, K, 0x2000);
	check("kernel_discard_error_reported", dr == NU_EINVAL, (uint64_t)dr);

	/* the unit cache's handle budget from RLIMIT_NOFILE (2026-12-02: 64 handles thrashed over the 808's ~1200 unit files
	 * under the kernel's lock). The Pixel's limits: soft 1024, hard 524288 */
	uint64_t ns = 0;
	uint32_t b1 = nu_unit_open_budget(1024, 524288, &ns);
	check("regression_unit_handles_budget_from_hard_limit", b1 == 16384 && ns == 65536, b1);
	uint32_t b2 = nu_unit_open_budget(1024, 1024, &ns);
	check("unit_handles_default_when_limit_low", b2 == 0 && ns == 1024, b2);
	uint32_t b3 = nu_unit_open_budget(1024, 4096, &ns);
	check("unit_handles_leave_headroom", b3 == 2048 && ns == 4096, b3);
	uint32_t b4 = nu_unit_open_budget(100000, 1000000, &ns);
	check("unit_handles_soft_limit_never_lowered", b4 == 16384 && ns == 100000, (uint64_t)ns);
	struct { uint64_t cur, max; } l0, l1;
	nu_sys6(NU_SYS_prlimit64, 0, 7, 0, (int64_t)&l0, 0, 0);
	uint32_t b5 = nu_unit_open_max();
	nu_sys6(NU_SYS_prlimit64, 0, 7, 0, (int64_t)&l1, 0, 0);
	check("unit_handles_raise_soft_limit", l1.cur >= l0.cur && l1.max == l0.max &&
	      (b5 == 0 || b5 + NU_FD_HEADROOM <= l1.cur), b5);

	say("failures "); sayx((uint64_t)Fails); say("\n");
	nu_sys6(NU_SYS_exit_group, Fails != 0, 0, 0, 0, 0, 0);
	for (;;) ;
}
