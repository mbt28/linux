// SPDX-License-Identifier: GPL-2.0
/*
 * Allwinner F1C100s (suniv) de-interlacer
 *
 * The de-interlacer turns an interlaced NV12 frame, with both fields woven
 * and the planes either linear or in 32x32 tiles, into a progressive NV12
 * frame of the same size built on the top field. The frame before it is
 * used for motion detection. Frames are up to 720x576.
 *
 * One OUTPUT buffer gives one CAPTURE buffer. Each OUTPUT buffer is kept
 * as the previous frame of the next one, and is only returned once that
 * frame is done; the first frame of a stream is its own previous frame.
 *
 * Based on the sun8i-di driver by Jernej Skrabec.
 */

#include <linux/clk.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/reset.h>
#include <linux/slab.h>

#include <media/v4l2-device.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-mem2mem.h>
#include <media/videobuf2-dma-contig.h>

#define SUNIV_DI_NAME			"suniv-di"

#define SUNIV_DI_CTRL			0x00
#define SUNIV_DI_CTRL_RESET			BIT(31)
#define SUNIV_DI_CTRL_START			BIT(0)
#define SUNIV_DI_INT_CTRL		0x04
#define SUNIV_DI_INT_CTRL_FINISH_EN		BIT(0)
#define SUNIV_DI_STATUS			0x08
#define SUNIV_DI_STATUS_FINISH			BIT(0)
#define SUNIV_DI_SIZE			0x10
#define SUNIV_DI_SIZE_WH(w, h)			((((h) - 1) << 16) | ((w) - 1))
#define SUNIV_DI_FORMAT			0x14
#define SUNIV_DI_FORMAT_TILED			BIT(0)
#define SUNIV_DI_IN_LS0			0x20
#define SUNIV_DI_IN_LS1			0x24
#define SUNIV_DI_OUT_LS0		0x28
#define SUNIV_DI_OUT_LS1		0x2c
#define SUNIV_DI_FLAG_LS		0x30
#define SUNIV_DI_CUR_ADDR0		0x40
#define SUNIV_DI_CUR_ADDR1		0x44
#define SUNIV_DI_PRE_ADDR0		0x50
#define SUNIV_DI_PRE_ADDR1		0x54
#define SUNIV_DI_OUT_ADDR0		0x60
#define SUNIV_DI_OUT_ADDR1		0x64
#define SUNIV_DI_FLAG_ADDR		0x70

/*
 * The module clock rate. At 297 MHz, the reset divider of a 297 MHz
 * pll-video, the de-interlacer writes isolated wrong pixels on the
 * interpolated lines, not the same ones from run to run. At 148.5 MHz and
 * at 74.25 MHz there are none, and a 720x576 frame still takes well under
 * a field period.
 */
#define SUNIV_DI_MOD_RATE		148500000

#define SUNIV_DI_MIN_WIDTH		32U
#define SUNIV_DI_MIN_HEIGHT		32U
#define SUNIV_DI_MAX_WIDTH		720U
#define SUNIV_DI_MAX_HEIGHT		576U

struct suniv_di_dev {
	struct v4l2_device	v4l2_dev;
	struct video_device	vfd;
	struct device		*dev;
	struct v4l2_m2m_dev	*m2m_dev;

	/* Device file mutex */
	struct mutex		dev_mutex;

	void __iomem		*base;

	struct clk		*bus_clk;
	struct clk		*mod_clk;
	struct clk		*ram_clk;

	struct reset_control	*rstc;
};

struct suniv_di_ctx {
	struct v4l2_fh		fh;
	struct suniv_di_dev	*dev;

	struct v4l2_pix_format	src_fmt;
	struct v4l2_pix_format	dst_fmt;

	/* Motion flags, one byte per pixel of the frame */
	void			*flag_buf;
	dma_addr_t		flag_buf_dma;
	size_t			flag_buf_size;

	/* The previous OUTPUT buffer, still in use */
	struct vb2_v4l2_buffer	*prev;

	/* Sequence numbers of the next OUTPUT and CAPTURE buffers */
	u32			out_seq;
	u32			cap_seq;
};

static const u32 suniv_di_src_formats[] = {
	V4L2_PIX_FMT_NV12,
	V4L2_PIX_FMT_NV12_32L32,
};

