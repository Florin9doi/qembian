/* OpenGL ES 2.0 draws that do not wait (docs/hosted-eka2/gl-speedup-plan.md P5, owner's choice 2026-11-28: the
   tracking lives in the guest library). A draw reads the app's client vertex arrays (and client indices) during
   the call, so it used to be sent at once and waited for the host. Here each context's array state is kept from
   the calls that set it (the generated stubs call the khr_arr_* hooks), and a draw copies exactly the ranges the
   host reads (syborg_gles.h gles_draw_arrays: start = ptr + lo * stride, bytes = (hi - lo) * stride + element)
   into its command: fn | SYGL_GL_ARRAYS | nargs << 16, the arguments, k, then k x {va, bytes, data}. The host
   serves the call's reads from them. Cases the guest cannot size (indices in a buffer with client arrays, an
   unknown type, very large ranges) still wait. Errors stay the host's (glGetError). Plain C. */
#include "gles_int.h"

#define GL_ARRAY_BUFFER 0x8892
#define GL_ELEMENT_ARRAY_BUFFER 0x8893
#define GL_UNSIGNED_BYTE 0x1401
#define GL_UNSIGNED_SHORT 0x1403
#define GL_UNSIGNED_INT 0x1405
#define KMaxAttribs 16
#define KMaxCtx 8
#define KMaxThreads 16
#define KMaxInlineBytes (512 * 1024)

struct KhrArray {
	unsigned char enabled, buffered, size, norm;
	unsigned type, stride, ptr;
};
struct KhrArrState {
	unsigned ctx;			/* the EGLContext (0: free slot) */
	unsigned arrayBuf, elementBuf;
	unsigned clientUnit;		/* ES 1.1: glClientActiveTexture - GL_TEXTURE0 */
	struct KhrArray a[KMaxAttribs];
};
static struct KhrArrState sCtx[KMaxCtx];
static struct { unsigned tid, ctx; } sCur[KMaxThreads];

static struct KhrArrState* state_of(unsigned ctx, int create)
	{
	struct KhrArrState* fr = 0;
	for (int i = 0; i < KMaxCtx; ++i)
		{
		if (sCtx[i].ctx == ctx)
			return &sCtx[i];
		if (!sCtx[i].ctx && !fr)
			fr = &sCtx[i];
		}
	if (!create || !fr)
		return 0;
	for (unsigned* w = (unsigned*)fr; w < (unsigned*)(fr + 1); ++w)
		*w = 0;
	fr->ctx = ctx;
	return fr;
	}

/* this thread's current context's state, or 0 (unknown: draws wait as before) */
static struct KhrArrState* cur(void)
	{
	unsigned tid = khr_thread_id();
	for (int i = 0; i < KMaxThreads; ++i)
		if (sCur[i].tid == tid)
			return sCur[i].ctx ? state_of(sCur[i].ctx, 0) : 0;
	return 0;
	}

/* this thread's current context as eglMakeCurrent last set it (0: none or unknown) */
unsigned khr_arr_ctx(void)
	{
	unsigned tid = khr_thread_id();
	for (int i = 0; i < KMaxThreads; ++i)
		if (sCur[i].tid == tid)
			return sCur[i].ctx;
	return 0;
	}

/* eglMakeCurrent succeeded on this thread (ctx 0: none) */
void khr_arr_current(unsigned ctx)
	{
	unsigned tid = khr_thread_id();
	int slot = -1;
	for (int i = 0; i < KMaxThreads; ++i)
		{
		if (sCur[i].tid == tid)
			{
			slot = i;
			break;
			}
		if (slot < 0 && !sCur[i].tid)
			slot = i;
		}
	if (slot < 0)
		return;		/* too many threads: this one's draws wait */
	sCur[slot].tid = tid;
	sCur[slot].ctx = ctx && state_of(ctx, 1) ? ctx : 0;
	}

/* eglDestroyContext */
void khr_arr_forget(unsigned ctx)
	{
	khr_q_forget_ctx(ctx);
	struct KhrArrState* s = state_of(ctx, 0);
	if (s)
		s->ctx = 0;
	for (int i = 0; i < KMaxThreads; ++i)
		if (sCur[i].ctx == ctx)
			sCur[i].ctx = 0;
	}

