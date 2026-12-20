#!/bin/sh
# Boot an installed AIX 7.3 under QEMU's pseries machine with a virtio-serial
# and a virtio-9p device, for the drivers' end-to-end tests.
#
#   QEMU=... AIX_DISK=... aix/tests/boot-aix.sh [workdir]
#
# QEMU        a qemu-system-ppc64 with the AIX patch (aix-compat=on): virtualization/aix's
#             qemu-aix73, or the CI guests' ~/ci/guests/bin/qemu-system-ppc64 (required)
# AIX_DISK    an installed AIX 7.3 system disk, raw (required), with gcc from the
#             AIX Toolbox and dompteur's guest agent: the aix73 release's disk will do
# AIX_PERSIST 1 to write to AIX_DISK; otherwise writes go to a QEMU snapshot and are
#             gone when QEMU exits
# P9_SHARE    the host directory the 9p device shares, tag "share" (default
#             workdir/share); P9_READONLY=1 shares it read-only
# VIRTIO_MODERN 1 for modern-only (non-transitional) devices instead of QEMU's
#             default transitional ones; AIX does not configure those (../README.md)
#
# The vSCSI disk keeps the address, serial and WWN dompteur gives it: AIX knows
# its root disk by them.  The console is logged to workdir/console.log, the guest
# agent is workdir/agent.sock (tests/ga.py), and the ports' host ends are
# vcon0.sock (port 0, a console), vsp0.sock (org.test.0) and vsp1.sock
# (org.test.1, left unconnected by the tests).  QEMU's monitor is hmp.sock.
set -eu
: "${QEMU:?set QEMU to a qemu-system-ppc64 with the AIX patch}"
: "${AIX_DISK:?set AIX_DISK to an installed AIX 7.3 disk}"
work=${1:-$(mktemp -d "${TMPDIR:-/tmp}/virtio-aix.XXXXXX")}
mkdir -p "$work"
work=$(cd "$work" && pwd)
share=${P9_SHARE:-$work/share}
mkdir -p "$share"

if lsof -t "$AIX_DISK" >/dev/null 2>&1; then
	echo "$AIX_DISK is in use by another emulator" >&2
	exit 1
fi

p9_ro=
[ "${P9_READONLY:-0}" = 1 ] && p9_ro='  readonly = "on"'
kind=
[ "${VIRTIO_MODERN:-0}" = 1 ] && kind=-non-transitional
snapshot=-snapshot
[ "${AIX_PERSIST:-0}" = 1 ] && snapshot=

cat > "$work/virtio.cfg" <<EOF
[device "vser0"]
  driver = "virtio-serial-pci$kind"
  bus = "pci.0"
  addr = "0x2"

[chardev "vcon0"]
  backend = "socket"
  path = "$work/vcon0.sock"
  server = "on"
  wait = "off"

[device "vsport_con"]
  driver = "virtconsole"
  bus = "vser0.0"
  chardev = "vcon0"

[chardev "vsp0"]
  backend = "socket"
  path = "$work/vsp0.sock"
  server = "on"
  wait = "off"

[device "vsport0"]
  driver = "virtserialport"
  bus = "vser0.0"
  chardev = "vsp0"
  name = "org.test.0"

[chardev "vsp1"]
  backend = "socket"
  path = "$work/vsp1.sock"
  server = "on"
  wait = "off"

[device "vsport1"]
  driver = "virtserialport"
  bus = "vser0.0"
  chardev = "vsp1"
  name = "org.test.1"

[fsdev "fs0"]
  fsdriver = "local"
  path = "$share"
  security_model = "none"
$p9_ro

[device "v9p0"]
  driver = "virtio-9p-pci$kind"
  bus = "pci.0"
  addr = "0x3"
  fsdev = "fs0"
  mount_tag = "share"
EOF

rm -f "$work"/*.sock
echo "booting AIX in $work (console: $work/console.log)" >&2
# shellcheck disable=SC2086 # $snapshot is one flag or none
exec "$QEMU" -nodefaults -m 4G -cpu POWER9 \
	-machine pseries,ic-mode=xics,aix-compat=on,accel=tcg \
	-uuid 7c2a9d4f-1b3e-4a6c-9d8f-0e1f2a3b4c5d -smp 4,cores=4 \
	-msg timestamp=on -display none -vga none \
	-prom-env "boot-command=dev /packages/disk-label d# 524288 to max-prep-partition-blocks device-end boot" \
	-chardev "socket,id=console,path=$work/console.sock,server=on,wait=off,logfile=$work/console.log,logappend=on" \
	-device spapr-vty,chardev=console,reg=0x30000000 \
	-chardev "socket,id=qga0,path=$work/agent.sock,server=on,wait=off" \
	-device spapr-vty,chardev=qga0,reg=0x30001000 \
	-device spapr-vscsi,id=scsi0,reg=0x2000 \
	-device scsi-cd,bus=scsi0.0,channel=0,scsi-id=2,lun=0 \
	-drive "id=MacHDD,if=none,file=$AIX_DISK,format=raw" $snapshot \
	-device scsi-hd,bus=scsi0.0,channel=0,scsi-id=1,lun=0,drive=MacHDD,serial=dompteur,device_id=dompteur,wwn=0x5000c50015ea71ac,bootindex=1 \
	-netdev user,id=net0,net=192.168.0.0/24,host=192.168.0.1,dns=192.168.0.3,dhcpstart=192.168.0.2 \
	-device spapr-vlan,netdev=net0,reg=0x1000,mac=52:54:00:09:49:17 \
	-monitor "unix:$work/hmp.sock,server=on,wait=off" \
	-readconfig "$work/virtio.cfg"
