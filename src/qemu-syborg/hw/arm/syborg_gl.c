/*
 * syborg-gl: host OpenGL ES 2 backend for the guest's GLES 1.1 rasteriser (sygl).
 *
 * The guest sends window-space triangles, clears, texture images and read-backs
 * (syborg_gl_proto.h); this device runs them synchronously, in the vCPU thread, on a surfaceless
 * EGL context of the host's GPU (Mesa), one framebuffer object per guest surface. Rows are kept
 * top-first (surface row 0 = GL row 0), so read-backs need no flip.
 *
 * OpenVG (src/khr) draws into multisampled surfaces (anti-aliased fills, resolved when read), and
 * the N8's composition backend (src/gcebe) has the screen composed here: EGL windows' frames stay
 * on the GPU (SYGL_VG_PRESENT), the other GCE surfaces are read from guest memory, and only the
 * finished screen is written to the frame buffer. Buffers may be named by guest-virtual address
 * (SYGL_REG_KICK): read and written in place, no copies in the guest.
 *
 *   -global syborg-gl.backend=host   (default) use the host GPU when an EGL/GLES context opens
 *   -global syborg-gl.backend=off    no host GL: CAPS reads 0 and the guest rasterises in software
 *   -global syborg-gl.msaa=N         samples of OpenVG surfaces (default 4; 0 = no anti-aliasing)
 *   -global syborg-gl.frame-file=F   a 4 KB shared file: word 0 "FSEQ", word 1 a sequence bumped
 *                                    before and after each host-composed frame is written to the
 *                                    frame buffer (odd = writing): readers in other processes
 *                                    (sydb phone) copy whole frames and only new ones
 *
 * Device state (GL objects) is not migrated: after a snapshot restore the guest's surfaces and
 * textures are unknown here and their commands are skipped until the guest creates them again.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/core/sysbus.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/cpu.h"
#include "cpu.h"
#include "target/arm/internals.h"
#include "target/arm/cpregs.h"
#include "accel/tcg/probe.h"
#include "exec/target_page.h"
#include "exec/tlb-flags.h"
#include "system/address-spaces.h"
#include "qom/object.h"
#include "qapi/visitor.h"
#include "syborg.h"
#include "syborg_gl_proto.h"
#include "syvg.h"                   /* the host EGL/OpenVG (src/syvg, libsyvg.a) */
#include "vg2_fn.h"                 /* VG2_FN_* (src/syvg) */
#include "syborg_gl_present.h"        /* where the screen goes in a window / on a panel */
#include <math.h>
#include <sys/mman.h>
#include "qemu/atomic.h"
#include "qemu/timer.h"
#include "qemu/thread.h"
#include "qemu/rcu.h"

#include <epoxy/egl.h>
#include <epoxy/gl.h>

/* SYGL_DIAG (default 1): measurement and debugging code (statistics, counts, per-command timing, the event trace hook,
   the drawing skips, bring-up checks, experiments selected by SYBORG_GL_* variables). A release build (-DSYGL_DIAG=0:
   the N9 bundle, tools/hosted/n9/build-glserver.sh) compiles it out: each site is `if (SYGL_DIAG && ...)`, a constant
   the compiler removes, so both builds are type-checked (owner 2026-12-02: no measurement cost in the release). */
#ifndef SYGL_DIAG
#define SYGL_DIAG 1
#endif

/* SYBORG_GL_STATS: GPU work per presented frame (Nokia N9 2026-12-02: ~250 ms of PowerVR SGX530 work per frame, measured
   as the wait in eglMakeCurrent onto the window). Render-target changes cost most on a tile-based GPU: each one
   stores the target's tiles and loads them back on return */
static uint64_t gls_fb_changes, gls_clears, gls_draws, gls_copytex, gls_texup;
static uint64_t gls_fb_binds;            /* glBindFramebuffer calls that reached the driver */
/* SYBORG_GL_STATS or SYBORG_GL_COUNTS (counts only, no timing; N9 roadmap measurement step, 2026-12-02): printed per
   presented frame every 5 s. Uploaded bytes; OpenVG shader blends (multiply, darken, lighten: a copy of the whole
   target per fill) by mode and bytes copied; composition layers drawn, their pixels, the pixels of opaque layers drawn
   with blending on anyway, layers wholly under a later opaque layer (drawn for nothing) and their pixels. */
static uint64_t gls_tex_bytes, gls_sb_copies[4], gls_sb_bytes;
static uint64_t gls_cl_layers, gls_cl_px, gls_cl_opaque_px, gls_cl_hidden, gls_cl_hidden_px;
/* OpenVG fills by paint kind (colour, image, pattern, linear, radial), drawn in one pass (convex) or two (stencil),
   with a scissor; whole-surface image fills (SRC: ALF's canvas) */
static uint64_t gls_vf_kind[5], gls_vf_convex, gls_vf_stencil, gls_vf_scissor, gls_vf_full;
static int gls_counting = -1;           /* SYBORG_GL_STATS or SYBORG_GL_COUNTS set (the composition's layer tests) */
static double gls_fan_px, gls_cover_px;   /* OpenVG fills: pixels the stencil fans and the covers touch */
static GLint gls_fb_cur = -1;
/* SYBORG_GL_X_KICKLOG (with kickcount.so): which GL call made the PowerVR bridge calls. gls_kn(tag) after a wrapped
   call adds the kicks (DOKICK), transfers and GPU waits (EVENT_OBJECT_WAIT) it caused to that call's tag and to the
   command's line (gls_kicklog). Bridge numbers of the TI 1.17 user space on openpvrsgx (low byte of the ID):
   90 SGX_DOKICK, 100 SGX_SUBMITTRANSFER, 73 EVENT_OBJECT_WAIT [verified: pvr_bridge.h/sgx_bridge.h preprocessed with
   the module's defines]. */
#include <dlfcn.h>
enum { QK_KICK = 90, QK_XFER = 100, QK_WAIT = 73, QK_SCENE = 200 };  /* 200: kicks that end a scene (kickcount.c) */
static volatile uint32_t *gls_qk;
static int gls_qk_on = -1;
static uint32_t gls_qk_last[4];
static char gls_kn_line[384];
static int gls_kn_len;
static struct { const char *tag; uint64_t calls, kick, xfer, wait, scene, wait_ns; } gls_kn_tot[24];
static volatile uint64_t *gls_qk_ns;    /* kickcount.c qk_wait_ns: time in EVENT_OBJECT_WAIT (the CPU waiting for the GPU) */
static uint64_t gls_qk_ns_last;
static void gls_kn(const char *tag)
{
    if (!SYGL_DIAG) {
        return;
    }
    if (gls_qk_on < 0) {
        gls_qk = getenv("SYBORG_GL_X_KICKLOG") ? (volatile uint32_t *)dlsym(RTLD_DEFAULT, "qk_counts") : NULL;
        gls_qk_ns = gls_qk ? (volatile uint64_t *)dlsym(RTLD_DEFAULT, "qk_wait_ns") : NULL;
        gls_qk_on = gls_qk != NULL;
    }
    if (!gls_qk_on) {
        return;
    }
    static const int nr[4] = { QK_KICK, QK_XFER, QK_WAIT, QK_SCENE };
    uint32_t d[4];
    for (int i = 0; i < 4; i++) {
        uint32_t v = gls_qk[nr[i]];
        d[i] = v - gls_qk_last[i];
        gls_qk_last[i] = v;
    }
    uint64_t wns = 0;
    if (gls_qk_ns) {
        uint64_t v = *gls_qk_ns;
        wns = v - gls_qk_ns_last;
        gls_qk_ns_last = v;
    }
    if (!tag) {
        return;                         /* resync only */
    }
    int t = 0;
    while (t < 23 && gls_kn_tot[t].tag && strcmp(gls_kn_tot[t].tag, tag)) {
        t++;
    }
    gls_kn_tot[t].tag = tag;
    gls_kn_tot[t].calls++;
    gls_kn_tot[t].kick += d[0];
    gls_kn_tot[t].xfer += d[1];
    gls_kn_tot[t].wait += d[2];
    gls_kn_tot[t].scene += d[3];
    gls_kn_tot[t].wait_ns += wns;
    if ((d[0] || d[1] || d[2]) && gls_kn_len < (int)sizeof(gls_kn_line) - 40) {
        gls_kn_len += snprintf(gls_kn_line + gls_kn_len, sizeof(gls_kn_line) - gls_kn_len, " %s:%u/%u/%u/%u", tag, d[0],
                               d[1], d[2], d[3]);
    }
}
static __attribute__((unused)) void gls_kn_print(void)
{
    if (!SYGL_DIAG || gls_qk_on != 1) {
        return;
    }
    for (int t = 0; t < 24 && gls_kn_tot[t].tag; t++) {
        fprintf(stderr, "KICKTOT %-10s calls %llu kicks %llu transfers %llu waits %llu (%.0f ms) scene-ends %llu\n",
                gls_kn_tot[t].tag, (unsigned long long)gls_kn_tot[t].calls, (unsigned long long)gls_kn_tot[t].kick,
                (unsigned long long)gls_kn_tot[t].xfer, (unsigned long long)gls_kn_tot[t].wait,
                gls_kn_tot[t].wait_ns / 1e6, (unsigned long long)gls_kn_tot[t].scene);
    }
}
/* the GL_FRAMEBUFFER binding of the current context as last set through gls_bind_fb (-1: unknown). PowerVR SGX530
   with TI's 1.17 user space (Nokia N9, 2026-12-03) kicks the TA on every glBindFramebuffer, even of the framebuffer
   already bound: one kick per OpenVG fill (~21 per frame of a menu scroll), so a bind of the bound one is skipped.
   Unknown again after eglMakeCurrent, a read/draw-only bind and a delete of the bound one. */
static GLint gls_fb_bound = -1;
static void vg_pass_end(GLuint leaving);  /* below: an OpenVG surface's scratch stencil not stored (tile GPUs) */
/* SYBORG_GL_STATS: the render passes by target size (a pass = the work between two target changes): passes, draws,
   clears. gls_pass_w/h: the size of the target bound last (bind_surf, compose, the window) */
static int gls_pass_w, gls_pass_h;
static uint64_t gls_pass_draws0, gls_pass_clears0;
static struct { int w, h; uint64_t passes, draws, clears, empty; } gls_pass[24];
static void gls_pass_end(void)
{
    uint64_t d = gls_draws - gls_pass_draws0, c = gls_clears - gls_pass_clears0;
    gls_pass_draws0 = gls_draws;
    gls_pass_clears0 = gls_clears;
    if (!d && !c) {
        return;
    }
    for (int i = 0; i < 24; i++) {
        if (!gls_pass[i].passes || (gls_pass[i].w == gls_pass_w && gls_pass[i].h == gls_pass_h)) {
            gls_pass[i].w = gls_pass_w;
            gls_pass[i].h = gls_pass_h;
            gls_pass[i].passes++;
            gls_pass[i].draws += d;
            gls_pass[i].clears += c;
            gls_pass[i].empty += !d;
            return;
        }
    }
}
static int gls_flush_on_switch = -1;
static inline void gls_bind_fb(GLenum t, GLuint f)
{
    if ((GLint)f != gls_fb_cur) {
        gls_pass_end();
    }
    if ((GLint)f != gls_fb_cur && gls_fb_cur > 0) {
        vg_pass_end((GLuint)gls_fb_cur);
        if (gls_flush_on_switch < 0 && !SYGL_DIAG) {
            gls_flush_on_switch = 0;
        }
        if (gls_flush_on_switch < 0) {
            gls_flush_on_switch = getenv("SYBORG_GL_FLUSH_ON_SWITCH") != NULL;
        }
        if (gls_flush_on_switch) {
            epoxy_glFlush();            /* experiment: the render of the target left behind kicked now */
        }
    }
    if ((GLint)f != gls_fb_cur) {
        gls_fb_changes += SYGL_DIAG;
        gls_fb_cur = (GLint)f;
    }
    static int rebind = -1;             /* SYBORG_GL_REBIND_SAME=1 (measurement build): bind every time, as before */
    if (rebind < 0) {
        rebind = SYGL_DIAG && getenv("SYBORG_GL_REBIND_SAME") != NULL;
    }
    if (t != GL_FRAMEBUFFER) {
        gls_fb_bound = -1;              /* a read or draw binding alone: the pair is no longer one known name */
    } else if (!rebind && gls_fb_bound == (GLint)f) {
        return;
    } else {
        gls_fb_bound = (GLint)f;
    }
    gls_fb_binds += SYGL_DIAG;
    epoxy_glBindFramebuffer(t, f);
    gls_kn("bindfb");
}
/* a deleted framebuffer that was bound leaves the binding at 0 (GL), and its name can come back from glGen */
static inline void gls_delete_fbs(GLsizei n, const GLuint *f)
{
    for (GLsizei i = 0; i < n; i++) {
        if ((GLint)f[i] == gls_fb_bound) {
            gls_fb_bound = -1;
        }
    }
    glDeleteFramebuffers(n, f);       /* the headers' own: expanded before the #define below */
    gls_kn("delfb");
}
#undef glDeleteFramebuffers
#define glDeleteFramebuffers gls_delete_fbs
/* the ES 1.1 contexts' OES calls set the same binding: unknown after them
   (the bodies call the GL headers' own glBindFramebufferOES: it is expanded here, before the #define below) */
static inline void gls_bind_fb_oes(GLenum t, GLuint f) { gls_fb_bound = -1; glBindFramebufferOES(t, f); }
static inline void gls_delete_fbs_oes(GLsizei n, const GLuint *f) { gls_fb_bound = -1; glDeleteFramebuffersOES(n, f); }
#undef glBindFramebufferOES
#define glBindFramebufferOES gls_bind_fb_oes
#undef glDeleteFramebuffersOES
#define glDeleteFramebuffersOES gls_delete_fbs_oes
static inline void gls_clear(GLbitfield m) { gls_clears += SYGL_DIAG; epoxy_glClear(m); gls_kn("clear"); }
static inline void gls_draw_arrays(GLenum m, GLint f, GLsizei n)
{
    gls_draws += SYGL_DIAG;
    epoxy_glDrawArrays(m, f, n);
    gls_kn("draw");
}
static inline void gls_copy_tex(GLenum t, GLint l, GLenum i, GLint x, GLint y, GLsizei w, GLsizei h, GLint b)
{
    gls_copytex += SYGL_DIAG;
    epoxy_glCopyTexImage2D(t, l, i, x, y, w, h, b);
    gls_kn("copytex");
}
static inline void gls_tex_sub(GLenum t, GLint l, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum ty,
                               const void *p)
{
    if (SYGL_DIAG) {
        gls_texup++;
        gls_tex_bytes += (uint64_t)w * h * (ty == GL_UNSIGNED_SHORT_5_6_5 ? 2 : 4);
    }
    epoxy_glTexSubImage2D(t, l, x, y, w, h, f, ty, p);
    gls_kn("texsub");
}
static uint64_t gls_op_ns[64], gls_op_n[64];   /* SYBORG_GL_STATS: host time and count per command (op & 63) */
/* SYBORG_GL_X_KICKLOG: after each command one line "KICK op arg0 tag:kicks/transfers/waits/scene-ends ... rest:k/t/w/s" (rest: calls
   not wrapped by gls_kn, e.g. eglSwapBuffers, sync waits, texture definitions) */
static void gls_kicklog(uint32_t op, uint32_t a0)
{
    if (gls_qk_on != 1) {
        gls_kn(NULL);
        gls_kn_len = 0;
        return;
    }
    gls_kn("rest");
    if (gls_kn_len) {
        fprintf(stderr, "KICK %u %x%s\n", op, a0, gls_kn_line);
    }
    gls_kn_len = 0;
}
static uint64_t gls_mc, gls_mc_ctx, gls_mc_ns;
static int64_t gls_now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000ll + t.tv_nsec; }
static inline EGLBoolean gls_make_current(EGLDisplay d, EGLSurface dr, EGLSurface rd, EGLContext c)
{
    gls_fb_bound = -1;                  /* the binding is the context's */
    if (!SYGL_DIAG) {
        return epoxy_eglMakeCurrent(d, dr, rd, c);
    }
    int64_t t = gls_now_ns();
    gls_mc++;
    gls_mc_ctx += epoxy_eglGetCurrentContext() != c;
    EGLBoolean r = epoxy_eglMakeCurrent(d, dr, rd, c);
    gls_mc_ns += gls_now_ns() - t;
    return r;
}
#undef eglMakeCurrent
#define eglMakeCurrent gls_make_current
/* the device's streamed vertices (every draw uploads its own: glBufferData into s->vbo): each upload into a buffer of
   a ring of its own. Re-specifying the one buffer the previous, still queued draw reads made PowerVR SGX530 (Nokia N9,
   2026-12-02) wait for the GPU at every draw: ~30 ms per OpenVG fill. The guest's own GLES buffers are not touched.
   SYBORG_GL_NO_VBO_RING=1: as before. */
#define GLS_RING 128
static GLuint gls_stream_vbo;           /* s->vbo, set at init */
static GLuint gls_ring[GLS_RING];
static int gls_ring_i, gls_ring_on = -1;
static GLuint gls_ab;                   /* GL_ARRAY_BUFFER as bound through glBindBuffer */
static inline int gls_ring_member(GLuint b)
{
    if (b == gls_stream_vbo) {
        return 1;
    }
    for (int i = 0; i < GLS_RING; i++) {
        if (gls_ring[i] == b) {
            return b != 0;
        }
    }
    return 0;
}
static inline void gls_bind_buffer(GLenum t, GLuint b)
{
    if (t == GL_ARRAY_BUFFER) {
        gls_ab = b;
    }
    epoxy_glBindBuffer(t, b);
}
static inline void gls_buffer_data(GLenum t, GLsizeiptr n, const void *d, GLenum u)
{
    if (gls_ring_on < 0) {
        gls_ring_on = !getenv("SYBORG_GL_NO_VBO_RING");
    }
    if (gls_ring_on && t == GL_ARRAY_BUFFER && u == GL_STREAM_DRAW && gls_stream_vbo && gls_ab && gls_ring_member(gls_ab)) {
        GLuint *r = &gls_ring[gls_ring_i++ % GLS_RING];
        if (!*r) {
            epoxy_glGenBuffers(1, r);
        }
        gls_ab = *r;
        epoxy_glBindBuffer(GL_ARRAY_BUFFER, *r);
    }
    epoxy_glBufferData(t, n, d, u);
    gls_kn("bufdata");
}
#undef glBindBuffer
#define glBindBuffer gls_bind_buffer
#undef glBufferData
#define glBufferData gls_buffer_data
#undef glBindFramebuffer
#define glBindFramebuffer gls_bind_fb
#undef glClear
#define glClear gls_clear
#undef glDrawArrays
#define glDrawArrays gls_draw_arrays
#undef glCopyTexImage2D
#define glCopyTexImage2D gls_copy_tex
#undef glTexSubImage2D
#define glTexSubImage2D gls_tex_sub
/* SYBORG_GL_X_KICKLOG: texture definitions, attachments and deletes by themselves. PowerVR SGX530 with TI's 1.17 user
   space kicks a queued render and waits for the GPU when its texture is redefined or attached again or its
   framebuffer deleted (libGLESv2_PVR_MESA: these reach its render-surface flush with "kick and wait", Ghidra
   2026-12-03). Measured on the N9's menu scroll: no waits there; the swap holds them (glserver --present-thread) */
static inline void gls_tex_image(GLenum t, GLint l, GLint i, GLsizei w, GLsizei h, GLint b, GLenum f, GLenum ty,
                                 const void *p)
{
    epoxy_glTexImage2D(t, l, i, w, h, b, f, ty, p);
    gls_kn("teximg");
}
static inline void gls_fb_tex(GLenum t, GLenum a, GLenum tt, GLuint tex, GLint l)
{
    epoxy_glFramebufferTexture2D(t, a, tt, tex, l);
    gls_kn("fbtex");
}
static inline void gls_rb_storage(GLenum t, GLenum f, GLsizei w, GLsizei h)
{
    epoxy_glRenderbufferStorage(t, f, w, h);
    gls_kn("rbstore");
}
static inline void gls_delete_textures(GLsizei n, const GLuint *t)
{
    epoxy_glDeleteTextures(n, t);
    gls_kn("deltex");
}
#undef glTexImage2D
#define glTexImage2D gls_tex_image
#undef glFramebufferTexture2D
#define glFramebufferTexture2D gls_fb_tex
#undef glRenderbufferStorage
#define glRenderbufferStorage gls_rb_storage
#undef glDeleteTextures
#define glDeleteTextures gls_delete_textures

/* present=kms (the hosted GL server on a phone's own panel, glserver --kms): the server gives the EGL display
   (GBM platform) and a window-capable config before the first GL use, and gets each presented buffer after
   eglSwapBuffers (it page-flips it onto the panel). Unset (QEMU, Android): surfaceless, as before. */
EGLDisplay syborg_gl_ext_dpy;
EGLConfig syborg_gl_ext_cfg;
void (*syborg_gl_after_swap)(void);
/* the hosted GL server's event trace (glserver SYBORG_GL_TRACE; NULL in QEMU): the window's eglSwapBuffers, the
   guest's presents and compositions, by these codes (the server adds its own from SYGL_TR_SERVER on) */
enum { SYGL_TR_SWAP = 1, SYGL_TR_SWAP_END, SYGL_TR_PRESENT, SYGL_TR_COMPOSE, SYGL_TR_SERVER = 16 };
void (*syborg_gl_trace)(int ev, uint32_t arg);
/* diagnostics (the hosted GL server may change them while it runs: glserver SIGUSR2): no layer draws in compositions
   (SYBORG_GL_COMPOSE_SKIP), commands of one type not run (SYBORG_GL_SKIP_OP); -1 / -2: not read from the env yet */
int syborg_gl_compose_skip = -1, syborg_gl_skip_op = -2;
/* diagnostics: OpenVG fills with a shader blend (multiply, darken, lighten: a whole-target copy each) not run */
int syborg_gl_skip_sblend;
#define SYGL_TRACE(ev, arg) do { if (SYGL_DIAG && syborg_gl_trace) syborg_gl_trace((ev), (arg)); } while (0)
int syborg_gl_kms_fit;
/* the hosted GL server: one thread does all GL, so the device's context stays current between kicks. QEMU releases it
   after each kick for its main loop; PowerVR (Nokia N9, 2026-12-02) synced on every switch: 2 x ~10 ms per kick,
   63.9 of 70 s of GL requests during the 808's boot */
int syborg_gl_keep_current;
/* glserver --compose-direct (Nokia N9, 2026-12-02): with the panel's window bound (--window-bound), a composition draws its
   layers straight into the window, scaled to the panel placement, instead of into the screen texture and then copying
   that onto the window: one full-screen pass a frame instead of two on a tile-based GPU (PowerVR SGX530: every pass
   costs its whole target). A re-present runs the last composition again; a screenshot composes it into the screen
   texture once (syborg_gl_compose_screen_texture). */
int syborg_gl_compose_direct;
/* glserver --present-swap (Nokia N9, 2026-12-02): an OpenVG present hands the surface's colour texture to the scan-out
   image and takes the image's old texture as the surface's storage, instead of copying the whole surface (a full pass
   per frame on the tile-based SGX). The surface's content then lives in the image: before anything draws into or reads
   the surface it is copied back (surf_need), unless the next operation overwrites the whole surface (ALF's full canvas
   copy, a full clear). Not for multisampled, adopted or OpenGL ES-attached surfaces. */
int syborg_gl_present_swap;     /* glserver --fit: kms presents with the fractional fit (syborg_gl_present.h kms = 2) */
/* the draw surface of a context that renders only into FBOs: EGL_NO_SURFACE (EGL_KHR_surfaceless_context, Mesa), or a
   tiny window surface the server makes where the driver needs one (glserver --dummy-surface: PowerVR SGX's Mesa
   crashed in glBindTexture on surfaceless contexts, Nokia N9 2026-12-02) */
EGLSurface syborg_gl_nosurf = EGL_NO_SURFACE;     /* glserver --fit: kms presents with the fractional fit (syborg_gl_present.h kms = 2) */
/* present=kms: called after the picture is drawn and before the swap (panel size, where the picture is, guest
   screen size): the server draws around it (its key strip) and keeps the geometry for touch input */
void (*syborg_gl_overlay)(int pw, int ph, const SyglPlace *pl, int sw, int sh);
/* glserver --deferred-swap (Nokia N9, 2026-12-02, off by default): a composition onto the window draws the frame and
   returns; the window's eglSwapBuffers (and the page flip after it) runs in syborg_gl_finish_swap, which the server
   calls after it has answered the request. Measured: no gain. The server finishes the swap before it reads the next
   request (one thread, one request slot), so the next GL call of any guest thread still waits for it
   (docs/research/n9-speed-roadmap.md step 1/5: overlapping needs the guest's GlLock and the slot changed too). */
int syborg_gl_deferred_swap;
static int gls_swap_pending;
static void gls_window_swap(void);
/* glserver --present-thread (Nokia N9, 2026-12-03): a composition onto the window is drawn into one of two
   window-sized frame textures on the server's thread, flushed (kicked, not waited for), and handed to the server's
   present thread, which draws it into the window with its own context (shared with this one) and does the swap and
   the page flip. eglSwapBuffers waits until the GPU has finished the frame (TI's 1.17 pvr_dri asks the GLES flush to
   wait; without fences on the panel's buffers that wait is what keeps a half-drawn frame off the panel), ~21 ms of
   every frame of a menu scroll; the server's thread now answers the phone meanwhile. The server's thread waits only
   when the present thread still holds the texture it wants (a frame behind). Hooks set by glserver: hand over a
   frame (its texture, the slot, the window's size, the placement, the guest screen's size) and wait for a slot. */
void (*syborg_gl_present_frame)(GLuint tex, int slot, int ww, int wh, const SyglPlace *pl, int sw, int sh);
void (*syborg_gl_present_slot_wait)(int slot);
static GLuint gls_pf_fbo[2], gls_pf_tex[2];
static int gls_pf_w, gls_pf_h, gls_pf_slot;

/* the frame texture of the next window composition bound as the target (made or resized first) */
static void gls_pf_target(int ww, int wh)
{
    if (gls_pf_w != ww || gls_pf_h != wh) {
        for (int i = 0; i < 2; i++) {
            syborg_gl_present_slot_wait(i);     /* the present thread may still draw the old ones */
            if (!gls_pf_fbo[i]) {
                glGenFramebuffers(1, &gls_pf_fbo[i]);
                glGenTextures(1, &gls_pf_tex[i]);
            }
            glBindTexture(GL_TEXTURE_2D, gls_pf_tex[i]);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, ww, wh, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glBindFramebuffer(GL_FRAMEBUFFER, gls_pf_fbo[i]);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, gls_pf_tex[i], 0);
        }
        gls_pf_w = ww;
        gls_pf_h = wh;
    }
    syborg_gl_present_slot_wait(gls_pf_slot);
    glBindFramebuffer(GL_FRAMEBUFFER, gls_pf_fbo[gls_pf_slot]);
}

OBJECT_DECLARE_SIMPLE_TYPE(SyborgGlState, SYBORG_GL)
static SyborgGlState *GlsState;         /* the device (one), for helpers called without it (surf_need) */

#define MAX_SURF 4096                   /* sanity caps: hash tables, these only stop runaways */
#define MAX_TEX  65536
/* per process (S6): one process cannot take what the others need */
enum { BUDGET_SURF, BUDGET_TEX, BUDGET_CTX, BUDGET_N };
static const int budget_max[BUDGET_N] = { 1024, 16384, 64 };

#define MAX_SCAN 256
#define RAMP_N 1024

/* fbo/color: the surface's pixels (a texture); multisampled surfaces draw into msfbo and are
   resolved into color when something reads them (dirty) */
typedef struct {
    uint64_t k;                         /* hash key: owner << 32 | id */
    uint32_t owner, id, w, h; GLuint fbo, color, depth; int stencil;
    GLuint msfbo, mscolor, msdepth; int dirty;
    int want_msaa;                      /* an OpenVG surface: follows the `msaa` setting */
    int samples;                        /* its sample count now (0: single-sampled) */
    uint64_t mem;                       /* GPU bytes counted for it (EGL_NOK_resource_profiling) */
    int adopted;                        /* its colour is an image texture's storage (SYGL_SURF_ADOPT) */
    int ds_discarded;                   /* its depth/stencil was discarded at a pass end: clear before a fill */
    int gl2;                            /* attached to an OpenGL ES context's framebuffer (gl2_surf_fbo): never swapped */
    struct GlScanS *undef_scan;         /* present_swap: its colour went to this scan-out image at the last present; its
                                           own storage is undefined until restored from there (surf_need) */
} GlSurf;

/* OpenVG surfaces' stencil is scratch between fills (each fill leaves it clear). On a tile-based GPU every render
   pass stores its target's depth/stencil and the next one loads it back: ~1.8 MB each way for a 360x640 surface,
   ~9 passes a frame on the Nokia N9's SGX530 (2026-12-02). When a pass leaves the surface of the last fill its
   depth/stencil is discarded (EXT_discard_framebuffer) and the next fill clears the stencil first (no load either).
   SYBORG_GL_NO_DISCARD=1: as before. */
static GlSurf *VgPassSurf;              /* the surface the last fill drew into, while its pass is open */
static int VgDiscard = -1;              /* the driver has EXT_discard_framebuffer and it is wanted */
static void vg_pass_end(GLuint leaving)
{
    GlSurf *g = VgPassSurf;
    if (!g || leaving != (g->msfbo ? g->msfbo : g->fbo)) {
        return;
    }
    VgPassSurf = NULL;
    if (VgDiscard < 0) {
        VgDiscard = epoxy_has_gl_extension("GL_EXT_discard_framebuffer") && !getenv("SYBORG_GL_NO_DISCARD");
    }
    if (VgDiscard) {
        static const GLenum att[2] = { GL_DEPTH_ATTACHMENT, GL_STENCIL_ATTACHMENT };
        glDiscardFramebufferEXT(GL_FRAMEBUFFER, 2, att);    /* still bound: the caller rebinds next */
        gls_kn("discard");
        g->ds_discarded = 1;
    }
}
typedef struct { uint64_t k; uint32_t owner, key, gen, w, h; GLuint tex; uint64_t mem; } GlTex;
/* a GCE surface's image for composition: from an EGL window (host: GL rows bottom-up) or read from
   guest memory (rows top-down, guest pixel format) */
