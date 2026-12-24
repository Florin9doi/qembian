/*
 * The OMAP1710's secure ROM for the Nokia E61i's SecLdd.LDD (H-rm227-secrom), answered here instead of by TI's ROM and
 * Nokia's signed programs, which we do not have.
 *
 * SecLdd calls PA 0x3C00 with the MMU off (docs/research/rm1-secenv.md, the same contract) [V]: r4 = PA of a 16-byte
 * service id (AB0FBD96 AF2AC271 D26264AF 0000nn00), r5 = PA of a word that holds the PA of the argument block (word 0 =
 * 1F); the result goes back in r0, 1 = OK. The stub code there passes r4 and r5 to a register page and returns.
 *   13  start the secure environment               OK
 *   0A  random numbers {PA buffer, length}
 *   07  20 bytes, 0F  16 bytes of chip identity {PA buffer}: ours, fixed [I]
 *   12  run a protected program {PA program, 0, PA input, PA output, flag}. The only one in our program table
 *       (nokia9500.c, PASUBTOC) is PA_CRYPT. Input {-, command at +2 (0A, 0B, 0C), SID, VID, PA data, length, room},
 *       output {1 = OK, PA buffer, length} [V SecLdd 0xF810DA9C, 0xF810F44C..F5C8].
 * PA_CRYPT with the phone's own key: 0C gives length + 32 bytes that depend on the phone, the caller and the data (the DRM
 * rights database's key, DrmBb5KeyStorage 0xF8678110 [V]); 0A / 0B taken as seal / unseal, 32 bytes longer / shorter
 * [inferred]. The key is made up, so nothing sealed by a real phone opens here. Everything else: not done (0).
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/guest-random.h"
#include "qapi/error.h"
#include "system/physmem.h"
#include "system/address-spaces.h"
#include "nokia6630_soc.h"

#define SECROM_REGS  0x5000             /* a page of CS0 nothing else uses */
#define PA_MAX       0x10000

static struct { uint32_t service, args; } sec;

static uint32_t rd32(hwaddr a)
{
    return address_space_ldl_le(&address_space_memory, a, MEMTXATTRS_UNSPECIFIED, NULL);
}

static void wr32(hwaddr a, uint32_t v)
{
    address_space_stl_le(&address_space_memory, a, v, MEMTXATTRS_UNSPECIFIED, NULL);
}

/* n bytes from SHA-256(our key, tag, caller, counter, data) */
static void sec_stream(uint8_t *out, uint32_t n, uint8_t tag, uint32_t sid, const uint8_t *data, uint32_t len)
{
    for (uint32_t i = 0; i < n; i += 32) {
        g_autoptr(GChecksum) c = g_checksum_new(G_CHECKSUM_SHA256);
        uint32_t head[3] = { cpu_to_le32(tag), cpu_to_le32(sid), cpu_to_le32(i) };
        uint8_t d[32];
        gsize dl = sizeof(d);

        g_checksum_update(c, (const guchar *)"qembian RM-227 device key", 25);
        g_checksum_update(c, (const guchar *)head, sizeof(head));
        g_checksum_update(c, data, len);
        g_checksum_get_digest(c, d, &dl);
        memcpy(out + i, d, MIN(32, n - i));
    }
}

