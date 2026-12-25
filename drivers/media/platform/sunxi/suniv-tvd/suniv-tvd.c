// SPDX-License-Identifier: GPL-2.0
/*
 * Allwinner F1C100s TV decoder: composite video (CVBS) capture
 *
 * The block has no documentation for the F1C100s family. Its decoder core
 * is the one of the A20 TV decoder, at offset 0xf00: of the 16 registers
 * Allwinner's GPL A20 driver [1] writes for NTSC, 10 read back after reset
 * with exactly its value, five differ in one or two bits, and one (0x44)
 * is evidently another register here and is left alone. The decoder
 * settings are that driver's, except that NTSC keeps bit 8 of 0x08 as
 * reset. Around the core the F1C100s has registers of its own: picture
 * controls and standard fields of the later Allwinner TV decoders [2],
 * gathered differently; copies of the subcarrier step and of the active
 * window starts, which reset to the NTSC values of [1] as well and are
 * written along; one capture DMA; and the analog front end, which takes
 * the settings of [1] at 0x500 and up without the clamp step, and needs
 * two enable bits at 0x040. What the driver relies on beyond that was
 * measured.
 *
 * [1] Allwinner A20 BSP, linux-3.4, drivers/media/video/sun7i_tvd/
 *     bsp_tvd.c, TVD_config(), as in github.com/BPI-SINOVOIP/
 *     BPI-A20-Android-4.4, lichee/linux-3.4
 * [2] Allwinner D1s User Manual v1.0, section 6.2
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/reset.h>
#include <linux/sizes.h>
#include <linux/slab.h>

#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-event.h>
#include <media/v4l2-fh.h>
#include <media/v4l2-ioctl.h>
#include <media/videobuf2-dma-contig.h>
#include <media/videobuf2-v4l2.h>

#define TVD_EN				0x000
#define TVD_EN_DECODER			BIT(0)
#define TVD_EN_COMB_3D			BIT(4)
#define TVD_EN_RESET			GENMASK(12, 8)	/* 0x1f00 of [1], "reset tvd" */
/* fields of TVD_CLOCK1, TVD_HLOCK2 and TVD_VLOCK2 of [2], gathered */
#define TVD_MODE			0x008
/* clear for the 3D comb filter; without TVD_EN_COMB_3D the output is blank */
#define TVD_MODE_COMB_2D		BIT(0)
/*
 * NTSC colour at the 4.43 MHz subcarrier, as COLOR_STD_NTSC of [2]
 * (measured): without it, NTSC with that subcarrier step locks with
 * the picture about 170 pixels to the left, wrapped around.
 */
#define TVD_MODE_NTSC_443		BIT(8)
#define TVD_MODE_COLOR_STD		GENMASK(14, 12)
#define TVD_MODE_COLOR_STD_NTSC		0
#define TVD_MODE_COLOR_STD_PAL		1
#define TVD_MODE_COLOR_STD_PAL_M	2
#define TVD_MODE_COLOR_STD_PAL_NC	3
#define TVD_MODE_HTOL			GENMASK(23, 20)
#define TVD_MODE_HTOL_858		0
#define TVD_MODE_HTOL_864		1
#define TVD_MODE_VTOL			GENMASK(26, 24)
#define TVD_MODE_VTOL_525		0
#define TVD_MODE_VTOL_625		1
#define TVD_MODE_MASK			(TVD_MODE_COMB_2D | TVD_MODE_NTSC_443 | \
					 TVD_MODE_COLOR_STD | TVD_MODE_HTOL | \
					 TVD_MODE_VTOL)
/* as TVD_ENHANCE1/2 of [2], in other places */
#define TVD_ENHANCE1			0x00c
#define TVD_ENHANCE1_CONTRAST		GENMASK(7, 0)	/* 0x80: 1x */
#define TVD_ENHANCE1_BRIGHTNESS		GENMASK(15, 8)	/* 0x20: no offset */
#define TVD_ENHANCE1_SHARPNESS		GENMASK(23, 16)
#define TVD_ENHANCE1_SHARP_EN		BIT(24)
#define TVD_ENHANCE2			0x010
#define TVD_ENHANCE2_SATURATION		GENMASK(7, 0)	/* 0x80: 1x */
/*
 * At equal settings the PAL colour standards come out with about 1.6
 * times NTSC's chroma (measured), so these start lower: 0x50, also
 * Allwinner's PAL setting for this SoC.
 */
#define TVD_SATURATION_NTSC		0x80
#define TVD_SATURATION_PAL		0x50
#define TVD_ENHANCE2_HUE		GENMASK(15, 8)
#define TVD_C_SAMPLE_STEP		0x018	/* fsc / 27 MHz * 2^32 */
#define TVD_WINDOW			0x01c
#define TVD_WINDOW_HSTART		GENMASK(23, 16)
#define TVD_WINDOW_VSTART		GENMASK(7, 0)
/* both bits, even for one input: with either clear, no input has a signal */
#define TVD_AFE_EN			0x040
#define TVD_AFE_EN_INPUTS		GENMASK(9, 8)
/*
 * Field memory of the 3D comb filter, TVD_3D_CTL2 to 5 of [2]. It has two
 * buffers of TVD_3D_SIZE bytes each: 0x050 is the start of the second, not
 * the end of the first (measured).
 */
#define TVD_3D_LATCH			0x048
#define TVD_3D_LATCH_ARM		0x04040001	/* bits 26 and 18 clear themselves */
#define TVD_3D_ADDR0			0x04c
#define TVD_3D_ADDR1			0x050
#define TVD_3D_SIZE			0x054
#define TVD_DMA_Y			0x080
#define TVD_DMA_C			0x084
#define TVD_DMA_CFG			0x088
#define TVD_DMA_CFG_EN			BIT(0)
#define TVD_DMA_CFG_YUV422		BIT(4)
#define TVD_DMA_CFG_SIZE_VALID		BIT(26)
#define TVD_DMA_CFG_ADDR_VALID		BIT(28)
#define TVD_DMA_SIZE			0x08c
#define TVD_DMA_SIZE_WIDTH		GENMASK(11, 0)
#define TVD_DMA_SIZE_LINES		GENMASK(26, 16)	/* per field */
#define TVD_DMA_STRIDE			0x090
#define TVD_IRQ_STATUS			0x094
#define TVD_IRQ_EN			0x09c
#define TVD_IRQ_FRAME_DONE		BIT(24)
#define TVD_ADC_INPUT			0xe04
#define TVD_ADC_INPUT_TVIN1		BIT(0)
#define TVD_ADC_CFG			0xe2c
/*
 * 0x52c of [1] (0xe0110000) without bit 16, the low bit of the clamp step
 * of [2]: with it set the decoder loses a DC coupled input, and lifts an
 * AC coupled one by 30 to 40 codes (measured).
 */