typedef struct GlScanS { uint32_t sid[4]; GLuint tex; uint32_t w, h, fmt; int host, used; uint32_t owner;
    GlSurf *undef_surf;                 /* present_swap: the surface whose content this image holds (surf_need) */
} GlScan;
static void surf_need(GlSurf *g, int full);
struct SyborgGlState;
#define SCAN_PER_OWNER 16                /* scan-out images one process may claim (review H1) */

/* One execution of commands (phase 5): a kick's on the vCPU, a job's on the GL worker, a host batch's. The
   handlers reach it through gl_ex (per thread), so a host batch running on the worker does not disturb the
   kick the vCPU is in. */
typedef struct GlExec {
    uint32_t buf, len, out, outlen;     /* the command buffer and the output area (guest addresses) */
    int va;                             /* buf/out are guest-virtual (SYGL_REG_KICK) */
    uint32_t owner;                     /* SYGL_OWNER: whose ids/keys the commands use */
    uint32_t auth_owner, auth_rights;   /* the kick's process and SYGL_RIGHT_* (phase 1) */
    uint32_t *cmd;                      /* the commands (host copy) */
    size_t cmdcap;
    bool host_batch;                    /* a host batch (syvg): no guest memory is touched */
    uint8_t *host_out;                  /* its results go here (byte offsets as SYGL_REG_OUT offsets) */
    size_t host_outlen;
    bool vg_dirty;                      /* OpenVG calls ran whose RI drawing is not flushed yet (phase 3) */
    uint32_t last_fn;                   /* the batch's last command: op << 16 | VG/EGL fn (what it waited for) */
    CPUState *cpu;                      /* the vCPU whose memory the commands use (parked while a worker job
                                           runs for it); NULL: no guest memory (async jobs) */
} GlExec;

static __thread GlExec *gl_ex;          /* this thread's current execution */

/* The GPU journal's payloads (syborg_gl_capture.h, SYBORG_GL_JOURNAL_PAYLOADS) and their replay (glserver
   --replay, tools/glprobe/): what the host read from the caller's memory and what it wrote there, so a capture
   can be run again without the phone. GL_PAY_READ records come from the read helpers (gles_in, gles_string,
   scan_upload, syvg_guest_read), GL_PAY_WRITE from gmem_rw. */
enum { GL_PAY_READ = 0xfffffff2, GL_PAY_WRITE = 0xfffffff3 };
static void gl_capture_payload(SyborgGlState *s, uint32_t tag, uint32_t va, const void *p, size_t n, bool pixels);
typedef struct GlReplayIn {
    uint32_t va, n;
    const uint8_t *p;
} GlReplayIn;
/* replay: the current command's recorded reads, handed out in order (a read the recording did not make: NULL) */
static struct {
    bool on;
    const GlReplayIn *in;
    size_t n, i;
    uint64_t hits, miss;
} gl_rp;

/* SYGL_GL_INLINE: the running OpenGL ES call's input array, carried in its command (one read, at most its size).
   SYGL_GL_ARRAYS: copies of the app's memory carried by a draw that did not wait; any read inside one is served */
#define GL_ARR_MAX 24
static __thread struct {
    bool on;
    const void *p;
    size_t n;
    int k;                              /* SYGL_GL_ARRAYS: the copies (0: none) */
    uint32_t va[GL_ARR_MAX], len[GL_ARR_MAX];
    const uint8_t *data[GL_ARR_MAX];
} gl_inl;

/* the copy holding [va, va + n) of a SYGL_GL_ARRAYS call, NULL if none */
static const void *gl_arr_find(uint32_t va, size_t n)
{
    for (int i = 0; i < gl_inl.k; i++) {
        if (va >= gl_inl.va[i] && (uint64_t)va + n <= (uint64_t)gl_inl.va[i] + gl_inl.len[i]) {
            return gl_inl.data[i] + (va - gl_inl.va[i]);
        }
    }
    return NULL;
}

/* the recorded read of [va, va + n) for the command being replayed (n SIZE_MAX: any length, a string) */
static const void *gl_replay_take(uint32_t va, size_t n)
{
    for (size_t k = gl_rp.i; k < gl_rp.n; k++) {
        if (gl_rp.in[k].va == va && (n == SIZE_MAX || gl_rp.in[k].n == n)) {
            gl_rp.i = k + 1;
            gl_rp.hits++;
            return gl_rp.in[k].p;
        }
    }
    gl_rp.miss++;
    return NULL;
}

struct SyborgGlState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    char *backend;
    char *frame_file;               /* property: shared frame sequence (SyglFrameSeq), "" = none */
    char *identity;                 /* property: the device's GL identity (key=value lines: tools/device.py) */
    char *egl_configs;              /* property: the device's EGL configs (the real phone's: tools/egl-configs.py) */
    volatile uint32_t *frame_seq;   /* its mapping: [0] magic, [1] sequence (odd while writing), [2] width,
                                       [3] height, [4] 1 = the pixels at byte 4096 are the screen */
    uint8_t *hframe;                /* the host-composed screen (syborg_gl_frame): what the display shows */
    uint32_t hfW, hfH;
    size_t hfCap;
    bool hfOn;
    uint32_t msaa;                  /* property (runtime): samples wanted for OpenVG surfaces */
    uint32_t msaa_applied;          /* the value `samples` was last computed from */
    int filter;                     /* property (runtime) "filter": 0 auto, 1 nearest, 2 linear */
    bool compose_host;              /* property (runtime) "compose": host (default) or guest */
    uint32_t buf, len, r_out, r_outlen, result;    /* registers (the kernel's EXEC path; KICK: SyglKick) */
    GlExec exv;                     /* the vCPU's execution context (kicks and EXEC) */
    GlExec exm;                     /* the main loop's (frame timer, reset) */
    bool thread;                    /* property "thread": GL on its own thread (phase 5); off: inline */
    QemuThread th;
    QemuMutex jlock;                /* the job queue */
    QemuCond jwork, jdone;
    struct GlJob *jhead, *jtail;
    int jqueued;                    /* async jobs waiting (backpressure) */
    bool worker_up;
    QemuMutex frame_lock;           /* hframe: written by GL (worker), read by syborg-fb (main loop) */
    QemuMutex cap_lock;             /* the GPU capture/journal (syborg_gl_capture.h) */
    uint64_t st_async_jobs, st_sync_jobs;
    char *present;                  /* property: "frame" (read back for the window/frame file) or "window"
                                       (Android: straight into the app's window, syborg_gl_set_window) */
    void *win;                      /* the window (ANativeWindow*, the GL thread's) and its surface */
    EGLSurface wsurf;
    EGLConfig cfg;                  /* the device context's config (window-capable on Android) */
    uint64_t st_presents;
    uint32_t gpu_mem_mb;            /* property "gpu-memory-mb": the phone's graphics memory (profile [gl]) */
    int es3;                        /* GLES 3 context: multisampling, row length */
    int has_minmax;                 /* GL_MIN/GL_MAX blend equations (ES3 or EXT_blend_minmax) */
    int has_ds;                     /* packed depth/stencil (ES3 or OES_packed_depth_stencil) */
    uint64_t glerrors;              /* GL errors seen (logged the first few) */
    /* statistics (SYBORG_GL_STATS=1 prints them every 5 s; the `stats` property later) */
    uint64_t st_kicks, st_kick_ns, st_compose, st_compose_ns, st_read_ns, st_fills, st_dropped;
    uint64_t st_present_ns, st_swap_ns, st_layers;   /* SYBORG_GL_STATS: compose's present, its swap; layers drawn */
    uint64_t st_mc_in_ns, st_after_ns, st_mc_out_ns; /* present: MakeCurrent onto the window, after_swap, back */
    uint64_t st_vg2, st_egl;        /* OpenVG and EGL calls (phase 3: calls per kick) */
    uint64_t st_in_direct, st_in_copied;   /* GLES input bytes read in place / copied (phase 4) */
    struct { uint8_t *p; size_t cap, used; } tmp[8];  /* per-call scratch arena (gl_tmp), kept across kicks */
    int ntmp, tmpcur;
    uint64_t st_end[160];           /* kicks ended by VG fn (0..127) and EGL fn (128 + fn), SYBORG_GL_STATS */
    uint64_t st_last_print;
    GLint samples;                  /* OpenVG surfaces' samples (0: single-sampled) */
    int ready;                      /* 0 not tried, 1 ok, -1 failed */
    EGLDisplay dpy;
    EGLContext ctx;
    GLuint prog, vbo;
    GLuint vgProg;                  /* OpenVG: solid paint (src/khr, vg-host.md) */
    GLint vgSize, vgColor, vgKind, vgMode, vgM0, vgM1, vgM2, vgImgSize, vgTex;
    GLint vgG, vgR, vgSpread, vgRamp, vgCT, vgCTs, vgCTb, vgBlend, vgDst;
    /* the paint shader specialised per (kind 0..4, colour transform 0/1, shader blend 0..3), made on first use: the
       generic one branches on uniforms and PowerVR SGX530 (Nokia N9, 2026-12-02) ran every branch for every pixel,
       ~100 ms per fill; the stencil pass needs no paint at all (vgStencil) */
    struct VgProgVar { GLuint prog; GLint loc[18]; } vgVar[5][2][4][3][5];   /* kind, ct, blend, affine, mode (vg_variant) */
    GLint vgGen[18];                /* the generic program's locations */
    GLuint vgStencil;
    GLint vgStencilSize;
    GLuint rampTex;
    GLuint dstTex;                  /* the target's pixels for the blend modes GL cannot express (vg_fill) */
    uint8_t ramp[RAMP_N * 4];
    GLuint cpProg;                  /* composition */
    GLint cpSize, cpTex, cpFmt, cpAlpha, cpRGBOut;
    struct { GLuint prog; GLint size, tex, alpha; } cpVar[7][2];   /* cp_use: per format and RGB out */
    uint32_t *lastComp;             /* the last SYGL_COMPOSE's words (compose_direct: re-presents, screenshots) */
    size_t lastCompN, lastCompCap;
    GLuint scrFbo, scrTex;
    uint32_t scrW, scrH;
    GlScan scan[MAX_SCAN];
    uint8_t *cpix;                  /* composition scratch */
    uint8_t *upk;                   /* a layer's rows packed for one upload (GLES 2: no row length) */
    /* asynchronous frame read-back (GLES 3): compose reads into a PBO with a fence and returns;
       a timer on the main loop writes the frame into guest RAM when the GPU is done */
    GLuint pbo;
    GLsync fence;
    int pending;                    /* a frame in the PBO not yet written */
    uint32_t pW, pH, pStride;
    QEMUTimer *rb_timer;
    uint64_t st_async, st_async_wait;
    size_t cpixcap;
    size_t upkcap;
    float *vgv;                     /* vertex scratch for fills */
    size_t vgvcap;
    GLint uSize, uTexOn, uHasRGB, uHasA, uEnv, uEnvColor, uAlphaFunc, uAlphaRef, uFog, uFogColor;
    GHashTable *surfs, *texs;       /* (owner << 32 | id/key) -> GlSurf* / GlTex* (owned) */
    uint8_t *pix;                   /* read-back scratch */
    size_t pixcap;
    uint8_t *pix2;                  /* GL2 read-back as RGBA before converting (syborg_gl2.h) */
    size_t pix2cap;
    int gl2_readconv;               /* converted GL2 read-backs logged */
    int gl2_fb0_logs;               /* refused GL2 attachments to framebuffer 0 logged */
    uint64_t draws, tris;
    /* authority (docs/gpu-boundary-roadmap.md phase 1) */
    uint32_t kpid, kflags;          /* SYGL_REG_PID / FLAGS: the kernel's, for its next run or BIND */
    uint32_t bind_result;           /* SYGL_REG_BIND read */
    GHashTable *binds;              /* user TTBR0 -> SyglBind* (owned) */
    GHashTable *budgets;            /* owner -> int[BUDGET_N] (owned): its objects now */
    uint64_t refused;               /* refusals (logged the first ones) */
};

/* phase 5: may this thread call GL? Thread off (property "thread"): every thread, as before (the vCPU and,
   with the vCPUs stopped or between kicks, the main loop); on: the GL worker only */
static bool gl_here(SyborgGlState *s)
{
    return !s->worker_up || qemu_thread_is_self(&s->th);
}

typedef struct GlJob {
    int kind;
    GlExec ex;                          /* the execution the job runs in */
    size_t from, to;                    /* command words */
    uint32_t result;
    bool sync, done;
    uint32_t *own;                      /* a queued job's copy of its words */
    struct GlJob *next;
} GlJob;
enum { GL_JOB_INIT, GL_JOB_OPS, GL_JOB_HOST, GL_JOB_FRAME, GL_JOB_RESET, GL_JOB_WINDOW };
#define GL_JOB_QUEUE_MAX 256            /* queued jobs before the producer waits (backpressure) */
static uint32_t gl_job_run(SyborgGlState *s, GlJob *j);

/* the vCPU whose memory the running commands use: this thread's, or the one parked waiting for a worker job.
   Invariant (review M1): the worker uses a vCPU's MMU (probe_access_full_mmu: TLB lookups and fills) only
   for a synchronous job, while that vCPU is blocked in gl_job_run holding the BQL, and the machine has one
   vCPU; nothing else touches that CPU's TLB meanwhile. A second vCPU, or a QEMU whose TLB code asserts
   the owning thread (DEBUG_TLB), needs the guest spans resolved on the vCPU before the job is queued. */
static CPUState *gl_cpu(void)
{
    return current_cpu ? current_cpu : (gl_ex ? gl_ex->cpu : NULL);
}

static EGLConfig gl2_cfg;               /* OpenGL ES 2 contexts (syborg_gl2.h) are made with this config */

static const char *vs_src =
    "attribute vec3 aPos; attribute vec4 aCol; attribute vec4 aTex;\n"   /* aTex = iw, s/w, t/w, fog */
    "uniform vec2 uSize;\n"
    "varying vec4 vCol; varying vec2 vST; varying float vFog;\n"
    "void main() {\n"
    "  float w = 1.0 / max(aTex.x, 1e-20);\n"
    "  vec3 ndc = vec3(aPos.x / uSize.x * 2.0 - 1.0, aPos.y / uSize.y * 2.0 - 1.0, aPos.z * 2.0 - 1.0);\n"
    "  gl_Position = vec4(ndc * w, w);\n"   /* perspective-correct interpolation, as sygl does */
    "  vCol = aCol / 255.0; vST = aTex.yz * w; vFog = aTex.w / 255.0;\n"
    "}\n";

/* GLES 1.1 texture environments (table 3.15/3.16 of the ES 1.1 spec), alpha test, fog */
static const char *fs_src =
    "precision mediump float;\n"
    "uniform sampler2D uTex; uniform int uTexOn, uHasRGB, uHasA, uEnv, uAlphaFunc, uFog;\n"
    "uniform vec4 uEnvColor; uniform float uAlphaRef; uniform vec3 uFogColor;\n"
    "varying vec4 vCol; varying vec2 vST; varying float vFog;\n"
    "void main() {\n"
    "  vec4 c = vCol;\n"
    "  if (uTexOn == 1) {\n"
    "    vec4 t = texture2D(uTex, vST).bgra;\n"       /* words 0xAARRGGBB uploaded as bytes */
    "    if (uEnv == 0) { if (uHasRGB == 1) c.rgb = t.rgb; if (uHasA == 1) c.a = t.a; }\n"
    "    else if (uEnv == 1) { if (uHasRGB == 1) c.rgb *= t.rgb; if (uHasA == 1) c.a *= t.a; }\n"
    "    else if (uEnv == 2) { if (uHasRGB == 1) c.rgb = mix(c.rgb, t.rgb, uHasA == 1 ? t.a : 1.0); }\n"
    "    else if (uEnv == 3) { if (uHasRGB == 1) c.rgb = mix(c.rgb, uEnvColor.rgb, t.rgb);\n"
    "                          if (uHasA == 1) c.a *= t.a; }\n"
    "    else { if (uHasRGB == 1) c.rgb = min(c.rgb + t.rgb, 1.0); if (uHasA == 1) c.a *= t.a; }\n"
    "  }\n"
    "  if (uAlphaFunc >= 0) {\n"
    "    float a = floor(clamp(c.a, 0.0, 1.0) * 255.0 + 0.5);\n"
    "    bool pass = uAlphaFunc == 7 || (uAlphaFunc == 1 && a < uAlphaRef) || (uAlphaFunc == 2 && a == uAlphaRef)\n"
    "      || (uAlphaFunc == 3 && a <= uAlphaRef) || (uAlphaFunc == 4 && a > uAlphaRef)\n"
    "      || (uAlphaFunc == 5 && a != uAlphaRef) || (uAlphaFunc == 6 && a >= uAlphaRef);\n"
    "    if (!pass) discard;\n"
    "  }\n"
    "  if (uFog == 1) c.rgb = mix(uFogColor, c.rgb, vFog);\n"
    "  gl_FragColor = c;\n"
    "}\n";

static int gl_has_minmax = 1;           /* SyborgGlState.has_minmax, for vg_blend */

static GLuint compile(GLenum type, const char *src)
{
    GLuint s = glCreateShader(type);
    GLint ok = 0;
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetShaderInfoLog(s, sizeof(log), NULL, log);
        error_report("syborg-gl: shader: %s", log);
    }
    return s;
}

/* the OpenVG paint program's sources (gl_init_now) and its uniforms, in the order of SyborgGlState's vg* fields */
static const char *VgVs, *VgFs;
static const char *const VgUniforms[18] = { "uSize", "uColor", "uKind", "uMode", "uM0", "uM1", "uM2", "uImgSize", "uTex",
                                            "uG", "uR", "uSpread", "uRamp", "uCT", "uCTs", "uCTb", "uBlend", "uDst" };

static void vg_locs(GLuint prog, GLint *loc)
{
    for (int i = 0; i < 18; i++) {
        loc[i] = glGetUniformLocation(prog, VgUniforms[i]);   /* -1 for one a variant has as a constant: no-op */
    }
}

/* the vg* uniform locations the fill code sets are the bound program's */
static void vg_apply(SyborgGlState *s, const GLint *l)
{
    s->vgSize = l[0]; s->vgColor = l[1]; s->vgKind = l[2]; s->vgMode = l[3]; s->vgM0 = l[4]; s->vgM1 = l[5];
    s->vgM2 = l[6]; s->vgImgSize = l[7]; s->vgTex = l[8]; s->vgG = l[9]; s->vgR = l[10]; s->vgSpread = l[11];
    s->vgRamp = l[12]; s->vgCT = l[13]; s->vgCTs = l[14]; s->vgCTb = l[15]; s->vgBlend = l[16]; s->vgDst = l[17];
}

/* the paint program for this fill: kind (0 colour, 1 image, 2 pattern, 3 linear, 4 radial), colour transform, shader
   blend, affine (0 no: the paint coordinate per pixel; 1 a varying; 2 a varying and the fill inside the image: no
   bounds test) and mode (image mode, pattern tiling or gradient spread as a constant; 4: a uniform); made on first
   use (SYBORG_GL_VG_GENERIC=1: the generic program, as before).
   N9 2026-12-02 (tools/hosted/n9/fillprobe.c on the SGX530, a full 360x640 image pass): the image paint with the
   coordinate per pixel, its bounds test with discard and a branch on the mode uniform ran at 8.5 Mpx/s (27 ms per
   pass, ALF's canvas copy every frame); a varying read as it is without the branch at 155-186 Mpx/s. The branch on a
   uniform alone made 155 -> 24. */
static void vg_variant(SyborgGlState *s, int kind, int ct, int blend, int affine, int mode, int w, int h)
{
    static int generic = -1;
    if (generic < 0) {
        generic = getenv("SYBORG_GL_VG_GENERIC") != NULL;
    }
    static int nofast = -1;
    if (nofast < 0) {
        nofast = getenv("SYBORG_GL_VG_NO_FASTP") != NULL;   /* the paint coordinate per pixel, the mode a uniform */
    }
    if (nofast || kind == 0 || affine < 0 || affine > 2) {
        affine = 0;
    }
    if (nofast || mode < 0 || mode > 3 || kind == 0) {
        mode = 4;
    }
    if (generic || kind < 0 || kind > 4 || blend < 0 || blend > 3) {
        glUseProgram(s->vgProg);
        vg_apply(s, s->vgGen);
    } else {
        struct VgProgVar *v = &s->vgVar[kind][ct ? 1 : 0][blend][affine][mode];
        if (!v->prog) {
            char head[192];
            int o = snprintf(head, sizeof(head), "#define KIND %d\n#define CT %d\n#define BLEND %d\n", kind, ct ? 1 : 0,
                             blend);
            if (affine) {
                o += snprintf(head + o, sizeof(head) - o, "#define FASTP 1\n%s", affine == 2 ? "#define INSIDE 1\n" : "");
            }
            if (mode < 4) {
                snprintf(head + o, sizeof(head) - o, kind >= 3 ? "#define SPREAD %d\n" : "#define MODE %d\n", mode);
            }
            const char *src[2] = { head, VgFs };
            const char *vsrc[2] = { head, VgVs };
            GLuint f = glCreateShader(GL_FRAGMENT_SHADER), vs = glCreateShader(GL_VERTEX_SHADER);
            GLint ok = 0;
            glShaderSource(vs, 2, vsrc, NULL);
            glCompileShader(vs);
            glGetShaderiv(vs, GL_COMPILE_STATUS, &ok);
            if (!ok) {
                char log[1024];
                glGetShaderInfoLog(vs, sizeof(log), NULL, log);
                error_report("syborg-gl: OpenVG paint variant %d/%d/%d/%d/%d vertex: %s", kind, ct, blend, affine, mode, log);
            }
            glShaderSource(f, 2, src, NULL);
            glCompileShader(f);
            glGetShaderiv(f, GL_COMPILE_STATUS, &ok);
            if (!ok) {
                char log[1024];
                glGetShaderInfoLog(f, sizeof(log), NULL, log);
                error_report("syborg-gl: OpenVG paint variant %d/%d/%d/%d/%d: %s", kind, ct, blend, affine, mode, log);
            }
            v->prog = glCreateProgram();
            glAttachShader(v->prog, vs);
            glAttachShader(v->prog, f);
            glBindAttribLocation(v->prog, 0, "aPos");
            glLinkProgram(v->prog);
            vg_locs(v->prog, v->loc);
        }
        glUseProgram(v->prog);
        vg_apply(s, v->loc);
    }
    glUniform2f(s->vgSize, w, h);
}

/* the composition/copy program for a format (uFmt values) and RGB out (into a window), with size, texture unit 0 and
   alpha 1 set; s->cpAlpha is then the bound program's. Per format: a branch on a uniform runs per pixel on the
   PowerVR SGX530 (N9 2026-12-02, tools/hosted/n9/fillprobe.c: 155 -> 24 Mpx/s); SYBORG_GL_CP_GENERIC=1: one program
   with the format as a uniform, as before. */
static const char *CpVs, *CpFs;
static void cp_use(SyborgGlState *s, int fmt, int rgbout, float w, float h)
{
    static int generic = -1;
    if (generic < 0) {
        generic = getenv("SYBORG_GL_CP_GENERIC") != NULL;
    }
    rgbout = rgbout ? 1 : 0;
    if (generic || fmt < 0 || fmt > 6) {
        glUseProgram(s->cpProg);
        s->cpAlpha = glGetUniformLocation(s->cpProg, "uAlpha");
        glUniform1i(s->cpFmt, fmt);
        glUniform1i(s->cpRGBOut, rgbout);
        glUniform2f(s->cpSize, w, h);
        glUniform1i(s->cpTex, 0);
        glUniform1f(s->cpAlpha, 1);
        return;
    }
    typeof(s->cpVar[0][0]) *v = &s->cpVar[fmt][rgbout];
    if (!v->prog) {
        char head[64];
        snprintf(head, sizeof(head), "#define FMT %d\n#define RGBOUT %d\n", fmt, rgbout);
        const char *src[2] = { head, CpFs };
        GLuint f = glCreateShader(GL_FRAGMENT_SHADER);
        GLint ok = 0;
        glShaderSource(f, 2, src, NULL);
        glCompileShader(f);
        glGetShaderiv(f, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char log[1024];
            glGetShaderInfoLog(f, sizeof(log), NULL, log);
            error_report("syborg-gl: composition variant %d/%d: %s", fmt, rgbout, log);
        }
        v->prog = glCreateProgram();
        glAttachShader(v->prog, compile(GL_VERTEX_SHADER, CpVs));
        glAttachShader(v->prog, f);
        glBindAttribLocation(v->prog, 0, "aPos");
        glBindAttribLocation(v->prog, 1, "aUV");
        glLinkProgram(v->prog);
        v->size = glGetUniformLocation(v->prog, "uSize");
        v->tex = glGetUniformLocation(v->prog, "uTex");
        v->alpha = glGetUniformLocation(v->prog, "uAlpha");
    }
    glUseProgram(v->prog);
    s->cpAlpha = v->alpha;
    glUniform2f(v->size, w, h);
    glUniform1i(v->tex, 0);
    glUniform1f(v->alpha, 1);
}

static int gl_init_now(SyborgGlState *s);
static int gl_job_init(SyborgGlState *s);

/* the host GL, set up on first use: on the GL worker when it runs (phase 5) */
static int gl_init(SyborgGlState *s)
{
    if (s->ready) {
        return s->ready > 0;
    }
    return gl_here(s) ? gl_init_now(s) : gl_job_init(s);
}

