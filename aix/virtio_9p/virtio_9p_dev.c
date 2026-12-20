/*
 * The virtio-9p devices: one queue each, a mount tag in config space, and
 * requests that are a chain of a message for the device and room for its
 * reply.
 *
 * A small pool of requests, each with its own buffers, is made when the device
 * attaches.  A buffer spans pages that need not be adjacent in real memory, so
 * each half of a request is as many descriptors as it has runs of pages; the
 * pool is as large as the ring has descriptors for.  A request waiting for its
 * reply sleeps, uninterruptibly: the device always answers, and a write must
 * not be lost to a signal halfway.
 *
 * Without an interrupt the ring stays quiet and replies are collected by
 * polling: briefly straight after a request, which catches nearly all of them
 * under QEMU, then from a timer.
 *
 * Several devices may attach, one for each share; a mount names its device by
 * the tag.
 */
#include <sys/types.h>
#include <sys/errno.h>
#include <sys/intr.h>
#include <sys/lock_alloc.h>
#include <sys/lock_def.h>
#include <sys/malloc.h>
#include <sys/sleep.h>
#include <sys/timer.h>
#include <sys/atomic_op.h>

#include "kutil.h"
#include "virtio_9p_impl.h"
#include "virtio_bus.h"
#include "virtq.h"

#define VIRTIO_F_VERSION_1_HI	0x1	/* bit 32, in feature word 1 */
#define VIRTIO_9P_F_MOUNT_TAG	0x1	/* bit 0, in feature word 0 */

#define PD_MAX_DEVS	8
#define PD_MAX_NREQ	8
#define PD_QSIZE	128		/* QEMU's virtio-9p ring */
#define PD_SEGS		(VIRTIO_9P_MSIZE / 4096 + 2)	/* one buffer, worst case */
#define PD_TAG_MAX	63
#define PD_POLL_NS	10000000	/* the timer, without an interrupt */
#define PD_SPIN_US	2000		/* after a request, without an interrupt */

struct pd_req {
	struct p9_req	pr_r;		/* first: the client hands this back */
	struct vq_seg	pr_segs[2 * PD_SEGS];
	int		pr_ntx;		/* segments of the message buffer */
	int		pr_nrx;		/* of the reply buffer */
	tid_t		pr_ev;
	int		pr_done;
	struct pd_req	*pr_next;
};

struct p9dev {
	const struct virtio_bus_ops *pd_ops;
	void		*pd_bus;
	struct virtio_dds pd_dds;
	int		pd_pri;
	Simple_lock	pd_lock;
	tid_t		pd_freeev;
	struct virtq	pd_vq;
	unsigned int	pd_qsize;
	void		*pd_cookies[PD_QSIZE];
	void		*pd_rings;
	struct pd_req	pd_reqs[PD_MAX_NREQ];
	int		pd_nreq;
	struct pd_req	*pd_free;
	struct p9_client pd_client;
	char		pd_tag[PD_TAG_MAX + 1];
	int		pd_intr_connected;
	int		pd_polled;
	int		pd_poll_stop;	/* under pd_lock: do not re-arm */
	struct trb	*pd_poll;
	int		pd_holds;	/* mounts: under pd_devs_lock */
};

static struct p9dev *pd_devs[PD_MAX_DEVS];
static Simple_lock pd_devs_lock;
static int pd_devs_lock_ready;
static int pd_nextfid = 1;

#define LOCK(pd)	disable_lock((pd)->pd_pri, &(pd)->pd_lock)
#define UNLOCK(pd, s)	unlock_enable((s), &(pd)->pd_lock)

/* -------- requests -------- */

/* Collect what the device has finished.  pd_lock held. */
static void
pd_service(struct p9dev *pd)
{
	struct pd_req *r;
	vq_u32 len;

	while ((r = virtq_get_used(&pd->pd_vq, &len)) != 0) {
		r->pr_r.rxlen = len;
		r->pr_done = 1;
		e_wakeup(&r->pr_ev);
	}
}

