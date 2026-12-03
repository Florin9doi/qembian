/* xr_rt.c: the translator's run time (module rt; hosted-arm64 plan 5.4, 5.5, 5.7; P3a step 3, P3b). Public header: xr.h;
 * design and open doubts: rt/README.md.
 *
 * Pieces:
 *   block map     chained hash of (guest pc | Thumb) -> live block; a second chained hash by host page links every
 *                 block from the (one or two) pages its guest bytes came from. Chains are changed under the lock with
 *                 atomic stores, so a lock-free reader (XR_OPT_LOCKFREE) walks either the old or the new chain
 *   code regions  memory from xl_host.map_code, filled by a bump pointer. A block's allocation is
 *                 [code | xr_block header | fault table | guest-byte copy (volatile pages) | link sites | link refs].
 *                 Dropped blocks are not reused one by one. Plain configuration: one region; full (or xr_flush) drops
 *                 everything and restarts at 0, stepping over the block of every registered thread (plan 5.5, P3a).
 *                 Epoch configuration (XR_OPT_EPOCH): full (or xr_flush) *retires* the active region (every block
 *                 dropped, every link undone) and allocation goes on in a region no thread can still be running:
 *                 one retired at epoch E is reused once every registered thread has announced an epoch >= E (a
 *                 quiescent point: a dispatcher pass, an exec entry, leaving xr_run), else a new one is mapped (up
 *                 to code_regions)
 *   page states   one byte per host page of the guest's 4 GB (plan 5.7): plain / code-ro / watched / volatile, and a
 *                 byte counting write-fault drops (volatile promotion)
 *   links (P3b)   a constant exit of a block is a `b` to its out-of-line stub; the dispatcher patches it to the target
 *                 block's code on first use (XR_OPT_CHAIN). An indirect exit has a one-entry inline cache (key | rel)
 *                 that the dispatcher fills, behind it the region's jump table (XR_OPT_IC). Every such pointer is an
 *                 xr_ref on the target's incoming list: dropping a block first undoes every link into it and out of it
 *   dispatcher    xr_run: stop check, lookup (self-check of volatile blocks), translate on a miss, link the exit that
 *                 came here, enter, read the exit
 *
 * Lifetime in the plain configuration: a thread executes translated code only inside the block the dispatcher entered
 * last (no chaining), and the dispatcher sets xr_thread.cur_block under the lock: "no registered thread's cur_block is
 * that block" is exactly "every thread has passed the dispatcher since the drop". With chaining a thread runs through
 * many blocks between passes, hence the epochs (README "Lifetime").
 * Original work for qembian. */
#include <stdint.h>

#include "xr.h"
#include "xu.h"

#define GUEST_PAGE 4096u
#define EMIT_WINDOW (64u * 1024u)
#define MAX_OPS 4096u
#define MAX_INSNS 256u
#define MAX_TEMPS (2u * MAX_OPS)	/* an op defines at most two temps */
#define MAX_FAULTS 4096u
#define MAX_SITES 1024u
#define MAX_RELOCS 4096u		/* P4b: relocatable guest addresses of one block (XB_OPT_RELOC) */
#define SNAP 288u			/* 64 instructions of 4 bytes, plus room */
#define WORK_BYTES (XB_A64_WORK_BYTES(MAX_TEMPS, MAX_OPS))
#define GRAN_SHIFT 12u			/* the block finder's granule in a code region */
#define LANDING_BYTES 16u
#define RSTUB_BYTES 48u	/* the region stubs: link trampoline + the shadow stack's push routine */

enum { BF_DEAD = 1, BF_SELFCHECK = 2, BF_ONESHOT = 4, BF_LOADED = 8,
       BF_COPY = 16,	/* XR_OPT_LAZY: the guest bytes are kept after the header (a block from pages the guest may write: its
			   metadata is rebuilt from the bytes it was made from, whatever memory holds by then) */
       BF_HASHW = 32,	/* XR_OPT_LAZY without XR_OPT_LAZYLINKS: the guest-byte hash is a word right after the header (`in`
			   heads the refs list) */
       BF_CALLEE = 64,	/* speed round 3, XR_OPT_CTRACE: the block inlined a callee; its range and page link follow the
			   header (xr_callee) */
       BF_META = 128	/* XR_OPT_LAZY: the block keeps its fault table (code that is not the immutable ROM: its bytes may be
			   replaced while a thread still runs it, and a rebuild from memory would then be impossible; review
			   2026-12-02, README "Exact faults after invalidation") */
};
#define CALLEE_MAX 256u		/* XR_OPT_CTRACE: bytes of an inlined callee (one guest page; fault offsets fit 8 bits) */
#define FK_CALLEE 0x80u		/* xr_fault8.kind: the entry's guest pc is the callee's start + pc_off, its state the callee's */
/* dropped blocks batched before one scan of their regions' sites (XR_OPT_LAZYLINKS). Bug 2026-12-02 (Pixel, the 808's
 * device manager closing): 64 per scan, and each scan compared every site with every pending block: 22k drops = ~400 scans of a
 * 100 MB region, the phone pegged for minutes. Now 4096 per scan and a hash set of the pending code addresses */
#define MAX_PEND 4096u
#define PEND_SET_BITS 13u	/* the set: 2 x MAX_PEND slots, open addressing */
#define XU_EOPTS_LAZY 0x80000000u	/* in the unit's emitter-options word: records without fault tables (XR_OPT_LAZY) */
#define XU_EOPTS_ROMLAZY 0x40000000u	/* with XU_EOPTS_LAZY: only ROM records go without; others carry theirs (BF_META) */
enum { RG_UNMAPPED = 0, RG_FREE, RG_ACTIVE, RG_RETIRED };

struct xr_block;
/* one pointer of a block's site (link or inline cache) at another block: on the target's incoming list. Links never
 * leave a region (README "Lifetime"), so its fields are offsets from the region's base (0 = none): 16 bytes, not 32 */
typedef struct xr_ref {
	uint32_t src, dst;		/* block headers; dst = 0: not linked */
	uint32_t next, prev;		/* refs: dst's incoming list */
} xr_ref;

/* a block's fault-table entry as the region keeps it (8 bytes; the back end's xb_fault_entry is 16): the guest pc as an
 * offset from the block's, Thumb from its key, the action always XB_REC_ABORT (checked when the block is made) */
typedef struct xr_fault8 {
	uint16_t host_off;
	uint8_t insn, pc_off, addr_reg, kind;
	int16_t addr_off;
} xr_fault8;

/* a block's site as the region keeps it (8 bytes): host_off | kind (host offsets are 4-aligned), the stub offset and the
 * key; the back end's xb_exit_site (16 bytes, with insn and backward) is rebuilt for its calls (site_get) */
typedef struct xr_site8 {
	uint16_t off_kind, stub_off;
	uint32_t key;
} xr_site8;

/* XR_OPT_CTRACE: an inlined callee's range [pc, pc + len) (one guest page) and the block's link on that page's chain */
typedef struct xr_callee {
	uint32_t key;			/* callee pc | Thumb */
	uint32_t len;
	uint32_t pnext;			/* next block of the callee's page (block id): page slot 2 */
} xr_callee;

typedef struct xr_block {
	uint32_t key;			/* guest pc | Thumb */
	uint32_t gend;			/* guest end (exclusive): its instructions and the literals it folded */
	uint8_t flags;			/* BF_* */
	uint8_t ilen2;			/* speed round 2: its instructions' bytes / 2 (what the lifter read: emitting it again) */
	uint16_t eopts;			/* the emitter options it was made with (XB_OPT_*; 16 bits since speed round 2) */
	uint16_t code_size;		/* < 64 KB (meta_fits); the code ends at this header's 8-aligned offset */
	uint16_t nsites;
	uint16_t nfaults;		/* the fault table after the header (0 with XR_OPT_LAZY: rebuilt on demand) */
	uint16_t litlen;		/* XB_OPT_LITERAL: the read-only window [pc, pc + litlen) it was emitted with (0 = none) */
	uint32_t in;			/* P3b: sites of blocks pointing at this one (an xr_ref, region offset; 0 = none);
					   XR_OPT_LAZYLINKS: a hash of its guest bytes [pc, gend) (no refs: links are found by a
					   scan; XR_OPT_LAZY alone keeps the hash in a word after the header, BF_HASHW) */
	uint32_t anext;			/* the next block allocated in the region (header offset; 0 = none: the finder) */
	uint32_t hnext;			/* the key bucket's chain (block id, bid(); 0 = end) */
	uint32_t pnext[2];		/* next block of page k (bpage; block ids) */
	/* then: the guest-byte hash (BF_HASHW: 4 bytes), fault table (nfaults xr_fault8), guest-byte copy (bncopy:
	 * BF_SELFCHECK, BF_COPY), padding to 8, sites (nsites xr_site8), refs (one per site; none with XR_OPT_LAZYLINKS): everything derived from the header's address
	 * (README "Code size": 40 bytes, was 136; 8-byte fault entries and sites, 16-byte refs, were 16, 16 and 32). The page
	 * count and the region are derived too (speed round 2) */
} xr_block;

/* a block's parts (README "Code size": derived, not stored) */
/* the code is right before the header, which starts at the next 8-byte boundary (blocks start 8-aligned: BALIGN) */
#define BALIGN 8u
static inline uint8_t *bcode(const xr_block *b) { return (uint8_t *)(uintptr_t)b - ((b->code_size + 7u) & ~7u); }
/* XR_OPT_CTRACE: the callee record right after the header (BF_CALLEE), else 0 */
static inline xr_callee *bcallee(const xr_block *b)
{
	return (b->flags & BF_CALLEE) ? (xr_callee *)(uintptr_t)((const uint8_t *)b + sizeof(xr_block)) : 0;
}
static inline uint32_t bclen(const xr_block *b) { return (b->flags & BF_CALLEE) ? bcallee(b)->len : 0u; }
/* the bytes after the header and the callee record (where the hash word, then the fault table go) */
static inline const uint8_t *bextra(const xr_block *b)
{
	return (const uint8_t *)b + sizeof(xr_block) + ((b->flags & BF_CALLEE) ? sizeof(xr_callee) : 0u);
}
static inline xr_fault8 *bfaults(const xr_block *b)
{
	return (xr_fault8 *)(uintptr_t)(bextra(b) + ((b->flags & BF_HASHW) ? 4u : 0u));
}
/* the guest-byte hash of XR_OPT_LAZY (meta_fault) */
static inline uint32_t bhash(const xr_block *b)
{
	return (b->flags & BF_HASHW) ? *(const uint32_t *)(const void *)bextra(b) : b->in;
}
static inline uint8_t *bcopy(const xr_block *b) { return (uint8_t *)(bfaults(b) + b->nfaults); }
/* the guest-byte copy of a self-checking block: its whole guest range (a self-checking block is on a volatile page, never
 * code-ro, so it folds no literal: its guest end is its instructions' end) */
static inline uint32_t bncopy(const xr_block *b)
{
	return (b->flags & (BF_SELFCHECK | BF_COPY)) ? b->gend - (b->key & ~1u) + bclen(b) : 0u;
}
static inline xr_site8 *bsites(const xr_block *b)
{
	return (xr_site8 *)(((uintptr_t)(bcopy(b) + bncopy(b)) + 7u) & ~(uintptr_t)7u);
}
static inline xr_ref *brefs(const xr_block *b) { return (xr_ref *)(bsites(b) + b->nsites); }
_Static_assert(sizeof(xr_block) == 40 && sizeof(xr_fault8) == 8 && sizeof(xr_site8) == 8 && sizeof(xr_ref) == 16 &&
               sizeof(xr_callee) == 12,
               "the block's metadata (README Code size)");

/* the back end's view of fault entry k / site k of b */
static void fault_get(const xr_block *b, uint32_t k, xb_fault_entry *out)
{
	const xr_fault8 *f = &bfaults(b)[k];
	uint32_t ck = (f->kind & FK_CALLEE) ? bcallee(b)->key : b->key;	/* XR_OPT_CTRACE: a callee instruction */
	xb_fault_entry e = { f->host_off, (ck & ~1u) + f->pc_off, f->insn, f->addr_reg, (uint8_t)(f->kind & ~FK_CALLEE),
	                     (uint8_t)(ck & 1u), XB_REC_ABORT, f->addr_off };
	*out = e;
}
static void site_get(const xr_block *b, uint32_t k, xb_exit_site *out)
{
	const xr_site8 *s = &bsites(b)[k];
	xb_exit_site e = { s->off_kind & ~3u, s->stub_off, s->key, 0, (uint8_t)(s->off_kind & 3u), 0 };
	*out = e;
}
/* the compact form of fault entry f of a block at key with callee ckey (0 = none): 0 = it does not fit */
static int fault8_of(const xb_fault_entry *f, uint32_t key, uint32_t ckey, uint32_t clen, xr_fault8 *out)
{
	xr_fault8 e = { (uint16_t)f->host_off, (uint8_t)f->insn, 0, f->addr_reg, f->kind, f->addr_off };
	if (f->host_off > 0xffffu || f->action != XB_REC_ABORT || (f->kind & FK_CALLEE))
		return 0;
	if (f->guest_pc - (key & ~1u) <= 0xffu && f->thumb == (key & 1u)) {
		e.pc_off = (uint8_t)(f->guest_pc - (key & ~1u));
	} else if (clen && f->guest_pc - (ckey & ~1u) < clen && f->thumb == (ckey & 1u)) {
		e.pc_off = (uint8_t)(f->guest_pc - (ckey & ~1u));
		e.kind |= FK_CALLEE;
	} else {
		return 0;
	}
	*out = e;
	return 1;
}

/* can block metadata hold these (code < 64 KB, guest bytes < 256 per range, abort actions, 4-aligned sites)? ckey/clen:
 * the inlined callee (XR_OPT_CTRACE; clen 0 = none) */
static int meta_fits(uint32_t pc, int thumb, uint32_t code_size, const xb_fault_entry *f, uint32_t nf,
                     const xb_exit_site *s, uint32_t ns, uint32_t ckey, uint32_t clen)
{
	if (code_size > 0xffffu || clen > CALLEE_MAX)
		return 0;
	for (uint32_t k = 0; k < nf; k++) {
		xr_fault8 e;
		if (!fault8_of(&f[k], pc | (thumb ? 1u : 0u), ckey, clen, &e))
			return 0;
	}
	for (uint32_t k = 0; k < ns; k++)
		if (s[k].host_off > 0xffffu || (s[k].host_off & 3u) || s[k].stub_off > 0xffffu || s[k].kind > 3u)
			return 0;
	return 1;
}

/* region-relative references (links, the allocation chain) */
static inline void *rptr(const uint8_t *base, uint32_t off) { return off ? (void *)(uintptr_t)(base + off) : 0; }
static inline uint32_t roff(const uint8_t *base, const void *p) { return p ? (uint32_t)((const uint8_t *)p - base) : 0u; }

typedef struct xr_region {
	uint8_t *base;			/* 0 = not mapped */
	uint64_t cursor;		/* bump pointer (offset) */
	uint64_t start;			/* the first block's offset (after the jump table and the landing) */
	uint64_t active_epoch;		/* the epoch it became active at */
	uint64_t retire_epoch;		/* RG_RETIRED: the epoch it was retired at */
	uint32_t state;
	uint32_t *gidx;			/* per granule: header offset + 1 of the first block touching it (0 = none) */
	uint8_t *rstub;			/* XB_OPT_COMPACT + CHAIN: the region's link trampoline (inline exits); 0 = none */
	xr_block *first, *last;
} xr_region;

