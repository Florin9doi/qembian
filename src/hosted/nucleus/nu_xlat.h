/* nu_xlat.h: the nucleus's host calls into the translator (nu.h xlat_*; hosted-arm64 P3a step 4). nu_xlat.c holds them.
 * Original work for qembian. */
#ifndef NU_XLAT_H
#define NU_XLAT_H
#include <stdint.h>

int64_t nu_xlat_init(uint64_t ctx, uint64_t kfuncs, uint64_t nkfuncs, uint64_t flags);
int64_t nu_xlat_thread(uint64_t ctx, uint64_t guest_ctx);
int64_t nu_xlat_run(uint64_t ctx, uint64_t handle);
int64_t nu_xlat_signal(uint64_t ctx, uint64_t signo, uint64_t addr, uint64_t ucontext, uint64_t handle);
int64_t nu_xlat_invalidate(uint64_t ctx, uint64_t base, uint64_t size);
int64_t nu_xlat_stop(uint64_t ctx, uint64_t handle);
int64_t nu_xlat_thread_free(uint64_t ctx, uint64_t handle);
int64_t nu_xlat_stats(uint64_t ctx, uint64_t out);
int64_t nu_xlat_flush(uint64_t ctx);
/* the translator's persistent store: a directory (XLAT_STORE in the environment; none = no persistence), its disk budget
 * in MB (XLAT_STORE_MB, 0 = no limit) and the boot window in seconds (XLAT_STORE_BOOT_S, 0 = 90): nu_store.h */
void nu_xlat_store_dir(const char *path, uint64_t budget_mb, uint32_t boot_s);
/* nucleus.c: the protection of [addr, addr+len) in both views */
int64_t nu_protect(uint64_t ctx, uint64_t addr, uint64_t len, uint64_t prot);
/* nucleus.c: the guest view's base (0 = none) */
uint64_t nu_guest_base(void);
#endif