#define TVD_ADC_CFG_INIT		0xe0100000
#define TVD_STATUS			0xe40	/* TVD_STATUS4 of [2] */
#define TVD_STATUS_NO_SIGNAL		BIT(0)
#define TVD_STATUS_H_LOCK		BIT(1)
#define TVD_STATUS_V_LOCK		BIT(2)
#define TVD_STATUS_C_LOCK		BIT(3)
/* set only when the source has the PAL standard the decoder is set to */
#define TVD_STATUS_PAL			BIT(16)
#define TVD_STATUS_625_LINES		BIT(18)

/* the A20 decoder core: its register offsets, as in [1] */
#define TVD_CORE(x)			(0xf00 + (x))
#define TVD_CORE_MODE			0x08
#define TVD_CORE_MODE_525		0x00590100
#define TVD_CORE_MODE_625		0x11590100
#define TVD_CORE_MODE_PAL		BIT(1)
/* 0x10 for a 3.58 MHz subcarrier, 0x1e for 4.43 MHz, as in [1] */
#define TVD_CORE_CHROMA			0x0c
#define TVD_CORE_CHROMA_358		0x10
#define TVD_CORE_CHROMA_443		0x1e
#define TVD_CORE_C_SAMPLE_STEP		0x30
#define TVD_CORE_COMB			0x70
#define TVD_CORE_COMB_2D		BIT(6)
#define TVD_CORE_COMB_3D		BIT(15)
#define TVD_CORE_HACTIVE		0x80
#define TVD_CORE_VACTIVE		0x84

#define TVD_MOD_RATE			27000000
#define TVD_WIDTH			720
#define TVD_NUM_INPUTS			2
/* with half of this the picture is wrong (measured) */
#define TVD_COMB_BUF_SIZE		SZ_1M
#define TVD_STDS			(V4L2_STD_NTSC_M | V4L2_STD_NTSC_443 | \
					 V4L2_STD_PAL | V4L2_STD_PAL_M | \
					 V4L2_STD_PAL_Nc | V4L2_STD_PAL_60)

#define V4L2_CID_SUNIV_TVD_COMB_3D	(V4L2_CID_USER_SUNIV_TVD_BASE + 0)

/* fsc / 27 MHz * 2^32 */
#define TVD_FSC_NTSC			0x21f07c1f	/* 315 / 88 MHz */
#define TVD_FSC_443			0x2a098acb	/* 4.43361875 MHz */
#define TVD_FSC_PAL_M			0x21e6efe3	/* 3.57561149 MHz */
#define TVD_FSC_PAL_NC			0x21f69446	/* 3.58205625 MHz */

struct tvd_reg {
	u16 reg;
	u32 val;
};

struct tvd_std {
	v4l2_std_id std;
	unsigned int height;
	struct v4l2_fract frame_period;
	u32 mode;
	u32 c_sample_step;
	u32 window;
	u32 core_mode;
	u32 core_chroma;
	const struct tvd_reg *core;
	unsigned int num_core;
	u8 saturation;
};

/*
 * TVD_config() of [1] for composite input, by line count; 0x08, 0x0c and
 * the subcarrier step at 0x30 come with the colour standard. 0x70 is for the
 * two-dimensional comb filter, see tvd_comb_3d_start().
 */
static const struct tvd_reg tvd_core_525[] = {
	{ 0x18, 0x00002080 },
	{ 0x24, 0x0682810a }, { 0x28, 0x00006440 }, { 0x2c, 0x0000cb74 },
	{ 0x34, 0x20000000 }, { 0x4c, 0x0e70106c },
	{ 0x50, 0x00000a00 }, { 0x5c, 0x0000006f }, { 0x70, 0x00002050 },
	{ 0x74, 0x000003c3 },
	{ TVD_CORE_HACTIVE, 0x00500082 }, { TVD_CORE_VACTIVE, 0x00610022 },
};

static const struct tvd_reg tvd_core_625[] = {
	{ 0x18, 0x00002480 },
	{ 0x24, 0x0682810a }, { 0x28, 0x00006440 }, { 0x2c, 0x00000d74 },
	{ 0x34, 0x20000000 }, { 0x4c, 0x0e70106c },
	{ 0x50, 0x00000a00 }, { 0x5c, 0x0000006f }, { 0x70, 0x00002050 },
	{ 0x74, 0x000003c3 },
	{ TVD_CORE_HACTIVE, 0x00500087 }, { TVD_CORE_VACTIVE, 0x00c10026 },
};

#define TVD_COLOR(_color_std)	FIELD_PREP_CONST(TVD_MODE_COLOR_STD, _color_std)

/*
 * _hstart: 0x82 and 0x87 of [1], moved in the colour standards with the
 * other subcarrier to start the picture where NTSC and PAL do (measured).
 */
#define TVD_STD_525(_std, _color, _fsc, _pal, _chroma, _sat, _hstart)	\
	{								\
		.std = _std,						\
		.height = 480,						\
		.frame_period = { 1001, 30000 },			\
		.mode = (_color) |					\
			FIELD_PREP_CONST(TVD_MODE_HTOL, TVD_MODE_HTOL_858) | \
			FIELD_PREP_CONST(TVD_MODE_VTOL, TVD_MODE_VTOL_525), \
		.c_sample_step = _fsc,					\
		.window = FIELD_PREP_CONST(TVD_WINDOW_HSTART, _hstart) | \
			  FIELD_PREP_CONST(TVD_WINDOW_VSTART, 0x22),	\
		.core_mode = TVD_CORE_MODE_525 | (_pal),		\
		.core_chroma = _chroma,					\
		.core = tvd_core_525,					\
		.num_core = ARRAY_SIZE(tvd_core_525),			\
		.saturation = _sat,					\
	}

