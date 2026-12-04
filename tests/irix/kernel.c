/*
 * The IRIX kernel of tests/irix/shim/irix_kernel.h, for host tests of the IRIX drivers.
 * Single-threaded: a sleep is the test's hook, which lets the fake device run.
 */
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdlib.h>

#include "irix_kernel.h"

int	k_warnings;
char	k_lastmsg[256];
char	k_lastwarn[256];
long	k_allocated;
int	k_locks_held;
void	(*k_delay_hook)(void);
int	(*k_wait_hook)(sv_t *sv);

/* -------- misc -------- */

void
cmn_err(int level, char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(k_lastmsg, sizeof(k_lastmsg), fmt, ap);
	va_end(ap);
	if (level == CE_WARN) {
		k_warnings++;
		memcpy(k_lastwarn, k_lastmsg, sizeof(k_lastwarn));
	}
	assert(level != CE_PANIC);
	if (getenv("TEST_VERBOSE") != NULL)
		fprintf(stderr, "cmn_err(%d): %s\n", level, k_lastmsg);
}

/* Unbounded, as the kernel's is: ASan sees a write past the caller's buffer. */
int
k_sprintf(char *buf, const char *fmt, ...)
{
	char tmp[1024];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
	va_end(ap);
	assert(n >= 0 && (size_t)n < sizeof(tmp));
	memcpy(buf, tmp, (size_t)n + 1);
	return n;
}

void
us_delay(int us)
{
	(void)us;
	assert(k_locks_held == 0);	/* never spin with a spin lock held */
	if (k_delay_hook != NULL)
		k_delay_hook();
}

void
dki_dcache_wb(void *addr, int len)
{
	assert(addr != NULL && len >= 0);
}

void
dki_dcache_inval(void *addr, int len)
{
	assert(addr != NULL && len >= 0);
}

void
flushbus(void)
{
}

int
copyout(void *from, void *to, size_t len)
{
	if (to == NULL)
		return -1;
	memcpy(to, from, len);
	return 0;
}

/* -------- memory -------- */

void *
kmem_zalloc(size_t size, int flags)
{
	void *p;

	(void)flags;
	assert(size > 0);
	p = calloc(1, size);
	assert(p != NULL);
	k_allocated++;
	return p;
}

void
kmem_free(void *p, size_t size)
{
	assert(p != NULL && size > 0);
	free(p);
	k_allocated--;
}

/* -------- locks and synchronization variables -------- */

struct test_lock {
	int	held;
};

struct test_mutex {
	int	held;
};

struct test_sv {
	int	broadcasts;
};

lock_t *
LOCK_ALLOC(int hier, int min_pl, void *info, int flags)
{
	(void)hier;
	(void)min_pl;
	(void)info;
	return kmem_zalloc(sizeof(lock_t), flags);
}

void
LOCK_DEALLOC(lock_t *l)
{
	assert(!l->held);
	kmem_free(l, sizeof(*l));
}

int
LOCK(lock_t *l, int pl)
{
	assert(!l->held);		/* a spin lock taken twice is a hang */
	l->held = 1;
	k_locks_held++;
	return pl + 100;
}

void
UNLOCK(lock_t *l, int s)
{
	assert(l->held);
	assert(s >= 100);
	l->held = 0;
	k_locks_held--;
}

mutex_t *
MUTEX_ALLOC(int type, int flags, char *name)
{
	(void)type;
	(void)name;
	return kmem_zalloc(sizeof(mutex_t), flags);
}

void
MUTEX_DEALLOC(mutex_t *m)
{
	assert(!m->held);
	kmem_free(m, sizeof(*m));
}

void
MUTEX_LOCK(mutex_t *m, int pri)
{
	(void)pri;
	assert(!m->held);
	assert(k_locks_held == 0);	/* a sleeping lock under a spin lock */
	m->held = 1;
}

void
MUTEX_UNLOCK(mutex_t *m)
{
	assert(m->held);
	m->held = 0;
}

sv_t *
SV_ALLOC(int type, int flags, char *name)
{
	(void)type;
	(void)name;
	return kmem_zalloc(sizeof(sv_t), flags);
}

void
SV_DEALLOC(sv_t *sv)
{
	kmem_free(sv, sizeof(*sv));
}

void
SV_BROADCAST(sv_t *sv)
{
	sv->broadcasts++;
}

