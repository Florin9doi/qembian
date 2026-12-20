/*
 * Texas Instruments OMAP processors.
 *
 * Copyright (C) 2006-2008 Andrzej Zaborowski  <balrog@zabor.org>
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 or
 * (at your option) version 3 of the License.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, see <http://www.gnu.org/licenses/>.
 */

#ifndef NOKIAN800_OMAP2_H
#define NOKIAN800_OMAP2_H

#include "system/memory.h"
#include "target/arm/cpu-qom.h"
#include "qemu/log.h"
#include "qom/object.h"
#include "hw/core/hw-error.h"

# define OMAP2_L4_BASE		0x48000000
# define OMAP2_SRAM_BASE	0x40200000
# define OMAP2_L3_BASE		0x68000000
# define OMAP2_Q2_BASE		0x80000000
# define OMAP242X_SRAM_SIZE	0x000a0000
/* omap2_clk.c */
struct omap2_mpu_state_s;
typedef struct clk *omap2_clk;
omap2_clk omap2_findclk(struct omap2_mpu_state_s *mpu, const char *name);
void omap2_clk_init(struct omap2_mpu_state_s *mpu);
void omap2_clk_adduser(struct clk *clk, qemu_irq user);
void omap2_clk_get(omap2_clk clk);
void omap2_clk_put(omap2_clk clk);
void omap2_clk_onoff(omap2_clk clk, int on);
void omap2_clk_canidle(omap2_clk clk, int can);
void omap2_clk_setrate(omap2_clk clk, int divide, int multiply);
int64_t omap2_clk_getrate(omap2_clk clk);
void omap2_clk_reparent(omap2_clk clk, omap2_clk parent);

/* omap2_intc.c */
#define TYPE_OMAP_INTC "common-omap-intc"
typedef struct OMAPIntcState OMAPIntcState;
DECLARE_INSTANCE_CHECKER(OMAPIntcState, OMAP_INTC, TYPE_OMAP_INTC)

/*
 * TODO: Ideally we should have a clock framework that
 * let us wire these clocks up with QOM properties or links.
 *
 * qdev should support a generic means of defining a 'port' with
 * an arbitrary interface for connecting two devices. Then we
 * could reframe the omap clock API in terms of clock ports,
 * and get some type safety. For now the best qdev provides is
 * passing an arbitrary pointer.
 * (It's not possible to pass in the string which is the clock
 * name, because this device does not have the necessary information
 * (ie the struct omap2_mpu_state_s*) to do the clockname to pointer
 * translation.)
 */
void omap2_intc_set_iclk(OMAPIntcState *intc, omap2_clk clk);
void omap2_intc_set_fclk(OMAPIntcState *intc, omap2_clk clk);

/* omap2_i2c.c */
#define TYPE_OMAP_I2C "omap2_i2c"
OBJECT_DECLARE_SIMPLE_TYPE(OMAPI2CState, OMAP_I2C)

/* TODO: clock framework (see above) */
void omap2_i2c_set_iclk(OMAPI2CState *i2c, omap2_clk clk);
void omap2_i2c_set_fclk(OMAPI2CState *i2c, omap2_clk clk);

/* omap2_gpio.c */
#define TYPE_OMAP2_GPIO "omap2-gpio"
typedef struct Omap2GpioState Omap2GpioState;
DECLARE_INSTANCE_CHECKER(Omap2GpioState, OMAP2_GPIO,
                         TYPE_OMAP2_GPIO)

/* TODO: clock framework (see above) */
void omap2_gpio_set_iclk(Omap2GpioState *gpio, omap2_clk clk);
void omap2_gpio_set_fclk(Omap2GpioState *gpio, uint8_t i, omap2_clk clk);

