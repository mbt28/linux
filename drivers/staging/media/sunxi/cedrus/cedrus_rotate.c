// SPDX-License-Identifier: GPL-2.0
/*
 * Cedrus VPU driver: picture rotation
 *
 * The MPEG engine rotates a 32x32-tiled 4:2:0 picture by 90, 180 or 270
 * degrees on its own, without decoding anything: from its reconstruction
 * buffer (VE_DEC_MPEG_REC_LUMA/CHROMA) to its rotate/scale-down output
 * (VE_DEC_MPEG_ROT_LUMA/CHROMA), started with the rotate trigger. What
 * the job needs was recorded from the vendor library at work on an
 * F1C200s; see the commit that added this file.
 *
 * A separate video node, a stateful m2m device: OUTPUT and CAPTURE
 * NV12_32L32, the decoders' own format, the angle by V4L2_CID_ROTATE
 * (clockwise). A picture of no whole macroblocks is rotated padded to
 * them, so that it may land off the CAPTURE frame's origin; the COMPOSE
 * selection says where it is.
 */

#include <media/v4l2-ctrls.h>
#include <media/v4l2-event.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-mem2mem.h>
#include <media/videobuf2-dma-contig.h>

#include "cedrus.h"
#include "cedrus_hw.h"
#include "cedrus_regs.h"
#include "cedrus_video.h"

static unsigned int cedrus_rotate_angle(struct cedrus_ctx *ctx)
{
	return ctx->codec.rotate.angle / 90;
}

/*
 * The frame the engine writes, in whole macroblocks, and where in it the
 * picture is.
 */
static void cedrus_rotate_rects(struct cedrus_ctx *ctx, struct v4l2_rect *frame,
				struct v4l2_rect *pic)
{
	unsigned int w = ctx->src_fmt.width, h = ctx->src_fmt.height;
	unsigned int pw = ALIGN(w, 16), ph = ALIGN(h, 16);

	switch (cedrus_rotate_angle(ctx)) {
	case 1:
		*frame = (struct v4l2_rect){ 0, 0, ph, pw };
		*pic = (struct v4l2_rect){ ph - h, 0, h, w };
		break;
	case 2:
		*frame = (struct v4l2_rect){ 0, 0, pw, ph };
		*pic = (struct v4l2_rect){ pw - w, ph - h, w, h };
		break;
	case 3:
		*frame = (struct v4l2_rect){ 0, 0, ph, pw };
		*pic = (struct v4l2_rect){ 0, pw - w, h, w };
		break;
	default:
		*frame = (struct v4l2_rect){ 0, 0, w, h };
		*pic = *frame;
		break;
	}
}

/* the buffer is laid out as the decoders' frames, the height kept */
static void cedrus_rotate_prepare(struct v4l2_pix_format *pix)
{
	u32 height = pix->height;

	pix->pixelformat = V4L2_PIX_FMT_NV12_32L32;
	pix->field = V4L2_FIELD_NONE;
	cedrus_prepare_format(pix);
	pix->height = clamp(height, 16U, pix->height);
}

static void cedrus_rotate_prepare_dst(struct cedrus_ctx *ctx,
				      struct v4l2_pix_format *pix)
{
	struct v4l2_rect frame, pic;

	cedrus_rotate_rects(ctx, &frame, &pic);
	*pix = ctx->src_fmt;
	pix->width = frame.width;
	pix->height = frame.height;
	cedrus_rotate_prepare(pix);
}

/* --- the job --------------------------------------------------------- */

