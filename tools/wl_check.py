#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# IsolView: Android kernel-level filesystem view isolation
# Copyright (C) 2026 BaoMaoCat
"""wl_check.py — 白名单单源化对账器（2026-11-18）

对账三件事：
  1. snapcopy.c FORGE_PATHS == serve_policy.tsv 的 I 行集合
  2. serve_policy.tsv 的 R/M 行无重复、正则可编译
  3. （可选）设备 serve_list.txt 的 L 固定根 ⊆ M 行集合——传入本地副本路径

用法：
  python3 wl_check.py [serve_list.txt 副本]
退出码：0=全绿；1=有漂移（明细打 stdout）
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
POLICY = ROOT / "tools" / "serve_policy.tsv"
SNAPCOPY = ROOT / "tools" / "snapcopy.c"


def parse_policy(path: Path):
    rows = {"I": [], "R": [], "M": []}
    for ln, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        parts = line.split("\t")
        if len(parts) < 2:
            print(f"POLICY_BAD_LINE {ln}: {line!r}")
            continue
        kind, entry = parts[0], parts[1]
        if kind not in rows:
            print(f"POLICY_BAD_KIND {ln}: {kind}")
            continue
        rows[kind].append(entry)
    return rows


def parse_forge_paths(path: Path):
    text = path.read_text(encoding="utf-8", errors="replace")
    m = re.search(r"FORGE_PATHS\[\]\s*=\s*\{(.*?)\}", text, re.S)
    if not m:
        sys.exit("SNAPCOPY_NO_FORGE_PATHS")
    return re.findall(r'"([^"]+)"', m.group(1))


def main():
    pol = parse_policy(POLICY)
    forge = parse_forge_paths(SNAPCOPY)
    bad = 0

    set_i, set_forge = set(pol["I"]), set(forge)
    for p in sorted(set_forge - set_i):
        print(f"DRIFT_FORGE_NOT_IN_POLICY {p}")
        bad = 1
    for p in sorted(set_i - set_forge):
        print(f"DRIFT_POLICY_NOT_IN_FORGE {p}")
        bad = 1

    for kind in ("R", "M"):
        seen = {}
        for e in pol[kind]:
            seen[e] = seen.get(e, 0) + 1
        for e, n in sorted(seen.items()):
            if n > 1:
                print(f"DUP_{kind} {e} x{n}")
                bad = 1
    for e in pol["R"]:
        try:
            re.compile(e)
        except re.error as exc:
            print(f"BAD_REGEX {e!r}: {exc}")
            bad = 1

    if len(sys.argv) > 1:
        sl = Path(sys.argv[1])
        manual = set(pol["M"])
        l_lines = {ln.split(" ", 1)[1].strip() for ln in sl.read_text(encoding="utf-8").splitlines()
                   if ln.startswith("L ")}
        # 固定根（含 / 的非正则特征路径）必须有 M 行；逐文件 L 由 R 规则覆盖，不在此查
        for p in sorted(l_lines):
            if p in manual:
                continue
            if p.startswith("/sys/fs/selinux/") or p.count("/") <= 3:
                print(f"DRIFT_SERVE_ROOT_NOT_IN_POLICY {p}")
                bad = 1

    print(f"POLICY I={len(pol['I'])} R={len(pol['R'])} M={len(pol['M'])}  FORGE={len(forge)}")
    print("WL_CHECK_OK" if not bad else "WL_CHECK_DRIFT")
    sys.exit(bad)


if __name__ == "__main__":
    main()
