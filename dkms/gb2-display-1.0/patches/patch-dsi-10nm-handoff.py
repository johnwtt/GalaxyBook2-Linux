#!/usr/bin/env python3
# Keep a DSI 10nm PLL that the boot firmware left locked running until msm
# asks for a rate. Without this, registering the PHY's clock provider
# reparents dispcc's orphaned byte/pixel clocks; their CLK_OPS_PARENT_ENABLE
# prepare/unprepare of the PLL reprograms the firmware's PLL, which fails to
# lock, and the panel behind the Galaxy Book2's SN65DSI86 goes dark until a
# full modeset.
import sys

p = sys.argv[1]
s = open(p).read()


def swap(old, new, what):
    global s
    assert s.count(old) == 1, f"{what}: {s.count(old)} matches"
    s = s.replace(old, new)


swap("""	u64 vco_current_rate;

	/* protects REG_DSI_10nm_PHY_CMN_CLK_CFG0 register */""",
     """	u64 vco_current_rate;

	/*
	 * The firmware left the PLL locked: keep it running across
	 * prepare/unprepare until the first set_rate
	 */
	bool handoff;

	/* protects REG_DSI_10nm_PHY_CMN_CLK_CFG0 register */""", "struct")

swap("""	pll_10nm->vco_current_rate = rate;

	dsi_pll_setup_config(&config);""",
     """	pll_10nm->vco_current_rate = rate;
	pll_10nm->handoff = false;

	dsi_pll_setup_config(&config);""", "set_rate")

swap("""	struct device *dev = &pll_10nm->phy->pdev->dev;
	int rc;

	dsi_pll_enable_pll_bias(pll_10nm);""",
     """	struct device *dev = &pll_10nm->phy->pdev->dev;
	int rc;

	if (pll_10nm->handoff) {
		pll_10nm->phy->pll_on = true;
		return 0;
	}

	dsi_pll_enable_pll_bias(pll_10nm);""", "prepare")

swap("""	struct dsi_pll_10nm *pll_10nm = to_pll_10nm(hw);

	/*
	 * To avoid any stray glitches while abruptly powering down the PLL""",
     """	struct dsi_pll_10nm *pll_10nm = to_pll_10nm(hw);

	if (pll_10nm->handoff)
		return;

	/*
	 * To avoid any stray glitches while abruptly powering down the PLL""",
     "unprepare")

swap("""	if (!dsi_pll_10nm_vco_recalc_rate(&pll_10nm->clk_hw, VCO_REF_CLK_RATE))
		pll_10nm->vco_current_rate = pll_10nm->phy->cfg->min_pll_rate;
""", """	if (!dsi_pll_10nm_vco_recalc_rate(&pll_10nm->clk_hw, VCO_REF_CLK_RATE))
		pll_10nm->vco_current_rate = pll_10nm->phy->cfg->min_pll_rate;

	/* Started and locked by the firmware, e.g. for its boot display */
	pll_10nm->handoff =
		(readl(phy->base + REG_DSI_10nm_PHY_CMN_PLL_CNTRL) & BIT(0)) &&
		(readl(phy->pll_base + REG_DSI_10nm_PHY_PLL_COMMON_STATUS_ONE) & BIT(0));
	if (pll_10nm->handoff)
		DRM_DEV_INFO(&pdev->dev, "PLL%d left running by the firmware\\n",
			     phy->id);
""", "init")

swap("""\tu32 const timeout_us = 5000;""", """\t/* Cold starts can take longer than firmware PLL handoff. */
\tu32 const timeout_us = 10000;""", "lock timeout")

swap("""#include <linux/clk-provider.h>
#include <linux/iopoll.h>""", """#include <linux/clk-provider.h>
#include <linux/delay.h>
#include <linux/iopoll.h>""", "delay include")

start = s.index("static int dsi_pll_10nm_vco_prepare(struct clk_hw *hw)")
end = s.index("\nstatic void dsi_pll_disable_sub", start)
s = s[:start] + '''static int dsi_pll_10nm_vco_prepare(struct clk_hw *hw)
{
\tstruct dsi_pll_10nm *pll_10nm = to_pll_10nm(hw);
\tstruct device *dev = &pll_10nm->phy->pdev->dev;
\tunsigned int attempt;
\tint rc;

\tif (pll_10nm->handoff) {
\t\tpll_10nm->phy->pll_on = true;
\t\treturn 0;
\t}

\tfor (attempt = 0; attempt < 2; attempt++) {
\t\tdsi_pll_enable_pll_bias(pll_10nm);
\t\tif (pll_10nm->slave)
\t\t\tdsi_pll_enable_pll_bias(pll_10nm->slave);

\t\trc = dsi_pll_10nm_vco_set_rate(hw,
\t\t\t\t\t       pll_10nm->vco_current_rate, 0);
\t\tif (rc) {
\t\t\tDRM_DEV_ERROR(dev, "vco_set_rate failed, rc=%d\\n", rc);
\t\t\tgoto error;
\t\t}

\t\t/* Start PLL */
\t\twritel(0x01, pll_10nm->phy->base +
\t\t       REG_DSI_10nm_PHY_CMN_PLL_CNTRL);

\t\t/* Ensure PLL configuration writes land before polling lock. */
\t\twmb();

\t\trc = dsi_pll_10nm_lock_status(pll_10nm);
\t\tif (!rc)
\t\t\tbreak;

\t\tDRM_DEV_ERROR(dev, "PLL(%d) lock failed on attempt %u\\n",
\t\t\t      pll_10nm->phy->id, attempt + 1);

\t\tif (attempt == 0) {
\t\t\t/* Fully power-cycle a failed PLL before retrying. */
\t\t\twritel(0, pll_10nm->phy->base +
\t\t\t       REG_DSI_10nm_PHY_CMN_PLL_CNTRL);
\t\t\tdsi_pll_disable_pll_bias(pll_10nm);
\t\t\tif (pll_10nm->slave)
\t\t\t\tdsi_pll_disable_pll_bias(pll_10nm->slave);
\t\t\twmb();
\t\t\tusleep_range(1000, 2000);
\t\t}
\t}

\tif (rc)
\t\tgoto error;

\tpll_10nm->phy->pll_on = true;

\tdsi_pll_enable_global_clk(pll_10nm);
\tif (pll_10nm->slave)
\t\tdsi_pll_enable_global_clk(pll_10nm->slave);

\twritel(0x01, pll_10nm->phy->base + REG_DSI_10nm_PHY_CMN_RBUF_CTRL);
\tif (pll_10nm->slave)
\t\twritel(0x01, pll_10nm->slave->phy->base +
\t\t       REG_DSI_10nm_PHY_CMN_RBUF_CTRL);

error:
\tif (rc) {
\t\twritel(0, pll_10nm->phy->base +
\t\t       REG_DSI_10nm_PHY_CMN_PLL_CNTRL);
\t\tdsi_pll_disable_pll_bias(pll_10nm);
\t\tif (pll_10nm->slave)
\t\t\tdsi_pll_disable_pll_bias(pll_10nm->slave);
\t\twmb();
\t}
\treturn rc;
}
''' + s[end:]

open(p, "w").write(s)
