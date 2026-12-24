/*
 * Host tests of the Nokia N91's hard disk (src/qemu-ngage/hw/arm/nokia6630_hdd.h) and accelerometer (nokia6630_accel.h).
 *   cc -O2 -Wall -o build/nokian91_hdd_test tests/nokian91_hdd_test.c && build/nokian91_hdd_test
 *
 * Regression rm43_accel_missing: with a disk but no accelerometer the disk's driver asked eGMeter.dll for ever and the
 * phone stopped at the NOKIA logo.
 */
#include <assert.h>
#include <stdio.h>
#include "../src/qemu-ngage/hw/arm/nokia6630_hdd.h"
#include "../src/qemu-ngage/hw/arm/nokia6630_accel.h"

#define N 1000
static uint8_t disk[N][HDD_SECTOR];
static bool broken;

static bool rd(void *o, uint32_t lba, uint8_t *b) { memcpy(b, disk[lba], HDD_SECTOR); return !broken; }
static bool wr(void *o, uint32_t lba, const uint8_t *b) { memcpy(disk[lba], b, HDD_SECTOR); return !broken; }

static uint32_t cmd(Hdd *h, int c, uint32_t arg)
{
    uint32_t r = 0;
    assert(hdd_bus_command(h, c, arg, &r));
    return r;
}
static void out(Hdd *h, int fn, int reg, uint8_t v) { cmd(h, 52, 1u << 31 | (uint32_t)fn << 28 | reg << 9 | v); }
static uint8_t in(Hdd *h, int fn, int reg) { return cmd(h, 52, (uint32_t)fn << 28 | reg << 9); }

static void ata(Hdd *h, uint8_t c, uint32_t lba, uint8_t count)
{
    out(h, 1, 2, count);
    out(h, 1, 3, lba);
    out(h, 1, 4, lba >> 8);
    out(h, 1, 5, lba >> 16);
    out(h, 1, 6, 0xe0 | lba >> 24);
    out(h, 1, 7, c);
}

static uint8_t areg(Accel *a, uint8_t r)
{
    a->have_addr = false;
    accel_write(a, r);
    return accel_read(a);
}
static void awrite(Accel *a, uint8_t r, uint8_t v)
{
    a->have_addr = false;
    accel_write(a, r);
    accel_write(a, v);
}
static int axis(Accel *a, int n) { int lo = areg(a, 0x28 + 2 * n); return (int16_t)(lo | areg(a, 0x29 + 2 * n) << 8); }

int main(void)
{
    Hdd h = { .sectors = N, .read = rd, .write = wr };
    uint8_t id[512];
    uint32_t r;

    hdd_reset(&h);
    assert(!hdd_bus_command(&h, 8, 0, &r) && !hdd_bus_command(&h, 55, 0, &r));    /* not a memory card */
    out(&h, 0, 2, 2);
    assert(in(&h, 0, 3) == 2);

    ata(&h, 0xec, 0, 1);
    assert(in(&h, 0, 5) == 2 && (in(&h, 1, 7) & ATA_DRQ) && in(&h, 0, 5) == 0);
    for (int i = 0; i < 512; i++) {
        id[i] = hdd_data_read(&h);
    }
    assert((id[120] | id[121] << 8 | id[122] << 16 | id[123] << 24) == N);
    assert(!(id[235] & 2));             /* word 117: 512-byte sectors */
    assert(!(in(&h, 1, 7) & ATA_DRQ));

    /* three sectors out and back, over a sector number above 255 */
    ata(&h, 0x30, 300, 3);
    for (int i = 0; i < 3 * 512; i++) {
        hdd_data_write(&h, i * 7 + i / 512);
    }
    assert(in(&h, 1, 7) == (ATA_DRDY | ATA_DSC));
    ata(&h, 0x20, 300, 3);
    for (int i = 0; i < 3 * 512; i++) {
        assert(hdd_data_read(&h) == (uint8_t)(i * 7 + i / 512));
    }
    assert(hdd_data_read(&h) == 0xff);  /* past the end of the transfer */

    /* the last sector is there, the one after it is not; count 0 = 256 */
    ata(&h, 0x20, N - 1, 1);
    assert(!(in(&h, 1, 7) & ATA_ERR));
    ata(&h, 0x20, N, 1);
    assert((in(&h, 1, 7) & ATA_ERR) && in(&h, 1, 1) == 0x10);
    ata(&h, 0x20, N - 1, 2);
    assert(in(&h, 1, 7) & ATA_ERR);
    ata(&h, 0x20, N - 256, 0);
    assert(!(in(&h, 1, 7) & ATA_ERR) && h.left == 256);

    broken = true;
    ata(&h, 0x20, 1, 1);
    assert((in(&h, 1, 7) & ATA_ERR) && in(&h, 1, 1) == 0x40);
    broken = false;

    out(&h, 1, 1, 0x21);
    ata(&h, 0xc2, 0, 0);
    assert(in(&h, 1, 2) == HDD_TEMPERATURE);
    ata(&h, 0x99, 0, 1);
    assert(in(&h, 1, 1) == 0x04);       /* unknown: aborted */

    /* ---- accelerometer: eGMeter's self-test ---- */
    Accel a;
    int still[3], test[3];

    accel_reset(&a);
    assert(areg(&a, 0x0f) == 0x3a && !accel_sampling(&a) && !accel_pin(&a));
    awrite(&a, 0x20, 0x57);
    awrite(&a, 0x21, 0x44);
    assert(accel_sampling(&a) && accel_period_us(&a) == 6250);
    a.ready = true;
    assert(accel_pin(&a));
    for (int i = 0; i < 3; i++) {
        still[i] = axis(&a, i);
    }
    assert(!a.ready && !accel_pin(&a)); /* read: the pin falls */
    awrite(&a, 0x20, 0x5f);
    for (int i = 0; i < 3; i++) {
        test[i] = axis(&a, i) - still[i];
        assert(test[i] >= (i == 2 ? 0x50 : 0xb4) && test[i] <= (i == 2 ? 0x15e : 0x1c2));
    }
    /* watching for a fall: the pin stays low, whatever is sampled */
    awrite(&a, 0x21, 0x48);
    a.ready = true;
    assert(!accel_pin(&a));
    /* bit 7 counts up */
    a.have_addr = false;
    accel_write(&a, 0x80 | 0x2c);
    assert(accel_read(&a) == (1024 + 0xc0) % 256 && accel_read(&a) == (1024 + 0xc0) / 256);
    puts("nokian91_hdd_test: ok");
    return 0;
}
