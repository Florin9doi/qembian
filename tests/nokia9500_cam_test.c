/*
 * Host unit test of the Nokia 9500 camera interface's frame logic (src/qemu-ngage/hw/arm/nokia9500_camif.h).
 *   cc -std=gnu11 -Wall -o build/nokia9500_cam_test tests/nokia9500_cam_test.c && build/nokia9500_cam_test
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

int main(void)
{
    test_sizes();
    test_frame_ends_without_a_dma();
    test_vga_frame_is_not_cut_while_it_is_read();
    test_abandoned_frame_ends();
    test_sensor_reset_forgets_the_registers();
    puts("nokia9500_cam_test: ok");
    return 0;
}
