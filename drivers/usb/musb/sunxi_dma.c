// SPDX-License-Identifier: GPL-2.0+
/*
 * DMA for the MUSB of the Allwinner F1C100s, in host mode
 *
 * The controller has one request line to the DMA engines of the SoC.
 * USB_EFR (VEND0) selects the endpoint and direction that drives it, so one
 * transfer runs at a time, and the others go by PIO. BUS_SEL stays 0: the
 * normal DMA reaches the FIFO over the bus like the CPU does, and the CPU
 * keeps its access to the FIFOs of the other endpoints. With BUS_SEL set the
 * dedicated DMA owns all of them.
 *
 * Only transfers of several full packets are worth a DMA transfer, and only
 * request mode 1 lets one run without an interrupt per packet:
 *
 * - IN: all full packets of a bulk URB but the last, see musb_host.c
 * - OUT: all full packets but the last. The end goes by PIO, as a short
 *   packet needs TXPKTRDY and the rules for a zero-length packet are there.
 *
 * The engine moves one word per request. Bursts of four words leave it
 * stuck, for every user of it, until the next reset of the SoC.
 *
 * It has four channels, which the audio codec and SPI need too. A transfer
 * that waits, for a device that sends nothing or takes nothing, would keep
 * one of them. After SUNXI_DMA_IDLE_MS without a byte moved it is stopped on
 * a packet boundary, and the rest of the URB goes by PIO.
 *
 * A stop is not free. The engine reads the source one more time when a
 * channel is stopped (see sun4i-dma.c), which for IN is the FIFO. So an IN
 * transfer is stopped only when the FIFO is empty and no packet can come, and
 * the FIFO is flushed after it.
 */

#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/dmaengine.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/sizes.h>
#include <linux/timer.h>

#include "musb_core.h"

#define SUNXI_MUSB_VEND0		0x0043
#define SUNXI_MUSB_VEND0_DRQ_SEL(n)	((n) << 1)
#define SUNXI_MUSB_INTRRX		0x0046

/* endpoints 1 to 3 have request lines */
#define SUNXI_DMA_EPS			3
/* the only packet size that was tested: bulk at high speed */
#define SUNXI_DMA_PACKET		512
/* below this, PIO is as fast */
#define SUNXI_DMA_MIN_LEN		(4 * SUNXI_DMA_PACKET)

/* a transfer that has not moved for this long gives its DMA channel back */
#define SUNXI_DMA_IDLE_MS		20
/* a packet of 512 bytes at high speed, with room to spare */
#define SUNXI_DMA_PACKET_US		30

#define SUNXI_DMA_RX			BIT(0)
#define SUNXI_DMA_TX			BIT(1)

static unsigned int sunxi_dma;
module_param(sunxi_dma, uint, 0444);
MODULE_PARM_DESC(sunxi_dma,
		 "F1C100s host mode: bulk transfers by DMA, 1 = receive, 2 = send, 3 = both");

/* how many transfers went by DMA, receive and send */
static unsigned int sunxi_dma_count[2];
module_param_array(sunxi_dma_count, uint, NULL, 0444);
/* how many of them were stopped because nothing moved */
static unsigned int sunxi_dma_idle[2];
module_param_array(sunxi_dma_idle, uint, NULL, 0444);

struct sunxi_dma_controller;

struct sunxi_dma_channel {
	struct dma_channel channel;
	struct sunxi_dma_controller *controller;
	struct musb_hw_ep *hw_ep;
	dma_cookie_t cookie;
	u32 len;
	bool is_tx;
	bool allocated;
};

struct sunxi_dma_controller {
	struct dma_controller controller;
	struct musb *musb;
	struct dma_chan *chan;
	/* the transfer that has the request line */
	struct sunxi_dma_channel *active;
	struct sunxi_dma_channel ep[2][SUNXI_DMA_EPS + 1];
	phys_addr_t base;
	struct timer_list idle;
	u32 idle_left;
};

/* USB_EFR counts TX 1, RX 1, TX 2, RX 2, ... */
static u8 sunxi_dma_drq_sel(u8 epnum, bool is_tx)
{
	return is_tx ? (epnum - 1) * 2 : epnum * 2 - 1;
}