struct xr_machine {
	const xl_host *h;
	const xb_backend *be;
	void *exec;
	uint32_t shift, npages, max_insns, volatile_after;
	uint32_t opts, eopts;		/* XR_OPT_* (normalised), the emitter's XB_OPT_* */
	uint64_t guest_base;		/* xr_config.guest_base (0 = no guest view) */
	uint64_t cache_size;		/* bytes per code region */
	xr_region rg[XR_MAX_REGIONS];
	volatile uint32_t nreg;		/* regions mapped (rg[0 .. nreg) have a base; lock-free readers) */
	uint32_t maxreg, ngran;
	int32_t active;			/* the region blocks are allocated in (-1: none, every region held) */
	volatile uint64_t epoch;	/* the global epoch (bumped at every retire) */
	volatile uint64_t rgen;		/* retires so far (a link site is used only if none happened since it was made) */
	uint8_t *pstate, *pflips;
	uint64_t *ptouch;		/* a bit per page whose state or flip count may not be plain/0 (reset_maps visits only
				   those: it scanned all 1M page states per flush, review 2026-12-02) */
	uint32_t *buckets, *pbuckets;	/* block ids (bid) */
	uint32_t hbits;
	xr_thread *threads;
	xr_stats st;
	xi_op *ops;
	xi_insninfo *insns;
	void *work;
	xb_fault_entry *faults;
	xb_exit_site *sites;
	xb_reloc *relocs;		/* P4b: the emitter's relocations of the last translation (MAX_RELOCS) */
	uint32_t nrelocs;		/* of the last translation */
	uint32_t xreloc;		/* P4b: the translation being made is for a relocatable unit (fill sets it) */
	xu_cache *uc;			/* P4: the units (0 = persistence off) */
	/* XR_OPT_LAZY (speed round 2) */
	uint8_t *scratch;		/* EMIT_WINDOW bytes: a block emitted again to rebuild its fault table (never run) */
	xr_block *pend[MAX_PEND];	/* dropped blocks whose incoming links are still to be undone (flush_unlinks) */
	uint32_t npend;
	uint64_t fl_blocks, fl_pages, fl_pick;	/* this flush's parts (make_room; the longest is kept in st) */
	uint32_t fl_calls, fl_npages;
	const uint8_t *pend_set[1u << PEND_SET_BITS];	/* their code addresses (flush_unlinks: a site's target in O(1)) */
	uint8_t snap[SNAP];
	/* XR_OPT_CTRACE (speed round 3): the lifter's fetch of a callee (fetch_callee) */
	uint8_t snap2[SNAP];		/* the callee's bytes of the translation being made */
	uint8_t gbuf[2u * SNAP];	/* a block's guest bytes, both ranges one after the other (unit records) */
	uint32_t fx_mode;		/* FX_*: what fetch_callee gives */
	uint32_t fx_key, fx_len;	/* FX_GIVEN: the one callee (pc | Thumb) and its bytes at fx_src */
	const uint8_t *fx_src;
	uint32_t id_base, id_size;	/* the module of the block being translated (a unit's: its callee must be inside); 0 size
					   = no bound */
};
enum { FX_LIVE = 0, FX_NONE = 1, FX_GIVEN = 2 };

/* ------------------------------------------------------------------ small freestanding helpers */

static void zero(void *p, uint64_t n)
{
	volatile uint8_t *b = p;	/* volatile: never turned into a memset call */
	for (uint64_t i = 0; i < n; i++)
		b[i] = 0;
}

static void copy_bytes(uint8_t *d, const uint8_t *s, uint32_t n)
{
	volatile uint8_t *v = d;
	for (uint32_t i = 0; i < n; i++)
		v[i] = s[i];
}

static uint64_t align_up(uint64_t v, uint64_t a)
{
	return (v + a - 1u) & ~(a - 1u);
}

/* guest memory is host memory below 4 GB (base 0); volatile: another thread may write it */
static const volatile uint8_t *guest(uint32_t addr)
{
	return (const volatile uint8_t *)(uintptr_t)addr;
}

static uint32_t hash(uint32_t key, uint32_t bits)
{
	return (key * 0x9e3779b1u) >> (32u - bits);
}

/* atomics (GCC builtins; inline loads/stores on arm64, no libatomic call) */
#define LD_ACQ(p) __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define LD_RLX(p) __atomic_load_n((p), __ATOMIC_RELAXED)
#define ST_REL(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#define ST_RLX(p, v) __atomic_store_n((p), (v), __ATOMIC_RELAXED)

/* a statistics counter updated without the lock: a lost increment is possible under real concurrency [inferred] */
static void bump(uint64_t *c)
{
	ST_RLX(c, LD_RLX(c) + 1u);
}

static int epoch_mode(const xr_machine *m) { return (m->opts & XR_OPT_EPOCH) != 0; }
static int lazy(const xr_machine *m) { return (m->opts & XR_OPT_LAZY) != 0; }
/* no link refs: links into dropped blocks found by region scans (XR_OPT_LAZYLINKS, which implies XR_OPT_LAZY) */
static int norefs(const xr_machine *m) { return (m->opts & XR_OPT_LAZYLINKS) != 0; }
/* the guest-byte hash in its own word after the header (XR_OPT_LAZY with refs: `in` heads the refs) */
static int hashw(const xr_machine *m) { return lazy(m) && !norefs(m); }

/* the guest-byte hash of XR_OPT_LAZY (FNV-1a): emitting a block again is exact only from the bytes it was made from */
static uint32_t ghash(const uint8_t *p, uint32_t n)
{
	uint32_t h = 2166136261u;
	for (uint32_t i = 0; i < n; i++)
		h = (h ^ p[i]) * 16777619u;
	return h;
}

static uint64_t ticks(xr_machine *m);

static void lock(xr_machine *m)
{
	m->h->lock(m->h->user);
}

static void unlock(xr_machine *m)
{
	m->h->unlock(m->h->user);
}

static uint32_t page_of(const xr_machine *m, uint32_t addr)
{
	return addr >> m->shift;
}

static uint32_t page_addr(const xr_machine *m, uint32_t p)
{
	return p << m->shift;
}

static uint32_t page_size(const xr_machine *m)
{
	return 1u << m->shift;
}

/* may the guest write any 4 KB guest page of host page p? */
static int page_writable(xr_machine *m, uint32_t p)
{
	uint32_t a = page_addr(m, p);
	for (uint32_t off = 0; off < page_size(m); off += GUEST_PAGE)
		if (m->h->guest_page(m->h->user, a + off) & XG_PAGE_WRITE)
			return 1;
	return 0;
}

/* give page p back the protection the guest has: 0 = done (review 2026-12-02: a failure was ignored, and the fault path
 * then claimed a retry that would fault again) */
static int restore_page(xr_machine *m, uint32_t p)
{
	if (m->h->protect(m->h->user, page_addr(m, p), page_size(m), 1) == 0)
		return 0;
	m->st.protect_failures++;
	return -1;
}

/* pages p and q (and r) are the immutable ROM (XG_PAGE_ROM): XR_OPT_LAZY rebuilds such a block's fault table from memory */
static int rom_pages(xr_machine *m, uint32_t p, uint32_t q, uint32_t r)
{
	return (m->h->guest_page(m->h->user, page_addr(m, p)) & XG_PAGE_ROM) &&
	       (q == p || (m->h->guest_page(m->h->user, page_addr(m, q)) & XG_PAGE_ROM)) &&
	       (r == p || r == q || (m->h->guest_page(m->h->user, page_addr(m, r)) & XG_PAGE_ROM));
}

static xr_region *act(xr_machine *m)
{
	return m->active >= 0 ? &m->rg[m->active] : 0;
}

/* ------------------------------------------------------------------ epochs (plan 5.5 "Lifetime"; README) */

/* the thread holds no translated code from now on until it enters code again */
static void ep_offline(xr_thread *t)
{
	ST_REL(&t->epoch, (uint64_t)XR_EPOCH_OFFLINE);
}

/* a quiescent point: the thread holds no block now. Coming back from offline needs a full barrier (a retirer must see
 * the new epoch before this thread reads a block pointer); an online thread only moves its epoch forward */
static void ep_quiesce(xr_machine *m, xr_thread *t)
{
	uint64_t e = LD_ACQ(&m->epoch);
	if (LD_RLX(&t->epoch) == (uint64_t)XR_EPOCH_OFFLINE) {
		ST_RLX(&t->epoch, e);
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
	} else {
		ST_REL(&t->epoch, e);
	}
}

/* ------------------------------------------------------------------ the block map */

/* the host page of a block's first (k 0) or last (k 1) guest byte, or (k 2, XR_OPT_CTRACE) its callee's (one page) */
static uint32_t bpage(const xr_machine *m, const xr_block *b, uint32_t k)
{
	if (k == 2)
		return page_of(m, bcallee(b)->key & ~1u);
	return page_of(m, k ? b->gend - 1u : b->key & ~1u);
}
/* 2 when its guest bytes span two host pages */
static uint32_t bnpages(const xr_machine *m, const xr_block *b)
{
	return bpage(m, b, 1) != bpage(m, b, 0) ? 2u : 1u;
}
/* the code region holding it (a header is never outside the mapped regions) */
static uint32_t breg(const xr_machine *m, const xr_block *b)
{
	for (uint32_t i = 0; i < m->nreg; i++)
		if ((uint64_t)((uintptr_t)b - (uintptr_t)m->rg[i].base) < m->cache_size)
			return i;
	return 0;
}
/* where a block starts and ends in its region (offsets) */
static uint64_t bstart(const xr_machine *m, const xr_block *b)
{
	return (uint64_t)(bcode(b) - m->rg[breg(m, b)].base);
}
static uint64_t block_total(uint64_t c, uint32_t code_size, uint32_t hashw, uint32_t nfaults, uint32_t ncopy,
                            uint32_t nsites, uint32_t refs, uint32_t callee, uint64_t *hdr);
static uint64_t bend_of(const xr_machine *m, const xr_block *b)
{
	uint64_t hdr, c = bstart(m, b);
	return c + block_total(c, b->code_size, (b->flags & BF_HASHW) != 0, b->nfaults, bncopy(b), b->nsites, !norefs(m),
	                       (b->flags & BF_CALLEE) != 0, &hdr);
}

/* block ids (the key and page chains, 32 bits): region << 29 | header offset >> 3 (headers are 8-aligned, regions
 * below 4 GB, at most 8 of them); 0 = none (a header is never at offset 0: code comes before it) */
_Static_assert(XR_MAX_REGIONS <= 8, "block ids: 3 region bits");
static uint32_t bid(const xr_machine *m, const xr_block *b)
{
	if (!b)
		return 0u;
	uint32_t r = breg(m, b);
	return r << 29 | (uint32_t)(((const uint8_t *)b - m->rg[r].base) >> 3);
}
static xr_block *bptr(const xr_machine *m, uint32_t id)
{
	return id ? (xr_block *)(void *)(m->rg[id >> 29].base + ((uint64_t)(id & 0x1fffffffu) << 3)) : 0;
}

/* a block is on the chain of bucket hash(page[k]) through slot k (pnext[0], pnext[1], the callee's pnext: slot 2);
 * pages that hash to one bucket link it once, through the lowest of their slots */
static uint32_t pslot(const xr_machine *m, const xr_block *b, uint32_t bucket)
{
	if (hash(bpage(m, b, 0), m->hbits) == bucket)
		return 0u;
	if (!(b->flags & BF_CALLEE) || (bnpages(m, b) > 1 && hash(bpage(m, b, 1), m->hbits) == bucket))
		return 1u;
	return 2u;
}

static int linked(const xr_machine *m, const xr_block *b, uint32_t k)
{
	if (k == 2) {
		if (!(b->flags & BF_CALLEE))
			return 0;
		uint32_t h = hash(bpage(m, b, 2), m->hbits);
		return h != hash(bpage(m, b, 0), m->hbits) && !(bnpages(m, b) > 1 && h == hash(bpage(m, b, 1), m->hbits));
	}
	return k < bnpages(m, b) && (k == 0 || hash(bpage(m, b, 1), m->hbits) != hash(bpage(m, b, 0), m->hbits));
}

/* the page-chain link of slot k */
static uint32_t *pnx(xr_block *b, uint32_t k)
{
	return k < 2u ? &b->pnext[k] : &bcallee(b)->pnext;
}

/* under the lock */
static xr_block *lookup(xr_machine *m, uint32_t key)
{
	for (xr_block *b = bptr(m, m->buckets[hash(key, m->hbits)]); b; b = bptr(m, b->hnext))
		if (b->key == key)
			return b;
	return 0;
}

/* without the lock (XR_OPT_LOCKFREE): a dead block is skipped (its memory is intact: this thread holds its epoch) */
static xr_block *lookup_lf(xr_machine *m, uint32_t key)
{
	for (xr_block *b = bptr(m, LD_ACQ(&m->buckets[hash(key, m->hbits)])); b; b = bptr(m, LD_ACQ(&b->hnext)))
		if (b->key == key && !(LD_ACQ(&b->flags) & BF_DEAD))
			return b;
	return 0;
}

static void insert(xr_machine *m, xr_block *b)
{
	uint32_t *hb = &m->buckets[hash(b->key, m->hbits)];
	b->hnext = *hb;
	ST_REL(hb, bid(m, b));		/* publish: the block is complete */
	for (uint32_t k = 0; k < 3; k++)
		if (linked(m, b, k)) {
			uint32_t *pb = &m->pbuckets[hash(bpage(m, b, k), m->hbits)];
			*pnx(b, k) = *pb;
			*pb = bid(m, b);
		}
	m->st.live_blocks++;
}

static int linkable(const xr_block *b)
{
	return !(b->flags & (BF_DEAD | BF_SELFCHECK | BF_ONESHOT));
}

/* ---- links (P3b) ---- */

/* the region base a block's refs are relative to */
static const uint8_t *rbase(const xr_machine *m, const xr_block *b) { return m->rg[breg(m, b)].base; }

static void ref_add(const xr_machine *m, xr_ref *r, xr_block *src, xr_block *dst)
{
	const uint8_t *B = rbase(m, src);	/* = dst's region: links never leave a region */
	r->src = roff(B, src);
	r->dst = roff(B, dst);
	r->prev = 0;
	r->next = dst->in;
	if (dst->in)
		((xr_ref *)rptr(B, dst->in))->prev = roff(B, r);
	dst->in = roff(B, r);
}

/* r: a ref of a block of region base B */
static void ref_del(const uint8_t *B, xr_ref *r)
{
	if (!r->dst)
		return;
	if (r->prev)
		((xr_ref *)rptr(B, r->prev))->next = r->next;
	else
		((xr_block *)rptr(B, r->dst))->in = r->next;
	if (r->next)
		((xr_ref *)rptr(B, r->next))->prev = r->prev;
	r->dst = 0;
	r->next = r->prev = 0;
}

/* site k of src back to unlinked (the stub / an empty cache) */
static void site_reset(xr_machine *m, xr_block *src, uint32_t k)
{
	xb_exit_site si;
	site_get(src, k, &si);
	m->be->patch_link(bcode(src), &si, 0, 0, m->rg[breg(m, src)].rstub);
	m->st.unlinks++;
}

/* where site k of b points now (a block's code), 0 = unlinked */
static const uint8_t *site_now(const xr_machine *m, const xr_block *b, uint32_t k)
{
	xb_exit_site si;
	site_get(b, k, &si);
	return m->be->site_target(bcode(b), &si);
}

/* the jump table of block b's region (XR_OPT_IC) */
static uint64_t *jtab_of(xr_machine *m, const xr_block *b)
{
	return (uint64_t *)(void *)m->rg[breg(m, b)].base;
}

/* the jump-table entry of block b (XR_OPT_IC; under the lock) */
static void jtab_fill(xr_machine *m, xr_block *b)
{
	if (!(m->opts & XR_OPT_IC) || !linkable(b))
		return;
	uint64_t *jt = jtab_of(m, b);
	uint64_t w = (uint64_t)b->key | (uint64_t)((uintptr_t)bcode(b) - (uintptr_t)jt) << 32;
	uint64_t *e = &jt[hash(b->key, XR_JTAB_BITS)];
	if (LD_RLX(e) != w) {
		ST_REL(e, w);
		m->st.jtab_fills++;
	}
}

static uint64_t jtab_empty(void)
{
	return (uint64_t)XR_JTAB_EMPTY_KEY | (uint64_t)XR_JTAB_BYTES << 32;
}