int
SV_WAIT_SIG(sv_t *sv, lock_t *l, int s)
{
	UNLOCK(l, s);
	assert(k_locks_held == 0);
	if (k_delay_hook != NULL)
		k_delay_hook();
	return k_wait_hook != NULL ? k_wait_hook(sv) : 1;
}

/* -------- timeouts: one pending at a time, as the drivers use them -------- */

static void	(*t_fn)();
static void	*t_arg;
static toid_t	t_id, t_next = 1;

toid_t
itimeout(void (*fn)(), void *arg, long ticks, int pl)
{
	(void)pl;
	assert(ticks > 0);
	assert(t_id == 0);
	t_fn = fn;
	t_arg = arg;
	t_id = t_next++;
	return t_id;
}

int
untimeout_wait(toid_t id)
{
	if (id != 0 && id == t_id)
		t_id = 0;
	return 0;
}

long
drv_usectohz(long us)
{
	return us / 10000 > 0 ? us / 10000 : 1;
}

int
k_fire_timeout(void)
{
	void (*fn)(void *);

	if (t_id == 0)
		return 0;
	t_id = 0;
	fn = (void (*)(void *))t_fn;
	fn(t_arg);
	return 1;
}

int
k_timeout_pending(void)
{
	return t_id != 0;
}

/* -------- the hardware graph: vertices, and named edges between them -------- */

#define HW_MAX	64

static struct {
	int	used;
	int	refs;
	int	mode;
	void	*info;
} hw_v[HW_MAX] = { { 1, 0, 0, NULL } };		/* 0 is the root */

static struct {
	int		used;
	vertex_hdl_t	from, to;
	char		name[80];
} hw_e[HW_MAX];

/* Handles are index + 1, so that neither 0 nor GRAPH_VERTEX_NONE is one. */
vertex_hdl_t hwgraph_root = 1;

static int
hw_index(vertex_hdl_t v)
{
	assert(v >= 1 && v <= HW_MAX && hw_v[v - 1].used);
	return (int)(v - 1);
}

static int
hw_edge(vertex_hdl_t from, const char *name, size_t len)
{
	int i;

	for (i = 0; i < HW_MAX; i++)
		if (hw_e[i].used && hw_e[i].from == from && strlen(hw_e[i].name) == len &&
		    strncmp(hw_e[i].name, name, len) == 0)
			return i;
	return -1;
}

static vertex_hdl_t
hw_new(void)
{
	int i;

	for (i = 1; i < HW_MAX; i++) {
		if (!hw_v[i].used) {
			memset(&hw_v[i], 0, sizeof(hw_v[i]));
			hw_v[i].used = 1;
			return (vertex_hdl_t)(i + 1);
		}
	}
	assert(!"hardware graph full");
	return GRAPH_VERTEX_NONE;
}

static void
hw_link(vertex_hdl_t from, const char *name, size_t len, vertex_hdl_t to)
{
	int i;

	assert(len < sizeof(hw_e[0].name));
	for (i = 0; i < HW_MAX; i++) {
		if (!hw_e[i].used) {
			hw_e[i].used = 1;
			hw_e[i].from = from;
			hw_e[i].to = to;
			memcpy(hw_e[i].name, name, len);
			hw_e[i].name[len] = 0;
			return;
		}
	}
	assert(!"hardware graph full");
}

/* Walks path from from; with create, makes what is missing. The last vertex, or NONE. */
static vertex_hdl_t
hw_walk(vertex_hdl_t from, const char *path, int create, int *made_last)
{
	const char *c = path, *slash;
	size_t len;
	int e;

	(void)hw_index(from);
	*made_last = 0;
	while (*c != 0) {
		slash = strchr(c, '/');
		len = slash != NULL ? (size_t)(slash - c) : strlen(c);
		assert(len > 0);
		e = hw_edge(from, c, len);
		if (e >= 0) {
			from = hw_e[e].to;
			*made_last = 0;
		} else if (create) {
			vertex_hdl_t v = hw_new();

			hw_link(from, c, len, v);
			from = v;
			*made_last = 1;
		} else
			return GRAPH_VERTEX_NONE;
		c += len;
		if (*c == '/')
			c++;
	}
	return from;
}

graph_error_t
hwgraph_char_device_add(vertex_hdl_t from, char *path, char *prefix, vertex_hdl_t *vp)
{
	int made;

	assert(prefix != NULL);
	*vp = hw_walk(from, path, 1, &made);
	return made ? GRAPH_SUCCESS : GRAPH_DUP;
}