/* OMAP2 l4 Interconnect */
struct omap2_l4_s;
struct omap2_l4_region_s {
    hwaddr offset;
    size_t size;
    int access;
};
struct omap2_l4_agent_info_s {
    int ta;
    int region;
    int regions;
    int ta_region;
};
struct omap2_target_agent_s {
    MemoryRegion iomem;
    struct omap2_l4_s *bus;
    int regions;
    const struct omap2_l4_region_s *start;
    hwaddr base;
    uint32_t component;
    uint32_t control;
    uint32_t status;
};
struct omap2_l4_s *omap2_l4_init(MemoryRegion *address_space,
                               hwaddr base, int ta_num);

struct omap2_target_agent_s;
struct omap2_target_agent_s *omap2_l4ta_get(
    struct omap2_l4_s *bus,
    const struct omap2_l4_region_s *regions,
    const struct omap2_l4_agent_info_s *agents,
    int cs);
hwaddr omap2_l4_attach(struct omap2_target_agent_s *ta,
                                         int region, MemoryRegion *mr);
hwaddr omap2_l4_region_base(struct omap2_target_agent_s *ta,
                                       int region);
hwaddr omap2_l4_region_size(struct omap2_target_agent_s *ta,
                                       int region);

/* OMAP2 SDRAM controller */
struct omap2_sdrc_s;
struct omap2_sdrc_s *omap2_sdrc_init(MemoryRegion *sysmem,
                                   hwaddr base);
void omap2_sdrc_reset(struct omap2_sdrc_s *s);

/* OMAP2 general purpose memory controller */
struct omap2_gpmc_s;
struct omap2_gpmc_s *omap2_gpmc_init(struct omap2_mpu_state_s *mpu,
                                   hwaddr base,
                                   qemu_irq irq, qemu_irq drq);
void omap2_gpmc_reset(struct omap2_gpmc_s *s);
void omap2_gpmc_attach(struct omap2_gpmc_s *s, int cs, MemoryRegion *iomem);

/*
 * OMAP-24xx common IRQ numbers
 */