/* XR_OPT_LAZYLINKS: undo every link into the dropped blocks of m->pend: one scan of their regions' sites (a link names
 * its target only in the code: the branch's offset, the inline cache's slot), instead of a list of refs per block. Called
 * before the lock is given back by everything that drops (README "Speed round 2") */
static void flush_unlinks(xr_machine *m)
{
	if (!m->npend)
		return;
	uint32_t regs = 0;
	const uint32_t mask = (1u << PEND_SET_BITS) - 1u;
	for (uint32_t i = 0; i <= mask; i++)
		m->pend_set[i] = 0;
	for (uint32_t i = 0; i < m->npend; i++) {
		regs |= 1u << breg(m, m->pend[i]);
		const uint8_t *c = bcode(m->pend[i]);
		uint32_t h = (uint32_t)(((uintptr_t)c >> 3) * 0x9e3779b1u) & mask;
		while (m->pend_set[h] && m->pend_set[h] != c)
			h = (h + 1) & mask;
		m->pend_set[h] = c;
	}
	for (uint32_t ri = 0; ri < m->nreg; ri++) {
		if (!(regs & (1u << ri)))
			continue;
		xr_region *r = &m->rg[ri];
		for (xr_block *b = r->first; b; b = rptr(r->base, b->anext)) {
			if (b->flags & BF_DEAD)
				continue;	/* a dead block's own sites were reset when it was dropped */
			m->st.unlink_sites_visited += b->nsites;
			for (uint32_t k = 0; k < b->nsites; k++) {
				const uint8_t *t = site_now(m, b, k);
				if (!t)
					continue;
				uint32_t h = (uint32_t)(((uintptr_t)t >> 3) * 0x9e3779b1u) & mask;
				while (m->pend_set[h] && m->pend_set[h] != t)
					h = (h + 1) & mask;
				if (m->pend_set[h] == t)
					site_reset(m, b, k);
			}
		}
	}
	m->npend = 0;
	m->st.unlink_scans++;
}

/* every pointer at b and out of b goes back to the dispatcher (under the lock) */
static void unlink_block(xr_machine *m, xr_block *b)
{
	if (norefs(m)) {
		/* its own sites now; the links into it by the scan (flush_unlinks), before the lock is given back */
		m->st.unlink_sites_visited += b->nsites;
		for (uint32_t k = 0; k < b->nsites; k++)
			if (site_now(m, b, k))
				site_reset(m, b, k);
		if (m->opts & (XR_OPT_CHAIN | XR_OPT_IC)) {
			if (m->npend >= MAX_PEND)
				flush_unlinks(m);
			m->pend[m->npend++] = b;
		}
	} else {
	const uint8_t *B = rbase(m, b);
	for (xr_ref *r = rptr(B, b->in), *n; r; r = n) {
		n = rptr(B, r->next);
		xr_block *src = rptr(B, r->src);
		m->st.unlink_sites_visited++;
		site_reset(m, src, (uint32_t)(r - brefs(src)));
		r->dst = 0;
		r->next = r->prev = 0;
	}
	b->in = 0;
	m->st.unlink_sites_visited += b->nsites;
	for (uint32_t k = 0; k < b->nsites; k++)
		if (brefs(b)[k].dst) {
			ref_del(B, &brefs(b)[k]);
			site_reset(m, b, k);
		}
	}
	if (m->opts & XR_OPT_IC) {
		uint64_t *jt = jtab_of(m, b);
		uint64_t *e = &jt[hash(b->key, XR_JTAB_BITS)];
		uint64_t w = LD_RLX(e);
		if ((uint32_t)w == b->key && (uintptr_t)jt + (w >> 32) == (uintptr_t)bcode(b))
			ST_REL(e, jtab_empty());
	}
}

/* unlink a live block; its memory stays until its region is reused (plain configuration: the next flush, and while a
 * thread's cur_block is it) */
static void drop(xr_machine *m, xr_block *b)
{
	if (b->flags & BF_DEAD)
		return;
	ST_REL(&b->flags, (uint8_t)(b->flags | BF_DEAD));	/* first: a lock-free reader that still finds it skips it */
	uint32_t id = bid(m, b);
	for (uint32_t *pp = &m->buckets[hash(b->key, m->hbits)]; *pp; pp = &bptr(m, *pp)->hnext)
		if (*pp == id) {
			ST_REL(pp, b->hnext);
			break;
		}
	for (uint32_t k = 0; k < 3; k++) {
		if (!linked(m, b, k))
			continue;
		uint32_t h = hash(bpage(m, b, k), m->hbits);
		for (uint32_t *pp = &m->pbuckets[h]; *pp; pp = pnx(bptr(m, *pp), pslot(m, bptr(m, *pp), h)))
			if (*pp == id) {
				*pp = *pnx(b, k);
				break;
			}
	}
	if (norefs(m) || b->nsites || b->in)
		unlink_block(m, b);
	m->st.live_blocks--;
	m->st.drops++;
}

/* the first live block from page p overlapping guest [lo, hi) (hi = 0: up to 4 GB), or 0 */
static xr_block *page_block(xr_machine *m, uint32_t p, uint32_t lo, uint64_t hi)
{
	uint32_t h = hash(p, m->hbits);
	for (xr_block *b = bptr(m, m->pbuckets[h]); b; b = bptr(m, *pnx(b, pslot(m, b, h)))) {
		if ((bpage(m, b, 0) == p || (bnpages(m, b) > 1 && bpage(m, b, 1) == p)) && b->gend > lo &&
		    (uint64_t)(b->key & ~1u) < hi)
			return b;
		const xr_callee *ce = bcallee(b);	/* XR_OPT_CTRACE: the callee's range counts as the block's too */
		if (ce && bpage(m, b, 2) == p && (ce->key & ~1u) + ce->len > lo && (uint64_t)(ce->key & ~1u) < hi)
			return b;
	}
	return 0;
}

static void drop_page(xr_machine *m, uint32_t p)
{
	for (xr_block *b; (b = page_block(m, p, 0, 1ull << 32)) != 0;)
		drop(m, b);
}

/* a write fault on watched page p that the guest may write: drop, give the protection back, count a flip */
static int release_page(xr_machine *m, uint32_t p)
{
	drop_page(m, p);
	int r = restore_page(m, p);
	m->pstate[p] = XR_PG_PLAIN;
	if (m->pflips[p] < 255u)
		m->pflips[p]++;
	if (m->volatile_after && m->pflips[p] >= m->volatile_after) {
		m->pstate[p] = XR_PG_VOLATILE;
		m->st.volatile_pages++;
	}
	return r;
}

/* reset_maps: watched pages [p, p + n) back to plain with the guest's protection */
static void restore_run(xr_machine *m, uint32_t p, uint32_t n)
{
	if (!n)
		return;
	m->fl_calls++;
	m->fl_npages += n;
	if (m->h->protect(m->h->user, page_addr(m, p), n << m->shift, 1) != 0) {
		for (uint32_t q = p; q < p + n; q++)
			if (restore_page(m, q) != 0)
				m->ptouch[q >> 6] |= 1ull << (q & 63u);	/* stays watched */
			else {
				m->pstate[q] = XR_PG_PLAIN;
				m->pflips[q] = 0;
			}
		return;
	}
	for (uint32_t q = p; q < p + n; q++) {
		m->pstate[q] = XR_PG_PLAIN;
		m->pflips[q] = 0;
	}
}

/* every bucket empty, every page back to plain (the blocks themselves are the caller's business).
 * dead: every hashed block is already marked dead (retire_active marked its region's list, which holds every block
 * the hash can reach), so the chains are not walked: walking them visited every block again in hash order, scattered
 * over the whole code cache (2026-12-02: the Pixel's 168 ms flush with ~300k blocks) */
static void reset_maps(xr_machine *m, int dead)
{
	uint64_t t0 = ticks(m);
	for (uint32_t i = 0; i < (1u << m->hbits); i++) {
		if (!dead)
			for (xr_block *b = bptr(m, m->buckets[i]); b; b = bptr(m, b->hnext))
				ST_REL(&b->flags, (uint8_t)(b->flags | BF_DEAD));
		ST_REL(&m->buckets[i], 0u);
		m->pbuckets[i] = 0;
	}
	/* every page back to plain; watched runs get the guest's protection back in one call each
	 * [inferred: a flush also ends volatility, plan 5.7 point 5 "goes back to normal when it stops being written"].
	 * Only touched pages (ptouch: what watch() ever moved out of plain since the last reset): this loop read all 1M page
	 * states per flush before (review 2026-12-02). A run whose protection cannot be given back is retried page by page;
	 * a page that still fails stays watched (and touched): its next write fault releases it again */
	uint64_t t1 = ticks(m);
	m->fl_blocks += t1 - t0;
	uint32_t run = 0, nrun = 0;
	for (uint32_t w = 0; w < m->npages / 64u; w++) {
		uint64_t bits = m->ptouch[w];
		if (!bits)
			continue;
		m->ptouch[w] = 0;
		while (bits) {
			uint32_t p = w * 64u + (uint32_t)__builtin_ctzll(bits);
			bits &= bits - 1u;
			if (m->pstate[p] == XR_PG_WATCHED) {
				if (nrun && run + nrun == p) {
					nrun++;
					continue;
				}
				restore_run(m, run, nrun);
				run = p;
				nrun = 1;
				continue;
			}
			m->pstate[p] = XR_PG_PLAIN;
			m->pflips[p] = 0;
		}
	}
	restore_run(m, run, nrun);
	m->fl_pages += ticks(m) - t1;
	m->st.live_blocks = 0;
}

/* the plain configuration's flush: everything dropped, the one region restarts at 0 (pinned blocks stepped over) */
static void flush_all(xr_machine *m)
{
	reset_maps(m, 0);
	xr_region *r = &m->rg[0];
	r->cursor = r->start;
	r->first = r->last = 0;
	zero(r->gidx, (uint64_t)m->ngran * 4u);
	m->st.cache_used = 0;
	m->st.flushes++;
}

/* ------------------------------------------------------------------ code regions (XR_OPT_EPOCH) */

static void region_reset(xr_machine *m, uint32_t i)
{
	xr_region *r = &m->rg[i];
	r->cursor = r->start;
	r->first = r->last = 0;
	zero(r->gidx, (uint64_t)m->ngran * 4u);
	if (m->opts & XR_OPT_POISON) {	/* udf #0 everywhere: a thread still running here would trap at once */
		volatile uint32_t *w = (volatile uint32_t *)(void *)(r->base + r->start);
		for (uint64_t k = 0; k < (m->cache_size - r->start) / 4u; k++)
			w[k] = 0;
		m->be->flush_icache(r->base + r->start, m->cache_size - r->start);
	}
	if (m->opts & XR_OPT_IC) {
		uint64_t *jt = (uint64_t *)(void *)r->base;
		for (uint32_t k = 0; k < (1u << XR_JTAB_BITS); k++)
			ST_REL(&jt[k], jtab_empty());
	}
	r->state = RG_ACTIVE;
}

/* map region i (lock held); 0 = no memory */
static int region_map(xr_machine *m, uint32_t i)
{
	xr_region *r = &m->rg[i];
	uint8_t *base = m->h->map_code(m->h->user, m->cache_size);
	if (!base)
		return 0;
	r->base = base;
	r->start = 0;
	r->rstub = 0;
	if (m->opts & XR_OPT_IC) {
		uint32_t n = m->be->emit_landing(base + XR_JTAB_BYTES, LANDING_BYTES);
		if (!n)
			return 0;
		r->start = align_up(XR_JTAB_BYTES + LANDING_BYTES, 16);
	}
	if ((m->eopts & XB_OPT_COMPACT) && (m->eopts & XB_OPT_CHAIN) && m->be->emit_region_stubs) {
		/* the inline exits' link trampoline, before the first block (never poisoned, never reused for blocks) */
		uint32_t n = m->be->emit_region_stubs(base + r->start, RSTUB_BYTES);
		if (!n)
			return 0;
		r->rstub = base + r->start;
		r->start = align_up(r->start + n, 16);
	}
	r->cursor = r->start;
	r->state = RG_FREE;
	m->st.region_maps++;
	return 1;
}

/* every block of the active region dropped; the region is reused once every thread has announced an epoch >= its
 * retire epoch (lock held).
 * Links are left as they are (2026-12-02): undoing them (one code patch + I-cache maintenance per linked site, ~590k on
 * the Pixel's 808 with a 128 MB cache) held the lock for ~400 ms at every cache full. A thread still in the region is
 * asked to leave instead (XR_STOP_LEAVE in its stop word): every backward exit, indirect exit and exec return checks
 * the stop word, and a chain without such an exit is finite, so it reaches the dispatcher soon; the dispatcher clears
 * the bit and never links into a retired region (site generations). The links and refs stay inside the dead region,
 * which nothing reads again before region_reset. */
static void retire_active(xr_machine *m)
{
	xr_region *r = act(m);
	if (!r)
		return;
	uint64_t t0 = ticks(m);
	for (xr_block *b = r->first; b; b = rptr(r->base, b->anext))
		if (!(b->flags & BF_DEAD))
			ST_REL(&b->flags, (uint8_t)(b->flags | BF_DEAD));
	m->fl_blocks += ticks(m) - t0;
	m->npend = 0;	/* pending drops of the region's blocks: nothing to unlink, the region is dead */
	reset_maps(m, 1);	/* the loop above marked every hashed block */
	if (m->opts & XR_OPT_IC) {
		uint64_t *jt = (uint64_t *)(void *)r->base;
		for (uint32_t k = 0; k < (1u << XR_JTAB_BITS); k++)
			ST_REL(&jt[k], jtab_empty());
	}
	r->state = RG_RETIRED;
	r->retire_epoch = __atomic_add_fetch(&m->epoch, 1u, __ATOMIC_SEQ_CST);
	ST_REL(&m->rgen, m->rgen + 1u);
	/* after the epoch moved (a thread that announces from now on re-checks it before it enters): every thread that may
	 * be in the region leaves at its next check */
	for (xr_thread *t = m->threads; t; t = t->next) {
		uint64_t e = LD_ACQ(&t->epoch);
		if (e != (uint64_t)XR_EPOCH_OFFLINE && e >= r->active_epoch && e < r->retire_epoch) {
			__atomic_fetch_or(&t->stop, XR_STOP_LEAVE, __ATOMIC_SEQ_CST);
			m->st.region_leaves++;
		}
	}
	m->active = -1;
	m->st.retires++;
	m->st.flushes++;
	m->st.cache_used = 0;
}

/* may a thread still run code of retired region r? A thread with epoch e entered code only in the region that was active
 * at e (the dispatcher re-checks the epoch before it enters, links, caches and jump tables never leave a region) and
 * stays there until its next quiescent point: r is held iff some thread has active_epoch <= e < retire_epoch */
static int region_held(xr_machine *m, const xr_region *r)
{
	for (xr_thread *t = m->threads; t; t = t->next) {
		uint64_t e = LD_ACQ(&t->epoch);
		if (e != (uint64_t)XR_EPOCH_OFFLINE && e >= r->active_epoch && e < r->retire_epoch)
			return 1;
	}
	return 0;
}

/* make a region active: a free one, a retired one no thread can still run, or a new one (lock held). self: the calling
 * thread when it is in the dispatcher (it holds no block: its epoch moves to the current one first). 0 = none */
