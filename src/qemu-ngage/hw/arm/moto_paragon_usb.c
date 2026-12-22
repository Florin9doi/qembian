/*
 * Motorola Paragon: the USB link between the OMAP1510 and the baseband processor.
 * docs/devices/moto-a925/bring-up.md "Modem link".
 *
 *   0xFFFBA000  the OMAP's USB host: a standard OHCI [V USBLinkHostController.ldd], QEMU's
 *   0xFFFEC200  the local-bus MMU: translates the OHCI's DMA addresses. USBLinkDeviceExtension.dll loads one 64 KB
 *               page, bus 0x3F000000 -> SDRAM, and gives the driver all its descriptors and buffers from it
 *               [V A1000 0x51047618, run]. H-par-lbmmu: only that one page is modelled.
 *   the BP      a full-speed device, vendor 0x22B8, with two vendor interfaces (class FF, subclass 9, protocol FF):
 *               number 10 = "mot_ipc_ipc", 11 = "mot_ipc_acm1", one bulk endpoint each way
 *               [V USBLinkUser.exe, A1000 0x511a8f10, 0x511a9034, 0x511a8dec]. Product id, strings and the order of
 *               the endpoints [I].
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/usb/usb.h"
#include "hw/usb/hcd-ohci.h"
#include "system/address-spaces.h"
#include "moto_paragon_bp.h"

#define PAR_OHCI     0xfffba000
#define PAR_LBMMU    0xfffec200
#define BP_MPS       64

/* ---- the BP's USB device -------------------------------------------------------------- */

#define TYPE_PARAGON_BP "paragon-bp-usb"
OBJECT_DECLARE_SIMPLE_TYPE(ParagonBp, PARAGON_BP)

struct ParagonBp {
    USBDevice dev;
    uint8_t config;
    GQueue *tx[BP_PIPES];       /* GByteArray: transfers to the phone */
    size_t txpos[BP_PIPES];     /* sent of the first one */
};

static ParagonBp *paragon_bp;

static const uint8_t bp_device_desc[] = {
    18, USB_DT_DEVICE, 0x10, 0x01, 0, 0, 0, BP_MPS,
    0xb8, 0x22, 0x02, 0x38, 0x01, 0x00,         /* Motorola, product [I], version */
    0, 0, 0, 1
};

#define BP_IFACE(num, ep) \
    9, USB_DT_INTERFACE, num, 0, 2, 0xff, 0x09, 0xff, 0, \
    7, USB_DT_ENDPOINT, 0x80 | (ep), USB_ENDPOINT_XFER_BULK, BP_MPS, 0, 0, \
    7, USB_DT_ENDPOINT, (ep), USB_ENDPOINT_XFER_BULK, BP_MPS, 0, 0

static const uint8_t bp_config_desc[] = {
    9, USB_DT_CONFIG, 9 + 2 * 23, 0, 2, 1, 0, 0xc0, 0,
    BP_IFACE(10, 1),
    BP_IFACE(11, 2),
};

static void bp_usb_set_config(ParagonBp *s, uint8_t v)
{
    s->config = v;
    qemu_log_mask(LOG_UNIMP, "paragon-usb: BP configuration %u\n", v);
    if (v) {
        bp_reset();
    }
}

static void bp_usb_reset(USBDevice *dev)
{
    ParagonBp *s = PARAGON_BP(dev);

    s->config = 0;
    for (unsigned i = 0; i < BP_PIPES; i++) {
        GByteArray *b;

        while ((b = g_queue_pop_head(s->tx[i]))) {
            g_byte_array_free(b, true);
        }
        s->txpos[i] = 0;
    }
}

