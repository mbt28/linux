// SPDX-License-Identifier: GPL-2.0
/*
 * Cedrus VPU driver
 *
 * Copyright (C) 2022 Emmanuel Gil Peyrot <linkmauve@linkmauve.fr>
 */

#include <linux/unaligned.h>

#include <media/videobuf2-dma-contig.h>
#include <media/v4l2-jpeg.h>

#include "cedrus.h"
#include "cedrus_hw.h"
#include "cedrus_regs.h"

static enum cedrus_irq_status cedrus_jpeg_irq_status(struct cedrus_ctx *ctx)
{
	struct cedrus_dev *dev = ctx->dev;
	u32 reg;

	reg = cedrus_read(dev, VE_DEC_MPEG_STATUS);
	reg &= VE_DEC_MPEG_STATUS_CHECK_MASK;

	if (!reg)
		return CEDRUS_IRQ_NONE;

	if (reg & VE_DEC_MPEG_STATUS_CHECK_ERROR)
		return CEDRUS_IRQ_ERROR;

	return CEDRUS_IRQ_OK;
}

static void cedrus_jpeg_irq_clear(struct cedrus_ctx *ctx)
{
	struct cedrus_dev *dev = ctx->dev;

	cedrus_write(dev, VE_DEC_MPEG_STATUS, VE_DEC_MPEG_STATUS_CHECK_MASK);
}

static void cedrus_jpeg_irq_disable(struct cedrus_ctx *ctx)
{
	struct cedrus_dev *dev = ctx->dev;
	u32 reg = cedrus_read(dev, VE_DEC_MPEG_CTRL);

	reg &= ~VE_DEC_MPEG_CTRL_IRQ_MASK;

	cedrus_write(dev, VE_DEC_MPEG_CTRL, reg);
}

/* The Huffman SRAM has room for 256 code values per table. */
#define CEDRUS_JPEG_HUFFMAN_MAX_VALUES	256

static int cedrus_write_table_header(struct cedrus_dev *dev,
				     struct v4l2_jpeg_reference *table)
{
	u16 start_codes[16], code;
	u8 offsets[16], *ptr;
	unsigned int count;
	int i;

	ptr = table->start;
	if (!ptr || table->length < 16 ||
	    table->length - 16 > CEDRUS_JPEG_HUFFMAN_MAX_VALUES)
		return -EINVAL;

	count = 0;
	code = 0;
	for (i = 0; i < 16; i++) {
		offsets[i] = count;
		start_codes[i] = code;
		count += ptr[i];
		code += ptr[i];
		code *= 2;
	}

	for (i = 15; i >= 0 && !ptr[i]; i--)
		start_codes[i] = 0xffff;

	for (i = 0; i < 8; i++)
		cedrus_write(dev, VE_DEC_MPEG_SRAM_RW_DATA,
			     start_codes[2 * i] | start_codes[2 * i + 1] << 16);

	for (i = 0; i < 4; i++)
		cedrus_write(dev, VE_DEC_MPEG_SRAM_RW_DATA,
			     get_unaligned_le32(&offsets[4 * i]));

	for (i = 0; i < 4; i++)
		cedrus_write(dev, VE_DEC_MPEG_SRAM_RW_DATA, 0);

	return 0;
}

static int cedrus_jpeg_write_dh_tables(struct cedrus_dev *dev,
				       struct v4l2_jpeg_header *hdr)
{
	struct v4l2_jpeg_reference *tables[4], *table;
	struct v4l2_jpeg_scan_component_spec *comp;
	unsigned int i, j;
	size_t length;
	u32 val;
	int ret;

	cedrus_write(dev, VE_DEC_MPEG_SRAM_RW_OFFSET, 0);

	j = 0;
	for (i = 0; i < 2; i++) {
		comp = &hdr->scan->component[i];

		tables[j++] = &hdr->huffman_tables[comp->dc_entropy_coding_table_selector];
		tables[j++] = &hdr->huffman_tables[comp->ac_entropy_coding_table_selector + 2];
	}