/* Bytes that a running transfer still has to move */
static u32 sunxi_dma_left(struct sunxi_dma_channel *sc)
{
	struct dma_tx_state state;

	if (dmaengine_tx_status(sc->controller->chan, sc->cookie, &state) ==
	    DMA_COMPLETE)
		return 0;

	return state.residue;
}

/*
 * For a receive transfer that is still running. A short packet ends it from
 * outside: the engine then stands still on a packet boundary.
 */
u32 sunxi_dma_rx_left(struct dma_channel *channel)
{
	return sunxi_dma_left(channel->private_data);
}

/*
 * The interrupt of a packet that the caller takes from the FIFO now. The
 * register is cleared by writing ones, not by reading it.
 */
void sunxi_dma_rx_ack_irq(struct musb *musb, u8 epnum)
{
	writew(BIT(epnum), musb->mregs + SUNXI_MUSB_INTRRX);
}

static void sunxi_dma_callback(void *data)
{
	struct sunxi_dma_channel *sc = data;
	struct sunxi_dma_controller *controller = sc->controller;
	struct musb *musb = controller->musb;
	unsigned long flags;

	spin_lock_irqsave(&musb->lock, flags);

	/*
	 * Not for a transfer that was aborted after it had ended, nor for the
	 * one that was started after that.
	 */
	if (controller->active == sc &&
	    dmaengine_tx_status(controller->chan, sc->cookie, NULL) ==
	    DMA_COMPLETE) {
		controller->active = NULL;
		timer_delete(&controller->idle);
		sc->channel.actual_len = sc->len;
		sc->channel.status = MUSB_DMA_STATUS_FREE;
		musb_dma_completion(musb, sc->hw_ep->epnum, sc->is_tx);
	}

	spin_unlock_irqrestore(&musb->lock, flags);
}

static struct dma_channel *sunxi_dma_channel_allocate(struct dma_controller *c,
						      struct musb_hw_ep *hw_ep,
						      u8 is_tx)
{
	struct sunxi_dma_controller *controller =
		container_of(c, struct sunxi_dma_controller, controller);
	struct sunxi_dma_channel *sc;

	/* the gadget side passes USB_DIR_IN, and stays with PIO */
	if (!is_host_active(controller->musb))
		return NULL;
	if (hw_ep->epnum < 1 || hw_ep->epnum > SUNXI_DMA_EPS)
		return NULL;
	if (!(sunxi_dma & (is_tx ? SUNXI_DMA_TX : SUNXI_DMA_RX)))
		return NULL;

	sc = &controller->ep[!!is_tx][hw_ep->epnum];
	if (sc->allocated)
		return NULL;

	sc->controller = controller;
	sc->hw_ep = hw_ep;
	sc->is_tx = is_tx;
	sc->allocated = true;
	sc->channel.private_data = sc;
	sc->channel.status = MUSB_DMA_STATUS_FREE;
	sc->channel.max_len = SZ_64K;
	sc->channel.actual_len = 0;

	return &sc->channel;
}

static int sunxi_dma_channel_abort(struct dma_channel *channel);

static void sunxi_dma_channel_release(struct dma_channel *channel)
{
	struct sunxi_dma_channel *sc = channel->private_data;

	if (sc->controller->active == sc)
		sunxi_dma_channel_abort(channel);

	sc->allocated = false;
	channel->status = MUSB_DMA_STATUS_UNKNOWN;
	channel->actual_len = 0;
}

/*
 * Whether sunxi_dma_channel_program() will take this transfer. The caller
 * asks before it sets the DMA bits of the endpoint: an endpoint that asks for
 * DMA disturbs the transfer of another endpoint that is running.
 */
bool sunxi_dma_ready(struct dma_channel *channel, u16 packet_sz,
		     dma_addr_t dma_addr, u32 len)
{
	struct sunxi_dma_channel *sc = channel->private_data;

	if (sc->controller->active || packet_sz != SUNXI_DMA_PACKET ||
	    !IS_ALIGNED(dma_addr, 4) || !len)
		return false;

	if (sc->is_tx)
		len = rounddown(len - 1, packet_sz);
	else if (len % packet_sz)
		return false;

	return len >= SUNXI_DMA_MIN_LEN;
}

