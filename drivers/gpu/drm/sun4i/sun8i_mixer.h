/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Copyright (C) 2017 Icenowy Zheng <icenowy@aosc.io>
 */

#ifndef _SUN8I_MIXER_H_
#define _SUN8I_MIXER_H_

#include <linux/clk.h>
#include <linux/mutex.h>
#include <linux/regmap.h>
#include <linux/reset.h>
#include <drm/drm_crtc.h>
#include <drm/drm_plane.h>

#include "sunxi_engine.h"

#define SUN8I_MIXER_SIZE(w, h)			(((h) - 1) << 16 | ((w) - 1))
#define SUN8I_MIXER_COORD(x, y)			((y) << 16 | (x))

#define SUN8I_MIXER_GLOBAL_CTL			0x0
#define SUN8I_MIXER_GLOBAL_STATUS		0x4
#define SUN8I_MIXER_GLOBAL_DBUFF		0x8
#define SUN8I_MIXER_GLOBAL_SIZE			0xc

#define SUN50I_MIXER_GLOBAL_SIZE		0x8
#define SUN50I_MIXER_GLOBAL_CLK			0xc

#define SUN8I_MIXER_GLOBAL_CTL_RT_EN		BIT(0)

#define SUN8I_MIXER_GLOBAL_DBUFF_ENABLE		BIT(0)

#define DE2_MIXER_UNIT_SIZE			0x6000
#define DE3_MIXER_UNIT_SIZE			0x3000

#define DE2_BLD_BASE				0x1000
#define DE2_CH_BASE				0x2000
#define DE2_CH_SIZE				0x1000

#define DE3_BLD_BASE				0x0800
#define DE3_CH_BASE				0x1000
#define DE3_CH_SIZE				0x0800

#define DE33_CH_BASE				0x1000
#define DE33_CH_SIZE				0x20000

#define SUN8I_MIXER_BLEND_PIPE_CTL(base)	((base) + 0)
#define SUN8I_MIXER_BLEND_ATTR_FCOLOR(base, x)	((base) + 0x4 + 0x10 * (x))
#define SUN8I_MIXER_BLEND_ATTR_INSIZE(base, x)	((base) + 0x8 + 0x10 * (x))
#define SUN8I_MIXER_BLEND_ATTR_COORD(base, x)	((base) + 0xc + 0x10 * (x))
#define SUN8I_MIXER_BLEND_ROUTE(base)		((base) + 0x80)
#define SUN8I_MIXER_BLEND_PREMULTIPLY(base)	((base) + 0x84)
#define SUN8I_MIXER_BLEND_BKCOLOR(base)		((base) + 0x88)
#define SUN8I_MIXER_BLEND_OUTSIZE(base)		((base) + 0x8c)
#define SUN8I_MIXER_BLEND_MODE(base, x)		((base) + 0x90 + 0x04 * (x))
#define SUN8I_MIXER_BLEND_CK_CTL(base)		((base) + 0xb0)
#define SUN8I_MIXER_BLEND_CK_CFG(base)		((base) + 0xb4)
#define SUN8I_MIXER_BLEND_CK_MAX(base, x)	((base) + 0xc0 + 0x04 * (x))
#define SUN8I_MIXER_BLEND_CK_MIN(base, x)	((base) + 0xe0 + 0x04 * (x))

/*
 * Colour key between pipes 0 and 1, as measured on the D1/F133 mixer: with
 * match direction 1 the upper pipe's pixel is shown where it lies inside
 * [CK_MIN, CK_MAX] in every enabled channel and the lower pipe's elsewhere.
 * MIN 0x010101 .. MAX 0xffffff therefore makes exactly RGB 0,0,0 clear.
 */
#define SUN8I_MIXER_BLEND_CK_CTL_KEY0		(BIT(0) | BIT(1))
#define SUN8I_MIXER_BLEND_CK_CFG_KEY0_RGB	GENMASK(2, 0)
#define SUN8I_MIXER_BLEND_OUTCTL(base)		((base) + 0xfc)
#define SUN50I_MIXER_BLEND_CSC_CTL(base)	((base) + 0x100)
#define SUN50I_MIXER_BLEND_CSC_COEFF(base, layer, x) \
	((base) + 0x110 + (layer) * 0x30 +  (x) * 4)

#define SUN8I_MIXER_BLEND_PIPE_CTL_EN_MSK	GENMASK(12, 8)
#define SUN8I_MIXER_BLEND_PIPE_CTL_EN(pipe)	BIT(8 + pipe)
#define SUN8I_MIXER_BLEND_PIPE_CTL_FC_EN(pipe)	BIT(pipe)

