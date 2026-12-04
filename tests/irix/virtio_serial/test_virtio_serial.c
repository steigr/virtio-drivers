/*
 * Host test of irix/virtio_serial/virtio_serial.c, built as it is against tests/irix/shim and
 * the real irix/virtio/virtq.c, and driven through its entry points: virtio_serial_init and
 * _unload, open, close, read, write, ioctl, poll, and the interrupt and poll-timer paths.
 *
 * The device is a fake virtio-serial with multiport, as QEMU's (hw/char/virtio-serial-bus.c)
 * behaves: it reads the rings the way the virtio 1.x spec lays them out, by byte offset and
 * little-endian, answers DEVICE_READY with a DEVICE_ADD per port and PORT_READY with the
 * port's CONSOLE_PORT, PORT_NAME and PORT_OPEN, and moves bytes between each port's queues
 * and its host end.
 *
 *   make -C tests
 */
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "irix_kernel.h"
#include "virtio_bus.h"
#include "virtio_serial.h"
#include "virtq.h"

/* The driver's entry points, as the kernel's switch tables declare them. */
void	virtio_serial_init(void);
int	virtio_serial_unload(void);
int	virtio_serial_open(dev_t *devp, int flag, int otyp, cred_t *crp);
int	virtio_serial_close(dev_t dev, int flag, int otyp, cred_t *crp);
int	virtio_serial_read(dev_t dev, uio_t *uio, cred_t *crp);
int	virtio_serial_write(dev_t dev, uio_t *uio, cred_t *crp);
int	virtio_serial_ioctl(dev_t dev, int cmd, void *arg, int mode, cred_t *crp, int *rvalp);
int	virtio_serial_poll(dev_t dev, short events, int anyyet, short *reventsp,
	    struct pollhead **phpp, unsigned int *genp);

/* virtio 1.x 5.3.6.2 */
enum { DEVICE_READY, DEVICE_ADD, DEVICE_REMOVE, PORT_READY, CONSOLE_PORT, RESIZE, PORT_OPEN,
       PORT_NAME };

#define MAXPORTS	31
#define NQUEUES		(2 + 2 * MAXPORTS)
#define HOSTBUF		(256 * 1024)

/* -------- the fake device -------- */

struct fq {
	unsigned char	*desc, *avail, *used;
	unsigned int	num;
	uint16_t	last_avail, used_idx;
	int		enabled;
	unsigned int	notifies;
};

struct fport {
	int		exists;
	const char	*name;
	int		console;
	int		host_open;
	int		ready;		/* the guest sent PORT_READY */
	int		guest_open;	/* the guest's last PORT_OPEN */
	unsigned char	*out;		/* host to guest, not yet in a buffer */
	size_t		outlen;
	unsigned char	*in;		/* guest to host */
	size_t		inlen;
	int		send_empty;	/* deliver one zero-length buffer */
	int		tx_stall;	/* the guest's writes are left on the ring */
};

struct ctlmsg {
	uint32_t	id;
	uint16_t	event, value;
	char		data[100];
	unsigned int	datalen;
	unsigned int	rawlen;		/* nonzero: send only this many bytes */
};

static struct fdev {
	uint32_t	features[2];
	uint32_t	accepted[2];
	unsigned int	status;
	unsigned int	statuses[16];	/* every status the driver set, in order */
	unsigned int	nstatus;
	int		refuse_features;
	unsigned int	max_ports;	/* config space */
	unsigned int	queue_max;
	int		intr_result;	/* what intr_connect returns */
	int		intr_connected;
	unsigned int	isr;
	int		ctl_stall;	/* control transmits are left on the ring */
	struct fq	q[NQUEUES];
	struct fport	port[MAXPORTS];
	struct ctlmsg	ctl_out[64];	/* device to driver, queued */
	unsigned int	ctl_head, ctl_tail;
	struct ctlmsg	ctl_in[256];	/* driver to device, as received */
	unsigned int	nctl_in;
} dev;

static uint16_t rd16(const unsigned char *p) { return (uint16_t)(p[0] | p[1] << 8); }

