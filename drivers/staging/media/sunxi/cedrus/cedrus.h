/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Cedrus VPU driver
 *
 * Copyright (C) 2016 Florent Revest <florent.revest@free-electrons.com>
 * Copyright (C) 2018 Paul Kocialkowski <paul.kocialkowski@bootlin.com>
 * Copyright (C) 2018 Bootlin
 *
 * Based on the vim2m driver, that is:
 *
 * Copyright (c) 2009-2010 Samsung Electronics Co., Ltd.
 * Pawel Osciak, <pawel@osciak.com>
 * Marek Szyprowski, <m.szyprowski@samsung.com>
 */

#ifndef _CEDRUS_H_
#define _CEDRUS_H_

#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-mem2mem.h>
#include <media/videobuf2-v4l2.h>
#include <media/videobuf2-dma-contig.h>

#include <linux/iopoll.h>
#include <linux/platform_device.h>
#include <linux/workqueue.h>

#define CEDRUS_NAME			"cedrus"

#define CEDRUS_CAPABILITY_UNTILED	BIT(0)
#define CEDRUS_CAPABILITY_H265_DEC	BIT(1)
#define CEDRUS_CAPABILITY_H264_DEC	BIT(2)
#define CEDRUS_CAPABILITY_MPEG2_DEC	BIT(3)
#define CEDRUS_CAPABILITY_VP8_DEC	BIT(4)
#define CEDRUS_CAPABILITY_H265_10_DEC	BIT(5)
#define CEDRUS_CAPABILITY_JPEG_DEC	BIT(6)
#define CEDRUS_CAPABILITY_JPEG_ENC	BIT(7)
#define CEDRUS_CAPABILITY_ROTATE	BIT(8)
#define CEDRUS_CAPABILITY_MPEG4_DEC	BIT(9)

/*
 * The engine has no internal SRAM for the deblocking filter and intra
 * prediction data, so both buffers must be in DRAM at every width.
 */
#define CEDRUS_QUIRK_NO_PRED_SRAM	BIT(0)
#define CEDRUS_QUIRK_RESET_ON_CODEC_CHANGE	BIT(1)

enum cedrus_irq_status {
	CEDRUS_IRQ_NONE,
	CEDRUS_IRQ_ERROR,
	CEDRUS_IRQ_OK,
};

enum cedrus_h264_pic_type {
	CEDRUS_H264_PIC_TYPE_FRAME	= 0,
	CEDRUS_H264_PIC_TYPE_FIELD,
	CEDRUS_H264_PIC_TYPE_MBAFF,
};

struct cedrus_control {
	struct v4l2_ctrl_config cfg;
	unsigned int		capabilities;
};

/* VE frame list entries: the DPB (16) plus the frame being decoded. */
#define CEDRUS_H264_SLOTS	18

struct cedrus_h264_run {
	const struct v4l2_ctrl_h264_decode_params	*decode_params;
	const struct v4l2_ctrl_h264_pps			*pps;
	const struct v4l2_ctrl_h264_scaling_matrix	*scaling_matrix;
	const struct v4l2_ctrl_h264_slice_params	*slice_params;
	const struct v4l2_ctrl_h264_sps			*sps;
	const struct v4l2_ctrl_h264_pred_weights	*pred_weights;
};

struct cedrus_mpeg2_run {
	const struct v4l2_ctrl_mpeg2_sequence		*sequence;
	const struct v4l2_ctrl_mpeg2_picture		*picture;
	const struct v4l2_ctrl_mpeg2_quantisation	*quantisation;
};

struct cedrus_h265_run {
	const struct v4l2_ctrl_hevc_sps			*sps;
	const struct v4l2_ctrl_hevc_pps			*pps;
	const struct v4l2_ctrl_hevc_slice_params	*slice_params;
	const struct v4l2_ctrl_hevc_decode_params	*decode_params;
	const struct v4l2_ctrl_hevc_scaling_matrix	*scaling_matrix;
	const u32					*entry_points;
	u32						entry_points_count;
};

struct cedrus_vp8_run {
	const struct v4l2_ctrl_vp8_frame		*frame_params;
};

/* video packets per VOP: an arbitrary limit, 8 KiB of control */
#define CEDRUS_MPEG4_MAX_PACKETS	1024

