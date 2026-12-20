#!/bin/sh
# odm.sh delete FILE.add: delete the predefined objects FILE.add adds (PdDv,
# PdAt, PdAtXtd, PdCn), by the uniquetype each names, so that odmadd can add
# them again.  Customized devices of that type are left alone.
[ "$1" = delete ] && [ -n "$2" ] || { echo "usage: odm.sh delete FILE.add" >&2; exit 2; }
sed -n 's/^[ 	]*uniquetype[ 	]*=[ 	]*"\(.*\)".*/\1/p' "$2" | sort -u |
while read -r t; do
	for c in PdAtXtd PdAt PdCn PdDv; do
		odmdelete -o $c -q "uniquetype = '$t'" >/dev/null 2>&1
	done
done
exit 0
