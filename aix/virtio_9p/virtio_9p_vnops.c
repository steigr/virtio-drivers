/*
 * The vnode operations of the 9P filesystem for AIX.
 *
 * Locks are the guest's own (v9_lockctl).  File data is not cached: read and write go to the host a message at a time
 * through a bounce buffer, so what the host changes is seen at once and close
 * has nothing to flush.  There is no VM segment behind a file, so mmap and
 * running programs from a mount are not supported (vn_map says ENOSYS).
 *
 * One node per qid, its gnode and vnode inside it.  pn_count is the vnode's
 * hold count, kept under the mount's hash lock so that a lookup finding a node
 * and the last release removing it cannot cross.  The last release clunks the
 * node's fids and frees it.
 *
 * The device does no permission checks on the guest's behalf: it acts as one
 * host user whichever guest user asks, so this file does them, from attributes
 * at most a clock tick old.  Root passes them, but for exec, as on JFS.
 */
#include <sys/types.h>
#include <sys/access.h>
#include <sys/chownx.h>
#include <sys/cred.h>
#include <sys/dir.h>
#include <sys/errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/flock.h>
#include <sys/lock_alloc.h>
#include <sys/lock_def.h>
#include <sys/malloc.h>
#include <sys/poll.h>
#include <sys/shm.h>
#include <sys/sleep.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/vattr.h>
#include <sys/vfs.h>
#include <sys/vnode.h>

#include "kutil.h"
#include "virtio_9p_impl.h"

extern time_t	lbolt;
extern int	get_umask(void);
extern int	groupmember_cr(gid_t, struct ucred *);

#define IS_RDONLY(pn)	((pn)->pn_mnt->pm_rdonly)
#define PN_OWNERS(pn)	((pn)->pn_mnt->pm_owners)

/* -------- nodes -------- */

/* File types in 9P2000.L's mode: Linux's, which AIX's have the same values as. */
#define P9_S_IFMT	0170000
#define P9_S_IFSOCK	0140000
#define P9_S_IFLNK	0120000
#define P9_S_IFREG	0100000
#define P9_S_IFBLK	0060000
#define P9_S_IFDIR	0040000
#define P9_S_IFCHR	0020000
#define P9_S_IFIFO	0010000

static enum vtype
mode_to_vtype(p9_u32 mode)
{
	switch (mode & P9_S_IFMT) {
	case P9_S_IFREG:	return VREG;
	case P9_S_IFDIR:	return VDIR;
	case P9_S_IFLNK:	return VLNK;
	case P9_S_IFCHR:	return VCHR;
	case P9_S_IFBLK:	return VBLK;
	case P9_S_IFIFO:	return VFIFO;
	case P9_S_IFSOCK:	return VSOCK;
	default:		return VNON;
	}
}

/*
 * Inode numbers are for a 32-bit stat to hold as well: a host's may not fit,
 * and a 32-bit program's stat fails with EOVERFLOW on one that does not.
 */
static ino_t
pn_ino_of(p9_u64 p)
{
	ino_t ino = (ino_t)((p ^ (p >> 32)) & 0xffffffffULL);

	return ino != 0 ? ino : 1;
}

static struct p9node *
pn_find_locked(struct p9mount *pm, p9_u64 path)
{
	struct p9node *pn;

	for (pn = pm->pm_hash[path % VIRTIO_9P_HASHSZ]; pn != 0; pn = pn->pn_hnext)
		if (pn->pn_path == path)
			return pn;
	return 0;
}

static void
pn_set_attr(struct p9node *pn, const struct p9_attr *a)
{
	simple_lock(&pn->pn_lock);
	pn->pn_attr = *a;
	pn->pn_attrtime = (long)lbolt;
	simple_unlock(&pn->pn_lock);
}

static void
p9node_free(struct p9node *pn)
{
	struct p9mount *pm = pn->pn_mnt;
	struct p9_client *c = PN_CLIENT(pn);
	int last = pm->pm_unmounted && pn == pm->pm_root;

	/* The segment's dirty pages need the fids: first. */
	v9_vm_release(pn);

	if (pn->pn_rfid != P9_NOFID)
		(void)p9_clunk(c, pn->pn_rfid);
	if (pn->pn_wfid != P9_NOFID)
		(void)p9_clunk(c, pn->pn_wfid);
	if (pn->pn_oldfid != P9_NOFID)
		(void)p9_clunk(c, pn->pn_oldfid);
	if (pn->pn_fid != P9_NOFID)
		(void)p9_clunk(c, pn->pn_fid);
	if (pn->pn_vp != 0)
		(void)vn_free(pn->pn_vp);
	lock_free(&pn->pn_lock);
	lock_free(&pn->pn_fidlock);
	lock_free(&pn->pn_gnode.gn_reclk_lock);
	xmfree(pn, kernel_heap);
	if (last)
		p9mount_free(pm);
}

int
p9node_get(struct p9mount *pm, p9_u32 fid, const struct p9_attr *a,
    struct p9node **pnp)
{
	struct p9node *pn, *fresh;
	struct gnode *gp;
	p9_u32 old;
	int err;

	simple_lock(&pm->pm_hashlock);
	pn = pn_find_locked(pm, a->qid.path);
	if (pn != 0) {
		pn->pn_count++;
		pn->pn_vp->v_count = pn->pn_count;
		simple_unlock(&pm->pm_hashlock);
		/* The name just walked is the one known to work. */
		simple_lock(&pn->pn_lock);
		old = pn->pn_oldfid;
		pn->pn_oldfid = pn->pn_fid;
		pn->pn_fid = fid;
		pn->pn_flags &= ~P9N_REMOVED;
		simple_unlock(&pn->pn_lock);
		if (old != P9_NOFID)
			(void)p9_clunk(pm->pm_c, old);
		pn_set_attr(pn, a);
		*pnp = pn;
		return 0;
	}
	simple_unlock(&pm->pm_hashlock);

