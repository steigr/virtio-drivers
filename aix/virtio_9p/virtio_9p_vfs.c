/*
 * The 9P filesystem's gfs: mount, unmount, statfs, and the kernel
 * extension's entry point.
 *
 * The Configure method (cfgvio9p.c) loads this extension and calls the entry
 * with CFG_INIT for each virtio-9p adapter, with its dds; the first registers
 * the gfs.  CFG_TERM detaches an adapter, and the last deregisters the gfs.
 *
 * mount(1) with type 9p (/etc/vfs) passes the mount tag as the object and the
 * -o options as the arguments:
 *
 *   mount -v 9p share /mnt                   the first word is the device's tag
 *   mount -v 9p -o aname=sub/dir,ro share /mnt
 *   mount -v 9p -o owners share /mnt         the guest's user and group go to the host
 */
#include <sys/types.h>
#include <sys/device.h>
#include <sys/errno.h>
#include <sys/gfs.h>
#include <sys/lock_alloc.h>
#include <sys/lock_def.h>
#include <sys/malloc.h>
#include <sys/pin.h>
#include <sys/statfs.h>
#include <sys/uio.h>
#include <sys/vfs.h>
#include <sys/vmount.h>
#include <sys/vnode.h>

#include "kutil.h"
#include "virtio_9p_impl.h"

/* -------- mount options -------- */

/* Whether the comma-separated opts has name, alone or as name=... */
static int
opt_has(const char *opts, const char *name)
{
	size_t n = strlen(name);
	const char *p = opts;

	while (p != 0 && *p != 0) {
		if (strncmp(p, name, n) == 0 && (p[n] == 0 || p[n] == ',' ||
		    p[n] == '='))
			return 1;
		while (*p != 0 && *p != ',')
			p++;
		if (*p == ',')
			p++;
	}
	return 0;
}

/* The value of name=value in opts, into val; 0 if absent. */
static int
opt_get(const char *opts, const char *name, char *val, size_t cap)
{
	size_t n = strlen(name), i;
	const char *p = opts;

	while (p != 0 && *p != 0) {
		if (strncmp(p, name, n) == 0 && p[n] == '=') {
			p += n + 1;
			for (i = 0; i + 1 < cap && p[i] != 0 && p[i] != ','; i++)
				val[i] = p[i];
			val[i] = 0;
			return 1;
		}
		while (*p != 0 && *p != ',')
			p++;
		if (*p == ',')
			p++;
	}
	return 0;
}

/* A string of the vmount, bounded by its size. */
static void
vmt_string(struct vmount *vmt, int idx, char *buf, size_t cap)
{
	int len = vmt2datasize(vmt, idx);

	buf[0] = 0;
	if (len <= 0)
		return;
	if ((size_t)len >= cap)
		len = (int)cap - 1;
	memcpy(buf, vmt2dataptr(vmt, idx), (size_t)len);
	buf[len] = 0;
}

/*
 * Walk fid, the share's root, down aname a component at a time.  The attach
 * carries aname too, but QEMU's server ignores it.  On success *fidp is the
 * directory's fid and the root's has been clunked.
 */
static int
v9_walk_aname(struct p9_client *c, p9_u32 *fidp, const char *aname)
{
	char name[256];
	const char *p = aname;
	p9_u32 fid = *fidp, next;
	size_t n;
	int err;

	while (*p != 0) {
		while (*p == '/')
			p++;
		for (n = 0; p[n] != 0 && p[n] != '/'; n++)
			;
		if (n == 0)
			break;
		if (n >= sizeof(name))
			return ENAMETOOLONG;
		memcpy(name, p, n);
		name[n] = 0;
		p += n;
		next = p9dev_newfid();
		if ((err = p9_walk(c, fid, next, name, 0)) != 0) {
			(void)p9_clunk(c, next);
			return err;
		}
		(void)p9_clunk(c, fid);
		fid = next;
		*fidp = fid;
	}
	return 0;
}

