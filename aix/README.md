# virtio drivers for AIX

Kernel extensions that let AIX 7.3 use virtio devices under QEMU's `pseries` machine (with the
AIX patch, `aix-compat=on`). AIX has none of its own: under QEMU it reaches its disks, network and
consoles through the PowerVM virtual devices QEMU emulates.

| Folder | What |
| --- | --- |
| [`virtio`](virtio) | The transport every driver links in: split rings, virtio-pci over `pci_cfgrw` and `io_map`, real addresses for DMA, string functions, and the Configure methods' common part. Not an extension by itself. |
| [`virtio_serial`](virtio_serial) | virtio-serial: named, 8-bit-clean byte channels to the host, `/dev/virtio-ports/<name>`. |
| [`virtio_9p`](virtio_9p) | virtio-9p: a filesystem that mounts a host directory, as type `9p`. |
| [`tests`](tests) | `boot-aix.sh`, which boots an AIX 7.3 under QEMU with both devices, and `ga.py`, a guest agent client, for the end-to-end tests. |

## How they fit into AIX

Each device is an AIX adapter with a predefined device in the ODM (`devices.pci.f41a0300` and
`devices.pci.f41a0900`: AIX names a PCI function by its subsystem IDs, byte swapped), so `cfgmgr`
defines it at boot and its Configure method loads the extension and attaches it; `rmdev`
undoes that. Only the virtio 1.0 interface is used, of QEMU's default, transitional, functions.
Modern-only ones (`-non-transitional`) are not configured: QEMU gives every one of them the same
subsystem ID (AIX calls each `devices.pci.f41a0011`), so no ODM definition can tell a
virtio-serial from a virtio-9p one.

**Maturity:** **Beta.** Both run end to end on AIX 7.3 TL4 (7300-04-00-2546) under QEMU 11.1 with
the AIX patch, POWER9 under TCG, with interrupts and polled. Nothing else has run them.

## Building

Inside AIX, with gcc from the AIX Toolbox (`/opt/freeware/bin/gcc`), `bos.adt.include`, and AIX's
own `make`, from the driver's folder: `make`, `make install`, `cfgmgr -l pci0`. Objects go to
`/tmp/<driver>.obj`. The kernel extensions are 64-bit, link against the running kernel's exports
(read from `/unix`), and need neither `bos.adt.syscalls` nor `libcsys.a`.

## Packages

Each driver is an installp fileset named as IBM names an adapter's, so that `cfgmgr` asks for it
by that name when it finds the function: `devices.pci.f41a0300.rte` (virtio_serial) and
`devices.pci.f41a0900.rte` (virtio_9p, with `mount_9p`). [`ci/build-package.sh`](ci/build-package.sh)
builds one in AIX (as root, with `bos.adt.insttools` for `mkinstallp`), and
[`ci/test-package.sh`](ci/test-package.sh) installs, configures and removes it. The workflows
`aix-virtio_serial.yml` and `aix-virtio_9p.yml` publish them as `aix_virtio_serial` and
`aix_virtio_9p`, versioned `1.<yy>.<mmdd>.<n>`.

```sh
installp -acgXYd virtio_9p-1.26.1220.1.bff devices.pci.f41a0900.rte
cfgmgr -l pci0                    # v9p0 Available; cfgmgr does it at every boot
installp -u devices.pci.f41a0900.rte   # removes the adapters first; refused while one is busy
```

The predefined device goes in as IBM's filesets do it, as an `.odmadd` in the fileset's usr part,
taken out by its `.odmdel` and `.unodmadd`; a fileset installed over a `make install` replaces its
definitions rather than adding a second set. A new level over a configured adapter leaves the old
driver loaded until `rmdev -l` and `mkdev -l`, or a reboot.

## Tests

End to end against a guest booted by [`tests/boot-aix.sh`](tests/boot-aix.sh):
[CLAUDE.md](CLAUDE.md). The 9P client and the split rings are shared in substance with the IRIX
port, whose host tests cover them.

## Limits

- QEMU's `pseries` only: the interrupt is computed the way QEMU wires INTx (`intr_level=auto`), and
  DMA uses real addresses, which is what QEMU's virtio does without `iommu_platform`. Under PowerVM
  or with an IOMMU in the way they would need DMA services (`d_map_*`) instead.
- Devices on the first PCI bus of a PHB only; no hot plug. `intr_level=auto` is only checked on
  the first PHB; on another, see what `vmstat -i` counts and give the level.
- 9p: read and write are not cached, every one a round trip; `mmap` pages through a VM segment.
  Locks are the guest's own.
