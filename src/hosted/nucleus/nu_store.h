/* nu_store.h: the disk budget of the translator's persistent store (XLAT_STORE): how many bytes of unit files the
 * store may hold, which units go when it is full, and the boot set that keeps the units every boot needs (hosted-arm64,
 * docs/hosted-eka2/arm64/store-budget.md). Private to src/hosted/nucleus; nu_xlat.c calls it from the store functions
 * the translator uses (always with the machine's lock held: no locking here). Original work for qembian.
 *
 * Policy: the store holds at most `budget` bytes of unit files (*.xu). At start-up, and whenever an append would go
 * over, units are deleted down to 9/10 of the budget: never a unit this run has opened (the translator keeps its
 * mappings and index entries), first the units that no recent boot used, least recently used first (a unit's mtime is
 * its last use: set when a run opens it, and by every append), the bigger first among equal times; then, only if that
 * is not enough, the boot set's units in the same order. When even that is not enough the append is refused and the
 * store takes no more bytes this run (the translator stops writing that unit; nothing is damaged).
 *
 * Boot set: the units a run opens in its first `boot_s` seconds. A small text file in the store (boot-set.txt: one
 * line "<mask 2 hex> <unit name>" per unit; mask bit 0 = the last boot, bit 1 the one before, ... 8 boots) is rewritten
 * once per run when the boot window ends (written to a temporary name, then renamed). A unit is protected while its
 * mask has a bit among the last NU_STORE_PROTECT_BOOTS boots. */
#ifndef NU_STORE_H
#define NU_STORE_H
#include <stdint.h>

#define NU_STORE_PROTECT_BOOTS 3u	/* a unit that one of the last 3 boots used is protected */
#define NU_STORE_MAX_FILES 16384u	/* unit files one scan considers (more: the rest are neither counted nor deleted) */
#define NU_STORE_NAME_MAX 128u		/* bytes of a unit's name with its 0 (xu.h XU_NAME_MAX is 112) */
#define NU_STORE_BOOT_FILE "boot-set.txt"

/* one unit file, as the policy sees it */
struct nu_store_ent {
	uint64_t size;
	int64_t mtime;			/* seconds */
	uint32_t flags;			/* NU_SE_* */
	uint32_t spare;
};
enum { NU_SE_INUSE = 1u,		/* this run opened it: never deleted */
       NU_SE_PROT = 2u };		/* in the boot set: deleted only after every other unit */

/* the units to delete so that total <= target: their indexes into e[] in deletion order in out[] (room for n);
 * returns how many. *left = the total after deleting them (> target when even all of them were not enough). Pure: the
 * tests call it directly */
uint32_t nu_store_pick(const struct nu_store_ent *e, uint32_t n, uint64_t total, uint64_t target, uint32_t *out,
                       uint64_t *left);

/* the store's counters (nu_xlat_stats copies them) */
struct nu_store_counters {
	uint64_t budget;		/* bytes (0 = no limit) */
	uint64_t bytes;			/* unit file bytes in the store now (the last scan + what this run appended) */
	uint64_t evicted_files, evicted_bytes;	/* deleted by the budget (start-up trim included) */
	uint64_t refused, refused_bytes;	/* appends refused: the budget was reached and nothing more could go */
	uint64_t scans;			/* directory scans (start-up + each time the budget was reached) */
	uint64_t boot_units;		/* units this run opened in its boot window */
	uint64_t protected_units;	/* units the boot set protected at the last scan */
	uint64_t boot_written;		/* 1 once this run's boot set was written */
};

/* set up (once, before any thread): the store directory, the budget in MB (0 = no limit), the boot window in seconds
 * (0 = the default, 90) */
void nu_store_config(const char *dir, uint64_t budget_mb, uint32_t boot_s);
/* start of a run: read the boot set, scan the store, trim it to the budget. 0 = ok */
int64_t nu_store_start(void);
/* the translator opened unit `name` (handle fd): it is in use for the rest of the run, its mtime becomes now, and in
 * the boot window it joins this boot's set */
void nu_store_opened(const char *name, int64_t fd);
/* may `len` more bytes be appended? 0 = yes (counted), < 0 = refused (-28, ENOSPC) */
int64_t nu_store_reserve(uint64_t len);
/* periodic (the kernel's flush): writes the boot set once the boot window is over */
void nu_store_tick(void);
/* one writer per store directory (review 2026-12-02): an exclusive flock on <dir>/writer.lock for the process's life;
 * 0 = ours, else -errno (another process writes this store: run without it) */
int64_t nu_store_writer_lock(const char *dir);
const struct nu_store_counters *nu_store_counters_of(void);

#endif