static int region_pick(xr_machine *m, xr_thread *self)
{
	if (self)
		ST_REL(&self->epoch, LD_ACQ(&m->epoch));
	int32_t best = -1;
	for (uint32_t i = 0; i < m->nreg; i++) {
		xr_region *r = &m->rg[i];
		if (r->state == RG_FREE) {
			best = (int32_t)i;
			break;
		}
		if (r->state == RG_RETIRED && (best < 0 || r->retire_epoch < m->rg[best].retire_epoch) && !region_held(m, r))
			best = (int32_t)i;
	}
	if (best < 0 && m->nreg < m->maxreg && region_map(m, m->nreg)) {
		best = (int32_t)m->nreg;
		ST_REL(&m->nreg, m->nreg + 1u);
	}
	if (best < 0) {
		m->st.cache_held++;
		return 0;
	}
	xr_region *r = &m->rg[best];
	if (r->state == RG_RETIRED) {
		m->st.region_reuses++;
		for (xr_thread *t = m->threads; t; t = t->next) {	/* inspection pointers into it go */
			const uint8_t *cb = t->cur_block;
			if (cb >= r->base && cb < r->base + m->cache_size)
				t->cur_block = 0;
		}
	}
	region_reset(m, (uint32_t)best);
	r->active_epoch = LD_ACQ(&m->epoch);
	m->active = best;
	return 1;
}

/* the block whose code holds host address a (any mapped region; lock held), or 0 */
static xr_block *find_block(xr_machine *m, uint64_t a)
{
	for (uint32_t i = 0; i < m->nreg; i++) {
		xr_region *r = &m->rg[i];
		uint64_t base = (uint64_t)(uintptr_t)r->base;
		if (a < base || a - base >= m->cache_size)
			continue;
		uint64_t off = a - base;
		if (off < r->start || off >= r->cursor)
			return 0;
		uint32_t v = r->gidx[off >> GRAN_SHIFT];
		for (xr_block *b = v ? (xr_block *)(void *)(r->base + v - 1u) : 0; b; b = rptr(r->base, b->anext)) {
			uint64_t c = (uint64_t)(uintptr_t)bcode(b);
			if (a >= c && a - c < b->code_size)
				return b;
			if (bstart(m, b) > off)
				return 0;
		}
		return 0;
	}
	return 0;
}

/* ------------------------------------------------------------------ code cache allocation (plain configuration) */

/* the free extent [*start, return) at the cursor: steps over the block of every registered thread */
static uint64_t extent(xr_machine *m, uint64_t *start)
{
	xr_region *r = act(m);
	uint64_t c = align_up(r->cursor, BALIGN);
	if (epoch_mode(m)) {
		*start = c < m->cache_size ? c : m->cache_size;
		return m->cache_size;
	}
	for (int moved = 1; moved;) {
		moved = 0;
		for (xr_thread *t = m->threads; t; t = t->next) {
			const xr_block *b = t->cur_block;
			if (b && c >= bstart(m, b) && c < bend_of(m, b)) {
				c = align_up(bend_of(m, b), BALIGN);
				m->st.pinned_skips++;
				moved = 1;
			}
		}
	}
	uint64_t lim = m->cache_size;
	for (xr_thread *t = m->threads; t; t = t->next) {
		const xr_block *b = t->cur_block;
		if (b && bstart(m, b) >= c && bstart(m, b) < lim)
			lim = bstart(m, b);
	}
	*start = c < m->cache_size ? c : m->cache_size;
	return lim > *start ? lim : *start;
}

/* the block ahead of the extent ending at lim (a pinned one), its end */
static uint64_t pinned_end_at(xr_machine *m, uint64_t lim)
{
	for (xr_thread *t = m->threads; t; t = t->next) {
		const xr_block *b = t->cur_block;
		if (b && bstart(m, b) == lim)
			return bend_of(m, b);
	}
	return m->cache_size;
}

/* ------------------------------------------------------------------ translation */

typedef struct tres {
	xr_block *b;
	xr_exit x;		/* when b == 0 */
} tres;

static tres fault_result(uint32_t exc, uint32_t addr)
{
	tres r = { 0, { XR_FAULT, exc, addr, 0 } };
	return r;
}

static tres error_result(uint32_t kind, uint32_t reason)
{
	tres r = { 0, { kind, 0, 0, reason } };
	return r;
}

/* watch page p for a new block (plan 5.7 point 2) */
static void watch(xr_machine *m, uint32_t p)
{
	if (m->pstate[p] != XR_PG_PLAIN)
		return;
	m->ptouch[p >> 6] |= 1ull << (p & 63u);	/* every way out of plain starts here */
	if (page_writable(m, p)) {
		if (m->h->protect(m->h->user, page_addr(m, p), page_size(m), 0) != 0) {
			/* review 2026-12-02: the page could not be made read-only, so a write would not fault. It was marked
			 * watched anyway and stale code could run. Now it is volatile: never watched, its blocks check their
			 * bytes on every entry. Whatever view the failed call changed gets write access back (best effort) */
			m->st.protect_failures++;
			m->h->protect(m->h->user, page_addr(m, p), page_size(m), 1);
			m->pstate[p] = XR_PG_VOLATILE;
			m->st.volatile_pages++;
			return;
		}
		m->pstate[p] = XR_PG_WATCHED;
	} else {
		m->pstate[p] = XR_PG_CODE_RO;
	}
}

/* read up to n guest bytes from pc into the snapshot */
static void snapshot(xr_machine *m, uint32_t pc, uint32_t n)
{
	const volatile uint8_t *g = guest(pc);
	for (uint32_t i = 0; i < n; i++)
		m->snap[i] = g[i];
}

static int same_bytes(const uint8_t *a, uint32_t pc, uint32_t n)
{
	const volatile uint8_t *g = guest(pc);
	for (uint32_t i = 0; i < n; i++)
		if (a[i] != g[i])
			return 0;
	return 1;
}

/* the bytes [c, c + total) a block takes in its region with its header at *hdr (code, header, guest-byte hash word
 * (hashw: BF_HASHW), fault table, guest-byte copy, link sites, link refs: refs = 0 with XR_OPT_LAZYLINKS) */
static uint64_t block_total(uint64_t c, uint32_t code_size, uint32_t hashw, uint32_t nfaults, uint32_t ncopy,
                            uint32_t nsites, uint32_t refs, uint32_t callee, uint64_t *hdr)
{
	*hdr = align_up(c + code_size, BALIGN);
	uint64_t o_copy = *hdr + sizeof(xr_block) + (callee ? sizeof(xr_callee) : 0u) + (hashw ? 4u : 0u) +
	                  (uint64_t)nfaults * sizeof(xr_fault8);
	uint64_t o_refs = align_up(o_copy + ncopy, 8) + (uint64_t)nsites * sizeof(xr_site8);
	return align_up(o_refs + (refs ? (uint64_t)nsites * sizeof(xr_ref) : 0u), BALIGN) - c;
}

/* what emitting a block again needs (speed round 2, XR_OPT_LAZY; kept by every block): its instructions' bytes, the
 * literal window, the guest-byte hash; XR_OPT_CTRACE: the inlined callee (ckey = pc | Thumb, clen 0 = none) */
typedef struct bmeta {
	uint32_t ilen, litlen, hash;
	uint32_t ckey, clen;
} bmeta;

/* the guest-byte hash of a block: [pc, pc + n), and the callee's bytes when it has one */
static uint32_t ghash2(const uint8_t *main, uint32_t n, const uint8_t *callee, uint32_t clen)
{
	uint32_t h = ghash(main, n);
	return clen ? h ^ (ghash(callee, clen) * 0x9e3779b1u + 0x7f4a7c15u) : h;
}

/* do a self-checking block's copies still equal memory (both ranges)? */
static int bytes_same(const xr_block *b)
{
	uint32_t n = b->gend - (b->key & ~1u);
	const xr_callee *ce = bcallee(b);
	return same_bytes(bcopy(b), b->key & ~1u, n) && (!ce || same_bytes(bcopy(b) + n, ce->key & ~1u, ce->len));
}

/* the header and tables of a block whose code is already at rg->base + c: faults and sites copied in, refs zeroed, the
 * guest bytes copied when copy != 0 (cflag: BF_SELFCHECK, a self-checking block, or BF_COPY, XR_OPT_LAZY's copy); the
 * region's cursor and block finder take it in */
static xr_block *commit(xr_machine *m, xr_region *rg, uint64_t c, uint64_t hdr, uint64_t total, uint32_t key,
                        uint32_t gend, uint32_t code_size, const xb_fault_entry *faults, uint32_t nfaults,
                        const xb_exit_site *sites, uint32_t nsites, const uint8_t *copy, uint32_t ncopy, uint32_t cflag,
                        const bmeta *bm)
{
	uint8_t *base = rg->base;
	xr_block *b = (xr_block *)(void *)(base + hdr);
	zero(b, sizeof *b);
	b->key = key;
	b->gend = gend;
	b->eopts = (uint16_t)m->eopts;
	b->code_size = (uint16_t)code_size;	/* meta_fits() said it fits; bcode() finds the code from it */
	b->nfaults = (uint16_t)nfaults;
	b->nsites = (uint16_t)nsites;
	b->ilen2 = (uint8_t)(bm->ilen / 2u);
	b->litlen = (uint16_t)bm->litlen;
	if (bm->clen) {		/* XR_OPT_CTRACE: the callee record first (block_total's callee) */
		b->flags |= (uint8_t)BF_CALLEE;
		xr_callee ce = { bm->ckey, bm->clen, 0 };
		*bcallee(b) = ce;
	}
	if (norefs(m)) {
		b->in = bm->hash;
	} else if (hashw(m)) {	/* refs kept: the hash gets its own word (block_total's hashw) */
		b->flags |= (uint8_t)BF_HASHW;
		*(uint32_t *)(uintptr_t)bextra(b) = bm->hash;
	}
	if (copy)
		b->flags |= (uint8_t)cflag;	/* a copy's length is derived (bncopy): the whole guest range */
	/* the derived parts (bfaults .. brefs) are where block_total counted them (the flags above say where) */
	for (uint32_t k = 0; k < nfaults; k++) {	/* meta_fits() said they fit */
		xr_fault8 f = { 0, 0, 0, 0, 0, 0 };
		fault8_of(&faults[k], key, bm->ckey, bm->clen, &f);
		bfaults(b)[k] = f;
	}
	if (copy)
		copy_bytes(bcopy(b), copy, ncopy);
	for (uint32_t k = 0; k < nsites; k++) {
		xr_site8 si = { (uint16_t)(sites[k].host_off | sites[k].kind), (uint16_t)sites[k].stub_off, sites[k].key };
		bsites(b)[k] = si;
	}
	if (!norefs(m))
		zero(brefs(b), (uint64_t)nsites * sizeof(xr_ref));
	rg->cursor = c + total;
	for (uint64_t g = c >> GRAN_SHIFT; g <= (c + total - 1u) >> GRAN_SHIFT && g < m->ngran; g++)
		if (!rg->gidx[g])
			rg->gidx[g] = (uint32_t)(hdr + 1u);
	if (rg->last)
		rg->last->anext = roff(base, b);
	else
		rg->first = b;
	rg->last = b;
	return b;
}

/* the cache is full (epoch configuration): retire the active region, pick another; 0 = every region held */
static uint64_t ticks(xr_machine *m) { return m->h->counter ? m->h->counter(m->h->user) : 0; }
static void max_of(uint64_t *mx, uint64_t t0, xr_machine *m)
{
	uint64_t d = ticks(m) - t0;
	if (m->h->counter && d > *mx)
		*mx = d;
}

static int make_room(xr_machine *m, xr_thread *self)
{
	uint64_t t0 = ticks(m);
	m->fl_blocks = m->fl_pages = m->fl_pick = 0;
	m->fl_calls = m->fl_npages = 0;
	m->st.cache_full++;
	retire_active(m);
	uint64_t t1 = ticks(m);
	int r = region_pick(m, self);
	uint64_t t2 = ticks(m);
	m->fl_pick = t2 - t1;
	if (m->h->counter && t2 - t0 > m->st.flush_max_ticks) {	/* the longest flush, and where its time went */
		m->st.flush_max_ticks = t2 - t0;
		m->st.flush_max_blocks_ticks = m->fl_blocks;
		m->st.flush_max_pages_ticks = m->fl_pages;
		m->st.flush_max_pick_ticks = m->fl_pick;
		m->st.flush_max_protect_calls = m->fl_calls;
		m->st.flush_max_protect_pages = m->fl_npages;
	}
	return r;
}

static tres translate_block(xr_machine *m, uint32_t key, int oneshot, xr_thread *self);

/* XR_OPT_CTRACE, the lifter's fetch (xi.h xi_fetch): FX_LIVE: a callee on a readable page that is not volatile, inside
 * the module being translated when it has a unit (id_size), at most CALLEE_MAX bytes up to the end of its guest page,
 * read into snap2; FX_GIVEN (emitting a block again): exactly the callee it had, from fx_src; FX_NONE: no callee */
static int fetch_callee(void *u, uint32_t addr, uint32_t thumb, const uint8_t **code, uint32_t *avail)
{
	xr_machine *m = u;
	if (m->fx_mode == FX_GIVEN) {
		if (!m->fx_len || addr != (m->fx_key & ~1u) || thumb != (m->fx_key & 1u))
			return 0;
		*code = m->fx_src;
		*avail = m->fx_len;
		return 1;
	}
	if (m->fx_mode != FX_LIVE || (addr & (thumb ? 1u : 3u)) || !(m->h->guest_page(m->h->user, addr) & XG_PAGE_READ))
		return 0;
	if (m->id_size && addr - m->id_base >= m->id_size)
		return 0;
	if (m->pstate[page_of(m, addr)] == XR_PG_VOLATILE)
		return 0;	/* code that keeps changing: its own blocks self-check (plan 5.7) */
	uint32_t n = GUEST_PAGE - (addr & (GUEST_PAGE - 1u));	/* one guest page: inside one host page too */
	if (n > CALLEE_MAX)
		n = CALLEE_MAX;
	if (m->id_size && n > m->id_base + m->id_size - addr)
		n = m->id_base + m->id_size - addr;
	const volatile uint8_t *g = guest(addr);
	for (uint32_t i = 0; i < n; i++)
		m->snap2[i] = g[i];
	*code = m->snap2;
	*avail = n;
	return 1;
}
/* a block the back end refused (any xb_status but XB_FULL in a partial window): the limits of the next, smaller lift.
 * First without traces and inlined callees (XI_LIFT_TRACE, XI_LIFT_CALLS: one straight range), then half the
 * instructions, down to one. 0 = nothing smaller: a one-instruction block's refusal is the error. A shrunk block is an
 * ordinary block of fewer instructions: its eopts lose XB_OPT_TRACE/CTRACE, and a fault-table rebuild (lift from its
 * ilen2 bytes) ends it where it ended (the lifter runs out of bytes after its last instruction) */
static int shrink_lift(const xi_block *ib, uint32_t *maxi, uint32_t *lopts)
{
	if (*lopts & (XI_LIFT_TRACE | XI_LIFT_CALLS)) {
		*lopts &= ~(uint32_t)(XI_LIFT_TRACE | XI_LIFT_CALLS);
		return 1;
	}
	uint32_t n = ib->ninsns < *maxi ? ib->ninsns : *maxi;
	if (n <= 1u)
		return 0;
	*maxi = n / 2u;
	return 1;
}

/* one translation, timed (level-0 counters: translate_ticks, translate_max_ticks) */
static tres translate(xr_machine *m, uint32_t key, int oneshot, xr_thread *self)
{
	uint64_t t0 = m->h->counter ? m->h->counter(m->h->user) : 0;
	tres r = translate_block(m, key, oneshot, self);
	if (m->h->counter) {
		uint64_t d = m->h->counter(m->h->user) - t0;
		m->st.translate_ticks += d;
		if (d > m->st.translate_max_ticks)
			m->st.translate_max_ticks = d;
	}
	return r;
}