static int gl_init_now(SyborgGlState *s)
{
    if (s->ready) {
        return s->ready > 0;
    }
    s->ready = -1;
    if (s->backend && strcmp(s->backend, "host") != 0) {
        return 0;
    }
#ifdef __ANDROID__
    /* Android (android/): the system's display; contexts are made current without a surface
       (EGL_KHR_surfaceless_context) and the config also suits the app's window (present=window) */
    s->dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (s->dpy == EGL_NO_DISPLAY || !eglInitialize(s->dpy, NULL, NULL)) {
        warn_report("syborg-gl: no EGL display: software rendering in the guest");
        return 0;
    }
#else
    /* client extensions only: epoxy aborts on EGL 1.5 entry points before a display exists */
    if (!epoxy_has_egl_extension(EGL_NO_DISPLAY, "EGL_EXT_platform_base") ||
        !epoxy_has_egl_extension(EGL_NO_DISPLAY, "EGL_MESA_platform_surfaceless")) {
        warn_report("syborg-gl: no surfaceless EGL platform: software rendering in the guest");
        return 0;
    }
    s->dpy = syborg_gl_ext_dpy ? syborg_gl_ext_dpy
             : eglGetPlatformDisplayEXT(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    if (s->dpy == EGL_NO_DISPLAY || !eglInitialize(s->dpy, NULL, NULL)) {
        warn_report("syborg-gl: no surfaceless EGL display: software rendering in the guest");
        return 0;
    }
#endif
    eglBindAPI(EGL_OPENGL_ES_API);
    /* SYBORG_GL_ES2=1: GLES 2 even where 3 exists (the paths of GLES 2-only GPUs, e.g. the N9's SGX530, tested on a PC) */
    for (int v = getenv("SYBORG_GL_ES2") ? 2 : 3; v >= 2 && (s->ctx == EGL_NO_CONTEXT || !s->ctx); v--) {
        const EGLint cattr[] = { EGL_RENDERABLE_TYPE, v == 3 ? EGL_OPENGL_ES3_BIT : EGL_OPENGL_ES2_BIT,
#ifdef __ANDROID__
                                 EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT, EGL_RED_SIZE, 8,
                                 EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
#endif
                                 EGL_NONE };
        EGLConfig cfg = NULL;
        EGLint n = 0;
        if (syborg_gl_ext_cfg) {        /* present=kms: the server's scan-out-capable config */
            EGLint rt = 0;
            eglGetConfigAttrib(s->dpy, syborg_gl_ext_cfg, EGL_RENDERABLE_TYPE, &rt);
            if (rt & (v == 3 ? EGL_OPENGL_ES3_BIT : EGL_OPENGL_ES2_BIT)) {
                cfg = syborg_gl_ext_cfg;
                n = 1;
            }
        } else
        eglChooseConfig(s->dpy, cattr, &cfg, 1, &n);
        const EGLint xattr[] = { EGL_CONTEXT_CLIENT_VERSION, v, EGL_NONE };
        s->ctx = eglCreateContext(s->dpy, n ? cfg : EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, xattr);
        gl2_cfg = n ? cfg : EGL_NO_CONFIG_KHR;     /* OpenGL ES 2 contexts share with this one */
        s->cfg = gl2_cfg;
        if (s->ctx != EGL_NO_CONTEXT && !eglMakeCurrent(s->dpy, syborg_gl_nosurf, syborg_gl_nosurf, s->ctx)) {
            eglDestroyContext(s->dpy, s->ctx);
            s->ctx = EGL_NO_CONTEXT;
        }
        s->es3 = v == 3 && s->ctx != EGL_NO_CONTEXT;
    }
    if (s->ctx == EGL_NO_CONTEXT) {
        warn_report("syborg-gl: no GLES context: software rendering in the guest");
        return 0;
    }
    {   /* what a GLES 2 context may lack (GLES 3 has both) */
        const char *ext = (const char *)glGetString(GL_EXTENSIONS);
        s->has_minmax = s->es3 || (ext && strstr(ext, "GL_EXT_blend_minmax"));
        s->has_ds = s->es3 || (ext && strstr(ext, "GL_OES_packed_depth_stencil"));
        gl_has_minmax = s->has_minmax;
        if (!s->has_ds) {
            warn_report("syborg-gl: no packed depth/stencil: no OpenVG fills on the host");
        }
    }
    s->msaa_applied = s->msaa;
    if (s->es3 && s->msaa) {
        GLint m = 0;
        glGetIntegerv(GL_MAX_SAMPLES, &m);
        s->samples = MIN((GLint)s->msaa, m);
        if (s->samples < 2) {
            s->samples = 0;
        }
    }
    s->prog = glCreateProgram();
    glAttachShader(s->prog, compile(GL_VERTEX_SHADER, vs_src));
    glAttachShader(s->prog, compile(GL_FRAGMENT_SHADER, fs_src));
    glBindAttribLocation(s->prog, 0, "aPos");
    glBindAttribLocation(s->prog, 1, "aCol");
    glBindAttribLocation(s->prog, 2, "aTex");
    glLinkProgram(s->prog);
    GLint ok = 0;
    glGetProgramiv(s->prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        warn_report("syborg-gl: shader link failed: software rendering in the guest");
        return 0;
    }
    glUseProgram(s->prog);
#define U(n) s->n = glGetUniformLocation(s->prog, #n)
    U(uSize); U(uTexOn); U(uHasRGB); U(uHasA); U(uEnv); U(uEnvColor); U(uAlphaFunc); U(uAlphaRef);
    U(uFog); U(uFogColor);
#undef U
    glUniform1i(glGetUniformLocation(s->prog, "uTex"), 0);
    glGenBuffers(1, &s->vbo);
    gls_stream_vbo = s->vbo;            /* its streamed uploads go round a ring (gls_buffer_data) */
    glBindBuffer(GL_ARRAY_BUFFER, s->vbo);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glEnableVertexAttribArray(2);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glEnable(GL_SCISSOR_TEST);
    {   /* OpenVG: positions in surface pixels (GL orientation), a premultiplied colour */
        /* FASTP (an affine paint, vg_variant): the paint coordinate as a varying (image and pattern: already in texture
           coordinates, so the fragment shader reads the texture with it as it is). aPos at a pixel centre is
           gl_FragCoord.xy there (viewport = the surface), and an affine map interpolates exactly. */
        static const char *vvs = "attribute vec2 aPos; uniform vec2 uSize;\n"
            "#ifdef FASTP\nuniform vec3 uM0, uM1; uniform vec2 uImgSize; varying vec2 vP;\n#endif\n"
            "void main() { gl_Position = vec4(aPos / uSize * 2.0 - 1.0, 0.0, 1.0);\n"
            "#ifdef FASTP\n"
            "  vec3 q = vec3(aPos, 1.0); vP = vec2(dot(uM0, q), dot(uM1, q));\n"
            "#if KIND == 1 || KIND == 2\n  vP = vP / uImgSize;\n#endif\n"
            "#endif\n"
            "}\n";
        /* paint: 0 colour; 1 image draw (mode 0 normal, 1 multiply, 2 stencil); 2 pattern (mode =
           tiling 0 fill, 1 pad, 2 repeat, 3 reflect). uM0..2: surface (pixel centres) -> image */
        static const char *vfs = "precision highp float;\n"
            "#ifndef KIND\nuniform int uKind;\n#define KIND uKind\n#endif\n"
            "#ifndef CT\nuniform int uCT;\n#define CT uCT\n#endif\n"
            "#ifndef BLEND\nuniform int uBlend;\n#define BLEND uBlend\n#endif\n"
            "#ifndef MODE\nuniform int uMode;\n#define MODE uMode\n#endif\n"
            "#ifndef SPREAD\nuniform int uSpread;\n#define SPREAD uSpread\n#endif\n"
            "#ifdef FASTP\nvarying vec2 vP;\n#endif\n"
            "uniform vec4 uColor; uniform vec3 uM0, uM1, uM2;\n"
            "uniform vec2 uImgSize; uniform sampler2D uTex;\n"
            "uniform vec4 uG; uniform float uR; uniform sampler2D uRamp;\n"
            "uniform vec4 uCTs, uCTb;\n"
            "uniform sampler2D uDst; uniform vec2 uSize;\n"
            "vec4 ct(vec4 c) {\n"
            "  if (CT == 0) return c;\n"
            "  vec4 u = c.a > 0.0 ? vec4(c.rgb / c.a, c.a) : vec4(0.0);\n"
            "  u = clamp(u * uCTs + uCTb, 0.0, 1.0); return vec4(u.rgb * u.a, u.a);\n"
            "}\n"
            "vec4 paint() {\n"
            "  if (KIND == 0) { return uColor; }\n"
            "#ifdef FASTP\n"
            "  vec3 p = vec3(vP, 1.0);\n"
            "#else\n"
            "  vec3 q = vec3(gl_FragCoord.xy, 1.0);\n"
            "  vec3 p = vec3(dot(uM0, q), dot(uM1, q), dot(uM2, q));\n"
            "#endif\n"
            "  if (KIND >= 3) {\n"                 /* gradients, as the RI's PixelPipe */
            "    float g = 1.0;\n"
            "    if (KIND == 3) {\n"               /* uG = p0, p1 */
            "      vec2 u = uG.zw - uG.xy; float uu = dot(u, u);\n"
            "      if (uu > 0.0) g = dot(p.xy - uG.xy, u) / uu;\n"
            "    } else if (uR > 0.0) {\n"          /* uG = centre, focal point - centre (clamped) */
            "      vec2 fp = uG.zw, pp = p.xy - uG.xy, d = pp - fp;\n"
            "      float D = -1.0 / (dot(fp, fp) - uR * uR), cr = pp.x * fp.y - pp.y * fp.x;\n"
            "      g = (dot(fp, d) + sqrt(max(uR * uR * dot(d, d) - cr * cr, 0.0))) * D;\n"
            "    }\n"
            "    if (SPREAD == 0) g = clamp(g, 0.0, 1.0);\n"
            "    else if (SPREAD == 1) g = fract(g);\n"
            "    else { g = mod(g, 2.0); g = g < 1.0 ? g : 2.0 - g; }\n"
            "    return texture2D(uRamp, vec2((g * 1023.0 + 0.5) / 1024.0, 0.5));\n"
            "  }\n"
            "#ifdef FASTP\n"
            "  vec2 t = vP;\n"
            "#else\n"
            "  vec2 t = p.xy / p.z / uImgSize;\n"
            "#endif\n"
            /* INSIDE: the fill's box maps inside the image (vg_variant): no bounds test, no discard */
            "#ifdef INSIDE\n"
            "  bool outside = false;\n"
            "#else\n"
            "  bool outside = t.x < 0.0 || t.y < 0.0 || t.x > 1.0 || t.y > 1.0;\n"
            "#endif\n"
            "  if (KIND == 1) {\n"
            "#ifndef INSIDE\n"
            "    if (outside) discard;\n"
            "#endif\n"
            "    vec4 c = texture2D(uTex, t);\n"
            "    if (MODE == 1) c = c * uColor; else if (MODE == 2) c = uColor * c.a;\n"
            "    return c;\n"
            "  }\n"
            "  if (MODE == 0) { if (outside) { return uColor; } }\n"
            "  else if (MODE == 1) t = clamp(t, 0.0, 1.0);\n"
            "  else if (MODE == 2) t = fract(t);\n"
            "  else t = 1.0 - abs(mod(t, 2.0) - 1.0);\n"
            "  return texture2D(uTex, t);\n"
            "}\n"
            /* uBlend 1 multiply, 2 darken, 3 lighten: OpenVG's premultiplied formulas against a copy of the
               target (uDst), exact for a translucent target too; GL blending is off then */
            "vec4 blend(vec4 s) {\n"
            "  if (BLEND == 0) return s;\n"
            "  vec4 d = texture2D(uDst, gl_FragCoord.xy / uSize);\n"
            "  vec3 a = s.rgb + d.rgb * (1.0 - s.a), b = d.rgb + s.rgb * (1.0 - d.a);\n"
            "  vec3 c = BLEND == 1 ? s.rgb * (1.0 - d.a) + d.rgb * (1.0 - s.a) + s.rgb * d.rgb\n"
            "         : BLEND == 2 ? min(a, b) : max(a, b);\n"
            "  return vec4(c, s.a + d.a * (1.0 - s.a));\n"
            "}\n"
            "void main() { gl_FragColor = blend(ct(paint())); }\n";
        VgVs = vvs;
        VgFs = vfs;
        GLuint v = compile(GL_VERTEX_SHADER, vvs), f = compile(GL_FRAGMENT_SHADER, vfs);
        s->vgProg = glCreateProgram();
        glAttachShader(s->vgProg, v);
        glAttachShader(s->vgProg, f);
        glBindAttribLocation(s->vgProg, 0, "aPos");
        glLinkProgram(s->vgProg);
        s->vgSize = glGetUniformLocation(s->vgProg, "uSize");
        s->vgColor = glGetUniformLocation(s->vgProg, "uColor");
        s->vgKind = glGetUniformLocation(s->vgProg, "uKind");
        s->vgMode = glGetUniformLocation(s->vgProg, "uMode");
        s->vgM0 = glGetUniformLocation(s->vgProg, "uM0");
        s->vgM1 = glGetUniformLocation(s->vgProg, "uM1");
        s->vgM2 = glGetUniformLocation(s->vgProg, "uM2");
        s->vgImgSize = glGetUniformLocation(s->vgProg, "uImgSize");
        s->vgTex = glGetUniformLocation(s->vgProg, "uTex");
        s->vgG = glGetUniformLocation(s->vgProg, "uG");
        s->vgR = glGetUniformLocation(s->vgProg, "uR");
        s->vgSpread = glGetUniformLocation(s->vgProg, "uSpread");
        s->vgRamp = glGetUniformLocation(s->vgProg, "uRamp");
        s->vgCT = glGetUniformLocation(s->vgProg, "uCT");
        s->vgCTs = glGetUniformLocation(s->vgProg, "uCTs");
        s->vgCTb = glGetUniformLocation(s->vgProg, "uCTb");
        s->vgBlend = glGetUniformLocation(s->vgProg, "uBlend");
        s->vgDst = glGetUniformLocation(s->vgProg, "uDst");
        vg_locs(s->vgProg, s->vgGen);
        {
            static const char *sfs = "precision mediump float;\nvoid main() { gl_FragColor = vec4(0.0); }\n";
            GLuint sv = compile(GL_VERTEX_SHADER, vvs), sf = compile(GL_FRAGMENT_SHADER, sfs);
            s->vgStencil = glCreateProgram();
            glAttachShader(s->vgStencil, sv);
            glAttachShader(s->vgStencil, sf);
            glBindAttribLocation(s->vgStencil, 0, "aPos");
            glLinkProgram(s->vgStencil);
            s->vgStencilSize = glGetUniformLocation(s->vgStencil, "uSize");
        }
        glGenTextures(1, &s->dstTex);
        glBindTexture(GL_TEXTURE_2D, s->dstTex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glGenTextures(1, &s->rampTex);
        glBindTexture(GL_TEXTURE_2D, s->rampTex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, RAMP_N, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    {   /* composition: a layer's texture onto the screen, premultiplied; the screen keeps the frame
           buffer's byte order (B, G, R, A: little-endian 0xAARRGGBB words) */
        CpVs = "attribute vec2 aPos; attribute vec2 aUV; uniform vec2 uSize; varying vec2 vUV;\n"
            "void main() { gl_Position = vec4(aPos / uSize * 2.0 - 1.0, 0.0, 1.0); vUV = aUV; }\n";
        /* uFmt: 0 XRGB, 1 ARGB, 2 ARGB PRE (guest words as bytes), 3 RGB 565, 4 host image (RGBA PRE),
           5 copy as is (surf_resample: a surface's pixels into its new sample buffers), 6 host image drawn
           opaque (a layer without source alpha: its alpha ignored) */
        /* FMT, RGBOUT: constants in cp_use's variants, uniforms in the generic program */
        CpFs = "precision mediump float;\n"
            "#ifndef FMT\nuniform int uFmt;\n#define FMT uFmt\n#endif\n"
            "#ifndef RGBOUT\nuniform int uRGBOut;\n#define RGBOUT uRGBOut\n#endif\n"
            "uniform sampler2D uTex; uniform float uAlpha; varying vec2 vUV;\n"
            "void main() {\n"
            "  vec4 c = texture2D(uTex, vUV);\n"
            "  if (FMT <= 2) c = c.bgra;\n"
            "  if (FMT == 0 || FMT == 3 || FMT == 6) c.a = 1.0; else if (FMT == 1) c.rgb *= c.a;\n"
            "  gl_FragColor = FMT == 5 || RGBOUT == 1 ? c * uAlpha : (c * uAlpha).bgra;\n"   /* 1: into a window (RGB) */
            "}\n";
        s->cpProg = glCreateProgram();
        glAttachShader(s->cpProg, compile(GL_VERTEX_SHADER, CpVs));
        glAttachShader(s->cpProg, compile(GL_FRAGMENT_SHADER, CpFs));
        glBindAttribLocation(s->cpProg, 0, "aPos");
        glBindAttribLocation(s->cpProg, 1, "aUV");
        glLinkProgram(s->cpProg);
        s->cpSize = glGetUniformLocation(s->cpProg, "uSize");
        s->cpTex = glGetUniformLocation(s->cpProg, "uTex");
        s->cpFmt = glGetUniformLocation(s->cpProg, "uFmt");
        s->cpAlpha = glGetUniformLocation(s->cpProg, "uAlpha");
        s->cpRGBOut = glGetUniformLocation(s->cpProg, "uRGBOut");
    }
    info_report("syborg-gl: host GLES %d on %s (%s), OpenVG %dx MSAA", s->es3 ? 3 : 2,
                (const char *)glGetString(GL_RENDERER), (const char *)glGetString(GL_VERSION), s->samples);
    s->ready = 1;
    GlsState = s;                       /* surf_need's copy-back program (present_swap) */
    /* not current between kicks: frame_timer may use it on the main loop */
    eglMakeCurrent(s->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    return 1;
}

static inline uint64_t okey(uint32_t owner, uint32_t id)
{
    return (uint64_t)owner << 32 | id;
}

static void surf_resample(SyborgGlState *s, GlSurf *g);

static GlSurf *find_surf(SyborgGlState *s, uint32_t id)
{
    uint64_t k = okey(gl_ex->owner, id);
    GlSurf *g = id ? g_hash_table_lookup(s->surfs, &k) : NULL;
    if (g && g->want_msaa && g->samples != s->samples) {
        surf_resample(s, g);            /* the `msaa` setting changed since it was made */
    }
    return g;
}

/* the surface's GL objects (the table entry stays) */
static void surf_gl_free(GlSurf *g)
{
    glDeleteFramebuffers(1, &g->fbo);
    glDeleteTextures(1, &g->color);
    if (g->depth) {
        glDeleteRenderbuffers(1, &g->depth);
    }
    if (g->msfbo) {
        glDeleteFramebuffers(1, &g->msfbo);
        glDeleteRenderbuffers(1, &g->mscolor);
        glDeleteRenderbuffers(1, &g->msdepth);
    }
    g->fbo = g->color = g->depth = g->msfbo = g->mscolor = g->msdepth = 0;
    g->stencil = g->dirty = 0;
}

/* one more object of `kind` for the current owner: 0, or -1 when its budget is spent */
static int budget_take(SyborgGlState *s, int kind)
{
    int *b = g_hash_table_lookup(s->budgets, GUINT_TO_POINTER(gl_ex->owner));
    if (!b) {
        b = g_new0(int, BUDGET_N);
        g_hash_table_insert(s->budgets, GUINT_TO_POINTER(gl_ex->owner), b);
    }
    if (b[kind] >= budget_max[kind]) {
        if (s->refused++ < 32) {
            warn_report("syborg-gl: refused: owner %u has %d objects of kind %d", gl_ex->owner, b[kind], kind);
        }
        return -1;
    }
    b[kind]++;
    return 0;
}

static void budget_give(SyborgGlState *s, uint32_t owner, int kind)
{
    int *b = g_hash_table_lookup(s->budgets, GUINT_TO_POINTER(owner));
    if (b && b[kind] > 0) {
        b[kind]--;
    }
}

/* ---- GPU memory in use per process (EGL_NOK_resource_profiling: the host EGL answers the guest's memory
   monitor, GOOM, with it). Each surface and texture keeps the bytes counted for it; the sums per owner are
   under mem_lock: the GL thread changes them, syvg reads them on the vCPU. */
static QemuMutex mem_lock;
static GHashTable *mem_owner;           /* owner -> uint64_t* bytes (owned) */
static uint32_t mem_total_mb = 32;

static void mem_add(uint32_t owner, int64_t delta)
{
    if (!mem_owner || !delta) {
        return;
    }
    qemu_mutex_lock(&mem_lock);
    uint64_t *b = g_hash_table_lookup(mem_owner, GUINT_TO_POINTER(owner));
    if (!b) {
        b = g_new0(uint64_t, 1);
        g_hash_table_insert(mem_owner, GUINT_TO_POINTER(owner), b);
    }
    *b = delta < 0 && (uint64_t)-delta > *b ? 0 : *b + delta;
    qemu_mutex_unlock(&mem_lock);
}

/* the owner's memory is gone (OWNER_FREE; ~0: everyone, a machine reset) */
static void mem_owner_drop(uint32_t owner)
{
    if (!mem_owner) {
        return;
    }
    qemu_mutex_lock(&mem_lock);
    if (owner == ~0u) {
        g_hash_table_remove_all(mem_owner);
    } else {
        g_hash_table_remove(mem_owner, GUINT_TO_POINTER(owner));
    }
    qemu_mutex_unlock(&mem_lock);
}

uint64_t syborg_gl_mem_total(void)
{
    return (uint64_t)mem_total_mb << 20;
}

/* up to max (owner, bytes) pairs of processes using GPU memory; *used = their sum; returns how many there are */
int syborg_gl_mem_usage(uint32_t *owners, uint64_t *bytes, int max, uint64_t *used)
{
    int n = 0;
    *used = 0;
    if (!mem_owner) {
        return 0;
    }
    qemu_mutex_lock(&mem_lock);
    GHashTableIter it;
    gpointer k, v;
    g_hash_table_iter_init(&it, mem_owner);
    while (g_hash_table_iter_next(&it, &k, &v)) {
        uint64_t b = *(uint64_t *)v;
        if (!b) {
            continue;
        }
        *used += b;
        if (n < max) {
            owners[n] = GPOINTER_TO_UINT(k);
            bytes[n] = b;
        }
        n++;
    }
    qemu_mutex_unlock(&mem_lock);
    return n;
}

static void surf_free(SyborgGlState *s, GlSurf *g)
{
    if (VgPassSurf == g) {
        VgPassSurf = NULL;
    }
    if (g->undef_scan) {                /* its content goes with it: the image keeps what it shows */
        g->undef_scan->undef_surf = NULL;
        g->undef_scan = NULL;
    }
    mem_add(g->owner, -(int64_t)g->mem);
    budget_give(s, g->owner, BUDGET_SURF);
    surf_gl_free(g);
    g_hash_table_remove(s->surfs, &g->k);       /* frees g */
}

static GlTex *find_tex(SyborgGlState *s, uint32_t key)
{
    uint64_t k = okey(gl_ex->owner, key);
    return key ? g_hash_table_lookup(s->texs, &k) : NULL;
}

/* the owner's texture `key`, made (empty, no storage) if it does not exist */
/* the bound texture sampleable at any size: GLES 2 without OES_texture_npot samples a non-power-of-two texture with
   REPEAT wrapping (the default) as black. PowerVR SGX530 (Nokia N9, 2026-12-02): the 360x640 screen texture showed
   black while Mesa and Adreno sampled it. Every texture the device makes gets CLAMP_TO_EDGE. */
static void tex_clamp(void)
{
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

static GlTex *get_tex(SyborgGlState *s, uint32_t key)
{
    GlTex *t = find_tex(s, key);
    if (t || !key) {
        return t;
    }
    if (g_hash_table_size(s->texs) >= MAX_TEX) {
        qemu_log_mask(LOG_GUEST_ERROR, "syborg-gl: too many textures\n");
        return NULL;
    }
    if (budget_take(s, BUDGET_TEX)) {
        return NULL;
    }
    t = g_new0(GlTex, 1);
    t->owner = gl_ex->owner;
    t->key = key;
    t->k = okey(gl_ex->owner, key);
    glGenTextures(1, &t->tex);
    g_hash_table_insert(s->texs, &t->k, t);
    return t;
}

static void tex_free(SyborgGlState *s, GlTex *t)
{
    mem_add(t->owner, -(int64_t)t->mem);
    budget_give(s, t->owner, BUDGET_TEX);
    glDeleteTextures(1, &t->tex);
    g_hash_table_remove(s->texs, &t->k);        /* frees t */
}

static gboolean owner_surf_drop(gpointer k, gpointer v, gpointer owner)
{
    GlSurf *g = v;
    if (g->owner != *(uint32_t *)owner) {
        return FALSE;
    }
    surf_gl_free(g);
    return TRUE;
}

static gboolean owner_tex_drop(gpointer k, gpointer v, gpointer owner)
{
    GlTex *t = v;
    if (t->owner != *(uint32_t *)owner) {
        return FALSE;
    }
    glDeleteTextures(1, &t->tex);
    return TRUE;
}

/* a multisampled surface's samples -> its colour texture */
static void resolve(GlSurf *g)
{
    if (!g->msfbo || !g->dirty) {
        return;
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g->msfbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g->fbo);
    glDisable(GL_SCISSOR_TEST);
    glBlitFramebuffer(0, 0, g->w, g->h, 0, 0, g->w, g->h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glEnable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_FRAMEBUFFER, g->fbo);
    g->dirty = 0;
}

/* the single-sampled pixels, for reading */
static void bind_read(GlSurf *g)
{
    surf_need(g, 0);
    resolve(g);
    glBindFramebuffer(GL_FRAMEBUFFER, g->fbo);
    glViewport(0, 0, g->w, g->h);
}

static void tex_into_target(SyborgGlState *s, uint32_t key, uint32_t w, uint32_t h);

static void surf_make(SyborgGlState *s, uint32_t id, uint32_t w, uint32_t h, uint32_t depth)
{
    GlSurf *g = find_surf(s, id);
    GLint maxsz = 0;
    if (g && g->w == w && g->h == h) {
        return;
    }
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxsz);
    if (!id || !w || !h || w > (uint32_t)maxsz || h > (uint32_t)maxsz) {
        qemu_log_mask(LOG_GUEST_ERROR, "syborg-gl: surface %x %ux%u refused (max %d)\n", id, w, h, maxsz);
        if (g) {
            surf_free(s, g);
        }
        return;
    }
    if (g) {
        if (g->undef_scan) {            /* new storage: the old content (in the image) is not wanted back */
            g->undef_scan->undef_surf = NULL;
            g->undef_scan = NULL;
        }
        surf_gl_free(g);
        mem_add(g->owner, -(int64_t)g->mem);
        g->mem = 0;
    } else {
        if (g_hash_table_size(s->surfs) >= MAX_SURF) {
            qemu_log_mask(LOG_GUEST_ERROR, "syborg-gl: too many surfaces\n");
            return;
        }
        if (budget_take(s, BUDGET_SURF)) {
            return;
        }
        g = g_new0(GlSurf, 1);
        g->k = okey(gl_ex->owner, id);
        g_hash_table_insert(s->surfs, &g->k, g);
    }
    g->owner = gl_ex->owner; g->id = id; g->w = w; g->h = h;
    g->want_msaa = (depth & SYGL_SURF_MSAA) && (depth & SYGL_SURF_STENCIL);
    g->samples = 0;
    {   /* its GPU memory as the phone would count it: colour and depth/stencil. The host's own multisample
           buffers (the msaa setting) are not the phone's: counted, they made the guest's memory monitor
           report low graphics memory and alf fell back to software rendering (the browser's page hole lost) */
        uint64_t px = (uint64_t)w * h * 4, ds = (depth & (SYGL_SURF_DEPTH | SYGL_SURF_STENCIL)) ? px : 0;
        g->mem = px + ds;
        mem_add(g->owner, (int64_t)g->mem);
    }
    glGenTextures(1, &g->color);
    glBindTexture(GL_TEXTURE_2D, g->color);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    tex_clamp();
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glGenFramebuffers(1, &g->fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, g->fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g->color, 0);
    if ((depth & SYGL_SURF_MSAA) && (depth & SYGL_SURF_STENCIL) && s->samples) {
        /* anti-aliased OpenVG: colour and stencil samples; the texture gets the resolved pixels */
        glGenRenderbuffers(1, &g->mscolor);
        glBindRenderbuffer(GL_RENDERBUFFER, g->mscolor);
        glRenderbufferStorageMultisample(GL_RENDERBUFFER, s->samples, GL_RGBA8, w, h);
        glGenRenderbuffers(1, &g->msdepth);
        glBindRenderbuffer(GL_RENDERBUFFER, g->msdepth);
        glRenderbufferStorageMultisample(GL_RENDERBUFFER, s->samples, GL_DEPTH24_STENCIL8, w, h);
        glGenFramebuffers(1, &g->msfbo);
        glBindFramebuffer(GL_FRAMEBUFFER, g->msfbo);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, g->mscolor);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, g->msdepth);
        g->stencil = 1;
        g->dirty = 1;
        g->samples = s->samples;
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            warn_report("syborg-gl: multisampled surface %ux%u incomplete: no anti-aliasing", w, h);
            glDeleteFramebuffers(1, &g->msfbo);
            glDeleteRenderbuffers(1, &g->mscolor);
            glDeleteRenderbuffers(1, &g->msdepth);
            g->msfbo = g->mscolor = g->msdepth = 0;
            g->stencil = 0;
            glBindFramebuffer(GL_FRAMEBUFFER, g->fbo);
            depth &= ~SYGL_SURF_MSAA;
        }
    }
    /* SYGL_SURF_ADOPT (2026-11-28, Pixel 3a: alf makes ~18 image render targets a second, each a full-size texture
       copy in and out): the image's texture storage becomes the colour buffer, the texture a new empty object */
    GlTex *adopt = (depth & SYGL_SURF_ADOPT) && (id & 1) ? find_tex(s, id & ~1u) : NULL;
    if (adopt && adopt->w == w && adopt->h == h && adopt->tex) {
        /* attach the adopted storage first, then delete the texture it replaces: deleting a texture still attached
           to the bound framebuffer left PowerVR SGX's driver with a dangling attachment record, and a later
           glBindTexture crashed in it (Nokia N9 2026-12-02; Mesa takes either order) */
        GLuint old = g->color;
        g->color = adopt->tex;
        glGenTextures(1, &adopt->tex);
        adopt->gen = 0;
        glBindFramebuffer(GL_FRAMEBUFFER, g->fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g->color, 0);
        glDeleteTextures(1, &old);
        g->adopted = 1;
    } else {
        adopt = NULL;
    }
    if (g->msfbo) {
        /* the single-sampled framebuffer has colour only */
    } else if (depth & SYGL_SURF_STENCIL) {       /* OpenVG fills: stencil (packed with a depth buffer) */
        glGenRenderbuffers(1, &g->depth);
        glBindRenderbuffer(GL_RENDERBUFFER, g->depth);
        glRenderbufferStorage(GL_RENDERBUFFER, s->has_ds ? GL_DEPTH24_STENCIL8_OES : GL_DEPTH_COMPONENT16, w, h);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, g->depth);
        if (s->has_ds) {
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, g->depth);
        }
        g->stencil = s->has_ds;     /* no stencil: vg_fill skips the surface (logged at init) */
    } else if (depth) {
        glGenRenderbuffers(1, &g->depth);
        glBindRenderbuffer(GL_RENDERBUFFER, g->depth);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, w, h);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, g->depth);
    }
    /* a new EGL surface's content is undefined; the guest's software buffers start black */
    glBindFramebuffer(GL_FRAMEBUFFER, g->fbo);
    glViewport(0, 0, w, h);
    glScissor(0, 0, w, h);
    glColorMask(1, 1, 1, 1);
    glDepthMask(1);
    glClearColor(0, 0, 0, 0);
    glClearDepthf(1.0f);
    glStencilMask(0xff);
    glClearStencil(0);
    glClear((adopt ? 0 : GL_COLOR_BUFFER_BIT) | (depth && !g->msfbo ? GL_DEPTH_BUFFER_BIT : 0) |
            (g->stencil && !g->msfbo ? GL_STENCIL_BUFFER_BIT : 0));
    if (g->msfbo) {
        glBindFramebuffer(GL_FRAMEBUFFER, g->msfbo);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        if (adopt) {                /* the adopted pixels into the samples (the image's content) */
            g->dirty = 0;
            glBindFramebuffer(GL_READ_FRAMEBUFFER, g->fbo);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g->msfbo);
            glDisable(GL_SCISSOR_TEST);
            glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
            glEnable(GL_SCISSOR_TEST);
            glBindFramebuffer(GL_FRAMEBUFFER, g->msfbo);
        }
    }
    if ((depth & SYGL_SURF_ADOPT) && (id & 1) && !adopt) {
        tex_into_target(s, id & ~1u, w, h);     /* not adoptable: the copy the guest used to send */
    }
}


/* SYGL_TEX_SUB: a rectangle of an existing texture (rows of w words, GL_RGBA bytes) */
static void tex_sub(SyborgGlState *s, const uint32_t *a, size_t words)
{
    uint32_t key = a[0], x = a[1], y = a[2], w = a[3], h = a[4];
    GlTex *t = find_tex(s, key);
    if (!t || !w || !h || x + w > t->w || y + h > t->h || (size_t)w * h + 5 > words) {
        return;
    }
    glBindTexture(GL_TEXTURE_2D, t->tex);
    glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, a + 5);
}

static void tex_upload(SyborgGlState *s, const uint32_t *a, size_t words)
{
    uint32_t key = a[0], gen = a[1], w = a[2], h = a[3], y0 = a[4], rows = a[5];
    if (!w || !h || y0 + rows > h || (size_t)w * rows + 6 > words) {
        return;
    }
    GLint maxsz = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxsz);
    if (w > (uint32_t)maxsz || h > (uint32_t)maxsz) {
        qemu_log_mask(LOG_GUEST_ERROR, "syborg-gl: texture %ux%u refused (max %d)\n", w, h, maxsz);
        return;
    }
    GlTex *t = get_tex(s, key);
    if (!t) {
        return;
    }
    glBindTexture(GL_TEXTURE_2D, t->tex);
    tex_clamp();
    if (y0 == 0) {      /* a new image: (re)define it */
        t->gen = gen; t->w = w; t->h = h;
        mem_add(t->owner, (int64_t)w * h * 4 - (int64_t)t->mem);
        t->mem = (uint64_t)w * h * 4;
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    }
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, y0, w, rows, GL_RGBA, GL_UNSIGNED_BYTE, a + 6);
}