/* -------- vfs operations -------- */

static int
v9_mount(struct vfs *vfsp, struct ucred *cr)
{
	struct vmount *vmt = vfsp->vfs_mdata;
	struct p9mount *pm;
	struct p9dev *pd;
	struct p9_client *c;
	struct p9_attr a;
	struct p9_qid q;
	struct p9node *root;
	char opts[256], aname[256];
	p9_u32 fid;
	int err;

	pm = xmalloc(sizeof(*pm), 3, kernel_heap);
	if (pm == 0)
		return ENOMEM;
	memset(pm, 0, sizeof(*pm));
	vmt_string(vmt, VMT_OBJECT, pm->pm_tag, sizeof(pm->pm_tag));
	vmt_string(vmt, VMT_ARGS, opts, sizeof(opts));
	if ((pd = p9dev_find(pm->pm_tag)) == 0) {
		kmsg("9p: no device has the mount tag \"%s\"\n", pm->pm_tag);
		xmfree(pm, kernel_heap);
		return ENODEV;
	}
	c = p9dev_client(pd);
	pm->pm_vfs = vfsp;
	pm->pm_dev = pd;
	pm->pm_c = c;
	pm->pm_owners = opt_has(opts, "owners");
	pm->pm_rdonly = (vfsp->vfs_flag & VFS_READONLY) || opt_has(opts, "ro");
	if (pm->pm_rdonly)
		vfsp->vfs_flag |= VFS_READONLY;
	lock_alloc(&pm->pm_hashlock, LOCK_ALLOC_PAGED, 8, -1);
	simple_lock_init(&pm->pm_hashlock);
	if (!opt_get(opts, "aname", aname, sizeof(aname)))
		aname[0] = 0;
	/*
	 * Before the first vnode: vn_get holds the vfs (vfs_count) for every
	 * vnode of a mount without VFS_DEVMOUNT, and vn_free lets go, so AIX's
	 * unmount would find it busy with the root alone and its own last
	 * vfs_unhold would underflow.  OpenAFS does the same.  Whether the mount
	 * is busy is this filesystem's to say (v9_unmount).
	 */
	vfsp->vfs_flag |= VFS_DEVMOUNT;
	/* A host's device numbers mean nothing here: no device opens through a mount. */
	vfsp->vfs_flag |= VFS_NODEV;

	fid = p9dev_newfid();
	if ((err = p9_attach(c, fid, aname, &q)) != 0 ||
	    (err = v9_walk_aname(c, &fid, aname)) != 0 ||
	    (err = p9_getattr(c, fid, &a)) != 0) {
		(void)p9_clunk(c, fid);
		goto fail;
	}
	if ((a.mode & 0170000) != 0040000) {
		(void)p9_clunk(c, fid);
		err = ENOTDIR;
		goto fail;
	}
	if ((err = p9node_get(pm, fid, &a, &root)) != 0)
		goto fail;
	root->pn_vp->v_flag |= V_ROOT;
	pm->pm_root = root;
	vfsp->vfs_data = (caddr_t)pm;
	vfsp->vfs_bsize = VIRTIO_9P_IOSIZE;
	/* The mount's own hold on the root is vfs_mntd's. */
	vfsp->vfs_mntd = root->pn_vp;
	if (vfsp->vfs_mntdover != 0)
		vfsp->vfs_mntdover->v_mvfsp = vfsp;
	vmt->vmt_flags |= MNT_REMOTE;
	return 0;

fail:
	lock_free(&pm->pm_hashlock);
	p9dev_rele(pd);
	xmfree(pm, kernel_heap);
	return err;
}

/*
 * AIX's unmount holds the root vnode across this call and releases it after:
 * so the root may be held twice here, the mount's hold and that one, and the
 * mount's state goes when the root node does (p9mount_free).  vfs_mntd and the
 * covered vnode are the logical file system's to undo.
 */
