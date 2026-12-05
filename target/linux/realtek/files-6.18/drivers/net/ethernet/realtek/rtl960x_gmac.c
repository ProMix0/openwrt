// SPDX-License-Identifier: GPL-2.0-only
/* Realtek RTL960X ethernet driver */

#include <linux/bitfield.h>
#include <linux/cleanup.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/reset.h>
#include <linux/timer.h>
#include <net/page_pool/helpers.h>

#include "rtl960x_gmac.h"

#define RTL9607C_IO_CMD_CONFIG							\
	(IO_CMD_MAX_DMA_128B |						\
	 IO_CMD_EN_EARLY_TX |						\
	 FIELD_PREP(IO_CMD_RX_INT_TRIG_L, IO_CMD_RX_INT_4PKTS) |	\
	 FIELD_PREP(IO_CMD_RX_FIFO_THRESH, IO_CMD_RX_FIFO_64B) |	\
	 FIELD_PREP(IO_CMD_RX_PKT_TMR_L, IO_CMD_RX_PKT_TMR_4TU) |	\
	 FIELD_PREP(IO_CMD_TX_INT_TRIG_L, IO_CMD_TX_INT_28PKTS) |	\
	 FIELD_PREP(IO_CMD_TX_FIFO_THRESH, IO_CMD_TX_FIFO_THRESH_1024B) | \
	 FIELD_PREP(IO_CMD_TX_PKT_TMR, IO_CMD_TX_PKT_TMR_7TU) |		\
	 FIELD_PREP(IO_CMD_INI_TMR_SEL, IO_CMD_INI_TMR_SEL_3) |		\
	 IO_CMD_SHORT_DES_FMT)

#define RTL9607C_IO_CMD1_CONFIG							\
	(FIELD_PREP(IO_CMD1_DESC_FMT_EXTRA, IO_CMD1_DESC_FMT_APOLLO) | \
	 IO_CMD1_RX_RING1)

/* Datapath sizing */
#define RX_RING_SIZE		1024	/* must be a power of two, from 16 to 4096 */
#define TX_RING_SIZE		2048
#define RX_BUF_SIZE		1600
#define RX_SHIFT		2	/* HW writes the frame at buf + 2 bytes */
#define RX_MAX_FRAME_LEN	(RX_BUF_SIZE - RX_SHIFT)
#define TX_MIN_LEN		ETH_ZLEN

/*
 * The RX DMA buffer starts RX_DATA_OFF into a 2048-byte page pool fragment so
 * the HW-written frame (at +RX_SHIFT) leaves the IP header 16-byte aligned,
 * exactly as the old netdev_alloc_skb headroom did.
 */
#define RX_FRAG_SIZE		2048
// TODO consider dynamic offset, respecting kernel requested headroom?
#define RX_DATA_OFF		NET_SKB_PAD	/* fragment start of the DMA buffer */
#define RX_HEADROOM		(RX_DATA_OFF + RX_SHIFT)	/* skb_reserve to reach data */
#define RX_PPOOL_SIZE	\
	(DIV_ROUND_UP(RX_RING_SIZE, PAGE_SIZE / RX_FRAG_SIZE) + 8)
/* SW failure backstop if a TX completion interrupt is missed. */
#define TX_TIMER_DELAY		msecs_to_jiffies(10)

#define RTL960X_GMAC_REGS_DUMP_LEN	0x100

struct rtl960x_gmac {
	struct net_device *dev;
	struct device *dma_dev;
	struct regmap *map16;
	struct regmap *map32;
	int irq;
	struct napi_struct napi;
	struct reset_control *gmac_rst;

	/* RX ring */
	struct rtl960x_rx_desc *rx_ring;	/* RX_RING_SIZE entries */
	dma_addr_t rx_ring_dma;
	struct page_pool *rx_pool;
	// TODO make it an array of structs, not two arrays
	struct page *rx_page[RX_RING_SIZE];
	unsigned int rx_off[RX_RING_SIZE];
	u32 rx_head;

