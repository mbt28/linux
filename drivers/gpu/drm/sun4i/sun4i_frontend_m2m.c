// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Memory-to-memory scaler on the display frontend's write-back
 *
 * The frontend scales a picture and converts it to RGB for the backend.
 * With its write-back enabled, it writes the result to memory instead
 * (F1C200s User Manual, 5.2: FRM_CTRL WB_EN and OUT_CTRL, WB_ADDR, the
 * write-back end interrupt), which makes it a memory-to-memory engine:
 * NV12 (linear or in 32x32 tiles), NV16, YUYV or XRGB in, XRGB out,
 * scaled from 1/16 to 32 times in one pass.
 *
 * A plane may need the frontend at any time, and it comes first: a job
 * that finds a plane using the frontend returns its buffers in error, and
 * sun4i_frontend_init() waits for a running job to end.
 */

#include <linux/interrupt.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/slab.h>
#include <linux/regmap.h>
#include <linux/workqueue.h>

#include <drm/drm_color_mgmt.h>
#include <drm/drm_plane.h>

#include <media/v4l2-device.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-mem2mem.h>
#include <media/videobuf2-dma-contig.h>

#include "sun4i_frontend.h"

#define SUN4I_FE_M2M_NAME	"sun4i-frontend-m2m"

/* the manual's limits */
#define SUN4I_FE_M2M_MIN_SIZE	8U
#define SUN4I_FE_M2M_MAX_IN	2048U
#define SUN4I_FE_M2M_MAX_OUT	1280U
#define SUN4I_FE_M2M_MAX_DOWN	16U
#define SUN4I_FE_M2M_MAX_UP	32U

#define SUN4I_FE_M2M_TIMEOUT_MS	500

struct sun4i_frontend_m2m {
	struct device		*dev;
	struct sun4i_frontend	*frontend;	/* gone once unbound */
	struct v4l2_device	v4l2_dev;
	struct video_device	vfd;
	struct v4l2_m2m_dev	*m2m_dev;
	struct mutex		lock;		/* the video device and queues */
	struct delayed_work	watchdog;
};

struct sun4i_fe_m2m_ctx {
	struct v4l2_fh			fh;
	struct sun4i_frontend_m2m	*m2m;
	struct v4l2_pix_format		src_fmt;
	struct v4l2_pix_format		dst_fmt;
	u32				src_sequence;
	u32				dst_sequence;
};

static const u32 sun4i_fe_m2m_src_formats[] = {
	V4L2_PIX_FMT_NV12,
	V4L2_PIX_FMT_NV12_32L32,
	V4L2_PIX_FMT_NV16,
	V4L2_PIX_FMT_YUYV,
	V4L2_PIX_FMT_XBGR32,
};

static struct sun4i_fe_m2m_ctx *sun4i_fe_m2m_file2ctx(struct file *file)
{
	return container_of(file_to_v4l2_fh(file), struct sun4i_fe_m2m_ctx, fh);
}

static bool sun4i_fe_m2m_is_yuv(u32 pixelformat)
{
	return pixelformat != V4L2_PIX_FMT_XBGR32;
}

/* the size of the luma plane, which the chroma plane follows */
static unsigned int sun4i_fe_m2m_luma_size(const struct v4l2_pix_format *fmt)
{
	if (fmt->pixelformat == V4L2_PIX_FMT_NV12_32L32)
		return fmt->bytesperline * ALIGN(fmt->height, 32);

	return fmt->bytesperline * fmt->height;
}

static void sun4i_fe_m2m_prepare_format(struct v4l2_pix_format *fmt)
{
	fmt->width = ALIGN(fmt->width, 2);
	fmt->height = ALIGN(fmt->height, 2);
	fmt->field = V4L2_FIELD_NONE;

	switch (fmt->pixelformat) {
	case V4L2_PIX_FMT_NV12_32L32:
		fmt->bytesperline = ALIGN(fmt->width, 32);
		fmt->sizeimage = sun4i_fe_m2m_luma_size(fmt) +
				 fmt->bytesperline * ALIGN(fmt->height / 2, 32);
		break;
	case V4L2_PIX_FMT_NV12:
		fmt->bytesperline = ALIGN(fmt->width, 4);
		fmt->sizeimage = fmt->bytesperline * fmt->height * 3 / 2;
		break;
	case V4L2_PIX_FMT_NV16:
		fmt->bytesperline = ALIGN(fmt->width, 4);
		fmt->sizeimage = fmt->bytesperline * fmt->height * 2;
		break;
	case V4L2_PIX_FMT_YUYV:
		fmt->bytesperline = fmt->width * 2;
		fmt->sizeimage = fmt->bytesperline * fmt->height;
		break;
	default:
		fmt->bytesperline = fmt->width * 4;
		fmt->sizeimage = fmt->bytesperline * fmt->height;
		break;
	}
}