static const u32 suniv_di_dst_formats[] = {
	V4L2_PIX_FMT_NV12,
};

static inline void suniv_di_write(struct suniv_di_dev *dev, u32 reg, u32 val)
{
	writel(val, dev->base + reg);
}

static inline u32 suniv_di_read(struct suniv_di_dev *dev, u32 reg)
{
	return readl(dev->base + reg);
}

static inline struct suniv_di_ctx *suniv_di_file2ctx(struct file *file)
{
	return container_of(file_to_v4l2_fh(file), struct suniv_di_ctx, fh);
}

static bool suniv_di_is_src_format(u32 pixelformat)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(suniv_di_src_formats); i++)
		if (suniv_di_src_formats[i] == pixelformat)
			return true;

	return false;
}

/* Size of the luma plane, which the chroma plane follows */
static unsigned int suniv_di_luma_size(const struct v4l2_pix_format *fmt)
{
	if (fmt->pixelformat == V4L2_PIX_FMT_NV12_32L32)
		return fmt->bytesperline * ALIGN(fmt->height, 32);

	return fmt->bytesperline * fmt->height;
}

static void suniv_di_prepare_format(struct v4l2_pix_format *fmt)
{
	unsigned int width = clamp(fmt->width, SUNIV_DI_MIN_WIDTH,
				   SUNIV_DI_MAX_WIDTH);
	unsigned int height = clamp(fmt->height, SUNIV_DI_MIN_HEIGHT,
				    SUNIV_DI_MAX_HEIGHT);

	/* Sizes are in pairs of pixels and lines, strides in words. */
	fmt->width = ALIGN(width, 2);
	fmt->height = ALIGN(height, 2);

	if (fmt->pixelformat == V4L2_PIX_FMT_NV12_32L32) {
		fmt->bytesperline = ALIGN(fmt->width, 32);
		fmt->sizeimage = suniv_di_luma_size(fmt) +
				 fmt->bytesperline * ALIGN(fmt->height / 2, 32);
	} else {
		fmt->bytesperline = ALIGN(fmt->width, 4);
		fmt->sizeimage = fmt->bytesperline * fmt->height * 3 / 2;
	}

	fmt->flags = 0;
}

/*
 * The input line stride, in words. For tiles, it is the distance from the
 * start of the last line of a tile to the start of the first line of the
 * tile below it.
 */
static u32 suniv_di_in_stride(const struct v4l2_pix_format *fmt)
{
	if (fmt->pixelformat == V4L2_PIX_FMT_NV12_32L32)
		return (fmt->bytesperline * 32 - 31 * 32) / 4;

	return fmt->bytesperline / 4;
}

static void suniv_di_device_run(void *priv)
{
	struct suniv_di_ctx *ctx = priv;
	struct suniv_di_dev *dev = ctx->dev;
	struct vb2_v4l2_buffer *src, *dst, *prev;
	unsigned int src_luma, dst_luma;
	dma_addr_t cur, pre, out;
	u32 stride;

	src = v4l2_m2m_next_src_buf(ctx->fh.m2m_ctx);
	dst = v4l2_m2m_next_dst_buf(ctx->fh.m2m_ctx);
	prev = ctx->prev ? ctx->prev : src;

	v4l2_m2m_buf_copy_metadata(src, dst);
	dst->field = V4L2_FIELD_NONE;
	src->sequence = ctx->out_seq++;
	dst->sequence = ctx->cap_seq++;

	suniv_di_write(dev, SUNIV_DI_SIZE,
		       SUNIV_DI_SIZE_WH(ctx->src_fmt.width, ctx->src_fmt.height));
	suniv_di_write(dev, SUNIV_DI_FORMAT,
		       ctx->src_fmt.pixelformat == V4L2_PIX_FMT_NV12_32L32 ?
		       SUNIV_DI_FORMAT_TILED : 0);

	stride = suniv_di_in_stride(&ctx->src_fmt);
	suniv_di_write(dev, SUNIV_DI_IN_LS0, stride);
	suniv_di_write(dev, SUNIV_DI_IN_LS1, stride);
	suniv_di_write(dev, SUNIV_DI_OUT_LS0, ctx->dst_fmt.bytesperline / 4);
	suniv_di_write(dev, SUNIV_DI_OUT_LS1, ctx->dst_fmt.bytesperline / 4);
	suniv_di_write(dev, SUNIV_DI_FLAG_LS, ALIGN(ctx->src_fmt.width, 4) / 4);

	src_luma = suniv_di_luma_size(&ctx->src_fmt);
	dst_luma = suniv_di_luma_size(&ctx->dst_fmt);
	cur = vb2_dma_contig_plane_dma_addr(&src->vb2_buf, 0);
	pre = vb2_dma_contig_plane_dma_addr(&prev->vb2_buf, 0);
	out = vb2_dma_contig_plane_dma_addr(&dst->vb2_buf, 0);

	suniv_di_write(dev, SUNIV_DI_CUR_ADDR0, cur);
	suniv_di_write(dev, SUNIV_DI_CUR_ADDR1, cur + src_luma);
	suniv_di_write(dev, SUNIV_DI_PRE_ADDR0, pre);
	suniv_di_write(dev, SUNIV_DI_PRE_ADDR1, pre + src_luma);
	suniv_di_write(dev, SUNIV_DI_OUT_ADDR0, out);
	suniv_di_write(dev, SUNIV_DI_OUT_ADDR1, out + dst_luma);
	suniv_di_write(dev, SUNIV_DI_FLAG_ADDR, ctx->flag_buf_dma);

	suniv_di_write(dev, SUNIV_DI_STATUS, SUNIV_DI_STATUS_FINISH);
	suniv_di_write(dev, SUNIV_DI_INT_CTRL, SUNIV_DI_INT_CTRL_FINISH_EN);
	suniv_di_write(dev, SUNIV_DI_CTRL, SUNIV_DI_CTRL_START);
}