# define OMAP_INT_24XX_STI		4
# define OMAP_INT_24XX_SYS_NIRQ		7
# define OMAP_INT_24XX_L3_IRQ		10
# define OMAP_INT_24XX_PRCM_MPU_IRQ	11
# define OMAP_INT_24XX_SDMA_IRQ0	12
# define OMAP_INT_24XX_SDMA_IRQ1	13
# define OMAP_INT_24XX_SDMA_IRQ2	14
# define OMAP_INT_24XX_SDMA_IRQ3	15
# define OMAP_INT_243X_MCBSP2_IRQ	16
# define OMAP_INT_243X_MCBSP3_IRQ	17
# define OMAP_INT_243X_MCBSP4_IRQ	18
# define OMAP_INT_243X_MCBSP5_IRQ	19
# define OMAP_INT_24XX_GPMC_IRQ		20
# define OMAP_INT_24XX_GUFFAW_IRQ	21
# define OMAP_INT_24XX_IVA_IRQ		22
# define OMAP_INT_24XX_EAC_IRQ		23
# define OMAP_INT_24XX_CAM_IRQ		24
# define OMAP_INT_24XX_DSS_IRQ		25
# define OMAP_INT_24XX_MAIL_U0_MPU	26
# define OMAP_INT_24XX_DSP_UMA		27
# define OMAP_INT_24XX_DSP_MMU		28
# define OMAP_INT_24XX_GPIO_BANK1	29
# define OMAP_INT_24XX_GPIO_BANK2	30
# define OMAP_INT_24XX_GPIO_BANK3	31
# define OMAP_INT_24XX_GPIO_BANK4	32
# define OMAP_INT_243X_GPIO_BANK5	33
# define OMAP_INT_24XX_MAIL_U3_MPU	34
# define OMAP_INT_24XX_WDT3		35
# define OMAP_INT_24XX_WDT4		36
# define OMAP_INT_24XX_GPTIMER1		37
# define OMAP_INT_24XX_GPTIMER2		38
# define OMAP_INT_24XX_GPTIMER3		39
# define OMAP_INT_24XX_GPTIMER4		40
# define OMAP_INT_24XX_GPTIMER5		41
# define OMAP_INT_24XX_GPTIMER6		42
# define OMAP_INT_24XX_GPTIMER7		43
# define OMAP_INT_24XX_GPTIMER8		44
# define OMAP_INT_24XX_GPTIMER9		45
# define OMAP_INT_24XX_GPTIMER10	46
# define OMAP_INT_24XX_GPTIMER11	47
# define OMAP_INT_24XX_GPTIMER12	48
# define OMAP_INT_24XX_PKA_IRQ		50
# define OMAP_INT_24XX_SHA1MD5_IRQ	51
# define OMAP_INT_24XX_RNG_IRQ		52
# define OMAP_INT_24XX_MG_IRQ		53
# define OMAP_INT_24XX_I2C1_IRQ		56
# define OMAP_INT_24XX_I2C2_IRQ		57
# define OMAP_INT_24XX_MCBSP1_IRQ_TX	59
# define OMAP_INT_24XX_MCBSP1_IRQ_RX	60
# define OMAP_INT_24XX_MCBSP2_IRQ_TX	62
# define OMAP_INT_24XX_MCBSP2_IRQ_RX	63
# define OMAP_INT_243X_MCBSP1_IRQ	64
# define OMAP_INT_24XX_MCSPI1_IRQ	65
# define OMAP_INT_24XX_MCSPI2_IRQ	66
# define OMAP_INT_24XX_SSI1_IRQ0	67
# define OMAP_INT_24XX_SSI1_IRQ1	68
# define OMAP_INT_24XX_SSI2_IRQ0	69
# define OMAP_INT_24XX_SSI2_IRQ1	70
# define OMAP_INT_24XX_SSI_GDD_IRQ	71
# define OMAP_INT_24XX_UART1_IRQ	72
# define OMAP_INT_24XX_UART2_IRQ	73
# define OMAP_INT_24XX_UART3_IRQ	74
# define OMAP_INT_24XX_USB_IRQ_GEN	75
# define OMAP_INT_24XX_USB_IRQ_NISO	76
# define OMAP_INT_24XX_USB_IRQ_ISO	77
# define OMAP_INT_24XX_USB_IRQ_HGEN	78
# define OMAP_INT_24XX_USB_IRQ_HSOF	79
# define OMAP_INT_24XX_USB_IRQ_OTG	80
# define OMAP_INT_24XX_VLYNQ_IRQ	81
# define OMAP_INT_24XX_MMC_IRQ		83
# define OMAP_INT_24XX_MS_IRQ		84
# define OMAP_INT_24XX_FAC_IRQ		85
# define OMAP_INT_24XX_MCSPI3_IRQ	91
# define OMAP_INT_243X_HS_USB_MC	92
# define OMAP_INT_243X_HS_USB_DMA	93
# define OMAP_INT_243X_CARKIT		94
# define OMAP_INT_34XX_GPTIMER12	95

struct omap2_soc_dma_s;
struct omap2_soc_dma_s *omap2_dma4_init(hwaddr base, qemu_irq *irqs,
                MemoryRegion *sysmem,
                struct omap2_mpu_state_s *mpu, int fifo,
                int chans, omap2_clk iclk, omap2_clk fclk);
void omap2_dma_reset(struct omap2_soc_dma_s *s);

/*
 * DMA request numbers for the OMAP2
 */