struct cedrus_mpeg4_run {
	const struct v4l2_ctrl_mpeg4_vol		*vol;
	const struct v4l2_ctrl_mpeg4_vop		*vop;
	const struct v4l2_ctrl_mpeg4_quantisation	*quantisation;
	const struct v4l2_ctrl_mpeg4_video_packet	*packets;
	unsigned int					num_packets;
};

struct cedrus_run {
	struct vb2_v4l2_buffer	*src;
	struct vb2_v4l2_buffer	*dst;

	union {
		struct cedrus_h264_run	h264;
		struct cedrus_mpeg2_run	mpeg2;
		struct cedrus_h265_run	h265;
		struct cedrus_vp8_run	vp8;
		struct cedrus_mpeg4_run	mpeg4;
	};
};

struct cedrus_buffer {
	struct v4l2_m2m_buffer          m2m_buf;

	union {
		struct {
			unsigned int			position;
			enum cedrus_h264_pic_type	pic_type;
			void				*mv_col_buf;
			dma_addr_t			mv_col_buf_dma;
			ssize_t				mv_col_buf_size;
			/* with rotation: reference slot + 1, 0 = none */
			unsigned int			slot;
		} h264;
		struct {
			void		*mv_col_buf;
			dma_addr_t	mv_col_buf_dma;
			ssize_t		mv_col_buf_size;
		} h265;
	} codec;
};

struct cedrus_enc_format;

struct cedrus_ctx {
	struct v4l2_fh			fh;
	struct cedrus_dev		*dev;

	struct v4l2_pix_format		src_fmt;
	struct v4l2_pix_format		dst_fmt;
	/*
	 * Rotated output (V4L2_CID_ROTATE, H.264 only): CAPTURE buffers hold
	 * the rotated copy (dst_fmt); the VE decodes into, and later frames
	 * reference, an unrotated picture (ref_fmt) in a reference slot of the
	 * context's pool (codec.h264.slots). rotation is 0 when off or not
	 * supported.
	 */
	struct v4l2_pix_format		ref_fmt;
	unsigned int			rotation;
	unsigned int			rotation_req;
	/* V4L2_CID_ROTATE, and whether user space has set it */
	struct v4l2_ctrl		*rotate_ctrl;
	bool				rotation_user;
	struct cedrus_dec_ops		*current_codec;
	unsigned int			bit_depth;

	struct v4l2_ctrl_handler	hdl;
	struct v4l2_ctrl		**ctrls;

	/* the stateful nodes' buffer counts: OUTPUT, CAPTURE */
	u32				sequence[2];

	union {
		struct {
			void		*pic_info_buf;
			dma_addr_t	pic_info_buf_dma;
			ssize_t		pic_info_buf_size;
			void		*neighbor_info_buf;
			dma_addr_t	neighbor_info_buf_dma;
			void		*deblk_buf;
			dma_addr_t	deblk_buf_dma;
			ssize_t		deblk_buf_size;
			void		*intra_pred_buf;
			dma_addr_t	intra_pred_buf_dma;
			ssize_t		intra_pred_buf_size;
			/*
			 * Rotation: the unrotated pictures and their
			 * co-located motion vectors, one slot per frame
			 * in the DPB plus the one being decoded.
			 */
			struct {
				void		*buf;
				dma_addr_t	dma;
			} slots[CEDRUS_H264_SLOTS];
			size_t		slot_size;
			size_t		slot_mv_col_offset;
			unsigned int	slot_mv_col_size;
		} h264;
		struct {
			void		*neighbor_info_buf;
			dma_addr_t	neighbor_info_buf_addr;
			void		*entry_points_buf;
			dma_addr_t	entry_points_buf_addr;
		} h265;
		struct {
			void		*mbh_buf;
			dma_addr_t	mbh_buf_dma;
			size_t		mbh_buf_size;
			void		*dcac_buf;
			dma_addr_t	dcac_buf_dma;
			size_t		dcac_buf_size;
			void		*ncf_buf;
			dma_addr_t	ncf_buf_dma;
			const struct v4l2_ctrl_mpeg4_video_packet *packets;
			unsigned int	num_packets;
			unsigned int	packet;
			dma_addr_t	src_addr;
			unsigned int	size;
		} mpeg4;
		struct {
			unsigned int	last_frame_p_type;
			unsigned int	last_filter_type;
			unsigned int	last_sharpness_level;

