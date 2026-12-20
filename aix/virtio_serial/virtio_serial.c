/*
 * virtio-serial (virtio-console with VIRTIO_CONSOLE_F_MULTIPORT) for AIX 7.
 *
 * Queue layout: 0/1 receive and transmit for port 0, 2/3 control receive and
 * transmit, then 2p+2 / 2p+3 for port p.  "Receive" is the guest's view.
 *
 * The Configure method (cfgvioser.c) loads this driver, gives each adapter its
 * major and 32 minor numbers, and calls the config entry with the adapter's
 * dds.  CFG_INIT attaches the device and CFG_QVPD reports its ports, for the
 * special files; CFG_TERM detaches it.
 *
 * Ports are discovered once, polling the control queue in vs_attach, before
 * the interrupt is connected: a device announces its ports in answer to
 * DEVICE_READY and the driver needs process context to answer them.  After that
 * the only control messages handled are the host end opening and closing,
 * which need no reply, so the interrupt handler never sends.
 *
 * Without an interrupt level (the dds says -1, or i_init refuses it) the rings
 * stay quiet and the device is serviced from a timer instead.
 *
 * Locking: sc_lock is a simple lock taken with disable_lock at the adapter's
 * interrupt priority and covers the queues and all port state.  It is never
 * held across uiomove; e_sleep_thread drops it while asleep.  A port's readers
 * and writers are each serialized by a busy flag under it.
 *
 * Memory: POWER keeps DMA coherent, so buffers need no cache maintenance, only
 * a sync before the device may look (vq_sync_ops' mb).  Every buffer lies
 * within one page, whose real address is what the device is given.
 */
#include <sys/types.h>
#include <sys/conf.h>
#include <sys/device.h>
#include <sys/errno.h>
#include <sys/file.h>
#include <sys/intr.h>
#include <sys/ioctl.h>
#include <sys/lock_alloc.h>
#include <sys/lock_def.h>
#include <sys/malloc.h>
#include <sys/pin.h>
#include <sys/poll.h>
#include <sys/sleep.h>
#include <sys/sysmacros.h>
#include <sys/timer.h>
#include <sys/uio.h>

#include "kutil.h"
#include "virtio_bus.h"
#include "virtio_serial.h"
#include "virtq.h"

#define VIRTIO_F_VERSION_1_HI	0x1		/* bit 32, in feature word 1 */
#define VIRTIO_CONSOLE_F_MULTIPORT 0x2		/* bit 1, in feature word 0 */

/* Control events (virtio 1.x 5.3.6.2). */
#define CTL_DEVICE_READY	0
#define CTL_DEVICE_ADD		1
#define CTL_DEVICE_REMOVE	2
#define CTL_PORT_READY		3
#define CTL_CONSOLE_PORT	4
#define CTL_RESIZE		5
#define CTL_PORT_OPEN		6
#define CTL_PORT_NAME		7
#define CTL_HDR_BYTES		8

#define VS_QSIZE		16	/* entries in every ring */
#define VS_PORT_BUFS		8	/* per direction, per port */
#define VS_BUF_BYTES		4096
#define VS_CTL_BUFS		VS_QSIZE
#define VS_CTL_BYTES		256

/* How long vs_attach polls for the port handshake, in milliseconds. */
#define VS_HANDSHAKE_MS		5000
/* With every port answered, how long the control queue must stay quiet. */
#define VS_QUIET_MS		200
/* Service interval without an interrupt, in nanoseconds. */
#define VS_POLL_NS		10000000

#define CTLQ_RX			2
#define CTLQ_TX			3
#define PORT_RXQ(p)		((p) == 0 ? 0 : 2 * (p) + 2)
#define PORT_TXQ(p)		((p) == 0 ? 1 : 2 * (p) + 3)

#define VS_READY_EVENTS		(POLLIN | POLLRDNORM)

struct vs_buf {
	struct vs_buf	*b_next;
	unsigned char	*b_data;
	uint64_t	b_bus;
	unsigned int	b_cap;
	unsigned int	b_len;		/* bytes the device wrote */
	unsigned int	b_off;		/* bytes already read */
};

/* An array of buffers in one allocation, each within a page. */
struct vs_bufs {
	struct vs_buf	*a_buf;
	unsigned int	a_count;
	void		*a_mem;
};

struct vs_queue {
	struct virtq	q_vq;
	void		*q_rings;
	void		*q_cookies[VS_QSIZE];
};

struct virtio_serial_softc;

struct vs_port {
	struct virtio_serial_softc *p_sc;
	unsigned int	p_id;
	dev_t		p_devno;	/* for selnotify */
	unsigned int	p_flags;	/* VIRTIO_SERIAL_F_* */
	int		p_answered;	/* we sent PORT_READY */
	int		p_open;
	int		p_rbusy;	/* a reader is in vs_read */
	int		p_wbusy;
	char		p_name[VIRTIO_SERIAL_NAME_MAX];
	struct vs_bufs	p_bufs;		/* all of them, for freeing */
	struct vs_buf	*p_rx_head;	/* filled, not yet read */
	struct vs_buf	*p_rx_tail;
	struct vs_buf	*p_tx_free;
	tid_t		p_rev;		/* readers wait here */
	tid_t		p_wev;		/* writers, and the busy flags' waiters */
	unsigned short	p_selevents;	/* what select is waiting for */
};