/*
 * Ends the running job, from the interrupt or the watchdog. Returns false
 * if it has already ended.
 */
static bool sun4i_fe_m2m_job_end(struct sun4i_frontend_m2m *m2m,
				 enum vb2_buffer_state state)
{
	struct sun4i_frontend *frontend = m2m->frontend;
	struct sun4i_fe_m2m_ctx *ctx;
	unsigned long flags;

	spin_lock_irqsave(&frontend->m2m_lock, flags);
	if (!frontend->m2m_busy) {
		spin_unlock_irqrestore(&frontend->m2m_lock, flags);
		return false;
	}

	/* idle, and with the output to the backend back on for a plane */
	regmap_write(frontend->regs, SUN4I_FRONTEND_INT_EN_REG, 0);
	regmap_write(frontend->regs, SUN4I_FRONTEND_INT_STATUS_REG,
		     SUN4I_FRONTEND_INT_WB_END);
	regmap_update_bits(frontend->regs, SUN4I_FRONTEND_FRM_CTRL_REG,
			   SUN4I_FRONTEND_FRM_CTRL_FRM_START |
			   SUN4I_FRONTEND_FRM_CTRL_OUT_CTRL |
			   SUN4I_FRONTEND_FRM_CTRL_WB_EN, 0);
	frontend->m2m_busy = false;
	spin_unlock_irqrestore(&frontend->m2m_lock, flags);

	wake_up_all(&frontend->m2m_wait);

	ctx = v4l2_m2m_get_curr_priv(m2m->m2m_dev);
	if (ctx)
		v4l2_m2m_buf_done_and_job_finish(m2m->m2m_dev, ctx->fh.m2m_ctx,
						 state);

	return true;
}

