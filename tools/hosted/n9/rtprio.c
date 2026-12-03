/* rtprio (N9 measurement, 2026-12-03): set a thread's scheduling policy (busybox chrt fails here: "Function not
   implemented"). rtprio fifo|rr|other PRIO TID...   prints each thread's policy after the change.
   Build: tools/hosted/n9/build-rtprio.sh (static) */
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "rtprio fifo|rr|other PRIO TID...\n");
        return 2;
    }
    int pol = !strcmp(argv[1], "fifo") ? SCHED_FIFO : !strcmp(argv[1], "rr") ? SCHED_RR : SCHED_OTHER;
    struct sched_param p = { .sched_priority = pol == SCHED_OTHER ? 0 : atoi(argv[2]) };
    int bad = 0;
    for (int i = 3; i < argc; i++) {
        int tid = atoi(argv[i]);
        /* the raw syscall: per thread (glibc's sched_setscheduler is per process in POSIX terms, the same here) */
        if (syscall(SYS_sched_setscheduler, tid, pol, &p)) {
            perror(argv[i]);
            bad = 1;
            continue;
        }
        printf("%d: policy %ld\n", tid, syscall(SYS_sched_getscheduler, tid));
    }
    return bad;
}