static struct p9_req *
pd_get(void *ctx)
{
	struct p9dev *pd = ctx;
	struct pd_req *r;
	int s;

	s = LOCK(pd);
	while ((r = pd->pd_free) == 0)
		(void)e_sleep_thread(&pd->pd_freeev, &pd->pd_lock, LOCK_HANDLER);
	pd->pd_free = r->pr_next;
	UNLOCK(pd, s);
	return &r->pr_r;
}

static void
pd_put(void *ctx, struct p9_req *pr)
{
	struct p9dev *pd = ctx;
	struct pd_req *r = (struct pd_req *)pr;
	int s;

	s = LOCK(pd);
	r->pr_next = pd->pd_free;
	pd->pd_free = r;
	e_wakeup_one(&pd->pd_freeev);
	UNLOCK(pd, s);
}

static int
pd_rpc(void *ctx, struct p9_req *pr, p9_u32 txlen)
{
	struct p9dev *pd = ctx;
	struct pd_req *r = (struct pd_req *)pr;
	struct vq_seg segs[2 * PD_SEGS];
	int s, n, ntx, us;

	/* The message's pages up to txlen, then the whole reply buffer. */
	ntx = 0;
	for (n = 0; n < r->pr_ntx; n++) {
		segs[ntx] = r->pr_segs[n];
		if (segs[ntx].len >= txlen) {
			segs[ntx++].len = txlen;
			break;
		}
		txlen -= segs[ntx].len;
		ntx++;
	}
	for (n = 0; n < r->pr_nrx; n++)
		segs[ntx + n] = r->pr_segs[r->pr_ntx + n];

	s = LOCK(pd);
	r->pr_done = 0;
	/* The ring holds every request of the pool at its largest. */
	if (virtq_add_chain(&pd->pd_vq, segs, (unsigned int)(ntx + r->pr_nrx), r) != 0) {
		UNLOCK(pd, s);
		kmsg("9p: %s: no room in the ring\n", pd->pd_dds.vd_name);
		return EIO;
	}
	if (virtq_publish(&pd->pd_vq) > 0)
		pd->pd_ops->notify(pd->pd_bus, 0);
	if (pd->pd_polled) {
		for (us = 0; !r->pr_done && us < PD_SPIN_US; us += 5) {
			pd_service(pd);
			if (r->pr_done)
				break;
			UNLOCK(pd, s);
			kdelay_us(5);
			s = LOCK(pd);
		}
	}
	while (!r->pr_done)
		(void)e_sleep_thread(&r->pr_ev, &pd->pd_lock, LOCK_HANDLER);
	UNLOCK(pd, s);
	return pr->rxlen <= VIRTIO_9P_MSIZE ? 0 : EIO;
}

static const struct p9_transport pd_transport = { pd_get, pd_rpc, pd_put };

/* -------- bringing a device up and down -------- */

static void
pd_poll_tick(struct trb *t)
{
	struct p9dev *pd = (struct p9dev *)t->t_func_addr;
	int s;

	s = LOCK(pd);
	pd_service(pd);
	if (!pd->pd_poll_stop) {
		t->timeout.it_value.tv_sec = 0;
		t->timeout.it_value.tv_nsec = PD_POLL_NS;
		tstart(t);
	}
	UNLOCK(pd, s);
}

static void
pd_intr(void *arg)
{
	struct p9dev *pd = arg;
	int s;

	s = LOCK(pd);
	pd_service(pd);
	UNLOCK(pd, s);
}

