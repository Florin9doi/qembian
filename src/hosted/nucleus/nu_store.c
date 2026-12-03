/* nu_store.c: the disk budget of the translator's persistent store (nu_store.h has the policy). Raw Linux system calls
 * only (nu_sys.h); no libc, so the tests (tests/nu_store_test.py) link it into an ordinary static arm64 program as it
 * is. Original work for qembian. */
#include "nu_store.h"
#include "nu_sys.h"

/* renameat2, not renameat: Android 14+ allows renameat to apps only as a compatibility entry (android/seccomp-audit.md) */
enum { S_getdents64 = 61, S_newfstatat = 79, S_unlinkat = 35, S_renameat2 = 276, S_utimensat = 88, S_clock_gettime = 113 };
enum { O_RD = 0, O_WR_CREAT_TRUNC = 01 | 0100 | 01000, O_DIR = 040000 /* arm64: 0200000 is O_DIRECT there */, O_CLOEXEC_ = 02000000 };
#define NU_ENOSPC (-28)

/* ------------------------------------------------------------------ small helpers (no libc) */

static uint32_t s_len(const char *s) { uint32_t n = 0; while (s[n]) n++; return n; }
static int s_eq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
static void s_copy(char *d, const char *s, uint32_t max)
{
	uint32_t n = 0;
	while (s[n] && n + 1 < max) { d[n] = s[n]; n++; }
	d[n] = 0;
}
static int s_ends(const char *s, const char *suf)
{
	uint32_t a = s_len(s), b = s_len(suf);
	return a >= b && s_eq(s + a - b, suf);
}
static uint64_t s_hash(const char *s)
{
	uint64_t h = 0xcbf29ce484222325ull;
	while (*s) h = (h ^ (uint8_t)*s++) * 0x100000001b3ull;
	return h ? h : 1;		/* 0 = an empty slot */
}
static void *s_map(uint64_t size)
{
	int64_t r = nu_sys(NU_SYS_mmap, 0, size, NU_PROT_READ | NU_PROT_WRITE, NU_MAP_PRIVATE | NU_MAP_ANONYMOUS, -1, 0);
	return r < 0 && r > -4096 ? 0 : (void *)r;
}
static int64_t s_now(int clock)		/* seconds (clock 0 = real time, 1 = monotonic) */
{
	int64_t ts[2] = { 0, 0 };
	nu_sys(S_clock_gettime, clock, ts, 0, 0, 0, 0);
	return ts[0];
}

/* ------------------------------------------------------------------ the policy (pure) */

/* deletion order: in-use units never; then class (unprotected first), older mtime first, bigger first */
static int before(const struct nu_store_ent *e, uint32_t a, uint32_t b)
{
	uint32_t pa = e[a].flags & NU_SE_PROT, pb = e[b].flags & NU_SE_PROT;
	if (pa != pb) return pa < pb;
	if (e[a].mtime != e[b].mtime) return e[a].mtime < e[b].mtime;
	if (e[a].size != e[b].size) return e[a].size > e[b].size;
	return a < b;
}

static void sift(const struct nu_store_ent *e, uint32_t *h, uint32_t n, uint32_t i)
{
	/* a max-heap by `before` reversed: the root is the unit deleted last, so heapsort leaves deletion order */
	for (;;) {
		uint32_t l = 2 * i + 1, r = l + 1, m = i;
		if (l < n && before(e, h[m], h[l])) m = l;
		if (r < n && before(e, h[m], h[r])) m = r;
		if (m == i) return;
		uint32_t t = h[i]; h[i] = h[m]; h[m] = t;
		i = m;
	}
}

uint32_t nu_store_pick(const struct nu_store_ent *e, uint32_t n, uint64_t total, uint64_t target, uint32_t *out,
                       uint64_t *left)
{
	uint32_t k = 0;
	if (total > target) {
		for (uint32_t i = 0; i < n; i++)
			if (!(e[i].flags & NU_SE_INUSE))
				out[k++] = i;
		for (uint32_t i = k / 2; i-- > 0; )
			sift(e, out, k, i);
		for (uint32_t m = k; m > 1; m--) {
			uint32_t t = out[0]; out[0] = out[m - 1]; out[m - 1] = t;
			sift(e, out, m - 1, 0);
		}
		uint32_t take = 0;
		while (take < k && total > target) {
			uint64_t s = e[out[take]].size;
			total = s > total ? 0 : total - s;
			take++;
		}
		k = take;
	}
	if (left)
		*left = total;
	return k;
}