static tres translate_block(xr_machine *m, uint32_t key, int oneshot, xr_thread *self)
{
	uint32_t pc = key & ~1u, thumb = key & 1u;
	if (pc & (thumb ? 1u : 3u))
		return fault_result(XG_EXC_ALIGN, pc);	/* [inferred] README: a misaligned ARM pc */
	uint32_t want = (oneshot ? 1u : m->max_insns) * 4u;
	if (!(m->h->guest_page(m->h->user, pc) & XG_PAGE_READ))
		return fault_result(XG_EXC_PREFETCH, pc);
	uint32_t avail = GUEST_PAGE - (pc & (GUEST_PAGE - 1u));
	if (avail < want && pc + avail != 0 && (m->h->guest_page(m->h->user, pc + avail) & XG_PAGE_READ))
		avail += GUEST_PAGE;
	if (avail > want)
		avail = want;
	if (!act(m) && !region_pick(m, self))		/* an earlier full cache found every region held */
		return error_result(XR_ERROR, XR_E_CACHE_HELD);
	int flushed = 0;	/* at most one flush per translation */
	/* a block the back end refuses (bug 2026-12-02): lifted again smaller (shrink_lift), down to one instruction */
	uint32_t maxi = oneshot ? 1u : m->max_insns, lopts = XB_LIFT_OPTIONS(m->eopts);
	for (uint32_t round = 0; round < 4; round++) {
relift:
		snapshot(m, pc, avail);
		xi_block ib;
		xi_init(&ib, pc, (int)thumb, m->ops, (uint16_t)MAX_OPS, m->insns, (uint16_t)MAX_INSNS);
		xi_lift_limits lim = { (uint16_t)maxi, lopts, fetch_callee, m };
		m->fx_mode = oneshot ? FX_NONE : FX_LIVE;	/* a one-shot block runs one instruction: no callee */
		xi_status ls = xi_lift_block(m->snap, avail, pc, (int)thumb, &lim, &ib);
		m->fx_mode = FX_LIVE;
		if (ls == XI_UNSUPPORTED)
			return error_result(XR_UNSUPPORTED, ls);
		if (ls == XI_NEED_MORE)		/* the first instruction runs into an unreadable page [inferred] README */
			return fault_result(XG_EXC_PREFETCH, pc + avail);
		if (ls != XI_OK)
			return error_result(XR_ERROR, XR_E_LIFT | (uint32_t)ls << 8);
		const xi_insninfo *last = &ib.insns[ib.ninsns - 1u];
		uint32_t gend = ib.main_end ? ib.main_end : last->addr + last->size;	/* the main range's end */
		uint32_t nbytes = gend - pc;
		uint32_t p0 = page_of(m, pc), p1 = page_of(m, gend - 1u);
		/* XR_OPT_CTRACE: the inlined callee's range (one guest page, in snap2) */
		uint32_t clen = ib.alt_end ? ib.alt_end - ib.alt_addr : 0u;
		uint32_t ckey = clen ? ib.alt_addr | (ib.alt_thumb ? 1u : 0u) : 0u, cp = clen ? page_of(m, ib.alt_addr) : p0;
		/* protect first, then check that the bytes we lifted are still there (another thread may have written
		 * between the snapshot and the protection) */
		int selfcheck = 0;
		if (!oneshot) {
			watch(m, p0);
			if (p1 != p0)
				watch(m, p1);
			if (cp != p0 && cp != p1)
				watch(m, cp);
			selfcheck = m->pstate[p0] == XR_PG_VOLATILE || m->pstate[p1] == XR_PG_VOLATILE ||
			            m->pstate[cp] == XR_PG_VOLATILE;
		}
		if (!same_bytes(m->snap, pc, nbytes) || (clen && !same_bytes(m->snap2, ckey & ~1u, clen)))
			continue;
		/* XR_OPT_LITERAL: literal loads from the snapshot fold to constants when every page from the block's first to
		 * its last is code-ro (the guest cannot write it; the kernel's writes come with an invalidation). The block then
		 * covers the literals it folded (guest end, unit bytes, invalidation) */
		uint32_t lit_hi = 0;
		int code_ro = m->pstate[p0] == XR_PG_CODE_RO && m->pstate[p1] == XR_PG_CODE_RO;
		int code_ro_all = code_ro && m->pstate[cp] == XR_PG_CODE_RO;	/* the callee's page too */
		/* only when the callee's page is code-ro too: else the block keeps a copy of its guest bytes (BF_COPY,
		 * BF_SELFCHECK), and a copied block folds no literal (its guest end would not be its instructions' end) */
		if ((m->opts & XR_OPT_LITERAL) && !oneshot && code_ro_all && !m->xreloc) {
			uint64_t pend = ((uint64_t)p1 + 1u) << m->shift;
			lit_hi = (uint64_t)pc + avail < pend ? pc + avail : (uint32_t)pend;
		}
		/* XR_OPT_LAZY: a block from pages the guest may write (watched, volatile, a one-shot) keeps its bytes, so its
		 * fault table can always be rebuilt from what it was made from; code-ro blocks rebuild from memory, checked
		 * against the hash (only an invalidation changes them) */
		uint32_t cflag = selfcheck ? (uint32_t)BF_SELFCHECK : (lazy(m) && (oneshot || !code_ro_all)) ? (uint32_t)BF_COPY : 0u;
		const uint8_t *gbytes = m->snap;	/* a copy holds both ranges one after the other */
		if (clen && cflag) {
			copy_bytes(m->gbuf, m->snap, nbytes);
			copy_bytes(m->gbuf + nbytes, m->snap2, clen);
			gbytes = m->gbuf;
		}
		/* emit into the cache: an extent at the cursor, a flush when it is full */
		for (;;) {
			xr_region *rg = act(m);
			uint64_t c, lim = extent(m, &c);
			uint64_t room = lim - c;
			xb_out out;
			zero(&out, sizeof out);		/* no memset: the translator links no libc */
			out.code = rg->base + c;
			out.code_size = (uint32_t)(room < EMIT_WINDOW ? room : EMIT_WINDOW);
			out.faults = m->faults;
			out.max_faults = MAX_FAULTS;
			/* a one-shot block (a write-fault retry or a recheck) checks every access on its own */
			out.opts = oneshot ? m->eopts & ~(uint32_t)XB_OPT_CHECKS : m->eopts;
			/* a shrunk block lifted without traces says so (the options key the block; a rebuild lifts it again with
			 * XB_LIFT_OPTIONS of them) */
			if (!(lopts & XI_LIFT_TRACE))
				out.opts &= ~(uint32_t)XB_OPT_TRACE;
			if (!(lopts & XI_LIFT_CALLS))
				out.opts &= ~(uint32_t)XB_OPT_CTRACE;
			/* P4b: a block for a relocatable unit: no folded literals, every module-relative address listed */
			if (m->xreloc && !oneshot) {
				out.opts = XU_RELOC_EOPTS(out.opts);
				out.relocs = m->relocs;
				out.max_relocs = MAX_RELOCS;
			}
			out.sites = m->sites;
			out.max_sites = MAX_SITES;
			out.jtab = (m->opts & XR_OPT_IC) ? rg->base : 0;
			out.rstub = rg->rstub;
			out.lit = lit_hi ? m->snap : 0;
			out.lit_lo = pc;
			out.lit_hi = lit_hi;
			xb_work w = { m->work, (uint32_t)WORK_BYTES };
			xb_status es = m->be->emit_block(&ib, &out, &w);
			uint64_t hdr = 0, total = 0;
			uint32_t bend = gend;		/* the block's guest end: its instructions and the literals it folded */
			if (es == XB_OK && out.lit_end > bend) {
				bend = out.lit_end;
				m->st.literal_blocks++;
				if (!same_bytes(m->snap, pc, bend - pc))	/* the literals changed meanwhile: again */
					goto again;
			}
			/* XR_OPT_LAZY: no fault table for a block with its bytes copied or from the ROM; any other keeps one */
			int keep = lazy(m) && !cflag && !rom_pages(m, p0, p1, cp);
			uint32_t nf = lazy(m) && !keep ? 0u : out.nfaults;
			/* metadata the region cannot hold is the block's fault, as a refusal (a smaller block fits) */
			if (es == XB_OK &&
			    (!meta_fits(pc, (int)thumb, out.code_used, m->faults, out.nfaults, m->sites, out.nsites, ckey, clen) ||
			     (cflag && bend != gend)))	/* a copied block folds no literal: its copy is its guest range */
				es = XB_BAD;
			if (es == XB_OK) {
				total = block_total(c, out.code_used, hashw(m), nf, cflag ? nbytes + clen : 0u, out.nsites, !norefs(m),
				                    clen != 0, &hdr);
				if (total > room)
					es = XB_FULL;
			}
			/* the back end cannot make this block (XB_FULL in a whole window, or any other refusal): never stop the
			 * guest for it while a smaller block is possible (bug 2026-12-02: XB_BAD for a small window stopped the
			 * 808 on the Pixel). XB_FULL in a partial window is the cache's matter: below */
			if (es != XB_OK && (es != XB_FULL || room >= EMIT_WINDOW)) {
				if (shrink_lift(&ib, &maxi, &lopts)) {
					m->st.emit_shrinks++;
					goto relift;
				}
				return error_result(XR_ERROR, es == XB_FULL ? XR_E_BLOCK_TOO_BIG : XR_E_EMIT | (uint32_t)es << 8);
			}
			if (es == XB_FULL) {
				if (lim < m->cache_size) {	/* a pinned block ahead: continue after it */
					rg->cursor = pinned_end_at(m, lim);
					continue;
				}
				if (flushed) {
					m->st.cache_full++;
					return error_result(XR_ERROR, XR_E_CACHE_TOO_SMALL);
				}
				flushed = 1;
				if (epoch_mode(m)) {
					if (!make_room(m, self))
						return error_result(XR_ERROR, XR_E_CACHE_HELD);
				} else {
					m->st.cache_full++;
					flush_all(m);
				}
				if (!oneshot)	/* the flush gave the pages back: watch and check again */
					goto again;
				continue;
			}
			bmeta bm = { nbytes, lit_hi ? lit_hi - pc : 0u, ghash2(m->snap, bend - pc, m->snap2, clen), ckey, clen };
			xr_block *b = commit(m, rg, c, hdr, total, key, bend, out.code_used, m->faults, nf, m->sites,
			                     out.nsites, cflag ? gbytes : 0, nbytes + clen, cflag, &bm);
			if (clen)
				m->st.ctrace_blocks++;
			m->st.csel_insns += out.ncsel;
			b->eopts = (uint16_t)out.opts;
			if (keep)
				b->flags |= BF_META;
			m->be->flush_icache(bcode(b), b->code_size);
			if (oneshot) {
				b->flags |= BF_DEAD | BF_ONESHOT;
				m->st.oneshots++;
			} else {
				insert(m, b);
				jtab_fill(m, b);
			}
			m->st.translations++;
			m->nrelocs = out.nrelocs;
			if (out.opts & XB_OPT_RELOC)
				m->st.reloc_blocks++;
			if (m->h->block)
				m->h->block(m->h->user, bcode(b), b->code_size, b->key & ~1u, b->gend, b->key & 1u);
			m->st.guest_bytes += nbytes + clen;
			m->st.host_bytes += out.code_used;
			m->st.cache_used = rg->cursor;
			if (rg->cursor > m->st.cache_high)
				m->st.cache_high = rg->cursor;
			tres r = { b, { 0, 0, 0, 0 } };
			return r;
		}
again:;
	}
	/* the bytes kept changing under us four times: run this one instruction once, unwatched [inferred] README */
	if (!oneshot)
		return translate(m, key, 1, self);
	return error_result(XR_ERROR, XR_E_LIFT);
}

/* ------------------------------------------------------------------ P4: units (the persistent translation cache) */

/* the module counters of unit/ into the level-0 statistics */
static void unit_stats(xr_machine *m)
{
	const xu_counters *k = xu_counters_of(m->uc);
	m->st.unit_files = k->files;
	m->st.unit_bad_files = k->bad_files;
	m->st.unit_bad_records = k->bad_records;
	m->st.unit_appends = k->appends;
	m->st.unit_append_bytes = k->append_bytes;
	m->st.unit_write_errors = k->write_errors;
	m->st.unit_full = k->full;
	m->st.unit_reopens = k->reopens;
	m->st.unit_handle_closes = k->handle_closes;
	m->st.unit_cut_tails = k->cut_tails;
}

/* the emitter options (and XU_EOPTS_LAZY) a unit's records carry */
static uint32_t unit_eopts(const xr_machine *m, int reloc)
{
	uint32_t e = m->eopts | (lazy(m) ? XU_EOPTS_LAZY | XU_EOPTS_ROMLAZY : 0u);
	return reloc ? XU_RELOC_EOPTS(e) : e;
}

/* a stored record as a block of this run: the guest bytes are checked against memory now (before and after the pages
 * are protected, as a translation checks its snapshot), the code is copied into the cache and relocated (P4b: a
 * relocatable unit's record made at another base gets its guest addresses moved: code, fault entries, site keys), and
 * the block is registered exactly as a translated one. 0 = not usable (nothing committed) */
