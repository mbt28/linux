// SPDX-License-Identifier: GPL-2.0
/*
 * Cedrus VPU driver: JPEG encoder
 *
 * The F1C100s video engine encodes baseline JPEG with its H.264 encoder
 * ("AVC", VE+0xb00), which reads the picture through an input stage
 * ("ISP", VE+0xa00). The register names are those of Jens Kuske's H.264
 * encoder for the A10 (https://github.com/jemk/cedrus). What the JPEG
 * mode writes where was recorded from the vendor library at work on an
 * F1C200s and checked against the pictures it produced; see the commit
 * that added this file.
 *
 * The Huffman tables are fixed, those of ITU-T T.81 Annex K. The engine
 * writes the entropy-coded data only: the driver writes the headers into
 * the CAPTURE buffer, starts the engine past them and appends EOI.
 *
 * A separate video node, a stateful m2m encoder: OUTPUT a raw picture,
 * CAPTURE one complete baseline JPEG per picture, the quality by
 * V4L2_CID_JPEG_COMPRESSION_QUALITY. It shares the decoder's m2m device,
 * so that encoding and decoding jobs take turns on the engine.
 */

#include <linux/delay.h>
#include <linux/pm_runtime.h>

#include <media/v4l2-ctrls.h>
#include <media/v4l2-event.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-jpeg.h>
#include <media/v4l2-mem2mem.h>
#include <media/videobuf2-dma-contig.h>

#include "cedrus.h"
#include "cedrus_hw.h"
#include "cedrus_regs.h"

#define VE_MODE_ENC_AVC			0x0b

/* the input stage */
#define VE_ISP_INPUT_SIZE		0xa00	/* width << 16 | height, in MBs */
#define VE_ISP_INPUT_STRIDE		0xa04	/* line stride in MBs << 16 */
#define VE_ISP_CTRL			0xa08
#define VE_ISP_CTRL_FORMAT(f)		((f) << 27)
#define VE_ISP_INPUT_CHROMA_STRIDE	0xa14	/* planar chroma stride in MBs */
#define VE_ISP_OUTPUT_SIZE		0xa2c	/* height << 16 | width, in MBs */
#define VE_ISP_INPUT_LUMA		0xa78
#define VE_ISP_INPUT_CHROMA		0xa7c
#define VE_ISP_INPUT_CHROMA2		0xa80	/* the second plane, if planar */

/* the encoder */
#define VE_AVC_PARAM			0xb04
#define VE_AVC_PARAM_JPEG		BIT(31)
#define VE_AVC_PARAM_JPEG_DC		BIT(30)
#define VE_AVC_PARAM_DC_LUMA(v)		((v) & 0x7ff)
#define VE_AVC_PARAM_DC_CHROMA(v)	(((v) & 0x7ff) << 16)
#define VE_AVC_QP			0xb08
#define VE_AVC_CTRL			0xb14
#define VE_AVC_TRIGGER			0xb18
#define VE_AVC_TRIGGER_JPEG		BIT(16)
#define VE_AVC_TRIGGER_ENCODE		0x8
#define VE_AVC_STATUS			0xb1c
#define VE_AVC_STATUS_ERRORS		(BIT(1) | BIT(2))
#define VE_AVC_STATUS_MASK		0x7
#define VE_AVC_VLE_ADDR			0xb80	/* 1 KiB aligned */
#define VE_AVC_VLE_END			0xb84	/* the last byte */
#define VE_AVC_VLE_OFFSET		0xb88	/* where to start, in bits */
#define VE_AVC_VLE_MAX			0xb8c	/* in bits */
#define VE_AVC_VLE_MAX_LIMIT		0x0fff0000
#define VE_AVC_VLE_LENGTH		0xb90	/* where it ended, in bits */
#define VE_AVC_QM_INDEX			0xbe0
#define VE_AVC_QM_DATA			0xbe4

#define CEDRUS_ENC_MIN_SIZE		32
#define CEDRUS_ENC_MAX_SIZE		2048
#define CEDRUS_ENC_HDR_MAX		1024

enum cedrus_enc_layout {
	CEDRUS_ENC_SEMI,	/* Y, then interleaved chroma */
	CEDRUS_ENC_PLANAR,	/* Y, then two chroma planes */
	CEDRUS_ENC_PACKED,	/* one plane, two bytes a pixel */
	CEDRUS_ENC_TILED,	/* NV12_32L32 */
};

struct cedrus_enc_format {
	u32				fourcc;
	u8				isp;	/* VE_ISP_CTRL input format */
	u8				layout;
	bool				is_422;
};