# define OMAP24XX_DMA_NO_DEVICE		0
# define OMAP24XX_DMA_XTI_DMA		1	/* Not in OMAP2420 */
# define OMAP24XX_DMA_EXT_DMAREQ0	2
# define OMAP24XX_DMA_EXT_DMAREQ1	3
# define OMAP24XX_DMA_GPMC		4
# define OMAP24XX_DMA_GFX		5	/* Not in OMAP2420 */
# define OMAP24XX_DMA_DSS		6
# define OMAP24XX_DMA_VLYNQ_TX		7	/* Not in OMAP2420 */
# define OMAP24XX_DMA_CWT		8	/* Not in OMAP2420 */
# define OMAP24XX_DMA_AES_TX		9	/* Not in OMAP2420 */
# define OMAP24XX_DMA_AES_RX		10	/* Not in OMAP2420 */
# define OMAP24XX_DMA_DES_TX		11	/* Not in OMAP2420 */
# define OMAP24XX_DMA_DES_RX		12	/* Not in OMAP2420 */
# define OMAP24XX_DMA_SHA1MD5_RX	13	/* Not in OMAP2420 */
# define OMAP24XX_DMA_EXT_DMAREQ2	14
# define OMAP24XX_DMA_EXT_DMAREQ3	15
# define OMAP24XX_DMA_EXT_DMAREQ4	16
# define OMAP24XX_DMA_EAC_AC_RD		17
# define OMAP24XX_DMA_EAC_AC_WR		18
# define OMAP24XX_DMA_EAC_MD_UL_RD	19
# define OMAP24XX_DMA_EAC_MD_UL_WR	20
# define OMAP24XX_DMA_EAC_MD_DL_RD	21
# define OMAP24XX_DMA_EAC_MD_DL_WR	22
# define OMAP24XX_DMA_EAC_BT_UL_RD	23
# define OMAP24XX_DMA_EAC_BT_UL_WR	24
# define OMAP24XX_DMA_EAC_BT_DL_RD	25
# define OMAP24XX_DMA_EAC_BT_DL_WR	26
# define OMAP24XX_DMA_I2C1_TX		27
# define OMAP24XX_DMA_I2C1_RX		28
# define OMAP24XX_DMA_I2C2_TX		29
# define OMAP24XX_DMA_I2C2_RX		30
# define OMAP24XX_DMA_MCBSP1_TX		31
# define OMAP24XX_DMA_MCBSP1_RX		32
# define OMAP24XX_DMA_MCBSP2_TX		33
# define OMAP24XX_DMA_MCBSP2_RX		34
# define OMAP24XX_DMA_SPI1_TX0		35
# define OMAP24XX_DMA_SPI1_RX0		36
# define OMAP24XX_DMA_SPI1_TX1		37
# define OMAP24XX_DMA_SPI1_RX1		38
# define OMAP24XX_DMA_SPI1_TX2		39
# define OMAP24XX_DMA_SPI1_RX2		40
# define OMAP24XX_DMA_SPI1_TX3		41
# define OMAP24XX_DMA_SPI1_RX3		42
# define OMAP24XX_DMA_SPI2_TX0		43
# define OMAP24XX_DMA_SPI2_RX0		44
# define OMAP24XX_DMA_SPI2_TX1		45
# define OMAP24XX_DMA_SPI2_RX1		46

# define OMAP24XX_DMA_UART1_TX		49
# define OMAP24XX_DMA_UART1_RX		50
# define OMAP24XX_DMA_UART2_TX		51
# define OMAP24XX_DMA_UART2_RX		52
# define OMAP24XX_DMA_UART3_TX		53
# define OMAP24XX_DMA_UART3_RX		54
# define OMAP24XX_DMA_USB_W2FC_TX0	55
# define OMAP24XX_DMA_USB_W2FC_RX0	56
# define OMAP24XX_DMA_USB_W2FC_TX1	57
# define OMAP24XX_DMA_USB_W2FC_RX1	58
# define OMAP24XX_DMA_USB_W2FC_TX2	59
# define OMAP24XX_DMA_USB_W2FC_RX2	60
# define OMAP24XX_DMA_MMC1_TX		61
# define OMAP24XX_DMA_MMC1_RX		62
# define OMAP24XX_DMA_MS		63	/* Not in OMAP2420 */
# define OMAP24XX_DMA_EXT_DMAREQ5	64

/* omap[123].c */
/* OMAP2 gp timer */
struct omap2_gp_timer_s;
struct omap2_gp_timer_s *omap2_gp_timer_init(struct omap2_target_agent_s *ta,
                qemu_irq irq, omap2_clk fclk, omap2_clk iclk);
