/* hostedjni.c: the app's native helper (android-hosted, project android-app M1). It starts the phone program
 * (nativeLibraryDir/libsymbian.so, the a64 kn_efile) with posix_spawn and watches it:
 *   - stdout and stderr go to a log file (the serial log), stdin is /dev/null;
 *   - the probe pipe's write end is the child's fd 3 (PROBE_FD=3, src/hosted/nucleus/nu_probe.h), the read end goes
 *     back to Kotlin;
 *   - the signal mask is emptied and every signal's action reset: ART blocks SIGQUIT and SIGUSR1 in its threads and
 *     ignores SIGPIPE, and a blocked mask survives exec, but the hosted kernel lives on SIGUSR1/SIGUSR2/SIGQUIT;
 *   - the child gets its own process group (Stop kills the group).
 * waitExit returns the raw wait status (Native.kt decodes exit code / signal). Original work for qembian. */
#define _GNU_SOURCE
#include <jni.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <pthread.h>
#include <stdint.h>
#include <sys/syscall.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static char **strings(JNIEnv *env, jobjectArray a)
{
	jsize n = a ? (*env)->GetArrayLength(env, a) : 0;
	char **v = calloc((size_t)n + 1, sizeof *v);
	for (jsize i = 0; v && i < n; i++) {
		jstring s = (jstring)(*env)->GetObjectArrayElement(env, a, i);
		const char *c = (*env)->GetStringUTFChars(env, s, 0);
		v[i] = strdup(c);
		(*env)->ReleaseStringUTFChars(env, s, c);
		(*env)->DeleteLocalRef(env, s);
	}
	return v;
}

static void freestrings(char **v)
{
	for (char **p = v; p && *p; p++) free(*p);
	free(v);
}

/* long[]{pid, probe read fd, stage}; on failure {-errno, -1, stage}: stage 0 = in the app (pipe, open the log), 1 = in the
 * child before exec (dup2, signals, process group), 2 = execve itself. Not posix_spawn: bionic's child exits 127 when a
 * file action or execve fails and the parent never learns why (S23, Android 17, 2026-12-02: exit 127, no log). Here the
 * child writes {stage, errno} to a close-on-exec pipe; end of file = execve worked. */
JNIEXPORT jlongArray JNICALL Java_org_qembian_hosted_Native_spawn(JNIEnv *env, jclass cls, jstring jpath,
                                                                 jobjectArray jargv, jobjectArray jenvp, jstring jlog)
{
	(void)cls;
	jlong out[3] = { -EINVAL, -1, 0 };
	const char *path = (*env)->GetStringUTFChars(env, jpath, 0);
	const char *log = (*env)->GetStringUTFChars(env, jlog, 0);
	char **argv = strings(env, jargv), **envp = strings(env, jenvp);
	int p[2] = { -1, -1 }, e[2] = { -1, -1 }, rd = -1, wr = -1, lg = -1, nul = -1;
	if (pipe2(p, O_CLOEXEC) != 0 || pipe2(e, O_CLOEXEC) != 0) { out[0] = -errno; goto done; }
	/* the probe pipe's ends above 3, so dup2(wr, 3) never meets one of them */
	rd = fcntl(p[0], F_DUPFD_CLOEXEC, 10);
	wr = fcntl(p[1], F_DUPFD_CLOEXEC, 10);
	close(p[0]);
	close(p[1]);
	if (rd < 0 || wr < 0) { out[0] = -errno; goto done; }
	lg = open(log, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0660);	/* 0660: adb (ext_data_rw) reads it */
	if (lg < 0) { out[0] = -errno; goto done; }
	nul = open("/dev/null", O_RDONLY | O_CLOEXEC);
	sigset_t all, old;
	sigfillset(&all);
	pthread_sigmask(SIG_SETMASK, &all, &old);	/* no app signal handler runs in the vfork child */
	pid_t pid = vfork();
	if (pid == 0) {
		int st[2] = { 1, 0 };
		/* raw rt_sigaction: libc's sigaction is ART's libsigchain wrapper, which complains (and must not run in a vfork
		 * child). execve resets handled signals itself; ignored ones (ART ignores SIGPIPE) would stay ignored */
		struct { uint64_t handler, flags, restorer, mask; } dfl = { 0, 0, 0, 0 };
		for (int s = 1; s < 65; s++)
			if (s != SIGKILL && s != SIGSTOP) syscall(__NR_rt_sigaction, s, &dfl, 0, 8);
		if ((nul >= 0 && dup2(nul, 0) < 0) || dup2(lg, 1) < 0 || dup2(lg, 2) < 0 || dup2(wr, 3) < 0 || setpgid(0, 0) < 0)
			goto fail;
		sigset_t none;
		sigemptyset(&none);
		syscall(__NR_rt_sigprocmask, SIG_SETMASK, &none, 0, 8);
		st[0] = 2;
		execve(path, argv, envp);
fail:
		st[1] = errno;
		write(e[1], st, sizeof st);
		_exit(127);
	}
	int saved = errno;
	pthread_sigmask(SIG_SETMASK, &old, 0);
	if (pid < 0) { out[0] = -saved; goto done; }
	close(e[1]);
	e[1] = -1;
	int st[2];
	ssize_t n;
	do n = read(e[0], st, sizeof st); while (n < 0 && errno == EINTR);
	if (n == (ssize_t)sizeof st) {
		int s2;
		waitpid(pid, &s2, 0);
		out[0] = -st[1];
		out[2] = st[0];
		goto done;
	}
	out[0] = pid;
	out[1] = rd;
	rd = -1;
done:
	if (rd >= 0) close(rd);
	if (wr >= 0) close(wr);
	if (lg >= 0) close(lg);
	if (nul >= 0) close(nul);
	if (e[0] >= 0) close(e[0]);
	if (e[1] >= 0) close(e[1]);
	freestrings(argv);
	freestrings(envp);
	(*env)->ReleaseStringUTFChars(env, jpath, path);
	(*env)->ReleaseStringUTFChars(env, jlog, log);
	jlongArray a = (*env)->NewLongArray(env, 3);
	(*env)->SetLongArrayRegion(env, a, 0, 3, out);
	return a;
}

/* the raw wait status, or -errno (ECHILD: someone else reaped it) */
JNIEXPORT jint JNICALL Java_org_qembian_hosted_Native_waitExit(JNIEnv *env, jclass cls, jint pid)
{
	(void)env; (void)cls;
	int st = 0;
	for (;;) {
		pid_t r = waitpid(pid, &st, 0);
		if (r == pid) return st;
		if (r < 0 && errno != EINTR) return -errno;
	}
}

/* signal the child's process group (and the child, if the group is gone) */
JNIEXPORT jint JNICALL Java_org_qembian_hosted_Native_kill(JNIEnv *env, jclass cls, jint pid, jint sig)
{
	(void)env; (void)cls;
	int r = kill(-pid, sig);
	if (r != 0) r = kill(pid, sig);
	return r == 0 ? 0 : -errno;
}

/* the page size as the C library sees it (the same value Os.sysconf gives; a cross-check for the checks screen) */
JNIEXPORT jlong JNICALL Java_org_qembian_hosted_Native_pageSize(JNIEnv *env, jclass cls)
{
	(void)env; (void)cls;
	return sysconf(_SC_PAGESIZE);
}
