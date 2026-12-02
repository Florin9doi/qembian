/* fillprobe: the SGX's raw speed on our N9 kernel, with none of the GL server's code (owner 2026-12-02: "make sure
   you're not hunting for a non-existent problem"). EGL on GBM (as glserver --kms), render targets of the 808's surface
   size (360x640 RGBA textures in FBOs); every test ends in a pixel read (glFinish alone does not wait here) and prints ms and megapixels per second.

     fillprobe [/dev/dri/card0]        (in the TI chroot, with the GL server's env: drmname-shim, pvr driver)

   Tests: pass  = bind a target, clear, one full quad, the next target (the cost of one full-surface pass)
          flat  = 20 full quads in one pass, one colour (fill rate)
          tex   = 20 full textured quads in one pass (texture fill rate)
          blend = the same with src-over blending
          clear = bind, clear only, next target */
#include <epoxy/egl.h>
#include <epoxy/gl.h>
#include <fcntl.h>
#include <gbm.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

enum { W = 360, H = 640, N = 40, OVER = 20 };

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static GLuint prog(const char *fs)
{
    static const char *vs = "attribute vec2 p; varying vec2 uv; void main(){ uv = p * 0.5 + 0.5; gl_Position = vec4(p, 0.0, 1.0); }";
    GLuint v = glCreateShader(GL_VERTEX_SHADER), f = glCreateShader(GL_FRAGMENT_SHADER), p = glCreateProgram();
    glShaderSource(v, 1, &vs, NULL);
    glCompileShader(v);
    glShaderSource(f, 1, &fs, NULL);
    glCompileShader(f);
    GLint ok = 0;
    glGetShaderiv(f, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        fprintf(stderr, "fillprobe: shader does not compile\n");
        exit(1);
    }
    glAttachShader(p, v);
    glAttachShader(p, f);
    glBindAttribLocation(p, 0, "p");
    glLinkProgram(p);
    return p;
}

static void gpu_sync(void)                 /* glFinish does not wait for the render on this driver: a pixel read does */
{
    unsigned char p[4];
    glFinish();
    glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, p);
}

static void report(const char *name, double ms, double px)
{
    printf("%-11s %8.1f ms  %7.1f Mpx/s\n", name, ms, px / ms / 1e3);
}

