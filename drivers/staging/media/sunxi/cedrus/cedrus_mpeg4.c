// SPDX-License-Identifier: GPL-2.0
/*
 * Cedrus VPU driver: MPEG-4 Part 2
 *
 * The MPEG engine decodes the macroblocks of a VOP once its header is in
 * VOPHDR. The register sequence follows libvdpau-sunxi's mpeg4.c, and the
 * video packet handling follows MMIO traces of Allwinner's decoder: the
 * engine decodes a given number of macroblocks from a given one, so a VOP
 * with resync markers is decoded one video packet per trigger, each with
 * its own start, quantiser and bitstream offset.
 *
 * Interlaced layers and the GMC warp (S VOPs) are programmed as Allwinner's
 * decoder does, from the same MMIO traces; the warp itself is computed
 * here from the trajectories, following ISO/IEC 14496-2.
 */

#include <linux/dma-mapping.h>
#include <linux/log2.h>
#include <linux/math64.h>

#include <media/videobuf2-dma-contig.h>

#include "cedrus.h"
#include "cedrus_hw.h"
#include "cedrus_regs.h"

/* sizes from libvdpau-sunxi */
#define CEDRUS_MPEG4_MBH_ROW_SIZE		SZ_2K
#define CEDRUS_MPEG4_MBH_BUF_SIZE(mb_height)	((mb_height) * CEDRUS_MPEG4_MBH_ROW_SIZE)
#define CEDRUS_MPEG4_MBH_INTRA			BIT(31)
#define CEDRUS_MPEG4_DCAC_BUF_SIZE(mbs)		((mbs) * 2)
/* 16 bytes per row: up to 128 macroblocks (2048 pixels) */
#define CEDRUS_MPEG4_NCF_BUF_SIZE		SZ_4K

static enum cedrus_irq_status cedrus_mpeg4_irq_status(struct cedrus_ctx *ctx)
{
	struct cedrus_dev *dev = ctx->dev;
	u32 reg;

	reg = cedrus_read(dev, VE_DEC_MPEG_STATUS);
	reg &= VE_DEC_MPEG_STATUS_CHECK_MASK;

	if (!reg)
		return CEDRUS_IRQ_NONE;

	if (reg & VE_DEC_MPEG_STATUS_CHECK_ERROR ||
	    !(reg & VE_DEC_MPEG_STATUS_SUCCESS))
		return CEDRUS_IRQ_ERROR;

	return CEDRUS_IRQ_OK;
}

static void cedrus_mpeg4_irq_clear(struct cedrus_ctx *ctx)
{
	struct cedrus_dev *dev = ctx->dev;

	cedrus_write(dev, VE_DEC_MPEG_STATUS, VE_DEC_MPEG_STATUS_CHECK_MASK);
}

static void cedrus_mpeg4_irq_disable(struct cedrus_ctx *ctx)
{
	struct cedrus_dev *dev = ctx->dev;
	u32 reg = cedrus_read(dev, VE_DEC_MPEG_CTRL);

	reg &= ~VE_DEC_MPEG_CTRL_IRQ_MASK;

	cedrus_write(dev, VE_DEC_MPEG_CTRL, reg);
}