/* bind for drawing: a multisampled surface's samples (then unresolved) */
/* present_swap: the surface's content back from the scan-out image that holds it (or, full: nothing to copy, the
   caller overwrites the whole surface), then the link dropped */
static int gls_next_full;               /* the next bind_surf overwrites the whole surface (vg_fill, vg_clear) */

/* vg_fill's whole-overwrite test (outside review 2026-12-02). v: the fan's triangles (pivot, edge start, edge end; 6
   floats per edge) of a 4-edge contour. True when the edges are the sides of an axis-aligned rectangle holding the
   whole w x h surface: two horizontal edges at its top and bottom and two vertical ones at its sides, each spanning
   the full side. A diamond or any other 4-edge contour whose box covers the surface is not. */
static int vg_rect_covers(const float *v, uint32_t w, uint32_t h)
{
    float x0 = v[2], x1 = v[2], y0 = v[3], y1 = v[3];
    for (int k = 0; k < 4; k++) {
        const float *q = v + 6 * k + 2;
        x0 = MIN(x0, MIN(q[0], q[2])); x1 = MAX(x1, MAX(q[0], q[2]));
        y0 = MIN(y0, MIN(q[1], q[3])); y1 = MAX(y1, MAX(q[1], q[3]));
    }
    if (x0 > 0 || y0 > 0 || x1 < (float)w || y1 < (float)h) {
        return 0;
    }
    int top = 0, bottom = 0, left = 0, right = 0;
    for (int k = 0; k < 4; k++) {
        const float *q = v + 6 * k + 2;
        float lx = MIN(q[0], q[2]), hx = MAX(q[0], q[2]), ly = MIN(q[1], q[3]), hy = MAX(q[1], q[3]);
        if (q[1] == q[3] && lx == x0 && hx == x1) {
            top |= q[1] == y0; bottom |= q[1] == y1;
        } else if (q[0] == q[2] && ly == y0 && hy == y1) {
            left |= q[0] == x0; right |= q[0] == x1;
        } else {
            return 0;
        }
    }
    return top && bottom && left && right;
}

/* m: an image paint's surface-to-image map (3x3, row-major, as the cover pass reads it), iw x ih the image. True when
   the map is affine and every pixel centre of the w x h surface lands inside the image (its four corners suffice). */
static int vg_image_covers(const float *m, uint32_t iw, uint32_t ih, uint32_t w, uint32_t h)
{
    if (!iw || !ih || !w || !h || m[6] != 0 || m[7] != 0 || m[8] != 1) {
        return 0;
    }
    for (int k = 0; k < 4; k++) {
        float x = k & 1 ? w - 0.5f : 0.5f, y = k & 2 ? h - 0.5f : 0.5f;
        float tx = (m[0] * x + m[1] * y + m[2]) / iw, ty = (m[3] * x + m[4] * y + m[5]) / ih;
        if (!(tx >= 0 && ty >= 0 && tx <= 1 && ty <= 1)) {
            return 0;
        }
    }
    return 1;
}
static uint64_t gls_swaps, gls_restores, gls_restores_skipped;
static struct { void *at; uint64_t n; } gls_restore_from[8];   /* SYBORG_GL_STATS: who needed the content back */
static uint32_t gls_cur_op, gls_cur_a3;  /* the command being run (and, for VG_FILL: kind | blend << 8; VG_CLEAR: rects) */
static __attribute__((noinline)) void surf_need(GlSurf *g, int full)
{
    GlScan *c = g->undef_scan;
    if (!c) {
        return;
    }
    g->undef_scan = NULL;
    c->undef_surf = NULL;
    if (full) {
        gls_restores_skipped++;
        return;
    }
    SyborgGlState *s = GlsState;
    gls_restores++;
    {
        void *at = (void *)(uintptr_t)(gls_cur_op << 24 | (gls_cur_a3 & 0xffffff));
        for (int i = 0; i < 8; i++) {
            if (!gls_restore_from[i].n || gls_restore_from[i].at == at) {
                gls_restore_from[i].at = at;
                gls_restore_from[i].n++;
                break;
            }
        }
    }
    GLboolean sc = glIsEnabled(GL_SCISSOR_TEST), bl = glIsEnabled(GL_BLEND), st = glIsEnabled(GL_STENCIL_TEST);
    GLint prog = 0, a1 = 0, a2 = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &prog);
    glGetVertexAttribiv(1, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &a1);
    glGetVertexAttribiv(2, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &a2);
    glBindFramebuffer(GL_FRAMEBUFFER, g->fbo);
    glViewport(0, 0, g->w, g->h);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_STENCIL_TEST);
    glColorMask(1, 1, 1, 1);
    cp_use(s, 5, 0, g->w, g->h);        /* copy as is */
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, c->tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    float w = g->w, h = g->h;
    float q[24] = { 0, 0, 0, 0,  w, 0, 1, 0,  w, h, 1, 1,  0, 0, 0, 0,  w, h, 1, 1,  0, h, 0, 1 };
    glBindBuffer(GL_ARRAY_BUFFER, s->vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(q), q, GL_STREAM_DRAW);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glDisableVertexAttribArray(2);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, 0);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, (void *)8);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    if (!a1) glDisableVertexAttribArray(1);
    if (a2) glEnableVertexAttribArray(2);
    glUseProgram(prog);
    if (sc) glEnable(GL_SCISSOR_TEST);
    if (bl) glEnable(GL_BLEND);
    if (st) glEnable(GL_STENCIL_TEST);
}

/* a scan-out image about to change or go: the surface whose content it holds gets it back first */
static void scan_before_change(GlScan *c)
{
    if (c && c->undef_surf) {
        surf_need(c->undef_surf, 0);
    }
}

static void bind_surf(GlSurf *g)
{
    surf_need(g, gls_next_full);
    gls_next_full = 0;
    glBindFramebuffer(GL_FRAMEBUFFER, g->msfbo ? g->msfbo : g->fbo);
    gls_pass_w = g->w;
    gls_pass_h = g->h;
    if (g->msfbo) {
        g->dirty = 1;
    }
    glViewport(0, 0, g->w, g->h);
}

/* S6: guest-sized host memory: capped per call and never aborting QEMU (g_malloc does); a failure is the
   call's error, as an out-of-memory driver would give */
#define GL_ALLOC_MAX ((size_t)128 << 20)

static void *gl_try_alloc0(size_t n)
{
    return n <= GL_ALLOC_MAX ? g_try_malloc0(n ? n : 1) : NULL;
}

/* grow a scratch buffer to n bytes; -1 when it cannot be (the buffer stays as it was) */
static int gl_room(void **p, size_t *cap, size_t n)
{
    if (*cap >= n) {
        return 0;
    }
    void *q = n <= GL_ALLOC_MAX ? g_try_realloc(*p, n) : NULL;
    if (!q) {
        return -1;
    }
    *p = q;
    *cap = n;
    return 0;
}
#define GL_ROOM(p, cap, n) gl_room((void **)&(p), &(cap), (n))

/* phase 4: scratch for a GL call's copied inputs and its outputs, used as a stack: gles_call takes a mark
   and releases to it, so the arena holds one call's data and no allocation happens in steady state */
#define GL_TMP_MAX ((size_t)192 << 20)  /* all chunks together (review M3: one call cannot take 8 x 128 MB) */

static size_t gl_tmp_total(SyborgGlState *s)
{
    size_t t = 0;
    for (int i = 0; i < s->ntmp; i++) {
        t += s->tmp[i].cap;
    }
    return t;
}

static void *gl_tmp(SyborgGlState *s, size_t n)
{
    n = MAX((n + 15) & ~(size_t)15, (size_t)16);
    if (n > GL_ALLOC_MAX) {
        return NULL;
    }
    for (;;) {
        if (s->tmpcur < s->ntmp && s->tmp[s->tmpcur].cap - s->tmp[s->tmpcur].used >= n) {
            void *p = s->tmp[s->tmpcur].p + s->tmp[s->tmpcur].used;
            s->tmp[s->tmpcur].used += n;
            return p;
        }
        int nx = s->tmpcur < s->ntmp ? s->tmpcur + 1 : s->tmpcur;
        if (nx >= (int)G_N_ELEMENTS(s->tmp)) {
            return NULL;
        }
        if (nx < s->ntmp && s->tmp[nx].cap >= n) {
            s->tmpcur = nx;
            s->tmp[nx].used = 0;
            continue;
        }
        size_t cap = MAX(n, (size_t)1 << 20);
        size_t total = gl_tmp_total(s) - (nx < s->ntmp ? s->tmp[nx].cap : 0);
        if (total + cap > GL_TMP_MAX) {
            return NULL;
        }
        uint8_t *p = g_try_malloc(cap);
        if (!p) {
            return NULL;
        }
        if (nx < s->ntmp) {
            g_free(s->tmp[nx].p);
        }
        s->tmp[nx].p = p;
        s->tmp[nx].cap = cap;
        s->tmp[nx].used = 0;
        s->ntmp = MAX(s->ntmp, nx + 1);
        s->tmpcur = nx;
    }
}

/* chunk index in the high 24 bits, bytes used in the low 40: 64-bit on every host. Bug 2026-12-02: as size_t the
   `<< 40` overflowed on a 32-bit host (the N9's ARM32 GL server), so every release went back to chunk 0
   (tests/gl_tmp_mark_32bit_test.py) */
static uint64_t gl_tmp_mark(SyborgGlState *s)
{
    return (uint64_t)s->tmpcur << 40 | (s->tmpcur < s->ntmp ? s->tmp[s->tmpcur].used : 0);
}

static void gl_tmp_release(SyborgGlState *s, uint64_t mark)
{
    s->tmpcur = mark >> 40;
    if (s->tmpcur < s->ntmp) {
        s->tmp[s->tmpcur].used = mark & (((uint64_t)1 << 40) - 1);
    }
}

/* after a kick: one chunk as large as this kick needed (up to 16 MB), so a steady workload stops
   allocating (review P1: freeing every extra chunk after each kick made big inputs mmap/munmap per kick) */
static void gl_tmp_trim(SyborgGlState *s)
{
    if (s->ntmp > 1) {
        size_t want = MIN(gl_tmp_total(s), (size_t)16 << 20);
        for (int i = 0; i < s->ntmp; i++) {
            g_free(s->tmp[i].p);
        }
        s->ntmp = 0;
        uint8_t *p = g_try_malloc(want);
        if (p) {
            s->tmp[0].p = p;
            s->tmp[0].cap = want;
            s->ntmp = 1;
        }
    }
    s->tmpcur = 0;
    if (s->ntmp) {
        s->tmp[0].used = 0;
    }
}

/* a refusal: the app's call fails as on the phone; the first ones are logged (the glsec probe greps them) */
static void refuse(SyborgGlState *s, const char *why, uint32_t a, uint32_t b)
{
    if (s->refused++ < 32) {
        warn_report("syborg-gl: refused %s (owner %u, rights %u: %08x %08x)", why, gl_ex->auth_owner,
                    gl_ex->auth_rights, a, b);
    }
}

/* EGL window swaps (SYGL_VG_PRESENT) run so far: the hosted GL server holds the answer of a request that presented
   until the next vsync, as eglSwapBuffers with swap interval 1 on the phone (src/hosted/glserver/glserver.c) */
uint32_t syborg_gl_presents;
static uint64_t syborg_gl_fn_ns[192];   /* SYBORG_GL_STATS: host time per VG fn (0..127) and EGL fn (128+) */

/* a user address space bound to its process by the kernel (SYGL_REG_BIND, d_display ctl 0x7f13) */
typedef struct { uint64_t ttbr; uint32_t pid, rights; int shared; } SyglBind;

static gboolean bind_drop(gpointer k, gpointer v, gpointer pid)
{
    return ((SyglBind *)v)->pid == *(uint32_t *)pid;
}

/* the user regime of the current CPU: its MMU index, and its TTBR0 (a process's address space) */
static int user_mmu_idx(CPUARMState *env)
{
    return arm_to_core_mmu_idx(arm_mmu_idx_el(env, 0));
}

static uint64_t user_ttbr0(CPUARMState *env)
{
    return A32_BANKED_CURRENT_REG_GET(env, ttbr0);
}

/* guest-virtual memory with the permissions of the user-mode app (S1): page by page through the TLB; a
   page it could not touch, or a device page, refuses the whole access */
static int user_rw(uint32_t va, void *p, size_t n, bool write)
{
    if (gl_rp.on) {                         /* replay: no guest (reads are served from the journal above this) */
        return write ? 0 : -1;
    }
    CPUState *cs = gl_cpu();
    if (!cs) {
        return -1;
    }
    CPUARMState *env = cpu_env(cs);
    int idx = user_mmu_idx(env);
    size_t psz = qemu_target_page_size();
    uint8_t *b = p;
    if ((uint64_t)va + n > 0x100000000ull) {
        return -1;
    }
    while (n) {
        size_t c = MIN(n, psz - (va & (psz - 1)));
        void *host = NULL;
        CPUTLBEntryFull *full = NULL;
        int fl = probe_access_full_mmu(env, va, c, write ? MMU_DATA_STORE : MMU_DATA_LOAD, idx, &host, &full);
        if ((fl & TLB_INVALID_MASK) || !full || !host) {
            return -1;                  /* not the app's, or not RAM/ROM */
        }
        if (!write && !(fl & TLB_MMIO)) {
            memcpy(b, host, c);         /* phase 4: RAM/ROM read straight from the host mapping */
        } else {                        /* writes keep the dirty tracking (display, migration) */
            hwaddr pa = full->phys_addr | (va & (psz - 1));
            AddressSpace *as = cpu_get_address_space(cs, cpu_asidx_from_attrs(cs, full->attrs));
            MemTxResult r = write ? address_space_write(as, pa, full->attrs, b, c)
                                  : address_space_read(as, pa, full->attrs, b, c);
            if (r != MEMTX_OK) {
                return -1;
            }
        }
        va += c; b += c; n -= c;
    }
    return 0;
}

/* phase 4: [va, va + n) of the kick's app as one host pointer into guest RAM, when the app may read every
   page (user permissions, as user_rw) and the pages lie one after the other on the host; NULL otherwise
   (the caller copies). Valid while the kick runs: the guest does not run meanwhile (one vCPU, the kick is
   synchronous). A renderer running after the kick (phase 5) must copy instead. */
static const void *user_map_read(SyborgGlState *s, uint32_t va, size_t n)
{
    static int off = -1;                /* SYBORG_GL_NO_DIRECT=1: always copy (before/after measurements) */
    CPUState *cs = gl_cpu();
    if (off < 0) {
        off = getenv("SYBORG_GL_NO_DIRECT") && *getenv("SYBORG_GL_NO_DIRECT") == '1';
    }
    if (off || gl_rp.on || !gl_ex->va || gl_ex->host_batch || !n || !cs || (uint64_t)va + n > 0x100000000ull) {
        return NULL;
    }
    CPUARMState *env = cpu_env(cs);
    int idx = user_mmu_idx(env);
    size_t psz = qemu_target_page_size(), done = 0;
    uint8_t *base = NULL;
    while (done < n) {
        uint32_t cur = va + done;
        size_t c = MIN(n - done, psz - (cur & (psz - 1)));
        void *host = NULL;
        CPUTLBEntryFull *full = NULL;
        int fl = probe_access_full_mmu(env, cur, c, MMU_DATA_LOAD, idx, &host, &full);
        if ((fl & (TLB_INVALID_MASK | TLB_MMIO)) || !host || (base && (uint8_t *)host != base + done)) {
            return NULL;
        }
        if (!base) {
            base = host;
        }
        done += c;
    }
    return base;
}

/* guest memory: physical (the kernel's EXEC), or virtual in the address space of the kick (SYGL_REG_KICK) */
static int gmem_rw(SyborgGlState *s, uint32_t addr, void *p, size_t n, bool write)
{
    if (gl_rp.on) {                         /* replay: outputs go nowhere; every input is a recorded read */
        return write ? 0 : -1;
    }
    if (write && !gl_ex->host_batch) {
        gl_capture_payload(s, GL_PAY_WRITE, addr, p, n, false);
    }
    if (gl_ex->host_batch) {                /* a host batch: the only memory it touches is its output area */
        uint32_t off = addr - gl_ex->out;
        if (!write || !gl_ex->host_out || off > gl_ex->host_outlen || n > gl_ex->host_outlen - off) {
            return -1;
        }
        memcpy(gl_ex->host_out + off, p, n);
        return 0;
    }
    if (gl_ex->va) {
        return user_rw(addr, p, n, write);
    }
    MemTxResult r = write ? address_space_write(&address_space_memory, addr, MEMTXATTRS_UNSPECIFIED, p, n)
                          : address_space_read(&address_space_memory, addr, MEMTXATTRS_UNSPECIFIED, p, n);
    return r == MEMTX_OK ? 0 : -1;
}

static void scissor(GlSurf *g, int x0, int y0, int x1, int y1)
{
    x0 = MAX(x0, 0); y0 = MAX(y0, 0);
    x1 = MIN(x1, (int)g->w); y1 = MIN(y1, (int)g->h);
    glScissor(x0, y0, MAX(x1 - x0, 0), MAX(y1 - y0, 0));
}

static void gl_draw(SyborgGlState *s, const uint32_t *a, size_t words)
{
    GlSurf *g = find_surf(s, a[0]);
    const SyglState *st = (const SyglState *)(a + 1);
    uint32_t n = a[1 + SYGL_STATE_WORDS];
    const float *v = (const float *)(a + 2 + SYGL_STATE_WORDS);
    if (!g || n == 0 || 2 + SYGL_STATE_WORDS + (size_t)n * SYGL_VTX_WORDS > words) {
        return;
    }
    bind_surf(g);
    scissor(g, st->scX0, st->scY0, st->scX1, st->scY1);
    if (st->depthTest && g->depth) {
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(st->depthFunc);
        glDepthMask(st->depthWrite);
    } else {
        glDisable(GL_DEPTH_TEST);
    }
    if (st->polyOffset) {
        glEnable(GL_POLYGON_OFFSET_FILL);
        glPolygonOffset(st->polyFactor, st->polyUnits);
    } else {
        glDisable(GL_POLYGON_OFFSET_FILL);
    }
    if (st->blend) {
        glEnable(GL_BLEND);
        glBlendFunc(st->blendSrc, st->blendDst);
    } else {
        glDisable(GL_BLEND);
    }
    glColorMask(st->writeColor, st->writeColor, st->writeColor, st->writeColor);
    GlTex *t = st->texKey ? find_tex(s, st->texKey) : NULL;
    glUniform1i(s->uTexOn, t != NULL);
    if (t) {
        glBindTexture(GL_TEXTURE_2D, t->tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, st->texLinear ? GL_LINEAR : GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, st->texLinear ? GL_LINEAR : GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, st->texClampS ? GL_CLAMP_TO_EDGE : GL_REPEAT);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, st->texClampT ? GL_CLAMP_TO_EDGE : GL_REPEAT);
        glUniform1i(s->uHasRGB, st->texHasRGB);
        glUniform1i(s->uHasA, st->texHasA);
        int env = st->envMode == 0x1E01 ? 0 : st->envMode == 0x2100 ? 1 : st->envMode == 0x2101 ? 2
                : st->envMode == 0x0BE2 ? 3 : 4;
        glUniform1i(s->uEnv, env);
        uint32_t e = st->envColor;
        glUniform4f(s->uEnvColor, ((e >> 16) & 255) / 255.0f, ((e >> 8) & 255) / 255.0f, (e & 255) / 255.0f,
                    (e >> 24) / 255.0f);
    }
    glUniform1i(s->uAlphaFunc, st->alphaTest ? (int)(st->alphaFunc - 0x0200) : -1);
    glUniform1f(s->uAlphaRef, st->alphaRef);
    glUniform1i(s->uFog, st->fog != 0);
    glUniform3f(s->uFogColor, ((st->fogColor >> 16) & 255) / 255.0f, ((st->fogColor >> 8) & 255) / 255.0f,
                (st->fogColor & 255) / 255.0f);
    glUniform2f(s->uSize, g->w, g->h);
    glBufferData(GL_ARRAY_BUFFER, n * sizeof(SyglVtx), v, GL_STREAM_DRAW);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(SyglVtx), (void *)offsetof(SyglVtx, x));
    glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, sizeof(SyglVtx), (void *)offsetof(SyglVtx, r));
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(SyglVtx), (void *)offsetof(SyglVtx, iw));
    glDrawArrays(GL_TRIANGLES, 0, n);
    s->draws++;
    s->tris += n / 3;
}

static void gl_clear(SyborgGlState *s, const uint32_t *a)
{
    GlSurf *g = find_surf(s, a[0]);
    if (!g) {
        return;
    }
    bind_surf(g);
    scissor(g, a[4], a[5], a[4] + a[6], a[5] + a[7]);
    GLbitfield m = 0;
    if (a[1] & 1) {
        glColorMask(1, 1, 1, 1);
        glClearColor(((a[2] >> 16) & 255) / 255.0f, ((a[2] >> 8) & 255) / 255.0f, (a[2] & 255) / 255.0f, 1.0f);
        m |= GL_COLOR_BUFFER_BIT;
    }
    if ((a[1] & 2) && g->depth) {
        glDepthMask(1);
        glClearDepthf(a[3] / 65535.0f);
        m |= GL_DEPTH_BUFFER_BIT;
    }
    if (m) {
        glClear(m);
    }
}

static int readback(SyborgGlState *s, const uint32_t *a)
{
    GlSurf *g = find_surf(s, a[0]);
    if (!g) {
        return -1;          /* nothing written: the guest must not take the output */
    }
    uint32_t y0 = a[2], rows = a[3];
    if ((uint64_t)y0 + rows > g->h) {
        return -1;
    }
    size_t bytes = (size_t)g->w * rows * 4;
    if ((uint64_t)a[1] + bytes > gl_ex->outlen || GL_ROOM(s->pix, s->pixcap, bytes)) {
        return -1;
    }
    bind_read(g);
    glReadPixels(0, y0, g->w, rows, GL_RGBA, GL_UNSIGNED_BYTE, s->pix); gls_kn("readpx");
    uint32_t *w = (uint32_t *)s->pix;
    uint32_t amask = (a[4] & SYGL_READ_ALPHA) ? 0xff000000u : 0;    /* a[4]: 0 when not sent */
    for (size_t i = 0; i < bytes / 4; i++) {          /* R G B A bytes -> 0x00RRGGBB / 0xAARRGGBB words */
        const uint8_t *p = s->pix + i * 4;
        w[i] = ((uint32_t)p[3] << 24 & amask) | (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
    }
    return gmem_rw(s, gl_ex->out + a[1], s->pix, bytes, true) ? -1 : 0;
}

/* ---- OpenVG (src/khr; docs/devices/nokia-n8-rm596/vg-host.md) ---- */
static void vg_color(GLint u, uint32_t argb)
{
    glUniform4f(u, ((argb >> 16) & 255) / 255.0f, ((argb >> 8) & 255) / 255.0f, (argb & 255) / 255.0f,
                (argb >> 24) / 255.0f);
}

/* the blend modes vg_fill does in the shader: 1 multiply, 2 darken, 3 lighten (0: GL blending) */
static int vg_shader_blend(uint32_t mode)
{
    return mode == 0x2005 ? 1 : mode == 0x2007 ? 2 : mode == 0x2008 ? 3 : 0;
}

/* premultiplied colours; the VG blend modes GL's fixed blending can express (multiply, screen,
   darken and lighten are exact for an opaque destination) */
static void vg_blend(uint32_t mode)
{
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    switch (mode) {
    case 0x2000: glDisable(GL_BLEND); break;                                  /* VG_BLEND_SRC */
    case 0x2002: glBlendFunc(GL_ONE_MINUS_DST_ALPHA, GL_ONE); break;          /* DST_OVER */
    case 0x2003: glBlendFunc(GL_DST_ALPHA, GL_ZERO); break;                   /* SRC_IN */
    case 0x2004: glBlendFunc(GL_ZERO, GL_SRC_ALPHA); break;                   /* DST_IN */
    case 0x2005: glBlendFunc(GL_DST_COLOR, GL_ONE_MINUS_SRC_ALPHA); break;    /* MULTIPLY */
    case 0x2006: glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_COLOR); break;          /* SCREEN */
    case 0x2007:                                                              /* DARKEN */
    case 0x2008:                                                              /* LIGHTEN */
        if (gl_has_minmax) {
            glBlendEquation(mode == 0x2007 ? GL_MIN_EXT : GL_MAX_EXT);
            glBlendFunc(GL_ONE, GL_ONE);
        } else {
            glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);      /* no min/max: SRC_OVER */
        }
        break;
    case 0x2009: glBlendFunc(GL_ONE, GL_ONE); break;                          /* ADDITIVE */
    default: glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA); break;              /* SRC_OVER */
    }
}

static void vg_use(SyborgGlState *s, GlSurf *g)
{
    bind_surf(g);
    glUseProgram(s->vgProg);
    vg_apply(s, s->vgGen);
    glUniform2f(s->vgSize, g->w, g->h);
    glUniform1i(s->vgKind, 0);
    glUniform1i(s->vgBlend, 0);
    glDisableVertexAttribArray(1);
    glDisableVertexAttribArray(2);
    glBindBuffer(GL_ARRAY_BUFFER, s->vbo);
    glDisable(GL_DEPTH_TEST);
}

static void vg_restore(SyborgGlState *s)
{
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);       /* DARKEN/LIGHTEN set MIN/MAX: not into the GLES 1.1 path */
    glColorMask(1, 1, 1, 1);
    glEnableVertexAttribArray(1);
    glEnableVertexAttribArray(2);
    glUseProgram(s->prog);
}

/*
 * an OpenVG surface made with another sample count than `msaa` now asks for: its pixels go into
 * new buffers (resolved, then drawn into the new multisampled buffer: blitting into one is not
 * allowed); the stencil is scratch between fills and starts clear
 */
static void surf_resample(SyborgGlState *s, GlSurf *g)
{
    int to = s->samples;
    surf_need(g, 0);
    resolve(g);                         /* g->color holds the pixels */
    if (g->msfbo) {
        glDeleteFramebuffers(1, &g->msfbo);
        glDeleteRenderbuffers(1, &g->mscolor);
        glDeleteRenderbuffers(1, &g->msdepth);
        g->msfbo = g->mscolor = g->msdepth = 0;
    }
    if (g->depth) {
        glDeleteRenderbuffers(1, &g->depth);
        g->depth = 0;
    }
    if (to) {
        glGenRenderbuffers(1, &g->mscolor);
        glBindRenderbuffer(GL_RENDERBUFFER, g->mscolor);
        glRenderbufferStorageMultisample(GL_RENDERBUFFER, to, GL_RGBA8, g->w, g->h);
        glGenRenderbuffers(1, &g->msdepth);
        glBindRenderbuffer(GL_RENDERBUFFER, g->msdepth);
        glRenderbufferStorageMultisample(GL_RENDERBUFFER, to, GL_DEPTH24_STENCIL8, g->w, g->h);
        glGenFramebuffers(1, &g->msfbo);
        glBindFramebuffer(GL_FRAMEBUFFER, g->msfbo);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, g->mscolor);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, g->msdepth);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            glDeleteFramebuffers(1, &g->msfbo);
            glDeleteRenderbuffers(1, &g->mscolor);
            glDeleteRenderbuffers(1, &g->msdepth);
            g->msfbo = g->mscolor = g->msdepth = 0;
            to = 0;
        }
    }
    glViewport(0, 0, g->w, g->h);
    glScissor(0, 0, g->w, g->h);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_DEPTH_TEST);
    glColorMask(1, 1, 1, 1);
    glStencilMask(0xff);
    glClearStencil(0);
    glClearDepthf(1.0f);
    if (to) {
        /* the pixels into the samples: a textured quad, no blending */
        glClear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        glDisable(GL_BLEND);
        cp_use(s, 5, 0, g->w, g->h);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, g->color);
        float q[24] = { 0, 0, 0, 0,  g->w, 0, 1, 0,  g->w, g->h, 1, 1,
                        0, 0, 0, 0,  g->w, g->h, 1, 1,  0, g->h, 0, 1 };
        glBindBuffer(GL_ARRAY_BUFFER, s->vbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof(q), q, GL_STREAM_DRAW);
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        glDisableVertexAttribArray(2);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, 0);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, (void *)8);
        glDrawArrays(GL_TRIANGLES, 0, 6);
        glEnableVertexAttribArray(2);
        glUseProgram(s->prog);
        g->stencil = 1;
        g->dirty = 0;
    } else {
        /* single-sampled: stencil (and depth) on the colour framebuffer */
        glBindFramebuffer(GL_FRAMEBUFFER, g->fbo);
        glGenRenderbuffers(1, &g->depth);
        glBindRenderbuffer(GL_RENDERBUFFER, g->depth);
        glRenderbufferStorage(GL_RENDERBUFFER, s->has_ds ? GL_DEPTH24_STENCIL8_OES : GL_DEPTH_COMPONENT16,
                              g->w, g->h);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, g->depth);
        if (s->has_ds) {
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, g->depth);
        }
        glClear(GL_DEPTH_BUFFER_BIT | (s->has_ds ? GL_STENCIL_BUFFER_BIT : 0));
        g->stencil = s->has_ds;
        g->dirty = 0;
    }
    g->samples = to;
}

