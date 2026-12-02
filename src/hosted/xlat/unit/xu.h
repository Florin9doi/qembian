/* xu.h: translation units, the persistent half of the translation cache (module unit, prefix xu_; hosted-arm64 plan 5.2,
 * 6; P4). The module's only public header. A *unit* is the file of one code module (an xl_code_id: a ROM module or a
 * RAM-loaded image at one address) for one translator configuration (format version, build id, back end, emitter
 * options): a header, then self-delimiting records, one per translated block (guest key, the guest bytes it was made
 * from, host code in its unlinked, position-independent form, fault table, link sites), each with its own checksum.
 *
 * The module keeps the units of a run: a table of open units (by identity), an in-memory index guest key -> record
 * (filled when a unit is first opened), a write buffer of records not yet appended, and the files through xl_host's
 * store functions. It never trusts a record: rt asks for candidates (xu_find), each checked here (checksum, layout,
 * bounds), and rt checks the guest bytes against memory before using it.
 *
 * Graph (plan 5.8): backend (xb_a64.h: the record's fault/site types, the relocation hook) -> unit -> rt; the host
 * interface xl_host.h (rt/) for the store. C11, freestanding, no global mutable state, no libc. Original work for
 * qembian. Design, format and open doubts: unit/README.md. */
#ifndef XU_H
#define XU_H
#include <stdint.h>

#include "xl_host.h"
#include "xb_a64.h"

