/*
 * libhostedgl.so: the hosted board's GL server (src/hosted/glserver/glserver.c with QEMU's syborg_gl.c, unchanged)
 * as a thread of the app (Gl.kt). The phone program attaches to it through the channel file (GLCHAN); the server
 * presents into the app's SurfaceView (present=window: fitted on the GPU, aspect kept). Built by CMakeLists.txt against
 * the Android glib, epoxy shim and syvg of android/native/build.sh (docs/hosted-eka2/android/hacks.md "GL server").
 * Original work for qembian. SPDX-License-Identifier: GPL-2.0-or-later (it contains syborg_gl.c)
 */
#define main glserver_main
#include "glserver.c"
#undef main

#include <jni.h>
#include <android/native_window_jni.h>

static pthread_t GlThread;
static volatile int GlRunning, GlExit = -1;
static int GlArgc;
static char **GlArgv;

static void *gl_thread(void *unused)
{
    (void)unused;
    int r = glserver_main(GlArgc, GlArgv);
    fprintf(stderr, "glserver: ended (%d)\n", r);
    GlExit = r;
    __atomic_store_n(&GlRunning, 0, __ATOMIC_RELEASE);
    return NULL;
}

/* Gl.start(args, log): the server on its own thread (args as glserver's command line, without the program name);
   its stderr (the whole app's: Android discards it otherwise) goes to log. 0 started, 1 already running, <0 errno */
JNIEXPORT jint JNICALL Java_org_qembian_hosted_Gl_start(JNIEnv *env, jclass cls, jobjectArray args, jstring log)
{
    (void)cls;
    if (__atomic_load_n(&GlRunning, __ATOMIC_ACQUIRE)) {
        return 1;
    }
    const char *lp = (*env)->GetStringUTFChars(env, log, NULL);
    int fd = open(lp, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0660);
    (*env)->ReleaseStringUTFChars(env, log, lp);
    if (fd < 0) {
        return -errno;
    }
    dup2(fd, 2);
    close(fd);
    setvbuf(stderr, NULL, _IOLBF, 0);
    int n = (*env)->GetArrayLength(env, args);
    GlArgv = calloc(n + 2, sizeof(char *));
    GlArgv[0] = strdup("glserver");
    for (int i = 0; i < n; i++) {
        jstring a = (*env)->GetObjectArrayElement(env, args, i);
        const char *c = (*env)->GetStringUTFChars(env, a, NULL);
        GlArgv[i + 1] = strdup(c);
        (*env)->ReleaseStringUTFChars(env, a, c);
        (*env)->DeleteLocalRef(env, a);
    }
    GlArgc = n + 1;
    GlExit = -1;
    __atomic_store_n(&GlRunning, 1, __ATOMIC_RELEASE);
    int e = pthread_create(&GlThread, NULL, gl_thread, NULL);
    if (e) {
        GlRunning = 0;
        return -e;
    }
    pthread_detach(GlThread);
    return 0;
}

/* 1 while the server runs; its exit code after (-1: never ran) as -100 - code when it ended */
JNIEXPORT jint JNICALL Java_org_qembian_hosted_Gl_state(JNIEnv *env, jclass cls)
{
    (void)env; (void)cls;
    return __atomic_load_n(&GlRunning, __ATOMIC_ACQUIRE) ? 1 : GlExit < 0 ? 0 : -100 - GlExit;
}

/* the SurfaceView's surface (null: destroyed); returns when the server let the old one go */
JNIEXPORT jboolean JNICALL Java_org_qembian_hosted_Gl_setWindow(JNIEnv *env, jclass cls, jobject surface)
{
    (void)cls;
    ANativeWindow *w = surface ? ANativeWindow_fromSurface(env, surface) : NULL;   /* a reference, the server's */
    return glserver_android_window(w) ? JNI_TRUE : JNI_FALSE;
}

/* before each new phone */
JNIEXPORT jboolean JNICALL Java_org_qembian_hosted_Gl_reset(JNIEnv *env, jclass cls)
{
    (void)env; (void)cls;
    return glserver_android_reset() ? JNI_TRUE : JNI_FALSE;
}

/* ---- touch: the SurfaceView's points -> the phone's pointer ring in the PHONE file (tools/hosted/phone.py
   push_pointer: head 0x400, tail 0x404, 64 slots of {x | y << 16 (0..32767), down} at 0x408). The point is mapped
   with the server's own fit (sygl_place mode 0: the picture as present_window draws it) and touch code (sygl_touch:
   the guest pixel under the finger, any scale). */