graph_error_t
hwgraph_path_add(vertex_hdl_t from, char *path, vertex_hdl_t *vp)
{
	int made;

	*vp = hw_walk(from, path, 1, &made);
	hw_v[hw_index(*vp)].refs++;
	return GRAPH_SUCCESS;
}

graph_error_t
hwgraph_edge_add(vertex_hdl_t from, vertex_hdl_t to, char *name)
{
	(void)hw_index(from);
	(void)hw_index(to);
	if (hw_edge(from, name, strlen(name)) >= 0)
		return GRAPH_DUP;
	hw_link(from, name, strlen(name), to);
	return GRAPH_SUCCESS;
}

graph_error_t
hwgraph_edge_remove(vertex_hdl_t from, char *name, vertex_hdl_t *vp)
{
	int e = hw_edge(from, name, strlen(name));

	if (e < 0)
		return GRAPH_NOT_FOUND;
	if (vp != NULL)
		*vp = hw_e[e].to;
	hw_e[e].used = 0;
	return GRAPH_SUCCESS;
}

graph_error_t
hwgraph_traverse(vertex_hdl_t from, char *path, vertex_hdl_t *vp)
{
	int made;
	vertex_hdl_t v = hw_walk(from, path, 0, &made);

	if (v == GRAPH_VERTEX_NONE)
		return GRAPH_NOT_FOUND;
	hw_v[hw_index(v)].refs++;
	*vp = v;
	return GRAPH_SUCCESS;
}

/* A vertex that still has edges to or from it is in use, as in IRIX. */
graph_error_t
hwgraph_vertex_destroy(vertex_hdl_t v)
{
	int i, x = hw_index(v);

	assert(v != hwgraph_root);
	for (i = 0; i < HW_MAX; i++)
		if (hw_e[i].used && (hw_e[i].from == v || hw_e[i].to == v))
			return GRAPH_IN_USE;
	assert(hw_v[x].refs == 0);	/* every traverse was unref'd */
	hw_v[x].used = 0;
	return GRAPH_SUCCESS;
}

void
hwgraph_vertex_unref(vertex_hdl_t v)
{
	int x = hw_index(v);

	assert(hw_v[x].refs > 0);
	hw_v[x].refs--;
}

void
hwgraph_chmod(vertex_hdl_t v, int mode)
{
	hw_v[hw_index(v)].mode = mode;
}

void
device_info_set(dev_t dev, void *info)
{
	hw_v[hw_index((vertex_hdl_t)dev)].info = info;
}

void *
device_info_get(dev_t dev)
{
	vertex_hdl_t v = (vertex_hdl_t)dev;

	if (v < 1 || v > HW_MAX || !hw_v[v - 1].used)
		return NULL;
	return hw_v[v - 1].info;
}

vertex_hdl_t
k_hw_lookup(const char *path)
{
	int made;

	return hw_walk(hwgraph_root, path, 0, &made);
}

int
k_hw_vertices(void)
{
	int i, n = 0;

	for (i = 0; i < HW_MAX; i++)
		n += hw_v[i].used;
	return n;
}

int
k_hw_edges(void)
{
	int i, n = 0;

	for (i = 0; i < HW_MAX; i++)
		n += hw_e[i].used;
	return n;
}

int
k_hw_mode(vertex_hdl_t v)
{
	return hw_v[hw_index(v)].mode;
}

/* -------- uio -------- */

int
uiomove(void *cp, size_t n, uio_rw_t rw, uio_t *uio)
{
	assert(k_locks_held == 0);	/* may fault: never under a spin lock */
	assert(n <= uio->uio_resid);
	if (uio->uio_fault)
		return EFAULT;
	if (rw == UIO_READ)
		memcpy(uio->uio_base, cp, n);
	else
		memcpy(cp, uio->uio_base, n);
	uio->uio_base += n;
	uio->uio_resid -= n;
	return 0;
}

/* -------- poll -------- */

struct pollhead *
phalloc(int flags)
{
	return kmem_zalloc(sizeof(struct pollhead), flags);
}

void
phfree(struct pollhead *ph)
{
	kmem_free(ph, sizeof(*ph));
}

void
pollwakeup(struct pollhead *ph, short events)
{
	assert(k_locks_held == 0);
	ph->ph_gen++;
	ph->ph_events |= events;
}