static xr_block *place(xr_machine *m, const xu_record *r, xr_thread *self, const xl_code_id *id)
{
	int reloc = XU_RELOCATABLE(id);
	uint32_t base = reloc ? id->base : 0u;
	uint32_t key = r->key + base, gend = r->gend + base, pc = key & ~1u, nbytes = gend - pc;
	uint32_t delta = reloc ? id->base - r->rbase : 0u, ddelta = reloc ? id->data_base - r->rdbase : 0u;
	/* XR_OPT_CTRACE: the inlined callee (inside the module, one guest page), its bytes after the main range's */
	uint32_t clen = r->clen, ckey = clen ? r->ckey + base : 0u, cpc = ckey & ~1u;
	if ((key & 1u ? pc & 1u : pc & 3u) || r->eopts != unit_eopts(m, reloc) || (delta & 3u) ||
	    pc - id->base >= id->size || gend - id->base > id->size || gend <= pc)
		return 0;	/* (delta & 3: Thumb's Align(pc, 4) would change: never from a real loader) */
	if (clen && (clen > CALLEE_MAX || (ckey & 1u ? cpc & 1u : cpc & 3u) || cpc - id->base >= id->size ||
	             clen > id->base + id->size - cpc || (cpc & (GUEST_PAGE - 1u)) + clen > GUEST_PAGE ||
	             !(r->eopts & XB_OPT_CTRACE)))
		return 0;
	/* the bytes must be readable now (a record never makes the runtime read an unmapped page) */
	if (!(m->h->guest_page(m->h->user, pc) & XG_PAGE_READ) ||
	    !(m->h->guest_page(m->h->user, gend - 1u) & XG_PAGE_READ) ||
	    (clen && !(m->h->guest_page(m->h->user, cpc) & XG_PAGE_READ)))
		return 0;
	if (!same_bytes(r->guest, pc, nbytes) || (clen && !same_bytes(r->guest + nbytes, cpc, clen)))
		return 0;
	if (!act(m) && !region_pick(m, self))
		return 0;
	uint32_t p0 = page_of(m, pc), p1 = page_of(m, gend - 1u);
	uint32_t cp = clen ? page_of(m, cpc) : p0;
	/* XR_OPT_LAZY: the record's fault table unless the code is the ROM (a record of a lazy run carries one then:
	 * XU_EOPTS_ROMLAZY). Was: never, so a block loaded onto pages the guest may write had neither table nor copy */
	int keep = lazy(m) && !rom_pages(m, p0, p1, cp);
	uint32_t nf = lazy(m) && !keep ? 0u : r->nfaults;
	xr_region *rg;
	uint64_t c, hdr, total;
	for (int flushed = 0;;) {
		rg = act(m);
		uint64_t lim = extent(m, &c);
		total = block_total(c, r->code_size, hashw(m), nf, 0, r->nsites, !norefs(m), clen != 0,
		                    &hdr);
		if (total <= lim - c)
			break;
		if (lim < m->cache_size) {	/* a pinned block ahead (plain configuration): continue after it */
			rg->cursor = pinned_end_at(m, lim);
			continue;
		}
		if (flushed)
			return 0;
		flushed = 1;
		if (epoch_mode(m)) {
			if (!make_room(m, self))
				return 0;
		} else {
			m->st.cache_full++;
			flush_all(m);
		}
	}
	watch(m, p0);
	if (p1 != p0)
		watch(m, p1);
	if (cp != p0 && cp != p1)
		watch(m, cp);
	if (m->pstate[p0] == XR_PG_VOLATILE || m->pstate[p1] == XR_PG_VOLATILE || m->pstate[cp] == XR_PG_VOLATILE)
		return 0;	/* code that keeps changing is never loaded (plan 5.7); the translation self-checks it */
	if (!same_bytes(r->guest, pc, nbytes) || (clen && !same_bytes(r->guest + nbytes, cpc, clen)))
		return 0;	/* written between the first check and the protection */
	/* P4b: made at another base: the fault entries' guest pcs and the exits' keys move with the module (copies in the
	 * emitter's tables, free under the lock) */
	const xb_fault_entry *faults = r->faults;
	const xb_exit_site *sites = r->sites;
	if (delta) {
		if (nf > MAX_FAULTS || r->nsites > MAX_SITES)
			return 0;
		for (uint32_t k = 0; k < nf; k++) {
			m->faults[k] = r->faults[k];
			m->faults[k].guest_pc += delta;
		}
		for (uint32_t k = 0; k < r->nsites; k++) {
			m->sites[k] = r->sites[k];
			if (m->sites[k].kind != XB_SITE_IC)
				m->sites[k].key += delta;
		}
		faults = m->faults;
		sites = m->sites;
	}
	if (!meta_fits(pc, (int)(key & 1u), r->code_size, faults, nf, sites, r->nsites, ckey, clen))
		return 0;	/* a record no emitter of ours makes: the region's compact tables cannot hold it */
	uint8_t *code = rg->base + c;
	copy_bytes(code, r->code, r->code_size);
	const uint8_t *jt = (m->opts & XR_OPT_IC) ? rg->base : 0;
	for (uint32_t k = 0; k < r->nsites; k++)
		if (m->be->relocate(code, r->code_size, &sites[k], jt, rg->rstub) != XB_OK)
			return 0;	/* the cursor has not moved: the bytes are free again */
	if (delta || ddelta) {
		for (uint32_t k = 0; k < r->nrelocs; k++) {
			uint32_t d = r->relocs[k].kind == XB_RELOC_DATA ? ddelta : delta;
			if (d && m->be->reloc_apply(code, r->code_size, &r->relocs[k], d) != XB_OK)
				return 0;
		}
		m->st.unit_reloc_loads++;
		m->st.unit_relocs += r->nrelocs;
	}
	/* the record's meta word: instruction bytes / 2, the literal window (unit/xu.h); a unit of a lazy run stores no fault
	 * table (the unit tag holds XR_OPT_LAZY: another configuration never opens it) */
	bmeta bm = { (r->meta & 0xffu) * 2u, r->meta >> 16, ghash2(r->guest, nbytes, r->guest + nbytes, clen), ckey, clen };
	if (lazy(m) && (!bm.ilen || bm.ilen > nbytes || pc + bm.litlen < pc))
		return 0;	/* a record no lazy run of ours wrote */
	xr_block *b = commit(m, rg, c, hdr, total, key, gend, r->code_size, faults, nf, sites, r->nsites, 0, 0, 0, &bm);
	b->eopts = (uint16_t)r->eopts;	/* XB_OPT_RELOC for a relocatable unit's block (lazy metadata emits it so) */
	b->flags |= BF_LOADED | (keep ? BF_META : 0u);
	m->be->flush_icache(bcode(b), b->code_size);
	insert(m, b);
	jtab_fill(m, b);
	m->st.unit_loads++;
	m->st.unit_load_bytes += r->code_size;
	if (m->h->block)
		m->h->block(m->h->user, bcode(b), b->code_size, pc, b->gend, r->key & 1u);
	m->st.guest_bytes += nbytes + clen;
	m->st.cache_used = rg->cursor;
	if (rg->cursor > m->st.cache_high)
		m->st.cache_high = rg->cursor;
	return b;
}

/* a lookup miss (lock held): a stored block of the module holding the pc, else a translation, stored when it may be */
static tres fill(xr_machine *m, uint32_t key, xr_thread *self)
{
	if (!m->uc)
		return translate(m, key, 0, self);
	uint32_t pc = key & ~1u;
	uint64_t t0 = m->h->counter ? m->h->counter(m->h->user) : 0;
	xl_code_id id = { 0, 0, 0, 0, { 0, 0 }, 0, 0 };
	int32_t u = -1;
	if (m->h->code_identity(m->h->user, pc, &id) == 0 && pc - id.base < id.size) {
		uint64_t t1 = ticks(m);
		u = xu_unit(m->uc, &id);
		max_of(&m->st.unit_open_max_ticks, t1, m);
	} else
		m->st.unit_no_id++;
	/* P4b: a relocatable unit is keyed by offsets from the module's code base */
	int reloc = u >= 0 && XU_RELOCATABLE(&id);
	uint32_t ubase = reloc ? id.base : 0u;
	if (u >= 0) {
		uint32_t it = 0;
		xu_record r;
		while (xu_find(m->uc, u, key - ubase, &it, &r) == XU_OK) {
			xr_block *b = place(m, &r, self, &id);
			if (b) {
				if (m->h->counter)
					m->st.unit_load_ticks += m->h->counter(m->h->user) - t0;
				max_of(&m->st.unit_load_max_ticks, t0, m);
				unit_stats(m);
				tres res = { b, { 0, 0, 0, 0 } };
				return res;
			}
			m->st.unit_rejects++;
		}
		m->st.unit_misses++;
	}
	if (m->h->counter)
		m->st.unit_load_ticks += m->h->counter(m->h->user) - t0;
	max_of(&m->st.unit_load_max_ticks, t0, m);
	m->xreloc = (uint32_t)reloc;
	m->nrelocs = 0;
	if (u >= 0) {		/* XR_OPT_CTRACE: a callee inside the module only (its unit's records stay in one module) */
		m->id_base = id.base;
		m->id_size = id.size;
	}
	tres res = translate(m, key, 0, self);
	m->xreloc = 0;
	m->id_base = m->id_size = 0;
	xr_block *b = res.b;
	/* stored: a normal translation (not one-shot, not self-checking) of bytes inside the module, from pages the guest
	 * cannot write (code-ro: ROM, loaded code segments). Code on pages the guest may write (watched: generated code,
	 * self-modifying code, a module mapped writable) falls back to the JIT every run (plan 5.7: units only for code
	 * in a read-only state) [inferred: on the phone every module's code is code-ro, so nothing is lost there] */
	uint32_t ue = unit_eopts(m, reloc);
	const xr_callee *ce = b ? bcallee(b) : 0;
	if (u >= 0 && b && !(b->flags & (BF_ONESHOT | BF_SELFCHECK | BF_DEAD)) && pc - id.base < id.size &&
	    b->gend - id.base <= id.size && m->pstate[bpage(m, b, 0)] == XR_PG_CODE_RO &&
	    m->pstate[bpage(m, b, 1)] == XR_PG_CODE_RO && (b->eopts | (ue & (XU_EOPTS_LAZY | XU_EOPTS_ROMLAZY))) == ue &&
	    (!ce || ((ce->key & ~1u) - id.base < id.size && ce->len <= id.base + id.size - (ce->key & ~1u) &&
	             m->pstate[bpage(m, b, 2)] == XR_PG_CODE_RO))) {
		/* the emitter's own tables (m->faults, m->sites, m->relocs) still hold this translation's entries, insn and
		 * backward included; a loaded block is never stored again. A callee's bytes follow the main range's */
		uint32_t nb = b->gend - pc, cl = ce ? ce->len : 0u;
		const uint8_t *g = (const uint8_t *)(uintptr_t)pc;
		if (cl) {
			const volatile uint8_t *gm = guest(pc), *gc = guest(ce->key & ~1u);
			for (uint32_t i = 0; i < nb; i++)
				m->gbuf[i] = gm[i];
			for (uint32_t i = 0; i < cl; i++)
				m->gbuf[nb + i] = gc[i];
			g = m->gbuf;
		}
		xu_record r = { key - ubase, b->gend - ubase, ue, b->code_size, b->nfaults, b->nsites,
		                (uint32_t)b->ilen2 | (uint32_t)b->litlen << 16, g, bcode(b), m->faults,
		                m->sites, id.base, reloc ? id.data_base : 0u, reloc ? m->nrelocs : 0u, m->relocs,
		                cl ? ce->key - ubase : 0u, cl };
		xu_append(m->uc, u, &r);
	}
	unit_stats(m);
	return res;
}

void xr_unit_flush(xr_machine *m)
{
	if (!m || !m->uc)
		return;
	lock(m);
	xu_flush(m->uc);
	unit_stats(m);
	unlock(m);
}

/* ------------------------------------------------------------------ machine */

static uint32_t opts_of(const xr_config *c)
{
	uint32_t o = c->opts;
	if (o & XR_OPT_LAZYLINKS)
		o |= XR_OPT_LAZY;
	if (o & (XR_OPT_LOCKFREE | XR_OPT_CHAIN | XR_OPT_IC | XR_OPT_RSTACK | XR_OPT_SVCFAST))
		o |= XR_OPT_EPOCH;
	return o;
}

static uint32_t eopts_of(uint32_t o, const xr_config *c)
{
	return (c->guest_base ? XB_OPT_GBASE : 0u) |
		((o & XR_OPT_EPOCH) ? XB_OPT_SVC_EXIT : 0u) | ((o & XR_OPT_CHAIN) ? XB_OPT_CHAIN : 0u) |
		((o & XR_OPT_IC) ? XB_OPT_IC : 0u) | ((o & XR_OPT_COMPACT) ? XB_OPT_COMPACT : 0u) |
		((o & XR_OPT_FLAGS) ? XB_OPT_FLAGS : 0u) | ((o & XR_OPT_LITERAL) ? XB_OPT_LITERAL : 0u) |
		((o & XR_OPT_CHECKS) ? XB_OPT_CHECKS : 0u) | ((o & XR_OPT_RSTACK) ? XB_OPT_RSTACK : 0u) |
		((o & XR_OPT_TRACE) ? XB_OPT_TRACE : 0u) | ((o & XR_OPT_SVCFAST) ? XB_OPT_SVC_FAST : 0u) |
		((o & XR_OPT_CTRACE) ? XB_OPT_CTRACE : 0u) | ((o & XR_OPT_CSEL) ? XB_OPT_CSEL : 0u);
}

static uint32_t maxreg_of(const xr_config *c)
{
	if (!(opts_of(c) & XR_OPT_EPOCH))
		return 1;
	return c->code_regions ? c->code_regions : 4u;
}

static uint64_t ngran_of(const xr_config *c)
{
	return ((c->code_cache_size & ~15ull) + (1u << GRAN_SHIFT) - 1u) >> GRAN_SHIFT;
}

/* P4: is persistence on, and the unit module's parameters */
static int persist_on(const xr_config *c)
{
	const xl_host *h = c->host;
	return c->persist && h->code_identity && h->store_open && h->store_size && h->store_read && h->store_append &&
	       h->store_close;
}

static xu_params unit_params(const xr_config *c)
{
	/* the unit tag holds the emitter options and whether records carry fault tables (XR_OPT_LAZY: none) */
	uint32_t ue = eopts_of(opts_of(c), c) | ((opts_of(c) & XR_OPT_LAZY) ? XU_EOPTS_LAZY | XU_EOPTS_ROMLAZY : 0u);
	xu_params p = { c->host, c->backend, c->unit_build_id, ue, c->unit_index_bits,
	                c->unit_max_files, c->unit_buffer_bytes, c->unit_open_max };
	return p;
}

static uint64_t unit_bytes(const xr_config *c)
{
	if (!persist_on(c))
		return 0;
	xu_params p = unit_params(c);
	return xu_size(&p);
}

static uint64_t layout(const xr_config *c, uint64_t *off)
{
	uint32_t hbits = c->hash_bits ? c->hash_bits : 16u;
	uint64_t npages = 1ull << (32u - c->page_shift);
	uint64_t o = align_up(sizeof(struct xr_machine), 16);
	off[0] = o; o = align_up(o + npages, 16);			/* page states */
	off[1] = o; o = align_up(o + npages, 16);			/* page flips */
	off[2] = o; o = align_up(o + (4ull << hbits), 16);		/* buckets (block ids) */
	off[3] = o; o = align_up(o + (4ull << hbits), 16);		/* page buckets */
	off[4] = o; o = align_up(o + sizeof(xi_op) * MAX_OPS, 16);
	off[5] = o; o = align_up(o + sizeof(xi_insninfo) * MAX_INSNS, 16);
	off[6] = o; o = align_up(o + WORK_BYTES, 16);
	off[7] = o; o = align_up(o + sizeof(xb_fault_entry) * MAX_FAULTS, 16);
	off[8] = o; o = align_up(o + sizeof(xb_exit_site) * MAX_SITES, 16);
	off[9] = o; o = align_up(o + 4u * ngran_of(c) * maxreg_of(c), 16);	/* block finder per region */
	off[10] = o; o = align_up(o + unit_bytes(c), 16);			/* P4: the units */
	off[11] = o; o = align_up(o + ((opts_of(c) & XR_OPT_LAZY) ? EMIT_WINDOW : 0u), 16);	/* lazy metadata */
	off[12] = o; o = align_up(o + sizeof(xb_reloc) * MAX_RELOCS, 16);	/* P4b: relocations */
	off[13] = o; o = align_up(o + npages / 8u, 16);			/* touched pages (bitmap) */
	return o;
}

static int config_ok(const xr_config *c)
{
	if (!c || !c->host || !c->backend || !c->exec || c->page_shift < 12u || c->page_shift > 16u ||
	    c->code_cache_size < 65536u || c->code_cache_size > 0xffff0000u ||	/* region offsets are 32-bit */
	    (c->hash_bits && (c->hash_bits < 8u || c->hash_bits > 24u)) ||
	    c->max_insns > 64u)
		return 0;
	uint32_t o = opts_of(c);
	if (o & ~(XR_OPT_P3B | XR_OPT_POISON | XR_OPT_LAZY | XR_OPT_LAZYLINKS | XR_OPT_RSTACK | XR_OPT_TRACE | XR_OPT_SVCFAST |
	          XR_OPT_CTRACE | XR_OPT_CSEL))
		return 0;
	if ((eopts_of(o, c) & c->backend->opts) != eopts_of(o, c))
		return 0;	/* the back end lacks a switch */
	if (c->guest_base & 0xffffffffull)
		return 0;	/* the guest view must be 4 GB aligned (its low 32 bits are the guest address) */
	if (!(o & XR_OPT_EPOCH) && c->code_regions > 1u)
		return 0;
	if (c->code_regions > XR_MAX_REGIONS)
		return 0;
	if ((o & XR_OPT_CHAIN) && c->code_cache_size > c->backend->max_link_span)
		return 0;	/* every link inside one region must reach */
	if ((o & XR_OPT_IC) && (c->code_cache_size > (1ull << 31) || !c->backend->emit_landing))
		return 0;	/* inline-cache and jump-table offsets are 32-bit */
	if ((o & (XR_OPT_CHAIN | XR_OPT_IC)) && !c->backend->patch_link)
		return 0;
	if ((o & XR_OPT_LAZY) && !c->backend->site_target)
		return 0;
	if ((o & XR_OPT_RSTACK) && !c->backend->rs_ovf_entry)
		return 0;
	if ((o & XR_OPT_SVCFAST) && !c->backend->svc_fast_entry)
		return 0;
	if ((o & XR_OPT_EPOCH) && !c->backend->svc_entry)
		return 0;
	if ((o & XR_OPT_IC) && !c->backend->lookup_entry)
		return 0;
	const xl_host *h = c->host;
	if (persist_on(c) && (!unit_bytes(c) || !c->backend->relocate || !c->backend->reloc_apply ||
	                      !(c->backend->opts & XB_OPT_RELOC)))
		return 0;	/* P4 parameters out of range; P4b: relocatable units need the back end's relocations */
	return h->guest_page && h->protect && h->map_code && h->unmap_code && h->lock && h->unlock;
}

uint64_t xr_machine_size(const xr_config *c)
{
	uint64_t off[14];
	return config_ok(c) ? layout(c, off) : 0;
}