#define PTR_HEAD 0x400
#define PTR_TAIL 0x404
#define PTR_RING 0x408
#define PTR_SLOTS 64u
static volatile uint32_t *Shm;
static int ShmW, ShmH;

/* Gl.attachShm(path, guest width, height): the PHONE file (4 MB, the app made it); 0 or -errno */
JNIEXPORT jint JNICALL Java_org_qembian_hosted_Gl_attachShm(JNIEnv *env, jclass cls, jstring path, jint w, jint h)
{
    (void)cls;
    const char *p = (*env)->GetStringUTFChars(env, path, NULL);
    int fd = open(p, O_RDWR | O_CLOEXEC);
    (*env)->ReleaseStringUTFChars(env, path, p);
    if (fd < 0) {
        return -errno;
    }
    void *m = mmap(NULL, 4u << 20, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    int e = errno;
    close(fd);
    if (m == MAP_FAILED) {
        return -e;
    }
    void *old = (void *)Shm;
    __atomic_store_n(&Shm, (volatile uint32_t *)m, __ATOMIC_RELEASE);
    ShmW = w;
    ShmH = h;
    if (old) {
        munmap(old, 4u << 20);
    }
    return 0;
}

/* Gl.touch(view width, height, x, y, down, finger 0..7: the ring's slot, hdisplay.cpp DrainPointer): one sample; 1 = the point is on the picture, 0 = outside (sent clamped to
   its edge), -1 = not sent (no PHONE file, ring full) */
JNIEXPORT jint JNICALL Java_org_qembian_hosted_Gl_touch(JNIEnv *env, jclass cls, jint vw, jint vh, jint x, jint y,
                                                        jboolean down, jint finger)
{
    (void)env; (void)cls;
    volatile uint32_t *m = __atomic_load_n(&Shm, __ATOMIC_ACQUIRE);
    if (!m) {
        return -1;
    }
    SyglPlace pl = sygl_place(vw, vh, ShmW, ShmH, 0);
    int ax = 0, ay = 0;
    int in = sygl_touch(pl, ShmW, ShmH, x, y, &ax, &ay);
    if (pl.w <= 0) {
        return -1;
    }
    uint32_t head = __atomic_load_n(&m[PTR_HEAD / 4], __ATOMIC_ACQUIRE);
    uint32_t tail = __atomic_load_n(&m[PTR_TAIL / 4], __ATOMIC_ACQUIRE);
    if (head - tail >= PTR_SLOTS) {
        return -1;
    }
    volatile uint32_t *slot = m + PTR_RING / 4 + 2 * (head % PTR_SLOTS);
    slot[0] = ((uint32_t)ax & 0x7fff) | ((uint32_t)ay & 0x7fff) << 16;
    slot[1] = (down ? 1u : 0u) | ((uint32_t)finger & 0xf) << 8;
    __atomic_store_n(&m[PTR_HEAD / 4], head + 1, __ATOMIC_RELEASE);
    return in;
}

/* ---- keys: the phone's hardware keys into the PHONE file's key ring (tools/hosted/phone.py push_key, hdisplay.cpp:
   head 0x100, tail 0x104, 64 slots at 0x108 of {scan code (bits 0-15) | pressed (bit 31)}) */
#define KEY_HEAD 0x100
#define KEY_TAIL 0x104
#define KEY_RING 0x108
#define KEY_SLOTS 64u

/* Gl.key(scan, down): 1 sent, -1 not (no PHONE file, ring full) */
JNIEXPORT jint JNICALL Java_org_qembian_hosted_Gl_key(JNIEnv *env, jclass cls, jint scan, jboolean down)
{
    (void)env; (void)cls;
    volatile uint32_t *m = __atomic_load_n(&Shm, __ATOMIC_ACQUIRE);
    if (!m) {
        return -1;
    }
    uint32_t head = __atomic_load_n(&m[KEY_HEAD / 4], __ATOMIC_ACQUIRE);
    uint32_t tail = __atomic_load_n(&m[KEY_TAIL / 4], __ATOMIC_ACQUIRE);
    if (head - tail >= KEY_SLOTS) {
        return -1;
    }
    m[KEY_RING / 4 + head % KEY_SLOTS] = ((uint32_t)scan & 0xffff) | (down ? 0x80000000u : 0);
    __atomic_store_n(&m[KEY_HEAD / 4], head + 1, __ATOMIC_RELEASE);
    return 1;
}