struct virtio_serial_softc {
	const struct virtio_bus_ops *sc_ops;
	void		*sc_bus;
	struct virtio_dds sc_dds;
	unsigned int	sc_unit;
	int		sc_pri;		/* interrupt priority: what disable_lock takes */
	Simple_lock	sc_lock;
	int		sc_openbusy;	/* serializes open and close */
	tid_t		sc_openev;
	unsigned int	sc_nports;
	unsigned int	sc_nqueues;
	struct vs_queue	*sc_queues;
	struct vs_port	*sc_ports;
	struct vs_bufs	sc_ctl_bufs;	/* VS_CTL_BUFS * 2 */
	struct vs_buf	*sc_ctl_tx_free;
	int		sc_intr_connected;
	int		sc_attached;	/* handshake done: ports are final */
	int		sc_polled;	/* no interrupt: serviced by sc_poll */
	int		sc_poll_stop;	/* under sc_lock: do not re-arm */
	struct trb	*sc_poll;
};

static struct virtio_serial_softc *vs_units[VIRTIO_SERIAL_MAX_UNITS];
static int vs_nunits;

#define LOCK(sc)	disable_lock((sc)->sc_pri, &(sc)->sc_lock)
#define UNLOCK(sc, s)	unlock_enable((s), &(sc)->sc_lock)

/* Sleep on ev with sc_lock held; it is held again on return.  0 or EINTR. */
static int
vs_sleep(struct virtio_serial_softc *sc, tid_t *ev)
{
	if (e_sleep_thread(ev, &sc->sc_lock, LOCK_HANDLER | INTERRUPTIBLE) ==
	    THREAD_INTERRUPTED)
		return EINTR;
	return 0;
}

/* The same, for a wait a signal may not end: close. */
static void
vs_sleep_nosig(struct virtio_serial_softc *sc, tid_t *ev)
{
	(void)e_sleep_thread(ev, &sc->sc_lock, LOCK_HANDLER);
}

/* -------- allocation -------- */

static void
vs_bufs_free(struct vs_bufs *a)
{
	if (a->a_buf != 0)
		xmfree(a->a_buf, pinned_heap);
	vdma_free(a->a_mem);
	a->a_buf = 0;
	a->a_mem = 0;
}

/* count buffers of cap bytes; cap divides a page, so none crosses one. */
static int
vs_bufs_alloc(struct vs_bufs *a, unsigned int count, unsigned int cap)
{
	unsigned int i;

	a->a_count = count;
	a->a_buf = xmalloc(count * sizeof(*a->a_buf), 3, pinned_heap);
	a->a_mem = vdma_alloc((size_t)count * cap);
	if (a->a_buf == 0 || a->a_mem == 0) {
		vs_bufs_free(a);
		return ENOMEM;
	}
	memset(a->a_buf, 0, count * sizeof(*a->a_buf));
	for (i = 0; i < count; i++) {
		a->a_buf[i].b_data = (unsigned char *)a->a_mem + (size_t)i * cap;
		a->a_buf[i].b_cap = cap;
		a->a_buf[i].b_bus = vdma_addr(a->a_buf[i].b_data);
	}
	return 0;
}

/* -------- queues -------- */

/* The three rings of a queue in one page: 256 + 64 + 192 bytes. */
#define VS_ALIGN(n)		(((n) + 63) & ~(size_t)63)

static int
vs_queue_init(struct virtio_serial_softc *sc, unsigned int qi)
{
	struct vs_queue *q = &sc->sc_queues[qi];
	const struct virtio_bus_ops *ops = sc->sc_ops;
	size_t dlen, alen, ulen;
	unsigned char *mem;
	unsigned int max;

	max = ops->queue_max(sc->sc_bus, qi);
	if (max < VS_QSIZE) {
		kmsg("virtio_serial: queue %d holds only %d entries\n", qi, max);
		return EIO;
	}
	dlen = VS_ALIGN(VQ_DESC_BYTES(VS_QSIZE));
	alen = VS_ALIGN(VQ_AVAIL_BYTES(VS_QSIZE));
	ulen = VS_ALIGN(VQ_USED_BYTES(VS_QSIZE));
	mem = vdma_alloc(dlen + alen + ulen);
	if (mem == 0)
		return ENOMEM;
	q->q_rings = mem;
	if (virtq_init(&q->q_vq, VS_QSIZE, mem, mem + dlen, mem + dlen + alen,
	    q->q_cookies, &vdma_sync_ops) != 0)
		return EINVAL;
	virtq_set_no_interrupt(&q->q_vq, 1);
	return ops->queue_setup(sc->sc_bus, qi, VS_QSIZE, vdma_addr(mem),
	    vdma_addr(mem + dlen), vdma_addr(mem + dlen + alen));
}

static void
vs_kick(struct virtio_serial_softc *sc, unsigned int qi)
{
	if (virtq_publish(&sc->sc_queues[qi].q_vq) > 0)
		sc->sc_ops->notify(sc->sc_bus, qi);
}

/* Give a buffer to the device to fill.  sc_lock held, or still single threaded. */
static void
vs_post_rx(struct virtio_serial_softc *sc, unsigned int qi, struct vs_buf *b)
{
	b->b_len = 0;
	b->b_off = 0;
	(void)virtq_add(&sc->sc_queues[qi].q_vq, b->b_bus, b->b_cap, 1, b);
}

/* -------- control queue -------- */

static void
vs_put_le32(unsigned char *p, uint32_t v)
{
	p[0] = (unsigned char)v;
	p[1] = (unsigned char)(v >> 8);
	p[2] = (unsigned char)(v >> 16);
	p[3] = (unsigned char)(v >> 24);
}

static void
vs_ctl_tx_reclaim(struct virtio_serial_softc *sc)
{
	struct vs_buf *b;

	while ((b = virtq_get_used(&sc->sc_queues[CTLQ_TX].q_vq, 0)) != 0) {
		b->b_next = sc->sc_ctl_tx_free;
		sc->sc_ctl_tx_free = b;
	}
}

