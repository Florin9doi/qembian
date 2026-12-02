/* xu_unit.c: translation units (module unit; hosted-arm64 plan 6, P4). Public header: xu.h; format, design and open
 * doubts: unit/README.md.
 *
 * Pieces:
 *   unit table   the units of this run, found by code identity (open addressing over uhash; a relocatable module by its
 *                file identity alone); each knows its file's handles, its flushed size, where its next record goes and
 *                whether its header must be written first
 *   handles      P4b: at most open_max store handles open (an LRU list of the units holding some); a unit whose handles
 *                were closed opens them again when it reads or writes (its index entries and size stay in memory)
 *   index        open addressing (linear probing) (unit, unit key) -> (file offset, length); filled by a scan of the
 *                file when the unit is opened, and by every append (so a block dropped and needed again in the same run
 *                is found before the buffer reaches the file). Entries are never removed; a record that fails a check
 *                is marked dead
 *   buffer       runs of records of one unit: [unit u32][bytes u32][records ...], written when full or at xu_flush
 *   scratch      one record (XU_MAX_RECORD) read from a file without a mapping; also the scan's chunk
 * Every multi-byte value in a file is little-endian, read and written byte by byte (no alignment or aliasing
 * assumptions; the compiler merges them). Original work for qembian. */
#include <stdint.h>

#include "xu.h"

#define HDR_MAGIC 0x00554c58u	/* "XLU\0" */
#define REC_MAGIC 0x31525558u	/* "XUR1" */
#define IDX_DEAD 1u
#define NO_RUN 0xffffffffu
#define FILE_LIMIT 0xffffffffull	/* index offsets are 32-bit */

_Static_assert(sizeof(xb_fault_entry) == 16 && sizeof(xb_exit_site) == 16, "record layout (unit/README.md)");

enum { U_NEED_HEADER = 1, U_TRUNC = 2, U_BROKEN = 4, U_PAD = 8, U_CUT = 0x100,
       U_HAD_RH = 16, U_HAD_WH = 32	/* a handle the LRU closed: opening it again is a reopen */
};
#define NIL 0xffffffffu

typedef struct xu_entry {
	uint32_t key;
	uint16_t unit;
	uint16_t flags;		/* IDX_DEAD */
	uint32_t off;
	uint32_t len;		/* 0 = empty slot */
} xu_entry;

typedef struct xu_unit_s {
	xl_code_id id;
	int64_t rh, wh;		/* read / append handles (-1 = not open) */
	uint64_t fsize;		/* bytes in the file: as found + what this run wrote (0 after a decision to truncate) */
	uint64_t lend;		/* the file offset the next appended record gets */
	uint64_t pad;		/* zero bytes to write before the first record (U_PAD: the file ended unaligned) */
	const uint8_t *map;	/* the file as mapped at open (0 = none) */
	uint64_t map_size;
	uint32_t state;		/* U_* */
	uint32_t reopts;	/* the emitter options its records carry (XU_RELOC_EOPTS for a relocatable unit) */
	uint32_t lprev, lnext;	/* the LRU list of units holding a handle (NIL = none; head = most recently used) */
	uint32_t spare;
	uint64_t cut;		/* U_CUT: the file's size on disk; fsize is its last good record's end, the size it gets */
} xu_unit_s;

struct xu_cache {
	const xl_host *h;
	const xb_backend *be;
	uint64_t build_id;
	uint32_t eopts, tag, behash;
	uint32_t ibits, nentries, entries_max;
	uint32_t max_files, nunits, ubits;
	uint32_t bufsize, bufused, run;	/* run: offset of the open run's header in buf (NO_RUN) */
	uint64_t chunk_off;		/* the scan's chunk in scratch (chunk_len 0 = none) */
	uint32_t chunk_len;
	uint32_t open_max, nopen;	/* store handles: the budget, open now */
	uint32_t lru_head, lru_tail;	/* unit indexes (NIL = empty) */
	uint32_t spare;
	xu_entry *index;
	xu_unit_s *units;
	uint16_t *uhash;		/* unit index + 1 (0 = empty) */
	uint8_t *buf;
	uint8_t *scratch;
	xu_counters ct;
};

/* ------------------------------------------------------------------ small helpers */

static uint32_t rd32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t rd64(const uint8_t *p)
{
	return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32;
}

static void wr32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

static void wr64(uint8_t *p, uint64_t v)
{
	wr32(p, (uint32_t)v);
	wr32(p + 4, (uint32_t)(v >> 32));
}

static void copy_bytes(uint8_t *d, const uint8_t *s, uint32_t n)
{
	volatile uint8_t *v = d;	/* volatile: never turned into a memcpy call */
	for (uint32_t i = 0; i < n; i++)
		v[i] = s[i];
}

