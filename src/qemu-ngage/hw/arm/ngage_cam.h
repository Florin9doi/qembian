/*
 * Nokia 7650 (NHL-2NA, EKA1) board: the camera behind camerapdd.pdd, as a test-pattern source.
 * QEMU-free core (the sensor's I2C slave, the UPP's CCP receiver registers, the frame generator); the
 * board glue is in ngage.c (CCP region, frame timer, interrupt 86), ngage_keys.c (the I2C pins on the
 * GPIO port 0x0C150200) and ngage_mmc.c (the DMA engine moving frames from the CCP FIFO).
 * Host unit test: tests/ngage_cam_test.c. Protocol: docs/devices/nokia-7650-nhl2/camera.md.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef NGAGE_CAM_H
#define NGAGE_CAM_H

#include <stdint.h>
#include <stdbool.h>

/* the camera buffer: the variant's hardware chunk at SDRAM physical 0x0A000000, 0x96000 bytes on the 7650 (ecust
   0x5032fcd0), 0x97000 on the 6600 (0x5033a0d8) and the 3650/3660 [V] */
#define CAM_BUF_PHYS      0x0a000000
#define CAM_BUF_SIZE      0xed82c   /* the largest transfer: the 7610's JPEG still (CAM_CAMX_STILL); the 7650 0x96000,
                                       the 6600 and 3650/3660 0x97000 */
#define CAM_CAMX_STILL    0xed82c   /* 7610/6670: mode 5 of camxpdd's tables (0x503e7c64 / 0x503e7ee4, 40-byte
                                       entries: +0x20 expected size, +0x24 DMA size): expected 0 = any length, DMA
                                       0xED82C = the header and up to 0xED800 bytes of JPEG. The other modes are raw
                                       with exact sizes: 160x120, 320x240, 640x480, 128x96, 176x144, 352x288 [V] */
#define CAM_CAMX_W        1152      /* the 7610's still size (1 megapixel) [I] */
#define CAM_CAMX_H        864
#define CAM_HDR_CAMX      44        /* 7610/6670 camxpdd: each frame starts with 44 bytes the driver skips (ISR
                                       0x503e5600: count > 44, picture size = count - 44); content not read [I] */

/* the sensor's I2C bus: two open-drain lines on the GPIO port 0x0C150200 [V camerapdd 0x503d6b98-0x503d6c04] */
#define CAM_GPIO_SCL      0x0080    /* 0x0C15020C (input) / 0x0C150210 (1 = pull low) */
#define CAM_GPIO_SDA      0x0100
#define CAM_I2C_ADDR      0x3c      /* 7650/6600: camerapdd sends 0x78 (write) / 0x79 (read) [V] */
#define CAM_I2C_ADDR_RM51 0x30      /* 3230: 0x60 / 0x61 (campdd 0x5040880c / 0x50408914) [V] */
#define CAM_CMD_PORT      0xfe      /* 3230: the module's command / answer register [V] */
#define CAM_I2C_ADDR_NHL8 0x04      /* 3650/3660: 0x08 / 0x09, 16-bit register numbers (high byte first) [V
                                       camerapdd 0x5040c780 / 0x503e8908] */
#define CAM_NREGS         0x10000   /* 8-bit register numbers on the 7650 (reads 0..0x7F at power-up, 0x503d749c)
                                       and the 6600 (0..0x9F, 0x503e0bf8); 16-bit on the 3650/3660 [V] */
#define CAM_REG_MODE      0xc005    /* 3650/3660: 2 viewfinder (12-bit screen: RGB 4444, CCP control 6), 6 still,
                                       7 viewfinder for a 16-bit screen (3660): RGB565, copied into the bitmap as it
                                       is (3660 Csu.dll 0x50aa0c88, display mode 7) [V; little-endian: V run] */
#define CAM_REG_JPEG      0xc102    /* 3650/3660: 6 = the sensor compresses stills to JPEG, 4 = raw (mode tables
                                       0x5040ee24 / 0x503ea350, states 7-9 vs 4) [V] */

