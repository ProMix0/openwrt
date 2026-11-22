#!/bin/sh
# Dump the port-6 sds0 serdes registers on the WORKING stock firmware.
# Usage (on the FW):
#   sh dump_fw.sh [outfile]        default outfile: serdes_fw.txt
#
# Reads each offset in regs.list via `diag reg get <offset>` and writes
# "offset=value" lines (e.g. 0x274=0x00000032) to outfile, which you then
# copy to the machine running compare_serdes.sh.
#
# NOTE: `diag reg get` is expected to print a hex value token. The value is
# taken as the LAST 0x-hex token that is not the input offset itself. If your
# FW prints a different format, adjust the `parse_val()` function below.

parse_val() {
	# $1 = input offset, $2 = raw diag output
	printf '%s\n' "$2" | grep -o '0x[0-9A-Fa-f]\+' | grep -vx "$1" | tail -n 1
}

out="${1:-serdes_fw.txt}"
: > "$out"

while read -r a; do
	# skip blanks and comment lines
	case "$a" in ''|'#'*) continue ;; esac

	a="$(echo "$a" | sed 's/\(0x[a-f0-9]*\).*/\1/')"

	raw=$(diag reg get "$a" 2>/dev/null)
	v=$(parse_val "$a" "$raw")
	[ -n "$v" ] || v='?'
	echo "$a=$v" >> "$out"
done < regs.list

echo "wrote $out ($(wc -l < "$out") entries); copy it to the compare host."