static int vg_clear(SyborgGlState *s, const uint32_t *a, size_t n)
{
    GlSurf *g = find_surf(s, a[0]);
    uint32_t nr = a[2];
    if (n < 3 + (size_t)nr * 4) {
        return -1;
    }
    if (!g) {
        return 0;
    }
    gls_next_full = !nr;                /* a whole-surface clear needs nothing of the old content (present_swap) */
    bind_surf(g);
    glColorMask(1, 1, 1, 1);
    glClearColor(((a[1] >> 16) & 255) / 255.0f, ((a[1] >> 8) & 255) / 255.0f, (a[1] & 255) / 255.0f,
                 (a[1] >> 24) / 255.0f);
    if (!nr) {
        scissor(g, 0, 0, g->w, g->h);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    for (uint32_t k = 0; k < nr; k++) {
        const int32_t *r = (const int32_t *)a + 3 + k * 4;
        scissor(g, r[0], r[1], r[0] + r[2], r[1] + r[3]);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    return 0;
}

/* stencil, then cover: each edge adds a triangle (pivot, v0, v1) to the stencil, front faces
   incrementing and back faces decrementing (non-zero) or both inverting (even-odd); then the
   edges' bounding box is covered with the paint where the stencil is set, and the stencil cleared */
/* a gradient's colour ramp (the RI's colorRamp at zero filter size): stops interpolated
   premultiplied or not, as the paint says; the texture is premultiplied */
static void vg_ramp(SyborgGlState *s, int premul, uint32_t ns, const float *st)
{
    for (int i = 0; i < RAMP_N; i++) {
        float g = (float)i / (RAMP_N - 1), c[4];
        uint32_t k = 0;
        while (k + 1 < ns && g >= st[(k + 1) * 5]) {
            k++;
        }
        const float *a = st + k * 5, *b = st + MIN(k + 1, ns - 1) * 5;
        float t = (k + 1 < ns && b[0] > a[0]) ? (g - a[0]) / (b[0] - a[0]) : 0.0f;
        if (g <= st[0]) {
            t = 0.0f; b = a;
        }
        t = t < 0 ? 0 : t > 1 ? 1 : t;
        for (int j = 0; j < 4; j++) {
            float ca = a[1 + j], cb = b[1 + j];
            if (premul && j < 3) {
                ca *= a[4]; cb *= b[4];
            }
            c[j] = ca + (cb - ca) * t;
        }
        if (!premul) {
            c[0] *= c[3]; c[1] *= c[3]; c[2] *= c[3];
        }
        for (int j = 0; j < 4; j++) {
            float v = c[j] < 0 ? 0 : c[j] > 1 ? 1 : c[j];
            s->ramp[i * 4 + j] = (uint8_t)(v * 255.0f + 0.5f);
        }
    }
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, s->rampTex);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, RAMP_N, 1, GL_RGBA, GL_UNSIGNED_BYTE, s->ramp);
    glActiveTexture(GL_TEXTURE0);
}

/* a fill's edges are one closed convex contour (chained, every turn the same way, one full turn in all): its fan from
   the first point covers it exactly once, so it is drawn with the paint directly, without the stencil pass. On a
   tile-based GPU (PowerVR SGX530, Nokia N9 2026-12-02) the stencil pass of a ~1500-edge rounded rectangle cost most of a
   fill; UI shapes (rectangles, rounded rectangles, circles) are convex. SYBORG_GL_NO_CONVEX=1: always the stencil. */
static int vg_convex(const float *e, uint32_t ne)
{
    static int off = -1;
    if (off < 0) {
        off = getenv("SYBORG_GL_NO_CONVEX") != NULL;
    }
    if (off || ne < 3) {
        return 0;
    }
    int sign = 0;
    double turn = 0;
    for (uint32_t k = 0; k < ne; k++) {
        const float *a = e + 4 * k, *b = e + 4 * ((k + 1) % ne);
        if (fabsf(a[2] - b[0]) > 1e-3f || fabsf(a[3] - b[1]) > 1e-3f) {
            return 0;                       /* not one chained, closed contour (several subpaths, or unordered) */
        }
        double ax = a[2] - a[0], ay = a[3] - a[1], bx = b[2] - b[0], by = b[3] - b[1];
        double cr = ax * by - ay * bx, dt = ax * bx + ay * by;
        if ((ax == 0 && ay == 0) || (bx == 0 && by == 0)) {
            continue;                       /* a zero-length edge turns nothing */
        }
        if (fabs(cr) > 1e-9 * (fabs(ax) + fabs(ay)) * (fabs(bx) + fabs(by))) {
            int sg = cr > 0 ? 1 : -1;
            if (sign && sg != sign) {
                return 0;                   /* turns both ways: not convex */
            }
            sign = sg;
        } else if (dt < 0) {
            return 0;                       /* turns back on itself */
        }
        turn += atan2(cr, dt);
    }
    return sign && fabs(fabs(turn) - 2 * M_PI) < 0.1;   /* exactly once round (a pentagram turns twice) */
}


static int vg_fill(SyborgGlState *s, const uint32_t *a, size_t n)
{
    uint32_t rule = a[1], blend = a[2], kind = a[3], argb = a[4];
    static int xcol = -1;               /* experiment (N9 2026-12-03): image fills drawn as a colour */
    if (xcol < 0) {
        xcol = SYGL_DIAG && getenv("SYBORG_GL_X_COLOUR") != NULL;
    }
    if (xcol && (kind == 1 || kind == 2)) {
        kind = 0;
        argb = 0xff808080;
    }
    if (n < 6) {
        return -1;
    }
    size_t x = a[5];                                 /* paint block length */
    if (n < 7 + x || (kind >= 1 && kind <= 2 && x < 14) || (kind >= 3 && x < 17)) {
        return -1;
    }
    const uint32_t *pb = a + 6;
    uint32_t ns = a[6 + x];
    if (n < 7 + x + (size_t)ns * 4 + 1) {
        return -1;
    }
    const int32_t *sc = (const int32_t *)a + 7 + x;
    uint32_t ne = a[7 + x + ns * 4];
    const float *e = (const float *)(a + 8 + x + ns * 4);
    if (n < 8 + x + (size_t)ns * 4 + (size_t)ne * 4) {
        return -1;
    }
    /* optional: colour transform (VG_COLOR_TRANSFORM): a word 1, then scale r g b a, bias r g b a */
    const uint32_t *ctw = a + 8 + x + ns * 4 + (size_t)ne * 4;
    int ct = n >= 8 + x + (size_t)ns * 4 + (size_t)ne * 4 + 9 && ctw[0] == 1;
    if (kind >= 3 && (pb[11] < 1 || 17 + (size_t)pb[16] * 5 > x)) {
        return -1;
    }
    GLuint texName = 0;
    if (kind == 1 || kind == 2) {   /* an image being rendered into (surface key|1) wins over its upload */
        GlSurf *rt = (pb[4] & SYGL_VG_TEXTURE_ONLY) ? NULL : find_surf(s, pb[0] | 1);
        GlTex *tex = rt ? NULL : find_tex(s, pb[0]);
        if (rt) {
            surf_need(rt, 0);
            resolve(rt);
        }
        texName = rt ? rt->color : tex ? tex->tex : 0;
        if (!texName) {
            return 0;                                /* not uploaded */
        }
        if (SYGL_DIAG && getenv("SYBORG_GL_CHECK_TEX") && !glIsTexture(texName)) {   /* N9 (PowerVR) bring-up: names it cannot bind */
            fprintf(stderr, "syborg-gl: vg_fill: texture %u is no texture here (%s key %x, adopted %d, gen %u)\n", texName,
                    rt ? "render target" : "image", pb[0], rt ? rt->adopted : -1, tex ? tex->gen : 0);
            return 0;
        }
    }
    GlSurf *g = find_surf(s, a[0]);
    if (!g || !ne || !g->stencil) {
        return 0;
    }
    if (SYGL_DIAG && syborg_gl_skip_sblend && vg_shader_blend(blend)) {
        return 0;                       /* diagnostics (glserver SIGUSR2 mode "sblend") */
    }
    {   /* SYBORG_GL_SKIP_FULLCOPY=1 (measurement only, N9 2026-12-02): drop image fills that overwrite a whole surface */
        static int skipfc = -1;
        if (skipfc < 0) {
            skipfc = SYGL_DIAG && getenv("SYBORG_GL_SKIP_FULLCOPY") != NULL;
        }
        if (skipfc && kind == 1 && blend == 0x2000 && ne == 4) {
            float x0 = e[0], y0 = e[1], x1 = e[0], y1 = e[1];
            for (uint32_t k = 0; k < 4; k++) {
                x0 = MIN(x0, MIN(e[4 * k], e[4 * k + 2])); x1 = MAX(x1, MAX(e[4 * k], e[4 * k + 2]));
                y0 = MIN(y0, MIN(e[4 * k + 1], e[4 * k + 3])); y1 = MAX(y1, MAX(e[4 * k + 1], e[4 * k + 3]));
            }
            if (x0 <= 0 && y0 <= 0 && x1 >= g->w && y1 >= g->h) {
                return 0;
            }
        }
    }
    int convex = vg_convex(e, ne);
    if (SYGL_DIAG) {
        gls_vf_kind[kind <= 4 ? kind : 0]++;
        gls_vf_convex += convex != 0;
        gls_vf_stencil += convex == 0;
        gls_vf_scissor += ns != 0;
    }
    size_t need = (size_t)ne * 6 + 12;
    if (s->vgvcap < need) {
        size_t bytes = s->vgvcap * sizeof(float);
        if (GL_ROOM(s->vgv, bytes, need * sizeof(float))) {
            return -1;
        }
        s->vgvcap = need;
    }
    float minx = e[0], maxx = e[0], miny = e[1], maxy = e[1];
    float px = e[0], py = e[1];                      /* the fan's pivot: any point works */
    float *v = s->vgv;
    for (uint32_t k = 0; k < ne; k++, e += 4) {
        gls_fan_px += !SYGL_DIAG ? 0 : fabsf((e[0] - px) * (e[3] - py) - (e[2] - px) * (e[1] - py)) * 0.5f;
        v[0] = px; v[1] = py; v[2] = e[0]; v[3] = e[1]; v[4] = e[2]; v[5] = e[3];
        v += 6;
        minx = MIN(minx, MIN(e[0], e[2])); maxx = MAX(maxx, MAX(e[0], e[2]));
        miny = MIN(miny, MIN(e[1], e[3])); maxy = MAX(maxy, MAX(e[1], e[3]));
    }
    int bx0 = (int)floorf(minx), by0 = (int)floorf(miny), bx1 = (int)ceilf(maxx), by1 = (int)ceilf(maxy);
    if (SYGL_DIAG) {
        gls_cover_px += (double)(bx1 - bx0) * (by1 - by0);
    }
    /* SYBORG_GL_VG_VIEWPORT=1 (experiment, N9 2026-12-02): the viewport is the fill's box, not the surface, in case the
       tile-based GPU bounds a pass's tile loads/stores by it; vertices are shifted to the box (fragment positions are
       window coordinates: paints and scissors stay as they are). Not for shader blends (they normalise by surface). */
    static int vpbox = -1;
    if (vpbox < 0) {
        vpbox = SYGL_DIAG && getenv("SYBORG_GL_VG_VIEWPORT") != NULL;
    }
    int box = vpbox && !vg_shader_blend(blend) && bx1 > bx0 && by1 > by0;
    bx0 = MAX(bx0, 0); by0 = MAX(by0, 0); bx1 = MIN(bx1, (int)g->w); by1 = MIN(by1, (int)g->h);
    if (box && (bx1 <= bx0 || by1 <= by0)) {
        box = 0;
    }
    if (box) {
        for (size_t k = 0; k < (size_t)ne * 3; k++) {
            s->vgv[2 * k] -= bx0;
            s->vgv[2 * k + 1] -= by0;
        }
    }
    /* multiply, darken, lighten: GL's fixed blending is exact only over an opaque target (DARKEN as GL_MIN made
       alf's popup backdrop black: its dimmed screen copy darkened into a transparent buffer gave min(c, 0) = 0,
       2026-11-18). The shader blends against a copy of the target instead. */
    int sb = vg_shader_blend(blend);
    if (sb) {
        if (SYGL_DIAG) {
            gls_sb_copies[sb]++;
            gls_sb_bytes += (uint64_t)g->w * g->h * 4;
        }
        bind_read(g);
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, s->dstTex);
        glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 0, 0, g->w, g->h, 0);
        glActiveTexture(GL_TEXTURE0);
    }
    int sc_all = !ns;                   /* no scissor, or a scissor rectangle that holds the whole surface */
    for (uint32_t k = 0; k < ns && !sc_all; k++) {
        sc_all = sc[4 * k] <= 0 && sc[4 * k + 1] <= 0 && sc[4 * k] + sc[4 * k + 2] >= (int)g->w &&
                 sc[4 * k + 1] + sc[4 * k + 3] >= (int)g->h;
    }
    if (kind == 1 && blend == 0x2000 && sc_all && !ct && (pb[4] & 0xff) == 0 && ne == 4 && bx0 <= 0 && by0 <= 0 &&
        bx1 >= (int)g->w && by1 >= (int)g->h && vg_rect_covers(s->vgv, g->w, g->h) &&
        vg_image_covers((const float *)(pb + 5), pb[1], pb[2], g->w, g->h)) {
        /* an image drawn over the whole surface with SRC (ALF's canvas into its window surface, with one scissor
           rectangle the size of the surface, N9 replay 2026-12-02): its old content is not needed (present_swap).
           Proven, not guessed (outside review 2026-12-02: a diamond whose box covers the surface, or an image smaller
           than the surface, kept the old content's pixels): the contour is the surface's rectangle and the image
           covers every pixel centre. */
        gls_next_full = 1;
        gls_vf_full += SYGL_DIAG;
    }
    vg_use(s, g);
    if (g->ds_discarded) {              /* discarded at its last pass end (vg_pass_end): clear, nothing to load */
        glDisable(GL_SCISSOR_TEST);
        glStencilMask(0xff);
        glClearStencil(0);
        glClear(GL_STENCIL_BUFFER_BIT);
        glEnable(GL_SCISSOR_TEST);
        g->ds_discarded = 0;
    }
    /* stencil pass (not for a convex contour: its fan is drawn with the paint below) */
    scissor(g, bx0, by0, bx1, by1);
    if (!convex) {
    glColorMask(0, 0, 0, 0);
    glDisable(GL_BLEND);
    glEnable(GL_STENCIL_TEST);
    glStencilMask(0xff);
    glStencilFunc(GL_ALWAYS, 0, 0xff);
    if (rule == 0) {
        glStencilOp(GL_KEEP, GL_KEEP, GL_INVERT);
    } else {
        glStencilOpSeparate(GL_FRONT, GL_KEEP, GL_KEEP, GL_INCR_WRAP);
        glStencilOpSeparate(GL_BACK, GL_KEEP, GL_KEEP, GL_DECR_WRAP);
    }
    glDisable(GL_CULL_FACE);
    glUseProgram(s->vgStencil);         /* the stencil pass writes no colour: no paint to compute */
    if (box) {
        glViewport(bx0, by0, bx1 - bx0, by1 - by0);
        glUniform2f(s->vgStencilSize, bx1 - bx0, by1 - by0);
    } else {
        glUniform2f(s->vgStencilSize, g->w, g->h);
    }
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)ne * 6 * sizeof(float), s->vgv, GL_STREAM_DRAW);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
    glDrawArrays(GL_TRIANGLES, 0, ne * 3);
    }
    /* cover pass: where the stencil says inside (even-odd: odd count), resetting it */
    int affine = 0, pmode = 4;
    if (kind >= 1 && kind <= 4 && !box) {
        const float *m = (const float *)(kind >= 3 ? pb : pb + 5);
        affine = m[6] == 0 && m[7] == 0 && m[8] == 1;
        pmode = kind >= 3 ? (int)pb[9] : (int)(pb[4] & 0xff);
        if (affine && kind <= 2 && pb[1] && pb[2] && bx1 > bx0 && by1 > by0) {
            /* the box's corner pixel centres in the image (t in 0..1 there is inside; the map is affine) */
            int in = 1;
            for (int k = 0; k < 4; k++) {
                float x = (k & 1 ? bx1 - 0.5f : bx0 + 0.5f), y = (k & 2 ? by1 - 0.5f : by0 + 0.5f);
                float tx = (m[0] * x + m[1] * y + m[2]) / pb[1], ty = (m[3] * x + m[4] * y + m[5]) / pb[2];
                in &= tx >= 0 && ty >= 0 && tx <= 1 && ty <= 1;
            }
            affine += in;
        }
    }
    vg_variant(s, kind, ct, sb, affine, pmode, g->w, g->h);
    if (box) {
        glViewport(bx0, by0, bx1 - bx0, by1 - by0);
        glUniform2f(s->vgSize, bx1 - bx0, by1 - by0);
    }
    glColorMask(1, 1, 1, 1);
    if (sb) {
        glDisable(GL_BLEND);
        glUniform1i(s->vgDst, 2);
    } else {
        vg_blend(blend);
    }
    glUniform1i(s->vgBlend, sb);
    vg_color(s->vgColor, argb);
    if (kind >= 3) {
        const float *m = (const float *)pb, *gp = (const float *)(pb + 11);
        vg_ramp(s, pb[10] != 0, pb[16], (const float *)(pb + 17));
        glUniform1i(s->vgKind, kind);
        glUniform3f(s->vgM0, m[0], m[1], m[2]);
        glUniform3f(s->vgM1, m[3], m[4], m[5]);
        glUniform3f(s->vgM2, m[6], m[7], m[8]);
        glUniform1i(s->vgSpread, pb[9]);
        glUniform1i(s->vgRamp, 1);
        if (kind == 3) {
            glUniform4f(s->vgG, gp[0], gp[1], gp[2], gp[3]);
        } else {                                      /* focal point clamped inside the circle */
            float fx = gp[2] - gp[0], fy = gp[3] - gp[1], r = gp[4], l = sqrtf(fx * fx + fy * fy);
            if (l > 0.999f * r && l > 0) {
                fx *= 0.999f * r / l; fy *= 0.999f * r / l;
            }
            glUniform4f(s->vgG, gp[0], gp[1], fx, fy);
            glUniform1f(s->vgR, r);
        }
    } else if (kind) {
        const float *m = (const float *)(pb + 5);
        glUniform1i(s->vgKind, kind);
        glUniform1i(s->vgMode, pb[4] & 0xff);
        glUniform3f(s->vgM0, m[0], m[1], m[2]);
        glUniform3f(s->vgM1, m[3], m[4], m[5]);
        glUniform3f(s->vgM2, m[6], m[7], m[8]);
        glUniform2f(s->vgImgSize, pb[1], pb[2]);
        glUniform1i(s->vgTex, 0);
        glActiveTexture(GL_TEXTURE0);
        if (SYGL_DIAG && getenv("SYBORG_GL_CHECK_TEX")) {  /* N9 (PowerVR) bring-up: the state at each image fill */
            GLint fb = 0, tb = 0;
            glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fb);
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &tb);
            fprintf(stderr, "syborg-gl: vg_fill bind tex %u (key %x) into surface %x fbo %u colour %u; bound fbo %d tex %d ctx %p err %x\n",
                    texName, pb[0], a[0], g->fbo, g->color, fb, tb, (void *)eglGetCurrentContext(), glGetError());
            fflush(stderr);
        }
        glBindTexture(GL_TEXTURE_2D, texName);
        GLint f = s->filter == 1 ? GL_NEAREST : s->filter == 2 ? GL_LINEAR : pb[3] ? GL_LINEAR : GL_NEAREST;
        static int xnop = -1;           /* experiment (N9 2026-12-03): no texture parameter changes per fill */
        if (xnop < 0) {
            xnop = SYGL_DIAG && getenv("SYBORG_GL_X_NOTEXPARAM") != NULL;
        }
        if (!xnop) {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, f);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, f);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        }
    }
    glUniform1i(s->vgCT, ct);
    if (ct) {
        const float *f = (const float *)(ctw + 1);
        glUniform4f(s->vgCTs, f[0], f[1], f[2], f[3]);
        glUniform4f(s->vgCTb, f[4], f[5], f[6], f[7]);
    }
    GLsizei nv = 6;
    if (convex) {                       /* the contour's own fan, no stencil */
        glDisable(GL_STENCIL_TEST);
        glDisable(GL_CULL_FACE);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)ne * 6 * sizeof(float), s->vgv, GL_STREAM_DRAW);
        nv = ne * 3;
    } else {
        glStencilFunc(GL_NOTEQUAL, 0, rule == 0 ? 1 : 0xff);
        glStencilOp(GL_ZERO, GL_ZERO, GL_ZERO);
        float ox = box ? bx0 : 0, oy = box ? by0 : 0;
        float q[12] = { bx0 - ox, by0 - oy, bx1 - ox, by0 - oy, bx1 - ox, by1 - oy, bx0 - ox, by0 - oy, bx1 - ox, by1 - oy,
                        bx0 - ox, by1 - oy };
        glBufferData(GL_ARRAY_BUFFER, sizeof(q), q, GL_STREAM_DRAW);
    }
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
    static int xnodraw = -1;            /* experiment (N9 2026-12-03): the fill's set-up without its cover draw */
    if (xnodraw < 0) {
        xnodraw = SYGL_DIAG && getenv("SYBORG_GL_X_NODRAW") != NULL;
    }
    if (xnodraw) {
        ns = 0;
        nv = 0;
    }
    if (!ns) {
        if (nv) {
            glDrawArrays(GL_TRIANGLES, 0, nv);
        }
    } else {
        for (uint32_t k = 0; k < ns; k++, sc += 4) {     /* one cover per scissor rectangle */
            scissor(g, MAX(bx0, sc[0]), MAX(by0, sc[1]), MIN(bx1, sc[0] + sc[2]), MIN(by1, sc[1] + sc[3]));
            glDrawArrays(GL_TRIANGLES, 0, nv);
        }
        if (!convex) {                  /* stencil left set outside the scissor rectangles: clear the box */
            scissor(g, bx0, by0, bx1, by1);
            glClearStencil(0);
            glClear(GL_STENCIL_BUFFER_BIT);
        }
    }
    if (kind >= 3) {         /* the ramp off texture unit 1 again: PowerVR SGX crashed in the next glBindTexture on unit 0
                                while it stayed bound there (Nokia N9 2026-12-02) [inferred: the unit walk in the driver] */
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, 0);
        glActiveTexture(GL_TEXTURE0);
    }
    if (box) {
        glViewport(0, 0, g->w, g->h);
    }
    vg_restore(s);
    VgPassSurf = g;                     /* its pass is open until another target is bound */
    s->draws++;
    return 0;
}

static void vg_surf2tex(SyborgGlState *s, const uint32_t *a, size_t n)
{
    GlSurf *g = find_surf(s, a[0]);
    if (!g) {
        return;
    }
    GlTex *t = get_tex(s, a[1]);
    if (!t) {
        return;
    }
    bind_read(g);
    if (n >= 3 && a[2] == 1) {
        /* the surface goes away next (SYGL_SURF_FREE): its colour storage becomes the texture, no copy */
        GLuint old = t->tex;
        t->tex = g->color;
        g->color = old;
        /* a name from glGenTextures is no texture object until bound (GLES 2): attaching it failed with
           GL_INVALID_OPERATION, the handed-back texture stayed attached and PowerVR crashed at its next bind
           (Nokia N9 2026-12-02; tests/glserver_test.py "fresh texture key") */
        glBindTexture(GL_TEXTURE_2D, old);
        glBindTexture(GL_TEXTURE_2D, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, g->fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g->color, 0);
        t->w = g->w; t->h = g->h;
        return;
    }
    glBindTexture(GL_TEXTURE_2D, t->tex);
    glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 0, 0, g->w, g->h, 0);
    t->w = g->w; t->h = g->h;
}

/* an image's pixels on the host back to the guest (CPU reads of images rendered into) */
static int vg_texread(SyborgGlState *s, const uint32_t *a)
{
    GlSurf *g = find_surf(s, a[0] | 1);
    GlTex *t = g ? NULL : find_tex(s, a[0]);
    uint32_t w = g ? g->w : t ? t->w : 0, h = g ? g->h : t ? t->h : 0, y0 = a[2], rows = a[3];
    if (!w || (uint64_t)y0 + rows > h) {
        return -1;          /* nothing written: the guest must not take the output */
    }
    size_t bytes = (size_t)w * rows * 4;
    if ((uint64_t)a[1] + bytes > gl_ex->outlen || GL_ROOM(s->pix, s->pixcap, bytes)) {
        return -1;
    }
    GLuint fbo = 0;
    if (g) {
        bind_read(g);
    } else {
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->tex, 0);
    }
    glReadPixels(0, y0, w, rows, GL_RGBA, GL_UNSIGNED_BYTE, s->pix); gls_kn("readpx");
    if (fbo) {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteFramebuffers(1, &fbo);
    }
    return gmem_rw(s, gl_ex->out + a[1], s->pix, bytes, true) ? -1 : 0;
}

/* ---- composition (src/gcebe, docs/devices/nokia-n8-rm596/composition.md) ---- */
static GlScan *find_scan(SyborgGlState *s, const uint32_t *sid, int make)
{
    GlScan *free_ = NULL;
    for (int i = 0; i < MAX_SCAN; i++) {
        GlScan *c = &s->scan[i];
        if (c->used && !memcmp(c->sid, sid, 16)) {
            return c;
        }
        if (!c->used && !free_) {
            free_ = c;
        }
    }
    if (!make || !free_) {
        return NULL;
    }
    memset(free_, 0, sizeof(*free_));
    memcpy(free_->sid, sid, 16);
    free_->used = 1;
    glGenTextures(1, &free_->tex);
    glBindTexture(GL_TEXTURE_2D, free_->tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return free_;
}

static void scan_free(GlScan *c)
{
    scan_before_change(c);
    if (c && c->used) {
        glDeleteTextures(1, &c->tex);
        memset(c, 0, sizeof(*c));
    }
}

/* an EGL window's swap: its frame becomes the GCE surface's image (no read-back to the guest) */
/* Debugging: SYBORG_GL_DUMP=N:DIR writes every surface (resolved colour, RGBA, bottom row first as GL
 * reads it) to DIR/surf-<owner>-<id>-<w>x<h>.pam at the N-th VG present (from 1); N = 0: at every present,
 * overwriting (the last present's state stays). */
static void dump_surf(gpointer k, gpointer v, gpointer u)
{
    GlSurf *g = v;
    const char *dir = u;
    static unsigned present_no;
    (void)k;
    if (!g->fbo || !g->w || !g->h) {
        return;
    }
    bind_read(g);
    size_t n = (size_t)g->w * g->h * 4;
    uint8_t *px = g_malloc(n);
    glReadPixels(0, 0, g->w, g->h, GL_RGBA, GL_UNSIGNED_BYTE, px); gls_kn("readpx");
    g_autofree char *path = g_strdup_printf("%s/surf-%08x-%08x-%ux%u.pam", dir, g->owner, g->id, g->w, g->h);
    FILE *f = fopen(path, "wb");
    if (f) {
        fprintf(f, "P7\nWIDTH %u\nHEIGHT %u\nDEPTH 4\nMAXVAL 255\nTUPLTYPE RGB_ALPHA\nENDHDR\n", g->w, g->h);
        fwrite(px, 1, n, f);
        fclose(f);
    }
    g_free(px);
    (void)present_no;
}

/* A guest upload of an image that is being rendered into (its target surface key|1 is live): the CPU changed
 * the image (the guest read the target's pixels back first, VG_TEXREAD, then wrote its copy and uploaded it),
 * so the new pixels go into the target, which every draw of the image samples (vg_fill: the target wins over
 * the upload). Without this, alf's render buffers kept their cleared pixels after vgImageSubData and the N8
 * drew a transparent screen once its effect path was on (EGL vendor "Broadcom"). The copy is the guest's own
 * copy-in at bind: a fill with the upload (texture only), source blend, over the whole image. */
static void tex_into_target(SyborgGlState *s, uint32_t key, uint32_t w, uint32_t h)
{
    if (!find_surf(s, key | 1) || !find_tex(s, key)) {
        return;
    }
    union { float f; uint32_t u; } one = { 1.0f }, zero = { 0.0f }, fw = { (float)w }, fh = { (float)h };
    uint32_t c[6 + 14 + 1 + 1 + 16] = {
        key | 1, 0, 0x2000 /* VG_BLEND_SRC */, 1 /* image draw */, 0xffffffffu, 14,
        key, w, h, 0 /* nearest */, SYGL_VG_TEXTURE_ONLY,
        one.u, zero.u, zero.u, zero.u, one.u, zero.u, zero.u, zero.u, one.u,
        0,                                       /* no scissoring */
        4,
        zero.u, zero.u, fw.u, zero.u,  fw.u, zero.u, fw.u, fh.u,
        fw.u, fh.u, zero.u, fh.u,      zero.u, fh.u, zero.u, zero.u,
    };
    vg_fill(s, c, G_N_ELEMENTS(c));
}

static void vg_dump_maybe(SyborgGlState *s)
{
    static unsigned presents, at;
    static char *dir;
    static bool init;
    if (!init) {
        const char *e = getenv("SYBORG_GL_DUMP");
        init = true;
        if (e && strchr(e, ':')) {
            at = strtoul(e, NULL, 10);
            dir = g_strdup(strchr(e, ':') + 1);
        }
    }
    if (!dir || (++presents != at && at)) {
        return;
    }
    g_mkdir_with_parents(dir, 0755);
    g_hash_table_foreach(s->surfs, dump_surf, dir);
    if (at) {
        warn_report("syborg-gl: present %u: surfaces dumped to %s", presents, dir);
    }
}

/* ---- EGL_NOK_image_endpoint helpers: textures from a GCE surface's host image, or from another texture */
static void tex_copy_from(SyborgGlState *s, GLuint src, uint32_t w, uint32_t h, GlTex *t)
{
    GLuint fbo;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, src, 0);
    glBindTexture(GL_TEXTURE_2D, t->tex);
    glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 0, 0, w, h, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &fbo);
    mem_add(t->owner, (int64_t)w * h * 4 - (int64_t)t->mem);
    t->mem = (uint64_t)w * h * 4;
    t->w = w; t->h = h; t->gen++;
}

/* only an image that has been presented on the host (its pixels are a host texture); a surface drawn in guest
   memory is read by the consumer itself (syvg uploads it) */
static int tex_from_scan(SyborgGlState *s, const uint32_t *a)
{
    GlScan *c = find_scan(s, a + 1, 0);
    if (!c || !c->host || !c->w || !c->h) {
        return -1;
    }
    GlTex *t = get_tex(s, a[0]);
    if (!t) {
        return -1;
    }
    tex_copy_from(s, c->tex, c->w, c->h, t);
    return 0;
}