/* colors are always in AARRGGBB format */
#define SUN8I_MIXER_BLEND_COLOR_BLACK		0xff000000
#define SUN8I_MIXER_BLEND_COLOR_YUV_BLACK	0xff108080
/* The following numbers are some still unknown magic numbers */
#define SUN8I_MIXER_BLEND_MODE_DEF		0x03010301

#define SUN8I_MIXER_BLEND_ROUTE_PIPE_MSK(n)	(0xf << ((n) << 2))
#define SUN8I_MIXER_BLEND_ROUTE_PIPE_SHIFT(n)	((n) << 2)

#define SUN8I_MIXER_BLEND_OUTCTL_INTERLACED	BIT(1)

#define SUN50I_MIXER_BLEND_CSC_CTL_EN(ch)	BIT(ch)
#define SUN50I_MIXER_BLEND_CSC_CONST_VAL(d, c)	(((d) << 16) | ((c) & 0xffff))

#define SUN8I_MIXER_FBFMT_ARGB8888	0
#define SUN8I_MIXER_FBFMT_ABGR8888	1
#define SUN8I_MIXER_FBFMT_RGBA8888	2
#define SUN8I_MIXER_FBFMT_BGRA8888	3
#define SUN8I_MIXER_FBFMT_XRGB8888	4
#define SUN8I_MIXER_FBFMT_XBGR8888	5
#define SUN8I_MIXER_FBFMT_RGBX8888	6
#define SUN8I_MIXER_FBFMT_BGRX8888	7
#define SUN8I_MIXER_FBFMT_RGB888	8
#define SUN8I_MIXER_FBFMT_BGR888	9
#define SUN8I_MIXER_FBFMT_RGB565	10
#define SUN8I_MIXER_FBFMT_BGR565	11
#define SUN8I_MIXER_FBFMT_ARGB4444	12
#define SUN8I_MIXER_FBFMT_ABGR4444	13
#define SUN8I_MIXER_FBFMT_RGBA4444	14
#define SUN8I_MIXER_FBFMT_BGRA4444	15
#define SUN8I_MIXER_FBFMT_ARGB1555	16
#define SUN8I_MIXER_FBFMT_ABGR1555	17
#define SUN8I_MIXER_FBFMT_RGBA5551	18
#define SUN8I_MIXER_FBFMT_BGRA5551	19
#define SUN8I_MIXER_FBFMT_ARGB2101010	20
#define SUN8I_MIXER_FBFMT_ABGR2101010	21
#define SUN8I_MIXER_FBFMT_RGBA1010102	22
#define SUN8I_MIXER_FBFMT_BGRA1010102	23

#define SUN8I_MIXER_FBFMT_YUYV		0
#define SUN8I_MIXER_FBFMT_UYVY		1
#define SUN8I_MIXER_FBFMT_YVYU		2
#define SUN8I_MIXER_FBFMT_VYUY		3
#define SUN8I_MIXER_FBFMT_NV16		4
#define SUN8I_MIXER_FBFMT_NV61		5
#define SUN8I_MIXER_FBFMT_YUV422	6
/* format 7 doesn't exist */
#define SUN8I_MIXER_FBFMT_NV12		8
#define SUN8I_MIXER_FBFMT_NV21		9
#define SUN8I_MIXER_FBFMT_YUV420	10
/* format 11 doesn't exist */
/* format 12 is semi-planar YUV411 UVUV */
/* format 13 is semi-planar YUV411 VUVU */
#define SUN8I_MIXER_FBFMT_YUV411	14
/* format 15 doesn't exist */
#define SUN8I_MIXER_FBFMT_P010_YUV	16
/* format 17 is P010 YVU */
#define SUN8I_MIXER_FBFMT_P210_YUV	18
/* format 19 is P210 YVU */
/* format 20 is packed YVU444 10-bit */
/* format 21 is packed YUV444 10-bit */

/*
 * Sub-engines listed bellow are unused for now. The EN registers are here only
 * to be used to disable these sub-engines.
 */
#define SUN8I_MIXER_FCE_EN			0xa0000
#define SUN8I_MIXER_BWS_EN			0xa2000
#define SUN8I_MIXER_LTI_EN			0xa4000
#define SUN8I_MIXER_PEAK_EN			0xa6000
#define SUN8I_MIXER_ASE_EN			0xa8000
#define SUN8I_MIXER_FCC_EN			0xaa000
#define SUN8I_MIXER_DCSC_EN			0xb0000