void khr_arr_glBindBuffer(GLenum target, GLuint buffer)
	{
	struct KhrArrState* s = cur();
	if (!s)
		return;
	if (target == GL_ARRAY_BUFFER)
		s->arrayBuf = buffer;
	else if (target == GL_ELEMENT_ARRAY_BUFFER)
		s->elementBuf = buffer;
	}

void khr_arr_glDeleteBuffers(GLsizei n, const GLuint* buffers)
	{
	struct KhrArrState* s = cur();
	if (!s || !buffers || n < 0)
		return;
	for (int i = 0; i < n; ++i)
		{
		if (buffers[i] && buffers[i] == s->arrayBuf)
			s->arrayBuf = 0;
		if (buffers[i] && buffers[i] == s->elementBuf)
			s->elementBuf = 0;
		}
	}

void khr_arr_glVertexAttribPointer(GLuint indx, GLint size, GLenum type, GLboolean normalized, GLsizei stride,
                                   const void* ptr)
	{
	struct KhrArrState* s = cur();
	if (!s || indx >= KMaxAttribs)
		return;
	struct KhrArray* r = &s->a[indx];
	r->size = (unsigned char)size;
	r->type = type;
	r->norm = normalized;
	r->stride = (unsigned)stride;
	r->ptr = (unsigned)ptr;
	r->buffered = s->arrayBuf != 0;
	}

void khr_arr_glEnableVertexAttribArray(GLuint index)
	{
	struct KhrArrState* s = cur();
	if (s && index < KMaxAttribs)
		s->a[index].enabled = 1;
	}

void khr_arr_glDisableVertexAttribArray(GLuint index)
	{
	struct KhrArrState* s = cur();
	if (s && index < KMaxAttribs)
		s->a[index].enabled = 0;
	}

/* the bytes of one element of a type, 0 if unknown (the host's gl1_type_size) */
static unsigned type_size(unsigned type)
	{
	switch (type)
		{
	case 0x1400: case 0x1401: return 1;			/* BYTE, UNSIGNED_BYTE */
	case 0x1402: case 0x1403: case 0x8D61: return 2;	/* SHORT, UNSIGNED_SHORT, HALF_FLOAT_OES */
	case 0x1404: case 0x1405: case 0x1406: case 0x140C: return 4;	/* INT, UNSIGNED_INT, FLOAT, FIXED */
	default: return 0;
		}
	}

struct KhrRange { unsigned va, bytes; };

/* the client arrays' ranges for rows lo..hi; -1: cannot be sized (wait), else their count */
static int ranges(struct KhrArrState* s, unsigned lo, unsigned hi, struct KhrRange* out, unsigned* total)
	{
	int k = 0;
	for (int i = 0; i < KMaxAttribs; ++i)
		{
		struct KhrArray* r = &s->a[i];
		if (!r->enabled || r->buffered)
			continue;
		if (!r->ptr)
			return -1;			/* the host reports the error: let it see the call as before */
		unsigned ts = type_size(r->type);
		if (!ts || r->size < 1 || r->size > 4)
			return -1;
		unsigned elem = r->size * ts;
		unsigned stride = r->stride ? r->stride : elem;
		unsigned long long bytes = (unsigned long long)(hi - lo) * stride + elem;
		unsigned long long start = (unsigned long long)r->ptr + (unsigned long long)lo * stride;
		if (bytes > KMaxInlineBytes || start + bytes > 0x100000000ull)
			return -1;
		out[k].va = (unsigned)start;
		out[k].bytes = (unsigned)bytes;
		*total += (unsigned)bytes;
		if (*total > KMaxInlineBytes)
			return -1;
		++k;
		}
	return k;
	}

/* overlapping or touching ranges merged (interleaved arrays: one copy of the vertices, not one per attribute);
   the host finds each of its reads inside one of them. Returns the new count and total */
static int merge(struct KhrRange* rg, int k, unsigned* total)
	{
	for (int i = 1; i < k; ++i)		/* insertion sort by address (k <= 17) */
		{
		struct KhrRange x = rg[i];
		int j = i - 1;
		for (; j >= 0 && rg[j].va > x.va; --j)
			rg[j + 1] = rg[j];
		rg[j + 1] = x;
		}
	int n = 0;
	*total = 0;
	for (int i = 0; i < k; ++i)
		{
		if (n && rg[i].va <= rg[n - 1].va + rg[n - 1].bytes)
			{
			unsigned end = rg[i].va + rg[i].bytes, pend = rg[n - 1].va + rg[n - 1].bytes;
			if (end > pend)
				rg[n - 1].bytes = end - rg[n - 1].va;
			continue;
			}
		rg[n++] = rg[i];
		}
	for (int i = 0; i < n; ++i)
		*total += rg[i].bytes;
	return n;
	}

