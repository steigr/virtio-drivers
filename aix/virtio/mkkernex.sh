#!/bin/sh
# The import list a kernel extension links against: every symbol the running
# kernel exports, from its loader section.  AIX ships this as kernex.exp only
# with bos.adt.syscalls; dump(1) reads the same list from /unix.
#   mkkernex.sh OUT
out=${1:?usage: mkkernex.sh OUT}
{
	echo '#!/unix'
	dump -X64 -Tv /unix | awk '$4 == "EXP" || $4 == "ImpExp" || $4 == "wEXP" { print $NF }'
} > "$out.tmp" || exit 1
n=$(wc -l < "$out.tmp")
if [ "$n" -lt 1000 ]; then
	echo "mkkernex.sh: only $n symbols from /unix" >&2
	rm -f "$out.tmp"
	exit 1
fi
mv "$out.tmp" "$out"
