/* OpenGL ES 1.1 and 2.0: the forwarding runtime under the generated stubs (gles_stubs.c). Nothing about GL is
   decided here (docs/devices/nokia-n8-rm596/gles-host.md): the call goes to the host with the calling
   thread's id (its current context is the host EGL's to know); what a call needs from the caller's memory
   the host reads itself. */
#include "gles_int.h"

unsigned* khr_gl_call(int aOp, int aFn, int aWords)
	{
	if (!khr_host_on())			/* the channel to the host, opened on the first call */
		return 0;
	khr_lock();
	unsigned* p = khr_emit(aOp, 2 + aWords);
	if (!p)
		{
		khr_unlock();
		return 0;
		}
	p[0] = khr_thread_id();
	p[1] = (unsigned)aFn;
	return p + 2;
	}

const unsigned* khr_gl_sync(int aOutBytes)
	{
	return khr_flush(aOutBytes) == 0 ? khr_out() : 0;
	}

void khr_gl_done(void) { khr_unlock(); }

/* the calling thread's id without an exec call per GL/VG call (2026-11-28: ~260,000 RThread().Id() execs a second
   for re3's frames on the hosted Pixel). The key is the thread's user thread register (TPIDRURW: EUSER's per-thread
   local data on ARMv6K and later; on Belle and in our kernels set for every thread); the id is asked once per key and
   again at every eglMakeCurrent (khr_thread_refresh), so a register value reused by a new thread never carries an
   old thread's id into GL or VG work, which needs a current context first. Key 0 (not set): asked every time. */
#define KTidSlots 64
static struct { volatile unsigned key, tid; } sTid[KTidSlots];

#ifdef KHR_TEST_TPIDR
unsigned khr_test_tpidr(void);			/* tests/gles_arrays_test.c on the PC */
static unsigned tpidrurw(void) { return khr_test_tpidr(); }
#else
static unsigned tpidrurw(void)
	{
	unsigned v;
	__asm__ volatile("mrc p15, 0, %0, c13, c0, 2" : "=r"(v));
	return v;
	}
#endif

/* compare-and-swap of one word without a barrier: GCC's __sync builtins add the ARMv6 CP15 barrier
   (mcr p15, 0, r, c7, c10, 5), which the Pixel 3a's kernel refuses in user mode (SIGILL; its cp15_barrier
   emulation is off, 2026-11-28). One Symbian thread runs at a time on our kernels: ldrex/strex alone are enough */
static int cas(volatile unsigned* aP, unsigned aOld, unsigned aNew)
	{
#ifdef KHR_TEST_TPIDR
	return __sync_bool_compare_and_swap(aP, aOld, aNew);
#else
	unsigned cur, fail;
	__asm__ volatile(
		"1:	ldrex	%0, [%2]\n"
		"	mov	%1, #0\n"
		"	cmp	%0, %3\n"
		"	bne	2f\n"
		"	strex	%1, %4, [%2]\n"
		"	cmp	%1, #0\n"
		"	bne	1b\n"
		"2:\n"
		: "=&r"(cur), "=&r"(fail)
		: "r"(aP), "r"(aOld), "r"(aNew)
		: "cc", "memory");
	return cur == aOld;
#endif
	}

/* atomic add, the new value (the GL/VG lock's count, eglos.cpp); ldrex/strex without a barrier as cas() */
int khr_atomic_add(volatile int* aP, int aDelta)
	{
#ifdef KHR_TEST_TPIDR
	return __sync_add_and_fetch(aP, aDelta);
#else
	int v, fail;
	__asm__ volatile(
		"1:	ldrex	%0, [%2]\n"
		"	add	%0, %0, %3\n"
		"	strex	%1, %0, [%2]\n"
		"	cmp	%1, #0\n"
		"	bne	1b\n"
		: "=&r"(v), "=&r"(fail)
		: "r"(aP), "r"(aDelta)
		: "cc", "memory");
	return v;
#endif
	}

unsigned khr_thread_id(void)
	{
	unsigned k = tpidrurw();
	if (!k)
		return khr_thread_id_exec();
	unsigned h = (k >> 3) % KTidSlots;
	for (int i = 0; i < 8; ++i)
		{
		unsigned s = (h + i) % KTidSlots;
		unsigned key = sTid[s].key;
		if (key == k)
			{
			unsigned t = sTid[s].tid;
			return t ? t : khr_thread_id_exec();	/* being filled by its first call */
			}
		if (!key && cas(&sTid[s].key, 0u, k))
			{
			unsigned t = khr_thread_id_exec();
			sTid[s].tid = t;
			return t;
			}
		}
	return khr_thread_id_exec();				/* table crowded around this key */
	}