	fresh = xmalloc(sizeof(*fresh), 3, kernel_heap);
	if (fresh == 0) {
		(void)p9_clunk(pm->pm_c, fid);
		return ENOMEM;
	}
	memset(fresh, 0, sizeof(*fresh));
	fresh->pn_mnt = pm;
	fresh->pn_path = a->qid.path;
	fresh->pn_fid = fid;
	fresh->pn_oldfid = P9_NOFID;
	fresh->pn_rfid = P9_NOFID;
	fresh->pn_wfid = P9_NOFID;
	fresh->pn_count = 1;
	fresh->pn_attr = *a;
	fresh->pn_attrtime = (long)lbolt;
	lock_alloc(&fresh->pn_lock, LOCK_ALLOC_PAGED, 5, -1);
	simple_lock_init(&fresh->pn_lock);
	lock_alloc(&fresh->pn_fidlock, LOCK_ALLOC_PAGED, 6, -1);
	lock_init(&fresh->pn_fidlock, TRUE);
	gp = &fresh->pn_gnode;
	gp->gn_type = mode_to_vtype(a->mode);
	gp->gn_ops = &virtio_9p_vnodeops;
	gp->gn_data = (caddr_t)fresh;
	gp->gn_reclk_event = EVENT_NULL;
	lock_alloc(&gp->gn_reclk_lock, LOCK_ALLOC_PAGED, 7, -1);
	simple_lock_init(&gp->gn_reclk_lock);
	if ((err = vn_get(pm->pm_vfs, gp, &fresh->pn_vp)) != 0) {
		fresh->pn_vp = 0;
		p9node_free(fresh);
		return err;
	}
	fresh->pn_vp->v_count = 1;

	simple_lock(&pm->pm_hashlock);
	pn = pn_find_locked(pm, a->qid.path);
	if (pn != 0) {
		/* Another lookup made it meanwhile: use that one. */
		pn->pn_count++;
		pn->pn_vp->v_count = pn->pn_count;
		simple_unlock(&pm->pm_hashlock);
		fresh->pn_fid = P9_NOFID;
		p9node_free(fresh);
		simple_lock(&pn->pn_lock);
		old = pn->pn_oldfid;
		pn->pn_oldfid = pn->pn_fid;
		pn->pn_fid = fid;
		simple_unlock(&pn->pn_lock);
		if (old != P9_NOFID)
			(void)p9_clunk(pm->pm_c, old);
		pn_set_attr(pn, a);
		*pnp = pn;
		return 0;
	}
	fresh->pn_hnext = pm->pm_hash[fresh->pn_path % VIRTIO_9P_HASHSZ];
	pm->pm_hash[fresh->pn_path % VIRTIO_9P_HASHSZ] = fresh;
	pm->pm_nodes++;
	simple_unlock(&pm->pm_hashlock);
	*pnp = fresh;
	return 0;
}

static void
pn_hold(struct p9node *pn)
{
	struct p9mount *pm = pn->pn_mnt;

	simple_lock(&pm->pm_hashlock);
	pn->pn_count++;
	pn->pn_vp->v_count = pn->pn_count;
	simple_unlock(&pm->pm_hashlock);
}

static void
pn_rele(struct p9node *pn)
{
	struct p9mount *pm = pn->pn_mnt;
	struct p9node **pp;

	simple_lock(&pm->pm_hashlock);
	if (--pn->pn_count > 0) {
		pn->pn_vp->v_count = pn->pn_count;
		simple_unlock(&pm->pm_hashlock);
		return;
	}
	pn->pn_vp->v_count = 0;
	for (pp = &pm->pm_hash[pn->pn_path % VIRTIO_9P_HASHSZ]; *pp != 0;
	    pp = &(*pp)->pn_hnext) {
		if (*pp == pn) {
			*pp = pn->pn_hnext;
			pm->pm_nodes--;
			break;
		}
	}
	simple_unlock(&pm->pm_hashlock);
	p9node_free(pn);
}

void
p9node_drop(struct p9node *pn)
{
	pn_rele(pn);
}

/* The fid to ask about the file: an open one outlives the name. */
static p9_u32
pn_stat_fid(struct p9node *pn)
{
	p9_u32 fid;

	simple_lock(&pn->pn_lock);
	fid = pn->pn_rfid != P9_NOFID ? pn->pn_rfid :
	    pn->pn_wfid != P9_NOFID ? pn->pn_wfid : pn->pn_fid;
	simple_unlock(&pn->pn_lock);
	return fid;
}

static p9_u32
pn_name_fid(struct p9node *pn)
{
	p9_u32 fid;

	simple_lock(&pn->pn_lock);
	fid = pn->pn_fid;
	simple_unlock(&pn->pn_lock);
	return fid;
}

/* Bring pn_attr up to date, at most once a tick unless forced. */
static int
pn_refresh(struct p9node *pn, int force)
{
	struct p9_attr a;
	int err;

	if (!force && pn->pn_attrtime == (long)lbolt)
		return 0;
	err = p9_getattr(PN_CLIENT(pn), pn_stat_fid(pn), &a);
	/* A fid is a name: another file may have taken it by now. */
	if (err == 0 && a.qid.path != pn->pn_path)
		err = ENOENT;
	/* Nothing better to report on a file the host has taken away. */
	if (err == ENOENT)
		return 0;
	if (err != 0)
		return err;
	pn_set_attr(pn, &a);
	return 0;
}

