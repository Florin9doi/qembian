/*
 * Nokia 9500 (RA-2) camera, used from the cover UI (CuiApps/Camera) through CamPdd.pdd.
 *
 * - The sensor on the OMAP I2C bus at 0x3C [V CamPdd 0x5010d964..0x5010de34: every transfer goes to 0x3C]: 8-bit
 *   register numbers; a write is [register, value], a read is [register] then one byte. At power-up the PDD reads
 *   registers 0..0x7F one by one and later writes back the ones that differ from its table (0x5010da0c), the
 *   protocol of the 6600's sensor (ngage_cam.c) over the OMAP I2C controller instead of GPIO lines.
 *
 * Works only with Camera's own setting Options > Settings > "Camera sounds" Off (it is On by default), whatever the
 * profile [V owner]: there is no DSP to play the shutter tone, the thread that plays it dies (NULL load at 0x507D95C8 in
 * BridgeApi.dll, H-ra2-bal) and Camera, after saving the photo, waits for it for ever [V run].
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "hw/i2c/i2c.h"
#include "hw/core/irq.h"
#include "hw/arm/omap.h"
#include "system/memory.h"
#include "system/address-spaces.h"
#include "qemu/timer.h"
#include "ngage_cam.h"
#include "nokia9500_cam.h"
#include "nokia9500_camif.h"

#define TYPE_RA2_SENSOR "nokia9500-cam-sensor"
OBJECT_DECLARE_SIMPLE_TYPE(Ra2Sensor, RA2_SENSOR)

struct Ra2Sensor {
    I2CSlave parent_obj;
    uint8_t regs[256];
    uint8_t ptr;
    bool have_ptr;                  /* the first byte of a write is the register number */
};

static int sensor_event(I2CSlave *i2c, enum i2c_event e)
{
    Ra2Sensor *s = RA2_SENSOR(i2c);

    if (e == I2C_START_SEND) {
        s->have_ptr = false;
    }
    return 0;
}

static int sensor_send(I2CSlave *i2c, uint8_t data)
{
    Ra2Sensor *s = RA2_SENSOR(i2c);

    if (!s->have_ptr) {
        s->ptr = data;
        s->have_ptr = true;
        return 0;
    }
    qemu_log_mask(LOG_UNIMP, "nokia9500-cam: sensor reg %02x = %02x\n", s->ptr, data);
    s->regs[s->ptr++] = data;
    return 0;
}

static uint8_t sensor_recv(I2CSlave *i2c)
{
    Ra2Sensor *s = RA2_SENSOR(i2c);

    return s->regs[s->ptr++];
}

static void sensor_class_init(ObjectClass *oc, const void *data)
{
    I2CSlaveClass *k = I2C_SLAVE_CLASS(oc);

    k->event = sensor_event;
    k->send = sensor_send;
    k->recv = sensor_recv;
}

static const TypeInfo sensor_info = {
    .name = TYPE_RA2_SENSOR,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(Ra2Sensor),
    .class_init = sensor_class_init,
};

static void sensor_register(void)
{
    type_register_static(&sensor_info);
}
type_init(sensor_register)

/*
 * OMAP1510 camera interface at 0xFFFB6800 (CamPdd reaches it through EKern helpers 0x5000FB64 write, 0x5000FB74
 * modify, 0x5000FB84 read, 0x5000FB94 FIFO flush) [V]: +00 CTRLCLOCK (0xF0 on, bit 7 the camera clock), +04 IT_STATUS
 * (events, cleared by the read), +08 MODE, +0C STATUS, +10 CAMDATA (the FIFO), +14 GPIO (sensor reset), +18
 * PEAK_COUNTER. The PDD starts a frame with MODE 0x2030B (DMA on, threshold 1, VGA, byte order, FIFO-full event)
 * and waits for the end-of-frame event (IT_STATUS bit 1, enabled by MODE bit 5); its ISR (0x5010F400) takes the
 * frame's length from the DMA's progress [V run + code].
 *
 * The model: while the clock and DMA run, the sensor sends a frame of the test pattern every 50 ms (nokia9500_camif.h),
 * its size and format from the sensor's register 3 (RGB565 for the RGB formats [inferred]: the phone was only seen to
 * use YUV). The driver arms the DMA in the interrupt of a frame end and then
 * restarts the interface (FIFO reset), so frames have to come and end without a DMA too. It counts what the DMA wrote
 * from CPC as the last element's address (0x5010F280: CPC - start + 4) [V], hence omap_dma_cpc_last.
 */
#define RA2_CAMIF_BASE   0xfffb6800
#define CAMIF_CTRLCLOCK  0
#define CAMIF_IT_STATUS  1
#define CAMIF_MODE       2
#define CAMIF_STATUS     3
#define CAMIF_CAMDATA    4
#define CAMIF_GPIO       5              /* bit 0: the sensor out of reset */
#define CLK_LCLK         0x80
#define MODE_EN_DMA      0x100
#define MODE_EN_FIFO_FULL 0x20000
#define MODE_RAZ_FIFO    0x40000
#define RA2_CAM_FRAME_NS (50 * 1000 * 1000)