static void bp_usb_control(USBDevice *dev, USBPacket *p, int request, int value, int index, int length,
                           uint8_t *data)
{
    ParagonBp *s = PARAGON_BP(dev);
    const uint8_t *d = NULL;
    size_t n = 0;

    qemu_log_mask(LOG_UNIMP, "paragon-usb: control %04x value %04x index %04x length %u\n", request, value, index,
                  length);
    switch (request) {
    case DeviceOutRequest | USB_REQ_SET_ADDRESS:
        dev->addr = value;
        return;
    case DeviceRequest | USB_REQ_GET_DESCRIPTOR:
        if (value >> 8 == USB_DT_DEVICE) {
            d = bp_device_desc;
            n = sizeof(bp_device_desc);
        } else if (value >> 8 == USB_DT_CONFIG) {
            d = bp_config_desc;
            n = sizeof(bp_config_desc);
        } else {
            p->status = USB_RET_STALL;
            return;
        }
        n = MIN(n, length);
        memcpy(data, d, n);
        p->actual_length = n;
        return;
    case DeviceRequest | USB_REQ_GET_CONFIGURATION:
        data[0] = s->config;
        p->actual_length = 1;
        return;
    case DeviceOutRequest | USB_REQ_SET_CONFIGURATION:
        bp_usb_set_config(s, value);
        return;
    case DeviceRequest | USB_REQ_GET_STATUS:
    case InterfaceRequest | USB_REQ_GET_STATUS:
    case EndpointRequest | USB_REQ_GET_STATUS:
        data[0] = data[1] = 0;
        p->actual_length = 2;
        return;
    case InterfaceRequest | USB_REQ_GET_INTERFACE:
        data[0] = 0;
        p->actual_length = 1;
        return;
    case InterfaceOutRequest | USB_REQ_SET_INTERFACE:
    case DeviceOutRequest | USB_REQ_CLEAR_FEATURE:
    case DeviceOutRequest | USB_REQ_SET_FEATURE:
    case EndpointOutRequest | USB_REQ_CLEAR_FEATURE:
        return;
    default:
        p->status = USB_RET_STALL;
    }
}

static void bp_usb_data(USBDevice *dev, USBPacket *p)
{
    ParagonBp *s = PARAGON_BP(dev);
    unsigned pipe = p->ep->nr - 1;

    if (pipe >= BP_PIPES) {
        p->status = USB_RET_STALL;
        return;
    }
    if (p->pid == USB_TOKEN_OUT) {
        g_autofree uint8_t *buf = g_malloc(p->iov.size + 1);
        size_t n = p->iov.size;

        usb_packet_copy(p, buf, n);
        bp_receive(pipe, buf, n);
    } else {
        GByteArray *b = g_queue_peek_head(s->tx[pipe]);
        size_t n;

        if (!b) {
            p->status = USB_RET_NAK;
            return;
        }
        n = MIN(b->len - s->txpos[pipe], p->iov.size);
        usb_packet_copy(p, b->data + s->txpos[pipe], n);
        s->txpos[pipe] += n;
        if (n < BP_MPS) {                       /* a short packet (or an empty one) ends the transfer */
            g_byte_array_free(g_queue_pop_head(s->tx[pipe]), true);
            s->txpos[pipe] = 0;
        }
    }
}

void paragon_usb_send(unsigned pipe, const uint8_t *p, size_t n)
{
    ParagonBp *s = paragon_bp;
    GByteArray *b;

    if (!s->config) {
        return;
    }
    b = g_byte_array_sized_new(n);
    g_byte_array_append(b, p, n);
    g_queue_push_tail(s->tx[pipe], b);
    usb_wakeup(usb_ep_get(&s->dev, USB_TOKEN_IN, pipe + 1), 0);
}

static void bp_usb_realize(USBDevice *dev, Error **errp)
{
    ParagonBp *s = PARAGON_BP(dev);

    dev->auto_attach = 0;
    dev->speed = USB_SPEED_FULL;
    dev->speedmask = USB_SPEED_MASK_FULL;
    for (unsigned i = 0; i < BP_PIPES; i++) {
        s->tx[i] = g_queue_new();
    }
    usb_ep_init(dev);
    for (unsigned i = 0; i < BP_PIPES; i++) {
        usb_ep_set_type(dev, USB_TOKEN_IN, i + 1, USB_ENDPOINT_XFER_BULK);
        usb_ep_set_type(dev, USB_TOKEN_OUT, i + 1, USB_ENDPOINT_XFER_BULK);
        usb_ep_set_max_packet_size(dev, USB_TOKEN_IN, i + 1, BP_MPS);
        usb_ep_set_max_packet_size(dev, USB_TOKEN_OUT, i + 1, BP_MPS);
    }
}