/* CCP receiver, physical 0x0C121000 (registers +0x00..+0x3C) [V camerapdd + its mode table 0x503d8780] */
#define CAM_CCP_BASE      0x0c121000
#define CAM_CCP_SIZE      0x40
#define CAM_CCP_STATUS    0x30      /* R: events, cleared by the read [I: read once per interrupt, never written] */
#define CAM_CCP_MASK      0x34      /* RW: 1 = event masked (0x3FF at set-up, bit 3 cleared to run) [V/I] */
#define CAM_CCP_ENABLE    0x38      /* RW: bit 0 = receiver on (1 at power-up, 0 at power-down) [V] */
#define CAM_CCP_CTRL      0x3c      /* RW: bit 0 pulsed = restart at the next frame; bits 1-2 = 3 for a capture [V] */
#define CAM_ST_FRAME_END  0x0008    /* the ISR's "frame done" bit (0x503d7f7c) [V] */
#define CAM_ST_FRAME_START 0x0010   /* 7610/6670 camxpdd: a frame begins; its ISR (0x503e5600) queues the DFC that arms
                                       the next buffer on it, and takes bits 3 and 4 together as an error [V code] */
#define CAM_ST_ERRORS     0x0740    /* treated as a bad frame by the ISR [V] */
#define CAM_CCP_DATA      0x2c      /* R: the receive FIFO, read by the DMA engine only */
#define CAM_CCP_FIFO      0x1012102c    /* the DMA engine's view of +0x2C (alias 0x1012xxxx = 0x0C12xxxx) [V run] */
#define CAM_IRQ           86        /* IrqCCPStatus: interrupt name index 95 - 9 [V ekern 0x5030a9f4] */

/* other devices on the sensor's I2C bus (the N90's camera module: an 8-bit-register part, a register-less part, an
   EEPROM in 4 pages of 256 bytes) */
#define CAM_AUX_MAX       8
typedef struct NgageCamAux {
    uint8_t addr;                   /* 7-bit */
    uint8_t regw;                   /* register-number bytes after the address: 0 (none: reads and writes from 0) or 1 */
    uint8_t mem[256];
} NgageCamAux;

typedef struct NgageCam {
    /* I2C: what the master pulls low, what the sensor pulls low */
    bool m_scl_low, m_sda_low, s_sda_low;
    bool scl, sda;                  /* the line levels after the last change */
    int state;                      /* CAM_I2C_* in ngage_cam.c */
    uint8_t shift, nbits, tx;
    uint16_t ptr;
    bool rd;                        /* a read transfer */
    uint8_t naddr;                  /* register-pointer bytes still to come in this write */
    uint8_t addr;                   /* the sensor's 7-bit I2C address (CAM_I2C_ADDR*) */
    bool reg16;                     /* 16-bit register numbers (3650/3660) */
    bool cmdport;                   /* 3230: a camera module behind a command port (register 0xFE): 8-byte commands
                                       in, 8-byte answers out (ngage_cam_cmd) */
    uint8_t cmd[8], ncmd, resp[8], nresp;
    bool mod_stream;                /* 3230: the module sends frames (command 06 00 SIZE; 06 01 stops) */
    uint8_t mod_cap;                /* 3230: a capture under way (CAM_CAP_*): busy until its frame has gone out */
    bool camx;                      /* 7610/6670 camxpdd: frames carry a 44-byte header; stills are a JPEG in the
                                       sensor's transport (ngage_cam_camx_jpeg), its length in registers 0xF6-0xF8 */
    uint32_t still_bytes;           /* camx: the JPEG still's whole transfer (header + stream room), 0 = the 7610's
                                       CAM_CAMX_STILL; the 6630: CAM_RM1_STILL */
    uint16_t still_w, still_h;      /* camx: the still's picture size, 0 = CAM_CAMX_W x CAM_CAMX_H */
    bool still_raw;                 /* camx: the still's words in stream order (the 6630's campdd swaps only the
                                       44-byte header, 0x500a0934), not byte-reversed as for camxpdd */
    uint16_t hdr;                   /* camx: the frame header's length, 0 = CAM_HDR_CAMX (44); the N90: CAM_HDR_N90 */
    bool no_hdr;                    /* camx: frames carry no header (the N70) */
    bool meta_last;                 /* the N90: the header's bytes come after the picture or the JPEG (cam_n90_fill) */
    bool rot90;                     /* the sensor lies on its side (6260): frames carry the picture turned 90 degrees
                                       clockwise (set by the board after init; ngage_cam_fill) */
    uint8_t regs[CAM_NREGS];
    NgageCamAux aux[CAM_AUX_MAX];   /* ngage_cam_add_aux */
    unsigned naux;
    int cur;                        /* the device of this transfer: -1 = the sensor, else an aux index */
    /* soc: a system-on-chip sensor with 16-bit register values (the N70's, MT9D111-like): pages selected by 0xF0,
       MCU variables through 0xC6 (address) / 0xC8 (data); ngage_cam_n70_setup */
    bool soc;
    bool soc_lo;                    /* the next byte is a value's low byte */
    uint8_t soc_hi;
    uint16_t soc_reg[4][256];
    uint8_t soc_var[32][256];       /* MCU variables: driver id x offset, 16-bit ones big-endian */
    uint32_t soc_pending;           /* a still's length + 1, published at its frame's end; 0 = none */
    bool soc_unread;                /* the published length has not been read yet */
    /* CCP receiver */
    uint32_t ccp[CAM_CCP_SIZE / 4];
    uint16_t status;
    uint32_t frames;                /* frames generated (moves the pattern's marker) */
    void (*log)(void *opaque, const char *msg);
    void *opaque;
} NgageCam;

