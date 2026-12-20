# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

AIX 7.3 kernel extensions for virtio devices under QEMU's `pseries` machine, with the AIX patch
(`aix-compat=on`; virtualization/aix's `qemu-aix73`, or the CI guests' `~/ci/guests/bin/qemu-system-ppc64`).
`README.md` covers status and use.

## Commands

Inside AIX, from `aix/virtio_serial/` or `aix/virtio_9p/`, with gcc from the AIX Toolbox and AIX's
own `make` (no GNU make, no `grep -A`, no `sed -i`):

```sh
make                 # /tmp/<driver>.obj/...
make install         # driver into /usr/lib/drivers/pci, methods into /usr/lib/methods, odmadd
cfgmgr -l pci0       # vser0 / v9p0 Available
rmdev -l vser0       # unconfigure (and unload); mkdev -l vser0 configures again
```

The installp filesets, as root in AIX from a copy of `aix/` (what the workflows run over ssh):

```sh
ksh aix/ci/build-package.sh virtio_9p 1.26.1220.1 /var/tmp/out     # devices.pci.f41a0900.rte
DEVICE=1 ksh aix/ci/test-package.sh virtio_9p /var/tmp/out/virtio_9p-1.26.1220.1.bff   # KEEP=1 leaves it in
```

End to end, from the host, against an installed AIX 7.3 disk with gcc and dompteur's guest agent
(the `aix73` release's disk, or an APFS clone of it: `cp -c`):

```bash
QEMU=~/ci/guests/bin/qemu-system-ppc64 AIX_DISK=$DISK aix/tests/boot-aix.sh "$WORK"   # blocks; run in the background
aix/tests/ga.py "$WORK/agent.sock" wait 600
aix/virtio_serial/tests/run_tests.py "$WORK"          # copies aix/ in, builds, installs, tests, unconfigures
aix/virtio_9p/tests/run_tests.py "$WORK"              # the share is $WORK/share, which must be empty
aix/tests/ga.py "$WORK/agent.sock" exec 'shutdown -F'
```

`boot-aix.sh` writes to a QEMU snapshot unless `AIX_PERSIST=1`. `ga.py SOCK exec CMD`, `put LOCAL...
REMOTE` and `get REMOTE LOCAL` are the way in: the guest has no other console access for you. Its
console is `$WORK/console.log`; `00c9` there is a crash, and the next boot has the dump (below).

## Architecture

`aix/virtio_serial` and `aix/virtio_9p` each build one 64-bit kernel extension by `ld -bM:SRE`,
`virtioser` and `virtio9p`, over the layers in `aix/virtio`:

- `virtq.c`: split rings, the IRIX port's, with no cache maintenance (POWER DMA is coherent; `mb` is a `sync`).
- `virtio_pci.c`: finds the function from the dds, maps its BARs, the interrupt, and DMA addresses.
- `cfgvirtio.c`: the Configure methods' common part: ODM to dds, `loadext`, Defined/Available.
- `virtio_serial.c`: the IRIX driver's logic on AIX's devsw (`vs_config` is the entry, SYS_CFGDD), with
  `CFG_QVPD` returning the ports so that `cfgvioser` can make the special files.
- `p9.c`: the IRIX port's 9P2000.L client, with AIX's errno numbers. `virtio_9p_dev.c`: the device,
  several of them, chosen by tag. `virtio_9p_vfs.c`: the gfs and mount, and `virtio_9p_config`, the
  entry (SYS_CFGKMOD). `virtio_9p_vnops.c`: vnode operations, uncached I/O through a bounce buffer;
  locks are `common_reclock`'s, as `fifo_lockctl`'s are. `virtio_9p_vm.c`: mmap, a V_CLIENT segment per
  mapped file paged by a kernel process (the strategy only queues; it may not sleep). QEMU's 9p
  server ignores the attach's aname, so `aname=` is walked a component at a time after it.

## Non-obvious constraints

- **AIX has no OF device tree service for a driver**, and `busresolve` refuses an adapter it does not
  know (E_DEVACCESS), so the interrupt is computed: QEMU's PCI LSIs start at 0x1200 (`vmstat -i`
  shows VIO devices at 0x1100), INTA of slot s is `0x1200 + s mod 4`. `0x1000` was wrong and gave no
  interrupts at all.
- **`pci_cfgrw`'s last argument is 1 for a write**, whatever `ioacc.h`'s comment says. Getting it wrong
  overwrote a whole config space. Config space is little-endian bytes; read with `MV_BYTE`.
- **`io_map_init_global` refuses PCI memory** (EINVAL, even in the 32-bit window); use `io_map_init`
  once and `io_map`/`io_unmap` around every access. QEMU's BAR 4 is in the PHB's 64-bit window,
  which AIX knows as an extended region of `PCI_BUSMEM`: `BID_ALTREG(bid, PCI_BUSMEM)` reaches it.
- **Access a register at its own width.** A byte read of QEMU's MSI-X table is a machine check and
  a crash. Registers are little-endian: `__builtin_bswap16/32` around a volatile load or store.
