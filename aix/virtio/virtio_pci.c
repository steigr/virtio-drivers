/*
 * virtio-pci (modern interface) for AIX on QEMU's pseries machine.
 *
 * The function is found where the Configure method's dds says: config space
 * through pci_cfgrw on the parent bus, whose write flag is 1 for a write (the
 * header's comment has it the other way round).  Config space is little-endian
 * bytes; it is read and written a byte at a time.
 *
 * The four virtio structures are in a memory BAR, on QEMU BAR 4, a 64-bit BAR
 * in the PHB's 64-bit window.  io_map_init_global refuses that window, so each
 * BAR in use has an io_map_init handle and every access maps it for the length
 * of the access with io_map and io_unmap, which is also what interrupt level
 * may do.  Registers are little-endian, read and written at their own width:
 * QEMU's MSI-X table, for one, takes no byte accesses and a wrong-sized one is a
 * machine check.
 *
 * A function AIX has not configured has memory decoding off; attach turns on
 * memory space and bus mastering.
 *
 * The interrupt is INTx, connected with i_init at the level the dds names.
 * Every handler on a shared level is called, so the handler reads the ISR,
 * which also clears it, and claims the interrupt only if it was set.
 */
#include <sys/types.h>
#include <sys/errno.h>
#include <sys/adspace.h>
#include <sys/ioacc.h>
#include <sys/intr.h>
#include <sys/malloc.h>
#include <sys/mdio.h>
#include <sys/xmem.h>

#include "kutil.h"
#include "virtio_bus.h"

#define VIRTIO_PCI_VENDOR	0x1af4
#define VIRTIO_PCI_LEGACY_BASE	0x1000		/* transitional: 0x1000 + id - 1 */
#define VIRTIO_PCI_MODERN_BASE	0x1040

#define PCI_CFG_VENDOR		0x00
#define PCI_CFG_DEVICE		0x02
#define PCI_CFG_COMMAND		0x04
#define PCI_CFG_STATUS		0x06
#define PCI_CFG_BAR0		0x10
#define PCI_CFG_SUBSYS_ID	0x2e
#define PCI_CFG_CAP_PTR		0x34
#define PCI_CMD_MEM		0x0002
#define PCI_CMD_MASTER		0x0004
#define PCI_STAT_CAPS		0x0010
#define PCI_CAP_VENDOR		0x09

#define VIRTIO_PCI_CAP_COMMON	1
#define VIRTIO_PCI_CAP_NOTIFY	2
#define VIRTIO_PCI_CAP_ISR	3
#define VIRTIO_PCI_CAP_DEVICE	4

/* struct virtio_pci_common_cfg */
#define CC_DF_SEL	0x00
#define CC_DF		0x04
#define CC_GF_SEL	0x08
#define CC_GF		0x0c
#define CC_NUM_QUEUES	0x12
#define CC_STATUS	0x14
#define CC_Q_SELECT	0x16
#define CC_Q_SIZE	0x18
#define CC_Q_MSIX	0x1a
#define CC_Q_ENABLE	0x1c
#define CC_Q_NOTIFY_OFF	0x1e
#define CC_Q_DESC	0x20
#define CC_Q_AVAIL	0x28
#define CC_Q_USED	0x30

#define VPCI_NBARS	6
#define VPCI_PAGE	4096

/* Where one virtio structure is: which BAR, and the offset in it. */
struct vpci_loc {
	int		bar;		/* -1 until found */
	unsigned int	off;
	unsigned int	len;
};

struct vpci {
	struct intr	v_intr;		/* first: the handler is given its address */
	const struct virtio_driver *v_drv;
	struct virtio_dds v_dds;
	io_handle_t	v_bar[VPCI_NBARS];
	uint64_t	v_bar_bus[VPCI_NBARS];
	unsigned int	v_bar_len[VPCI_NBARS];
	struct vpci_loc	v_common, v_notify, v_isr, v_device;
	uint32_t	v_notify_mult;
	int		v_intr_on;
	void		*v_sc;
};

/* -------- config space -------- */

static int
cfg_rw(struct vpci *v, unsigned int off, void *buf, int n, int write)
{
	struct mdio md;

	memset(&md, 0, sizeof(md));
	md.md_addr = off;
	md.md_size = n;
	md.md_incr = MV_BYTE;
	md.md_data = buf;
	md.md_sla = (int)v->v_dds.vd_devfn;
	return pci_cfgrw((int)v->v_dds.vd_bid, &md, write);
}