void omap2_gp_timer_reset(struct omap2_gp_timer_s *s);

/* OMAP2 sysctimer */
struct omap2_synctimer_s;
struct omap2_synctimer_s *omap2_synctimer_init(struct omap2_target_agent_s *ta,
                struct omap2_mpu_state_s *mpu, omap2_clk fclk, omap2_clk iclk);
void omap2_synctimer_reset(struct omap2_synctimer_s *s);
void omap2_synctimer_wait(struct omap2_synctimer_s *s, uint32_t ticks);

struct omap2_uart_s;
struct omap2_uart_s *omap2_uart_init(MemoryRegion *sysmem,
                struct omap2_target_agent_s *ta,
                qemu_irq irq, omap2_clk fclk, omap2_clk iclk,
                qemu_irq txdma, qemu_irq rxdma,
                const char *label, Chardev *chr);
void omap2_uart_reset(struct omap2_uart_s *s);

/* OMAP2 spi */
struct omap2_mcspi_s;
struct omap2_mcspi_s *omap2_mcspi_init(struct omap2_target_agent_s *ta, int chnum,
                qemu_irq irq, qemu_irq *drq, omap2_clk fclk, omap2_clk iclk);
void omap2_mcspi_attach(struct omap2_mcspi_s *s,
                uint32_t (*txrx)(void *opaque, uint32_t, int), void *opaque,
                int chipselect);
void omap2_mcspi_reset(struct omap2_mcspi_s *s);

struct I2SCodec {
    void *opaque;

    /* The CPU can call this if it is generating the clock signal on the
     * i2s port.  The CODEC can ignore it if it is set up as a clock
     * master and generates its own clock.  */
    void (*set_rate)(void *opaque, int in, int out);

    void (*tx_swallow)(void *opaque);
    qemu_irq rx_swallow;
    qemu_irq tx_start;

    int tx_rate;
    int cts;
    int rx_rate;
    int rts;

    struct i2s_fifo_s {
        uint8_t *fifo;
        int len;
        int start;
        int size;
    } in, out;
};
void omap2_tap_init(struct omap2_target_agent_s *ta,
                struct omap2_mpu_state_s *mpu);

/* omap2_dss.c */
struct rfbi_chip_s {
    void *opaque;
    void (*write)(void *opaque, int dc, uint16_t value);
    void (*block)(void *opaque, int dc, void *buf, size_t len, int pitch);
    uint16_t (*read)(void *opaque, int dc);
};
struct omap2_dss_s;
void omap2_dss_reset(struct omap2_dss_s *s);
struct omap2_dss_s *omap2_dss_init(struct omap2_target_agent_s *ta,
                MemoryRegion *sysmem,
                hwaddr l3_base,
                qemu_irq irq, qemu_irq drq,
                omap2_clk fck1, omap2_clk fck2, omap2_clk ck54m,
                omap2_clk ick1, omap2_clk ick2);
void omap2_rfbi_attach(struct omap2_dss_s *s, int cs, struct rfbi_chip_s *chip);

/* omap2_mmc.c */
struct omap2_mmc_s;
struct omap2_mmc_s *omap2_mmc_init(struct omap2_target_agent_s *ta,
                qemu_irq irq, qemu_irq dma[],
                omap2_clk fclk, omap2_clk iclk);
void omap2_mmc_reset(struct omap2_mmc_s *s);
BusState *omap2_mmc_bus(struct omap2_mmc_s *s, int slot);
void omap2_mmc_select(struct omap2_mmc_s *s, int slot);

/* omap2_i2c.c */
I2CBus *omap2_i2c_bus(DeviceState *omap2_i2c);

struct omap2_mpu_state_s {
    ARMCPU *cpu;
    qemu_irq *drq;
    qemu_irq wakeup;
    MemoryRegion tap_iomem;
    MemoryRegion sram;
    unsigned long sram_size;