static void zero(void *p, uint64_t n)
{
	volatile uint8_t *b = p;
	for (uint64_t i = 0; i < n; i++)
		b[i] = 0;
}

static uint64_t align_up(uint64_t v, uint64_t a)
{
	return (v + a - 1u) & ~(a - 1u);
}

static uint32_t ilog2_ceil(uint32_t v)
{
	uint32_t b = 0;
	while ((1u << b) < v)
		b++;
	return b;
}

uint64_t xu_checksum(const uint8_t *p, uint64_t n)
{
	/* every step is a bijection of h for a fixed word and of the word for a fixed h, so a record that differs in one
	 * 8-byte word always gets another sum; several damaged words collide with probability ~2^-64 [inferred] */
	uint64_t h = 0x9e3779b97f4a7c15ull ^ n;
	for (uint64_t i = 0; i + 8u <= n; i += 8u) {
		h = (h ^ rd64(p + i)) * 0xbf58476d1ce4e5b9ull;
		h ^= h >> 29;
	}
	h *= 0x94d049bb133111ebull;
	return h ^ (h >> 32);
}

static uint32_t fnv(const char *s)
{
	uint32_t h = 2166136261u;
	for (; s && *s; s++)
		h = (h ^ (uint8_t)*s) * 16777619u;
	return h;
}

static uint32_t mix32(uint64_t v)
{
	v ^= v >> 33;
	v *= 0xff51afd7ed558ccdull;
	v ^= v >> 33;
	return (uint32_t)v;
}

/* the back end's identity in a unit: its name and the version of the code it emits */
static uint32_t behash_of(const xb_backend *be)
{
	return fnv(be->name) ^ be->code_version * 0x9e3779b1u;
}

static uint32_t tag_of(uint32_t behash, uint64_t build_id, uint32_t eopts)
{
	return mix32((uint64_t)XU_FORMAT_VERSION << 56 ^ (uint64_t)behash << 24 ^ build_id ^ (uint64_t)eopts << 48 ^
	             mix32(build_id >> 32));
}

/* the same unit: a relocatable module is its file (wherever it is loaded now), a fixed one its bytes at its address */
static int id_eq(const xl_code_id *a, const xl_code_id *b)
{
	if (a->size != b->size || a->kind != b->kind || a->flags != b->flags || a->id[0] != b->id[0] || a->id[1] != b->id[1])
		return 0;
	return XU_RELOCATABLE(a) ? a->data_size == b->data_size : a->base == b->base;
}

static void id_copy(xl_code_id *d, const xl_code_id *s)
{
	d->base = s->base;
	d->size = s->size;
	d->kind = s->kind;
	d->flags = s->flags;
	d->id[0] = s->id[0];
	d->id[1] = s->id[1];
	d->data_base = s->data_base;
	d->data_size = s->data_size;
}

/* the index slot of (unit, key): the unit is mixed in, so the many relocatable units whose keys are small offsets do not
 * pile up on the same slots */
static uint32_t key_hash(uint32_t key, uint32_t unit, uint32_t bits)
{
	return mix32((uint64_t)unit << 32 | key) >> (32u - bits);
}

static uint64_t record_len(uint32_t gb, uint32_t code, uint32_t nf, uint32_t ns, uint32_t nr)
{
	return align_up((uint64_t)XU_RECORD_HEAD + align_up(gb, 4) + code + 16ull * nf + 16ull * ns + 8ull * nr, 8) + 8u;
}

/* ------------------------------------------------------------------ parameters and memory */

static int params_ok(const xu_params *p)
{
	if (!p || !p->host || !p->backend || !p->backend->relocate)
		return 0;
	if (p->index_bits && (p->index_bits < 12u || p->index_bits > 24u))
		return 0;
	if (p->max_files > 32768u)
		return 0;
	if (p->buffer_bytes && p->buffer_bytes < XU_MAX_RECORD + 8u)
		return 0;
	if (p->open_max > 65536u)
		return 0;
	const xl_host *h = p->host;
	return h->store_open && h->store_size && h->store_read && h->store_append && h->store_close;
}

static uint32_t ibits_of(const xu_params *p) { return p->index_bits ? p->index_bits : 19u; }
static uint32_t files_of(const xu_params *p) { return p->max_files ? p->max_files : 1024u; }
static uint32_t buf_of(const xu_params *p) { return p->buffer_bytes ? (p->buffer_bytes + 7u) & ~7u : 256u * 1024u; }
static uint32_t ubits_of(const xu_params *p) { return ilog2_ceil(2u * files_of(p)); }

