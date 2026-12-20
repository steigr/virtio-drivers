#!/bin/ksh
# Run on AIX 7.3, as root: build one driver (make in its folder, gcc from the AIX Toolbox) and make
# its installp fileset with mkinstallp (bos.adt.insttools).
#
#   aix/ci/build-package.sh <virtio_serial|virtio_9p> <vrmf> <out-dir>
#
# Writes <out-dir>/<driver>-<vrmf>.bff. <vrmf> is installp's level, V.R.M.F (V and R up to 99, M
# and F up to 9999); the workflows make it 1.<yy>.<mmdd>.<n>, the commit's UTC date and its number
# that day.
#
# Each package is named as IBM names an adapter's, by the PCI subsystem IDs AIX gives the function:
#
#   devices.pci.f41a0300.rte  virtio_serial: /usr/lib/drivers/pci/virtioser,
#                             /usr/lib/methods/cfgvioser and ucfgvioser
#   devices.pci.f41a0900.rte  virtio_9p: /usr/lib/drivers/pci/virtio9p,
#                             /usr/lib/methods/cfgvio9p and ucfgvio9p, /usr/sbin/mount_9p
#
# The predefined device (PdDv, PdAt of <driver>.add) goes in as IBM's filesets do it: a
# <fileset>.<driver>.odmadd in the usr part's liblpp.a, which installp adds to /usr/lib/objrepos,
# with an .odmdel (run before it when a level replaces another) and an .unodmadd (run when the
# fileset is removed), both deleting every predefined object of the uniquetype. Its scripts:
#   pre_i  deletes those objects too, so a `make install` before it leaves no second PdDv;
#   pre_d  removes the adapters of the type (rmdev -dl) before the fileset goes, and refuses
#          (installp -u fails) while one is busy, a mounted 9p filesystem say;
#   config says whether to run cfgmgr, or to reload a driver that is still the old one.
# The adapters themselves are cfgmgr's: at boot, or `cfgmgr -l pci0` after installing.
set -e
drv=$1
vrmf=$2
out=$3
usage() { echo "usage: build-package.sh <virtio_serial|virtio_9p> <V.R.M.F> <out-dir>" >&2; exit 2; }
case "$drv" in
virtio_serial)
	type=f41a0300 kext=virtioser cfg=cfgvioser
	desc="virtio-serial adapter driver, QEMU pseries"
	;;
virtio_9p)
	type=f41a0900 kext=virtio9p cfg=cfgvio9p
	desc="virtio-9p adapter and 9p filesystem, QEMU pseries"
	;;
*) usage ;;
esac
echo "$vrmf" | grep -E '^[0-9]{1,2}\.[0-9]{1,2}\.[0-9]{1,4}\.[0-9]{1,4}$' >/dev/null || usage
[ -n "$out" ] || usage
[ "$(id -u)" = 0 ] || { echo "build-package.sh: run as root (the package's files are root's)"; exit 1; }
command -v mkinstallp >/dev/null || { echo "no mkinstallp: installp -agXd <media> bos.adt.insttools"; exit 1; }
export PATH=/opt/freeware/bin:$PATH
command -v gcc >/dev/null || { echo "no gcc: dnf install gcc (the AIX Toolbox)"; exit 1; }

mkdir -p "$out"
out=$(cd "$out" && pwd)
src=$(cd "$(dirname "$0")/../$drv" && pwd)
pkg=devices.pci.$type
fs=$pkg.rte
ut=adapter/pci/$type
tmp=/var/tmp/aix-package-$drv-$$
root=$tmp/root
trap 'cd /; rm -rf $tmp' EXIT
rm -rf $tmp
mkdir -p $root/.info $root/usr/lib/drivers/pci $root/usr/lib/methods $tmp/scripts

cd "$src"
obj=$(sed -n 's/^OBJDIR[ 	]*=[ 	]*//p' Makefile)
[ -n "$obj" ] || { echo "no OBJDIR in $src/Makefile"; exit 1; }
make clean
make

put() { # put SRC DEST MODE
	cp "$1" "$root$2"
	chown root:system "$root$2"
	chmod "$3" "$root$2"
}
put $obj/$kext /usr/lib/drivers/pci/$kext 644
put $obj/$cfg /usr/lib/methods/$cfg 500
put $obj/u$cfg /usr/lib/methods/u$cfg 500
files="/usr/lib/drivers/pci/$kext /usr/lib/methods/$cfg /usr/lib/methods/u$cfg"
if [ $drv = virtio_9p ]; then
	mkdir -p $root/usr/sbin
	put $obj/mount_9p /usr/sbin/mount_9p 755
	files="$files /usr/sbin/mount_9p"