xr_status xr_machine_init(void *mem, uint64_t size, const xr_config *c, xr_machine **out)
{
	if (!config_ok(c) || !out || ((uintptr_t)mem & 15u))
		return XR_BAD_CONFIG;
	uint64_t off[14];
	if (!mem || size < layout(c, off))
		return XR_NO_MEMORY;
	uint8_t *base = mem;
	xr_machine *m = mem;
	zero(m, sizeof *m);
	m->h = c->host;
	m->be = c->backend;
	m->exec = c->exec;
	m->shift = c->page_shift;
	m->npages = 1u << (32u - c->page_shift);
	m->max_insns = c->max_insns ? c->max_insns : 64u;
	m->volatile_after = c->volatile_after;
	m->hbits = c->hash_bits ? c->hash_bits : 16u;
	m->opts = opts_of(c);
	m->eopts = eopts_of(m->opts, c);
	m->guest_base = c->guest_base;
	m->maxreg = maxreg_of(c);
	m->ngran = (uint32_t)ngran_of(c);
	m->pstate = base + off[0];
	m->pflips = base + off[1];
	m->buckets = (uint32_t *)(void *)(base + off[2]);
	m->pbuckets = (uint32_t *)(void *)(base + off[3]);
	m->ops = (xi_op *)(void *)(base + off[4]);
	m->insns = (xi_insninfo *)(void *)(base + off[5]);
	m->work = base + off[6];
	m->faults = (xb_fault_entry *)(void *)(base + off[7]);
	m->sites = (xb_exit_site *)(void *)(base + off[8]);
	m->relocs = (xb_reloc *)(void *)(base + off[12]);
	m->ptouch = (uint64_t *)(void *)(base + off[13]);
	m->scratch = (m->opts & XR_OPT_LAZY) ? base + off[11] : 0;
	for (uint32_t i = 0; i < m->maxreg; i++)
		m->rg[i].gidx = (uint32_t *)(void *)(base + off[9] + 4ull * m->ngran * i);
	zero(m->pstate, m->npages);
	zero(m->pflips, m->npages);
	zero(m->ptouch, m->npages / 8u);
	zero(m->buckets, 8ull << m->hbits);
	zero(m->pbuckets, 8ull << m->hbits);
	zero(base + off[9], 4ull * m->ngran * m->maxreg);
	m->cache_size = c->code_cache_size & ~15ull;
	m->active = -1;
	m->epoch = 1;
	if (!region_map(m, 0))
		return XR_NO_MEMORY;
	m->nreg = 1;
	region_reset(m, 0);
	m->rg[0].active_epoch = m->epoch;
	m->active = 0;
	if (persist_on(c)) {
		xu_params p = unit_params(c);
		if (xu_init(base + off[10], unit_bytes(c), &p, &m->uc) != XU_OK)
			return XR_BAD_CONFIG;
	}
	*out = m;
	return XR_OK;
}

void xr_machine_fini(xr_machine *m)
{
	if (!m)
		return;
	if (m->uc) {
		xu_fini(m->uc);
		unit_stats(m);
		m->uc = 0;
	}
	for (uint32_t i = 0; i < m->nreg; i++)
		if (m->rg[i].base) {
			m->h->unmap_code(m->h->user, m->rg[i].base, m->cache_size);
			m->rg[i].base = 0;
		}
	m->nreg = 0;
}

const xr_stats *xr_stats_of(const xr_machine *m)
{
	return &m->st;
}

/* ------------------------------------------------------------------ threads */

xr_status xr_thread_init(xr_machine *m, xr_thread *t, xg_context *ctx)
{
	if (!m || !t || !ctx)
		return XR_BAD_THREAD;
	zero(t, sizeof *t);
	t->ctx = ctx;
	t->dispatch = m->be->exit_entry;
	t->call = m->be->call_entry;
	t->helpers = m->be->helpers;
	t->exec = m->exec;
	t->svc = m->be->svc_entry;
	t->lookup = m->be->lookup_entry;
	t->fault_stub = m->be->fault_stub_entry;
	t->link_stub = m->be->link_stub_entry;
	t->ic_miss = m->be->ic_miss_entry;
	t->recheck_stub = m->be->recheck_stub_entry;
	t->link_inline = m->be->link_inline_entry;
	t->guest_base = m->guest_base;
	t->rs_ovf = m->be->rs_ovf_entry;
	t->svc_fast = m->be->svc_fast_entry;
	t->mepoch = &m->epoch;
	t->epoch = (uint64_t)XR_EPOCH_OFFLINE;
	lock(m);
	t->machine = m;
	t->next = m->threads;
	if (m->threads)
		m->threads->prev = t;
	m->threads = t;
	unlock(m);
	return XR_OK;
}

void xr_thread_fini(xr_machine *m, xr_thread *t)
{
	if (!m || !t)
		return;
	lock(m);
	if (t->machine == m) {
		xr_thread *n = t->next, *p = t->prev;
		if (p)
			p->next = n;
		else
			m->threads = n;
		if (n)
			n->prev = p;
		t->next = t->prev = 0;
		t->cur_block = 0;
		t->machine = 0;
		t->rt_flags = 0;
		t->epoch = (uint64_t)XR_EPOCH_OFFLINE;
		t->link_site = 0;
	}
	unlock(m);
}

/* bit 0 of the stop word; XR_STOP_LEAVE (bit 1) is the runtime's own (retire_active). Atomic: async-signal-safe */
void xr_request_stop(xr_thread *t)
{
	__atomic_fetch_or(&t->stop, XR_STOP_REQUEST, __ATOMIC_SEQ_CST);
}

void xr_clear_stop(xr_thread *t)
{
	__atomic_fetch_and(&t->stop, ~(uint32_t)XR_STOP_REQUEST, __ATOMIC_SEQ_CST);
}

const xg_context *xr_context(const xr_thread *t)
{
	return t->ctx;
}

/* ------------------------------------------------------------------ the dispatcher */

static xr_exit mkexit(uint32_t kind, uint32_t exc, uint32_t addr, uint32_t reason)
{
	xr_exit x = { kind, exc, addr, reason };
	return x;
}

/* the plain configuration (P3a): everything under the lock, cur_block pins the block entered */
static xr_exit run_plain(xr_machine *m, xr_thread *t)
{
	xg_context *ctx = t->ctx;
	xr_exit x;
	lock(m);
	t->rt_flags |= XR_TF_IN_RUN | XR_TF_IN_RT;
	for (;;) {
		if (t->stop) {
			m->st.stops++;
			x = mkexit(XR_STOP, 0, 0, 0);
			break;
		}
		uint32_t key = ctx->r[15] | ((ctx->cpsr & XG_CPSR_T) ? 1u : 0u);
		xr_block *b = 0;
		if (t->rt_flags & XR_TF_RETRY) {
			t->rt_flags &= ~XR_TF_RETRY;
			if (key == t->retry_key) {
				if (++t->retries > XR_RETRY_LIMIT) {
					x = mkexit(XR_ERROR, 0, 0, XR_E_RETRY_LOOP);
					break;
				}
				tres r = translate(m, key, 1, t);
				if (!r.b) {
					x = r.x;
					break;
				}
				b = r.b;
			}
		} else {
			t->retries = 0;
		}
		if (!b) {
			m->st.lookups++;
			b = lookup(m, key);
			if (b && (b->flags & BF_SELFCHECK) && !bytes_same(b)) {
				drop(m, b);
				flush_unlinks(m);
				m->st.selfcheck_fails++;
				b = 0;
			}
			if (!b) {
				m->st.lookup_misses++;
				tres r = fill(m, key, t);
				if (!r.b) {
					x = r.x;
					break;
				}
				b = r.b;
			}
		}
		t->cur_block = b;
		m->st.passes++;
		t->rt_flags &= ~XR_TF_IN_RT;
		unlock(m);
		uint32_t target = 0;
		uint32_t why = m->be->run(t, bcode(b), &target);
		lock(m);
		t->rt_flags |= XR_TF_IN_RT;
		if (why == XB_EXIT_BRANCH)
			continue;
		if (why == XB_EXIT_RECHECK) {	/* XB_OPT_CHECKS: run the instruction at target once, checked per access */
			m->st.rechecks++;
			t->rt_flags |= XR_TF_RETRY;
			t->retry_key = target;
			continue;
		}
		if (why == XB_EXIT_STOP) {
			m->st.stops++;
			x = mkexit(XR_STOP, 0, 0, 0);
			break;
		}
		if (why == XB_EXIT_FAULT) {
			m->st.guest_faults++;
			x = mkexit(XR_FAULT, t->fault & 0xffu, t->fault_addr, 0);
			break;
		}
		x = mkexit(XR_ERROR, 0, 0, XR_E_BAD_EXIT);
		break;
	}
	t->cur_block = 0;
	t->rt_flags &= ~(XR_TF_IN_RUN | XR_TF_IN_RT);
	unlock(m);
	return x;
}

static void lock_rt(xr_machine *m, xr_thread *t)
{
	lock(m);
	t->rt_flags |= XR_TF_IN_RT;
}

static void unlock_rt(xr_machine *m, xr_thread *t)
{
	t->rt_flags &= ~XR_TF_IN_RT;
	unlock(m);
}

/* the exit that sent the thread here (an unlinked link site or an inline cache that missed, made while no region was
 * retired: gen) now points at b (lock held) */
static void fill_site(xr_machine *m, uint64_t site, uint64_t gen, xr_block *b)
{
	if (m->rgen != gen || !linkable(b))
		return;
	xr_block *src = find_block(m, site);
	if (!src || (src->flags & BF_DEAD) || breg(m, src) != breg(m, b))
		return;
	uint32_t off = (uint32_t)(site - (uint64_t)(uintptr_t)bcode(src));
	const uint8_t *B = rbase(m, src);
	for (uint32_t k = 0; k < src->nsites; k++) {
		xb_exit_site si, *s = &si;
		site_get(src, k, s);
		/* the link branch, an inline cache's slot, or (XB_OPT_COMPACT) a link stub: the shared stub sends its own address */
		if (s->host_off != off && !((s->kind == XB_SITE_EXIT || s->kind == XB_SITE_EXIT_BACK) && s->stub_off == off))
			continue;
		if (s->kind != XB_SITE_IC && s->key != b->key)
			return;
		if (norefs(m)) {	/* no refs: the site itself says where it points (flush_unlinks reads it) */
			if (m->be->site_target(bcode(src), s) == bcode(b))
				return;
			if (m->be->patch_link(bcode(src), s, bcode(b), b->key, m->rg[breg(m, src)].rstub) != XB_OK)
				return;
		} else {
		xr_ref *r = &brefs(src)[k];
		if (r->dst == roff(B, b))
			return;
		if (r->dst)
			ref_del(B, r);
		if (m->be->patch_link(bcode(src), s, bcode(b), b->key, m->rg[breg(m, src)].rstub) != XB_OK)
			return;
		ref_add(m, r, src, b);
		}
		if (s->kind != XB_SITE_IC)
			m->st.links++;
		else
			m->st.ic_fills++;
		return;
	}
}

/* XB_EXIT_LINK (lock held): the target of the exit whose site or stub is at host address `site`: its key; 0 = none */
static int site_key(xr_machine *m, uint64_t site, uint32_t *key)
{
	xr_block *src = site ? find_block(m, site) : 0;
	if (!src)
		return 0;
	uint32_t off = (uint32_t)(site - (uint64_t)(uintptr_t)bcode(src));
	for (uint32_t k = 0; k < src->nsites; k++) {
		xb_exit_site si, *s = &si;
		site_get(src, k, s);
		if (s->kind != XB_SITE_IC && (s->host_off == off || s->stub_off == off)) {
			*key = s->key;
			return 1;
		}
	}
	return 0;
}

/* the epoch configuration (P3b): lock-free hits (XR_OPT_LOCKFREE), links and caches filled on the way */
static xr_exit run_epoch(xr_machine *m, xr_thread *t)
{
	xg_context *ctx = t->ctx;
	const int lf = (m->opts & XR_OPT_LOCKFREE) != 0;
	xr_exit x;
	t->rt_flags |= XR_TF_IN_RUN;
	t->link_site = 0;
	for (;;) {
		ep_quiesce(m, t);	/* no block held from here: the code entered last is behind us */
		if (ctx->flags & XG_CTX_DIRTY)	/* the kernel asked for a pass (XR_OPT_SVCFAST): this is it */
			ctx->flags &= ~(uint32_t)XG_CTX_DIRTY;
		uint64_t gen = LD_ACQ(&m->rgen);
		uint64_t site = t->link_site, site_gen = t->seen_retires;
		t->link_site = 0;
		if (LD_ACQ(&t->stop) & XR_STOP_LEAVE)	/* in the dispatcher: out of any retired region */
			__atomic_fetch_and(&t->stop, ~(uint32_t)XR_STOP_LEAVE, __ATOMIC_SEQ_CST);
		if (LD_ACQ(&t->stop) & XR_STOP_REQUEST) {
			bump(&m->st.stops);
			x = mkexit(XR_STOP, 0, 0, 0);
			break;
		}
		uint32_t key = ctx->r[15] | ((ctx->cpsr & XG_CPSR_T) ? 1u : 0u);
		xr_block *b = 0;
		int locked = 0;
		if (t->rt_flags & XR_TF_RETRY) {
			lock_rt(m, t);
			locked = 1;
			t->rt_flags &= ~XR_TF_RETRY;
			if (key == t->retry_key) {
				if (++t->retries > XR_RETRY_LIMIT) {
					unlock_rt(m, t);
					x = mkexit(XR_ERROR, 0, 0, XR_E_RETRY_LOOP);
					break;
				}
				tres r = translate(m, key, 1, t);
				if (!r.b) {
					unlock_rt(m, t);
					x = r.x;
					break;
				}
				b = r.b;
				gen = m->rgen;
			}
		} else {
			t->retries = 0;
		}
		if (!b && lf && !locked) {
			bump(&m->st.lookups);
			b = lookup_lf(m, key);
			if (b && (b->flags & BF_SELFCHECK) && !bytes_same(b)) {
				lock_rt(m, t);
				locked = 1;
				if (!(b->flags & BF_DEAD)) {
					drop(m, b);
					flush_unlinks(m);
					m->st.selfcheck_fails++;
				}
				b = 0;
			} else if (b && LD_ACQ(&m->epoch) != LD_RLX(&t->epoch)) {
				b = 0;		/* a region was retired since we announced: announce again, look again */
				continue;
			} else if (b) {
				bump(&m->st.lockfree_hits);
			}
		}
		if (!b) {
			if (!locked) {
				lock_rt(m, t);
				locked = 1;
			}
			if (!lf)
				m->st.lookups++;
			b = lookup(m, key);
			if (b && (b->flags & BF_SELFCHECK) && !bytes_same(b)) {
				drop(m, b);
				flush_unlinks(m);
				m->st.selfcheck_fails++;
				b = 0;
			}
			if (!b) {
				m->st.lookup_misses++;
				tres r = fill(m, key, t);
				if (!r.b) {
					unlock_rt(m, t);
					x = r.x;
					break;
				}
				b = r.b;
			}
			gen = m->rgen;	/* b is in the active region now */
		}
		if (site) {
			bump(&m->st.link_exits);
			if (site_gen == gen && !(b->flags & BF_ONESHOT)) {
				if (!locked) {
					lock_rt(m, t);
					locked = 1;
				}
				fill_site(m, site, site_gen, b);
				jtab_fill(m, b);
			}
		}
		if (locked) {
			/* b is in the active region: the thread's epoch must be one of that region's (lifetime rule, README) */
			ST_REL(&t->epoch, LD_RLX(&m->epoch));
			unlock_rt(m, t);
		}
		t->seen_retires = gen;
		t->cur_block = b;
		if (m->opts & XR_OPT_IC)
			t->jtab = m->rg[breg(m, b)].base;	/* the miss path of XB_OPT_COMPACT reads it */
		bump(&m->st.passes);
		uint32_t target = 0;
		uint32_t why = m->be->run(t, bcode(b), &target);
		if (t->svc_fasts) {	/* XR_OPT_SVCFAST: the stub counts per thread, without the lock */
			ST_RLX(&m->st.svc_fasts, LD_RLX(&m->st.svc_fasts) + t->svc_fasts);
			t->svc_fasts = 0;
		}
		if (why == XB_EXIT_BRANCH) {
			if (LD_RLX(&t->epoch) == (uint64_t)XR_EPOCH_OFFLINE)
				bump(&m->st.svc_exits);
			continue;
		}
		if (why == XB_EXIT_LINK) {	/* an unlinked inline exit: its target is its site's key */
			uint32_t key = 0;
			lock_rt(m, t);
			int ok = site_key(m, t->link_site, &key);
			unlock_rt(m, t);
			if (!ok) {
				x = mkexit(XR_ERROR, 0, 0, XR_E_BAD_EXIT);
				break;
			}
			ctx->r[15] = key & ~1u;
			ctx->cpsr = (ctx->cpsr & ~(uint32_t)XG_CPSR_T) | ((key & 1u) ? (uint32_t)XG_CPSR_T : 0u);
			continue;
		}
		if (why == XB_EXIT_RECHECK) {	/* XB_OPT_CHECKS: run the instruction at target once, checked per access */
			bump(&m->st.rechecks);
			t->rt_flags |= XR_TF_RETRY;
			t->retry_key = target;
			continue;
		}
		if (why == XB_EXIT_STOP) {
			if (!(LD_ACQ(&t->stop) & XR_STOP_REQUEST))
				continue;	/* only XR_STOP_LEAVE: ctx is exact, dispatch on (the pass clears the bit) */
			bump(&m->st.stops);
			x = mkexit(XR_STOP, 0, 0, 0);
			break;
		}
		if (why == XB_EXIT_FAULT) {
			bump(&m->st.guest_faults);
			x = mkexit(XR_FAULT, t->fault & 0xffu, t->fault_addr, 0);
			break;
		}
		x = mkexit(XR_ERROR, 0, 0, XR_E_BAD_EXIT);
		break;
	}
	t->link_site = 0;
	t->rt_flags &= ~(XR_TF_IN_RUN | XR_TF_IN_RT);
	ep_offline(t);
	return x;
}