static irqreturn_t suniv_di_irq(int irq, void *data)
{
	struct suniv_di_dev *dev = data;
	struct vb2_v4l2_buffer *src, *dst;
	struct suniv_di_ctx *ctx;

	if (!(suniv_di_read(dev, SUNIV_DI_STATUS) & SUNIV_DI_STATUS_FINISH))
		return IRQ_NONE;

	suniv_di_write(dev, SUNIV_DI_STATUS, SUNIV_DI_STATUS_FINISH);
	suniv_di_write(dev, SUNIV_DI_INT_CTRL, 0);

	ctx = v4l2_m2m_get_curr_priv(dev->m2m_dev);
	if (!ctx) {
		v4l2_err(&dev->v4l2_dev,
			 "Instance released before the end of transaction\n");
		return IRQ_HANDLED;
	}

	dst = v4l2_m2m_dst_buf_remove(ctx->fh.m2m_ctx);
	v4l2_m2m_buf_done(dst, VB2_BUF_STATE_DONE);

	/* This frame is the previous frame of the next one. */
	src = v4l2_m2m_src_buf_remove(ctx->fh.m2m_ctx);
	if (ctx->prev)
		v4l2_m2m_buf_done(ctx->prev, VB2_BUF_STATE_DONE);
	ctx->prev = src;

	v4l2_m2m_job_finish(dev->m2m_dev, ctx->fh.m2m_ctx);

	return IRQ_HANDLED;
}

static int suniv_di_querycap(struct file *file, void *priv,
			     struct v4l2_capability *cap)
{
	strscpy(cap->driver, SUNIV_DI_NAME, sizeof(cap->driver));
	strscpy(cap->card, "Allwinner F1C100s De-interlacer",
		sizeof(cap->card));

	return 0;
}

static int suniv_di_enum_fmt_vid_out(struct file *file, void *priv,
				     struct v4l2_fmtdesc *f)
{
	if (f->index >= ARRAY_SIZE(suniv_di_src_formats))
		return -EINVAL;

	f->pixelformat = suniv_di_src_formats[f->index];

	return 0;
}

static int suniv_di_enum_fmt_vid_cap(struct file *file, void *priv,
				     struct v4l2_fmtdesc *f)
{
	if (f->index >= ARRAY_SIZE(suniv_di_dst_formats))
		return -EINVAL;

	f->pixelformat = suniv_di_dst_formats[f->index];

	return 0;
}

static int suniv_di_enum_framesizes(struct file *file, void *priv,
				    struct v4l2_frmsizeenum *fsize)
{
	if (fsize->index != 0)
		return -EINVAL;

	if (!suniv_di_is_src_format(fsize->pixel_format))
		return -EINVAL;