static uint64_t layout(const xu_params *p, uint64_t *off)
{
	uint64_t o = align_up(sizeof(struct xu_cache), 16);
	off[0] = o; o = align_up(o + (sizeof(xu_entry) << ibits_of(p)), 16);
	off[1] = o; o = align_up(o + sizeof(xu_unit_s) * files_of(p), 16);
	off[2] = o; o = align_up(o + (2ull << ubits_of(p)), 16);
	off[3] = o; o = align_up(o + buf_of(p), 16);
	off[4] = o; o = align_up(o + XU_MAX_RECORD, 16);
	return o;
}

uint64_t xu_size(const xu_params *p)
{
	uint64_t off[5];
	return params_ok(p) ? layout(p, off) : 0;
}

xu_status xu_init(void *mem, uint64_t size, const xu_params *p, xu_cache **out)
{
	uint64_t off[5];
	if (!params_ok(p) || !out || !mem || ((uintptr_t)mem & 15u) || size < layout(p, off))
		return XU_BAD;
	uint8_t *base = mem;
	xu_cache *c = mem;
	zero(c, sizeof *c);
	c->h = p->host;
	c->be = p->backend;
	c->build_id = p->build_id;
	c->eopts = p->eopts;
	c->behash = behash_of(p->backend);
	c->tag = tag_of(c->behash, c->build_id, c->eopts);
	c->ibits = ibits_of(p);
	c->entries_max = (1u << c->ibits) - (1u << c->ibits) / 8u;	/* 7/8 full at most: probes stay short */
	c->max_files = files_of(p);
	c->ubits = ubits_of(p);
	c->bufsize = buf_of(p);
	c->run = NO_RUN;
	c->open_max = !p->open_max ? XU_OPEN_MAX_DEFAULT : p->open_max < 2u ? 2u : p->open_max;
	c->lru_head = c->lru_tail = NIL;
	c->index = (xu_entry *)(void *)(base + off[0]);
	c->units = (xu_unit_s *)(void *)(base + off[1]);
	c->uhash = (uint16_t *)(void *)(base + off[2]);
	c->buf = base + off[3];
	c->scratch = base + off[4];
	zero(c->index, sizeof(xu_entry) << c->ibits);
	zero(c->uhash, 2ull << c->ubits);
	*out = c;
	return XU_OK;
}

const xu_counters *xu_counters_of(const xu_cache *c)
{
	return &c->ct;
}

/* ------------------------------------------------------------------ names and headers */

static char *hex(char *p, uint64_t v, uint32_t digits)
{
	for (uint32_t i = 0; i < digits; i++)
		p[i] = "0123456789abcdef"[(v >> (4u * (digits - 1u - i))) & 15u];
	return p + digits;
}

/* "<id 32 hex>-<base 8 hex | rel>-v<format 2>-o<eopts 8>-c<code version 8>-b<build id 16>-h<back end hash 8>.xu": every
 * part of the configuration spelled out (before P4b a 32-bit mix of them: XR_OPT_LAZY on and off gave one name, so
 * switching it emptied the other's files as foreign) */
static uint32_t name_of(const xb_backend *be, uint64_t build_id, uint32_t eopts, const xl_code_id *id, char *buf,
                        uint32_t size)
{
	if (!buf || size < 97u)
		return 0;
	char *p = buf;
	p = hex(p, id->id[0], 16);
	p = hex(p, id->id[1], 16);
	*p++ = '-';
	if (XU_RELOCATABLE(id)) {
		*p++ = 'r';
		*p++ = 'e';
		*p++ = 'l';
	} else {
		p = hex(p, id->base, 8);
	}
	*p++ = '-';
	*p++ = 'v';
	p = hex(p, XU_FORMAT_VERSION, 2);
	*p++ = '-';
	*p++ = 'o';
	p = hex(p, eopts, 8);
	*p++ = '-';
	*p++ = 'c';
	p = hex(p, be->code_version, 8);
	*p++ = '-';
	*p++ = 'b';
	p = hex(p, build_id, 16);
	*p++ = '-';
	*p++ = 'h';
	p = hex(p, fnv(be->name), 8);
	*p++ = '.';
	*p++ = 'x';
	*p++ = 'u';
	*p = 0;
	return (uint32_t)(p - buf);
}

uint32_t xu_name(const xu_params *p, const xl_code_id *id, char *buf, uint32_t size)
{
	if (!p || !p->backend || !id)
		return 0;
	return name_of(p->backend, p->build_id, p->eopts, id, buf, size);
}

static uint32_t uname(const xu_cache *c, const xl_code_id *id, char *buf, uint32_t size)
{
	return name_of(c->be, c->build_id, c->eopts, id, buf, size);
}