#define TVD_STD_625(_std, _color_std, _fsc, _chroma, _hstart)		\
	{								\
		.std = _std,						\
		.height = 576,						\
		.frame_period = { 1, 25 },				\
		.mode = FIELD_PREP_CONST(TVD_MODE_COLOR_STD, _color_std) | \
			FIELD_PREP_CONST(TVD_MODE_HTOL, TVD_MODE_HTOL_864) | \
			FIELD_PREP_CONST(TVD_MODE_VTOL, TVD_MODE_VTOL_625), \
		.c_sample_step = _fsc,					\
		.window = FIELD_PREP_CONST(TVD_WINDOW_HSTART, _hstart) | \
			  FIELD_PREP_CONST(TVD_WINDOW_VSTART, 0x26),	\
		.core_mode = TVD_CORE_MODE_625 | TVD_CORE_MODE_PAL,	\
		.core_chroma = _chroma,					\
		.core = tvd_core_625,					\
		.num_core = ARRAY_SIZE(tvd_core_625),			\
		.saturation = TVD_SATURATION_PAL,			\
	}

/*
 * NTSC and PAL as in [1]. The other colour standards are those of the
 * standard field of [2], or NTSC and PAL timing with the other subcarrier.
 */
static const struct tvd_std tvd_stds[] = {
	TVD_STD_525(V4L2_STD_NTSC_M, TVD_COLOR(TVD_MODE_COLOR_STD_NTSC),
		    TVD_FSC_NTSC, 0, TVD_CORE_CHROMA_358, TVD_SATURATION_NTSC,
		    0x82),
	TVD_STD_625(V4L2_STD_PAL, TVD_MODE_COLOR_STD_PAL, TVD_FSC_443,
		    TVD_CORE_CHROMA_443, 0x87),
	TVD_STD_525(V4L2_STD_PAL_M, TVD_COLOR(TVD_MODE_COLOR_STD_PAL_M),
		    TVD_FSC_PAL_M, TVD_CORE_MODE_PAL, TVD_CORE_CHROMA_358,
		    TVD_SATURATION_PAL, 0x82),
	TVD_STD_625(V4L2_STD_PAL_Nc, TVD_MODE_COLOR_STD_PAL_NC, TVD_FSC_PAL_NC,
		    TVD_CORE_CHROMA_358, 0x8d),
	TVD_STD_525(V4L2_STD_PAL_60, TVD_COLOR(TVD_MODE_COLOR_STD_PAL),
		    TVD_FSC_443, TVD_CORE_MODE_PAL, TVD_CORE_CHROMA_443,
		    TVD_SATURATION_PAL, 0x88),
	TVD_STD_525(V4L2_STD_NTSC_443,
		    TVD_COLOR(TVD_MODE_COLOR_STD_NTSC) | TVD_MODE_NTSC_443,
		    TVD_FSC_443, 0, TVD_CORE_CHROMA_443, TVD_SATURATION_NTSC,
		    0x7c),
};

struct tvd_buffer {
	struct vb2_v4l2_buffer vb;
	struct list_head list;
};

struct suniv_tvd {
	struct device *dev;
	void __iomem *regs;
	struct clk *bus_clk;
	struct clk *mod_clk;
	struct clk *ram_clk;
	struct reset_control *rst;
	int irq;

	struct v4l2_device v4l2_dev;
	struct video_device vdev;
	struct vb2_queue queue;
	struct v4l2_ctrl_handler ctrls;
	struct v4l2_ctrl *saturation;
	struct v4l2_ctrl *comb_3d;
	/* serialises the ioctls, open/release and the power state */
	struct mutex lock;
	unsigned int users;

	const struct tvd_std *std;
	unsigned int input;
	struct v4l2_pix_format fmt;

	/* protects the buffers below, shared with the interrupt handler */
	spinlock_t qlock;
	struct list_head queued;
	struct tvd_buffer *active;	/* being written */
	struct tvd_buffer *pending;	/* latched at the next frame start */
	unsigned int sequence;

	/* field memory, allocated while streaming with the 3D comb filter */
	void *comb_buf;
	dma_addr_t comb_dma;
};

static inline void tvd_write(struct suniv_tvd *tvd, u32 reg, u32 val)
{
	writel(val, tvd->regs + reg);
}

static inline u32 tvd_read(struct suniv_tvd *tvd, u32 reg)
{
	return readl(tvd->regs + reg);
}

static void tvd_update(struct suniv_tvd *tvd, u32 reg, u32 mask, u32 val)
{
	tvd_write(tvd, reg, (tvd_read(tvd, reg) & ~mask) | (val & mask));
}

static const struct tvd_std *tvd_find_std(v4l2_std_id id)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(tvd_stds); i++)
		if (id & tvd_stds[i].std)
			return &tvd_stds[i];

	return NULL;
}

static void tvd_fill_fmt(struct v4l2_pix_format *pix, const struct tvd_std *std)
{
	if (pix->pixelformat != V4L2_PIX_FMT_NV16)
		pix->pixelformat = V4L2_PIX_FMT_NV12;
	pix->width = TVD_WIDTH;
	pix->height = std->height;
	pix->field = V4L2_FIELD_INTERLACED;
	pix->bytesperline = TVD_WIDTH;
	pix->sizeimage = pix->bytesperline * pix->height;
	if (pix->pixelformat == V4L2_PIX_FMT_NV16)
		pix->sizeimage *= 2;
	else
		pix->sizeimage += pix->sizeimage / 2;
	pix->colorspace = std->height == 576 ? V4L2_COLORSPACE_470_SYSTEM_BG :
					       V4L2_COLORSPACE_SMPTE170M;
	pix->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	pix->quantization = V4L2_QUANTIZATION_DEFAULT;
	pix->xfer_func = V4L2_XFER_FUNC_DEFAULT;
}

/* Program the decoder for tvd->std and tvd->input. Called powered. */
static void tvd_setup_decoder(struct suniv_tvd *tvd)
{
	const struct tvd_std *std = tvd->std;
	unsigned int i;

	/* the order of [1]: front end on, reset, program, enable */
	tvd_update(tvd, TVD_AFE_EN, TVD_AFE_EN_INPUTS, TVD_AFE_EN_INPUTS);
	tvd_write(tvd, TVD_EN, 0);
	usleep_range(1000, 2000);
	tvd_write(tvd, TVD_EN, TVD_EN_RESET);
	usleep_range(1000, 2000);

	tvd_write(tvd, TVD_ADC_INPUT, tvd->input ? TVD_ADC_INPUT_TVIN1 : 0);
	tvd_write(tvd, TVD_ADC_CFG, TVD_ADC_CFG_INIT);

	tvd_update(tvd, TVD_MODE, TVD_MODE_MASK, TVD_MODE_COMB_2D | std->mode);
	tvd_write(tvd, TVD_C_SAMPLE_STEP, std->c_sample_step);
	tvd_write(tvd, TVD_WINDOW, std->window);
	tvd_write(tvd, TVD_CORE(TVD_CORE_MODE), std->core_mode);
	tvd_write(tvd, TVD_CORE(TVD_CORE_CHROMA), std->core_chroma);
	tvd_write(tvd, TVD_CORE(TVD_CORE_C_SAMPLE_STEP), std->c_sample_step);
	for (i = 0; i < std->num_core; i++)
		tvd_write(tvd, TVD_CORE(std->core[i].reg), std->core[i].val);

	tvd_write(tvd, TVD_EN, TVD_EN_DECODER);
}