static void sun4i_fe_m2m_device_run(void *priv)
{
	struct sun4i_fe_m2m_ctx *ctx = priv;
	struct sun4i_frontend_m2m *m2m = ctx->m2m;
	struct sun4i_frontend *frontend = m2m->frontend;
	const struct v4l2_pix_format *src = &ctx->src_fmt;
	const struct v4l2_pix_format *dst = &ctx->dst_fmt;
	unsigned int cw = src->width, ch = src->height;
	struct regmap *regs = frontend->regs;
	struct vb2_v4l2_buffer *in, *out;
	u32 mod, fmt, ps, stride;
	unsigned long flags;
	dma_addr_t in_addr;
	unsigned int i;

	in = v4l2_m2m_next_src_buf(ctx->fh.m2m_ctx);
	out = v4l2_m2m_next_dst_buf(ctx->fh.m2m_ctx);
	v4l2_m2m_buf_copy_metadata(in, out);
	in->sequence = ctx->src_sequence++;
	out->sequence = ctx->dst_sequence++;

	spin_lock_irqsave(&frontend->m2m_lock, flags);
	if (frontend->plane_active) {
		spin_unlock_irqrestore(&frontend->m2m_lock, flags);
		v4l2_m2m_buf_done_and_job_finish(m2m->m2m_dev, ctx->fh.m2m_ctx,
						 VB2_BUF_STATE_ERROR);
		return;
	}
	frontend->m2m_busy = true;
	spin_unlock_irqrestore(&frontend->m2m_lock, flags);

	/*
	 * A plane leaves FRM_START set: clear it, as the frame only starts
	 * when it is set again.
	 */
	regmap_update_bits(regs, SUN4I_FRONTEND_FRM_CTRL_REG,
			   SUN4I_FRONTEND_FRM_CTRL_FRM_START, 0);

	switch (src->pixelformat) {
	case V4L2_PIX_FMT_NV12_32L32:
		mod = SUN4I_FRONTEND_INPUT_FMT_DATA_MOD_MB32_SEMIPLANAR;
		fmt = SUN4I_FRONTEND_INPUT_FMT_DATA_FMT_YUV420;
		ps = SUN4I_FRONTEND_INPUT_FMT_DATA_PS_UV;
		cw = DIV_ROUND_UP(cw, 2);
		ch = DIV_ROUND_UP(ch, 2);
		break;
	case V4L2_PIX_FMT_NV12:
		mod = SUN4I_FRONTEND_INPUT_FMT_DATA_MOD_SEMIPLANAR;
		fmt = SUN4I_FRONTEND_INPUT_FMT_DATA_FMT_YUV420;
		ps = SUN4I_FRONTEND_INPUT_FMT_DATA_PS_UV;
		cw = DIV_ROUND_UP(cw, 2);
		ch = DIV_ROUND_UP(ch, 2);
		break;
	case V4L2_PIX_FMT_NV16:
		mod = SUN4I_FRONTEND_INPUT_FMT_DATA_MOD_SEMIPLANAR;
		fmt = SUN4I_FRONTEND_INPUT_FMT_DATA_FMT_YUV422;
		ps = SUN4I_FRONTEND_INPUT_FMT_DATA_PS_UV;
		cw = DIV_ROUND_UP(cw, 2);
		break;
	case V4L2_PIX_FMT_YUYV:
		mod = SUN4I_FRONTEND_INPUT_FMT_DATA_MOD_PACKED;
		fmt = SUN4I_FRONTEND_INPUT_FMT_DATA_FMT_YUV422;
		ps = SUN4I_FRONTEND_INPUT_FMT_DATA_PS_YUYV;
		cw = DIV_ROUND_UP(cw, 2);
		break;
	default:
		mod = SUN4I_FRONTEND_INPUT_FMT_DATA_MOD_PACKED;
		fmt = SUN4I_FRONTEND_INPUT_FMT_DATA_FMT_RGB;
		ps = SUN4I_FRONTEND_INPUT_FMT_DATA_PS_XRGB;
		break;
	}
	regmap_write(regs, SUN4I_FRONTEND_INPUT_FMT_REG, mod | fmt | ps);
	regmap_write(regs, SUN4I_FRONTEND_OUTPUT_FMT_REG,
		     SUN4I_FRONTEND_OUTPUT_FMT_DATA_FMT_XRGB8888);

	in_addr = vb2_dma_contig_plane_dma_addr(&in->vb2_buf, 0);
	if (src->pixelformat == V4L2_PIX_FMT_NV12_32L32) {
		u32 x1 = SUN4I_FRONTEND_TB_OFF_X1((src->width - 1) & 31);

		stride = SUN4I_FRONTEND_LINESTRD_TILED(src->bytesperline);
		regmap_write(regs, SUN4I_FRONTEND_TB_OFF0_REG, x1);
		regmap_write(regs, SUN4I_FRONTEND_TB_OFF1_REG, x1);
	} else {
		stride = src->bytesperline;
	}
	regmap_write(regs, SUN4I_FRONTEND_LINESTRD0_REG, stride);
	regmap_write(regs, SUN4I_FRONTEND_LINESTRD1_REG, stride);
	regmap_write(regs, SUN4I_FRONTEND_BUF_ADDR0_REG, in_addr);
	regmap_write(regs, SUN4I_FRONTEND_BUF_ADDR1_REG,
		     in_addr + sun4i_fe_m2m_luma_size(src));

	/* YUV to RGB as the source's encoding and range say */
	if (sun4i_fe_m2m_is_yuv(src->pixelformat)) {
		enum v4l2_ycbcr_encoding enc = src->ycbcr_enc;
		enum v4l2_quantization quant = src->quantization;
		struct drm_plane_state state = { };
		const u32 *coef;

		if (enc == V4L2_YCBCR_ENC_DEFAULT)
			enc = V4L2_MAP_YCBCR_ENC_DEFAULT(src->colorspace);
		if (quant == V4L2_QUANTIZATION_DEFAULT)
			quant = V4L2_MAP_QUANTIZATION_DEFAULT(false,
							      src->colorspace,
							      enc);

		state.color_encoding = enc == V4L2_YCBCR_ENC_709 ?
				       DRM_COLOR_YCBCR_BT709 :
				       DRM_COLOR_YCBCR_BT601;
		state.color_range = quant == V4L2_QUANTIZATION_FULL_RANGE ?
				    DRM_COLOR_YCBCR_FULL_RANGE :
				    DRM_COLOR_YCBCR_LIMITED_RANGE;
		coef = sunxi_yuv2rgb_coef(&state);

		for (i = 0; i < ARRAY_SIZE(sunxi_bt601_yuv2rgb_coef); i++)
			regmap_write(regs, SUN4I_FRONTEND_CSC_COEF_REG(i),
				     coef[i]);
		regmap_update_bits(regs, SUN4I_FRONTEND_BYPASS_REG,
				   SUN4I_FRONTEND_BYPASS_CSC_EN, 0);
	} else {
		regmap_update_bits(regs, SUN4I_FRONTEND_BYPASS_REG,
				   SUN4I_FRONTEND_BYPASS_CSC_EN,
				   SUN4I_FRONTEND_BYPASS_CSC_EN);
	}

	/* both channels to the destination size */
	regmap_write(regs, SUN4I_FRONTEND_CH0_INSIZE_REG,
		     SUN4I_FRONTEND_INSIZE(src->height, src->width));
	regmap_write(regs, SUN4I_FRONTEND_CH1_INSIZE_REG,
		     SUN4I_FRONTEND_INSIZE(ch, cw));
	regmap_write(regs, SUN4I_FRONTEND_CH0_OUTSIZE_REG,
		     SUN4I_FRONTEND_OUTSIZE(dst->height, dst->width));
	regmap_write(regs, SUN4I_FRONTEND_CH1_OUTSIZE_REG,
		     SUN4I_FRONTEND_OUTSIZE(dst->height, dst->width));
	regmap_write(regs, SUN4I_FRONTEND_CH0_HORZFACT_REG,
		     (src->width << 16) / dst->width);
	regmap_write(regs, SUN4I_FRONTEND_CH1_HORZFACT_REG,
		     (cw << 16) / dst->width);
	regmap_write(regs, SUN4I_FRONTEND_CH0_VERTFACT_REG,
		     (src->height << 16) / dst->height);
	regmap_write(regs, SUN4I_FRONTEND_CH1_VERTFACT_REG,
		     (ch << 16) / dst->height);
	sun4i_frontend_update_phases(frontend,
				     src->pixelformat != V4L2_PIX_FMT_YUYV &&
				     src->pixelformat != V4L2_PIX_FMT_XBGR32);

	/* one frame, written back instead of sent to the backend */
	regmap_write(regs, SUN4I_FRONTEND_WB_ADDR_REG,
		     vb2_dma_contig_plane_dma_addr(&out->vb2_buf, 0));
	regmap_write(regs, SUN4I_FRONTEND_INT_STATUS_REG,
		     SUN4I_FRONTEND_INT_WB_END);
	regmap_write(regs, SUN4I_FRONTEND_INT_EN_REG, SUN4I_FRONTEND_INT_WB_END);
	regmap_update_bits(regs, SUN4I_FRONTEND_FRM_CTRL_REG,
			   SUN4I_FRONTEND_FRM_CTRL_OUT_CTRL |
			   SUN4I_FRONTEND_FRM_CTRL_WB_EN |
			   SUN4I_FRONTEND_FRM_CTRL_REG_RDY,
			   SUN4I_FRONTEND_FRM_CTRL_OUT_CTRL |
			   SUN4I_FRONTEND_FRM_CTRL_WB_EN |
			   SUN4I_FRONTEND_FRM_CTRL_REG_RDY);

	schedule_delayed_work(&m2m->watchdog,
			      msecs_to_jiffies(SUN4I_FE_M2M_TIMEOUT_MS));

	regmap_update_bits(regs, SUN4I_FRONTEND_FRM_CTRL_REG,
			   SUN4I_FRONTEND_FRM_CTRL_FRM_START,
			   SUN4I_FRONTEND_FRM_CTRL_FRM_START);
}

