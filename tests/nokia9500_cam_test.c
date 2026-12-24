/*
 * Host unit test of the Nokia 9500 / 7710 camera interface's frame logic (src/qemu-ngage/hw/arm/nokia9500_camif.h).
 *   cc -std=gnu11 -Wall -o build/nokia9500_cam_test tests/nokia9500_cam_test.c \
 *      src/qemu-ngage/hw/arm/ngage_cam.c -lm && build/nokia9500_cam_test
 */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include "../src/qemu-ngage/hw/arm/nokia9500_camif.h"

#define VGA (640 * 480 * 2)

static void read_words(Ra2CamFrame *f, unsigned n)
{
    while (n--) {
        assert(ra2_cam_frame_read(f) >= 0);
    }
}

/* the frame bytes of CamPdd's format table (0x50112DB0) */
static void test_sizes(void)
{
    static const struct { uint8_t code; uint32_t bytes; } T[] = {
        { 0, 0x96000 }, { 1, 0x25800 }, { 3, 0x9600 }, { 6, 0xc600 }, { 7, 0x31800 }, { 8, 0x6000 }, { 15, 0x96000 },
        { 2, 0x25800 }, { 4, 0x9600 }, { 9, 0x6000 },       /* the digital zoom's */
    };
    unsigned w, h;

    for (unsigned i = 0; i < sizeof(T) / sizeof(T[0]); i++) {
        assert(ra2_cam_size(T[i].code << 2 | 3, &w, &h));   /* bits 0-1 are not the size */
        assert(w * h * 2 == T[i].bytes);
    }
    assert(!ra2_cam_size(5 << 2, &w, &h));
}

/* bug: blank viewfinder. A frame ended only with a DMA armed, but the driver arms the DMA when a frame ends */
static void test_frame_ends_without_a_dma(void)
{
    Ra2CamFrame f = { 0 };

    assert(ra2_cam_frame_tick(&f, 0x6000));
    assert(f.events == RA2_CAMIF_V_UP && ra2_cam_frame_drq(&f));
    assert(!ra2_cam_frame_tick(&f, 0x6000));
    assert((f.events & RA2_CAMIF_V_DOWN) && f.frames == 1 && !ra2_cam_frame_drq(&f));
    assert(ra2_cam_frame_tick(&f, 0x6000));
}

/* bug: "Saving to Images" for ever. A frame time passed while the DMA was still reading a 640x480 frame, the model cut
   the frame, and the driver took the short count for an error and asked again */
static void test_vga_frame_is_not_cut_while_it_is_read(void)
{
    Ra2CamFrame f = { 0 };

    ra2_cam_frame_tick(&f, VGA);
    for (int i = 0; i < 4; i++) {
        read_words(&f, VGA / 4 / 5);
        assert(!ra2_cam_frame_tick(&f, VGA));
        assert(f.in_frame && f.frames == 0 && !(f.events & RA2_CAMIF_V_DOWN));
    }
    read_words(&f, VGA / 4 / 5);
    assert(f.pos == VGA && f.frames == 1 && (f.events & RA2_CAMIF_V_DOWN));
    assert(!ra2_cam_frame_drq(&f) && ra2_cam_frame_read(&f) == -1);     /* the DMA is longer than the frame */
}

/* a reader that gave up half-way does not hold the sensor */
static void test_abandoned_frame_ends(void)
{
    Ra2CamFrame f = { 0 };

    ra2_cam_frame_tick(&f, VGA);
    read_words(&f, 100);
    ra2_cam_frame_tick(&f, VGA);
    assert(f.in_frame);
    ra2_cam_frame_tick(&f, VGA);
    assert(!f.in_frame && f.frames == 1);
    ra2_cam_frame_tick(&f, 0x6000);
    assert(f.pos == 0 && f.seen == 0 && f.len == 0x6000);
}

/* bug: the second opening of the camera hung. The sensor kept its registers over its reset, so the driver found
   nothing to write */
