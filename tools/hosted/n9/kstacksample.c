/* kstacksample: where a process's kernel time goes (N9 bring-up, 2026-12-02: the hosted 808 spent 57% in the kernel at
   idle; no perf on the phone). Samples the running threads of PID every ~2 ms for S seconds: for a thread in state R,
   its kernel stack's top frames (/proc/PID/task/TID/stack, root) or "user" when it has none, and its name. Prints
   the most frequent "comm | frame <- frame <- frame" lines.  kstacksample PID [SECONDS] [DEPTH] */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MAXK 4096
static struct { char key[256]; int n; } K[MAXK];
static int NK, Samples;

static void add(const char *k)
{
    for (int i = 0; i < NK; i++) {
        if (!strcmp(K[i].key, k)) {
            K[i].n++;
            return;
        }
    }
    if (NK < MAXK) {
        snprintf(K[NK].key, sizeof(K[NK].key), "%s", k);
        K[NK++].n = 1;
    }
}

static int cmp(const void *a, const void *b) { return ((const int *)b)[0] - ((const int *)a)[0]; }

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: kstacksample PID [SECONDS] [DEPTH]\n");
        return 2;
    }
    int pid = atoi(argv[1]), secs = argc > 2 ? atoi(argv[2]) : 5, depth = argc > 3 ? atoi(argv[3]) : 3;
    char path[128], buf[4096];
    time_t end = time(NULL) + secs;
    while (time(NULL) < end) {
        snprintf(path, sizeof(path), "/proc/%d/task", pid);
        DIR *d = opendir(path);
        if (!d) {
            break;
        }
        struct dirent *e;
        while ((e = readdir(d))) {
            if (e->d_name[0] == '.') {
                continue;
            }
            snprintf(path, sizeof(path), "/proc/%d/task/%s/stat", pid, e->d_name);
            FILE *f = fopen(path, "r");
            if (!f) {
                continue;
            }
            size_t n = fread(buf, 1, sizeof(buf) - 1, f);
            fclose(f);
            buf[n] = 0;
            char *rp = strrchr(buf, ')');
            if (!rp || rp[2] != 'R') {
                continue;
            }
            char comm[32] = "";
            char *lp = strchr(buf, '(');
            if (lp) {
                snprintf(comm, sizeof(comm), "%.*s", (int)(rp - lp - 1), lp + 1);
            }
            snprintf(path, sizeof(path), "/proc/%d/task/%s/stack", pid, e->d_name);
            f = fopen(path, "r");
            char key[256];
            int kl = snprintf(key, sizeof(key), "%s |", comm), frames = 0;
            if (f) {
                char line[256];
                while (frames < depth && fgets(line, sizeof(line), f)) {
                    char *sym = strchr(line, ']');
                    sym = sym ? sym + 2 : line;
                    sym[strcspn(sym, "+\n")] = 0;
                    kl += snprintf(key + kl, sizeof(key) - kl, "%s%s", frames ? " <- " : " ", sym);
                    frames++;
                }
                fclose(f);
            }
            if (!frames) {
                snprintf(key + kl, sizeof(key) - kl, " user");
            }
            add(key);
            Samples++;
        }
        closedir(d);
        usleep(2000);
    }
    int (*idx)[2] = malloc(sizeof(int[2]) * (NK ? NK : 1));
    for (int i = 0; i < NK; i++) {
        idx[i][0] = K[i].n;
        idx[i][1] = i;
    }
    qsort(idx, NK, sizeof(int[2]), cmp);
    printf("%d running-thread samples\n", Samples);
    for (int i = 0; i < NK && i < 30; i++) {
        printf("%5d %5.1f%%  %s\n", idx[i][0], 100.0 * idx[i][0] / (Samples ? Samples : 1), K[idx[i][1]].key);
    }
    return 0;
}
