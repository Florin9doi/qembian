/*
 * Nokia 9000 / 9110: UART1 is shared by RS-232 and the infrared port. A chip register picks which one the UART
 * drives (9110: Élan SC400 CSC EAh bit 0 [V: register manual, GEOS's serial driver]; 9000: E3G F3F8h bit 0 [I:
 * the BIOS's IR service sets it with the direction bits]). In infrared (slow-speed, SIR) mode the UART's bytes
 * are the IrDA SIR byte stream, which GEOS frames itself (IrLAP on its serial port 4), so this chardev sends
 * them over the IR link (ngage_irlink.c: irda=udp:..., the same link as the 6600, 9210 and 9500) and gives the
 * UART what the link brings; in RS-232 mode it passes the bytes to the board's first -serial port.
 *
 * QEMU's 16550 is the UART: this chardev is its backend.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "chardev/char.h"
#include "chardev/char-fe.h"
#include "ngage_irlink.h"

#define TYPE_CHARDEV_N9_IRPORT "chardev-n9-irport"
OBJECT_DECLARE_SIMPLE_TYPE(N9IrPort, CHARDEV_N9_IRPORT)

/* the board's side (no header: the build copies only nokia9*.c) */
Chardev *n9_irport_new(const char *name, const char *irda_spec, Chardev *rs232, Chardev *ir_chr,
                       bool (*ir_on)(void *), void *opaque);

struct N9IrPort {
    Chardev parent;
    NgageIrLink link;
    CharFrontend rs232;
    bool rs232_on;
    bool (*ir_on)(void *opaque);
    void *opaque;
};

static bool irport_ir(N9IrPort *p)
{
    return p->ir_on && p->ir_on(p->opaque);
}

/* the UART sent bytes */
static int irport_chr_write(Chardev *chr, const uint8_t *buf, int len)
{
    N9IrPort *p = CHARDEV_N9_IRPORT(chr);

    if (irport_ir(p)) {
        for (int i = 0; i < len; i++) {
            ngage_irlink_tx(&p->link, buf[i]);
        }
    } else if (p->rs232_on) {
        qemu_chr_fe_write_all(&p->rs232, buf, len);
    }
    return len;
}

/* the UART has room again */
static void irport_accept_input(Chardev *chr)
{
    N9IrPort *p = CHARDEV_N9_IRPORT(chr);

    ngage_irlink_kick(&p->link);
    if (p->rs232_on) {
        qemu_chr_fe_accept_input(&p->rs232);
    }
}

/* light from the link: the UART hears it only in infrared mode, else it is dropped */
static unsigned irport_rx_room(void *opaque)
{
    N9IrPort *p = opaque;

    return irport_ir(p) ? MAX(qemu_chr_be_can_write(CHARDEV(p)), 0) : sizeof(p->link.rx);
}

static void irport_rx_bytes(void *opaque, const uint8_t *buf, unsigned n)
{
    N9IrPort *p = opaque;

    if (irport_ir(p)) {
        qemu_chr_be_write(CHARDEV(p), buf, n);
    }
}

static int irport_rs232_can_read(void *opaque)
{
    N9IrPort *p = opaque;

    return irport_ir(p) ? 0 : qemu_chr_be_can_write(CHARDEV(p));
}

static void irport_rs232_read(void *opaque, const uint8_t *buf, int n)
{
    qemu_chr_be_write(CHARDEV(opaque), buf, n);
}

static void irport_class_init(ObjectClass *oc, const void *data)
{
    ChardevClass *cc = CHARDEV_CLASS(oc);

    cc->chr_write = irport_chr_write;
    cc->chr_accept_input = irport_accept_input;
}

static const TypeInfo irport_info = {
    .name = TYPE_CHARDEV_N9_IRPORT,
    .parent = TYPE_CHARDEV,
    .instance_size = sizeof(N9IrPort),
    .class_init = irport_class_init,
};

static void irport_register(void)
{
    type_register_static(&irport_info);
}

type_init(irport_register)

/*
 * name: the chardev's label and the link's log prefix. irda_spec: irda=udp:... (or NULL); ir_chr: the link's
 * chardev when there is no irda= (may be NULL: IR goes nowhere); rs232: the RS-232 side (may be NULL).
 */
Chardev *n9_irport_new(const char *name, const char *irda_spec, Chardev *rs232, Chardev *ir_chr,
                       bool (*ir_on)(void *), void *opaque)
{
    N9IrPort *p = CHARDEV_N9_IRPORT(object_new(TYPE_CHARDEV_N9_IRPORT));
    Chardev *chr = CHARDEV(p);

    p->ir_on = ir_on;
    p->opaque = opaque;
    /* the UART's chardev property finds it by label in /chardevs */
    chr->label = g_strdup(name);
    object_property_add_child(object_get_container("chardevs"), chr->label, OBJECT(chr));
    object_unref(OBJECT(chr));
    if (rs232 && qemu_chr_fe_init(&p->rs232, rs232, NULL)) {
        p->rs232_on = true;
        qemu_chr_fe_set_handlers(&p->rs232, irport_rs232_can_read, irport_rs232_read, NULL, NULL, p, NULL,
                                 true);
    }
    ngage_irlink_init(&p->link, name, irda_spec, ir_chr, irport_rx_room, irport_rx_bytes, p);
    return chr;
}