/* An open fid to read or write through, opened the first time it is needed. */
static int
pn_io_fid(struct p9node *pn, int writing, p9_u32 *fidp)
{
	struct p9_client *c = PN_CLIENT(pn);
	struct p9_qid q;
	p9_u32 fid;
	int err = 0;

	lock_write(&pn->pn_fidlock);
	if (writing && pn->pn_wfid != P9_NOFID) {
		*fidp = pn->pn_wfid;
	} else if (!writing && pn->pn_rfid != P9_NOFID) {
		*fidp = pn->pn_rfid;
	} else if (!writing && pn->pn_wfid != P9_NOFID && pn->pn_wfid_rw) {
		*fidp = pn->pn_wfid;
	} else {
		fid = p9dev_newfid();
		err = p9_walk(c, pn_name_fid(pn), fid, 0, 0);
		if (err == 0) {
			if (writing) {
				err = p9_lopen(c, fid, P9_O_RDWR, &q);
				if (err == 0) {
					pn->pn_wfid_rw = 1;
				} else if (err == EACCES) {
					err = p9_lopen(c, fid, P9_O_WRONLY, &q);
					pn->pn_wfid_rw = 0;
				}
			} else {
				err = p9_lopen(c, fid, P9_O_RDONLY, &q);
			}
			/* The name may have passed to another file. */
			if (err == 0 && q.path != pn->pn_path)
				err = ENOENT;
			if (err != 0) {
				(void)p9_clunk(c, fid);
			} else {
				simple_lock(&pn->pn_lock);
				if (writing)
					pn->pn_wfid = fid;
				else
					pn->pn_rfid = fid;
				simple_unlock(&pn->pn_lock);
				*fidp = fid;
			}
		} else {
			(void)p9_clunk(c, fid);
		}
	}
	lock_done(&pn->pn_fidlock);
	return err;
}

int
p9node_io_fid(struct p9node *pn, int writing, p9_u32 *fidp)
{
	return pn_io_fid(pn, writing, fidp);
}

offset_t
p9node_size(struct p9node *pn)
{
	offset_t size;

	simple_lock(&pn->pn_lock);
	size = (offset_t)pn->pn_attr.size;
	simple_unlock(&pn->pn_lock);
	return size;
}

/* mode is R_ACC, W_ACC and X_ACC bits. */
static int
pn_access(struct p9node *pn, int mode, struct ucred *cr)
{
	p9_u32 m = pn->pn_attr.mode;
	int want = mode & 7;

	if ((want & W_ACC) && IS_RDONLY(pn) && pn->pn_gnode.gn_type != VCHR &&
	    pn->pn_gnode.gn_type != VBLK && pn->pn_gnode.gn_type != VFIFO)
		return EROFS;
	if (cr->cr_uid == 0) {
		/* Root reads and writes anything, and runs what someone may run. */
		if ((want & X_ACC) && pn->pn_gnode.gn_type != VDIR && (m & 0111) == 0)
			return EACCES;
		return 0;
	}
	if (cr->cr_uid == pn->pn_attr.uid)
		want <<= 6;
	else if (groupmember_cr((gid_t)pn->pn_attr.gid, cr))
		want <<= 3;
	return (m & want) == (p9_u32)want ? 0 : EACCES;
}

static int
pn_owner(struct p9node *pn, struct ucred *cr)
{
	return cr->cr_uid == 0 || cr->cr_uid == pn->pn_attr.uid;
}

/*
 * With the owners mount option, the host should record who made an entry.  A
 * create carries the creator's group but 9P2000.L's has no room for the user,
 * so the user and group follow in a Tsetattr on a fid that names the entry.
 */
static void
pn_give(struct p9node *dpn, p9_u32 fid, struct ucred *cr)
{
	struct p9_setattr s;

	if (!PN_OWNERS(dpn))
		return;
	memset(&s, 0, sizeof(s));
	s.valid = P9_SETATTR_UID | P9_SETATTR_GID;
	s.uid = (p9_u32)cr->cr_uid;
	s.gid = (p9_u32)cr->cr_gid;
	(void)p9_setattr(PN_CLIENT(dpn), fid, &s);
}

static void
pn_give_name(struct p9node *dpn, char *name, struct ucred *cr)
{
	p9_u32 fid;

	if (!PN_OWNERS(dpn))
		return;
	fid = p9dev_newfid();
	if (p9_walk(PN_CLIENT(dpn), pn_name_fid(dpn), fid, name, 0) == 0)
		pn_give(dpn, fid, cr);
	(void)p9_clunk(PN_CLIENT(dpn), fid);
}

/* Walk dpn to name and make the node, with its vnode held. */
static int
pn_walk(struct p9node *dpn, const char *name, struct p9node **pnp)
{
	struct p9_client *c = PN_CLIENT(dpn);
	struct p9_attr a;
	struct p9_qid q;
	p9_u32 fid = p9dev_newfid();
	int err;

	if ((err = p9_walk(c, pn_name_fid(dpn), fid, name, &q)) != 0) {
		(void)p9_clunk(c, fid);
		return err;
	}
	if ((err = p9_getattr(c, fid, &a)) != 0) {
		(void)p9_clunk(c, fid);
		return err;
	}
	return p9node_get(dpn->pn_mnt, fid, &a, pnp);
}

static void
pn_dir_changed(struct p9node *dpn)
{
	dpn->pn_attrtime = -1;
}

static void
pn_to_vattr(struct p9node *pn, struct vattr *va)
{
	struct p9_attr a;

	simple_lock(&pn->pn_lock);
	a = pn->pn_attr;
	simple_unlock(&pn->pn_lock);
	memset(va, 0, sizeof(*va));
	va->va_type = mode_to_vtype(a.mode);
	va->va_mode = (mode_t)a.mode;
	va->va_uid = (uid_t)a.uid;
	va->va_gid = (gid_t)a.gid;
	va->va_dev = (dev_t)pn->pn_mnt->pm_vfs->vfs_number;
	va->va_serialno = pn_ino_of(a.qid.path);
	va->va_nlink = (short)(a.nlink > 32767 ? 32767 : a.nlink);
	va->va_size = (offset_t)a.size;
	va->va_blocksize = VIRTIO_9P_IOSIZE;
	va->va_blocks = (blkcnt_t)a.blocks;
	va->va_atime.tv_sec = (time_t)a.atime.sec;
	va->va_atime.tv_nsec = (long)a.atime.nsec;
	va->va_mtime.tv_sec = (time_t)a.mtime.sec;
	va->va_mtime.tv_nsec = (long)a.mtime.nsec;
	va->va_ctime.tv_sec = (time_t)a.ctime.sec;
	va->va_ctime.tv_nsec = (long)a.ctime.nsec;
}