	/* TX ring */
	struct rtl960x_tx_desc *tx_ring;	/* TX_RING_SIZE entries */
	dma_addr_t tx_ring_dma;
	struct sk_buff *tx_skb[TX_RING_SIZE];
	u32 tx_head;			/* next slot to fill */
	u32 tx_tail;			/* next slot to reclaim */
	spinlock_t tx_lock;		/* protects tx_head/tx_tail and the ring */
	struct timer_list tx_timer;	/* TX completion failure backstop */
};

/*
 * Standard MMIO accessors do not swap values on this target, so keep the
 * regmap-MMIO default to preserve the previous raw access semantics.
 */
static const struct regmap_config rtl960x_gmac_regmap16_config = {
	.name = "16-bit",
	.reg_bits = 32,
	.val_bits = 16,
	.reg_stride = 2,
};

static const struct regmap_config rtl960x_gmac_regmap32_config = {
	.name = "32-bit",
	.reg_bits = 32,
	.val_bits = 32,
	.reg_stride = 4,
};

static void rtl960x_gmac_stop_hw(struct rtl960x_gmac *priv)
{
	regmap_write(priv->map32, GMAC_IO_CMD, 0);
	regmap_write(priv->map32, GMAC_IO_CMD1, 0);
	regmap_write(priv->map16, GMAC_IMR, 0);
	regmap_write(priv->map32, GMAC_IMR0, 0);
	regmap_write(priv->map16, GMAC_ISR, 0xffff);
	regmap_write(priv->map32, GMAC_ISR1, 0xffffffff);
	usleep_range(10, 20);
}

static void rtl960x_gmac_set_hwaddr(struct rtl960x_gmac *priv)
{
	const u8 *a = priv->dev->dev_addr;

	regmap_write(priv->map32, GMAC_IDR0,
		     (a[0] << 24) | (a[1] << 16) | (a[2] << 8) | a[3]);
	regmap_write(priv->map32, GMAC_IDR4, (a[4] << 24) | (a[5] << 16));
}

static void rtl960x_gmac_set_rx_mode(struct net_device *dev)
{
	u32 rcr = RCR_ACCEPT_BROADCAST | RCR_ACCEPT_MYPHYS;
	struct rtl960x_gmac *priv = netdev_priv(dev);
	u32 mar = 0;

	/*
	 * The driver does not advertise IFF_UNICAST_FLT, so DSA keeps an
	 * attached conduit promiscuous while user ports may use other MACs.
	 */
	if (dev->flags & IFF_PROMISC)
		rcr |= RCR_ACCEPT_ALLPHYS;

	if ((dev->flags & (IFF_PROMISC | IFF_ALLMULTI)) ||
	    !netdev_mc_empty(dev)) {
		rcr |= RCR_ACCEPT_MULTICAST;
		mar = ~0U;
	}

	regmap_write(priv->map32, GMAC_MAR0, mar);
	regmap_write(priv->map32, GMAC_MAR4, mar);
	regmap_write(priv->map32, GMAC_RCR, rcr);
}

static void rtl960x_gmac_free_rx(struct rtl960x_gmac *priv)
{
	int i;

	/*
	 * Direct puts are safe here: every caller runs with the HW stopped and
	 * NAPI disabled, so this context is the pool's sole consumer.
	 */
	for (i = 0; i < RX_RING_SIZE; i++) {
		if (!priv->rx_page[i])
			continue;
		page_pool_put_full_page(priv->rx_pool, priv->rx_page[i], true);
		priv->rx_page[i] = NULL;
	}
}