/* Returns 0 for a transfer that has to go by PIO */
static int sunxi_dma_channel_program(struct dma_channel *channel, u16 packet_sz,
				     u8 mode, dma_addr_t dma_addr, u32 len)
{
	struct sunxi_dma_channel *sc = channel->private_data;
	struct sunxi_dma_controller *controller = sc->controller;
	struct musb *musb = controller->musb;
	u8 epnum = sc->hw_ep->epnum;
	struct dma_slave_config config = {
		.src_addr_width = DMA_SLAVE_BUSWIDTH_4_BYTES,
		.dst_addr_width = DMA_SLAVE_BUSWIDTH_4_BYTES,
		.src_maxburst = 1,
		.dst_maxburst = 1,
	};
	struct dma_async_tx_descriptor *desc;
	enum dma_transfer_direction dir;
	phys_addr_t fifo;

	if (!mode || !sunxi_dma_ready(channel, packet_sz, dma_addr, len))
		return 0;

	if (sc->is_tx)
		len = rounddown(len - 1, packet_sz);

	fifo = controller->base + musb->io.fifo_offset(epnum);
	if (sc->is_tx) {
		dir = DMA_MEM_TO_DEV;
		config.dst_addr = fifo;
	} else {
		dir = DMA_DEV_TO_MEM;
		config.src_addr = fifo;
	}
	config.direction = dir;
	if (dmaengine_slave_config(controller->chan, &config))
		return 0;

	desc = dmaengine_prep_slave_single(controller->chan, dma_addr, len, dir,
					   DMA_PREP_INTERRUPT | DMA_CTRL_ACK);
	if (!desc)
		return 0;
	desc->callback = sunxi_dma_callback;
	desc->callback_param = sc;

	writeb(SUNXI_MUSB_VEND0_DRQ_SEL(sunxi_dma_drq_sel(epnum, sc->is_tx)),
	       musb->mregs + SUNXI_MUSB_VEND0);

	sc->len = len;
	channel->actual_len = 0;
	channel->status = MUSB_DMA_STATUS_BUSY;
	controller->active = sc;
	sunxi_dma_count[sc->is_tx]++;

	sc->cookie = dmaengine_submit(desc);
	dma_async_issue_pending(controller->chan);

	controller->idle_left = len;
	mod_timer(&controller->idle,
		  jiffies + msecs_to_jiffies(SUNXI_DMA_IDLE_MS) + 1);

	return 1;
}

/*
 * Stops a running transfer and says in actual_len how far it came: for IN,
 * the bytes in memory; for OUT, the bytes that have left the FIFO.
 */