static irqreturn_t sun4i_fe_m2m_irq(int irq, void *data)
{
	struct sun4i_frontend_m2m *m2m = data;
	u32 status;

	regmap_read(m2m->frontend->regs, SUN4I_FRONTEND_INT_STATUS_REG,
		    &status);
	if (!(status & SUN4I_FRONTEND_INT_WB_END))
		return IRQ_NONE;

	cancel_delayed_work(&m2m->watchdog);
	if (!sun4i_fe_m2m_job_end(m2m, VB2_BUF_STATE_DONE))
		regmap_write(m2m->frontend->regs, SUN4I_FRONTEND_INT_STATUS_REG,
			     SUN4I_FRONTEND_INT_WB_END);

	return IRQ_HANDLED;
}

static void sun4i_fe_m2m_watchdog(struct work_struct *work)
{
	struct sun4i_frontend_m2m *m2m =
		container_of(to_delayed_work(work), struct sun4i_frontend_m2m,
			     watchdog);

	if (sun4i_fe_m2m_job_end(m2m, VB2_BUF_STATE_ERROR))
		dev_err(m2m->frontend->dev, "write-back timed out\n");
}

static int sun4i_fe_m2m_querycap(struct file *file, void *priv,
				 struct v4l2_capability *cap)
{
	strscpy(cap->driver, SUN4I_FE_M2M_NAME, sizeof(cap->driver));
	strscpy(cap->card, "Allwinner display frontend", sizeof(cap->card));

	return 0;
}

static int sun4i_fe_m2m_enum_fmt_vid_out(struct file *file, void *priv,
					 struct v4l2_fmtdesc *f)
{
	if (f->index >= ARRAY_SIZE(sun4i_fe_m2m_src_formats))
		return -EINVAL;

	f->pixelformat = sun4i_fe_m2m_src_formats[f->index];

	return 0;
}

static int sun4i_fe_m2m_enum_fmt_vid_cap(struct file *file, void *priv,
					 struct v4l2_fmtdesc *f)
{
	if (f->index)
		return -EINVAL;

	/* little endian B, G, R, X: DRM_FORMAT_XRGB8888 */
	f->pixelformat = V4L2_PIX_FMT_XBGR32;