/* the draw as one command with its arrays; 1 = sent (the caller returns), 0 = the caller sends it and waits */
static int post(int op, unsigned fn, const unsigned* args, int nargs, struct KhrRange* rg, int k, unsigned total)
	{
	k = merge(rg, k, &total);
	int words = nargs + 1;
	for (int j = 0; j < k; ++j)
		words += 2 + (int)((rg[j].bytes + 3) / 4);		/* each payload padded to a word */
	(void)total;
	unsigned* p = khr_gl_call(op, fn | SYGL_GL_ARRAYS | nargs << 16, words);
	if (!p)
		return 0;
	for (int i = 0; i < nargs; ++i)
		*p++ = args[i];
	*p++ = (unsigned)k;
	for (int j = 0; j < k; ++j)
		{
		*p++ = rg[j].va;
		*p++ = rg[j].bytes;
		khr_gl_copy(p, (const void*)rg[j].va, (int)rg[j].bytes);
		p += (rg[j].bytes + 3) / 4;
		}
	khr_gl_done();
	return 1;
	}

static int draw_arrays(int op, unsigned fn, GLenum mode, GLint first, GLsizei count)
	{
	struct KhrArrState* s = cur();
	if (!s || first < 0 || count <= 0)
		return 0;
	struct KhrRange rg[KMaxAttribs];
	unsigned total = 0;
	int k = ranges(s, (unsigned)first, (unsigned)first + (unsigned)count - 1, rg, &total);
	if (k < 0)
		return 0;
	unsigned a[3] = { mode, (unsigned)first, (unsigned)count };
	return post(op, fn, a, 3, rg, k, total);
	}

int khr_arr_glDrawArrays(GLenum mode, GLint first, GLsizei count)
	{
	return draw_arrays(SYGL_GL2, GL2_FN_glDrawArrays, mode, first, count);
	}

static int draw_elements(int op, unsigned fn, GLenum mode, GLsizei count, GLenum type, const void* indices)
	{
	struct KhrArrState* s = cur();
	if (!s || count <= 0)
		return 0;
	unsigned ts = type == GL_UNSIGNED_BYTE ? 1 : type == GL_UNSIGNED_SHORT ? 2 : type == GL_UNSIGNED_INT ? 4 : 0;
	if (!ts)
		return 0;
	struct KhrRange rg[KMaxAttribs + 1];
	unsigned total = 0;
	int clientArrays = 0;
	for (int i = 0; i < KMaxAttribs; ++i)
		if (s->a[i].enabled && !s->a[i].buffered)
			clientArrays = 1;
	unsigned a[4] = { mode, (unsigned)count, type, (unsigned)indices };
	if (s->elementBuf)
		{
		if (clientArrays)
			return 0;			/* the index range is in a host buffer: the host must read it */
		return post(op, fn, a, 4, rg, 0, 0);
		}
	if (!indices || (unsigned long long)count * ts > KMaxInlineBytes)
		return 0;
	/* the rows the indices use (the host reads the arrays over min..max) */
	unsigned lo = ~0u, hi = 0;
	if (clientArrays)
		{
		for (int i = 0; i < count; ++i)
			{
			unsigned v = ts == 1 ? ((const unsigned char*)indices)[i] : ts == 2 ? ((const unsigned short*)indices)[i]
			                                                                    : ((const unsigned*)indices)[i];
			if (v < lo) lo = v;
			if (v > hi) hi = v;
			}
		}
	rg[0].va = (unsigned)indices;
	rg[0].bytes = (unsigned)count * ts;
	total = rg[0].bytes;
	int k = clientArrays ? ranges(s, lo, hi, rg + 1, &total) : 0;
	if (k < 0)
		return 0;
	return post(op, fn, a, 4, rg, k + 1, total);
	}

int khr_arr_glDrawElements(GLenum mode, GLsizei count, GLenum type, const void* indices)
	{
	return draw_elements(SYGL_GL2, GL2_FN_glDrawElements, mode, count, type, indices);
	}

