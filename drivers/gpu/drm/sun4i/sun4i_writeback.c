// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The display backend's write-back, as a DRM writeback connector.
 *
 * The backend can write the frame it composes -- every layer, the frontend's
 * plane and the hardware cursor, blended -- to memory, while it still goes
 * to the LCD (F1C200s User Manual 5.3.5.33-35): WBADD and WBLINEWIDTH take
 * the buffer's address and pitch, both in bits, and WBCTL starts it.
 *
 * The address and the pitch are double-buffered like the layers' registers:
 * until a register load, the backend keeps writing to the previous buffer,
 * which may be freed by then. WBCTL is not: enabled in the middle of a
 * frame, the backend writes its remaining lines to the start of the buffer.
 * So the registers are written together with the commit's planes, right
 * before it asks for the load. The next vblank then starts the job, and the
 * one after signals it once the backend has finished that frame.
 */

#include <linux/kernel.h>
#include <linux/regmap.h>
#include <linux/spinlock.h>
#include <linux/wait.h>

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_connector.h>
#include <drm/drm_edid.h>
#include <drm/drm_fb_dma_helper.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_print.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_vblank.h>
#include <drm/drm_writeback.h>

#include "sun4i_backend.h"
#include "sunxi_engine.h"

struct sun4i_writeback {
	struct drm_writeback_connector	wb;
	struct sun4i_backend		*backend;
	struct drm_crtc			*crtc;

	/* the registers of a job that this commit has still to apply */
	bool				queued;
	u32				addr;
	u32				pitch;
	u32				ctl;

	/* protects everything below, against the vblank interrupt */
	spinlock_t			lock;

	/* the registers are applied, and the next vblank starts the job */
	bool				armed;

	/* the backend is writing a frame back */
	bool				running;

	/* woken when no job is armed or running any more */
	wait_queue_head_t		idle;
};

static inline struct sun4i_writeback *
connector_to_sun4i_writeback(struct drm_connector *connector)
{
	return container_of(drm_connector_to_writeback(connector),
			    struct sun4i_writeback, wb);
}

/* in memory, little endian: ARGB8888 is the backend's "ARGB", B G R A */
static const u32 sun4i_writeback_formats[] = {
	DRM_FORMAT_ARGB8888,
	DRM_FORMAT_XRGB8888,
	DRM_FORMAT_BGRA8888,
	DRM_FORMAT_BGRX8888,
};

static int sun4i_writeback_get_modes(struct drm_connector *connector)
{
	struct drm_device *drm = connector->dev;

	return drm_add_modes_noedid(connector, drm->mode_config.max_width,
				    drm->mode_config.max_height);
}

static int sun4i_writeback_atomic_check(struct drm_connector *connector,
					struct drm_atomic_commit *state)
{
	struct drm_connector_state *conn_state =
		drm_atomic_get_new_connector_state(state, connector);
	struct drm_crtc_state *crtc_state;
	struct drm_framebuffer *fb;
	int ret;

	if (!conn_state->writeback_job || !conn_state->writeback_job->fb)
		return 0;

	ret = drm_atomic_helper_check_wb_connector_state(connector, state);
	if (ret)
		return ret;

	if (!conn_state->crtc)
		return -EINVAL;

	crtc_state = drm_atomic_get_new_crtc_state(state, conn_state->crtc);
	if (!crtc_state || !crtc_state->active)
		return -EINVAL;

	/* the whole frame, as the backend composes it */
	fb = conn_state->writeback_job->fb;
	if (fb->width != crtc_state->mode.hdisplay ||
	    fb->height != crtc_state->mode.vdisplay) {
		drm_dbg_kms(connector->dev, "Writeback %ux%u, mode %ux%u\n",
			    fb->width, fb->height, crtc_state->mode.hdisplay,
			    crtc_state->mode.vdisplay);
		return -EINVAL;
	}

	return 0;
}

static void sun4i_writeback_atomic_commit(struct drm_connector *connector,
					  struct drm_atomic_commit *state)
{
	struct drm_connector_state *conn_state =
		drm_atomic_get_new_connector_state(state, connector);
	struct sun4i_writeback *writeback = connector_to_sun4i_writeback(connector);
	struct drm_writeback_job *job = conn_state->writeback_job;
	struct drm_gem_dma_object *gem;
	struct drm_framebuffer *fb;
	dma_addr_t addr;
	u32 ctl = SUN4I_BACKEND_WBCTL_EN;

	if (!job || !job->fb)
		return;

	fb = job->fb;
	gem = drm_fb_dma_get_gem_obj(fb, 0);
	addr = gem->dma_addr + fb->offsets[0];

	if (fb->format->format == DRM_FORMAT_BGRA8888 ||
	    fb->format->format == DRM_FORMAT_BGRX8888)
		ctl |= SUN4I_BACKEND_WBCTL_FMT_BGRA;

	drm_writeback_queue_job(&writeback->wb, conn_state);

	/* addresses and widths in bits, as the layers' */
	writeback->addr = lower_32_bits(addr << 3);
	writeback->pitch = fb->pitches[0] * 8;
	writeback->ctl = ctl;
	writeback->queued = true;
}

/*
 * Before the commit asks for the register load. The previous load has
 * finished here (sun4i_backend_atomic_begin()), so this cannot change the
 * buffer of the previous job.
 */
void sun4i_writeback_load(struct sun4i_backend *backend)
{
	struct sun4i_writeback *writeback = backend->writeback;
	struct regmap *regs = backend->engine.regs;

	if (!writeback || !writeback->queued)
		return;

	regmap_write(regs, SUN4I_BACKEND_WBADD_REG, writeback->addr);
	regmap_write(regs, SUN4I_BACKEND_WBLINEWIDTH_REG, writeback->pitch);
}

