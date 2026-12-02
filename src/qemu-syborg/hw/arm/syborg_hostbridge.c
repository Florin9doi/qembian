/*
 * Syborg host-bridge device (ours): forwards whole messages between a ring area in guest RAM (set up by the
 * hostbridge.ldd stand-in) and a Unix SOCK_SEQPACKET socket where tools/hostbridge/hostbridged.py serves named
 * services (docs/hosted-eka2/host-bridge.md; registers, ring and message format in syborg_hostbridge.h).
 *   -global syborg-hostbridge.socket=PATH   the daemon's socket (sydb sessions: <session>/hostbridge.sock)
 * Without a socket, or while the daemon is not there, OPEN/REQUEST are answered at once with KErrNotReady; the device
 * retries the connection every 500 ms and tells the guest HOSTUP / HOSTDOWN. Messages to the guest that do not fit the
 * RX ring wait here (the socket is not read while 256 wait). Every connection change and every dropped message is a
 * stderr line "syborg-hostbridge: ..." (the session's qemu.err); QOM /machine/hostbridge: connected, dropped, sent,
 * received (read-only). A snapshot keeps the registers; queued messages and the connection are not saved (the restored
 * machine reconnects and the guest sees HOSTUP).
 * The hosted board's model of the same device: src/hosted/variant/hhostbridge.cpp.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "system/address-spaces.h"
#include "migration/vmstate.h"
#include "qom/object.h"
#include "syborg.h"
#include "syborg_hostbridge.h"
#include <sys/socket.h>
#include <sys/un.h>

OBJECT_DECLARE_SIMPLE_TYPE(SyborgHostBridgeState, SYBORG_HOSTBRIDGE)

#define HB_PENDING_MAX 256
#define HB_RECONNECT_MS 500

struct SyborgHostBridgeState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;
    char *socket_path;
    /* registers */
    uint32_t ring_base, ring_size, ring_status, int_status, int_enable, dropped;
    /* the ring layout read at enable */
    uint32_t txo, txs, rxo, rxs;
    /* connection */
    int fd;
    bool reading, want_write, told_missing;
    QEMUTimer *reconnect;
    GQueue *pending;            /* GByteArray: messages for the RX ring */
    uint32_t sent, received;
    uint8_t buf[HB_MAX_MSG + 4];
};

static void hb_mem(void *ctx, unsigned off, void *buf, unsigned len, int write)
{
    SyborgHostBridgeState *s = ctx;
    address_space_rw(&address_space_memory, s->ring_base + off, MEMTXATTRS_UNSPECIFIED, buf, len, write);
}

static void hb_update_irq(SyborgHostBridgeState *s)
{
    qemu_set_irq(s->irq, (s->int_status & s->int_enable & HB_INT_RX) != 0);
}

static void hb_drop(SyborgHostBridgeState *s, const char *dir, const HbHeader *h, const char *why)
{
    s->dropped++;
    fprintf(stderr, "syborg-hostbridge: %s message dropped (%s): type %u channel %u id %u length %u\n", dir, why,
            h ? h->type : 0, h ? h->channel : 0, h ? h->id : 0, h ? h->length : 0);
}

static void hb_flush_rx(SyborgHostBridgeState *s);
static void hb_drain_tx(SyborgHostBridgeState *s);
static void hb_readable(void *opaque);
static void hb_writable(void *opaque);

static void hb_set_handlers(SyborgHostBridgeState *s)
{
    if (s->fd < 0) {
        return;
    }
    s->reading = g_queue_get_length(s->pending) < HB_PENDING_MAX;
    qemu_set_fd_handler(s->fd, s->reading ? hb_readable : NULL, s->want_write ? hb_writable : NULL, s);
}

/* a message for the guest (header + payload); kept only while the ring is enabled */
static void hb_deliver(SyborgHostBridgeState *s, const uint8_t *msg, unsigned len)
{
    if (s->ring_status != HB_RING_OK) {
        return;
    }
    GByteArray *b = g_byte_array_sized_new(len);
    g_byte_array_append(b, msg, len);
    g_queue_push_tail(s->pending, b);
    hb_flush_rx(s);
}

static void hb_deliver_hdr(SyborgHostBridgeState *s, unsigned type, unsigned channel, unsigned id, unsigned op,
                           int status)
{
    HbHeader h = { HB_VERSION, (unsigned short)type, channel, id, op, status, 0 };
    uint8_t m[HB_HDR];
    hb_encode(m, &h);
    hb_deliver(s, m, HB_HDR);
}