static uint32_t pa_crypt(uint32_t in, uint32_t out)
{
    uint8_t cmd = 0;
    uint32_t sid = rd32(in + 4), src = rd32(in + 12), len = rd32(in + 16), room = rd32(in + 20), dst = rd32(out + 4), n;
    g_autofree uint8_t *a = NULL, *b = NULL;

    physical_memory_read(in + 2, &cmd, 1);
    if (len > PA_MAX || room > PA_MAX || (cmd == 0x0b && len < 32)) {
        return 0;
    }
    n = cmd == 0x0b ? len - 32 : len + 32;
    if (cmd < 0x0a || cmd > 0x0c || n > room) {
        return 0;
    }
    a = g_malloc0(len + 1);
    b = g_malloc0(n + 1);
    physical_memory_read(src, a, len);
    if (cmd == 0x0c) {
        sec_stream(b, n, 0x0c, sid, a, len);
    } else {
        uint32_t body = MIN(len, n);
        uint8_t tag[32];

        sec_stream(b, body, 0x0a, sid, NULL, 0);
        for (uint32_t i = 0; i < body; i++) {
            b[i] ^= a[i];
        }
        sec_stream(tag, 32, 0x0b, sid, cmd == 0x0a ? a : b, body);
        if (cmd == 0x0a) {
            memcpy(b + body, tag, 32);
        } else if (memcmp(tag, a + body, 32)) {
            return 0;
        }
    }
    physical_memory_write(dst, b, n);
    wr32(out + 8, n);
    wr32(out, 1);
    return 1;
}

static uint32_t sec_call(void)
{
    uint32_t id = rd32(sec.service + 12) >> 16, a = rd32(sec.args), n = 0, r = 0;
    uint8_t buf[256];

    switch (id) {
    case 0x13:
        r = 1;
        break;
    case 0x0a:
        for (n = rd32(a + 8); n && n <= PA_MAX; n -= MIN(n, sizeof(buf))) {
            uint32_t k = MIN(n, sizeof(buf));

            qemu_guest_getrandom_nofail(buf, k);
            physical_memory_write(rd32(a + 4) + n - k, buf, k);
        }
        r = !n;
        break;
    case 0x07:
    case 0x0f:
        n = id == 0x07 ? 20 : 16;
        sec_stream(buf, n, id, 0, NULL, 0);
        physical_memory_write(rd32(a + 4), buf, n);
        r = 1;
        break;
    case 0x12:
        r = pa_crypt(rd32(a + 12), rd32(a + 16));
        break;
    }
    qemu_log_mask(LOG_UNIMP, "nokiae61i-secrom: service %02x {%x %x %x %x %x} -> %u\n", id, rd32(a + 4), rd32(a + 8),
                  rd32(a + 12), rd32(a + 16), rd32(a + 20), r);
    return r;
}

static uint64_t sec_read(void *opaque, hwaddr addr, unsigned size)
{
    return addr == 8 ? sec_call() : 0;
}

static void sec_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    if (addr == 0) {
        sec.service = val;
    } else if (addr == 4) {
        sec.args = val;
    }
}

static const MemoryRegionOps sec_ops = {
    .read = sec_read,
    .write = sec_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

void rm1_secrom_init(MemoryRegion *sys)
{
    static const uint32_t code[] = {
        0xe3a01a05,     /* mov r1, #0x5000 */
        0xe5814000,     /* str r4, [r1] */
        0xe5815004,     /* str r5, [r1, #4] */
        0xe5910008,     /* ldr r0, [r1, #8]    the result */
        0xe3a04001,     /* mov r4, #1          return kind: call complete */
        0xe49d1004,     /* ldr r1, [sp], #4    the return address (Thumb bit set) */
        0xe12fff11,     /* bx  r1 */
    };
    MemoryRegion *rom = g_new(MemoryRegion, 1), *regs = g_new(MemoryRegion, 1);

    memory_region_init_ram(rom, NULL, "nokiae61i.secrom", 0x1000, &error_fatal);
    for (unsigned i = 0; i < ARRAY_SIZE(code); i++) {
        stl_le_p((uint8_t *)memory_region_get_ram_ptr(rom) + 0xc00 + 4 * i, code[i]);
    }
    memory_region_add_subregion_overlap(sys, 0x3000, rom, 10);
    memory_region_init_io(regs, NULL, &sec_ops, NULL, "nokiae61i.secrom-regs", 0x1000);
    memory_region_add_subregion_overlap(sys, SECROM_REGS, regs, 10);
}