static void test_sensor_reset_forgets_the_registers(void)
{
    uint8_t regs[256];

    memset(regs, 0x5a, sizeof(regs));
    ra2_cam_sensor_reset(regs);
    for (int i = 0; i < 256; i++) {
        assert(regs[i] == (i == 1 ? 0x02 : 0));
    }
}

/* ---- Nokia 7710 ---- */

static uint8_t buf[RM12_CAM_MAX];

/* the lengths of campdd's format table (0x502E1184) by the register 4 value it sets with each */
static void test_7710_sizes(void)
{
    static const struct { uint8_t reg4; uint32_t bytes; } T[] = {
        { 0x03, 0x962c }, { 0x0b, 0x962c }, { 0x02, 0x2582c }, { 0x01, 0x9602c }, { 0x04, 0x602c }, { 0x06, 0xc62c },
        { 0x05, 0x3182c },
    };
    uint8_t regs[256] = { 0 };
    uint32_t jpeg;

    for (unsigned i = 0; i < sizeof(T) / sizeof(T[0]); i++) {
        regs[4] = T[i].reg4;
        assert(rm12_cam_frame(regs, buf, i, &jpeg) == T[i].bytes);
    }
    unsigned w, h;
    /* the still sizes: a 1152x864 picture where CamServerCore asked for 1280x960 */
    assert(rm12_cam_size(0x40, &w, &h) && w == 1280 && h == 960);
    assert(rm12_cam_size(0x60, &w, &h) && w == 1152 && h == 864);
    regs[4] = 7;
    assert(!rm12_cam_frame(regs, buf, 0, &jpeg) && !jpeg);
    regs[4] = 0;                        /* the full size without JPEG does not fit the buffer */
    assert(!rm12_cam_frame(regs, buf, 0, &jpeg) && !jpeg);
}

/* the driver's word swap (0x502DC920) and frame counter (0x502DC694) */
static void swap_words(uint8_t *p, uint32_t n)
{
    for (uint32_t i = 0; i + 4 <= n; i += 4) {
        uint8_t a = p[i], b = p[i + 1];

        p[i] = p[i + 3], p[i + 1] = p[i + 2], p[i + 2] = b, p[i + 3] = a;
    }
}

static void test_7710_header_counts_frames(void)
{
    uint8_t regs[256] = { [4] = 3 };
    uint32_t jpeg;

    for (uint32_t f = 126; f < 130; f++) {
        rm12_cam_frame(regs, buf, f, &jpeg);
        swap_words(buf, 44);
        assert(((buf[3] & 0x7f) << 14 | (buf[2] & 0x7f) << 7 | (buf[1] & 0x7f)) == f);
    }
}

/*
 * What the driver does with a frame: the DMA takes whole 16-byte frames while the request is there, the frame ends, the
 * ISR reads 3 more words and compares the count. A model that ended the frame on its last word gave the DMA's 16-byte
 * frames 12 bytes and the ISR none.
 */
static void test_7710_isr_reads_the_last_3_words(void)
{
    static const uint8_t REG4[] = { 0x03, 0x02, 0x01, 0x60, 0x40 };

    for (unsigned i = 0; i < sizeof(REG4); i++) {
        uint8_t regs[256] = { [4] = REG4[i] };
        Ra2CamFrame f = { .tail = RM12_CAM_TAIL, .timed = true };
        uint32_t jpeg, len = rm12_cam_frame(regs, buf, 0, &jpeg), n = 0;

        assert(len && len % 16 == 12 && len <= RM12_CAM_MAX);
        assert(ra2_cam_frame_tick(&f, len));
        while (ra2_cam_frame_drq(&f)) {
            read_words(&f, 4);
            n += 16;
        }
        assert(n + 12 == len);
        /* bug: kernel fault PLAT 107. The end came as soon as the DMA had the picture, while the driver discarded events
           after the begin: the DMA stayed on */
        assert(f.in_frame && !(f.events & RA2_CAMIF_V_DOWN));
        assert(!ra2_cam_frame_tick(&f, len));       /* the frame's time is over */
        assert((f.events & RA2_CAMIF_V_DOWN) && f.frames == 1 && !f.in_frame);
        for (int j = 0; j < 3; j++) {
            assert(ra2_cam_frame_read(&f) == (int32_t)(n + 4 * j));
        }
        assert(ra2_cam_frame_read(&f) == -1 && f.frames == 1);
    }
}