/* Program and start the decoding of the next video packet. */
static void cedrus_mpeg4_trigger_packet(struct cedrus_ctx *ctx)
{
	const struct v4l2_ctrl_mpeg4_video_packet *packet, *next;
	struct cedrus_dev *dev = ctx->dev;
	unsigned int mb_width = DIV_ROUND_UP(ctx->src_fmt.width, 16);
	unsigned int mb_height = DIV_ROUND_UP(ctx->src_fmt.height, 16);
	unsigned int i = ctx->codec.mpeg4.packet;
	unsigned int end, bits;
	u32 reg;

	packet = &ctx->codec.mpeg4.packets[i];
	if (i + 1 < ctx->codec.mpeg4.num_packets) {
		next = &ctx->codec.mpeg4.packets[i + 1];
		end = next->macroblock_number;
	} else {
		end = mb_width * mb_height;
	}

	cedrus_write(dev, VE_DEC_MPEG_QP_INPUT, packet->quant_scale);
	cedrus_write(dev, VE_DEC_MPEG_MBADDR,
		     VE_DEC_MPEG_MBADDR_X(packet->macroblock_number % mb_width) |
		     VE_DEC_MPEG_MBADDR_Y(packet->macroblock_number / mb_width));

	/* as Allwinner's decoder does before each packet */
	cedrus_write(dev, VE_DEC_MPEG_ERROR, 0);
	cedrus_write(dev, VE_DEC_MPEG_CRTMBADDR, 0);
	cedrus_write(dev, VE_DEC_MPEG_STATUS, VE_DEC_MPEG_STATUS_CHECK_MASK);

	bits = ctx->codec.mpeg4.size * 8;
	cedrus_write(dev, VE_DEC_MPEG_VLD_OFFSET, packet->data_bit_offset);
	cedrus_write(dev, VE_DEC_MPEG_VLD_LEN, bits - packet->data_bit_offset);

	reg = VE_DEC_MPEG_VLD_ADDR_BASE(ctx->codec.mpeg4.src_addr);
	reg |= VE_DEC_MPEG_VLD_ADDR_VALID_PIC_DATA;
	reg |= VE_DEC_MPEG_VLD_ADDR_LAST_PIC_DATA;
	reg |= VE_DEC_MPEG_VLD_ADDR_FIRST_PIC_DATA;
	cedrus_write(dev, VE_DEC_MPEG_VLD_ADDR, reg);

	cedrus_write(dev, VE_DEC_MPEG_TRIGGER,
		     VE_DEC_MPEG_TRIGGER_MB_BOUNDARY |
		     VE_DEC_MPEG_TRIGGER_MPEG4 |
		     VE_DEC_MPEG_TRIGGER_MB_COUNT(end - packet->macroblock_number) |
		     VE_DEC_MPEG_TRIGGER_HW_MB);
}

/*
 * P-VOPs leave two things for the B-VOPs that use them as backward
 * reference: a 16-byte record per macroblock in the MBH buffer (bit 31 of
 * the first word for intra macroblocks, bit 30 and the motion vectors for
 * inter ones), read for direct mode, and a "not coded" bit per macroblock
 * in the NCF buffer, read for skipped ones. Both have rows 2 KiB and 16
 * bytes apart. I-VOPs write neither, so B-VOPs after an I-VOP would use
 * those of the P-VOP before it: write what an all-intra P-VOP would.
 */
static void cedrus_mpeg4_intra_colocated(struct cedrus_ctx *ctx,
					 unsigned int mb_width,
					 unsigned int mb_height)
{
	__le32 *mbh = ctx->codec.mpeg4.mbh_buf;
	unsigned int x, y;

	memset(mbh, 0, ctx->codec.mpeg4.mbh_buf_size);

	for (y = 0; y < mb_height; y++)
		for (x = 0; x < mb_width; x++)
			mbh[(y * CEDRUS_MPEG4_MBH_ROW_SIZE + x * 16) / 4] =
				cpu_to_le32(CEDRUS_MPEG4_MBH_INTRA);

	memset(ctx->codec.mpeg4.ncf_buf, 0, CEDRUS_MPEG4_NCF_BUF_SIZE);
}

static int cedrus_mpeg4_check_packets(struct cedrus_ctx *ctx,
				      const struct v4l2_ctrl_mpeg4_video_packet *packets,
				      unsigned int num_packets, unsigned int size)
{
	unsigned int mbs = DIV_ROUND_UP(ctx->src_fmt.width, 16) *
			   DIV_ROUND_UP(ctx->src_fmt.height, 16);
	unsigned int i;

	if (!num_packets || packets[0].macroblock_number)
		return -EINVAL;

	for (i = 0; i < num_packets; i++) {
		if (packets[i].data_bit_offset >= size * 8 ||
		    packets[i].macroblock_number >= mbs)
			return -EINVAL;
		if (i && (packets[i].macroblock_number <=
			  packets[i - 1].macroblock_number ||
			  packets[i].data_bit_offset <=
			  packets[i - 1].data_bit_offset))
			return -EINVAL;
	}

	return 0;
}