static int tex_copy(SyborgGlState *s, const uint32_t *a)
{
    uint32_t keep = gl_ex->owner;
    if (a[2] && !gl_ex->host_batch) {
        refuse(s, "TEX_COPY from another owner", a[1], a[2]);
        return -1;
    }
    if (a[2]) {
        gl_ex->owner = a[2];
    }
    GlTex *src = find_tex(s, a[1]);
    gl_ex->owner = keep;
    if (!src || !src->w || !src->h) {
        return -1;
    }
    GlTex *t = get_tex(s, a[0]);
    if (!t) {
        return -1;
    }
    tex_copy_from(s, src->tex, src->w, src->h, t);
    return 0;
}

/* 0, or -1 when refused (the command fails: the presenting app sees it) */
static int vg_present(SyborgGlState *s, const uint32_t *a)
{
    GlSurf *g = find_surf(s, a[0]);
    GlScan *c = g ? find_scan(s, a + 1, 1) : NULL;
    if (!c) {
        return 0;
    }
    /* S3 / review H1: a scan-out image is its first presenter's, whether or not it holds a host image yet
       (an entry the compositor made for a guest-memory layer is unclaimed: owner 0); one process claims at
       most SCAN_PER_OWNER (the table is shared) */
    if (c->owner && c->owner != gl_ex->owner) {
        refuse(s, "present into another process's GCE surface", a[1], c->owner);
        return -1;
    }
    if (!c->owner) {
        int mine = 0;
        for (int i = 0; i < MAX_SCAN; i++) {
            mine += s->scan[i].used && s->scan[i].owner == gl_ex->owner;
        }
        if (mine >= SCAN_PER_OWNER) {
            refuse(s, "too many GCE surfaces presented by one process", a[1], mine);
            return -1;
        }
        c->owner = gl_ex->owner;
    }
    if (syborg_gl_present_swap && g->undef_scan == c) {
        /* nothing drawn since the last present into this image: it already shows the surface (present_swap) */
        vg_dump_maybe(s);
        syvg_endpoint_updated(a + 1, -1, 0, 0, g->w, g->h);
        return 0;
    }
    if (syborg_gl_present_swap && c->host && c->w == g->w && c->h == g->h && c->tex && !g->msfbo && !g->adopted &&
        !g->gl2) {
        surf_need(g, 0);                /* its content in its own storage (another image held it) */
        scan_before_change(c);          /* another surface's content in this image goes back first */
        GLuint t = c->tex;
        c->tex = g->color;
        g->color = t;
        glBindFramebuffer(GL_FRAMEBUFFER, g->fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g->color, 0);
        g->undef_scan = c;
        c->undef_surf = g;
        gls_swaps++;
        vg_dump_maybe(s);
        syvg_endpoint_updated(a + 1, -1, 0, 0, g->w, g->h);
        return 0;
    }
    scan_before_change(c);
    bind_read(g);
    glBindTexture(GL_TEXTURE_2D, c->tex);
    if (c->w != g->w || c->h != g->h || !c->host) {
        glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 0, 0, g->w, g->h, 0);
    } else {
        glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, g->w, g->h);
    }
    c->w = g->w; c->h = g->h; c->host = 1; c->fmt = 4;
    vg_dump_maybe(s);
    syvg_endpoint_updated(a + 1, -1, 0, 0, g->w, g->h);     /* consumers of this surface (endpoints) */
    return 0;
}

/* a layer's image from guest memory (rows top-down, the guest's pixel format) */
static int scan_upload(SyborgGlState *s, GlScan *c, const SyglLayer *l)
{
    scan_before_change(c);
    uint32_t bpp = l->fmt == 3 ? 2 : 4;
    if (!l->va || !l->w || !l->h || l->w > 4096 || l->h > 4096 || l->stride < l->w * bpp ||
        l->stride > 4096 * 4 * 4) {     /* S6: the stride's span too */
        return -1;
    }
    size_t bytes = (size_t)l->stride * (l->h - 1) + l->w * bpp;
    /* phase 4: the surface's pixels in place when they are one run of host memory (GCE surfaces are
       physically contiguous), else a copy */
    const uint8_t *px = gl_rp.on ? gl_replay_take(l->va, bytes) : user_map_read(s, l->va, bytes);
    if (gl_rp.on) {
        if (!px) {
            return -1;
        }
    } else if (px) {
        s->st_in_direct += bytes;
    } else {
        if (GL_ROOM(s->cpix, s->cpixcap, bytes) || gmem_rw(s, l->va, s->cpix, bytes, false)) {
            return -1;
        }
        px = s->cpix;
        s->st_in_copied += bytes;
    }
    if (!gl_rp.on) {
        gl_capture_payload(s, GL_PAY_READ, l->va, px, bytes, true);
    }
    glBindTexture(GL_TEXTURE_2D, c->tex);
    GLenum fmt = bpp == 2 ? GL_RGB : GL_RGBA, type = bpp == 2 ? GL_UNSIGNED_SHORT_5_6_5 : GL_UNSIGNED_BYTE;
    /* phase 4: the texture already has this size and format (a guest-memory layer redrawn): update it in
       place instead of re-specifying it */
    bool same = !c->host && c->w == l->w && c->h == l->h && c->fmt == l->fmt;
    if (l->stride % bpp == 0 && s->es3) {
        glPixelStorei(GL_UNPACK_ROW_LENGTH, l->stride / bpp);
        if (same) {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, l->w, l->h, fmt, type, px);
        } else {
            glTexImage2D(GL_TEXTURE_2D, 0, fmt, l->w, l->h, 0, fmt, type, px);
        }
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    } else {
        /* GLES 2 (no UNPACK_ROW_LENGTH): one upload of tightly packed rows, repacked first when the stride has
           padding. It was one glTexSubImage2D per row: PowerVR SGX530 (Nokia N9, 2026-12-02) took ~250 ms per
           composition, 640 driver round trips for a 360x640 layer; tests/glserver_test.py "padded stride" */
        size_t row = (size_t)l->w * bpp;
        const uint8_t *src = px;
        if (l->stride != row) {
            if (GL_ROOM(s->upk, s->upkcap, row * l->h)) {
                return -1;
            }
            for (uint32_t y = 0; y < l->h; y++) {
                memcpy(s->upk + y * row, px + (size_t)y * l->stride, row);
            }
            src = s->upk;
        }
        glPixelStorei(GL_UNPACK_ALIGNMENT, bpp == 2 && (row & 3) ? 2 : 4);
        static int orphan = -1;             /* SYBORG_GL_UPLOAD_ORPHAN=1: re-specify instead of updating in place (bisect) */
        if (orphan < 0) {
            orphan = getenv("SYBORG_GL_UPLOAD_ORPHAN") != NULL;
        }
        if (same && !orphan) {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, l->w, l->h, fmt, type, src);
        } else {
            glTexImage2D(GL_TEXTURE_2D, 0, fmt, l->w, l->h, 0, fmt, type, src);
        }
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    }
    c->w = l->w; c->h = l->h; c->fmt = l->fmt; c->host = 0;
    return 0;
}

/* the pending frame (PBO) into guest RAM through the pages translated at compose; under the
   frame seqlock. Context current, BQL held (vCPU thread or main loop). */
#define FRAME_FILE_PIXELS (2048u * 2048u * 4u)     /* the frame file's pixel area (byte 4096 on) */
static SyborgGlState *gl_dev;           /* the machine's one device (also for syvg's host batches) */

/* a composed frame becomes the screen: kept on the host (the display and the frame file show it); the
   guest's display memory is not written (it is the screen surface DSA apps draw into) */
static void frame_store(SyborgGlState *s, const uint8_t *px, uint32_t W, uint32_t H)
{
    size_t bytes = (size_t)W * H * 4;
    qemu_mutex_lock(&s->frame_lock);    /* phase 5: syborg-fb reads it on the main loop (review M2: the
                                           buffer may move here) */
    if (s->hfCap < bytes) {
        uint8_t *nf = g_try_realloc(s->hframe, bytes);
        if (!nf) {
            qemu_mutex_unlock(&s->frame_lock);
            return;
        }
        s->hframe = nf;
        s->hfCap = bytes;
    }
    if (s->frame_seq) {
        qatomic_set(&s->frame_seq[1], s->frame_seq[1] + 1);
        smp_wmb();
    }
    memcpy(s->hframe, px, bytes);
    s->hfW = W;
    s->hfH = H;
    s->hfOn = true;
    if (s->frame_seq) {
        if (bytes <= FRAME_FILE_PIXELS) {
            memcpy((uint8_t *)s->frame_seq + 4096, px, bytes);
            s->frame_seq[2] = W;
            s->frame_seq[3] = H;
            s->frame_seq[4] = 1;
        }
        smp_wmb();
        qatomic_set(&s->frame_seq[1], s->frame_seq[1] + 1);
    }
    qemu_mutex_unlock(&s->frame_lock);
}

/* true: the host frame, locked until syborg_gl_frame_done (the GL worker may be writing the next one) */
bool syborg_gl_frame(uint32_t *w, uint32_t *h, const uint8_t **px)
{
    SyborgGlState *s = gl_dev;
    if (!s) {
        return false;
    }
    qemu_mutex_lock(&s->frame_lock);
    if (!s->hfOn || !s->hframe) {
        qemu_mutex_unlock(&s->frame_lock);
        return false;
    }
    *w = s->hfW;
    *h = s->hfH;
    *px = s->hframe;
    return true;
}

void syborg_gl_frame_done(void)
{
    qemu_mutex_unlock(&gl_dev->frame_lock);
}

static void frame_write_pending(SyborgGlState *s, bool wait)
{
    if (!s->pending) {
        return;
    }
    GLenum st = glClientWaitSync(s->fence, wait ? GL_SYNC_FLUSH_COMMANDS_BIT : 0,
                                 wait ? 1000000000ull : 0);
    if (st == GL_TIMEOUT_EXPIRED && !wait) {
        timer_mod(s->rb_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 1);
        return;
    }
    if (wait) {
        s->st_async_wait++;
    }
    glDeleteSync(s->fence);
    s->fence = NULL;
    s->pending = 0;
    size_t bytes = (size_t)s->pW * s->pH * 4;
    glBindBuffer(GL_PIXEL_PACK_BUFFER, s->pbo);
    const uint8_t *px = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, bytes, GL_MAP_READ_BIT);
    if (px) {
        frame_store(s, px, s->pW, s->pH);
        glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
}

static void gl_job_frame(SyborgGlState *s);

/* main loop: the GPU may be done with the pending frame */
static void frame_timer(void *opaque)
{
    SyborgGlState *s = opaque;
    if (!s->pending || s->ready <= 0) {
        return;
    }
    if (s->worker_up) {                 /* phase 5: the worker owns the GL context */
        gl_job_frame(s);
        return;
    }
    eglMakeCurrent(s->dpy, syborg_gl_nosurf, syborg_gl_nosurf, s->ctx);
    frame_write_pending(s, false);
    eglMakeCurrent(s->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
}

/* the screen FBO (bound) into the PBO; the frame reaches guest RAM later (frame_timer) */
static int compose_async(SyborgGlState *s, uint32_t fb, uint32_t W, uint32_t H, uint32_t stride)
{
    frame_write_pending(s, true);       /* the previous frame first (normally long done) */
    size_t bytes = (size_t)W * H * 4;
    (void)fb;                           /* the frame stays on the host (b13fc67): no guest pages (S8) */
    s->pW = W; s->pH = H; s->pStride = stride;
    if (!s->pbo) {
        glGenBuffers(1, &s->pbo);
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, s->pbo);
    GLint have = 0;
    glGetBufferParameteriv(GL_PIXEL_PACK_BUFFER, GL_BUFFER_SIZE, &have);
    if ((size_t)have < bytes) {
        glBufferData(GL_PIXEL_PACK_BUFFER, bytes, NULL, GL_STREAM_READ);
    }
    glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, 0); gls_kn("readpx");
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    s->fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    glFlush();
    s->pending = 1;
    s->st_async++;
    s->st_compose++;
    timer_mod(s->rb_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 1);
    return 0;
}

/* ---- present=window (Android): the composed screen FBO straight into the app's window surface. Runs on
   the GL thread (the worker: Android sets thread=on). The picture keeps its aspect ratio (black bars) and
   is centred; swap interval 0: the newest frame replaces a pending one, the vCPU never waits for vsync. */
#ifdef __ANDROID__
#include <android/native_window.h>
#endif

static void window_drop(SyborgGlState *s)
{
    if (s->wsurf != EGL_NO_SURFACE && s->wsurf) {
        eglMakeCurrent(s->dpy, syborg_gl_nosurf, syborg_gl_nosurf, s->ctx);
        eglDestroySurface(s->dpy, s->wsurf);
    }
    s->wsurf = EGL_NO_SURFACE;
#ifdef __ANDROID__
    if (s->win) {
        ANativeWindow_release(s->win);
    }
#endif
    s->win = NULL;
}

/* the GL thread's part of syborg_gl_set_window */
static void window_take(SyborgGlState *s, void *w)
{
    window_drop(s);
    if (!w || s->ready <= 0) {
#ifdef __ANDROID__
        if (w) {
            ANativeWindow_release(w);
        }
#endif
        return;
    }
    s->win = w;
    s->wsurf = eglCreateWindowSurface(s->dpy, s->cfg, (EGLNativeWindowType)w, NULL);
    if (s->wsurf == EGL_NO_SURFACE) {
        warn_report("syborg-gl: no window surface (0x%x)", eglGetError());
        return;
    }
    eglMakeCurrent(s->dpy, s->wsurf, s->wsurf, s->ctx);
    eglSwapInterval(s->dpy, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    SYGL_TRACE(SYGL_TR_SWAP, 0);
    eglSwapBuffers(s->dpy, s->wsurf); gls_kn("swap");
    SYGL_TRACE(SYGL_TR_SWAP_END, 0);
    if (syborg_gl_after_swap) {
        syborg_gl_after_swap();         /* present=kms: the first buffer sets the panel's mode */
    }
    eglMakeCurrent(s->dpy, syborg_gl_nosurf, syborg_gl_nosurf, s->ctx);
    info_report("syborg-gl: presenting into the window");
}

static int compose_ex(SyborgGlState *s, const uint32_t *a, size_t n, int mode);
static int compose_direct_on(SyborgGlState *s);

static void present_window(SyborgGlState *s)
{
    if (compose_direct_on(s)) {         /* nothing kept to copy: the last composition again, into the window */
        if (s->lastCompN) {
            compose_ex(s, s->lastComp, s->lastCompN, 1);
        }
        return;
    }
    EGLint ww = 0, wh = 0;
    if (s->wsurf == EGL_NO_SURFACE || !s->wsurf || !s->scrFbo) {
        return;
    }
    int64_t tm = get_clock();
    eglMakeCurrent(s->dpy, s->wsurf, s->wsurf, s->ctx);
    s->st_mc_in_ns += get_clock() - tm;
    eglQuerySurface(s->dpy, s->wsurf, EGL_WIDTH, &ww);
    eglQuerySurface(s->dpy, s->wsurf, EGL_HEIGHT, &wh);
    /* window: fit, aspect kept, centred; kms: the largest integer scale, at the top (syborg_gl_present.h) */
    bool kms = s->present && !strcmp(s->present, "kms");
    SyglPlace pl = sygl_place(ww, wh, s->scrW, s->scrH, kms ? (syborg_gl_kms_fit ? 2 : 1) : 0);
    int dw = pl.w, dh = pl.h, dx = pl.x, dy = wh - pl.y - pl.h;      /* GL viewport: bottom-up */
    GLint filt = pl.nearest ? GL_NEAREST : GL_LINEAR;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    gls_pass_w = ww;
    gls_pass_h = 100000 + wh;           /* 100000 + h: the window */
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glColorMask(1, 1, 1, 1);
    glViewport(0, 0, ww, wh);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    /* the screen texture keeps the frame buffer's byte order (B, G, R, A): drawn with the composition
       shader as a host image (uFmt 4), which swaps red and blue back (a plain blit would show them swapped);
       screen row 0 is the top and the window's origin is bottom left, so v runs downwards */
    glViewport(dx, dy, dw, dh);
    cp_use(s, 4, 0, 1, 1);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, s->scrTex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filt);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filt);
    static const float q[] = { 0, 0, 0, 1,  1, 0, 1, 1,  0, 1, 0, 0,  1, 0, 1, 1,  1, 1, 1, 0,  0, 1, 0, 0 };
    glBindBuffer(GL_ARRAY_BUFFER, s->vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(q), q, GL_STREAM_DRAW);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glDisableVertexAttribArray(2);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, 0);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, (void *)8);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glEnableVertexAttribArray(2);
    glUseProgram(s->prog);
    if (syborg_gl_overlay) {
        glViewport(0, 0, ww, wh);
        syborg_gl_overlay(ww, wh, &pl, s->scrW, s->scrH);
    }
    int64_t tsw = get_clock();
    SYGL_TRACE(SYGL_TR_SWAP, 0);
    eglSwapBuffers(s->dpy, s->wsurf); gls_kn("swap");
    SYGL_TRACE(SYGL_TR_SWAP_END, 0);
    s->st_swap_ns += get_clock() - tsw;
    int64_t ta = get_clock();
    if (syborg_gl_after_swap) {
        syborg_gl_after_swap();         /* present=kms: the buffer onto the panel (page flip) */
    }
    int64_t tb = get_clock();
    eglMakeCurrent(s->dpy, syborg_gl_nosurf, syborg_gl_nosurf, s->ctx);
    s->st_after_ns += tb - ta;
    s->st_mc_out_ns += get_clock() - tb;
    glEnable(GL_SCISSOR_TEST);
    s->st_presents++;
}

static SyborgGlState *gls_dev;          /* the device (stats printing from glserver --replay) */

/* SYBORG_GL_STATS / SYBORG_GL_COUNTS: the counts per presented frame since the last call (the measurement step of
   docs/research/n9-speed-roadmap.md: what the renderer fixes would remove). One line, parsed by
   tools/hosted/n9/uibench.py and tests/glserver_counts_test.py. */
static __attribute__((unused)) void syborg_gl_print_counts(void)
{
    SyborgGlState *s = GlsState;
    if (!s) {
        return;
    }
    static uint64_t last[28];
    uint64_t now[28] = { s->st_compose, gls_cl_layers, gls_cl_px, gls_cl_opaque_px, gls_cl_hidden, gls_cl_hidden_px,
                         gls_sb_copies[1], gls_sb_copies[2], gls_sb_copies[3], gls_sb_bytes, s->st_fills, gls_texup,
                         gls_tex_bytes, gls_fb_changes, gls_draws, (uint64_t)gls_cover_px, gls_vf_kind[0],
                         gls_vf_kind[1], gls_vf_kind[2], gls_vf_kind[3], gls_vf_kind[4], gls_vf_convex, gls_vf_stencil,
                         gls_vf_scissor, gls_vf_full, (uint64_t)gls_fan_px, gls_clears, gls_fb_binds };
    double d[28];
    for (int k = 0; k < 28; k++) {
        d[k] = (double)(now[k] - last[k]);
        last[k] = now[k];
    }
    double f = d[0] ? d[0] : 1;
    fprintf(stderr, "syborg-gl: counts per frame (%.0f frames): layers %.2f px %.0f opaque-blended px %.0f hidden %.2f "
            "hidden-px %.0f sblend-copies multiply %.2f darken %.2f lighten %.2f sblend-bytes %.0f fills %.2f "
            "fill-cover-px %.0f uploads %.2f upload-bytes %.0f rt-changes %.2f draws %.2f fills-colour %.2f image %.2f "
            "pattern %.2f linear %.2f radial %.2f convex %.2f stencil %.2f scissored %.2f full-image %.2f fan-px %.0f "
            "clears %.2f fb-binds %.2f\n", d[0], d[1] / f, d[2] / f,
            d[3] / f, d[4] / f, d[5] / f, d[6] / f, d[7] / f, d[8] / f, d[9] / f, d[10] / f, d[15] / f, d[11] / f,
            d[12] / f, d[13] / f, d[14] / f, d[16] / f, d[17] / f, d[18] / f, d[19] / f, d[20] / f, d[21] / f,
            d[22] / f, d[23] / f, d[24] / f, d[25] / f, d[26] / f, d[27] / f);
}
static __attribute__((unused)) void syborg_gl_print_ops(void)
{
    fprintf(stderr, "syborg-gl: present_swap: %" PRIu64 " swaps, %" PRIu64 " restores, %" PRIu64 " restores not needed;",
            gls_swaps, gls_restores, gls_restores_skipped);
    for (int i = 0; i < 8 && gls_restore_from[i].n; i++) {
        fprintf(stderr, " op %u (%06x):%" PRIu64, (unsigned)((uintptr_t)gls_restore_from[i].at >> 24),
                (unsigned)((uintptr_t)gls_restore_from[i].at & 0xffffff), gls_restore_from[i].n);
    }
    fprintf(stderr, "\n");
    fprintf(stderr, "syborg-gl: passes by target (w x h: passes draws clears clear-only; -h compose, 1000hh window):");
    for (int i = 0; i < 24 && gls_pass[i].passes; i++) {
        fprintf(stderr, " %dx%d:%" PRIu64 "/%" PRIu64 "/%" PRIu64 "/%" PRIu64, gls_pass[i].w, gls_pass[i].h, gls_pass[i].passes,
                gls_pass[i].draws, gls_pass[i].clears, gls_pass[i].empty);
    }
    fprintf(stderr, "\n");
    if (gls_dev) {
        SyborgGlState *s = gls_dev;
        fprintf(stderr, "syborg-gl: present %.1f ms (MakeCurrent in %.1f, swap %.1f, after-swap %.1f, MakeCurrent out %.1f)\n",
                s->st_present_ns / 1e6, s->st_mc_in_ns / 1e6, s->st_swap_ns / 1e6, s->st_after_ns / 1e6,
                s->st_mc_out_ns / 1e6);
    }
    fprintf(stderr, "syborg-gl: host ms by command (op:count:ms):");
    for (int k = 0; k < 64; k++) {
        if (gls_op_n[k]) {
            fprintf(stderr, " %d:%" PRIu64 ":%.0f", k, gls_op_n[k], gls_op_ns[k] / 1e6);
        }
    }
    fprintf(stderr, "\n");
}         /* eglMakeCurrent calls, context changes, time in them */

/* compose_ex mode 0: into the screen texture, then presented / read back (as before); 1: straight into the panel's
   window (compose_direct); 2: into the screen texture only (a screenshot of the last composition) */
static int compose_direct_on(SyborgGlState *s)
{
    return syborg_gl_compose_direct && s->present && !strcmp(s->present, "kms") && s->wsurf &&
           (syborg_gl_nosurf == s->wsurf || syborg_gl_present_frame);
}

static int compose(SyborgGlState *s, const uint32_t *a, size_t n)
{
    if (!GL_ROOM(s->lastComp, s->lastCompCap, n * 4)) {
        memcpy(s->lastComp, a, n * 4);
        s->lastCompN = n;
    }
    return compose_ex(s, a, n, compose_direct_on(s) ? 1 : 0);
}

/* the last composition into the screen texture (glserver's screenshot with compose_direct, where it is not kept) */
void syborg_gl_compose_screen_texture(SyborgGlState *s)
{
    if (compose_direct_on(s) && s->lastCompN) {
        compose_ex(s, s->lastComp, s->lastCompN, 2);
    }
}

/* a composition layer that covers what is under it: full opacity and no alpha used (the OPAQUE flag, or a guest
   buffer without alpha) [inferred: a host image of an XRGB surface may still hold alpha below 255 (its program reads
   the texture's alpha), so only the flag counts for it] */
static int layer_opaque(SyborgGlState *s, const SyglLayer *l)
{
    if (l->alpha < 255) {
        return 0;
    }
    if (l->fmt & SYGL_LAYER_OPAQUE) {
        return 1;
    }
    uint32_t f = l->fmt & 0xff;
    if (f != 0 && f != 3) {
        return 0;
    }
    GlScan *c = find_scan(s, l->sid, 0);
    return !c || !c->host;              /* no image yet: it comes from guest memory (a later layer, first frame) */
}

/* SYBORG_GL_STATS / SYBORG_GL_COUNTS: layer i's pixels (its destination on the screen, sw x sh), whether it is opaque
   (blended for nothing: compose_ex blends every layer) and whether a later opaque layer hides it whole */
static void count_layer(SyborgGlState *s, const uint32_t *a, uint32_t nl, uint32_t i, uint32_t sw, uint32_t sh)
{
    const SyglLayer *l = (const SyglLayer *)(a + 5 + i * SYGL_LAYER_WORDS);
    int x0 = MAX(l->dx0, 0), y0 = MAX(l->dy0, 0), x1 = MIN(l->dx1, (int)sw), y1 = MIN(l->dy1, (int)sh);
    uint64_t px = x1 > x0 && y1 > y0 ? (uint64_t)(x1 - x0) * (y1 - y0) : 0;
    gls_cl_layers++;
    gls_cl_px += px;
    if (layer_opaque(s, l)) {
        gls_cl_opaque_px += px;
    }
    for (uint32_t j = i + 1; j < nl; j++) {
        const SyglLayer *o = (const SyglLayer *)(a + 5 + j * SYGL_LAYER_WORDS);
        if (o->dx0 <= x0 && o->dy0 <= y0 && o->dx1 >= x1 && o->dy1 >= y1 && layer_opaque(s, o)) {
            gls_cl_hidden++;
            gls_cl_hidden_px += px;
            break;
        }
    }
}

