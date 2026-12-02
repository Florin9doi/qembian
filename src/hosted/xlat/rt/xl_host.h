/* xl_host.h: the operating-system interface of the translator (hosted-arm64 plan 5.8 rule 4; P3a step 3). The
 * translator makes no system call of its own: everything it needs from the OS and from the kernel's memory model is a
 * function in this table. The phone's nucleus gives one implementation (futex lock, the kernel's page query, mprotect
 * through the nucleus); the tests and symxlat give a libc one (rt/tests/xr_harness.c).
 * C11, freestanding, fixed-width types. Original work for qembian. */
#ifndef XL_HOST_H
#define XL_HOST_H
#include <stdint.h>

/* P4: the identity of a code module (plan 6 "Keys"). kind: XL_CODE_ROM (id = the ROM image identity + the module, fixed
 * addresses) or XL_CODE_RAM (P4b: id = the identity of the module's FILE: full name, UIDs, module version, code/text/
 * data/bss sizes; independent of where the loader put it and of the relocation it applied). [base, base + size) is the
 * module's code where it runs now, [data_base, data_base + data_size) its .data/.bss (0, 0: none). Layout shared with the
 * kernel's guest/guest.h xg_code_id (40 bytes, 8-aligned) */
typedef struct xl_code_id {
	uint32_t base, size;
	uint32_t kind;		/* XL_CODE_* */
	uint32_t flags;		/* XL_CODE_RELOCATABLE */
	uint64_t id[2];		/* 128-bit identity */
	uint32_t data_base;	/* P4b: the module's .data/.bss run address (0 = none) */
	uint32_t data_size;	/* P4b: .data + .bss bytes (0 = none) */
} xl_code_id;
_Static_assert(sizeof(xl_code_id) == 40, "xl_code_id: the kernel's xg_code_id has the same 40 bytes");
#define XL_CODE_ROM 1u
#define XL_CODE_RAM 2u
/* flags: the module's translations are stored relative to base (and data_base): its unit is keyed by the file identity
 * alone and loads wherever the module is (P4b, unit/README.md "Relocatable units"). Set for kind XL_CODE_RAM */
#define XL_CODE_RELOCATABLE 1u

/* store_open flags */
#define XL_STORE_READ 1u	/* open an existing file for reading */
#define XL_STORE_WRITE 2u	/* open for appending, created when missing */
#define XL_STORE_TRUNC 4u	/* with WRITE: empty the file first (a unit whose header is damaged or foreign) */

typedef struct xl_host {
	void *user;		/* passed to every function */
	/* the guest's rights on the 4 KB guest page holding addr: XG_PAGE_* of guest/guest.h (READ 1, WRITE 2, EXEC 4,
	 * CODE 8); 0 = not mapped. The phone answers from the kernel's memory model (xg_k_query_page) */
	uint32_t (*guest_page)(void *user, uint32_t addr);
	/* host protection of guest memory [addr, addr + len) (whole host pages): writable = 0: take write access away
	 * (keep read, keep "no access" where the guest has none); writable = 1: give the range back the protection the guest
	 * mapping has (the memory model knows it). 0 = done */
	int32_t (*protect)(void *user, uint32_t addr, uint32_t len, uint32_t writable);
	/* memory for the code cache: readable, writable and executable by the host, any address (LP64); 0 = none */
	void *(*map_code)(void *user, uint64_t size);
	void (*unmap_code)(void *user, void *p, uint64_t size);
	/* the machine's lock: mutual exclusion between host threads; not recursive. The runtime never holds it while
	 * translated code or the kernel's exec runs */
	void (*lock)(void *user);
	void (*unlock)(void *user);
	/* a monotonic time in nanoseconds (statistics; may be 0) */
	uint64_t (*counter)(void *user);
	/* optional (0 = none): a block was translated: host code [code, code + size) from guest [guest_pc, guest_end), Thumb
	 * or ARM (profilers: the phone writes Linux perf's /tmp/perf-PID.map). Called with the lock held; must not block */
	void (*block)(void *user, const void *code, uint32_t size, uint32_t guest_pc, uint32_t guest_end, uint32_t thumb);
	/* ---- P4, the persistent translation cache (plan 6; unit/README.md). All optional: a zero code_identity or
	 * store_* function = no persistence (the behaviour before P4). Called with the machine's lock held. ---- */
	/* the code module holding guest address addr: 0 = *out filled, -1 = no identity (heap or generated code, unknown:
	 * never persisted). A fixed module's identity changes whenever its bytes or its load address change; a relocatable
	 * one's (XL_CODE_RELOCATABLE) whenever its file changes (stored records are checked against the bytes anyway). Must
	 * not block */
	int32_t (*code_identity)(void *user, uint32_t addr, xl_code_id *out);
	/* a store of named byte files (the phone: one directory; tests: a temporary one). Names are short ASCII without
	 * '/'. flags XL_STORE_*; a handle >= 0 or < 0 = error */
	int64_t (*store_open)(void *user, const char *name, uint32_t flags);
	int64_t (*store_size)(void *user, int64_t h);		/* bytes, < 0 = error */
	/* bytes read (short at the end of the file), < 0 = error */
	int64_t (*store_read)(void *user, int64_t h, uint64_t off, void *buf, uint32_t len);
	/* append len bytes at the end (one write: the runtime treats anything but len as a failure) */
	int64_t (*store_append)(void *user, int64_t h, const void *buf, uint32_t len);
	void (*store_close)(void *user, int64_t h);
	/* optional (0 = use store_read): a read-only mapping of the whole file as it is now (*size = its bytes); 0 = not
	 * possible. The runtime never unmaps it (it lives until the process ends) */
	const void *(*store_map)(void *user, int64_t h, uint64_t *size);
	/* optional (0 = a unit whose file ends in a cut record keeps the cut bytes; later records follow them): shorten
	 * the file of write handle h to len bytes; appends go to the new end. 0 = done, < 0 = error */
	int64_t (*store_cut)(void *user, int64_t h, uint64_t len);
} xl_host;

#endif
