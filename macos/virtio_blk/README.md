# virtio_blk for Mac OS X

`VirtioBlock.kext` 0.2.9, for `virtio-blk-pci (1af4:1001)`. A virtio block device as a disk: an `IOBlockStorageDevice`, so `/dev/disk<n>` and its partitions appear as for any disk. Can be the boot disk.

**Maturity:** **Stable** on Intel (10.4 to 10.13 install onto and boot from it; 10.14 and 10.15 use Apple's driver). **Beta** on PowerPC: proven on 10.2.8 and in the gauntlet's add-ons; the `gcc2` build on 10.0 and 10.1 and the 10.3 build are not checked live.

**0.3.0** (2026-11-28) takes a plain MSI vector where the device offers MSI and not MSI-X, the
line otherwise -- Virtio9P 0.3.0's choice. MSI-X is never taken: High Sierra's IOPCIFamily offers a
messaged vector for virtio-pci's own MSI-X, which moves the legacy header and leaves the queue
without a vector, and a first build that took it lost 40 interrupts there and polled. QEMU's virtio-pci has a plain MSI capability with
`x-legacy-msi=on` (steigr/qemu-vm-container-macos-guest's patches/qemu `0092`), and Mac OS X 10.5's
IOPCIFamily and the later ones add a messaged vector after the line's for it. With `vectors=0`
beside it, so that no MSI-X table can be turned on and move the legacy header's device
configuration. A vector does not go through the IOAPIC, where with two CPUs a level-triggered
INTx the device raised is now and then not delivered: Leopard and Snow Leopard lost 15 and 10 in
that repository's gauntlet run 2026-11-25-83697f6, each recovered by the watchdog (its issue
#233). The start line says "interrupt-driven, on MSI" when it took one. Without the capability,
and on PowerPC, it takes the line as before. Measured in that repository's gauntlet runs
2026-11-28-b64e213-vb030 and -vb030b, as distinct recoveries per install: Leopard 10 on the line,
2 and 0 on MSI; Snow Leopard 10 on the line, 0 and 1 on MSI; High Sierra and Lion, which keep the
line (virtio-pci's MSI-X beside it), 0. MSI takes most of the loss away but not all of it, so the
watchdog stays.

**0.2.9** (2026-11-20) combines this repository's 0.2.8 (a routed line is never given up for
polling) with the other 0.2.8, steigr/qemu-vm-container-macos-guest's db59f3bf of 2026-11-05: on
PowerPC the interrupt is registered before the device starts, as up to 0.2.3, without which 10.2's
and 10.3's boot from virtio-blk hung. `NOTES.md` says how. Not yet built or run: CI builds the
PowerPC variants only on a push to `main`, and Intel is built by `build-intel.sh` in a cluster guest.

## Build

The kext is built inside a Mac OS X guest with that guest's own Developer Tools: no cross compiler
understands these kernels' C++ ABIs. Each build leaves `build/<ABI>/VirtioBlock.kext`.

| ABI | Runs on | Built on | Command |
| --- | --- | --- | --- |
| `gcc2` | 10.0, 10.1 | a 10.1 guest, December 2001 Developer Tools, 10.0's Kernel.framework headers and kmod libraries | `make ABI=gcc2 KERNEL_HEADERS=<10.0 Headers> KMOD_LIB_DIR=<10.0 lib>` |
| `gcc3` | 10.2, 10.3 | a 10.2 guest, December 2002 Developer Tools | `make ABI=gcc3` |
| `intel` | 10.4 to 10.15 | a 10.6 guest, Xcode 3.2.6 with the 10.4u and 10.6 SDKs (i386 and x86_64 slices joined by lipo) | `make ABI=intel` |

`make clean` removes `build/`. `NOTES.md` says where each toolchain comes from and why each flag is
there.

## Install

Copy the kext to `/System/Library/Extensions`, owned `root:wheel`, then `touch
/System/Library/Extensions`; it loads at the next boot, or now with `kextload`. The packages from
this organisation's
`macos_virtio_blk` generic package, or from the update publisher's `macos_virtio_blk/`, do the same.

## Host side

    -drive file=disk.img,if=none,id=vd0,format=raw -device virtio-blk-pci,disable-modern=on,drive=vd0

## Testing

`test.sh <disk> <MB>` in the guest, as root, with a scratch disk: it overwrites the disk's first megabytes.

## CI

[`.forgejo/workflows/macos-virtio_blk.yml`](../../.forgejo/workflows/macos-virtio_blk.yml) builds the variants in
[`component.sh`](component.sh) in the Panther guest of the `macosx-ppc` runner, packages and checks
them, and publishes them on each push to `main` that touches this driver.