	for (i = 0; i < 4; i++) {
		ret = cedrus_write_table_header(dev, tables[i]);
		if (ret)
			return ret;
	}

	for (i = 0; i < 192; i++)
		cedrus_write(dev, VE_DEC_MPEG_SRAM_RW_DATA, 0);

	for (i = 0; i < 4; i++) {
		table = tables[i];
		length = table->length - 16;

		for (j = 0; j < length / 4; j++)
			cedrus_write(dev, VE_DEC_MPEG_SRAM_RW_DATA,
				     get_unaligned_le32(&table->start[16 + 4 * j]));

		if (length & 3) {
			val = 0;
			for (j = 0; j < (length & 3); j++)
				val = (val << 8) | table->start[15 + length - j];
			cedrus_write(dev, VE_DEC_MPEG_SRAM_RW_DATA, val);
		}

		for (j = 0; j < 64 - DIV_ROUND_UP(length, 4); j++)
			cedrus_write(dev, VE_DEC_MPEG_SRAM_RW_DATA, 0);
	}

	return 0;
}

static int cedrus_write_quantization_matrix(struct cedrus_dev *dev, u32 flags,
					    struct v4l2_jpeg_reference *table)
{
	const u8 *matrix;
	u32 reg, val;
	int i;

	matrix = table->start;
	if (!matrix)
		return -EINVAL;

	for (i = 0; i < 64; i++) {
		/* determine if values are 8 or 16 bits */
		val = *matrix++;
		if (table->length > 64)
			val = (val << 8) | *matrix++;

		reg = VE_DEC_MPEG_IQMINPUT_WEIGHT(i, val);
		reg |= flags;

		cedrus_write(dev, VE_DEC_MPEG_IQMINPUT, reg);
	}

	return 0;
}

/*
 * The engines with tiled output only scale JPEG pictures down by 1/2, 1/4
 * or 1/8 on the way out: a CAPTURE format that much smaller than the
 * OUTPUT one asks for it (see cedrus_jpeg_scaled_size()).
 */
static unsigned int cedrus_jpeg_scale(struct cedrus_ctx *ctx)
{
	unsigned int n;

	for (n = 0; n < 3; n++)
		if (DIV_ROUND_UP(ctx->src_fmt.width, 1 << n) <= ctx->dst_fmt.width &&
		    DIV_ROUND_UP(ctx->src_fmt.height, 1 << n) <= ctx->dst_fmt.height)
			break;

	return n;
}

void cedrus_jpeg_scaled_size(struct cedrus_ctx *ctx,
			     struct v4l2_pix_format *pix_fmt)
{
	unsigned int width = ctx->src_fmt.width;
	unsigned int height = ctx->src_fmt.height;
	unsigned int n = 0;

	/* The smallest scale that still holds the size asked for. */
	if (!cedrus_is_capable(ctx, CEDRUS_CAPABILITY_UNTILED) &&
	    pix_fmt->width && pix_fmt->height)
		while (n < 3 &&
		       DIV_ROUND_UP(width, 2 << n) >= pix_fmt->width &&
		       DIV_ROUND_UP(height, 2 << n) >= pix_fmt->height)
			n++;

	pix_fmt->width = DIV_ROUND_UP(width, 1 << n);
	pix_fmt->height = DIV_ROUND_UP(height, 1 << n);
}

