// SPDX-License-Identifier: MIT OR GPL-2.0
/*
 * usb-networking: Direct point-to-point dual-stack IPv4/IPv6 over xHCI DbC.
 * Implements Intel xHCI 1.2b section 7.6 while leaving normal xHCI host ports untouched.
 */
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/usb.h>
#include <linux/usb/hcd.h>
#include <linux/pm_runtime.h>
#include <linux/iopoll.h>
#include <linux/kthread.h>
#include <linux/delay.h>
#include <linux/netdevice.h>
#include <linux/if_arp.h>
#include <linux/suspend.h>
#include <linux/version.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
#include <linux/unaligned.h>
#else
#include <asm/unaligned.h>
#endif
#include "layout.h"

#define CTRL 0x20
#define PORTSC 0x28
#define CHANGES (BIT(17) | BIT(21) | BIT(22) | BIT(23))
#define DCE BIT(31)
#define DRC BIT(4)
#define DCR BIT(0)
#define HALTS (BIT(2) | BIT(3))
#define NR 128 /* last TRB is the Link, always leave one unused */
#define NE 1024
#define BS 65536
#define MAX_MTU 64000
#define TX 0 /* DbC OUT transfer ring sends data to the host (USB IN) */
#define RX 1
#define IOC BIT(5)
#define TC BIT(1)
#define TYPE(x) ((x) << 10)

struct trb {
	u64 addr;
	u32 len, flags;
};
struct mem {
	void *p;
	dma_addr_t a;
	size_t n;
};
struct ring {
	struct mem desc, buf[NR - 1];
	int put, done, pending, cycle;
};
struct dbc {
	struct pci_dev *pci;
	void __iomem *regs;
	struct net_device *dev;
	struct task_struct *thread;
	struct notifier_block notifier;
	struct sk_buff_head txq;
	wait_queue_head_t wait;
	struct mem ctx, strings, erst, ev;
	struct ring r[2];
	int next, cycle;
	bool running, powered, benchmark;
};

static struct dbc *d;

static char *pci_bdf = "";
module_param(pci_bdf, charp, 0444);
MODULE_PARM_DESC(pci_bdf, "PCI BDF of xHCI controller (e.g. 0000:00:14.0); empty = auto-detect");

static char *ifname = "usbnet0";
module_param(ifname, charp, 0444);
MODULE_PARM_DESC(ifname, "Network interface name (default: usbnet0)");

static char *serial = "usbnet";
module_param(serial, charp, 0444);
MODULE_PARM_DESC(serial, "USB serial descriptor string (default: usbnet)");

static unsigned int vid = 0x1d6b;
module_param(vid, uint, 0444);
MODULE_PARM_DESC(vid, "USB vendor ID (default: 0x1d6b)");

static unsigned int pid = 0x0012;
module_param(pid, uint, 0444);
MODULE_PARM_DESC(pid, "USB product ID (default: 0x0012)");

static unsigned int raw;
module_param(raw, uint, 0600);
MODULE_PARM_DESC(raw, "Load with raw=1 for benchmark-only use, write 2 for TX, 1 for RX only");

static unsigned int spin_us = 600;
module_param(spin_us, uint, 0600);
MODULE_PARM_DESC(spin_us, "Active busy-poll window in microseconds (default: 600)");

static unsigned int idle_us = 950;
module_param(idle_us, uint, 0600);
MODULE_PARM_DESC(idle_us, "Idle poll sleep in microseconds (50..10000, default: 950)");

static unsigned long long raw_rx, raw_tx;
module_param(raw_rx, ullong, 0400);
module_param(raw_tx, ullong, 0400);

static inline u32 rd(int off)
{
	return readl(d->regs + off);
}
static inline void wr(int off, u32 v)
{
	writel(v, d->regs + off);
}
static void wr64(int off, u64 v)
{
	wr(off, lower_32_bits(v));
	wr(off + 4, upper_32_bits(v));
}

/* Resolve the built-in xhci_hcd driver's already located DbC capability.
 * Only reads kernel RAM and reuses its MMIO mapping without scanning other registers. */
