// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2015 Free Electrons
 * Copyright (C) 2015 NextThing Co
 *
 * Maxime Ripard <maxime.ripard@free-electrons.com>
 */

#include <linux/clk.h>
#include <linux/component.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/nvmem-consumer.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/reset.h>

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_encoder.h>
#include <drm/drm_of.h>
#include <drm/drm_panel.h>
#include <drm/drm_print.h>
#include <drm/drm_probe_helper.h>

#include "sun4i_crtc.h"
#include "sun4i_drv.h"
#include "sunxi_engine.h"

#define SUN4I_TVE_EN_REG		0x000
#define SUN4I_TVE_EN_DAC_MAP_MASK		GENMASK(19, 4)
#define SUN4I_TVE_EN_DAC_MAP(dac, out)		(((out) & 0xf) << (dac + 1) * 4)
#define SUN4I_TVE_EN_ENABLE			BIT(0)

#define SUN4I_TVE_CFG0_REG		0x004
#define SUN4I_TVE_CFG0_DAC_CONTROL_54M		BIT(26)
#define SUN4I_TVE_CFG0_CORE_DATAPATH_54M	BIT(25)
#define SUN4I_TVE_CFG0_CORE_CONTROL_54M		BIT(24)
#define SUN4I_TVE_CFG0_YC_EN			BIT(17)
#define SUN4I_TVE_CFG0_COMP_EN			BIT(16)
#define SUN4I_TVE_CFG0_RES(x)			((x) & 0xf)
#define SUN4I_TVE_CFG0_RES_480i			SUN4I_TVE_CFG0_RES(0)
#define SUN4I_TVE_CFG0_RES_576i			SUN4I_TVE_CFG0_RES(1)

#define SUN4I_TVE_DAC0_REG		0x008
#define SUN4I_TVE_DAC0_CLOCK_INVERT		BIT(24)
#define SUN4I_TVE_DAC0_LUMA(x)			(((x) & 3) << 20)
#define SUN4I_TVE_DAC0_LUMA_0_4			SUN4I_TVE_DAC0_LUMA(3)
#define SUN4I_TVE_DAC0_CHROMA(x)		(((x) & 3) << 18)
#define SUN4I_TVE_DAC0_CHROMA_0_75		SUN4I_TVE_DAC0_CHROMA(3)
#define SUN4I_TVE_DAC0_INTERNAL_DAC(x)		(((x) & 3) << 16)
#define SUN4I_TVE_DAC0_INTERNAL_DAC_37_5_OHMS	SUN4I_TVE_DAC0_INTERNAL_DAC(3)
#define SUN4I_TVE_DAC0_DAC_EN(dac)		BIT(dac)

#define SUN4I_TVE_NOTCH_REG		0x00c
#define SUN4I_TVE_NOTCH_DAC0_TO_DAC_DLY(dac, x)	((4 - (x)) << (dac * 3))

#define SUN4I_TVE_CHROMA_FREQ_REG	0x010

#define SUN4I_TVE_PORCH_REG		0x014
#define SUN4I_TVE_PORCH_BACK(x)			((x) << 16)
#define SUN4I_TVE_PORCH_FRONT(x)		(x)

#define SUN4I_TVE_LINE_REG		0x01c
#define SUN4I_TVE_LINE_FIRST(x)			((x) << 16)
#define SUN4I_TVE_LINE_NUMBER(x)		(x)

#define SUN4I_TVE_LEVEL_REG		0x020
#define SUN4I_TVE_LEVEL_BLANK(x)		((x) << 16)
#define SUN4I_TVE_LEVEL_BLACK(x)		(x)

#define SUN4I_TVE_DAC1_REG		0x024
#define SUN4I_TVE_DAC1_AMPLITUDE(dac, x)	((x) << (dac * 8))

#define SUN4I_TVE_DETECT_EN_REG		0x030
#define SUN4I_TVE_DETECT_EN_DAC(dac)		BIT(dac)

#define SUN4I_TVE_DETECT_STA_REG	0x038
#define SUN4I_TVE_DETECT_STA_DAC(dac, sta)	(((sta) >> ((dac) * 8)) & 3)
#define SUN4I_TVE_DETECT_STA_UNCONNECTED		0
#define SUN4I_TVE_DETECT_STA_CONNECTED			1
#define SUN4I_TVE_DETECT_STA_GROUND			3

#define SUN4I_TVE_DETECT_DEBOUNCE_REG	0x03c
#define SUN4I_TVE_DETECT_DEBOUNCE_DAC(dac, x)	((x) << ((dac) * 8))

#define SUN4I_TVE_DETECT_PULSE_REG	0x0f8
#define SUN4I_TVE_DETECT_PULSE_AMPLITUDE(x)	(x)

/* in cycles of a 32 kHz clock */
#define SUN4I_TVE_DETECT_TIMING_REG	0x0fc
#define SUN4I_TVE_DETECT_TIMING_PERIOD(x)	((x) << 16)
#define SUN4I_TVE_DETECT_TIMING_START(x)	(x)

#define SUN4I_TVE_VSYNC_NUM_REG		0x104
#define SUN4I_TVE_VSYNC_NUM_6_EQ_PULSES		BIT(0)

#define SUN4I_TVE_NOTCH_FREQ_REG	0x108
#define SUN4I_TVE_NOTCH_FREQ_3_58_MHZ		2
#define SUN4I_TVE_NOTCH_FREQ_4_43_MHZ		5

#define SUN4I_TVE_CB_CR_LVL_REG		0x10c
#define SUN4I_TVE_CB_CR_LVL_CR_BURST(x)		((x) << 8)
#define SUN4I_TVE_CB_CR_LVL_CB_BURST(x)		(x)

#define SUN4I_TVE_TINT_BURST_PHASE_REG	0x110
#define SUN4I_TVE_TINT_BURST_PHASE_CHROMA(x)	(x)

#define SUN4I_TVE_BURST_WIDTH_REG	0x114
#define SUN4I_TVE_BURST_WIDTH_BREEZEWAY(x)	((x) << 16)
#define SUN4I_TVE_BURST_WIDTH_BURST_WIDTH(x)	((x) << 8)
#define SUN4I_TVE_BURST_WIDTH_HSYNC_WIDTH(x)	(x)

#define SUN4I_TVE_CB_CR_GAIN_REG	0x118
#define SUN4I_TVE_CB_CR_GAIN_CR(x)		((x) << 8)
#define SUN4I_TVE_CB_CR_GAIN_CB(x)		(x)

#define SUN4I_TVE_SYNC_VBI_REG		0x11c
#define SUN4I_TVE_SYNC_VBI_SYNC(x)		((x) << 16)
#define SUN4I_TVE_SYNC_VBI_VBLANK(x)		(x)

#define SUN4I_TVE_ACTIVE_LINE_REG	0x124
#define SUN4I_TVE_ACTIVE_LINE(x)		(x)

