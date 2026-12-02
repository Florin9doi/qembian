/* xdw.c: a stable C entry into the decoder for host tools (tools/xlat/capture.py loads it with ctypes). Host builds only.
 * Returns the instruction's size (2/4), 0 when more bytes are needed or the arguments are bad; *aKind says how it ends a
 * guest block: 0 no, 1 after it executes (a branch or a pc write), 2 before it (svc: exec results are never re-issued
 * in a replay), 3 undefined/privileged (the block faults there). Original work for qembian. */
#include <stdint.h>
#include "../decode/xd.h"

int xdw_decode(uint32_t aAddr, int aThumb, const uint8_t *aBytes, uint32_t aAvail, uint32_t *aKind, uint32_t *aOp)
{
	xd_insn i;
	if (xd_decode(aAddr, aThumb ? XD_ISA_THUMB : XD_ISA_ARM, aBytes, aAvail, 0, &i) != XD_OK)
		return 0;
	*aOp = i.op;
	if (i.op == XD_OP_UNDEFINED)
		*aKind = 3;
	else if (i.op == XD_OP_SVC)
		*aKind = 2;
	else if (i.flags & (XD_F_BRANCH | XD_F_WRITES_PC))
		*aKind = 1;
	else
		*aKind = 0;
	return i.size;
}