/* ------------------------------------------------------------------ state */

#define USED_SLOTS 32768u		/* names this run opened (hashes; open addressing, power of two) */
#define BOOT_MAX 8192u			/* boot-set lines kept */

struct boot_ent { uint64_t hash; uint32_t mask; char name[NU_STORE_NAME_MAX]; };

static struct {
	char dir[200];
	uint64_t budget;
	uint32_t boot_s;
	int on, full;			/* full: the budget was reached and nothing could go: refuse until the run ends */
	int64_t start;			/* monotonic seconds at nu_store_start */
	uint64_t *used;			/* USED_SLOTS hashes */
	struct boot_ent *boot;		/* the boot set as read at start (mask bit 0 = the last boot), then this boot's */
	uint32_t nboot, nboot_old;
	struct nu_store_counters ct;
} S;

void nu_store_config(const char *dir, uint64_t budget_mb, uint32_t boot_s)
{
	s_copy(S.dir, dir, sizeof S.dir);
	S.budget = budget_mb << 20;
	S.boot_s = boot_s ? boot_s : 90u;
	S.ct.budget = S.budget;
}

const struct nu_store_counters *nu_store_counters_of(void) { return &S.ct; }

static int path_of(char *p, uint32_t size, const char *name)
{
	uint32_t n = 0;
	for (const char *q = S.dir; *q && n + 1 < size; ) p[n++] = *q++;
	if (n + 1 >= size) return -1;
	p[n++] = '/';
	for (uint32_t i = 0; name[i]; i++) {
		if (name[i] == '/' || n + 1 >= size) return -1;
		p[n++] = name[i];
	}
	p[n] = 0;
	return 0;
}

static int used_has(uint64_t h)
{
	for (uint32_t i = (uint32_t)h & (USED_SLOTS - 1u), k = 0; k < USED_SLOTS; i = (i + 1) & (USED_SLOTS - 1u), k++) {
		if (S.used[i] == h) return 1;
		if (!S.used[i]) return 0;
	}
	return 0;
}
static int used_add(uint64_t h)	/* 1 = new */
{
	for (uint32_t i = (uint32_t)h & (USED_SLOTS - 1u), k = 0; k < USED_SLOTS * 7u / 8u; i = (i + 1) & (USED_SLOTS - 1u), k++) {
		if (S.used[i] == h) return 0;
		if (!S.used[i]) { S.used[i] = h; return 1; }
	}
	return 0;	/* full: such a run treats more units as unused (they may be deleted while open: [doubt] in the doc) */
}

static struct boot_ent *boot_find(uint64_t h, uint32_t from, uint32_t to)
{
	for (uint32_t i = from; i < to; i++)
		if (S.boot[i].hash == h) return &S.boot[i];
	return 0;
}

/* boot-set.txt: "<mask hex> <name>\n" lines; anything malformed is skipped */
static void boot_read(void)
{
	char path[340];
	S.nboot = S.nboot_old = 0;
	if (path_of(path, sizeof path, NU_STORE_BOOT_FILE)) return;
	int64_t fd = nu_sys(NU_SYS_openat, NU_AT_FDCWD, path, O_RD | O_CLOEXEC_, 0, 0, 0);
	if (fd < 0) return;
	static char buf[64 * 1024];
	char line[NU_STORE_NAME_MAX + 8];
	uint32_t ln = 0;
	int64_t r;
	while ((r = nu_sys(NU_SYS_read, fd, buf, sizeof buf, 0, 0, 0)) > 0)
		for (int64_t i = 0; i < r; i++) {
			char c = buf[i];
			if (c != '\n') {
				if (ln < sizeof line - 1) line[ln++] = c;
				else ln = sizeof line;		/* too long: dropped */
				continue;
			}
			if (ln < sizeof line && ln > 3 && line[2] == ' ' && S.nboot < BOOT_MAX) {
				line[ln] = 0;
				uint32_t m = 0, ok = 1;
				for (int k = 0; k < 2; k++) {
					int d = line[k], v = d >= '0' && d <= '9' ? d - '0' : d >= 'a' && d <= 'f' ? d - 'a' + 10 : -1;
					if (v < 0) ok = 0;
					m = m << 4 | (uint32_t)(v & 15);
				}
				if (ok && m && !boot_find(s_hash(line + 3), 0, S.nboot)) {
					struct boot_ent *b = &S.boot[S.nboot++];
					b->hash = s_hash(line + 3);
					b->mask = m;
					s_copy(b->name, line + 3, sizeof b->name);
				}
			}
			ln = 0;
		}
	nu_sys(NU_SYS_close, fd, 0, 0, 0, 0, 0);
	S.nboot_old = S.nboot;
}