static int rtl960x_gmac_init_rings(struct rtl960x_gmac *priv)
{
	int i;

	/* One fragment must hold the buffer offset, the HW write window and
	 * the skb header area built on top of it.
	 */
	BUILD_BUG_ON(RX_DATA_OFF + RX_BUF_SIZE +
		     SKB_DATA_ALIGN(sizeof(struct skb_shared_info)) > RX_FRAG_SIZE);

	BUILD_BUG_ON(!IS_ALIGNED(RX_DATA_OFF + RX_SHIFT + ETH_HLEN, 16));

	/* Populate RX ring with page pool fragments; HW owns each filled descriptor. */
	for (i = 0; i < RX_RING_SIZE; i++) {
		struct rtl960x_rx_desc *d = &priv->rx_ring[i];
		struct page *page;
		unsigned int off;

		page = page_pool_dev_alloc_frag(priv->rx_pool, &off, RX_FRAG_SIZE);
		if (!page)
			goto err_free_rx_bufs;

		priv->rx_page[i] = page;
		priv->rx_off[i] = off;
		d->addr = page_pool_get_dma_addr(page) + off + RX_DATA_OFF;
		d->opts2 = 0;
		d->opts3 = 0;
		d->opts1 = DESC_OWN | FIELD_PREP(DESC_LEN_MASK, RX_BUF_SIZE);
	}
	priv->rx_ring[RX_RING_SIZE - 1].opts1 |= DESC_EOR;

	/* TX ring starts idle (CPU-owned); only EOR is preset on the last. */
	for (i = 0; i < TX_RING_SIZE; i++) {
		struct rtl960x_tx_desc *d = &priv->tx_ring[i];

		d->addr = 0;
		d->opts2 = 0;
		d->opts3 = 0;
		d->opts4 = 0;
		d->opts1 = 0;
	}
	priv->tx_ring[TX_RING_SIZE - 1].opts1 |= DESC_EOR;

	priv->rx_head = 0;
	priv->tx_head = 0;
	priv->tx_tail = 0;
	dma_wmb();

	return 0;

err_free_rx_bufs:
	rtl960x_gmac_free_rx(priv);
	return -ENOMEM;
}

static void rtl960x_gmac_init_hw(struct rtl960x_gmac *priv)
{
	u32 rx_size_mask = RX_RING_SIZE - 1;
	u16 rx_size_l, threshold_on_l, threshold_off_l;
	u8 rx_size_h, threshold_on_h, threshold_off_h;

	rtl960x_gmac_stop_hw(priv);

	/*
	 * Keep RXJUMBO set like the vendor driver always does; the accept
	 * cutoff with the bit cleared is unvalidated on this hardware, and
	 * oversize frames are dropped by the FS|LS + length check in the
	 * RX path anyway.
	 */
	regmap_write(priv->map32, GMAC_CMD, CMD_RXCHKSUM | CMD_RXJUMBO);
	regmap_write(priv->map32, GMAC_TCR, TCR_CONFIG);
	regmap_update_bits(priv->map32, GMAC_CFG, CFG_RFIFO_SIZE,
			   FIELD_PREP(CFG_RFIFO_SIZE, CFG_RFIFO_SIZE_2KB));

	/* CPUTAGCR_EN_RX bit of GMAC_CPUTAGCR register and TX_OPTS2_CPUTAG of
	 * TX field descriptor make the CPU NIC itself handle the cpu tag frames,
	 * from removing on switch->CPU and adding on CPU->switch respectively.
	 * That is not needed as NET_DSA_TAG_RTL8_4AP now handles it.
	 */
	regmap_write(priv->map32, GMAC_CPUTAGCR, 0);
	regmap_write(priv->map32, GMAC_CPUTAG1CR, 0);

	/* Program the RX/TX ring bases. */
	regmap_write(priv->map32, GMAC_RXFDP, priv->rx_ring_dma);

	/* Very cursed but it is how the register is laid out for the 1st rx ring */
	rx_size_h = (rx_size_mask & 0xf00) >> 8;
	rx_size_l = rx_size_mask & 0xff;
	regmap_write(priv->map32, GMAC_RXCDO_AND_SIZE,
		     FIELD_PREP(GMAC_RX_SIZE_L_MASK, rx_size_l) |
		     FIELD_PREP(GMAC_RX_SIZE_H_MASK, rx_size_h));

	threshold_on_h = (RX_FC_ASSERT_THRES_VAL & 0xf00) >> 8;
	threshold_on_l = RX_FC_ASSERT_THRES_VAL & 0xff;
	threshold_off_h = (RX_FC_DEASSERT_THRES_VAL & 0xf00) >> 8;
	threshold_off_l = RX_FC_DEASSERT_THRES_VAL & 0xff;
	regmap_write(priv->map32, GMAC_RXCPU_DES_NUM,
		     FIELD_PREP(GMAC_RX_DESC_NUM_L_MASK, rx_size_l) |
		     FIELD_PREP(GMAC_FC_ASSERT_THRES_L_MASK, threshold_on_l) |
		     FIELD_PREP(GMAC_FC_DEASSERT_THRES_L_MASK, threshold_off_l) |
		     FIELD_PREP(GMAC_RX_DESC_NUM_H_MASK, rx_size_h) |
		     FIELD_PREP(GMAC_FC_ASSERT_THRES_H_MASK, threshold_on_h));

	regmap_update_bits(priv->map32, GMAC_RX_PSE_DES_THRES_H,
			   GMAC_FC_DEASSERT_THRES_H_MASK,
			   FIELD_PREP(GMAC_FC_DEASSERT_THRES_H_MASK, threshold_off_h));

	regmap_write(priv->map32, GMAC_TXFDP1, priv->tx_ring_dma);
	regmap_write(priv->map16, GMAC_TXCDO1, 0);

	rtl960x_gmac_set_hwaddr(priv);
	rtl960x_gmac_set_rx_mode(priv->dev);

	/* Enable the datapath. */
	regmap_write(priv->map32, GMAC_IO_CMD1, RTL9607C_IO_CMD1_CONFIG);
	regmap_write(priv->map32, GMAC_IO_CMD, RTL9607C_IO_CMD_CONFIG |
		     IO_CMD_RX_ENABLE | IO_CMD_TX_ENABLE);

	/* Clear and unmask RX + TX-completion interrupts. */
	regmap_write(priv->map16, GMAC_ISR, 0xffff);
	regmap_write(priv->map32, GMAC_ISR1, 0xffffffff);
	regmap_write(priv->map16, GMAC_IMR, INTR_NAPI);
}