/*
 * Send a control message.  Process context only: when every control buffer is
 * with the device this waits for it, which takes no longer than the device's
 * next service pass.
 */
static int
vs_ctl_send(struct virtio_serial_softc *sc, unsigned int id, unsigned int event,
    unsigned int value)
{
	struct vs_buf *b;
	int s, tries;

	s = LOCK(sc);
	for (tries = 0; ; tries++) {
		vs_ctl_tx_reclaim(sc);
		if ((b = sc->sc_ctl_tx_free) != 0)
			break;
		UNLOCK(sc, s);
		if (tries >= VS_HANDSHAKE_MS) {
			kmsg("virtio_serial: control queue stuck\n");
			return EIO;
		}
		kdelay_us(1000);
		s = LOCK(sc);
	}
	sc->sc_ctl_tx_free = b->b_next;
	vs_put_le32(b->b_data, id);
	b->b_data[4] = (unsigned char)event;
	b->b_data[5] = (unsigned char)(event >> 8);
	b->b_data[6] = (unsigned char)value;
	b->b_data[7] = (unsigned char)(value >> 8);
	(void)virtq_add(&sc->sc_queues[CTLQ_TX].q_vq, b->b_bus, CTL_HDR_BYTES, 0, b);
	vs_kick(sc, CTLQ_TX);
	UNLOCK(sc, s);
	return 0;
}

/*
 * One control message from the device.  sc_lock held; may not send, since this
 * also runs in the interrupt handler.
 */
static void
vs_ctl_handle(struct virtio_serial_softc *sc, struct vs_buf *b)
{
	unsigned char *m = b->b_data;
	uint32_t id;
	unsigned int event, value, len;
	struct vs_port *p;

	if (b->b_len < CTL_HDR_BYTES)
		return;
	id = (uint32_t)m[0] | ((uint32_t)m[1] << 8) | ((uint32_t)m[2] << 16) |
	    ((uint32_t)m[3] << 24);
	event = m[4] | (m[5] << 8);
	value = m[6] | (m[7] << 8);
	if (id >= sc->sc_nports) {
		kmsg("virtio_serial: control event %d for port %d of %d\n",
		    event, id, sc->sc_nports);
		return;
	}
	p = &sc->sc_ports[id];

	switch (event) {
	case CTL_DEVICE_ADD:
		/* Ports are published once, in vs_attach. */
		if (sc->sc_attached)
			kmsg("virtio_serial: port %d added late, ignored\n", id);
		else
			p->p_flags |= VIRTIO_SERIAL_F_PRESENT;
		break;
	case CTL_DEVICE_REMOVE:
		kmsg("virtio_serial: port %d removed, ignored\n", id);
		break;
	case CTL_CONSOLE_PORT:
		if (value != 0)
			p->p_flags |= VIRTIO_SERIAL_F_CONSOLE;
		break;
	case CTL_PORT_NAME:
		len = b->b_len - CTL_HDR_BYTES;
		if (len >= VIRTIO_SERIAL_NAME_MAX)
			len = VIRTIO_SERIAL_NAME_MAX - 1;
		memcpy(p->p_name, m + CTL_HDR_BYTES, len);
		p->p_name[len] = 0;
		break;
	case CTL_PORT_OPEN:
		if (value != 0)
			p->p_flags |= VIRTIO_SERIAL_F_HOST_OPEN;
		else
			p->p_flags &= ~VIRTIO_SERIAL_F_HOST_OPEN;
		/* A reader waiting on a host that left sees end of file. */
		e_wakeup(&p->p_rev);
		break;
	default:
		break;
	}
}

/* Consume what the device sent on the control queue.  sc_lock held. */
static int
vs_ctl_rx(struct virtio_serial_softc *sc)
{
	struct virtq *vq = &sc->sc_queues[CTLQ_RX].q_vq;
	struct vs_buf *b;
	vq_u32 len;
	int n = 0;

	while ((b = virtq_get_used(vq, &len)) != 0) {
		b->b_len = len <= b->b_cap ? len : b->b_cap;
		vs_ctl_handle(sc, b);
		vs_post_rx(sc, CTLQ_RX, b);
		n++;
	}
	if (n != 0)
		vs_kick(sc, CTLQ_RX);
	return n;
}

/*
 * Poll the control queue through DEVICE_READY, DEVICE_ADD and PORT_READY until
 * every port has been answered and the device has gone quiet, so that names
 * have arrived before the special files are made.
 */
static int
vs_handshake(struct virtio_serial_softc *sc)
{
	unsigned int i, unanswered = 0;
	int s, ms, err, n, quiet = 0;

	if ((err = vs_ctl_send(sc, 0, CTL_DEVICE_READY, 1)) != 0)
		return err;
	for (ms = 0; ms < VS_HANDSHAKE_MS; ms++) {
		s = LOCK(sc);
		n = vs_ctl_rx(sc);
		UNLOCK(sc, s);
		quiet = n != 0 ? 0 : quiet + 1;

		unanswered = 0;
		for (i = 0; i < sc->sc_nports; i++) {
			struct vs_port *p = &sc->sc_ports[i];

			if (!(p->p_flags & VIRTIO_SERIAL_F_PRESENT)) {
				unanswered++;
			} else if (!p->p_answered) {
				p->p_answered = 1;
				if ((err = vs_ctl_send(sc, i, CTL_PORT_READY, 1)) != 0)
					return err;
				quiet = 0;
			}
		}
		if (unanswered == 0 && quiet >= VS_QUIET_MS)
			return 0;
		/* Ports the device has fewer of than it may: quiet is enough. */
		if (quiet >= VS_QUIET_MS && unanswered < sc->sc_nports)
			return 0;
		kdelay_us(1000);
	}
	if (unanswered == sc->sc_nports) {
		kmsg("virtio_serial: the device announced no ports\n");
		return EIO;
	}
	return 0;
}