#define SUN4I_TVE_CHROMA_REG		0x128
#define SUN4I_TVE_CHROMA_COMP_GAIN(x)		((x) & 3)
#define SUN4I_TVE_CHROMA_COMP_GAIN_100		SUN4I_TVE_CHROMA_COMP_GAIN(0)
#define SUN4I_TVE_CHROMA_COMP_GAIN_50		SUN4I_TVE_CHROMA_COMP_GAIN(2)

#define SUN4I_TVE_12C_REG		0x12c
#define SUN4I_TVE_12C_NOTCH_WIDTH_WIDE		BIT(8)
#define SUN4I_TVE_12C_COMP_YUV_EN		BIT(0)

#define SUN4I_TVE_RESYNC_REG		0x130
#define SUN4I_TVE_RESYNC_FIELD			BIT(31)
#define SUN4I_TVE_RESYNC_LINE(x)		((x) << 16)
#define SUN4I_TVE_RESYNC_PIXEL(x)		(x)

#define SUN4I_TVE_SLAVE_REG		0x134

#define SUN4I_TVE_WSS_DATA2_REG		0x244

/*
 * D1/T113 (and H616): the DAC moved out of the encoder into a TVE_TOP block
 * that routes it and holds its enable, bias and calibration. The encoder's
 * own register 0x000 lost the DAC map and gained the output upsampler.
 */
#define SUN20I_TVE_EN_CLK_GATE			BIT(31)
#define SUN20I_TVE_EN_UPSAMPLE_216M		(3 << 20)

#define SUN20I_TVE_TOP_DAC_MAP_REG	0x020
#define SUN20I_TVE_TOP_DAC_MAP_TVE0		1
#define SUN20I_TVE_TOP_DAC_CFG0_REG	0x028
#define SUN20I_TVE_TOP_DAC_CFG0_CLK_INVERT	BIT(31)
#define SUN20I_TVE_TOP_DAC_CFG0_CALI_IN(x)	(((x) & 0x3ff) << 16)
#define SUN20I_TVE_TOP_DAC_CFG0_LOW_BIAS(x)	((x) << 12)
#define SUN20I_TVE_TOP_DAC_CFG0_BIAS_EXT	BIT(9)
#define SUN20I_TVE_TOP_DAC_CFG0_DAC_EN		BIT(0)
#define SUN20I_TVE_TOP_DAC_CFG1_REG	0x02c
#define SUN20I_TVE_TOP_DAC_CFG2_REG	0x030

/* Allwinner's DAC calibration when the efuse holds none */
#define SUN20I_TVE_DAC_CAL_DEFAULT	625

/* The encoder runs at 216 MHz and feeds TCON TV a 27 MHz pixel clock */
#define SUN20I_TVE_CLK_RATE		216000000

struct color_gains {
	u16	cb;
	u16	cr;
};

struct burst_levels {
	u16	cb;
	u16	cr;
};

struct video_levels {
	u16	black;
	u16	blank;
};

struct resync_parameters {
	bool	field;
	u16	line;
	u16	pixel;
};

struct tv_mode {
	char		*name;

	unsigned int	tv_mode;

	u32		mode;
	u32		chroma_freq;
	u16		lines;
	u8		notch_freq;
	u16		back_porch;
	u16		front_porch;
	u16		vblank_level;

	bool		yc_en;
	bool		dac3_en;
	bool		dac_bit25_en;

	const struct color_gains	*color_gains;
	const struct burst_levels	*burst_levels;
	const struct video_levels	*video_levels;
	const struct resync_parameters	*resync_params;
};

struct sun4i_tv_quirks {
	/* DAC0 bits the composite output needs, whatever the standard */
	u32	dac0_bits;
	/* gain of the chroma in the composite signal */
	u32	comp_chroma_gain;
	/* replaces pal_color_gains, if set */
	const struct color_gains	*pal_color_gains;
	/* TVE_TOP DAC block and Allwinner's register tables (D1/T113) */
	bool			has_top;
	/* amplitude of the DAC's load detection pulses (D1/T113) */
	u32			detect_pulse;
	/*
	 * The DAC compares the picture itself, so there is a result only
	 * while the output is on (F1C100s)
	 */
	bool			detect_on_output;
};

struct sun4i_tv {
	struct drm_connector	connector;
	struct drm_encoder	encoder;

	const struct sun4i_tv_quirks	*quirks;

	struct clk		*clk;
	struct clk		*bus_clk;
	struct clk		*top_clk;
	struct regmap		*regs;
	void __iomem		*top;
	struct reset_control	*reset;
	u32			dac_cal;
	/* jiffies from which the load detection has a result */
	unsigned long		detect_valid;
	bool			enabled;

	struct sun4i_drv	*drv;
};

static const struct video_levels ntsc_video_levels = {
	.black = 282,	.blank = 240,
};

static const struct video_levels pal_video_levels = {
	.black = 252,	.blank = 252,
};

/* the 525-line blanking level, without NTSC's setup */
static const struct video_levels no_setup_525_video_levels = {
	.black = 240,	.blank = 240,
};

static const struct burst_levels ntsc_burst_levels = {
	.cb = 79,	.cr = 0,
};

static const struct burst_levels pal_burst_levels = {
	.cb = 40,	.cr = 40,
};

/* no burst, so that a colour TV shows a monochrome signal as such */
static const struct burst_levels mono_burst_levels = {
	.cb = 0,	.cr = 0,
};

static const struct color_gains ntsc_color_gains = {
	.cb = 160,	.cr = 160,
};

static const struct color_gains pal_color_gains = {
	.cb = 224,	.cr = 224,
};

static const struct color_gains mono_color_gains = {
	.cb = 0,	.cr = 0,
};

/* PAL as a Raspberry Pi 5 makes it, through the F1C200s TV decoder */
static const struct color_gains suniv_f1c100s_pal_color_gains = {
	.cb = 180,	.cr = 180,
};

static const struct resync_parameters ntsc_resync_parameters = {
	.field = false,	.line = 14,	.pixel = 12,
};

static const struct resync_parameters pal_resync_parameters = {
	.field = true,	.line = 13,	.pixel = 12,
};

