// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (c) 2020, AngeloGioacchino Del Regno
 *                     <angelogioacchino.delregno@somainline.org>
 */

#include <linux/bitops.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/err.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/workqueue.h>
#include <linux/jiffies.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/reset-controller.h>
#include <dt-bindings/clock/qcom,gpucc-sdm660.h>

#include "clk-alpha-pll.h"
#include "common.h"
#include "clk-regmap.h"
#include "clk-pll.h"
#include "clk-rcg.h"
#include "clk-branch.h"
#include "gdsc.h"
#include "reset.h"

enum {
	P_GPU_XO,
	P_GPLL0_OUT_MAIN,
	P_GPLL0_OUT_MAIN_DIV,
	P_GPU_PLL0_PLL_OUT_MAIN,
	P_GPU_PLL1_PLL_OUT_MAIN,
};

static struct clk_branch gpucc_cxo_clk = {
	.halt_reg = 0x1020,
	.clkr = {
		.enable_reg = 0x1020,
		.enable_mask = BIT(0),
		.hw.init = &(struct clk_init_data){
			.name = "gpucc_cxo_clk",
			.parent_data = &(const struct clk_parent_data){
				.fw_name = "xo"
			},
			.num_parents = 1,
			.ops = &clk_branch2_ops,
			.flags = CLK_IS_CRITICAL,
		},
	},
};

static const struct pll_vco gpu_vco[] = {
	{ 1000000000, 2000000000, 0 },
	{ 500000000,  1000000000, 2 },
	{ 250000000,   500000000, 3 },
};

static struct clk_alpha_pll gpu_pll0_pll_out_main = {
	.offset = 0x0,
	.regs = clk_alpha_pll_regs[CLK_ALPHA_PLL_TYPE_DEFAULT],
	.vco_table = gpu_vco,
	.num_vco = ARRAY_SIZE(gpu_vco),
	.clkr.hw.init = &(struct clk_init_data){
		.name = "gpu_pll0_pll_out_main",
		.parent_hws = (const struct clk_hw*[]){
			&gpucc_cxo_clk.clkr.hw,
		},
		.num_parents = 1,
		.ops = &clk_alpha_pll_ops,
	},
};

static struct clk_alpha_pll gpu_pll1_pll_out_main = {
	.offset = 0x40,
	.regs = clk_alpha_pll_regs[CLK_ALPHA_PLL_TYPE_DEFAULT],
	.vco_table = gpu_vco,
	.num_vco = ARRAY_SIZE(gpu_vco),
	.clkr.hw.init = &(struct clk_init_data){
		.name = "gpu_pll1_pll_out_main",
		.parent_hws = (const struct clk_hw*[]){
			&gpucc_cxo_clk.clkr.hw,
		},
		.num_parents = 1,
		.ops = &clk_alpha_pll_ops,
	},
};

static const struct parent_map gpucc_parent_map_1[] = {
	{ P_GPU_XO, 0 },
	{ P_GPU_PLL0_PLL_OUT_MAIN, 1 },
	{ P_GPU_PLL1_PLL_OUT_MAIN, 3 },
	{ P_GPLL0_OUT_MAIN, 5 },
};

static const struct clk_parent_data gpucc_parent_data_1[] = {
	{ .hw = &gpucc_cxo_clk.clkr.hw },
	{ .hw = &gpu_pll0_pll_out_main.clkr.hw },
	{ .hw = &gpu_pll1_pll_out_main.clkr.hw },
	{ .fw_name = "gcc_gpu_gpll0_clk" },
};