/* addr / reg16: the sensor's I2C address and register width (set again after init by the board) */
void ngage_cam_init(NgageCam *c);
/*
 * 3230: a module command (campdd 0x50408670) [V code + run]:
 *   06 01 03     stop sending frames
 *   06 00 SIZE   viewfinder / video frames, raw YUV without a header: 2 = 128x96, 3 = 160x120, 4 = 176x144,
 *                5 = 320x240, 6 = 352x288, 7 = 640x480 (the mode table 0x5040f7b0 gives the byte counts)
 *   07 07 10 QQ  one JPEG still (QQ = quality); 07 00 07 one raw 640x480 frame
 * After a 07 command the answer reads busy (byte 0 bit 7) until the frame has gone out; the driver polls it
 * (0x5040af2c) and then takes what the DMA moved. The still's first bytes must be FF D8 FF E0; the driver drops the
 * first 18 bytes (the JFIF header) and undoes the 7610's transport (word swap 0x50409cec, A5 escapes 0x50409d7c).
 * The other commands (04 identify, 0A, 10, 11, 13, 14, 17, 18, 1B, 1D: settings) are answered "done" with zeros.
 * resp[0] = cmd[0] already, the rest 0.
 */
enum { CAM_CAP_NONE, CAM_CAP_RAW, CAM_CAP_JPEG };
#define CAM_RM51_W        1280      /* the 3230's still: 1.23 megapixels [I] */
#define CAM_RM51_H        960
void ngage_cam_cmd(NgageCam *c, const uint8_t *cmd, unsigned n, uint8_t resp[8]);
void ngage_cam_set_sensor(NgageCam *c, uint8_t addr, bool reg16);
/* another device on the bus (7-bit addr, regw register bytes 0/1); returns its memory or NULL (full) */
uint8_t *ngage_cam_add_aux(NgageCam *c, uint8_t addr, uint8_t regw);
/* GPIO port: the value written to 0x0C150210 (bits 7/8 = pull SCL/SDA low) */
void ngage_cam_gpio_drive(NgageCam *c, uint16_t drive);
/* GPIO port: the bus lines as 0x0C15020C shows them (bits 7/8; 1 = high) */
uint16_t ngage_cam_gpio_lines(const NgageCam *c);
uint32_t ngage_cam_ccp_read(NgageCam *c, unsigned off);
void ngage_cam_ccp_write(NgageCam *c, unsigned off, uint32_t val);
/* frames arrive: the receiver is on (and the 3230's module was told to send) */
bool ngage_cam_streaming(const NgageCam *c);
/* the CCP interrupt line (an unmasked event waits) */
bool ngage_cam_irq(const NgageCam *c);
/* the start of a frame: raise the frame-start event, only when unmasked (the 7650's family masks it and its
   ISR would see it at the next frame end) */
void ngage_cam_frame_start(NgageCam *c);
/* the end of a frame: raise the frame-end event */
void ngage_cam_frame_end(NgageCam *c);
/* the current mode sends 0x0RGB 4444 words (the viewfinder: CCP control bits 1-2 set), else YUV 4:2:2 */
bool ngage_cam_rgb444(const NgageCam *c);
/* a frame of the test pattern as the camera sends it: rgb444 = one little-endian 0x0RGB word per pixel, else
   YUV 4:2:2 (bytes Y1 Cr Y0 Cb per pixel pair); sized from the transfer: 160x120 viewfinder, 176x144 or 640x480
   capture, else 160 wide; frame moves the marker */