static const struct tv_mode tv_modes[] = {
	{
		.tv_mode	= DRM_MODE_TV_MODE_NTSC,
		.mode		= SUN4I_TVE_CFG0_RES_480i,
		.chroma_freq	= 0x21f07c1f,
		.lines		= 525,
		.notch_freq	= SUN4I_TVE_NOTCH_FREQ_3_58_MHZ,
		.yc_en		= true,
		.dac3_en	= true,
		.dac_bit25_en	= true,

		.back_porch	= 118,
		.front_porch	= 32,

		.vblank_level	= 240,

		.color_gains	= &ntsc_color_gains,
		.burst_levels	= &ntsc_burst_levels,
		.video_levels	= &ntsc_video_levels,
		.resync_params	= &ntsc_resync_parameters,
	},
	{
		.tv_mode	= DRM_MODE_TV_MODE_NTSC_443,
		.mode		= SUN4I_TVE_CFG0_RES_480i,
		.chroma_freq	= 0x2a098acb,
		.lines		= 525,
		.notch_freq	= SUN4I_TVE_NOTCH_FREQ_4_43_MHZ,
		.yc_en		= true,
		.dac3_en	= true,
		.dac_bit25_en	= true,

		.back_porch	= 118,
		.front_porch	= 32,

		.vblank_level	= 240,

		.color_gains	= &ntsc_color_gains,
		.burst_levels	= &ntsc_burst_levels,
		.video_levels	= &ntsc_video_levels,
		.resync_params	= &ntsc_resync_parameters,
	},
	{
		/* the PAL mode, with the 525-line timing and levels */
		.tv_mode	= DRM_MODE_TV_MODE_PAL_M,
		.mode		= SUN4I_TVE_CFG0_RES_576i,
		.chroma_freq	= 0x21e6efe3,
		.lines		= 525,
		.notch_freq	= SUN4I_TVE_NOTCH_FREQ_3_58_MHZ,

		.back_porch	= 118,
		.front_porch	= 32,

		.vblank_level	= 240,

		.color_gains	= &pal_color_gains,
		.burst_levels	= &pal_burst_levels,
		.video_levels	= &ntsc_video_levels,
		.resync_params	= &ntsc_resync_parameters,
	},
	{
		.tv_mode	= DRM_MODE_TV_MODE_PAL_N,
		.mode		= SUN4I_TVE_CFG0_RES_576i,
		.chroma_freq	= 0x21f69446,
		.lines		= 625,
		.notch_freq	= SUN4I_TVE_NOTCH_FREQ_3_58_MHZ,

		.back_porch	= 138,
		.front_porch	= 24,

		.vblank_level	= 252,

		.color_gains	= &pal_color_gains,
		.burst_levels	= &pal_burst_levels,
		.video_levels	= &pal_video_levels,
		.resync_params	= &pal_resync_parameters,
	},
	{
		.tv_mode	= DRM_MODE_TV_MODE_PAL,
		.mode		= SUN4I_TVE_CFG0_RES_576i,
		.chroma_freq	= 0x2a098acb,
		.lines		= 625,
		.notch_freq	= SUN4I_TVE_NOTCH_FREQ_4_43_MHZ,

		.back_porch	= 138,
		.front_porch	= 24,

		.vblank_level	= 252,

		.color_gains	= &pal_color_gains,
		.burst_levels	= &pal_burst_levels,
		.video_levels	= &pal_video_levels,
		.resync_params	= &pal_resync_parameters,
	},
	{
		/* PAL-60: PAL with the 525-line timing, as PAL-M */
		.tv_mode	= DRM_MODE_TV_MODE_PAL,
		.mode		= SUN4I_TVE_CFG0_RES_576i,
		.chroma_freq	= 0x2a098acb,
		.lines		= 525,
		.notch_freq	= SUN4I_TVE_NOTCH_FREQ_4_43_MHZ,

		.back_porch	= 118,
		.front_porch	= 32,

		.vblank_level	= 240,

		.color_gains	= &pal_color_gains,
		.burst_levels	= &pal_burst_levels,
		.video_levels	= &no_setup_525_video_levels,
		.resync_params	= &ntsc_resync_parameters,
	},	{
		/*
		 * Monochrome: the luma of NTSC, without its setup, or of
		 * PAL below. The subcarrier runs, but nothing is on it.
		 */
		.tv_mode	= DRM_MODE_TV_MODE_MONOCHROME,
		.mode		= SUN4I_TVE_CFG0_RES_480i,
		.chroma_freq	= 0x21f07c1f,
		.lines		= 525,
		.notch_freq	= SUN4I_TVE_NOTCH_FREQ_3_58_MHZ,
		.yc_en		= true,
		.dac3_en	= true,
		.dac_bit25_en	= true,

		.back_porch	= 118,
		.front_porch	= 32,

		.vblank_level	= 240,

		.color_gains	= &mono_color_gains,
		.burst_levels	= &mono_burst_levels,
		.video_levels	= &no_setup_525_video_levels,
		.resync_params	= &ntsc_resync_parameters,
	},
	{
		.tv_mode	= DRM_MODE_TV_MODE_MONOCHROME,
		.mode		= SUN4I_TVE_CFG0_RES_576i,
		.chroma_freq	= 0x2a098acb,
		.lines		= 625,
		.notch_freq	= SUN4I_TVE_NOTCH_FREQ_4_43_MHZ,

		.back_porch	= 138,
		.front_porch	= 24,

		.vblank_level	= 252,

		.color_gains	= &mono_color_gains,
		.burst_levels	= &mono_burst_levels,
		.video_levels	= &pal_video_levels,
		.resync_params	= &pal_resync_parameters,
	},

};

/*
 * Allwinner's D1/T113 encoder settings (BSP de_tve_sun8iw11.c, which the
 * vendor kernel builds for sun8iw20), final values in the order written.
 */
static const struct reg_sequence sun20i_d1_tve_pal[] = {
	{ 0x004, 0x07070001 }, { 0x008, 0x00000000 }, { 0x00c, 0x02004000 },
	{ 0x010, 0x2a098acb }, { 0x018, 0x00000016 }, { 0x01c, 0x00160271 },
	{ 0x020, 0x00fc00fc }, { 0x100, 0x00000000 }, { 0x104, 0x00000001 },
	{ 0x108, 0x00000005 }, { 0x10c, 0x00002929 }, { 0x110, 0x00000000 },
	{ 0x114, 0x0016447e }, { 0x118, 0x0000a8a8 }, { 0x11c, 0x001000fc },
	{ 0x124, 0x000005a0 }, { 0x128, 0x00010000 }, { 0x12c, 0x00000101 },
	{ 0x134, 0x00000000 }, { 0x138, 0x00000000 }, { 0x13c, 0x00000000 },
	{ 0x3a0, 0x00030001 }, { 0x0f8, 0x00000200 }, { 0x120, 0x01e80320 },
	{ 0x014, 0x00820020 }, { 0x130, 0x20050013 }, { 0x380, 0x00000300 },
};

