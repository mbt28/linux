// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) Jernej Skrabec <jernej.skrabec@siol.net>
 */

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_blend.h>
#include <drm/drm_crtc.h>
#include <drm/drm_fb_dma_helper.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_print.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_vblank.h>

#include "sun4i_crtc.h"
#include "sun8i_csc.h"
#include "sun8i_mixer.h"
#include "sun8i_vi_layer.h"
#include "sun8i_vi_scaler.h"

static void sun8i_vi_layer_disable(struct sun8i_layer *layer)
{
	u32 ch_base = sun8i_channel_base(layer);

	regmap_write(layer->regs,
		     SUN8I_MIXER_CHAN_VI_LAYER_ATTR(ch_base, layer->overlay), 0);
}

/*
 * The D1/F133 VI layer shared by the cursor and the VI overlay draws a grey
 * band, from the layer's top row to the bottom of the screen, for a frame:
 *  - when its line pitch changes (or it goes on or off) in the frame its
 *    blender pipe goes on or off, every time;
 *  - when its size changes while its pipe is on, about once in 200 changes,
 *    whatever the timing against the vblank.
 * Its address, the pipe on or off alone and the blender window (smaller
 * than the layer: a crop) can change any frame. So the cursor's layer
 * always has the cursor image's full size and pitch: its address points at
 * the first visible pixel and the blender window crops what is off screen.
 * A plane that goes off only takes the pipe off and leaves the layer as it
 * is. Once that has shown (cleanup_fb, after the vblank) and before the
 * old buffer goes, the layer is parked: still on, the cursor's size and
 * pitch, a blank buffer. The cursor then comes back unchanged.
 */
void sun8i_vi_layer_park(struct sun8i_layer *layer)
{
	struct sun8i_vi_park *park = layer->park;
	u32 ch_base = sun8i_channel_base(layer);
	u32 size = SUN8I_MIXER_SIZE(park->w, park->h);
	u32 hw_fmt;

	sun8i_mixer_drm_format_to_hw(DRM_FORMAT_XRGB8888, &hw_fmt);
	sun8i_vi_scaler_enable(layer, false);
	regmap_write(layer->regs,
		     SUN8I_MIXER_CHAN_VI_LAYER_SIZE(ch_base, layer->overlay),
		     size);
	regmap_write(layer->regs, SUN8I_MIXER_CHAN_VI_OVL_SIZE(ch_base), size);
	regmap_write(layer->regs,
		     SUN8I_MIXER_CHAN_VI_LAYER_PITCH(ch_base, layer->overlay, 0),
		     park->pitch);
	regmap_write(layer->regs,
		     SUN8I_MIXER_CHAN_VI_LAYER_TOP_LADDR(ch_base,
							 layer->overlay, 0),
		     lower_32_bits(park->addr));
	regmap_write(layer->regs,
		     SUN8I_MIXER_CHAN_VI_LAYER_ATTR(ch_base, layer->overlay),
		     hw_fmt << SUN8I_MIXER_CHAN_VI_LAYER_ATTR_FBFMT_OFFSET |
		     SUN8I_MIXER_CHAN_VI_LAYER_ATTR_RGB_MODE |
		     SUN8I_MIXER_CHAN_VI_LAYER_ATTR_EN);
}

static bool sun8i_vi_plane_on(struct drm_plane *plane)
{
	return plane->state && plane->state->crtc && plane->state->visible;
}

static void sun8i_vi_layer_cleanup_fb(struct drm_plane *plane,
				      struct drm_plane_state *old_state)
{
	struct sun8i_layer *layer = plane_to_sun8i_layer(plane);
	struct sun8i_mixer *mixer;
	bool active;

	/*
	 * Not shown before (parked already), still (or again) showing, or
	 * the sibling has the layer.
	 */
	if (!old_state->fb || !old_state->crtc || !old_state->visible ||
	    sun8i_vi_plane_on(plane) ||
	    sun8i_vi_plane_on(&layer->sibling->plane))
		return;

	mixer = engine_to_sun8i_mixer(drm_crtc_to_sun4i_crtc(old_state->crtc)->engine);
	/* a stopped CRTC has no vblank and reads no buffer */
	active = old_state->crtc->state->active;

