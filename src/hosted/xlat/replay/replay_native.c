// replay_native: the native half of a block replay (hosted-arm64 P2, plan 8.2). A 32-bit ARM Linux program (hrt runtime,
// no libc) that recreates a captured guest state (tools/xlat/capture.py format, written by the kernel's CAPTURE probe,
// nkern/linux/arm/lxprobe.cpp): maps every captured page at its own address with the guest's rights, loads VFP d0-d31
// and FPSCR, the flags and r0-r15, and jumps to the block. It runs under qemu-arm's gdb stub on the PC (an oracle
// program, plan 8) or natively on an AArch32 CPU; tools/xlat/capture.py single-steps it to the block's end and reads the
// result. It never returns by itself. Original work for qembian.
#include "hrt.h"

typedef struct {
	char magic[8];
	uint32_t version, addr, thumb, nth;
	uint32_t r[16], cpsr, fpscr, has_vfp, npages;
	uint32_t code_addr, code_size, pad[2];
	uint64_t d[32];
} capture_header;

static capture_header H;
static uint8_t Page[4096];

// load everything from the header and jump to the block (bit 0 of the target = Thumb); the target goes into the word
// below the guest sp (the native engine's HostedNativeJump does the same)
void replay_jump(const capture_header *h) __attribute__((noreturn));
__asm__(
	".text\n .arm\n .fpu vfpv2\n .balign 4\n .global replay_jump\n replay_jump:\n"
	// header offsets (asserted in main): r[0] 24, sp 76, lr 80, r15 84, cpsr 88, fpscr 92, has_vfp 96, d[0] 120
	"	mov	ip, r0\n"
	"	ldr	r1, [ip, #96]\n"			// has_vfp
	"	cmp	r1, #0\n"
	"	beq	1f\n"
	"	add	r2, ip, #120\n"				// d[0]: the ARM1176's VFPv2 has d0-d15 only
	"	vldmia	r2, {d0-d15}\n"
	"	ldr	r1, [ip, #92]\n"			// fpscr
	"	vmsr	fpscr, r1\n"
	"1:	ldr	r1, [ip, #84]\n"			// r15 = the block's address
	"	ldr	r2, [ip, #16]\n"			// thumb
	"	cmp	r2, #0\n"
	"	orrne	r1, r1, #1\n"
	"	ldr	r3, [ip, #76]\n"			// sp
	"	str	r1, [r3, #-4]\n"
	"	ldr	r1, [ip, #88]\n"			// cpsr
	"	msr	apsr_nzcvqg, r1\n"
	"	ldr	sp, [ip, #76]\n"
	"	ldr	lr, [ip, #80]\n"
	"	add	ip, ip, #24\n"				// r[0]
	"	ldm	ip, {r0-r12}\n"
	"	ldr	pc, [sp, #-4]\n");

_Static_assert(__builtin_offsetof(capture_header, r) == 24 && __builtin_offsetof(capture_header, cpsr) == 88 &&
               __builtin_offsetof(capture_header, has_vfp) == 96 && __builtin_offsetof(capture_header, d) == 120,
               "capture header layout (replay_jump, the kernel's SCaptureHeader)");

int main(int argc, char **argv)
{
	if (argc < 2) {
		hprintf("usage: replay_native CAPTURE.xgc\n");
		return 2;
	}
	int fd = hsys(SYS_openat, -100, argv[1], 0, 0);
	if (fd < 0 || hsys(SYS_read, fd, &H, sizeof H) != sizeof H || memcmp(H.magic, "XGCAP1", 6) || H.version != 1) {
		hprintf("replay_native: not a capture: %s\n", argv[1]);
		return 2;
	}
	for (uint32_t k = 0; k < H.npages; k++) {
		uint32_t ph[2];
		if (hsys(SYS_read, fd, ph, 8) != 8 || hsys(SYS_read, fd, Page, 4096) != 4096)
			return 3;
		void *m = hmmap((void *)ph[0], 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
		if (m != (void *)ph[0]) {
			hprintf("replay_native: cannot map %08x\n", ph[0]);
			return 4;
		}
		memcpy(m, Page, 4096);
		// the guest's rights: execute = read on these phones (P0.6), so every readable page stays executable here
		int prot = PROT_READ | PROT_EXEC | ((ph[1] & 2) ? PROT_WRITE : 0);
		hsys(SYS_mprotect, m, 4096, prot);
	}
	hsys(SYS_close, fd);
	hprintf("replay_native: %u pages, entering %08x%s\n", H.npages, H.addr, H.thumb ? " (Thumb)" : "");
	replay_jump(&H);
}
