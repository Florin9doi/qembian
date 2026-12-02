// The 32-bit phone program's start check (project android-app): `kn_efile --preflight` (hrt.c hrt_main) checks what a
// boot of the native ARM32 engine needs, before any of the kernel runs, and reports it as probe lines on PROBE_FD in
// the arm64 nucleus's format and names (src/hosted/nucleus/nu_probe.c, nu_check.h), so the app (Probe.kt, Checks.kt)
// reads both the same way:
//   PROBE 1 start ok pagesz=4096 machine=armv8l release=...   PROBE 1 host ok
//   PROBE 2 layout ok     the fixed regions of the memory layout are free (hosted_layout.h, mcodeseg.cpp,
//                         vectors_cpu.cpp): mapped with MAP_FIXED_NOREPLACE (emulated before 4.17, hrt_cpu.c), unmapped
//   PROBE 3 memfd ok      one memfd seen through two shared views (the memory model's aliasing)
//   PROBE 4 thread ok, futex ok, thread-signal ok
//   PROBE 5 jit-run ok    written code made executable and run (the exec trampolines, vectors_cpu.cpp)
//   PROBE 7 image ok      ROM_ARGS and every absolute path it names can be opened
//   PROBE 7 preflight ok  then exit 0
// A refusal: "PROBE n check fail code=NAME" and exit 100 + the index of NAME in Checks.kt REFUSALS / nu_check.h.
// Original work for qembian.
#include "hrt.h"

enum { R_PAGESIZE = 1, R_NO_PAGESZ = 2, R_RESERVE = 4, R_MEMFD = 6, R_IMAGE = 7, R_EXECMEM = 8, R_THREAD = 9,
       R_SIGNAL = 10, R_JIT = 11 };
enum { PROT_R = 1, PROT_W = 2, PROT_X = 4, MAP_SHARED_ = 1, MAP_PRIVATE_ = 2, MAP_ANON_ = 0x20, MAP_NORESERVE_ = 0x4000,
       MAP_FIXED_NOREPLACE_ = 0x100000, AT_PAGESZ_ = 6, SYS_ftruncate_ = 93, SYS_uname_ = 122, SIGUSR1_ = 10 };

static int Fd = -1;

static void line(int step, const char *check, const char *status, const char *kv)
{
	if (Fd < 0)
		return;
	char l[256];
	int n = hsnprintf(l, sizeof l, "PROBE %d %s %s%s%s\n", step, check, status, kv && *kv ? " " : "", kv ? kv : "");
	hsys(SYS_write, Fd, l, n > (int)sizeof l - 1 ? (int)sizeof l - 1 : n);
}

static int fail(int step, const char *check, int code, const char *name, const char *why)
{
	char kv[160];
	hsnprintf(kv, sizeof kv, "code=%s%s%s", name, why ? " " : "", why ? why : "");
	line(step, check, "fail", kv);
	hsys(SYS_exit_group, 100 + code);
	return 100 + code;
}

// a region of the layout: free (mapped exactly there with nothing replaced), then given back
static int region_free(uint32_t a, uint32_t n)
{
	void *m = hmmap((void *)a, n, 0, MAP_PRIVATE_ | MAP_ANON_ | MAP_NORESERVE_ | MAP_FIXED_NOREPLACE_, -1, 0);
	if ((uint32_t)m != a)
		return 0;
	hmunmap(m, n);
	return 1;
}

static volatile int ThreadRan, SigSeen;
static int thread_fn(void *arg)
{
	(void)arg;
	__atomic_store_n(&ThreadRan, 1, __ATOMIC_SEQ_CST);
	hpfutex_wake((volatile int *)&ThreadRan, 1);
	return 0;
}

static void on_usr1(int sig, hsiginfo *info, hucontext *uc)
{
	(void)sig; (void)info; (void)uc;
	SigSeen = 1;
}