static const struct reg_sequence sun20i_d1_tve_ntsc[] = {
	{ 0x004, 0x07070000 }, { 0x008, 0x00000000 }, { 0x00c, 0x02004000 },
	{ 0x010, 0x21f07c1f }, { 0x014, 0x00760020 }, { 0x018, 0x00000016 },
	{ 0x01c, 0x0016020d }, { 0x020, 0x00f000f0 }, { 0x100, 0x00000001 },
	{ 0x104, 0x00000000 }, { 0x108, 0x00000002 }, { 0x10c, 0x0000004f },
	{ 0x110, 0x00000000 }, { 0x114, 0x0016447e }, { 0x118, 0x0000a0a0 },
	{ 0x11c, 0x001000f0 }, { 0x124, 0x000005a0 }, { 0x128, 0x00000000 },
	{ 0x12c, 0x00000101 }, { 0x134, 0x00000000 }, { 0x138, 0x00000000 },
	{ 0x13c, 0x00000001 }, { 0x0f8, 0x00000200 }, { 0x120, 0x01e80320 },
	{ 0x130, 0x20050364 }, { 0x380, 0x00000300 },
};

/*
 * The D1/T113 encoder takes a progressive frame at 27 MHz (twice the line
 * rate of the analog signal) and interlaces it itself. These are the
 * vendor's TCON timings for it; userspace keeps seeing the 576i/480i mode.
 */
static const struct drm_display_mode sun20i_d1_tv_pal_mode = {
	DRM_MODE("720x576", DRM_MODE_TYPE_DRIVER, 27000,
		 720, 732, 796, 864, 0, 576, 581, 586, 625, 0,
		 DRM_MODE_FLAG_NHSYNC | DRM_MODE_FLAG_NVSYNC),
};

static const struct drm_display_mode sun20i_d1_tv_ntsc_mode = {
	DRM_MODE("720x480", DRM_MODE_TYPE_DRIVER, 27000,
		 720, 736, 798, 858, 0, 480, 489, 495, 525, 0,
		 DRM_MODE_FLAG_NHSYNC | DRM_MODE_FLAG_NVSYNC),
};

static inline struct sun4i_tv *
drm_encoder_to_sun4i_tv(struct drm_encoder *encoder)
{
	return container_of(encoder, struct sun4i_tv,
			    encoder);
}

static inline struct sun4i_tv *
drm_connector_to_sun4i_tv(struct drm_connector *connector)
{
	return container_of(connector, struct sun4i_tv, connector);
}

static const struct tv_mode *
sun4i_tv_find_tv_by_mode(unsigned int mode,
			 const struct drm_display_mode *display_mode)
{
	int i;

	/* by the lines too: PAL and monochrome come with 625 lines, or 525 */
	for (i = 0; i < ARRAY_SIZE(tv_modes); i++) {
		const struct tv_mode *tv_mode = &tv_modes[i];
		unsigned int lines = tv_mode->lines;

		if (!(display_mode->flags & DRM_MODE_FLAG_INTERLACE))
			lines /= 2;
		if (tv_mode->tv_mode == mode && display_mode->vtotal == lines)
			return tv_mode;
	}

	return NULL;
}

static void sun4i_tv_disable(struct drm_encoder *encoder,
			    struct drm_atomic_commit *state)
{
	struct sun4i_tv *tv = drm_encoder_to_sun4i_tv(encoder);
	struct sun4i_crtc *crtc = drm_crtc_to_sun4i_crtc(encoder->crtc);

	DRM_DEBUG_DRIVER("Disabling the TV Output\n");

	WRITE_ONCE(tv->enabled, false);

	if (tv->quirks->has_top) {
		regmap_update_bits(tv->regs, SUN4I_TVE_EN_REG,
				   SUN20I_TVE_EN_CLK_GATE | SUN4I_TVE_EN_ENABLE,
				   0);
		writel(readl(tv->top + SUN20I_TVE_TOP_DAC_CFG0_REG) &
		       ~SUN20I_TVE_TOP_DAC_CFG0_DAC_EN,
		       tv->top + SUN20I_TVE_TOP_DAC_CFG0_REG);
		sunxi_engine_disable_color_correction(crtc->engine);
		return;
	}

	regmap_update_bits(tv->regs, SUN4I_TVE_EN_REG,
			   SUN4I_TVE_EN_ENABLE,
			   0);

	sunxi_engine_disable_color_correction(crtc->engine);
}

static void sun20i_d1_tv_enable(struct sun4i_tv *tv,
				const struct tv_mode *tv_mode,
				const struct drm_display_mode *timing,
				struct sun4i_crtc *crtc)
{
	bool pal = tv_mode->lines == 625;

	regmap_multi_reg_write(tv->regs,
			       pal ? sun20i_d1_tve_pal : sun20i_d1_tve_ntsc,
			       pal ? ARRAY_SIZE(sun20i_d1_tve_pal) :
				     ARRAY_SIZE(sun20i_d1_tve_ntsc));

	/* neither table has a setup, so the colour is all that differs */
	if (tv_mode->tv_mode == DRM_MODE_TV_MODE_MONOCHROME) {
		regmap_write(tv->regs, SUN4I_TVE_CB_CR_LVL_REG,
			     SUN4I_TVE_CB_CR_LVL_CB_BURST(tv_mode->burst_levels->cb) |
			     SUN4I_TVE_CB_CR_LVL_CR_BURST(tv_mode->burst_levels->cr));
		regmap_write(tv->regs, SUN4I_TVE_CB_CR_GAIN_REG,
			     SUN4I_TVE_CB_CR_GAIN_CB(tv_mode->color_gains->cb) |
			     SUN4I_TVE_CB_CR_GAIN_CR(tv_mode->color_gains->cr));
	}

	/* lines per frame: 525/625 interlaced, 524/624 for 240p/288p */
	regmap_update_bits(tv->regs, SUN4I_TVE_LINE_REG, GENMASK(10, 0),
			   SUN4I_TVE_LINE_NUMBER(timing->vtotal));

	/* the encoder takes YCbCr: the mixer converts on its way out */
	sunxi_engine_apply_color_correction(crtc->engine);

	writel(readl(tv->top + SUN20I_TVE_TOP_DAC_CFG0_REG) |
	       SUN20I_TVE_TOP_DAC_CFG0_DAC_EN,
	       tv->top + SUN20I_TVE_TOP_DAC_CFG0_REG);

	/* 216 MHz upsampler, then the clock gate bit and the encoder */
	regmap_write(tv->regs, SUN4I_TVE_EN_REG, SUN20I_TVE_EN_UPSAMPLE_216M);
	regmap_update_bits(tv->regs, SUN4I_TVE_EN_REG,
			   SUN20I_TVE_EN_CLK_GATE, SUN20I_TVE_EN_CLK_GATE);
	regmap_update_bits(tv->regs, SUN4I_TVE_EN_REG,
			   SUN4I_TVE_EN_ENABLE, SUN4I_TVE_EN_ENABLE);
}