/*
 * Frequencies and PLL configuration
 * The PLL source would be doing ping-pong between
 * GPU-PLL0 and GPU-PLL1.
 *  ====================================================
 *  | F         | PLL SRC Freq | PLL postdiv | RCG Div |
 *  ====================================================
 *  | 160000000 | 640000000    |    1        |    4    |
 *  | 266000000 | 532000000    |    1        |    2    |
 *  | 370000000 | 740000000    |    1        |    2    |
 *  | 465000000 | 930000000    |    1        |    2    |
 *  | 588000000 | 1176000000   |    1        |    2    |
 *  | 647000000 | 1294000000   |    1        |    2    |
 *  | 700000000 | 1400000000   |    1        |    2    |
 *  | 750000000 | 1500000000   |    1        |    2    |
 *  ====================================================
*/

static const struct freq_tbl ftbl_gfx3d_clk_src_660[] = {
	F( 19200000, 0,  1, 0, 0),
	F(160000000, 0,  4, 0, 0),
	F(266000000, 0,  2, 0, 0),
	F(370000000, 0,  2, 0, 0),
	F(430000000, 0,  2, 0, 0),
	F(465000000, 0,  2, 0, 0),
	F(585000000, 0,  2, 0, 0),
	F(588000000, 0,  2, 0, 0),
	F(647000000, 0,  2, 0, 0),
	F(700000000, 0,  2, 0, 0),
	F(750000000, 0,  2, 0, 0),
	{ }
};

static const struct freq_tbl ftbl_gfx3d_clk_src_630[] = {
	F( 19200000, 0,  1, 0, 0),
	F(160000000, 0,  4, 0, 0),
	F(240000000, 0,  2, 0, 0),
	F(370000000, 0,  2, 0, 0),
	F(465000000, 0,  2, 0, 0),
	F(588000000, 0,  2, 0, 0),
	F(647000000, 0,  2, 0, 0),
	F(648000000, 0,  2, 0, 0),
	F(700000000, 0,  2, 0, 0),
	F(775000000, 0,  2, 0, 0),
	{ }
};

static struct clk_rcg2_gfx3d gfx3d_clk_src = {
	.rcg = {
		.cmd_rcgr = 0x1070,
		.mnd_width = 0,
		.hid_width = 5,
		.parent_map = gpucc_parent_map_1,
		.freq_tbl = ftbl_gfx3d_clk_src_660,
		.clkr.hw.init = &(struct clk_init_data){
			.name = "gfx3d_clk_src",
			.parent_data = gpucc_parent_data_1,
			.num_parents = ARRAY_SIZE(gpucc_parent_data_1),
			.ops = &clk_gfx3d_src_ops,
			.flags = CLK_SET_RATE_PARENT | CLK_OPS_PARENT_ENABLE,
		},
	},
	.hws = (struct clk_hw*[]){
		&gpucc_cxo_clk.clkr.hw,
		&gpu_pll0_pll_out_main.clkr.hw,
		&gpu_pll1_pll_out_main.clkr.hw,
	}
};

static struct clk_branch gpucc_gfx3d_clk = {
	.halt_reg = 0x1098,
	.halt_check = BRANCH_HALT,
	.hwcg_reg = 0x1098,
	.hwcg_bit = 1,
	.clkr = {
		.enable_reg = 0x1098,
		.enable_mask = BIT(0),
		.hw.init = &(struct clk_init_data){
			.name = "gpucc_gfx3d_clk",
			.parent_hws = (const struct clk_hw*[]){
				&gfx3d_clk_src.rcg.clkr.hw,
			},
			.num_parents = 1,
			.ops = &clk_branch2_ops,
			.flags = CLK_SET_RATE_PARENT,
		},
	},
};

static const struct parent_map gpucc_parent_map_0[] = {
	{ P_GPU_XO, 0 },
	{ P_GPLL0_OUT_MAIN, 5 },
	{ P_GPLL0_OUT_MAIN_DIV, 6 },
};

static const struct clk_parent_data gpucc_parent_data_0[] = {
	{ .hw = &gpucc_cxo_clk.clkr.hw },
	{ .fw_name = "gcc_gpu_gpll0_clk" },
	{ .fw_name = "gcc_gpu_gpll0_div_clk" },
};

