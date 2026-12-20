/*
 * mmap for the 9P filesystem: a VMM client segment per mapped file, paged
 * from and to the host by a kernel process.
 *
 * vn_map gives the file a segment (vms_create, V_CLIENT, keyed by its gnode)
 * and sets gn_seg, which AIX maps into the process.  The VMM pages it through
 * the strategy routine registered with vm_mount(D_REMOTE), the same one the
 * vnode operations have as vn_strategy: that is how the VMM finds it for a
 * gnode, and it is called with a list of bufs, as a device driver's strategy
 * is, at a time it may not sleep.  So it only queues them; v9_vm_daemon, a
 * kernel process, does the round trips and completes each buf with iodone.
 * It reaches a buf's pages by attaching its I/O address (vm_att of the xmem
 * descriptor's subspace): xmemout through the segment's own address space
 * would fault on the very page being paged in, and wait for itself.  OpenAFS's
 * AIX port works the same way.
 *
 * read and write still go to the host directly.  On a file with a segment,
 * they write the segment's dirty pages back first and drop the pages they
 * change after, so that a mapping and read(2) see the same data.  The segment
 * lives until the node goes, which writes it back and deletes it.
 */
#include <sys/types.h>
#include <sys/buf.h>
#include <sys/errno.h>
#include <sys/lock_alloc.h>
#include <sys/lock_def.h>
#include <sys/intr.h>
#include <sys/malloc.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/sleep.h>
#include <sys/vmuser.h>
#include <sys/xmem.h>
#include <sys/adspace.h>

#include "kutil.h"
#include "virtio_9p_impl.h"

/* Every page a file can have: the third argument of vm_writep and friends. */
#define V9_ALL_PAGES	((vpn_t)(((offset_t)1 << 40) / PAGESIZE))
#define V9_VM_BUFS	64		/* bufs the VMM keeps for this pager */

static Simple_lock	vm_lock;	/* the queue; taken at INTMAX */
static struct buf	*vm_head, *vm_tail;
static tid_t		vm_ev = EVENT_NULL;	/* the daemon waits here */
static tid_t		vm_exit_ev = EVENT_NULL;
static int		vm_stop, vm_running, vm_ready;
static unsigned char	*vm_buf;	/* the daemon's bounce buffer */

/* -------- the pager -------- */

/*
 * The VMM's strategy entry, one argument as a device driver's: a list of bufs
 * chained by av_forw.  May run where sleeping is not allowed: queue and wake.
 */
int
v9_vm_strategy(struct buf *bp)
{
	struct buf *next;
	int s;

	s = disable_lock(INTMAX, &vm_lock);
	for (; bp != 0; bp = next) {
		next = bp->av_forw;
		bp->av_forw = 0;
		if (vm_tail != 0)
			vm_tail->av_forw = bp;
		else
			vm_head = bp;
		vm_tail = bp;
	}
	e_wakeup_one(&vm_ev);
	unlock_enable(s, &vm_lock);
	return 0;
}

/*
 * The node a buf is for.  For a client segment the VMM puts in b_vp what
 * vms_create was given as the segment's device, the gnode, not a vnode:
 * read as a vnode, its v_gnode is the gnode's gn_ops.
 */
static struct p9node *
vm_node(struct buf *bp)
{
	struct gnode *gp = (struct gnode *)bp->b_vp;

	if (gp == 0 || gp->gn_ops != &virtio_9p_vnodeops)
		return 0;
	return (struct p9node *)gp->gn_data;
}

/* One buf: its pages from the host, or to it. */
static void
vm_io(struct buf *bp)
{
	struct p9node *pn = vm_node(bp);
	unsigned char *page;
	offset_t off, size;
	p9_u32 fid, n, done = 0, got;
	unsigned long count, moved = 0;
	int reading = (bp->b_flags & B_READ) != 0, err = 0;

	bp->b_resid = 0;
	/* A store into a protected page: nothing to do, the page is the file's. */
	if (pn == 0 || (bp->b_flags & B_PFPROT)) {
		if (pn == 0)
			err = EIO;
		goto out;
	}
	off = (offset_t)bp->b_blkno << UBSHIFT;
	count = (unsigned long)bp->b_bcount;
	page = (unsigned char *)vm_att(bp->b_xmemd.subspace_id, bp->b_baddr);
	if ((err = p9node_io_fid(pn, !reading, &fid)) != 0) {
		vm_det((caddr_t)page);
		goto out;
	}
	size = p9node_size(pn);
	while (moved < count) {
		n = count - moved < VIRTIO_9P_IOSIZE ? (p9_u32)(count - moved) :
		    VIRTIO_9P_IOSIZE;
		if (reading) {
			/* Past the end of the file a page reads as zeroes. */
			got = 0;
			while (got < n) {
				err = p9_read(PN_CLIENT(pn), fid,
				    (p9_u64)(off + moved + got), n - got, vm_buf + got,
				    &done);
				if (err != 0 || done == 0)
					break;
				got += done;
			}
			if (err != 0)
				break;
			memset(vm_buf + got, 0, n - got);
			memcpy(page + moved, vm_buf, n);
		} else {
			/* The page's tail past the end of the file is not the file's. */
			if (off + (offset_t)moved >= size)
				break;
			if (off + (offset_t)moved + n > size)
				n = (p9_u32)(size - off - (offset_t)moved);
			memcpy(vm_buf, page + moved, n);
			for (got = 0; err == 0 && got < n; got += done) {
				err = p9_write(PN_CLIENT(pn), fid,
				    (p9_u64)(off + moved + got), n - got, vm_buf + got,
				    &done);
				if (err == 0 && done == 0)
					err = EIO;
			}
		}
		if (err != 0)
			break;
		moved += n;
	}
	vm_det((caddr_t)page);
out:
	if (err != 0) {
		bp->b_flags |= B_ERROR;
		bp->b_error = (char)err;
		bp->b_resid = (unsigned long)bp->b_bcount - moved;
	}
	iodone(bp);
}