static int tvd_power_on(struct suniv_tvd *tvd)
{
	int ret;

	if (tvd->users++)
		return 0;

	/*
	 * The decoder needs exactly 27 MHz, a divider of the video PLL, which
	 * the display engine also uses: hold the rate while the device is open.
	 */
	ret = clk_set_rate_exclusive(tvd->mod_clk, TVD_MOD_RATE);
	if (ret)
		goto err;
	if (clk_get_rate(tvd->mod_clk) != TVD_MOD_RATE) {
		dev_err(tvd->dev, "module clock at %lu Hz, needs 27 MHz\n",
			clk_get_rate(tvd->mod_clk));
		ret = -EBUSY;
		goto err_rate;
	}

	ret = clk_prepare_enable(tvd->bus_clk);
	if (ret)
		goto err_rate;
	ret = clk_prepare_enable(tvd->mod_clk);
	if (ret)
		goto err_bus;
	ret = clk_prepare_enable(tvd->ram_clk);
	if (ret)
		goto err_mod;
	ret = reset_control_deassert(tvd->rst);
	if (ret)
		goto err_ram;

	tvd_setup_decoder(tvd);
	ret = v4l2_ctrl_handler_setup(&tvd->ctrls);
	if (ret)
		goto err_rst;

	return 0;

err_rst:
	reset_control_assert(tvd->rst);
err_ram:
	clk_disable_unprepare(tvd->ram_clk);
err_mod:
	clk_disable_unprepare(tvd->mod_clk);
err_bus:
	clk_disable_unprepare(tvd->bus_clk);
err_rate:
	clk_rate_exclusive_put(tvd->mod_clk);
err:
	tvd->users--;
	return ret;
}

static void tvd_power_off(struct suniv_tvd *tvd)
{
	if (--tvd->users)
		return;

	tvd_write(tvd, TVD_EN, 0);
	reset_control_assert(tvd->rst);
	clk_disable_unprepare(tvd->ram_clk);
	clk_disable_unprepare(tvd->mod_clk);
	clk_disable_unprepare(tvd->bus_clk);
	clk_rate_exclusive_put(tvd->mod_clk);
}

/* --- buffers ----------------------------------------------------------- */

static struct tvd_buffer *to_tvd_buffer(struct vb2_v4l2_buffer *vbuf)
{
	return container_of(vbuf, struct tvd_buffer, vb);
}

/*
 * The capture address is double-buffered: one armed with ADDR_VALID is
 * taken at the next frame start, ADDR_VALID clearing then.
 */
static void tvd_program_buffer(struct suniv_tvd *tvd, struct tvd_buffer *buf)
{
	dma_addr_t addr = vb2_dma_contig_plane_dma_addr(&buf->vb.vb2_buf, 0);

	tvd_write(tvd, TVD_DMA_Y, addr);
	tvd_write(tvd, TVD_DMA_C, addr + tvd->fmt.bytesperline * tvd->fmt.height);
	tvd_update(tvd, TVD_DMA_CFG, TVD_DMA_CFG_ADDR_VALID,
		   TVD_DMA_CFG_ADDR_VALID);
}

static struct tvd_buffer *tvd_next_buffer(struct suniv_tvd *tvd)
{
	struct tvd_buffer *buf;

	buf = list_first_entry_or_null(&tvd->queued, struct tvd_buffer, list);
	if (buf)
		list_del(&buf->list);

	return buf;
}

static irqreturn_t tvd_irq(int irq, void *data)
{
	struct suniv_tvd *tvd = data;
	struct tvd_buffer *done = NULL;
	u32 status;

	status = tvd_read(tvd, TVD_IRQ_STATUS);
	if (!(status & TVD_IRQ_FRAME_DONE))
		return IRQ_NONE;
	tvd_write(tvd, TVD_IRQ_STATUS, status);

	spin_lock(&tvd->qlock);
	/*
	 * The frame that ended went to ->active, the next one goes to
	 * ->pending if one was armed; without, ->active is written again and
	 * this frame is dropped.
	 */
	if (tvd->pending) {
		/* NULL at the first frame end: nothing captured yet */
		done = tvd->active;
		tvd->active = tvd->pending;
		tvd->pending = NULL;
	} else {
		tvd->sequence++;
	}
	tvd->pending = tvd_next_buffer(tvd);
	if (tvd->pending)
		tvd_program_buffer(tvd, tvd->pending);

	if (done) {
		done->vb.vb2_buf.timestamp = ktime_get_ns();
		done->vb.field = V4L2_FIELD_INTERLACED;
		done->vb.sequence = tvd->sequence++;
		vb2_buffer_done(&done->vb.vb2_buf, VB2_BUF_STATE_DONE);
	}
	spin_unlock(&tvd->qlock);

	return IRQ_HANDLED;
}

static int tvd_queue_setup(struct vb2_queue *q, unsigned int *nbuffers,
			   unsigned int *nplanes, unsigned int sizes[],
			   struct device *alloc_devs[])
{
	struct suniv_tvd *tvd = vb2_get_drv_priv(q);

	if (*nplanes)
		return sizes[0] < tvd->fmt.sizeimage ? -EINVAL : 0;

	*nplanes = 1;
	sizes[0] = tvd->fmt.sizeimage;

	return 0;
}

static int tvd_buf_prepare(struct vb2_buffer *vb)
{
	struct suniv_tvd *tvd = vb2_get_drv_priv(vb->vb2_queue);

	if (vb2_plane_size(vb, 0) < tvd->fmt.sizeimage)
		return -EINVAL;
	vb2_set_plane_payload(vb, 0, tvd->fmt.sizeimage);

	return 0;
}