static void
pd_teardown(struct p9dev *pd)
{
	int i, s;

	if (pd->pd_poll != 0) {
		s = LOCK(pd);
		pd->pd_poll_stop = 1;
		UNLOCK(pd, s);
		while (tstop(pd->pd_poll) != 0)
			kdelay_us(1000);
		tfree(pd->pd_poll);
	}
	/* A reset stops the device using any ring or buffer. */
	pd->pd_ops->set_status(pd->pd_bus, 0);
	if (pd->pd_intr_connected)
		pd->pd_ops->intr_disconnect(pd->pd_bus, pd);
	for (i = 0; i < PD_MAX_NREQ; i++) {
		vdma_free(pd->pd_reqs[i].pr_r.tx);
		vdma_free(pd->pd_reqs[i].pr_r.rx);
	}
	vdma_free(pd->pd_rings);
	virtio_pci_detach(pd->pd_bus);
	lock_free(&pd->pd_lock);
	xmfree(pd, pinned_heap);
}

#define PD_ALIGN(n)	(((n) + 63) & ~(size_t)63)

static int
pd_queue_init(struct p9dev *pd)
{
	const struct virtio_bus_ops *ops = pd->pd_ops;
	size_t dlen, alen, ulen;
	unsigned char *mem;
	unsigned int max;

	max = ops->queue_max(pd->pd_bus, 0);
	if (max < 8)
		return EIO;
	pd->pd_qsize = max < PD_QSIZE ? max : PD_QSIZE;
	/* A power of two no larger than the device's. */
	while (pd->pd_qsize & (pd->pd_qsize - 1))
		pd->pd_qsize &= pd->pd_qsize - 1;
	dlen = PD_ALIGN(VQ_DESC_BYTES(pd->pd_qsize));
	alen = PD_ALIGN(VQ_AVAIL_BYTES(pd->pd_qsize));
	ulen = PD_ALIGN(VQ_USED_BYTES(pd->pd_qsize));
	/* Each ring must be contiguous in real memory: keep each within a page. */
	if (dlen > 4096 || alen > 4096 || ulen > 4096)
		return EINVAL;
	mem = vdma_alloc(3 * 4096);
	if (mem == 0)
		return ENOMEM;
	pd->pd_rings = mem;
	if (virtq_init(&pd->pd_vq, pd->pd_qsize, mem, mem + 4096, mem + 8192,
	    pd->pd_cookies, &vdma_sync_ops) != 0)
		return EINVAL;
	virtq_set_no_interrupt(&pd->pd_vq, 1);
	return ops->queue_setup(pd->pd_bus, 0, pd->pd_qsize, vdma_addr(mem),
	    vdma_addr(mem + 4096), vdma_addr(mem + 8192));
}

static int
pd_negotiate(struct p9dev *pd)
{
	const struct virtio_bus_ops *ops = pd->pd_ops;
	void *bus = pd->pd_bus;

	ops->set_status(bus, 0);
	ops->set_status(bus, VIRTIO_S_ACKNOWLEDGE);
	ops->set_status(bus, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER);
	if (!(ops->get_features(bus, 1) & VIRTIO_F_VERSION_1_HI) ||
	    !(ops->get_features(bus, 0) & VIRTIO_9P_F_MOUNT_TAG))
		return ENODEV;
	ops->set_features(bus, 0, VIRTIO_9P_F_MOUNT_TAG);
	ops->set_features(bus, 1, VIRTIO_F_VERSION_1_HI);
	ops->set_status(bus, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER |
	    VIRTIO_S_FEATURES_OK);
	if (!(ops->get_status(bus) & VIRTIO_S_FEATURES_OK))
		return ENODEV;
	return 0;
}

