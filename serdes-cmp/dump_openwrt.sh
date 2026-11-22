#!/bin/sh
# Dump the port-6 sds0 serdes registers on OpenWrt.
# Usage (on OpenWrt):
#   bash dump_openwrt.sh [outfile]       default outfile: serdes_openwrt.txt
#
# devmem reads the ABSOLUTE physical address = 0x1b000000 + offset.
# Writes "offset=value" lines (e.g. 0x274=0x00000032) to outfile, which you
# then copy to the machine running compare_serdes.sh.

base=0x1b000000
out="${1:-serdes_openwrt.txt}"
: > "$out"

while read -r a; do
	a="$(echo "$a" | sed 's/\(0x[a-f0-9]*\).*/\1/')"

	# skip blanks and comment lines
	case "$a" in ''|'#'*) continue ;; esac

	addr=$((base + a))
	v=$(devmem "$addr" 32 2>/dev/null)
	[ -n "$v" ] || v='?'
	echo "$a=$v" >> "$out"
done < regs.list

echo "wrote $out ($(wc -l < "$out") entries); copy it to the compare host."