/* this boot's set: old masks shifted (bit 0 = this boot), lines with no bit left dropped; temp file + rename */
static void boot_write(void)
{
	char path[340], tmp[340];
	if (path_of(path, sizeof path, NU_STORE_BOOT_FILE) || path_of(tmp, sizeof tmp, NU_STORE_BOOT_FILE ".tmp")) return;
	int64_t fd = nu_sys(NU_SYS_openat, NU_AT_FDCWD, tmp, O_WR_CREAT_TRUNC | O_CLOEXEC_, 0644, 0, 0);
	if (fd < 0) return;
	static char out[16 * 1024];
	uint32_t o = 0;
	int bad = 0;
	for (uint32_t i = 0; i < S.nboot && !bad; i++) {
		struct boot_ent *b = &S.boot[i];
		/* old entries: shifted (8 boots kept); this boot's bit was set on them already (nu_store_opened) */
		uint32_t m = i < S.nboot_old ? ((b->mask << 1) | (b->mask >> 31)) & 0xffu : 1u;
		if (!m) continue;
		uint32_t n = s_len(b->name);
		if (o + n + 5 > sizeof out) {
			if (nu_sys(NU_SYS_write, fd, out, o, 0, 0, 0) != (int64_t)o) bad = 1;
			o = 0;
		}
		out[o++] = "0123456789abcdef"[m >> 4];
		out[o++] = "0123456789abcdef"[m & 15];
		out[o++] = ' ';
		for (uint32_t k = 0; k < n; k++) out[o++] = b->name[k];
		out[o++] = '\n';
	}
	if (!bad && o && nu_sys(NU_SYS_write, fd, out, o, 0, 0, 0) != (int64_t)o) bad = 1;
	nu_sys(NU_SYS_close, fd, 0, 0, 0, 0, 0);
	if (bad || nu_sys(S_renameat2, NU_AT_FDCWD, tmp, NU_AT_FDCWD, path, 0 /* flags */, 0) < 0)
		nu_sys(S_unlinkat, NU_AT_FDCWD, tmp, 0, 0, 0, 0);
	else
		S.ct.boot_written = 1;
}

static int protected_name(uint64_t h)
{
	struct boot_ent *b = boot_find(h, 0, S.nboot_old);
	return b && (b->mask & ((1u << NU_STORE_PROTECT_BOOTS) - 1u));
}

/* scan the store and delete down to target (bytes): returns the unit bytes left */
static uint64_t trim(uint64_t target)
{
	static struct nu_store_ent ents[NU_STORE_MAX_FILES];
	static char names[NU_STORE_MAX_FILES][NU_STORE_NAME_MAX];
	static uint32_t order[NU_STORE_MAX_FILES];
	static uint8_t dbuf[32 * 1024];
	S.ct.scans++;
	int64_t dfd = nu_sys(NU_SYS_openat, NU_AT_FDCWD, S.dir, O_RD | O_DIR | O_CLOEXEC_, 0, 0, 0);
	if (dfd < 0)
		return S.ct.bytes;
	uint32_t n = 0, prot = 0;
	uint64_t total = 0;
	int64_t r;
	while ((r = nu_sys(S_getdents64, dfd, dbuf, sizeof dbuf, 0, 0, 0)) > 0)
		for (int64_t o = 0; o < r; ) {
			uint16_t reclen = (uint16_t)(dbuf[o + 16] | dbuf[o + 17] << 8);
			const char *name = (const char *)&dbuf[o + 19];
			o += reclen;
			if (!s_ends(name, ".xu") || s_len(name) >= NU_STORE_NAME_MAX || n >= NU_STORE_MAX_FILES)
				continue;
			uint64_t st[16];	/* struct stat (arm64 generic): st_size at 48, st_mtime at 88 */
			if (nu_sys(S_newfstatat, dfd, name, st, 0x100 /* AT_SYMLINK_NOFOLLOW */, 0, 0) < 0 ||
			    ((uint32_t)st[2] & 0170000u) != 0100000u /* a regular file */)
				continue;
			uint64_t h = s_hash(name);
			ents[n] = (struct nu_store_ent){ .size = st[6], .mtime = (int64_t)st[11],
			                                 .flags = (used_has(h) ? NU_SE_INUSE : 0u) | (protected_name(h) ? NU_SE_PROT : 0u) };
			prot += (ents[n].flags & NU_SE_PROT) != 0;
			s_copy(names[n], name, NU_STORE_NAME_MAX);
			total += st[6];
			n++;
		}
	S.ct.protected_units = prot;
	uint64_t left;
	uint32_t k = nu_store_pick(ents, n, total, target, order, &left);
	for (uint32_t i = 0; i < k; i++) {
		const struct nu_store_ent *e = &ents[order[i]];
		if (nu_sys(S_unlinkat, dfd, names[order[i]], 0, 0, 0, 0) == 0) {
			S.ct.evicted_files++;
			S.ct.evicted_bytes += e->size;
		} else
			left += e->size;	/* still there */
	}
	nu_sys(NU_SYS_close, dfd, 0, 0, 0, 0, 0);
	S.ct.bytes = left;
	return left;
}