static uint32_t
cfg_get(struct vpci *v, unsigned int off, int n)
{
	unsigned char b[4];
	uint32_t val = 0;
	int i;

	memset(b, 0xff, sizeof(b));
	if (cfg_rw(v, off, b, n, 0) != 0)
		return 0xffffffffU;
	for (i = n - 1; i >= 0; i--)
		val = (val << 8) | b[i];
	return val;
}

static int
cfg_put(struct vpci *v, unsigned int off, int n, uint32_t val)
{
	unsigned char b[4];
	int i;

	for (i = 0; i < n; i++)
		b[i] = (unsigned char)(val >> (8 * i));
	return cfg_rw(v, off, b, n, 1);
}

/* -------- the BARs -------- */

static void
io_sync(void)
{
	__asm__ __volatile__("sync" : : : "memory");
}

static void
io_eieio(void)
{
	__asm__ __volatile__("eieio" : : : "memory");
}

/* Map the BAR a structure is in, for one access; vpci_unmap undoes it. */
static volatile unsigned char *
vpci_map(struct vpci *v, const struct vpci_loc *l)
{
	return (volatile unsigned char *)io_map(v->v_bar[l->bar]) + l->off;
}

static void
vpci_unmap(struct vpci *v, const struct vpci_loc *l, volatile unsigned char *p)
{
	io_unmap((void *)(p - l->off));
}

static uint32_t
rd(struct vpci *v, const struct vpci_loc *l, unsigned int off, int width)
{
	volatile unsigned char *p = vpci_map(v, l);
	uint32_t val;

	io_sync();
	switch (width) {
	case 1:
		val = p[off];
		break;
	case 2:
		val = __builtin_bswap16(*(volatile uint16_t *)(p + off));
		break;
	default:
		val = __builtin_bswap32(*(volatile uint32_t *)(p + off));
		break;
	}
	io_eieio();
	vpci_unmap(v, l, p);
	return val;
}

static void
wr(struct vpci *v, const struct vpci_loc *l, unsigned int off, int width,
    uint32_t val)
{
	volatile unsigned char *p = vpci_map(v, l);

	io_sync();
	switch (width) {
	case 1:
		p[off] = (unsigned char)val;
		break;
	case 2:
		*(volatile uint16_t *)(p + off) = __builtin_bswap16((uint16_t)val);
		break;
	default:
		*(volatile uint32_t *)(p + off) = __builtin_bswap32(val);
		break;
	}
	io_sync();
	vpci_unmap(v, l, p);
}

/* -------- the ops -------- */

static uint32_t
vpci_get_features(void *bus, unsigned int sel)
{
	struct vpci *v = bus;

	wr(v, &v->v_common, CC_DF_SEL, 4, sel);
	return rd(v, &v->v_common, CC_DF, 4);
}

static void
vpci_set_features(void *bus, unsigned int sel, uint32_t val)
{
	struct vpci *v = bus;

	wr(v, &v->v_common, CC_GF_SEL, 4, sel);
	wr(v, &v->v_common, CC_GF, 4, val);
}

static unsigned int
vpci_get_status(void *bus)
{
	struct vpci *v = bus;

	return rd(v, &v->v_common, CC_STATUS, 1);
}

static void
vpci_set_status(void *bus, unsigned int status)
{
	struct vpci *v = bus;

	wr(v, &v->v_common, CC_STATUS, 1, status);
}

static unsigned int
vpci_queue_max(void *bus, unsigned int q)
{
	struct vpci *v = bus;

	if (q >= rd(v, &v->v_common, CC_NUM_QUEUES, 2))
		return 0;
	wr(v, &v->v_common, CC_Q_SELECT, 2, q);
	return rd(v, &v->v_common, CC_Q_SIZE, 2);
}