    struct omap2_uart_s *uart[3];
    DeviceState *gpio;
    struct omap2_mmc_s *mmc;
    DeviceState *i2c[2];
    DeviceState *ih[1];
    struct omap2_soc_dma_s *dma;
    omap2_clk clks;
    struct omap2_l4_s *l4;
    struct omap2_gp_timer_s *gptimer[12];
    struct omap2_synctimer_s *synctimer;
    struct omap2_prcm_s *prcm;
    struct omap2_sdrc_s *sdrc;
    struct omap2_gpmc_s *gpmc;
    struct omap2_sysctl_s *sysc;
    struct omap2_mcspi_s *mcspi[2];
    struct omap2_dss_s *dss;
    struct omap2_eac_s *eac;
};

/* omap2.c */
struct omap2_mpu_state_s *omap2420_mpu_init(MemoryRegion *sdram,
                const char *core);

uint32_t omap2_badwidth_read8(void *opaque, hwaddr addr);
void omap2_badwidth_write8(void *opaque, hwaddr addr,
                uint32_t value);
uint32_t omap2_badwidth_read16(void *opaque, hwaddr addr);
void omap2_badwidth_write16(void *opaque, hwaddr addr,
                uint32_t value);
uint32_t omap2_badwidth_read32(void *opaque, hwaddr addr);
void omap2_badwidth_write32(void *opaque, hwaddr addr,
                uint32_t value);

void omap2_mpu_wakeup(void *opaque, int irq, int req);

# define OMAP_MPUI_REG_MASK		0x000007ff

# define OMAP_BAD_REG(paddr)		\
        qemu_log_mask(LOG_GUEST_ERROR, "%s: Bad register %#08"HWADDR_PRIx"\n", \
                      __func__, paddr)
# define OMAP_RO_REG(paddr)		\
        qemu_log_mask(LOG_GUEST_ERROR, "%s: Read-only register %#08" \
                                       HWADDR_PRIx "\n", \
                      __func__, paddr)

/* nokian800_blizzard.c: the Epson S1D13744 display controller */
void *s1d13745_init(qemu_irq gpio_int);
void s1d13745_write(void *opaque, int dc, uint16_t value);
void s1d13745_write_block(void *opaque, int dc, void *buf, size_t len, int pitch);
uint16_t s1d13745_read(void *opaque, int dc);

/* nokian800_tsc.c: the TSC2301 touch screen, keypad and audio chip */
typedef struct MouseTransformInfo {
    int x, y;           /* touch screen resolution */
    int a[7];           /* calibration values as used / generated by tslib */
} MouseTransformInfo;

typedef struct uWireSlave {
    uint16_t (*receive)(void *opaque);
    void (*send)(void *opaque, uint16_t data);
    void *opaque;
} uWireSlave;

uWireSlave *tsc2301_init(qemu_irq penirq, qemu_irq kbirq, qemu_irq dav);
uint32_t tsc210x_txrx(void *opaque, uint32_t value, int len);
void tsc210x_set_transform(uWireSlave *chip, const MouseTransformInfo *info);
void tsc210x_pen(uWireSlave *chip, int x, int y, bool down);
void tsc210x_key_event(uWireSlave *chip, int key, int down);

/* the N810's parts. nokian800_tsc2005.c: its touch screen; nokian800_lm832x.c: its slide-out keyboard on I2C */
void *tsc2005_init(qemu_irq pintdav);
uint32_t tsc2005_txrx(void *opaque, uint32_t value, int len);
void tsc2005_set_transform(void *opaque, const MouseTransformInfo *info);
void tsc2005_pen(void *opaque, int x, int y, bool down);

/* nokian800_n810.c */
#define TYPE_N810_AIC33   "n810-tlv320aic33"
#define TYPE_N810_TSL2563 "n810-tsl2563"
#define TYPE_N810_LP5521  "n810-lp5521"

#define TYPE_LM8323 "lm8323"
void lm832x_key_event(DeviceState *dev, int key, int state);

#endif