static void hb_flush_rx(SyborgHostBridgeState *s)
{
    bool any = false;
    while (s->ring_status == HB_RING_OK && !g_queue_is_empty(s->pending)) {
        GByteArray *b = g_queue_peek_head(s->pending);
        uint32_t head = hb_area32(hb_mem, s, HB_RING_O_RX_HEAD), tail = hb_area32(hb_mem, s, HB_RING_O_RX_TAIL);
        uint32_t used = head - tail, need = hb_pad4(b->len);
        if (used > s->rxs) {
            fprintf(stderr, "syborg-hostbridge: RX ring corrupt (head %u tail %u): disabled\n", head, tail);
            s->ring_status = HB_RING_CORRUPT;
            break;
        }
        if (need > s->rxs - used) {
            break;                          /* the guest frees space and rings the doorbell */
        }
        uint8_t pad[4] = { 0 };
        hb_ring_copy(hb_mem, s, s->rxo, s->rxs, head, b->data, b->len, 1);
        if (need > b->len) {
            hb_ring_copy(hb_mem, s, s->rxo, s->rxs, head + b->len, pad, need - b->len, 1);
        }
        hb_set_area32(hb_mem, s, HB_RING_O_RX_HEAD, head + need);
        g_queue_pop_head(s->pending);
        g_byte_array_unref(b);
        any = true;
    }
    if (any) {
        s->int_status |= HB_INT_RX;
        hb_update_irq(s);
    }
    if (s->fd >= 0 && !s->reading && g_queue_get_length(s->pending) < HB_PENDING_MAX) {
        hb_set_handlers(s);
    }
}

static void hb_disconnect(SyborgHostBridgeState *s, const char *why)
{
    if (s->fd < 0) {
        return;
    }
    qemu_set_fd_handler(s->fd, NULL, NULL, NULL);
    close(s->fd);
    s->fd = -1;
    s->want_write = false;
    fprintf(stderr, "syborg-hostbridge: daemon gone (%s)\n", why);
    hb_deliver_hdr(s, HB_HOSTDOWN, 0, 0, 0, HB_ERR_NOT_READY);
    timer_mod(s->reconnect, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + HB_RECONNECT_MS);
}

static void hb_connect(void *opaque)
{
    SyborgHostBridgeState *s = opaque;
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    if (s->fd >= 0 || !s->socket_path || !*s->socket_path) {
        return;
    }
    if (strlen(s->socket_path) >= sizeof(a.sun_path)) {
        fprintf(stderr, "syborg-hostbridge: socket path too long: %s\n", s->socket_path);
        return;
    }
    strcpy(a.sun_path, s->socket_path);
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
        if (fd >= 0) {
            close(fd);
        }
        if (!s->told_missing) {
            fprintf(stderr, "syborg-hostbridge: no daemon at %s yet (retrying every %d ms)\n", s->socket_path,
                    HB_RECONNECT_MS);
            s->told_missing = true;
        }
        timer_mod(s->reconnect, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + HB_RECONNECT_MS);
        return;
    }
    s->fd = fd;
    s->told_missing = false;
    fprintf(stderr, "syborg-hostbridge: daemon connected at %s\n", s->socket_path);
    hb_set_handlers(s);
    hb_deliver_hdr(s, HB_HOSTUP, 0, 0, 0, 0);
    hb_drain_tx(s);
}

static void hb_readable(void *opaque)
{
    SyborgHostBridgeState *s = opaque;
    while (s->fd >= 0 && g_queue_get_length(s->pending) < HB_PENDING_MAX) {
        ssize_t n = recv(s->fd, s->buf, HB_MAX_MSG + 1, MSG_DONTWAIT | MSG_TRUNC);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            return;
        }
        if (n <= 0) {
            hb_disconnect(s, n == 0 ? "closed" : strerror(errno));
            return;
        }
        const char *why = hb_rx_reject(s->buf, n > HB_MAX_MSG ? HB_MAX_MSG : (unsigned)n, n > HB_MAX_MSG);
        HbHeader h;
        hb_decode(s->buf, &h);
        if (why) {
            hb_drop(s, "host", n >= HB_HDR ? &h : NULL, why);
            continue;
        }
        s->received++;
        hb_deliver(s, s->buf, n);
    }
    hb_set_handlers(s);
}

static void hb_writable(void *opaque)
{
    SyborgHostBridgeState *s = opaque;
    s->want_write = false;
    hb_set_handlers(s);
    hb_drain_tx(s);
}