static const struct freq_tbl ftbl_rbbmtimer_clk_src[] = {
	F(19200000, P_GPU_XO, 1, 0, 0),
	{ }
};

static struct clk_rcg2 rbbmtimer_clk_src = {
	.cmd_rcgr = 0x10b0,
	.mnd_width = 0,
	.hid_width = 5,
	.parent_map = gpucc_parent_map_0,
	.freq_tbl = ftbl_rbbmtimer_clk_src,
	.clkr.hw.init = &(struct clk_init_data){
		.name = "rbbmtimer_clk_src",
		.parent_data = gpucc_parent_data_0,
		.num_parents = ARRAY_SIZE(gpucc_parent_data_0),
		.ops = &clk_rcg2_ops,
	},
};

static const struct freq_tbl ftbl_rbcpr_clk_src[] = {
	F(19200000, P_GPU_XO, 1, 0, 0),
	F(50000000, P_GPLL0_OUT_MAIN_DIV, 6, 0, 0),
	{ }
};

static struct clk_rcg2 rbcpr_clk_src = {
	.cmd_rcgr = 0x1030,
	.mnd_width = 0,
	.hid_width = 5,
	.parent_map = gpucc_parent_map_0,
	.freq_tbl = ftbl_rbcpr_clk_src,
	.clkr.hw.init = &(struct clk_init_data){
		.name = "rbcpr_clk_src",
		.parent_data = gpucc_parent_data_0,
		.num_parents = ARRAY_SIZE(gpucc_parent_data_0),
		.ops = &clk_rcg2_ops,
	},
};