/* -------- vnode operations -------- */

static int
v9_hold(struct vnode *vp)
{
	pn_hold(VTOPN(vp));
	return 0;
}

static int
v9_rele(struct vnode *vp)
{
	pn_rele(VTOPN(vp));
	return 0;
}

static int
v9_lookup(struct vnode *dvp, struct vnode **vpp, char *name, int32long64_t flags,
    struct vattr *vap, struct ucred *cr)
{
	struct p9node *dpn = VTOPN(dvp), *pn;
	int err;

	*vpp = 0;
	if (dvp->v_type != VDIR)
		return ENOTDIR;
	if ((err = pn_refresh(dpn, 0)) != 0)
		return err;
	if ((err = pn_access(dpn, X_ACC, cr)) != 0)
		return err;
	if (name[0] == 0 || (name[0] == '.' && name[1] == 0)) {
		pn_hold(dpn);
		pn = dpn;
	} else if ((err = pn_walk(dpn, name, &pn)) != 0) {
		return err;
	}
	*vpp = pn->pn_vp;
	if (vap != 0)
		pn_to_vattr(pn, vap);
	return 0;
}

static int
v9_open_check(struct p9node *pn, int32long64_t flags, struct ucred *cr)
{
	int mode = 0, err;

	switch (pn->pn_gnode.gn_type) {
	case VREG:
	case VDIR:
	case VLNK:
		break;
	default:
		/* FIFOs and device files on the host are not the guest's. */
		return ENXIO;
	}
	if ((err = pn_refresh(pn, 1)) != 0)
		return err;
	if (flags & FREAD)
		mode |= R_ACC;
	if (flags & (FWRITE | FTRUNC))
		mode |= W_ACC;
	if (flags & FEXEC)
		mode |= X_ACC;
	if (pn->pn_gnode.gn_type == VDIR && (mode & W_ACC))
		return EISDIR;
	return pn_access(pn, mode, cr);
}

static int
pn_truncate(struct p9node *pn, offset_t len)
{
	struct p9_setattr s;
	int err;

	memset(&s, 0, sizeof(s));
	s.valid = P9_SETATTR_SIZE | P9_SETATTR_MTIME | P9_SETATTR_ATIME;
	s.size = (p9_u64)len;
	v9_vm_writeback(pn);
	err = p9_setattr(PN_CLIENT(pn), pn_name_fid(pn), &s);
	if (err == 0)
		v9_vm_truncate(pn, len);
	(void)pn_refresh(pn, 1);
	return err;
}

static int
v9_open(struct vnode *vp, int32long64_t flags, ext_t ext, caddr_t *vinfop,
    struct ucred *cr)
{
	struct p9node *pn = VTOPN(vp);
	int err;

	if ((err = v9_open_check(pn, flags, cr)) != 0)
		return err;
	if ((flags & FTRUNC) && vp->v_type == VREG && pn->pn_attr.size != 0)
		return pn_truncate(pn, 0);
	return 0;
}

static int
v9_create(struct vnode *dvp, struct vnode **vpp, int32long64_t flags, caddr_t name,
    int32long64_t mode, caddr_t *vinfop, struct ucred *cr)
{
	struct p9node *dpn = VTOPN(dvp), *pn;
	struct p9_client *c = PN_CLIENT(dpn);
	struct p9_attr a;
	struct p9_qid q;
	p9_u32 ofid, nfid;
	int err;

	*vpp = 0;
	if ((err = pn_refresh(dpn, 0)) != 0)
		return err;
	/* An existing file: open it as it is, unless the caller must be first. */
	err = pn_walk(dpn, name, &pn);
	if (err == 0) {
		if (flags & FEXCL) {
			pn_rele(pn);
			return EEXIST;
		}
		if ((err = v9_open(pn->pn_vp, flags, 0, vinfop, cr)) != 0) {
			pn_rele(pn);
			return err;
		}
		*vpp = pn->pn_vp;
		return 0;
	}
	if (err != ENOENT)
		return err;
	if ((err = pn_access(dpn, W_ACC | X_ACC, cr)) != 0)
		return err;

	/* Tlcreate turns a fid of the directory into the new file, open. */
	ofid = p9dev_newfid();
	if ((err = p9_walk(c, pn_name_fid(dpn), ofid, 0, 0)) != 0) {
		(void)p9_clunk(c, ofid);
		return err;
	}
	err = p9_lcreate(c, ofid, name, P9_O_RDWR | ((flags & FEXCL) ? P9_O_EXCL : 0),
	    (p9_u32)((mode & 07777) & ~get_umask()), (p9_u32)cr->cr_gid, &q);
	if (err != 0) {
		(void)p9_clunk(c, ofid);
		return err;
	}
	pn_dir_changed(dpn);
	pn_give(dpn, ofid, cr);
	/* And a fid by name, for everything that is not I/O. */
	nfid = p9dev_newfid();
	if ((err = p9_walk(c, pn_name_fid(dpn), nfid, name, 0)) != 0 ||
	    (err = p9_getattr(c, nfid, &a)) != 0) {
		(void)p9_clunk(c, nfid);
		(void)p9_clunk(c, ofid);
		return err;
	}
	if ((err = p9node_get(dpn->pn_mnt, nfid, &a, &pn)) != 0) {
		(void)p9_clunk(c, ofid);
		return err;
	}
	lock_write(&pn->pn_fidlock);
	simple_lock(&pn->pn_lock);
	if (pn->pn_wfid == P9_NOFID && q.path == pn->pn_path) {
		pn->pn_wfid = ofid;
		pn->pn_wfid_rw = 1;
		ofid = P9_NOFID;
	}
	simple_unlock(&pn->pn_lock);
	lock_done(&pn->pn_fidlock);
	if (ofid != P9_NOFID)
		(void)p9_clunk(c, ofid);
	*vpp = pn->pn_vp;
	return 0;
}