	/*
	 * In the vblank: resized mid-frame, the layer can stall the mixer,
	 * and the display with it, until the next commit.
	 */
	if (active)
		sun8i_mixer_defer_begin(mixer);
	sun8i_vi_layer_park(layer);
	regmap_write(layer->regs, SUN8I_MIXER_GLOBAL_DBUFF,
		     SUN8I_MIXER_GLOBAL_DBUFF_ENABLE);
	/* off the old buffer before it can be freed */
	if (active)
		sun8i_mixer_defer_end(mixer, old_state->crtc);
}

static void sun8i_vi_layer_update_attributes(struct sun8i_layer *layer,
					     struct drm_plane *plane)
{
	struct drm_plane_state *state = plane->state;
	const struct drm_format_info *fmt;
	u32 val, ch_base, hw_fmt;

	ch_base = sun8i_channel_base(layer);
	fmt = state->fb->format;
	/* the cursor's alpha is ignored: its clear pixels are colour keyed */
	sun8i_mixer_drm_format_to_hw(plane->type == DRM_PLANE_TYPE_CURSOR ?
				     DRM_FORMAT_XRGB8888 : fmt->format,
				     &hw_fmt);

	val = hw_fmt << SUN8I_MIXER_CHAN_VI_LAYER_ATTR_FBFMT_OFFSET;
	if (!fmt->is_yuv)
		val |= SUN8I_MIXER_CHAN_VI_LAYER_ATTR_RGB_MODE;
	val |= SUN8I_MIXER_CHAN_VI_LAYER_ATTR_EN;
	if (layer->cfg->de_type >= SUN8I_MIXER_DE3) {
		val |= SUN50I_MIXER_CHAN_VI_LAYER_ATTR_ALPHA(state->alpha >> 8);
		val |= (state->alpha == DRM_BLEND_ALPHA_OPAQUE) ?
			SUN50I_MIXER_CHAN_VI_LAYER_ATTR_ALPHA_MODE_PIXEL :
			SUN50I_MIXER_CHAN_VI_LAYER_ATTR_ALPHA_MODE_COMBINED;
	}

	regmap_write(layer->regs,
		     SUN8I_MIXER_CHAN_VI_LAYER_ATTR(ch_base, layer->overlay), val);

	if (layer->cfg->de2_fcc_alpha) {
		regmap_write(layer->regs,
			     SUN8I_MIXER_FCC_GLOBAL_ALPHA_REG,
			     SUN8I_MIXER_FCC_GLOBAL_ALPHA(state->alpha >> 8));
	}
}

/* true if the scaler runs with exactly this setup; else remember it */
static bool sun8i_vi_scaler_unchanged(struct sun8i_layer *layer,
				      u32 src_w, u32 src_h, u32 dst_w,
				      u32 dst_h, u32 hscale, u32 vscale,
				      u32 hphase, u32 vphase, u32 fourcc,
				      bool line_double)
{
	u32 key[10] = { src_w, src_h, dst_w, dst_h, hscale, vscale,
			hphase, vphase, fourcc, line_double ? 2 : 1 };

	if (layer->vsu_valid && !memcmp(key, layer->vsu_key, sizeof(key)) &&
	    sun8i_vi_scaler_is_on(layer))
		return true;

	memcpy(layer->vsu_key, key, sizeof(key));
	layer->vsu_valid = true;
	return false;
}

static void sun8i_vi_layer_update_coord(struct sun8i_layer *layer,
					struct drm_plane *plane)
{
	struct drm_plane_state *state = plane->state;
	struct sun4i_crtc *scrtc = drm_crtc_to_sun4i_crtc(state->crtc);
	struct sun8i_mixer *mixer = engine_to_sun8i_mixer(scrtc->engine);
	const struct drm_format_info *format = state->fb->format;
	bool line_double = sun8i_mixer_line_double(state->crtc->state);
	u32 src_w, src_h, dst_w, dst_h;
	u32 outsize, insize;
	u32 hphase, vphase;
	u32 hn = 0, hm = 0;
	u32 vn = 0, vm = 0;
	bool subsampled;
	u32 ch_base;

	DRM_DEBUG_DRIVER("Updating VI channel %d overlay %d\n",
			 layer->channel, layer->overlay);

	ch_base = sun8i_channel_base(layer);