/* ------------------------------------------------------------------ the store's hooks */

int64_t nu_store_start(void)
{
	if (!S.dir[0])
		return -2;
	S.used = s_map(USED_SLOTS * sizeof(uint64_t));
	S.boot = s_map(BOOT_MAX * sizeof(struct boot_ent));
	if (!S.used || !S.boot)
		return -12;
	S.on = 1;
	S.start = s_now(1);
	boot_read();
	trim(S.budget ? S.budget / 10u * 9u : ~0ull);
	return 0;
}

void nu_store_opened(const char *name, int64_t fd)
{
	if (!S.on || !name)
		return;
	uint64_t h = s_hash(name);
	if (used_add(h))
		nu_sys(S_utimensat, fd, 0, 0, 0, 0, 0);	/* futimens(fd, NULL): mtime = now (the unit's last use) */
	if (!S.ct.boot_written && s_now(1) - S.start < (int64_t)S.boot_s) {
		struct boot_ent *b = boot_find(h, 0, S.nboot);
		if (b && b < S.boot + S.nboot_old) {
			if (!(b->mask & 0x80000000u)) {	/* this boot's bit, set once: kept in bit 31 until written */
				b->mask |= 0x80000000u;
				S.ct.boot_units++;
			}
		} else if (!b && S.nboot < BOOT_MAX) {
			b = &S.boot[S.nboot++];
			b->hash = h;
			b->mask = 1;
			s_copy(b->name, name, sizeof b->name);
			S.ct.boot_units++;
		}
	}
}

void nu_store_tick(void)
{
	if (S.on && !S.ct.boot_written && s_now(1) - S.start >= (int64_t)S.boot_s)
		boot_write();
}

int64_t nu_store_reserve(uint64_t len)
{
	if (!S.on)
		return 0;
	nu_store_tick();
	if (S.budget && S.ct.bytes + len > S.budget) {
		/* one scan per crossing: down to 9/10, so the next crossing is far off; still over = full for this run */
		uint64_t target = S.budget / 10u * 9u;
		if (S.full || trim(target > len ? target - len : 0) + len > S.budget) {
			S.full = 1;
			S.ct.refused++;
			S.ct.refused_bytes += len;
			return NU_ENOSPC;
		}
	}
	S.ct.bytes += len;
	return 0;
}

/* review 2026-12-02 (finding 6): one writer per store directory. Two processes on one store raced: write_run checks a
 * unit's size when it opens its write handle, another process appended after that, and the predicted record offsets
 * were wrong; a cut by one truncated a file the other had mapped. The first process takes an exclusive flock on
 * "<store>/writer.lock" (kept for its life: the kernel drops it at exit, crash included); a process that cannot get it
 * runs without the store (it translates everything, touches no file). 0 = the lock is ours */
int64_t nu_store_writer_lock(const char *dir)
{
	char path[240];
	uint32_t n = 0;
	for (const char *p = dir; *p && n < 200; ) path[n++] = *p++;
	const char *f = "/writer.lock";
	while (*f) path[n++] = *f++;
	path[n] = 0;
	int64_t fd = nu_sys(NU_SYS_openat, NU_AT_FDCWD, path, 02 | 0100 | 02000000 /* RDWR CREAT CLOEXEC */, 0644, 0, 0);
	if (fd < 0)
		return fd;
	int64_t r = nu_sys(32 /* flock */, fd, 2 | 4 /* LOCK_EX | LOCK_NB */, 0, 0, 0, 0);
	if (r < 0)
		nu_sys(NU_SYS_close, fd, 0, 0, 0, 0, 0);
	return r;
}
