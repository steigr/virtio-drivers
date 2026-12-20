/*
 * The device dependent structure a virtio driver's Configure method builds from
 * the ODM and passes to the driver with sysconfig: where the PCI function is,
 * and its interrupt.  Shared by the kernel and the user-space method, so it
 * holds only fixed-width fields.
 */
#ifndef _VIRTIO_DDS_H_
#define _VIRTIO_DDS_H_

#define VIRTIO_DDS_VERSION	1

struct virtio_dds {
	unsigned int	vd_version;		/* VIRTIO_DDS_VERSION */
	unsigned int	vd_bid;			/* the parent PCI bus's bus_id */
	unsigned int	vd_devfn;		/* device << 3 | function: connwhere */
	int		vd_intr_level;		/* bus_intr_level; -1 to poll */
	int		vd_intr_priority;	/* intr_priority (INTCLASS*) */
	unsigned int	vd_bar_bus[6];		/* bus_mem_addr per BAR; 0: as found */
	char		vd_name[16];		/* the ODM device: vser0, v9p0 */
};

#endif /* _VIRTIO_DDS_H_ */