int main(int argc, char **argv)
{
    int fd = open(argc > 1 ? argv[1] : "/dev/dri/card0", O_RDWR);
    if (fd < 0) {
        perror("fillprobe: card");
        return 1;
    }
    struct gbm_device *gbm = gbm_create_device(fd);
    EGLDisplay dpy = eglGetDisplay((EGLNativeDisplayType)gbm);
    if (!eglInitialize(dpy, NULL, NULL)) {
        fprintf(stderr, "fillprobe: eglInitialize 0x%x\n", eglGetError());
        return 1;
    }
    eglBindAPI(EGL_OPENGL_ES_API);
    static const EGLint ca[] = { EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                                 EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE };
    EGLConfig cfg;
    EGLint nc = 0;
    eglChooseConfig(dpy, ca, &cfg, 1, &nc);
    if (!nc) {
        fprintf(stderr, "fillprobe: no config\n");
        return 1;
    }
    EGLint vid = 0;
    eglGetConfigAttrib(dpy, cfg, EGL_NATIVE_VISUAL_ID, &vid);
    struct gbm_surface *gs = gbm_surface_create(gbm, 16, 16, vid ? (uint32_t)vid : GBM_FORMAT_XRGB8888,
                                                GBM_BO_USE_RENDERING);
    EGLSurface surf = eglCreateWindowSurface(dpy, cfg, (EGLNativeWindowType)gs, NULL);
    static const EGLint xa[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xa);
    if (surf == EGL_NO_SURFACE || !eglMakeCurrent(dpy, surf, surf, ctx)) {
        fprintf(stderr, "fillprobe: no surface/context 0x%x\n", eglGetError());
        return 1;
    }
    printf("%s / %s, targets %dx%d RGBA\n", glGetString(GL_RENDERER), glGetString(GL_VERSION), W, H);

    GLuint tex[3], fbo[2];
    glGenTextures(3, tex);
    glGenFramebuffers(2, fbo);
    unsigned char *px = malloc(W * H * 4);
    for (int i = 0; i < W * H * 4; i++) {
        px[i] = (unsigned char)(i * 7);
    }
    for (int i = 0; i < 3; i++) {
        glBindTexture(GL_TEXTURE_2D, tex[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, i == 2 ? px : NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        if (i < 2) {
            glBindFramebuffer(GL_FRAMEBUFFER, fbo[i]);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex[i], 0);
            if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
                fprintf(stderr, "fillprobe: FBO incomplete\n");
                return 1;
            }
        }
    }
    GLuint flat = prog("precision mediump float; void main(){ gl_FragColor = vec4(0.2, 0.5, 0.8, 0.5); }");
    GLuint texp = prog("precision mediump float; varying vec2 uv; uniform sampler2D t; void main(){ gl_FragColor = texture2D(t, uv); }");
    /* the GL server's OpenVG image paint as specialised for an image fill (syborg_gl.c vfs, KIND 1, CT 0, BLEND 0):
       surface pixel -> image by a matrix per pixel, a bounds test with discard, the mode on a uniform */
#define VGIMG(DISCARD) "precision highp float;\n" \
        "uniform vec4 uColor; uniform int uMode; uniform vec3 uM0, uM1, uM2; uniform vec2 uImgSize; uniform sampler2D uTex;\n" \
        "void main() {\n" \
        "  vec3 q = vec3(gl_FragCoord.xy, 1.0);\n" \
        "  vec3 p = vec3(dot(uM0, q), dot(uM1, q), dot(uM2, q));\n" \
        "  vec2 t = p.xy / p.z / uImgSize;\n" \
        "  bool outside = t.x < 0.0 || t.y < 0.0 || t.x > 1.0 || t.y > 1.0;\n" \
        "  " DISCARD "\n" \
        "  vec4 c = texture2D(uTex, t);\n" \
        "  if (uMode == 1) c = c * uColor; else if (uMode == 2) c = uColor * c.a;\n" \
        "  gl_FragColor = c;\n" \
        "}\n"
    /* the planned form: the coordinate as a varying from the vertex shader (affine paint), read as it is; no bounds
       test (the fill's box inside the image); the mode branches kept */
    const char *fast = "precision highp float;\n"
        "uniform vec4 uColor; uniform int uMode; uniform sampler2D uTex; varying vec2 uv;\n"
        "void main() {\n"
        "  vec4 c = texture2D(uTex, uv);\n"
        "  if (uMode == 1) c = c * uColor; else if (uMode == 2) c = uColor * c.a;\n"
        "  gl_FragColor = c;\n"
        "}\n";
    const char *nobr = "precision highp float;\n"
        "uniform vec4 uColor; uniform int uMode; uniform sampler2D uTex; varying vec2 uv;\n"
        "void main() { gl_FragColor = texture2D(uTex, uv); }\n";
    const char *medbr = "precision mediump float;\n"
        "uniform vec4 uColor; uniform int uMode; uniform sampler2D uTex; varying highp vec2 uv;\n"
        "void main() {\n"
        "  vec4 c = texture2D(uTex, uv);\n"
        "  if (uMode == 1) c = c * uColor; else if (uMode == 2) c = uColor * c.a;\n"
        "  gl_FragColor = c;\n"
        "}\n";
    GLuint vgp[5] = { prog(VGIMG("if (outside) discard;")), prog(VGIMG("")), prog(fast), prog(nobr), prog(medbr) };
    for (int i = 0; i < 5; i++) {
        glUseProgram(vgp[i]);
        glUniform3f(glGetUniformLocation(vgp[i], "uM0"), 1, 0, 0);
        glUniform3f(glGetUniformLocation(vgp[i], "uM1"), 0, 1, 0);
        glUniform3f(glGetUniformLocation(vgp[i], "uM2"), 0, 0, 1);
        glUniform2f(glGetUniformLocation(vgp[i], "uImgSize"), W, H);
        glUniform1i(glGetUniformLocation(vgp[i], "uMode"), 0);
        glUniform4f(glGetUniformLocation(vgp[i], "uColor"), 1, 1, 1, 1);
    }
    static const float quad[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
    GLuint vbo;
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof quad, quad, GL_STATIC_DRAW);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
    glEnableVertexAttribArray(0);
    glViewport(0, 0, W, H);
    glBindTexture(GL_TEXTURE_2D, tex[2]);
    const double S = (double)W * H;

    for (int round = 0; round < 2; round++) {   /* the first round warms up (shader compiles, allocations) */
        double t;
        glUseProgram(flat);
        gpu_sync();
        t = now_ms();
        for (int i = 0; i < N; i++) {
            glBindFramebuffer(GL_FRAMEBUFFER, fbo[i & 1]);
            glClear(GL_COLOR_BUFFER_BIT);
        }
        gpu_sync();
        if (round) report("clear", now_ms() - t, S * N);
        t = now_ms();
        for (int i = 0; i < N; i++) {
            glBindFramebuffer(GL_FRAMEBUFFER, fbo[i & 1]);
            glClear(GL_COLOR_BUFFER_BIT);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        }
        gpu_sync();
        if (round) report("pass", now_ms() - t, S * N);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo[0]);
        glUseProgram(vgp[0]);           /* the canvas copy as the server runs it: one full SRC image quad per pass */
        t = now_ms();
        for (int i = 0; i < N; i++) {
            glBindFramebuffer(GL_FRAMEBUFFER, fbo[i & 1]);
            glClear(GL_COLOR_BUFFER_BIT);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        }
        gpu_sync();
        if (round) report("vgcopy", now_ms() - t, S * N);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo[0]);
        glUseProgram(vgp[2]);
        t = now_ms();
        for (int i = 0; i < N; i++) {
            glBindFramebuffer(GL_FRAMEBUFFER, fbo[i & 1]);
            glClear(GL_COLOR_BUFFER_BIT);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        }
        gpu_sync();
        if (round) report("vgcopy-fast", now_ms() - t, S * N);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo[0]);
        const char *names[8] = { "flat", "tex", "blend", "vgimg", "vgnodsc", "vgfast", "fast-nobr", "fast-med" };
        for (int k = 0; k < 8; k++) {
            glUseProgram(k == 0 ? flat : k < 3 ? texp : vgp[k - 3]);
            if (k >= 2) {
                glEnable(GL_BLEND);
                glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
            }
            gpu_sync();
            t = now_ms();
            for (int j = 0; j < 4; j++) {
                glClear(GL_COLOR_BUFFER_BIT);
                for (int i = 0; i < OVER; i++) {
                    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
                }
                glBindFramebuffer(GL_FRAMEBUFFER, fbo[(j + 1) & 1]);
            }
            gpu_sync();
            if (round) report(names[k], now_ms() - t, S * OVER * 4);
            glDisable(GL_BLEND);
        }
    }
    return 0;
}