static void header_build(const xu_cache *c, const xl_code_id *id, uint8_t *h)
{
	zero(h, XU_HEADER_BYTES);
	wr32(h + 0, HDR_MAGIC);
	wr32(h + 4, XU_FORMAT_VERSION);
	wr32(h + 8, XU_HEADER_BYTES);
	wr32(h + 12, c->tag);
	wr64(h + 16, c->build_id);
	wr32(h + 24, c->behash);
	wr32(h + 28, c->eopts);
	wr32(h + 32, XU_RELOCATABLE(id) ? 0u : id->base);	/* a relocatable unit has no base of its own */
	wr32(h + 36, id->size);
	wr32(h + 40, id->kind);
	wr32(h + 44, id->flags);
	wr64(h + 48, id->id[0]);
	wr64(h + 56, id->id[1]);
	wr32(h + 64, XU_RELOCATABLE(id) ? id->data_size : 0u);
	wr64(h + 72, xu_checksum(h, 72));
}

static int header_ok(const xu_cache *c, const xl_code_id *id, const uint8_t *h)
{
	return rd32(h) == HDR_MAGIC && rd32(h + 4) == XU_FORMAT_VERSION && rd32(h + 8) == XU_HEADER_BYTES &&
	       rd32(h + 12) == c->tag && rd64(h + 16) == c->build_id && rd32(h + 24) == c->behash &&
	       rd32(h + 28) == c->eopts && rd32(h + 32) == (XU_RELOCATABLE(id) ? 0u : id->base) &&
	       rd32(h + 36) == id->size && rd32(h + 40) == id->kind && rd32(h + 44) == id->flags &&
	       rd64(h + 48) == id->id[0] && rd64(h + 56) == id->id[1] &&
	       rd32(h + 64) == (XU_RELOCATABLE(id) ? id->data_size : 0u) && rd32(h + 68) == 0 &&
	       rd64(h + 72) == xu_checksum(h, 72);
}

/* ------------------------------------------------------------------ index */

static void index_add(xu_cache *c, uint32_t key, uint32_t u, uint64_t off, uint32_t len)
{
	if (c->nentries >= c->entries_max || off > FILE_LIMIT) {
		c->ct.full++;
		return;
	}
	uint32_t mask = (1u << c->ibits) - 1u;
	for (uint32_t i = key_hash(key, u, c->ibits);; i = (i + 1u) & mask) {
		xu_entry *e = &c->index[i];
		if (e->len)
			continue;
		e->key = key;
		e->unit = (uint16_t)u;
		e->flags = 0;
		e->off = (uint32_t)off;
		e->len = len;
		c->nentries++;
		return;
	}
}

/* ------------------------------------------------------------------ reading a unit */

/* ------------------------------------------------------------------ store handles (P4b: a bounded LRU) */

static void lru_unlink(xu_cache *c, uint32_t ui)
{
	xu_unit_s *u = &c->units[ui];
	if (u->lprev != NIL)
		c->units[u->lprev].lnext = u->lnext;
	else if (c->lru_head == ui)
		c->lru_head = u->lnext;
	else
		return;		/* not on the list */
	if (u->lnext != NIL)
		c->units[u->lnext].lprev = u->lprev;
	else
		c->lru_tail = u->lprev;
	u->lprev = u->lnext = NIL;
}

/* unit ui was used: the head of the list (when it holds a handle) */
static void lru_touch(xu_cache *c, uint32_t ui)
{
	xu_unit_s *u = &c->units[ui];
	if (u->rh < 0 && u->wh < 0) {
		lru_unlink(c, ui);
		return;
	}
	if (c->lru_head == ui)
		return;
	lru_unlink(c, ui);
	u->lnext = c->lru_head;
	u->lprev = NIL;
	if (c->lru_head != NIL)
		c->units[c->lru_head].lprev = ui;
	c->lru_head = ui;
	if (c->lru_tail == NIL)
		c->lru_tail = ui;
}

static void close_handles(xu_cache *c, uint32_t ui, int evicted)
{
	xu_unit_s *u = &c->units[ui];
	if (u->rh >= 0) {
		c->h->store_close(c->h->user, u->rh);
		u->rh = -1;
		c->nopen--;
		if (evicted) {
			u->state |= U_HAD_RH;
			c->ct.handle_closes++;
		}
	}
	if (u->wh >= 0) {
		c->h->store_close(c->h->user, u->wh);
		u->wh = -1;
		c->nopen--;
		if (evicted) {
			u->state |= U_HAD_WH;
			c->ct.handle_closes++;
		}
	}
	lru_unlink(c, ui);
}

/* a store handle for unit ui (flags XL_STORE_*): the least recently used units' handles are closed first while the
 * budget is spent (never ui's own); < 0 = the store refused */