static void bp_usb_class_init(ObjectClass *klass, const void *data)
{
    USBDeviceClass *uc = USB_DEVICE_CLASS(klass);

    uc->realize = bp_usb_realize;
    uc->product_desc = "Motorola Paragon BP";
    uc->handle_reset = bp_usb_reset;
    uc->handle_control = bp_usb_control;
    uc->handle_data = bp_usb_data;
    DEVICE_CLASS(klass)->user_creatable = false;
}

/*
 * The BP connects once the host listens: the driver only learns of a device from the root hub's status-change
 * interrupt [V 0x51043ea8], and a device already there when the controller starts causes none.
 */
#define BP_BOOT_MS 200          /* the BP's start-up after that [I] */
static OHCISysBusState *par_ohci;
static QEMUTimer *bp_attach_timer;
static bool bp_seen;

static void bp_attach_tick(void *opaque)
{
    USBDevice *dev = USB_DEVICE(paragon_bp);
    OHCIState *o = &par_ohci->ohci;
    bool ready = (o->intr & 0x80000040) == 0x80000040 && (o->ctl & 0xc0) == 0x80;

    if (ready && bp_seen && !dev->attached) {
        usb_device_attach(dev, &error_abort);
        qemu_log_mask(LOG_UNIMP, "paragon-usb: BP connected\n");
    }
    bp_seen = ready;
    if (!dev->attached) {
        timer_mod(bp_attach_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + BP_BOOT_MS);
    }
}

void paragon_usb_reset(void)
{
    USBDevice *dev = USB_DEVICE(paragon_bp);

    if (dev->attached) {
        usb_device_detach(dev);
    }
    bp_seen = false;
    timer_mod(bp_attach_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + BP_BOOT_MS);
}

/* ---- the local-bus MMU: one page (H-par-lbmmu) ---------------------------------------------- */

static uint16_t par_lbmmu[0x80];

static uint64_t par_lbmmu_read(void *opaque, hwaddr addr, unsigned size)
{
    return par_lbmmu[addr >> 1];
}

static void par_lbmmu_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    par_lbmmu[addr >> 1] = val;
    if (addr == 0x28 && (val & 1)) {            /* load the entry: CAM 0x2c/0x30 -> RAM 0x34/0x38 */
        uint32_t bus = (uint32_t)par_lbmmu[0x2c >> 1] << 22 | (par_lbmmu[0x30 >> 1] >> 4) << 12;
        uint32_t phys = (uint32_t)par_lbmmu[0x34 >> 1] << 16 | (par_lbmmu[0x38 >> 1] & 0xfc00);

        par_ohci->ohci.localmem_base = (dma_addr_t)phys - bus;
        qemu_log_mask(LOG_UNIMP, "paragon-usb: local bus %08x -> %08x\n", bus, phys);
    }
}

static const MemoryRegionOps par_lbmmu_ops = {
    .read = par_lbmmu_read,
    .write = par_lbmmu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 2, .max_access_size = 2 },
};

void paragon_usb_init(MemoryRegion *sys, qemu_irq ohci_irq)
{
    MemoryRegion *mmu = g_new(MemoryRegion, 1);
    DeviceState *dev = qdev_new(TYPE_SYSBUS_OHCI);
    USBDevice *bp;

    qdev_prop_set_uint32(dev, "num-ports", 3);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(dev), 0, PAR_OHCI, 1);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, ohci_irq);
    par_ohci = SYSBUS_OHCI(dev);

    memory_region_init_io(mmu, NULL, &par_lbmmu_ops, NULL, "paragon.lbmmu", 0x100);
    memory_region_add_subregion_overlap(sys, PAR_LBMMU, mmu, 1);

    bp = USB_DEVICE(qdev_new(TYPE_PARAGON_BP));
    paragon_bp = PARAGON_BP(bp);
    usb_realize_and_unref(bp, &par_ohci->ohci.bus, &error_fatal);
    bp_attach_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, bp_attach_tick, NULL);
}

static const TypeInfo paragon_usb_types[] = {
    {
        .name = TYPE_PARAGON_BP,
        .parent = TYPE_USB_DEVICE,
        .instance_size = sizeof(ParagonBp),
        .class_init = bp_usb_class_init,
    },
};

DEFINE_TYPES(paragon_usb_types)
