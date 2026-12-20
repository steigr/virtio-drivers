/*
 * virtio-serial for AIX: the interface user programs see.
 *
 * Each port of an adapter vserN is a character device, /dev/vserNp<port>, and
 * a named port is also /dev/virtio-ports/<name>, a link the Configure method
 * makes.  One program can have a port open at a time.
 *
 * read() blocks for data and returns 0 when the host end is not connected.
 * write() blocks for a free buffer.  poll() and select() report POLLIN, POLLOUT
 * and POLLPRI for a host end that is not connected.  Bytes pass through
 * untouched: a port is not a tty.
 */
#ifndef _VIRTIO_SERIAL_H_
#define _VIRTIO_SERIAL_H_

#include <sys/ioctl.h>

#define VIRTIO_SERIAL_NAME_MAX		64
#define VIRTIO_SERIAL_MAX_PORTS		31

#define VIRTIO_SERIAL_F_CONSOLE		0x1	/* the device calls this port its console */
#define VIRTIO_SERIAL_F_HOST_OPEN	0x2	/* a program is connected to the host end */
#define VIRTIO_SERIAL_F_PRESENT		0x4	/* the device announced the port */

struct virtio_serial_info {
	unsigned int	vi_port;
	unsigned int	vi_flags;
	char		vi_name[VIRTIO_SERIAL_NAME_MAX];	/* "" for an unnamed port */
};

#define VIRTIO_SERIAL_GETINFO	_IOR('V', 1, struct virtio_serial_info)

/*
 * What sysconfig(SYS_CFGDD, CFG_QVPD) returns to the Configure method: every
 * port the device has, so that it can make the special files.
 */
struct virtio_serial_ports {
	unsigned int	vp_nports;
	struct virtio_serial_info vp_port[VIRTIO_SERIAL_MAX_PORTS];
};

/* Minor numbers: an adapter has 32, one per port. */
#define VIRTIO_SERIAL_MINOR(unit, port)	(((unit) << 5) | (port))
#define VIRTIO_SERIAL_UNIT(minor)	((minor) >> 5)
#define VIRTIO_SERIAL_PORT(minor)	((minor) & 31)
#define VIRTIO_SERIAL_MAX_UNITS		8

#endif /* _VIRTIO_SERIAL_H_ */