static void rtl960x_gmac_mask_irqs(struct rtl960x_gmac *priv)
{
	regmap_clear_bits(priv->map16, GMAC_IMR, INTR_NAPI);
}

static void rtl960x_gmac_unmask_irqs(struct rtl960x_gmac *priv)
{
	regmap_set_bits(priv->map16, GMAC_IMR, INTR_NAPI);
}

static int rtl960x_gmac_rx(struct rtl960x_gmac *priv, int budget)
{
	struct net_device *dev = priv->dev;
	int done = 0;

	while (done < budget) {
		struct rtl960x_rx_desc *d = &priv->rx_ring[priv->rx_head];
		bool last = (priv->rx_head == RX_RING_SIZE - 1);
		struct page *page, *new_page;
		unsigned int off, new_off;
		struct sk_buff *skb;
		u32 opts1;
		int len;

		opts1 = d->opts1;
		if (opts1 & DESC_OWN)		/* still owned by HW */
			break;
		dma_rmb();

		/*
		 * This single-buffer datapath only handles whole frames: each
		 * descriptor must be both the first and last segment and carry a
		 * sane length. The bound applies to the raw descriptor length --
		 * that is what the hardware wrote at buf + RX_SHIFT -- before any
		 * FCS adjustment. Reject anything else and rearm the same buffer.
		 * Note no pool allocation happens on this error path -- the
		 * replacement fragment is taken only once the frame is known
		 * good, so runts, oversize and multi-segment descriptors reuse
		 * the existing buffer as-is.
		 */
		len = FIELD_GET(DESC_LEN_MASK, opts1);
		if ((opts1 & (DESC_FS | DESC_LS)) != (DESC_FS | DESC_LS) ||
		    len < ETH_ZLEN + ETH_FCS_LEN || len > RX_MAX_FRAME_LEN) {
			dev->stats.rx_errors++;
			goto rearm;
		}

		len -= ETH_FCS_LEN;

// TODO copy to new skb if packet is small
		/*
		 * Avoid complex error handling by allocating the replacement
		 * fragment before consuming the received page: on any failure
		 * below the slot keeps working with what it already holds.
		 */
		new_page = page_pool_dev_alloc_frag(priv->rx_pool, &new_off,
						    RX_FRAG_SIZE);
		if (!new_page) {
			dev->stats.rx_dropped++;
			goto rearm;
		}

		page = priv->rx_page[priv->rx_head];
		off = priv->rx_off[priv->rx_head];
		page_pool_dma_sync_for_cpu(priv->rx_pool, page, off,
					   RX_FRAG_SIZE);

		skb = napi_build_skb(page_address(page) + off, RX_FRAG_SIZE);
		if (unlikely(!skb)) {
			/*
			 * The page was just synced for the CPU, so it must not
			 * go back to HW armed; the pool put syncs it for the
			 * device instead. Keep the fresh fragment in the slot.
			 */
			page_pool_put_full_page(priv->rx_pool, page, true);
			priv->rx_page[priv->rx_head] = new_page;
			priv->rx_off[priv->rx_head] = new_off;
			// TODO consider using helpers for page to addr and addr to page
			d->addr = page_pool_get_dma_addr(new_page) + new_off + RX_DATA_OFF;
			dev->stats.rx_dropped++;
			goto rearm;
		}

		skb_reserve(skb, RX_HEADROOM);	/* data == HW write position */
		skb_put(skb, len);
		skb_mark_for_recycle(skb);
		skb->protocol = eth_type_trans(skb, dev);
		dev->stats.rx_packets++;
		dev->stats.rx_bytes += len;
		napi_gro_receive(&priv->napi, skb);	/* page owned by the stack */

		priv->rx_page[priv->rx_head] = new_page;
		priv->rx_off[priv->rx_head] = new_off;
		d->addr = page_pool_get_dma_addr(new_page) + new_off + RX_DATA_OFF;

rearm:
		dma_wmb();
		d->opts1 = DESC_OWN | FIELD_PREP(DESC_LEN_MASK, RX_BUF_SIZE) |
			   (last ? DESC_EOR : 0);

		priv->rx_head = (priv->rx_head + 1) % RX_RING_SIZE;
		done++;
	}

	return done;
}

