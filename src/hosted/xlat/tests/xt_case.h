/* xt_case.h: the record formats of the instruction-level differential test (tests/xlat_insn_test.py, plan 8.1
 * level 1). The same binary case file is run by xt_oracle (real ARM execution: qemu-arm -cpu arm1176 today, an AArch32
 * process on ARMv8 later) and by xt_eval (decode -> lift -> eval on the PC); both write xt_result records.
 * Little-endian, fixed size. Original work for qembian. */
#ifndef XT_CASE_H
#define XT_CASE_H
#include <stdint.h>

#define XT_MAGIC_CASE 0x31435458u	/* "XTC1" */
#define XT_MAGIC_RES 0x31525458u	/* "XTR1" */

/* guest memory map of a case */
#define XT_ARM_REGION 0x30000000u	/* code region filled with ARM UDF words (0xe7f000f0) */
#define XT_THUMB_REGION 0x30100000u	/* code region filled with Thumb UDF halfwords (0xdede) */
#define XT_REGION_SIZE 0x4000u
#define XT_SCRATCH_PAGE 0x31000000u	/* one data page, the next one unmapped (abort tests at the page end) */
#define XT_SCRATCH_SIZE 0x1000u
#define XT_SCRATCH 0x31000c00u	/* the compared window: the last XT_MEM bytes of the page; the rest is zero */
#define XT_MEM 1024u
#define XT_CODE_MAX 64u

#define XT_ARM_UDF 0xe7f000f0u
#define XT_THUMB_UDF 0xdedeu

typedef struct xt_case {
	uint32_t magic;
	uint32_t flags;		/* bit 0: enter in Thumb state */
	uint32_t code_addr;	/* where the code bytes go (inside one of the regions) */
	uint32_t ncode;
	uint8_t code[XT_CODE_MAX];
	uint32_t r[15];		/* r0-r14 */
	uint32_t cpsr;		/* NZCVQ and GE used */
	uint32_t fpscr;
	uint32_t tpidrurw, tpidruro;
	uint32_t pad;
	uint64_t d[16];
	uint8_t mem[XT_MEM];
} xt_case;

enum { XT_SIGILL = 0, XT_SIGSEGV = 1, XT_SIGBUS = 2, XT_SIGTRAP = 3, XT_OTHER = 4, XT_RUNAWAY = 5 };

typedef struct xt_result {
	uint32_t magic;
	uint32_t kind;		/* XT_* : how the run ended */
	uint32_t pc;		/* the instruction that trapped (r15, no Thumb bit) */
	uint32_t cpsr;		/* NZCVQ, GE, E, T */
	uint32_t fault_addr;	/* SIGSEGV/SIGBUS: the data or instruction address; else pc */
	uint32_t r[15];
	uint32_t fpscr;
	uint32_t tpidrurw, tpidruro;
	uint32_t pad;
	uint64_t d[16];
	uint8_t mem[XT_MEM];
} xt_result;

#endif
