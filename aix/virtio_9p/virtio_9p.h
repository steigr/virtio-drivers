/*
 * virtio-9p for AIX: what the kernel extension and its user programs (the
 * Configure method, mount_9p) agree on.
 */
#ifndef _VIRTIO_9P_H_
#define _VIRTIO_9P_H_

#include "virtio_dds.h"

/* The filesystem type: its name in /etc/vfs, and its gfs number. */
#define VIRTIO_9P_NAME		"9p"
#define VIRTIO_9P_GFS		24		/* in MNT_USRVFS..MNT_USRLAST */

/* What the Configure method passes with SYS_CFGKMOD. */
struct virtio_9p_cfg {
	struct virtio_dds c_dds;
};

#endif /* _VIRTIO_9P_H_ */
