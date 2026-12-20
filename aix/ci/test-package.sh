#!/bin/ksh
# Run on AIX 7.3, as root: install a driver's fileset with installp, check what landed and its
# predefined device, run cfgmgr, check that every adapter of its type is Available, remove the
# fileset, check that nothing of it is left (adapters, files, definitions, the loaded extension),
# and leave the system as it was, or with KEEP=1 install it again and configure it.
#
#   aix/ci/test-package.sh <virtio_serial|virtio_9p> <bff>
#
# A guest without the device (dompteur's, whose QEMU has no virtio on pseries) checks the
# package; one with it (aix/tests/boot-aix.sh) also the configuration. DEVICE=1 fails when no
# adapter of the type is found, so a test guest that should have one cannot pass without it.
drv=$1
bff=$2
usage() { echo "usage: test-package.sh <virtio_serial|virtio_9p> <bff>" >&2; exit 2; }
case "$drv" in
virtio_serial)
	type=f41a0300 kext=virtioser cfg=cfgvioser
	extra=
	;;
virtio_9p)
	type=f41a0900 kext=virtio9p cfg=cfgvio9p
	extra=/usr/sbin/mount_9p
	;;
*) usage ;;
esac
[ -f "$bff" ] || usage
bff=$(cd "$(dirname "$bff")" && pwd)/$(basename "$bff")
fs=devices.pci.$type.rte
ut=adapter/pci/$type
files="/usr/lib/drivers/pci/$kext /usr/lib/methods/$cfg /usr/lib/methods/u$cfg $extra"
log=/tmp/$drv-installp.$$.log
fail() { echo "PACKAGE TEST FAILED: $drv: $*"; [ -s $log ] && tail -30 $log; exit 1; }
cd / || exit 1
trap 'rm -f $log' EXIT
[ "$(id -u)" = 0 ] || fail "run as root"

adapters() { lsdev -C -c adapter -s pci -t $type -F name; }
predefined() { odmget -q "uniquetype = '$ut'" PdDv | grep -c '^PdDv:'; }
loaded() { genkex | grep " /usr/lib/drivers/pci/$kext\$" >/dev/null; }

install() {
	installp -acgXYd "$bff" $fs > $log 2>&1 || fail "installp -a"
	grep "$fs:" $log
	lslpp -Lc $fs 2>/dev/null | grep ":$fs:" | cut -d: -f2,3 | grep . || fail "lslpp does not know $fs"
	for f in $files; do
		[ -f $f ] || fail "missing $f"
	done
	[ "$(predefined)" = 1 ] || fail "PdDv $ut is there $(predefined) times, not once"
	[ "$(odmget -q "uniquetype = '$ut'" PdAt | grep -c '^PdAt:')" -ge 1 ] || fail "no PdAt for $ut"
	odmget -q "uniquetype = '$ut'" PdDv | grep "Configure = \"/usr/lib/methods/$cfg\"" >/dev/null ||
		fail "PdDv $ut has no Configure $cfg"
	# The extension links against this kernel's exports and is 64-bit.
	dump -X64 -o /usr/lib/drivers/pci/$kext >/dev/null 2>&1 || fail "$kext is not a 64-bit object"
	if lsdev -l pci0 >/dev/null 2>&1; then cfgmgr -l pci0; else cfgmgr; fi || fail "cfgmgr"
	n=0
	for d in $(adapters); do
		st=$(lsdev -l $d -F status)
		echo "$d $st"
		[ "$st" = Available ] || fail "$d is $st, not Available"
		n=$((n + 1))
	done
	if [ $n = 0 ]; then
		[ "${DEVICE:-0}" != 1 ] || fail "no $ut adapter in this system"
		echo "no $ut adapter in this system: the package is checked, not the configuration"
	else
		loaded || fail "$n adapters Available, and $kext is not loaded"
		[ $drv != virtio_serial ] || ls /dev/vser*p* >/dev/null 2>&1 || fail "no /dev/vser<N>p<M>"
	fi
}

# What is there before, so that the end leaves it so.
had=
lslpp -Lc $fs 2>/dev/null | grep ":$fs:" >/dev/null && had=1
[ -z "$had" ] || echo "$fs is installed already: this installs over it, and removes it at the end"

install

installp -u $fs > $log 2>&1 || fail "installp -u"
lslpp -Lc $fs 2>/dev/null | grep ":$fs:" >/dev/null && fail "removing it left the fileset"
for f in $files; do
	[ ! -f $f ] || fail "removing it left $f"
done
[ "$(predefined)" = 0 ] || fail "removing it left PdDv $ut"
[ "$(odmget -q "uniquetype = '$ut'" PdAt | grep -c '^PdAt:')" = 0 ] || fail "removing it left PdAt $ut"
[ -z "$(adapters)" ] || fail "removing it left the adapters $(adapters)"
loaded && fail "removing it left $kext loaded"
echo "removed: no fileset, files, definitions, adapters or loaded $kext"

if [ "${KEEP:-0}" = 1 ]; then
	install
	echo "PACKAGE TEST OK: $fs (kept installed)"
else
	echo "PACKAGE TEST OK: $fs"
fi