/* Reclaim TX descriptors the HW has finished with. Caller holds tx_lock. */
static void rtl960x_gmac_tx_reclaim(struct rtl960x_gmac *priv)
{
	while (priv->tx_tail != priv->tx_head) {
		struct rtl960x_tx_desc *d = &priv->tx_ring[priv->tx_tail];
		struct sk_buff *skb;

		if (d->opts1 & DESC_OWN)
			break;

		skb = priv->tx_skb[priv->tx_tail];
		if (skb) {
			dma_unmap_single(priv->dma_dev, d->addr, skb->len,
					 DMA_TO_DEVICE);
			priv->dev->stats.tx_packets++;
			priv->dev->stats.tx_bytes += skb->len;
			dev_consume_skb_any(skb);
			priv->tx_skb[priv->tx_tail] = NULL;
		}
		priv->tx_tail = (priv->tx_tail + 1) % TX_RING_SIZE;
	}
}

static int rtl960x_gmac_poll(struct napi_struct *napi, int budget)
{
	struct rtl960x_gmac *priv = container_of(napi, struct rtl960x_gmac, napi);
	int done;

	/* Reclaim finished TX descriptors and wake the queue if it had filled. */
	spin_lock(&priv->tx_lock);
	rtl960x_gmac_tx_reclaim(priv);
	if (priv->tx_tail != priv->tx_head)
		mod_timer(&priv->tx_timer, jiffies + TX_TIMER_DELAY);
	else
		timer_delete(&priv->tx_timer);
	if (netif_queue_stopped(priv->dev) &&
	    (priv->tx_head + 1) % TX_RING_SIZE != priv->tx_tail)
		netif_wake_queue(priv->dev);
	spin_unlock(&priv->tx_lock);

	done = rtl960x_gmac_rx(priv, budget);

	if (done < budget && napi_complete_done(napi, done))
		rtl960x_gmac_unmask_irqs(priv);

	return done;
}

static irqreturn_t rtl960x_gmac_isr(int irq, void *dev_id)
{
	struct rtl960x_gmac *priv = dev_id;
	unsigned int status = 0;

	regmap_read(priv->map16, GMAC_ISR, &status);
	status &= INTR_NAPI;

	if (!status)
		return IRQ_NONE;

	regmap_write(priv->map16, GMAC_ISR, status);

	rtl960x_gmac_mask_irqs(priv);
	napi_schedule_irqoff(&priv->napi);

	return IRQ_HANDLED;
}