static int
pd_reqs_init(struct p9dev *pd)
{
	int i, worst;

	worst = 0;
	for (i = 0; i < PD_MAX_NREQ; i++) {
		struct pd_req *r = &pd->pd_reqs[i];

		r->pr_r.tx = vdma_alloc(VIRTIO_9P_MSIZE);
		r->pr_r.rx = vdma_alloc(VIRTIO_9P_MSIZE);
		if (r->pr_r.tx == 0 || r->pr_r.rx == 0)
			return ENOMEM;
		r->pr_r.tag = (p9_u16)i;
		r->pr_ev = EVENT_NULL;
		r->pr_ntx = vdma_segs(r->pr_r.tx, VIRTIO_9P_MSIZE, 0, r->pr_segs,
		    PD_SEGS);
		r->pr_nrx = vdma_segs(r->pr_r.rx, VIRTIO_9P_MSIZE, 1,
		    r->pr_segs + r->pr_ntx, PD_SEGS);
		if (r->pr_ntx == 0 || r->pr_nrx == 0)
			return EINVAL;
		/* Only as many requests as the ring takes at once. */
		if (worst + r->pr_ntx + r->pr_nrx > (int)pd->pd_qsize)
			break;
		worst += r->pr_ntx + r->pr_nrx;
		r->pr_next = pd->pd_free;
		pd->pd_free = r;
		pd->pd_nreq++;
	}
	return pd->pd_nreq > 0 ? 0 : ENOMEM;
}

static void
pd_devs_init(void)
{
	if (!pd_devs_lock_ready) {
		lock_alloc(&pd_devs_lock, LOCK_ALLOC_PIN, 3, 0);
		simple_lock_init(&pd_devs_lock);
		pd_devs_lock_ready = 1;
	}
}

int
p9dev_attach(const struct virtio_dds *dds)
{
	struct p9dev *pd;
	const struct virtio_bus_ops *ops;
	void *bus;
	unsigned int i, taglen;
	int err, slot = -1;

	static const struct virtio_driver pd_driver = {
		"9p", VIRTIO_ID_9P, pd_intr,
	};

	pd_devs_init();
	simple_lock(&pd_devs_lock);
	for (i = 0; i < PD_MAX_DEVS; i++) {
		if (pd_devs[i] != 0 &&
		    strcmp(pd_devs[i]->pd_dds.vd_name, dds->vd_name) == 0) {
			simple_unlock(&pd_devs_lock);
			return EBUSY;
		}
		if (pd_devs[i] == 0 && slot < 0)
			slot = (int)i;
	}
	simple_unlock(&pd_devs_lock);
	if (slot < 0)
		return ENOSPC;

	if ((err = virtio_pci_attach(&pd_driver, dds, &ops, &bus)) != 0)
		return err;
	pd = xmalloc(sizeof(*pd), 3, pinned_heap);
	if (pd == 0) {
		virtio_pci_detach(bus);
		return ENOMEM;
	}
	memset(pd, 0, sizeof(*pd));
	pd->pd_ops = ops;
	pd->pd_bus = bus;
	pd->pd_dds = *dds;
	pd->pd_pri = dds->vd_intr_priority > 0 ? dds->vd_intr_priority : INTCLASS2;
	pd->pd_freeev = EVENT_NULL;
	lock_alloc(&pd->pd_lock, LOCK_ALLOC_PIN, 4, (short)slot);
	simple_lock_init(&pd->pd_lock);

	if ((err = pd_negotiate(pd)) != 0)
		goto fail;
	taglen = ops->config_read8(bus, 0) | (ops->config_read8(bus, 1) << 8);
	if (taglen == 0 || taglen > PD_TAG_MAX) {
		kmsg("9p: %s: mount tag of %d bytes\n", dds->vd_name, taglen);
		err = ENODEV;
		goto fail;
	}
	for (i = 0; i < taglen; i++)
		pd->pd_tag[i] = (char)ops->config_read8(bus, 2 + i);
	if ((err = pd_queue_init(pd)) != 0 || (err = pd_reqs_init(pd)) != 0)
		goto fail;
	ops->set_status(bus, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER |
	    VIRTIO_S_FEATURES_OK | VIRTIO_S_DRIVER_OK);

	err = ops->intr_connect(bus, pd);
	if (err == VIRTIO_NO_INTR) {
		struct trb *t;

		kmsg("9p: %s has no interrupt, polling\n", dds->vd_name);
		if ((t = talloc()) == 0) {
			err = ENOMEM;
			goto fail;
		}
		t->flags = 0;
		t->timeout.it_value.tv_sec = 0;
		t->timeout.it_value.tv_nsec = PD_POLL_NS;
		t->func = (void (*)())pd_poll_tick;
		t->t_func_addr = (caddr_t)pd;
		t->ipri = pd->pd_pri;
		pd->pd_poll = t;
		pd->pd_polled = 1;
		tstart(t);
	} else if (err != 0) {
		goto fail;
	} else {
		pd->pd_intr_connected = 1;
		(void)ops->intr_ack(bus);
		virtq_set_no_interrupt(&pd->pd_vq, 0);
	}

	pd->pd_client.trans = &pd_transport;
	pd->pd_client.ctx = pd;
	pd->pd_client.msize = VIRTIO_9P_MSIZE;
	if ((err = p9_version(&pd->pd_client)) != 0) {
		kmsg("9p: %s: the device refused %s: error %d\n", dds->vd_name,
		    P9_DIALECT, err);
		goto fail;
	}
	kmsg("9p: %s: share \"%s\", messages of %d bytes, %d requests\n",
	    dds->vd_name, pd->pd_tag, pd->pd_client.msize, pd->pd_nreq);

	simple_lock(&pd_devs_lock);
	pd_devs[slot] = pd;
	simple_unlock(&pd_devs_lock);
	return 0;

fail:
	ops->set_status(bus, VIRTIO_S_FAILED);
	pd_teardown(pd);
	return err;
}

