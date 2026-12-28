// SPDX-License-Identifier: GPL-2.0
/*
 * Allwinner D1/T113 TV decoder: composite video (CVBS) capture
 *
 * The registers are those of the D1s manual [1], which names the fields but
 * gives no values for them. The decoder settings are the ones Allwinner's
 * GPL driver [2] writes for NTSC and PAL composite input, as register words.
 * The 3D comb filter is left off.
 *
 * [1] Allwinner D1s User Manual v1.0, section 6.2
 * [2] Allwinner D1 BSP, linux-5.4, drivers/media/platform/sunxi-tvd/
 *     bsp_tvd.c, tvd_config(), as in github.com/rvboards/
 *     linux_kernel_for_d1
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/reset.h>
#include <linux/slab.h>

#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-event.h>
#include <media/v4l2-fh.h>
#include <media/v4l2-ioctl.h>
#include <media/videobuf2-dma-contig.h>
#include <media/videobuf2-v4l2.h>

/* TVD_TOP: the analog front end */
#define TVD_TOP_MAP			0x000
#define TVD_TOP_MAP_ADC_MAP		GENMASK(1, 0)
#define TVD_TOP_MAP_ADC_MAP_CVBS	1
#define TVD_TOP_MAP_TVIN1		BIT(4)
#define TVD_TOP_CTL			0x024
#define TVD_TOP_CTL_LPF_DIG_EN		BIT(4)
#define TVD_TOP_ADC_CTL			0x028
#define TVD_TOP_ADC_CTL_ADC_EN		BIT(0)
#define TVD_TOP_ADC_CTL_AFE_EN		BIT(1)
#define TVD_TOP_ADC_CFG			0x02c
/* bias 2 for the eight stages, clamp step 7, data delayed by half a cycle */
#define TVD_TOP_ADC_CFG_INIT		0x1007aaaa

/* TVD0: the decoder */
#define TVD_EN				0x000
#define TVD_EN_DECODER			BIT(0)
#define TVD_MODE			0x004
#define TVD_CLAMP_AGC1			0x008
#define TVD_HLOCK2			0x014
#define TVD_HLOCK5			0x020
#define TVD_VLOCK1			0x024
#define TVD_CLOCK1			0x030
#define TVD_CLOCK2			0x034	/* fsc / 27 MHz * 2^32 */
#define TVD_YC_SEP1			0x040
#define TVD_YC_SEP2			0x044
#define TVD_ENHANCE1			0x050
#define TVD_ENHANCE1_INIT		0x14000000	/* no sharpening */
#define TVD_ENHANCE1_CONTRAST		GENMASK(15, 8)	/* 0x80: 1x */
#define TVD_ENHANCE1_BRIGHTNESS		GENMASK(23, 16)	/* 0x20: no offset */
#define TVD_ENHANCE2			0x054
#define TVD_ENHANCE2_INIT		0x00000700	/* chroma enhance, high */
#define TVD_ENHANCE2_SATURATION		GENMASK(7, 0)	/* 0x80: 1x */
#define TVD_ENHANCE3			0x058
#define TVD_WB1				0x060
#define TVD_WB1_EN			BIT(0)
#define TVD_WB1_YUV422			BIT(1)
#define TVD_WB1_FRAME			BIT(5)
#define TVD_WB1_ADDR_VALID		BIT(8)
#define TVD_WB1_STRIDE			GENMASK(27, 16)
#define TVD_WB1_YUV420_FILTER		BIT(28)
#define TVD_WB2				0x064
#define TVD_WB2_WIDTH			GENMASK(11, 0)
#define TVD_WB2_LINES			GENMASK(26, 16)	/* per field */
#define TVD_WB_Y			0x068
#define TVD_WB_C			0x06c
#define TVD_IRQ_EN			0x080
#define TVD_IRQ_STATUS			0x090
#define TVD_IRQ_FRAME_DONE		BIT(24)
#define TVD_DEBUG4			0x10c
#define TVD_DEBUG5			0x110
#define TVD_DEBUG14			0x134
#define TVD_STATUS			0x18c	/* TVD_STATUS4 of [1] */
#define TVD_STATUS_NO_SIGNAL		BIT(0)
#define TVD_STATUS_H_LOCK		BIT(1)
#define TVD_STATUS_V_LOCK		BIT(2)
#define TVD_STATUS_C_LOCK		BIT(3)
#define TVD_STATUS_625_LINES		BIT(18)