static int cedrus_rotate_setup(struct cedrus_ctx *ctx, struct cedrus_run *run)
{
	struct cedrus_dev *dev = ctx->dev;
	unsigned int mbw = DIV_ROUND_UP(ctx->src_fmt.width, 16);
	unsigned int mbh = DIV_ROUND_UP(ctx->src_fmt.height, 16);
	struct vb2_buffer *src = &run->src->vb2_buf, *dst = &run->dst->vb2_buf;
	dma_addr_t src_addr = vb2_dma_contig_plane_dma_addr(src, 0);
	dma_addr_t dst_addr = vb2_dma_contig_plane_dma_addr(dst, 0);

	cedrus_raw_job_start(ctx, run);
	cedrus_engine_reset_on_change(ctx);
	cedrus_write(dev, VE_MODE, VE_MODE_REC_WR_MODE_2MB |
		     VE_MODE_DDR_MODE_BW_128 | VE_MODE_DEC_MPEG);

	cedrus_write(dev, VE_DEC_MPEG_JPEG_SIZE,
		     VE_DEC_MPEG_JPEG_SIZE_WIDTH(mbw) |
		     VE_DEC_MPEG_JPEG_SIZE_HEIGHT(mbh));

	cedrus_write(dev, VE_DEC_MPEG_REC_LUMA, src_addr);
	cedrus_write(dev, VE_DEC_MPEG_REC_CHROMA, src_addr +
		     ctx->src_fmt.bytesperline * ALIGN(ctx->src_fmt.height, 32));
	cedrus_write(dev, VE_DEC_MPEG_ROT_LUMA, dst_addr);
	cedrus_write(dev, VE_DEC_MPEG_ROT_CHROMA, dst_addr +
		     ctx->dst_fmt.bytesperline * ALIGN(ctx->dst_fmt.height, 32));
	cedrus_write(dev, VE_DEC_MPEG_SD_ROT_DBLK_CTL, cedrus_rotate_angle(ctx));

	cedrus_write(dev, VE_DEC_MPEG_CTRL,
		     VE_DEC_MPEG_CTRL_ROTATE_SCALE_OUT_EN |
		     VE_DEC_MPEG_CTRL_ROTATE_IRQ_EN |
		     VE_DEC_MPEG_CTRL_ERROR_IRQ_EN |
		     VE_DEC_MPEG_CTRL_FINISH_IRQ_EN);
	cedrus_write(dev, VE_DEC_MPEG_STATUS, VE_DEC_MPEG_STATUS_ROTATE_SUCCESS |
		     VE_DEC_MPEG_STATUS_CHECK_MASK);

	return 0;
}

static void cedrus_rotate_trigger(struct cedrus_ctx *ctx)
{
	/* one word: the engine does not start on byte writes */
	cedrus_write(ctx->dev, VE_DEC_MPEG_TRIGGER,
		     VE_DEC_MPEG_TRIGGER_HW_ROTATE);
}

static enum cedrus_irq_status cedrus_rotate_irq_status(struct cedrus_ctx *ctx)
{
	u32 reg = cedrus_read(ctx->dev, VE_DEC_MPEG_STATUS);

	if (reg & VE_DEC_MPEG_STATUS_ERROR)
		return CEDRUS_IRQ_ERROR;
	if (reg & VE_DEC_MPEG_STATUS_ROTATE_SUCCESS)
		return CEDRUS_IRQ_OK;

	return CEDRUS_IRQ_NONE;
}

static void cedrus_rotate_irq_clear(struct cedrus_ctx *ctx)
{
	cedrus_write(ctx->dev, VE_DEC_MPEG_STATUS,
		     VE_DEC_MPEG_STATUS_ROTATE_SUCCESS |
		     VE_DEC_MPEG_STATUS_CHECK_MASK);
}

static void cedrus_rotate_irq_disable(struct cedrus_ctx *ctx)
{
	struct cedrus_dev *dev = ctx->dev;
	u32 reg = cedrus_read(dev, VE_DEC_MPEG_CTRL);

	reg &= ~(VE_DEC_MPEG_CTRL_IRQ_MASK | VE_DEC_MPEG_CTRL_ROTATE_IRQ_EN);
	cedrus_write(dev, VE_DEC_MPEG_CTRL, reg);
}

static struct cedrus_dec_ops cedrus_rotate_ops = {
	.irq_clear	= cedrus_rotate_irq_clear,
	.irq_disable	= cedrus_rotate_irq_disable,
	.irq_status	= cedrus_rotate_irq_status,
	.setup		= cedrus_rotate_setup,
	.trigger	= cedrus_rotate_trigger,
};

/* --- the node -------------------------------------------------------- */

static int cedrus_rotate_queue_init(void *priv, struct vb2_queue *src_vq,
				    struct vb2_queue *dst_vq)
{
	struct cedrus_ctx *ctx = priv;
	struct vb2_queue *vq[2] = { src_vq, dst_vq };
	unsigned int i;
	int ret;

	for (i = 0; i < 2; i++) {
		vq[i]->type = i ? V4L2_BUF_TYPE_VIDEO_CAPTURE :
				  V4L2_BUF_TYPE_VIDEO_OUTPUT;
		vq[i]->io_modes = VB2_MMAP | VB2_DMABUF;
		vq[i]->drv_priv = ctx;
		vq[i]->buf_struct_size = sizeof(struct v4l2_m2m_buffer);
		vq[i]->ops = &cedrus_raw_qops;
		vq[i]->mem_ops = &vb2_dma_contig_memops;
		vq[i]->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
		vq[i]->lock = &ctx->dev->dev_mutex;
		vq[i]->dev = ctx->dev->dev;

		ret = vb2_queue_init(vq[i]);
		if (ret)
			return ret;
	}

	return 0;
}

static int cedrus_rotate_querycap(struct file *file, void *priv,
				  struct v4l2_capability *cap)
{
	strscpy(cap->driver, CEDRUS_NAME, sizeof(cap->driver));
	strscpy(cap->card, CEDRUS_NAME "-rotate", sizeof(cap->card));
	snprintf(cap->bus_info, sizeof(cap->bus_info),
		 "platform:%s", CEDRUS_NAME);