	src_w = drm_rect_width(&state->src) >> 16;
	src_h = drm_rect_height(&state->src) >> 16;
	dst_w = drm_rect_width(&state->dst);
	dst_h = drm_rect_height(&state->dst);

	/*
	 * Line doubling (sun8i_mixer_line_double()): scale the layer to twice
	 * its height with a nearest-neighbour filter, so both lines of a
	 * pair are the same; the mixer doubles its position.
	 */
	if (line_double)
		dst_h *= 2;

	hphase = state->src.x1 & 0xffff;
	vphase = state->src.y1 & 0xffff;

	/* make coordinates dividable by subsampling factor */
	if (format->hsub > 1) {
		int mask, remainder;

		mask = format->hsub - 1;
		remainder = (state->src.x1 >> 16) & mask;
		src_w = (src_w + remainder) & ~mask;
		hphase += remainder << 16;
	}

	if (format->vsub > 1) {
		int mask, remainder;

		mask = format->vsub - 1;
		remainder = (state->src.y1 >> 16) & mask;
		src_h = (src_h + remainder) & ~mask;
		vphase += remainder << 16;
	}

	insize = SUN8I_MIXER_SIZE(src_w, src_h);
	outsize = SUN8I_MIXER_SIZE(dst_w, dst_h);

	/* Set height and width */
	DRM_DEBUG_DRIVER("Layer source offset X: %d Y: %d\n",
			 (state->src.x1 >> 16) & ~(format->hsub - 1),
			 (state->src.y1 >> 16) & ~(format->vsub - 1));
	DRM_DEBUG_DRIVER("Layer source size W: %d H: %d\n", src_w, src_h);
	regmap_write(layer->regs,
		     SUN8I_MIXER_CHAN_VI_LAYER_SIZE(ch_base, layer->overlay),
		     insize);
	regmap_write(layer->regs,
		     SUN8I_MIXER_CHAN_VI_OVL_SIZE(ch_base),
		     insize);

	/*
	 * Scaler must be enabled for subsampled formats, so it scales
	 * chroma to same size as luma.
	 */
	subsampled = format->hsub > 1 || format->vsub > 1;

	if (insize != outsize || subsampled || hphase || vphase) {
		unsigned int scanline, required;
		struct drm_display_mode *mode;
		u32 hscale, vscale, fps;
		u64 ability;

		DRM_DEBUG_DRIVER("HW scaling is enabled\n");

		mode = &plane->state->crtc->state->mode;
		fps = (mode->clock * 1000) / (mode->vtotal * mode->htotal);
		ability = clk_get_rate(mixer->mod_clk);
		/* BSP algorithm assumes 80% efficiency of VI scaler unit */
		ability *= 80;
		do_div(ability, mode->vdisplay * fps * max(src_w, dst_w));

		required = src_h * 100 / dst_h;

		if (ability < required) {
			DRM_DEBUG_DRIVER("Using vertical coarse scaling\n");
			vm = src_h;
			vn = (u32)ability * dst_h / 100;
			src_h = vn;
		}

		/* it seems that every RGB scaler has buffer for 2048 pixels */
		scanline = subsampled ? layer->cfg->scanline_yuv : 2048;

		if (src_w > scanline) {
			DRM_DEBUG_DRIVER("Using horizontal coarse scaling\n");
			hm = src_w;
			hn = scanline;
			src_w = hn;
		}

		hscale = (src_w << 16) / dst_w;
		vscale = (src_h << 16) / dst_h;

		/*
		 * Rewriting an unchanged setup on every video frame (its
		 * COEFF_RDY reload) drew a light band from the paired UI
		 * plane's top row down when that plane moved in the same
		 * frame: write it only when it changes.
		 */
		if (!sun8i_vi_scaler_unchanged(layer, src_w, src_h, dst_w,
					       dst_h, hscale, vscale, hphase,
					       vphase, format->format,
					       line_double)) {
			sun8i_vi_scaler_setup(layer, src_w, src_h, dst_w, dst_h,
					      hscale, vscale, hphase, vphase,
					      format);
			if (line_double)
				sun8i_vi_scaler_set_vnearest(layer);
			sun8i_vi_scaler_enable(layer, true);
		}
	} else {
		DRM_DEBUG_DRIVER("HW scaling is not needed\n");
		layer->vsu_valid = false;
		sun8i_vi_scaler_enable(layer, false);
	}

