/*
 * Just enough of the IRIX 6.5 kernel's DDI/DKI for an IRIX virtio driver to build and run on
 * the host, unchanged: memory, locks, synchronization variables, the hardware graph, timeouts,
 * uio, poll heads, cmn_err. tests/irix/kernel.c implements it, with checks a real kernel would
 * only show as a hang or a panic: a lock taken twice or released unheld, memory or graph
 * vertices left behind at unload.
 *
 * Each sys/ header in this directory includes this one, so that the driver's own includes
 * work as they are. The system's sys/types.h, sys/errno.h and sys/ioctl.h are used.
 */
#ifndef _TEST_IRIX_KERNEL_H
#define _TEST_IRIX_KERNEL_H

#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <sys/ioctl.h>

/* -------- misc -------- */

/* This directory's sys/filio.h hides the system's, which is where macOS has FIONREAD. */
#ifndef FIONREAD
#define FIONREAD	_IOR('f', 127, int)
#endif

#define D_MP		0x1
#define M_VERSION	"test"

#define bcopy(s, d, n)	memmove((d), (s), (n))
#define bzero(p, n)	memset((p), 0, (n))
/* The kernel's own, which macOS's libc would warn about. */
#define sprintf		k_sprintf
int	k_sprintf(char *buf, const char *fmt, ...);

#define CE_CONT		0
#define CE_NOTE		1
#define CE_WARN		2
#define CE_PANIC	3
void	cmn_err(int level, char *fmt, ...);

void	us_delay(int us);
void	dki_dcache_wb(void *addr, int len);
void	dki_dcache_inval(void *addr, int len);
void	flushbus(void);
int	copyout(void *from, void *to, size_t len);

typedef struct cred cred_t;

/* -------- memory -------- */

#define KM_SLEEP	0x0000
#define KM_NOSLEEP	0x0001
#define KM_PHYSCONTIG	0x8000
#define KM_CACHEALIGN	0x0800
void	*kmem_zalloc(size_t size, int flags);
void	kmem_free(void *p, size_t size);

/* -------- locks and synchronization variables -------- */

typedef struct test_lock lock_t;
typedef struct test_mutex mutex_t;
typedef struct test_sv sv_t;

#define plhi		6
#define pltimeout	5
#define MUTEX_DEFAULT	0
#define SV_DEFAULT	0

lock_t	*LOCK_ALLOC(int hier, int min_pl, void *info, int flags);
void	LOCK_DEALLOC(lock_t *l);
int	LOCK(lock_t *l, int pl);
void	UNLOCK(lock_t *l, int s);

mutex_t	*MUTEX_ALLOC(int type, int flags, char *name);
void	MUTEX_DEALLOC(mutex_t *m);
void	MUTEX_LOCK(mutex_t *m, int pri);
void	MUTEX_UNLOCK(mutex_t *m);

sv_t	*SV_ALLOC(int type, int flags, char *name);
void	SV_DEALLOC(sv_t *sv);
void	SV_BROADCAST(sv_t *sv);
/* Releases the lock and sleeps: nonzero when woken by SV_BROADCAST, 0 by a signal (DDI/DKI). */
int	SV_WAIT_SIG(sv_t *sv, lock_t *l, int s);

/* -------- timeouts -------- */

typedef int toid_t;
toid_t	itimeout(void (*fn)(), void *arg, long ticks, int pl);
int	untimeout_wait(toid_t id);
long	drv_usectohz(long us);

/* -------- the hardware graph -------- */

typedef unsigned long vertex_hdl_t;
#define GRAPH_VERTEX_NONE	((vertex_hdl_t)-1)
#define GRAPH_SUCCESS		0
#define GRAPH_DUP		1
#define GRAPH_NOT_FOUND		2
#define GRAPH_IN_USE		3
typedef int graph_error_t;

extern vertex_hdl_t hwgraph_root;
graph_error_t	hwgraph_char_device_add(vertex_hdl_t from, char *path, char *prefix,
		    vertex_hdl_t *vp);
graph_error_t	hwgraph_path_add(vertex_hdl_t from, char *path, vertex_hdl_t *vp);
graph_error_t	hwgraph_edge_add(vertex_hdl_t from, vertex_hdl_t to, char *name);
graph_error_t	hwgraph_edge_remove(vertex_hdl_t from, char *name, vertex_hdl_t *vp);
graph_error_t	hwgraph_traverse(vertex_hdl_t from, char *path, vertex_hdl_t *vp);
graph_error_t	hwgraph_vertex_destroy(vertex_hdl_t v);
void		hwgraph_vertex_unref(vertex_hdl_t v);
void		hwgraph_chmod(vertex_hdl_t v, int mode);
#define vhdl_to_dev(v)	((dev_t)(v))
void	device_info_set(dev_t dev, void *info);
void	*device_info_get(dev_t dev);

/* -------- uio -------- */

#define FNDELAY		0x04
#define FNONBLOCK	0x80
typedef enum { UIO_READ, UIO_WRITE } uio_rw_t;
typedef struct uio {
	unsigned char	*uio_base;	/* the program's buffer */
	size_t		uio_resid;
	int		uio_fmode;
	int		uio_fault;	/* uiomove fails: a bad address */
} uio_t;
int	uiomove(void *cp, size_t n, uio_rw_t rw, uio_t *uio);

/* -------- poll -------- */

#define POLLIN		0x0001
#define POLLPRI		0x0002
#define POLLOUT		0x0004
#define POLLRDNORM	0x0040
#define POLLERR		0x0008
#define POLLHUP		0x0010
struct pollhead {
	unsigned int	ph_gen;
	short		ph_events;	/* every pollwakeup since the test last looked */
};
#define POLLGEN(ph)	((ph)->ph_gen)
struct pollhead	*phalloc(int flags);
void		phfree(struct pollhead *ph);
void		pollwakeup(struct pollhead *ph, short events);

/* -------- what the test sees of it (kernel.c) -------- */

extern int	k_warnings;		/* CE_WARN messages so far */
extern char	k_lastmsg[256];		/* the last cmn_err message */
extern char	k_lastwarn[256];	/* ... and the last CE_WARN one */
extern long	k_allocated;		/* kmem_zalloc'd blocks not yet freed */
extern int	k_locks_held;		/* spin locks held now */
/* Called by us_delay, and by SV_WAIT_SIG with the lock released: the device's turn. */
extern void	(*k_delay_hook)(void);
/* What SV_WAIT_SIG returns after the hook: 1, or 0 for a signal. */
extern int	(*k_wait_hook)(sv_t *sv);
/* Runs the pending timeout, if there is one: 1 if it ran. */
int		k_fire_timeout(void);
int		k_timeout_pending(void);
/* The vertex at path from the root, or GRAPH_VERTEX_NONE; and how many there are. */
vertex_hdl_t	k_hw_lookup(const char *path);
int		k_hw_vertices(void);
int		k_hw_edges(void);
int		k_hw_mode(vertex_hdl_t v);

#endif /* _TEST_IRIX_KERNEL_H */