static int
vpci_queue_setup(void *bus, unsigned int q, unsigned int num, uint64_t desc,
    uint64_t avail, uint64_t used)
{
	struct vpci *v = bus;

	wr(v, &v->v_common, CC_Q_SELECT, 2, q);
	wr(v, &v->v_common, CC_Q_SIZE, 2, num);
	/* No MSI-X: the device raises INTx. */
	wr(v, &v->v_common, CC_Q_MSIX, 2, 0xffff);
	wr(v, &v->v_common, CC_Q_DESC, 4, (uint32_t)desc);
	wr(v, &v->v_common, CC_Q_DESC + 4, 4, (uint32_t)(desc >> 32));
	wr(v, &v->v_common, CC_Q_AVAIL, 4, (uint32_t)avail);
	wr(v, &v->v_common, CC_Q_AVAIL + 4, 4, (uint32_t)(avail >> 32));
	wr(v, &v->v_common, CC_Q_USED, 4, (uint32_t)used);
	wr(v, &v->v_common, CC_Q_USED + 4, 4, (uint32_t)(used >> 32));
	wr(v, &v->v_common, CC_Q_ENABLE, 2, 1);
	return 0;
}

static void
vpci_notify(void *bus, unsigned int q)
{
	struct vpci *v = bus;
	unsigned int off;

	wr(v, &v->v_common, CC_Q_SELECT, 2, q);
	off = rd(v, &v->v_common, CC_Q_NOTIFY_OFF, 2) * v->v_notify_mult;
	wr(v, &v->v_notify, off, 2, q);
}

static unsigned int
vpci_config_read8(void *bus, unsigned int off)
{
	struct vpci *v = bus;

	return rd(v, &v->v_device, off, 1);
}

static unsigned int
vpci_intr_ack(void *bus)
{
	struct vpci *v = bus;

	/* Reading the ISR clears it. */
	return rd(v, &v->v_isr, 0, 1);
}

static int
vpci_handler(struct intr *ip)
{
	struct vpci *v = (struct vpci *)ip;

	/* The level may be shared: claim only an interrupt that was ours. */
	if (v->v_sc == 0 || vpci_intr_ack(v) == 0)
		return INTR_FAIL;
	v->v_drv->vd_intr(v->v_sc);
	return INTR_SUCC;
}

static int
vpci_intr_connect(void *bus, void *sc)
{
	struct vpci *v = bus;

	if (v->v_dds.vd_intr_level < 0)
		return VIRTIO_NO_INTR;
	v->v_sc = sc;
	memset(&v->v_intr, 0, sizeof(v->v_intr));
	v->v_intr.handler = vpci_handler;
	v->v_intr.bus_type = BUS_BID;
	v->v_intr.flags = INTR_MPSAFE | INTR_LEVEL;
	v->v_intr.level = v->v_dds.vd_intr_level;
	v->v_intr.priority = v->v_dds.vd_intr_priority > 0 ?
	    v->v_dds.vd_intr_priority : INTCLASS2;
	v->v_intr.bid = v->v_dds.vd_bid;
	if (i_init(&v->v_intr) != INTR_SUCC) {
		kmsg("%s: no handler for interrupt level 0x%x; polling\n",
		    v->v_drv->vd_name, v->v_dds.vd_intr_level);
		v->v_sc = 0;
		return VIRTIO_NO_INTR;
	}
	v->v_intr_on = 1;
	return 0;
}

static void
vpci_intr_disconnect(void *bus, void *sc)
{
	struct vpci *v = bus;

	if (v->v_intr_on) {
		i_clear(&v->v_intr);
		v->v_intr_on = 0;
	}
	v->v_sc = 0;
}

static const struct virtio_bus_ops vpci_ops = {
	vpci_get_features,
	vpci_set_features,
	vpci_get_status,
	vpci_set_status,
	vpci_queue_max,
	vpci_queue_setup,
	vpci_notify,
	vpci_config_read8,
	vpci_intr_ack,
	vpci_intr_connect,
	vpci_intr_disconnect,
};

/* -------- attach -------- */

/* The bus address of a memory BAR, both halves of a 64-bit one. */
static int
vpci_bar_addr(struct vpci *v, int bar, uint64_t *addr)
{
	uint32_t lo, hi = 0;

	lo = cfg_get(v, PCI_CFG_BAR0 + 4 * bar, 4);
	if (lo & 1)
		return EINVAL;			/* I/O space: not used */
	if ((lo & 6) == 4) {
		if (bar == VPCI_NBARS - 1)
			return EINVAL;
		hi = cfg_get(v, PCI_CFG_BAR0 + 4 * (bar + 1), 4);
	}
	*addr = ((uint64_t)hi << 32) | (lo & ~0xfU);
	if (v->v_dds.vd_bar_bus[bar] != 0)
		*addr = v->v_dds.vd_bar_bus[bar];
	return *addr != 0 ? 0 : ENXIO;
}