static void sun4i_tv_enable(struct drm_encoder *encoder,
			    struct drm_atomic_commit *state)
{
	struct sun4i_tv *tv = drm_encoder_to_sun4i_tv(encoder);
	struct sun4i_crtc *crtc = drm_crtc_to_sun4i_crtc(encoder->crtc);
	struct drm_crtc_state *crtc_state =
		drm_atomic_get_new_crtc_state(state, encoder->crtc);
	struct drm_display_mode *mode = &crtc_state->mode;
	struct drm_connector *connector = &tv->connector;
	struct drm_connector_state *conn_state =
		drm_atomic_get_new_connector_state(state, connector);
	const struct tv_mode *tv_mode =
		sun4i_tv_find_tv_by_mode(conn_state->tv.mode, mode);
	const struct color_gains *color_gains = tv_mode->color_gains;

	if (color_gains == &pal_color_gains && tv->quirks->pal_color_gains)
		color_gains = tv->quirks->pal_color_gains;

	DRM_DEBUG_DRIVER("Enabling the TV Output\n");

	if (tv->quirks->has_top) {
		sun20i_d1_tv_enable(tv, tv_mode, &crtc_state->adjusted_mode,
				    crtc);
		return;
	}

	/* Enable and map the DAC to the output */
	regmap_update_bits(tv->regs, SUN4I_TVE_EN_REG,
			   SUN4I_TVE_EN_DAC_MAP_MASK,
			   SUN4I_TVE_EN_DAC_MAP(0, 1) |
			   SUN4I_TVE_EN_DAC_MAP(1, 2) |
			   SUN4I_TVE_EN_DAC_MAP(2, 3) |
			   SUN4I_TVE_EN_DAC_MAP(3, 4));

	/* Set PAL settings */
	regmap_write(tv->regs, SUN4I_TVE_CFG0_REG,
		     tv_mode->mode |
		     (tv_mode->yc_en ? SUN4I_TVE_CFG0_YC_EN : 0) |
		     SUN4I_TVE_CFG0_COMP_EN |
		     SUN4I_TVE_CFG0_DAC_CONTROL_54M |
		     SUN4I_TVE_CFG0_CORE_DATAPATH_54M |
		     SUN4I_TVE_CFG0_CORE_CONTROL_54M);

	/*
	 * The standard sets the number of equalising pulses and the luma
	 * notch, which follow the line count and the subcarrier: the PAL
	 * mode with 525 lines, the NTSC mode with a 4.43 MHz subcarrier.
	 */
	regmap_write(tv->regs, SUN4I_TVE_VSYNC_NUM_REG,
		     tv_mode->lines == 625 ? SUN4I_TVE_VSYNC_NUM_6_EQ_PULSES : 0);
	regmap_write(tv->regs, SUN4I_TVE_NOTCH_FREQ_REG, tv_mode->notch_freq);

	/* Configure the DAC for a composite output */
	regmap_write(tv->regs, SUN4I_TVE_DAC0_REG,
		     SUN4I_TVE_DAC0_DAC_EN(0) |
		     (tv_mode->dac3_en ? SUN4I_TVE_DAC0_DAC_EN(3) : 0) |
		     SUN4I_TVE_DAC0_INTERNAL_DAC_37_5_OHMS |
		     SUN4I_TVE_DAC0_CHROMA_0_75 |
		     SUN4I_TVE_DAC0_LUMA_0_4 |
		     SUN4I_TVE_DAC0_CLOCK_INVERT |
		     (tv_mode->dac_bit25_en ? BIT(25) : 0) |
		     tv->quirks->dac0_bits |
		     BIT(30));

	/* Configure the sample delay between DAC0 and the other DAC */
	regmap_write(tv->regs, SUN4I_TVE_NOTCH_REG,
		     SUN4I_TVE_NOTCH_DAC0_TO_DAC_DLY(1, 0) |
		     SUN4I_TVE_NOTCH_DAC0_TO_DAC_DLY(2, 0));

	regmap_write(tv->regs, SUN4I_TVE_CHROMA_FREQ_REG,
		     tv_mode->chroma_freq);

	/* Set the front and back porch */
	regmap_write(tv->regs, SUN4I_TVE_PORCH_REG,
		     SUN4I_TVE_PORCH_BACK(tv_mode->back_porch) |
		     SUN4I_TVE_PORCH_FRONT(tv_mode->front_porch));

	/*
	 * Set the lines setup. The line number is that of two fields: for
	 * a progressive mode, twice its lines, which leaves out the half
	 * line that interlaces the fields.
	 */
	regmap_write(tv->regs, SUN4I_TVE_LINE_REG,
		     SUN4I_TVE_LINE_FIRST(22) |
		     SUN4I_TVE_LINE_NUMBER(mode->flags & DRM_MODE_FLAG_INTERLACE ?
					   mode->vtotal : mode->vtotal * 2));

	regmap_write(tv->regs, SUN4I_TVE_LEVEL_REG,
		     SUN4I_TVE_LEVEL_BLANK(tv_mode->video_levels->blank) |
		     SUN4I_TVE_LEVEL_BLACK(tv_mode->video_levels->black));

	regmap_write(tv->regs, SUN4I_TVE_DAC1_REG,
		     SUN4I_TVE_DAC1_AMPLITUDE(0, 0x18) |
		     SUN4I_TVE_DAC1_AMPLITUDE(1, 0x18) |
		     SUN4I_TVE_DAC1_AMPLITUDE(2, 0x18) |
		     SUN4I_TVE_DAC1_AMPLITUDE(3, 0x18));

	regmap_write(tv->regs, SUN4I_TVE_CB_CR_LVL_REG,
		     SUN4I_TVE_CB_CR_LVL_CB_BURST(tv_mode->burst_levels->cb) |
		     SUN4I_TVE_CB_CR_LVL_CR_BURST(tv_mode->burst_levels->cr));

	/* Set burst width for a composite output */
	regmap_write(tv->regs, SUN4I_TVE_BURST_WIDTH_REG,
		     SUN4I_TVE_BURST_WIDTH_HSYNC_WIDTH(126) |
		     SUN4I_TVE_BURST_WIDTH_BURST_WIDTH(68) |
		     SUN4I_TVE_BURST_WIDTH_BREEZEWAY(22));

	regmap_write(tv->regs, SUN4I_TVE_CB_CR_GAIN_REG,
		     SUN4I_TVE_CB_CR_GAIN_CB(color_gains->cb) |
		     SUN4I_TVE_CB_CR_GAIN_CR(color_gains->cr));

	regmap_write(tv->regs, SUN4I_TVE_SYNC_VBI_REG,
		     SUN4I_TVE_SYNC_VBI_SYNC(0x10) |
		     SUN4I_TVE_SYNC_VBI_VBLANK(tv_mode->vblank_level));

	regmap_write(tv->regs, SUN4I_TVE_ACTIVE_LINE_REG,
		     SUN4I_TVE_ACTIVE_LINE(1440));

	regmap_write(tv->regs, SUN4I_TVE_CHROMA_REG,
		     tv->quirks->comp_chroma_gain);