	regmap_write(layer->regs,
		     SUN8I_MIXER_CHAN_VI_HDS_Y(ch_base),
		     SUN8I_MIXER_CHAN_VI_DS_N(hn) |
		     SUN8I_MIXER_CHAN_VI_DS_M(hm));
	regmap_write(layer->regs,
		     SUN8I_MIXER_CHAN_VI_HDS_UV(ch_base),
		     SUN8I_MIXER_CHAN_VI_DS_N(hn) |
		     SUN8I_MIXER_CHAN_VI_DS_M(hm));
	regmap_write(layer->regs,
		     SUN8I_MIXER_CHAN_VI_VDS_Y(ch_base),
		     SUN8I_MIXER_CHAN_VI_DS_N(vn) |
		     SUN8I_MIXER_CHAN_VI_DS_M(vm));
	regmap_write(layer->regs,
		     SUN8I_MIXER_CHAN_VI_VDS_UV(ch_base),
		     SUN8I_MIXER_CHAN_VI_DS_N(vn) |
		     SUN8I_MIXER_CHAN_VI_DS_M(vm));
}

static void sun8i_vi_layer_update_buffer(struct sun8i_layer *layer,
					 struct drm_plane *plane)
{
	struct drm_plane_state *state = plane->state;
	struct drm_framebuffer *fb = state->fb;
	const struct drm_format_info *format = fb->format;
	dma_addr_t dma_addr;
	u32 ch_base;
	int i;

	ch_base = sun8i_channel_base(layer);

	for (i = 0; i < format->num_planes; i++) {
		/* Get the start of the displayed memory */
		dma_addr = drm_fb_dma_get_gem_addr(fb, state, i);

		/* Set the line width */
		DRM_DEBUG_DRIVER("Layer %d. line width: %d bytes\n",
				 i + 1, fb->pitches[i]);
		regmap_write(layer->regs,
			     SUN8I_MIXER_CHAN_VI_LAYER_PITCH(ch_base,
							     layer->overlay, i),
			     fb->pitches[i]);

		DRM_DEBUG_DRIVER("Setting %d. buffer address to %pad\n",
				 i + 1, &dma_addr);

		regmap_write(layer->regs,
			     SUN8I_MIXER_CHAN_VI_LAYER_TOP_LADDR(ch_base,
								 layer->overlay, i),
			     lower_32_bits(dma_addr));
	}
}

/* Is the other plane on this hardware layer on, in this commit or now? */
static bool sun8i_vi_sibling_enabled(struct sun8i_layer *layer,
				     struct drm_atomic_commit *state)
{
	struct drm_plane_state *sibling_state;

	if (!layer->sibling)
		return false;

	sibling_state = drm_atomic_get_new_plane_state(state,
						       &layer->sibling->plane);
	if (!sibling_state)
		sibling_state = layer->sibling->plane.state;

	return sibling_state && sibling_state->crtc && sibling_state->fb;
}

static int sun8i_vi_layer_atomic_check(struct drm_plane *plane,
				       struct drm_atomic_commit *state)
{
	struct drm_plane_state *new_plane_state = drm_atomic_get_new_plane_state(state,
										 plane);
	struct sun8i_layer *layer = plane_to_sun8i_layer(plane);
	struct drm_crtc *crtc = new_plane_state->crtc;
	struct drm_crtc_state *crtc_state;
	const struct drm_format_info *fmt;
	int min_scale, max_scale, ret;
	u32 hw_fmt;

	if (!crtc)
		return 0;

	crtc_state = drm_atomic_get_new_crtc_state(state, crtc);
	if (WARN_ON(!crtc_state))
		return -EINVAL;

	fmt = new_plane_state->fb->format;
	ret = sun8i_mixer_drm_format_to_hw(fmt->format, &hw_fmt);
	if (ret) {
		DRM_DEBUG_DRIVER("Invalid plane format\n");
		return ret;
	}

	min_scale = DRM_PLANE_NO_SCALING;
	max_scale = DRM_PLANE_NO_SCALING;

	if (layer->cfg->scaler_mask & BIT(layer->channel) &&
	    plane->type != DRM_PLANE_TYPE_CURSOR) {
		min_scale = SUN8I_VI_SCALER_SCALE_MIN;
		max_scale = SUN8I_VI_SCALER_SCALE_MAX;
	}

