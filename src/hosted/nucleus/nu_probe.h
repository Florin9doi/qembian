/* nu_probe.h: the M1 probe (project android-app, docs/hosted-eka2/android/plan.md "M1 probe").
 *
 * With PROBE_FD=<n> in the environment (an inherited pipe or file) or with --preflight as the first argument, the
 * nucleus reports each step of its start as one line:
 *
 *     PROBE <step> <check> <ok|fail|info> [key=value ...]
 *
 * values carry no spaces (a space becomes '_'). Steps: 1 start and host checks, 2 the low address space and the
 * reservation, 3 the user memfd in both views, 4 a raw clone thread with futex and affinity, 5 signals (a fault
 * delivered and returned, a signal to another thread), 6 generated code (written, run, stored, loaded, relocated,
 * chained, run on the other thread), 7 the image and then the kernel's own milestones (tests/kn_efile.cpp: boot,
 * process starts, wserv). A failure is followed by the nucleus's exit with NU_EXIT_BASE + code (nu_check.h).
 * The parser is tools/hosted/android/probe.py (tests/android_probe_test.py) and the app's ProbeLine.kt.
 * Original work for qembian. */
#ifndef NU_PROBE_H
#define NU_PROBE_H
#include <stdint.h>

struct nu_pline { char b[600]; uint32_t n; };

void nu_probe_set_fd(int fd, int echo);	/* echo: also on fd 2 (NUCLEUS_TRACE) */
int nu_probe_on(void);
void nu_pl_begin(struct nu_pline *l, int step, const char *check, const char *status);
void nu_pl_str(struct nu_pline *l, const char *key, const char *v);
void nu_pl_dec(struct nu_pline *l, const char *key, uint64_t v);
void nu_pl_hex(struct nu_pline *l, const char *key, uint64_t v);
void nu_pl_end(struct nu_pline *l);

/* step 2: the lines of /proc/self/maps that start below 4 GB (before the reservation); returns how many */
int nu_probe_maps(void);

/* step 3: one test range of the user window mapped through the nucleus's own map/unmap (RWX, the user memfd, both
 * views), written through one view and read through the other. NU_CHECK_OK or the failing check */
typedef int64_t (*nu_map_fn)(uint64_t ctx, uint64_t addr, uint64_t len, uint64_t prot, uint64_t flags, int64_t fd,
                             uint64_t off);
typedef int64_t (*nu_unmap_fn)(uint64_t ctx, uint64_t addr, uint64_t len);
int nu_probe_memfd(uint64_t ctx, nu_map_fn map, nu_unmap_fn unmap, uint64_t mirror, uint32_t test_addr);

/* steps 4-6: a worker thread (the kernel's clone flags), futex, affinity; a fault on the reserved page fault_addr
 * delivered on the alternate stack and returned; SIGUSR2 (the kernel's interrupt signal) to the worker; generated code
 * run here and, after a store round trip (store: XLAT_STORE or 0 = a memfd), relocation and chaining, on the worker.
 * Signal handlers go back to the default afterwards. NU_CHECK_OK or the failing check */
int nu_probe_runtime(const char *store, uint32_t fault_addr);

#endif