#define TVD_MOD_RATE			27000000
/* the status is wrong for up to 200 ms after the decoder starts (measured) */
#define TVD_SETTLE_MS			300
#define TVD_WIDTH			720
#define TVD_NUM_INPUTS			2
#define TVD_STDS			(V4L2_STD_NTSC | V4L2_STD_PAL)

/* fsc / 27 MHz * 2^32 */
#define TVD_FSC_NTSC			0x21f07c1f	/* 315 / 88 MHz */
#define TVD_FSC_PAL			0x2a098acb	/* 4.43361875 MHz */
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
	const struct tvd_reg *regs;
	unsigned int num_regs;
};

/* tvd_config() of [2] for composite input: what both standards share */
static const struct tvd_reg tvd_regs_common[] = {
	{ TVD_MODE, 0x00000120 },
	{ 0x00c, 0x86826440 }, { 0x010, 0x20000000 }, { 0x018, 0x0fe9502d },
	{ 0x01c, 0x3e3e8000 }, { 0x028, 0x000e0070 },
	{ 0x100, 0x00104000 }, { 0x104, 0x00000450 }, { 0x108, 0x03200000 },
	{ 0x114, 0xb9aac9bd }, { 0x118, 0x005ec829 },
	{ 0x11c, TVD_FSC_NTSC }, { 0x120, TVD_FSC_PAL_NC },
	{ 0x124, TVD_FSC_PAL_M }, { 0x128, TVD_FSC_PAL },
	{ 0x12c, 0xffffffff }, { 0x130, 0xffffffff },
};

static const struct tvd_reg tvd_regs_ntsc[] = {
	{ TVD_CLAMP_AGC1, 0xa001dd03 }, { TVD_HLOCK2, 0x4ed60000 },
	{ TVD_HLOCK5, 0x42225082 }, { TVD_VLOCK1, 0x00610220 },
	{ TVD_CLOCK1, 0x04463201 }, { TVD_CLOCK2, TVD_FSC_NTSC },
	{ TVD_YC_SEP1, 0x05004209 }, { TVD_YC_SEP2, 0x0b1543fa },
	{ TVD_ENHANCE3, 0x15b80811 }, { TVD_DEBUG4, 0xc89c1819 },
	{ TVD_DEBUG5, 0x06e81dc0 }, { TVD_DEBUG14, 0x0021b08a },
};

static const struct tvd_reg tvd_regs_pal[] = {
	{ TVD_CLAMP_AGC1, 0x9001dc03 }, { TVD_HLOCK2, 0x4ed60001 },
	{ TVD_HLOCK5, 0x42225089 }, { TVD_VLOCK1, 0x00c102a1 },
	{ TVD_CLOCK1, 0x04463203 }, { TVD_CLOCK2, TVD_FSC_PAL },
	{ TVD_YC_SEP1, 0x0100426c }, { TVD_YC_SEP2, 0x0b1441fa },
	{ TVD_ENHANCE3, 0x05b80811 }, { TVD_DEBUG4, 0xcc9c1819 },
	{ TVD_DEBUG5, 0x0ae81dc0 }, { TVD_DEBUG14, 0x0021b08c },
};

static const struct tvd_std tvd_stds[] = {
	{
		.std = V4L2_STD_NTSC,
		.height = 480,
		.frame_period = { 1001, 30000 },
		.regs = tvd_regs_ntsc,
		.num_regs = ARRAY_SIZE(tvd_regs_ntsc),
	}, {
		.std = V4L2_STD_PAL,
		.height = 576,
		.frame_period = { 1, 25 },
		.regs = tvd_regs_pal,
		.num_regs = ARRAY_SIZE(tvd_regs_pal),
	},
};

struct tvd_buffer {
	struct vb2_v4l2_buffer vb;
	struct list_head list;
};

struct sun20i_tvd {
	struct device *dev;
	void __iomem *regs;
	void __iomem *top;
	struct clk_bulk_data *clks;
	int num_clks;
	struct clk *mod_clk;
	struct reset_control *rst;
	int irq;