static int compose_ex(SyborgGlState *s, const uint32_t *a, size_t n, int mode)
{
    gls_dev = s;
    uint32_t fb = a[0], W = a[1], H = a[2], stride = a[3], nl = a[4] & 0xffff;
    uint32_t rot = (a[4] >> 24) & 3;    /* the screen's rotation: layers are in rotated coordinates */
    if (n < 5 + (size_t)nl * SYGL_LAYER_WORDS || !W || !H || W > 4096 || H > 4096 || stride < W * 4) {
        return -1;
    }
    EGLint ww = 0, wh = 0;
    SyglPlace pl = { 0 };
    if (mode == 1) {
        eglQuerySurface(s->dpy, s->wsurf, EGL_WIDTH, &ww);
        eglQuerySurface(s->dpy, s->wsurf, EGL_HEIGHT, &wh);
        pl = sygl_place(ww, wh, W, H, syborg_gl_kms_fit ? 2 : 1);
    }
    if (s->scrW != W || s->scrH != H) {
        if (!s->scrFbo) {
            glGenFramebuffers(1, &s->scrFbo);
            glGenTextures(1, &s->scrTex);
        }
        glBindTexture(GL_TEXTURE_2D, s->scrTex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        tex_clamp();
        glBindFramebuffer(GL_FRAMEBUFFER, s->scrFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s->scrTex, 0);
        s->scrW = W; s->scrH = H;
    }
    glColorMask(1, 1, 1, 1);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_DEPTH_TEST);
    glClearColor(0, 0, 0, 1);
    if (mode == 1) {                    /* the window: cleared whole, the screen drawn into the panel placement */
        if (syborg_gl_present_frame) {
            gls_pf_target(ww, wh);      /* --present-thread: a frame texture of the window's size instead */
        } else {
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
        }
        gls_pass_w = ww;
        gls_pass_h = 100000 + wh;
        glDisable(GL_SCISSOR_TEST);
        glViewport(0, 0, ww, wh);
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_SCISSOR_TEST);
        glViewport(pl.x, wh - pl.y - pl.h, pl.w, pl.h);
        glScissor(pl.x, wh - pl.y - pl.h, pl.w, pl.h);
    } else {
        /* screen rows top-down: GL row y = screen row y */
        glBindFramebuffer(GL_FRAMEBUFFER, s->scrFbo);
        gls_pass_w = W;
        gls_pass_h = -(int)H;           /* negative: the composition target */
        glViewport(0, 0, W, H);
        glScissor(0, 0, W, H);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    glActiveTexture(GL_TEXTURE0);
    glBindBuffer(GL_ARRAY_BUFFER, s->vbo);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glDisableVertexAttribArray(2);
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    for (uint32_t i = 0; i < nl; i++) {
        SyglLayer lc = *(const SyglLayer *)(a + 5 + i * SYGL_LAYER_WORDS);
        uint32_t lrot = (lc.fmt >> 8) & 3;    /* the layer's source rotation (anticlockwise, OpenWF-C) */
        bool opaque = lc.fmt & SYGL_LAYER_OPAQUE;   /* the layer ignores its surface's alpha (gce flags) */
        lc.fmt &= 0xff;
        const SyglLayer *l = &lc;
        GlScan *c = find_scan(s, l->sid, 1);
        if (!c) {
            continue;
        }
        if (!c->host && (l->dirty || c->w != l->w || c->h != l->h || c->fmt != l->fmt) && scan_upload(s, c, l)) {
            continue;
        }
        if (!c->w || !c->h || l->dx1 <= l->dx0 || l->dy1 <= l->dy0 || !l->alpha) {
            continue;
        }
        if (SYGL_DIAG && getenv("SYBORG_GL_DUMP_LAYERS") && s->st_compose == 600) {   /* debugging: the layers of one
                                                                          composition (the 600th), as PPM */
            {
                GLuint f;
                uint8_t *px = g_malloc((size_t)c->w * c->h * 4);
                glGenFramebuffers(1, &f);
                glBindFramebuffer(GL_FRAMEBUFFER, f);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, c->tex, 0);
                glReadPixels(0, 0, c->w, c->h, GL_RGBA, GL_UNSIGNED_BYTE, px); gls_kn("readpx");
                char fn[256];
                snprintf(fn, sizeof(fn), "%s/layer-%08x-%ux%u-%s.ppm", getenv("SYBORG_GL_DUMP_LAYERS"),
                         l->sid[0], c->w, c->h, c->host ? "host" : "guest");
                FILE *o = fopen(fn, "wb");
                if (o) {
                    fprintf(o, "P6 %u %u 255\n", c->w, c->h);
                    for (uint32_t y = 0; y < c->h; y++) {
                        for (uint32_t x = 0; x < c->w; x++) {
                            fwrite(px + ((size_t)y * c->w + x) * 4, 1, 3, o);
                        }
                    }
                    fclose(o);
                }
                g_free(px);
                glDeleteFramebuffers(1, &f);
                glBindFramebuffer(GL_FRAMEBUFFER, s->scrFbo);
            }
        }
        float sx0 = l->sx0, sy0 = l->sy0, sx1 = l->sx1, sy1 = l->sy1;
        if (sx1 <= sx0 || sy1 <= sy0) {
            sx0 = sy0 = 0; sx1 = c->w; sy1 = c->h;
        }
        float u0 = sx0 / c->w, u1 = sx1 / c->w, v0 = sy0 / c->h, v1 = sy1 / c->h;
        if (c->host) {                                /* GL rows bottom-up */
            v0 = 1.0f - v0; v1 = 1.0f - v1;
        }
        int scaled = (l->dx1 - l->dx0) != (int)(sx1 - sx0) || (l->dy1 - l->dy0) != (int)(sy1 - sy0);
        glBindTexture(GL_TEXTURE_2D, c->tex);
        GLint cf = s->filter == 1 ? GL_NEAREST : (scaled || s->filter == 2) ? GL_LINEAR : GL_NEAREST;
        if (mode == 1 && !pl.nearest) {
            cf = GL_LINEAR;             /* scaled to the panel (the present's filter) */
        }
        /* experiments (N9 2026-12-03, measurement build): which part of a layer draw costs: X_CNOBLEND no blending,
           X_CNEAREST nearest filtering, X_CPLAINTEX an ordinary uploaded texture of the same size instead of the
           layer's (a render target's texture: its memory layout may be slower to sample) */
        static int xnb = -1, xne, xpt;
        static GLuint xtex;
        static uint32_t xtw, xth;
        if (xnb < 0) {
            xnb = SYGL_DIAG && getenv("SYBORG_GL_X_CNOBLEND") != NULL;
            xne = SYGL_DIAG && getenv("SYBORG_GL_X_CNEAREST") != NULL;
            xpt = SYGL_DIAG && getenv("SYBORG_GL_X_CPLAINTEX") != NULL;
        }
        if (SYGL_DIAG && xpt) {
            if (!xtex || xtw != c->w || xth != c->h) {
                uint32_t *px = g_malloc((size_t)c->w * c->h * 4);
                for (size_t k = 0; k < (size_t)c->w * c->h; k++) {
                    px[k] = 0xff000000u | (uint32_t)(k * 2654435761u >> 8);
                }
                if (!xtex) {
                    glGenTextures(1, &xtex);
                }
                glBindTexture(GL_TEXTURE_2D, xtex);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, c->w, c->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
                g_free(px);
                xtw = c->w;
                xth = c->h;
            }
            glBindTexture(GL_TEXTURE_2D, xtex);
        }
        if (SYGL_DIAG && xne) {
            cf = GL_NEAREST;
        }
        if (SYGL_DIAG && xnb) {
            glDisable(GL_BLEND);
        }
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, cf);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, cf);
        cp_use(s, c->host ? (opaque ? 6 : 4) : (opaque && (c->fmt == 1 || c->fmt == 2) ? 0 : (int)c->fmt), mode == 1, W, H);
        glUniform1f(s->cpAlpha, MIN(l->alpha, 255u) / 255.0f);
        float x0 = l->dx0, y0 = l->dy0, x1 = l->dx1, y1 = l->dy1;
        /* the source's corners for the destination's TL, TR, BR, BL: turned anticlockwise by lrot */
        float cu[4] = { u0, u1, u1, u0 }, cv[4] = { v0, v0, v1, v1 };
        float tu[4], tv[4];
        for (int k = 0; k < 4; k++) {
            tu[k] = cu[(k + lrot) & 3];
            tv[k] = cv[(k + lrot) & 3];
        }
        float q[24] = { x0, y0, tu[0], tv[0],  x1, y0, tu[1], tv[1],  x1, y1, tu[2], tv[2],
                        x0, y0, tu[0], tv[0],  x1, y1, tu[2], tv[2],  x0, y1, tu[3], tv[3] };
        for (int k = 0; k < 24 && rot; k += 4) {     /* rotated screen -> the panel */
            float lx = q[k], ly = q[k + 1];
            q[k] = rot == 1 ? W - ly : rot == 2 ? W - lx : ly;
            q[k + 1] = rot == 1 ? lx : rot == 2 ? H - ly : H - lx;
        }
        for (int k = 0; k < 24 && mode == 1; k += 4) {  /* the window's rows bottom-up: screen row 0 at its top */
            q[k + 1] = H - q[k + 1];
        }
        glBufferData(GL_ARRAY_BUFFER, sizeof(q), q, GL_STREAM_DRAW);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, 0);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, (void *)8);
        if (syborg_gl_compose_skip < 0) {   /* SYBORG_GL_COMPOSE_SKIP=1: no layer draws (N9 bisect, 2026-12-02) */
            syborg_gl_compose_skip = SYGL_DIAG && getenv("SYBORG_GL_COMPOSE_SKIP") != NULL;
        }
        if (!SYGL_DIAG || !syborg_gl_compose_skip) {
            glDrawArrays(GL_TRIANGLES, 0, 6);
        }
        if (gls_counting < 0) {
            gls_counting = SYGL_DIAG && (getenv("SYBORG_GL_STATS") || getenv("SYBORG_GL_COUNTS"));
        }
        if (SYGL_DIAG && gls_counting) {
            count_layer(s, a, nl, i, rot & 1 ? H : W, rot & 1 ? W : H);
        }
        s->st_layers++;
    }
    glDisable(GL_BLEND);
    glEnableVertexAttribArray(2);
    glUseProgram(s->prog);
    if (mode == 2) {
        return 0;                       /* a screenshot's screen texture: nothing presented */
    }
    if (mode == 1) {                    /* the window: the server's overlay, then on the panel as present_window does */
        int64_t tp = get_clock();
        glViewport(0, 0, ww, wh);
        if (syborg_gl_present_frame) {
            /* --present-thread: the frame's render kicked (a flush waits for nothing); the present thread draws it
               into the window, its key strip on top, and swaps */
            glFlush();
            syborg_gl_present_frame(gls_pf_tex[gls_pf_slot], gls_pf_slot, ww, wh, &pl, W, H);
            gls_pf_slot ^= 1;
        } else if (syborg_gl_overlay) {
            syborg_gl_overlay(ww, wh, &pl, W, H);
        }
        if (syborg_gl_present_frame) {
            /* swapped by the present thread */
        } else if (syborg_gl_deferred_swap) {
            gls_swap_pending = 1;       /* syborg_gl_finish_swap, once the server has answered */
        } else {
            gls_window_swap();
        }
        glEnable(GL_SCISSOR_TEST);
        s->st_presents++;
        if (SYGL_DIAG && s->st_presents % 300 == 0) {
            gls_kn_print();             /* SYBORG_GL_X_KICKLOG on a live phone: the totals so far, every 300 presents */
        }
        s->st_present_ns += get_clock() - tp;
        s->st_compose++;
        return 0;
    }
    /* the finished screen into the frame buffer */
    size_t bytes = (size_t)W * H * 4;
    if (s->present && (!strcmp(s->present, "window") || !strcmp(s->present, "kms"))) {
        int64_t tp = get_clock();
        present_window(s);              /* Android, a phone's panel: on the screen, no read-back */
        s->st_present_ns += get_clock() - tp;
        s->st_compose++;
        return 0;
    }
    if (s->es3 && gl_cpu() && !getenv("SYBORG_GL_SYNC_READBACK")) {
        return compose_async(s, fb, W, H, stride);
    }
    if (GL_ROOM(s->pix, s->pixcap, bytes)) {
        return -1;
    }
    int64_t tr = get_clock();
    glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, s->pix); gls_kn("readpx");
    s->st_read_ns += get_clock() - tr;
    s->st_compose++;
    frame_store(s, s->pix, W, H);
    (void)fb;
    (void)stride;
    return 0;
}

static uint32_t run_batch(SyborgGlState *s);
static uint32_t exec_cmds(SyborgGlState *s, size_t total);

/* one kick, timed: the vCPU waits for all of it (the guest does not run meanwhile) */
static uint32_t run(SyborgGlState *s)
{
    int64_t t0 = get_clock();
    gl_ex->last_fn = 0;
    uint32_t r = run_batch(s);
    if (!s->worker_up) {
        gl_tmp_trim(s);                 /* (the worker trims after each job) */
    }
    if (gl_ex->va && gl_ex->last_fn) {          /* which call the guest waited for */
        uint32_t f = gl_ex->last_fn & 0xffff, k = (gl_ex->last_fn >> 16) == SYGL_VG2 ? MIN(f, 127u) : 128 + MIN(f, 31u);
        s->st_end[k]++;
    }
    if (s->ready > 0 && !s->worker_up && !syborg_gl_keep_current) {   /* free for frame_timer on the main loop */
        eglMakeCurrent(s->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }
    int64_t now = get_clock();
    s->st_kicks++;
    s->st_kick_ns += now - t0;
    if (gls_counting < 0) {
        gls_counting = SYGL_DIAG && (getenv("SYBORG_GL_STATS") || getenv("SYBORG_GL_COUNTS"));
    }
    if (SYGL_DIAG && now - (int64_t)s->st_last_print > 5000000000LL && gls_counting) {
        s->st_last_print = now;
        syborg_gl_print_counts();
    }
    if (SYGL_DIAG && s->st_last_print == (uint64_t)now && getenv("SYBORG_GL_STATS")) {
        fprintf(stderr, "syborg-gl: compose's present %.1f ms (MakeCurrent in %.1f, swap %.1f, after-swap %.1f, MakeCurrent out "
                "%.1f ms), layers %" PRIu64 "\n", s->st_present_ns / 1e6, s->st_mc_in_ns / 1e6, s->st_swap_ns / 1e6,
                s->st_after_ns / 1e6, s->st_mc_out_ns / 1e6, s->st_layers);
        fprintf(stderr, "syborg-gl: eglMakeCurrent %" PRIu64 " calls, %" PRIu64 " context changes, %.1f ms\n", gls_mc,
                gls_mc_ctx, gls_mc_ns / 1e6);
        fprintf(stderr, "syborg-gl: host ms by command (op:count:ms):");
        for (int k = 0; k < 64; k++) {
            if (gls_op_n[k]) {
                fprintf(stderr, " %d:%" PRIu64 ":%.0f", k, gls_op_n[k], gls_op_ns[k] / 1e6);
            }
        }
        fprintf(stderr, "\n");
        fprintf(stderr, "syborg-gl: OpenVG fills touched %.1f Mpixels in stencil fans, %.1f Mpixels in covers\n",
                gls_fan_px / 1e6, gls_cover_px / 1e6);
        fprintf(stderr, "syborg-gl: GPU work: %" PRIu64 " render-target changes, %" PRIu64 " clears, %" PRIu64 " draws, %" PRIu64
                " copies to textures, %" PRIu64 " texture uploads\n", gls_fb_changes, gls_clears, gls_draws, gls_copytex, gls_texup);
        fprintf(stderr, "syborg-gl: kicks %" PRIu64 " in %.1f ms, composes %" PRIu64 " in %.1f ms "
                "(sync read-back %.1f ms, async %" PRIu64 ", of which waited %" PRIu64 "), fills %" PRIu64 "\n",
                s->st_kicks, s->st_kick_ns / 1e6, s->st_compose, s->st_compose_ns / 1e6,
                s->st_read_ns / 1e6, s->st_async, s->st_async_wait, s->st_fills);
        {   /* the numbers the guest's GPU memory monitor (GOOM) reads (EGL_NOK_resource_profiling) */
            uint32_t own[16];
            uint64_t by[16], used = 0;
            int n = syborg_gl_mem_usage(own, by, 16, &used);
            GString *m = g_string_new(NULL);
            g_string_printf(m, "syborg-gl: GPU memory %.1f of %u MB in use by %d processes:", used / 1048576.0,
                            (unsigned)(syborg_gl_mem_total() >> 20), n);
            for (int k = 0; k < n && k < 16; k++) {
                g_string_append_printf(m, " %u:%.1f", own[k], by[k] / 1048576.0);
            }
            fprintf(stderr, "%s\n", m->str);
            g_string_free(m, TRUE);
        }
        {   /* host time per function since the last line: VG fn, EGL 128+fn, in ms (the ones over 1 ms) */
            static uint64_t tlast[192];
            GString *v = g_string_new("syborg-gl: host ms by function (VG fn / EGL 128+fn):");
            for (int k = 0; k < 192; k++) {
                uint64_t d = syborg_gl_fn_ns[k] - tlast[k];
                if (d >= 1000000) {
                    g_string_append_printf(v, " %d:%.0f", k, d / 1e6);
                }
                tlast[k] = syborg_gl_fn_ns[k];
            }
            fprintf(stderr, "%s\n", v->str);
            g_string_free(v, TRUE);
        }
        {   /* every VG call since the last line (src/syvg/vg2_fn.h numbers) */
            extern uint64_t syvg_fn_count[128], syvg_subdata_pixels;
            static uint64_t last[128], lastpx;
            GString *v = g_string_new("syborg-gl: VG calls (fn:count):");
            for (int k = 0; k < 128; k++) {
                if (syvg_fn_count[k] != last[k]) {
                    g_string_append_printf(v, " %d:%" PRIu64, k, syvg_fn_count[k] - last[k]);
                    last[k] = syvg_fn_count[k];
                }
            }
            g_string_append_printf(v, "; vgImageSubData %.1f Mpixels", (syvg_subdata_pixels - lastpx) / 1e6);
            {   /* texture read-backs (vghost.cpp khrHostSync: a CPU operation on an image the GPU drew into) */
                extern unsigned long long syvg_texread_pixels;
                static unsigned long long lastrb;
                extern unsigned long long syvg_gpu_clear_pixels, syvg_upload_pixels, syvg_texsub_pixels;
                static unsigned long long lastgc, lastup, lastts;
                g_string_append_printf(v, "; straight into textures %.1f Mpixels", (syvg_texsub_pixels - lastts) / 1e6);
                lastts = syvg_texsub_pixels;
                g_string_append_printf(v, "; texture uploads %.1f Mpixels", (syvg_upload_pixels - lastup) / 1e6);
                lastup = syvg_upload_pixels;
                g_string_append_printf(v, "; texture read-back %.1f Mpixels; image clears on the GPU %.1f Mpixels",
                                       (syvg_texread_pixels - lastrb) / 1e6, (syvg_gpu_clear_pixels - lastgc) / 1e6);
                lastrb = syvg_texread_pixels;
                lastgc = syvg_gpu_clear_pixels;
            }
            extern uint64_t syvg_egl_fn_count[64];
            static uint64_t elast[64];
            g_string_append(v, "; EGL calls (fn:count):");
            for (int k = 0; k < 64; k++) {
                if (syvg_egl_fn_count[k] != elast[k]) {
                    g_string_append_printf(v, " %d:%" PRIu64, k, syvg_egl_fn_count[k] - elast[k]);
                    elast[k] = syvg_egl_fn_count[k];
                }
            }
            lastpx = syvg_subdata_pixels;
            fprintf(stderr, "%s\n", v->str);
            g_string_free(v, TRUE);
        }
        GString *e = g_string_new("syborg-gl: kicks ended by (VG fn / EGL 128+fn):");
        for (int k = 0; k < 160; k++) {
            if (s->st_end[k]) {
                g_string_append_printf(e, " %d:%" PRIu64, k, s->st_end[k]);
            }
        }
        fprintf(stderr, "%s\n", e->str);
        g_string_free(e, true);
    }
    return r;
}

#include "syborg_gl2.h"             /* OpenGL ES 2.0 replay (gles2-host.md) */
#include "syborg_gl1.h"             /* OpenGL ES 1.1: the matrix palette, queries (gles-host.md) */
#include "syborg_gles.h"            /* OpenGL ES 1.1 and 2.0 replay: the guest only forwards (gles-host.md) */

#include "syborg_gl_capture.h"

/* the commands in gl_ex->cmd[0..total) (a guest batch, or a host one from syvg: syborg_gl_exec_host) */
/* phase 3: a run of OpenVG calls shares one flush of the RI's drawing, done before the batch's next other
   command (it may read or compose what was drawn) and at the batch's end */
static uint32_t exec_range(SyborgGlState *s, size_t from, size_t total);
static bool gl_here(SyborgGlState *s);

static void vg_settle(SyborgGlState *s)
{
    if (gl_ex->vg_dirty && !gl_ex->host_batch) {
        gl_ex->vg_dirty = false;
        syvg_vg_flush();
    }
}

/* the device's GL errors after a batch (or a worker job): logged, the first few */
static void gl_errors_drain(SyborgGlState *s, size_t total)
{
    /* glGetError waits for Mesa's glthread (a sync per batch): drained at most once a second (the device
       context's errors are only logged; apps' errors are their contexts' own, gles_get_error). 2026-11-28 (glplay
       on the Pixel 3a): with glthread on, this was the one host-side sync left in every batch */
    static int64_t last;
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    if (now - last < 1000) {
        return;
    }
    last = now;
    gl2_main(s);                        /* the errors below are the device's, not an app's */
    for (GLenum e = glGetError(); e != GL_NO_ERROR; e = glGetError()) {
        if (s->glerrors++ < 8) {   /* black frames otherwise give no clue */
            warn_report("syborg-gl: GL error 0x%x after a batch of %zu words", e, total);
        }
    }
}

static uint32_t exec_cmds(SyborgGlState *s, size_t total)
{
    uint32_t r = exec_range(s, 0, total);
    if (!r && gl_here(s)) {
        gl_errors_drain(s, total);
    }
    vg_settle(s);
    return r;
}

static void gl_capture_locked(SyborgGlState *s, const uint32_t *cmd, size_t words)
{
    if (gl_journal_init && !gl_journal && !gl_capture) {
        return;                         /* no journal (SYBORG_GL_JOURNAL unset): no lock per command */
    }
    qemu_mutex_lock(&s->cap_lock);
    gl_capture_record(s, cmd, words);
    qemu_mutex_unlock(&s->cap_lock);
}

/* the commands in gl_ex->cmd[from..total): their failing word index + 1, or 0 */
static uint32_t exec_range(SyborgGlState *s, size_t from, size_t total)
{
    size_t i = from;
    while (i + 2 <= total) {
        uint32_t op = gl_ex->cmd[i], words = gl_ex->cmd[i + 1];
        if (words < 2 || i + words > total) {
            return i + 1;
        }
        gl_capture_locked(s, gl_ex->cmd + i, words);
        const uint32_t *a = gl_ex->cmd + i + 2;
        size_t n = words - 2;
        int64_t top = SYGL_DIAG ? gls_now_ns() : 0;
        gls_kn("between");                      /* SYBORG_GL_X_KICKLOG: what came before this command */
        gls_cur_op = op;
        gls_cur_a3 = op == SYGL_VG_FILL && n > 3 ? (a[3] & 0xff) | (a[2] & 0xffff) << 8 :
                     op == SYGL_VG_CLEAR && n > 2 ? a[2] : 0;
        if (syborg_gl_skip_op == -2) {         /* SYBORG_GL_SKIP_OP=N (decimal): commands of that type are not run
                                                   (bisecting a replay's cost by command type) */
            syborg_gl_skip_op = SYGL_DIAG && getenv("SYBORG_GL_SKIP_OP") ? atoi(getenv("SYBORG_GL_SKIP_OP")) : -1;
        }
        if (SYGL_DIAG && (int)op == syborg_gl_skip_op) {
            i += words;
            continue;
        }
        if (op != SYGL_VG2) {
            vg_settle(s);
        }
        /* after OpenGL ES calls: the device's context again, for the commands that use it. Not for SYGL_OWNER
           (no GL; it starts every guest batch): 2026-11-28 (glplay on the Pixel 3a) each batch switched to the
           device's context and back (two eglMakeCurrent, each a Mesa glthread flush) */
        if ((op < SYGL_GL2 || op > SYGL_GL_TEXIMAGE) && op != SYGL_OWNER && gl_here(s)) {
            gl2_main(s);
        }
        switch (op) {
        case SYGL_GL2: if (gles_call(s, 2, a, n)) return i + 1; break;
        case SYGL_GL1: if (gles_call(s, 1, a, n)) return i + 1; break;
        case SYGL_GL_TEXIMAGE: gl2_tex_from_surf(s, a, n); break;
        case SYGL_GL2_NEW: if (n >= 2) gl2_new(s, a[0], a[1], n >= 3 ? a[2] : 2); break;
        case SYGL_GL2_CURRENT: if (n >= 4) {
            Gl2HostCtx *c2 = gl2_find(s, a[0]);
            if (c2) gl2_current_surf(s, c2, a[1], a[2], a[3]);
            break;
        }
        case SYGL_GL2_FREE: if (n >= 1) {
            Gl2HostCtx *c2 = gl2_find(s, a[0]);
            if (c2) gl2_destroy(s, c2);
            break;
        }
        case SYGL_SURF: if (n >= 4) surf_make(s, a[0], a[1], a[2], a[3]); break;
        case SYGL_SURF_FREE: { GlSurf *g = find_surf(s, a[0]); if (g) surf_free(s, g); break; }
        case SYGL_TEX:
            tex_upload(s, a, n);
            if (n >= 6 && a[4] + a[5] == a[3]) {
                tex_into_target(s, a[0], a[2], a[3]);
            }
            break;
        case SYGL_TEX_SUB:
            if (n >= 5) {
                tex_sub(s, a, n);
            }
            break;
        case SYGL_TEX_FREE: {
            GlTex *t = find_tex(s, a[0]);
            if (t) { tex_free(s, t); }
            break;
        }
        case SYGL_CLEAR: if (n >= 8) gl_clear(s, a); break;
        case SYGL_DRAW: gl_draw(s, a, n); break;
        case SYGL_READ: {
            uint32_t r5[5] = { 0, 0, 0, 0, 0 };          /* the optional 5th word (flags) */
            memcpy(r5, a, MIN(n, 5) * 4);
            if (n >= 4 && readback(s, r5)) return i + 1;
            break;
        }
        case SYGL_VG_CLEAR: if (n >= 3 && vg_clear(s, a, n)) return i + 1; break;
        case SYGL_VG_FILL: s->st_fills++; if (n < 6 || vg_fill(s, a, n)) return i + 1; break;
        case SYGL_VG_SURF2TEX: if (n >= 2) vg_surf2tex(s, a, n); break;
        case SYGL_VG_PRESENT:           /* "compose" = guest: refused, eglos copies the frame */
            if (!s->compose_host) return i + 1;
            if (n >= 5 && vg_present(s, a)) return i + 1;
            gl2_frame_end();                /* SYBORG_GL2_TRACE */
            syborg_gl_presents++;           /* the hosted GL server paces these to vsync (glserver --vsync-hz) */
            SYGL_TRACE(SYGL_TR_PRESENT, a[0]);
            break;
        case SYGL_COMPOSE: {            /* "compose" = guest: refused, gcebe copies the layers */
            SYGL_TRACE(SYGL_TR_COMPOSE, gl_ex->owner);
            if (!s->compose_host) return i + 1;
            if (!gl_ex->host_batch && !(gl_ex->auth_rights & SYGL_RIGHT_COMPOSITOR)) {
                refuse(s, "COMPOSE without the compositor right", 0, 0);
                return i + 1;
            }
            int64_t tc = get_clock();
            int bad = n < 5 || compose(s, a, n);
            s->st_compose_ns += get_clock() - tc;
            if (bad) return i + 1;
            break;
        }
        case SYGL_SCANOUT_FREE:
            if (!gl_ex->host_batch && !(gl_ex->auth_rights & SYGL_RIGHT_COMPOSITOR)) {
                refuse(s, "SCANOUT_FREE without the compositor right", n >= 1 ? a[0] : 0, 0);
                return i + 1;
            }
            if (n >= 4) scan_free(find_scan(s, a, 0));
            break;
        case SYGL_VG_TEXREAD: if (n < 4 || vg_texread(s, a)) return i + 1; break;
        case SYGL_SURF_UPDATED:
            if (!gl_ex->host_batch && !(gl_ex->auth_rights & SYGL_RIGHT_COMPOSITOR)) {
                refuse(s, "SURF_UPDATED without the compositor right", n >= 1 ? a[0] : 0, 0);
                return i + 1;
            }
            if (n >= 9) syvg_endpoint_updated(a, (int32_t)a[4], a[5], a[6], a[7], a[8]);
            break;
        case SYGL_TEX_FROM_SCAN: if (n < 5 || tex_from_scan(s, a)) return i + 1; break;
        case SYGL_TEX_COPY: if (n < 3 || tex_copy(s, a)) return i + 1; break;
        case SYGL_OWNER:                /* S3: a guest batch names its own process (the kernel: any) */
            if (n < 1) break;
            if (!gl_ex->host_batch && a[0] != gl_ex->auth_owner && !(gl_ex->auth_rights & SYGL_RIGHT_KERNEL)) {
                refuse(s, "OWNER of another process", a[0], 0);
                return i + 1;
            }
            gl_ex->owner = a[0];
            break;
        case SYGL_VG2:
        case SYGL_EGL: {                /* the host EGL/OpenVG (syvg): only in a guest thread's own kick */
            if (op == SYGL_VG2) s->st_vg2++; else s->st_egl++;
            gl_ex->last_fn = op << 16 | (n >= 1 ? (a[0] & 0xffff) : 0xffff);
            uint32_t res[257];
            size_t ow = MIN(gl_ex->outlen / 4, (uint32_t)G_N_ELEMENTS(res));
            if (gl_ex->host_batch || !gl_ex->va || ow < 1) return i + 1;
            int e;
            size_t back = ow;           /* words written back: a VG call's result is one word (its string:
                                           the length and the bytes) */
            /* SYBORG_GL_STATS: host time per VG/EGL function (where the server's time goes, 2026-11-28) */
            static int timed = -1;
            if (timed < 0) {
                timed = SYGL_DIAG && getenv("SYBORG_GL_STATS") != NULL;
            }
            int64_t tfn = timed ? get_clock() : 0;
            if (op == SYGL_VG2) {
                e = syvg_vg_call(gl_ex->owner, a, n, res, ow);
                gl_ex->vg_dirty = true;
                if (n >= 1 && a[0] != VG2_FN_vgGetString) {
                    back = 1;
                } else if (!e && res[0] != ~0u) {
                    back = MIN(ow, 1 + (res[0] + 3) / 4);
                }
            } else {
                e = syvg_egl_call(gl_ex->owner, a, n, res, ow);
            }
            if (timed && n >= 1) {
                syborg_gl_fn_ns[op == SYGL_VG2 ? MIN(a[0] & 0xffff, 127u) : 128 + MIN(a[0] & 0xffff, 63u)] +=
                    get_clock() - tfn;
            }
            if (e || gmem_rw(s, gl_ex->out, res, back * 4, true)) return i + 1;
            break;
        }
        case SYGL_OWNER_FREE:           /* eglTerminate, or the owner's last channel closed */
            if (n >= 1) {
                uint32_t o = a[0];
                bool kernel = gl_ex->host_batch || (gl_ex->auth_rights & SYGL_RIGHT_KERNEL);
                if (o == ~0u || (!kernel && o != gl_ex->auth_owner)) {
                    refuse(s, "OWNER_FREE of another process", o, 0);
                    return i + 1;
                }
                if (kernel && !gl_ex->host_batch) {
                    g_hash_table_foreach_remove(s->binds, bind_drop, &o);  /* the process is gone */
                }
                g_hash_table_foreach_remove(s->surfs, owner_surf_drop, &o);
                g_hash_table_foreach_remove(s->texs, owner_tex_drop, &o);
                gl2_owner_free(s, o);
                syvg_owner_free(o);
                g_hash_table_remove(s->budgets, GUINT_TO_POINTER(o));
                mem_owner_drop(o);
                for (int k = 0; k < MAX_SCAN; k++) {     /* review H1: its scan-out claims go too */
                    if (s->scan[k].used && s->scan[k].owner == o) {
                        scan_free(&s->scan[k]);
                    }
                }
            }
            break;
        default: return i + 1;
        }
        static int finish_each = -1;            /* SYBORG_GL_FINISH_EACH=1: the GPU's time per command type too (diagnosis) */
        if (finish_each < 0) {
            finish_each = SYGL_DIAG && getenv("SYBORG_GL_FINISH_EACH") != NULL;
        }
        if (SYGL_DIAG && finish_each && eglGetCurrentContext() != EGL_NO_CONTEXT) {
            glFinish(); gls_kn("finish");
        }
        if (SYGL_DIAG) {
            gls_op_ns[op & 63] += gls_now_ns() - top;
            gls_op_n[op & 63]++;
            gls_kicklog(op, n > 0 ? a[0] : 0);
        }
        {   /* SYBORG_GL_CHECK_ERR: the command after which the current context has a GL error (N9 PowerVR bring-up,
               2026-12-02: an image fill crashed in glBindTexture after an earlier GL_INVALID_OPERATION) */
            static int chk = -1;
            if (chk < 0) {
                chk = SYGL_DIAG && getenv("SYBORG_GL_CHECK_ERR") != NULL;
            }
            GLenum ge;
            if (chk && eglGetCurrentContext() != EGL_NO_CONTEXT && (ge = glGetError()) != GL_NO_ERROR) {
                fprintf(stderr, "syborg-gl: GL error %x after op %x (%u words: %x %x %x %x) ctx %p\n", ge, op, words,
                        n > 0 ? a[0] : 0, n > 1 ? a[1] : 0, n > 2 ? a[2] : 0, n > 3 ? a[3] : 0,
                        (void *)eglGetCurrentContext());
                fflush(stderr);
            }
        }
        i += words;
    }
    return 0;
}

/* syvg (the host OpenVG/EGL, src/syvg): run commands built in the host, results (SYGL_READ, SYGL_VG_TEXREAD,
   ...) at byte offsets into `out`. Called from within a guest batch (a VG call's dispatch): the batch state
   is saved and restored around it. */
static SyborgGlState *gl_dev;

/* syvg reads a call's pointer arguments and writes its outputs in the calling guest thread's memory
   (during that thread's kick: SYGL_REG_KICK, gl_ex->va) */
int syvg_guest_read(uint32_t va, void *dst, size_t n)
{
    SyborgGlState *s = gl_dev;
    if (gl_rp.on) {
        const void *p = gl_replay_take(va, n);
        if (!p) {
            return -1;
        }
        memcpy(dst, p, n);
        return 0;
    }
    if (!s || !gl_ex->va || gl_ex->host_batch || !gl_cpu()) {
        return -1;
    }
    int r = user_rw(va, dst, n, false);
    if (!r) {
        gl_capture_payload(s, GL_PAY_READ, va, dst, n, false);
    }
    return r;
}

int syvg_guest_write(uint32_t va, const void *src, size_t n)
{
    SyborgGlState *s = gl_dev;
    if (gl_rp.on) {
        return 0;
    }
    if (!s || !gl_ex->va || gl_ex->host_batch || !gl_cpu()) {
        return -1;
    }
    gl_capture_payload(s, GL_PAY_WRITE, va, src, n, false);
    return user_rw(va, (void *)src, n, true);
}

uint32_t syborg_gl_exec_host(const uint32_t *cmd, size_t words, void *out, size_t outlen)
{
    SyborgGlState *s = gl_dev;
    if (!s || !gl_init(s)) {
        return 1;
    }
    GlExec e = {
        .host_batch = true, .cmd = (uint32_t *)cmd, .cmdcap = words * 4,
        .outlen = out ? (uint32_t)outlen : 0,  /* the read-backs check their size against it */
        .host_out = out, .host_outlen = out ? outlen : 0, .owner = gl_ex ? gl_ex->owner : 0,
    };
    if (!gl_here(s)) {                  /* phase 5: to the worker; without results the caller goes on */
        if (!out) {
            GlJob *j = g_new0(GlJob, 1);
            j->kind = GL_JOB_HOST;
            j->ex = e;
            j->own = g_memdup2(cmd, words * 4);
            j->ex.cmd = j->own;
            j->to = words;
            gl_job_run(s, j);
            return 0;
        }
        GlJob j = { .kind = GL_JOB_HOST, .ex = e, .to = words, .sync = true };
        return gl_job_run(s, &j);
    }
    GlExec *prev = gl_ex;
    gl_ex = &e;
    gl2_main(s);
    uint32_t r = exec_cmds(s, words);
    gl_ex = prev;
    return r;
}

/* glserver --replay (tools/glprobe/): one journalled command again, its reads served from the journal's payload
   records (`in`, in recorded order) instead of guest memory, its outputs dropped. The command runs with the
   journalled owner and every right (the recording already passed the checks). Returns exec_cmds' result. */
uint32_t syborg_gl_replay_cmd(SyborgGlState *s, uint32_t owner, const uint32_t *cmd, size_t words,
                              const GlReplayIn *in, size_t nin);
uint32_t syborg_gl_replay_cmd(SyborgGlState *s, uint32_t owner, const uint32_t *cmd, size_t words,
                              const GlReplayIn *in, size_t nin)
{
    if (!gl_init(s)) {
        return 1;
    }
    GlExec e = {
        .va = 1, .cmd = (uint32_t *)cmd, .cmdcap = words * 4, .len = words * 4,
        .out = 0x10000, .outlen = 1u << 20, .owner = owner, .auth_owner = owner, .auth_rights = ~0u,
    };
    GlExec *prev = gl_ex;
    gl_ex = &e;
    gl_rp.on = true;
    gl_rp.in = in;
    gl_rp.n = nin;
    gl_rp.i = 0;
    uint32_t r = exec_cmds(s, words);       /* each command switches contexts as in a guest kick */
    gl_rp.on = false;
    gl_ex = prev;
    return r;
}

/* replay counters: recorded reads served, reads the recording did not have */
void syborg_gl_replay_stats(uint64_t *hits, uint64_t *miss);
void syborg_gl_replay_stats(uint64_t *hits, uint64_t *miss)
{
    *hits = gl_rp.hits;
    *miss = gl_rp.miss;
}

static void gl_msaa_check(SyborgGlState *s)
{
    if (s->msaa != s->msaa_applied) {   /* `msaa` set at run time: surfaces follow lazily */
        GLint m = 0;
        if (s->es3) {
            glGetIntegerv(GL_MAX_SAMPLES, &m);
        }
        s->samples = MIN((GLint)s->msaa, m);
        if (s->samples < 2) {
            s->samples = 0;
        }
        s->msaa_applied = s->msaa;
        info_report("syborg-gl: OpenVG %dx MSAA", s->samples);
    }
}

/* ---- phase 5: the GL worker (property "thread"; docs/gpu-boundary-roadmap.md). One thread owns the GL
   context. The vCPU keeps the OpenVG RI and EGL (syvg: CPU work answering the app), whose drawing reaches
   the worker as queued host batches; every other command run, init, the frame timer and reset are jobs.
   A job the vCPU waits for may use its memory (gl_ex->cpu: parked, so its MMU is not in use); queued
   jobs touch no guest memory (host batches: their words copied). One queue, so the order is the
   stream's. */

static void gl_reset_now(SyborgGlState *s);

static void gl_job_exec(SyborgGlState *s, GlJob *j)
{
    GlExec *prev = gl_ex;
    gl_ex = &j->ex;
    if (j->kind != GL_JOB_INIT && s->ready > 0) {
        gl2_main(s);
    }
    switch (j->kind) {
    case GL_JOB_INIT:
        j->result = gl_init_now(s);
        break;
    case GL_JOB_OPS:
        gl_msaa_check(s);
        j->result = exec_range(s, j->from, j->to);
        if (!j->result) {
            gl_errors_drain(s, j->to - j->from);
        }
        gl_tmp_trim(s);
        break;
    case GL_JOB_HOST:
        j->result = exec_cmds(s, j->to);
        break;
    case GL_JOB_FRAME:
        if (s->pending && s->ready > 0) {
            frame_write_pending(s, false);
        }
        break;
    case GL_JOB_RESET:
        gl_reset_now(s);
        break;
    case GL_JOB_WINDOW:                 /* ex.host_out carries the window */
        window_take(s, j->ex.host_out);
        break;
    }
    gl_ex = prev;
}

static void *gl_worker(void *opaque)
{
    SyborgGlState *s = opaque;
    rcu_register_thread();
    qemu_mutex_lock(&s->jlock);
    for (;;) {
        while (!s->jhead) {
            qemu_cond_wait(&s->jwork, &s->jlock);
        }
        GlJob *j = s->jhead;
        s->jhead = j->next;
        if (!s->jhead) {
            s->jtail = NULL;
        }
        qemu_mutex_unlock(&s->jlock);
        gl_job_exec(s, j);
        qemu_mutex_lock(&s->jlock);
        if (j->sync) {
            j->done = true;
        } else {
            s->jqueued--;
            g_free(j->own);
            g_free(j);
        }
        qemu_cond_broadcast(&s->jdone);
    }
    return NULL;
}

/* a sync job (on the caller's stack) runs and its result comes back; a queued one (heap) is the worker's */
static uint32_t gl_job_run(SyborgGlState *s, GlJob *j)
{
    if (gl_here(s)) {                   /* on the worker already (a nested host batch) */
        gl_job_exec(s, j);
        uint32_t r = j->result;
        if (!j->sync) {
            g_free(j->own);
            g_free(j);
        }
        return r;
    }
    qemu_mutex_lock(&s->jlock);
    if (!j->sync) {
        while (s->jqueued >= GL_JOB_QUEUE_MAX) {
            qemu_cond_wait(&s->jdone, &s->jlock);
        }
        s->jqueued++;
        s->st_async_jobs++;
    } else {
        s->st_sync_jobs++;
    }
    j->next = NULL;
    if (s->jtail) {
        s->jtail->next = j;
    } else {
        s->jhead = j;
    }
    s->jtail = j;
    qemu_cond_signal(&s->jwork);
    uint32_t r = 0;
    if (j->sync) {
        while (!j->done) {
            qemu_cond_wait(&s->jdone, &s->jlock);
        }
        r = j->result;
    }
    qemu_mutex_unlock(&s->jlock);
    return r;
}

/* the app's window (Android, android/native/syborg_android.c): taken on the GL thread; returns when the
   old one is no longer used (Android's surfaceDestroyed contract). Takes the caller's reference. */
static void *gl_pending_win;            /* a window handed over before the GL thread exists */

static void window_release(void *w)
{
#ifdef __ANDROID__
    if (w) {
        ANativeWindow_release(w);
    }
#endif
}

void syborg_gl_set_window(void *w)
{
    SyborgGlState *s = qatomic_read(&gl_dev);
    if (!s || !qatomic_read(&s->worker_up)) {
        /* the app's window may come before the machine: kept, given to the GL thread when it starts */
        window_release(qatomic_xchg(&gl_pending_win, w));
        s = qatomic_read(&gl_dev);
        if (!s || !qatomic_read(&s->worker_up)) {
            return;
        }
        w = qatomic_xchg(&gl_pending_win, NULL);
    }
    gl_init(s);
    GlJob j = { .kind = GL_JOB_WINDOW, .sync = true };
    j.ex.host_out = w;
    gl_job_run(s, &j);
}

static int gl_job_init(SyborgGlState *s)
{
    GlJob j = { .kind = GL_JOB_INIT, .sync = true };
    return (int)gl_job_run(s, &j);
}

static void gl_job_frame(SyborgGlState *s)
{
    GlJob *j = g_new0(GlJob, 1);
    j->kind = GL_JOB_FRAME;
    gl_job_run(s, j);
}

/* a guest batch with the worker: runs of OpenVG/EGL calls here (syvg), the runs between them as jobs */
static uint32_t exec_split(SyborgGlState *s, size_t total)
{
    size_t i = 0;
    while (i + 2 <= total) {
        bool vg = gl_ex->cmd[i] == SYGL_VG2 || gl_ex->cmd[i] == SYGL_EGL;
        size_t j = i;
        while (j + 2 <= total) {
            uint32_t op = gl_ex->cmd[j], w = gl_ex->cmd[j + 1];
            if (w < 2 || j + w > total || (op == SYGL_VG2 || op == SYGL_EGL) != vg) {
                break;
            }
            j += w;
        }
        if (j == i) {
            j = total;                  /* malformed: exec_range reports it */
        }
        uint32_t r;
        if (vg) {
            r = exec_range(s, i, j);
        } else {
            vg_settle(s);               /* the RI's drawing goes first */
            GlJob job = { .kind = GL_JOB_OPS, .ex = *gl_ex, .from = i, .to = j, .sync = true };
            r = gl_job_run(s, &job);
            gl_ex->owner = job.ex.owner;    /* a SYGL_OWNER in the run */
        }
        if (r) {
            vg_settle(s);
            return r;
        }
        i = j;
    }
    vg_settle(s);
    return 0;
}

static uint32_t run_batch(SyborgGlState *s)
{
    if (!gl_init(s) || gl_ex->len < 8 || gl_ex->len > 64 * 1024 * 1024) {
        return 1;
    }
    if (GL_ROOM(gl_ex->cmd, gl_ex->cmdcap, gl_ex->len)) {
        return 1;
    }
    if (gmem_rw(s, gl_ex->buf, gl_ex->cmd, gl_ex->len, false)) {
        refuse(s, "command buffer not readable", gl_ex->buf, gl_ex->len);
        return ~0u;
    }
    gl_ex->owner = gl_ex->auth_owner;           /* S3: the kick's process, whatever the stream says */
    if (s->worker_up) {
        return exec_split(s, gl_ex->len / 4);
    }
    if (eglGetCurrentContext() != s->ctx || eglGetCurrentSurface(EGL_DRAW) != syborg_gl_nosurf) {
        eglMakeCurrent(s->dpy, syborg_gl_nosurf, syborg_gl_nosurf, s->ctx);
    }
    gl_msaa_check(s);
    return exec_cmds(s, gl_ex->len / 4);
}

static void bind_space(SyborgGlState *s, uint32_t pid)
{
    CPUState *cs = current_cpu;
    s->bind_result = 0;
    if (!cs) {
        return;
    }
    uint64_t t = user_ttbr0(cpu_env(cs));
    SyglBind *b = g_hash_table_lookup(s->binds, &t);
    if (!b) {
        b = g_new0(SyglBind, 1);
        b->ttbr = t;
        g_hash_table_insert(s->binds, &b->ttbr, b);
    } else if (b->pid != pid) {
        /* two processes in one space (moving memory model): user kicks cannot tell them apart */
        if (!b->shared) {
            warn_report("syborg-gl: user address space %" PRIx64 " shared by processes %u and %u: "
                        "kicks through the kernel only", t, b->pid, pid);
        }
        b->shared = 1;
        return;
    }
    b->pid = pid;
    b->rights = s->kflags & SYGL_RIGHT_COMPOSITOR;
    s->bind_result = 1;
}

/* who runs the kick: a user-mode store names the process bound to its address space; a supervisor
   store (d_display's ctl 0x7f12) names PID/FLAGS, set by the kernel just before it */
static bool kick_identity(SyborgGlState *s, bool user)
{
    if (!user) {
        gl_ex->auth_owner = s->kpid;
        gl_ex->auth_rights = s->kflags;
        s->kpid = s->kflags = 0;
        return gl_ex->auth_owner != 0 || (gl_ex->auth_rights & SYGL_RIGHT_KERNEL);
    }
    CPUState *cs = current_cpu;
    uint64_t t = cs ? user_ttbr0(cpu_env(cs)) : 0;
    SyglBind *b = cs ? g_hash_table_lookup(s->binds, &t) : NULL;
    if (!b || b->shared) {
        gl_ex->auth_owner = gl_ex->auth_rights = 0;
        refuse(s, "user kick from an unbound address space", (uint32_t)t, b ? b->pid : 0);
        return false;
    }
    gl_ex->auth_owner = b->pid;
    gl_ex->auth_rights = b->rights;
    return true;
}

static MemTxResult syborg_gl_read(void *opaque, hwaddr offset, uint64_t *data, unsigned size, MemTxAttrs attrs)
{
    SyborgGlState *s = opaque;
    unsigned r = offset >> 2;
    gl_ex = &s->exv;
    if (attrs.user && r != SYGL_REG_ID && r != SYGL_REG_CAPS && r != SYGL_REG_KICK) {
        *data = 0;
        return MEMTX_OK;
    }
    switch (r) {
    case SYGL_REG_ID: *data = SYGL_ID; break;
    case SYGL_REG_CAPS: *data = gl_init(s) ? 1 : 0; break;
    case SYGL_REG_BUF: *data = s->buf; break;
    case SYGL_REG_LEN: *data = s->len; break;
    case SYGL_REG_EXEC: *data = s->result; break;
    case SYGL_REG_OUT: *data = s->r_out; break;
    case SYGL_REG_OUTLEN: *data = s->r_outlen; break;
    case SYGL_REG_KICK: *data = s->result; break;
    case SYGL_REG_BIND: *data = s->bind_result; break;
    default: *data = 0;
    }
    return MEMTX_OK;
}

static MemTxResult syborg_gl_write(void *opaque, hwaddr offset, uint64_t value, unsigned size, MemTxAttrs attrs)
{
    SyborgGlState *s = opaque;
    unsigned r = offset >> 2;
    GlExec *e = &s->exv;                /* the vCPU's execution */
    gl_ex = e;
    if (attrs.user && r != SYGL_REG_KICK) {     /* S2: the rest is the kernel's */
        refuse(s, "user write to a kernel register", r, (uint32_t)value);
        return MEMTX_OK;
    }
    switch (r) {
    case SYGL_REG_BUF: s->buf = value; break;
    case SYGL_REG_LEN: s->len = value; break;
    case SYGL_REG_EXEC:                 /* physical buffers: the kernel's own (d_display ctl 0x7f11, close) */
        if (!kick_identity(s, false)) {
            refuse(s, "kernel run without PID", 0, 0);
            s->result = ~0u;
            break;
        }
        e->buf = s->buf; e->len = s->len; e->out = s->r_out; e->outlen = s->r_outlen;
        e->va = 0;
        e->cpu = current_cpu;
        s->result = run(s);
        e->auth_owner = e->auth_rights = 0;
        break;
    case SYGL_REG_KICK: {
        /* a SyglKick at a virtual address of the writer: its buffers are used in place */
        SyglKick k;
        if (!kick_identity(s, attrs.user) || (value & 3) || user_rw(value, &k, sizeof(k), false)) {
            s->result = ~0u;
            gl_ex->auth_owner = gl_ex->auth_rights = 0;
            break;
        }
        e->buf = k.buf; e->len = k.len; e->out = k.out; e->outlen = k.outlen;
        e->va = 1;
        e->cpu = current_cpu;
        s->result = run(s);
        e->va = 0;
        user_rw(value + offsetof(SyglKick, result), &s->result, 4, true);
        gl_ex->auth_owner = gl_ex->auth_rights = 0;
        break;
    }
    case SYGL_REG_OUT: s->r_out = value; break;
    case SYGL_REG_OUTLEN: s->r_outlen = value; break;
    case SYGL_REG_PID: s->kpid = value; break;
    case SYGL_REG_FLAGS: s->kflags = value; break;
    case SYGL_REG_BIND: bind_space(s, value); s->kflags = 0; break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "syborg-gl: write 0x%x ignored\n", (int)offset);
    }
    return MEMTX_OK;
}