/* the guest's TX ring to the socket (or answered here) */
static void hb_drain_tx(SyborgHostBridgeState *s)
{
    while (s->ring_status == HB_RING_OK && !s->want_write) {
        uint32_t head = hb_area32(hb_mem, s, HB_RING_O_TX_HEAD), tail = hb_area32(hb_mem, s, HB_RING_O_TX_TAIL);
        uint32_t used = head - tail;
        if (!used) {
            return;
        }
        HbHeader h = { 0 };
        int status = 0;
        int act = HB_ACT_CORRUPT;
        if (used <= s->txs && !(used & 3) && used >= HB_HDR) {
            uint8_t hb[HB_HDR];
            hb_ring_copy(hb_mem, s, s->txo, s->txs, tail, hb, HB_HDR, 0);
            hb_decode(hb, &h);
            act = hb_tx_action(&h, used, s->fd >= 0, &status);
        }
        if (act == HB_ACT_CORRUPT) {
            hb_drop(s, "guest", &h, "truncated or corrupt TX ring: skipped to its head");
            hb_set_area32(hb_mem, s, HB_RING_O_TX_TAIL, head);
            return;
        }
        uint32_t len = HB_HDR + h.length;
        if (act == HB_ACT_SEND) {
            hb_ring_copy(hb_mem, s, s->txo, s->txs, tail, s->buf, len, 0);
            ssize_t n = send(s->fd, s->buf, len, MSG_DONTWAIT | MSG_NOSIGNAL);
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                s->want_write = true;           /* resumed by hb_writable */
                hb_set_handlers(s);
                return;
            }
            if (n != (ssize_t)len) {
                hb_disconnect(s, n < 0 ? strerror(errno) : "short send");
                continue;                       /* the same message again: answered "not ready" */
            }
            s->sent++;
        } else if (act == HB_ACT_REPLY) {
            if (status != HB_ERR_NOT_READY) {
                hb_drop(s, "guest", &h, status == HB_ERR_NOT_SUPPORTED ? "version mismatch" : "oversize or bad open");
            }
            hb_deliver_hdr(s, HB_REPLY, h.channel, h.id, h.op, status);
        } else if (status != HB_ERR_NOT_READY) {
            hb_drop(s, "guest", &h, "type or format not allowed");
        }
        hb_set_area32(hb_mem, s, HB_RING_O_TX_TAIL, tail + hb_pad4(len));
    }
}

static void hb_enable(SyborgHostBridgeState *s)
{
    uint8_t hdr[0x14];
    while (!g_queue_is_empty(s->pending)) {
        g_byte_array_unref(g_queue_pop_head(s->pending));
    }
    s->int_status = 0;
    hb_update_irq(s);
    if (!s->ring_size) {
        s->ring_status = HB_RING_OFF;
        return;
    }
    if (s->ring_size < HB_RING_HDR + 8192 || (s->ring_base & 3)) {
        s->ring_status = HB_RING_BAD_SIZE;
    } else if (address_space_read(&address_space_memory, s->ring_base, MEMTXATTRS_UNSPECIFIED, hdr, sizeof(hdr))
               != MEMTX_OK) {
        s->ring_status = HB_RING_UNMAPPED;
    } else {
        s->txo = hb_get32(hdr + HB_RING_O_TX_OFF);
        s->txs = hb_get32(hdr + HB_RING_O_TX_SIZE);
        s->rxo = hb_get32(hdr + HB_RING_O_RX_OFF);
        s->rxs = hb_get32(hdr + HB_RING_O_RX_SIZE);
        s->ring_status = hb_ring_check(s->ring_size, hb_get32(hdr), s->txo, s->txs, s->rxo, s->rxs);
    }
    fprintf(stderr, "syborg-hostbridge: ring %08x+%x: %s (status %u)\n", s->ring_base, s->ring_size,
            s->ring_status == HB_RING_OK ? "enabled" : "refused", s->ring_status);
    if (s->ring_status == HB_RING_OK) {
        hb_drain_tx(s);
    }
}

static uint64_t hb_read(void *opaque, hwaddr offset, unsigned size)
{
    SyborgHostBridgeState *s = opaque;
    switch (offset >> 2) {
    case HB_R_ID:          return SYBORG_ID_HOSTBRIDGE;
    case HB_R_VERSION:     return HB_VERSION;
    case HB_R_RING_BASE:   return s->ring_base;
    case HB_R_RING_SIZE:   return s->ring_size;
    case HB_R_INT_STATUS:  return s->int_status;
    case HB_R_INT_ENABLE:  return s->int_enable;
    case HB_R_CONNECTED:   return s->fd >= 0;
    case HB_R_MAX_PAYLOAD: return HB_MAX_PAYLOAD;
    case HB_R_DROPPED:     return s->dropped;
    case HB_R_RING_STATUS: return s->ring_status;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "syborg-hostbridge: read of register 0x%x\n", (int)offset);
        return 0;
    }
}