void ngage_cam_pattern(uint8_t *dst, uint32_t bytes, uint32_t frame, bool rgb444);
/* the pixel formats: RGB words little-endian; YUV = Y1 Cr Y0 Cb, YUV8 = Cr Y1 Cb Y0 (the 3650/3660's) */
enum { CAM_FMT_RGB444, CAM_FMT_RGB565, CAM_FMT_YUV, CAM_FMT_YUV8 };
/* the pattern with its size and format given (w * h * 2 bytes) */
void ngage_cam_pattern_wh(uint8_t *dst, unsigned w, unsigned h, uint32_t frame, int fmt);
/*
 * A frame as the current mode sends it, into a DMA transfer of `bytes`:
 *   - RGB444 (CCP control bits 1-2 set), else RGB565 (16-bit sensor with CAM_REG_MODE = 7), else JPEG (16-bit sensor
 *     with CAM_REG_JPEG = 6), else YUV 4:2:2 (the
 *     7650/6600's Y1 Cr Y0 Cb, the 3650/3660's Cr Y1 Cb Y0: 16-bit sensor);
 *   - layout from the size: w x h x 2 (7650, 6600), or w x (h + 2) x 2 = a header line, the picture and a spare line
 *     (3650/3660: 160x122, 640x482; the driver hands out the buffer + one line [V 0x5040db2c +0x140]), or a 44-byte
 *     header then w x h x 2 (7610/6670: CAM_HDR_CAMX);
 *   - JPEG: two bytes of the file per 32-bit word, at byte offsets 3 and 2 (the driver compacts them, 0x5040e87c) [V].
 */
uint32_t ngage_cam_fill(NgageCam *c, uint8_t *dst, uint32_t bytes);     /* returns the bytes sent (<= bytes) */
/*
 * 7610/6670 still (camxpdd, the CAM_CAMX_STILL transfer): a CAM_CAMX_W x CAM_CAMX_H JPEG in the sensor's transport, as camxpdd 0x503e6258 /
 * 0x503e6290 undo it [V]: an 0xA5 after every 0x00 that follows two bytes (a, b) with b = 2^n - 1 and a | b = 0xFF
 * (the driver drops it; unescaped, 00 there ends the picture), padded with 0xA5 to whole words (at most 3), each
 * 32-bit word byte-reversed. Writes the stream at dst (cap bytes), returns its length (0 = no room) and the JPEG's
 * length in *jpeg_len.
 */
uint32_t ngage_cam_camx_jpeg(uint8_t *dst, uint32_t cap, uint32_t frame, uint32_t *jpeg_len);
/* the same with the picture size given */
uint32_t ngage_cam_camx_jpeg_wh(uint8_t *dst, uint32_t cap, unsigned w, unsigned h, uint32_t frame, bool swap,
                                uint32_t *jpeg_len);

/*
 * Nokia 6630 (campdd.pdd, the OMAP1610 board's nokia6630_cam.c): the 7610's frame layout (44-byte header, then the
 * picture or a JPEG still) through the system DMA in 16-byte frames; the ISR reads what is left (< 16 bytes) from the
 * FIFO itself. docs/devices/nokia-7650-nhl2/camera.md "Nokia 6630".
 */
#define CAM_RM1_STILL     0xc802c   /* the still's transfer, header + 0xC8000: DMA CFN 0xC802 x 16 = 0xC8020 [V run] */
#define CAM_RM1_W         1280      /* the 6630's still: 1.3 megapixels [I] */
#define CAM_RM1_H         960
#define CAM_HDR_N90       296       /* N90 campdd: frames END with 0x128 metadata bytes: the ISR (0x500c7324) hands out
                                       count - 0x128 and reads them at buffer + count - 0x128 (0x500c79d8) [V] */
#define CAM_REG_N90_LEN   0x280     /* N90: 0x280-0x282 the still's JPEG length (high byte first), 0x283 status: bits
                                       7, 6 and 5 set = good (campdd 0x500c84f0) [V] */
#define CAM_N90_STILL     0xe1128   /* the N90's JPEG still modes: expected size 0 (any), DMA 0xE1128 (mode table
                                       0x500d0a88, 0x2C-byte entries: +0x24 expected, +0x28 DMA) [V] */
#define CAM_N90_PREVIEW   (160 * 120 * 2)   /* in every still, cam_n90_jpeg */
#define CAM_N90_RAW_MAX   (800 * 600 * 2)   /* the largest raw mode */
#define CAM_N90_W         1600      /* 2 megapixels [I: the phone's still size] */
#define CAM_N90_H         1200
#define CAM_I2C_ADDR_N70  0x5d      /* N70 campdd: 0xBA / 0xBB, else 0x90 (0x500b9160) [V] */
#define CAM_N70_STILL     0xfa000   /* the N70's JPEG still modes: expected 0, DMA 0xFA000 (mode table 0x500c1460) [V] */
#define CAM_N70_W         1600      /* 2 megapixels [I] */
#define CAM_N70_H         1200
#define CAM_RM1_DMA_FRAME 16        /* the driver's DMA frame: 4 words (CEN 4, frame-synchronised) [V run] */
/* after ngage_cam_init: the 7610 layout, the 6630's still (JPEG in stream order), the gain registers' power-on values */
void ngage_cam_rm1_setup(NgageCam *c);
/* Nokia N90 (RM-42): the 6630's receiver and frames, a sensor with 16-bit register numbers and the module's other
   I2C parts (docs/devices/nokia-7650-nhl2/camera.md "Nokia N90") */