/* round half away from zero, the "//" of ISO/IEC 14496-2 */
static s64 cedrus_mpeg4_div_round(s64 a, u32 b)
{
	if (a < 0)
		return -(s64)div_u64(-a + b / 2, b);

	return div_u64(a + b / 2, b);
}

static bool cedrus_mpeg4_fits(s64 v, unsigned int bits)
{
	return v >= -(1LL << (bits - 1)) && v < (1LL << (bits - 1));
}

/*
 * The GMC warp of ISO/IEC 14496-2 section 7.8.4 for a rectangular VOP:
 * the warping points moved by their trajectories, the virtual points at
 * power-of-two distances, and from those the derivatives of the sprite
 * position along a row (I) and a column (J), in 1/16 pixel shifted left
 * by the given shift. Returns the number of points up to the last one
 * that moved, which the engine also wants, or a negative error.
 */
static int cedrus_mpeg4_gmc(struct cedrus_ctx *ctx,
			    const struct v4l2_ctrl_mpeg4_vol *vol,
			    const struct v4l2_ctrl_mpeg4_vop *vop)
{
	struct cedrus_dev *dev = ctx->dev;
	s64 w = vol->video_object_layer_width, h = vol->video_object_layer_height;
	unsigned int points = vol->no_of_sprite_warping_points;
	unsigned int alpha = order_base_2(w), beta = order_base_2(h);
	s64 w2 = 1LL << alpha, h2 = 1LL << beta;
	s64 s = 2 << vol->sprite_warping_accuracy;
	s64 rho = 3 - vol->sprite_warping_accuracy, r = 1LL << rho;
	s64 du[3] = {}, dv[3] = {};
	s64 i0, j0, i1, j1, i2, j2, vi1, vj1, vi2, vj2;
	s64 dxdi, dydi, dxdj, dydj, cx, cy, ci0, cj0, m;
	unsigned int i, used = 0, shift, k;
	bool halved = false;
	u32 reg;

	for (i = 0; i < min(points, 3U); i++) {
		du[i] = vop->sprite_trajectory_du[i];
		dv[i] = vop->sprite_trajectory_dv[i];
		if (du[i] || dv[i])
			used = i + 1;
	}

	/* the warping points (i'n, j'n) */
	i0 = s / 2 * du[0];
	j0 = s / 2 * dv[0];
	i1 = s / 2 * (2 * w + du[0] + du[1]);
	j1 = s / 2 * (dv[0] + dv[1]);
	i2 = s / 2 * (du[0] + du[2]);
	j2 = s / 2 * (2 * h + dv[0] + dv[2]);

	/* the virtual points (i''n, j''n) at (W', 0) and (0, H') */
	vi1 = 16 * w2 + cedrus_mpeg4_div_round((w - w2) * r * i0 +
					       w2 * (r * i1 - 16 * w), w);
	vj1 = cedrus_mpeg4_div_round((w - w2) * r * j0 + w2 * r * j1, w);
	vi2 = cedrus_mpeg4_div_round((h - h2) * r * i0 + h2 * r * i2, h);
	vj2 = 16 * h2 + cedrus_mpeg4_div_round((h - h2) * r * j0 +
					       h2 * (r * j2 - 16 * h), h);

	ci0 = (i0 >> 1) | (i0 & 1);
	cj0 = (j0 >> 1) | (j0 & 1);

	if (!points) {
		i0 = 0;
		j0 = 0;
		ci0 = 0;
		cj0 = 0;
	}

	switch (points) {
	case 0:
	case 1:
		/* a translation */
		dxdi = s;
		dydi = 0;
		dxdj = 0;
		dydj = s;
		shift = 0;
		cx = ci0;
		cy = cj0;
		break;
	case 2:
		dxdi = vi1 - r * i0;
		dydi = vj1 - r * j0;
		dxdj = -dydi;
		dydj = dxdi;
		shift = alpha + rho;
		m = w2;
		break;
	default:
		k = min(alpha, beta);
		dxdi = (vi1 - r * i0) * (h2 >> k);
		dydi = (vj1 - r * j0) * (h2 >> k);
		dxdj = (vi2 - r * i0) * (w2 >> k);
		dydj = (vj2 - r * j0) * (w2 >> k);
		shift = alpha + beta + rho - k;
		m = w2 * (h2 >> k);
		break;
	}

	/* the chroma offsets at chroma pixel (-1/2, -1/2) */
	if (points >= 2) {
		cx = 2 * m * (r * i0 - 8) + (1LL << (shift + 1));
		cy = 2 * m * (r * j0 - 8) + (1LL << (shift + 1));
	}

	/* as Allwinner's decoder: drop the common powers of two... */
	k = shift;
	if (dxdi)
		k = min(k, __ffs64(dxdi));
	if (dydi)
		k = min(k, __ffs64(dydi));
	if (dxdj)
		k = min(k, __ffs64(dxdj));
	if (dydj)
		k = min(k, __ffs64(dydj));
	dxdi >>= k;
	dydi >>= k;
	dxdj >>= k;
	dydj >>= k;
	cx >>= k;
	cy >>= k;
	shift -= k;

	/* ...and halve the derivatives when they still need 17 bits */
	if (!cedrus_mpeg4_fits(dxdi, 16) || !cedrus_mpeg4_fits(dydi, 16) ||
	    !cedrus_mpeg4_fits(dxdj, 16) || !cedrus_mpeg4_fits(dydj, 16)) {
		dxdi >>= 1;
		dydi >>= 1;
		dxdj >>= 1;
		dydj >>= 1;
		halved = true;
	}

	if (!cedrus_mpeg4_fits(dxdi, 16) || !cedrus_mpeg4_fits(dydi, 16) ||
	    !cedrus_mpeg4_fits(dxdj, 16) || !cedrus_mpeg4_fits(dydj, 16) ||
	    !cedrus_mpeg4_fits(r * i0, 15) || !cedrus_mpeg4_fits(r * j0, 15) ||
	    !cedrus_mpeg4_fits(cx, 32) || !cedrus_mpeg4_fits(cy, 32))
		return -EOPNOTSUPP;

	cedrus_write(dev, VE_DEC_MPEG_SPRITE_CHROMA_OFFSET_X, (u32)cx);
	cedrus_write(dev, VE_DEC_MPEG_SPRITE_CHROMA_OFFSET_Y, (u32)cy);
	cedrus_write(dev, VE_DEC_MPEG_SPRITE_REF, VE_DEC_MPEG_SPRITE_XY(i0, j0));
	cedrus_write(dev, VE_DEC_MPEG_SPRITE_REF_15,
		     VE_DEC_MPEG_SPRITE_XY_15(r * i0, r * j0));
	cedrus_write(dev, VE_DEC_MPEG_SPRITE_CHROMA_REF_15,
		     VE_DEC_MPEG_SPRITE_XY_15(r * ci0, r * cj0));

	reg = VE_DEC_MPEG_SPRITE_XY(dxdi, dydi);
	cedrus_write(dev, VE_DEC_MPEG_SPRITE_DELTA_I, reg);
	cedrus_write(dev, VE_DEC_MPEG_SPRITE_CHROMA_DELTA_I, reg);
	reg = VE_DEC_MPEG_SPRITE_XY(dxdj, dydj);
	cedrus_write(dev, VE_DEC_MPEG_SPRITE_DELTA_J, reg);
	cedrus_write(dev, VE_DEC_MPEG_SPRITE_CHROMA_DELTA_J, reg);

	reg = VE_DEC_MPEG_SPRITE_SHIFT_LUMA(shift);
	if (points >= 2)
		reg |= VE_DEC_MPEG_SPRITE_SHIFT_CHROMA(shift + 2);
	else
		reg |= VE_DEC_MPEG_SPRITE_SHIFT_CHROMA(shift);
	if (halved)
		reg |= VE_DEC_MPEG_SPRITE_SHIFT_HALVED;
	cedrus_write(dev, VE_DEC_MPEG_SPRITE_SHIFT, reg);

	return used;
}