static void tvd_buf_queue(struct vb2_buffer *vb)
{
	struct suniv_tvd *tvd = vb2_get_drv_priv(vb->vb2_queue);
	struct tvd_buffer *buf = to_tvd_buffer(to_vb2_v4l2_buffer(vb));
	unsigned long flags;

	spin_lock_irqsave(&tvd->qlock, flags);
	list_add_tail(&buf->list, &tvd->queued);
	spin_unlock_irqrestore(&tvd->qlock, flags);
}

static void tvd_return_buffers(struct suniv_tvd *tvd,
			       enum vb2_buffer_state state)
{
	struct tvd_buffer *buf, *tmp;
	unsigned long flags;

	spin_lock_irqsave(&tvd->qlock, flags);
	if (tvd->active)
		list_add_tail(&tvd->active->list, &tvd->queued);
	if (tvd->pending)
		list_add_tail(&tvd->pending->list, &tvd->queued);
	tvd->active = NULL;
	tvd->pending = NULL;
	list_for_each_entry_safe(buf, tmp, &tvd->queued, list) {
		list_del(&buf->list);
		vb2_buffer_done(&buf->vb.vb2_buf, state);
	}
	spin_unlock_irqrestore(&tvd->qlock, flags);
}

/*
 * The 3D comb filter separates luma and chroma by comparing frames. That
 * removes the false colour the 2D filter leaves on fine detail, but only
 * where the picture does not move, and it takes 2 MiB: it is off by default.
 */
static int tvd_comb_3d_start(struct suniv_tvd *tvd)
{
	tvd->comb_buf = dma_alloc_coherent(tvd->dev, 2 * TVD_COMB_BUF_SIZE,
					   &tvd->comb_dma, GFP_KERNEL);
	if (!tvd->comb_buf)
		return -ENOMEM;

	tvd_write(tvd, TVD_3D_ADDR0, tvd->comb_dma);
	tvd_write(tvd, TVD_3D_ADDR1, tvd->comb_dma + TVD_COMB_BUF_SIZE);
	tvd_write(tvd, TVD_3D_SIZE, TVD_COMB_BUF_SIZE);
	tvd_write(tvd, TVD_3D_LATCH, TVD_3D_LATCH_ARM);
	tvd_update(tvd, TVD_CORE(TVD_CORE_COMB),
		   TVD_CORE_COMB_2D | TVD_CORE_COMB_3D, TVD_CORE_COMB_3D);
	tvd_update(tvd, TVD_MODE, TVD_MODE_COMB_2D, 0);
	tvd_update(tvd, TVD_EN, TVD_EN_COMB_3D, TVD_EN_COMB_3D);

	return 0;
}

/* The field memory stays in use for a frame: free it only after a delay */
static void tvd_comb_3d_stop(struct suniv_tvd *tvd)
{
	tvd_update(tvd, TVD_EN, TVD_EN_COMB_3D, 0);
	tvd_update(tvd, TVD_MODE, TVD_MODE_COMB_2D, TVD_MODE_COMB_2D);
	tvd_update(tvd, TVD_CORE(TVD_CORE_COMB),
		   TVD_CORE_COMB_2D | TVD_CORE_COMB_3D, TVD_CORE_COMB_2D);
}

static int tvd_start_streaming(struct vb2_queue *q, unsigned int count)
{
	struct suniv_tvd *tvd = vb2_get_drv_priv(q);
	unsigned long flags;
	u32 cfg;
	int ret;

	if (tvd->comb_3d->val) {
		ret = tvd_comb_3d_start(tvd);
		if (ret) {
			tvd_return_buffers(tvd, VB2_BUF_STATE_QUEUED);
			return ret;
		}
	}
	v4l2_ctrl_grab(tvd->comb_3d, true);

	tvd_write(tvd, TVD_DMA_SIZE,
		  FIELD_PREP(TVD_DMA_SIZE_LINES, tvd->fmt.height / 2) |
		  FIELD_PREP(TVD_DMA_SIZE_WIDTH, tvd->fmt.width));
	tvd_write(tvd, TVD_DMA_STRIDE, tvd->fmt.bytesperline);
	cfg = TVD_DMA_CFG_SIZE_VALID;
	if (tvd->fmt.pixelformat == V4L2_PIX_FMT_NV16)
		cfg |= TVD_DMA_CFG_YUV422;
	tvd_write(tvd, TVD_DMA_CFG, cfg);

	spin_lock_irqsave(&tvd->qlock, flags);
	tvd->sequence = 0;
	tvd->active = NULL;
	tvd->pending = tvd_next_buffer(tvd);
	tvd_program_buffer(tvd, tvd->pending);
	spin_unlock_irqrestore(&tvd->qlock, flags);

	tvd_write(tvd, TVD_IRQ_STATUS, ~0);
	tvd_write(tvd, TVD_IRQ_EN, TVD_IRQ_FRAME_DONE);
	tvd_update(tvd, TVD_DMA_CFG, TVD_DMA_CFG_EN, TVD_DMA_CFG_EN);

	return 0;
}

static void tvd_stop_streaming(struct vb2_queue *q)
{
	struct suniv_tvd *tvd = vb2_get_drv_priv(q);

	tvd_write(tvd, TVD_IRQ_EN, 0);
	tvd_update(tvd, TVD_DMA_CFG, TVD_DMA_CFG_EN, 0);
	tvd_write(tvd, TVD_IRQ_STATUS, ~0);
	synchronize_irq(tvd->irq);
	if (tvd->comb_buf)
		tvd_comb_3d_stop(tvd);
	/* let a frame in flight finish */
	msleep(50);

	if (tvd->comb_buf) {
		dma_free_coherent(tvd->dev, 2 * TVD_COMB_BUF_SIZE,
				  tvd->comb_buf, tvd->comb_dma);
		tvd->comb_buf = NULL;
	}
	v4l2_ctrl_grab(tvd->comb_3d, false);

	tvd_return_buffers(tvd, VB2_BUF_STATE_ERROR);
}

static const struct vb2_ops tvd_vb2_ops = {
	.queue_setup = tvd_queue_setup,
	.buf_prepare = tvd_buf_prepare,
	.buf_queue = tvd_buf_queue,
	.start_streaming = tvd_start_streaming,
	.stop_streaming = tvd_stop_streaming,
};

/* --- controls ---------------------------------------------------------- */