/* -------- data path -------- */

/* Collect filled receive buffers and finished transmits.  sc_lock held. */
static void
vs_port_service(struct virtio_serial_softc *sc, struct vs_port *p, int *rx, int *tx)
{
	struct vs_buf *b;
	vq_u32 len;

	*rx = *tx = 0;
	if (p->p_bufs.a_buf == 0)
		return;
	while ((b = virtq_get_used(&sc->sc_queues[PORT_RXQ(p->p_id)].q_vq,
	    &len)) != 0) {
		b->b_len = len <= b->b_cap ? len : b->b_cap;
		b->b_off = 0;
		b->b_next = 0;
		if (b->b_len == 0) {
			vs_post_rx(sc, PORT_RXQ(p->p_id), b);
			vs_kick(sc, PORT_RXQ(p->p_id));
			continue;
		}
		if (p->p_rx_tail != 0)
			p->p_rx_tail->b_next = b;
		else
			p->p_rx_head = b;
		p->p_rx_tail = b;
		*rx = 1;
	}
	while ((b = virtq_get_used(&sc->sc_queues[PORT_TXQ(p->p_id)].q_vq,
	    0)) != 0) {
		b->b_next = p->p_tx_free;
		p->p_tx_free = b;
		*tx = 1;
	}
}

/* What a select on the port would report now.  sc_lock held. */
static unsigned short
vs_port_events(struct vs_port *p)
{
	unsigned short ev = 0;

	/* A host end that is not connected reads as end of file. */
	if (p->p_rx_head != 0 || !(p->p_flags & VIRTIO_SERIAL_F_HOST_OPEN))
		ev |= VS_READY_EVENTS;
	if (p->p_tx_free != 0)
		ev |= POLLOUT;
	return ev;
}

static void
vs_service(struct virtio_serial_softc *sc)
{
	unsigned short notify[VIRTIO_SERIAL_MAX_PORTS];
	unsigned int i;
	int s, rx, tx;

	s = LOCK(sc);
	(void)vs_ctl_rx(sc);
	vs_ctl_tx_reclaim(sc);
	for (i = 0; i < sc->sc_nports; i++) {
		struct vs_port *p = &sc->sc_ports[i];
		unsigned short ev;

		notify[i] = 0;
		if (!(p->p_flags & VIRTIO_SERIAL_F_PRESENT))
			continue;
		vs_port_service(sc, p, &rx, &tx);
		if (rx)
			e_wakeup(&p->p_rev);
		if (tx)
			e_wakeup(&p->p_wev);
		ev = vs_port_events(p) & p->p_selevents;
		if (ev != 0) {
			p->p_selevents &= ~ev;
			notify[i] = ev;
		}
	}
	UNLOCK(sc, s);

	for (i = 0; i < sc->sc_nports; i++)
		if (notify[i] != 0)
			selnotify((long)sc->sc_ports[i].p_devno, 0, notify[i]);
}

static void
vs_intr(void *arg)
{
	vs_service(arg);
}

static void
vs_poll_tick(struct trb *t)
{
	struct virtio_serial_softc *sc = (struct virtio_serial_softc *)t->t_func_addr;
	int s;

	vs_service(sc);
	s = LOCK(sc);
	if (!sc->sc_poll_stop) {
		t->timeout.it_value.tv_sec = 0;
		t->timeout.it_value.tv_nsec = VS_POLL_NS;
		tstart(t);
	}
	UNLOCK(sc, s);
}

static int
vs_poll_start(struct virtio_serial_softc *sc)
{
	struct trb *t;

	if ((t = talloc()) == 0)
		return ENOMEM;
	t->flags = 0;
	t->timeout.it_value.tv_sec = 0;
	t->timeout.it_value.tv_nsec = VS_POLL_NS;
	t->func = (void (*)())vs_poll_tick;
	t->t_func_addr = (caddr_t)sc;
	t->ipri = sc->sc_pri;
	sc->sc_poll = t;
	sc->sc_polled = 1;
	tstart(t);
	return 0;
}

static void
vs_poll_stop(struct virtio_serial_softc *sc)
{
	int s;

	if (sc->sc_poll == 0)
		return;
	s = LOCK(sc);
	sc->sc_poll_stop = 1;
	UNLOCK(sc, s);
	/* tstop fails while the handler runs; it does not re-arm after this. */
	while (tstop(sc->sc_poll) != 0)
		kdelay_us(1000);
	tfree(sc->sc_poll);
	sc->sc_poll = 0;
}

/* -------- attach and detach -------- */

static void
vs_teardown(struct virtio_serial_softc *sc)
{
	unsigned int i;

	vs_poll_stop(sc);
	/* A reset stops the device using any ring or buffer. */
	sc->sc_ops->set_status(sc->sc_bus, 0);
	if (sc->sc_intr_connected)
		sc->sc_ops->intr_disconnect(sc->sc_bus, sc);
	for (i = 0; sc->sc_ports != 0 && i < sc->sc_nports; i++)
		vs_bufs_free(&sc->sc_ports[i].p_bufs);
	if (sc->sc_ports != 0)
		xmfree(sc->sc_ports, pinned_heap);
	for (i = 0; sc->sc_queues != 0 && i < sc->sc_nqueues; i++)
		vdma_free(sc->sc_queues[i].q_rings);
	if (sc->sc_queues != 0)
		xmfree(sc->sc_queues, pinned_heap);
	vs_bufs_free(&sc->sc_ctl_bufs);
	virtio_pci_detach(sc->sc_bus);
	lock_free(&sc->sc_lock);
	xmfree(sc, pinned_heap);
}