	regmap_write(tv->regs, SUN4I_TVE_12C_REG,
		     SUN4I_TVE_12C_COMP_YUV_EN |
		     SUN4I_TVE_12C_NOTCH_WIDTH_WIDE);

	regmap_write(tv->regs, SUN4I_TVE_RESYNC_REG,
		     SUN4I_TVE_RESYNC_PIXEL(tv_mode->resync_params->pixel) |
		     SUN4I_TVE_RESYNC_LINE(tv_mode->resync_params->line) |
		     (tv_mode->resync_params->field ?
		      SUN4I_TVE_RESYNC_FIELD : 0));

	regmap_write(tv->regs, SUN4I_TVE_SLAVE_REG, 0);

	sunxi_engine_apply_color_correction(crtc->engine);

	regmap_update_bits(tv->regs, SUN4I_TVE_EN_REG,
			   SUN4I_TVE_EN_ENABLE,
			   SUN4I_TVE_EN_ENABLE);

	tv->detect_valid = jiffies + msecs_to_jiffies(500);
	WRITE_ONCE(tv->enabled, true);
}

static const struct drm_encoder_funcs sun4i_tv_funcs = {
	.destroy = drm_encoder_cleanup,
};

static int sun4i_tv_atomic_check(struct drm_encoder *encoder,
				 struct drm_crtc_state *crtc_state,
				 struct drm_connector_state *conn_state)
{
	struct sun4i_tv *tv = drm_encoder_to_sun4i_tv(encoder);
	const struct drm_display_mode *tv_timing;
	const struct tv_mode *tv_mode;
	bool progressive;

	/* no standard of that name with the mode's lines */
	tv_mode = sun4i_tv_find_tv_by_mode(conn_state->tv.mode,
					   &crtc_state->mode);
	if (!tv_mode)
		return -EINVAL;

	if (!tv->quirks->has_top)
		return 0;

	switch (tv_mode->tv_mode) {
	case DRM_MODE_TV_MODE_NTSC:
	case DRM_MODE_TV_MODE_MONOCHROME:
		break;
	case DRM_MODE_TV_MODE_PAL:
		/* no PAL-60 */
		if (tv_mode->lines == 625)
			break;
		fallthrough;
	default:
		return -EINVAL;
	}

	tv_timing = tv_mode->lines == 625 ?
		    &sun20i_d1_tv_pal_mode : &sun20i_d1_tv_ntsc_mode;

	/*
	 * The register tables follow the line count: the lines must match,
	 * interlaced (480i/576i) or half of them progressive (240p/288p).
	 */
	if (crtc_state->mode.hdisplay != tv_timing->hdisplay)
		return -EINVAL;
	if (crtc_state->mode.vdisplay == tv_timing->vdisplay)
		progressive = false;
	else if (2 * crtc_state->mode.vdisplay == tv_timing->vdisplay &&
		 !(crtc_state->mode.flags & DRM_MODE_FLAG_INTERLACE))
		progressive = true;
	else
		return -EINVAL;

	drm_mode_copy(&crtc_state->adjusted_mode, tv_timing);
	if (progressive)
		crtc_state->adjusted_mode.vtotal--;
	drm_mode_set_crtcinfo(&crtc_state->adjusted_mode, 0);

	return 0;
}

static const struct drm_encoder_helper_funcs sun4i_tv_helper_funcs = {
	.atomic_check	= sun4i_tv_atomic_check,
	.atomic_disable	= sun4i_tv_disable,
	.atomic_enable	= sun4i_tv_enable,
};

/*
 * The interlaced modes of the helper, and from each one a progressive mode
 * of one field's lines (240p, 288p), as older video sources use.
 */
static int sun4i_tv_get_modes(struct drm_connector *connector)
{
	struct drm_display_mode *mode, *progressive;
	struct drm_display_mode *modes[2];
	int i, count, num = 0;

	count = drm_connector_helper_tv_get_modes(connector);

	list_for_each_entry(mode, &connector->probed_modes, head)
		if ((mode->flags & DRM_MODE_FLAG_INTERLACE) &&
		    num < ARRAY_SIZE(modes))
			modes[num++] = mode;

	for (i = 0; i < num; i++) {
		progressive = drm_mode_duplicate(connector->dev, modes[i]);
		if (!progressive)
			break;

		progressive->flags &= ~DRM_MODE_FLAG_INTERLACE;
		progressive->type &= ~DRM_MODE_TYPE_PREFERRED;
		progressive->vdisplay /= 2;
		progressive->vsync_start /= 2;
		progressive->vsync_end /= 2;
		progressive->vtotal /= 2;
		drm_mode_set_name(progressive);
		drm_mode_probed_add(connector, progressive);
		count++;
	}

	return count;
}

static const struct drm_connector_helper_funcs sun4i_tv_comp_connector_helper_funcs = {
	.atomic_check	= drm_atomic_helper_connector_tv_check,
	.get_modes	= sun4i_tv_get_modes,
};

static void sun4i_tv_connector_reset(struct drm_connector *connector)
{
	drm_atomic_helper_connector_reset(connector);
	drm_atomic_helper_connector_tv_reset(connector);
}

static const struct drm_connector_funcs sun4i_tv_comp_connector_funcs = {
	.fill_modes		= drm_helper_probe_single_connector_modes,
	.destroy		= drm_connector_cleanup,
	.reset			= sun4i_tv_connector_reset,
	.atomic_duplicate_state	= drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state	= drm_atomic_helper_connector_destroy_state,
};

/*
 * The DAC compares the voltage on its output: with the 75 Ohm resistor of
 * the board alone it is twice as high as with the 75 Ohm of a TV in
 * parallel. Ten equal results make a new state.
 *
 * The D1/T113 puts out a test pulse every 20 ms for this. The F1C100s has
 * no such pulses and compares the picture.
 */
static bool sun4i_tv_detects(const struct sun4i_tv *tv)
{
	return tv->quirks->detect_pulse || tv->quirks->detect_on_output;
}

static void sun4i_tv_detect_init(struct sun4i_tv *tv)
{
	if (tv->quirks->detect_pulse) {
		regmap_write(tv->regs, SUN4I_TVE_DETECT_PULSE_REG,
			     SUN4I_TVE_DETECT_PULSE_AMPLITUDE(tv->quirks->detect_pulse));
		regmap_write(tv->regs, SUN4I_TVE_DETECT_TIMING_REG,
			     SUN4I_TVE_DETECT_TIMING_PERIOD(0x28f) |
			     SUN4I_TVE_DETECT_TIMING_START(0xff));
	}
	regmap_write(tv->regs, SUN4I_TVE_DETECT_DEBOUNCE_REG,
		     SUN4I_TVE_DETECT_DEBOUNCE_DAC(0, 9));
	regmap_write(tv->regs, SUN4I_TVE_DETECT_EN_REG,
		     SUN4I_TVE_DETECT_EN_DAC(0));

	tv->detect_valid = jiffies + msecs_to_jiffies(500);
	tv->connector.polled = DRM_CONNECTOR_POLL_CONNECT |
			       DRM_CONNECTOR_POLL_DISCONNECT;
}