/* the input formats: VE_ISP_CTRL codes as the vendor library writes them */
static const struct cedrus_enc_format cedrus_enc_formats[] = {
	{ V4L2_PIX_FMT_NV12,		0,  CEDRUS_ENC_SEMI,	false },
	{ V4L2_PIX_FMT_NV21,		4,  CEDRUS_ENC_SEMI,	false },
	{ V4L2_PIX_FMT_YUV420,		24, CEDRUS_ENC_PLANAR,	false },
	{ V4L2_PIX_FMT_YVU420,		26, CEDRUS_ENC_PLANAR,	false },
	{ V4L2_PIX_FMT_NV16,		2,  CEDRUS_ENC_SEMI,	true },
	{ V4L2_PIX_FMT_NV61,		6,  CEDRUS_ENC_SEMI,	true },
	{ V4L2_PIX_FMT_YUYV,		1,  CEDRUS_ENC_PACKED,	true },
	{ V4L2_PIX_FMT_UYVY,		3,  CEDRUS_ENC_PACKED,	true },
	{ V4L2_PIX_FMT_YVYU,		5,  CEDRUS_ENC_PACKED,	true },
	{ V4L2_PIX_FMT_VYUY,		7,  CEDRUS_ENC_PACKED,	true },
	{ V4L2_PIX_FMT_NV12_32L32,	10, CEDRUS_ENC_TILED,	false },
};

static const struct cedrus_enc_format *cedrus_enc_find(u32 fourcc)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(cedrus_enc_formats); i++)
		if (cedrus_enc_formats[i].fourcc == fourcc)
			return &cedrus_enc_formats[i];

	return NULL;
}

static void cedrus_enc_prepare_src(struct v4l2_pix_format *pix,
				   const struct cedrus_enc_format *fmt)
{
	unsigned int w = clamp(pix->width, CEDRUS_ENC_MIN_SIZE, CEDRUS_ENC_MAX_SIZE);
	unsigned int h = clamp(pix->height, CEDRUS_ENC_MIN_SIZE, CEDRUS_ENC_MAX_SIZE);
	unsigned int h16 = ALIGN(h, 16), h32 = ALIGN(h, 32);

	pix->width = w;
	pix->height = h;
	pix->pixelformat = fmt->fourcc;
	pix->field = V4L2_FIELD_NONE;

	/* the samples go into the JPEG as they are: full-range BT.601 */
	pix->colorspace = V4L2_COLORSPACE_SRGB;
	pix->xfer_func = V4L2_XFER_FUNC_SRGB;
	pix->ycbcr_enc = V4L2_YCBCR_ENC_601;
	pix->quantization = V4L2_QUANTIZATION_FULL_RANGE;

	/* the input stage reads whole macroblocks: 16-aligned lines and rows */
	switch (fmt->layout) {
	case CEDRUS_ENC_SEMI:
	case CEDRUS_ENC_PLANAR:
		pix->bytesperline = ALIGN(w, 16);
		pix->sizeimage = pix->bytesperline * h16 * (fmt->is_422 ? 2 : 3) /
				 (fmt->is_422 ? 1 : 2);
		break;
	case CEDRUS_ENC_PACKED:
		pix->bytesperline = ALIGN(w, 16) * 2;
		pix->sizeimage = pix->bytesperline * h16;
		break;
	case CEDRUS_ENC_TILED:
		/* as the decoders write it (cedrus_prepare_format) */
		pix->bytesperline = ALIGN(w, 32);
		pix->sizeimage = pix->bytesperline * h32 +
				 pix->bytesperline * ALIGN(h32, 64) / 2;
		break;
	}
}

static void cedrus_enc_prepare_dst(struct v4l2_pix_format *pix,
				   const struct v4l2_pix_format *src)
{
	/* a byte a pixel plus the headers holds all but the finest pictures */
	unsigned int min = ALIGN(ALIGN(src->width, 16) * ALIGN(src->height, 16) +
				 CEDRUS_ENC_HDR_MAX + SZ_8K, SZ_1K);

	pix->pixelformat = V4L2_PIX_FMT_JPEG;
	pix->width = src->width;
	pix->height = src->height;
	pix->field = V4L2_FIELD_NONE;
	pix->bytesperline = 0;
	pix->sizeimage = clamp_t(u32, ALIGN(pix->sizeimage, SZ_1K), min, SZ_16M);
	pix->colorspace = V4L2_COLORSPACE_JPEG;
	pix->xfer_func = V4L2_XFER_FUNC_DEFAULT;
	pix->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	pix->quantization = V4L2_QUANTIZATION_DEFAULT;
}

/* --- the headers ---------------------------------------------------- */

static u8 *cedrus_enc_put16(u8 *p, unsigned int v)
{
	*p++ = v >> 8;
	*p++ = v;
	return p;
}

static void cedrus_enc_tables(unsigned int quality, u8 qt[2][64])
{
	const u8 *ref[2] = { v4l2_jpeg_ref_table_luma_qt,
			     v4l2_jpeg_ref_table_chroma_qt };
	unsigned int scale = quality < 50 ? 5000 / quality : 200 - 2 * quality;
	unsigned int t, i;

	/* libjpeg's scaling of the T.81 tables; natural order */
	for (t = 0; t < 2; t++)
		for (i = 0; i < 64; i++)
			qt[t][i] = clamp((ref[t][i] * scale + 50) / 100, 1U, 255U);
}