static int
vs_negotiate(struct virtio_serial_softc *sc)
{
	const struct virtio_bus_ops *ops = sc->sc_ops;
	uint32_t f0, f1;

	ops->set_status(sc->sc_bus, 0);
	ops->set_status(sc->sc_bus, VIRTIO_S_ACKNOWLEDGE);
	ops->set_status(sc->sc_bus, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER);

	f0 = ops->get_features(sc->sc_bus, 0);
	f1 = ops->get_features(sc->sc_bus, 1);
	if (!(f1 & VIRTIO_F_VERSION_1_HI)) {
		kmsg("virtio_serial: device is not virtio 1.x\n");
		return ENODEV;
	}
	if (!(f0 & VIRTIO_CONSOLE_F_MULTIPORT)) {
		kmsg("virtio_serial: device has no multiport feature\n");
		return ENODEV;
	}
	ops->set_features(sc->sc_bus, 0, VIRTIO_CONSOLE_F_MULTIPORT);
	ops->set_features(sc->sc_bus, 1, VIRTIO_F_VERSION_1_HI);
	ops->set_status(sc->sc_bus, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER |
	    VIRTIO_S_FEATURES_OK);
	if (!(ops->get_status(sc->sc_bus) & VIRTIO_S_FEATURES_OK)) {
		kmsg("virtio_serial: device refused our features\n");
		return ENODEV;
	}
	return 0;
}

static int
vs_attach(dev_t devno, const struct virtio_dds *dds,
    struct virtio_serial_softc **scp)
{
	struct virtio_serial_softc *sc;
	const struct virtio_bus_ops *ops;
	void *bus;
	unsigned int i, nports;
	int err;

	static const struct virtio_driver vs_driver = {
		"virtio_serial", VIRTIO_ID_CONSOLE, vs_intr,
	};

	if ((err = virtio_pci_attach(&vs_driver, dds, &ops, &bus)) != 0)
		return err;
	sc = xmalloc(sizeof(*sc), 3, pinned_heap);
	if (sc == 0) {
		virtio_pci_detach(bus);
		return ENOMEM;
	}
	memset(sc, 0, sizeof(*sc));
	sc->sc_ops = ops;
	sc->sc_bus = bus;
	sc->sc_dds = *dds;
	sc->sc_unit = VIRTIO_SERIAL_UNIT(minor_num(devno));
	sc->sc_pri = dds->vd_intr_priority > 0 ? dds->vd_intr_priority : INTCLASS2;
	sc->sc_openev = EVENT_NULL;
	lock_alloc(&sc->sc_lock, LOCK_ALLOC_PIN, 1, (short)sc->sc_unit);
	simple_lock_init(&sc->sc_lock);

	if ((err = vs_negotiate(sc)) != 0)
		goto fail;

	/* max_nr_ports, little-endian at config offset 4. */
	nports = ops->config_read8(bus, 4) | (ops->config_read8(bus, 5) << 8) |
	    (ops->config_read8(bus, 6) << 16) | (ops->config_read8(bus, 7) << 24);
	if (nports == 0 || nports > VIRTIO_SERIAL_MAX_PORTS) {
		kmsg("virtio_serial: device has %d ports\n", nports);
		err = ENODEV;
		goto fail;
	}
	sc->sc_nports = nports;
	sc->sc_nqueues = 2 + 2 * nports;
	sc->sc_ports = xmalloc(nports * sizeof(*sc->sc_ports), 3, pinned_heap);
	sc->sc_queues = xmalloc(sc->sc_nqueues * sizeof(*sc->sc_queues), 3,
	    pinned_heap);
	if (sc->sc_ports == 0 || sc->sc_queues == 0) {
		err = ENOMEM;
		goto fail;
	}
	memset(sc->sc_ports, 0, nports * sizeof(*sc->sc_ports));
	memset(sc->sc_queues, 0, sc->sc_nqueues * sizeof(*sc->sc_queues));
	for (i = 0; i < nports; i++) {
		struct vs_port *p = &sc->sc_ports[i];

		p->p_sc = sc;
		p->p_id = i;
		p->p_devno = makedev64(major_num(devno),
		    VIRTIO_SERIAL_MINOR(sc->sc_unit, i));
		p->p_rev = EVENT_NULL;
		p->p_wev = EVENT_NULL;
	}
	for (i = 0; i < sc->sc_nqueues; i++) {
		if ((err = vs_queue_init(sc, i)) != 0)
			goto fail;
	}

	/* VS_CTL_BUFS for each control direction. */
	if ((err = vs_bufs_alloc(&sc->sc_ctl_bufs, VS_CTL_BUFS * 2,
	    VS_CTL_BYTES)) != 0)
		goto fail;
	for (i = 0; i < VS_CTL_BUFS; i++) {
		struct vs_buf *tx = &sc->sc_ctl_bufs.a_buf[VS_CTL_BUFS + i];

		vs_post_rx(sc, CTLQ_RX, &sc->sc_ctl_bufs.a_buf[i]);
		tx->b_next = sc->sc_ctl_tx_free;
		sc->sc_ctl_tx_free = tx;
	}

	ops->set_status(bus, VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER |
	    VIRTIO_S_FEATURES_OK | VIRTIO_S_DRIVER_OK);
	vs_kick(sc, CTLQ_RX);