	fsize->type = V4L2_FRMSIZE_TYPE_STEPWISE;
	fsize->stepwise.min_width = SUNIV_DI_MIN_WIDTH;
	fsize->stepwise.min_height = SUNIV_DI_MIN_HEIGHT;
	fsize->stepwise.max_width = SUNIV_DI_MAX_WIDTH;
	fsize->stepwise.max_height = SUNIV_DI_MAX_HEIGHT;
	fsize->stepwise.step_width = 2;
	fsize->stepwise.step_height = 2;

	return 0;
}

static int suniv_di_g_fmt_vid_out(struct file *file, void *priv,
				  struct v4l2_format *f)
{
	f->fmt.pix = suniv_di_file2ctx(file)->src_fmt;

	return 0;
}

static int suniv_di_g_fmt_vid_cap(struct file *file, void *priv,
				  struct v4l2_format *f)
{
	f->fmt.pix = suniv_di_file2ctx(file)->dst_fmt;

	return 0;
}

static int suniv_di_try_fmt_vid_out(struct file *file, void *priv,
				    struct v4l2_format *f)
{
	struct v4l2_pix_format *pix = &f->fmt.pix;

	if (!suniv_di_is_src_format(pix->pixelformat))
		pix->pixelformat = suniv_di_src_formats[0];

	if (pix->field != V4L2_FIELD_INTERLACED_TB)
		pix->field = V4L2_FIELD_INTERLACED;

	if (pix->colorspace == V4L2_COLORSPACE_DEFAULT)
		pix->colorspace = V4L2_COLORSPACE_SMPTE170M;

	suniv_di_prepare_format(pix);

	return 0;
}

static int suniv_di_try_fmt_vid_cap(struct file *file, void *priv,
				    struct v4l2_format *f)
{
	struct suniv_di_ctx *ctx = suniv_di_file2ctx(file);
	struct v4l2_pix_format *pix = &f->fmt.pix;

	/* There is no scaler: the size and colorimetry follow the OUTPUT. */
	pix->pixelformat = suniv_di_dst_formats[0];
	pix->field = V4L2_FIELD_NONE;
	pix->width = ctx->src_fmt.width;
	pix->height = ctx->src_fmt.height;
	pix->colorspace = ctx->src_fmt.colorspace;
	pix->xfer_func = ctx->src_fmt.xfer_func;
	pix->ycbcr_enc = ctx->src_fmt.ycbcr_enc;
	pix->quantization = ctx->src_fmt.quantization;

	suniv_di_prepare_format(pix);

	return 0;
}

static int suniv_di_s_fmt_vid_out(struct file *file, void *priv,
				  struct v4l2_format *f)
{
	struct suniv_di_ctx *ctx = suniv_di_file2ctx(file);
	struct v4l2_pix_format *dst = &ctx->dst_fmt;
	int ret;

	ret = suniv_di_try_fmt_vid_out(file, priv, f);
	if (ret)
		return ret;

	/* The CAPTURE format follows, so its buffers must not exist yet. */
	if (vb2_is_busy(v4l2_m2m_get_src_vq(ctx->fh.m2m_ctx)) ||
	    vb2_is_busy(v4l2_m2m_get_dst_vq(ctx->fh.m2m_ctx)))
		return -EBUSY;

	ctx->src_fmt = f->fmt.pix;

	dst->width = ctx->src_fmt.width;
	dst->height = ctx->src_fmt.height;
	dst->colorspace = ctx->src_fmt.colorspace;
	dst->xfer_func = ctx->src_fmt.xfer_func;
	dst->ycbcr_enc = ctx->src_fmt.ycbcr_enc;
	dst->quantization = ctx->src_fmt.quantization;
	suniv_di_prepare_format(dst);

	return 0;
}

static int suniv_di_s_fmt_vid_cap(struct file *file, void *priv,
				  struct v4l2_format *f)
{
	struct suniv_di_ctx *ctx = suniv_di_file2ctx(file);
	int ret;

	ret = suniv_di_try_fmt_vid_cap(file, priv, f);
	if (ret)
		return ret;

	if (vb2_is_busy(v4l2_m2m_get_dst_vq(ctx->fh.m2m_ctx)))
		return -EBUSY;

	ctx->dst_fmt = f->fmt.pix;

	return 0;
}

