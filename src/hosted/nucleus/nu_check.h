/* nu_check.h: the host checks the nucleus makes before it touches the address space, and its stable exit codes
 * (project android-app, docs/hosted-eka2/android/plan.md M0). Private to src/hosted/nucleus; the Android app mirrors
 * the codes and names (android-hosted/app/src/main/java/org/qembian/hosted/Checks.kt), tests/android_hosted_test.py
 * keeps both in step.
 *
 * Every refusal the nucleus can make is one code: printed as "NUCLEUS: ERROR <name>: <text> ..." on fd 2, as a
 * "PROBE <step> <check> fail code=<name> ..." line on the probe fd (PROBE_FD), and the process exits with
 * NU_EXIT_BASE + code. Any other nucleus death exits 127 (nu_die), the kernel image's own failures with its codes.
 * Pure code (no system calls): tests/nu_check_test.py drives it through src/hosted/nucleus/tests/nu_check_harness.c.
 * Original work for qembian. */
#ifndef NU_CHECK_H
#define NU_CHECK_H
#include <stdint.h>

#define NU_EXIT_BASE 100	/* exit status = NU_EXIT_BASE + NU_CHECK_* */

enum {
	NU_CHECK_OK = 0,
	NU_CHECK_PAGESIZE = 1,		/* the kernel's pages are not 4 KB (16 KB/64 KB kernels): guard pages, page rights
					 * and the translator's write protection are per 4 KB page */
	NU_CHECK_NO_PAGESZ = 2,		/* no AT_PAGESZ in the auxiliary vector (not a Linux process start?) */
	NU_CHECK_NO_FP = 3,		/* no floating point / Advanced SIMD (HWCAP_FP, HWCAP_ASIMD): guest d0-d15 live in v8-v23 */
	NU_CHECK_RESERVE = 4,		/* the low 4 GB cannot be reserved (something is mapped there, or mmap refused) */
	NU_CHECK_VIEW = 5,		/* the guest view (8 GB of address space) cannot be reserved */
	NU_CHECK_MEMFD = 6,		/* memfd_create / ftruncate / mapping it refused (blocked call, no tmpfs) */
	NU_CHECK_IMAGE = 7,		/* no kernel image appended to this file (a broken build or a truncated copy) */
	NU_CHECK_EXECMEM = 8,		/* memory cannot be both written and executed (SELinux execmem, W^X policy) */
	NU_CHECK_THREAD = 9,		/* a raw clone thread did not run, or futex/affinity failed */
	NU_CHECK_SIGNAL = 10,		/* a fault signal was not delivered and returned, or a signal to a thread was lost */
	NU_CHECK_JIT = 11,		/* code written, loaded, relocated or chained did not run as written (I-cache) */
	NU_CHECK_STORE = 12,		/* the translation store directory is not writable */
	NU_CHECK_COUNT
};

/* what the nucleus learns of its host before acting (auxv, uname) */
struct nu_hostinfo {
	uint64_t pagesz;	/* AT_PAGESZ, 0 = absent */
	uint64_t hwcap, hwcap2;	/* AT_HWCAP, AT_HWCAP2 */
	uint64_t uid, euid;	/* AT_UID, AT_EUID (~0 = absent) */
};

enum { NU_AT_NULL = 0, NU_AT_PAGESZ = 6, NU_AT_UID = 11, NU_AT_EUID = 12, NU_AT_HWCAP = 16, NU_AT_HWCAP2 = 26 };
enum { NU_HWCAP_FP = 1u << 0, NU_HWCAP_ASIMD = 1u << 1 };

/* fill h from the auxiliary vector (pairs of u64 up to AT_NULL) */
void nu_auxv_read(const uint64_t *auxv, struct nu_hostinfo *h);
/* NU_CHECK_OK or the first refusal for this host */
int nu_host_check(const struct nu_hostinfo *h);
/* the code's short name ("pagesize") and a sentence for a person; "unknown" for a code out of range */
const char *nu_check_name(int code);
const char *nu_check_text(int code);

#endif
