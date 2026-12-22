/* c55x_rowid: reads hex byte strings (one per line) on stdin, prints "ROW LEN" per line (my table's row index and
 * decoded length, -1 0 if unknown). Used by fused_gen.py to group samples by opcode row. */
#include <stdio.h>
#include <string.h>
#include "c55x.h"

int main(void)
{
    char line[256];
    while (fgets(line, sizeof(line), stdin)) {
        uint8_t b[16] = { 0 };
        int n = 0;
        for (char *p = line; p[0] && p[1] && n < 16; p += 2) {
            unsigned v;
            if (sscanf(p, "%2x", &v) != 1) {
                break;
            }
            b[n++] = v;
        }
        C55xInsn in;
        int l = c55x_decode(b, n, &in);
        printf("%d %d\n", l > 0 ? in.idx : -1, l > 0 ? l : 0);
    }
    return 0;
}