	struct v4l2_device v4l2_dev;
	struct video_device vdev;
	struct vb2_queue queue;
	struct v4l2_ctrl_handler ctrls;
	/* serialises the ioctls, open/release and the power state */
	struct mutex lock;
	unsigned int users;

	const struct tvd_std *std;
	unsigned int input;
	struct v4l2_pix_format fmt;
	/* jiffies from which the status is valid */
	unsigned long settled;

	/* protects the buffers below, shared with the interrupt handler */
	spinlock_t qlock;
	struct list_head queued;
	struct tvd_buffer *active;	/* being written */
	struct tvd_buffer *pending;	/* latched at the next frame start */
	unsigned int sequence;
};

static inline void tvd_write(struct sun20i_tvd *tvd, u32 reg, u32 val)
{
	writel(val, tvd->regs + reg);
}

static inline u32 tvd_read(struct sun20i_tvd *tvd, u32 reg)
{
	return readl(tvd->regs + reg);
}

static void tvd_update(struct sun20i_tvd *tvd, u32 reg, u32 mask, u32 val)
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
static void tvd_setup_decoder(struct sun20i_tvd *tvd)
{
	const struct tvd_std *std = tvd->std;
	unsigned int i;

	/* the order of [2]: front end on, decoder off, program, enable */
	writel(TVD_TOP_ADC_CFG_INIT, tvd->top + TVD_TOP_ADC_CFG);
	writel(TVD_TOP_CTL_LPF_DIG_EN, tvd->top + TVD_TOP_CTL);
	writel(TVD_TOP_ADC_CTL_ADC_EN | TVD_TOP_ADC_CTL_AFE_EN,
	       tvd->top + TVD_TOP_ADC_CTL);
	writel(FIELD_PREP(TVD_TOP_MAP_ADC_MAP, TVD_TOP_MAP_ADC_MAP_CVBS) |
	       (tvd->input ? TVD_TOP_MAP_TVIN1 : 0), tvd->top + TVD_TOP_MAP);

	tvd_write(tvd, TVD_WB1, 0);
	tvd_write(tvd, TVD_EN, 0);

	for (i = 0; i < ARRAY_SIZE(tvd_regs_common); i++)
		tvd_write(tvd, tvd_regs_common[i].reg, tvd_regs_common[i].val);
	for (i = 0; i < std->num_regs; i++)
		tvd_write(tvd, std->regs[i].reg, std->regs[i].val);
	tvd_write(tvd, TVD_ENHANCE1, TVD_ENHANCE1_INIT);
	tvd_write(tvd, TVD_ENHANCE2, TVD_ENHANCE2_INIT);

	tvd_write(tvd, TVD_EN, TVD_EN_DECODER);
	tvd->settled = jiffies + msecs_to_jiffies(TVD_SETTLE_MS);
}

/* The lock status, once the decoder has had the time to find it */
static u32 tvd_status(struct sun20i_tvd *tvd)
{
	unsigned long now = jiffies;

	if (time_before(now, tvd->settled))
		msleep(jiffies_to_msecs(tvd->settled - now));

	return tvd_read(tvd, TVD_STATUS);
}

static int tvd_power_on(struct sun20i_tvd *tvd)
{
	int ret;

	if (tvd->users++)
		return 0;

	/* The decoder needs exactly 27 MHz: hold the rate while it is open */
	ret = clk_set_rate_exclusive(tvd->mod_clk, TVD_MOD_RATE);
	if (ret)
		goto err;
	if (clk_get_rate(tvd->mod_clk) != TVD_MOD_RATE) {
		dev_err(tvd->dev, "module clock at %lu Hz, needs 27 MHz\n",
			clk_get_rate(tvd->mod_clk));
		ret = -EBUSY;
		goto err_rate;
	}

	ret = reset_control_deassert(tvd->rst);
	if (ret)
		goto err_rate;
	ret = clk_bulk_prepare_enable(tvd->num_clks, tvd->clks);
	if (ret)
		goto err_rst;

	tvd_setup_decoder(tvd);
	ret = v4l2_ctrl_handler_setup(&tvd->ctrls);
	if (ret)
		goto err_clk;

	return 0;

err_clk:
	clk_bulk_disable_unprepare(tvd->num_clks, tvd->clks);
err_rst:
	reset_control_assert(tvd->rst);
err_rate:
	clk_rate_exclusive_put(tvd->mod_clk);
err:
	tvd->users--;
	return ret;
}