	if ((err = vs_handshake(sc)) != 0)
		goto fail;
	sc->sc_attached = 1;
	for (i = 0; i < nports; i++) {
		struct vs_port *p = &sc->sc_ports[i];

		if (p->p_flags & VIRTIO_SERIAL_F_PRESENT)
			kmsg("virtio_serial: %s port %d%s%s%s\n", dds->vd_name, i,
			    p->p_name[0] != 0 ? " " : "", p->p_name,
			    (p->p_flags & VIRTIO_SERIAL_F_CONSOLE) ? " (console)" : "");
	}

	err = ops->intr_connect(bus, sc);
	if (err == VIRTIO_NO_INTR) {
		kmsg("virtio_serial: %s has no interrupt, polling\n", dds->vd_name);
		if ((err = vs_poll_start(sc)) != 0)
			goto fail;
		*scp = sc;
		return 0;
	}
	if (err != 0)
		goto fail;
	sc->sc_intr_connected = 1;
	/* Interrupts from here on; a sweep for what came before they were on. */
	(void)ops->intr_ack(bus);
	for (i = 0; i < sc->sc_nqueues; i++)
		virtq_set_no_interrupt(&sc->sc_queues[i].q_vq, 0);
	vs_service(sc);
	*scp = sc;
	return 0;

fail:
	ops->set_status(bus, VIRTIO_S_FAILED);
	vs_teardown(sc);
	return err;
}

static int
vs_detach(struct virtio_serial_softc *sc)
{
	unsigned int i;
	int s;

	s = LOCK(sc);
	for (i = 0; i < sc->sc_nports; i++) {
		if (sc->sc_ports[i].p_open || sc->sc_openbusy) {
			UNLOCK(sc, s);
			return EBUSY;
		}
	}
	UNLOCK(sc, s);
	vs_teardown(sc);
	return 0;
}

/* -------- character device -------- */

static struct vs_port *
vs_port_of(dev_t devno)
{
	unsigned int m = minor_num(devno);
	unsigned int unit = VIRTIO_SERIAL_UNIT(m), port = VIRTIO_SERIAL_PORT(m);
	struct virtio_serial_softc *sc;

	if (unit >= VIRTIO_SERIAL_MAX_UNITS || (sc = vs_units[unit]) == 0 ||
	    port >= sc->sc_nports ||
	    !(sc->sc_ports[port].p_flags & VIRTIO_SERIAL_F_PRESENT))
		return 0;
	return &sc->sc_ports[port];
}

/* First open of a port: its data buffers, half for each direction. */
static int
vs_port_alloc_bufs(struct virtio_serial_softc *sc, struct vs_port *p)
{
	struct vs_bufs a;
	unsigned int i;
	int s, err;

	if ((err = vs_bufs_alloc(&a, VS_PORT_BUFS * 2, VS_BUF_BYTES)) != 0)
		return err;
	s = LOCK(sc);
	p->p_bufs = a;
	for (i = 0; i < VS_PORT_BUFS; i++) {
		struct vs_buf *tx = &a.a_buf[VS_PORT_BUFS + i];

		vs_post_rx(sc, PORT_RXQ(p->p_id), &a.a_buf[i]);
		tx->b_next = p->p_tx_free;
		p->p_tx_free = tx;
	}
	vs_kick(sc, PORT_RXQ(p->p_id));
	UNLOCK(sc, s);
	return 0;
}

/*
 * Give back what a program did not read.  Run at close, and again at open in
 * case the device delivered more before it saw the close.
 */
static void
vs_port_discard_rx(struct virtio_serial_softc *sc, struct vs_port *p)
{
	struct vs_buf *b;
	int s, posted = 0;

	s = LOCK(sc);
	while ((b = p->p_rx_head) != 0) {
		p->p_rx_head = b->b_next;
		vs_post_rx(sc, PORT_RXQ(p->p_id), b);
		posted = 1;
	}
	p->p_rx_tail = 0;
	if (posted)
		vs_kick(sc, PORT_RXQ(p->p_id));
	UNLOCK(sc, s);
}

/* Open and close run one at a time per adapter.  Close's wait is not interruptible. */
static int
vs_open_enter(struct virtio_serial_softc *sc, int sig)
{
	int s, err = 0;

	s = LOCK(sc);
	while (sc->sc_openbusy && err == 0) {
		if (sig)
			err = vs_sleep(sc, &sc->sc_openev);
		else
			vs_sleep_nosig(sc, &sc->sc_openev);
	}
	if (err == 0)
		sc->sc_openbusy = 1;
	UNLOCK(sc, s);
	return err;
}

static void
vs_open_leave(struct virtio_serial_softc *sc)
{
	int s;

	s = LOCK(sc);
	sc->sc_openbusy = 0;
	e_wakeup(&sc->sc_openev);
	UNLOCK(sc, s);
}

/*ARGSUSED*/
static int
vs_open(dev_t devno, ulong devflag, chan_t chan, int ext)
{
	struct vs_port *p = vs_port_of(devno);
	struct virtio_serial_softc *sc;
	int err;

	if (p == 0)
		return ENXIO;
	sc = p->p_sc;
	if ((err = vs_open_enter(sc, 1)) != 0)
		return err;
	if (p->p_open) {
		vs_open_leave(sc);
		return EBUSY;
	}
	if (p->p_bufs.a_buf == 0 && (err = vs_port_alloc_bufs(sc, p)) != 0) {
		vs_open_leave(sc);
		return err;
	}
	vs_port_discard_rx(sc, p);
	if ((err = vs_ctl_send(sc, p->p_id, CTL_PORT_OPEN, 1)) == 0)
		p->p_open = 1;
	vs_open_leave(sc);
	return err;
}