- **An unconfigured function has memory decoding off.** Attach sets memory space and bus master.
- **`xmemdma64(&xd, kva, XMEM_HIDE)` gives the real address; `XMEM_UNHIDE` gives 0.** On POWER the page
  is not really hidden. Pinned pages are not adjacent: every buffer either fits a page or is split
  into per-page descriptors (`vdma_segs`), so a 9p request takes up to 34 ring entries.
- **Kernel `printf` reaches no log.** `kmsg` is `bsdlog`, syslog's kern facility: add `kern.debug
  /tmp/kern.log` to `/etc/syslog.conf` and `refresh -s syslogd` in a test guest.
- **`ddins`/`DvDr` is 15 characters**: `pci/virtio_serial` was cut to `pci/virtio_seri`.
- **A minor number allocation stays with the device**: `genminor` fails on the second configure, so
  `cfgvioser` asks `getminor` first.
- **A 9p mount must be `VFS_DEVMOUNT`, set before its first vnode.** `vn_get` holds the vfs
  (`vfs_count`) for every vnode of any other mount and `vn_free` lets go, so AIX's unmount finds a
  mount with only its root busy, and its own last `vfs_unhold` traps when the count was forced
  down (read from `/unix` with `llvm-objdump`: `vn_get`, `vn_free`, `kunmount`). OpenAFS does the same.
- **AIX's unmount holds the root vnode across `vfs_unmount` and releases it afterwards**, and uses
  `vfs_mntd` and the covered vnode's `v_mvfsp` after: leave them alone, count the root busy only
  above two holds, and free the mount's state with the root node (`p9mount_free`). Clearing
  `v_mvfsp` crashed `kunmount` in `vfs_unhold`.
- **AIX's `mount` needs a helper** for a type it does not know, and that interface is IBM's, so
  `mount_9p` calls `vmount`. A directory that is not empty is EEXIST, as JFS2 says it.
- **A loaded extension stays loaded under the same path**: `mkdev` after a rebuild runs the old code
  unless `rmdev` really unloaded it (`genkex | grep virtio` shows the size). A mount that cannot be
  unmounted keeps the old one in for good: reboot the test guest.
- **Crash dumps**: after a `00c9`, `savecore -d /home/dump unix; dmpuncompress vmcore.0.BZ;
  printf 'stat\nf\nq\n' | kdb vmcore.0 /unix`. `kdb` on the live system (`echo vfs | kdb`) shows mounts,
  `businfo` the PHB's windows.
- **dompteur's QEMU argument policy has no virtio devices on `pseries`**, and its `exec` hides the
  console: `boot-aix.sh` runs QEMU itself and adds the devices with `-readconfig`.
- **The guest's root disk keeps dompteur's vSCSI address, serial and WWN**: AIX knows its rootvg by them.
- **QEMU sees a port's host end go only while the guest has the port open**, since only then does it
  read the socket; until then the chardev counts the client as connected and refuses the next one.
  The serial tests close a host end while the guest reads, and get a stuck one unstuck by opening
  the port in the guest (`connect` in `tests/run_tests.py`).
- **QEMU gives every modern-only virtio function subsystem 0x1100**, so AIX names them all
  `f41a0011` and no PdDv tells serial from 9p; class names (`communication-controller`) are longer
  than a PdDv type and do not match. Only transitional devices are configured.
- **The VMM finds a client segment's pager through `gn_ops->vn_strategy`**: the function registered
  with `vm_mount(D_REMOTE, (dev_t)fn, nbufs)` must also be the vnodeops' `vn_strategy`, and it is
  called with one argument, a `buf` list, as a driver's strategy (OpenAFS's comment says the same).
- **mkinstallp takes ODM files from `<root>/.info`** named `<fileset>.<name>.odmadd`, `.odmdel` and
  `.unodmadd` (`/usr/lpp/bos/README.MKINSTALLP`, Note 10); there is no template keyword for them.
  The usr part's config script saw no adapters with installp's ODMDIR (the usr part's
  `/usr/lib/objrepos`, which has no CuDv): a script that asks about adapters sets `ODMDIR=/etc/objrepos`.
- **The guest agent's socket takes one client**: a background guest command is `start()` and
  `wait()` on the same connection, not a second `ga.Agent`.

## What has run

AIX 7.3 TL4 (7300-04-00-2546) under QEMU 11.1 TCG, POWER9, on an Apple host only, both drivers,
transitional devices, through `boot-aix.sh` and the two `run_tests.py`: virtio_serial 20 of 20
(interrupts and polled; 4 MiB echoed both ways), virtio_9p 49 of 49 (64 MiB written and read at
about 98 MiB/s, mmap from 64- and 32-bit programs, locks, a build reading its sources from the
share, programs run from it) and 12 of 12 on a read-only device, and both configured by `cfgmgr`
at boot. The filesets (`aix/ci`), in that guest: installed, configured by `cfgmgr`, used, refused
removal while a 9p mount was busy, removed with nothing left, a new level over an old one with the
adapter Available, installed over a `make install`, and configured at boot; and in dompteur's
`aix73` CI guest, which has no virtio devices, through the workflows' steps. Modern-only devices
boot but are not configured. Say so rather than implying KVM,
PowerVM or other levels.