/* SOI to SOS, as T.81 has them; returns the length */
static unsigned int cedrus_enc_header(struct cedrus_ctx *ctx, u8 *buf,
				      const u8 qt[2][64])
{
	static const u8 jfif[] = { 0xff, 0xe0, 0x00, 0x10, 'J', 'F', 'I', 'F', 0,
				   1, 1, 0, 0, 1, 0, 1, 0, 0 };
	const struct {
		u8 class_id;
		const u8 *table;
		unsigned int len;
	} ht[] = {
		{ 0x00, v4l2_jpeg_ref_table_luma_dc_ht, V4L2_JPEG_REF_HT_DC_LEN },
		{ 0x10, v4l2_jpeg_ref_table_luma_ac_ht, V4L2_JPEG_REF_HT_AC_LEN },
		{ 0x01, v4l2_jpeg_ref_table_chroma_dc_ht, V4L2_JPEG_REF_HT_DC_LEN },
		{ 0x11, v4l2_jpeg_ref_table_chroma_ac_ht, V4L2_JPEG_REF_HT_AC_LEN },
	};
	u8 *p = buf;
	unsigned int t, i;

	*p++ = 0xff;
	*p++ = 0xd8;
	memcpy(p, jfif, sizeof(jfif));
	p += sizeof(jfif);

	/* DQT: both tables, zigzag order */
	*p++ = 0xff;
	*p++ = 0xdb;
	p = cedrus_enc_put16(p, 2 + 2 * 65);
	for (t = 0; t < 2; t++) {
		*p++ = t;
		for (i = 0; i < 64; i++)
			*p++ = qt[t][v4l2_jpeg_zigzag_scan_index[i]];
	}

	/*
	 * SOF0: 8 bits, Y 2x2, Cb and Cr 1x1. The encoder always writes 4:2:0:
	 * a 4:2:2 input comes out 4:2:0, byte for byte as the same picture
	 * given as NV12 (seen on the F1C200s), whatever sampling the header
	 * says. The vendor library's header says 2x1 for NV16/NV61, which then decode
	 * as garbage.
	 */
	*p++ = 0xff;
	*p++ = 0xc0;
	p = cedrus_enc_put16(p, 17);
	*p++ = 8;
	p = cedrus_enc_put16(p, ctx->src_fmt.height);
	p = cedrus_enc_put16(p, ctx->src_fmt.width);
	*p++ = 3;
	*p++ = 1;
	*p++ = 0x22;
	*p++ = 0;
	*p++ = 2;
	*p++ = 0x11;
	*p++ = 1;
	*p++ = 3;
	*p++ = 0x11;
	*p++ = 1;

	/* DHT: the encoder's own, fixed tables */
	*p++ = 0xff;
	*p++ = 0xc4;
	p = cedrus_enc_put16(p, 2 + 2 * (1 + V4L2_JPEG_REF_HT_DC_LEN) +
			     2 * (1 + V4L2_JPEG_REF_HT_AC_LEN));
	for (t = 0; t < ARRAY_SIZE(ht); t++) {
		*p++ = ht[t].class_id;
		memcpy(p, ht[t].table, ht[t].len);
		p += ht[t].len;
	}

	/* SOS: three components, Y tables 0, chroma tables 1, baseline */
	*p++ = 0xff;
	*p++ = 0xda;
	p = cedrus_enc_put16(p, 12);
	*p++ = 3;
	*p++ = 1;
	*p++ = 0x00;
	*p++ = 2;
	*p++ = 0x11;
	*p++ = 3;
	*p++ = 0x11;
	*p++ = 0;
	*p++ = 63;
	*p++ = 0;

	return p - buf;
}

/* --- the job --------------------------------------------------------- */

static const struct v4l2_event cedrus_enc_eos_event = {
	.type = V4L2_EVENT_EOS,
};

/*
 * Number the job's buffers and, draining, flag the last CAPTURE buffer.
 * Every job that starts ends, well or not, so this is done at the start.
 */
static void cedrus_enc_job_start(struct cedrus_ctx *ctx, struct cedrus_run *run)
{
	run->src->sequence = ctx->sequence[0]++;
	run->dst->sequence = ctx->sequence[1]++;

	if (v4l2_m2m_is_last_draining_src_buf(ctx->fh.m2m_ctx, run->src)) {
		run->dst->flags |= V4L2_BUF_FLAG_LAST;
		v4l2_event_queue_fh(&ctx->fh, &cedrus_enc_eos_event);
		v4l2_m2m_mark_stopped(ctx->fh.m2m_ctx);
	}
}

