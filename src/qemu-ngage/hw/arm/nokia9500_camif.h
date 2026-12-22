/*
 * Nokia 9500 (RA-2) camera: the frame logic of the OMAP1510 camera interface as CamPdd.pdd uses it, QEMU-free
 * (nokia9500_cam.c has the registers; host test tests/nokia9500_cam_test.c).
 *
 * The sensor's frames never stop: it sends one after the other as long as the interface runs, whether or not a DMA
 * is armed. CamPdd arms its DMA in the ISR of a frame end (0x5010F6BC), so the first frame has no reader and must
 * still end [V code + run].
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef NOKIA9500_CAMIF_H
#define NOKIA9500_CAMIF_H

#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#define RA2_CAMIF_V_UP     0x01         /* IT_STATUS: a frame begins */
#define RA2_CAMIF_V_DOWN   0x02         /* a frame ends */
#define RA2_CAM_MAX        (640 * 480 * 2)

#define RA2_CAM_REG_SIZE   3            /* sensor register: bits 2-5 the picture size, bit 1 set in the RGB formats */

typedef struct Ra2CamFrame {
    uint32_t len, pos;                  /* the frame being sent, in bytes */
    uint32_t seen;                      /* pos at the last tick */
    uint32_t frames;                    /* frames ended */
    uint32_t events;                    /* IT_STATUS */
    bool in_frame;
} Ra2CamFrame;

/*
 * The picture size of sensor register 3. CamPdd's format table (0x50112DB0, 20-byte entries: format, register list,
 * frame bytes) sets the code with each format [V]: 0 640x480 (0x96000), 1 320x240 (0x25800), 3 160x120 (0x9600),
 * 6 176x144 (0xC600), 7 352x288 (0x31800), 8 128x96 (0x6000), 15 640x480. The digital zoom's lists (0x50113BB8..)
 * change the code and not the frame's bytes: 2 for 320x240, 4 for 160x120, 9 for 128x96 [V].
 * The driver's DMA is longer than a frame (it measures what came), so the length has to come from here.
 */
static inline bool ra2_cam_size(uint8_t reg3, unsigned *w, unsigned *h)
{
    static const uint16_t SIZE[16][2] = {
        [0] = { 640, 480 }, [1] = { 320, 240 }, [2] = { 320, 240 }, [3] = { 160, 120 }, [4] = { 160, 120 },
        [6] = { 176, 144 }, [7] = { 352, 288 }, [8] = { 128, 96 }, [9] = { 128, 96 }, [15] = { 640, 480 },
    };

    *w = SIZE[reg3 >> 2 & 15][0];
    *h = SIZE[reg3 >> 2 & 15][1];
    return *w != 0;
}

/*
 * The sensor's power-on registers. The driver takes the reset line (CAMIF GPIO) low when it closes the camera, and at
 * the next opening it writes only the registers that differ from its table: capturing starts at the end of the last
 * write (0x5010DA0C). A sensor that kept its registers left it nothing to write and CamServerCore waited for ever [V run].
 */
static inline void ra2_cam_sensor_reset(uint8_t regs[256])
{
    memset(regs, 0, 256);
    regs[1] = 0x02;                 /* the self-test (CamPdd 0x5010eb34) wants bit 1 of register 1 [V code; meaning I] */
}

static inline void ra2_cam_frame_end(Ra2CamFrame *f)
{
    f->in_frame = false;
    f->events |= RA2_CAMIF_V_DOWN;
    f->frames++;
}

/*
 * A frame time has passed: the frame ends, read or not, else the next one of len bytes begins; true = it began.
 * A frame that is being read goes on: QEMU's DMA needs longer than a frame time for 640x480, and the driver takes a
 * cut frame for an error and asks for the still again, for ever [V run].
 */
static inline bool ra2_cam_frame_tick(Ra2CamFrame *f, uint32_t len)
{
    if (f->in_frame) {
        if (f->pos != f->seen) {
            f->seen = f->pos;
        } else {
            ra2_cam_frame_end(f);
        }
        return false;
    }
    f->len = len;
    f->pos = f->seen = 0;
    f->in_frame = true;
    f->events |= RA2_CAMIF_V_UP;
    return true;
}

/* one 32-bit read of the FIFO: the word's offset in the frame, -1 = no data; the last word ends the frame */
static inline int32_t ra2_cam_frame_read(Ra2CamFrame *f)
{
    int32_t at = f->pos;

    if (!f->in_frame || f->pos >= f->len) {
        return -1;
    }
    f->pos += 4;
    if (f->pos >= f->len) {
        ra2_cam_frame_end(f);
    }
    return at;
}

/* the DMA request */
static inline bool ra2_cam_frame_drq(const Ra2CamFrame *f)
{
    return f->in_frame && f->pos < f->len;
}

#endif