	if (plane->type == DRM_PLANE_TYPE_CURSOR &&
	    (new_plane_state->fb->width > SUN8I_VI_CURSOR_MAX ||
	     new_plane_state->fb->height > SUN8I_VI_CURSOR_MAX ||
	     new_plane_state->fb->pitches[0] > SUN8I_VI_CURSOR_MAX * 4)) {
		DRM_DEBUG_DRIVER("Cursor larger than %ux%u\n",
				 SUN8I_VI_CURSOR_MAX, SUN8I_VI_CURSOR_MAX);
		return -EINVAL;
	}

	if (sun8i_vi_sibling_enabled(layer, state)) {
		DRM_DEBUG_DRIVER("VI layer taken by plane %d\n",
				 layer->sibling->plane.base.id);
		return -EINVAL;
	}

	return drm_atomic_helper_check_plane_state(new_plane_state,
						   crtc_state,
						   min_scale, max_scale,
						   true, true);
}

static void sun8i_vi_layer_atomic_update(struct drm_plane *plane,
					 struct drm_atomic_commit *state)
{
	struct drm_plane_state *new_state = drm_atomic_get_new_plane_state(state,
									   plane);
	struct sun8i_layer *layer = plane_to_sun8i_layer(plane);

	if (!new_state->crtc || !new_state->visible) {
		/* shared layer: its pipe goes off, cleanup_fb parks it */
		if (!layer->sibling)
			sun8i_vi_layer_disable(layer);
		return;
	}

	if (plane->type == DRM_PLANE_TYPE_CURSOR) {
		layer->park->w = new_state->fb->width;
		layer->park->h = new_state->fb->height;
		layer->park->pitch = new_state->fb->pitches[0];
	}

	sun8i_vi_layer_update_attributes(layer, plane);
	sun8i_vi_layer_update_coord(layer, plane);
	if (plane->type == DRM_PLANE_TYPE_CURSOR) {
		/*
		 * The full image, not its visible part (see above). Clipped at
		 * the left or top, the layer reads up to an image width or
		 * height past the visible part, past the image's last row at
		 * most: the blender window crops it.
		 */
		u32 size = SUN8I_MIXER_SIZE(new_state->fb->width,
					    new_state->fb->height);
		u32 ch_base = sun8i_channel_base(layer);

		regmap_write(layer->regs,
			     SUN8I_MIXER_CHAN_VI_LAYER_SIZE(ch_base,
							    layer->overlay),
			     size);
		regmap_write(layer->regs, SUN8I_MIXER_CHAN_VI_OVL_SIZE(ch_base),
			     size);
	}
	sun8i_csc_config(layer, new_state);
	sun8i_vi_layer_update_buffer(layer, plane);
}

static const struct drm_plane_helper_funcs sun8i_vi_layer_helper_funcs = {
	.atomic_check	= sun8i_vi_layer_atomic_check,
	.atomic_update	= sun8i_vi_layer_atomic_update,
};

/* the cursor and the VI overlay sharing one layer */
static const struct drm_plane_helper_funcs sun8i_vi_shared_helper_funcs = {
	.prepare_fb	= drm_gem_plane_helper_prepare_fb,
	.cleanup_fb	= sun8i_vi_layer_cleanup_fb,
	.atomic_check	= sun8i_vi_layer_atomic_check,
	.atomic_update	= sun8i_vi_layer_atomic_update,
};

void sun8i_vi_layer_share(struct sun8i_layer *overlay,
			  struct sun8i_layer *cursor,
			  struct sun8i_vi_park *park)
{
	park->w = SUN8I_VI_CURSOR_MAX;
	park->h = SUN8I_VI_CURSOR_MAX;
	park->pitch = SUN8I_VI_CURSOR_MAX * 4;
	overlay->park = park;
	cursor->park = park;
	overlay->sibling = cursor;
	cursor->sibling = overlay;
	drm_plane_helper_add(&overlay->plane, &sun8i_vi_shared_helper_funcs);
	drm_plane_helper_add(&cursor->plane, &sun8i_vi_shared_helper_funcs);
	sun8i_vi_layer_park(overlay);
}