static int tvd_s_ctrl(struct v4l2_ctrl *ctrl)
{
	struct suniv_tvd *tvd = container_of(ctrl->handler, struct suniv_tvd,
					     ctrls);

	/* written by tvd_power_on(); tvd->lock is held */
	if (!tvd->users)
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_CONTRAST:
		tvd_update(tvd, TVD_ENHANCE1, TVD_ENHANCE1_CONTRAST,
			   FIELD_PREP(TVD_ENHANCE1_CONTRAST, ctrl->val));
		break;
	case V4L2_CID_BRIGHTNESS:
		tvd_update(tvd, TVD_ENHANCE1, TVD_ENHANCE1_BRIGHTNESS,
			   FIELD_PREP(TVD_ENHANCE1_BRIGHTNESS, ctrl->val));
		break;
	case V4L2_CID_SHARPNESS:
		/* 0 switches the sharpening off */
		tvd_update(tvd, TVD_ENHANCE1,
			   TVD_ENHANCE1_SHARPNESS | TVD_ENHANCE1_SHARP_EN,
			   FIELD_PREP(TVD_ENHANCE1_SHARPNESS, ctrl->val) |
			   (ctrl->val ? TVD_ENHANCE1_SHARP_EN : 0));
		break;
	case V4L2_CID_SATURATION:
		tvd_update(tvd, TVD_ENHANCE2, TVD_ENHANCE2_SATURATION,
			   FIELD_PREP(TVD_ENHANCE2_SATURATION, ctrl->val));
		break;
	case V4L2_CID_HUE:
		tvd_update(tvd, TVD_ENHANCE2, TVD_ENHANCE2_HUE,
			   FIELD_PREP(TVD_ENHANCE2_HUE, (u8)ctrl->val));
		break;
	case V4L2_CID_SUNIV_TVD_COMB_3D:
		/* taken by tvd_start_streaming() */
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static const struct v4l2_ctrl_ops tvd_ctrl_ops = {
	.s_ctrl = tvd_s_ctrl,
};

static const struct v4l2_ctrl_config tvd_ctrl_comb_3d = {
	.ops = &tvd_ctrl_ops,
	.id = V4L2_CID_SUNIV_TVD_COMB_3D,
	.name = "Comb Filter 3D",
	.type = V4L2_CTRL_TYPE_BOOLEAN,
	.max = 1,
	.step = 1,
};

static int tvd_init_ctrls(struct suniv_tvd *tvd)
{
	struct v4l2_ctrl_handler *hdl = &tvd->ctrls;

	v4l2_ctrl_handler_init(hdl, 6);
	v4l2_ctrl_new_std(hdl, &tvd_ctrl_ops, V4L2_CID_BRIGHTNESS,
			  0, 255, 1, 0x20);
	v4l2_ctrl_new_std(hdl, &tvd_ctrl_ops, V4L2_CID_CONTRAST,
			  0, 255, 1, 0x80);
	tvd->saturation = v4l2_ctrl_new_std(hdl, &tvd_ctrl_ops,
					    V4L2_CID_SATURATION, 0, 255, 1,
					    tvd->std->saturation);
	v4l2_ctrl_new_std(hdl, &tvd_ctrl_ops, V4L2_CID_HUE,
			  -128, 127, 1, 0);
	v4l2_ctrl_new_std(hdl, &tvd_ctrl_ops, V4L2_CID_SHARPNESS,
			  0, 255, 1, 0x20);
	tvd->comb_3d = v4l2_ctrl_new_custom(hdl, &tvd_ctrl_comb_3d, NULL);
	if (hdl->error)
		return hdl->error;
	tvd->v4l2_dev.ctrl_handler = hdl;

	return 0;
}

/* --- ioctls ------------------------------------------------------------ */

static int tvd_querycap(struct file *file, void *priv,
			struct v4l2_capability *cap)
{
	strscpy(cap->driver, "suniv-tvd", sizeof(cap->driver));
	strscpy(cap->card, "Allwinner F1C100s TV decoder", sizeof(cap->card));

	return 0;
}

static int tvd_enum_fmt(struct file *file, void *priv, struct v4l2_fmtdesc *f)
{
	static const u32 formats[] = { V4L2_PIX_FMT_NV12, V4L2_PIX_FMT_NV16 };

	if (f->index >= ARRAY_SIZE(formats))
		return -EINVAL;
	f->pixelformat = formats[f->index];

	return 0;
}

static int tvd_try_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	struct suniv_tvd *tvd = video_drvdata(file);

	tvd_fill_fmt(&f->fmt.pix, tvd->std);

	return 0;
}

static int tvd_g_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	struct suniv_tvd *tvd = video_drvdata(file);

	f->fmt.pix = tvd->fmt;

	return 0;
}

static int tvd_s_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	struct suniv_tvd *tvd = video_drvdata(file);

	if (vb2_is_busy(&tvd->queue))
		return -EBUSY;
	tvd_fill_fmt(&f->fmt.pix, tvd->std);
	tvd->fmt = f->fmt.pix;

	return 0;
}

static int tvd_enum_framesizes(struct file *file, void *priv,
			       struct v4l2_frmsizeenum *fsize)
{
	struct suniv_tvd *tvd = video_drvdata(file);

	if (fsize->index ||
	    (fsize->pixel_format != V4L2_PIX_FMT_NV12 &&
	     fsize->pixel_format != V4L2_PIX_FMT_NV16))
		return -EINVAL;

	fsize->type = V4L2_FRMSIZE_TYPE_DISCRETE;
	fsize->discrete.width = TVD_WIDTH;
	fsize->discrete.height = tvd->std->height;

	return 0;
}

static int tvd_enum_frameintervals(struct file *file, void *priv,
				   struct v4l2_frmivalenum *fival)
{
	struct suniv_tvd *tvd = video_drvdata(file);

	if (fival->index ||
	    (fival->pixel_format != V4L2_PIX_FMT_NV12 &&
	     fival->pixel_format != V4L2_PIX_FMT_NV16) ||
	    fival->width != TVD_WIDTH || fival->height != tvd->std->height)
		return -EINVAL;

	fival->type = V4L2_FRMIVAL_TYPE_DISCRETE;
	fival->discrete = tvd->std->frame_period;

	return 0;
}

static int tvd_enum_input(struct file *file, void *priv,
			  struct v4l2_input *inp)
{
	struct suniv_tvd *tvd = video_drvdata(file);
	u32 status;