static int sunxi_dma_channel_abort(struct dma_channel *channel)
{
	struct sunxi_dma_channel *sc = channel->private_data;
	struct sunxi_dma_controller *controller = sc->controller;
	struct musb *musb = controller->musb;
	void __iomem *epio = sc->hw_ep->regs;
	u32 done;
	u16 csr;

	/* the core may have changed the status to an abort one already */
	if (controller->active != sc)
		return 0;

	musb_ep_select(musb->mregs, sc->hw_ep->epnum);

	/* take the request away first, the engine then stops between words */
	if (sc->is_tx) {
		csr = musb_readw(epio, MUSB_TXCSR);
		csr &= ~(MUSB_TXCSR_AUTOSET | MUSB_TXCSR_DMAENAB |
			 MUSB_TXCSR_TXPKTRDY);
		csr |= MUSB_TXCSR_H_WZC_BITS;
		musb_writew(epio, MUSB_TXCSR, csr);
		csr &= ~MUSB_TXCSR_DMAMODE;
		musb_writew(epio, MUSB_TXCSR, csr);
	} else {
		/*
		 * The high byte only: REQPKT is in the low one, and the
		 * controller changes it on its own.
		 */
		musb_writeb(epio, MUSB_RXCSR + 1, 0);
	}

	done = sc->len - sunxi_dma_left(sc);
	dmaengine_terminate_async(controller->chan);
	controller->active = NULL;
	timer_delete(&controller->idle);

	/*
	 * A channel that is stopped reads its device one more time, see
	 * sun4i_dma_scrub_ndma_pchan(). That read finds the FIFO empty, or
	 * with a packet that nobody wants any more, and the flush puts the
	 * FIFO right after it. It also takes back a request for a packet:
	 * who goes on with the URB asks again.
	 */
	if (!sc->is_tx)
		musb_writew(epio, MUSB_RXCSR,
			    MUSB_RXCSR_H_WZC_BITS | MUSB_RXCSR_FLUSHFIFO);

	if (sc->is_tx) {
		csr = musb_readw(epio, MUSB_TXCSR);
		if (done % SUNXI_DMA_PACKET) {
			/*
			 * Part of a packet is in the FIFO. FIFONOTEMPTY does
			 * not show it and FLUSHFIFO alone leaves it there: the
			 * endpoint then sends nothing more, and a packet that
			 * is loaded behind it runs over the end of the FIFO,
			 * into the FIFO of the neighbour. FLUSHFIFO together
			 * with TXPKTRDY takes back a packet that is being
			 * loaded.
			 */
			musb_writew(epio, MUSB_TXCSR, csr |
				    MUSB_TXCSR_H_WZC_BITS | MUSB_TXCSR_FLUSHFIFO |
				    MUSB_TXCSR_TXPKTRDY);
			musb_writew(musb->mregs, MUSB_INTRTX,
				    BIT(sc->hw_ep->epnum));
		} else if (done && (csr & (MUSB_TXCSR_TXPKTRDY |
					   MUSB_TXCSR_FIFONOTEMPTY))) {
			/* a full packet that is still in the FIFO was not sent */
			done -= SUNXI_DMA_PACKET;
		}
		done = rounddown(done, SUNXI_DMA_PACKET);
	}

	channel->actual_len = done;
	channel->status = MUSB_DMA_STATUS_FREE;

	return 0;
}

/*
 * A short packet has ended a receive transfer: the engine stands still on a
 * packet boundary, with that packet in the FIFO. Takes the request away and
 * says in actual_len how far the engine came. The engine is stopped when the
 * channel is released, which the caller does after it has read the packet:
 * the stop empties the FIFO.
 */
void sunxi_dma_rx_hold(struct dma_channel *channel)
{
	struct sunxi_dma_channel *sc = channel->private_data;
	struct sunxi_dma_controller *controller = sc->controller;
	struct musb *musb = controller->musb;

	if (controller->active != sc)
		return;

	musb_ep_select(musb->mregs, sc->hw_ep->epnum);
	musb_writeb(sc->hw_ep->regs, MUSB_RXCSR + 1, 0);
	timer_delete(&controller->idle);

	channel->actual_len = sc->len - sunxi_dma_left(sc);
	channel->status = MUSB_DMA_STATUS_FREE;
}

/*
 * Stops a transfer that does not move, if the engine stands on a packet
 * boundary. The request goes away first; a word that is on its way then still
 * arrives. False for a transfer that is complete or in the middle of a packet:
 * it goes on.
 */
bool sunxi_dma_stop_idle(struct dma_channel *channel)
{
	struct sunxi_dma_channel *sc = channel->private_data;
	struct sunxi_dma_controller *controller = sc->controller;
	struct musb *musb = controller->musb;
	void __iomem *epio = sc->hw_ep->regs;
	bool moved = false;
	u16 csr;
	u32 left;

	if (controller->active != sc)
		return false;

	musb_ep_select(musb->mregs, sc->hw_ep->epnum);
	if (sc->is_tx) {
		csr = musb_readw(epio, MUSB_TXCSR);
		csr &= ~MUSB_TXCSR_TXPKTRDY;
		csr |= MUSB_TXCSR_H_WZC_BITS;
		musb_writew(epio, MUSB_TXCSR, csr & ~MUSB_TXCSR_DMAENAB);
		udelay(2);
	} else {
		/*
		 * The stop reads the FIFO and flushes it: no packet may be
		 * in it, and none may come. Ask for no more, and give a
		 * packet that is on its way the time to arrive.
		 */
		csr = musb_readw(epio, MUSB_RXCSR);
		musb_writew(epio, MUSB_RXCSR, (csr | MUSB_RXCSR_H_WZC_BITS) &
			    ~(MUSB_RXCSR_H_REQPKT | MUSB_RXCSR_H_AUTOREQ));
		udelay(SUNXI_DMA_PACKET_US);
		moved = musb_readw(epio, MUSB_RXCSR) & MUSB_RXCSR_RXPKTRDY;
	}

	left = sunxi_dma_left(sc);
	if (!left || left != controller->idle_left || moved ||
	    (sc->len - left) % SUNXI_DMA_PACKET) {
		if (sc->is_tx) {
			musb_writew(epio, MUSB_TXCSR, csr);
			return false;
		}

		/* it moves after all: ask again, unless a packet is there */
		musb_writeb(epio, MUSB_RXCSR + 1, csr >> 8);
		if (!(musb_readw(epio, MUSB_RXCSR) &
		      (MUSB_RXCSR_RXPKTRDY | MUSB_RXCSR_H_REQPKT)))
			musb_writew(epio, MUSB_RXCSR, (csr & 0xff00) |
				    MUSB_RXCSR_H_WZC_BITS |
				    MUSB_RXCSR_H_REQPKT);
		return false;
	}

	sunxi_dma_idle[sc->is_tx]++;
	sunxi_dma_channel_abort(channel);

	return true;
}