/* The kernel process: takes bufs off the queue and does them, until stopped. */
static int
v9_vm_daemon(int flag, void *parms, int len)
{
	struct buf *bp;
	int s;

	(void)setpinit();
	for (;;) {
		s = disable_lock(INTMAX, &vm_lock);
		while (vm_head == 0 && !vm_stop)
			(void)e_sleep_thread(&vm_ev, &vm_lock, LOCK_HANDLER);
		if ((bp = vm_head) == 0) {
			vm_running = 0;
			e_wakeup(&vm_exit_ev);
			unlock_enable(s, &vm_lock);
			return 0;
		}
		vm_head = bp->av_forw;
		if (vm_head == 0)
			vm_tail = 0;
		bp->av_forw = 0;
		unlock_enable(s, &vm_lock);
		vm_io(bp);
	}
}

int
v9_vm_init(void)
{
	pid_t pid;
	int err;

	if (!vm_ready) {
		lock_alloc(&vm_lock, LOCK_ALLOC_PIN, 9, 0);
		simple_lock_init(&vm_lock);
		vm_ready = 1;
	}
	if ((vm_buf = xmalloc(VIRTIO_9P_IOSIZE, 12, kernel_heap)) == 0)
		return ENOMEM;
	vm_stop = 0;
	if ((pid = creatp()) == (pid_t)-1) {
		xmfree(vm_buf, kernel_heap);
		return EAGAIN;
	}
	vm_running = 1;
	if ((err = initp(pid, v9_vm_daemon, 0, 0, "v9pvm")) != 0) {
		vm_running = 0;
		xmfree(vm_buf, kernel_heap);
		return err;
	}
	if ((err = vm_mount(D_REMOTE, (dev_t)v9_vm_strategy, V9_VM_BUFS)) != 0) {
		v9_vm_fini();
		return err;
	}
	return 0;
}

void
v9_vm_fini(void)
{
	int s;

	(void)vm_umount(D_REMOTE, (dev_t)v9_vm_strategy);
	s = disable_lock(INTMAX, &vm_lock);
	vm_stop = 1;
	e_wakeup(&vm_ev);
	while (vm_running)
		(void)e_sleep_thread(&vm_exit_ev, &vm_lock, LOCK_HANDLER);
	unlock_enable(s, &vm_lock);
	if (vm_buf != 0) {
		xmfree(vm_buf, kernel_heap);
		vm_buf = 0;
	}
}

/* -------- what the vnode operations use -------- */

int
v9_vm_map(struct p9node *pn, int rdonly)
{
	struct gnode *gp = &pn->pn_gnode;
	int err;

	lock_write(&pn->pn_fidlock);
	if (pn->pn_seg == 0) {
		err = vms_create(&pn->pn_seg, V_CLIENT, (dev_t)gp,
		    (vmsize_t)p9node_size(pn), 0, 0);
		if (err != 0) {
			pn->pn_seg = 0;
			lock_done(&pn->pn_fidlock);
			return ENOMEM;
		}
		gp->gn_seg = pn->pn_seg;
	}
	if (rdonly)
		gp->gn_mrdcnt++;
	else
		gp->gn_mwrcnt++;
	lock_done(&pn->pn_fidlock);
	return 0;
}

void
v9_vm_unmap(struct p9node *pn, int rdonly)
{
	struct gnode *gp = &pn->pn_gnode;

	lock_write(&pn->pn_fidlock);
	if (rdonly && gp->gn_mrdcnt > 0)
		gp->gn_mrdcnt--;
	else if (!rdonly && gp->gn_mwrcnt > 0)
		gp->gn_mwrcnt--;
	lock_done(&pn->pn_fidlock);
}

/* Dirty pages to the host, and wait: before a direct read or write. */
void
v9_vm_writeback(struct p9node *pn)
{
	if (pn->pn_seg != 0) {
		(void)vm_writep(pn->pn_seg, 0, V9_ALL_PAGES);
		(void)vms_iowait(pn->pn_seg);
	}
}

/* Drop the cached pages over [off, off + len): after a direct write. */
void
v9_vm_invalidate(struct p9node *pn, offset_t off, offset_t len)
{
	vpn_t first, last;

	if (pn->pn_seg == 0 || len <= 0)
		return;
	first = (vpn_t)(off / PAGESIZE);
	last = (vpn_t)((off + len - 1) / PAGESIZE);
	(void)vm_releasep(pn->pn_seg, first, last - first + 1);
	(void)vms_iowait(pn->pn_seg);
}

/* Pages past a new end of file. */
void
v9_vm_truncate(struct p9node *pn, offset_t size)
{
	vpn_t first;

	if (pn->pn_seg == 0)
		return;
	first = (vpn_t)((size + PAGESIZE - 1) / PAGESIZE);
	(void)vm_releasep(pn->pn_seg, first, V9_ALL_PAGES - first);
	(void)vms_iowait(pn->pn_seg);
}

/* The node is going: what the segment holds to the host, then the segment. */
void
v9_vm_release(struct p9node *pn)
{
	if (pn->pn_seg == 0)
		return;
	v9_vm_writeback(pn);
	(void)vms_delete(pn->pn_seg);
	pn->pn_seg = 0;
	pn->pn_gnode.gn_seg = 0;
}