	return 0;
}

static int cedrus_rotate_enum_fmt(struct file *file, void *priv,
				  struct v4l2_fmtdesc *f)
{
	if (f->index)
		return -EINVAL;

	f->pixelformat = V4L2_PIX_FMT_NV12_32L32;

	return 0;
}

static int cedrus_rotate_g_fmt(struct file *file, void *priv,
			       struct v4l2_format *f)
{
	struct cedrus_ctx *ctx = cedrus_file2ctx(file);

	f->fmt.pix = V4L2_TYPE_IS_OUTPUT(f->type) ? ctx->src_fmt : ctx->dst_fmt;

	return 0;
}

static int cedrus_rotate_try_fmt_out(struct file *file, void *priv,
				     struct v4l2_format *f)
{
	cedrus_rotate_prepare(&f->fmt.pix);

	return 0;
}

/* CAPTURE follows OUTPUT and the angle */
static int cedrus_rotate_try_fmt_cap(struct file *file, void *priv,
				     struct v4l2_format *f)
{
	cedrus_rotate_prepare_dst(cedrus_file2ctx(file), &f->fmt.pix);

	return 0;
}

static int cedrus_rotate_s_fmt_out(struct file *file, void *priv,
				   struct v4l2_format *f)
{
	struct cedrus_ctx *ctx = cedrus_file2ctx(file);

	if (vb2_is_busy(v4l2_m2m_get_src_vq(ctx->fh.m2m_ctx)) ||
	    vb2_is_busy(v4l2_m2m_get_dst_vq(ctx->fh.m2m_ctx)))
		return -EBUSY;

	cedrus_rotate_prepare(&f->fmt.pix);
	ctx->src_fmt = f->fmt.pix;
	cedrus_rotate_prepare_dst(ctx, &ctx->dst_fmt);

	return 0;
}

static int cedrus_rotate_s_fmt_cap(struct file *file, void *priv,
				   struct v4l2_format *f)
{
	struct cedrus_ctx *ctx = cedrus_file2ctx(file);

	if (vb2_is_busy(v4l2_m2m_get_dst_vq(ctx->fh.m2m_ctx)))
		return -EBUSY;

	cedrus_rotate_prepare_dst(ctx, &f->fmt.pix);
	ctx->dst_fmt = f->fmt.pix;

	return 0;
}

static int cedrus_rotate_g_selection(struct file *file, void *priv,
				     struct v4l2_selection *s)
{
	struct cedrus_ctx *ctx = cedrus_file2ctx(file);
	struct v4l2_rect frame, pic;