static const struct drm_plane_funcs sun8i_vi_layer_funcs = {
	.atomic_destroy_state	= drm_atomic_helper_plane_destroy_state,
	.atomic_duplicate_state	= drm_atomic_helper_plane_duplicate_state,
	.destroy		= drm_plane_cleanup,
	.disable_plane		= drm_atomic_helper_disable_plane,
	.atomic_create_state = drm_atomic_helper_plane_create_state,
	.update_plane		= drm_atomic_helper_update_plane,
};

static const u32 sun8i_vi_cursor_formats[] = {
	DRM_FORMAT_ARGB8888,
	DRM_FORMAT_XRGB8888,
};

/*
 * While DE2 VI layer supports same RGB formats as UI layer, alpha
 * channel is ignored. This structure lists all unique variants
 * where alpha channel is replaced with "don't care" (X) channel.
 */
static const u32 sun8i_vi_layer_formats[] = {
	DRM_FORMAT_BGR565,
	DRM_FORMAT_BGR888,
	DRM_FORMAT_BGRX4444,
	DRM_FORMAT_BGRX5551,
	DRM_FORMAT_BGRX8888,
	DRM_FORMAT_RGB565,
	DRM_FORMAT_RGB888,
	DRM_FORMAT_RGBX4444,
	DRM_FORMAT_RGBX5551,
	DRM_FORMAT_RGBX8888,
	DRM_FORMAT_XBGR1555,
	DRM_FORMAT_XBGR4444,
	DRM_FORMAT_XBGR8888,
	DRM_FORMAT_XRGB1555,
	DRM_FORMAT_XRGB4444,
	DRM_FORMAT_XRGB8888,

	DRM_FORMAT_NV16,
	DRM_FORMAT_NV12,
	DRM_FORMAT_NV21,
	DRM_FORMAT_NV61,
	DRM_FORMAT_UYVY,
	DRM_FORMAT_VYUY,
	DRM_FORMAT_YUYV,
	DRM_FORMAT_YVYU,
	DRM_FORMAT_YUV411,
	DRM_FORMAT_YUV420,
	DRM_FORMAT_YUV422,
	DRM_FORMAT_YVU411,
	DRM_FORMAT_YVU420,
	DRM_FORMAT_YVU422,
};

static const u32 sun8i_vi_layer_de3_formats[] = {
	DRM_FORMAT_ABGR1555,
	DRM_FORMAT_ABGR2101010,
	DRM_FORMAT_ABGR4444,
	DRM_FORMAT_ABGR8888,
	DRM_FORMAT_ARGB1555,
	DRM_FORMAT_ARGB2101010,
	DRM_FORMAT_ARGB4444,
	DRM_FORMAT_ARGB8888,
	DRM_FORMAT_BGR565,
	DRM_FORMAT_BGR888,
	DRM_FORMAT_BGRA1010102,
	DRM_FORMAT_BGRA5551,
	DRM_FORMAT_BGRA4444,
	DRM_FORMAT_BGRA8888,
	DRM_FORMAT_BGRX8888,
	DRM_FORMAT_RGB565,
	DRM_FORMAT_RGB888,
	DRM_FORMAT_RGBA1010102,
	DRM_FORMAT_RGBA4444,
	DRM_FORMAT_RGBA5551,
	DRM_FORMAT_RGBA8888,
	DRM_FORMAT_RGBX8888,
	DRM_FORMAT_XBGR8888,
	DRM_FORMAT_XRGB8888,

	DRM_FORMAT_NV16,
	DRM_FORMAT_NV12,
	DRM_FORMAT_NV21,
	DRM_FORMAT_NV61,
	DRM_FORMAT_P010,
	DRM_FORMAT_P210,
	DRM_FORMAT_UYVY,
	DRM_FORMAT_VYUY,
	DRM_FORMAT_YUYV,
	DRM_FORMAT_YVYU,
	DRM_FORMAT_YUV411,
	DRM_FORMAT_YUV420,
	DRM_FORMAT_YUV422,
	DRM_FORMAT_YVU411,
	DRM_FORMAT_YVU420,
	DRM_FORMAT_YVU422,
};

static const uint64_t sun8i_layer_modifiers[] = {
	DRM_FORMAT_MOD_LINEAR,
	DRM_FORMAT_MOD_INVALID
};