typedef struct Ra2CamIf {
    MemoryRegion mr;
    Ra2Sensor *sensor;
    uint32_t regs[8];
    qemu_irq irq, drq;
    QEMUTimer *timer;
    uint8_t *buf;
    Ra2CamFrame frame;
} Ra2CamIf;

static bool camif_streaming(Ra2CamIf *s)
{
    return (s->regs[CAMIF_CTRLCLOCK] & CLK_LCLK) && (s->regs[CAMIF_MODE] & MODE_EN_DMA);
}

static void camif_update(Ra2CamIf *s)
{
    uint32_t mode = s->regs[CAMIF_MODE];
    uint32_t en = (mode >> 4 & 0xf) | (mode & MODE_EN_FIFO_FULL ? 0x10 : 0);

    qemu_set_irq(s->irq, (s->frame.events & en) != 0);
    qemu_set_irq(s->drq, ra2_cam_frame_drq(&s->frame));
}

static void camif_tick(void *opaque)
{
    Ra2CamIf *s = opaque;
    uint8_t reg3 = s->sensor->regs[RA2_CAM_REG_SIZE];
    unsigned w, h;

    if (!camif_streaming(s)) {
        return;
    }
    if (!ra2_cam_size(reg3, &w, &h)) {
        qemu_log_mask(LOG_UNIMP, "nokia9500-camif: unknown picture size, sensor reg 03 = %02x\n", reg3);
        w = 160;
        h = 120;
    }
    if (ra2_cam_frame_tick(&s->frame, w * h * 2)) {
        ngage_cam_pattern_wh(s->buf, w, h, s->frame.frames, reg3 & 2 ? CAM_FMT_RGB565 : CAM_FMT_YUV);
        qemu_log_mask(LOG_UNIMP, "nokia9500-camif: frame %u, %ux%u, sensor reg 03 = %02x\n", s->frame.frames, w, h,
                      reg3);
    }
    camif_update(s);
    timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + RA2_CAM_FRAME_NS);
}

static uint64_t camif_read(void *opaque, hwaddr a, unsigned size)
{
    Ra2CamIf *s = opaque;
    uint32_t v = a < 0x20 ? s->regs[a / 4] : 0;

    switch (a / 4) {
    case CAMIF_CAMDATA: {
        int32_t at = ra2_cam_frame_read(&s->frame);

        camif_update(s);
        return at < 0 ? 0 : ldl_le_p(s->buf + at);
    }
    case CAMIF_IT_STATUS:
        v = s->frame.events;
        s->frame.events = 0;
        camif_update(s);
        break;
    case CAMIF_STATUS:
        v = s->frame.in_frame;          /* VSTATUS: inside a frame [I] */
        break;
    }
    qemu_log_mask(LOG_UNIMP, "nokia9500-camif: R %02x -> %08x\n", (unsigned)a, v);
    return v;
}

static void camif_write(void *opaque, hwaddr a, uint64_t val, unsigned size)
{
    Ra2CamIf *s = opaque;

    qemu_log_mask(LOG_UNIMP, "nokia9500-camif: W %02x = %08x\n", (unsigned)a, (uint32_t)val);
    if (a >= 0x20 || a / 4 == CAMIF_IT_STATUS || a / 4 == CAMIF_CAMDATA) {
        return;
    }
    s->regs[a / 4] = val;
    if (a / 4 == CAMIF_GPIO && !(val & 1)) {
        ra2_cam_sensor_reset(s->sensor->regs);
    }
    if (a / 4 == CAMIF_MODE && (val & MODE_RAZ_FIFO)) {
        s->frame.in_frame = false;      /* reset the FIFO: the frame being sent is dropped */
        s->regs[CAMIF_MODE] &= ~MODE_RAZ_FIFO;
    }
    if (camif_streaming(s)) {
        if (!timer_pending(s->timer)) {
            timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + RA2_CAM_FRAME_NS);
        }
    } else {
        timer_del(s->timer);
        s->frame.in_frame = false;
    }
    camif_update(s);
}

static const MemoryRegionOps camif_ops = {
    .read = camif_read,
    .write = camif_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

void ra2_cam_init(struct omap_mpu_state_s *mpu)
{
    I2CSlave *i2c = i2c_slave_create_simple(omap_i2c_bus(mpu->i2c[0]), TYPE_RA2_SENSOR, 0x3c);
    Ra2CamIf *s = g_new0(Ra2CamIf, 1);

    s->sensor = RA2_SENSOR(i2c);
    ra2_cam_sensor_reset(s->sensor->regs);
    s->irq = qdev_get_gpio_in(mpu->ih[0], OMAP_INT_CAMERA);
    s->drq = mpu->drq[OMAP_DMA_CAMERA_IF_RX];
    omap_dma_cpc_last(mpu->dma, OMAP_DMA_CAMERA_IF_RX);
    s->buf = g_malloc0(RA2_CAM_MAX);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, camif_tick, s);
    memory_region_init_io(&s->mr, NULL, &camif_ops, s, "omap1510.camif", 0x100);
    memory_region_add_subregion_overlap(get_system_memory(), RA2_CAMIF_BASE, &s->mr, 10);
}
