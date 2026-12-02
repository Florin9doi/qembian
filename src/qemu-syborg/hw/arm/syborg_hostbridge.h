/*
 * Syborg host-bridge device (ours): one channel from Symbian adaptation plug-ins to a Linux daemon
 * (docs/hosted-eka2/host-bridge.md). The LDD (src/standins/hostbridge) and the device share a ring area in guest RAM;
 * the device forwards whole messages between it and a Unix SOCK_SEQPACKET socket (QEMU: syborg-hostbridge.socket=PATH,
 * hosted: HOST_BRIDGE_SOCKET) where tools/hostbridge/hostbridged.py answers. Shared by QEMU (syborg_hostbridge.c), the
 * hosted board (src/hosted/variant/hhostbridge.cpp) and the stand-in, which has a byte-identical copy
 * (src/standins/_shared/hostbridge_proto.h; tests/hostbridge_proto_test.py keeps them equal).
 *
 * Address: the Syborg snapshot device's slot (physical 0xc000b000, linear KHwSVPSnapDevice; the bootstrap maps it,
 * nothing models it), IRQ 17 (free on the board; the baseport has 64 lines).
 *
 * Registers (base + index * 4):
 *   0 ID          SYBORG_ID_HOSTBRIDGE                       read-only
 *   1 VERSION     HB_VERSION (message header version)        read-only
 *   2 RING_BASE   guest-physical address of the ring area     read/write (set before RING_SIZE)
 *   3 RING_SIZE   its size in bytes; writing it checks the area's header and enables the device (0 disables)
 *   4 DOORBELL    write: the guest added TX messages or freed RX space
 *   5 INT_STATUS  bit 0 RX: messages waiting in the RX ring    read-only
 *   6 INT_ACK     write bits to clear them
 *   7 INT_ENABLE  bit 0: raise the IRQ line while RX is set
 *   8 CONNECTED   1 while a daemon is connected               read-only
 *   9 MAX_PAYLOAD HB_MAX_PAYLOAD                              read-only
 *  10 DROPPED     malformed messages dropped (both ways)      read-only
 *  11 RING_STATUS 0 = enabled, HB_RING_* error otherwise     read-only
 *
 * Ring area (little-endian u32 at byte offsets; the guest fills 0x00..0x10 before writing RING_SIZE):
 *   0x00 magic HB_RING_MAGIC   0x04 tx_off   0x08 tx_size   0x0c rx_off   0x10 rx_size
 *   0x20 tx_head (guest)       0x24 tx_tail (device)        0x28 rx_head (device)   0x2c rx_tail (guest)
 * Sizes are powers of two (>= 4096), offsets 4-aligned, both rings inside the area. Heads/tails are free-running byte
 * counters; a message (header + payload, padded to 4) is copied at counter % size, wrapping inside the ring.
 *
 * Message (the same bytes in a ring and as one SOCK_SEQPACKET packet; the socket carries no padding):
 *   u16 version (HB_VERSION)  u16 type  u32 channel  u32 id  u32 op  i32 status  u32 length  payload[length]
 * Types: OPEN (guest: channel = new number, payload = service name; REPLY with the same channel/id),
 *   CLOSE (guest, no reply), REQUEST (guest; REPLY with the same channel/id, op echoed), REPLY (host),
 *   CANCEL (guest: id = the request's; the host answers the request (any status) or not at all: the guest has already
 *   completed it with KErrCancel and drops a late reply), NOTIFY (host: channel, op, status, payload),
 *   HOSTDOWN / HOSTUP (device only: the daemon went away / connected; a daemon never sends them).
 * Without a daemon the device answers OPEN and REQUEST at once with REPLY status HB_ERR_NOT_READY (KErrNotReady).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later OR EPL-1.0
 */
#ifndef SYBORG_HOSTBRIDGE_H
#define SYBORG_HOSTBRIDGE_H

#define SYBORG_ID_HOSTBRIDGE      0xc51d0060u
#define SYBORG_HOSTBRIDGE_PHYS    0xc000b000u     /* the hosted board: KHostedIoBase + 0xb000 */
#define SYBORG_HOSTBRIDGE_SIZE    0x1000u
#define SYBORG_HOSTBRIDGE_IRQ     17