static int
v9_close(struct vnode *vp, int32long64_t flags, caddr_t vinfo, struct ucred *cr)
{
	return 0;
}

static int
v9_access(struct vnode *vp, int32long64_t mode, int32long64_t who, struct ucred *cr)
{
	struct p9node *pn = VTOPN(vp);
	p9_u32 m;
	int want = (int)(mode & 7), err;

	if (mode & ~7)
		return EINVAL;
	if ((err = pn_refresh(pn, 0)) != 0)
		return err;
	m = pn->pn_attr.mode;
	switch (who) {
	case ACC_SELF:
		return pn_access(pn, want, cr);
	case ACC_OTHERS:
		return (m & want) == (p9_u32)want ? 0 : EACCES;
	case ACC_ANY:
		return ((m & want) || ((m >> 3) & want) || ((m >> 6) & want)) ?
		    0 : EACCES;
	case ACC_ALL:
		return ((m & want) == (p9_u32)want &&
		    ((m >> 3) & want) == (p9_u32)want &&
		    ((m >> 6) & want) == (p9_u32)want) ? 0 : EACCES;
	default:
		return EINVAL;
	}
}

static int
v9_getattr(struct vnode *vp, struct vattr *vap, struct ucred *cr)
{
	struct p9node *pn = VTOPN(vp);
	int err;

	if ((err = pn_refresh(pn, 0)) != 0)
		return err;
	pn_to_vattr(pn, vap);
	return 0;
}

static int
v9_setattr(struct vnode *vp, int32long64_t op, int32long64_t arg1,
    int32long64_t arg2, int32long64_t arg3, struct ucred *cr)
{
	struct p9node *pn = VTOPN(vp);
	struct p9_setattr s;
	struct timestruc_t *at, *mt;
	int err;

	if (IS_RDONLY(pn))
		return EROFS;
	if ((err = pn_refresh(pn, 1)) != 0)
		return err;
	memset(&s, 0, sizeof(s));
	switch (op) {
	case V_MODE:
		if (!pn_owner(pn, cr))
			return EPERM;
		s.valid = P9_SETATTR_MODE;
		s.mode = (p9_u32)(arg1 & 07777);
		break;
	case V_OWN:
		/* Without the owners option every file has the device's owner. */
		if (!PN_OWNERS(pn))
			return pn_owner(pn, cr) ? 0 : EPERM;
		if (!(arg1 & T_OWNER_AS_IS) && cr->cr_uid != 0 &&
		    (uid_t)arg2 != pn->pn_attr.uid)
			return EPERM;
		if (!(arg1 & T_GROUP_AS_IS) && !pn_owner(pn, cr))
			return EPERM;
		if (!(arg1 & T_GROUP_AS_IS) && cr->cr_uid != 0 &&
		    !groupmember_cr((gid_t)arg3, cr))
			return EPERM;
		if (!(arg1 & T_OWNER_AS_IS)) {
			s.valid |= P9_SETATTR_UID;
			s.uid = (p9_u32)arg2;
		}
		if (!(arg1 & T_GROUP_AS_IS)) {
			s.valid |= P9_SETATTR_GID;
			s.gid = (p9_u32)arg3;
		}
		if (s.valid == 0)
			return 0;
		break;
	case V_UTIME:
		if (arg1 & T_SETTIME) {
			/* The current time: the owner, or anyone who may write. */
			if (!pn_owner(pn, cr) && pn_access(pn, W_ACC, cr) != 0)
				return EACCES;
			s.valid = P9_SETATTR_ATIME | P9_SETATTR_MTIME;
			break;
		}
		if (!pn_owner(pn, cr))
			return EPERM;
		at = (struct timestruc_t *)arg2;
		mt = (struct timestruc_t *)arg3;
		if (at != 0) {
			s.valid |= P9_SETATTR_ATIME | P9_SETATTR_ATIME_SET;
			s.atime.sec = (p9_u64)at->tv_sec;
			s.atime.nsec = (p9_u64)at->tv_nsec;
		}
		if (mt != 0) {
			s.valid |= P9_SETATTR_MTIME | P9_SETATTR_MTIME_SET;
			s.mtime.sec = (p9_u64)mt->tv_sec;
			s.mtime.nsec = (p9_u64)mt->tv_nsec;
		}
		if (s.valid == 0)
			return 0;
		break;
	default:
		return EINVAL;
	}
	err = p9_setattr(PN_CLIENT(pn), pn_stat_fid(pn), &s);
	(void)pn_refresh(pn, 1);
	return err;
}

static int
v9_ftrunc(struct vnode *vp, int32long64_t flags, offset_t length, caddr_t vinfo,
    struct ucred *cr)
{
	struct p9node *pn = VTOPN(vp);

	if (vp->v_type != VREG)
		return EINVAL;
	if (IS_RDONLY(pn))
		return EROFS;
	return pn_truncate(pn, length);
}