static int64_t open_handle(xu_cache *c, uint32_t ui, uint32_t flags)
{
	while (c->nopen >= c->open_max && c->lru_tail != NIL && c->lru_tail != ui)
		close_handles(c, c->lru_tail, 1);
	while (c->nopen >= c->open_max && c->lru_tail == ui && c->lru_head != ui) {
		/* ui is the oldest: close the one before it (the list has another unit) */
		close_handles(c, c->units[ui].lprev, 1);
	}
	char name[XU_NAME_MAX];
	if (!uname(c, &c->units[ui].id, name, sizeof name))
		return -1;
	int64_t h = c->h->store_open(c->h->user, name, flags);
	if (h >= 0) {
		xu_unit_s *u = &c->units[ui];
		uint32_t had = (flags & XL_STORE_WRITE) ? U_HAD_WH : U_HAD_RH;
		if (u->state & had) {
			c->ct.reopens++;
			u->state &= ~had;
		}
		c->nopen++;
	}
	return h;
}

static int ensure_rh(xu_cache *c, xu_unit_s *u)
{
	uint32_t ui = (uint32_t)(u - c->units);
	if (u->rh < 0)
		u->rh = open_handle(c, ui, XL_STORE_READ);
	lru_touch(c, ui);
	return u->rh >= 0;
}

/* n bytes of the file at off for the scan: the mapping or a chunk read into scratch; 0 = not available */
static const uint8_t *scan_at(xu_cache *c, xu_unit_s *u, uint64_t off, uint32_t n)
{
	if (u->map && off + n <= u->map_size)
		return u->map + off;
	if (c->chunk_len && off >= c->chunk_off && off + n <= c->chunk_off + c->chunk_len)
		return c->scratch + (off - c->chunk_off);
	uint64_t want = u->fsize - off;
	if (want > XU_MAX_RECORD)
		want = XU_MAX_RECORD;
	c->chunk_len = 0;
	if (want < n || !ensure_rh(c, u))
		return 0;
	int64_t got = c->h->store_read(c->h->user, u->rh, off, c->scratch, (uint32_t)want);
	if (got < (int64_t)n)
		return 0;
	c->chunk_off = off;
	c->chunk_len = (uint32_t)got;
	return c->scratch;
}

/* index every record of a unit whose header checked: a record header that makes no sense starts a resync (8-byte
 * steps to the next record magic; a false match is caught by the record's checksum when it is used) */
static uint64_t scan(xu_cache *c, uint32_t ui)
{
	xu_unit_s *u = &c->units[ui];
	uint64_t o = XU_HEADER_BYTES, good_end = XU_HEADER_BYTES;	/* the end of the last good record */
	int lost = 0;
	while (o + XU_RECORD_HEAD + 8u <= u->fsize && o <= FILE_LIMIT) {
		const uint8_t *r = scan_at(c, u, o, XU_RECORD_HEAD);
		if (!r)
			break;
		uint32_t len = rd32(r + 4), key = rd32(r + 8);	/* r may be replaced by the reads below */
		int ok = rd32(r) == REC_MAGIC && len >= XU_RECORD_HEAD + 8u && len <= XU_MAX_RECORD && !(len & 7u) &&
		         o + len <= u->fsize;
		if (ok && o + len < u->fsize) {
			/* the next record must start where this one ends; if not, this one may be the cut-off remains of a
			 * crashed append that later appends (after padding) overlap: only its checksum can tell */
			const uint8_t *nx = scan_at(c, u, o + len, 4);
			if (!nx || rd32(nx) != REC_MAGIC) {
				const uint8_t *whole = scan_at(c, u, o, len);
				ok = whole && rd64(whole + len - 8u) == xu_checksum(whole, len - 8u);
			}
		}
		if (ok) {
			index_add(c, key, ui, o, len);
			o += len;
			good_end = o;
			lost = 0;
			continue;
		}
		if (!lost)
			c->ct.bad_records++;
		lost = 1;
		o += 8u;
	}
	c->chunk_len = 0;
	return o > FILE_LIMIT ? u->fsize : good_end;	/* past the 4 GB limit: nothing indexed there, nothing cut */
}

static uint32_t uslot(const xu_cache *c, const xl_code_id *id)
{
	return mix32(id->id[0] ^ (id->id[1] * 0x9e3779b97f4a7c15ull) ^ (XU_RELOCATABLE(id) ? 0u : id->base)) &
	       ((1u << c->ubits) - 1u);
}