	if (s->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;

	cedrus_rotate_rects(ctx, &frame, &pic);

	switch (s->target) {
	case V4L2_SEL_TGT_COMPOSE:
	case V4L2_SEL_TGT_COMPOSE_DEFAULT:
		s->r = pic;
		return 0;
	case V4L2_SEL_TGT_COMPOSE_BOUNDS:
	case V4L2_SEL_TGT_COMPOSE_PADDED:
		s->r = frame;
		return 0;
	}

	return -EINVAL;
}

static const struct v4l2_ioctl_ops cedrus_rotate_ioctl_ops = {
	.vidioc_querycap		= cedrus_rotate_querycap,

	.vidioc_enum_fmt_vid_cap	= cedrus_rotate_enum_fmt,
	.vidioc_g_fmt_vid_cap		= cedrus_rotate_g_fmt,
	.vidioc_try_fmt_vid_cap		= cedrus_rotate_try_fmt_cap,
	.vidioc_s_fmt_vid_cap		= cedrus_rotate_s_fmt_cap,

	.vidioc_enum_fmt_vid_out	= cedrus_rotate_enum_fmt,
	.vidioc_g_fmt_vid_out		= cedrus_rotate_g_fmt,
	.vidioc_try_fmt_vid_out		= cedrus_rotate_try_fmt_out,
	.vidioc_s_fmt_vid_out		= cedrus_rotate_s_fmt_out,

	.vidioc_g_selection		= cedrus_rotate_g_selection,

	.vidioc_reqbufs			= v4l2_m2m_ioctl_reqbufs,
	.vidioc_querybuf		= v4l2_m2m_ioctl_querybuf,
	.vidioc_qbuf			= v4l2_m2m_ioctl_qbuf,
	.vidioc_dqbuf			= v4l2_m2m_ioctl_dqbuf,
	.vidioc_prepare_buf		= v4l2_m2m_ioctl_prepare_buf,
	.vidioc_create_bufs		= v4l2_m2m_ioctl_create_bufs,
	.vidioc_expbuf			= v4l2_m2m_ioctl_expbuf,

	.vidioc_streamon		= v4l2_m2m_ioctl_streamon,
	.vidioc_streamoff		= v4l2_m2m_ioctl_streamoff,

	.vidioc_subscribe_event		= v4l2_ctrl_subscribe_event,
	.vidioc_unsubscribe_event	= v4l2_event_unsubscribe,
};

static int cedrus_rotate_s_ctrl(struct v4l2_ctrl *ctrl)
{
	struct cedrus_ctx *ctx = container_of(ctrl->handler, struct cedrus_ctx,
					      hdl);

	/* the CAPTURE format depends on the angle */
	if (vb2_is_busy(v4l2_m2m_get_dst_vq(ctx->fh.m2m_ctx)))
		return -EBUSY;

	ctx->codec.rotate.angle = ctrl->val;
	cedrus_rotate_prepare_dst(ctx, &ctx->dst_fmt);

	return 0;
}

static const struct v4l2_ctrl_ops cedrus_rotate_ctrl_ops = {
	.s_ctrl = cedrus_rotate_s_ctrl,
};

static int cedrus_rotate_open(struct file *file)
{
	struct cedrus_dev *dev = video_drvdata(file);
	struct cedrus_ctx *ctx;
	int ret;

	if (mutex_lock_interruptible(&dev->dev_mutex))
		return -ERESTARTSYS;

	ctx = kzalloc_obj(*ctx);
	if (!ctx) {
		ret = -ENOMEM;
		goto err_unlock;
	}

	v4l2_fh_init(&ctx->fh, video_devdata(file));
	ctx->dev = dev;
	ctx->current_codec = &cedrus_rotate_ops;

	ctx->src_fmt.width = 640;
	ctx->src_fmt.height = 480;
	cedrus_rotate_prepare(&ctx->src_fmt);
	cedrus_rotate_prepare_dst(ctx, &ctx->dst_fmt);

	ctx->fh.m2m_ctx = v4l2_m2m_ctx_init(dev->m2m_dev, ctx,
					    &cedrus_rotate_queue_init);
	if (IS_ERR(ctx->fh.m2m_ctx)) {
		ret = PTR_ERR(ctx->fh.m2m_ctx);
		goto err_fh;
	}

	v4l2_ctrl_handler_init(&ctx->hdl, 1);
	v4l2_ctrl_new_std(&ctx->hdl, &cedrus_rotate_ctrl_ops, V4L2_CID_ROTATE,
			  0, 270, 90, 0);
	ret = ctx->hdl.error;
	if (ret)
		goto err_ctrls;
	ctx->fh.ctrl_handler = &ctx->hdl;

	v4l2_fh_add(&ctx->fh, file);
	mutex_unlock(&dev->dev_mutex);

	return 0;

err_ctrls:
	v4l2_ctrl_handler_free(&ctx->hdl);
	v4l2_m2m_ctx_release(ctx->fh.m2m_ctx);
err_fh:
	v4l2_fh_exit(&ctx->fh);
	kfree(ctx);
err_unlock:
	mutex_unlock(&dev->dev_mutex);

	return ret;
}

static int cedrus_rotate_release(struct file *file)
{
	struct cedrus_dev *dev = video_drvdata(file);
	struct cedrus_ctx *ctx = cedrus_file2ctx(file);

	mutex_lock(&dev->dev_mutex);
	v4l2_fh_del(&ctx->fh, file);
	v4l2_m2m_ctx_release(ctx->fh.m2m_ctx);
	v4l2_ctrl_handler_free(&ctx->hdl);
	v4l2_fh_exit(&ctx->fh);
	kfree(ctx);
	mutex_unlock(&dev->dev_mutex);

	return 0;
}

static const struct v4l2_file_operations cedrus_rotate_fops = {
	.owner		= THIS_MODULE,
	.open		= cedrus_rotate_open,
	.release	= cedrus_rotate_release,
	.poll		= v4l2_m2m_fop_poll,
	.unlocked_ioctl	= video_ioctl2,
	.mmap		= v4l2_m2m_fop_mmap,
};

int cedrus_rotate_register(struct cedrus_dev *dev)
{
	struct video_device *vfd = &dev->rotate_node.vfd;

	vfd->fops = &cedrus_rotate_fops;
	vfd->ioctl_ops = &cedrus_rotate_ioctl_ops;
	snprintf(vfd->name, sizeof(vfd->name), "%s-rotate", CEDRUS_NAME);

	return cedrus_node_register(dev, &dev->rotate_node,
				    MEDIA_ENT_F_PROC_VIDEO_PIXEL_FORMATTER);
}

void cedrus_rotate_unregister(struct cedrus_dev *dev)
{
	cedrus_node_unregister(&dev->rotate_node);
}