void ngage_cam_n90_setup(NgageCam *c);
/* Nokia N70 (RM-84): the 6630's receiver, raw frames (no header), a soc sensor at 0xBA */
void ngage_cam_n70_setup(NgageCam *c);
uint16_t ngage_cam_soc_read(NgageCam *c, uint8_t reg);
void ngage_cam_soc_write(NgageCam *c, uint8_t reg, uint16_t v);
/* the frame the sensor sends for a DMA transfer of dma bytes (whole DMA frames): header + picture, or the still */
uint32_t ngage_cam_rm1_frame_len(const NgageCam *c, uint32_t dma);
/*
 * The 44-byte header: the sensor's embedded data, 7-bit fields with bit 7 set [V: campdd's own values 0x500a09c4
 * (B2 87 80 at +4..+6), its 21-bit field reader 0x500a0a98]. CamServerCore builds the picture's EXIF from it
 * (0x501fbce0): +0 bit 0 a mode flag, +4..+6 the exposure (ShutterSpeedValue: a logarithm), +8/+9 a 10-bit gain, +10.
 * Zeros panicked CamServerCore right after a still (USER-EXEC 3 from EUSER's TRealX) [V run]. campdd byte-reverses the
 * header's words only when CCP +0x60 reads 1 at that moment (0x500a0934): for the viewfinder, not for the still
 * [V run], so every word is a byte palindrome. Values [I].
 */
void ngage_cam_rm1_header(uint8_t *h);
/*
 * The header's first word: +1..+3 the sensor's frame counter, 7 bits each, low first [V campdd 0x500a0a98]; swapped = as
 * the FIFO gives it when the driver will byte-reverse it (viewfinder and video, not the still). CamServerCore hands the
 * difference from the first frame out as TFrameBuffer's frame index (0x501fc83c) and the video recorder computes each
 * frame's time from it, index / 15 s (CAMCMEDIARECORDER 0xfda065b8) [V]: with a constant counter every frame was "at
 * 0.00 s" and dropped, and the recording stayed at 00:00.
 */
void ngage_cam_rm1_counter(uint8_t *h, uint32_t frame, bool swapped);
/* a whole frame for a DMA transfer of dma bytes (dst has room for ngage_cam_rm1_frame_len); returns its length */
uint32_t ngage_cam_rm1_fill(NgageCam *c, uint8_t *dst, uint32_t dma);
/*
 * The DMA request line with `left` bytes still in the FIFO: QEMU's omap_dma decides at the set-up of each DMA frame
 * whether the next one runs (it stays active while the request is high), so the line means "another whole frame
 * follows the one being read". Held while one frame was left, it ran one frame past the data and the driver counted
 * 12-16 bytes too many (its JPEG length check failed) [V run].
 */
bool ngage_cam_rm1_drq(uint32_t left);
#define CAM_REG_CAMX_LEN  0xf6      /* 7610/6670: 0xF6-0xF8 the still's JPEG length (high byte first), 0xFA status:
                                       bits 7 and 6 set = good (camxpdd 0x503e5e6c) [V] */
/* a baseline JPEG (YCbCr 4:2:2, quality 75, the standard Huffman tables) of the test pattern; its length, 0 = no room */
uint32_t ngage_cam_jpeg(uint8_t *out, uint32_t cap, unsigned w, unsigned h, uint32_t frame);
/* the converter camera's Csu.dll applies (0x50a606cc) [V]: YUV pair -> two RGB pixels (for tests) */
void ngage_cam_yuv_to_rgb(const uint8_t q[4], uint8_t rgb0[3], uint8_t rgb1[3]);
/* the 3650/3660 Csu.dll converter (0x50abfee0) [V]: bytes Cr Y1 Cb Y0 -> two RGB pixels (for tests) */
void ngage_cam_yuv8_to_rgb(const uint8_t q[4], uint8_t rgb0[3], uint8_t rgb1[3]);

#endif