static int
v9_rdwr(struct vnode *vp, enum uio_rw rw, int32long64_t flags, struct uio *uio,
    ext_t ext, caddr_t vinfo, struct vattr *vap, struct ucred *cr)
{
	struct p9node *pn = VTOPN(vp);
	struct p9_client *c = PN_CLIENT(pn);
	unsigned char *buf;
	p9_u32 fid, done, n, k;
	offset_t off, start;
	int err = 0, moved = 0;

	if (vp->v_type == VDIR)
		return EISDIR;
	if (vp->v_type != VREG)
		return EINVAL;
	if (uio->uio_offset < 0)
		return EINVAL;
	if (uio->uio_resid <= 0)
		return 0;
	if (rw == UIO_WRITE && IS_RDONLY(pn))
		return EROFS;
	if ((err = pn_io_fid(pn, rw == UIO_WRITE, &fid)) != 0)
		return err;
	/* A mapping's stores reach the host before this reads or overwrites them. */
	v9_vm_writeback(pn);
	buf = xmalloc(VIRTIO_9P_IOSIZE, 12, kernel_heap);
	if (buf == 0)
		return ENOMEM;

	if (rw == UIO_READ) {
		off = uio->uio_offset;
		while (uio->uio_resid > 0) {
			n = uio->uio_resid < VIRTIO_9P_IOSIZE ?
			    (p9_u32)uio->uio_resid : VIRTIO_9P_IOSIZE;
			if ((err = p9_read(c, fid, (p9_u64)off, n, buf, &done)) != 0)
				break;
			if (done == 0)
				break;
			if ((err = uiomove((caddr_t)buf, (long)done, UIO_READ, uio)) != 0)
				break;
			off += done;
			moved = 1;
		}
	} else {
		/* Appends and extending writes, one at a time. */
		lock_write(&pn->pn_fidlock);
		if (flags & FAPPEND) {
			if ((err = pn_refresh(pn, 1)) == 0)
				uio->uio_offset = (offset_t)pn->pn_attr.size;
		}
		off = start = uio->uio_offset;
		while (err == 0 && uio->uio_resid > 0) {
			n = uio->uio_resid < VIRTIO_9P_IOSIZE ?
			    (p9_u32)uio->uio_resid : VIRTIO_9P_IOSIZE;
			if ((err = uiomove((caddr_t)buf, (long)n, UIO_WRITE, uio)) != 0)
				break;
			for (k = 0; k < n; k += done) {
				err = p9_write(c, fid, (p9_u64)(off + k), n - k, buf + k,
				    &done);
				if (err == 0 && done == 0)
					err = EIO;
				if (err != 0)
					break;
			}
			off += k;
			moved = 1;
			if (err != 0) {
				/* What did not reach the host was not written. */
				uio->uio_resid += n - k;
				uio->uio_offset -= n - k;
			}
		}
		simple_lock(&pn->pn_lock);
		if ((p9_u64)off > pn->pn_attr.size)
			pn->pn_attr.size = (p9_u64)off;
		pn->pn_attrtime = -1;		/* mtime moved */
		simple_unlock(&pn->pn_lock);
		lock_done(&pn->pn_fidlock);
		/* A mapping reads what this wrote, not the pages from before. */
		v9_vm_invalidate(pn, start, off - start);
	}
	xmfree(buf, kernel_heap);
	if (vap != 0 && pn_refresh(pn, 0) == 0)
		pn_to_vattr(pn, vap);
	/* A short transfer reports what moved, as a disk's does. */
	return moved && err != EFAULT ? 0 : err;
}

static int
v9_rdwr_attr(struct vnode *vp, enum uio_rw rw, int32long64_t flags,
    struct uio *uio, ext_t ext, caddr_t vinfo, struct vattr *pre,
    struct vattr *post, struct ucred *cr)
{
	/* The attributes before, as rdwr_attr's caller asks; none if they fail. */
	if (pre != 0)
		(void)v9_getattr(vp, pre, cr);
	return v9_rdwr(vp, rw, flags, uio, ext, vinfo, post, cr);
}

static int
v9_fsync(struct vnode *vp, int32long64_t flags, int32long64_t vinfo,
    struct ucred *cr)
{
	struct p9node *pn = VTOPN(vp);
	p9_u32 fid;

	v9_vm_writeback(pn);
	simple_lock(&pn->pn_lock);
	fid = pn->pn_wfid;
	simple_unlock(&pn->pn_lock);
	if (fid == P9_NOFID)
		return 0;
	return p9_fsync(PN_CLIENT(pn), fid);
}

static int
v9_fsync_range(struct vnode *vp, int32long64_t flags, int32long64_t vinfo,
    offset_t off, offset_t len, struct ucred *cr)
{
	return v9_fsync(vp, flags, vinfo, cr);
}

static int
v9_dirop_check(struct p9node *dpn, struct ucred *cr)
{
	int err;

	if (IS_RDONLY(dpn))
		return EROFS;
	if ((err = pn_refresh(dpn, 0)) != 0)
		return err;
	return pn_access(dpn, W_ACC | X_ACC, cr);
}

static int
v9_remove(struct vnode *vp, struct vnode *dvp, char *name, struct ucred *cr)
{
	struct p9node *dpn = VTOPN(dvp);
	int err;

	if ((err = v9_dirop_check(dpn, cr)) != 0)
		return err;
	if (vp != 0 && vp->v_type == VDIR)
		return EPERM;
	err = p9_unlinkat(PN_CLIENT(dpn), pn_name_fid(dpn), name, 0);
	if (err == 0) {
		pn_dir_changed(dpn);
		if (vp != 0) {
			VTOPN(vp)->pn_flags |= P9N_REMOVED;
			VTOPN(vp)->pn_attrtime = -1;
		}
	}
	return err;
}

/*
 * AIX reports a directory that is not empty as EEXIST, as JFS2 does and as its
 * headers define ENOTEMPTY under _ALL_SOURCE, here as well.  p9.c gives AIX's
 * own number for it, 87, which no macro names in this build.
 */
#define P9_AIX_ENOTEMPTY	87

static int
aix_notempty(int err)
{
	return err == P9_AIX_ENOTEMPTY ? EEXIST : err;
}

static int
v9_rmdir(struct vnode *vp, struct vnode *dvp, char *name, struct ucred *cr)
{
	struct p9node *dpn = VTOPN(dvp);
	int err;

	if ((err = v9_dirop_check(dpn, cr)) != 0)
		return err;
	err = aix_notempty(p9_unlinkat(PN_CLIENT(dpn), pn_name_fid(dpn), name,
	    P9_AT_REMOVEDIR));
	if (err == 0) {
		pn_dir_changed(dpn);
		if (vp != 0)
			VTOPN(vp)->pn_flags |= P9N_REMOVED;
	}
	return err;
}

static int
v9_rename(struct vnode *vp, struct vnode *dvp, caddr_t name, struct vnode *tvp,
    struct vnode *tdvp, caddr_t tname, struct ucred *cr)
{
	struct p9node *dpn = VTOPN(dvp), *tdpn = VTOPN(tdvp);
	int err;