static int check_dbc_dev(struct pci_dev *pdev, void __iomem **regs_out, unsigned long *off_out)
{
	struct usb_hcd *h;
	void *x, *stock;
	void __iomem *regs;
	unsigned long off;

	static_assert(offsetof(struct usb_hcd, hcd_priv) == OFF_usb_hcd_hcd_priv);
	if (!pdev->driver || strcmp(pdev->driver->name, "xhci_hcd"))
		return -ENODEV;
	h = pci_get_drvdata(pdev);
	if (!h || !h->regs || h->rsrc_start != pci_resource_start(pdev, 0))
		return -ENODEV;
	x = h->hcd_priv;
	stock = *(void **)(x + OFF_xhci_hcd_dbc);
	if (!stock || *(void **)(stock + OFF_xhci_dbc_dev) != &pdev->dev)
		return -ENODEV;
	if (READ_ONCE(*(int *)(stock + OFF_xhci_dbc_state)))
		return -EBUSY;
	regs = *(void __iomem **)(stock + OFF_xhci_dbc_regs);
	off = regs - h->regs;
	if (off < 0x20 || (off & 3) || off > pci_resource_len(pdev, 0) - 64 ||
	    (readl(regs) & 255) != 10)
		return -ENODEV;
	if (readl(regs + CTRL) & (DCE | DCR))
		return -EBUSY;
	*regs_out = regs;
	*off_out = off;
	return 0;
}

static int find_dbc(void)
{
	unsigned long off;
	int ret = check_dbc_dev(d->pci, &d->regs, &off);
	if (ret)
		return ret;
	pr_info("usb-networking: %s DbC offset %#lx debug max burst %u\n",
		pci_name(d->pci), off, (rd(CTRL) >> 16) & 255);
	return 0;
}

static struct pci_dev *pick_xhci_pci(void)
{
	struct pci_dev *pdev = NULL;

	if (pci_bdf && pci_bdf[0]) {
		unsigned int dom, bus, slot, fn;
		if (sscanf(pci_bdf, "%x:%x:%x.%x", &dom, &bus, &slot, &fn) != 4) {
			pr_err("usb-networking: invalid pci_bdf '%s' (expected DDDD:BB:DD.F)\n",
			       pci_bdf);
			return NULL;
		}
		return pci_get_domain_bus_and_slot(dom, bus, PCI_DEVFN(slot, fn));
	}

	while ((pdev = pci_get_class(PCI_CLASS_SERIAL_USB_XHCI, pdev)) != NULL) {
		void __iomem *regs;
		unsigned long off;
		if (pm_runtime_resume_and_get(&pdev->dev) < 0)
			continue;
		if (check_dbc_dev(pdev, &regs, &off) == 0) {
			pm_runtime_put(&pdev->dev);
			return pdev; /* ref held by pci_get_class */
		}
		pm_runtime_put(&pdev->dev);
	}
	return NULL;
}

