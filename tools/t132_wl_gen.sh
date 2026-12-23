#!/system/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# IsolView: Android kernel-level filesystem view isolation
# Copyright (C) 2026 BaoMaoCat
# Generate serve_list from the policy and capture inventory.
# Deduplicate L entries from R matches and fixed M roots in serve_policy.tsv.
# sh t132_wl_gen.sh [apply] generates and compares sets. Only apply replaces serve_list.txt.
# Use serve_frozen_F.txt for F entries because probe_list covers only part of the original sample.
P=/data/local/tmp/cap
POL=$P/serve_policy.tsv
FF=$P/serve_frozen_F.txt
L=/data/data/com.example.test.app.syscalldemo/files/probe_list.txt
OUT=$P/serve_list.gen
MODE=$1

[ -f "$POL" ] || { echo "FAIL no policy $POL"; exit 1; }
[ -f "$FF" ] || { echo "FAIL no frozen F $FF"; exit 1; }
[ -f "$L" ] || { echo "FAIL no probe_list"; exit 1; }

awk -v pol="$POL" -v ff="$FF" '
BEGIN {
    nr = 0; nm = 0
    while ((getline line < pol) > 0) {
        if (line ~ /^#/ || line ~ /^[[:space:]]*$/) continue
        split(line, a, "\t")
        if (a[1] == "R") rule[++nr] = a[2]
        if (a[1] == "M") { manual[++nm] = a[2]; seen["L " a[2]] = 1 }
        if (a[1] == "I" && a[4] != "" && a[4] != "-") seen["I " a[4]] = 1
    }
    close(pol)
    while ((getline line < ff) > 0) {
        if (line ~ /^[F] /) seen[line] = 1
    }
    close(ff)
}
NR==FNR {
    if (substr($0,1,2)=="A " || substr($0,1,2)=="B ") { p=substr($0,3); want[p]=1 }
    next
}
{
    if ($1=="E" && ($2 in want) && $3=="f" && $11+0==0) {
        path=$2
        for (i = 1; i <= nr; i++) if (path ~ rule[i]) { seen["L " path] = 1; break }
        delete want[$2]
    }
}
END {
    for (i = 1; i <= nm; i++) seen["L " manual[i]] = 1
    for (k in seen) print k
}' "$L" $P/proc.mnt.slim $P/sys.mnt $P/dev.mnt | sort > "$OUT"

echo "gen: L=$(grep -c '^L ' $OUT) F=$(grep -c '^F ' $OUT) total=$(wc -l < $OUT)"
if [ "$MODE" = apply ]; then
    mv "$OUT" "$P/serve_list.txt"
    echo "APPLIED"
else
    echo "--- 集合比对 vs 现役 serve_list.txt（空 diff + SET_EQUAL = 单源达成）---"
    sort "$P/serve_list.txt" > /data/local/tmp/.wl_a
    diff /data/local/tmp/.wl_a "$OUT" && echo "SET_EQUAL"
fi