	if ((err = v9_dirop_check(dpn, cr)) != 0 ||
	    (err = v9_dirop_check(tdpn, cr)) != 0)
		return err;
	err = aix_notempty(p9_renameat(PN_CLIENT(dpn), pn_name_fid(dpn), name,
	    pn_name_fid(tdpn), tname));
	if (err == 0) {
		pn_dir_changed(dpn);
		pn_dir_changed(tdpn);
		if (tvp != 0 && tvp != vp)
			VTOPN(tvp)->pn_flags |= P9N_REMOVED;
		/* The moved file's walked fid may name the old path: walk again. */
		if (vp != 0) {
			struct p9node *pn;

			if (pn_walk(tdpn, tname, &pn) == 0)
				pn_rele(pn);
		}
	}
	return err;
}

static int
v9_link(struct vnode *vp, struct vnode *dvp, char *name, struct ucred *cr)
{
	struct p9node *pn = VTOPN(vp), *dpn = VTOPN(dvp);
	int err;

	if (vp->v_type == VDIR)
		return EPERM;
	if ((err = v9_dirop_check(dpn, cr)) != 0)
		return err;
	err = p9_link(PN_CLIENT(dpn), pn_name_fid(dpn), pn_name_fid(pn), name);
	if (err == 0) {
		pn_dir_changed(dpn);
		pn->pn_attrtime = -1;
	}
	return err;
}

static int
v9_mkdir(struct vnode *dvp, char *name, int32long64_t mode, struct ucred *cr)
{
	struct p9node *dpn = VTOPN(dvp);
	struct p9_qid q;
	int err;

	if ((err = v9_dirop_check(dpn, cr)) != 0)
		return err;
	err = p9_mkdir(PN_CLIENT(dpn), pn_name_fid(dpn), name,
	    (p9_u32)((mode & 07777) & ~get_umask()), (p9_u32)cr->cr_gid, &q);
	if (err == 0) {
		pn_dir_changed(dpn);
		pn_give_name(dpn, name, cr);
	}
	return err;
}

static int
v9_mknod(struct vnode *dvp, caddr_t name, int32long64_t mode, dev_t dev,
    struct ucred *cr)
{
	/* A regular file by mknod is a create; nothing else is supported. */
	if ((mode & P9_S_IFMT) == P9_S_IFREG || (mode & P9_S_IFMT) == 0) {
		struct vnode *vp;
		int err;

		err = v9_create(dvp, &vp, FWRITE | FEXCL, name, mode, 0, cr);
		if (err == 0)
			pn_rele(VTOPN(vp));
		return err;
	}
	if ((mode & P9_S_IFMT) == P9_S_IFDIR)
		return v9_mkdir(dvp, name, mode, cr);
	return EPERM;
}

static int
v9_symlink(struct vnode *dvp, char *name, char *target, struct ucred *cr)
{
	struct p9node *dpn = VTOPN(dvp);
	struct p9_qid q;
	int err;

	if ((err = v9_dirop_check(dpn, cr)) != 0)
		return err;
	err = p9_symlink(PN_CLIENT(dpn), pn_name_fid(dpn), name, target,
	    (p9_u32)cr->cr_gid, &q);
	if (err == 0) {
		pn_dir_changed(dpn);
		pn_give_name(dpn, name, cr);
	}
	return err;
}

static int
v9_readlink(struct vnode *vp, struct uio *uio, struct ucred *cr)
{
	struct p9node *pn = VTOPN(vp);
	char *buf;
	p9_u32 len;
	int err;

	if (vp->v_type != VLNK)
		return EINVAL;
	buf = xmalloc(4096, 3, kernel_heap);
	if (buf == 0)
		return ENOMEM;
	err = p9_readlink(PN_CLIENT(pn), pn_name_fid(pn), buf, 4096, &len);
	if (err == 0)
		err = uiomove((caddr_t)buf, (long)(len < (p9_u32)uio->uio_resid ? len :
		    (p9_u32)uio->uio_resid), UIO_READ, uio);
	xmfree(buf, kernel_heap);
	return err;
}

/* The space a struct dirent with an n-byte name takes, 8-byte aligned. */
#define DIRENT_SIZE(n)	\
	(((unsigned long)&((struct dirent *)0)->d_name + (n) + 1 + 7) & ~7UL)

static int
v9_readdir_eofp(struct vnode *vp, struct uio *uio, int *eofp, struct ucred *cr)
{
	struct p9node *pn = VTOPN(vp);
	struct p9_dirent e;
	unsigned char *raw, *out;
	struct dirent *d;
	p9_u32 fid, done, pos, used, size, want;
	p9_u64 next;
	int err;

	if (eofp != 0)
		*eofp = 0;
	if (vp->v_type != VDIR)
		return ENOTDIR;
	if ((err = pn_access(pn, R_ACC, cr)) != 0)
		return err;
	if (uio->uio_resid <= 0)
		return EINVAL;
	if ((err = pn_io_fid(pn, 0, &fid)) != 0)
		return err;
	want = uio->uio_resid < VIRTIO_9P_IOSIZE ? (p9_u32)uio->uio_resid :
	    VIRTIO_9P_IOSIZE;
	raw = xmalloc(VIRTIO_9P_IOSIZE, 3, kernel_heap);
	out = xmalloc(VIRTIO_9P_IOSIZE, 3, kernel_heap);
	if (raw == 0 || out == 0) {
		if (raw != 0)
			xmfree(raw, kernel_heap);
		if (out != 0)
			xmfree(out, kernel_heap);
		return ENOMEM;
	}
	/* 9P's entries are no smaller than ours, so want of theirs fills ours. */
	err = p9_readdir(PN_CLIENT(pn), fid, (p9_u64)uio->uio_offset, want, raw, &done);
	used = 0;
	next = (p9_u64)uio->uio_offset;
	if (err == 0) {
		pos = 0;
		while (p9_dirent_next(raw, done, &pos, &e)) {
			size = (p9_u32)DIRENT_SIZE(e.namelen);
			if (used + size > want)
				break;
			d = (struct dirent *)(out + used);
			memset(d, 0, size);
			d->d_offset = e.offset;
			d->d_ino = pn_ino_of(e.qid.path);
			d->d_reclen = (ushort_t)size;
			d->d_namlen = e.namelen;
			memcpy(d->d_name, e.name, e.namelen);
			used += size;
			next = e.offset;
		}
		if (used == 0 && done != 0)
			err = EINVAL;		/* not even one entry fits */
	}
	if (err == 0 && used != 0) {
		err = uiomove((caddr_t)out, (long)used, UIO_READ, uio);
		/* The offset is 9P's cookie for the entry after the last one moved. */
		if (err == 0)
			uio->uio_offset = (offset_t)next;
	}
	if (err == 0 && used == 0 && eofp != 0)
		*eofp = 1;
	xmfree(raw, kernel_heap);
	xmfree(out, kernel_heap);
	return err;
}