#define SUN50I_MIXER_FCE_EN			0x70000
#define SUN50I_MIXER_PEAK_EN			0x70800
#define SUN50I_MIXER_LCTI_EN			0x71000
#define SUN50I_MIXER_BLS_EN			0x71800
#define SUN50I_MIXER_FCC_EN			0x72000
#define SUN50I_MIXER_DNS_EN			0x80000
#define SUN50I_MIXER_DRC_EN			0xa0000
#define SUN50I_MIXER_FMT_EN			0xa8000
#define SUN50I_MIXER_CDC0_EN			0xd0000
#define SUN50I_MIXER_CDC1_EN			0xd8000

enum {
	/* First mixer or second mixer with VEP support. */
	CCSC_MIXER0_LAYOUT,
	/* Second mixer without VEP support. */
	CCSC_MIXER1_LAYOUT,
	/* First mixer with the MMIO layout found in the D1 SoC. */
	CCSC_D1_MIXER0_LAYOUT,
};

enum sun8i_mixer_type {
	SUN8I_MIXER_DE2,
	SUN8I_MIXER_DE3,
	SUN8I_MIXER_DE33,
};

/**
 * struct sun8i_layer_cfg - layer configuration
 * @vi_scaler_num: Number of VI scalers. Used on DE2 and DE3.
 * @scaler_mask: bitmask which tells which channel supports scaling
 *	First, scaler supports for VI channels is defined and after that, scaler
 *	support for UI channels. For example, if mixer has 2 VI channels without
 *	scaler and 2 UI channels with scaler, bitmask would be 0xC.
 * @ccsc: select set of CCSC base addresses from the enumeration above.
 * @de_type: sun8i_mixer_type enum representing the display engine generation.
 * @scaline_yuv: size of a scanline for VI scaler for YUV formats.
 * @de2_fcc_alpha: use FCC for missing DE2 VI alpha capability
 *	Most DE2 cores has FCC. If number of VI planes is one, enable this.
 */
struct sun8i_layer_cfg {
	unsigned int	vi_scaler_num;
	int		scaler_mask;
	int		ccsc;
	unsigned int	de_type;
	unsigned int	scanline_yuv;
	unsigned int	de2_fcc_alpha : 1;
};

/**
 * struct sun8i_mixer_cfg - mixer HW configuration
 * @lay_cfg: layer configuration
 * @vi_num: number of VI channels
 * @ui_num: number of UI channels
 * @de_type: sun8i_mixer_type enum representing the display engine generation.
 * @mod_rate: module clock rate that needs to be set in order to have
 *	a functional block.
 * @map: channel map for DE variants processing YUV separately (DE33)
 */

struct sun8i_mixer_cfg {
	struct sun8i_layer_cfg	lay_cfg;
	int			vi_num;
	int			ui_num;
	unsigned int		de_type;
	unsigned long		mod_rate;
	unsigned int		map[6];
	/*
	 * Add a cursor plane on the first VI channel, shared with the VI
	 * overlay plane (one of the two at a time). For mixers whose only
	 * per-pixel-alpha channel is the primary's UI channel: the UI
	 * overlay does not blend layers within a channel and DE2 VI layers
	 * ignore pixel alpha, so the cursor's clear pixels come from the
	 * blender's colour key instead.
	 */
	bool			vi_cursor;
	/*
	 * Add a second plane on the first UI channel's layer 1, paired with
	 * the channel's plane on layer 0: the two share the channel's
	 * overlay window and blender pipe, so they must not overlap, stack
	 * as one and are not scaled while both show.
	 */
	bool			ui_pair;
	/*
	 * The mixer applies register writes at once, mid-frame, whatever
	 * the double-buffer bit says (D1): queue a commit's writes and
	 * apply them in the vblank interrupt.
	 */
	bool			live_regs;
};

#define SUN8I_MIXER_WQ_LEN	1024
#define SUN8I_MIXER_DEFER_LEN	16

struct sun8i_mixer_wq_entry {
	u32	reg;
	u32	val;
};

struct sun8i_mixer {
	struct sunxi_engine		engine;

	const struct sun8i_mixer_cfg	*cfg;

	struct reset_control		*reset;

	struct clk			*bus_clk;
	struct clk			*mod_clk;

	struct regmap			*top_regs;
	struct regmap			*disp_regs;

	/* blender works on YCbCr, for the TV encoder (DE2 only) */
	bool				output_yuv;