/* a FIFO reset or a given-up frame leaves no words behind */
static void test_7710_dropped_frame_has_no_tail(void)
{
    Ra2CamFrame f = { .tail = RM12_CAM_TAIL, .timed = true };

    ra2_cam_frame_tick(&f, 0x962c);
    read_words(&f, 0x9620 / 4);
    ra2_cam_frame_drop(&f);
    assert(ra2_cam_frame_read(&f) == -1);
    ra2_cam_frame_tick(&f, 0x962c);
    ra2_cam_frame_tick(&f, 0x962c);     /* nobody reads: it ends */
    assert(!f.in_frame && ra2_cam_frame_read(&f) == -1);
}

/* the driver's decoder (0x502DC9B0): the JPEG comes back whole, with the length the sensor's registers give */
static void test_7710_still_decodes(void)
{
    static uint8_t out[RM12_CAM_MAX];
    uint8_t regs[256] = { [4] = 0x60 }, a = 0, b = 0;
    uint32_t len, n = rm12_cam_frame(regs, buf, 0, &len), o = 0;

    swap_words(buf, n);
    for (uint32_t i = 44; i < n && o < len; i++) {
        uint8_t c = buf[i];

        out[o++] = c;
        if (c == 0 && b && !((a | b | b << 8) & ((a | b | b << 8) + 1))) {
            assert(buf[++i] == 0xa5);       /* 00 here would end the picture early */
            a = 0, b = 0xa5;
        } else {
            a = b, b = c;
        }
    }
    assert(o == len && len > 1000);
    assert(out[0] == 0xff && out[1] == 0xd8 && out[len - 2] == 0xff && out[len - 1] == 0xd9);
}

/* bug: "Unable to save image" with High quality. The driver reads the still's length a while after its end; the frames
   that followed had already put theirs there */
static void test_7710_still_length_survives_later_frames(void)
{
    uint8_t regs[256] = { [4] = 0x40 };
    Ra2CamFrame f = { .tail = RM12_CAM_TAIL, .timed = true };
    uint32_t jpeg, len = rm12_cam_frame(regs, buf, 0, &jpeg);

    ra2_cam_frame_tick(&f, len);
    assert(!regs[0xfa]);                /* nothing while the frame is under way */
    read_words(&f, (len - RM12_CAM_TAIL) / 4);
    ra2_cam_frame_tick(&f, len);
    rm12_cam_frame_done(regs, &f, jpeg);
    assert((regs[0xf6] << 16 | regs[0xf7] << 8 | regs[0xf8]) == (int)jpeg && (regs[0xfa] & 0xc0) == 0xc0);
    ra2_cam_frame_tick(&f, len);        /* the next one: nobody reads it */
    ra2_cam_frame_tick(&f, len);
    assert(!f.in_frame);
    rm12_cam_frame_done(regs, &f, 0x123456);
    assert((regs[0xf6] << 16 | regs[0xf7] << 8 | regs[0xf8]) == (int)jpeg);
}

int main(void)
{
    test_7710_sizes();
    test_7710_header_counts_frames();
    test_7710_isr_reads_the_last_3_words();
    test_7710_dropped_frame_has_no_tail();
    test_7710_still_decodes();
    test_7710_still_length_survives_later_frames();
    test_sizes();
    test_frame_ends_without_a_dma();
    test_vga_frame_is_not_cut_while_it_is_read();
    test_abandoned_frame_ends();
    test_sensor_reset_forgets_the_registers();
    puts("nokia9500_cam_test: ok");
    return 0;
}