/*
 * Failure backstop for TX completions not reclaimed through the hardware TOK
 * path. Scheduling the combined NAPI is idempotent.
 */
static void rtl960x_gmac_tx_timer(struct timer_list *t)
{
	struct rtl960x_gmac *priv = timer_container_of(priv, t, tx_timer);

	napi_schedule(&priv->napi);
}

static netdev_tx_t rtl960x_gmac_start_xmit(struct sk_buff *skb,
					   struct net_device *dev)
{
	struct rtl960x_gmac *priv = netdev_priv(dev);
	struct rtl960x_tx_desc *d;
	bool tx_empty, last;
	u32 opts1, next;
	dma_addr_t dma;
	int len;

	scoped_guard(spinlock, &priv->tx_lock) {
		rtl960x_gmac_tx_reclaim(priv);

		next = (priv->tx_head + 1) % TX_RING_SIZE;
		if (next == priv->tx_tail) {
			/*
			 * Ring full: stop the queue and ask the stack to requeue. The
			 * skb must stay pristine here -- it is retried as-is, so the DSA
			 * trailer (pulled off below) must not be removed before we know
			 * the frame is actually going on the ring.
			 */
			netif_stop_queue(dev);
			return NETDEV_TX_BUSY;
		}

		if (skb_put_padto(skb, TX_MIN_LEN))
			return NETDEV_TX_OK;	/* skb freed by skb_put_padto */
		len = skb->len;

		dma = dma_map_single(priv->dma_dev, skb->data, len, DMA_TO_DEVICE);
		if (dma_mapping_error(priv->dma_dev, dma)) {
			dev->stats.tx_dropped++;
			dev_kfree_skb_any(skb);
			return NETDEV_TX_OK;
		}

		tx_empty = priv->tx_tail == priv->tx_head;

		last = (priv->tx_head == TX_RING_SIZE - 1);
		d = &priv->tx_ring[priv->tx_head];
		priv->tx_skb[priv->tx_head] = skb;
		d->addr = dma;
		d->opts4 = 0;
		opts1 = DESC_OWN | DESC_FS | DESC_LS | TX_DESC_CRC |
			FIELD_PREP(DESC_LEN_MASK, len) | (last ? DESC_EOR : 0);
		dma_wmb();
		d->opts1 = opts1;
		dma_wmb();

		priv->tx_head = next;
		if (tx_empty)
			mod_timer(&priv->tx_timer, jiffies + TX_TIMER_DELAY);

		/* No room for one more frame: stop now, NAPI wakes us on TX reclaim. */
		if ((next + 1) % TX_RING_SIZE == priv->tx_tail)
			netif_stop_queue(dev);

		/* TX_POLL is a command bit; write it even if it already reads as set. */
		regmap_write_bits(priv->map32, GMAC_IO_CMD, IO_CMD_TX_POLL,
				  IO_CMD_TX_POLL);
	}

	return NETDEV_TX_OK;
}

static void rtl960x_gmac_free_tx(struct rtl960x_gmac *priv)
{
	int i;

	for (i = 0; i < TX_RING_SIZE; i++) {
		struct rtl960x_tx_desc *d = &priv->tx_ring[i];

		if (!priv->tx_skb[i])
			continue;
		dma_unmap_single(priv->dma_dev, d->addr, priv->tx_skb[i]->len,
				 DMA_TO_DEVICE);
		dev_kfree_skb(priv->tx_skb[i]);
		priv->tx_skb[i] = NULL;
	}
}

static int rtl960x_gmac_open(struct net_device *dev)
{
	struct rtl960x_gmac *priv = netdev_priv(dev);
	int ret;

	ret = rtl960x_gmac_init_rings(priv);
	if (ret)
		return ret;

	ret = request_irq(priv->irq, rtl960x_gmac_isr, 0, dev->name, priv);
	if (ret) {
		netdev_err(dev, "failed to request irq %d: %d\n", priv->irq, ret);
		goto err_free_rx;
	}

	napi_enable(&priv->napi);
	rtl960x_gmac_init_hw(priv);

	netif_start_queue(dev);
	/*
	 * The conduit is wired to the switch CPU port over a fixed link, so it
	 * has no link state of its own -- the user ports carry it. Force the
	 * carrier on so the stack will pass traffic.
	 */
	netif_carrier_on(dev);

	netdev_info(dev, "datapath up (RX ring %d, TX ring %d)\n",
		    RX_RING_SIZE, TX_RING_SIZE);

	return 0;

err_free_rx:
	rtl960x_gmac_free_rx(priv);
	return ret;
}