static enum drm_connector_status
sun4i_tv_comp_detect(struct drm_connector *connector, bool force)
{
	struct sun4i_tv *tv = drm_connector_to_sun4i_tv(connector);
	u32 sta;

	/* no result (yet): do not report a TV as missing */
	if (tv->quirks->detect_on_output && !READ_ONCE(tv->enabled))
		return connector_status_unknown;
	if (time_before(jiffies, tv->detect_valid))
		return connector_status_unknown;

	regmap_read(tv->regs, SUN4I_TVE_DETECT_STA_REG, &sta);

	switch (SUN4I_TVE_DETECT_STA_DAC(0, sta)) {
	case SUN4I_TVE_DETECT_STA_UNCONNECTED:
		return connector_status_disconnected;
	case SUN4I_TVE_DETECT_STA_CONNECTED:
		return connector_status_connected;
	default:
		/* a short to ground */
		return connector_status_unknown;
	}
}

static const struct drm_connector_funcs sun4i_tv_comp_detect_connector_funcs = {
	.detect			= sun4i_tv_comp_detect,
	.fill_modes		= drm_helper_probe_single_connector_modes,
	.destroy		= drm_connector_cleanup,
	.reset			= sun4i_tv_connector_reset,
	.atomic_duplicate_state	= drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state	= drm_atomic_helper_connector_destroy_state,
};

static const struct regmap_config sun20i_d1_tv_regmap_config = {
	.reg_bits	= 32,
	.val_bits	= 32,
	.reg_stride	= 4,
	.max_register	= 0x3fc,
	.name		= "tv-encoder",
};

static const struct regmap_config sun4i_tv_regmap_config = {
	.reg_bits	= 32,
	.val_bits	= 32,
	.reg_stride	= 4,
	.max_register	= SUN4I_TVE_WSS_DATA2_REG,
	.name		= "tv-encoder",
};

static int sun20i_d1_tv_clocks_init(struct device *dev, struct sun4i_tv *tv)
{
	int ret;

	tv->bus_clk = devm_clk_get_enabled(dev, "bus");
	if (IS_ERR(tv->bus_clk))
		return dev_err_probe(dev, PTR_ERR(tv->bus_clk),
				     "Couldn't get the bus clock\n");

	tv->top_clk = devm_clk_get_enabled(dev, "top");
	if (IS_ERR(tv->top_clk))
		return dev_err_probe(dev, PTR_ERR(tv->top_clk),
				     "Couldn't get the TVE_TOP bus clock\n");

	tv->clk = devm_clk_get(dev, "mod");
	if (IS_ERR(tv->clk))
		return dev_err_probe(dev, PTR_ERR(tv->clk),
				     "Couldn't get the TV encoder clock\n");

	/*
	 * TCON TV takes its pixel clock from the encoder, so the encoder
	 * clock runs as long as we are bound, and nobody else may move it.
	 */
	ret = clk_set_rate_exclusive(tv->clk, SUN20I_TVE_CLK_RATE);
	if (ret)
		return dev_err_probe(dev, ret,
				     "Couldn't set the TV encoder clock\n");

	if (clk_get_rate(tv->clk) != SUN20I_TVE_CLK_RATE)
		dev_warn(dev, "TV encoder clock at %lu Hz, wants %u\n",
			 clk_get_rate(tv->clk), SUN20I_TVE_CLK_RATE);

	ret = clk_prepare_enable(tv->clk);
	if (ret)
		clk_rate_exclusive_put(tv->clk);

	return ret;
}

static void sun20i_d1_tv_top_init(struct sun4i_tv *tv)
{
	/* DAC0 from TVE0, Allwinner's analog trim, the calibration, DAC off */
	writel(SUN20I_TVE_TOP_DAC_MAP_TVE0,
	       tv->top + SUN20I_TVE_TOP_DAC_MAP_REG);
	writel(0x23a, tv->top + SUN20I_TVE_TOP_DAC_CFG1_REG);
	writel(0x10, tv->top + SUN20I_TVE_TOP_DAC_CFG2_REG);
	writel(SUN20I_TVE_TOP_DAC_CFG0_CLK_INVERT |
	       SUN20I_TVE_TOP_DAC_CFG0_CALI_IN(tv->dac_cal) |
	       SUN20I_TVE_TOP_DAC_CFG0_LOW_BIAS(4) |
	       SUN20I_TVE_TOP_DAC_CFG0_BIAS_EXT,
	       tv->top + SUN20I_TVE_TOP_DAC_CFG0_REG);
}