fi
make clean

# The ODM files, named <fileset>.<name>.<kind> as mkinstallp's README (Note 10) asks.
grep -E "uniquetype[ 	]*=[ 	]*\"$ut\"" $drv.add >/dev/null || { echo "$drv.add defines no $ut"; exit 1; }
if sed -n 's/^[ 	]*uniquetype[ 	]*=[ 	]*"\(.*\)".*/\1/p' $drv.add | grep -v "^$ut\$" >/dev/null; then
	echo "$drv.add defines more than $ut"; exit 1
fi
cp $drv.add $root/.info/$fs.$drv.odmadd
for c in PdAtXtd PdAt PdCn PdDv; do
	echo "odmdelete -o $c -q \"uniquetype = '$ut'\" >/dev/null"
done > $root/.info/$fs.$drv.odmdel
cp $root/.info/$fs.$drv.odmdel $root/.info/$fs.$drv.unodmadd

# installp's scripts run on the running system only: with an alternate root (nim,
# alt_disk_install: INUROOT) there are no adapters to remove and its ODM is not this one.
{
	echo '#!/bin/ksh'
	echo '# Predefined objects of an earlier make install: odmadd would add a second set.'
	echo '[ -z "$INUROOT" ] || [ "$INUROOT" = / ] || exit 0'
	echo 'export ODMDIR=/usr/lib/objrepos'
	cat $root/.info/$fs.$drv.odmdel
	echo 'exit 0'
} > $tmp/scripts/pre_i
cat > $tmp/scripts/pre_d <<SH
#!/bin/ksh
# The adapters go before their methods and definitions do. A busy one stops the removal.
[ -z "\$INUROOT" ] || [ "\$INUROOT" = / ] || exit 0
# installp's ODMDIR may be the usr part's (the config script saw no adapters); CuDv is here.
export ODMDIR=/etc/objrepos
for d in \$(lsdev -C -c adapter -s pci -t $type -F name); do
	rmdev -dl \$d || { echo "$fs: \$d is in use; it stays, and so does $fs"; exit 1; }
done
exit 0
SH
cat > $tmp/scripts/config <<SH
#!/bin/ksh
[ -z "\$INUROOT" ] || [ "\$INUROOT" = / ] || exit 0
# installp's ODMDIR may be the usr part's (the config script saw no adapters); CuDv is here.
export ODMDIR=/etc/objrepos
up=\$(lsdev -C -c adapter -s pci -t $type -S Available -F name)
if [ -n "\$up" ]; then
	# A loaded extension stays loaded: the new one runs after rmdev -l and mkdev -l, or a reboot.
	echo "$fs: the driver loaded before still runs \$(echo \$up); rmdev -l and mkdev -l each adapter, or reboot, to load this one"
else
	echo "$fs: cfgmgr -l pci0 configures the adapters (cfgmgr does at boot)"
fi
exit 0
SH
chmod 755 $tmp/scripts/pre_i $tmp/scripts/pre_d $tmp/scripts/config

cat > $tmp/template <<TEMPLATE
Package Name: $pkg
Package VRMF: $vrmf
Update: N
Fileset
  Fileset Name: $fs
  Fileset VRMF: $vrmf
  Fileset Description: $desc
  USRLIBLPPFiles
  Pre-installation Script: $tmp/scripts/pre_i
  Configuration Script: $tmp/scripts/config
  Pre-deinstall Script: $tmp/scripts/pre_d
  EOUSRLIBLPPFiles
  Bosboot required: N
  License agreement acceptance required: N
  Include license files in this package: N
  Requisites: *prereq bos.mp64 7.3.0.0
  USRFiles
$(for f in $files; do echo "    $f"; done)
  EOUSRFiles
  ROOT Part: N
  ROOTFiles
  EOROOTFiles
  Relocatable: N
EOFileset
TEMPLATE

mkinstallp -d $root -T $tmp/template
cp $root/tmp/$pkg.$vrmf.bff "$out/$drv-$vrmf.bff"
# The ODM files must have reached the usr part's liblpp.a, or installp adds no definitions.
mkdir $tmp/check
(cd $tmp/check && restore -xqf "$out/$drv-$vrmf.bff" ./usr/lpp/$pkg/liblpp.a >/dev/null)
for k in odmadd odmdel unodmadd; do
	ar -t -X32_64 $tmp/check/usr/lpp/$pkg/liblpp.a | grep "^$fs\.$drv\.$k\$" >/dev/null ||
		{ echo "$fs.$drv.$k is not in the package's liblpp.a"; exit 1; }
done
ls -l "$out/$drv-$vrmf.bff"
installp -ld "$out/$drv-$vrmf.bff"