static struct clk_branch gpucc_rbbmtimer_clk = {
	.halt_reg = 0x10d0,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x10d0,
		.enable_mask = BIT(0),
		.hw.init = &(struct clk_init_data){
			.name = "gpucc_rbbmtimer_clk",
			.parent_hws = (const struct clk_hw*[]){
				&rbbmtimer_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch gpucc_rbcpr_clk = {
	.halt_reg = 0x1054,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x1054,
		.enable_mask = BIT(0),
		.hw.init = &(struct clk_init_data){
			.name = "gpucc_rbcpr_clk",
			.parent_hws = (const struct clk_hw*[]){
				&rbcpr_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct gdsc gpu_cx_gdsc = {
	.gdscr = 0x1004,
	.gds_hw_ctrl = 0x1008,
	.pd = {
		.name = "gpu_cx",
	},
	.pwrsts = PWRSTS_OFF_ON,
	.flags = VOTABLE,
};

static struct gdsc gpu_gx_gdsc = {
	.gdscr = 0x1094,
	.clamp_io_ctrl = 0x130,
	.resets = (unsigned int []){ GPU_GX_BCR },
	.reset_count = 1,
	.cxcs = (unsigned int []){ 0x1098 },
	.cxc_count = 1,
	.pd = {
		.name = "gpu_gx",
	},
	.parent = &gpu_cx_gdsc.pd,
	.supply = "vdd_gfx",
	.pwrsts = PWRSTS_OFF | PWRSTS_ON | PWRSTS_RET,
	.flags = CLAMP_IO | SW_RESET | AON_RESET | NO_RET_PERIPH,
};

static struct gdsc *gpucc_sdm660_gdscs[] = {
	[GPU_CX_GDSC] = &gpu_cx_gdsc,
	[GPU_GX_GDSC] = &gpu_gx_gdsc,
};

static const struct qcom_reset_map gpucc_sdm660_resets[] = {
	[GPU_CX_BCR] = { 0x1000 },
	[RBCPR_BCR] = { 0x1050 },
	[GPU_GX_BCR] = { 0x1090 },
	[SPDM_BCR] = { 0x10E0 },
};

static struct clk_regmap *gpucc_sdm660_clocks[] = {
	[GPUCC_CXO_CLK] = &gpucc_cxo_clk.clkr,
	[GPU_PLL0_PLL] = &gpu_pll0_pll_out_main.clkr,
	[GPU_PLL1_PLL] = &gpu_pll1_pll_out_main.clkr,
	[GFX3D_CLK_SRC] = &gfx3d_clk_src.rcg.clkr,
	[RBCPR_CLK_SRC] = &rbcpr_clk_src.clkr,
	[RBBMTIMER_CLK_SRC] = &rbbmtimer_clk_src.clkr,
	[GPUCC_RBCPR_CLK] = &gpucc_rbcpr_clk.clkr,
	[GPUCC_GFX3D_CLK] = &gpucc_gfx3d_clk.clkr,
	[GPUCC_RBBMTIMER_CLK] = &gpucc_rbbmtimer_clk.clkr,
};

static const struct regmap_config gpucc_660_regmap_config = {
	.reg_bits	= 32,
	.reg_stride	= 4,
	.val_bits	= 32,
	.max_register	= 0x9034,
	.fast_io	= true,
};

static const struct qcom_cc_desc gpucc_sdm660_desc = {
	.config = &gpucc_660_regmap_config,
	.clks = gpucc_sdm660_clocks,
	.num_clks = ARRAY_SIZE(gpucc_sdm660_clocks),
	.resets = gpucc_sdm660_resets,
	.num_resets = ARRAY_SIZE(gpucc_sdm660_resets),
	.gdscs = gpucc_sdm660_gdscs,
	.num_gdscs = ARRAY_SIZE(gpucc_sdm660_gdscs),
};

static const struct of_device_id gpucc_sdm660_match_table[] = {
	{ .compatible = "qcom,gpucc-sdm660" },
	{ .compatible = "qcom,gpucc-sdm630" },
	{ }
};
MODULE_DEVICE_TABLE(of, gpucc_sdm660_match_table);

/*
 * GX is fed from VDD_CX through the GFX LDO block that lives in the tail of
 * the GPUCC register space (base + 0x9000).  The downstream kernel drives it
 * from the CPR "gfx" regulator; without CPR, run it in BHS (bypass) mode with
 * the BHS switch under GDSC control, mirroring msm_gfx_ldo's enable_bhs_mode().
 * The analog bias block still has to be programmed exactly like downstream
 * msm_gfx_ldo_init() does: the LDO config is what gives the BHS switch its
 * gate drive, even though the regulator itself stays bypassed.
 */
#define GFX_LDO_ATEST			0x9000
#define GFX_LDO_CFG0			0x9004
#define GFX_LDO_CFG1			0x9008
#define GFX_LDO_CFG2			0x900c
#define GFX_LDO_LD_DATA			0x9010
#define GFX_LDO_VREF_TEST		0x9014
#define GFX_LDO_PWRSWITCH_CTRL		0x901c
#define GFX_LDO_PWRSWITCH_STATUS	0x9028
#define GFX_LDO_REF_CURRENT_X1		0x902c
#define GFX_LDO_REF_CURRENT_X2		0x9030
#define GFX_LDO_ADC_CTL			0x9034

#define GFX_LDO_VREF_SET		0x9018

#define LDO_CLAMP_IO			BIT(31)
#define CPR_BYPASS_IN_LDO_MODE		BIT(30)
#define EN_LDOAP_CTRL_CPR		BIT(29)
#define PWR_SRC_SEL_LDO			BIT(9)
#define ACK_SW_OVR			BIT(8)
#define LDO_PREON_SW_OVR		BIT(7)
#define LDO_BYPASS			BIT(6)
#define LDO_PDN				BIT(5)
#define LDO_UNDER_SW_CTRL		BIT(4)
#define BHS_EN_REST			BIT(2)
#define BHS_EN_FEW			BIT(1)
#define BHS_UNDER_SW_CTL		BIT(0)

#define LDO_VREF_SETTLED		BIT(4)
#define LDO_READY			BIT(2)
#define BHS_EN_REST_ACK			BIT(1)

#define UPDATE_VREF			BIT(31)
#define LDO_VREF_MASK			GENMASK(6, 0)
#define LDO_MIN_UV			375000
#define LDO_STEP_UV			5000
#define LDO_BRINGUP_UV			900000

#define GFX3D_CMD_RCGR			0x1070
#define RCG_ROOT_EN			BIT(1)

static const struct {
	u16 offset;
	const char *name;
} gpucc_sdm660_dump_regs[] = {
	{ 0x0000, "pll0_l" }, { 0x0004, "pll0_alpha" },
	{ 0x0008, "pll0_user" }, { 0x000c, "pll0_cfg" },
	{ 0x0040, "pll1_l" }, { 0x0044, "pll1_alpha" },
	{ 0x0048, "pll1_user" }, { 0x004c, "pll1_cfg" },
	{ 0x0130, "gx_clamp" },
	{ 0x1000, "cx_bcr" }, { 0x1004, "cx_gdscr" },
	{ 0x1008, "cx_hwctrl" },
	{ 0x1070, "gfx3d_cmd" }, { 0x1074, "gfx3d_cfg" },
	{ 0x1054, "rbcpr_cbcr" }, { 0x10d0, "rbbmtimer_cbcr" },
	{ 0x1090, "gx_bcr" }, { 0x1094, "gx_gdscr" },
	{ 0x1098, "gx_cbcr" },
	{ 0x9000, "ldo_atest" }, { 0x9004, "ldo_cfg0" },
	{ 0x9008, "ldo_cfg1" }, { 0x900c, "ldo_cfg2" },
	{ 0x9010, "ldo_ld_data" }, { 0x9014, "ldo_vref_test" },
	{ 0x9018, "ldo_vref_set" }, { 0x901c, "ldo_ctrl" },
	{ 0x9024, "ldo_status1" }, { 0x9028, "ldo_status" },
	{ 0x902c, "ldo_ref_x1" }, { 0x9030, "ldo_ref_x2" },
	{ 0x9034, "ldo_adc_ctl" },
};

static void gpucc_sdm660_dump(struct device *dev, struct regmap *regmap,
			      const char *tag)
{
	char buf[1024];
	unsigned int val;
	int i, n = 0;

	n += scnprintf(buf + n, sizeof(buf) - n, "gpucc %s:", tag);
	for (i = 0; i < (int)ARRAY_SIZE(gpucc_sdm660_dump_regs) &&
	     n < (int)sizeof(buf) - 32; i++) {
		if (!regmap_read(regmap, gpucc_sdm660_dump_regs[i].offset, &val))
			n += scnprintf(buf + n, sizeof(buf) - n, " %s=%08x",
				       gpucc_sdm660_dump_regs[i].name, val);
	}
	dev_info(dev, "%s\n", buf);

}

static struct delayed_work gpucc_dump_work;
static struct device *gpucc_dump_dev;
static struct regmap *gpucc_dump_regmap;
static unsigned int gpucc_dump_idx;

/* absolute dump times in ms, enough to cover KGSL start (t~38s) and after */
static const unsigned int gpucc_dump_delays[] = {
	3000, 5000, 8000, 13000, 18000, 28000, 43000, 58000,
	88000, 118000, 148000, 178000,
};

static void gpucc_dump_work_fn(struct work_struct *work)
{
	if (gpucc_dump_dev && gpucc_dump_regmap)
		gpucc_sdm660_dump(gpucc_dump_dev, gpucc_dump_regmap, "dump");

	gpucc_dump_idx++;
	if (gpucc_dump_idx < ARRAY_SIZE(gpucc_dump_delays)) {
		unsigned int delta = gpucc_dump_delays[gpucc_dump_idx] -
			gpucc_dump_delays[gpucc_dump_idx - 1];
		schedule_delayed_work(&gpucc_dump_work,
				      msecs_to_jiffies(delta));
	}
}

/* Called from KGSL right after the clocks/GDSCs are enabled. */
void gpucc_sdm660_dump_now(const char *tag)
{
	if (!gpucc_dump_dev || !gpucc_dump_regmap)
		return;
	gpucc_sdm660_dump(gpucc_dump_dev, gpucc_dump_regmap, tag);
}
EXPORT_SYMBOL_GPL(gpucc_sdm660_dump_now);

/*
 * exp41: the BHS path left a powered GX domain whose registers all read zero.
 * Program the rail in LDO mode instead -- the mode the vendor CPR stack uses
 * on SDM660 -- with CPR bypassed (open loop) and a fixed bring-up voltage.
 * Sequence follows msm_gfx_ldo's switch_mode_to_ldo().
 */
static __maybe_unused void gpucc_sdm660_ldo_set_vref(struct regmap *regmap, unsigned int uv)
{
	unsigned int vref, reg;

	vref = DIV_ROUND_UP(uv - LDO_MIN_UV, LDO_STEP_UV) & LDO_VREF_MASK;

	regmap_read(regmap, GFX_LDO_VREF_SET, &reg);
	reg = (reg & ~LDO_VREF_MASK) | vref;
	regmap_write(regmap, GFX_LDO_VREF_SET, reg);
	regmap_write(regmap, GFX_LDO_VREF_SET, reg | UPDATE_VREF);
	regmap_read(regmap, GFX_LDO_VREF_SET, &reg);
	regmap_write(regmap, GFX_LDO_VREF_SET, reg & ~UPDATE_VREF);
	regmap_read(regmap, GFX_LDO_VREF_SET, &reg);
}

static __maybe_unused void gpucc_sdm660_gfx_ldo_bhs(struct regmap *regmap)
{
	regmap_update_bits(regmap, GFX_LDO_PWRSWITCH_CTRL, LDO_UNDER_SW_CTRL,
			   LDO_UNDER_SW_CTRL);
	regmap_update_bits(regmap, GFX_LDO_PWRSWITCH_CTRL, PWR_SRC_SEL_LDO, 0);
	regmap_update_bits(regmap, GFX_LDO_PWRSWITCH_CTRL,
			   BHS_EN_FEW | BHS_EN_REST, 0);
	regmap_update_bits(regmap, GFX_LDO_PWRSWITCH_CTRL, BHS_UNDER_SW_CTL, 0);
}

static __maybe_unused int gpucc_sdm660_gfx_ldo_ldo(struct device *dev, struct regmap *regmap,
				    unsigned int uv)
{
	unsigned int ctl, status;
	int i;

	regmap_read(regmap, GFX_LDO_PWRSWITCH_CTRL, &ctl);
	dev_info(dev, "gfx ldo ldo: start ctrl=%#x\n", ctl);

	/* CPR bypass, fake GDSC ack, select the LDO, keep BHS alive. */
	regmap_update_bits(regmap, GFX_LDO_PWRSWITCH_CTRL,
			   CPR_BYPASS_IN_LDO_MODE, CPR_BYPASS_IN_LDO_MODE);
	regmap_update_bits(regmap, GFX_LDO_PWRSWITCH_CTRL,
			   ACK_SW_OVR, ACK_SW_OVR);
	regmap_update_bits(regmap, GFX_LDO_PWRSWITCH_CTRL,
			   PWR_SRC_SEL_LDO, PWR_SRC_SEL_LDO);
	regmap_update_bits(regmap, GFX_LDO_PWRSWITCH_CTRL,
			   BHS_EN_FEW, BHS_EN_FEW);
	regmap_update_bits(regmap, GFX_LDO_PWRSWITCH_CTRL,
			   BHS_EN_REST, BHS_EN_REST);
	regmap_update_bits(regmap, GFX_LDO_PWRSWITCH_CTRL,
			   BHS_UNDER_SW_CTL, BHS_UNDER_SW_CTL);
	regmap_update_bits(regmap, GFX_LDO_PWRSWITCH_CTRL,
			   LDO_UNDER_SW_CTRL, LDO_UNDER_SW_CTRL);
	regmap_update_bits(regmap, GFX_LDO_PWRSWITCH_CTRL,
			   LDO_PREON_SW_OVR, LDO_PREON_SW_OVR);
	regmap_update_bits(regmap, GFX_LDO_PWRSWITCH_CTRL,
			   LDO_BYPASS, LDO_BYPASS);
	regmap_update_bits(regmap, GFX_LDO_PWRSWITCH_CTRL, LDO_PDN, 0);

	gpucc_sdm660_ldo_set_vref(regmap, uv);

	for (i = 0; i < 50; i++) {
		regmap_read(regmap, GFX_LDO_PWRSWITCH_STATUS, &status);
		if (status & (LDO_VREF_SETTLED | LDO_READY))
			break;
		udelay(10);
	}
	if (!(status & (LDO_VREF_SETTLED | LDO_READY))) {
		dev_err(dev, "gfx ldo ldo: vref not settled, status=%#x\n",
			status);
		return -ETIMEDOUT;
	}
	dev_info(dev, "gfx ldo ldo: vref settled, status=%#x\n", status);

	/* Power down BHS, then hand the LDO to the GX GDSC. */
	regmap_update_bits(regmap, GFX_LDO_PWRSWITCH_CTRL, BHS_EN_FEW, 0);
	regmap_update_bits(regmap, GFX_LDO_PWRSWITCH_CTRL, BHS_EN_REST, 0);
	for (i = 0; i < 50; i++) {
		regmap_read(regmap, GFX_LDO_PWRSWITCH_STATUS, &status);
		if (!(status & BHS_EN_REST_ACK))
			break;
		udelay(10);
	}
	regmap_update_bits(regmap, GFX_LDO_PWRSWITCH_CTRL, LDO_BYPASS, 0);
	regmap_update_bits(regmap, GFX_LDO_PWRSWITCH_CTRL, ACK_SW_OVR, 0);
	regmap_update_bits(regmap, GFX_LDO_PWRSWITCH_CTRL,
			   LDO_UNDER_SW_CTRL, 0);

	regmap_read(regmap, GFX_LDO_PWRSWITCH_CTRL, &ctl);
	regmap_read(regmap, GFX_LDO_PWRSWITCH_STATUS, &status);
	dev_info(dev, "gfx ldo ldo: done ctrl=%#x status=%#x\n", ctl, status);
	return 0;
}

static int gpucc_sdm660_probe(struct platform_device *pdev)
{
	struct regmap *regmap;
	u32 ldo_ctl, ldo_status;
	const struct alpha_pll_config gpu_pll_config = {
		.config_ctl_val = 0x4001055b,
		.alpha = 0xaaaaab00,
		.alpha_en_mask = BIT(24),
		.vco_val = 0x2 << 20,
		.vco_mask = 0x3 << 20,
		.main_output_mask = 0x1,
		/*
		 * PLL_USER_CTL bits 11:8 are the main output's post-divider;
		 * the frequency tables assume both PLLs divide by 1 there.
		 */
		.post_div_mask = GENMASK(11, 8),
		.post_div_val = 0,
		.l = 0x29,
		.alpha_hi = 0xaa,
	};

	/* SDM630 uses slightly different frequency table */
	if (of_device_is_compatible(pdev->dev.of_node, "qcom,gpucc-sdm630"))
		gfx3d_clk_src.rcg.freq_tbl = ftbl_gfx3d_clk_src_630;

	regmap = qcom_cc_map(pdev, &gpucc_sdm660_desc);
	if (IS_ERR(regmap))
		return PTR_ERR(regmap);

	/* Apply initial 800 MHz configuration for both GPU PLLs */
	clk_alpha_pll_configure(&gpu_pll0_pll_out_main, regmap, &gpu_pll_config);
	clk_alpha_pll_configure(&gpu_pll1_pll_out_main, regmap, &gpu_pll_config);

	regmap_read(regmap, GFX_LDO_PWRSWITCH_CTRL, &ldo_ctl);
	regmap_read(regmap, GFX_LDO_PWRSWITCH_STATUS, &ldo_status);
	dev_info(&pdev->dev, "gfx ldo before: ctrl=%#x status=%#x\n",
		 ldo_ctl, ldo_status);

	/*
	 * Downstream msm_gfx_ldo_init(): deassert the LDO clamp and let the CPR
	 * auto-bypass control the analog block, then load the SDM660 LDO
	 * configuration.  Do NOT touch the voltage table: there is no CPR4
	 * driver here and a stale open-loop target collapses the GX rail.
	 */
	regmap_update_bits(regmap, GFX_LDO_PWRSWITCH_CTRL,
			   LDO_CLAMP_IO | EN_LDOAP_CTRL_CPR,
			   EN_LDOAP_CTRL_CPR);

	regmap_write(regmap, GFX_LDO_ATEST, 0x00000080);
	regmap_write(regmap, GFX_LDO_CFG0, 0x0100a600);
	regmap_write(regmap, GFX_LDO_CFG1, 0x000000a0);
	regmap_write(regmap, GFX_LDO_CFG2, 0x0000c3fe);
	regmap_write(regmap, GFX_LDO_LD_DATA, 0x00000000);
	regmap_write(regmap, GFX_LDO_VREF_TEST, 0x00401100);
	regmap_write(regmap, GFX_LDO_REF_CURRENT_X1, 0x00000230);
	regmap_write(regmap, GFX_LDO_REF_CURRENT_X2, 0x00000048);
	regmap_write(regmap, GFX_LDO_ADC_CTL, 0x00000000);
	/* flush the posted writes before the power switch sequencing */
	regmap_read(regmap, GFX_LDO_ADC_CTL, &ldo_ctl);

	/*
	 * exp43: LDO mode hung the system shortly after boot (exp41 and exp42
	 * both died before the graphics stack came up).  Go back to the BHS
	 * setup that survived exp30/exp38 and test the GPU bus on demand from
	 * userspace instead of at SurfaceFlinger time.
	 */

	regmap_read(regmap, GFX_LDO_PWRSWITCH_CTRL, &ldo_ctl);
	regmap_read(regmap, GFX_LDO_PWRSWITCH_STATUS, &ldo_status);
	dev_info(&pdev->dev, "gfx ldo after: ctrl=%#x status=%#x\n",
		 ldo_ctl, ldo_status);

	/*
	 * The GX GDSC only powers up with the GFX3D root clock running
	 * (qcom,force-enable-root-clk downstream).  Keep the RCG root enabled;
	 * KGSL still gates the branch clock itself.
	 */
	regmap_update_bits(regmap, GFX3D_CMD_RCGR, RCG_ROOT_EN, RCG_ROOT_EN);

	dev_info(&pdev->dev, "whyred-exp30 gpucc probe\n");
	gpucc_sdm660_dump(&pdev->dev, regmap, "probe");

	/* exp29: periodic GPUCC dumps, including after KGSL start. */
	gpucc_dump_dev = &pdev->dev;
	gpucc_dump_regmap = regmap;
	gpucc_dump_idx = 0;
	INIT_DELAYED_WORK(&gpucc_dump_work, gpucc_dump_work_fn);
	schedule_delayed_work(&gpucc_dump_work,
			      msecs_to_jiffies(gpucc_dump_delays[0]));

	return qcom_cc_really_probe(&pdev->dev, &gpucc_sdm660_desc, regmap);
}

static struct platform_driver gpucc_sdm660_driver = {
	.probe		= gpucc_sdm660_probe,
	.driver		= {
		.name	= "gpucc-sdm660",
		.of_match_table = gpucc_sdm660_match_table,
	},
};
module_platform_driver(gpucc_sdm660_driver);

MODULE_DESCRIPTION("Qualcomm SDM630/SDM660 GPUCC Driver");
MODULE_LICENSE("GPL v2");