static int sun4i_tv_bind(struct device *dev, struct device *master,
			 void *data)
{
	struct platform_device *pdev = to_platform_device(dev);
	struct drm_device *drm = data;
	struct sun4i_drv *drv = drm->dev_private;
	struct sun4i_tv *tv = dev_get_drvdata(dev);
	bool has_top = tv->quirks->has_top;
	void __iomem *regs;
	int ret;

	tv->drv = drv;

	regs = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(regs)) {
		dev_err(dev, "Couldn't map the TV encoder registers\n");
		return PTR_ERR(regs);
	}

	tv->regs = devm_regmap_init_mmio(dev, regs,
					 has_top ? &sun20i_d1_tv_regmap_config :
						   &sun4i_tv_regmap_config);
	if (IS_ERR(tv->regs)) {
		dev_err(dev, "Couldn't create the TV encoder regmap\n");
		return PTR_ERR(tv->regs);
	}

	if (has_top) {
		tv->top = devm_platform_ioremap_resource(pdev, 1);
		if (IS_ERR(tv->top)) {
			dev_err(dev, "Couldn't map the TVE_TOP registers\n");
			return PTR_ERR(tv->top);
		}

		/* the encoder and its TVE_TOP each have a reset line */
		tv->reset = devm_reset_control_array_get_exclusive(dev);
	} else {
		tv->reset = devm_reset_control_get(dev, NULL);
	}
	if (IS_ERR(tv->reset)) {
		dev_err(dev, "Couldn't get our reset line\n");
		return PTR_ERR(tv->reset);
	}

	ret = reset_control_deassert(tv->reset);
	if (ret) {
		dev_err(dev, "Couldn't deassert our reset line\n");
		return ret;
	}

	if (has_top) {
		ret = sun20i_d1_tv_clocks_init(dev, tv);
		if (ret)
			goto err_assert_reset;

		sun20i_d1_tv_top_init(tv);
	} else {
		tv->clk = devm_clk_get(dev, NULL);
		if (IS_ERR(tv->clk)) {
			dev_err(dev, "Couldn't get the TV encoder clock\n");
			ret = PTR_ERR(tv->clk);
			goto err_assert_reset;
		}
		clk_prepare_enable(tv->clk);
	}

	drm_encoder_helper_add(&tv->encoder,
			       &sun4i_tv_helper_funcs);
	ret = drm_encoder_init(drm, &tv->encoder, &sun4i_tv_funcs,
			       DRM_MODE_ENCODER_TVDAC, NULL);
	if (ret) {
		dev_err(dev, "Couldn't initialise the TV encoder\n");
		goto err_disable_clk;
	}

	tv->encoder.possible_crtcs = drm_of_find_possible_crtcs(drm,
								dev->of_node);
	if (!tv->encoder.possible_crtcs) {
		ret = -EPROBE_DEFER;
		goto err_disable_clk;
	}

	drm_connector_helper_add(&tv->connector,
				 &sun4i_tv_comp_connector_helper_funcs);
	ret = drm_connector_init(drm, &tv->connector,
				 sun4i_tv_detects(tv) ?
				 &sun4i_tv_comp_detect_connector_funcs :
				 &sun4i_tv_comp_connector_funcs,
				 DRM_MODE_CONNECTOR_Composite);
	if (ret) {
		dev_err(dev,
			"Couldn't initialise the Composite connector\n");
		goto err_cleanup_encoder;
	}
	tv->connector.interlace_allowed = true;
	if (sun4i_tv_detects(tv))
		sun4i_tv_detect_init(tv);

	drm_connector_attach_encoder(&tv->connector, &tv->encoder);

	/*
	 * The D1/T113's register tables are NTSC's and PAL's only, and
	 * monochrome is either without the colour.
	 */
	ret = drm_mode_create_tv_properties(drm,
					    has_top ?
					    BIT(DRM_MODE_TV_MODE_NTSC) |
					    BIT(DRM_MODE_TV_MODE_PAL) |
					    BIT(DRM_MODE_TV_MODE_MONOCHROME) :
					    BIT(DRM_MODE_TV_MODE_NTSC) |
					    BIT(DRM_MODE_TV_MODE_NTSC_443) |
					    BIT(DRM_MODE_TV_MODE_PAL) |
					    BIT(DRM_MODE_TV_MODE_PAL_M) |
					    BIT(DRM_MODE_TV_MODE_PAL_N) |
					    BIT(DRM_MODE_TV_MODE_MONOCHROME));
	if (ret)
		goto err_cleanup_connector;

	drm_object_attach_property(&tv->connector.base,
				   drm->mode_config.tv_mode_property,
				   DRM_MODE_TV_MODE_NTSC);

	return 0;

err_cleanup_connector:
	drm_connector_cleanup(&tv->connector);
err_cleanup_encoder:
	drm_encoder_cleanup(&tv->encoder);
err_disable_clk:
	clk_disable_unprepare(tv->clk);
	if (has_top)
		clk_rate_exclusive_put(tv->clk);
err_assert_reset:
	reset_control_assert(tv->reset);
	return ret;
}

static void sun4i_tv_unbind(struct device *dev, struct device *master,
			    void *data)
{
	struct sun4i_tv *tv = dev_get_drvdata(dev);

	drm_connector_cleanup(&tv->connector);
	drm_encoder_cleanup(&tv->encoder);
	clk_disable_unprepare(tv->clk);
	if (tv->quirks->has_top)
		clk_rate_exclusive_put(tv->clk);
	reset_control_assert(tv->reset);
}

static const struct component_ops sun4i_tv_ops = {
	.bind	= sun4i_tv_bind,
	.unbind	= sun4i_tv_unbind,
};

static const struct sun4i_tv_quirks sun20i_d1_tv_quirks = {
	.has_top	= true,
	/* as in the register tables, which set it as well */
	.detect_pulse	= 0x200,
};

static int sun4i_tv_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct sun4i_tv *tv;
	u32 efuse;
	int ret;

	tv = devm_kzalloc_obj(dev, *tv);
	if (!tv)
		return -ENOMEM;

	tv->quirks = of_device_get_match_data(dev);
	if (!tv->quirks)
		return -EINVAL;

	if (tv->quirks->has_top) {
		/*
		 * The composite DAC calibration lives in the low half of
		 * the efuse word (the high half is VGA's); zero means none.
		 */
		tv->dac_cal = SUN20I_TVE_DAC_CAL_DEFAULT;
		ret = nvmem_cell_read_u32(dev, "calibration", &efuse);
		if (ret == -EPROBE_DEFER)
			return ret;
		if (!ret && (efuse & 0x3ff))
			tv->dac_cal = efuse & 0x3ff;
		dev_dbg(dev, "DAC calibration %u\n", tv->dac_cal);
	}

	dev_set_drvdata(dev, tv);

	return component_add(dev, &sun4i_tv_ops);
}

static void sun4i_tv_remove(struct platform_device *pdev)
{
	component_del(&pdev->dev, &sun4i_tv_ops);
}

static const struct sun4i_tv_quirks sun4i_a10_tv_quirks = {
	.comp_chroma_gain	= SUN4I_TVE_CHROMA_COMP_GAIN_50,
};

static const struct sun4i_tv_quirks suniv_f1c100s_tv_quirks = {
	/* without these, a PAL mode leaves the output without a signal */
	.dac0_bits		= SUN4I_TVE_DAC0_DAC_EN(3) | BIT(25),
	/* at 50 %, NTSC and PAL decode at half and two thirds of their colour */
	.comp_chroma_gain	= SUN4I_TVE_CHROMA_COMP_GAIN_100,
	/* with the A10 gains, PAL has about 25 % more colour than NTSC */
	.pal_color_gains	= &suniv_f1c100s_pal_color_gains,
	.detect_on_output	= true,
};

static const struct of_device_id sun4i_tv_of_table[] = {
	{
		.compatible = "allwinner,sun4i-a10-tv-encoder",
		.data = &sun4i_a10_tv_quirks,
	},
	{
		.compatible = "allwinner,suniv-f1c100s-tv-encoder",
		.data = &suniv_f1c100s_tv_quirks,
	},
	{
		.compatible = "allwinner,sun20i-d1-tv-encoder",
		.data = &sun20i_d1_tv_quirks,
	},
	{ }
};
MODULE_DEVICE_TABLE(of, sun4i_tv_of_table);

static struct platform_driver sun4i_tv_platform_driver = {
	.probe		= sun4i_tv_probe,
	.remove		= sun4i_tv_remove,
	.driver		= {
		.name		= "sun4i-tve",
		.of_match_table	= sun4i_tv_of_table,
	},
};
module_platform_driver(sun4i_tv_platform_driver);

MODULE_AUTHOR("Maxime Ripard <maxime.ripard@free-electrons.com>");
MODULE_DESCRIPTION("Allwinner A10 and D1/T113 TV Encoder Driver");
MODULE_LICENSE("GPL");
