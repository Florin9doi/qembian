/* src/khr/gles_arrays.c (draws that do not wait) built for the PC against a recording transport: the commands
   it emits are checked word by word (tests/gles_arrays_test.py builds and runs this). The guest code keeps
   addresses as 32-bit words, so the test's client arrays live below 4 GB (MAP_32BIT). */
#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include "../src/khr/gles_int.h"

static unsigned sBuf[1 << 20], sLen, sTid = 7, sTpidr = 0x1000, sExecs;
static int sLast;                           /* word index of the last command */
unsigned khr_test_tpidr(void) { return sTpidr; }
unsigned khr_thread_id_exec(void) { ++sExecs; return sTid; }
int khr_host_on(void) { return 1; }
void khr_lock(void) {}
void khr_unlock(void) {}
unsigned* khr_emit(int aOp, int aArgs)
	{
	sLast = sLen;
	sBuf[sLen] = aOp;
	sBuf[sLen + 1] = aArgs + 2;
	sLen += aArgs + 2;
	return sBuf + sLast + 2;
	}
int khr_flush(int aOutBytes) { (void)aOutBytes; return 0; }
const unsigned* khr_out(void) { return sBuf; }
void* khr_alloc(int aBytes) { (void)aBytes; return 0; }
void* khr_big_alloc(int aBytes) { (void)aBytes; return 0; }
void khr_big_free(void* aP) { (void)aP; }
const struct KhrGlProc { const char* name; void (*fn)(void); int api; } khr_gl_procs[] = { { 0, 0, 0 } };

#define FLOAT 0x1406
#define UBYTE 0x1401
#define USHORT 0x1403
static const unsigned* last(void) { return sBuf + sLast; }