static int cedrus_mpeg4_setup(struct cedrus_ctx *ctx, struct cedrus_run *run)
{
	const struct v4l2_ctrl_mpeg4_vol *vol = run->mpeg4.vol;
	const struct v4l2_ctrl_mpeg4_vop *vop = run->mpeg4.vop;
	const struct v4l2_ctrl_mpeg4_quantisation *quantisation;
	struct cedrus_dev *dev = ctx->dev;
	unsigned int mb_width = DIV_ROUND_UP(ctx->src_fmt.width, 16);
	unsigned int mb_height = DIV_ROUND_UP(ctx->src_fmt.height, 16);
	unsigned int size = vb2_get_plane_payload(&run->src->vb2_buf, 0);
	dma_addr_t src_buf_addr, dst_luma_addr, dst_chroma_addr;
	struct vb2_queue *vq;
	bool gmc = vol->sprite_enable == V4L2_MPEG4_SPRITE_ENABLE_GMC;
	unsigned int i;
	int used = 0;
	u32 reg;
	int ret;

	/*
	 * Data partitioning: Allwinner's decoder refuses it, and the engine
	 * decodes it as if it were not partitioned. Static sprites and the
	 * 4-point (perspective) warp are not known.
	 */
	if (vol->flags & V4L2_MPEG4_VOL_FLAG_DATA_PARTITIONED ||
	    vol->sprite_enable == V4L2_MPEG4_SPRITE_ENABLE_STATIC ||
	    (gmc && vol->no_of_sprite_warping_points > 3) ||
	    (vop->vop_coding_type == V4L2_MPEG4_VOP_CODING_TYPE_S && !gmc))
		return -EOPNOTSUPP;

	/* H.263 has I and P pictures only */
	if (vol->flags & V4L2_MPEG4_VOL_FLAG_SHORT_VIDEO_HEADER &&
	    vop->vop_coding_type > V4L2_MPEG4_VOP_CODING_TYPE_P)
		return -EINVAL;

	ret = cedrus_mpeg4_check_packets(ctx, run->mpeg4.packets,
					 run->mpeg4.num_packets, size);
	if (ret)
		return ret;

	cedrus_engine_enable(ctx);

	if (vol->flags & V4L2_MPEG4_VOL_FLAG_QUANT_TYPE) {
		quantisation = run->mpeg4.quantisation;

		for (i = 0; i < 64; i++) {
			reg = VE_DEC_MPEG_IQMINPUT_WEIGHT(i, quantisation->intra_quant_mat[i]);
			reg |= VE_DEC_MPEG_IQMINPUT_FLAG_INTRA;
			cedrus_write(dev, VE_DEC_MPEG_IQMINPUT, reg);
		}

		for (i = 0; i < 64; i++) {
			reg = VE_DEC_MPEG_IQMINPUT_WEIGHT(i, quantisation->nonintra_quant_mat[i]);
			reg |= VE_DEC_MPEG_IQMINPUT_FLAG_NON_INTRA;
			cedrus_write(dev, VE_DEC_MPEG_IQMINPUT, reg);
		}
	}

	if (vop->vop_coding_type == V4L2_MPEG4_VOP_CODING_TYPE_I)
		cedrus_mpeg4_intra_colocated(ctx, mb_width, mb_height);

	if (vop->vop_coding_type == V4L2_MPEG4_VOP_CODING_TYPE_S) {
		used = cedrus_mpeg4_gmc(ctx, vol, vop);
		if (used < 0)
			return used;
	}

	/* Macroblock header, DC/AC prediction and "NCF" work buffers. */
	cedrus_write(dev, VE_DEC_MPEG_MBH_ADDR, ctx->codec.mpeg4.mbh_buf_dma);
	cedrus_write(dev, VE_DEC_MPEG_DCAC_ADDR, ctx->codec.mpeg4.dcac_buf_dma);
	cedrus_write(dev, VE_DEC_MPEG_NCF_ADDR, ctx->codec.mpeg4.ncf_buf_dma);

	/* Destination; the rotation and scaling output is off. */
	dst_luma_addr = cedrus_dst_buf_addr(ctx, &run->dst->vb2_buf, 0);
	dst_chroma_addr = cedrus_dst_buf_addr(ctx, &run->dst->vb2_buf, 1);
	cedrus_write(dev, VE_DEC_MPEG_REC_LUMA, dst_luma_addr);
	cedrus_write(dev, VE_DEC_MPEG_REC_CHROMA, dst_chroma_addr);
	cedrus_write(dev, VE_DEC_MPEG_ROT_LUMA, dst_luma_addr);
	cedrus_write(dev, VE_DEC_MPEG_ROT_CHROMA, dst_chroma_addr);
	cedrus_write(dev, VE_DEC_MPEG_SD_ROT_DBLK_CTL,
		     VE_DEC_MPEG_SD_ROT_DBLK_CTL_DEFAULT);

	reg = VE_DEC_MPEG_VOPHDR_CODING_TYPE(vop->vop_coding_type);
	if (vop->vop_coding_type == V4L2_MPEG4_VOP_CODING_TYPE_B)
		reg |= VE_DEC_MPEG_VOPHDR_B_VOP;
	/* direct mode: the co-located macroblocks may be GMC ones */
	if (vop->vop_coding_type == V4L2_MPEG4_VOP_CODING_TYPE_B &&
	    vop->backward_ref_coding_type == V4L2_MPEG4_VOP_CODING_TYPE_S)
		reg |= VE_DEC_MPEG_VOPHDR_BWD_REF_GMC;
	if (vol->flags & V4L2_MPEG4_VOL_FLAG_INTERLACED)
		reg |= VE_DEC_MPEG_VOPHDR_INTERLACED;
	if (gmc)
		reg |= VE_DEC_MPEG_VOPHDR_SPRITE_WARPING_ACCURACY(vol->sprite_warping_accuracy);
	reg |= VE_DEC_MPEG_VOPHDR_SPRITE_POINTS_USED(used);
	if (vol->flags & V4L2_MPEG4_VOL_FLAG_QUANT_TYPE)
		reg |= VE_DEC_MPEG_VOPHDR_QUANT_TYPE;
	if (vol->flags & V4L2_MPEG4_VOL_FLAG_QUARTER_SAMPLE)
		reg |= VE_DEC_MPEG_VOPHDR_QUARTER_SAMPLE;
	if (vol->flags & V4L2_MPEG4_VOL_FLAG_RESYNC_MARKER_DISABLE)
		reg |= VE_DEC_MPEG_VOPHDR_RESYNC_MARKER_DISABLE;
	if (vop->flags & V4L2_MPEG4_VOP_FLAG_ROUNDING_TYPE)
		reg |= VE_DEC_MPEG_VOPHDR_ROUNDING_TYPE;
	reg |= VE_DEC_MPEG_VOPHDR_INTRA_DC_VLC_THR(vop->intra_dc_vlc_thr);
	if (vop->flags & V4L2_MPEG4_VOP_FLAG_TOP_FIELD_FIRST)
		reg |= VE_DEC_MPEG_VOPHDR_TOP_FIELD_FIRST;
	if (vop->flags & V4L2_MPEG4_VOP_FLAG_ALTERNATE_VERTICAL_SCAN)
		reg |= VE_DEC_MPEG_VOPHDR_ALTERNATE_VERTICAL_SCAN;
	if (vop->vop_coding_type != V4L2_MPEG4_VOP_CODING_TYPE_I)
		reg |= VE_DEC_MPEG_VOPHDR_FCODE_FORWARD(vop->vop_fcode_forward);
	if (vop->vop_coding_type == V4L2_MPEG4_VOP_CODING_TYPE_B)
		reg |= VE_DEC_MPEG_VOPHDR_FCODE_BACKWARD(vop->vop_fcode_backward);
	if (vol->flags & V4L2_MPEG4_VOL_FLAG_SHORT_VIDEO_HEADER)
		reg |= VE_DEC_MPEG_VOPHDR_SHORT_VIDEO_HEADER |
		       VE_DEC_MPEG_VOPHDR_H263_MV_PRED;
	if (vol->flags & V4L2_MPEG4_VOL_FLAG_SORENSON_ESCAPE)
		reg |= VE_DEC_MPEG_VOPHDR_SORENSON_ESCAPE;
	cedrus_write(dev, VE_DEC_MPEG_VOPHDR, reg);

	/* The width in macroblocks, also rounded up to even. */
	reg = VE_DEC_MPEG_PICCODEDSIZE_WIDTH(ctx->src_fmt.width) |
	      VE_DEC_MPEG_PICCODEDSIZE_HEIGHT(ctx->src_fmt.height) |
	      VE_DEC_MPEG_PICCODEDSIZE_EVEN_WIDTH(round_up(mb_width, 2));
	cedrus_write(dev, VE_DEC_MPEG_PICCODEDSIZE, reg);

	reg = VE_DEC_MPEG_PICBOUNDSIZE_WIDTH(mb_width * 16) |
	      VE_DEC_MPEG_PICBOUNDSIZE_HEIGHT(mb_height * 16);
	cedrus_write(dev, VE_DEC_MPEG_PICBOUNDSIZE, reg);

	/*
	 * Bit 30 makes the engine keep the DC/AC prediction of the row above
	 * in the DCAC buffer. Allwinner's decoder sets it on the F1C100s,
	 * whose engine has no internal store for it: without it every
	 * macroblock row after the first lost its intra DC there.
	 *
	 * Bit 19, which Allwinner's decoder and libvdpau-sunxi always set,
	 * rounds the chroma vectors of field-predicted macroblocks as DivX
	 * does: progressive VOPs decode the same with or without it.
	 */
	reg = VE_DEC_MPEG_CTRL_MC_CACHE_EN | VE_DEC_MPEG_CTRL_DCAC_ROW_BUF |
	      VE_DEC_MPEG_CTRL_QP_AC_DC_OUT_EN |
	      VE_DEC_MPEG_CTRL_ROTATE_SCALE_OUT_EN |
	      VE_DEC_MPEG_CTRL_MC_NO_WRITEBACK |
	      VE_DEC_MPEG_CTRL_ERROR_IRQ_EN | VE_DEC_MPEG_CTRL_FINISH_IRQ_EN;
	if (vop->vop_coding_type == V4L2_MPEG4_VOP_CODING_TYPE_P)
		reg |= VE_DEC_MPEG_CTRL_MPEG4_P_VOP;
	if (vol->flags & V4L2_MPEG4_VOL_FLAG_DIVX_FIELD_CHROMA)
		reg |= VE_DEC_MPEG_CTRL_DIVX_FIELD_CHROMA;
	cedrus_write(dev, VE_DEC_MPEG_CTRL, reg);

	vq = v4l2_m2m_get_vq(ctx->fh.m2m_ctx, V4L2_BUF_TYPE_VIDEO_CAPTURE);

	if (vop->vop_coding_type != V4L2_MPEG4_VOP_CODING_TYPE_I)
		cedrus_write_ref_buf_addr(ctx, vq, vop->forward_ref_ts,
					  VE_DEC_MPEG_FWD_REF_LUMA_ADDR,
					  VE_DEC_MPEG_FWD_REF_CHROMA_ADDR);

	if (vop->vop_coding_type == V4L2_MPEG4_VOP_CODING_TYPE_B) {
		cedrus_write_ref_buf_addr(ctx, vq, vop->backward_ref_ts,
					  VE_DEC_MPEG_BWD_REF_LUMA_ADDR,
					  VE_DEC_MPEG_BWD_REF_CHROMA_ADDR);
		cedrus_write(dev, VE_DEC_MPEG_TRBTRD_FRAME,
			     VE_DEC_MPEG_TRBTRD_TRB(vop->trb[0]) |
			     VE_DEC_MPEG_TRBTRD_TRD(vop->trd[0]));
		cedrus_write(dev, VE_DEC_MPEG_TRBTRD_FIELD,
			     VE_DEC_MPEG_TRBTRD_FIELD_TRB(vop->trb[1]) |
			     VE_DEC_MPEG_TRBTRD_FIELD_TRD(vop->trd[1]));
	}

	src_buf_addr = vb2_dma_contig_plane_dma_addr(&run->src->vb2_buf, 0);
	cedrus_write(dev, VE_DEC_MPEG_VLD_END_ADDR, src_buf_addr + size);

	ctx->codec.mpeg4.packets = run->mpeg4.packets;
	ctx->codec.mpeg4.num_packets = run->mpeg4.num_packets;
	ctx->codec.mpeg4.packet = 0;
	ctx->codec.mpeg4.src_addr = src_buf_addr;
	ctx->codec.mpeg4.size = size;

	return 0;
}