static const struct v4l2_ioctl_ops suniv_di_ioctl_ops = {
	.vidioc_querycap		= suniv_di_querycap,
	.vidioc_enum_framesizes		= suniv_di_enum_framesizes,

	.vidioc_enum_fmt_vid_cap	= suniv_di_enum_fmt_vid_cap,
	.vidioc_g_fmt_vid_cap		= suniv_di_g_fmt_vid_cap,
	.vidioc_try_fmt_vid_cap		= suniv_di_try_fmt_vid_cap,
	.vidioc_s_fmt_vid_cap		= suniv_di_s_fmt_vid_cap,

	.vidioc_enum_fmt_vid_out	= suniv_di_enum_fmt_vid_out,
	.vidioc_g_fmt_vid_out		= suniv_di_g_fmt_vid_out,
	.vidioc_try_fmt_vid_out		= suniv_di_try_fmt_vid_out,
	.vidioc_s_fmt_vid_out		= suniv_di_s_fmt_vid_out,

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

static struct v4l2_pix_format *suniv_di_get_format(struct suniv_di_ctx *ctx,
						   struct vb2_queue *vq)
{
	return V4L2_TYPE_IS_OUTPUT(vq->type) ? &ctx->src_fmt : &ctx->dst_fmt;
}

static int suniv_di_queue_setup(struct vb2_queue *vq, unsigned int *nbuffers,
				unsigned int *nplanes, unsigned int sizes[],
				struct device *alloc_devs[])
{
	struct suniv_di_ctx *ctx = vb2_get_drv_priv(vq);
	struct v4l2_pix_format *fmt = suniv_di_get_format(ctx, vq);

	if (*nplanes)
		return sizes[0] < fmt->sizeimage ? -EINVAL : 0;

	sizes[0] = fmt->sizeimage;
	*nplanes = 1;

	return 0;
}

static int suniv_di_buf_out_validate(struct vb2_buffer *vb)
{
	struct vb2_v4l2_buffer *vbuf = to_vb2_v4l2_buffer(vb);
	struct suniv_di_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);

	if (vbuf->field == V4L2_FIELD_ANY)
		vbuf->field = ctx->src_fmt.field;

	return 0;
}

static int suniv_di_buf_prepare(struct vb2_buffer *vb)
{
	struct suniv_di_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);
	struct v4l2_pix_format *fmt = suniv_di_get_format(ctx, vb->vb2_queue);

	if (vb2_plane_size(vb, 0) < fmt->sizeimage)
		return -EINVAL;

	vb2_set_plane_payload(vb, 0, fmt->sizeimage);

	return 0;
}

static void suniv_di_buf_queue(struct vb2_buffer *vb)
{
	struct suniv_di_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);

	v4l2_m2m_buf_queue(ctx->fh.m2m_ctx, to_vb2_v4l2_buffer(vb));
}

static void suniv_di_queue_cleanup(struct vb2_queue *vq, u32 state)
{
	struct suniv_di_ctx *ctx = vb2_get_drv_priv(vq);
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

	/* The previous frame has been de-interlaced already. */
	if (V4L2_TYPE_IS_OUTPUT(vq->type) && ctx->prev) {
		v4l2_m2m_buf_done(ctx->prev, VB2_BUF_STATE_DONE);
		ctx->prev = NULL;
	}
}

static int suniv_di_start_streaming(struct vb2_queue *vq, unsigned int count)
{
	struct suniv_di_ctx *ctx = vb2_get_drv_priv(vq);
	struct device *dev = ctx->dev->dev;
	int ret;

	if (!V4L2_TYPE_IS_OUTPUT(vq->type)) {
		ctx->cap_seq = 0;
		return 0;
	}

	ctx->out_seq = 0;

	ret = pm_runtime_resume_and_get(dev);
	if (ret < 0)
		goto err_cleanup;

	ctx->prev = NULL;

	/*
	 * The manual documents the flag line stride but not the flag format.
	 * The stride is set to one byte per pixel, so give each line of the
	 * frame one byte per pixel.
	 */
	ctx->flag_buf_size = ALIGN(ctx->src_fmt.width, 4) * ctx->src_fmt.height;
	ctx->flag_buf = dma_alloc_coherent(dev, ctx->flag_buf_size,
					   &ctx->flag_buf_dma, GFP_KERNEL);
	if (!ctx->flag_buf) {
		ret = -ENOMEM;
		goto err_pm;
	}

	return 0;

err_pm:
	pm_runtime_put(dev);
err_cleanup:
	suniv_di_queue_cleanup(vq, VB2_BUF_STATE_QUEUED);

	return ret;
}