			u8		*entropy_probs_buf;
			dma_addr_t	entropy_probs_buf_dma;
		} vp8;
		struct {
			unsigned int	subsampling;
			/*
			 * Rotation: the picture is decoded into rot_buf
			 * (32x32 tiled, ref_fmt), then the MPEG engine's
			 * rotate pass writes it turned into the CAPTURE
			 * buffer. rot_pass: 1 while decoding, 2 while
			 * rotating.
			 */
			unsigned int	rot_pass;
			void		*rot_cookie;
			dma_addr_t	rot_buf;
			size_t		rot_size;
			dma_addr_t	rot_dst_luma;
			dma_addr_t	rot_dst_chroma;
			u16		rot_width;
			u16		rot_height;
		} jpeg;
		struct {
			const struct cedrus_enc_format	*fmt;
			unsigned int	quality;
			unsigned int	size;
		} jpeg_enc;
		struct {
			unsigned int	angle;
		} rotate;
	} codec;
};

static inline struct cedrus_ctx *cedrus_file2ctx(struct file *file)
{
	return container_of(file_to_v4l2_fh(file), struct cedrus_ctx, fh);
}

struct cedrus_dec_ops {
	void (*irq_clear)(struct cedrus_ctx *ctx);
	void (*irq_disable)(struct cedrus_ctx *ctx);
	enum cedrus_irq_status (*irq_status)(struct cedrus_ctx *ctx);
	int (*setup)(struct cedrus_ctx *ctx, struct cedrus_run *run);
	int (*start)(struct cedrus_ctx *ctx);
	void (*stop)(struct cedrus_ctx *ctx);
	void (*buf_cleanup)(struct cedrus_ctx *ctx, struct vb2_buffer *vb);
	void (*trigger)(struct cedrus_ctx *ctx);
	/*
	 * Optional: called from the interrupt handler after a successful
	 * run, before the interrupt is disabled and cleared. Return true
	 * when it started another run of the same job.
	 */
	bool (*trigger_next)(struct cedrus_ctx *ctx);
	/*
	 * Optional: called from the interrupt handler after a successful
	 * pass, once the interrupt is disabled and cleared. Return true
	 * when it started another pass of the same job, which then raises
	 * its own interrupt.
	 */
	bool (*irq_next)(struct cedrus_ctx *ctx);
	unsigned int (*extra_cap_size)(struct cedrus_ctx *ctx,
				       struct v4l2_pix_format *pix_fmt);
	/* optional, after a job that ended well: from the interrupt handler */
	void (*finish)(struct cedrus_ctx *ctx);
};

struct cedrus_variant {
	unsigned int	capabilities;
	unsigned int	quirks;
	unsigned int	mod_rate;
};

/*
 * A video node of its own on the decoders' m2m device, so that its jobs
 * take turns with theirs on the engine. The m2m core registers one media
 * controller topology per m2m device, the decoders'; such a node brings
 * its own: source, processing and sink entities and an interface.
 */
struct cedrus_node {
	struct video_device		vfd;
	struct media_pad		source_pad;
	struct media_entity		proc;
	struct media_pad		proc_pads[2];
	struct media_entity		sink;
	struct media_pad		sink_pad;
	struct media_intf_devnode	*intf_devnode;
};

struct cedrus_dev {
	struct v4l2_device	v4l2_dev;
	struct video_device	vfd;
	struct cedrus_node	enc_node;
	struct cedrus_node	rotate_node;
	struct media_device	mdev;
	struct media_pad	pad[2];
	struct platform_device	*pdev;
	struct device		*dev;
	struct v4l2_m2m_dev	*m2m_dev;

	/* Device file mutex */
	struct mutex		dev_mutex;

	void __iomem		*base;

	struct clk		*mod_clk;
	struct clk		*ahb_clk;
	struct clk		*ram_clk;

	struct reset_control	*rstc;

	/* The codec of the last job, see cedrus_engine_enable() */
	const struct cedrus_dec_ops	*last_codec;

	unsigned int		capabilities;
	unsigned int		quirks;

	struct delayed_work	watchdog_work;
};

extern struct cedrus_dec_ops cedrus_dec_ops_mpeg2;
extern struct cedrus_dec_ops cedrus_dec_ops_mpeg4;
extern struct cedrus_dec_ops cedrus_dec_ops_h264;
extern struct cedrus_dec_ops cedrus_dec_ops_h265;
extern struct cedrus_dec_ops cedrus_dec_ops_vp8;
extern struct cedrus_dec_ops cedrus_dec_ops_jpeg;

