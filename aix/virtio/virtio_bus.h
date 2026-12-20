/*
 * What a virtio driver and the AIX virtio-pci transport share.
 *
 * The transport owns how the device is reached (PCI config space through
 * pci_cfgrw, the BAR through io_map, the interrupt through i_init); a driver
 * owns the queues and never touches a register.  The device's Configure method
 * hands the driver a virtio_dds, which says where the function is, and the
 * driver calls virtio_pci_attach with it.
 */
#ifndef _VIRTIO_BUS_H_
#define _VIRTIO_BUS_H_

#include <sys/types.h>
#include "virtio_dds.h"
#include "virtq.h"

/* Device status bits (virtio 1.x 2.1). */
#define VIRTIO_S_ACKNOWLEDGE	0x01
#define VIRTIO_S_DRIVER		0x02
#define VIRTIO_S_DRIVER_OK	0x04
#define VIRTIO_S_FEATURES_OK	0x08
#define VIRTIO_S_FAILED		0x80

/* Interrupt status bits. */
#define VIRTIO_ISR_QUEUE	0x1
#define VIRTIO_ISR_CONFIG	0x2

#define VIRTIO_ID_CONSOLE	3
#define VIRTIO_ID_9P		9

#define VIRTIO_NO_INTR		(-1)

struct virtio_bus_ops {
	/* Feature words: sel 0 is bits 0..31, sel 1 is bits 32..63. */
	uint32_t	(*get_features)(void *bus, unsigned int sel);
	void		(*set_features)(void *bus, unsigned int sel, uint32_t val);
	unsigned int	(*get_status)(void *bus);
	void		(*set_status)(void *bus, unsigned int status);
	/* Largest ring queue q takes; 0 if the queue does not exist. */
	unsigned int	(*queue_max)(void *bus, unsigned int q);
	/* Program queue q's rings, given as bus addresses, and enable it. */
	int		(*queue_setup)(void *bus, unsigned int q, unsigned int num,
			    uint64_t desc, uint64_t avail, uint64_t used);
	void		(*notify)(void *bus, unsigned int q);
	/* One byte of device config space. */
	unsigned int	(*config_read8)(void *bus, unsigned int off);
	/* Read and acknowledge the interrupt status: VIRTIO_ISR_* bits. */
	unsigned int	(*intr_ack)(void *bus);
	/*
	 * Route the device's interrupt to the driver's vd_intr(sc), or stop
	 * doing so.  VIRTIO_NO_INTR: there is no interrupt level for this
	 * function, and the driver keeps the device quiet and polls instead.
	 */
	int		(*intr_connect)(void *bus, void *sc);
	void		(*intr_disconnect)(void *bus, void *sc);
};

struct virtio_driver {
	const char	*vd_name;		/* for messages */
	unsigned int	vd_device_id;
	/* The transport's interrupt handler calls this. */
	void		(*vd_intr)(void *sc);
};

/*
 * Find the function the dds names, check it is the driver's device, map its
 * virtio structures and enable it.  0 or an errno; *busp is the transport's
 * handle for the ops.
 */
int	virtio_pci_attach(const struct virtio_driver *drv,
	    const struct virtio_dds *dds, const struct virtio_bus_ops **opsp,
	    void **busp);
/* Undo virtio_pci_attach.  The driver has reset the device first. */
void	virtio_pci_detach(void *bus);

/* -------- memory the device reads and writes -------- */

/*
 * Pinned kernel memory, zeroed, aligned to a page so that a buffer of a page
 * or less never crosses one.  vdma_alloc returns 0 when there is none.
 */
void	*vdma_alloc(size_t len);
void	vdma_free(void *p);

/*
 * The real addresses of len bytes at kva as at most max segments, adjacent
 * pages merged.  Returns how many, or 0 if max is too few.  QEMU's virtio-pci
 * without iommu_platform takes guest real addresses.
 */
int	vdma_segs(void *kva, size_t len, int device_writes, struct vq_seg *segs,
	    int max);
/* The real address of kva, which must not cross a page with what it covers. */
uint64_t vdma_addr(void *kva);

/* Order CPU stores before the device sees what follows (POWER sync). */
void	vdma_sync(void);

extern const struct vq_sync_ops vdma_sync_ops;

#endif /* _VIRTIO_BUS_H_ */