static void cedrus_mpeg4_trigger(struct cedrus_ctx *ctx)
{
	cedrus_mpeg4_trigger_packet(ctx);
}

static bool cedrus_mpeg4_trigger_next(struct cedrus_ctx *ctx)
{
	if (ctx->codec.mpeg4.packet + 1 >= ctx->codec.mpeg4.num_packets)
		return false;

	ctx->codec.mpeg4.packet++;
	cedrus_mpeg4_trigger_packet(ctx);

	return true;
}

static int cedrus_mpeg4_start(struct cedrus_ctx *ctx)
{
	struct cedrus_dev *dev = ctx->dev;
	unsigned int mb_width = DIV_ROUND_UP(ctx->src_fmt.width, 16);
	unsigned int mb_height = DIV_ROUND_UP(ctx->src_fmt.height, 16);

	ctx->codec.mpeg4.mbh_buf_size = CEDRUS_MPEG4_MBH_BUF_SIZE(mb_height);
	/* MBH and NCF are mapped: written for I-VOPs */
	ctx->codec.mpeg4.mbh_buf =
		dma_alloc_coherent(dev->dev, ctx->codec.mpeg4.mbh_buf_size,
				   &ctx->codec.mpeg4.mbh_buf_dma, GFP_KERNEL);
	if (!ctx->codec.mpeg4.mbh_buf)
		return -ENOMEM;

	ctx->codec.mpeg4.dcac_buf_size =
		CEDRUS_MPEG4_DCAC_BUF_SIZE(mb_width * mb_height);
	ctx->codec.mpeg4.dcac_buf =
		dma_alloc_attrs(dev->dev, ctx->codec.mpeg4.dcac_buf_size,
				&ctx->codec.mpeg4.dcac_buf_dma, GFP_KERNEL,
				DMA_ATTR_NO_KERNEL_MAPPING);
	if (!ctx->codec.mpeg4.dcac_buf)
		goto err_free_mbh;

	ctx->codec.mpeg4.ncf_buf =
		dma_alloc_coherent(dev->dev, CEDRUS_MPEG4_NCF_BUF_SIZE,
				   &ctx->codec.mpeg4.ncf_buf_dma, GFP_KERNEL);
	if (!ctx->codec.mpeg4.ncf_buf)
		goto err_free_dcac;

	return 0;

err_free_dcac:
	dma_free_attrs(dev->dev, ctx->codec.mpeg4.dcac_buf_size,
		       ctx->codec.mpeg4.dcac_buf, ctx->codec.mpeg4.dcac_buf_dma,
		       DMA_ATTR_NO_KERNEL_MAPPING);
err_free_mbh:
	dma_free_coherent(dev->dev, ctx->codec.mpeg4.mbh_buf_size,
			  ctx->codec.mpeg4.mbh_buf, ctx->codec.mpeg4.mbh_buf_dma);

	return -ENOMEM;
}

