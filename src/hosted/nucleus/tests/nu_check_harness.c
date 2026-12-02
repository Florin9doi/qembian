/* nu_check_harness.c: drives the nucleus's pure host checks (nucleus/nu_check.c) for tests/nu_check_test.py.
 *   nu_check_harness KEY=VALUE...   an auxiliary vector made of the pairs (keys: decimal AT_* numbers), then
 *                                   prints "code=<n> name=<name> pagesz=<n> hwcap=<hex> uid=<n>"
 *   nu_check_harness names          every code: "<n> <name> <text>"
 * Plain C, built for the PC (nu_check.c makes no system calls). Original work for qembian. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nu_check.h"

int main(int argc, char **argv)
{
	if (argc == 2 && !strcmp(argv[1], "names")) {
		for (int c = 0; c <= NU_CHECK_COUNT; c++) printf("%d %s %s\n", c, nu_check_name(c), nu_check_text(c));
		return 0;
	}
	uint64_t auxv[66];
	int n = 0;
	for (int i = 1; i < argc && n < 64; i++) {
		char *eq = strchr(argv[i], '=');
		if (!eq) return 2;
		auxv[n++] = strtoull(argv[i], 0, 0);
		auxv[n++] = strtoull(eq + 1, 0, 0);
	}
	auxv[n++] = 0;
	auxv[n++] = 0;
	struct nu_hostinfo h;
	nu_auxv_read(auxv, &h);
	int c = nu_host_check(&h);
	printf("code=%d name=%s pagesz=%llu hwcap=%llx uid=%lld\n", c, nu_check_name(c), (unsigned long long)h.pagesz,
	       (unsigned long long)h.hwcap, (long long)h.uid);
	return 0;
}