	if (inp->index >= TVD_NUM_INPUTS)
		return -EINVAL;

	inp->type = V4L2_INPUT_TYPE_CAMERA;
	inp->std = TVD_STDS;
	inp->capabilities = V4L2_IN_CAP_STD;
	snprintf(inp->name, sizeof(inp->name), "Composite %u", inp->index);

	/* only the selected input is decoded */
	if (inp->index != tvd->input)
		return 0;

	status = tvd_read(tvd, TVD_STATUS);
	if (status & TVD_STATUS_NO_SIGNAL)
		inp->status |= V4L2_IN_ST_NO_SIGNAL;
	if (!(status & TVD_STATUS_H_LOCK))
		inp->status |= V4L2_IN_ST_NO_H_LOCK;
	if (!(status & TVD_STATUS_V_LOCK))
		inp->status |= V4L2_IN_ST_NO_V_LOCK;
	/* the chroma lock bit also reads set with no signal (measured) */
	if (!(status & TVD_STATUS_C_LOCK) || inp->status)
		inp->status |= V4L2_IN_ST_NO_COLOR;

	return 0;
}

static int tvd_g_input(struct file *file, void *priv, unsigned int *i)
{
	struct suniv_tvd *tvd = video_drvdata(file);

	*i = tvd->input;

	return 0;
}

static int tvd_s_input(struct file *file, void *priv, unsigned int i)
{
	struct suniv_tvd *tvd = video_drvdata(file);

	if (i >= TVD_NUM_INPUTS)
		return -EINVAL;
	if (i == tvd->input)
		return 0;
	if (vb2_is_busy(&tvd->queue))
		return -EBUSY;

	tvd->input = i;
	tvd_update(tvd, TVD_ADC_INPUT, TVD_ADC_INPUT_TVIN1,
		   i ? TVD_ADC_INPUT_TVIN1 : 0);

	return 0;
}

static int tvd_g_std(struct file *file, void *priv, v4l2_std_id *std)
{
	struct suniv_tvd *tvd = video_drvdata(file);

	*std = tvd->std->std;

	return 0;
}

static int tvd_s_std(struct file *file, void *priv, v4l2_std_id id)
{
	struct suniv_tvd *tvd = video_drvdata(file);
	const struct tvd_std *std = tvd_find_std(id);
	int ret;

	if (!std)
		return -EINVAL;
	/* of a set, keep the current one: QUERYSTD cannot tell all apart */
	if (std == tvd->std || (id & tvd->std->std))
		return 0;
	if (vb2_is_busy(&tvd->queue))
		return -EBUSY;

	tvd->std = std;
	tvd_fill_fmt(&tvd->fmt, std);
	tvd_setup_decoder(tvd);

	/* the colour standard comes with its own neutral saturation */
	ret = v4l2_ctrl_modify_range(tvd->saturation, 0, 255, 1,
				     std->saturation);
	if (ret)
		return ret;
	ret = v4l2_ctrl_s_ctrl(tvd->saturation, std->saturation);
	if (ret)
		return ret;

	return v4l2_ctrl_handler_setup(&tvd->ctrls);
}

static int tvd_querystd(struct file *file, void *priv, v4l2_std_id *std)
{
	struct suniv_tvd *tvd = video_drvdata(file);
	u32 status = tvd_read(tvd, TVD_STATUS);

	if ((status & TVD_STATUS_NO_SIGNAL) || !(status & TVD_STATUS_V_LOCK))
		*std = V4L2_STD_UNKNOWN;
	else if ((tvd->std->core_mode & TVD_CORE_MODE_PAL) &&
		 (status & TVD_STATUS_PAL) &&
		 !(status & TVD_STATUS_625_LINES) == (tvd->std->height == 480))
		*std = tvd->std->std;
	else if (status & TVD_STATUS_625_LINES)
		*std &= V4L2_STD_625_50;
	else
		*std &= V4L2_STD_525_60;

	return 0;
}

static int tvd_g_parm(struct file *file, void *priv,
		      struct v4l2_streamparm *a)
{
	struct suniv_tvd *tvd = video_drvdata(file);

	if (a->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;

	a->parm.capture.readbuffers = 0;
	a->parm.capture.capability = V4L2_CAP_TIMEPERFRAME;
	a->parm.capture.timeperframe = tvd->std->frame_period;

	return 0;
}

static const struct v4l2_ioctl_ops tvd_ioctl_ops = {
	.vidioc_querycap = tvd_querycap,
	.vidioc_enum_fmt_vid_cap = tvd_enum_fmt,
	.vidioc_try_fmt_vid_cap = tvd_try_fmt,
	.vidioc_g_fmt_vid_cap = tvd_g_fmt,
	.vidioc_s_fmt_vid_cap = tvd_s_fmt,
	.vidioc_enum_framesizes = tvd_enum_framesizes,
	.vidioc_enum_frameintervals = tvd_enum_frameintervals,
	.vidioc_enum_input = tvd_enum_input,
	.vidioc_g_input = tvd_g_input,
	.vidioc_s_input = tvd_s_input,
	.vidioc_g_std = tvd_g_std,
	.vidioc_s_std = tvd_s_std,
	.vidioc_querystd = tvd_querystd,
	.vidioc_g_parm = tvd_g_parm,
	.vidioc_s_parm = tvd_g_parm,

	.vidioc_reqbufs = vb2_ioctl_reqbufs,
	.vidioc_create_bufs = vb2_ioctl_create_bufs,
	.vidioc_prepare_buf = vb2_ioctl_prepare_buf,
	.vidioc_querybuf = vb2_ioctl_querybuf,
	.vidioc_qbuf = vb2_ioctl_qbuf,
	.vidioc_dqbuf = vb2_ioctl_dqbuf,
	.vidioc_expbuf = vb2_ioctl_expbuf,
	.vidioc_streamon = vb2_ioctl_streamon,
	.vidioc_streamoff = vb2_ioctl_streamoff,

	.vidioc_log_status = v4l2_ctrl_log_status,
	.vidioc_subscribe_event = v4l2_ctrl_subscribe_event,
	.vidioc_unsubscribe_event = v4l2_event_unsubscribe,
};

/* The decoder runs while the device is open: the status needs it. */
static int tvd_open(struct file *file)
{
	struct suniv_tvd *tvd = video_drvdata(file);
	int ret;

	mutex_lock(&tvd->lock);
	if (!video_is_registered(&tvd->vdev)) {
		mutex_unlock(&tvd->lock);
		return -ENODEV;
	}
	ret = v4l2_fh_open(file);
	if (!ret && v4l2_fh_is_singular_file(file)) {
		ret = tvd_power_on(tvd);
		if (ret)
			v4l2_fh_release(file);
	}
	mutex_unlock(&tvd->lock);

	return ret;
}

static int tvd_release(struct file *file)
{
	struct suniv_tvd *tvd = video_drvdata(file);
	bool last;
	int ret;

	mutex_lock(&tvd->lock);
	last = v4l2_fh_is_singular_file(file);
	ret = _vb2_fop_release(file, NULL);
	/* tvd_remove() has switched it off already if the driver is gone */
	if (last && tvd->users)
		tvd_power_off(tvd);
	mutex_unlock(&tvd->lock);

	return ret;
}

static const struct v4l2_file_operations tvd_fops = {
	.owner = THIS_MODULE,
	.open = tvd_open,
	.release = tvd_release,
	.unlocked_ioctl = video_ioctl2,
	.mmap = vb2_fop_mmap,
	.poll = vb2_fop_poll,
};

/* --- probe ------------------------------------------------------------- */

/* The last user is gone: the driver, or a file still open after it */
static void tvd_v4l2_release(struct v4l2_device *v4l2_dev)
{
	struct suniv_tvd *tvd = container_of(v4l2_dev, struct suniv_tvd,
					     v4l2_dev);

	v4l2_ctrl_handler_free(&tvd->ctrls);
	mutex_destroy(&tvd->lock);
	kfree(tvd);
}

static void tvd_v4l2_put(void *data)
{
	struct suniv_tvd *tvd = data;

	v4l2_device_unregister(&tvd->v4l2_dev);
	v4l2_device_put(&tvd->v4l2_dev);
}

static int tvd_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct video_device *vdev;
	struct suniv_tvd *tvd;
	struct vb2_queue *q;
	int ret;