/*ARGSUSED*/
static int
vs_close(dev_t devno, chan_t chan, int ext)
{
	struct vs_port *p = vs_port_of(devno);
	struct virtio_serial_softc *sc;
	int s;

	if (p == 0)
		return ENXIO;
	sc = p->p_sc;
	(void)vs_open_enter(sc, 0);
	(void)vs_ctl_send(sc, p->p_id, CTL_PORT_OPEN, 0);
	vs_port_discard_rx(sc, p);
	s = LOCK(sc);
	p->p_open = 0;
	p->p_selevents = 0;
	UNLOCK(sc, s);
	vs_open_leave(sc);
	return 0;
}

/* Take a port's busy flag, sleeping on ev while another holds it.  sc_lock held. */
static int
vs_busy_enter(struct virtio_serial_softc *sc, int *busy, tid_t *ev)
{
	int err = 0;

	while (*busy && err == 0)
		err = vs_sleep(sc, ev);
	if (err == 0)
		*busy = 1;
	return err;
}

/*ARGSUSED*/
static int
vs_read(dev_t devno, struct uio *uio, chan_t chan, int ext)
{
	struct vs_port *p = vs_port_of(devno);
	struct virtio_serial_softc *sc;
	struct vs_buf *b;
	size_t n;
	int s, err = 0, moved = 0;

	if (p == 0)
		return ENXIO;
	sc = p->p_sc;
	s = LOCK(sc);
	if ((err = vs_busy_enter(sc, &p->p_rbusy, &p->p_rev)) != 0) {
		UNLOCK(sc, s);
		return err;
	}
	while (uio->uio_resid > 0) {
		while ((b = p->p_rx_head) == 0) {
			/* Never sleep with bytes to return. */
			if (moved || !(p->p_flags & VIRTIO_SERIAL_F_HOST_OPEN))
				goto out;
			if (uio->uio_fmode & (FNONBLOCK | FNDELAY)) {
				err = EAGAIN;
				goto out;
			}
			if ((err = vs_sleep(sc, &p->p_rev)) != 0)
				goto out;
		}
		UNLOCK(sc, s);

		/* This is the only reader, and the service path only appends. */
		n = b->b_len - b->b_off;
		if (n > (size_t)uio->uio_resid)
			n = (size_t)uio->uio_resid;
		err = uiomove((caddr_t)(b->b_data + b->b_off), (long)n, UIO_READ, uio);
		s = LOCK(sc);
		if (err != 0)
			break;
		moved = 1;
		b->b_off += n;
		if (b->b_off == b->b_len) {
			p->p_rx_head = b->b_next;
			if (p->p_rx_head == 0)
				p->p_rx_tail = 0;
			vs_post_rx(sc, PORT_RXQ(p->p_id), b);
			vs_kick(sc, PORT_RXQ(p->p_id));
		}
	}
out:
	p->p_rbusy = 0;
	e_wakeup(&p->p_rev);
	UNLOCK(sc, s);
	return moved ? 0 : err;
}

/*ARGSUSED*/
static int
vs_write(dev_t devno, struct uio *uio, chan_t chan, int ext)
{
	struct vs_port *p = vs_port_of(devno);
	struct virtio_serial_softc *sc;
	struct vs_buf *b;
	size_t n;
	int s, err = 0, moved = 0;

	if (p == 0)
		return ENXIO;
	sc = p->p_sc;
	s = LOCK(sc);
	if ((err = vs_busy_enter(sc, &p->p_wbusy, &p->p_wev)) != 0) {
		UNLOCK(sc, s);
		return err;
	}
	while (uio->uio_resid > 0) {
		while ((b = p->p_tx_free) == 0) {
			if (moved)
				goto out;
			if (uio->uio_fmode & (FNONBLOCK | FNDELAY)) {
				err = EAGAIN;
				goto out;
			}
			if ((err = vs_sleep(sc, &p->p_wev)) != 0)
				goto out;
		}
		p->p_tx_free = b->b_next;
		UNLOCK(sc, s);

		n = (size_t)uio->uio_resid;
		if (n > b->b_cap)
			n = b->b_cap;
		err = uiomove((caddr_t)b->b_data, (long)n, UIO_WRITE, uio);
		s = LOCK(sc);
		if (err != 0) {
			b->b_next = p->p_tx_free;
			p->p_tx_free = b;
			break;
		}
		moved = 1;
		(void)virtq_add(&sc->sc_queues[PORT_TXQ(p->p_id)].q_vq, b->b_bus,
		    (vq_u32)n, 0, b);
		vs_kick(sc, PORT_TXQ(p->p_id));
	}
out:
	p->p_wbusy = 0;
	e_wakeup(&p->p_wev);
	UNLOCK(sc, s);
	return moved ? 0 : err;
}

/*ARGSUSED*/
static int
vs_ioctl(dev_t devno, int cmd, long arg, ulong devflag, chan_t chan, int ext)
{
	struct vs_port *p = vs_port_of(devno);
	struct virtio_serial_softc *sc;
	struct virtio_serial_info info;
	struct vs_buf *b;
	int s, avail;

	if (p == 0)
		return ENXIO;
	sc = p->p_sc;
	switch (cmd) {
	case VIRTIO_SERIAL_GETINFO:
		memset(&info, 0, sizeof(info));
		info.vi_port = p->p_id;
		s = LOCK(sc);
		info.vi_flags = p->p_flags;
		UNLOCK(sc, s);
		memcpy(info.vi_name, p->p_name, sizeof(info.vi_name));
		return copyout(&info, (caddr_t)arg, sizeof(info)) ? EFAULT : 0;
	case FIONREAD:
		avail = 0;
		s = LOCK(sc);
		for (b = p->p_rx_head; b != 0; b = b->b_next)
			avail += b->b_len - b->b_off;
		UNLOCK(sc, s);
		return copyout(&avail, (caddr_t)arg, sizeof(avail)) ? EFAULT : 0;
	case FIONBIO:
	case FIOASYNC:
		return 0;
	default:
		return EINVAL;
	}
}

