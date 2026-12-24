/*
 * Nokia 9500 (RA-2) and 7710 (RM-12) cameras: the frame logic of the OMAP1510 camera interface as CamPdd.pdd uses it, QEMU-free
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
#include "ngage_cam.h"

#define RA2_CAMIF_V_UP     0x01         /* IT_STATUS: a frame begins */
#define RA2_CAMIF_V_DOWN   0x02         /* a frame ends */
#define RA2_CAM_MAX        (640 * 480 * 2)

#define RA2_CAM_REG_SIZE   3            /* sensor register: bits 2-5 the picture size, bit 1 set in the RGB formats */

typedef struct Ra2CamFrame {
    uint32_t len, pos;                  /* the frame being sent, in bytes */
    uint32_t seen;                      /* pos at the last tick */
    uint32_t frames;                    /* frames ended */
    uint32_t events;                    /* IT_STATUS */
    uint32_t tail;                      /* the frame's last bytes, left in the FIFO for the ISR (RM12_CAM_TAIL; 9500: 0) */
    bool timed;                         /* 7710: a frame ends at a tick, not when it has been read */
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

/*
 * The 7710 (campdd.pdd 0x502DBC80) has another sensor on the same bus and interface, the 7610's kind (ngage_cam.h):
 * the size is in register 4, every frame starts with 44 header bytes, stills are JPEGs in the sensor's transport.
 * - The DMA is armed in the ISR of a frame's begin, always for 0xC8020 bytes in 16-byte frames; the ISR of its end
 *   (0x502DC0E4) counts what the DMA wrote and reads the last 3 words from the FIFO itself. All lengths of the format
 *   table are 16 n + 12 (0x502E1184, 44-byte entries: +36 the length wanted, 0 = any, +40 the most) [V code].
 * - A frame must last: after its begin the driver masks the events for a moment and unmasks them by reading IT_STATUS
 *   away (0x502DF664, 0x502DF640). QEMU's DMA had the picture at once, the end fell into that window and was lost, the
 *   DMA was not stopped and arming it at the next begin was a kernel fault (PLAT 107) [V run]. Hence Ra2CamFrame.timed.
 * - Register 4, from that table [V]: bits 0-2 the size (0 = a still), bit 3 set in the RGB format, bit 6 JPEG,
 *   bits 4-5 the still's size: 0 = format 0x52300000, 1280x960 [V CamServerCore 0x502C9D46], High quality in Camera; 2 =
 *   format 0x4F300000, 1152x864 [I], not used by CamServerCore.
 * - A still: every word byte-reversed (0x502DC920), 0xA5 escapes (0x502DC9B0), its length in registers 0xF6-0xF8, 0xFA
 *   bits 6-7 = good (0x502DC6B8) [V code].
 */
#define RM12_CAM_REG_SIZE  4
#define RM12_CAM_JPEG      0x40
#define RM12_CAM_TAIL      12
#define RM12_CAM_MAX       0xc802c      /* the table's longest: a still */

static inline bool rm12_cam_size(uint8_t reg4, unsigned *w, unsigned *h)
{
    static const uint16_t SIZE[8][2] = {
        [0] = { CAM_RM1_W, CAM_RM1_H }, [1] = { 640, 480 }, [2] = { 320, 240 }, [3] = { 160, 120 },
        [4] = { 128, 96 }, [5] = { 352, 288 }, [6] = { 176, 144 },
    };

    *w = SIZE[reg4 & 7][0];
    *h = SIZE[reg4 & 7][1];
    if (!(reg4 & 7) && (reg4 >> 4 & 3) == 2) {
        *w = CAM_CAMX_W;
        *h = CAM_CAMX_H;
    }
    return *w && (reg4 & 7 || reg4 & RM12_CAM_JPEG);    /* the full size comes as a JPEG only */
}

/*
 * A frame of the test pattern as the 7710's sensor sends it (buf: RM12_CAM_MAX bytes); its length, 0 = unknown size.
 * *jpeg = a still's JPEG length, else 0: for rm12_cam_frame_done.
 */
static inline uint32_t rm12_cam_frame(const uint8_t regs[256], uint8_t *buf, uint32_t frame, uint32_t *jpeg)
{
    uint8_t reg4 = regs[RM12_CAM_REG_SIZE];
    unsigned w, h;
    uint32_t n;

    *jpeg = 0;
    if (!rm12_cam_size(reg4, &w, &h)) {
        return 0;
    }
    ngage_cam_rm1_header(buf);
    ngage_cam_rm1_counter(buf, frame, true);
    if (!(reg4 & RM12_CAM_JPEG)) {
        ngage_cam_pattern_wh(buf + CAM_HDR_CAMX, w, h, frame, reg4 & 8 ? CAM_FMT_RGB565 : CAM_FMT_YUV);
        return CAM_HDR_CAMX + w * h * 2;
    }
    n = ngage_cam_camx_jpeg_wh(buf + CAM_HDR_CAMX, RM12_CAM_MAX - CAM_HDR_CAMX - 16, w, h, frame, true, jpeg);
    if (!n) {
        *jpeg = 0;
        return 0;
    }
    n += CAM_HDR_CAMX;
    while (n % 16 != RM12_CAM_TAIL) {   /* else the DMA stops short of the ISR's 3 words and the count is wrong */
        buf[n++] = 0xa5;
    }
    return n;
}

/*
 * After the end of a frame: a still that was read gives its JPEG length. The driver reads the registers some time after
 * the end, so later frames, which nobody reads, must not change them: with the length set at a frame's begin the driver
 * compared a still with the next one's length and Camera said "Unable to save image" [V run].
 */
static inline void rm12_cam_frame_done(uint8_t regs[256], const Ra2CamFrame *f, uint32_t jpeg)
{
    if (!jpeg || f->pos + f->tail < f->len) {
        return;
    }
    regs[CAM_REG_CAMX_LEN] = jpeg >> 16;
    regs[CAM_REG_CAMX_LEN + 1] = jpeg >> 8;
    regs[CAM_REG_CAMX_LEN + 2] = jpeg;
    regs[CAM_REG_CAMX_LEN + 4] = 0xc0;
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
        if (f->pos != f->seen && f->pos + f->tail < f->len) {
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

/* the FIFO is reset: the frame being sent is dropped */
static inline void ra2_cam_frame_drop(Ra2CamFrame *f)
{
    f->in_frame = false;
    f->pos = f->len;
}

/* one 32-bit read of the FIFO: the word's offset in the frame, -1 = no data; the last word before the tail ends it */
static inline int32_t ra2_cam_frame_read(Ra2CamFrame *f)
{
    int32_t at = f->pos;

    if (f->pos >= f->len || (!f->in_frame && f->len - f->pos > f->tail)) {
        return -1;
    }
    f->pos += 4;
    if (f->in_frame && !f->timed && f->pos + f->tail >= f->len) {
        ra2_cam_frame_end(f);
    }
    return at;
}

/* the DMA request */
static inline bool ra2_cam_frame_drq(const Ra2CamFrame *f)
{
    return f->in_frame && f->pos + f->tail < f->len;
}

#endif
