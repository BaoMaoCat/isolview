#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (C) 2026 BaoMaoCat
# Run from android-app under Linux or WSL. Exercise the device-side awk with in-memory tables.
set -eu
source_file=app/src/main/java/com/isolview/manager/NodeOverride.kt
program() {
    sed -n "/internal val $1 = \"\"\"/,/\"\"\".trimIndent()/p" "$source_file" |
        sed '1d;$d;s/§/$/g;s/\r$//'
}
scan=$(program scan)
merge=$(program merge)
export TARGET='/etc/a\040b.xml' PARENT=/etc REF='' EXT=.xml
table='#ISOL_ENTRIES v3
M 1 2 dev 0 0 0 0 4096
E /etc d 16877 0 0 2 10
E /etc/a.conf f 33188 1 2 1 12
E /etc/b.xml f 33188 2 3 1 15'
out=$(printf '%s\n' "$table" | awk "$scan")
echo "$out"
[[ "$out" = $'1 15 4096\n\nE /etc/b.xml f 33188 2 3 1 15' ]]
new="E $TARGET f 33188 2 3 1 16"
result=$(printf '\n%s\n' "$new" | awk "$merge" - <(echo "$table"))
[[ "$result" = "$table"$'\n'"$new" ]]
[[ "$(printf '%s\n%s\n' "$new" "$new" | awk "$merge" - <(echo "$result"))" = "$result" ]]
printf '\n%s\n' "$new" | awk "$merge" - <(echo "$result") >/dev/null && exit 1 || test $? = 42
printf '\n%s\n' "$new" | awk "$merge" - <(echo "$table"; echo 'E /etc/z f 33188 2 3 1 16') >/dev/null && exit 1 || test $? = 42
[[ "$(printf '%s\nD %s\n' "$new" "$TARGET" | awk "$merge" - <(echo "$result"))" = "$table" ]]
printf '\n%s\n' "$new" | awk "$merge" - <(echo "$table" | grep -v 'E /etc d') >/dev/null && exit 1 || test $? = 42
echo "scan, append, replace, duplicate path, inode, delete and missing parent checks passed"