static int
vs_select(dev_t devno, ushort events, ushort *reventp, int chan)
{
	struct vs_port *p = vs_port_of(devno);
	struct virtio_serial_softc *sc;
	unsigned short ev;
	int s;

	if (p == 0)
		return ENXIO;
	sc = p->p_sc;
	s = LOCK(sc);
	ev = vs_port_events(p) & events;
	/* Not ready, and not a synchronous request: selnotify when it is. */
	if (ev == 0 && !(events & POLLSYNC))
		p->p_selevents |= events & (VS_READY_EVENTS | POLLOUT);
	UNLOCK(sc, s);
	*reventp = ev;
	return 0;
}

/* -------- configuration -------- */

static int
vs_query(struct virtio_serial_softc *sc, struct uio *uio)
{
	struct virtio_serial_ports *vp;
	unsigned int i;
	int s, err;

	vp = xmalloc(sizeof(*vp), 3, kernel_heap);
	if (vp == 0)
		return ENOMEM;
	memset(vp, 0, sizeof(*vp));
	vp->vp_nports = sc->sc_nports;
	s = LOCK(sc);
	for (i = 0; i < sc->sc_nports; i++) {
		vp->vp_port[i].vi_port = i;
		vp->vp_port[i].vi_flags = sc->sc_ports[i].p_flags;
		memcpy(vp->vp_port[i].vi_name, sc->sc_ports[i].p_name,
		    VIRTIO_SERIAL_NAME_MAX);
	}
	UNLOCK(sc, s);
	err = uiomove((caddr_t)vp, (long)(uio->uio_resid < (long)sizeof(*vp) ?
	    uio->uio_resid : (long)sizeof(*vp)), UIO_READ, uio);
	xmfree(vp, kernel_heap);
	return err;
}

int vs_config(dev_t devno, int cmd, struct uio *uio);

static struct devsw vs_devsw;

static int
vs_config_init(dev_t devno, struct uio *uio)
{
	struct virtio_dds dds;
	struct virtio_serial_softc *sc;
	unsigned int unit = VIRTIO_SERIAL_UNIT(minor_num(devno));
	int err;

	if (VIRTIO_SERIAL_PORT(minor_num(devno)) != 0 ||
	    unit >= VIRTIO_SERIAL_MAX_UNITS)
		return EINVAL;
	if (vs_units[unit] != 0)
		return EBUSY;
	memset(&dds, 0, sizeof(dds));
	if (uio->uio_resid < (long)sizeof(dds))
		return EINVAL;
	if ((err = uiomove((caddr_t)&dds, (long)sizeof(dds), UIO_WRITE, uio)) != 0)
		return err;
	if (vs_nunits == 0) {
		if ((err = pincode((int (*)())vs_config)) != 0)
			return err;
		memset(&vs_devsw, 0, sizeof(vs_devsw));
		vs_devsw.d_open = (int (*)())vs_open;
		vs_devsw.d_close = (int (*)())vs_close;
		vs_devsw.d_read = (int (*)())vs_read;
		vs_devsw.d_write = (int (*)())vs_write;
		vs_devsw.d_ioctl = (int (*)())vs_ioctl;
		vs_devsw.d_strategy = nodev;
		vs_devsw.d_ttys = 0;
		vs_devsw.d_select = (int (*)())vs_select;
		vs_devsw.d_config = (int (*)())vs_config;
		vs_devsw.d_print = nodev;
		vs_devsw.d_dump = nodev;
		vs_devsw.d_mpx = nodev;
		vs_devsw.d_revoke = nodev;
		vs_devsw.d_dsdptr = 0;
		vs_devsw.d_opts = DEV_MPSAFE | DEV_64BIT;
		if ((err = devswadd(devno, &vs_devsw)) != 0) {
			(void)unpincode((int (*)())vs_config);
			return err;
		}
	}
	err = vs_attach(devno, &dds, &sc);
	if (err == 0) {
		vs_units[unit] = sc;
		vs_nunits++;
	} else if (vs_nunits == 0) {
		(void)devswdel(devno);
		(void)unpincode((int (*)())vs_config);
	}
	return err;
}

static int
vs_config_term(dev_t devno)
{
	unsigned int unit = VIRTIO_SERIAL_UNIT(minor_num(devno));
	struct virtio_serial_softc *sc;
	int err;

	if (unit >= VIRTIO_SERIAL_MAX_UNITS || (sc = vs_units[unit]) == 0)
		return ENXIO;
	if ((err = vs_detach(sc)) != 0)
		return err;
	vs_units[unit] = 0;
	if (--vs_nunits == 0) {
		(void)devswdel(devno);
		(void)unpincode((int (*)())vs_config);
	}
	return 0;
}

/*
 * The module's entry point: sysconfig(SYS_CFGDD) from the Configure method,
 * which the configuration lock serializes.
 */
int
vs_config(dev_t devno, int cmd, struct uio *uio)
{
	unsigned int unit = VIRTIO_SERIAL_UNIT(minor_num(devno));

	switch (cmd) {
	case CFG_INIT:
		return vs_config_init(devno, uio);
	case CFG_TERM:
		return vs_config_term(devno);
	case CFG_QVPD:
		if (unit >= VIRTIO_SERIAL_MAX_UNITS || vs_units[unit] == 0)
			return ENXIO;
		return vs_query(vs_units[unit], uio);
	default:
		return EINVAL;
	}
}
