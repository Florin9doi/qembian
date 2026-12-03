/* nu_store_harness.c: drives the nucleus's store budget (nucleus/nu_store.c) as the translator would, for
 * tests/nu_store_test.py. A static arm64 program (qemu-aarch64 on the PC); nu_store.c is linked as it is.
 *   nu_store_harness pick TOTAL TARGET SIZE:MTIME:FLAGS...   the policy alone: prints the deletion order and what is left
 *   nu_store_harness run DIR BUDGET_MB BOOT_S CMD...         config + start, then CMDs:
 *       open NAME      open the unit file (create it if missing) and tell the store (nu_store_opened)
 *       reserve BYTES  ask for room to append; prints "reserve BYTES -> RESULT"
 *       append NAME BYTES  reserve, and when granted grow the file by BYTES (sparse), as an append would
 *       tick           the periodic call (writes the boot set after the boot window)
 *       wait SECONDS   sleep
 *     then prints the counters as "counters k=v ..." */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "nu_store.h"

int main(int argc, char **argv)
{
	if (argc >= 4 && !strcmp(argv[1], "pick")) {
		uint64_t total = strtoull(argv[2], 0, 0), target = strtoull(argv[3], 0, 0), left = 0;
		uint32_t n = (uint32_t)(argc - 4), out[64];
		struct nu_store_ent e[64];
		for (uint32_t i = 0; i < n && i < 64; i++) {
			unsigned long long s, f;
			long long m;
			sscanf(argv[4 + i], "%llu:%lld:%llu", &s, &m, &f);
			e[i] = (struct nu_store_ent){ .size = s, .mtime = m, .flags = (uint32_t)f };
		}
		uint32_t k = nu_store_pick(e, n, total, target, out, &left);
		printf("order");
		for (uint32_t i = 0; i < k; i++) printf(" %u", out[i]);
		printf("\nleft %llu\n", (unsigned long long)left);
		return 0;
	}
	if (argc >= 4 && !strcmp(argv[1], "lock")) {	/* lock DIR SECONDS: take the writer lock, hold it SECONDS */
		printf("lock %lld\n", (long long)nu_store_writer_lock(argv[2]));
		fflush(stdout);
		sleep((unsigned)atoi(argv[3]));
		return 0;
	}
	if (argc < 5 || strcmp(argv[1], "run"))
		return 2;
	const char *dir = argv[2];
	nu_store_config(dir, strtoull(argv[3], 0, 0), (uint32_t)strtoul(argv[4], 0, 0));
	printf("start %lld\n", (long long)nu_store_start());
	for (int i = 5; i < argc; i++) {
		if (!strcmp(argv[i], "open") && i + 1 < argc) {
			char path[512];
			snprintf(path, sizeof path, "%s/%s", dir, argv[++i]);
			int fd = open(path, O_RDWR | O_CREAT, 0644);
			if (fd < 0) { printf("open %s failed\n", argv[i]); return 1; }
			nu_store_opened(argv[i], fd);
		} else if (!strcmp(argv[i], "reserve") && i + 1 < argc) {
			uint64_t n = strtoull(argv[++i], 0, 0);
			printf("reserve %llu -> %lld\n", (unsigned long long)n, (long long)nu_store_reserve(n));
		} else if (!strcmp(argv[i], "append") && i + 2 < argc) {
			char path[512];
			snprintf(path, sizeof path, "%s/%s", dir, argv[++i]);
			uint64_t n = strtoull(argv[++i], 0, 0);
			int64_t r = nu_store_reserve(n);
			printf("append %llu -> %lld\n", (unsigned long long)n, (long long)r);
			if (r == 0) {
				int fd = open(path, O_RDWR | O_CREAT, 0644);
				off_t end = lseek(fd, 0, SEEK_END);
				if (fd < 0 || ftruncate(fd, end + (off_t)n)) return 1;
				close(fd);
			}
		} else if (!strcmp(argv[i], "tick"))
			nu_store_tick();
		else if (!strcmp(argv[i], "wait") && i + 1 < argc)
			sleep((unsigned)atoi(argv[++i]));
		else
			return 2;
	}
	const struct nu_store_counters *c = nu_store_counters_of();
	printf("counters budget=%llu bytes=%llu evicted_files=%llu evicted_bytes=%llu refused=%llu refused_bytes=%llu "
	       "scans=%llu boot_units=%llu protected=%llu boot_written=%llu\n",
	       (unsigned long long)c->budget, (unsigned long long)c->bytes, (unsigned long long)c->evicted_files,
	       (unsigned long long)c->evicted_bytes, (unsigned long long)c->refused, (unsigned long long)c->refused_bytes,
	       (unsigned long long)c->scans, (unsigned long long)c->boot_units, (unsigned long long)c->protected_units,
	       (unsigned long long)c->boot_written);
	return 0;
}