static int rtl960x_gmac_stop(struct net_device *dev)
{
	struct rtl960x_gmac *priv = netdev_priv(dev);

	netif_stop_queue(dev);
	netif_carrier_off(dev);

	rtl960x_gmac_stop_hw(priv);

	napi_disable(&priv->napi);
	timer_delete_sync(&priv->tx_timer);
	free_irq(priv->irq, priv);

	rtl960x_gmac_free_tx(priv);
	rtl960x_gmac_free_rx(priv);

	return 0;
}

static int rtl960x_gmac_set_mac_address(struct net_device *dev, void *p)
{
	struct rtl960x_gmac *priv = netdev_priv(dev);
	int ret;

	ret = eth_mac_addr(dev, p);
	if (ret)
		return ret;

	if (netif_running(dev))
		rtl960x_gmac_set_hwaddr(priv);

	return 0;
}

static const struct net_device_ops rtl960x_gmac_netdev_ops = {
	.ndo_open		= rtl960x_gmac_open,
	.ndo_stop		= rtl960x_gmac_stop,
	.ndo_start_xmit		= rtl960x_gmac_start_xmit,
	.ndo_validate_addr	= eth_validate_addr,
	.ndo_set_mac_address	= rtl960x_gmac_set_mac_address,
	.ndo_set_rx_mode	= rtl960x_gmac_set_rx_mode,
};

static int rtl960x_gmac_get_regs_len(struct net_device *dev)
{
	return RTL960X_GMAC_REGS_DUMP_LEN;
}

static void rtl960x_gmac_get_regs(struct net_device *dev,
				  struct ethtool_regs *regs, void *p)
{
	struct rtl960x_gmac *priv = netdev_priv(dev);
	u32 *buf = p;
	int i;

	regs->version = 1;
	memset(p, 0, RTL960X_GMAC_REGS_DUMP_LEN);

	for (i = 0; i < RTL960X_GMAC_REGS_DUMP_LEN / sizeof(u32); i++)
		regmap_read(priv->map32, i * sizeof(u32), &buf[i]);
}

static const struct ethtool_ops rtl960x_gmac_ethtool_ops = {
	.get_regs_len	= rtl960x_gmac_get_regs_len,
	.get_regs	= rtl960x_gmac_get_regs,
};

static void rtl960x_gmac_assert_reset(void *gmac_rst)
{
	reset_control_assert(gmac_rst);
}

static void rtl960x_gmac_pool_destroy(void *arg)
{
	struct rtl960x_gmac *priv = arg;

	/*
	 * Registered before devm_register_netdev(), so devm LIFO unwinding runs
	 * it after the device was unregistered (hence stopped and NAPI
	 * disabled), which page_pool_destroy() requires of a NAPI-bound pool.
	 */
	page_pool_destroy(priv->rx_pool);
	priv->rx_pool = NULL;
}