static void suniv_di_stop_streaming(struct vb2_queue *vq)
{
	struct suniv_di_ctx *ctx = vb2_get_drv_priv(vq);

	if (V4L2_TYPE_IS_OUTPUT(vq->type)) {
		struct device *dev = ctx->dev->dev;

		dma_free_coherent(dev, ctx->flag_buf_size, ctx->flag_buf,
				  ctx->flag_buf_dma);
		ctx->flag_buf = NULL;
		pm_runtime_put(dev);
	}

	suniv_di_queue_cleanup(vq, VB2_BUF_STATE_ERROR);
}

static const struct vb2_ops suniv_di_qops = {
	.queue_setup		= suniv_di_queue_setup,
	.buf_out_validate	= suniv_di_buf_out_validate,
	.buf_prepare		= suniv_di_buf_prepare,
	.buf_queue		= suniv_di_buf_queue,
	.start_streaming	= suniv_di_start_streaming,
	.stop_streaming		= suniv_di_stop_streaming,
};

static int suniv_di_queue_init(void *priv, struct vb2_queue *src_vq,
			       struct vb2_queue *dst_vq)
{
	struct suniv_di_ctx *ctx = priv;
	int ret;

	src_vq->type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	src_vq->io_modes = VB2_MMAP | VB2_DMABUF;
	src_vq->drv_priv = ctx;
	src_vq->buf_struct_size = sizeof(struct v4l2_m2m_buffer);
	src_vq->min_queued_buffers = 1;
	src_vq->ops = &suniv_di_qops;
	src_vq->mem_ops = &vb2_dma_contig_memops;
	src_vq->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	src_vq->lock = &ctx->dev->dev_mutex;
	src_vq->dev = ctx->dev->dev;

	ret = vb2_queue_init(src_vq);
	if (ret)
		return ret;

	dst_vq->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	dst_vq->io_modes = VB2_MMAP | VB2_DMABUF;
	dst_vq->drv_priv = ctx;
	dst_vq->buf_struct_size = sizeof(struct v4l2_m2m_buffer);
	dst_vq->min_queued_buffers = 1;
	dst_vq->ops = &suniv_di_qops;
	dst_vq->mem_ops = &vb2_dma_contig_memops;
	dst_vq->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	dst_vq->lock = &ctx->dev->dev_mutex;
	dst_vq->dev = ctx->dev->dev;

	return vb2_queue_init(dst_vq);
}

static int suniv_di_open(struct file *file)
{
	struct suniv_di_dev *dev = video_drvdata(file);
	struct suniv_di_ctx *ctx;
	int ret;

	if (mutex_lock_interruptible(&dev->dev_mutex))
		return -ERESTARTSYS;

	ctx = kzalloc_obj(*ctx);
	if (!ctx) {
		ret = -ENOMEM;
		goto err_unlock;
	}

	/* PAL by default */
	ctx->src_fmt.pixelformat = suniv_di_src_formats[0];
	ctx->src_fmt.field = V4L2_FIELD_INTERLACED;
	ctx->src_fmt.width = 720;
	ctx->src_fmt.height = 576;
	ctx->src_fmt.colorspace = V4L2_COLORSPACE_SMPTE170M;
	suniv_di_prepare_format(&ctx->src_fmt);

	ctx->dst_fmt = ctx->src_fmt;
	ctx->dst_fmt.pixelformat = suniv_di_dst_formats[0];
	ctx->dst_fmt.field = V4L2_FIELD_NONE;
	suniv_di_prepare_format(&ctx->dst_fmt);

	v4l2_fh_init(&ctx->fh, video_devdata(file));
	ctx->dev = dev;

	ctx->fh.m2m_ctx = v4l2_m2m_ctx_init(dev->m2m_dev, ctx,
					    &suniv_di_queue_init);
	if (IS_ERR(ctx->fh.m2m_ctx)) {
		ret = PTR_ERR(ctx->fh.m2m_ctx);
		goto err_free;
	}

	v4l2_fh_add(&ctx->fh, file);

	mutex_unlock(&dev->dev_mutex);

	return 0;

err_free:
	v4l2_fh_exit(&ctx->fh);
	kfree(ctx);
err_unlock:
	mutex_unlock(&dev->dev_mutex);

	return ret;
}

