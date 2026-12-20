# virtio_serial for AIX

`virtioser`, a device driver for virtio-serial (the virtio console device, multiport) on AIX 7.3
under QEMU's `pseries` machine: named, 8-bit-clean byte channels between the guest and the host,
with no network or disk involved. AIX itself has no virtio drivers.

**Maturity:** **Beta.** Runs end to end on AIX 7.3 TL4 (7300-04-00-2546) under QEMU 11.1 with the
AIX patch, POWER9, TCG: interrupts and polled. Not run on other levels, under KVM or on PowerVM.

## How it fits into AIX

It is an ordinary AIX adapter: `cfgmgr` finds the PCI function, which AIX names by its subsystem
IDs (`devices.pci.f41a0300`), defines `vser0` from the predefined device in
[virtio_serial.add](virtio_serial.add), and runs the Configure method `cfgvioser`. That loads the
driver from `/usr/lib/drivers/pci/virtioser`, gives it a major number and 32 minors, attaches the
device and makes the special files. `rmdev -l vser0` runs `ucfgvioser`, which undoes all of that.
Only the virtio 1.0 interface is used, of QEMU's default, transitional function (0x1003). A
modern-only one (`virtio-serial-pci-non-transitional`) is not configured: see [../README.md](../README.md).

## Build

Inside AIX, with gcc from the AIX Toolbox, `bos.adt.include`, and AIX's own `make`:

```sh
make              # /tmp/virtio_serial.obj: virtioser, cfgvioser, ucfgvioser, vstest
make install      # the driver, the methods and the ODM definitions
cfgmgr -l pci0    # vser0 Available, and /dev/vser0p<N>
```

The driver links against the import list of the running kernel (`../virtio/mkkernex.sh` reads it
from `/unix`), since `kernex.exp` comes only with `bos.adt.syscalls`, and carries its own string
functions for want of `libcsys.a`. `make uninstall` removes it again (`rmdev -dl vser0` first).

## Use

```
/dev/vser0p<N>                  every port, by number
/dev/virtio-ports/<name>        named ports, a link to the above
```

`read`, `write`, `select`/`poll`, `FIONREAD` and `VIRTIO_SERIAL_GETINFO`
([virtio_serial.h](virtio_serial.h)) work as on a pipe. One program can have a port open at a time.
`read` returns end of file while nothing is connected to the host end, and `poll` reports `POLLIN`
then (AIX has no `POLLHUP`). A port is not a tty, so `getty` cannot run on one. A console port
(QEMU's `virtconsole`, port 0) is an exception to the end of file: QEMU tells the guest when its
host end connects but never when it goes, so a read there waits instead. Ports are found once, when
the adapter is configured: a port added or removed later is ignored with a message in the kernel
log.

## The interrupt

AIX's resolver gives interrupt levels only to adapters it knows, so the level comes from the
adapter's `intr_level` attribute: `auto` (the default) is how QEMU's `pseries` wires INTx, LSI
`0x1200 + slot mod 4` on the first PHB; `none` polls every 10 ms; a number is used as it is.

```sh
rmdev -l vser0; chdev -l vser0 -a intr_level=none; mkdev -l vser0
vmstat -i | grep virtioser      # the interrupt count
```

Driver messages go to syslog's kernel facility: `kern.debug /var/adm/kern.log` in
`/etc/syslog.conf`, then `refresh -s syslogd`.

## Host side (QEMU)

```
-device virtio-serial-pci,id=vser0
-chardev socket,id=c0,path=/tmp/agent.sock,server=on,wait=off
-device virtserialport,bus=vser0.0,chardev=c0,name=org.qemu.guest_agent.0
```

dompteur's argument policy has no virtio devices on `pseries`; [../tests/boot-aix.sh](../tests/boot-aix.sh)
adds them with `-readconfig`.

## Testing

`tests/run_tests.py` drives a guest booted by [../tests/boot-aix.sh](../tests/boot-aix.sh) through its
guest agent and plays the host ends of the ports ([../CLAUDE.md](../CLAUDE.md)).