	/*
	 * This mixer always feeds a YCbCr sink (DT allwinner,yuv-output):
	 * its VI layer is the primary plane (the channel converter turns
	 * any format into YCbCr), and its UI layers, which have no
	 * converter, take only packed YCbCr (AYUV, XYUV8888), which they
	 * pass through to the blender as they are.
	 */
	bool				yuv_planes;

	/* live_regs: the registers and the write queue (see the cfg) */
	void __iomem			*base;
	spinlock_t			wq_lock;
	struct task_struct		*wq_owner;	/* committing */
	bool				wq_ready;	/* for the vblank */
	bool				wq_full_warned;
	unsigned int			wq_len;
	struct sun8i_mixer_wq_entry	*wq;

	/* writes outside a commit that join the queue in one piece */
	struct mutex			defer_mutex;
	struct task_struct		*defer_owner;
	bool				defer_queued;	/* not applied yet */
	unsigned int			defer_len;
	struct sun8i_mixer_wq_entry	defer[SUN8I_MIXER_DEFER_LEN];
};

enum {
	SUN8I_LAYER_TYPE_UI,
	SUN8I_LAYER_TYPE_VI,
};

struct sun8i_layer {
	struct drm_plane		plane;
	int				type;
	int				index;
	int				channel;
	int				overlay;
	struct regmap			*regs;
	const struct sun8i_layer_cfg	*cfg;
	/* the other plane on the same hardware layer (VI cursor/overlay) */
	struct sun8i_layer		*sibling;
	/* where the shared VI layer rests while neither plane shows */
	struct sun8i_vi_park		*park;
	/* the other plane in the same UI channel (layers 0 and 1) */
	struct sun8i_layer		*pair;
	/* a UI layer of a mixer with yuv_planes: packed YCbCr only */
	bool				yuv_only;
	/*
	 * The VI scaler and colour conversion setups last written, so an
	 * update that changes neither (a new video frame) does not write
	 * them again; checked against the enable bits read back, which the
	 * other plane of a shared VI layer or a reset clears.
	 */
	u32				vsu_key[10];
	u32				csc_key[3];
	bool				vsu_valid, csc_valid;
};

/* the cursor's largest image: the park buffer holds one */
#define SUN8I_VI_CURSOR_MAX		64

struct sun8i_vi_park {
	dma_addr_t	addr;		/* blank, SUN8I_VI_CURSOR_MAX^2 XRGB */
	unsigned int	w, h, pitch;	/* the cursor's last image */
};

static inline struct sun8i_layer *
plane_to_sun8i_layer(struct drm_plane *plane)
{
	return container_of(plane, struct sun8i_layer, plane);
}

static inline struct sun8i_mixer *
engine_to_sun8i_mixer(struct sunxi_engine *engine)
{
	return container_of(engine, struct sun8i_mixer, engine);
}

/*
 * The output scans twice the lines of the mode user space set: the
 * D1/T113 TV encoder's 240p and 288p, which the TCON runs as 480 and 576
 * lines and the encoder keeps one of each pair. The layers are
 * line-doubled then.
 */
static inline bool sun8i_mixer_line_double(const struct drm_crtc_state *state)
{
	return state && state->adjusted_mode.vdisplay == 2 * state->mode.vdisplay;
}

static inline u32
sun8i_blender_base(struct sun8i_mixer *mixer)
{
	return mixer->cfg->de_type == SUN8I_MIXER_DE3 ? DE3_BLD_BASE : DE2_BLD_BASE;
}

static inline struct regmap *
sun8i_blender_regmap(struct sun8i_mixer *mixer)
{
	return mixer->cfg->de_type == SUN8I_MIXER_DE33 ?
		mixer->disp_regs : mixer->engine.regs;
}

static inline u32
sun8i_channel_base(struct sun8i_layer *layer)
{
	if (layer->cfg->de_type == SUN8I_MIXER_DE33)
		return DE33_CH_BASE + layer->channel * DE33_CH_SIZE;
	else if (layer->cfg->de_type == SUN8I_MIXER_DE3)
		return DE3_CH_BASE + layer->channel * DE3_CH_SIZE;
	else
		return DE2_CH_BASE + layer->channel * DE2_CH_SIZE;
}

int sun8i_mixer_drm_format_to_hw(u32 format, u32 *hw_format);
void sun8i_mixer_defer_begin(struct sun8i_mixer *mixer);
void sun8i_mixer_defer_end(struct sun8i_mixer *mixer, struct drm_crtc *crtc);

#endif /* _SUN8I_MIXER_H_ */