static int suniv_di_release(struct file *file)
{
	struct suniv_di_dev *dev = video_drvdata(file);
	struct suniv_di_ctx *ctx = suniv_di_file2ctx(file);

	mutex_lock(&dev->dev_mutex);

	v4l2_fh_del(&ctx->fh, file);
	v4l2_fh_exit(&ctx->fh);
	v4l2_m2m_ctx_release(ctx->fh.m2m_ctx);

	kfree(ctx);

	mutex_unlock(&dev->dev_mutex);

	return 0;
}

static const struct v4l2_file_operations suniv_di_fops = {
	.owner		= THIS_MODULE,
	.open		= suniv_di_open,
	.release	= suniv_di_release,
	.poll		= v4l2_m2m_fop_poll,
	.unlocked_ioctl	= video_ioctl2,
	.mmap		= v4l2_m2m_fop_mmap,
};

static const struct video_device suniv_di_video_device = {
	.name		= SUNIV_DI_NAME,
	.vfl_dir	= VFL_DIR_M2M,
	.fops		= &suniv_di_fops,
	.ioctl_ops	= &suniv_di_ioctl_ops,
	.minor		= -1,
	.release	= video_device_release_empty,
	.device_caps	= V4L2_CAP_VIDEO_M2M | V4L2_CAP_STREAMING,
};

static const struct v4l2_m2m_ops suniv_di_m2m_ops = {
	.device_run	= suniv_di_device_run,
};

static int suniv_di_runtime_resume(struct device *device)
{
	struct suniv_di_dev *dev = dev_get_drvdata(device);
	u32 val;
	int ret;

	ret = reset_control_deassert(dev->rstc);
	if (ret)
		return ret;

	ret = clk_prepare_enable(dev->bus_clk);
	if (ret)
		goto err_rst;

	/*
	 * Set the rate on every resume, as a divider of whatever pll-video
	 * runs at then: the LCD controller owns that PLL, and the module
	 * clock does not change the rate of its parent.
	 */
	ret = clk_set_rate(dev->mod_clk, SUNIV_DI_MOD_RATE);
	if (ret)
		goto err_bus;

	ret = clk_prepare_enable(dev->mod_clk);
	if (ret)
		goto err_bus;

	ret = clk_prepare_enable(dev->ram_clk);
	if (ret)
		goto err_mod;

	suniv_di_write(dev, SUNIV_DI_CTRL, SUNIV_DI_CTRL_RESET);
	ret = readl_poll_timeout(dev->base + SUNIV_DI_CTRL, val,
				 !(val & SUNIV_DI_CTRL_RESET), 1, 1000);
	if (ret)
		goto err_ram;

	return 0;

err_ram:
	clk_disable_unprepare(dev->ram_clk);
err_mod:
	clk_disable_unprepare(dev->mod_clk);
err_bus:
	clk_disable_unprepare(dev->bus_clk);
err_rst:
	reset_control_assert(dev->rstc);

	return ret;
}

static int suniv_di_runtime_suspend(struct device *device)
{
	struct suniv_di_dev *dev = dev_get_drvdata(device);

	clk_disable_unprepare(dev->ram_clk);
	clk_disable_unprepare(dev->mod_clk);
	clk_disable_unprepare(dev->bus_clk);
	reset_control_assert(dev->rstc);

	return 0;
}

/* The last user is gone: the driver, or a file still open after it */
static void suniv_di_v4l2_release(struct v4l2_device *v4l2_dev)
{
	struct suniv_di_dev *dev = container_of(v4l2_dev, struct suniv_di_dev,
						v4l2_dev);

	if (dev->m2m_dev)
		v4l2_m2m_release(dev->m2m_dev);
	mutex_destroy(&dev->dev_mutex);
	kfree(dev);
}

static void suniv_di_v4l2_put(void *data)
{
	struct suniv_di_dev *dev = data;

	v4l2_device_unregister(&dev->v4l2_dev);
	v4l2_device_put(&dev->v4l2_dev);
}

