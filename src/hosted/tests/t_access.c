// htest-arch: arm (ARM code executed as user code (P0.6 native engine))
// t_access (hosted-arm64 P0.6, docs/hosted-eka2/arm64/p0-facts.md): what user code can touch on the NATIVE hosted
// engine, where user and kernel share one 32-bit process. The same probes as src/n95apps/accprobe on the QEMU board
// (where the phone's MMU answers KERN-EXEC 3 for kernel data, own code writes and unmapped pages, and lets user code
// execute from any readable user page), on mappings with the hosted memory model's protections:
// kernel data RW (memfd at 0xC8000000), loaded code R-X, user data RW, the ROM R-X.
// It pins Linux's behaviour for such mappings (a change here means Linux changed, not the phone). Since 2026-12-01
// (hosted-arm64 P2) the memory model maps every user address executable (KUserDataProt, kernel/linux/memmodel.h), as the
// phone executes user data; kn_efile checks that on the real mappings. Kernel data stays reachable from user code on the
// native engine: the translator's access policy (plan 3.4) closes that gap.
#include "hrt.h"

static volatile int Faults;
static volatile uint32_t FaultAddr;
static uint32_t ResumeAt;
static void Segv(int sig, hsiginfo *si, hucontext *uc) {
	(void)sig;
	++Faults;
	FaultAddr = si->fault.addr;
	uc->mc.pc = ResumeAt;
	uc->mc.cpsr &= ~0x20u;		// resume in ARM state (an execution probe may have faulted in Thumb or at an odd pc)
}

// 1 if the access faulted; the resume point is the label after the access
static int ProbeRead(volatile uint32_t *p) {
	int before = Faults;
	uint32_t v;
	__asm__ volatile("adr r12, 1f\n str r12, [%1]\n ldr %0, [%2]\n1:\n" : "=&r"(v) : "r"(&ResumeAt), "r"(p) : "r12", "memory");
	return Faults != before;
}
static int ProbeWrite(volatile uint32_t *p) {
	int before = Faults;
	__asm__ volatile("adr r12, 1f\n str r12, [%0]\n ldr r3, [%1]\n str r3, [%1]\n1:\n" : : "r"(&ResumeAt), "r"(p) : "r3", "r12", "memory");
	return Faults != before;
}
static int ProbeExec(uint32_t *code) {	// code = mov r0, #42; bx lr
	int before = Faults;
	int r = 0;
	__asm__ volatile("adr r12, 1f\n str r12, [%1]\n mov r0, #0\n blx %2\n mov %0, r0\n1:\n"
	                 : "=&r"(r) : "r"(&ResumeAt), "r"(code) : "r0", "r1", "r2", "r3", "r12", "lr", "memory");
	return Faults != before ? -1 : r;
}

static void PlaceRet(uint32_t *at) {
	at[0] = 0xe3a0002au;		// mov r0, #42
	at[1] = 0xe12fff1eu;		// bx lr
	hsys(SYS_ARM_cacheflush, at, at + 2, 0);
}

int main(int argc, char **argv) {
	(void)argc; (void)argv;
	hsigaction(SIGSEGV, Segv, SA_NODEFER);
	hsigaction(SIGBUS, Segv, SA_NODEFER);
	hsigaction(SIGILL, Segv, SA_NODEFER);
	// the personality Linux gave this process: the image has an explicit GNU_STACK RWE (rt/arm/start.S has no
	// .note.GNU-stack), so the main stack is executable, but arm64 Linux sets READ_IMPLIES_EXEC for a 32-bit process
	// only when GNU_STACK is absent (compat_elf_read_implies_exec: stk == EXSTACK_DEFAULT). [verified 2026-12-01:
	// the P0.3 reading "every readable page executes" was wrong]
	int pers = hsys(136 /* personality */, 0xffffffff);
	HCHECK(pers == 0, "no READ_IMPLIES_EXEC for the 32-bit process (personality %x)", pers);

	// kernel data: a memfd mapped RW at 0xC8000000 (memmodel/linux, the kernel heap)
	int fd = hmemfd("kdata");
	hftruncate(fd, 0x10000);
	volatile uint32_t *k = hmmap((void *)0xc8000000u, 0x10000, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
	HCHECK(k == (void *)0xc8000000u, "kernel data window mapped");
	k[0] = 0x4b444154;
	HCHECK(!ProbeRead(k), "user read of kernel data: no fault (the phone: KERN-EXEC 3)");
	HCHECK(!ProbeWrite(k), "user write of kernel data: no fault (the phone: KERN-EXEC 3)");

	// user data RW (heap, EXE data, a nanothread's stack: all plain RW mappings of the memory model): NOT executable
	// here; the phone runs code from them (no XN for user data, accprobe on the N95 and 808 boards)
	uint32_t *heap = hmmap(0, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	PlaceRet(heap);
	HCHECK(ProbeExec(heap) < 0 && FaultAddr == (uint32_t)heap, "execute from a RW data page faults (the phone: runs)");
	uint32_t st[4];
	PlaceRet(st);
	HCHECK(ProbeExec(st) == 42, "execute from the main thread's stack runs (executable GNU_STACK; the phone: runs)");

	// a loaded code segment: R-X after relocation (memmodel/linux/mcodeseg.cpp)
	uint32_t *code = hmmap(0, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	PlaceRet(code);
	hsys(SYS_mprotect, code, 0x1000, PROT_READ | PROT_EXEC);
	HCHECK(ProbeExec(code) == 42, "execute a loaded code segment");
	HCHECK(ProbeWrite(code) && FaultAddr == (uint32_t)code, "write to a loaded code segment faults (the phone: KERN-EXEC 3)");

	// a read-only page without PROT_EXEC does not execute either
	uint32_t *ro = hmmap(0, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	PlaceRet(ro);
	hsys(SYS_mprotect, ro, 0x1000, PROT_READ);
	HCHECK(ProbeExec(ro) < 0, "execute from a PROT_READ page faults");

	// unmapped: faults everywhere
	hmunmap(heap, 0x1000);
	HCHECK(ProbeRead(heap), "read of an unmapped page faults");
	HCHECK(ProbeExec(heap) < 0, "jump to an unmapped page faults");
	return htest_done();
}