int cedrus_node_register(struct cedrus_dev *dev, struct cedrus_node *node,
			 u32 function);
void cedrus_node_unregister(struct cedrus_node *node);

int cedrus_enc_register(struct cedrus_dev *dev);
void cedrus_enc_unregister(struct cedrus_dev *dev);
int cedrus_rotate_register(struct cedrus_dev *dev);
void cedrus_rotate_unregister(struct cedrus_dev *dev);

/* the queue operations of the nodes that take raw pictures */
extern const struct vb2_ops cedrus_raw_qops;
void cedrus_raw_job_start(struct cedrus_ctx *ctx, struct cedrus_run *run);

void cedrus_jpeg_scaled_size(struct cedrus_ctx *ctx,
			     struct v4l2_pix_format *pix_fmt);
void cedrus_jpeg_default_rotation(struct cedrus_ctx *ctx);

static inline void cedrus_write(struct cedrus_dev *dev, u32 reg, u32 val)
{
	writel(val, dev->base + reg);
}

static inline u32 cedrus_read(struct cedrus_dev *dev, u32 reg)
{
	return readl(dev->base + reg);
}

static inline u32 cedrus_wait_for(struct cedrus_dev *dev, u32 reg, u32 flag)
{
	u32 value;

	return readl_poll_timeout_atomic(dev->base + reg, value,
			(value & flag) == 0, 10, 1000);
}

static inline dma_addr_t cedrus_buf_addr(struct vb2_buffer *buf,
					 struct v4l2_pix_format *pix_fmt,
					 unsigned int plane)
{
	dma_addr_t addr = vb2_dma_contig_plane_dma_addr(buf, 0);

	return addr + (pix_fmt ? (dma_addr_t)pix_fmt->bytesperline *
	       pix_fmt->height * plane : 0);
}

/* Size of an NV12 picture in the format's layout. */
static inline unsigned int cedrus_nv12_size(const struct v4l2_pix_format *fmt)
{
	return fmt->bytesperline * fmt->height * 3 / 2;
}

/* Where the VE writes the decoded picture (rotation: see cedrus_h264.c). */
static inline dma_addr_t cedrus_dst_buf_addr(struct cedrus_ctx *ctx,
					     struct vb2_buffer *buf,
					     unsigned int plane)
{
	return buf ? cedrus_buf_addr(buf, &ctx->dst_fmt, plane) : 0;
}

/* The rotated copy: the picture user space gets. */
static inline dma_addr_t cedrus_rot_buf_addr(struct cedrus_ctx *ctx,
					     struct vb2_buffer *buf,
					     unsigned int plane)
{
	return cedrus_buf_addr(buf, &ctx->dst_fmt, plane);
}

/* SDRT rotation field: 1 = 90, 2 = 180, 3 = 270 degrees clockwise. */
static inline u32 cedrus_sdrt_angle(unsigned int rotation)
{
	return rotation / 90;
}

static inline void cedrus_write_ref_buf_addr(struct cedrus_ctx *ctx,
					     struct vb2_queue *q,
					     u64 timestamp,
					     u32 luma_reg,
					     u32 chroma_reg)
{
	struct cedrus_dev *dev = ctx->dev;
	struct vb2_buffer *buf = vb2_find_buffer(q, timestamp);

	cedrus_write(dev, luma_reg, cedrus_dst_buf_addr(ctx, buf, 0));
	cedrus_write(dev, chroma_reg, cedrus_dst_buf_addr(ctx, buf, 1));
}

static inline struct cedrus_buffer *
vb2_v4l2_to_cedrus_buffer(const struct vb2_v4l2_buffer *p)
{
	return container_of(p, struct cedrus_buffer, m2m_buf.vb);
}

static inline struct cedrus_buffer *
vb2_to_cedrus_buffer(const struct vb2_buffer *p)
{
	return vb2_v4l2_to_cedrus_buffer(to_vb2_v4l2_buffer(p));
}

static inline bool
cedrus_is_capable(struct cedrus_ctx *ctx, unsigned int capabilities)
{
	return (ctx->dev->capabilities & capabilities) == capabilities;
}

void *cedrus_find_control_data(struct cedrus_ctx *ctx, u32 id);
u32 cedrus_get_num_of_controls(struct cedrus_ctx *ctx, u32 id);

#endif