int
p9dev_detach(const struct virtio_dds *dds)
{
	struct p9dev *pd = 0;
	int i;

	pd_devs_init();
	simple_lock(&pd_devs_lock);
	for (i = 0; i < PD_MAX_DEVS; i++) {
		if (pd_devs[i] != 0 &&
		    strcmp(pd_devs[i]->pd_dds.vd_name, dds->vd_name) == 0) {
			pd = pd_devs[i];
			break;
		}
	}
	if (pd == 0) {
		simple_unlock(&pd_devs_lock);
		return ENXIO;
	}
	if (pd->pd_holds != 0) {
		simple_unlock(&pd_devs_lock);
		return EBUSY;
	}
	pd_devs[i] = 0;
	simple_unlock(&pd_devs_lock);
	pd_teardown(pd);
	return 0;
}

int
p9dev_count(void)
{
	int i, n = 0;

	pd_devs_init();
	simple_lock(&pd_devs_lock);
	for (i = 0; i < PD_MAX_DEVS; i++)
		if (pd_devs[i] != 0)
			n++;
	simple_unlock(&pd_devs_lock);
	return n;
}

/* -------- what the filesystem uses -------- */

struct p9dev *
p9dev_find(const char *tag)
{
	struct p9dev *pd = 0;
	int i;

	pd_devs_init();
	simple_lock(&pd_devs_lock);
	for (i = 0; i < PD_MAX_DEVS; i++) {
		if (pd_devs[i] != 0 && strcmp(pd_devs[i]->pd_tag, tag) == 0) {
			pd = pd_devs[i];
			pd->pd_holds++;
			break;
		}
	}
	simple_unlock(&pd_devs_lock);
	return pd;
}

void
p9dev_rele(struct p9dev *pd)
{
	simple_lock(&pd_devs_lock);
	pd->pd_holds--;
	simple_unlock(&pd_devs_lock);
}

struct p9_client *
p9dev_client(struct p9dev *pd)
{
	return &pd->pd_client;
}

p9_u32
p9dev_newfid(void)
{
	p9_u32 fid;

	/* Never P9_NOFID, never 0. */
	do {
		fid = (p9_u32)fetch_and_add(&pd_nextfid, 1);
	} while (fid == 0 || fid == P9_NOFID);
	return fid;
}