static bool alloc_buf(struct mem *b, size_t n)
{
	b->n = n;
	b->p = dma_alloc_coherent(&d->pci->dev, n, &b->a, GFP_KERNEL);
	return b->p && IS_ALIGNED(b->a, n);
}
static void free_buf(struct mem *b)
{
	if (b->p)
		dma_free_coherent(&d->pci->dev, b->n, b->p, b->a);
}
static void free_dma(void)
{
	int j, i;
	for (j = 0; j < 2; j++) {
		for (i = 0; i < NR - 1; i++)
			free_buf(&d->r[j].buf[i]);
		free_buf(&d->r[j].desc);
	}
	free_buf(&d->ctx);
	free_buf(&d->strings);
	free_buf(&d->erst);
	free_buf(&d->ev);
}
static bool init_dma(void)
{
	int j, i;
	if (!alloc_buf(&d->ctx, 256) || !alloc_buf(&d->strings, 256) ||
	    !alloc_buf(&d->erst, 64) || !alloc_buf(&d->ev, NE * 16))
		return false;
	for (j = 0; j < 2; j++) {
		if (!alloc_buf(&d->r[j].desc, NR * 16))
			return false;
		for (i = 0; i < NR - 1; i++)
			if (!alloc_buf(&d->r[j].buf[i], BS))
				return false;
	}
	return true;
}
static void init_ctx(void)
{
	const char *strings[4] = {"", "Local", "USBNet", serial && serial[0] ? serial : "usbnet"};
	u32 *p = d->ctx.p;
	u32 burst = (rd(CTRL) >> 16) & 255;
	int i, j;
	memset(p, 0, d->ctx.n);
	for (i = 0; i < 4; i++) {
		u8 *s = d->strings.p + 64 * i;
		size_t slen = min_t(size_t, strlen(strings[i]), 30);
		s[0] = i ? (u8)(2 + 2 * slen) : 4;
		s[1] = USB_DT_STRING;
		if (!i) {
			s[2] = 9;
			s[3] = 4;
		}
		for (j = 0; j < (int)slen; j++)
			s[2 + j * 2] = strings[i][j];
		((u64 *)p)[i] = d->strings.a + 64 * i;
		p[8] |= (u32)s[0] << (8 * i);
	}
	for (j = 0; j < 2; j++) {
		struct ring *r = &d->r[j];
		struct trb *t = r->desc.p;
		r->put = r->done = r->pending = 0;
		r->cycle = 1;
		memset(t, 0, r->desc.n);
		t[NR - 1].addr = r->desc.a;
		t[NR - 1].flags = TYPE(6) | TC;
		p += 16;
		p[1] = (1024U << 16) | (burst << 8) | ((j == TX ? 2 : 6) << 3);
		((u64 *)p)[1] = r->desc.a | 1;
		p[4] = 16384;
	}
}
static int enable(void)
{
	struct trb *erst = d->erst.p;
	u32 val;
	int ret;
	init_ctx();
	memset(d->ev.p, 0, d->ev.n);
	d->next = 0;
	d->cycle = 1;
	erst->addr = d->ev.a;
	erst->len = NE;
	dma_wmb();
	wr(8, 1);
	wr64(0x10, d->erst.a);
	wr64(0x18, d->ev.a);
	wr64(0x30, d->ctx.a);
	wr(0x38, ((vid & 0xffffU) << 16) | 0x0000U); /* vendor-defined protocol 0 */
	wr(0x3c, (0x0100U << 16) | (pid & 0xffffU));
	d->powered = true;
	wr(CTRL, DCE | DRC | 2);
	ret = readl_poll_timeout(d->regs + CTRL, val, (val & DCE), 10, 100000);
	return ret;
}
static int quiesce(void)
{
	u32 val;
	if (!d->powered)
		return 0;
	wr(CTRL, 0);
	if (readl_poll_timeout(d->regs + CTRL, val, !(val & (DCE | DCR)), 50, 1000000)) {
		pr_err("usb-networking: DMA shutdown timed out, retaining mappings\n");
		return -ETIMEDOUT;
	}
	msleep(50);
	d->powered = false;
	return 0;
}
static void post(struct ring *r, int size)
{
	struct trb *t = r->desc.p, *e = &t[r->put];
	int cycle = r->cycle;
	e->addr = r->buf[r->put].a;
	e->len = size;
	if (++r->put == NR - 1) {
		/* Make link visible before publishing last data TRB. */
		WRITE_ONCE(t[NR - 1].flags, TYPE(6) | TC | cycle);
		r->put = 0;
		r->cycle ^= 1;
	}
	dma_wmb();
	WRITE_ONCE(e->flags, TYPE(1) | IOC | cycle);
	r->pending++;
}
static void bell(int j)
{
	dma_wmb();
	wr(4, j << 8);
}
static void refill(void)
{
	struct ring *r = &d->r[RX];
	if (r->pending == NR - 2)
		return;
	while (r->pending < NR - 2)
		post(r, BS);
	bell(RX);
}
static struct sk_buff *alloc_rx_skb(struct net_device *dev, const u8 *p, int len)
{
	struct sk_buff *skb;
	int head, off, i = 0;

