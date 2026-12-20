# virtio_9p for AIX

`virtio9p`, a kernel extension for virtio-9p on AIX 7.3 under QEMU's `pseries` machine: a
filesystem, type `9p`, that mounts a host directory over 9P2000.L, with no network or NFS
involved. `mount_9p` mounts it.

**Maturity:** **Beta.** Runs end to end on AIX 7.3 TL4 (7300-04-00-2546) under QEMU 11.1 with the
AIX patch, POWER9, TCG. Not run on other levels, under KVM or on PowerVM.

## How it fits into AIX

The PCI function is an adapter, `v9pN` (`devices.pci.f41a0900`, defined by
[virtio_9p.add](virtio_9p.add)). Its Configure method `cfgvio9p` loads the extension from
`/usr/lib/drivers/pci/virtio9p` and hands it the adapter; the first adapter registers the gfs, as
number 24 (in the range AIX leaves to other filesystems), and the method adds `9p` to `/etc/vfs`.
`rmdev -l v9pN` detaches the device, which it refuses while a mount uses it. Several devices may
be configured, one per share; a mount picks its device by the share's tag.

## Build

Inside AIX, with gcc from the AIX Toolbox, `bos.adt.include`, and AIX's own `make`:

```sh
make              # /tmp/virtio_9p.obj: virtio9p, cfgvio9p, ucfgvio9p, mount_9p, p9test
make install      # the extension, the methods, mount_9p and the ODM definitions
cfgmgr -l pci0    # v9p0 Available
```

## Use

```sh
mount_9p share /mnt/host                        # the device's mount tag, and a directory
mount_9p -o aname=some/dir,ro share /mnt/host   # a directory of the share, read-only
mount_9p -o owners share /mnt/host              # the guest's user and group go to the host
umount /mnt/host
```

AIX's `mount -v 9p` wants a helper program, whose interface is IBM's own, so `mount_9p` calls
`vmount` itself.

- `read` and `write` are not cached: every one is a round trip to the host, so the host's changes
  are seen at once. `mmap` works through a VM segment paged from and to the host by a kernel
  process (`v9pvm`); `read` and `write` keep in step with a file's mapping, and `msync`, `fsync`
  or the last close of the file put its stores on the host. Programs run from a mount.
- `fcntl` locks work, among the guest's programs: they are AIX's own, not the host's.
- Not supported: ACLs and extended attributes; making FIFOs or device files. A FIFO on the host is one local to the guest, as over
  NFS: AIX opens it itself, and a reader waits for a writer in the guest. Every mount is `nodev`:
  device files on the host show, and do not open.
- Without `owners` every file shows the owner the host gives it, and `chown` has no effect. With
  it, and QEMU's `security_model=passthrough` or `mapped`, creates and `chown` reach the host.
- Permission checks are the guest's, from the host's mode bits: the host acts as one user whoever
  asks. Root passes them, but for running a file with no execute bit.
- A directory that is not empty is EEXIST to `rmdir`, as on JFS2.

## Host side (QEMU)

```
-fsdev local,id=fs0,path=/path/on/the/host,security_model=none
-device virtio-9p-pci,fsdev=fs0,mount_tag=share
```

## Testing

`tests/p9test.c` is the IRIX port's filesystem test; `tests/run_tests.py`
drives a guest booted by [../tests/boot-aix.sh](../tests/boot-aix.sh) ([../CLAUDE.md](../CLAUDE.md)).