/* ---- OpenGL ES 1.1: the same for the fixed-function arrays (the host's slots, syborg_gl1.h GL1_SLOT_*: vertex 0,
   normal 1, colour 2, point size 3, matrix index 4, weight 5, texture coordinates 8 + the client active unit) */
enum { S_VERTEX = 0, S_NORMAL, S_COLOR, S_POINT_SIZE, S_MATRIX_INDEX, S_WEIGHT, S_TEXCOORD0 = 8 };

static void set1(int slot, GLint size, GLenum type, GLsizei stride, const void* ptr)
	{
	struct KhrArrState* s = cur();
	if (!s || slot < 0 || slot >= KMaxAttribs)
		return;
	struct KhrArray* r = &s->a[slot];
	r->size = (unsigned char)size;
	r->type = type;
	r->norm = 0;
	r->stride = (unsigned)stride;
	r->ptr = (unsigned)ptr;
	r->buffered = s->arrayBuf != 0;
	}

static int slot1(struct KhrArrState* s, GLenum array)
	{
	switch (array)
		{
	case 0x8074: return S_VERTEX;			/* GL_VERTEX_ARRAY */
	case 0x8075: return S_NORMAL;
	case 0x8076: return S_COLOR;
	case 0x8B9C: return S_POINT_SIZE;		/* GL_POINT_SIZE_ARRAY_OES */
	case 0x8844: return S_MATRIX_INDEX;		/* GL_MATRIX_INDEX_ARRAY_OES */
	case 0x86AD: return S_WEIGHT;			/* GL_WEIGHT_ARRAY_OES */
	case 0x8078: return S_TEXCOORD0 + (int)(s->clientUnit & 7);	/* GL_TEXTURE_COORD_ARRAY */
	default: return -1;
		}
	}

void khr_arr1_glVertexPointer(GLint size, GLenum type, GLsizei stride, const void* ptr) { set1(S_VERTEX, size, type, stride, ptr); }
void khr_arr1_glColorPointer(GLint size, GLenum type, GLsizei stride, const void* ptr) { set1(S_COLOR, size, type, stride, ptr); }
void khr_arr1_glNormalPointer(GLenum type, GLsizei stride, const void* ptr) { set1(S_NORMAL, 3, type, stride, ptr); }
void khr_arr1_glPointSizePointerOES(GLenum type, GLsizei stride, const void* ptr) { set1(S_POINT_SIZE, 1, type, stride, ptr); }
void khr_arr1_glMatrixIndexPointerOES(GLint size, GLenum type, GLsizei stride, const void* ptr) { set1(S_MATRIX_INDEX, size, type, stride, ptr); }
void khr_arr1_glWeightPointerOES(GLint size, GLenum type, GLsizei stride, const void* ptr) { set1(S_WEIGHT, size, type, stride, ptr); }
void khr_arr1_glTexCoordPointer(GLint size, GLenum type, GLsizei stride, const void* ptr)
	{
	struct KhrArrState* s = cur();
	if (s)
		set1(S_TEXCOORD0 + (int)(s->clientUnit & 7), size, type, stride, ptr);
	}
void khr_arr1_glClientActiveTexture(GLenum texture)
	{
	struct KhrArrState* s = cur();
	if (s)
		s->clientUnit = texture - 0x84C0;		/* GL_TEXTURE0 */
	}
void khr_arr1_glEnableClientState(GLenum array)
	{
	struct KhrArrState* s = cur();
	int k = s ? slot1(s, array) : -1;
	if (k >= 0)
		s->a[k].enabled = 1;
	}
void khr_arr1_glDisableClientState(GLenum array)
	{
	struct KhrArrState* s = cur();
	int k = s ? slot1(s, array) : -1;
	if (k >= 0)
		s->a[k].enabled = 0;
	}
void khr_arr1_glBindBuffer(GLenum target, GLuint buffer) { khr_arr_glBindBuffer(target, buffer); }
void khr_arr1_glDeleteBuffers(GLsizei n, const GLuint* buffers) { khr_arr_glDeleteBuffers(n, buffers); }
int khr_arr1_glDrawArrays(GLenum mode, GLint first, GLsizei count)
	{
	return draw_arrays(SYGL_GL1, GL1_FN_glDrawArrays, mode, first, count);
	}
int khr_arr1_glDrawElements(GLenum mode, GLsizei count, GLenum type, const void* indices)
	{
	return draw_elements(SYGL_GL1, GL1_FN_glDrawElements, mode, count, type, indices);
	}