static int suniv_di_probe(struct platform_device *pdev)
{
	struct v4l2_m2m_dev *m2m_dev;
	struct suniv_di_dev *dev;
	struct video_device *vfd;
	int irq, ret;

	dev = kzalloc_obj(*dev);
	if (!dev)
		return -ENOMEM;

	dev->vfd = suniv_di_video_device;
	dev->dev = &pdev->dev;
	mutex_init(&dev->dev_mutex);
	platform_set_drvdata(pdev, dev);

	dev->v4l2_dev.release = suniv_di_v4l2_release;
	ret = v4l2_device_register(dev->dev, &dev->v4l2_dev);
	if (ret) {
		mutex_destroy(&dev->dev_mutex);
		kfree(dev);
		return ret;
	}

	/* First, so that it runs after the interrupt and the clocks are gone */
	ret = devm_add_action_or_reset(dev->dev, suniv_di_v4l2_put, dev);
	if (ret)
		return ret;

	dev->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(dev->base))
		return PTR_ERR(dev->base);

	dev->bus_clk = devm_clk_get(dev->dev, "bus");
	if (IS_ERR(dev->bus_clk))
		return dev_err_probe(dev->dev, PTR_ERR(dev->bus_clk),
				     "Failed to get bus clock\n");

	dev->mod_clk = devm_clk_get(dev->dev, "mod");
	if (IS_ERR(dev->mod_clk))
		return dev_err_probe(dev->dev, PTR_ERR(dev->mod_clk),
				     "Failed to get mod clock\n");

	dev->ram_clk = devm_clk_get(dev->dev, "ram");
	if (IS_ERR(dev->ram_clk))
		return dev_err_probe(dev->dev, PTR_ERR(dev->ram_clk),
				     "Failed to get ram clock\n");

	dev->rstc = devm_reset_control_get_exclusive(dev->dev, NULL);
	if (IS_ERR(dev->rstc))
		return dev_err_probe(dev->dev, PTR_ERR(dev->rstc),
				     "Failed to get reset control\n");

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;

	ret = devm_request_irq(dev->dev, irq, suniv_di_irq, 0,
			       dev_name(dev->dev), dev);
	if (ret)
		return dev_err_probe(dev->dev, ret, "Failed to request IRQ\n");

	m2m_dev = v4l2_m2m_init(&suniv_di_m2m_ops);
	if (IS_ERR(m2m_dev))
		return PTR_ERR(m2m_dev);
	dev->m2m_dev = m2m_dev;

	pm_runtime_enable(dev->dev);

	vfd = &dev->vfd;
	vfd->lock = &dev->dev_mutex;
	vfd->v4l2_dev = &dev->v4l2_dev;
	video_set_drvdata(vfd, dev);

	ret = video_register_device(vfd, VFL_TYPE_VIDEO, -1);
	if (ret)
		pm_runtime_disable(dev->dev);

	return ret;
}

static void suniv_di_remove(struct platform_device *pdev)
{
	struct suniv_di_dev *dev = platform_get_drvdata(pdev);

	video_unregister_device(&dev->vfd);

	/* Files may stay open, but no job runs from here on */
	mutex_lock(&dev->dev_mutex);
	v4l2_m2m_suspend(dev->m2m_dev);
	mutex_unlock(&dev->dev_mutex);

	pm_runtime_disable(dev->dev);
	if (!pm_runtime_status_suspended(dev->dev))
		suniv_di_runtime_suspend(dev->dev);
	pm_runtime_set_suspended(dev->dev);
}

static const struct dev_pm_ops suniv_di_pm_ops = {
	RUNTIME_PM_OPS(suniv_di_runtime_suspend, suniv_di_runtime_resume, NULL)
};

static const struct of_device_id suniv_di_dt_match[] = {
	{ .compatible = "allwinner,suniv-f1c100s-deinterlace" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, suniv_di_dt_match);

static struct platform_driver suniv_di_driver = {
	.probe		= suniv_di_probe,
	.remove		= suniv_di_remove,
	.driver		= {
		.name		= SUNIV_DI_NAME,
		.of_match_table	= suniv_di_dt_match,
		.pm		= pm_ptr(&suniv_di_pm_ops),
	},
};
module_platform_driver(suniv_di_driver);

MODULE_AUTHOR("Mehmet Tekbaş <btekbas@gmail.com>");
MODULE_DESCRIPTION("Allwinner F1C100s de-interlacer driver");
MODULE_LICENSE("GPL");