static const MemoryRegionOps syborg_gl_ops = {
    .read_with_attrs = syborg_gl_read,
    .write_with_attrs = syborg_gl_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void syborg_gl_realize(DeviceState *dev, Error **errp)
{
    gl_dev = SYBORG_GL(dev);           /* for syvg's host batches (one device per machine) */
    /* review L4: guest pointers used in place (phase 4) and client arrays need GL to run each call when it
       is made: Mesa's glthread would defer them past the kick. The user's own setting wins. */
    g_setenv("mesa_glthread", "false", FALSE);
    SyborgGlState *s = SYBORG_GL(dev);
    if (s->frame_file && *s->frame_file) {
        int fd = open(s->frame_file, O_RDWR | O_CREAT | O_TRUNC, 0644);
        void *m = MAP_FAILED;
        if (fd >= 0 && ftruncate(fd, 4096 + FRAME_FILE_PIXELS) == 0) {
            m = mmap(NULL, 4096 + FRAME_FILE_PIXELS, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        }
        if (fd >= 0) {
            close(fd);
        }
        if (m == MAP_FAILED) {
            warn_report("syborg-gl: frame-file %s: %s", s->frame_file, strerror(errno));
        } else {
            s->frame_seq = m;
            s->frame_seq[0] = 0x51455346;   /* "FSEQ" */
        }
    }
    gles_ident_load(s->identity);
    syvg_egl_load_configs(s->egl_configs);
    s->rb_timer = timer_new_ms(QEMU_CLOCK_REALTIME, frame_timer, s);
    s->surfs = g_hash_table_new_full(g_int64_hash, g_int64_equal, NULL, g_free);
    s->texs = g_hash_table_new_full(g_int64_hash, g_int64_equal, NULL, g_free);
    s->binds = g_hash_table_new_full(g_int64_hash, g_int64_equal, NULL, g_free);
    s->budgets = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
    qemu_mutex_init(&mem_lock);
    mem_owner = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
    mem_total_mb = s->gpu_mem_mb ? s->gpu_mem_mb : 32;
    qemu_mutex_init(&s->jlock);
    qemu_cond_init(&s->jwork);
    qemu_cond_init(&s->jdone);
    qemu_mutex_init(&s->frame_lock);
    qemu_mutex_init(&s->cap_lock);
    if (s->thread) {                    /* phase 5: GL on its own thread */
        qemu_thread_create(&s->th, "syborg-gl", gl_worker, s, QEMU_THREAD_JOINABLE);
        qatomic_set(&s->worker_up, true);
        info_report("syborg-gl: GL on its own thread");
        void *w = qatomic_xchg(&gl_pending_win, NULL);
        if (w) {
            syborg_gl_set_window(w);    /* the app's window came first */
        }
    }
    memory_region_init_io(&s->iomem, OBJECT(s), &syborg_gl_ops, s, "syborg-gl", 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->iomem);
}

static const Property syborg_gl_properties[] = {
    DEFINE_PROP_STRING("backend", SyborgGlState, backend),
    DEFINE_PROP_STRING("frame-file", SyborgGlState, frame_file),
    DEFINE_PROP_STRING("identity", SyborgGlState, identity),
    DEFINE_PROP_STRING("egl-configs", SyborgGlState, egl_configs),
    DEFINE_PROP_BOOL("thread", SyborgGlState, thread, false),   /* phase 5: GL on a worker thread */
    DEFINE_PROP_STRING("present", SyborgGlState, present),     /* "frame" (default) or "window" (Android) */
    DEFINE_PROP_UINT32("gpu-memory-mb", SyborgGlState, gpu_mem_mb, 32),  /* EGL_NOK_resource_profiling total */
};

/*
 * Runtime settings (QOM properties: -global syborg-gl.NAME=V at start, qom-set /machine/gl NAME V
 * at any time; docs/gpu-host-review.md section 3). Setters only record the value: the device
 * applies it on the vCPU thread at the next batch (GL is never called from here).
 */
static void gl_get_msaa(Object *o, Visitor *v, const char *name, void *opaque, Error **errp)
{
    uint32_t x = SYBORG_GL(o)->msaa;
    visit_type_uint32(v, name, &x, errp);
}

static void gl_set_msaa(Object *o, Visitor *v, const char *name, void *opaque, Error **errp)
{
    uint32_t x;
    if (!visit_type_uint32(v, name, &x, errp)) {
        return;
    }
    if (x != 0 && x != 2 && x != 4 && x != 8 && x != 16) {
        error_setg(errp, "msaa: 0, 2, 4, 8 or 16");
        return;
    }
    SYBORG_GL(o)->msaa = x;
}

static const char *const filter_names[] = { "auto", "nearest", "linear", NULL };

static int gl_get_filter(Object *o, Error **errp)
{
    return SYBORG_GL(o)->filter;
}

static void gl_set_filter(Object *o, int v, Error **errp)
{
    SYBORG_GL(o)->filter = v;
}

static const QEnumLookup filter_lookup = { .array = filter_names, .size = 3 };
static const char *const compose_names[] = { "host", "guest", NULL };
static const QEnumLookup compose_lookup = { .array = compose_names, .size = 2 };

static int gl_get_compose(Object *o, Error **errp)
{
    return SYBORG_GL(o)->compose_host ? 0 : 1;
}

static void gl_set_compose(Object *o, int v, Error **errp)
{
    SYBORG_GL(o)->compose_host = v == 0;
}

static char *gl_get_stats(Object *o, Error **errp)
{
    SyborgGlState *s = SYBORG_GL(o);
    return g_strdup_printf("{\"ready\": %d, \"msaa\": %u, \"samples\": %d, \"kicks\": %" PRIu64
                           ", \"kick_ms\": %.1f, \"composes\": %" PRIu64 ", \"compose_ms\": %.1f, "
                           "\"async_readbacks\": %" PRIu64 ", \"waited\": %" PRIu64 ", \"fills\": %" PRIu64
                           ", \"vg_calls\": %" PRIu64 ", \"egl_calls\": %" PRIu64
                           ", \"in_direct\": %" PRIu64 ", \"in_copied\": %" PRIu64
                           ", \"thread\": %d, \"async_jobs\": %" PRIu64 ", \"sync_jobs\": %" PRIu64
                           ", \"surfaces\": %u, \"textures\": %u, \"gl_errors\": %" PRIu64 "}",
                           s->ready, s->msaa, s->samples, s->st_kicks, s->st_kick_ns / 1e6, s->st_compose,
                           s->st_compose_ns / 1e6, s->st_async, s->st_async_wait, s->st_fills,
                           s->st_vg2, s->st_egl, s->st_in_direct, s->st_in_copied, s->worker_up, s->st_async_jobs, s->st_sync_jobs, s->surfs ? g_hash_table_size(s->surfs) : 0,
                           s->texs ? g_hash_table_size(s->texs) : 0, s->glerrors);
}

static void syborg_gl_instance_init(Object *o)
{
    SyborgGlState *s = SYBORG_GL(o);
    s->msaa = 4;                        /* 2026-11-13: was 8; the phone's own GPU offers at most 4x to EGL */
    s->compose_host = true;
    object_property_add(o, "msaa", "uint32", gl_get_msaa, gl_set_msaa, NULL, NULL);
    object_property_set_description(o, "msaa", "OpenVG samples: 0 (off), 2, 4 (default), 8, 16; runtime");
    object_property_add_enum(o, "filter", "SyborgGlFilter", &filter_lookup, gl_get_filter, gl_set_filter);
    object_property_set_description(o, "filter", "image sampling: auto (VG image quality), nearest, linear; runtime");
    object_property_add_enum(o, "compose", "SyborgGlCompose", &compose_lookup, gl_get_compose, gl_set_compose);
    object_property_set_description(o, "compose", "host: composition and presentation on the GPU; guest: the guest copies (fallback); runtime");
    object_property_add_str(o, "capture", gl_capture_status, gl_capture_start);
    object_property_add_str(o, "stats", gl_get_stats, NULL);
    object_property_set_description(o, "stats", "read-only JSON: kicks, timings, objects, errors");
}

static gboolean reset_surf_drop(gpointer k, gpointer v, gpointer u)
{
    surf_gl_free(v);
    return TRUE;
}

static gboolean reset_tex_drop(gpointer k, gpointer v, gpointer u)
{
    glDeleteTextures(1, &((GlTex *)v)->tex);
    return TRUE;
}

/*
 * A machine reset (sydb's Reset, a guest reboot, the modem's power cycle): the guest's processes are gone and
 * the next boot's processes get the same ids (owner = process id), so nothing of theirs may survive: syvg's
 * EGL/OpenVG state first (it frees its own GPU objects through host batches), then every surface, texture,
 * GCE scan-out image and GLES 2 context left, and a frame read-back still pending (it would write the old
 * frame into the new boot's RAM). The device's own GL set-up (context, programs, screen FBO) stays: it is
 * the host's, not the guest's. Runs on the main loop with the vCPUs stopped; the GL context is free then
 * (run() and frame_timer release it).
 */
static void syborg_gl_reset(DeviceState *dev)
{
    SyborgGlState *s = SYBORG_GL(dev);
    timer_del(s->rb_timer);
    if (s->worker_up) {                 /* phase 5: on the worker, after what is queued */
        GlJob j = { .kind = GL_JOB_RESET, .sync = true };
        gl_job_run(s, &j);
    } else {
        gl_reset_now(s);
    }
    s->pending = 0;
    s->hfOn = false;                    /* the display shows guest memory until the next composition */
    if (s->frame_seq) {
        s->frame_seq[4] = 0;
    }
    s->exv.owner = 0;
    s->exv.auth_owner = s->exv.auth_rights = s->kpid = s->kflags = s->bind_result = 0;
    g_hash_table_remove_all(s->binds);
    g_hash_table_remove_all(s->budgets);
    mem_owner_drop(~0u);
    s->buf = s->len = s->r_out = s->r_outlen = s->result = 0;
    s->exv.buf = s->exv.len = s->exv.out = s->exv.outlen = 0;
    s->exv.va = 0;
    s->exv.host_batch = false;
    s->exv.host_out = NULL;
    s->exv.host_outlen = 0;
}

/* the GL part of a reset (the worker's when it runs, else the main loop's with the vCPUs stopped) */
static void gl_reset_now(SyborgGlState *s)
{
    if (s->ready > 0) {
        syvg_reset();
        GlExec ex = { 0 }, *prev = gl_ex;
        gl_ex = gl_ex ? gl_ex : &ex;    /* the main loop has none of its own */
        eglMakeCurrent(s->dpy, syborg_gl_nosurf, syborg_gl_nosurf, s->ctx);
        gl2_owner_free(s, ~0u);
        gl2_main(s);
        g_hash_table_foreach_remove(s->surfs, reset_surf_drop, NULL);
        g_hash_table_foreach_remove(s->texs, reset_tex_drop, NULL);
        for (int i = 0; i < MAX_SCAN; i++) {
            scan_free(&s->scan[i]);
        }
        if (s->fence) {
            glDeleteSync(s->fence);
            s->fence = 0;
        }
        if (s->scrFbo) {                /* no picture of the previous boot */
            glBindFramebuffer(GL_FRAMEBUFFER, s->scrFbo);
            glClearColor(0, 0, 0, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
        }
        while (glGetError() != GL_NO_ERROR) {
        }
        if (!s->worker_up) {
            eglMakeCurrent(s->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        }
        gl_ex = prev;
    }
}

static void syborg_gl_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    dc->realize = syborg_gl_realize;
    device_class_set_legacy_reset(dc, syborg_gl_reset);
    device_class_set_props(dc, syborg_gl_properties);
}

static const TypeInfo syborg_gl_types[] = {
    {
        .name = TYPE_SYBORG_GL,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(SyborgGlState),
        .instance_init = syborg_gl_instance_init,
        .class_init = syborg_gl_class_init,
    },
};

DEFINE_TYPES(syborg_gl_types)

/* the window's swap and the server's after-swap (the page flip): at once, or deferred (syborg_gl_deferred_swap) */
static void gls_window_swap(void)
{
    SyborgGlState *s = GlsState;
    int64_t tsw = get_clock();
    SYGL_TRACE(SYGL_TR_SWAP, 0);
    eglSwapBuffers(s->dpy, s->wsurf); gls_kn("swap");
    SYGL_TRACE(SYGL_TR_SWAP_END, 0);
    s->st_swap_ns += get_clock() - tsw;
    int64_t ta = get_clock();
    if (syborg_gl_after_swap) {
        syborg_gl_after_swap();
    }
    s->st_after_ns += get_clock() - ta;
}

/* glserver: the deferred swap of the last composition, if one is pending (1: it swapped). The window's context is
   still current: nothing ran on the GL thread since the composition but the server's answer. */
int syborg_gl_finish_swap(void)
{
    if (!gls_swap_pending) {
        return 0;
    }
    gls_swap_pending = 0;
    gls_window_swap();
    return 1;
}
