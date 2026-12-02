/* nu_check.c: the nucleus's host checks and its exit codes (nu_check.h). Pure code, no system calls.
 * Original work for qembian. */
#include "nu_check.h"

void nu_auxv_read(const uint64_t *auxv, struct nu_hostinfo *h)
{
	h->pagesz = 0;
	h->hwcap = h->hwcap2 = 0;
	h->uid = h->euid = ~0ull;
	for (; auxv && auxv[0] != NU_AT_NULL; auxv += 2)
		switch (auxv[0]) {
		case NU_AT_PAGESZ: h->pagesz = auxv[1]; break;
		case NU_AT_HWCAP: h->hwcap = auxv[1]; break;
		case NU_AT_HWCAP2: h->hwcap2 = auxv[1]; break;
		case NU_AT_UID: h->uid = auxv[1]; break;
		case NU_AT_EUID: h->euid = auxv[1]; break;
		}
}

int nu_host_check(const struct nu_hostinfo *h)
{
	if (!h->pagesz)
		return NU_CHECK_NO_PAGESZ;
	if (h->pagesz != 4096)
		return NU_CHECK_PAGESIZE;
	if ((h->hwcap & (NU_HWCAP_FP | NU_HWCAP_ASIMD)) != (NU_HWCAP_FP | NU_HWCAP_ASIMD))
		return NU_CHECK_NO_FP;
	return NU_CHECK_OK;
}

static const char *const Names[NU_CHECK_COUNT] = {
	"ok", "pagesize", "no-pagesz", "no-fp", "reserve", "view", "memfd", "image", "execmem", "thread", "signal", "jit",
	"store",
};

static const char *const Texts[NU_CHECK_COUNT] = {
	"no problem",
	"the host kernel does not use 4 KB memory pages; only 4 KB-page kernels are supported",
	"the process start gave no page size (AT_PAGESZ): not started by Linux execve?",
	"the CPU has no floating point / Advanced SIMD (HWCAP_FP, HWCAP_ASIMD)",
	"the low 4 GB of the address space cannot be reserved",
	"8 GB of address space for the guest view cannot be reserved",
	"shared memory (memfd_create) is refused or cannot be mapped",
	"no kernel image is appended to the program (broken or truncated copy)",
	"memory that is written and then executed is refused (JIT not allowed)",
	"a thread could not be started or synchronised (clone, futex, affinity)",
	"signals are not delivered or do not return (fault handling, thread signals)",
	"generated code did not run as written (instruction cache, relocation, chaining)",
	"the translation store directory is not writable",
};

const char *nu_check_name(int code) { return code >= 0 && code < NU_CHECK_COUNT ? Names[code] : "unknown"; }
const char *nu_check_text(int code) { return code >= 0 && code < NU_CHECK_COUNT ? Texts[code] : "unknown check"; }