static void
vpci_note(struct vpci *v, struct vpci_loc *l, unsigned int bar,
    unsigned int off, unsigned int len)
{
	if (bar >= VPCI_NBARS || l->bar >= 0)
		return;
	l->bar = (int)bar;
	l->off = off;
	l->len = len;
	if (off + len > v->v_bar_len[bar])
		v->v_bar_len[bar] = off + len;
}

/* Walk the capability list for the four virtio structures. */
static int
vpci_find_caps(struct vpci *v)
{
	unsigned int cap, type, bar, off, len;
	int guard;

	v->v_common.bar = v->v_notify.bar = v->v_isr.bar = v->v_device.bar = -1;
	if (!(cfg_get(v, PCI_CFG_STATUS, 2) & PCI_STAT_CAPS))
		return ENODEV;
	cap = cfg_get(v, PCI_CFG_CAP_PTR, 1) & 0xfc;
	for (guard = 0; cap != 0 && guard < 48; guard++) {
		if (cfg_get(v, cap, 1) == PCI_CAP_VENDOR) {
			type = cfg_get(v, cap + 3, 1);
			bar = cfg_get(v, cap + 4, 1);
			off = cfg_get(v, cap + 8, 4);
			len = cfg_get(v, cap + 12, 4);
			switch (type) {
			case VIRTIO_PCI_CAP_COMMON:
				vpci_note(v, &v->v_common, bar, off, len);
				break;
			case VIRTIO_PCI_CAP_NOTIFY:
				if (v->v_notify.bar < 0)
					v->v_notify_mult = cfg_get(v, cap + 16, 4);
				vpci_note(v, &v->v_notify, bar, off, len);
				break;
			case VIRTIO_PCI_CAP_ISR:
				vpci_note(v, &v->v_isr, bar, off, len);
				break;
			case VIRTIO_PCI_CAP_DEVICE:
				vpci_note(v, &v->v_device, bar, off, len);
				break;
			default:
				break;
			}
		}
		cap = cfg_get(v, cap + 1, 1) & 0xfc;
	}
	if (v->v_common.bar < 0 || v->v_notify.bar < 0 || v->v_isr.bar < 0 ||
	    v->v_device.bar < 0)
		return ENODEV;
	return 0;
}

static int
vpci_map_bars(struct vpci *v)
{
	struct io_map m;
	int bar, err;

	for (bar = 0; bar < VPCI_NBARS; bar++) {
		if (v->v_bar_len[bar] == 0)
			continue;
		if ((err = vpci_bar_addr(v, bar, &v->v_bar_bus[bar])) != 0)
			return err;
		memset(&m, 0, sizeof(m));
		m.key = IO_MEM_MAP;
		m.flags = 0;
		m.size = (v->v_bar_len[bar] + VPCI_PAGE - 1) & ~(VPCI_PAGE - 1);
		m.bid = (int)BID_ALTREG(v->v_dds.vd_bid, PCI_BUSMEM);
		m.busaddr = (long long)v->v_bar_bus[bar];
		v->v_bar[bar] = io_map_init(&m, 0, 0);
		if (v->v_bar[bar] == 0)
			return ENOMEM;
	}
	return 0;
}

static void
vpci_free(struct vpci *v)
{
	int bar;

	for (bar = 0; bar < VPCI_NBARS; bar++)
		if (v->v_bar[bar] != 0)
			io_map_clear(v->v_bar[bar]);
	xmfree(v, pinned_heap);
}