int32_t xu_unit(xu_cache *c, const xl_code_id *id)
{
	if (!c || !id)
		return -1;
	uint32_t mask = (1u << c->ubits) - 1u, i = uslot(c, id);
	for (;; i = (i + 1u) & mask) {
		uint16_t v = c->uhash[i];
		if (!v)
			break;
		if (id_eq(&c->units[v - 1u].id, id))
			return (int32_t)(v - 1u);
	}
	if (c->nunits >= c->max_files) {
		c->ct.full++;
		return -1;
	}
	uint32_t ui = c->nunits++;
	xu_unit_s *u = &c->units[ui];
	zero(u, sizeof *u);
	id_copy(&u->id, id);
	u->rh = u->wh = -1;
	u->lprev = u->lnext = NIL;
	u->reopts = XU_RELOCATABLE(id) ? XU_RELOC_EOPTS(c->eopts) : c->eopts;
	c->uhash[i] = (uint16_t)(ui + 1u);
	c->ct.files++;
	u->rh = open_handle(c, ui, XL_STORE_READ);
	lru_touch(c, ui);
	int64_t size = u->rh >= 0 ? c->h->store_size(c->h->user, u->rh) : 0;
	int good = 0;
	if (u->rh >= 0 && size >= (int64_t)XU_HEADER_BYTES) {
		u->fsize = (uint64_t)size;
		if (c->h->store_map) {
			uint64_t ms = 0;
			const void *mp = c->h->store_map(c->h->user, u->rh, &ms);
			if (mp) {
				u->map = mp;
				u->map_size = ms < u->fsize ? ms : u->fsize;
			}
		}
		const uint8_t *h = scan_at(c, u, 0, XU_HEADER_BYTES);
		good = h && header_ok(c, id, h);
		c->chunk_len = 0;
	}
	if (good) {
		uint64_t good_end = scan(c, ui);
		if (good_end < u->fsize && c->h->store_cut) {
			/* a cut tail (a crash in an append, or bytes no record claims): the first write cuts the file at the last
			 * good record, so the remains are not skipped and counted again at every run */
			c->ct.cut_tails++;
			u->state |= U_CUT;
			u->cut = u->fsize;
			u->fsize = good_end;
			if (u->map_size > good_end)
				u->map_size = good_end;
		}
		u->lend = align_up(u->fsize, 8);
		u->pad = u->lend - u->fsize;
		if (u->pad)
			u->state |= U_PAD;
	} else {
		if (u->rh >= 0 && size != 0) {	/* damaged, foreign or unreadable: started again at the first write */
			c->ct.bad_files++;
			u->state |= U_TRUNC;
		}
		u->state |= U_NEED_HEADER;
		u->fsize = 0;
		u->map = 0;
		u->map_size = 0;
		u->lend = XU_HEADER_BYTES;
	}
	return (int32_t)ui;
}

/* check a record of len bytes at p for key (the file format's checks; the guest bytes are rt's) */
static int record_ok(const xu_unit_s *u, const uint8_t *p, uint32_t len, uint32_t key, xu_record *out)
{
	if (len < XU_RECORD_HEAD + 8u || (len & 7u) || rd32(p) != REC_MAGIC || rd32(p + 4) != len || rd32(p + 8) != key)
		return 0;
	if (rd64(p + len - 8u) != xu_checksum(p, len - 8u))
		return 0;
	uint32_t gend = rd32(p + 12), code = rd32(p + 16), nf = rd32(p + 20) & 0xffffu, ns = rd32(p + 20) >> 16;
	uint32_t nr = rd32(p + 32), rbase = rd32(p + 36), rdbase = rd32(p + 40);
	uint32_t pc = key & ~1u, ckey = rd32(p + 44), clen = ((rd32(p + 28) >> 8) & 0xffu) * 2u;
	if (rd32(p + 24) != u->reopts || gend <= pc || gend - pc > XU_MAX_GUEST || !code || (code & 3u) ||
	    code > XU_MAX_RECORD || nr > XU_MAX_RECORD / 8u || (!clen && ckey) || clen > XU_MAX_GUEST ||
	    record_len(gend - pc + clen, code, nf, ns, nr) != len)
		return 0;
	/* a fixed unit's records hold their own addresses: no relocations, made at the unit's base */
	if (!XU_RELOCATABLE(&u->id) && (nr || rbase != u->id.base))
		return 0;
	uint32_t o_code = XU_RECORD_HEAD + (uint32_t)align_up(gend - pc + clen, 4);
	uint32_t o_faults = o_code + code, o_sites = o_faults + 16u * nf;
	const xb_fault_entry *f = (const xb_fault_entry *)(const void *)(p + o_faults);
	for (uint32_t k = 0; k < nf; k++)
		if (f[k].host_off >= code || (f[k].host_off & 3u) || (k && f[k].host_off < f[k - 1u].host_off))
			return 0;
	const xb_exit_site *s = (const xb_exit_site *)(const void *)(p + o_sites);
	for (uint32_t k = 0; k < ns; k++) {
		uint32_t w = s[k].kind == XB_SITE_IC ? 8u : 4u;
		if (s[k].kind > XB_SITE_EXIT_BACK || (s[k].host_off & (w - 1u)) || s[k].host_off + w > code ||
		    s[k].stub_off >= code || (s[k].stub_off & 3u))
			return 0;
	}
	/* relocations in increasing order, none overlapping another (the emitter lists them as it emits): no word is
	 * moved twice */
	const xb_reloc *rl = (const xb_reloc *)(const void *)(p + o_sites + 16u * ns);
	for (uint32_t k = 0, next = 0; k < nr; k++) {
		uint32_t w = rl[k].form == XB_RELOC_MOVW ? 8u : 4u;
		if (rl[k].form > XB_RELOC_WORD || rl[k].kind > XB_RELOC_DATA || rl[k].pad || (rl[k].host_off & 3u) ||
		    rl[k].host_off < next || rl[k].host_off > code || code - rl[k].host_off < w)
			return 0;
		next = rl[k].host_off + w;
	}
	out->key = key;
	out->gend = gend;
	out->eopts = u->reopts;
	out->rbase = rbase;
	out->rdbase = rdbase;
	out->nrelocs = nr;
	out->relocs = rl;
	out->code_size = code;
	out->nfaults = nf;
	out->nsites = ns;
	out->meta = rd32(p + 28);
	out->ckey = ckey;
	out->clen = clen;
	out->guest = p + XU_RECORD_HEAD;
	out->code = p + o_code;
	out->faults = f;
	out->sites = s;
	return 1;
}