static int
v9_unmount(struct vfs *vfsp, int flags, struct ucred *cr)
{
	struct p9mount *pm = VFSTOPM(vfsp);
	struct p9node *root = pm->pm_root;
	int busy;

	simple_lock(&pm->pm_hashlock);
	busy = pm->pm_nodes > 1 || root->pn_count > 2;
	if (busy) {
		struct p9node *pn;
		int i, shown = 0;

		/* Say what is held, for whoever wonders why. */
		for (i = 0; i < VIRTIO_9P_HASHSZ && shown < 8; i++) {
			for (pn = pm->pm_hash[i]; pn != 0 && shown < 8; pn = pn->pn_hnext) {
				if (pn == root && pn->pn_count <= 2)
					continue;
				kmsg("9p: %s busy: qid %llx type %d held %ld%s\n",
				    pm->pm_tag, (unsigned long long)pn->pn_path,
				    (int)pn->pn_gnode.gn_type, pn->pn_count,
				    (pn->pn_flags & P9N_REMOVED) ? " (removed)" : "");
				shown++;
			}
		}
	}
	simple_unlock(&pm->pm_hashlock);
	if (busy)
		return EBUSY;
	pm->pm_unmounted = 1;
	vfsp->vfs_data = 0;
	/* The mount's hold; the last one frees the node and then pm. */
	p9node_drop(root);
	return 0;
}

void
p9mount_free(struct p9mount *pm)
{
	lock_free(&pm->pm_hashlock);
	p9dev_rele(pm->pm_dev);
	xmfree(pm, kernel_heap);
}

static int
v9_root(struct vfs *vfsp, struct vnode **vpp, struct ucred *cr)
{
	struct p9mount *pm = VFSTOPM(vfsp);

	VNOP_HOLD(pm->pm_root->pn_vp);
	*vpp = pm->pm_root->pn_vp;
	return 0;
}

static int
v9_statfs(struct vfs *vfsp, struct statfs *sf, struct ucred *cr)
{
	struct p9mount *pm = VFSTOPM(vfsp);
	struct p9_statfs s;
	int err;

	if ((err = p9_statfs(pm->pm_c, pm->pm_root->pn_fid, &s)) != 0)
		return err;
	memset(sf, 0, sizeof(*sf));
	sf->f_bsize = s.bsize;
	sf->f_fsize = s.bsize;
	sf->f_blocks = s.blocks;
	sf->f_bfree = s.bfree;
	sf->f_bavail = s.bavail;
	sf->f_files = s.files;
	sf->f_ffree = s.ffree;
	sf->f_fsid = vfsp->vfs_fsid;
	sf->f_vfstype = VIRTIO_9P_GFS;
	sf->f_vfsnumber = (int)vfsp->vfs_number;
	sf->f_vfsoff = sf->f_vfslen = sf->f_vfsvers = -1;
	kstrlcpy(sf->f_fpack, pm->pm_tag, sizeof(sf->f_fpack));
	sf->f_name_max = s.namelen != 0 ? (int)s.namelen : 255;
	return 0;
}

static int
v9_statfsvp(struct vfs *vfsp, struct vnode *vp, struct statfs *sf,
    struct ucred *cr)
{
	return v9_statfs(vfsp, sf, cr);
}

static int
v9_sync(struct gfs *gfsp)
{
	/* Nothing is cached: writes are on the host when they return. */
	return 0;
}

static int
v9_syncvfs(struct gfs *gfsp, struct vfs *vfsp, int cmd, struct ucred *cr)
{
	return 0;
}

static int
v9_vget(struct vfs *vfsp, struct vnode **vpp, struct fileid *fidp,
    struct ucred *cr)
{
	*vpp = 0;
	return EINVAL;
}

static int
v9_cntl(struct vfs *vfsp, int cmd, caddr_t arg, size_t len, struct ucred *cr)
{
	return EINVAL;
}

static int
v9_quotactl(struct vfs *vfsp, int cmd, uid_t uid, caddr_t arg, struct ucred *cr)
{
	return EOPNOTSUPP;
}