int
virtio_pci_attach(const struct virtio_driver *drv, const struct virtio_dds *dds,
    const struct virtio_bus_ops **opsp, void **busp)
{
	struct vpci *v;
	uint32_t vendor, device, subsys;
	int err;

	if (dds->vd_version != VIRTIO_DDS_VERSION)
		return EINVAL;
	v = xmalloc(sizeof(*v), 3, pinned_heap);
	if (v == 0)
		return ENOMEM;
	memset(v, 0, sizeof(*v));
	v->v_drv = drv;
	v->v_dds = *dds;

	vendor = cfg_get(v, PCI_CFG_VENDOR, 2);
	device = cfg_get(v, PCI_CFG_DEVICE, 2);
	subsys = cfg_get(v, PCI_CFG_SUBSYS_ID, 2);
	if (vendor != VIRTIO_PCI_VENDOR ||
	    (device != VIRTIO_PCI_MODERN_BASE + drv->vd_device_id &&
	    !(device >= VIRTIO_PCI_LEGACY_BASE && device < VIRTIO_PCI_MODERN_BASE &&
	    subsys == drv->vd_device_id))) {
		kmsg("%s: %s is %04x:%04x, not a virtio device %d\n",
		    drv->vd_name, dds->vd_name, vendor, device, drv->vd_device_id);
		xmfree(v, pinned_heap);
		return ENODEV;
	}
	if ((err = vpci_find_caps(v)) != 0) {
		kmsg("%s: %s has no virtio 1.0 interface\n", drv->vd_name,
		    dds->vd_name);
		xmfree(v, pinned_heap);
		return err;
	}
	if ((err = vpci_map_bars(v)) != 0) {
		kmsg("%s: %s: cannot map its BARs, error %d\n", drv->vd_name,
		    dds->vd_name, err);
		vpci_free(v);
		return err;
	}
	(void)cfg_put(v, PCI_CFG_COMMAND, 2,
	    cfg_get(v, PCI_CFG_COMMAND, 2) | PCI_CMD_MEM | PCI_CMD_MASTER);
	*opsp = &vpci_ops;
	*busp = v;
	return 0;
}

void
virtio_pci_detach(void *bus)
{
	struct vpci *v = bus;

	if (v->v_intr_on)
		vpci_intr_disconnect(v, v->v_sc);
	/* Bus mastering off: nothing in memory is the device's any more. */
	(void)cfg_put(v, PCI_CFG_COMMAND, 2,
	    cfg_get(v, PCI_CFG_COMMAND, 2) & ~PCI_CMD_MASTER);
	vpci_free(v);
}

/* -------- memory the device reads and writes -------- */

#define VDMA_PAGE	4096ULL

void *
vdma_alloc(size_t len)
{
	void *p;

	/* Whole pages, page aligned. */
	len = (len + VDMA_PAGE - 1) & ~(size_t)(VDMA_PAGE - 1);
	p = xmalloc(len, 12, pinned_heap);
	if (p != 0)
		memset(p, 0, len);
	return p;
}

void
vdma_free(void *p)
{
	if (p != 0)
		xmfree(p, pinned_heap);
}

/*
 * xmemdma64 with XMEM_HIDE is the call that returns the real address
 * (XMEM_UNHIDE returns 0).  On POWER, whose DMA is coherent, it hides nothing:
 * the CPU goes on reading and writing the page.
 */
uint64_t
vdma_addr(void *kva)
{
	struct xmem xd;
	uint64_t ra;

	memset(&xd, 0, sizeof(xd));
	xd.aspace_id = XMEM_GLOBAL;
	ra = (uint64_t)xmemdma64(&xd, (caddr_t)kva, XMEM_HIDE);
	return (ra & ~(VDMA_PAGE - 1)) | ((uint64_t)kva & (VDMA_PAGE - 1));
}

int
vdma_segs(void *kva, size_t len, int device_writes, struct vq_seg *segs, int max)
{
	unsigned char *p = kva;
	uint64_t ra;
	size_t chunk;
	int n = 0;

	while (len > 0) {
		chunk = VDMA_PAGE - ((uint64_t)p & (VDMA_PAGE - 1));
		if (chunk > len)
			chunk = len;
		ra = vdma_addr(p);
		if (n > 0 && segs[n - 1].addr + segs[n - 1].len == ra) {
			segs[n - 1].len += (vq_u32)chunk;
		} else {
			if (n == max)
				return 0;
			segs[n].addr = ra;
			segs[n].len = (vq_u32)chunk;
			segs[n].device_writes = device_writes;
			n++;
		}
		p += chunk;
		len -= chunk;
	}
	return n;
}

void
vdma_sync(void)
{
	io_sync();
}

static void
vdma_mb(void)
{
	io_sync();
}

const struct vq_sync_ops vdma_sync_ops = { 0, 0, vdma_mb };