static void hb_write(void *opaque, hwaddr offset, uint64_t value, unsigned size)
{
    SyborgHostBridgeState *s = opaque;
    switch (offset >> 2) {
    case HB_R_RING_BASE:
        s->ring_base = value;
        break;
    case HB_R_RING_SIZE:
        s->ring_size = value;
        hb_enable(s);
        break;
    case HB_R_DOORBELL:
        hb_drain_tx(s);
        hb_flush_rx(s);
        break;
    case HB_R_INT_ACK:
        s->int_status &= ~(uint32_t)value;
        hb_update_irq(s);
        break;
    case HB_R_INT_ENABLE:
        s->int_enable = value & HB_INT_RX;
        hb_update_irq(s);
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "syborg-hostbridge: write to register 0x%x\n", (int)offset);
    }
}

static const MemoryRegionOps hb_ops = {
    .read = hb_read,
    .write = hb_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void hb_get_u32(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    SyborgHostBridgeState *s = SYBORG_HOSTBRIDGE(obj);
    uint32_t value = !strcmp(name, "connected") ? s->fd >= 0 : !strcmp(name, "dropped") ? s->dropped
                   : !strcmp(name, "sent") ? s->sent : s->received;
    visit_type_uint32(v, name, &value, errp);
}

static void hb_reset(DeviceState *dev)
{
    SyborgHostBridgeState *s = SYBORG_HOSTBRIDGE(dev);
    s->ring_base = s->ring_size = 0;
    s->int_enable = 0;
    s->dropped = 0;
    hb_enable(s);           /* ring off, queue emptied */
}

static void hb_realize(DeviceState *dev, Error **errp)
{
    SyborgHostBridgeState *s = SYBORG_HOSTBRIDGE(dev);
    s->reconnect = timer_new_ms(QEMU_CLOCK_REALTIME, hb_connect, s);
    if (s->socket_path && *s->socket_path) {
        hb_connect(s);
    }
}

static void hb_init(Object *obj)
{
    SyborgHostBridgeState *s = SYBORG_HOSTBRIDGE(obj);
    s->fd = -1;
    s->pending = g_queue_new();
    s->ring_status = HB_RING_OFF;
    memory_region_init_io(&s->iomem, obj, &hb_ops, s, "syborg-hostbridge", SYBORG_HOSTBRIDGE_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq);
}

static int hb_post_load(void *opaque, int version_id)
{
    SyborgHostBridgeState *s = opaque;
    if (s->ring_status == HB_RING_OK) {
        hb_flush_rx(s);
    }
    hb_update_irq(s);
    return 0;
}

static const VMStateDescription vmstate_hb = {
    .name = "syborg-hostbridge",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = hb_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(ring_base, SyborgHostBridgeState),
        VMSTATE_UINT32(ring_size, SyborgHostBridgeState),
        VMSTATE_UINT32(ring_status, SyborgHostBridgeState),
        VMSTATE_UINT32(int_status, SyborgHostBridgeState),
        VMSTATE_UINT32(int_enable, SyborgHostBridgeState),
        VMSTATE_UINT32(dropped, SyborgHostBridgeState),
        VMSTATE_UINT32(txo, SyborgHostBridgeState),
        VMSTATE_UINT32(txs, SyborgHostBridgeState),
        VMSTATE_UINT32(rxo, SyborgHostBridgeState),
        VMSTATE_UINT32(rxs, SyborgHostBridgeState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property hb_properties[] = {
    DEFINE_PROP_STRING("socket", SyborgHostBridgeState, socket_path),
};

static void hb_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    dc->vmsd = &vmstate_hb;
    dc->realize = hb_realize;
    device_class_set_legacy_reset(dc, hb_reset);
    device_class_set_props(dc, hb_properties);
    for (const char *const *n = (const char *const[]){ "connected", "dropped", "sent", "received", NULL }; *n; n++) {
        object_class_property_add(oc, *n, "uint32", hb_get_u32, NULL, NULL, NULL);
    }
}

static const TypeInfo hb_info = {
    .name = TYPE_SYBORG_HOSTBRIDGE,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(SyborgHostBridgeState),
    .instance_init = hb_init,
    .class_init = hb_class_init,
};

static void hb_register_types(void)
{
    type_register_static(&hb_info);
}

type_init(hb_register_types)
