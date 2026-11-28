/* OpenGL ES 2.0 queries answered in the guest library (docs/hosted-eka2/gl-speedup-plan.md P7): engines ask
   glGetUniformLocation / glGetAttribLocation for the same names every frame, and each asked the host and
   waited. A location is fixed from one successful glLinkProgram of a program to the next (or its deletion), so
   the host's answers are kept per (context, program, name) and dropped when that program is linked again or
   deleted (in any context: shared programs). Only real locations (>= 0) are kept, so a call that is an error
   (unlinked or unknown program: -1 and a GL error) still reaches the host every time. Plain C. */
#include "gles_int.h"

#define KLocEntries 512
#define KLocName 48

struct KhrLoc {
	unsigned ctx, program;
	int kind;			/* 0 uniform, 1 attribute; -1: free */
	int value;
	char name[KLocName];
};
static struct KhrLoc sLoc[KLocEntries];
static unsigned sNext;		/* round-robin replacement */
static int sInit;

static void init(void)
	{
	if (sInit)
		return;
	for (int i = 0; i < KLocEntries; ++i)
		sLoc[i].kind = -1;
	sInit = 1;
	}

static int same(const char* a, const char* b)
	{
	int i = 0;
	for (; i < KLocName && a[i] && a[i] == b[i]; ++i)
		;
	return i < KLocName && a[i] == b[i];
	}

static int fits(const char* name)
	{
	for (int i = 0; i < KLocName; ++i)
		if (!name[i])
			return 1;
	return 0;
	}

/* 1 and *aValue: a kept answer for this thread's context */
int khr_q_loc_get(int aKind, GLuint aProgram, const char* aName, int* aValue)
	{
	unsigned ctx = khr_arr_ctx();
	if (!ctx || !aName || !fits(aName))
		return 0;
	init();
	for (int i = 0; i < KLocEntries; ++i)
		{
		struct KhrLoc* e = &sLoc[i];
		if (e->kind == aKind && e->ctx == ctx && e->program == aProgram && same(e->name, aName))
			{
			*aValue = e->value;
			return 1;
			}
		}
	return 0;
	}

void khr_q_loc_put(int aKind, GLuint aProgram, const char* aName, int aValue)
	{
	unsigned ctx = khr_arr_ctx();
	if (!ctx || !aName || aValue < 0 || !fits(aName))
		return;
	init();
	struct KhrLoc* e = &sLoc[sNext++ % KLocEntries];
	e->ctx = ctx;
	e->program = aProgram;
	e->kind = aKind;
	e->value = aValue;
	int i = 0;
	for (; aName[i]; ++i)
		e->name[i] = aName[i];
	e->name[i] = 0;
	}

/* glLinkProgram / glDeleteProgram: that program's locations may change */
void khr_q_program_changed(GLuint aProgram)
	{
	if (!sInit)
		return;
	for (int i = 0; i < KLocEntries; ++i)
		if (sLoc[i].kind >= 0 && sLoc[i].program == aProgram)
			sLoc[i].kind = -1;
	}

/* eglDestroyContext */
void khr_q_forget_ctx(unsigned aCtx)
	{
	if (!sInit)
		return;
	for (int i = 0; i < KLocEntries; ++i)
		if (sLoc[i].kind >= 0 && sLoc[i].ctx == aCtx)
			sLoc[i].kind = -1;
	}