xu_status xu_find(xu_cache *c, int32_t ui, uint32_t key, uint32_t *it, xu_record *out)
{
	if (!c || ui < 0 || (uint32_t)ui >= c->nunits || !it || !out)
		return XU_NONE;
	uint32_t mask = (1u << c->ibits) - 1u, h = key_hash(key, (uint32_t)ui, c->ibits);
	while (*it <= mask) {
		xu_entry *e = &c->index[(h + *it) & mask];
		(*it)++;
		if (!e->len)
			return XU_NONE;	/* the end of the probe sequence */
		if (e->key != key || e->unit != (uint32_t)ui || (e->flags & IDX_DEAD))
			continue;
		xu_unit_s *u = &c->units[ui];
		if ((uint64_t)e->off + e->len > u->fsize)
			xu_flush(c);	/* appended this run, still in the buffer */
		const uint8_t *p = 0;
		if ((uint64_t)e->off + e->len <= u->fsize) {
			if (u->map && (uint64_t)e->off + e->len <= u->map_size)
				p = u->map + e->off;
			else if (ensure_rh(c, u) &&
			         c->h->store_read(c->h->user, u->rh, e->off, c->scratch, e->len) == (int64_t)e->len)
				p = c->scratch;
		}
		c->chunk_len = 0;
		if (p && record_ok(u, p, e->len, key, out))
			return XU_OK;
		e->flags |= IDX_DEAD;
		c->ct.bad_records++;
	}
	return XU_NONE;
}

/* ------------------------------------------------------------------ writing */

static void broken(xu_cache *c, xu_unit_s *u)
{
	u->state |= U_BROKEN;
	c->ct.write_errors++;
}

static int put(xu_cache *c, xu_unit_s *u, const void *p, uint32_t n)
{
	if (c->h->store_append(c->h->user, u->wh, p, n) != (int64_t)n) {
		broken(c, u);
		return 0;
	}
	u->fsize += n;
	return 1;
}

static void write_run(xu_cache *c, xu_unit_s *u, const uint8_t *p, uint32_t n)
{
	if (u->state & U_BROKEN)
		return;
	uint32_t ui = (uint32_t)(u - c->units);
	lru_touch(c, ui);
	if (u->wh < 0) {
		uint32_t fl = XL_STORE_WRITE | ((u->state & U_TRUNC) ? XL_STORE_TRUNC : 0u);
		u->wh = open_handle(c, ui, fl);
		lru_touch(c, ui);
		if (u->wh < 0) {
			broken(c, u);
			return;
		}
		u->state &= ~(uint32_t)U_TRUNC;
		/* another writer (a second phone on one store) appended since we looked: our offsets are wrong [doubt] */
		if (c->h->store_size(c->h->user, u->wh) != (int64_t)((u->state & U_CUT) ? u->cut : u->fsize)) {
			broken(c, u);
			return;
		}
		if (u->state & U_CUT) {
			if (c->h->store_cut(c->h->user, u->wh, u->fsize) < 0) {
				broken(c, u);
				return;
			}
			u->state &= ~(uint32_t)U_CUT;
		}
	}
	if (u->state & U_NEED_HEADER) {
		uint8_t h[XU_HEADER_BYTES];
		header_build(c, &u->id, h);
		if (!put(c, u, h, XU_HEADER_BYTES))
			return;
		u->state &= ~(uint32_t)U_NEED_HEADER;
	}
	if (u->state & U_PAD) {
		uint8_t z[8] = { 0 };
		if (!put(c, u, z, (uint32_t)u->pad))
			return;
		u->state &= ~(uint32_t)U_PAD;
	}
	put(c, u, p, n);
}