struct sun8i_layer *sun8i_vi_layer_init_one(struct drm_device *drm,
					    enum drm_plane_type type,
					    struct regmap *regs,
					    int index, int phy_index,
					    int plane_cnt,
					    const struct sun8i_layer_cfg *cfg)
{
	u32 supported_encodings, supported_ranges;
	unsigned int format_count;
	struct sun8i_layer *layer;
	const u32 *formats;
	int ret;

	layer = devm_kzalloc_obj(drm->dev, *layer);
	if (!layer)
		return ERR_PTR(-ENOMEM);

	layer->type = SUN8I_LAYER_TYPE_VI;
	layer->index = index;
	layer->channel = phy_index;
	layer->overlay = 0;
	layer->regs = regs;
	layer->cfg = cfg;

	if (type == DRM_PLANE_TYPE_CURSOR) {
		formats = sun8i_vi_cursor_formats;
		format_count = ARRAY_SIZE(sun8i_vi_cursor_formats);
	} else if (layer->cfg->de_type >= SUN8I_MIXER_DE3) {
		formats = sun8i_vi_layer_de3_formats;
		format_count = ARRAY_SIZE(sun8i_vi_layer_de3_formats);
	} else {
		formats = sun8i_vi_layer_formats;
		format_count = ARRAY_SIZE(sun8i_vi_layer_formats);
	}

	/* possible crtcs are set later */
	ret = drm_universal_plane_init(drm, &layer->plane, 0,
				       &sun8i_vi_layer_funcs,
				       formats, format_count,
				       sun8i_layer_modifiers,
				       type, NULL);
	if (ret) {
		dev_err(drm->dev, "Couldn't initialize layer\n");
		return ERR_PTR(ret);
	}

	if (type == DRM_PLANE_TYPE_CURSOR) {
		struct drm_property *prop;

		/*
		 * Tell user space how this cursor draws: pixels of this RGB
		 * value are clear, every other pixel is opaque (alpha is
		 * ignored), and the plane shares its hardware layer with the
		 * VI overlay plane.
		 */
		prop = drm_property_create_range(drm, DRM_MODE_PROP_IMMUTABLE,
						 "TRANSPARENT_RGB", 0, 0xffffff);
		if (!prop)
			return ERR_PTR(-ENOMEM);
		drm_object_attach_property(&layer->plane.base, prop, 0);

		/* above every other plane, so the blender keys it */
		ret = drm_plane_create_zpos_immutable_property(&layer->plane,
							       plane_cnt);
		if (ret) {
			dev_err(drm->dev, "Couldn't add zpos property\n");
			return ERR_PTR(ret);
		}
		drm_plane_helper_add(&layer->plane,
				     &sun8i_vi_layer_helper_funcs);
		return layer;
	}

	if (layer->cfg->de2_fcc_alpha || layer->cfg->de_type >= SUN8I_MIXER_DE3) {
		ret = drm_plane_create_alpha_property(&layer->plane);
		if (ret) {
			dev_err(drm->dev, "Couldn't add alpha property\n");
			return ERR_PTR(ret);
		}
	}

	ret = drm_plane_create_zpos_property(&layer->plane, index,
					     0, plane_cnt - 1);
	if (ret) {
		dev_err(drm->dev, "Couldn't add zpos property\n");
		return ERR_PTR(ret);
	}

	supported_encodings = BIT(DRM_COLOR_YCBCR_BT601) |
			      BIT(DRM_COLOR_YCBCR_BT709);
	if (layer->cfg->de_type >= SUN8I_MIXER_DE3)
		supported_encodings |= BIT(DRM_COLOR_YCBCR_BT2020);

	supported_ranges = BIT(DRM_COLOR_YCBCR_LIMITED_RANGE) |
			   BIT(DRM_COLOR_YCBCR_FULL_RANGE);

	ret = drm_plane_create_color_properties(&layer->plane,
						supported_encodings,
						supported_ranges,
						DRM_COLOR_YCBCR_BT709,
						DRM_COLOR_YCBCR_LIMITED_RANGE);
	if (ret) {
		dev_err(drm->dev, "Couldn't add encoding and range properties!\n");
		return ERR_PTR(ret);
	}

	drm_plane_helper_add(&layer->plane, &sun8i_vi_layer_helper_funcs);

	return layer;
}