static void tvd_power_off(struct sun20i_tvd *tvd)
{
	if (--tvd->users)
		return;

	tvd_write(tvd, TVD_EN, 0);
	writel(0, tvd->top + TVD_TOP_ADC_CTL);
	clk_bulk_disable_unprepare(tvd->num_clks, tvd->clks);
	reset_control_assert(tvd->rst);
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
static void tvd_program_buffer(struct sun20i_tvd *tvd, struct tvd_buffer *buf)
{
	dma_addr_t addr = vb2_dma_contig_plane_dma_addr(&buf->vb.vb2_buf, 0);

	tvd_write(tvd, TVD_WB_Y, addr);
	tvd_write(tvd, TVD_WB_C, addr + tvd->fmt.bytesperline * tvd->fmt.height);
	tvd_update(tvd, TVD_WB1, TVD_WB1_ADDR_VALID, TVD_WB1_ADDR_VALID);
}

static struct tvd_buffer *tvd_next_buffer(struct sun20i_tvd *tvd)
{
	struct tvd_buffer *buf;

	buf = list_first_entry_or_null(&tvd->queued, struct tvd_buffer, list);
	if (buf)
		list_del(&buf->list);

	return buf;
}

static irqreturn_t tvd_irq(int irq, void *data)
{
	struct sun20i_tvd *tvd = data;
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
	struct sun20i_tvd *tvd = vb2_get_drv_priv(q);

	if (*nplanes)
		return sizes[0] < tvd->fmt.sizeimage ? -EINVAL : 0;

	*nplanes = 1;
	sizes[0] = tvd->fmt.sizeimage;

	return 0;
}

static int tvd_buf_prepare(struct vb2_buffer *vb)
{
	struct sun20i_tvd *tvd = vb2_get_drv_priv(vb->vb2_queue);

	if (vb2_plane_size(vb, 0) < tvd->fmt.sizeimage)
		return -EINVAL;
	vb2_set_plane_payload(vb, 0, tvd->fmt.sizeimage);

	return 0;
}

static void tvd_buf_queue(struct vb2_buffer *vb)
{
	struct sun20i_tvd *tvd = vb2_get_drv_priv(vb->vb2_queue);
	struct tvd_buffer *buf = to_tvd_buffer(to_vb2_v4l2_buffer(vb));
	unsigned long flags;

	spin_lock_irqsave(&tvd->qlock, flags);
	list_add_tail(&buf->list, &tvd->queued);
	spin_unlock_irqrestore(&tvd->qlock, flags);
}

static void tvd_return_buffers(struct sun20i_tvd *tvd,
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

static int tvd_start_streaming(struct vb2_queue *q, unsigned int count)
{
	struct sun20i_tvd *tvd = vb2_get_drv_priv(q);
	unsigned long flags;
	u32 wb1;

	tvd_write(tvd, TVD_WB2,
		  FIELD_PREP(TVD_WB2_LINES, tvd->fmt.height / 2) |
		  FIELD_PREP(TVD_WB2_WIDTH, tvd->fmt.width));
	wb1 = FIELD_PREP(TVD_WB1_STRIDE, tvd->fmt.bytesperline) | TVD_WB1_FRAME;
	if (tvd->fmt.pixelformat == V4L2_PIX_FMT_NV16)
		wb1 |= TVD_WB1_YUV422;
	else
		wb1 |= TVD_WB1_YUV420_FILTER;
	tvd_write(tvd, TVD_WB1, wb1);

	spin_lock_irqsave(&tvd->qlock, flags);
	tvd->sequence = 0;
	tvd->active = NULL;
	tvd->pending = tvd_next_buffer(tvd);
	tvd_program_buffer(tvd, tvd->pending);
	spin_unlock_irqrestore(&tvd->qlock, flags);

	tvd_write(tvd, TVD_IRQ_STATUS, ~0);
	tvd_write(tvd, TVD_IRQ_EN, TVD_IRQ_FRAME_DONE);
	tvd_update(tvd, TVD_WB1, TVD_WB1_EN, TVD_WB1_EN);

	return 0;
}

static void tvd_stop_streaming(struct vb2_queue *q)
{
	struct sun20i_tvd *tvd = vb2_get_drv_priv(q);

	tvd_write(tvd, TVD_IRQ_EN, 0);
	tvd_update(tvd, TVD_WB1, TVD_WB1_EN, 0);
	tvd_write(tvd, TVD_IRQ_STATUS, ~0);
	synchronize_irq(tvd->irq);
	/* let a frame in flight finish */
	msleep(50);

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
	struct sun20i_tvd *tvd = container_of(ctrl->handler, struct sun20i_tvd,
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
	case V4L2_CID_SATURATION:
		tvd_update(tvd, TVD_ENHANCE2, TVD_ENHANCE2_SATURATION,
			   FIELD_PREP(TVD_ENHANCE2_SATURATION, ctrl->val));
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static const struct v4l2_ctrl_ops tvd_ctrl_ops = {
	.s_ctrl = tvd_s_ctrl,
};

static int tvd_init_ctrls(struct sun20i_tvd *tvd)
{
	struct v4l2_ctrl_handler *hdl = &tvd->ctrls;

	v4l2_ctrl_handler_init(hdl, 3);
	v4l2_ctrl_new_std(hdl, &tvd_ctrl_ops, V4L2_CID_BRIGHTNESS,
			  0, 255, 1, 0x20);
	v4l2_ctrl_new_std(hdl, &tvd_ctrl_ops, V4L2_CID_CONTRAST,
			  0, 255, 1, 0x80);
	v4l2_ctrl_new_std(hdl, &tvd_ctrl_ops, V4L2_CID_SATURATION,
			  0, 255, 1, 0x80);
	if (hdl->error)
		return hdl->error;
	tvd->v4l2_dev.ctrl_handler = hdl;

	return 0;
}

/* --- ioctls ------------------------------------------------------------ */

static int tvd_querycap(struct file *file, void *priv,
			struct v4l2_capability *cap)
{
	strscpy(cap->driver, "sun20i-d1-tvd", sizeof(cap->driver));
	strscpy(cap->card, "Allwinner D1 TV decoder", sizeof(cap->card));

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
	struct sun20i_tvd *tvd = video_drvdata(file);

	tvd_fill_fmt(&f->fmt.pix, tvd->std);

	return 0;
}

static int tvd_g_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	struct sun20i_tvd *tvd = video_drvdata(file);

	f->fmt.pix = tvd->fmt;

	return 0;
}

static int tvd_s_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	struct sun20i_tvd *tvd = video_drvdata(file);

	if (vb2_is_busy(&tvd->queue))
		return -EBUSY;
	tvd_fill_fmt(&f->fmt.pix, tvd->std);
	tvd->fmt = f->fmt.pix;

	return 0;
}

static int tvd_enum_framesizes(struct file *file, void *priv,
			       struct v4l2_frmsizeenum *fsize)
{
	struct sun20i_tvd *tvd = video_drvdata(file);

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
	struct sun20i_tvd *tvd = video_drvdata(file);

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
	struct sun20i_tvd *tvd = video_drvdata(file);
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

	status = tvd_status(tvd);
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
	struct sun20i_tvd *tvd = video_drvdata(file);

	*i = tvd->input;

	return 0;
}

static int tvd_s_input(struct file *file, void *priv, unsigned int i)
{
	struct sun20i_tvd *tvd = video_drvdata(file);

	if (i >= TVD_NUM_INPUTS)
		return -EINVAL;
	if (i == tvd->input)
		return 0;
	if (vb2_is_busy(&tvd->queue))
		return -EBUSY;

	tvd->input = i;
	writel(FIELD_PREP(TVD_TOP_MAP_ADC_MAP, TVD_TOP_MAP_ADC_MAP_CVBS) |
	       (i ? TVD_TOP_MAP_TVIN1 : 0), tvd->top + TVD_TOP_MAP);
	tvd->settled = jiffies + msecs_to_jiffies(TVD_SETTLE_MS);

	return 0;
}

static int tvd_g_std(struct file *file, void *priv, v4l2_std_id *std)
{
	struct sun20i_tvd *tvd = video_drvdata(file);

	*std = tvd->std->std;

	return 0;
}

static int tvd_s_std(struct file *file, void *priv, v4l2_std_id id)
{
	struct sun20i_tvd *tvd = video_drvdata(file);
	const struct tvd_std *std = tvd_find_std(id);

	if (!std)
		return -EINVAL;
	if (std == tvd->std)
		return 0;
	if (vb2_is_busy(&tvd->queue))
		return -EBUSY;

	tvd->std = std;
	tvd_fill_fmt(&tvd->fmt, std);
	tvd_setup_decoder(tvd);

	return v4l2_ctrl_handler_setup(&tvd->ctrls);
}

static int tvd_querystd(struct file *file, void *priv, v4l2_std_id *std)
{
	struct sun20i_tvd *tvd = video_drvdata(file);
	u32 status = tvd_status(tvd);

	if ((status & TVD_STATUS_NO_SIGNAL) || !(status & TVD_STATUS_V_LOCK))
		*std = V4L2_STD_UNKNOWN;
	else if (status & TVD_STATUS_625_LINES)
		*std &= V4L2_STD_625_50;
	else
		*std &= V4L2_STD_525_60;

	return 0;
}

static int tvd_g_parm(struct file *file, void *priv,
		      struct v4l2_streamparm *a)
{
	struct sun20i_tvd *tvd = video_drvdata(file);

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
	struct sun20i_tvd *tvd = video_drvdata(file);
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
	struct sun20i_tvd *tvd = video_drvdata(file);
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
	struct sun20i_tvd *tvd = container_of(v4l2_dev, struct sun20i_tvd,
					     v4l2_dev);

	v4l2_ctrl_handler_free(&tvd->ctrls);
	mutex_destroy(&tvd->lock);
	kfree(tvd);
}

static void tvd_v4l2_put(void *data)
{
	struct sun20i_tvd *tvd = data;

	v4l2_device_unregister(&tvd->v4l2_dev);
	v4l2_device_put(&tvd->v4l2_dev);
}

static int tvd_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct video_device *vdev;
	struct sun20i_tvd *tvd;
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

	tvd->top = devm_platform_ioremap_resource(pdev, 1);
	if (IS_ERR(tvd->top))
		return PTR_ERR(tvd->top);

	/* the bus clocks of the decoder and of the front end, module, MBUS */
	tvd->num_clks = devm_clk_bulk_get_all(dev, &tvd->clks);
	if (tvd->num_clks < 0)
		return dev_err_probe(dev, tvd->num_clks,
				     "Failed to get the clocks\n");
	tvd->mod_clk = devm_clk_get(dev, "mod");
	if (IS_ERR(tvd->mod_clk))
		return dev_err_probe(dev, PTR_ERR(tvd->mod_clk),
				     "Failed to get the module clock\n");
	tvd->rst = devm_reset_control_array_get_exclusive(dev);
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
	strscpy(vdev->name, "sun20i-d1-tvd", sizeof(vdev->name));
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
	struct sun20i_tvd *tvd = platform_get_drvdata(pdev);

	/* Files may stay open: stop the capture and switch off here */
	vb2_video_unregister_device(&tvd->vdev);

	mutex_lock(&tvd->lock);
	if (tvd->users)
		tvd_power_off(tvd);
	mutex_unlock(&tvd->lock);
}

static const struct of_device_id tvd_of_match[] = {
	{ .compatible = "allwinner,sun20i-d1-tvd" },
	{ }
};
MODULE_DEVICE_TABLE(of, tvd_of_match);

static struct platform_driver tvd_driver = {
	.probe = tvd_probe,
	.remove = tvd_remove,
	.driver = {
		.name = "sun20i-d1-tvd",
		.of_match_table = tvd_of_match,
	},
};
module_platform_driver(tvd_driver);

MODULE_DESCRIPTION("Allwinner D1/T113 TV decoder driver");
MODULE_LICENSE("GPL");