#define XU_FORMAT_VERSION 4u	/* bump on any change of the file format or of what a record means; 2: the record's
				   word at 28 is `meta` (speed round 2, lazy metadata); 3: P4b, relocatable units (record
				   head 48 bytes: relocations, the bases a record was made at; module-relative keys); 4: speed
				   round 3, an inlined callee (word 44 its key, meta bits 15:8 its length / 2, its bytes after
				   the main range's) */
#define XU_HEADER_BYTES 80u
#define XU_RECORD_HEAD 48u
#define XU_MAX_GUEST 256u	/* guest bytes of one block (64 instructions of 4 bytes) */
#define XU_MAX_RECORD (96u * 1024u)	/* a bigger block is not stored */
#define XU_NAME_MAX 112u	/* bytes of a unit's file name, the terminating 0 included (97 at most) */
#define XU_OPEN_MAX_DEFAULT 64u	/* unit file handles open at once when xu_params.open_max is 0 */

/* P4b: is a module's unit relocatable (records keyed by offsets from the module's base, moved at load)? */
#define XU_RELOCATABLE(id) (((id)->flags & XL_CODE_RELOCATABLE) != 0u)
/* the emitter options of a relocatable unit's blocks, from the run's (xu_params.eopts): no literal folding (pool words
 * are relocated by the guest's loader), every module-relative address listed (XB_OPT_RELOC) */
#define XU_RELOC_EOPTS(e) (((e) & ~(uint32_t)XB_OPT_LITERAL) | XB_OPT_RELOC)

typedef enum xu_status {
	XU_OK = 0,
	XU_NONE,		/* no (more) record / no unit */
	XU_BAD,			/* bad parameters, or a record that does not check */
	XU_FULL,		/* a table, the index or the buffer is full */
	XU_IO			/* a store function failed */
} xu_status;

typedef struct xu_params {
	const xl_host *host;		/* code_identity is the caller's; xu uses store_* */
	const xb_backend *backend;	/* its name and its relocate hook (the canonical form of stored code) */
	uint64_t build_id;		/* the translator build (0 = only the format version tells builds apart) */
	uint32_t eopts;			/* the emitter options (XB_OPT_*) every block of this run is made with */
	uint32_t index_bits;		/* index entries = 1 << index_bits (12 .. 24; 0 = 19) */
	uint32_t max_files;		/* units known in a run (the unit table: 1 .. 32768; 0 = 1024) */
	uint32_t buffer_bytes;		/* write buffer (>= XU_MAX_RECORD + 8; 0 = 256 KB) */
	uint32_t open_max;		/* P4b: store handles open at once (an LRU; 2 .. 65536, 1 counts as 2; 0 =
					   XU_OPEN_MAX_DEFAULT). Index entries stay in memory; a closed unit is opened again
					   on demand */
} xu_params;

/* counters (plain integers; the caller copies them into its own statistics) */
typedef struct xu_counters {
	uint64_t files;			/* units opened (an existing file or a new one) */
	uint64_t bad_files;		/* unit files with a damaged or foreign header (emptied and started again) */
	uint64_t bad_records;		/* records that failed a check here (checksum, layout, bounds): never used again */
	uint64_t appends, append_bytes;	/* records written to files (buffered first) */
	uint64_t write_errors;		/* store_open/append failures (the unit stops being written this run) */
	uint64_t full;			/* the unit table, the index or a file's 4 GB limit was full: not stored / not indexed */
	/* P4b */
	uint64_t reopens;		/* store handles opened again after the LRU closed them */
	uint64_t handle_closes;		/* store handles the LRU closed (the open-handle budget was reached) */
	/* 2026-12-02 */
	uint64_t cut_tails;		/* units found ending in a cut record (a crash during an append): with store_cut the
					   file is shortened to its last good record at the run's first write to it */
} xu_counters;

/* a record, decoded: pointers into the unit's mapping or the module's scratch buffer, valid until the next xu_ call.
 * Keys are the unit's: in a fixed unit guest addresses, in a relocatable one (XU_RELOCATABLE) offsets from the module's
 * code base (the index never depends on where the module is). Everything inside a record (code, fault entries' guest
 * pcs, sites' keys) is as emitted for code base rbase and data base rdbase: the loader adds the difference */
typedef struct xu_record {
	uint32_t key;			/* the unit key: guest pc | Thumb, or (relocatable) pc offset | Thumb */
	uint32_t gend;			/* guest end (exclusive), in the same space as key */
	uint32_t eopts;
	uint32_t code_size, nfaults, nsites;
	uint32_t meta;			/* what emitting the block again needs (rt's lazy metadata): instruction bytes / 2 in bits
					   7:0, the literal window's length (0 = none) in bits 31:16 */
	const uint8_t *guest;		/* the guest bytes [pc, gend) the block was made from, then the callee's (clen) */
	const uint8_t *code;		/* host code, unlinked, inline caches in the canonical form (relocate(.., 0)) */
	const xb_fault_entry *faults;
	const xb_exit_site *sites;
	/* P4b */
	uint32_t rbase, rdbase;		/* the code and data bases the record was made at (fixed unit: rbase = its base) */
	uint32_t nrelocs;
	const xb_reloc *relocs;		/* module-relative guest addresses in the code (XB_OPT_RELOC) */
	/* speed round 3 (XB_OPT_CTRACE): the callee the block inlined, in the key's space (clen 0 = none; stored as meta
	 * bits 15:8 = clen / 2) */
	uint32_t ckey, clen;
} xu_record;

typedef struct xu_cache xu_cache;	/* opaque; lives in the caller's memory */

/* bytes of caller memory for parameters p (0: bad parameters) */
uint64_t xu_size(const xu_params *p);
/* build the unit cache in mem[0, size) (16-aligned) */
xu_status xu_init(void *mem, uint64_t size, const xu_params *p, xu_cache **out);
/* write the buffer out and close every file */
void xu_fini(xu_cache *c);
const xu_counters *xu_counters_of(const xu_cache *c);

/* the unit of a code module, opened (and indexed) on first use; -1 = none (the table is full). A relocatable module
 * (XU_RELOCATABLE) is found by its file identity whatever its base */
int32_t xu_unit(xu_cache *c, const xl_code_id *id);
/* the next candidate record of unit u for key (*it = 0 to start). XU_OK: *out is a record that passed every check of
 * the file format; XU_NONE: no more. Records that fail are counted (bad_records) and never offered again */
xu_status xu_find(xu_cache *c, int32_t u, uint32_t key, uint32_t *it, xu_record *out);
/* add a block to unit u (buffered; the buffer is written when full or at xu_flush). The record is indexed at once, so
 * a later xu_find in this run finds it. XU_FULL / XU_BAD: not stored (counted) */
xu_status xu_append(xu_cache *c, int32_t u, const xu_record *r);
/* write every buffered record to its file */
xu_status xu_flush(xu_cache *c);

/* the file name of a code module's unit under parameters p (unit/README.md "File names"): every part of the
 * configuration spelled out, so two configurations never share a name:
 *   "<id 32 hex>-<base 8 hex | rel>-v<format 2 hex>-o<eopts 8 hex>-c<code version 8 hex>-b<build id 16 hex>-h<back end
 *   name hash 8 hex>.xu"; returns its length (0: buf too small) */
uint32_t xu_name(const xu_params *p, const xl_code_id *id, char *buf, uint32_t size);
/* the record checksum (64-bit, over n bytes, n a multiple of 8): tests and tools use the same function */
uint64_t xu_checksum(const uint8_t *p, uint64_t n);

#endif
