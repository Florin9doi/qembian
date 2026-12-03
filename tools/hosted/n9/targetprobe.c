/* targetprobe (N9 measurement, 2026-12-03): what one composition-like frame costs the SGX530 on each kind of render
   target, with none of the GL server's code. A frame = bind the target, clear, one textured quad (a 360x640 texture
   stretched over the target), then the frame is finished (window: eglSwapBuffers; FBO: a pixel read, which waits
   for the render on this driver). Run it beside tools/hosted/n9/hwperf.c: each test runs between pauses, and the
   HWPerf log gives the GPU time per render (tools/hosted/n9/hwperf_report.py); the printed wall time per frame
   includes the CPU and the wait.
   Targets: win     the EGL window on a GBM surface (480x864 here: the panel's mode)
            fbo     an FBO with a 480x864 RGBA texture
            fbo360  an FBO with a 360x640 RGBA texture (the guest screen's size, no stretch)
            dmabuf  an FBO on a GBM scan-out buffer imported as an EGLImage (EGL_EXT_image_dma_buf_import), when the
                    driver has it: the buffer KMS would scan out, drawn without the window system

     targetprobe [/dev/dri/card0] [frames]   (in the TI chroot, with the GL server's env: drmname-shim, pvr driver)
   Build: tools/hosted/n9/build-targetprobe.sh */
#include <epoxy/egl.h>
#include <epoxy/gl.h>
#include <fcntl.h>
#include <gbm.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifndef EGL_LINUX_DMA_BUF_EXT
#define EGL_LINUX_DMA_BUF_EXT 0x3270
#define EGL_LINUX_DRM_FOURCC_EXT 0x3271
#define EGL_DMA_BUF_PLANE0_FD_EXT 0x3272
#define EGL_DMA_BUF_PLANE0_OFFSET_EXT 0x3273
#define EGL_DMA_BUF_PLANE0_PITCH_EXT 0x3274
#endif

enum { TW = 360, TH = 640 };

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static void pause_ms(int ms)
{
    struct timespec d = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&d, NULL);
}

static GLuint prog(void)
{
    static const char *vs = "attribute vec2 p; varying vec2 uv; void main(){ uv = p * 0.5 + 0.5; gl_Position = vec4(p, 0.0, 1.0); }";
    static const char *fs = "precision mediump float; varying vec2 uv; uniform sampler2D t; void main(){ gl_FragColor = texture2D(t, uv); }";
    GLuint v = glCreateShader(GL_VERTEX_SHADER), f = glCreateShader(GL_FRAGMENT_SHADER), p = glCreateProgram();
    glShaderSource(v, 1, &vs, NULL);
    glCompileShader(v);
    glShaderSource(f, 1, &fs, NULL);
    glCompileShader(f);
    glAttachShader(p, v);
    glAttachShader(p, f);
    glBindAttribLocation(p, 0, "p");
    glLinkProgram(p);
    return p;
}

static void frame(int w, int h)
{
    glViewport(0, 0, w, h);
    glClear(GL_COLOR_BUFFER_BIT);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static void read_px(void)
{
    unsigned char p[4];
    glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, p);
}

static GLuint tex_fbo(int w, int h, GLuint *tex)
{
    GLuint f;
    glGenTextures(1, tex);
    glBindTexture(GL_TEXTURE_2D, *tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffers(1, &f);
    glBindFramebuffer(GL_FRAMEBUFFER, f);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, *tex, 0);
    return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE ? f : 0;
}