xu_status xu_flush(xu_cache *c)
{
	if (!c)
		return XU_BAD;
	uint64_t errs = c->ct.write_errors;
	for (uint32_t o = 0; o + 8u <= c->bufused;) {
		uint32_t ui = rd32(c->buf + o), n = rd32(c->buf + o + 4u);
		if (ui < c->nunits)
			write_run(c, &c->units[ui], c->buf + o + 8u, n);
		o += 8u + n;
	}
	c->bufused = 0;
	c->run = NO_RUN;
	return c->ct.write_errors == errs ? XU_OK : XU_IO;
}

xu_status xu_append(xu_cache *c, int32_t ui, const xu_record *r)
{
	if (!c || ui < 0 || (uint32_t)ui >= c->nunits || !r)
		return XU_BAD;
	xu_unit_s *u = &c->units[ui];
	if (u->state & U_BROKEN)
		return XU_IO;
	uint32_t pc = r->key & ~1u;
	if (r->clen > XU_MAX_GUEST || (r->clen & 1u) || ((r->meta >> 8) & 0xffu) || (!r->clen && r->ckey))
		return XU_BAD;
	if (r->gend <= pc || r->gend - pc > XU_MAX_GUEST || !r->code_size || (r->code_size & 3u) || r->nfaults > 0xffffu ||
	    r->nsites > 0xffffu || r->eopts != u->reopts || r->nrelocs > XU_MAX_RECORD / 8u ||
	    (r->nrelocs && !r->relocs) || (!XU_RELOCATABLE(&u->id) && (r->nrelocs || r->rbase != u->id.base)))
		return XU_BAD;
	uint32_t gb = r->gend - pc + r->clen;	/* the main range's bytes, then the callee's */
	uint64_t len = record_len(gb, r->code_size, r->nfaults, r->nsites, r->nrelocs);
	if (len > XU_MAX_RECORD || u->lend + len > FILE_LIMIT) {
		c->ct.full++;
		return XU_FULL;
	}
	int new_run = c->run == NO_RUN || rd32(c->buf + c->run) != (uint32_t)ui;
	if (c->bufused + len + (new_run ? 8u : 0u) > c->bufsize) {
		xu_flush(c);
		new_run = 1;
		if (u->state & U_BROKEN)
			return XU_IO;
	}
	uint32_t at = c->bufused;
	if (new_run) {
		wr32(c->buf + at, (uint32_t)ui);
		wr32(c->buf + at + 4u, 0);
		at += 8u;
	}
	uint8_t *p = c->buf + at;
	zero(p, len);
	wr32(p + 0, REC_MAGIC);
	wr32(p + 4, (uint32_t)len);
	wr32(p + 8, r->key);
	wr32(p + 12, r->gend);
	wr32(p + 16, r->code_size);
	wr32(p + 20, r->nfaults | r->nsites << 16);
	wr32(p + 24, u->reopts);
	wr32(p + 28, r->meta | (r->clen / 2u) << 8);
	wr32(p + 32, r->nrelocs);
	wr32(p + 36, r->rbase);
	wr32(p + 40, r->rdbase);
	wr32(p + 44, r->ckey);
	copy_bytes(p + XU_RECORD_HEAD, r->guest, gb);
	uint32_t o_code = XU_RECORD_HEAD + (uint32_t)align_up(gb, 4);
	uint8_t *code = p + o_code;
	copy_bytes(code, r->code, r->code_size);
	copy_bytes(code + r->code_size, (const uint8_t *)r->faults, 16u * r->nfaults);
	copy_bytes(code + r->code_size + 16u * r->nfaults, (const uint8_t *)r->sites, 16u * r->nsites);
	copy_bytes(code + r->code_size + 16u * r->nfaults + 16u * r->nsites, (const uint8_t *)r->relocs, 8u * r->nrelocs);
	/* the canonical form: nothing that depends on where the block was in this run's cache (unit/README.md) */
	for (uint32_t k = 0; k < r->nsites; k++)
		if (c->be->relocate(code, r->code_size, &r->sites[k], 0, 0) != XB_OK) {
			c->ct.bad_records++;
			return XU_BAD;	/* nothing committed: bufused unchanged */
		}
	wr64(p + len - 8u, xu_checksum(p, len - 8u));
	if (new_run)
		c->run = c->bufused;
	wr32(c->buf + c->run + 4u, rd32(c->buf + c->run + 4u) + (uint32_t)len);
	c->bufused = at + (uint32_t)len;
	index_add(c, r->key, (uint32_t)ui, u->lend, (uint32_t)len);
	u->lend += len;
	c->ct.appends++;
	c->ct.append_bytes += len;
	return XU_OK;
}

void xu_fini(xu_cache *c)
{
	if (!c)
		return;
	xu_flush(c);
	for (uint32_t i = 0; i < c->nunits; i++)
		close_handles(c, i, 0);
}