static int cedrus_enc_setup(struct cedrus_ctx *ctx, struct cedrus_run *run)
{
	struct cedrus_dev *dev = ctx->dev;
	const struct cedrus_enc_format *fmt = ctx->codec.jpeg_enc.fmt;
	unsigned int quality = ctx->codec.jpeg_enc.quality;
	unsigned int w = ctx->src_fmt.width, h = ctx->src_fmt.height;
	unsigned int mbw = DIV_ROUND_UP(w, 16), mbh = DIV_ROUND_UP(h, 16);
	unsigned int bpl = ctx->src_fmt.bytesperline;
	unsigned int size, hdr, t, i;
	dma_addr_t src, dst, chroma;
	u8 qt[2][64];
	u32 reg;
	u8 *out;

	cedrus_enc_job_start(ctx, run);

	out = vb2_plane_vaddr(&run->dst->vb2_buf, 0);
	size = ALIGN_DOWN(vb2_plane_size(&run->dst->vb2_buf, 0), SZ_1K);
	if (!out || size < CEDRUS_ENC_HDR_MAX + SZ_8K)
		return -EINVAL;

	cedrus_enc_tables(quality, qt);
	hdr = cedrus_enc_header(ctx, out, qt);
	ctx->codec.jpeg_enc.size = size;

	src = vb2_dma_contig_plane_dma_addr(&run->src->vb2_buf, 0);
	dst = vb2_dma_contig_plane_dma_addr(&run->dst->vb2_buf, 0);

	cedrus_engine_reset_on_change(ctx);
	cedrus_write(dev, VE_MODE, VE_MODE_ENC_AVC);
	cedrus_write(dev, VE_AVC_TRIGGER, VE_AVC_TRIGGER_JPEG);

	/* the input stage: no scaling, no rotation */
	cedrus_write(dev, VE_ISP_INPUT_SIZE, mbw << 16 | mbh);
	switch (fmt->layout) {
	case CEDRUS_ENC_PACKED:
		reg = bpl / 32;
		break;
	default:
		reg = bpl / 16;
		break;
	}
	cedrus_write(dev, VE_ISP_INPUT_STRIDE, reg << 16);
	cedrus_write(dev, VE_ISP_INPUT_CHROMA_STRIDE, reg);
	cedrus_write(dev, VE_ISP_OUTPUT_SIZE, mbh << 16 | mbw);
	cedrus_write(dev, VE_ISP_CTRL, VE_ISP_CTRL_FORMAT(fmt->isp));

	chroma = src + bpl * (fmt->layout == CEDRUS_ENC_TILED ? ALIGN(h, 32) :
			      ALIGN(h, 16));
	cedrus_write(dev, VE_ISP_INPUT_LUMA, src);
	cedrus_write(dev, VE_ISP_INPUT_CHROMA, chroma);
	cedrus_write(dev, VE_ISP_INPUT_CHROMA2, chroma + (bpl / 2) * ALIGN(h, 16) /
		     (fmt->is_422 ? 1 : 2));

	/*
	 * The interrupts of the three status bits this driver clears; the
	 * vendor library enables 0xf, but an interrupt nobody clears would
	 * stall the decoders' too.
	 */
	cedrus_write(dev, VE_AVC_CTRL, VE_AVC_STATUS_MASK);
	cedrus_write(dev, VE_AVC_STATUS, VE_AVC_STATUS_MASK);

	/* the bitstream: the whole CAPTURE buffer, started past the headers */
	cedrus_write(dev, VE_AVC_VLE_OFFSET, hdr * 8);
	cedrus_write(dev, VE_AVC_VLE_ADDR, dst);
	/* room for EOI: the encoder never reaches the last KiB */
	cedrus_write(dev, VE_AVC_VLE_END, dst + size - 1);
	cedrus_write(dev, VE_AVC_VLE_MAX,
		     min_t(u32, (size - SZ_1K) * 8, VE_AVC_VLE_MAX_LIMIT));

	/*
	 * The DC predictors start at a mid-grey block, quantised: 1024 / the
	 * DC quantiser. Rounded, not truncated as the vendor library does:
	 * truncated, it shifts every block of the plane, by 8.7 grey levels
	 * at quality 10.
	 */
	cedrus_write(dev, VE_AVC_PARAM, VE_AVC_PARAM_JPEG);
	cedrus_write(dev, VE_AVC_PARAM, VE_AVC_PARAM_JPEG | VE_AVC_PARAM_JPEG_DC |
		     VE_AVC_PARAM_DC_LUMA(DIV_ROUND_CLOSEST(1024, qt[0][0])) |
		     VE_AVC_PARAM_DC_CHROMA(DIV_ROUND_CLOSEST(1024, qt[1][0])));

	/*
	 * The vendor library writes 0x518 below quality 80, 0x50c below 90
	 * and 0xc0000000 from 90 up. The first two trade picture quality for
	 * size (a photo at quality 85: 9% smaller and 1.5 dB worse with
	 * 0x518); 0 gives libjpeg's size and quality, and so does 0xc0000000.
	 */
	cedrus_write(dev, VE_AVC_QP, 0);

	/* the quantisers: q/2 and 2^16/q, luma then chroma, natural order */
	cedrus_write(dev, VE_AVC_QM_INDEX, 0);
	for (t = 0; t < 2; t++)
		for (i = 0; i < 64; i++)
			cedrus_write(dev, VE_AVC_QM_DATA,
				     (qt[t][i] >> 1) << 16 |
				     min(0x10000U / qt[t][i] + 1, 0xffffU));

	return 0;
}

