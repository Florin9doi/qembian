// SPDX-License-Identifier: GPL-2.0
/* sgxclk (N9 measurement, 2026-12-03): set the SGX functional clock's parent at run time, to measure the GPU at
 * another clock without a kernel rebuild and reboot. Load with parent=core_d2_ck (195.2 MHz) or core_d3_ck (130.1 MHz,
 * the reset default); the rates are printed. Load only while no GL client runs (the SGX idle).
 *   insmod sgxclk.ko parent=core_d2_ck; rmmod sgxclk
 * Build: tools/hosted/n9/sgxclk/build.sh */
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/clk/ti.h>
#include <linux/clkdev.h>
#include "clock.h"          /* drivers/clk/ti: struct clk_omap_mux (to print the mux set-up) */

static char *parent = "core_d2_ck";
module_param(parent, charp, 0444);

static int __init sgxclk_init(void)
{
	struct clk *c = clk_get_sys(NULL, "sgx_fck"), *p = clk_get_sys(NULL, parent);
	void __iomem *cm;
	int e;

	if (IS_ERR(c) || IS_ERR(p)) {
		pr_err("sgxclk: no clock sgx_fck or %s\n", parent);
		return -ENOENT;
	}
	pr_info("sgxclk: sgx_fck %lu Hz from %s\n", clk_get_rate(c), __clk_get_name(clk_get_parent(c)));
	{
		struct clk_hw *mh = to_clk_composite(__clk_get_hw(c))->mux_hw;
		struct clk_omap_mux *m = to_clk_omap_mux(mh);

		pr_info("sgxclk: mux mask %#x shift %u flags %#x table %p latch %d\n", m->mask, m->shift, m->flags,
			m->table, m->latch);
	}
	cm = ioremap(0x48004b40, 4);       /* CM_CLKSEL_SGX: what reached the register (OMAP36xx TRM) */
	if (cm)
		pr_info("sgxclk: CM_CLKSEL_SGX before %#x\n", readl(cm));
	e = clk_set_parent(c, p);
	pr_info("sgxclk: set parent %s: %d; sgx_fck now %lu Hz; CM_CLKSEL_SGX %#x\n", parent, e, clk_get_rate(c),
		cm ? readl(cm) : 0);
	if (cm)
		iounmap(cm);
	clk_put(p);
	clk_put(c);
	return e;
}

static void __exit sgxclk_exit(void)
{
}

module_init(sgxclk_init);
module_exit(sgxclk_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("N9 measurement: SGX functional clock parent at run time");