static int
v9_readdir(struct vnode *vp, struct uio *uio, struct ucred *cr)
{
	return v9_readdir_eofp(vp, uio, 0, cr);
}

static int
v9_seek(struct vnode *vp, offset_t *offp, struct ucred *cr)
{
	return *offp < 0 ? EINVAL : 0;
}

static int
v9_select(struct vnode *vp, int32long64_t correl, ushort reqevents,
    ushort *rtneventsp, void (*notify)(), caddr_t vinfo, struct ucred *cr)
{
	*rtneventsp = reqevents & (POLLIN | POLLOUT | POLLRDNORM);
	return 0;
}

static int
v9_ioctl(struct vnode *vp, int32long64_t cmd, caddr_t arg, size_t flags, ext_t ext,
    struct ucred *cr)
{
	return ENOTTY;
}

/* A mapping holds the vnode, as OpenAFS's does, until its unmap. */
static int
v9_map(struct vnode *vp, caddr_t addr, uint32long64_t len, uint32long64_t off,
    uint32long64_t flags, struct ucred *cr)
{
	struct p9node *pn = VTOPN(vp);
	int err;

	if (vp->v_type != VREG)
		return ENODEV;
	if ((err = pn_refresh(pn, 1)) != 0)
		return err;
	if ((err = v9_vm_map(pn, (flags & SHM_RDONLY) != 0)) != 0)
		return err;
	pn_hold(pn);
	return 0;
}

static int
v9_unmap(struct vnode *vp, int32long64_t flags, struct ucred *cr)
{
	struct p9node *pn = VTOPN(vp);

	v9_vm_unmap(pn, (flags & SHM_RDONLY) != 0);
	pn_rele(pn);
	return 0;
}

static int
v9_fclear(struct vnode *vp, int32long64_t flags, offset_t off, offset_t len,
    caddr_t vinfo, struct ucred *cr)
{
	return ENOSYS;
}

/*
 * Advisory locks are the guest's, kept on the gnode by AIX's own engine, as
 * fifo_lockctl does (common_reclock with no lock callbacks): they bind the
 * guest's programs, not the host's.  The size is for a lock at SEEK_END.
 */
static int
v9_lockctl(struct vnode *vp, offset_t off, struct eflock *lckdat, int32long64_t cmd,
    int (*retry_fcn)(), ulong *retry_id, struct ucred *cr)
{
	struct p9node *pn = VTOPN(vp);
	offset_t size;
	int err;

	if ((err = pn_refresh(pn, 0)) != 0)
		return err;
	simple_lock(&pn->pn_lock);
	size = (offset_t)pn->pn_attr.size;
	simple_unlock(&pn->pn_lock);
	return common_reclock(&pn->pn_gnode, size, off, lckdat, (int)cmd, retry_fcn,
	    retry_id, 0, 0);
}

static int
v9_enosys(void)
{
	return ENOSYS;
}

static int
v9_einval(void)
{
	return EINVAL;
}

#define ENOSYS_OP	(void *)v9_enosys

struct vnodeops virtio_9p_vnodeops = {
	v9_link,
	v9_mkdir,
	v9_mknod,
	v9_remove,
	v9_rename,
	v9_rmdir,
	v9_lookup,
	ENOSYS_OP,		/* vn_fid: not exported over NFS */
	v9_open,
	v9_create,
	v9_hold,
	v9_rele,
	v9_close,
	v9_map,
	v9_unmap,
	v9_access,
	v9_getattr,
	v9_setattr,
	v9_fclear,
	v9_fsync,
	v9_ftrunc,
	v9_rdwr,
	v9_lockctl,
	v9_ioctl,
	v9_readlink,
	v9_select,
	v9_symlink,
	v9_readdir,
	(void *)v9_vm_strategy,	/* vn_strategy: how the VMM finds the pager */
	ENOSYS_OP,		/* vn_revoke */
	ENOSYS_OP,		/* vn_getacl */
	ENOSYS_OP,		/* vn_setacl */
	ENOSYS_OP,		/* vn_getpcl */
	ENOSYS_OP,		/* vn_setpcl */
	v9_seek,
	v9_fsync_range,
	ENOSYS_OP,		/* vn_create_attr */
	ENOSYS_OP,		/* vn_finfo */
	ENOSYS_OP,		/* vn_map_lloff */
	v9_readdir_eofp,
	v9_rdwr_attr,
	ENOSYS_OP,		/* vn_memcntl */
	ENOSYS_OP,		/* vn_getea */
	ENOSYS_OP,		/* vn_setea */
	ENOSYS_OP,		/* vn_listea */
	ENOSYS_OP,		/* vn_removeea */
	ENOSYS_OP,		/* vn_statea */
	ENOSYS_OP,		/* vn_getxacl */
	ENOSYS_OP,		/* vn_setxacl */
	ENOSYS_OP,		/* vn_erdwr_attr */
	ENOSYS_OP,		/* vn_spareF */
	0, 0, 0, 0, 0,		/* no external pager */
};