	if (len <= 2048) {
		skb = alloc_skb(len, GFP_KERNEL);
		if (!skb)
			return NULL;
		skb->dev = dev;
		skb_put_data(skb, p, len);
		return skb;
	}
	/* Use order-0 page fragments in kthread context so fragmented RAM
	 * never triggers GFP_ATOMIC order-4 allocation drops at 64 KB MTU. */
	head = min(len, 256);
	skb = alloc_skb(head, GFP_KERNEL);
	if (!skb)
		return NULL;
	skb->dev = dev;
	skb_put_data(skb, p, head);
	off = head;
	while (off < len) {
		struct page *pg;
		int chunk = min_t(int, len - off, PAGE_SIZE);

		if (WARN_ON_ONCE(i >= MAX_SKB_FRAGS)) {
			kfree_skb(skb);
			return NULL;
		}
		pg = alloc_page(GFP_KERNEL);
		if (!pg) {
			kfree_skb(skb);
			return NULL;
		}
		memcpy(page_address(pg), p + off, chunk);
		skb_add_rx_frag(skb, i++, pg, 0, chunk, PAGE_SIZE);
		off += chunk;
	}
	return skb;
}
static void receive(u8 *p, int n)
{
	struct net_device *dev = d->dev;
	struct sk_buff *skb;
	__be16 proto;
	int len, ver;
	if (!netif_running(dev)) {
		if (d->benchmark)
			raw_rx += n;
		return;
	}
	if (n < 20)
		goto bad;
	ver = p[0] >> 4;
	if (ver == 4) {
		len = get_unaligned_be16(p + 2);
		if (len < 20)
			goto bad;
		proto = htons(ETH_P_IP);
	} else if (ver == 6) {
		if (n < 40)
			goto bad;
		len = 40 + get_unaligned_be16(p + 4);
		proto = htons(ETH_P_IPV6);
	} else {
		goto bad;
	}
	if (len > READ_ONCE(dev->mtu) || n != len + (!(len % 1024)))
		goto bad;
	skb = alloc_rx_skb(dev, p, len);
	if (!skb) {
		dev->stats.rx_dropped++;
		return;
	}
	skb->protocol = proto;
	skb_reset_mac_header(skb);
	dev->stats.rx_bytes += len;
	dev->stats.rx_packets++;
	if (netif_rx(skb) == NET_RX_DROP)
		dev->stats.rx_dropped++;
	return;
bad:
	dev->stats.rx_errors++;
}
static int events(void)
{
	struct trb *t = d->ev.p;
	int count = 0;
	while (count < 64) {
		struct trb *e = &t[d->next];
		u32 flags = READ_ONCE(e->flags), code;
		int ep, left, idx, n;
		struct ring *r;
		if ((flags & 1) != d->cycle)
			break;
		dma_rmb();
		if (((flags >> 10) & 63) == 32) {
			code = e->len >> 24;
			left = e->len & 0xffffff;
			ep = (flags >> 16) & 31;
			if (ep != 2 && ep != 3)
				goto bad;
			r = &d->r[ep - 2];
			idx = r->done;
			if ((code != 1 && code != 13) || !r->pending ||
			    e->addr != r->desc.a + idx * 16 || left > BS)
				goto bad;
			n = ((struct trb *)r->desc.p)[idx].len - left;
			if (n < 0)
				goto bad;
			if (ep == 3)
				receive(r->buf[idx].p, n);
			else if (n == BS)
				raw_tx += n;
			r->pending--;
			if (++r->done == NR - 1)
				r->done = 0;
		} else if (((flags >> 10) & 63) != 34)
			goto bad;
		count++;
		if (++d->next == NE) {
			d->next = 0;
			d->cycle ^= 1;
		}
		continue;
	bad:
		pr_info_ratelimited(
		    "usb-networking: bad event %u control=%08x status=%08x ring=%d/%d\n", d->next,
		    flags, e->len, d->r[0].done, d->r[1].done);
		return -EIO;
	}
	if (count) {
		dma_mb();
		wr64(0x18, d->ev.a + 16 * d->next); /* bit 3 reserved for DbC */
		refill();
	}
	return count;
}
static int transmit(void)
{
	struct ring *r = &d->r[TX];
	struct sk_buff *skb;
	int before = r->pending;
	if (d->benchmark && READ_ONCE(raw) == 2) {
		while (r->pending < NR - 2)
			post(r, BS);
	} else {
		while (r->pending < NR - 2 && (skb = skb_dequeue(&d->txq))) {
			u8 *buf = r->buf[r->put].p;
			int len = skb->len;
			if (unlikely(skb_copy_bits(skb, 0, buf, len))) {
				dev_kfree_skb_any(skb);
				d->dev->stats.tx_dropped++;
				continue;
			}
			d->dev->stats.tx_bytes += len;
			d->dev->stats.tx_packets++;
			if (!(len % 1024))
				buf[len++] = 0; /* require short final packet */
			post(r, len);
			consume_skb(skb);
			if (r->pending - before == 32)
				break;
		}
		if (netif_running(d->dev) && netif_queue_stopped(d->dev) &&
		    skb_queue_len(&d->txq) < 64) {
			netif_tx_lock_bh(d->dev);
			if (netif_running(d->dev))
				netif_wake_queue(d->dev);
			netif_tx_unlock_bh(d->dev);
		}
	}
	if (r->pending > before)
		bell(TX);
	return r->pending - before;
}
static void offline(void)
{
	d->running = false;
	netif_carrier_off(d->dev);
	netif_tx_disable(d->dev);
	skb_queue_purge(&d->txq);
}
static int run(void *unused)
{
	u64 busy = 0, next_check = 0;
	while (!kthread_should_stop()) {
		u64 now = ktime_get_ns();
		int n = 0;
		if (now >= next_check) {
			u32 c = rd(CTRL), p = rd(PORTSC);
			next_check = now + 500000;
			if (!(c & DCE) || (c & HALTS) ||
			    (d->running &&
			     (!(c & DCR) || c & DRC || (p & 3) != 3 || p & BIT(21))))
				goto restart;
			if (p & CHANGES)
				wr(PORTSC, p);
			if (c & DRC)
				wr(CTRL, DCE | DRC | 2);
			if (!d->running && (c & DCR) && (p & 3) == 3) {
				d->running = true;
				refill();
				netif_carrier_on(d->dev);
				if (netif_running(d->dev))
					netif_wake_queue(d->dev);
				pr_info("usb-networking: configured ctrl=%08x port=%08x\n", c, p);
			}
		}
		if (d->running) {
			n = events();
			if (n < 0)
				goto restart;
			n += transmit();
		}
		if (n > 0)
			busy = now + min(READ_ONCE(spin_us), 5000U) * 1000ULL;
		if (now < busy) {
			cpu_relax();
			cond_resched();
		} else {
			u64 sleep_ns = clamp(READ_ONCE(idle_us), 50U, 10000U) * 1000ULL;
			wait_event_interruptible_hrtimeout(
			    d->wait,
			    kthread_should_stop() || (d->running && !skb_queue_empty(&d->txq) &&
						      d->r[TX].pending < NR - 2),
			    ns_to_ktime(sleep_ns));
		}
		continue;
	restart:
		offline();
		if (quiesce())
			break;
		msleep(200);
		if (kthread_should_stop() || enable())
			break;
	}
	while (!kthread_should_stop())
		msleep_interruptible(100);
	return 0;
}
static netdev_tx_t start_xmit(struct sk_buff *skb, struct net_device *dev)
{
	int min_len;
	if (skb->protocol == htons(ETH_P_IP))
		min_len = 20;
	else if (skb->protocol == htons(ETH_P_IPV6))
		min_len = 40;
	else
		goto drop;
	if (unlikely(skb->len > MAX_MTU || skb->len < min_len || !netif_carrier_ok(dev)))
		goto drop;
	skb_queue_tail(&d->txq, skb);
	if (skb_queue_len(&d->txq) >= 128) {
		netif_stop_queue(dev);
		if (skb_queue_len(&d->txq) < 64)
			netif_wake_queue(dev);
	}
	wake_up_interruptible(&d->wait);
	return NETDEV_TX_OK;
drop:
	dev->stats.tx_dropped++;
	dev_kfree_skb_any(skb);
	return NETDEV_TX_OK;
}
static int dev_open_dbc(struct net_device *dev)
{
	if (d->benchmark)
		return -EBUSY;
	netif_start_queue(dev);
	return 0;
}
static int dev_stop_dbc(struct net_device *dev)
{
	netif_stop_queue(dev);
	skb_queue_purge(&d->txq);
	return 0;
}
static const struct net_device_ops ops = {
    .ndo_open = dev_open_dbc,
    .ndo_stop = dev_stop_dbc,
    .ndo_start_xmit = start_xmit,
};
static void setup(struct net_device *dev)
{
	dev->netdev_ops = &ops;
	dev->type = ARPHRD_NONE;
	dev->flags = IFF_POINTOPOINT | IFF_NOARP;
	dev->min_mtu = 68;
	dev->mtu = dev->max_mtu = MAX_MTU;
	netif_set_tso_max_size(dev, MAX_MTU);
	netif_set_tso_max_segs(dev, 1);
	dev->tx_queue_len = 512;
	netif_carrier_off(dev);
}
static void stop_poll(void)
{
	if (d->thread) {
		kthread_stop(d->thread);
		d->thread = NULL;
	}
	offline();
	quiesce();
}
static int start_poll(void)
{
	int err = enable();
	if (err)
		return err;
	d->thread = kthread_run(run, NULL, "usbnet");
	if (IS_ERR(d->thread)) {
		err = PTR_ERR(d->thread);
		d->thread = NULL;
		return err;
	}
	return 0;
}
static int power_event(struct notifier_block *nb, unsigned long action, void *data)
{
	switch (action) {
	case PM_HIBERNATION_PREPARE:
	case PM_SUSPEND_PREPARE:
	case PM_RESTORE_PREPARE:
		stop_poll();
		break;
	case PM_POST_HIBERNATION:
	case PM_POST_SUSPEND:
	case PM_POST_RESTORE:
		if (!d->powered && !find_dbc() && start_poll())
			quiesce();
		break;
	}
	return NOTIFY_OK;
}
static int __init usbnet_init(void)
{
	struct net_device *dev;
	int ret = -ENODEV;
	if (raw > 2)
		return -EINVAL;
	dev = alloc_netdev(sizeof(*d), ifname && ifname[0] ? ifname : "usbnet0",
			   NET_NAME_USER, setup);
	if (!dev)
		return -ENOMEM;
	d = netdev_priv(dev);
	d->dev = dev;
	d->benchmark = raw != 0;
	skb_queue_head_init(&d->txq);
	init_waitqueue_head(&d->wait);
	d->pci = pick_xhci_pci();
	if (!d->pci) {
		pr_err("usb-networking: no eligible xHCI controller with idle DbC found\n");
		goto nodev;
	}
	ret = pm_runtime_resume_and_get(&d->pci->dev);
	if (ret < 0)
		goto put;
	ret = find_dbc();
	if (ret)
		goto pm;
	ret = -ENOMEM;
	if (!init_dma())
		goto dma;
	ret = register_netdev(dev);
	if (ret)
		goto dma;
	d->notifier.notifier_call = power_event;
	ret = register_pm_notifier(&d->notifier);
	if (ret)
		goto unreg;
	ret = start_poll();
	if (!ret)
		return 0;
	unregister_pm_notifier(&d->notifier);
	quiesce();
unreg:
	unregister_netdev(dev);
dma:
	if (!d->powered)
		free_dma();
pm:
	pm_runtime_put(&d->pci->dev);
put:
	pci_dev_put(d->pci);
nodev:
	free_netdev(dev);
	return ret;
}
static void __exit usbnet_exit(void)
{
	unregister_pm_notifier(&d->notifier);
	stop_poll();
	unregister_netdev(d->dev);
	if (!d->powered)
		free_dma();
	pm_runtime_put(&d->pci->dev);
	pci_dev_put(d->pci);
	free_netdev(d->dev);
}
module_init(usbnet_init);
module_exit(usbnet_exit);
MODULE_LICENSE("Dual MIT/GPL");
MODULE_DESCRIPTION("USBNet: Direct point-to-point dual-stack IPv4/IPv6 over xHCI DbC");
