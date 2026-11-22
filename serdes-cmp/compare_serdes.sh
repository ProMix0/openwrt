#!/bin/bash
# Compare a working-FW serdes dump against an OpenWrt dump.
# Usage:
#   bash compare_serdes.sh [fw.txt] [openwrt.txt]
#     default: serdes_fw.txt  vs  serdes_openwrt.txt
#
# Inputs are "offset=value" lines. Offsets are relative to 0x1b000000.
# Values are compared case-insensitively (0x0A == 0x0a).

fw="${1:-serdes_fw.txt}"
owrt="${2:-serdes_openwrt.txt}"

if [ ! -f "$fw" ]; then echo "missing dump: $fw"; exit 1; fi
if [ ! -f "$owrt" ]; then echo "missing dump: $owrt"; exit 1; fi

report() {
awk -F= '
  NR==FNR { fw[tolower($1)]=tolower($2); next }
          { owrt[tolower($1)]=tolower($2) }
  function norm(v){ gsub(/^\/\/.*/,"",v); return v }
  END {
    for (a in fw) if (!(a in owrt))
      printf "  %-8s  fw=%-12s  (NOT DUMPED on OpenWrt)\n", a, fw[a];
    for (a in owrt) if (!(a in fw))
      printf "  %-8s  owrt=%-12s (NOT DUMPED on FW)\n", a, owrt[a];
    for (a in owrt)
      if (a in fw && fw[a] != owrt[a])
        printf "  %-8s  fw=%-12s owrt=%-12s\n", a, fw[a], owrt[a];
  }' "$1" "$2" | sort
}

echo "================================================================"
echo " DIFFERENT registers (offset  fw=value  openwrt=value)"
echo "   -> where the working FW and OpenWrt disagree"
echo "================================================================"
report "$fw" "$owrt"

echo
echo "================================================================"
echo " IDENTICAL registers (offset  value)"
echo "================================================================"
awk -F= '
  NR==FNR { fw[tolower($1)]=tolower($2); next }
          { owrt[tolower($1)]=tolower($2) }
  END {
    for (a in fw)
      if (a in owrt && fw[a] == owrt[a] && owrt[a] != "?")
        printf "  %-7s  %s\n", a, owrt[a];
  }' "$fw" "$owrt" | sort