static int cedrus_jpeg_setup(struct cedrus_ctx *ctx, struct cedrus_run *run)
{
	struct cedrus_dev *dev = ctx->dev;
	dma_addr_t src_buf_addr, dst_luma_addr, dst_chroma_addr;
	struct v4l2_jpeg_scan_header scan_header;
	struct v4l2_jpeg_reference quantization_tables[4] = { };
	struct v4l2_jpeg_reference huffman_tables[4] = { };
	struct v4l2_jpeg_header header = {
		.scan = &scan_header,
		.quantization_tables = quantization_tables,
		.huffman_tables = huffman_tables,
	};
	struct vb2_buffer *src_buf = &run->src->vb2_buf;
	struct v4l2_jpeg_frame_component_spec *components;
	u32 reg, subsampling;
	unsigned int scale;
	unsigned long size;
	int ret, index;
	u8 hmax, vmax;
	u16 width, height;

	size = vb2_get_plane_payload(src_buf, 0);
	ret = v4l2_jpeg_parse_header(vb2_plane_vaddr(src_buf, 0), size, &header);
	if (ret < 0) {
		v4l2_err(&dev->v4l2_dev,
			 "failed to parse JPEG header: %d\n", ret);
		return -EINVAL;
	}

	/*
	 * Motion JPEG frames often leave out the Huffman tables (AVI MJPEG,
	 * many webcams) and mean the example tables of ITU-T T.81 Annex K.3.
	 * The tables are indexed class << 1 | id: DC luma, DC chroma,
	 * AC luma, AC chroma.
	 */
	for (index = 0; index < ARRAY_SIZE(huffman_tables); index++) {
		static const struct {
			const u8 *table;
			u32 length;
		} standard[] = {
			{ v4l2_jpeg_ref_table_luma_dc_ht, V4L2_JPEG_REF_HT_DC_LEN },
			{ v4l2_jpeg_ref_table_chroma_dc_ht, V4L2_JPEG_REF_HT_DC_LEN },
			{ v4l2_jpeg_ref_table_luma_ac_ht, V4L2_JPEG_REF_HT_AC_LEN },
			{ v4l2_jpeg_ref_table_chroma_ac_ht, V4L2_JPEG_REF_HT_AC_LEN },
		};

		if (huffman_tables[index].start)
			continue;
		huffman_tables[index].start = (u8 *)standard[index].table;
		huffman_tables[index].length = standard[index].length;
	}

	width = header.frame.width;
	height = header.frame.height;
	if (width > 2048 || height > 2048) {
		v4l2_err(&dev->v4l2_dev,
			 "unsupported JPEG of resolution %ux%u (max 2048x2048)\n",
			 width, height);
		return -EINVAL;
	}

	if (header.frame.precision != 8) {
		v4l2_err(&dev->v4l2_dev,
			 "unsupported JPEG with %u bits of precision (8 required)\n",
			 header.frame.precision);
		return -EINVAL;
	}

	if (header.frame.num_components != 3) {
		v4l2_err(&dev->v4l2_dev,
			 "unsupported JPEG with %u components (3 required)\n",
			 header.frame.num_components);
		return -EINVAL;
	}

	if (scan_header.num_components != 3) {
		v4l2_err(&dev->v4l2_dev,
			 "unsupported JPEG with %u components in a scan (3 required)\n",
			 scan_header.num_components);
		return -EINVAL;
	}

	components = header.frame.component;
	index = components[0].horizontal_sampling_factor << 20 |
		components[0].vertical_sampling_factor << 16 |
		components[1].horizontal_sampling_factor << 12 |
		components[1].vertical_sampling_factor << 8 |
		components[2].horizontal_sampling_factor << 4 |
		components[2].vertical_sampling_factor;

	switch (index) {
	case 0x221111:
		subsampling = VE_DEC_MPEG_TRIGGER_CHROMA_FMT_420;
		break;
	case 0x211111:
		subsampling = VE_DEC_MPEG_TRIGGER_CHROMA_FMT_422;
		break;
	case 0x111111:
		subsampling = VE_DEC_MPEG_TRIGGER_CHROMA_FMT_444;
		break;
	case 0x121111:
		subsampling = VE_DEC_MPEG_TRIGGER_CHROMA_FMT_422T;
		break;
	default:
		v4l2_err(&dev->v4l2_dev, "unsupported subsampling %d\n", index);
		return -EINVAL;
	}

	/*
	 * The VEs with tiled output only (the A10 generation and suniv) do not
	 * downsample to 4:2:0: they write 4:4:4 as 4:2:2 and 4:2:2 as it is,
	 * twice the chroma an NV12 buffer holds (seen on the F1C200s: 32 KiB
	 * past the end of a 256x256 picture's buffer). Take 4:2:0 into
	 * NV12_32L32 only, and 4:2:2 and 4:4:4 into NV16_32L32 only.
	 */
	if (!cedrus_is_capable(ctx, CEDRUS_CAPABILITY_UNTILED)) {
		bool c422 = subsampling == VE_DEC_MPEG_TRIGGER_CHROMA_FMT_422 ||
			    subsampling == VE_DEC_MPEG_TRIGGER_CHROMA_FMT_444;
		bool nv16 = ctx->dst_fmt.pixelformat == V4L2_PIX_FMT_NV16_32L32;

		if (nv16 ? !c422 :
		    subsampling != VE_DEC_MPEG_TRIGGER_CHROMA_FMT_420) {
			v4l2_err(&dev->v4l2_dev,
				 "JPEG subsampling %06x does not fit %p4cc\n",
				 index, &ctx->dst_fmt.pixelformat);
			return -EINVAL;
		}
	}

	hmax = components[0].horizontal_sampling_factor;
	vmax = components[0].vertical_sampling_factor;
	for (index = 1; index < 3; index++) {
		if (hmax < components[index].horizontal_sampling_factor)
			hmax = components[index].horizontal_sampling_factor;
		if (vmax < components[index].vertical_sampling_factor)
			vmax = components[index].vertical_sampling_factor;
	}

	/*
	 * The engine writes whole MCUs, scaled: they must fit the CAPTURE
	 * buffer.
	 */
	scale = cedrus_jpeg_scale(ctx);
	if (DIV_ROUND_UP(ALIGN(width, 8 * hmax), 1 << scale) > ctx->dst_fmt.width ||
	    DIV_ROUND_UP(ALIGN(height, 8 * vmax), 1 << scale) > ctx->dst_fmt.height) {
		v4l2_err(&dev->v4l2_dev,
			 "JPEG of %ux%u does not fit a %ux%u CAPTURE buffer\n",
			 width, height, ctx->dst_fmt.width,
			 ctx->dst_fmt.height);
		return -EINVAL;
	}

	ctx->codec.jpeg.subsampling = subsampling;

	/* Activate MPEG engine and select JPEG subengine. */
	cedrus_engine_enable(ctx);

	reg = VE_DEC_MPEG_TRIGGER_JPEG | subsampling;
	cedrus_write(dev, VE_DEC_MPEG_TRIGGER, reg);

	/* Set restart interval. */
	cedrus_write(dev, VE_DEC_MPEG_JPEG_RES_INT, header.restart_interval);

	/* Set resolution in blocks. */
	reg = VE_DEC_MPEG_JPEG_SIZE_WIDTH(DIV_ROUND_UP(width, 8 * hmax));
	reg |= VE_DEC_MPEG_JPEG_SIZE_HEIGHT(DIV_ROUND_UP(height, 8 * vmax));
	cedrus_write(dev, VE_DEC_MPEG_JPEG_SIZE, reg);

	/* Set intra quantisation matrix. */
	index = components[0].quantization_table_selector;
	ret = cedrus_write_quantization_matrix(dev,
					       VE_DEC_MPEG_IQMINPUT_FLAG_INTRA,
					       &quantization_tables[index]);
	if (ret)
		return ret;

	/* Set non-intra quantisation matrix. */
	index = components[1].quantization_table_selector;
	ret = cedrus_write_quantization_matrix(dev,
					       VE_DEC_MPEG_IQMINPUT_FLAG_NON_INTRA,
					       &quantization_tables[index]);
	if (ret)
		return ret;

	/* Set Huffman tables. */
	ret = cedrus_jpeg_write_dh_tables(dev, &header);
	if (ret)
		return ret;

	/* Destination luma and chroma buffers. */

	dst_luma_addr = cedrus_dst_buf_addr(ctx, &run->dst->vb2_buf, 0);
	dst_chroma_addr = cedrus_dst_buf_addr(ctx, &run->dst->vb2_buf, 1);

	/* JPEG outputs to rotation/scale down output buffers */
	cedrus_write(dev, VE_DEC_MPEG_ROT_LUMA, dst_luma_addr);
	cedrus_write(dev, VE_DEC_MPEG_ROT_CHROMA, dst_chroma_addr);

	/* No rotation; scaling as chosen above. */
	cedrus_write(dev, VE_DEC_MPEG_SD_ROT_DBLK_CTL,
		     VE_DEC_MPEG_SD_ROT_DBLK_CTL_HSCALE(scale) |
		     VE_DEC_MPEG_SD_ROT_DBLK_CTL_VSCALE(scale));

	/* Source offset and length in bits. */

	cedrus_write(dev, VE_DEC_MPEG_VLD_OFFSET, 8 * header.ecs_offset);

	reg = size * 8;
	cedrus_write(dev, VE_DEC_MPEG_VLD_LEN, reg);

	/* Source beginning and end addresses. */

	src_buf_addr = vb2_dma_contig_plane_dma_addr(src_buf, 0);

	reg = VE_DEC_MPEG_VLD_ADDR_BASE(src_buf_addr);
	reg |= VE_DEC_MPEG_VLD_ADDR_VALID_PIC_DATA;
	reg |= VE_DEC_MPEG_VLD_ADDR_LAST_PIC_DATA;
	reg |= VE_DEC_MPEG_VLD_ADDR_FIRST_PIC_DATA;

	cedrus_write(dev, VE_DEC_MPEG_VLD_ADDR, reg);

	reg = src_buf_addr + size;
	cedrus_write(dev, VE_DEC_MPEG_VLD_END_ADDR, reg);

	/* Enable appropriate interrupts and components. */

	reg = VE_DEC_MPEG_CTRL_IRQ_MASK;
	if (subsampling == VE_DEC_MPEG_TRIGGER_CHROMA_FMT_422 ||
	    subsampling == VE_DEC_MPEG_TRIGGER_CHROMA_FMT_422T ||
	    subsampling == VE_DEC_MPEG_TRIGGER_CHROMA_FMT_444)
		reg |= VE_DEC_MPEG_CTRL_JPEG_FORCE_420;

	/*
	 * A scaled picture comes out of the rotate/scale-down output. Without
	 * MC_NO_WRITEBACK the engine would also write the full picture to the
	 * reconstruction buffer, which is not set up for JPEG.
	 */
	if (scale)
		reg |= VE_DEC_MPEG_CTRL_ROTATE_SCALE_OUT_EN |
		       VE_DEC_MPEG_CTRL_MC_NO_WRITEBACK;

	cedrus_write(dev, VE_DEC_MPEG_CTRL, reg);

	return 0;
}

static void cedrus_jpeg_trigger(struct cedrus_ctx *ctx)
{
	struct cedrus_dev *dev = ctx->dev;
	u32 reg;

	/* Trigger JPEG engine. */
	reg = VE_DEC_MPEG_TRIGGER_HW_JPEG_VLD | VE_DEC_MPEG_TRIGGER_JPEG;
	reg |= ctx->codec.jpeg.subsampling;

	cedrus_write(dev, VE_DEC_MPEG_TRIGGER, reg);
}

struct cedrus_dec_ops cedrus_dec_ops_jpeg = {
	.irq_clear   = cedrus_jpeg_irq_clear,
	.irq_disable = cedrus_jpeg_irq_disable,
	.irq_status  = cedrus_jpeg_irq_status,
	.setup       = cedrus_jpeg_setup,
	.trigger     = cedrus_jpeg_trigger,
};