static int
v9_aclxcntl(struct vfs *vfsp, struct vnode *vp, int cmd, struct uio *uio,
    size_t *len, struct ucred *cr)
{
	return ENOSYS;
}

static int
v9_vfs_enosys(void)
{
	return ENOSYS;
}

static struct vfsops virtio_9p_vfsops = {
	v9_mount,
	v9_unmount,
	v9_root,
	v9_statfs,
	v9_sync,
	v9_vget,
	v9_cntl,
	v9_quotactl,
	v9_syncvfs,
	v9_aclxcntl,
	v9_statfsvp,
	v9_vfs_enosys,
	v9_vfs_enosys,
	v9_vfs_enosys,
	v9_vfs_enosys,
	v9_vfs_enosys,
};

static struct gfs virtio_9p_gfs = {
	&virtio_9p_vfsops,
	&virtio_9p_vnodeops,
	VIRTIO_9P_GFS,
	VIRTIO_9P_NAME,
	0,				/* gfs_init */
	GFS_VERSION4 | GFS_VERSION42 | GFS_REMOTE | GFS_NOEXPORT |
	    GFS_VOLATILEFID,
	0,
	0,
	0,
};

/* -------- the kernel extension -------- */

static int	v9_gfs_added;

int virtio_9p_config(int cmd, struct uio *uio);

static int
v9_cfg_init(struct uio *uio)
{
	struct virtio_9p_cfg cfg;
	int err;

	if (uio == 0 || uio->uio_resid < (long)sizeof(cfg))
		return EINVAL;
	if ((err = uiomove((caddr_t)&cfg, (long)sizeof(cfg), UIO_WRITE, uio)) != 0)
		return err;
	if (cfg.c_dds.vd_version != VIRTIO_DDS_VERSION)
		return EINVAL;
	if (!v9_gfs_added) {
		if ((err = pincode((int (*)())virtio_9p_config)) != 0)
			return err;
		if ((err = v9_vm_init()) != 0) {
			kmsg("9p: no pager for mmap: error %d\n", err);
			(void)unpincode((int (*)())virtio_9p_config);
			return err;
		}
		if ((err = gfsadd(VIRTIO_9P_GFS, &virtio_9p_gfs)) != 0 &&
		    err != EBUSY) {
			v9_vm_fini();
			(void)unpincode((int (*)())virtio_9p_config);
			return err;
		}
		v9_gfs_added = 1;
	}
	err = p9dev_attach(&cfg.c_dds);
	if (err != 0 && p9dev_count() == 0) {
		(void)gfsdel(VIRTIO_9P_GFS);
		v9_vm_fini();
		(void)unpincode((int (*)())virtio_9p_config);
		v9_gfs_added = 0;
	}
	return err;
}

static int
v9_cfg_term(struct uio *uio)
{
	struct virtio_9p_cfg cfg;
	int err;

	if (uio == 0 || uio->uio_resid < (long)sizeof(cfg))
		return EINVAL;
	if ((err = uiomove((caddr_t)&cfg, (long)sizeof(cfg), UIO_WRITE, uio)) != 0)
		return err;
	if ((err = p9dev_detach(&cfg.c_dds)) != 0)
		return err;
	if (p9dev_count() == 0 && v9_gfs_added) {
		/* With no device there can be no mount. */
		(void)gfsdel(VIRTIO_9P_GFS);
		v9_vm_fini();
		(void)unpincode((int (*)())virtio_9p_config);
		v9_gfs_added = 0;
	}
	return 0;
}

/* The module's entry point: sysconfig(SYS_CFGKMOD) from the Configure method. */
int
virtio_9p_config(int cmd, struct uio *uio)
{
	switch (cmd) {
	case CFG_INIT:
		return v9_cfg_init(uio);
	case CFG_TERM:
		return v9_cfg_term(uio);
	default:
		return EINVAL;
	}
}