static void cedrus_enc_trigger(struct cedrus_ctx *ctx)
{
	cedrus_write(ctx->dev, VE_AVC_TRIGGER,
		     VE_AVC_TRIGGER_JPEG | VE_AVC_TRIGGER_ENCODE);
}

static enum cedrus_irq_status cedrus_enc_irq_status(struct cedrus_ctx *ctx)
{
	u32 reg = cedrus_read(ctx->dev, VE_AVC_STATUS) & VE_AVC_STATUS_MASK;

	if (!reg)
		return CEDRUS_IRQ_NONE;
	if (reg & VE_AVC_STATUS_ERRORS)
		return CEDRUS_IRQ_ERROR;

	return CEDRUS_IRQ_OK;
}

static void cedrus_enc_irq_clear(struct cedrus_ctx *ctx)
{
	cedrus_write(ctx->dev, VE_AVC_STATUS, VE_AVC_STATUS_MASK);
}

static void cedrus_enc_irq_disable(struct cedrus_ctx *ctx)
{
	cedrus_write(ctx->dev, VE_AVC_CTRL, 0);
}

/* the picture is done: end it with EOI and say how long it is */
static void cedrus_enc_finish(struct cedrus_ctx *ctx)
{
	struct vb2_v4l2_buffer *dst = v4l2_m2m_next_dst_buf(ctx->fh.m2m_ctx);
	unsigned int bits = cedrus_read(ctx->dev, VE_AVC_VLE_LENGTH);
	unsigned int len = bits / 8;
	u8 *out = vb2_plane_vaddr(&dst->vb2_buf, 0);

	/* pad a last part byte with 1s, as T.81 F.1.2.3 asks */
	if (bits % 8)
		out[len++] |= 0xff >> (bits % 8);
	if (len + 2 > ctx->codec.jpeg_enc.size)
		len = ctx->codec.jpeg_enc.size - 2;
	out[len] = 0xff;
	out[len + 1] = 0xd9;
	vb2_set_plane_payload(&dst->vb2_buf, 0, len + 2);
}

static struct cedrus_dec_ops cedrus_enc_ops_jpeg = {
	.irq_clear	= cedrus_enc_irq_clear,
	.irq_disable	= cedrus_enc_irq_disable,
	.irq_status	= cedrus_enc_irq_status,
	.finish		= cedrus_enc_finish,
	.setup		= cedrus_enc_setup,
	.trigger	= cedrus_enc_trigger,
};

/* --- queues ---------------------------------------------------------- */

static int cedrus_enc_queue_setup(struct vb2_queue *vq, unsigned int *nbufs,
				  unsigned int *nplanes, unsigned int sizes[],
				  struct device *alloc_devs[])
{
	struct cedrus_ctx *ctx = vb2_get_drv_priv(vq);
	struct v4l2_pix_format *pix = V4L2_TYPE_IS_OUTPUT(vq->type) ?
				      &ctx->src_fmt : &ctx->dst_fmt;

	if (*nplanes)
		return sizes[0] < pix->sizeimage ? -EINVAL : 0;

	sizes[0] = pix->sizeimage;
	*nplanes = 1;

	return 0;
}

static int cedrus_enc_buf_out_validate(struct vb2_buffer *vb)
{
	/* the CAPTURE buffer takes it over (v4l2_m2m_buf_copy_metadata()) */
	to_vb2_v4l2_buffer(vb)->field = V4L2_FIELD_NONE;

	return 0;
}

static int cedrus_enc_buf_prepare(struct vb2_buffer *vb)
{
	struct cedrus_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);
	struct v4l2_pix_format *pix = V4L2_TYPE_IS_OUTPUT(vb->vb2_queue->type) ?
				      &ctx->src_fmt : &ctx->dst_fmt;

	if (vb2_plane_size(vb, 0) < pix->sizeimage)
		return -EINVAL;
	if (V4L2_TYPE_IS_OUTPUT(vb->vb2_queue->type))
		vb2_set_plane_payload(vb, 0, pix->sizeimage);

	return 0;
}

static void cedrus_enc_buf_queue(struct vb2_buffer *vb)
{
	struct cedrus_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);
	struct vb2_v4l2_buffer *vbuf = to_vb2_v4l2_buffer(vb);

	/* drained with no CAPTURE buffer left: this one goes back empty */
	if (V4L2_TYPE_IS_CAPTURE(vb->vb2_queue->type) &&
	    vb2_is_streaming(vb->vb2_queue) &&
	    v4l2_m2m_dst_buf_is_last(ctx->fh.m2m_ctx)) {
		vbuf->sequence = ctx->sequence[1]++;
		v4l2_m2m_last_buffer_done(ctx->fh.m2m_ctx, vbuf);
		v4l2_event_queue_fh(&ctx->fh, &cedrus_enc_eos_event);
		return;
	}

	v4l2_m2m_buf_queue(ctx->fh.m2m_ctx, vbuf);
}

