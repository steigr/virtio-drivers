# virtio transport for AIX

What every AIX virtio driver here links into its kernel extension, and what their Configure
methods share. It is not an extension by itself.

- `virtq.c`, `virtq.h`: split rings, the IRIX port's, little-endian a byte at a time. POWER DMA is
  coherent, so only the ordering callback (`sync`) does anything.
- `virtio_pci.c`: virtio-pci, modern interface. Config space through `pci_cfgrw` on the parent
  bus, the virtio structures' BAR through `io_map_init`/`io_map` around each access, at each
  register's own width; INTx through `i_init`. Also the DMA memory: pinned, page-aligned
  `xmalloc`, and real addresses from `xmemdma64`, page by page (`vdma_segs`).
- `virtio_bus.h`, `virtio_dds.h`: what a driver sees, and the dds its Configure method passes.
- `kutil.c`: `memcpy` and friends, a microsecond delay, and `kmsg` (syslog's kernel facility), in
  place of `libcsys.a`.
- `cfgvirtio.c`: the Configure methods' common part: ODM to dds (the parent's `bus_id`,
  `connwhere`, `intr_level`, `intr_priority`), `loadext`, Defined and Available.
- `mkkernex.sh`: the kernel's export list, from `/unix`, to link against.
- `odm.sh`: deletes a driver's predefined objects before `odmadd` adds them again.
- `virtio.mk`: included by each driver's Makefile.

**Maturity:** runs under QEMU's `pseries` on AIX 7.3 TL4: see [../README.md](../README.md).