int main(void)
	{
	unsigned char* mem = mmap(NULL, 1 << 21, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
	assert(mem != MAP_FAILED);
	for (int i = 0; i < (1 << 20); i++)
		mem[i] = (unsigned char)(i * 7);
	unsigned base = (unsigned)(unsigned long)mem + 64;

	/* no eglMakeCurrent seen on this thread: unknown state, the draw waits as before */
	assert(!khr_arr_glDrawArrays(4, 0, 3));

	khr_arr_current(0x1000);
	/* re3's layout: position float4, colour ubyte4, uv float2 interleaved (stride 28), client side */
	khr_arr_glBindBuffer(0x8892, 0);
	khr_arr_glVertexAttribPointer(0, 4, FLOAT, 0, 28, (void*)(unsigned long)base);
	khr_arr_glVertexAttribPointer(2, 4, UBYTE, 1, 28, (void*)(unsigned long)(base + 16));
	khr_arr_glVertexAttribPointer(5, 2, FLOAT, 0, 28, (void*)(unsigned long)(base + 20));
	khr_arr_glEnableVertexAttribArray(0);
	khr_arr_glEnableVertexAttribArray(2);
	khr_arr_glEnableVertexAttribArray(5);
	khr_arr_glEnableVertexAttribArray(9);           /* enabled but never pointed: an error the host must see */
	assert(!khr_arr_glDrawArrays(4, 0, 4));
	khr_arr_glDisableVertexAttribArray(9);

	/* interleaved: one merged copy rows 0..3: [base, base + 3 * 28 + 28) (uv's end is the last byte) */
	assert(khr_arr_glDrawArrays(4, 0, 4));
	const unsigned* c = last();
	assert(c[0] == SYGL_GL2);
	assert(c[2] == sTid);
	assert(c[3] == (GL2_FN_glDrawArrays | SYGL_GL_ARRAYS | 3u << 16));
	assert(c[4] == 4 && c[5] == 0 && c[6] == 4);
	assert(c[7] == 1);                              /* k */
	assert(c[8] == base && c[9] == 3 * 28 + 28);
	assert(!memcmp(c + 10, mem + 64, 112));
	assert(c[1] == 4 + 3 + 1 + 2 + 112 / 4);        /* op, words, thread, fn, 3 args, k, va, bytes, data */

	/* first > 0: the copy starts at the first row */
	assert(khr_arr_glDrawArrays(4, 10, 2));
	c = last();
	assert(c[8] == base + 280 && c[9] == 28 + 28);

	/* client indices (ushort 5, 2, 9): the indices first, then the rows 2..9 */
	unsigned short* idx = (unsigned short*)(mem + 4096);
	idx[0] = 5; idx[1] = 2; idx[2] = 9;
	assert(khr_arr_glDrawElements(4, 3, USHORT, idx));
	c = last();
	assert(c[3] == (GL2_FN_glDrawElements | SYGL_GL_ARRAYS | 4u << 16));
	assert(c[8] == 2);                              /* k: indices + one merged array copy */
	unsigned at = 9, sawIdx = 0, sawRows = 0;
	for (int i = 0; i < 2; i++)
		{
		unsigned va = c[at], n = c[at + 1];
		if (va == (unsigned)(unsigned long)idx && n == 6)
			sawIdx = 1;
		if (va == base + 2 * 28 && n == 7 * 28 + 28)
			sawRows = 1;
		at += 2 + (n + 3) / 4;
		}
	assert(sawIdx && sawRows);
	assert(c[1] == at);

	/* an element buffer with client arrays: the guest cannot know the rows: waits */
	khr_arr_glBindBuffer(0x8893, 3);
	assert(!khr_arr_glDrawElements(4, 3, USHORT, 0));
	/* ... unless every array is in a buffer: sent with nothing carried */
	khr_arr_glBindBuffer(0x8892, 8);
	khr_arr_glVertexAttribPointer(0, 4, FLOAT, 0, 28, 0);
	khr_arr_glVertexAttribPointer(2, 4, UBYTE, 1, 28, (void*)16);
	khr_arr_glVertexAttribPointer(5, 2, FLOAT, 0, 28, (void*)20);
	assert(khr_arr_glDrawElements(4, 3, USHORT, 0));
	c = last();
	assert(c[8] == 0 && c[1] == 2 + 2 + 4 + 1);
	assert(khr_arr_glDrawArrays(4, 0, 100));        /* buffers only: no copies */
	assert(last()[7] == 0);

	/* deleting the bound buffers forgets the bindings; an attribute set after that is client side again */
	GLuint del[2] = { 8, 3 };
	khr_arr_glDeleteBuffers(2, del);
	khr_arr_glVertexAttribPointer(0, 4, FLOAT, 0, 28, (void*)(unsigned long)base);
	khr_arr_glDisableVertexAttribArray(2);
	khr_arr_glDisableVertexAttribArray(5);
	assert(khr_arr_glDrawArrays(4, 0, 1));
	c = last();
	assert(c[7] == 1 && c[8] == base && c[9] == 16);

	/* too large to carry: waits */
	assert(!khr_arr_glDrawArrays(4, 0, 600 * 1024 / 28));
	/* an unknown type: waits */
	khr_arr_glVertexAttribPointer(0, 4, 0x9999, 0, 0, (void*)(unsigned long)base);
	assert(!khr_arr_glDrawArrays(4, 0, 1));

	/* contexts: state is per context; another context starts empty; going back finds the old state */
	khr_arr_glVertexAttribPointer(0, 3, FLOAT, 0, 0, (void*)(unsigned long)base);
	khr_arr_current(0x2000);
	assert(khr_arr_glDrawArrays(4, 0, 2) && last()[7] == 0);   /* nothing enabled there */
	khr_arr_current(0x1000);
	assert(khr_arr_glDrawArrays(4, 0, 2) && last()[7] == 1 && last()[9] == 24);
	khr_arr_forget(0x1000);
	assert(!khr_arr_glDrawArrays(4, 0, 2));        /* destroyed: unknown, waits */
	/* another thread with no context of its own: waits */
	khr_arr_current(0x2000);
	sTid = 9; sTpidr = 0x1800;
	assert(!khr_arr_glDrawArrays(4, 0, 2));
	/* OpenGL ES 1.1: fixed-function arrays in the host's slots; texture coordinates of client unit 1 */
	sTid = 11; sTpidr = 0x2000;
	khr_arr_current(0x3000);
	khr_arr1_glVertexPointer(3, FLOAT, 0, (void*)(unsigned long)base);
	khr_arr1_glNormalPointer(0x1402, 0, (void*)(unsigned long)(base + 0x1000));     /* GL_SHORT x 3 */
	khr_arr1_glClientActiveTexture(0x84C1);
	khr_arr1_glTexCoordPointer(2, FLOAT, 0, (void*)(unsigned long)(base + 0x2000));
	khr_arr1_glEnableClientState(0x8074);
	khr_arr1_glEnableClientState(0x8075);
	khr_arr1_glEnableClientState(0x8078);          /* unit 1's coordinates */
	assert(khr_arr1_glDrawArrays(4, 1, 3));
	c = last();
	assert(c[0] == SYGL_GL1);
	assert(c[3] == (GL1_FN_glDrawArrays | SYGL_GL_ARRAYS | 3u << 16));
	assert(c[7] == 3);                              /* vertex, normal, unit 1 texcoord: apart, not merged */
	at = 8;
	unsigned seen = 0;
	for (int i = 0; i < 3; i++)
		{
		unsigned va = c[at], n = c[at + 1];
		if (va == base + 12 && n == 2 * 12 + 12) seen |= 1;                /* rows 1..3 of float3 */
		if (va == base + 0x1000 + 6 && n == 2 * 6 + 6) seen |= 2;          /* short3 normals */
		if (va == base + 0x2000 + 8 && n == 2 * 8 + 8) seen |= 4;          /* float2 texcoords */
		at += 2 + (n + 3) / 4;
		}
	assert(seen == 7);
	/* unit 0's texture coordinate array was never enabled: switching back and disabling touches unit 0 only */
	khr_arr1_glClientActiveTexture(0x84C0);
	khr_arr1_glDisableClientState(0x8078);
	assert(khr_arr1_glDrawArrays(4, 1, 3) && last()[7] == 3);
	khr_arr1_glClientActiveTexture(0x84C1);
	khr_arr1_glDisableClientState(0x8078);
	khr_arr1_glDisableClientState(0x8075);
	assert(khr_arr1_glDrawArrays(4, 1, 3) && last()[7] == 1);
	/* ES 1.1 elements with client indices (ubyte) */
	unsigned char* bidx = mem + 8192;
	bidx[0] = 4; bidx[1] = 0;
	assert(khr_arr1_glDrawElements(4, 2, UBYTE, bidx));
	c = last();
	assert(c[3] == (GL1_FN_glDrawElements | SYGL_GL_ARRAYS | 4u << 16) && c[8] == 2);
	/* P7: locations kept per (context, program, name), dropped at a relink or delete of that program */
	sTid = 21; sTpidr = 0x3000;
	khr_arr_current(0x5000);
	int v = -9;
	assert(!khr_q_loc_get(0, 3, "uMVP", &v));
	khr_q_loc_put(0, 3, "uMVP", 4);
	khr_q_loc_put(1, 3, "aPos", 0);
	khr_q_loc_put(0, 3, "uMissing", -1);           /* not found / an error: never kept */
	assert(khr_q_loc_get(0, 3, "uMVP", &v) && v == 4);
	assert(khr_q_loc_get(1, 3, "aPos", &v) && v == 0);
	assert(!khr_q_loc_get(1, 3, "uMVP", &v));      /* uniform and attribute are separate */
	assert(!khr_q_loc_get(0, 3, "uMV", &v));       /* a prefix is another name */
	assert(!khr_q_loc_get(0, 4, "uMVP", &v));      /* another program */
	assert(!khr_q_loc_get(0, 3, "uMissing", &v));
	khr_arr_current(0x6000);
	assert(!khr_q_loc_get(0, 3, "uMVP", &v));      /* another context */
	khr_arr_current(0x5000);
	khr_q_program_changed(3);                      /* glLinkProgram(3) */
	assert(!khr_q_loc_get(0, 3, "uMVP", &v) && !khr_q_loc_get(1, 3, "aPos", &v));
	khr_q_loc_put(0, 3, "uMVP", 7);
	assert(khr_q_loc_get(0, 3, "uMVP", &v) && v == 7);
	khr_arr_forget(0x5000);                        /* eglDestroyContext */
	khr_arr_current(0x5000);
	assert(!khr_q_loc_get(0, 3, "uMVP", &v));
	char longName[80];
	memset(longName, 'x', 79);
	longName[79] = 0;
	khr_q_loc_put(0, 3, longName, 1);              /* too long to keep: always asked */
	assert(!khr_q_loc_get(0, 3, longName, &v));
	for (int i = 0; i < 600; i++)                  /* more names than entries: replaced, never wrong */
		{
		char n[8] = { 'u', (char)('a' + i % 26), (char)('a' + i / 26 % 26), 0 };
		khr_q_loc_put(0, 9, n, i);
		}
	assert(!khr_q_loc_get(0, 9, "uaa", &v) || v == 0 || v == 26 * 26);
	/* the thread id cache (gles.c): one exec call per thread register value, again at eglMakeCurrent */
	sTpidr = 0x7000; sTid = 31; sExecs = 0;
	assert(khr_thread_id() == 31 && khr_thread_id() == 31 && sExecs == 1);
	sTpidr = 0x7010; sTid = 32;
	assert(khr_thread_id() == 32 && sExecs == 2);
	sTpidr = 0x7000;
	assert(khr_thread_id() == 31 && sExecs == 2);    /* cached */
	sTid = 33;                                     /* a new thread got 0x7000's register value: */
	khr_thread_refresh();                          /* its eglMakeCurrent asks again */
	assert(khr_thread_id() == 33 && sExecs == 3);
	sTpidr = 0; sTid = 34;                         /* no register value: asked every time */
	assert(khr_thread_id() == 34 && khr_thread_id() == 34 && sExecs == 5);
	for (unsigned i = 0; i < 200; i++)             /* more threads than slots: still right, just asked */
		{
		sTpidr = 0x10000 + i * 8; sTid = 1000 + i;
		assert(khr_thread_id() == 1000 + i);
		}
	/* the GL/VG lock's counter (eglos.cpp benaphore): new values */
	volatile int cnt = 0;
	assert(khr_atomic_add(&cnt, 1) == 1 && khr_atomic_add(&cnt, 1) == 2 && khr_atomic_add(&cnt, -1) == 1);
	assert(khr_atomic_add(&cnt, -1) == 0 && cnt == 0);
	puts("gles_arrays_test: ok");
	return 0;
	}