static void cedrus_enc_return_bufs(struct vb2_queue *vq,
				   enum vb2_buffer_state state)
{
	struct cedrus_ctx *ctx = vb2_get_drv_priv(vq);
	struct vb2_v4l2_buffer *vbuf;

	while ((vbuf = V4L2_TYPE_IS_OUTPUT(vq->type) ?
			v4l2_m2m_src_buf_remove(ctx->fh.m2m_ctx) :
			v4l2_m2m_dst_buf_remove(ctx->fh.m2m_ctx)))
		v4l2_m2m_buf_done(vbuf, state);
}

static int cedrus_enc_start_streaming(struct vb2_queue *vq, unsigned int count)
{
	struct cedrus_ctx *ctx = vb2_get_drv_priv(vq);
	int ret;

	v4l2_m2m_update_start_streaming_state(ctx->fh.m2m_ctx, vq);
	ctx->sequence[V4L2_TYPE_IS_CAPTURE(vq->type)] = 0;

	if (!V4L2_TYPE_IS_OUTPUT(vq->type))
		return 0;

	ret = pm_runtime_resume_and_get(ctx->dev->dev);
	if (ret < 0)
		cedrus_enc_return_bufs(vq, VB2_BUF_STATE_QUEUED);

	return ret < 0 ? ret : 0;
}

static void cedrus_enc_stop_streaming(struct vb2_queue *vq)
{
	struct cedrus_ctx *ctx = vb2_get_drv_priv(vq);

	cedrus_enc_return_bufs(vq, VB2_BUF_STATE_ERROR);

	if (V4L2_TYPE_IS_OUTPUT(vq->type)) {
		v4l2_m2m_update_stop_streaming_state(ctx->fh.m2m_ctx, vq);
		if (v4l2_m2m_has_stopped(ctx->fh.m2m_ctx))
			v4l2_event_queue_fh(&ctx->fh, &cedrus_enc_eos_event);
		pm_runtime_put(ctx->dev->dev);
	}
}

static const struct vb2_ops cedrus_enc_qops = {
	.queue_setup		= cedrus_enc_queue_setup,
	.buf_out_validate	= cedrus_enc_buf_out_validate,
	.buf_prepare		= cedrus_enc_buf_prepare,
	.buf_queue		= cedrus_enc_buf_queue,
	.start_streaming	= cedrus_enc_start_streaming,
	.stop_streaming		= cedrus_enc_stop_streaming,
};

static int cedrus_enc_queue_init(void *priv, struct vb2_queue *src_vq,
				 struct vb2_queue *dst_vq)
{
	struct cedrus_ctx *ctx = priv;
	int ret;

	src_vq->type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	src_vq->io_modes = VB2_MMAP | VB2_DMABUF;
	src_vq->drv_priv = ctx;
	src_vq->buf_struct_size = sizeof(struct v4l2_m2m_buffer);
	src_vq->ops = &cedrus_enc_qops;
	src_vq->mem_ops = &vb2_dma_contig_memops;
	src_vq->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	src_vq->lock = &ctx->dev->dev_mutex;
	src_vq->dev = ctx->dev->dev;

	ret = vb2_queue_init(src_vq);
	if (ret)
		return ret;

	/* the CPU writes the headers: a kernel mapping, so MMAP only */
	dst_vq->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	dst_vq->io_modes = VB2_MMAP;
	dst_vq->drv_priv = ctx;
	dst_vq->buf_struct_size = sizeof(struct v4l2_m2m_buffer);
	dst_vq->ops = &cedrus_enc_qops;
	dst_vq->mem_ops = &vb2_dma_contig_memops;
	dst_vq->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	dst_vq->lock = &ctx->dev->dev_mutex;
	dst_vq->dev = ctx->dev->dev;

	return vb2_queue_init(dst_vq);
}

/* --- ioctls ---------------------------------------------------------- */

static int cedrus_enc_querycap(struct file *file, void *priv,
			       struct v4l2_capability *cap)
{
	strscpy(cap->driver, CEDRUS_NAME, sizeof(cap->driver));
	strscpy(cap->card, CEDRUS_NAME "-jpeg-enc", sizeof(cap->card));
	snprintf(cap->bus_info, sizeof(cap->bus_info),
		 "platform:%s", CEDRUS_NAME);

	return 0;
}

static int cedrus_enc_enum_fmt_out(struct file *file, void *priv,
				   struct v4l2_fmtdesc *f)
{
	if (f->index >= ARRAY_SIZE(cedrus_enc_formats))
		return -EINVAL;

	f->pixelformat = cedrus_enc_formats[f->index].fourcc;

