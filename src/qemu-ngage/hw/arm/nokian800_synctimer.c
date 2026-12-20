/*
 * TI OMAP2 32kHz sync timer emulation.
 *
 * Copyright (C) 2007-2008 Nokia Corporation
 * Written by Andrzej Zaborowski <andrew@openedhand.com>
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 or
 * (at your option) any later version of the License.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, see <http://www.gnu.org/licenses/>.
 */
#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "nokian800_omap2.h"
struct omap2_synctimer_s {
    MemoryRegion iomem;
    uint32_t val;
    uint16_t readh;
    /* omap2_synctimer_wait */
    uint32_t first, last, ticks;
    int64_t until;
};

/* 32-kHz Sync Timer of the OMAP2 */
static uint32_t omap2_synctimer_read(struct omap2_synctimer_s *s) {
    return muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), 0x8000,
                    NANOSECONDS_PER_SECOND);
}

void omap2_synctimer_reset(struct omap2_synctimer_s *s)
{
    s->val = omap2_synctimer_read(s);
    s->ticks = 0;
}

/*
 * H-rx34-volt-wait: after a write to PRCM_VOLTCTRL the 2.6.21 kernels wait in the SRAM for the counter to EQUAL its first
 * value + 2 + PRCM_VOLTSETUP [V SRAM code]. A host that takes the CPU away for longer than a tick (30 us) makes it miss
 * that value, and the wait then lasts until the counter wraps, 36 hours later. So the counter skips no value until
 * that many ticks have been read.
 */
void omap2_synctimer_wait(struct omap2_synctimer_s *s, uint32_t ticks)
{
    s->ticks = ticks;
    s->first = s->last = omap2_synctimer_read(s) - s->val;
    s->until = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + NANOSECONDS_PER_SECOND;
}

static uint32_t omap2_synctimer_count(struct omap2_synctimer_s *s)
{
    uint32_t now = omap2_synctimer_read(s) - s->val;

    if (s->ticks) {
        if (now != s->last && qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) < s->until) {
            now = s->last + 1;
        }
        s->last = now;
        if (now - s->first >= s->ticks) {
            s->ticks = 0;
        }
    }
    return now;
}

static uint32_t omap2_synctimer_readw(void *opaque, hwaddr addr)
{
    struct omap2_synctimer_s *s = opaque;

    switch (addr) {
    case 0x00:	/* 32KSYNCNT_REV */
        return 0x21;

    case 0x10:	/* CR */
        return omap2_synctimer_count(s);
    }

    OMAP_BAD_REG(addr);
    return 0;
}

static uint32_t omap2_synctimer_readh(void *opaque, hwaddr addr)
{
    struct omap2_synctimer_s *s = opaque;
    uint32_t ret;

    if (addr & 2)
        return s->readh;
    else {
        ret = omap2_synctimer_readw(opaque, addr);
        s->readh = ret >> 16;
        return ret & 0xffff;
    }
}

static uint64_t omap2_synctimer_readfn(void *opaque, hwaddr addr,
                                      unsigned size)
{
    switch (size) {
    case 1:
        return omap2_badwidth_read32(opaque, addr);
    case 2:
        return omap2_synctimer_readh(opaque, addr);
    case 4:
        return omap2_synctimer_readw(opaque, addr);
    default:
        g_assert_not_reached();
    }
}

static void omap2_synctimer_writefn(void *opaque, hwaddr addr,
                                   uint64_t value, unsigned size)
{
    OMAP_BAD_REG(addr);
}

static const MemoryRegionOps omap2_synctimer_ops = {
    .read = omap2_synctimer_readfn,
    .write = omap2_synctimer_writefn,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

struct omap2_synctimer_s *omap2_synctimer_init(struct omap2_target_agent_s *ta,
                struct omap2_mpu_state_s *mpu, omap2_clk fclk, omap2_clk iclk)
{
    struct omap2_synctimer_s *s = g_malloc0(sizeof(*s));

    omap2_synctimer_reset(s);
    memory_region_init_io(&s->iomem, NULL, &omap2_synctimer_ops, s, "omap.synctimer",
                          omap2_l4_region_size(ta, 0));
    omap2_l4_attach(ta, 0, &s->iomem);

    return s;
}