enum {
    HB_R_ID = 0, HB_R_VERSION = 1, HB_R_RING_BASE = 2, HB_R_RING_SIZE = 3, HB_R_DOORBELL = 4, HB_R_INT_STATUS = 5,
    HB_R_INT_ACK = 6, HB_R_INT_ENABLE = 7, HB_R_CONNECTED = 8, HB_R_MAX_PAYLOAD = 9, HB_R_DROPPED = 10,
    HB_R_RING_STATUS = 11
};
#define HB_INT_RX                 1u

#define HB_VERSION                1u
#define HB_HDR                    24u
#define HB_MAX_PAYLOAD            8192u        /* bulk data goes through shared memory announced over the channel */
#define HB_MAX_MSG                (HB_HDR + HB_MAX_PAYLOAD)
#define HB_MAX_SERVICE            32u          /* service name bytes in OPEN */

enum { HB_OPEN = 1, HB_CLOSE = 2, HB_REQUEST = 3, HB_REPLY = 4, HB_CANCEL = 5, HB_NOTIFY = 6, HB_HOSTDOWN = 7,
       HB_HOSTUP = 8 };

/* Symbian error codes the device and the daemon use in REPLY status */
#define HB_ERR_NOT_FOUND          (-1)
#define HB_ERR_CANCEL             (-3)
#define HB_ERR_NOT_SUPPORTED      (-5)
#define HB_ERR_ARGUMENT           (-6)
#define HB_ERR_NOT_READY          (-18)
#define HB_ERR_TOO_BIG            (-40)

#define HB_RING_MAGIC             0x31524248u  /* "HBR1" */
enum { HB_RING_O_MAGIC = 0x00, HB_RING_O_TX_OFF = 0x04, HB_RING_O_TX_SIZE = 0x08, HB_RING_O_RX_OFF = 0x0c,
       HB_RING_O_RX_SIZE = 0x10, HB_RING_O_TX_HEAD = 0x20, HB_RING_O_TX_TAIL = 0x24, HB_RING_O_RX_HEAD = 0x28,
       HB_RING_O_RX_TAIL = 0x2c, HB_RING_HDR = 0x40 };
/* RING_STATUS */
enum { HB_RING_OK = 0, HB_RING_OFF = 1, HB_RING_BAD_SIZE = 2, HB_RING_BAD_MAGIC = 3, HB_RING_BAD_LAYOUT = 4,
       HB_RING_UNMAPPED = 5, HB_RING_CORRUPT = 6 };

typedef struct {
    unsigned short version, type;
    unsigned int channel, id, op;
    int status;
    unsigned int length;
} HbHeader;

static inline unsigned hb_get32(const unsigned char *p)
{
    return p[0] | (p[1] << 8) | (p[2] << 16) | ((unsigned)p[3] << 24);
}

static inline void hb_put32(unsigned char *p, unsigned v)
{
    p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8); p[2] = (unsigned char)(v >> 16); p[3] = (unsigned char)(v >> 24);
}

static inline void hb_encode(unsigned char *p, const HbHeader *h)
{
    p[0] = (unsigned char)h->version; p[1] = (unsigned char)(h->version >> 8);
    p[2] = (unsigned char)h->type; p[3] = (unsigned char)(h->type >> 8);
    hb_put32(p + 4, h->channel); hb_put32(p + 8, h->id); hb_put32(p + 12, h->op);
    hb_put32(p + 16, (unsigned)h->status); hb_put32(p + 20, h->length);
}

static inline void hb_decode(const unsigned char *p, HbHeader *h)
{
    h->version = (unsigned short)(p[0] | (p[1] << 8));
    h->type = (unsigned short)(p[2] | (p[3] << 8));
    h->channel = hb_get32(p + 4); h->id = hb_get32(p + 8); h->op = hb_get32(p + 12);
    h->status = (int)hb_get32(p + 16); h->length = hb_get32(p + 20);
}

static inline unsigned hb_pad4(unsigned n) { return (n + 3u) & ~3u; }