	return 0;
}

static int cedrus_enc_enum_fmt_cap(struct file *file, void *priv,
				   struct v4l2_fmtdesc *f)
{
	if (f->index)
		return -EINVAL;

	f->pixelformat = V4L2_PIX_FMT_JPEG;
	f->flags = V4L2_FMT_FLAG_COMPRESSED;

	return 0;
}

static int cedrus_enc_g_fmt(struct file *file, void *priv,
			    struct v4l2_format *f)
{
	struct cedrus_ctx *ctx = cedrus_file2ctx(file);

	f->fmt.pix = V4L2_TYPE_IS_OUTPUT(f->type) ? ctx->src_fmt : ctx->dst_fmt;

	return 0;
}

static int cedrus_enc_try_fmt_out(struct file *file, void *priv,
				  struct v4l2_format *f)
{
	const struct cedrus_enc_format *fmt = cedrus_enc_find(f->fmt.pix.pixelformat);

	cedrus_enc_prepare_src(&f->fmt.pix, fmt ?: &cedrus_enc_formats[0]);

	return 0;
}

static int cedrus_enc_try_fmt_cap(struct file *file, void *priv,
				  struct v4l2_format *f)
{
	struct cedrus_ctx *ctx = cedrus_file2ctx(file);

	cedrus_enc_prepare_dst(&f->fmt.pix, &ctx->src_fmt);

	return 0;
}

static int cedrus_enc_s_fmt_out(struct file *file, void *priv,
				struct v4l2_format *f)
{
	struct cedrus_ctx *ctx = cedrus_file2ctx(file);

	if (vb2_is_busy(v4l2_m2m_get_src_vq(ctx->fh.m2m_ctx)) ||
	    vb2_is_busy(v4l2_m2m_get_dst_vq(ctx->fh.m2m_ctx)))
		return -EBUSY;

	cedrus_enc_try_fmt_out(file, priv, f);
	ctx->src_fmt = f->fmt.pix;
	ctx->codec.jpeg_enc.fmt = cedrus_enc_find(ctx->src_fmt.pixelformat);

	/* the CAPTURE format follows */
	ctx->dst_fmt.sizeimage = 0;
	cedrus_enc_prepare_dst(&ctx->dst_fmt, &ctx->src_fmt);

	return 0;
}

static int cedrus_enc_s_fmt_cap(struct file *file, void *priv,
				struct v4l2_format *f)
{
	struct cedrus_ctx *ctx = cedrus_file2ctx(file);

	if (vb2_is_busy(v4l2_m2m_get_dst_vq(ctx->fh.m2m_ctx)))
		return -EBUSY;

	cedrus_enc_try_fmt_cap(file, priv, f);
	ctx->dst_fmt = f->fmt.pix;

	return 0;
}

static int cedrus_enc_encoder_cmd(struct file *file, void *priv,
				  struct v4l2_encoder_cmd *ec)
{
	struct cedrus_ctx *ctx = cedrus_file2ctx(file);
	struct v4l2_m2m_ctx *m2m_ctx = ctx->fh.m2m_ctx;
	int ret;

	ret = v4l2_m2m_ioctl_try_encoder_cmd(file, priv, ec);
	if (ret)
		return ret;

	if (!vb2_is_streaming(v4l2_m2m_get_src_vq(m2m_ctx)) ||
	    !vb2_is_streaming(v4l2_m2m_get_dst_vq(m2m_ctx)))
		return 0;

	ret = v4l2_m2m_ioctl_encoder_cmd(file, priv, ec);
	if (ret)
		return ret;

	if (ec->cmd == V4L2_ENC_CMD_STOP && v4l2_m2m_has_stopped(m2m_ctx))
		v4l2_event_queue_fh(&ctx->fh, &cedrus_enc_eos_event);
	if (ec->cmd == V4L2_ENC_CMD_START && v4l2_m2m_has_stopped(m2m_ctx))
		vb2_clear_last_buffer_dequeued(v4l2_m2m_get_dst_vq(m2m_ctx));

	return 0;
}

static int cedrus_enc_subscribe_event(struct v4l2_fh *fh,
				      const struct v4l2_event_subscription *sub)
{
	if (sub->type == V4L2_EVENT_EOS)
		return v4l2_event_subscribe(fh, sub, 0, NULL);

	return v4l2_ctrl_subscribe_event(fh, sub);
}