static void cedrus_mpeg4_stop(struct cedrus_ctx *ctx)
{
	struct cedrus_dev *dev = ctx->dev;

	dma_free_coherent(dev->dev, CEDRUS_MPEG4_NCF_BUF_SIZE,
			  ctx->codec.mpeg4.ncf_buf, ctx->codec.mpeg4.ncf_buf_dma);
	dma_free_attrs(dev->dev, ctx->codec.mpeg4.dcac_buf_size,
		       ctx->codec.mpeg4.dcac_buf, ctx->codec.mpeg4.dcac_buf_dma,
		       DMA_ATTR_NO_KERNEL_MAPPING);
	dma_free_coherent(dev->dev, ctx->codec.mpeg4.mbh_buf_size,
			  ctx->codec.mpeg4.mbh_buf, ctx->codec.mpeg4.mbh_buf_dma);
}

struct cedrus_dec_ops cedrus_dec_ops_mpeg4 = {
	.irq_clear	= cedrus_mpeg4_irq_clear,
	.irq_disable	= cedrus_mpeg4_irq_disable,
	.irq_status	= cedrus_mpeg4_irq_status,
	.setup		= cedrus_mpeg4_setup,
	.start		= cedrus_mpeg4_start,
	.stop		= cedrus_mpeg4_stop,
	.trigger	= cedrus_mpeg4_trigger,
	.trigger_next	= cedrus_mpeg4_trigger_next,
};