	return 0;
}

static int sun4i_fe_m2m_g_fmt_vid_out(struct file *file, void *priv,
				      struct v4l2_format *f)
{
	f->fmt.pix = sun4i_fe_m2m_file2ctx(file)->src_fmt;

	return 0;
}

static int sun4i_fe_m2m_g_fmt_vid_cap(struct file *file, void *priv,
				      struct v4l2_format *f)
{
	f->fmt.pix = sun4i_fe_m2m_file2ctx(file)->dst_fmt;

	return 0;
}

static void sun4i_fe_m2m_try_src(struct v4l2_pix_format *pix)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(sun4i_fe_m2m_src_formats); i++)
		if (pix->pixelformat == sun4i_fe_m2m_src_formats[i])
			break;
	if (i == ARRAY_SIZE(sun4i_fe_m2m_src_formats))
		pix->pixelformat = V4L2_PIX_FMT_NV12;

	pix->width = clamp(pix->width, SUN4I_FE_M2M_MIN_SIZE,
			   SUN4I_FE_M2M_MAX_IN);
	pix->height = clamp(pix->height, SUN4I_FE_M2M_MIN_SIZE,
			    SUN4I_FE_M2M_MAX_IN);
	sun4i_fe_m2m_prepare_format(pix);

	if (pix->colorspace == V4L2_COLORSPACE_DEFAULT)
		pix->colorspace = sun4i_fe_m2m_is_yuv(pix->pixelformat) ?
				  V4L2_COLORSPACE_SMPTE170M :
				  V4L2_COLORSPACE_SRGB;
	if (pix->ycbcr_enc != V4L2_YCBCR_ENC_601 &&
	    pix->ycbcr_enc != V4L2_YCBCR_ENC_709)
		pix->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	if (pix->quantization != V4L2_QUANTIZATION_FULL_RANGE &&
	    pix->quantization != V4L2_QUANTIZATION_LIM_RANGE)
		pix->quantization = V4L2_QUANTIZATION_DEFAULT;
}

/*
 * XRGB, within the size limits and the scaling ratios from the source. The
 * conversion always gives full range RGB, which is what the default
 * quantization means for RGB.
 */
static void sun4i_fe_m2m_try_dst(const struct v4l2_pix_format *src,
				 struct v4l2_pix_format *pix)
{
	pix->pixelformat = V4L2_PIX_FMT_XBGR32;
	pix->width = clamp(pix->width,
			   DIV_ROUND_UP(src->width, SUN4I_FE_M2M_MAX_DOWN),
			   src->width * SUN4I_FE_M2M_MAX_UP);
	pix->width = clamp(pix->width, SUN4I_FE_M2M_MIN_SIZE,
			   SUN4I_FE_M2M_MAX_OUT);
	pix->height = clamp(pix->height,
			    DIV_ROUND_UP(src->height, SUN4I_FE_M2M_MAX_DOWN),
			    src->height * SUN4I_FE_M2M_MAX_UP);
	pix->height = clamp(pix->height, SUN4I_FE_M2M_MIN_SIZE,
			    SUN4I_FE_M2M_MAX_OUT);
	sun4i_fe_m2m_prepare_format(pix);

	/* the colorimetry follows the source, as for any m2m device */
	pix->colorspace = src->colorspace;
	pix->xfer_func = src->xfer_func;
	pix->ycbcr_enc = src->ycbcr_enc;
	pix->quantization = src->quantization;
}

static int sun4i_fe_m2m_try_fmt_vid_out(struct file *file, void *priv,
					struct v4l2_format *f)
{
	sun4i_fe_m2m_try_src(&f->fmt.pix);

	return 0;
}

static int sun4i_fe_m2m_try_fmt_vid_cap(struct file *file, void *priv,
					struct v4l2_format *f)
{
	struct sun4i_fe_m2m_ctx *ctx = sun4i_fe_m2m_file2ctx(file);

	sun4i_fe_m2m_try_dst(&ctx->src_fmt, &f->fmt.pix);

	return 0;
}

static int sun4i_fe_m2m_s_fmt_vid_out(struct file *file, void *priv,
				      struct v4l2_format *f)
{
	struct sun4i_fe_m2m_ctx *ctx = sun4i_fe_m2m_file2ctx(file);
	struct vb2_queue *dst_vq;

	if (vb2_is_busy(v4l2_m2m_get_vq(ctx->fh.m2m_ctx, f->type)))
		return -EBUSY;

	sun4i_fe_m2m_try_src(&f->fmt.pix);
	ctx->src_fmt = f->fmt.pix;