int main(int argc, char **argv)
{
    int fd = open(argc > 1 ? argv[1] : "/dev/dri/card0", O_RDWR);
    int n = argc > 2 ? atoi(argv[2]) : 100;
    if (fd < 0) {
        perror("targetprobe: card");
        return 1;
    }
    int W = 480, H = 864;               /* the N9 panel's mode (glserver: kms ... 480x864) */
    struct gbm_device *gbm = gbm_create_device(fd);
    EGLDisplay dpy = eglGetPlatformDisplayEXT(EGL_PLATFORM_GBM_KHR, gbm, NULL);
    if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, NULL, NULL)) {
        fprintf(stderr, "targetprobe: no EGL display\n");
        return 1;
    }
    printf("EGL extensions: %s\n", eglQueryString(dpy, EGL_EXTENSIONS));
    eglBindAPI(EGL_OPENGL_ES_API);
    static const EGLint ca[] = { EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                                 EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE };
    EGLConfig cs[64], cfg = NULL;
    EGLint nc = 0;
    eglChooseConfig(dpy, ca, cs, 64, &nc);
    for (int i = 0; i < nc && !cfg; i++) {
        EGLint vis = 0;
        eglGetConfigAttrib(dpy, cs[i], EGL_NATIVE_VISUAL_ID, &vis);
        if ((uint32_t)vis == GBM_FORMAT_XRGB8888) {
            cfg = cs[i];
        }
    }
    if (!cfg) {
        fprintf(stderr, "targetprobe: no XRGB8888 window config\n");
        return 1;
    }
    struct gbm_surface *gs = gbm_surface_create(gbm, W, H, GBM_FORMAT_XRGB8888,
                                                GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
    EGLSurface win = eglCreateWindowSurface(dpy, cfg, (EGLNativeWindowType)gs, NULL);
    static const EGLint xa[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xa);
    if (win == EGL_NO_SURFACE || !eglMakeCurrent(dpy, win, win, ctx)) {
        fprintf(stderr, "targetprobe: no window/context 0x%x\n", eglGetError());
        return 1;
    }
    EGLint sb = 0;
    eglQuerySurface(dpy, win, EGL_SWAP_BEHAVIOR, &sb);
    printf("%s / %s; window %dx%d, swap behaviour %s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION), W, H,
           sb == EGL_BUFFER_PRESERVED ? "preserved" : "destroyed");

    GLuint src;
    unsigned char *px = malloc(TW * TH * 4);
    for (int i = 0; i < TW * TH * 4; i++) {
        px[i] = (unsigned char)(i * 7);
    }
    glGenTextures(1, &src);
    glBindTexture(GL_TEXTURE_2D, src);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, TW, TH, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    GLuint t480, t360;
    GLuint f480 = tex_fbo(W, H, &t480), f360 = tex_fbo(TW, TH, &t360);
    /* a scan-out buffer as an FBO */
    GLuint fdma = 0, tdma = 0;
    if (strstr(eglQueryString(dpy, EGL_EXTENSIONS), "EGL_EXT_image_dma_buf_import")) {
        struct gbm_bo *bo = gbm_bo_create(gbm, W, H, GBM_FORMAT_XRGB8888, GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
        int dfd = bo ? gbm_bo_get_fd(bo) : -1;
        if (dfd >= 0) {
            EGLint ia[] = { EGL_WIDTH, W, EGL_HEIGHT, H, EGL_LINUX_DRM_FOURCC_EXT, GBM_FORMAT_XRGB8888,
                            EGL_DMA_BUF_PLANE0_FD_EXT, dfd, EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
                            EGL_DMA_BUF_PLANE0_PITCH_EXT, (EGLint)gbm_bo_get_stride(bo), EGL_NONE };
            EGLImageKHR im = eglCreateImageKHR(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, ia);
            if (im != EGL_NO_IMAGE_KHR) {
                glGenTextures(1, &tdma);
                glBindTexture(GL_TEXTURE_2D, tdma);
                glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, im);
                glGenFramebuffers(1, &fdma);
                glBindFramebuffer(GL_FRAMEBUFFER, fdma);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tdma, 0);
                if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
                    printf("dmabuf: FBO incomplete\n");
                    fdma = 0;
                }
            } else {
                printf("dmabuf: eglCreateImageKHR 0x%x\n", eglGetError());
            }
        } else {
            printf("dmabuf: no GBM scan-out buffer or fd\n");
        }
    } else {
        printf("dmabuf: no EGL_EXT_image_dma_buf_import\n");
    }

    static const float quad[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
    GLuint vbo, p = prog();
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof quad, quad, GL_STATIC_DRAW);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
    glEnableVertexAttribArray(0);
    glUseProgram(p);
    glUniform1i(glGetUniformLocation(p, "t"), 0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, src);
    glClearColor(0.1f, 0.2f, 0.3f, 1);

    struct { const char *name; GLuint fbo; int w, h; } T[] = {
        { "win", 0, W, H }, { "fbo", f480, W, H }, { "fbo360", f360, TW, TH }, { "dmabuf", fdma, W, H },
    };
    for (int k = 0; k < 4; k++) {
        if (k > 0 && !T[k].fbo) {
            continue;
        }
        glBindFramebuffer(GL_FRAMEBUFFER, T[k].fbo);
        for (int i = 0; i < 5; i++) {                  /* warm up */
            frame(T[k].w, T[k].h);
            if (k == 0) eglSwapBuffers(dpy, win); else read_px();
        }
        pause_ms(300);                                 /* a gap in the HWPerf log between the tests */
        double t = now_ms(), sub = 0, wait = 0, worst = 0;
        for (int i = 0; i < n; i++) {
            double a = now_ms();
            frame(T[k].w, T[k].h);
            double b = now_ms();
            if (k == 0) {
                eglSwapBuffers(dpy, win);
            } else {
                read_px();
            }
            double c = now_ms();
            sub += b - a;
            wait += c - b;
            worst = c - a > worst ? c - a : worst;
        }
        if (k == 0) {
            read_px();
        }
        double ms = (now_ms() - t) / n;
        printf("%-7s %dx%d: %.2f ms per frame (wall): submit %.2f, finish (swap or pixel read) %.2f, worst frame %.1f\n",
               T[k].name, T[k].w, T[k].h, ms, sub / n, wait / n, worst);
        fflush(stdout);
        pause_ms(300);
    }
    return 0;
}