/* the ring layout the guest wrote: 0 = usable, else HB_RING_* */
static inline int hb_ring_check(unsigned area, unsigned magic, unsigned txo, unsigned txs, unsigned rxo, unsigned rxs)
{
    if (magic != HB_RING_MAGIC) {
        return HB_RING_BAD_MAGIC;
    }
    if (txs < 4096 || rxs < 4096 || (txs & (txs - 1)) || (rxs & (rxs - 1)) || (txo & 3) || (rxo & 3)
        || txo < HB_RING_HDR || rxo < HB_RING_HDR || txo > area || rxo > area || txs > area - txo || rxs > area - rxo
        || (txo < rxo + rxs && rxo < txo + txs)) {
        return HB_RING_BAD_LAYOUT;
    }
    return HB_RING_OK;
}

/* What the device does with a message the guest put in the TX ring (hdr decoded, used = bytes between tail and head
   at its start, connected = a daemon is there). Returns the action and, for HB_ACT_REPLY, the status to answer with. */
enum { HB_ACT_SEND = 0, HB_ACT_REPLY = 1, HB_ACT_DROP = 2, HB_ACT_CORRUPT = 3 };
static inline int hb_tx_action(const HbHeader *h, unsigned used, int connected, int *status)
{
    int answerable = h->type == HB_OPEN || h->type == HB_REQUEST;
    if (used < HB_HDR || h->length > used - HB_HDR) {
        return HB_ACT_CORRUPT;                  /* truncated: the stream cannot be trusted past here */
    }
    if (h->version != HB_VERSION) {
        *status = HB_ERR_NOT_SUPPORTED;
        return answerable ? HB_ACT_REPLY : HB_ACT_DROP;
    }
    if (h->length > HB_MAX_PAYLOAD || (h->type == HB_OPEN && (h->length == 0 || h->length > HB_MAX_SERVICE))) {
        *status = h->type == HB_OPEN ? HB_ERR_ARGUMENT : HB_ERR_TOO_BIG;
        return answerable ? HB_ACT_REPLY : HB_ACT_DROP;
    }
    if (h->type < HB_OPEN || h->type > HB_CANCEL || h->type == HB_REPLY) {
        return HB_ACT_DROP;                     /* only the host sends REPLY/NOTIFY, only the device HOSTDOWN/UP */
    }
    if (!connected) {
        *status = HB_ERR_NOT_READY;
        return answerable ? HB_ACT_REPLY : HB_ACT_DROP;
    }
    return HB_ACT_SEND;
}

/* Is a packet from the daemon (n bytes, truncated = it was longer than the buffer) one to deliver? 0 = yes, else a
   short reason for the log. */
static inline const char *hb_rx_reject(const unsigned char *p, unsigned n, int truncated)
{
    HbHeader h;
    if (truncated) {
        return "oversize";
    }
    if (n < HB_HDR) {
        return "truncated header";
    }
    hb_decode(p, &h);
    if (h.version != HB_VERSION) {
        return "version mismatch";
    }
    if (h.length > HB_MAX_PAYLOAD) {
        return "oversize";
    }
    if (h.length != n - HB_HDR) {
        return "length mismatch";
    }
    if (h.type != HB_REPLY && h.type != HB_NOTIFY) {
        return "type not allowed from the host";
    }
    return 0;
}

/* Ring copies through an accessor of the ring area (off = byte offset in the area): QEMU reads guest-physical memory,
   the hosted board a mapping, the stand-in its kernel mapping. pos = a free-running counter. */
typedef void (*hb_mem_fn)(void *ctx, unsigned off, void *buf, unsigned len, int write);

static inline void hb_ring_copy(hb_mem_fn mem, void *ctx, unsigned ring_off, unsigned ring_size, unsigned pos,
                                void *buf, unsigned len, int write)
{
    unsigned at = pos & (ring_size - 1);
    unsigned first = len < ring_size - at ? len : ring_size - at;
    mem(ctx, ring_off + at, buf, first, write);
    if (len > first) {
        mem(ctx, ring_off, (unsigned char *)buf + first, len - first, write);
    }
}

static inline unsigned hb_area32(hb_mem_fn mem, void *ctx, unsigned off)
{
    unsigned char b[4];
    mem(ctx, off, b, 4, 0);
    return hb_get32(b);
}

static inline void hb_set_area32(hb_mem_fn mem, void *ctx, unsigned off, unsigned v)
{
    unsigned char b[4];
    hb_put32(b, v);
    mem(ctx, off, b, 4, 1);
}

#endif