	/* the destination follows, within the scaling ratios */
	dst_vq = v4l2_m2m_get_vq(ctx->fh.m2m_ctx,
				 V4L2_BUF_TYPE_VIDEO_CAPTURE);
	if (!vb2_is_busy(dst_vq))
		sun4i_fe_m2m_try_dst(&ctx->src_fmt, &ctx->dst_fmt);

	return 0;
}

static int sun4i_fe_m2m_s_fmt_vid_cap(struct file *file, void *priv,
				      struct v4l2_format *f)
{
	struct sun4i_fe_m2m_ctx *ctx = sun4i_fe_m2m_file2ctx(file);

	if (vb2_is_busy(v4l2_m2m_get_vq(ctx->fh.m2m_ctx, f->type)))
		return -EBUSY;

	sun4i_fe_m2m_try_dst(&ctx->src_fmt, &f->fmt.pix);
	ctx->dst_fmt = f->fmt.pix;

	return 0;
}

static const struct v4l2_ioctl_ops sun4i_fe_m2m_ioctl_ops = {
	.vidioc_querycap		= sun4i_fe_m2m_querycap,

	.vidioc_enum_fmt_vid_cap	= sun4i_fe_m2m_enum_fmt_vid_cap,
	.vidioc_g_fmt_vid_cap		= sun4i_fe_m2m_g_fmt_vid_cap,
	.vidioc_try_fmt_vid_cap		= sun4i_fe_m2m_try_fmt_vid_cap,
	.vidioc_s_fmt_vid_cap		= sun4i_fe_m2m_s_fmt_vid_cap,

	.vidioc_enum_fmt_vid_out	= sun4i_fe_m2m_enum_fmt_vid_out,
	.vidioc_g_fmt_vid_out		= sun4i_fe_m2m_g_fmt_vid_out,
	.vidioc_try_fmt_vid_out		= sun4i_fe_m2m_try_fmt_vid_out,
	.vidioc_s_fmt_vid_out		= sun4i_fe_m2m_s_fmt_vid_out,

	.vidioc_reqbufs			= v4l2_m2m_ioctl_reqbufs,
	.vidioc_querybuf		= v4l2_m2m_ioctl_querybuf,
	.vidioc_qbuf			= v4l2_m2m_ioctl_qbuf,
	.vidioc_dqbuf			= v4l2_m2m_ioctl_dqbuf,
	.vidioc_prepare_buf		= v4l2_m2m_ioctl_prepare_buf,
	.vidioc_create_bufs		= v4l2_m2m_ioctl_create_bufs,
	.vidioc_expbuf			= v4l2_m2m_ioctl_expbuf,

	.vidioc_streamon		= v4l2_m2m_ioctl_streamon,
	.vidioc_streamoff		= v4l2_m2m_ioctl_streamoff,
};

static int sun4i_fe_m2m_queue_setup(struct vb2_queue *vq,
				    unsigned int *nbuffers,
				    unsigned int *nplanes, unsigned int sizes[],
				    struct device *alloc_devs[])
{
	struct sun4i_fe_m2m_ctx *ctx = vb2_get_drv_priv(vq);
	struct v4l2_pix_format *fmt = V4L2_TYPE_IS_OUTPUT(vq->type) ?
				      &ctx->src_fmt : &ctx->dst_fmt;

	if (*nplanes)
		return sizes[0] < fmt->sizeimage ? -EINVAL : 0;

	sizes[0] = fmt->sizeimage;
	*nplanes = 1;

	return 0;
}

static int sun4i_fe_m2m_buf_prepare(struct vb2_buffer *vb)
{
	struct sun4i_fe_m2m_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);
	struct v4l2_pix_format *fmt = V4L2_TYPE_IS_OUTPUT(vb->vb2_queue->type) ?
				      &ctx->src_fmt : &ctx->dst_fmt;

	if (vb2_plane_size(vb, 0) < fmt->sizeimage)
		return -EINVAL;

	if (!V4L2_TYPE_IS_OUTPUT(vb->vb2_queue->type))
		vb2_set_plane_payload(vb, 0, fmt->sizeimage);

	return 0;
}

static int sun4i_fe_m2m_buf_out_validate(struct vb2_buffer *vb)
{
	struct vb2_v4l2_buffer *vbuf = to_vb2_v4l2_buffer(vb);

	if (vbuf->field == V4L2_FIELD_ANY)
		vbuf->field = V4L2_FIELD_NONE;

	return vbuf->field == V4L2_FIELD_NONE ? 0 : -EINVAL;
}

static void sun4i_fe_m2m_buf_queue(struct vb2_buffer *vb)
{
	struct sun4i_fe_m2m_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);

	v4l2_m2m_buf_queue(ctx->fh.m2m_ctx, to_vb2_v4l2_buffer(vb));
}