static int rtl960x_gmac_probe(struct platform_device *pdev)
{
	struct page_pool_params pp;
	struct rtl960x_gmac *priv;
	struct net_device *dev;
	struct resource *res;
	void __iomem *base;
	int irq;
	int ret;

	dev = devm_alloc_etherdev(&pdev->dev, sizeof(*priv));
	if (!dev)
		return -ENOMEM;

	SET_NETDEV_DEV(dev, &pdev->dev);
	dev->netdev_ops = &rtl960x_gmac_netdev_ops;
	dev->ethtool_ops = &rtl960x_gmac_ethtool_ops;
	dev->min_mtu = ETH_MIN_MTU;
	dev->max_mtu = RX_MAX_FRAME_LEN - ETH_HLEN - ETH_FCS_LEN;

	ret = platform_get_ethdev_address(&pdev->dev, dev);
	if (ret == -EPROBE_DEFER)
		return ret;
	if (ret)
		eth_hw_addr_random(dev);

	netif_carrier_off(dev);

	priv = netdev_priv(dev);
	priv->dev = dev;
	priv->dma_dev = &pdev->dev;
	spin_lock_init(&priv->tx_lock);
	timer_setup(&priv->tx_timer, rtl960x_gmac_tx_timer, 0);

	base = devm_platform_get_and_ioremap_resource(pdev, 0, &res);
	if (IS_ERR(base))
		return PTR_ERR(base);
	priv->map16 = devm_regmap_init_mmio(&pdev->dev, base,
					    &rtl960x_gmac_regmap16_config);
	if (IS_ERR(priv->map16))
		return dev_err_probe(&pdev->dev, PTR_ERR(priv->map16),
				     "failed to initialize 16-bit regmap\n");
	priv->map32 = devm_regmap_init_mmio(&pdev->dev, base,
					    &rtl960x_gmac_regmap32_config);
	if (IS_ERR(priv->map32))
		return dev_err_probe(&pdev->dev, PTR_ERR(priv->map32),
				     "failed to initialize 32-bit regmap\n");

	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "failed to set DMA mask\n");
	priv->rx_ring = dmam_alloc_coherent(&pdev->dev,
					    RX_RING_SIZE * sizeof(*priv->rx_ring),
					    &priv->rx_ring_dma, GFP_KERNEL);
	if (!priv->rx_ring)
		return -ENOMEM;
	priv->tx_ring = dmam_alloc_coherent(&pdev->dev,
					    TX_RING_SIZE * sizeof(*priv->tx_ring),
					    &priv->tx_ring_dma, GFP_KERNEL);
	if (!priv->tx_ring)
		return -ENOMEM;

	priv->gmac_rst = devm_reset_control_get_optional_exclusive(&pdev->dev,
								   NULL);
	if (IS_ERR(priv->gmac_rst))
		return dev_err_probe(&pdev->dev, PTR_ERR(priv->gmac_rst),
				     "failed to get gmac reset\n");
	ret = reset_control_deassert(priv->gmac_rst);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "failed to enable GMAC IP\n");
	ret = devm_add_action_or_reset(&pdev->dev, rtl960x_gmac_assert_reset,
				       priv->gmac_rst);
	if (ret)
		return ret;

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;
	priv->irq = irq;

	netif_napi_add(dev, &priv->napi, rtl960x_gmac_poll);

	pp = (typeof(pp)) {
		.order		= 0,
		.pool_size	= RX_PPOOL_SIZE,
		.nid		= dev_to_node(&pdev->dev),
		.dev		= &pdev->dev,
		.dma_dir	= DMA_FROM_DEVICE,
		.max_len	= PAGE_SIZE,
		.napi		= &priv->napi,
		.flags		= PP_FLAG_DMA_MAP | PP_FLAG_DMA_SYNC_DEV,
	};

	// TODO research netmem and consider using it
	priv->rx_pool = page_pool_create(&pp);
	if (IS_ERR(priv->rx_pool))
		return dev_err_probe(&pdev->dev, PTR_ERR(priv->rx_pool),
				     "failed to create rx page pool\n");

	ret = devm_add_action_or_reset(&pdev->dev, rtl960x_gmac_pool_destroy,
				       priv);
	if (ret)
		return ret;

	ret = devm_register_netdev(&pdev->dev, dev);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "failed to register netdev\n");

	netdev_info(dev, "RTL960X GMAC %pR irq %d\n", res, priv->irq);

	return 0;
}

static const struct of_device_id rtl960x_gmac_of_match[] = {
	{ .compatible = "realtek,rtl9607c-gmac" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, rtl960x_gmac_of_match);

static struct platform_driver rtl960x_gmac_driver = {
	.probe = rtl960x_gmac_probe,
	.driver = {
		.name = "rtl960x-gmac",
		.of_match_table = rtl960x_gmac_of_match,
	},
};
module_platform_driver(rtl960x_gmac_driver);

MODULE_DESCRIPTION("Realtek RTL960X Ethernet driver");
MODULE_AUTHOR("Taiga Ogawa <zectaiga@gmail.com>");
MODULE_LICENSE("GPL");
