/*
 * Just enough of the Mac OS X kernel's headers for macos/virtio_9p/p9fs_proto.c to build on
 * the host: the BSD types (with _DEFAULT_SOURCE on glibc), printf, bcopy, and the channel's
 * sleep and wakeup, which the test provides. Each sys/ header here includes this one; the
 * system's own sys/param.h, sys/queue.h and sys/errno.h are used as they are.
 */
#ifndef _TEST_XNU_H
#define _TEST_XNU_H

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/types.h>

#define PRIBIO 16

struct vnode;
struct mount;
enum vtype { VNON, VREG, VDIR, VBLK, VCHR, VLNK, VSOCK, VFIFO, VBAD };

int	tsleep(void *chan, int pri, const char *wmesg, int timo);
void	wakeup(void *chan);

#endif