/* eglMakeCurrent: this thread's id asked again (its register value may have belonged to a thread now gone) */
void khr_thread_refresh(void)
	{
	unsigned k = tpidrurw();
	if (!k)
		return;
	unsigned h = (k >> 3) % KTidSlots;
	for (int i = 0; i < 8; ++i)
		{
		unsigned s = (h + i) % KTidSlots;
		if (sTid[s].key == k)
			{
			sTid[s].tid = khr_thread_id_exec();
			return;
			}
		}
	(void)khr_thread_id();
	}

void khr_gl_copy(unsigned* aTo, const void* aFrom, int aBytes)
	{
	const unsigned char* s = (const unsigned char*)aFrom;
	unsigned char* d = (unsigned char*)aTo;
	if (!(((unsigned)s) & 3))
		{
		const unsigned* sw = (const unsigned*)s;
		int i = 0;
		for (; i + 4 <= aBytes; i += 4)
			aTo[i / 4] = sw[i / 4];
		s += i; d += i; aBytes -= i;
		}
	for (int i = 0; i < aBytes; ++i)
		d[i] = s[i];
	for (int i = aBytes; i & 3; ++i)	/* the pad of the last word */
		d[i] = 0;
	}

/* strings stay valid for the process (glGetString's contract): one copy of each */
const char* khr_gl_string(const unsigned* aOut)
	{
	static char* sKept[32];
	static int sN;
	const char* ret = 0;
	if (aOut && aOut[0] != ~0u && aOut[0] < 4092)		/* the transport's bound (4096-byte reply) */
		{
		unsigned len = aOut[0];
		const char* s = (const char*)(aOut + 1);
		for (int i = 0; i < sN && !ret; ++i)
			{
			unsigned k = 0;
			while (k < len && sKept[i][k] == s[k]) ++k;
			if (k == len && !sKept[i][len])
				ret = sKept[i];
			}
		if (!ret && sN < 32 && (sKept[sN] = (char*)khr_alloc((int)len + 1)) != 0)
			{
			for (unsigned k = 0; k < len; ++k)
				sKept[sN][k] = s[k];
			sKept[sN][len] = 0;
			ret = sKept[sN++];
			}
		}
	khr_gl_done();
	return ret;
	}

/* map: the host says how many bytes, the guest gives that memory, the host fills it; unmap: the host
   uploads it and says which memory to free */
unsigned khr_gl_map(int aOp, int aFn, unsigned* aArgs, int aMap)
	{
	if (!aMap)
		{
		const unsigned* r = khr_gl_sync(8);
		unsigned ok = r ? r[0] : 0, va = r ? r[1] : 0;
		khr_gl_done();
		if (va)
			khr_big_free((void*)va);
		return ok;
		}
	unsigned target = aArgs[0], access = aArgs[1];
	const unsigned* r = khr_gl_sync(4);
	unsigned size = r ? r[0] : 0;
	khr_gl_done();
	if (!size)
		return 0;
	void* d = khr_big_alloc((int)size);
	if (!d)
		return 0;
	unsigned* p = khr_gl_call(aOp, aFn, 3);
	if (!p) { khr_big_free(d); return 0; }
	p[0] = target; p[1] = access; p[2] = (unsigned)d;
	r = khr_gl_sync(4);
	unsigned ok = r ? r[0] : 0;
	khr_gl_done();
	if (!ok) { khr_big_free(d); return 0; }
	return (unsigned)d;
	}

/* eglGetProcAddress (egl2.inl): the stub of that name for the API the host said */
struct KhrGlProc { const char* name; void (*fn)(void); int api; };
extern const struct KhrGlProc khr_gl_procs[];

void* khr_gl_proc(const char* aName, int aApi)
	{
	for (const struct KhrGlProc* p = khr_gl_procs; p->name; ++p)
		{
		const char* a = p->name;
		const char* b = aName;
		while (*a && *a == *b) ++a, ++b;
		if (!*a && !*b && p->api == aApi)
			return (void*)p->fn;
		}
	return 0;
	}