static void sun4i_fe_m2m_return_bufs(struct vb2_queue *vq,
				     enum vb2_buffer_state state)
{
	struct sun4i_fe_m2m_ctx *ctx = vb2_get_drv_priv(vq);
	struct vb2_v4l2_buffer *vbuf;

	for (;;) {
		if (V4L2_TYPE_IS_OUTPUT(vq->type))
			vbuf = v4l2_m2m_src_buf_remove(ctx->fh.m2m_ctx);
		else
			vbuf = v4l2_m2m_dst_buf_remove(ctx->fh.m2m_ctx);
		if (!vbuf)
			break;
		v4l2_m2m_buf_done(vbuf, state);
	}
}

static int sun4i_fe_m2m_start_streaming(struct vb2_queue *vq,
					unsigned int count)
{
	struct sun4i_fe_m2m_ctx *ctx = vb2_get_drv_priv(vq);
	int ret;

	if (!V4L2_TYPE_IS_OUTPUT(vq->type)) {
		ctx->dst_sequence = 0;
		return 0;
	}

	ctx->src_sequence = 0;
	ret = pm_runtime_resume_and_get(ctx->m2m->dev);
	if (ret < 0)
		sun4i_fe_m2m_return_bufs(vq, VB2_BUF_STATE_QUEUED);

	return ret;
}

static void sun4i_fe_m2m_stop_streaming(struct vb2_queue *vq)
{
	struct sun4i_fe_m2m_ctx *ctx = vb2_get_drv_priv(vq);

	sun4i_fe_m2m_return_bufs(vq, VB2_BUF_STATE_ERROR);

	if (V4L2_TYPE_IS_OUTPUT(vq->type))
		pm_runtime_put(ctx->m2m->dev);
}

static const struct vb2_ops sun4i_fe_m2m_qops = {
	.queue_setup		= sun4i_fe_m2m_queue_setup,
	.buf_prepare		= sun4i_fe_m2m_buf_prepare,
	.buf_out_validate	= sun4i_fe_m2m_buf_out_validate,
	.buf_queue		= sun4i_fe_m2m_buf_queue,
	.start_streaming	= sun4i_fe_m2m_start_streaming,
	.stop_streaming		= sun4i_fe_m2m_stop_streaming,
};

static int sun4i_fe_m2m_queue_init(void *priv, struct vb2_queue *src_vq,
				   struct vb2_queue *dst_vq)
{
	struct sun4i_fe_m2m_ctx *ctx = priv;
	struct vb2_queue *queues[] = { src_vq, dst_vq };
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(queues); i++) {
		struct vb2_queue *q = queues[i];

		q->type = i ? V4L2_BUF_TYPE_VIDEO_CAPTURE :
			      V4L2_BUF_TYPE_VIDEO_OUTPUT;
		q->io_modes = VB2_MMAP | VB2_DMABUF;
		q->drv_priv = ctx;
		q->buf_struct_size = sizeof(struct v4l2_m2m_buffer);
		q->ops = &sun4i_fe_m2m_qops;
		q->mem_ops = &vb2_dma_contig_memops;
		q->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
		q->lock = &ctx->m2m->lock;
		q->dev = ctx->m2m->dev;

		ret = vb2_queue_init(q);
		if (ret)
			return ret;
	}

	return 0;
}

static int sun4i_fe_m2m_open(struct file *file)
{
	struct sun4i_frontend_m2m *m2m = video_drvdata(file);
	struct sun4i_fe_m2m_ctx *ctx;
	int ret;

	ctx = kzalloc_obj(*ctx);
	if (!ctx)
		return -ENOMEM;

	ctx->m2m = m2m;
	ctx->src_fmt.pixelformat = V4L2_PIX_FMT_NV12;
	ctx->src_fmt.width = 640;
	ctx->src_fmt.height = 480;
	sun4i_fe_m2m_try_src(&ctx->src_fmt);
	ctx->dst_fmt.width = 640;
	ctx->dst_fmt.height = 480;
	sun4i_fe_m2m_try_dst(&ctx->src_fmt, &ctx->dst_fmt);

	v4l2_fh_init(&ctx->fh, video_devdata(file));

	ctx->fh.m2m_ctx = v4l2_m2m_ctx_init(m2m->m2m_dev, ctx,
					    &sun4i_fe_m2m_queue_init);
	if (IS_ERR(ctx->fh.m2m_ctx)) {
		ret = PTR_ERR(ctx->fh.m2m_ctx);
		v4l2_fh_exit(&ctx->fh);
		kfree(ctx);
		return ret;
	}

	v4l2_fh_add(&ctx->fh, file);

	return 0;
}