	tvd = kzalloc_obj(*tvd);
	if (!tvd)
		return -ENOMEM;
	tvd->dev = dev;
	mutex_init(&tvd->lock);
	spin_lock_init(&tvd->qlock);
	INIT_LIST_HEAD(&tvd->queued);
	platform_set_drvdata(pdev, tvd);

	tvd->v4l2_dev.release = tvd_v4l2_release;
	ret = v4l2_device_register(dev, &tvd->v4l2_dev);
	if (ret) {
		mutex_destroy(&tvd->lock);
		kfree(tvd);
		return ret;
	}

	/* First, so that it runs after the interrupt and the clocks are gone */
	ret = devm_add_action_or_reset(dev, tvd_v4l2_put, tvd);
	if (ret)
		return ret;

	tvd->regs = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(tvd->regs))
		return PTR_ERR(tvd->regs);

	tvd->bus_clk = devm_clk_get(dev, "bus");
	if (IS_ERR(tvd->bus_clk))
		return dev_err_probe(dev, PTR_ERR(tvd->bus_clk),
				     "Failed to get the bus clock\n");
	tvd->mod_clk = devm_clk_get(dev, "mod");
	if (IS_ERR(tvd->mod_clk))
		return dev_err_probe(dev, PTR_ERR(tvd->mod_clk),
				     "Failed to get the module clock\n");
	tvd->ram_clk = devm_clk_get(dev, "ram");
	if (IS_ERR(tvd->ram_clk))
		return dev_err_probe(dev, PTR_ERR(tvd->ram_clk),
				     "Failed to get the DRAM clock\n");
	tvd->rst = devm_reset_control_get_exclusive(dev, NULL);
	if (IS_ERR(tvd->rst))
		return dev_err_probe(dev, PTR_ERR(tvd->rst),
				     "Failed to get the reset\n");

	tvd->irq = platform_get_irq(pdev, 0);
	if (tvd->irq < 0)
		return tvd->irq;
	ret = devm_request_irq(dev, tvd->irq, tvd_irq, 0, dev_name(dev), tvd);
	if (ret)
		return ret;

	tvd->std = &tvd_stds[1];	/* PAL */
	tvd_fill_fmt(&tvd->fmt, tvd->std);

	ret = tvd_init_ctrls(tvd);
	if (ret)
		return ret;

	q = &tvd->queue;
	q->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	q->io_modes = VB2_MMAP | VB2_DMABUF;
	q->drv_priv = tvd;
	q->buf_struct_size = sizeof(struct tvd_buffer);
	q->ops = &tvd_vb2_ops;
	q->mem_ops = &vb2_dma_contig_memops;
	q->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
	q->lock = &tvd->lock;
	q->dev = dev;
	/* one buffer being written, one armed for the next frame */
	q->min_queued_buffers = 2;
	ret = vb2_queue_init(q);
	if (ret)
		return ret;

	vdev = &tvd->vdev;
	strscpy(vdev->name, "suniv-tvd", sizeof(vdev->name));
	vdev->fops = &tvd_fops;
	vdev->ioctl_ops = &tvd_ioctl_ops;
	vdev->v4l2_dev = &tvd->v4l2_dev;
	vdev->queue = q;
	vdev->lock = &tvd->lock;
	vdev->tvnorms = TVD_STDS;
	vdev->release = video_device_release_empty;
	vdev->device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING;
	video_set_drvdata(vdev, tvd);

	return video_register_device(vdev, VFL_TYPE_VIDEO, -1);
}

static void tvd_remove(struct platform_device *pdev)
{
	struct suniv_tvd *tvd = platform_get_drvdata(pdev);

	/* Files may stay open: stop the capture and switch off here */
	vb2_video_unregister_device(&tvd->vdev);

	mutex_lock(&tvd->lock);
	if (tvd->users)
		tvd_power_off(tvd);
	mutex_unlock(&tvd->lock);
}

static const struct of_device_id tvd_of_match[] = {
	{ .compatible = "allwinner,suniv-f1c100s-tvd" },
	{ }
};
MODULE_DEVICE_TABLE(of, tvd_of_match);

static struct platform_driver tvd_driver = {
	.probe = tvd_probe,
	.remove = tvd_remove,
	.driver = {
		.name = "suniv-tvd",
		.of_match_table = tvd_of_match,
	},
};
module_platform_driver(tvd_driver);

MODULE_DESCRIPTION("Allwinner F1C100s TV decoder driver");
MODULE_LICENSE("GPL");
