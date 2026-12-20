/*
 * What the parts of the 9P filesystem for AIX share.
 *
 * virtio_9p_dev.c owns the virtio devices and carries 9P messages over them;
 * p9.c is the protocol; virtio_9p_vfs.c (the gfs, mount, the kernel
 * extension's entry) and virtio_9p_vnops.c (vnode operations) are the
 * filesystem.
 */
#ifndef _VIRTIO_9P_IMPL_H_
#define _VIRTIO_9P_IMPL_H_

#include <sys/types.h>
#include <sys/lock_def.h>
#include <sys/vnode.h>
#include <sys/vfs.h>
#include <sys/buf.h>

#include "p9.h"
#include "virtio_9p.h"

/* Most data in one message, and the message's size. */
#define VIRTIO_9P_IOSIZE	65536
#define VIRTIO_9P_MSIZE		(VIRTIO_9P_IOSIZE + P9_IOHDR)

/* -------- the devices, virtio_9p_dev.c -------- */

struct p9dev;

/* The device whose mount tag is tag, held for a mount; 0 if none. */
struct p9dev	*p9dev_find(const char *tag);
void		p9dev_rele(struct p9dev *pd);
struct p9_client *p9dev_client(struct p9dev *pd);
p9_u32		p9dev_newfid(void);
int		p9dev_attach(const struct virtio_dds *dds);
/* Detach the device the dds names; EBUSY while it is mounted. */
int		p9dev_detach(const struct virtio_dds *dds);
int		p9dev_count(void);

/* -------- the filesystem -------- */

#define VIRTIO_9P_HASHSZ	257

struct p9node;

struct p9mount {
	struct vfs	*pm_vfs;
	struct p9dev	*pm_dev;
	struct p9_client *pm_c;
	Simple_lock	pm_hashlock;	/* the hash, and every node's pn_count */
	struct p9node	*pm_hash[VIRTIO_9P_HASHSZ];
	struct p9node	*pm_root;
	int		pm_nodes;	/* in the hash: unmount waits for 1 */
	int		pm_owners;	/* "owners" mount option: ids go to the host */
	int		pm_rdonly;
	int		pm_unmounted;	/* freed with the root node, which AIX releases last */
	char		pm_tag[64];
};

/* pn_flags */
#define P9N_REMOVED	0x1	/* removed through this mount */

/*
 * A file.  There is one per qid, with the gnode and its one vnode in it, so
 * that two paths to a file are one file.
 *
 * pn_fid is a walked fid, for anything by name, and a fid is a name: the host
 * may rename the file or remove that name, so every lookup that finds the file
 * replaces it with the fid that just worked.  The one before stays in pn_oldfid
 * until the next replacement, for a round trip that had read it already.
 * pn_rfid and pn_wfid are open fids for I/O, opened when first needed and kept
 * until the vnode's last release.  pn_lock (simple) covers pn_attr and the fid
 * numbers; pn_fidlock (complex, held across a round trip) serializes opening
 * the I/O fids and writes that extend the file.
 */
struct p9node {
	struct gnode	pn_gnode;
	struct vnode	*pn_vp;
	struct p9mount	*pn_mnt;
	struct p9node	*pn_hnext;
	long		pn_count;	/* under pm_hashlock */
	p9_u64		pn_path;
	p9_u32		pn_fid;
	p9_u32		pn_oldfid;	/* P9_NOFID if none */
	p9_u32		pn_rfid;	/* P9_NOFID until opened */
	p9_u32		pn_wfid;
	int		pn_wfid_rw;	/* pn_wfid can also read */
	Simple_lock	pn_lock;
	Complex_lock	pn_fidlock;
	struct p9_attr	pn_attr;
	long		pn_attrtime;	/* lbolt when pn_attr was read */
	int		pn_flags;
	vmid_t		pn_seg;		/* the VM segment once mapped; 0 before */
};

#define VTOPN(vp)	((struct p9node *)(vp)->v_gnode->gn_data)
#define PN_CLIENT(pn)	((pn)->pn_mnt->pm_c)
#define VFSTOPM(vfsp)	((struct p9mount *)(vfsp)->vfs_data)

extern struct vnodeops	virtio_9p_vnodeops;

/*
 * The node for what fid names, with a hold on its vnode.  Takes over fid: the
 * node keeps it, or clunks one it no longer needs.
 */
int	p9node_get(struct p9mount *pm, p9_u32 fid, const struct p9_attr *a,
	    struct p9node **pnp);
/* Release a hold on a node: the mount's own on the root, at unmount. */
void	p9node_drop(struct p9node *pn);
/* Free what the mount has, once its root node has gone. */
void	p9mount_free(struct p9mount *pm);
/* An open fid for I/O, opened when first needed; and the size the host gave. */
int	p9node_io_fid(struct p9node *pn, int writing, p9_u32 *fidp);
offset_t p9node_size(struct p9node *pn);

/* -------- mmap, virtio_9p_vm.c -------- */

int	v9_vm_init(void);		/* the pager and its kernel process */
void	v9_vm_fini(void);
int	v9_vm_strategy(struct buf *bp);	/* the VMM's, and vn_strategy */
int	v9_vm_map(struct p9node *pn, int rdonly);
void	v9_vm_unmap(struct p9node *pn, int rdonly);
void	v9_vm_writeback(struct p9node *pn);
void	v9_vm_invalidate(struct p9node *pn, offset_t off, offset_t len);
void	v9_vm_truncate(struct p9node *pn, offset_t size);
void	v9_vm_release(struct p9node *pn);

#endif /* _VIRTIO_9P_IMPL_H_ */