static const struct v4l2_ioctl_ops cedrus_enc_ioctl_ops = {
	.vidioc_querycap		= cedrus_enc_querycap,

	.vidioc_enum_fmt_vid_cap	= cedrus_enc_enum_fmt_cap,
	.vidioc_g_fmt_vid_cap		= cedrus_enc_g_fmt,
	.vidioc_try_fmt_vid_cap		= cedrus_enc_try_fmt_cap,
	.vidioc_s_fmt_vid_cap		= cedrus_enc_s_fmt_cap,

	.vidioc_enum_fmt_vid_out	= cedrus_enc_enum_fmt_out,
	.vidioc_g_fmt_vid_out		= cedrus_enc_g_fmt,
	.vidioc_try_fmt_vid_out		= cedrus_enc_try_fmt_out,
	.vidioc_s_fmt_vid_out		= cedrus_enc_s_fmt_out,

	.vidioc_reqbufs			= v4l2_m2m_ioctl_reqbufs,
	.vidioc_querybuf		= v4l2_m2m_ioctl_querybuf,
	.vidioc_qbuf			= v4l2_m2m_ioctl_qbuf,
	.vidioc_dqbuf			= v4l2_m2m_ioctl_dqbuf,
	.vidioc_prepare_buf		= v4l2_m2m_ioctl_prepare_buf,
	.vidioc_create_bufs		= v4l2_m2m_ioctl_create_bufs,
	.vidioc_expbuf			= v4l2_m2m_ioctl_expbuf,

	.vidioc_streamon		= v4l2_m2m_ioctl_streamon,
	.vidioc_streamoff		= v4l2_m2m_ioctl_streamoff,

	.vidioc_try_encoder_cmd		= v4l2_m2m_ioctl_try_encoder_cmd,
	.vidioc_encoder_cmd		= cedrus_enc_encoder_cmd,

	.vidioc_subscribe_event		= cedrus_enc_subscribe_event,
	.vidioc_unsubscribe_event	= v4l2_event_unsubscribe,
};

/* --- controls and the file ------------------------------------------- */

static int cedrus_enc_s_ctrl(struct v4l2_ctrl *ctrl)
{
	struct cedrus_ctx *ctx = container_of(ctrl->handler, struct cedrus_ctx,
					      hdl);

	if (ctrl->id != V4L2_CID_JPEG_COMPRESSION_QUALITY)
		return -EINVAL;

	ctx->codec.jpeg_enc.quality = ctrl->val;

	return 0;
}

static const struct v4l2_ctrl_ops cedrus_enc_ctrl_ops = {
	.s_ctrl = cedrus_enc_s_ctrl,
};

static int cedrus_enc_open(struct file *file)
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
	ctx->current_codec = &cedrus_enc_ops_jpeg;

	v4l2_ctrl_handler_init(&ctx->hdl, 1);
	v4l2_ctrl_new_std(&ctx->hdl, &cedrus_enc_ctrl_ops,
			  V4L2_CID_JPEG_COMPRESSION_QUALITY, 1, 100, 1, 85);
	ret = ctx->hdl.error;
	if (ret)
		goto err_ctrls;
	ctx->fh.ctrl_handler = &ctx->hdl;
	v4l2_ctrl_handler_setup(&ctx->hdl);

	ctx->src_fmt.pixelformat = V4L2_PIX_FMT_NV12;
	ctx->src_fmt.width = 640;
	ctx->src_fmt.height = 480;
	ctx->codec.jpeg_enc.fmt = &cedrus_enc_formats[0];
	cedrus_enc_prepare_src(&ctx->src_fmt, ctx->codec.jpeg_enc.fmt);
	cedrus_enc_prepare_dst(&ctx->dst_fmt, &ctx->src_fmt);

	ctx->fh.m2m_ctx = v4l2_m2m_ctx_init(dev->m2m_dev, ctx,
					    &cedrus_enc_queue_init);
	if (IS_ERR(ctx->fh.m2m_ctx)) {
		ret = PTR_ERR(ctx->fh.m2m_ctx);
		goto err_ctrls;
	}

	v4l2_fh_add(&ctx->fh, file);
	mutex_unlock(&dev->dev_mutex);

	return 0;

err_ctrls:
	v4l2_ctrl_handler_free(&ctx->hdl);
	v4l2_fh_exit(&ctx->fh);
	kfree(ctx);
err_unlock:
	mutex_unlock(&dev->dev_mutex);

	return ret;
}

static int cedrus_enc_release(struct file *file)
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

static const struct v4l2_file_operations cedrus_enc_fops = {
	.owner		= THIS_MODULE,
	.open		= cedrus_enc_open,
	.release	= cedrus_enc_release,
	.poll		= v4l2_m2m_fop_poll,
	.unlocked_ioctl	= video_ioctl2,
	.mmap		= v4l2_m2m_fop_mmap,
};

int cedrus_enc_register(struct cedrus_dev *dev)
{
	struct video_device *vfd = &dev->enc_node.vfd;

	vfd->fops = &cedrus_enc_fops;
	vfd->ioctl_ops = &cedrus_enc_ioctl_ops;
	snprintf(vfd->name, sizeof(vfd->name), "%s-jpeg-enc", CEDRUS_NAME);

	return cedrus_node_register(dev, &dev->enc_node,
				    MEDIA_ENT_F_PROC_VIDEO_ENCODER);
}

void cedrus_enc_unregister(struct cedrus_dev *dev)
{
	cedrus_node_unregister(&dev->enc_node);
}