static int sun4i_fe_m2m_release(struct file *file)
{
	struct sun4i_fe_m2m_ctx *ctx = sun4i_fe_m2m_file2ctx(file);
	struct sun4i_frontend_m2m *m2m = ctx->m2m;

	mutex_lock(&m2m->lock);
	v4l2_fh_del(&ctx->fh, file);
	v4l2_fh_exit(&ctx->fh);
	v4l2_m2m_ctx_release(ctx->fh.m2m_ctx);
	mutex_unlock(&m2m->lock);

	kfree(ctx);

	return 0;
}

static const struct v4l2_file_operations sun4i_fe_m2m_fops = {
	.owner		= THIS_MODULE,
	.open		= sun4i_fe_m2m_open,
	.release	= sun4i_fe_m2m_release,
	.poll		= v4l2_m2m_fop_poll,
	.unlocked_ioctl	= video_ioctl2,
	.mmap		= v4l2_m2m_fop_mmap,
};

static const struct v4l2_m2m_ops sun4i_fe_m2m_ops = {
	.device_run	= sun4i_fe_m2m_device_run,
};

/* The last user is gone: the driver, or a file still open after it */
static void sun4i_fe_m2m_v4l2_release(struct v4l2_device *v4l2_dev)
{
	struct sun4i_frontend_m2m *m2m =
		container_of(v4l2_dev, struct sun4i_frontend_m2m, v4l2_dev);

	if (m2m->m2m_dev)
		v4l2_m2m_release(m2m->m2m_dev);
	mutex_destroy(&m2m->lock);
	kfree(m2m);
}

static void sun4i_fe_m2m_v4l2_put(void *data)
{
	struct sun4i_frontend_m2m *m2m = data;

	v4l2_device_unregister(&m2m->v4l2_dev);
	v4l2_device_put(&m2m->v4l2_dev);
}

int sun4i_frontend_m2m_init(struct sun4i_frontend *frontend)
{
	struct platform_device *pdev = to_platform_device(frontend->dev);
	struct sun4i_frontend_m2m *m2m;
	struct v4l2_m2m_dev *m2m_dev;
	int irq, ret;

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;

	m2m = kzalloc_obj(*m2m);
	if (!m2m)
		return -ENOMEM;

	m2m->dev = frontend->dev;
	m2m->frontend = frontend;
	mutex_init(&m2m->lock);
	INIT_DELAYED_WORK(&m2m->watchdog, sun4i_fe_m2m_watchdog);

	m2m->v4l2_dev.release = sun4i_fe_m2m_v4l2_release;
	ret = v4l2_device_register(m2m->dev, &m2m->v4l2_dev);
	if (ret) {
		mutex_destroy(&m2m->lock);
		kfree(m2m);
		return ret;
	}

	/* First, so that it runs after the interrupt is gone */
	ret = devm_add_action_or_reset(m2m->dev, sun4i_fe_m2m_v4l2_put, m2m);
	if (ret)
		return ret;

	ret = devm_request_irq(m2m->dev, irq, sun4i_fe_m2m_irq, 0,
			       SUN4I_FE_M2M_NAME, m2m);
	if (ret)
		return ret;

	m2m_dev = v4l2_m2m_init(&sun4i_fe_m2m_ops);
	if (IS_ERR(m2m_dev))
		return PTR_ERR(m2m_dev);
	m2m->m2m_dev = m2m_dev;

	m2m->vfd = (struct video_device) {
		.name		= SUN4I_FE_M2M_NAME,
		.vfl_dir	= VFL_DIR_M2M,
		.fops		= &sun4i_fe_m2m_fops,
		.ioctl_ops	= &sun4i_fe_m2m_ioctl_ops,
		.minor		= -1,
		.release	= video_device_release_empty,
		.device_caps	= V4L2_CAP_VIDEO_M2M | V4L2_CAP_STREAMING,
		.lock		= &m2m->lock,
		.v4l2_dev	= &m2m->v4l2_dev,
	};
	video_set_drvdata(&m2m->vfd, m2m);

	ret = video_register_device(&m2m->vfd, VFL_TYPE_VIDEO, -1);
	if (ret)
		return ret;

	frontend->m2m = m2m;
	dev_info(frontend->dev, "memory-to-memory scaler as /dev/video%d\n",
		 m2m->vfd.num);

	return 0;
}

void sun4i_frontend_m2m_exit(struct sun4i_frontend *frontend)
{
	struct sun4i_frontend_m2m *m2m = frontend->m2m;

	if (!m2m)
		return;

	video_unregister_device(&m2m->vfd);

	/* Files may stay open, but no job runs from here on */
	mutex_lock(&m2m->lock);
	v4l2_m2m_suspend(m2m->m2m_dev);
	mutex_unlock(&m2m->lock);
	cancel_delayed_work_sync(&m2m->watchdog);
	frontend->m2m = NULL;
}