static void sunxi_dma_idle_timer(struct timer_list *t)
{
	struct sunxi_dma_controller *controller =
		timer_container_of(controller, t, idle);
	struct musb *musb = controller->musb;
	struct sunxi_dma_channel *sc;
	unsigned long flags;
	u32 left;

	spin_lock_irqsave(&musb->lock, flags);

	sc = controller->active;
	left = sc ? sunxi_dma_left(sc) : 0;
	if (left) {
		bool idle = left == controller->idle_left;

		/*
		 * Look again later, also at one that does not move: it stays
		 * if it stands in the middle of a packet. A stop, and a new
		 * transfer after it, set the timer themselves.
		 */
		controller->idle_left = left;
		mod_timer(&controller->idle,
			  jiffies + msecs_to_jiffies(SUNXI_DMA_IDLE_MS) + 1);
		if (idle)
			musb_host_dma_idle(musb, sc->hw_ep->epnum, sc->is_tx);
	}

	spin_unlock_irqrestore(&musb->lock, flags);
}

void sunxi_dma_controller_destroy(struct dma_controller *c)
{
	struct sunxi_dma_controller *controller =
		container_of(c, struct sunxi_dma_controller, controller);

	timer_delete_sync(&controller->idle);
	dmaengine_terminate_sync(controller->chan);
	dma_release_channel(controller->chan);
	kfree(controller);
}
EXPORT_SYMBOL_GPL(sunxi_dma_controller_destroy);

struct dma_controller *sunxi_dma_controller_create(struct musb *musb,
						   void __iomem *base)
{
	struct platform_device *pdev = to_platform_device(musb->controller);
	struct sunxi_dma_controller *controller;
	struct resource *res;
	int ret;

	if (!sunxi_dma)
		return NULL;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res)
		return NULL;

	controller = kzalloc_obj(*controller);
	if (!controller)
		return NULL;

	/* only the F1C100s has the channel in its device tree */
	controller->chan = dma_request_chan(musb->controller, "rx-tx");
	if (IS_ERR(controller->chan)) {
		ret = PTR_ERR(controller->chan);
		kfree(controller);
		if (ret == -EPROBE_DEFER)
			return ERR_PTR(ret);
		dev_info(musb->controller, "no DMA channel (%d), using PIO\n",
			 ret);
		return NULL;
	}

	controller->musb = musb;
	controller->base = res->start;
	timer_setup(&controller->idle, sunxi_dma_idle_timer, 0);
	controller->controller.channel_alloc = sunxi_dma_channel_allocate;
	controller->controller.channel_release = sunxi_dma_channel_release;
	controller->controller.channel_program = sunxi_dma_channel_program;
	controller->controller.channel_abort = sunxi_dma_channel_abort;

	dev_info(musb->controller, "DMA in host mode:%s%s\n",
		 sunxi_dma & SUNXI_DMA_RX ? " receive" : "",
		 sunxi_dma & SUNXI_DMA_TX ? " send" : "");

	return &controller->controller;
}
EXPORT_SYMBOL_GPL(sunxi_dma_controller_create);