/* after the commit has asked for the register load */
void sun4i_writeback_arm(struct sun4i_backend *backend)
{
	struct sun4i_writeback *writeback = backend->writeback;
	unsigned long flags;

	if (!writeback || !writeback->queued)
		return;

	writeback->queued = false;

	/* the job needs the vblank interrupt until it has ended */
	drm_WARN_ON(writeback->crtc->dev, drm_crtc_vblank_get(writeback->crtc));

	/*
	 * A commit waits for the vblank that ends the previous one, which
	 * starts the previous job: at most one job waits while another
	 * runs.
	 */
	spin_lock_irqsave(&writeback->lock, flags);
	WARN_ON(writeback->armed);
	writeback->armed = true;
	spin_unlock_irqrestore(&writeback->lock, flags);
}

/* from the vblank interrupt */
void sun4i_writeback_vblank(struct sun4i_backend *backend)
{
	struct sun4i_writeback *writeback = backend->writeback;
	struct regmap *regs = backend->engine.regs;
	bool done = false;
	u32 ctl;

	if (!writeback)
		return;

	spin_lock(&writeback->lock);

	if (writeback->running) {
		/* not started yet (EN still set), or still writing (BUSY) */
		regmap_read(regs, SUN4I_BACKEND_WBCTL_REG, &ctl);
		if (ctl & (SUN4I_BACKEND_WBCTL_EN | SUN4I_BACKEND_WBCTL_BUSY))
			goto out;

		writeback->running = false;
		drm_writeback_signal_completion(&writeback->wb,
						ctl & SUN4I_BACKEND_WBCTL_ERR ?
						-EIO : 0);
		done = true;
	}

	/* in the vertical blanking: the backend writes the next frame whole */
	if (writeback->armed) {
		regmap_write(regs, SUN4I_BACKEND_WBCTL_REG, writeback->ctl);
		writeback->armed = false;
		writeback->running = true;
	}

out:
	spin_unlock(&writeback->lock);

	if (done) {
		drm_crtc_vblank_put(writeback->crtc);
		wake_up_all(&writeback->idle);
	}
}

static const struct drm_connector_helper_funcs sun4i_writeback_helper_funcs = {
	.get_modes	= sun4i_writeback_get_modes,
	.atomic_check	= sun4i_writeback_atomic_check,
	.atomic_commit	= sun4i_writeback_atomic_commit,
};

static const struct drm_connector_funcs sun4i_writeback_connector_funcs = {
	.reset			= drm_atomic_helper_connector_reset,
	.fill_modes		= drm_helper_probe_single_connector_modes,
	.destroy		= drm_connector_cleanup,
	.atomic_duplicate_state	= drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state	= drm_atomic_helper_connector_destroy_state,
};

static bool sun4i_writeback_is_idle(struct sun4i_writeback *writeback)
{
	unsigned long flags;
	bool idle;

	spin_lock_irqsave(&writeback->lock, flags);
	idle = !writeback->armed && !writeback->running;
	spin_unlock_irqrestore(&writeback->lock, flags);

	return idle;
}

/*
 * The CRTC is about to stop, and its vblanks with it: let the last job end,
 * or nothing would signal it. That takes two frames at most.
 */
static void sun4i_writeback_encoder_disable(struct drm_encoder *encoder,
					    struct drm_atomic_commit *state)
{
	struct sun4i_writeback *writeback =
		container_of(encoder, struct sun4i_writeback, wb.encoder);
	unsigned int jobs;

	if (wait_event_timeout(writeback->idle,
			       sun4i_writeback_is_idle(writeback),
			       msecs_to_jiffies(200)))
		return;

	drm_err(encoder->dev, "Writeback timed out\n");

	spin_lock_irq(&writeback->lock);
	regmap_write(writeback->backend->engine.regs,
		     SUN4I_BACKEND_WBCTL_REG, 0);
	jobs = writeback->armed + writeback->running;
	writeback->armed = false;
	writeback->running = false;
	spin_unlock_irq(&writeback->lock);

	while (jobs--) {
		drm_writeback_signal_completion(&writeback->wb, -ETIMEDOUT);
		drm_crtc_vblank_put(writeback->crtc);
	}
}

static const struct drm_encoder_helper_funcs sun4i_writeback_encoder_funcs = {
	.atomic_disable	= sun4i_writeback_encoder_disable,
};

int sun4i_writeback_init(struct sun4i_backend *backend,
			 struct drm_device *drm, struct drm_crtc *crtc)
{
	struct sun4i_writeback *writeback;
	int ret;

	writeback = devm_kzalloc_obj(drm->dev, *writeback);
	if (!writeback)
		return -ENOMEM;

	writeback->backend = backend;
	writeback->crtc = crtc;
	spin_lock_init(&writeback->lock);
	init_waitqueue_head(&writeback->idle);
	drm_connector_helper_add(&writeback->wb.base,
				 &sun4i_writeback_helper_funcs);

	ret = drm_writeback_connector_init(drm, &writeback->wb,
					   &sun4i_writeback_connector_funcs,
					   &sun4i_writeback_encoder_funcs,
					   sun4i_writeback_formats,
					   ARRAY_SIZE(sun4i_writeback_formats),
					   drm_crtc_mask(crtc));
	if (ret)
		return ret;

	backend->writeback = writeback;

	return 0;
}