static uint32_t
rd32(const unsigned char *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t rd64(const unsigned char *p) { return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32; }

static void
wr16(unsigned char *p, unsigned int v)
{
	p[0] = (unsigned char)v;
	p[1] = (unsigned char)(v >> 8);
}

static void
wr32(unsigned char *p, uint32_t v)
{
	wr16(p, v & 0xffff);
	wr16(p + 2, v >> 16);
}

static unsigned int rxq(unsigned int port) { return port == 0 ? 0 : 2 * (port + 1); }
static unsigned int txq(unsigned int port) { return port == 0 ? 1 : 2 * (port + 1) + 1; }
#define CTL_RXQ	2
#define CTL_TXQ	3

/* The next buffer the driver made available: its head, memory, length and flags. */
static int
fq_pop(struct fq *q, uint16_t *head, unsigned char **buf, uint32_t *len, uint16_t *flags)
{
	const unsigned char *d;

	if (!q->enabled || rd16(q->avail + 2) == q->last_avail)
		return 0;
	*head = rd16(q->avail + 4 + 2 * (q->last_avail % q->num));
	q->last_avail++;
	assert(*head < q->num);
	d = q->desc + 16 * *head;
	*buf = (unsigned char *)(uintptr_t)rd64(d);
	*len = rd32(d + 8);
	*flags = rd16(d + 12);
	assert(!(*flags & VRING_DESC_F_NEXT));	/* this driver never chains */
	return 1;
}

static void
fq_used(struct fq *q, uint16_t head, uint32_t written)
{
	unsigned char *e = q->used + 4 + 8 * (q->used_idx % q->num);

	wr32(e, head);
	wr32(e + 4, written);
	q->used_idx++;
	wr16(q->used + 2, q->used_idx);
	/* An interrupt unless the driver asked for none on this queue. */
	if (!(rd16(q->avail) & VRING_AVAIL_F_NO_INTERRUPT))
		dev.isr |= VIRTIO_ISR_QUEUE;
}

static void
ctl_queue(uint32_t id, uint16_t event, uint16_t value, const char *data)
{
	struct ctlmsg *m = &dev.ctl_out[dev.ctl_tail++ % 64];

	memset(m, 0, sizeof(*m));
	m->id = id;
	m->event = event;
	m->value = value;
	if (data != NULL) {
		m->datalen = (unsigned int)strlen(data);
		assert(m->datalen <= sizeof(m->data));
		memcpy(m->data, data, m->datalen);
	}
	assert(dev.ctl_tail - dev.ctl_head <= 64);
}

/* A control message from the driver, as QEMU answers it. */
static void
ctl_handle(const unsigned char *b, uint32_t len)
{
	struct ctlmsg *m;
	struct fport *p;
	uint32_t i;

	assert(len == 8);
	assert(dev.nctl_in < 256);
	m = &dev.ctl_in[dev.nctl_in++];
	memset(m, 0, sizeof(*m));
	m->id = rd32(b);
	m->event = rd16(b + 4);
	m->value = rd16(b + 6);
	assert(m->id < MAXPORTS);
	p = &dev.port[m->id];
	switch (m->event) {
	case DEVICE_READY:
		assert(m->value == 1);
		for (i = 0; i < MAXPORTS; i++)
			if (dev.port[i].exists)
				ctl_queue(i, DEVICE_ADD, 1, NULL);
		break;
	case PORT_READY:
		assert(p->exists && m->value == 1);
		p->ready = 1;
		if (p->console)
			ctl_queue(m->id, CONSOLE_PORT, 1, NULL);
		if (p->name != NULL)
			ctl_queue(m->id, PORT_NAME, 1, p->name);
		if (p->host_open)
			ctl_queue(m->id, PORT_OPEN, 1, NULL);
		break;
	case PORT_OPEN:
		assert(p->exists && p->ready);
		p->guest_open = m->value;
		break;
	default:
		assert(!"unexpected control event from the driver");
	}
}

/* The device's turn: take what the driver sent, fill what it made available. */
static void
dev_run(void)
{
	uint16_t head, flags;
	unsigned char *buf;
	uint32_t len, n;
	unsigned int i;

	while (!dev.ctl_stall && fq_pop(&dev.q[CTL_TXQ], &head, &buf, &len, &flags)) {
		assert(!(flags & VRING_DESC_F_WRITE));
		ctl_handle(buf, len);
		fq_used(&dev.q[CTL_TXQ], head, 0);
	}
	while (dev.ctl_head != dev.ctl_tail &&
	    fq_pop(&dev.q[CTL_RXQ], &head, &buf, &len, &flags)) {
		struct ctlmsg *m = &dev.ctl_out[dev.ctl_head++ % 64];

		assert(flags & VRING_DESC_F_WRITE);
		assert(len >= 8 + m->datalen);
		wr32(buf, m->id);
		wr16(buf + 4, m->event);
		wr16(buf + 6, m->value);
		memcpy(buf + 8, m->data, m->datalen);
		fq_used(&dev.q[CTL_RXQ], head, m->rawlen != 0 ? m->rawlen : 8 + m->datalen);
	}
	for (i = 0; i < MAXPORTS; i++) {
		struct fport *p = &dev.port[i];

		if (!p->exists)
			continue;
		while (!p->tx_stall && fq_pop(&dev.q[txq(i)], &head, &buf, &len, &flags)) {
			assert(!(flags & VRING_DESC_F_WRITE));
			assert(p->inlen + len <= HOSTBUF);
			memcpy(p->in + p->inlen, buf, len);
			p->inlen += len;
			fq_used(&dev.q[txq(i)], head, 0);
		}
		while ((p->outlen > 0 || p->send_empty) &&
		    fq_pop(&dev.q[rxq(i)], &head, &buf, &len, &flags)) {
			assert(flags & VRING_DESC_F_WRITE);
			n = p->outlen < len ? (uint32_t)p->outlen : len;
			if (p->send_empty) {
				n = 0;
				p->send_empty = 0;
			}
			memcpy(buf, p->out, n);
			memmove(p->out, p->out + n, p->outlen - n);
			p->outlen -= n;
			fq_used(&dev.q[rxq(i)], head, n);
		}
	}
}

/* -------- the bus: the transport's half of virtio_bus.h -------- */

static __uint32_t
b_get_features(void *bus, unsigned int sel)
{
	assert(bus == &dev && sel < 2);
	return dev.features[sel];
}

static void
b_set_features(void *bus, unsigned int sel, __uint32_t val)
{
	assert(bus == &dev && sel < 2);
	assert(dev.status & VIRTIO_S_DRIVER);
	assert((val & ~dev.features[sel]) == 0);	/* nothing the device did not offer */
	dev.accepted[sel] = val;
}

static unsigned int
b_get_status(void *bus)
{
	assert(bus == &dev);
	return dev.status;
}

static void
b_set_status(void *bus, unsigned int status)
{
	assert(bus == &dev);
	if (status == 0) {
		/* A reset: the device forgets the rings. */
		memset(dev.q, 0, sizeof(dev.q));
		dev.isr = 0;
	}
	if ((status & VIRTIO_S_FEATURES_OK) && dev.refuse_features)
		status &= ~VIRTIO_S_FEATURES_OK;
	dev.status = status;
	assert(dev.nstatus < 16);
	dev.statuses[dev.nstatus++] = status;
}

static unsigned int
b_queue_max(void *bus, unsigned int q)
{
	assert(bus == &dev);
	return q < 2 + 2 * dev.max_ports ? dev.queue_max : 0;
}

static int
b_queue_setup(void *bus, unsigned int q, unsigned int num, __uint64_t desc, __uint64_t avail,
    __uint64_t used)
{
	struct fq *f = &dev.q[q];

	assert(bus == &dev && q < NQUEUES);
	assert(dev.status & VIRTIO_S_FEATURES_OK);
	assert(!(dev.status & VIRTIO_S_DRIVER_OK));
	assert(num <= dev.queue_max && (num & (num - 1)) == 0);
	/* The rings' alignment, virtio 1.x 2.6: 16, 2 and 4. */
	assert(desc % 16 == 0 && avail % 2 == 0 && used % 4 == 0);
	f->desc = (unsigned char *)(uintptr_t)desc;
	f->avail = (unsigned char *)(uintptr_t)avail;
	f->used = (unsigned char *)(uintptr_t)used;
	f->num = num;
	f->last_avail = f->used_idx = 0;
	f->enabled = 1;
	return 0;
}

static void
b_notify(void *bus, unsigned int q)
{
	assert(bus == &dev && q < NQUEUES && dev.q[q].enabled);
	dev.q[q].notifies++;
	if (dev.status & VIRTIO_S_DRIVER_OK)
		dev_run();
}

static unsigned int
b_config_read8(void *bus, unsigned int off)
{
	unsigned char cfg[8] = { 80, 0, 25, 0, 0, 0, 0, 0 };	/* cols, rows, max_nr_ports */

	assert(bus == &dev && off < 8);
	wr32(cfg + 4, dev.max_ports);
	return cfg[off];
}

static unsigned int
b_intr_ack(void *bus)
{
	unsigned int isr = dev.isr;

	assert(bus == &dev);
	dev.isr = 0;
	return isr;
}

static __uint64_t
b_dma_addr(void *bus, void *kva, size_t len)
{
	assert(bus == &dev && kva != NULL && len > 0);
	return (__uint64_t)(uintptr_t)kva;
}

static void *intr_sc;

static int
b_intr_connect(void *bus, void *sc)
{
	assert(bus == &dev);
	if (dev.intr_result != 0)
		return dev.intr_result;
	dev.intr_connected = 1;
	intr_sc = sc;
	return 0;
}

static void
b_intr_disconnect(void *bus, void *sc)
{
	assert(bus == &dev && sc == intr_sc && dev.intr_connected);
	dev.intr_connected = 0;
}

static const struct virtio_bus_ops bus_ops = {
	b_get_features, b_set_features, b_get_status, b_set_status, b_queue_max,
	b_queue_setup, b_notify, b_config_read8, b_intr_ack, b_dma_addr, b_intr_connect,
	b_intr_disconnect
};

/* The transport this test stands for: one device, attached at init. */
static const struct virtio_driver *drv;
static void *sc;

int
virtio_bus_init(const struct virtio_driver *d, char *prefix)
{
	assert(prefix != NULL && strcmp(d->vd_name, "virtio_serial") == 0);
	assert(d->vd_device_id == VIRTIO_ID_CONSOLE);
	drv = d;
	sc = NULL;
	return d->vd_attach(&bus_ops, &dev, &sc);
}

int
virtio_bus_fini(char *prefix)
{
	int err;

	(void)prefix;
	if (sc == NULL)
		return 0;
	if ((err = drv->vd_detach(sc)) == 0)
		sc = NULL;
	return err;
}

/* The device raised its interrupt: the transport calls the driver if it is connected. */
static void
interrupt(void)
{
	if (dev.intr_connected)
		drv->vd_intr(intr_sc);
}

/*
 * Time passes while the driver spins or sleeps: the device runs, and its interrupt, or on a
 * polled slot the driver's timer, gets the driver to look.
 */
static void
device_turn(void)
{
	dev_run();
	if (dev.intr_connected)
		interrupt();
	else if (k_timeout_pending())
		(void)k_fire_timeout();
}

/* -------- the test's side -------- */

static void
device_free(void)
{
	unsigned int i;

	for (i = 0; i < MAXPORTS; i++) {
		free(dev.port[i].out);
		free(dev.port[i].in);
	}
}

static void
device_reset(unsigned int max_ports)
{
	unsigned int i;

	device_free();
	memset(&dev, 0, sizeof(dev));
	dev.features[0] = 0x2 | 0x1;		/* MULTIPORT, SIZE */
	dev.features[1] = 0x1;			/* VERSION_1 */
	dev.max_ports = max_ports;
	dev.queue_max = 256;
	for (i = 0; i < MAXPORTS; i++) {
		dev.port[i].out = malloc(HOSTBUF);
		dev.port[i].in = malloc(HOSTBUF);
		assert(dev.port[i].out != NULL && dev.port[i].in != NULL);
	}
	k_warnings = 0;
	k_lastmsg[0] = 0;
	k_lastwarn[0] = 0;
	k_delay_hook = device_turn;
	k_wait_hook = NULL;
}

/* The driver set this status at some point. */
static int
saw_status(unsigned int status)
{
	unsigned int i;

	for (i = 0; i < dev.nstatus; i++)
		if (dev.statuses[i] == status)
			return 1;
	return 0;
}

/* The host writes to a port. */
static void
host_send(unsigned int port, const void *data, size_t n)
{
	struct fport *p = &dev.port[port];

	assert(p->outlen + n <= HOSTBUF);
	memcpy(p->out + p->outlen, data, n);
	p->outlen += n;
	dev_run();
}

/* The host end connects or goes away. */
static void
host_open(unsigned int port, int open)
{
	dev.port[port].host_open = open;
	ctl_queue(port, PORT_OPEN, (uint16_t)open, NULL);
	dev_run();
}

static dev_t
port_dev(const char *path)
{
	vertex_hdl_t v = k_hw_lookup(path);

	assert(v != GRAPH_VERTEX_NONE);
	return vhdl_to_dev(v);
}

static int
do_read(dev_t d, void *buf, size_t n, int fmode, size_t *got)
{
	uio_t u;
	int err;

	memset(&u, 0, sizeof(u));
	u.uio_base = buf;
	u.uio_resid = n;
	u.uio_fmode = fmode;
	err = virtio_serial_read(d, &u, NULL);
	*got = n - u.uio_resid;
	return err;
}

static int
do_write(dev_t d, const void *buf, size_t n, int fmode, size_t *put)
{
	uio_t u;
	int err;

	memset(&u, 0, sizeof(u));
	u.uio_base = (unsigned char *)buf;
	u.uio_resid = n;
	u.uio_fmode = fmode;
	err = virtio_serial_write(d, &u, NULL);
	*put = n - u.uio_resid;
	return err;
}

static int
ctl_count(uint16_t event, uint32_t id, uint16_t value)
{
	unsigned int i;
	int n = 0;

	for (i = 0; i < dev.nctl_in; i++)
		if (dev.ctl_in[i].event == event && dev.ctl_in[i].id == id &&
		    dev.ctl_in[i].value == value)
			n++;
	return n;
}

/* Nothing of the driver is left: memory, locks, graph vertices and edges, the timer. */
static void
assert_all_gone(void)
{
	assert(k_allocated == 0);
	assert(k_locks_held == 0);
	assert(k_hw_vertices() == 1);	/* the root */
	assert(k_hw_edges() == 0);
	assert(!k_timeout_pending());
	assert(!dev.intr_connected);
}

/* A device with QEMU's usual ports: a console, the guest agent's and one named with a '/'. */
static void
attach_usual(unsigned int max_ports)
{
	device_reset(max_ports);
	dev.port[0].exists = 1;
	dev.port[0].console = 1;
	dev.port[1].exists = 1;
	dev.port[1].name = "org.qemu.guest_agent.0";
	dev.port[1].host_open = 1;
	dev.port[2].exists = 1;
	dev.port[2].name = "com/example";
	virtio_serial_init();
	assert(sc != NULL);
}

static void
unload(void)
{
	assert(virtio_serial_unload() == 0);
	assert(sc == NULL);
	assert_all_gone();
}

/* -------- the tests -------- */

static void
test_attach(void)
{
	struct virtio_serial_info info;
	vertex_hdl_t v;

	attach_usual(4);
	/* Negotiation: reset, ACKNOWLEDGE, DRIVER, then FEATURES_OK and DRIVER_OK. */
	assert(dev.statuses[0] == 0);
	assert(dev.statuses[1] == VIRTIO_S_ACKNOWLEDGE);
	assert(dev.statuses[2] == (VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER));
	assert(dev.status == (VIRTIO_S_ACKNOWLEDGE | VIRTIO_S_DRIVER | VIRTIO_S_FEATURES_OK |
	    VIRTIO_S_DRIVER_OK));
	/* Multiport and virtio 1.x, and nothing else it was offered. */
	assert(dev.accepted[0] == 0x2 && dev.accepted[1] == 0x1);
	/* Every queue of four ports. */
	assert(dev.q[2 + 2 * 4 - 1].enabled && !dev.q[2 + 2 * 4].enabled);

	/* The handshake: DEVICE_READY, then PORT_READY for each port the device added. */
	assert(dev.ctl_in[0].event == DEVICE_READY);
	assert(ctl_count(PORT_READY, 0, 1) == 1);
	assert(ctl_count(PORT_READY, 1, 1) == 1);
	assert(ctl_count(PORT_READY, 2, 1) == 1);
	assert(ctl_count(PORT_READY, 3, 1) == 0);
	assert(dev.nctl_in == 4);
	/* Port 3 never came, which is worth a warning but not a failure. */
	assert(k_warnings == 1 && strstr(k_lastwarn, "1 of 4 ports never announced") != NULL);

	/* Each port is a device node; a named one is also under virtio-ports, '/' made '_'. */
	v = k_hw_lookup("virtio-serial/port0");
	assert(v != GRAPH_VERTEX_NONE && k_hw_mode(v) == 0660);
	assert(k_hw_lookup("virtio-serial/port3") == GRAPH_VERTEX_NONE);
	assert(k_hw_lookup("virtio-ports/org.qemu.guest_agent.0") ==
	    k_hw_lookup("virtio-serial/port1"));
	assert(k_hw_lookup("virtio-ports/com_example") == k_hw_lookup("virtio-serial/port2"));
	assert(dev.intr_connected);
	/* Each queue interrupts again once attached. */
	assert(!(rd16(dev.q[CTL_RXQ].avail) & VRING_AVAIL_F_NO_INTERRUPT));

	/* What a program learns of a port. */
	assert(virtio_serial_ioctl(port_dev("virtio-serial/port0"), VIRTIO_SERIAL_GETINFO, &info,
	    0, NULL, NULL) == 0);
	assert(info.vi_port == 0 && info.vi_flags == VIRTIO_SERIAL_F_CONSOLE && info.vi_name[0] == 0);
	assert(virtio_serial_ioctl(port_dev("virtio-ports/org.qemu.guest_agent.0"),
	    VIRTIO_SERIAL_GETINFO, &info, 0, NULL, NULL) == 0);
	assert(info.vi_port == 1 && info.vi_flags == VIRTIO_SERIAL_F_HOST_OPEN);
	assert(strcmp(info.vi_name, "org.qemu.guest_agent.0") == 0);
	assert(virtio_serial_ioctl(port_dev("virtio-serial/port0"), VIRTIO_SERIAL_GETINFO, NULL,
	    0, NULL, NULL) == EFAULT);
	assert(virtio_serial_ioctl(port_dev("virtio-serial/port0"), 0x1234, &info, 0, NULL,
	    NULL) == ENOTTY);
	unload();
}

/* A device the driver cannot use is left FAILED, and nothing of the driver stays behind. */
static void
test_attach_refused(void)
{
	/* Not virtio 1.x. */
	device_reset(2);
	dev.port[0].exists = 1;
	dev.features[1] = 0;
	virtio_serial_init();
	assert(sc == NULL && saw_status(VIRTIO_S_FAILED));
	assert(strstr(k_lastmsg, "not virtio 1.x") != NULL);
	assert_all_gone();

	/* No multiport. */
	device_reset(2);
	dev.features[0] = 0x1;
	virtio_serial_init();
	assert(sc == NULL && saw_status(VIRTIO_S_FAILED));
	assert(strstr(k_lastmsg, "no multiport") != NULL);
	assert_all_gone();

	/* Features refused. */
	device_reset(2);
	dev.refuse_features = 1;
	virtio_serial_init();
	assert(sc == NULL && saw_status(VIRTIO_S_FAILED));
	assert(strstr(k_lastmsg, "refused our features") != NULL);
	assert_all_gone();

	/* No ports, or more than it handles. */
	device_reset(0);
	virtio_serial_init();
	assert(sc == NULL && strstr(k_lastmsg, "has 0 ports") != NULL);
	assert_all_gone();
	device_reset(MAXPORTS + 1);
	virtio_serial_init();
	assert(sc == NULL && strstr(k_lastmsg, "has 32 ports") != NULL);
	assert_all_gone();

	/* Rings too small: a warning, and attach fails with EIO. */
	device_reset(2);
	dev.port[0].exists = 1;
	dev.queue_max = 8;
	virtio_serial_init();
	assert(sc == NULL && saw_status(VIRTIO_S_FAILED));
	assert(strstr(k_lastmsg, "attach failed, error 5") != NULL);
	assert_all_gone();

	/* A device that announces no port at all. */
	device_reset(2);
	virtio_serial_init();
	assert(sc == NULL && saw_status(VIRTIO_S_FAILED));
	assert(strstr(k_lastmsg, "attach failed") != NULL);
	assert_all_gone();

	/* An interrupt that cannot be connected. */
	device_reset(1);
	dev.port[0].exists = 1;
	dev.intr_result = EBUSY;
	virtio_serial_init();
	assert(sc == NULL && saw_status(VIRTIO_S_FAILED));
	assert_all_gone();
}

static void
test_read_write(void)
{
	unsigned char big[3 * 4096 + 100], back[sizeof(big)];
	char buf[64];
	dev_t d;
	size_t n, i;
	int avail;

	attach_usual(3);
	d = port_dev("virtio-serial/port1");
	assert(virtio_serial_open(&d, 0, 0, NULL) == 0);
	/* The host is told; the port's receive buffers are with the device. */
	assert(dev.port[1].guest_open == 1);
	assert(virtio_serial_open(&d, 0, 0, NULL) == EBUSY);

	/* Bytes from the host, read in pieces. */
	host_send(1, "hello", 5);
	interrupt();
	assert(virtio_serial_ioctl(d, FIONREAD, &avail, 0, NULL, NULL) == 0 && avail == 5);
	assert(do_read(d, buf, 3, 0, &n) == 0 && n == 3 && memcmp(buf, "hel", 3) == 0);
	assert(do_read(d, buf, sizeof(buf), 0, &n) == 0 && n == 2 && memcmp(buf, "lo", 2) == 0);

	/* More than one buffer's worth comes back in one read, in order. */
	for (i = 0; i < sizeof(big); i++)
		big[i] = (unsigned char)(i * 7 + i / 251);
	host_send(1, big, sizeof(big));
	interrupt();
	assert(virtio_serial_ioctl(d, FIONREAD, &avail, 0, NULL, NULL) == 0 &&
	    avail == (int)sizeof(big));
	assert(do_read(d, back, sizeof(back), 0, &n) == 0 && n == sizeof(big));
	assert(memcmp(back, big, sizeof(big)) == 0);

	/* An empty buffer from the device is given back, not read as end of file. */
	dev.port[1].send_empty = 1;
	dev_run();
	host_send(1, "x", 1);
	interrupt();
	assert(do_read(d, buf, sizeof(buf), 0, &n) == 0 && n == 1 && buf[0] == 'x');

	/* Writes go out a buffer at a time, every byte of them. */
	assert(do_write(d, big, sizeof(big), 0, &n) == 0 && n == sizeof(big));
	assert(dev.port[1].inlen == sizeof(big));
	assert(memcmp(dev.port[1].in, big, sizeof(big)) == 0);
	assert(virtio_serial_close(d, 0, 0, NULL) == 0);
	assert(dev.port[1].guest_open == 0);
	unload();
}

/* What a read does with nothing to read, and a write with nowhere to put it. */
static void
test_blocking(void)
{
	static unsigned char big[9 * 4096];
	char buf[16];
	dev_t d;
	size_t n;

	attach_usual(3);
	d = port_dev("virtio-serial/port1");
	assert(virtio_serial_open(&d, 0, 0, NULL) == 0);

	/* Nothing yet: non-blocking says so. */
	assert(do_read(d, buf, sizeof(buf), FNONBLOCK, &n) == EAGAIN && n == 0);
	assert(do_read(d, buf, sizeof(buf), FNDELAY, &n) == EAGAIN && n == 0);

	/* The device stops taking writes: eight buffers fill, then non-blocking stops. */
	dev.port[1].tx_stall = 1;
	assert(do_write(d, big, sizeof(big), FNONBLOCK, &n) == 0 && n == 8 * 4096);
	assert(do_write(d, big, 1, FNONBLOCK, &n) == EAGAIN && n == 0);
	assert(dev.port[1].inlen == 0);

	/* A blocking write waits; the device takes the buffers back meanwhile. */
	dev.port[1].tx_stall = 0;
	assert(do_write(d, big, 4096 + 1, 0, &n) == 0 && n == 4096 + 1);
	assert(dev.port[1].inlen == 8 * 4096 + 4096 + 1);
	assert(virtio_serial_close(d, 0, 0, NULL) == 0);
	unload();
}

static int
signal_now(sv_t *sv)
{
	(void)sv;
	return 0;
}

static int deliver_port;

/* While the reader sleeps, the host sends; the interrupt wakes the reader. */
static int
deliver_then_wake(sv_t *sv)
{
	(void)sv;
	host_send((unsigned int)deliver_port, "late", 4);
	interrupt();
	return 1;
}

static void
test_wait_and_signals(void)
{
	unsigned char big[8 * 4096];
	char buf[16];
	dev_t d;
	size_t n;

	memset(big, 'w', sizeof(big));
	attach_usual(3);
	d = port_dev("virtio-serial/port1");
	assert(virtio_serial_open(&d, 0, 0, NULL) == 0);

	/* A blocking read sleeps until bytes come. */
	deliver_port = 1;
	k_wait_hook = deliver_then_wake;
	assert(do_read(d, buf, sizeof(buf), 0, &n) == 0 && n == 4 && memcmp(buf, "late", 4) == 0);

	/* A signal ends a read's wait, and a write's. */
	k_wait_hook = signal_now;
	assert(do_read(d, buf, sizeof(buf), 0, &n) == EINTR && n == 0);
	dev.port[1].tx_stall = 1;
	assert(do_write(d, big, sizeof(big), 0, &n) == 0 && n == sizeof(big));
	assert(do_write(d, big, 1, 0, &n) == EINTR && n == 0);
	dev.port[1].tx_stall = 0;
	dev_run();
	interrupt();
	k_wait_hook = NULL;

	/* A fault moves nothing, and loses no buffer. */
	{
		uio_t u;

		host_send(1, "abc", 3);
		interrupt();
		memset(&u, 0, sizeof(u));
		u.uio_base = (unsigned char *)buf;
		u.uio_resid = sizeof(buf);
		u.uio_fault = 1;
		assert(virtio_serial_read(d, &u, NULL) == EFAULT);
		assert(virtio_serial_write(d, &u, NULL) == EFAULT);
		assert(do_read(d, buf, sizeof(buf), 0, &n) == 0 && n == 3);
		assert(do_write(d, big, sizeof(big), 0, &n) == 0 && n == sizeof(big));
	}
	assert(virtio_serial_close(d, 0, 0, NULL) == 0);
	unload();
}

/* The host end leaves: a reader sees end of file, and poll says POLLHUP. */
static void
test_host_end_and_poll(void)
{
	struct pollhead *ph;
	unsigned int gen;
	short rev;
	char buf[8];
	dev_t d;
	size_t n;
	int avail;

	attach_usual(3);
	d = port_dev("virtio-serial/port1");
	assert(virtio_serial_open(&d, 0, 0, NULL) == 0);

	/* Writable, nothing to read: no POLLIN, and no head to wait on when anyyet. */
	ph = NULL;
	assert(virtio_serial_poll(d, POLLIN | POLLOUT, 0, &rev, &ph, &gen) == 0);
	assert(rev == POLLOUT && ph == NULL);
	assert(virtio_serial_poll(d, POLLIN, 0, &rev, &ph, &gen) == 0);
	assert(rev == 0 && ph != NULL);

	/* Bytes arrive: POLLIN, and the poll head was woken. */
	ph->ph_events = 0;
	host_send(1, "data", 4);
	interrupt();
	assert(ph->ph_events & POLLIN);
	assert(virtio_serial_poll(d, POLLIN | POLLRDNORM, 0, &rev, &ph, &gen) == 0);
	assert(rev == (POLLIN | POLLRDNORM));

	/* The host goes: what was sent is still read, then end of file. */
	host_open(1, 0);
	ph->ph_events = 0;
	interrupt();
	assert(ph->ph_events & POLLHUP);
	assert(virtio_serial_poll(d, POLLOUT, 1, &rev, &ph, &gen) == 0);
	assert(rev == (POLLOUT | POLLHUP));
	assert(do_read(d, buf, sizeof(buf), 0, &n) == 0 && n == 4);
	assert(do_read(d, buf, sizeof(buf), 0, &n) == 0 && n == 0);
	assert(do_read(d, buf, sizeof(buf), FNONBLOCK, &n) == 0 && n == 0);

	/* It comes back. */
	host_open(1, 1);
	interrupt();
	assert(do_read(d, buf, sizeof(buf), FNONBLOCK, &n) == EAGAIN);

	/* What was not read is discarded at close; a new open starts empty. */
	host_send(1, "stale", 5);
	interrupt();
	assert(virtio_serial_close(d, 0, 0, NULL) == 0);
	assert(virtio_serial_open(&d, 0, 0, NULL) == 0);
	assert(virtio_serial_ioctl(d, FIONREAD, &avail, 0, NULL, NULL) == 0 && avail == 0);
	assert(virtio_serial_ioctl(d, FIONREAD, NULL, 0, NULL, NULL) == EFAULT);

	/* Busy while open. */
	assert(virtio_serial_unload() == EBUSY);
	assert(virtio_serial_close(d, 0, 0, NULL) == 0);
	unload();
}

/* Control messages the driver ignores or survives. */
static void
test_odd_control(void)
{
	struct virtio_serial_info info;
	char longname[100];
	dev_t d;
	int w;

	memset(longname, 'n', sizeof(longname) - 1);
	longname[sizeof(longname) - 1] = 0;
	device_reset(3);
	dev.port[0].exists = 1;
	dev.port[1].exists = 1;
	dev.port[1].name = longname;
	virtio_serial_init();
	assert(sc != NULL);
	/* A name longer than the driver keeps is cut, and still terminated. */
	d = port_dev("virtio-serial/port1");
	assert(virtio_serial_ioctl(d, VIRTIO_SERIAL_GETINFO, &info, 0, NULL, NULL) == 0);
	assert(strlen(info.vi_name) == VIRTIO_SERIAL_NAME_MAX - 1);

	w = k_warnings;
	/* A port added late, a port removed, a port that does not exist: warnings only. */
	ctl_queue(2, DEVICE_ADD, 1, NULL);
	ctl_queue(1, DEVICE_REMOVE, 1, NULL);
	ctl_queue(7, PORT_OPEN, 1, NULL);
	/* A console flag cleared is no news; a resize and a short message are ignored. */
	ctl_queue(0, CONSOLE_PORT, 0, NULL);
	ctl_queue(0, RESIZE, 0, NULL);
	ctl_queue(0, PORT_OPEN, 1, NULL);
	dev.ctl_out[(dev.ctl_tail - 1) % 64].rawlen = 6;
	dev_run();
	interrupt();
	assert(k_warnings == w + 3);
	assert(k_hw_lookup("virtio-serial/port2") == GRAPH_VERTEX_NONE);
	assert(virtio_serial_ioctl(port_dev("virtio-serial/port0"), VIRTIO_SERIAL_GETINFO, &info,
	    0, NULL, NULL) == 0);
	assert(info.vi_flags == 0);
	unload();
}

/* A slot without an interrupt line is serviced by a timer. */
static void
test_polled(void)
{
	char buf[8];
	dev_t d;
	size_t n;

	device_reset(2);
	dev.port[0].exists = 1;
	dev.port[0].host_open = 1;
	dev.intr_result = VIRTIO_NO_INTR;
	virtio_serial_init();
	assert(sc != NULL && k_timeout_pending());
	assert(strstr(k_lastmsg, "polling") != NULL);
	d = port_dev("virtio-serial/port0");
	assert(virtio_serial_open(&d, 0, 0, NULL) == 0);
	host_send(0, "tick", 4);
	assert(do_read(d, buf, sizeof(buf), FNONBLOCK, &n) == EAGAIN);
	/* The timer services the device, and sets itself again. */
	assert(k_fire_timeout());
	assert(k_timeout_pending());
	assert(do_read(d, buf, sizeof(buf), FNONBLOCK, &n) == 0 && n == 4);
	assert(virtio_serial_close(d, 0, 0, NULL) == 0);
	/* Unload stops the timer. */
	unload();
}

/* The device stops taking control messages: once its buffers are all out, open fails. */
static void
test_control_stuck(void)
{
	dev_t d;
	int i, err = 0;

	attach_usual(3);
	d = port_dev("virtio-serial/port2");
	dev.ctl_stall = 1;
	for (i = 0; i < 32 && err == 0; i++) {
		if ((err = virtio_serial_open(&d, 0, 0, NULL)) == 0)
			assert(virtio_serial_close(d, 0, 0, NULL) == 0);
	}
	assert(err == EIO && strstr(k_lastmsg, "control queue stuck") != NULL);
	/* The open that failed left the port closed. */
	dev.ctl_stall = 0;
	dev_run();
	interrupt();
	assert(virtio_serial_open(&d, 0, 0, NULL) == 0);
	assert(virtio_serial_close(d, 0, 0, NULL) == 0);
	unload();
}

/* A device number without a port. */
static void
test_no_port(void)
{
	struct pollhead *ph;
	unsigned int gen;
	short rev;
	dev_t d = 0;
	size_t n;
	char buf[4];

	assert(virtio_serial_open(&d, 0, 0, NULL) == ENODEV);
	assert(virtio_serial_close(d, 0, 0, NULL) == ENODEV);
	assert(do_read(d, buf, sizeof(buf), 0, &n) == ENODEV);
	assert(do_write(d, buf, sizeof(buf), 0, &n) == ENODEV);
	assert(virtio_serial_ioctl(d, FIONREAD, buf, 0, NULL, NULL) == ENODEV);
	assert(virtio_serial_poll(d, POLLIN, 0, &rev, &ph, &gen) == ENODEV);
	/* Unload without a device. */
	assert(virtio_serial_unload() == 0);
}

int
main(void)
{
	test_attach();
	test_attach_refused();
	test_read_write();
	test_blocking();
	test_wait_and_signals();
	test_host_end_and_poll();
	test_odd_control();
	test_polled();
	test_control_stuck();
	test_no_port();
	device_free();
	puts("test_virtio_serial: ok");
	return 0;
}