static int path_opens(const char *p)
{
	int fd = hsys(SYS_open, p, 0 /* O_RDONLY */, 0);
	if (fd < 0)
		return 0;
	hsys(SYS_close, fd);
	return 1;
}

int hrt_preflight32(char **envp)
{
	const char *pfd = hgetenv("PROBE_FD");
	if (pfd && *pfd) {
		Fd = 0;
		for (const char *q = pfd; *q >= '0' && *q <= '9'; ++q)
			Fd = Fd * 10 + (*q - '0');
	}
	// 1. the host: page size from the aux vector (after envp), the kernel's name for the machine
	char **e = envp;
	while (*e)
		e++;
	uint32_t pagesz = 0;
	for (uint32_t *av = (uint32_t *)(e + 1); av[0]; av += 2)
		if (av[0] == AT_PAGESZ_)
			pagesz = av[1];
	struct { char s[6][65]; } un;
	memset(&un, 0, sizeof un);
	hsys(SYS_uname_, &un);
	char kv[200];
	hsnprintf(kv, sizeof kv, "pagesz=%u machine=%s release=%s", pagesz, un.s[4], un.s[2]);
	line(1, "start", "ok", kv);
	if (!pagesz)
		return fail(1, "host", R_NO_PAGESZ, "no-pagesz", NULL);
	if (pagesz != 4096)
		return fail(1, "host", R_PAGESIZE, "pagesize", NULL);
	line(1, "host", "ok", NULL);

	// 2. the fixed regions: the user window's middle, RAM code + DLL data, the exec trampolines, the ROM, the kernel
	// side below this program's own image [inferred: the ROM's and the user window's extents are generous guesses]
	static const uint32_t regions[][2] = {
		{ 0x30000000u, 0x40000000u },                                   // user window (lxwin32 first fit)
		{ 0x70000000u, 0x08000000u }, { 0x78000000u, 0x06000000u },     // KRamCodeBase, KDllDataBase (mcodeseg.cpp)
		{ 0x7ff00000u, 0x00100000u },                                   // KTrampolineBase (vectors_cpu.cpp)
		{ 0x80000000u, 0x10000000u },                                   // the ROM (0x80000000, 37 MB for the 808)
		{ 0xC0000000u, 0x10000000u },                                   // HOSTED_KSIDE_BASE .. HOSTED_IMAGE_BASE
	};
	for (unsigned i = 0; i < sizeof regions / sizeof regions[0]; i++)
		if (!region_free(regions[i][0], regions[i][1])) {
			hsnprintf(kv, sizeof kv, "at=%08x size=%08x", regions[i][0], regions[i][1]);
			return fail(2, "layout", R_RESERVE, "reserve", kv);
		}
	line(2, "layout", "ok", NULL);

	// 3. memfd, seen through two shared views
	int mfd = hmemfd("preflight");
	if (mfd < 0 || hsys(SYS_ftruncate_, mfd, 0x10000) != 0)
		return fail(3, "memfd", R_MEMFD, "memfd", NULL);
	volatile uint32_t *v1 = (volatile uint32_t *)hmmap(0, 0x10000, PROT_R | PROT_W, MAP_SHARED_, mfd, 0);
	volatile uint32_t *v2 = (volatile uint32_t *)hmmap(0, 0x10000, PROT_R | PROT_W, MAP_SHARED_, mfd, 0);
	if (HMAP_FAILED(v1) || HMAP_FAILED(v2) || v1 == v2)
		return fail(3, "memfd", R_MEMFD, "memfd", NULL);
	v1[100] = 0x808c0de;
	if (v2[100] != 0x808c0de)
		return fail(3, "memfd", R_MEMFD, "memfd", NULL);
	hmunmap((void *)v1, 0x10000);
	hmunmap((void *)v2, 0x10000);
	hsys(SYS_close, mfd);
	line(3, "memfd", "ok", NULL);

	// 4. a thread, a futex wake-up, a signal to a thread
	static uint8_t stack[16384] __attribute__((aligned(16)));
	volatile int ctid = 0;
	if (hthread(thread_fn, 0, stack, sizeof stack, &ctid) <= 0)
		return fail(4, "thread", R_THREAD, "thread", NULL);
	for (int i = 0; i < 200 && !__atomic_load_n(&ThreadRan, __ATOMIC_SEQ_CST); i++)
		hpfutex_wait_us((volatile int *)&ThreadRan, 0, 10000);
	if (!ThreadRan)
		return fail(4, "thread", R_THREAD, "thread", NULL);
	hthread_join(&ctid);
	line(4, "thread", "ok", NULL);
	volatile int fw = 0;
	int r = hpfutex_wait_us(&fw, 0, 1000);              // nobody wakes it: a timeout
	if (r != -110 /* ETIMEDOUT */ && r != -4 /* EINTR */)
		return fail(4, "futex", R_THREAD, "thread", NULL);
	line(4, "futex", "ok", NULL);
	if (hsigaction(SIGUSR1_, on_usr1, 0) != 0)
		return fail(4, "thread-signal", R_SIGNAL, "signal", NULL);
	hsigunblock(SIGUSR1_);
	hsys(SYS_tgkill, hgetpid(), hgettid(), SIGUSR1_);
	for (int i = 0; i < 100 && !SigSeen; i++)
		hsleep_us(1000);
	if (!SigSeen)
		return fail(4, "thread-signal", R_SIGNAL, "signal", NULL);
	line(4, "thread-signal", "ok", NULL);

	// 5. generated code: written, made executable, the instruction cache flushed, run ("mov r0, #42; bx lr")
	uint32_t *code = (uint32_t *)hmmap(0, 4096, PROT_R | PROT_W, MAP_PRIVATE_ | MAP_ANON_, -1, 0);
	if (HMAP_FAILED(code))
		return fail(5, "jit-run", R_EXECMEM, "execmem", NULL);
	code[0] = 0xe3a0002au;
	code[1] = 0xe12fff1eu;
	if (hsys(SYS_mprotect, code, 4096, PROT_R | PROT_X) != 0)
		return fail(5, "jit-run", R_EXECMEM, "execmem", NULL);
	hsys(SYS_ARM_cacheflush, code, code + 2, 0);
	if (((int (*)(void))code)() != 42)
		return fail(5, "jit-run", R_JIT, "jit", NULL);
	hmunmap(code, 4096);
	line(5, "jit-run", "ok", NULL);

	// 7. the firmware: the arguments file and every absolute path in it
	const char *args = hgetenv("ROM_ARGS");
	if (!args || !*args)
		return fail(7, "image", R_IMAGE, "image", "no-rom-args");
	int afd = hsys(SYS_open, args, 0, 0);
	if (afd < 0)
		return fail(7, "image", R_IMAGE, "image", "rom-args-unreadable");
	static char buf[8192];
	int n = hsys(SYS_read, afd, buf, sizeof buf - 1);
	hsys(SYS_close, afd);
	if (n <= 0)
		return fail(7, "image", R_IMAGE, "image", "rom-args-empty");
	buf[n] = 0;
	for (char *p = buf; *p; ) {
		while (*p == ' ' || *p == '\n' || *p == '\t' || *p == '=')
			p++;
		char *s = p;
		while (*p && *p != ' ' && *p != '\n' && *p != '\t')
			p++;
		char c = *p;
		*p = 0;
		char *path = s;
		for (char *q = s; *q; q++)              // KEY=/path: the value
			if (*q == '=') { path = q + 1; break; }
		if (path[0] == '/' && !path_opens(path)) {
			hsnprintf(kv, sizeof kv, "missing=%s", path);
			return fail(7, "image", R_IMAGE, "image", kv);
		}
		*p = c;
	}
	line(7, "image", "ok", NULL);
	line(7, "preflight", "ok", NULL);
	return 0;
}