xr_exit xr_run(xr_machine *m, xr_thread *t)
{
	return epoch_mode(m) ? run_epoch(m, t) : run_plain(m, t);
}

/* ------------------------------------------------------------------ code that changes */

/* a write fault on page p (under the lock): 1 = retry */
static int write_fault_page(xr_machine *m, uint32_t p, int stale_ok)
{
	/* a retry only when write access is back: else the write would fault again forever (the guest gets the fault) */
	if (m->pstate[p] == XR_PG_WATCHED && page_writable(m, p))
		return release_page(m, p) == 0;
	/* another thread released the page between this write's fault and our lock: give the protection back again
	 * (idempotent) and retry; a page we never released is not ours */
	if (stale_ok && m->pstate[p] != XR_PG_WATCHED && m->pflips[p] && page_writable(m, p)) {
		m->st.stale_write_faults++;
		return restore_page(m, p) == 0;
	}
	return 0;
}

uint32_t xr_write_fault(xr_machine *m, uint32_t addr)
{
	lock(m);
	int r = write_fault_page(m, page_of(m, addr), 1);
	if (r)
		m->st.kernel_write_faults++;
	flush_unlinks(m);
	unlock(m);
	return r ? XR_WF_RETRY : XR_WF_NOT_MINE;
}

void xr_invalidate(xr_machine *m, uint32_t addr, uint32_t len)
{
	if (!len)
		return;
	lock(m);
	m->st.invalidates++;
	uint64_t hi = (uint64_t)addr + len;
	if (hi > (1ull << 32))
		hi = 1ull << 32;
	uint32_t p0 = page_of(m, addr), p1 = (uint32_t)((hi - 1u) >> m->shift);
	/* a block that starts on the page before and reaches into the range is on p0's chain too (its second page) */
	for (uint64_t pp = p0; pp <= p1; pp++) {
		uint32_t p = (uint32_t)pp;
		for (xr_block *b; (b = page_block(m, p, addr, hi)) != 0;)
			drop(m, b);
		if (!page_block(m, p, 0, 1ull << 32)) {
			/* a page whose write access cannot be given back stays watched (no blocks): its write fault releases it */
			if (m->pstate[p] == XR_PG_WATCHED && restore_page(m, p) != 0)
				continue;
			if (m->pstate[p] != XR_PG_VOLATILE)
				m->pstate[p] = XR_PG_PLAIN;
		}
	}
	flush_unlinks(m);
	unlock(m);
}

void xr_flush(xr_machine *m)
{
	lock(m);
	if (epoch_mode(m)) {
		retire_active(m);
		region_pick(m, 0);	/* none free: the next translation tries again (XR_E_CACHE_HELD if still none) */
	} else {
		flush_all(m);
	}
	unlock(m);
}

/* ------------------------------------------------------------------ host signals */

int xr_pc_in_cache(const xr_machine *m, uint64_t pc)
{
	uint32_t n = LD_ACQ(&m->nreg);
	for (uint32_t i = 0; i < n; i++) {
		uint64_t base = (uint64_t)(uintptr_t)m->rg[i].base;
		if (base && pc >= base && pc - base < m->cache_size)
			return 1;
	}
	return 0;
}

static const uint8_t AccessSize[] = { 1, 1, 2, 2, 4, 8 };

/* XR_OPT_LAZY: the fault entry of block b at host offset off, rebuilt by emitting the block again into the scratch buffer
 * (lock held: the translation arenas are free). Translation is deterministic: the same guest bytes (the block's copy, or
 * memory checked against its hash), the same options, lift limits and literal window, and the same addresses for
 * everything pc-relative (code_va) give the same code, hence the same table (checked: the same size). 0 = no exact entry
 * (the bytes changed: an invalidated block still running) */
static int meta_fault(xr_machine *m, const xr_block *b, uint32_t off, xb_fault_entry *out)
{
	uint32_t pc = b->key & ~1u, thumb = b->key & 1u, ilen = 2u * b->ilen2, n = b->gend - pc;
	uint32_t want = n > b->litlen ? n : b->litlen;
	const xr_callee *ce = bcallee(b);	/* XR_OPT_CTRACE: the callee it inlined (lifted from the same bytes again) */
	uint32_t clen = ce ? ce->len : 0u, cpc = ce ? ce->key & ~1u : 0u;
	const uint8_t *src, *csrc = 0;
	if (!ilen || ilen > n || want > SNAP || clen > SNAP)
		return 0;
	if (b->flags & (BF_SELFCHECK | BF_COPY)) {
		src = bcopy(b);		/* the bytes it was made from (no literal window: such blocks are never code-ro) */
		csrc = src + n;		/* the callee's after the main range's */
		if (b->litlen)
			return 0;
	} else {
		/* the guest may have unmapped the code meanwhile: read only pages it can still read */
		if (!(m->h->guest_page(m->h->user, pc) & XG_PAGE_READ) ||
		    !(m->h->guest_page(m->h->user, pc + want - 1u) & XG_PAGE_READ))
			return 0;
		if (clen && !(m->h->guest_page(m->h->user, cpc) & XG_PAGE_READ))
			return 0;
		snapshot(m, pc, want);
		if (clen) {
			const volatile uint8_t *g = guest(cpc);
			for (uint32_t i = 0; i < clen; i++)
				m->snap2[i] = g[i];
			csrc = m->snap2;
		}
		if (ghash2(m->snap, n, m->snap2, clen) != bhash(b))
			return 0;
		src = m->snap;
	}
	m->st.meta_rebuilds++;
	xi_block ib;
	xi_init(&ib, pc, (int)thumb, m->ops, (uint16_t)MAX_OPS, m->insns, (uint16_t)MAX_INSNS);
	xi_lift_limits lim = { (uint16_t)((b->flags & BF_ONESHOT) ? 1u : m->max_insns), XB_LIFT_OPTIONS(b->eopts),
	                       fetch_callee, m };
	m->fx_mode = FX_GIVEN;	/* the callee it had (none: none), from the bytes it was made from */
	m->fx_key = ce ? ce->key : 0u;
	m->fx_len = clen;
	m->fx_src = csrc;
	xi_status ls = xi_lift_block(src, ilen, pc, (int)thumb, &lim, &ib);
	m->fx_mode = FX_LIVE;
	if (ls != XI_OK || ib.alt_end - ib.alt_addr != clen)
		return 0;
	const xr_region *rg = &m->rg[breg(m, b)];
	xb_out o;
	zero(&o, sizeof o);
	o.code = m->scratch;
	o.code_size = EMIT_WINDOW;
	o.code_va = bcode(b);
	o.faults = m->faults;
	o.max_faults = MAX_FAULTS;
	o.opts = b->eopts;
	o.sites = m->sites;
	o.max_sites = MAX_SITES;
	o.jtab = (m->opts & XR_OPT_IC) ? rg->base : 0;
	o.rstub = rg->rstub;
	o.lit = b->litlen ? src : 0;
	o.lit_lo = pc;
	o.lit_hi = pc + b->litlen;
	xb_work w = { m->work, (uint32_t)WORK_BYTES };
	if (m->be->emit_block(&ib, &o, &w) != XB_OK || o.code_used != b->code_size)
		return 0;
	const xb_fault_entry *fe = m->be->find_fault(m->faults, o.nfaults, off);
	if (!fe)
		return 0;
	*out = *fe;
	return 1;
}

xr_sigaction xr_signal(xr_machine *m, xr_thread *t, const xr_siginfo *si, xb_hostctx *hc)
{
	if (!xr_pc_in_cache(m, hc->pc))
		return XR_SIG_NOT_MINE;
	lock(m);
	t->rt_flags |= XR_TF_IN_RT;
	xr_sigaction act_ = XR_SIG_BUG;
	/* the plain configuration runs only cur_block; with chaining any block (dead ones too: the thread holds its epoch,
	 * so the block's memory and fault table are intact) */
	xr_block *b = epoch_mode(m) ? find_block(m, hc->pc) : t->cur_block;
	const xb_fault_entry *fe = 0;
	xb_fault_entry fbuf;
	int miss = 0;		/* XR_OPT_LAZY: no exact entry (fbuf is the block's first instruction) */
	uint64_t code = b ? (uint64_t)(uintptr_t)bcode(b) : 0;
	if (b && hc->pc >= code && hc->pc - code < b->code_size && lazy(m) && !(b->flags & BF_META)) {
		uint32_t off = (uint32_t)(hc->pc - code);
		if (meta_fault(m, b, off, &fbuf)) {
			fe = &fbuf;
		} else {
			/* no exact entry: the block's guest bytes changed or went away after it was dropped. Since the review of
			 * 2026-12-02 only a ROM block rebuilds from memory (any other keeps its table or a copy), and the ROM never
			 * changes: [inferred] unreachable on the phone. Reported at its first instruction with the registers as
			 * they are (not a state the guest could have had: counted, meta_misses) */
			m->st.meta_misses++;
			xb_fault_entry z = { off, b->key & ~1u, 0, 31u, XI_MEM_U32, (uint8_t)(b->key & 1u), XB_REC_ABORT, 0 };
			fbuf = z;
			fe = &fbuf;
			miss = 1;
		}
	} else if (b && hc->pc >= code && hc->pc - code < b->code_size) {
		/* the region's compact table (in host order), the back end's entry rebuilt for its functions */
		uint32_t off = (uint32_t)(hc->pc - code), lo = 0, hi = b->nfaults;
		while (lo < hi) {
			uint32_t mid = (lo + hi) / 2;
			if (bfaults(b)[mid].host_off < off)
				lo = mid + 1;
			else
				hi = mid;
		}
		if (lo < b->nfaults && bfaults(b)[lo].host_off == off) {
			fault_get(b, lo, &fbuf);
			fe = &fbuf;
		}
	}
	if (fe && (si->kind == XR_HSIG_SEGV || si->kind == XR_HSIG_BUS)) {
		uint32_t acc = m->be->fault_address(hc, fe);
		uint32_t n = fe->kind < sizeof AccessSize ? AccessSize[fe->kind] : 4u;
		int retry = 0;
		/* the guest address of the host fault: the low view (below 4 GB) or the guest view (XB_OPT_GBASE: its low 32
		 * bits; a fault just above the view, [base + 4 GB, + guard), is a wrapped access: still its low 32 bits) */
		int has_addr = si->has_addr && ((si->fault_addr >> 32) == 0 ||
		                                (m->guest_base && si->fault_addr - m->guest_base < (1ull << 32) + 0x10000u));
		uint32_t faddr = (uint32_t)si->fault_addr;
		if (has_addr) {
			retry = write_fault_page(m, page_of(m, faddr), 1);
		} else {	/* no fault address: every watched page the access touches */
			uint32_t pa = page_of(m, acc), pb = page_of(m, acc + n - 1u);
			retry = write_fault_page(m, pa, 0);
			if (pb != pa)
				retry |= write_fault_page(m, pb, 0);
		}
		if (miss) {	/* never a retry from a guessed state: the page is released, the fault reported */
			retry = 0;
			acc = has_addr ? faddr : 0;
		}
		if (retry) {
			m->st.write_faults++;
			t->rt_flags |= XR_TF_RETRY;
			t->retry_key = fe->guest_pc | (fe->thumb ? 1u : 0u);
			m->be->retry_resume(hc, fe, t);
			act_ = XR_SIG_RETRY;
		} else {
			/* the first byte that is not there (the evaluator's rule) for an access crossing a guest page */
			uint32_t addr = acc;
			uint32_t second = (acc | (GUEST_PAGE - 1u)) + 1u;
			if (n <= 4u && second != 0 && acc + n - 1u >= second) {
				if (has_addr ? faddr - acc >= second - acc
				             : (m->h->guest_page(m->h->user, acc) & XG_PAGE_READ) != 0)
					addr = second;
			}
			m->st.signal_faults++;
			m->be->fault_resume(hc, fe, t, XG_EXC_DATA, addr);
			act_ = XR_SIG_FAULT;
		}
	}
	flush_unlinks(m);	/* XR_OPT_LAZYLINKS: a write fault dropped blocks: the links into them go before the lock does */
	t->rt_flags &= ~XR_TF_IN_RT;
	unlock(m);
	return act_;
}

/* ------------------------------------------------------------------ inspection */

static void info(const xr_machine *m, const xr_block *b, xr_blockinfo *out)
{
	out->code = bcode(b);
	out->code_size = b->code_size;
	out->guest_pc = b->key & ~1u;
	out->guest_end = b->gend;
	out->thumb = b->key & 1u;
	out->dead = (b->flags & BF_DEAD) != 0;
	out->selfcheck = (b->flags & BF_SELFCHECK) != 0;
	out->oneshot = (b->flags & BF_ONESHOT) != 0;
	out->eopts = b->eopts;
	out->nsites = b->nsites;
	out->nlinked = 0;
	for (uint32_t k = 0; k < b->nsites; k++)
		out->nlinked += norefs(m) ? site_now(m, b, k) != 0 : brefs(b)[k].dst != 0;
	out->region = breg(m, b);
	out->loaded = (b->flags & BF_LOADED) != 0;
}

int xr_thread_block(xr_machine *m, const xr_thread *t, xr_blockinfo *out)
{
	lock(m);
	const xr_block *b = t->cur_block;
	if (b)
		info(m, b, out);
	unlock(m);
	return b != 0;
}

int xr_lookup_block(xr_machine *m, uint32_t pc, uint32_t thumb, xr_blockinfo *out)
{
	lock(m);
	const xr_block *b = lookup(m, pc | (thumb ? 1u : 0u));
	if (b)
		info(m, b, out);
	unlock(m);
	return b != 0;
}

uint32_t xr_page_state(xr_machine *m, uint32_t addr)
{
	lock(m);
	uint32_t s = m->pstate[page_of(m, addr)];
	unlock(m);
	return s;
}
