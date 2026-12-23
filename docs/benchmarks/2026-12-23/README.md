# File view benchmarks & stress tests for kernel #190 · 2026-12-23

English | [简体中文](README.zh-CN.md)

We ran the [published benchmark suite](../2026-12-13/methods/) plus a new concurrency, VFS protocol and transient-reclaim stress suite on a Pixel 8 Pro with production kernel `6.1.172-g68576f0c2450-dirty #190` (`CONFIG_ISOLVIEW=y`, `CONFIG_ISOLVIEW_DEBUG=n`, commit `320ad4e`) and the assembled `mt_default` view (holder `PID=9652`, `mnt_ns=4026536960`). The SHA-256 digest of the running `isolview-storage` binary was `c8ca357701b5635b539d06c1314ff8185bbc253ad255be53f529fa7f8b4ce7be`, matching the [2026-12-22](../2026-12-22/) run. Benchmarks ran single-threaded as root on CPU 4; the stress suite ran multi-threaded inside the view. These results apply only to this device configuration.

- For each path, the host and view alternated first place across 8 pairs in phase `r` and 10 in phase `s`. Phase `s` added 250 ms of CPU warm-up per round. Both phases used warm caches. Each suite recorded 1,534,000 timed operations excluding timer controls (1,642,000 total rows including `timer`), plus 19,200 operations in the separate filename-reuse test.
- Latencies are medians of per-round percentiles in microseconds. The ratio is the median of `view p50 / host p50` across pairs. The last column counts pairs in which the view was slower. `SIZE` indicates differing return byte counts. `ENOENT` indicates expected missing-path probes. `ERROR` indicates non-zero errno on `user.ivbench` xattr calls (errno 95 `EOPNOTSUPP` on both host and view for FUSE). Single `getdents64` calls do not measure full directory traversal.
- Raw CSV rows record one result per round; `runs.log` records execution order, isolation markers (`own_marker=1 other_marker=0`), CPU affinity (`CPU=4`), battery temperature and thermal status after each pair.
- **Changes between #176 and #190**: commit `950829f` (concurrency/lifetime/VFS protocol fixes, dedicated `isolview_obj` 344 B and `isolview_node` 64 B `kmem_cache`s, `isolview_tmpfile()` `nlink` fix, `iso_finish_detach()` cascading reclaim, `isolview_sops.drop_inode = generic_delete_inode`), `7293ed0` (unlinked `O_TMPFILE` space accounting and overwrite-`rename` `nlink` sync), and `320ad4e` (gating per-CPU lock-order and sleep guards behind `CONFIG_ISOLVIEW_DEBUG=n`).

## Key findings

- **`/data/local/tmp` production overhead (#190 vs #176 and #101)**: After warm-up, `data_open` was `18.473` µs (`8.648×`, vs `17.863` µs / `8.000×` on #176 and `3.988` µs on #101). `data_read4K` was `19.145` µs (`6.775×`, vs `19.044` µs on #176). Open-file `data_pread4K` matched host at `0.570` µs (`1.000×`), and `data_dir64` improved to `13.957` µs (`0.529×`, vs `19.185` µs on #176). `data_create4K` was `110.840` µs (`2.932×`). Note that battery temperature was higher on #190 (21.1–21.3 °C vs 9.8–9.9 °C on #176), while thermal status stayed `0`.
- **Shared FUSE storage (`Download`)**: `data_stat` was `452.271` µs (`281.043×`) and `data_pwrite4K` was `60.568` µs (`54.175×`). `data_open` (`0.472×`) and `data_create4K` (`0.374×`) remained faster than host FUSE in every pair. `data_setx` and `data_getx` returned `EOPNOTSUPP` (errno 95) on both host and view.
- **Filename reuse stability**: Median latency for 4 KiB create/write/delete cycles reusing one filename changed by `0.35%` on `/data/local/tmp` and `0.35%` on `Download` between the first and last 3 batches, showing no cumulative slowdown.
- **Concurrency, VFS protocol & reclaim stress (new)**: All 6 multi-threaded suites passed (`TOTAL FAILS: 0`) across back-to-back rounds, plus `SYS_TRUE_20`, `SH_CAT_PROC_SELF_CMDLINE_20` and `nlink_check` (`0 → 1 → 2 → 2 [drop_caches] → 1 [rename overwrite] → 1 [drop_caches]`). Reusing the same working directory in Round 2 yielded **exact `+0` delta** on both `live_objects` (`226956 → 226956`) and `live_nodes` (`226957 → 226957`) after double `drop_caches`. An extra distinct-directory run confirmed expected `NODE_GONE` tombstone retention (`+823` per unique unlinked `O_TMPFILE`+`linkat` directory tree, freed on unmount). `dmesg` showed zero `isolview`, `SLUB`, `BUG`, `Oops`, or `lockdep` warnings (only unrelated Wi-Fi `bcmdhd4398` `dhd_rpm_state_t` / EDL watermark messages and `init: Untracked process` child-exit logs).
- **Cleanliness & isolation integrity**: Both sides passed final marker checks; all temporary directories and binaries were removed from host and view; SHA-256 digests of `/proc/isolation/{config,views,status}` matched their initial snapshots identically (`e3b0c442…`, `d239b85d…`, `57d296e6…`).

## File view · /data/local/tmp

[summary.csv](data/summary.csv) · [raw.csv](data/raw.csv) · [focus.csv](data/focus.csv) · [focus.log](data/focus.log) · [runs.log](data/runs.log)

The battery reported 21.1–21.3 °C. Thermal status was 0.

### Phase s · 10 pairs

Of 35 successful tests with matching return sizes, 20 were slower in the view in every pair.

| Test | Status | Host p50 | View p50 | Ratio | Host p99 | View p99 | Pairs with slower view |
|---|---|---:|---:|---:|---:|---:|---:|
| system_stat | OK | 0.936 | 3.520 | 3.761× | 1.018 | 3.622 | 10 |
| system_access | OK | 1.099 | 1.709 | 1.555× | 1.180 | 1.791 | 10 |
| system_read4K | OK | 2.238 | 2.971 | 1.336× | 4.293 | 5.433 | 10 |
| system_read64K | OK | 6.409 | 8.219 | 1.285× | 11.149 | 13.123 | 10 |
| system_attr | OK | 1.139 | 1.668 | 1.464× | 1.221 | 1.750 | 10 |
| system_dir | OK | 5.310 | 5.290 | 0.992× | 11.149 | 9.399 | 5 |
| sys_dir | OK | 5.554 | 7.711 | 1.368× | 8.158 | 12.614 | 10 |
| proc_stat | OK | 0.977 | 2.808 | 2.874× | 1.058 | 2.929 | 10 |
| proc_read | SIZE | 2.645 | 2.360 | — | 4.334 | 3.886 | — |
| proc_live | OK | 3.622 | 3.154 | 0.871× | 5.351 | 4.781 | 0 |
| deep_stat | OK | 1.994 | 4.557 | 2.285× | 2.115 | 4.680 | 10 |
| deep_read | OK | 4.496 | 4.231 | 0.941× | 7.751 | 7.303 | 1 |
| sys_link | OK | 1.546 | 1.912 | 1.237× | 1.628 | 1.994 | 10 |
| data_statfs | OK | 0.733 | 4.252 | 5.805× | 0.814 | 4.354 | 10 |
| storage_stat | OK | 0.773 | 3.011 | 3.895× | 0.814 | 3.093 | 10 |
| data_stat | OK | 1.384 | 3.581 | 2.587× | 1.505 | 3.703 | 10 |
| data_read4K | OK | 2.808 | 19.145 | 6.775× | 4.537 | 41.199 | 10 |
| data_dir64 | OK | 26.449 | 13.957 | 0.529× | 48.178 | 36.438 | 0 |
| data_open | OK | 2.116 | 18.473 | 8.648× | 3.601 | 40.283 | 10 |
| data_random4K | OK | 0.774 | 0.773 | 0.999× | 1.770 | 1.973 | 1 |
| data_seq1M | OK | 193.380 | 191.650 | 1.008× | 252.502 | 262.431 | 6 |
| data_pread4K | OK | 0.570 | 0.570 | 1.000× | 0.611 | 0.610 | 0 |
| data_pread1M | OK | 98.450 | 85.347 | 0.844× | 134.542 | 106.079 | 4 |
| data_mmap4K | OK | 4.944 | 4.944 | 1.012× | 9.236 | 9.705 | 5 |
| data_mmap1M | OK | 81.950 | 59.590 | 0.949× | 100.626 | 101.216 | 1 |
| miss_stat | ENOENT | 1.139 | 1.709 | 1.500× | 1.180 | 1.811 | 10 |
| miss_open | ENOENT | 1.485 | 2.197 | 1.414× | 2.584 | 3.215 | 10 |
| data_pwrite4K | OK | 0.936 | 1.221 | 1.304× | 1.058 | 1.363 | 10 |
| data_pwrite1M | OK | 93.465 | 97.107 | 1.048× | 149.414 | 134.419 | 7 |
| data_sync4K | OK | 109.192 | 137.980 | 1.414× | 464.558 | 1177.897 | 7 |
| data_create4K | OK | 37.455 | 110.840 | 2.932× | 65.999 | 180.380 | 8 |
| data_mkdir | OK | 20.101 | 93.974 | 4.716× | 34.383 | 175.761 | 10 |
| data_rename2 | OK | 14.507 | 53.283 | 3.571× | 35.197 | 93.567 | 10 |
| data_setx | OK | 2.156 | 3.011 | 1.384× | 2.259 | 3.133 | 8 |
| data_getx | OK | 1.750 | 2.421 | 1.372× | 1.831 | 2.523 | 8 |
| data_mix | OK | 52.124 | 182.272 | 3.337× | 85.022 | 265.259 | 10 |
| data_create1M | OK | 440.592 | 505.086 | 1.115× | 513.652 | 573.792 | 10 |
| data_append | OK | 2.258 | 2.584 | 1.135× | 21.302 | 22.929 | 10 |

### Phase r · 8 pairs

Of 30 successful tests with matching return sizes, 11 were slower in the view in every pair.

| Test | Status | Host p50 | View p50 | Ratio | Host p99 | View p99 | Pairs with slower view |
|---|---|---:|---:|---:|---:|---:|---:|
| system_stat | OK | 5.330 | 19.918 | 3.726× | 5.838 | 21.708 | 8 |
| system_access | OK | 6.205 | 5.839 | 0.974× | 6.816 | 6.998 | 4 |
| system_read4K | OK | 8.972 | 8.015 | 0.882× | 18.331 | 18.453 | 1 |
| system_read64K | OK | 21.057 | 18.188 | 0.876× | 57.007 | 45.654 | 3 |
| system_attr | OK | 2.929 | 3.255 | 1.164× | 3.235 | 3.764 | 8 |
| system_dir | OK | 11.983 | 9.155 | 0.785× | 27.120 | 12.818 | 0 |
| sys_dir | OK | 10.559 | 11.007 | 1.041× | 21.017 | 29.703 | 6 |
| proc_stat | OK | 1.790 | 3.703 | 2.093× | 1.994 | 3.865 | 8 |
| proc_read | SIZE | 4.842 | 3.337 | — | 8.525 | 6.388 | — |
| proc_live | OK | 5.920 | 4.252 | 0.743× | 10.478 | 7.080 | 0 |
| deep_stat | OK | 2.849 | 5.412 | 1.917× | 3.052 | 6.022 | 8 |
| deep_read | OK | 6.327 | 4.883 | 0.790× | 12.370 | 7.141 | 1 |
| sys_link | OK | 2.034 | 2.095 | 1.040× | 2.156 | 2.218 | 7 |
| data_statfs | OK | 0.977 | 4.577 | 4.727× | 1.078 | 5.412 | 8 |
| storage_stat | OK | 1.018 | 3.174 | 3.079× | 1.139 | 3.255 | 8 |
| data_stat | OK | 1.831 | 3.581 | 2.023× | 2.075 | 3.784 | 8 |
| data_read4K | OK | 3.357 | 19.186 | 5.780× | 5.412 | 40.650 | 8 |
| data_dir | SIZE | 4.253 | 3.703 | — | 6.367 | 6.348 | — |
| data_pread4K | OK | 0.651 | 0.570 | 0.882× | 0.692 | 0.610 | 0 |
| data_pread1M | OK | 95.987 | 88.663 | 0.922× | 138.041 | 143.758 | 2 |
| data_mmap4K | OK | 4.272 | 4.048 | 0.951× | 7.995 | 6.429 | 1 |
| data_mmap1M | OK | 68.522 | 59.002 | 0.978× | 95.540 | 83.354 | 3 |
| miss_stat | ENOENT | 1.139 | 1.689 | 1.483× | 1.181 | 1.790 | 8 |
| miss_open | ENOENT | 1.485 | 2.116 | 1.425× | 2.320 | 3.174 | 8 |
| data_pwrite4K | OK | 0.936 | 1.241 | 1.319× | 1.058 | 1.323 | 8 |
| data_pwrite1M | OK | 101.685 | 101.318 | 1.039× | 146.138 | 156.311 | 7 |
| data_sync4K | OK | 125.855 | 136.312 | 1.047× | 358.541 | 395.711 | 5 |
| data_create4K | OK | 81.970 | 132.466 | 1.596× | 201.151 | 511.841 | 8 |
| data_mkdir | OK | 30.090 | 91.145 | 3.068× | 70.109 | 128.967 | 8 |
| data_rename2 | OK | 19.511 | 50.740 | 2.590× | 36.499 | 70.638 | 7 |
| data_setx | OK | 2.705 | 3.031 | 1.113× | 2.909 | 3.174 | 7 |
| data_getx | OK | 2.177 | 2.421 | 1.112× | 2.319 | 2.563 | 7 |
| data_create1M | OK | 424.499 | 457.356 | 1.076× | 547.831 | 537.333 | 7 |
| data_append | OK | 2.279 | 2.583 | 1.125× | 12.329 | 20.732 | 7 |

### Filename reuse

The host ran first, then the view. Each naming strategy ran for 10 batches of 300 create/write/delete cycles with 4 KiB files, rotating strategy order across batches.

| Naming strategy | Host p50 | View p50 | View, first 3 batches | View, last 3 batches |
|---|---:|---:|---:|---:|
| Same name | 35.889 | 104.329 | 104.492 | 104.859 |
| Rotate 32 names | 39.938 | 102.885 | 103.393 | 100.830 |
| Fresh name | 73.609 | 105.163 | 104.939 | 102.376 |

### Warmed-up comparison · #101 vs #176 vs #190

Host and device conditions (including ambient/battery temperature) varied between runs. This table compares only tests that returned `OK` with identical return sizes and round counts across all three runs.

| Operation | #101 p50 | #176 p50 | #190 p50 | #101 ratio | #176 ratio | #190 ratio |
|---|---:|---:|---:|---:|---:|---:|
| system_stat | 1.424 | 3.418 | 3.520 | 1.458× | 3.652× | 3.761× |
| system_access | 1.505 | 1.709 | 1.709 | 1.321× | 1.555× | 1.555× |
| system_read4K | 2.909 | 3.987 | 2.971 | 1.137× | 1.409× | 1.336× |
| system_read64K | 6.816 | 8.076 | 8.219 | 1.073× | 1.281× | 1.285× |
| system_attr | 1.506 | 1.708 | 1.668 | 1.276× | 1.448× | 1.464× |
| system_dir | 5.391 | 4.984 | 5.290 | 1.069× | 0.887× | 0.992× |
| sys_dir | 5.412 | 8.646 | 7.711 | 1.064× | 1.561× | 1.368× |
| proc_stat | 1.465 | 2.727 | 2.808 | 1.501× | 2.701× | 2.874× |
| deep_stat | 2.320 | 4.435 | 4.557 | 1.163× | 2.190× | 2.285× |
| sys_link | 1.749 | 1.790 | 1.912 | 1.161× | 1.189× | 1.237× |
| data_statfs | 1.139 | 4.476 | 4.252 | 1.556× | 6.106× | 5.805× |
| storage_stat | 1.261 | 2.930 | 3.011 | 1.631× | 3.600× | 3.895× |
| data_stat | 1.994 | 3.581 | 3.581 | 1.485× | 2.574× | 2.587× |
| data_read4K | 4.659 | 19.044 | 19.145 | 1.674× | 6.961× | 6.775× |
| data_dir64 | 11.861 | 19.185 | 13.957 | 0.440× | 0.722× | 0.529× |
| data_open | 3.988 | 17.863 | 18.473 | 1.849× | 8.000× | 8.648× |
| data_random4K | 0.753 | 0.814 | 0.773 | 0.974× | 1.053× | 0.999× |
| data_seq1M | 158.610 | 162.435 | 191.650 | 0.965× | 1.010× | 1.008× |
| data_pread4K | 0.570 | 0.610 | 0.570 | 1.000× | 1.070× | 1.000× |
| data_pread1M | 86.751 | 77.046 | 85.347 | 1.010× | 1.012× | 0.844× |
| data_mmap4K | 5.290 | 5.676 | 4.944 | 0.996× | 1.022× | 1.012× |
| data_mmap1M | 69.275 | 64.249 | 59.590 | 0.887× | 1.013× | 0.949× |
| data_pwrite4K | 1.221 | 1.221 | 1.221 | 1.250× | 1.251× | 1.304× |
| data_pwrite1M | 104.309 | 103.149 | 97.107 | 1.072× | 1.090× | 1.048× |
| data_sync4K | 89.905 | 118.448 | 137.980 | 1.010× | 1.382× | 1.414× |
| data_create4K | 56.153 | 111.918 | 110.840 | 1.479× | 2.727× | 2.932× |
| data_mkdir | 36.234 | 90.332 | 93.974 | 1.725× | 4.118× | 4.716× |
| data_rename2 | 21.037 | 53.121 | 53.283 | 1.453× | 3.528× | 3.571× |
| data_setx | 3.092 | 2.889 | 3.011 | 1.434× | 1.340× | 1.384× |
| data_getx | 2.441 | 2.441 | 2.421 | 1.428× | 1.372× | 1.372× |
| data_mix | 82.703 | 169.535 | 182.272 | 1.508× | 2.991× | 3.337× |
| data_create1M | 446.940 | 498.474 | 505.086 | 0.991× | 1.166× | 1.115× |
| data_append | 2.747 | 2.645 | 2.584 | 1.108× | 1.121× | 1.135× |

## Shared storage · /storage/emulated/0/Download

[summary.csv](fuse/summary.csv) · [raw.csv](fuse/raw.csv) · [focus.csv](fuse/focus.csv) · [focus.log](fuse/focus.log) · [runs.log](fuse/runs.log)

The battery reported 20.7–21.1 °C. Thermal status was 0.

Only the working directory moved to `Download`. `data_statfs` still probes `/data` and `storage_stat` still probes `/storage` (kept in CSV). This path traverses public FUSE and does not reflect `Android/data` or `obb` backing performance. `data_setx`/`data_getx` returned errno 95 (`EOPNOTSUPP`) on both sides and are labeled `ERROR` by the unmodified `analyze.py` script.

### Phase s · 10 pairs

Of 18 successful Download-scoped tests with matching return sizes, 5 were slower in the view in every pair.

| Test | Status | Host p50 | View p50 | Ratio | Host p99 | View p99 | Pairs with slower view |
|---|---|---:|---:|---:|---:|---:|---:|
| data_stat | OK | 1.607 | 452.271 | 281.043× | 1.709 | 732.687 | 10 |
| data_read4K | OK | 969.991 | 529.195 | 0.534× | 2235.168 | 766.011 | 0 |
| data_dir64 | SIZE | 3582.702 | 712.036 | — | 5987.814 | 953.939 | — |
| data_open | OK | 912.740 | 426.513 | 0.472× | 2347.778 | 705.831 | 0 |
| data_random4K | OK | 3.235 | 4.314 | 1.327× | 9.684 | 68.685 | 8 |
| data_seq1M | OK | 455.831 | 494.772 | 1.079× | 788.697 | 955.953 | 7 |
| data_pread4K | OK | 1.200 | 1.098 | 0.947× | 1.262 | 1.099 | 2 |
| data_pread1M | OK | 164.795 | 171.815 | 1.022× | 246.969 | 299.296 | 6 |
| data_mmap4K | OK | 8.708 | 9.460 | 1.089× | 18.168 | 19.267 | 8 |
| data_mmap1M | OK | 96.638 | 98.959 | 0.995× | 146.667 | 162.394 | 5 |
| miss_stat | ENOENT | 54.444 | 358.175 | 6.626× | 95.459 | 590.372 | 10 |
| miss_open | ENOENT | 54.423 | 363.709 | 6.602× | 93.811 | 566.264 | 10 |
| data_pwrite4K | OK | 1.099 | 60.568 | 54.175× | 1.220 | 139.893 | 10 |
| data_pwrite1M | OK | 110.331 | 320.027 | 2.935× | 149.903 | 591.410 | 10 |
| data_sync4K | OK | 637.004 | 596.496 | 0.918× | 3723.836 | 2082.805 | 4 |
| data_create4K | OK | 2962.137 | 1128.784 | 0.374× | 5391.907 | 1490.621 | 0 |
| data_mkdir | OK | 1677.063 | 860.861 | 0.517× | 2762.207 | 1218.445 | 0 |
| data_rename2 | OK | 476.135 | 1740.926 | 3.668× | 1855.550 | 2583.537 | 10 |
| data_setx | ERROR | 1.953 | 370.788 | — | 2.035 | 574.931 | — |
| data_getx | ERROR | 1.668 | 370.239 | — | 1.750 | 605.021 | — |
| data_mix | OK | 4752.177 | 3094.442 | 0.651× | 7336.690 | 3986.410 | 0 |
| data_create1M | OK | 4157.593 | 2408.447 | 0.575× | 7237.020 | 6987.590 | 0 |
| data_append | OK | 9.460 | 38.167 | 4.020× | 31.779 | 92.753 | 10 |

### Phase r · 8 pairs

Of 14 successful Download-scoped tests with matching return sizes, 5 were slower in the view in every pair.

| Test | Status | Host p50 | View p50 | Ratio | Host p99 | View p99 | Pairs with slower view |
|---|---|---:|---:|---:|---:|---:|---:|
| data_stat | OK | 1.954 | 433.370 | 225.082× | 2.116 | 720.621 | 8 |
| data_read4K | OK | 904.907 | 527.201 | 0.585× | 3097.860 | 764.058 | 0 |
| data_dir | SIZE | 1348.897 | 414.897 | — | 3220.927 | 706.787 | — |
| data_pread4K | OK | 2.523 | 3.214 | 1.258× | 3.134 | 3.296 | 6 |
| data_pread1M | OK | 246.358 | 342.510 | 1.372× | 457.541 | 586.528 | 8 |
| data_mmap4K | OK | 12.309 | 12.736 | 0.994× | 26.510 | 26.631 | 3 |
| data_mmap1M | OK | 133.383 | 133.097 | 0.997× | 215.352 | 247.008 | 4 |
| miss_stat | ENOENT | 54.606 | 354.757 | 6.465× | 136.149 | 587.504 | 8 |
| miss_open | ENOENT | 53.812 | 356.099 | 6.638× | 95.153 | 558.309 | 8 |
| data_pwrite4K | OK | 1.099 | 60.648 | 55.185× | 1.180 | 117.228 | 8 |
| data_pwrite1M | OK | 112.121 | 427.774 | 3.848× | 157.838 | 663.066 | 7 |
| data_sync4K | OK | 612.244 | 632.162 | 0.954× | 3701.396 | 1844.014 | 4 |
| data_create4K | OK | 2672.221 | 1132.833 | 0.406× | 5198.364 | 1532.145 | 0 |
| data_mkdir | OK | 1717.062 | 889.750 | 0.514× | 2783.711 | 1255.473 | 0 |
| data_rename2 | OK | 474.955 | 1699.381 | 3.568× | 2285.298 | 2522.685 | 8 |
| data_setx | ERROR | 1.953 | 375.752 | — | 2.055 | 563.761 | — |
| data_getx | ERROR | 1.668 | 366.781 | — | 1.750 | 578.023 | — |
| data_create1M | OK | 3458.109 | 2464.539 | 0.706× | 6730.144 | 6854.431 | 0 |
| data_append | OK | 9.195 | 42.053 | 4.715× | 35.197 | 99.183 | 8 |

### Filename reuse

| Naming strategy | Host p50 | View p50 | View, first 3 batches | View, last 3 batches |
|---|---:|---:|---:|---:|
| Same name | 2765.401 | 1146.118 | 1144.775 | 1140.747 |
| Rotate 32 names | 2745.626 | 1143.941 | 1144.328 | 1125.936 |
| Fresh name | 2963.765 | 1138.225 | 1136.353 | 1148.804 |

### Warmed-up comparison · #176 vs #190 (Download-scoped)

| Operation | #176 p50 | #190 p50 | #176 ratio | #190 ratio |
|---|---:|---:|---:|---:|
| data_stat | 421.021 | 452.271 | 268.171× | 281.043× |
| data_read4K | 474.772 | 529.195 | 0.524× | 0.534× |
| data_open | 389.649 | 426.513 | 0.416× | 0.472× |
| data_random4K | 4.090 | 4.314 | 1.299× | 1.327× |
| data_seq1M | 487.834 | 494.772 | 1.162× | 1.079× |
| data_pread4K | 1.221 | 1.098 | 1.034× | 0.947× |
| data_pread1M | 137.899 | 171.815 | 1.156× | 1.022× |
| data_mmap4K | 11.352 | 9.460 | 1.058× | 1.089× |
| data_mmap1M | 81.421 | 98.959 | 1.031× | 0.995× |
| miss_stat | 339.823 | 358.175 | 5.020× | 6.626× |
| miss_open | 343.303 | 363.709 | 5.597× | 6.602× |
| data_pwrite4K | 59.876 | 60.568 | 51.431× | 54.175× |
| data_pwrite1M | 413.900 | 320.027 | 4.201× | 2.935× |
| data_sync4K | 585.896 | 596.496 | 0.858× | 0.918× |
| data_create4K | 1134.419 | 1128.784 | 0.389× | 0.374× |
| data_mkdir | 842.692 | 860.861 | 0.521× | 0.517× |
| data_rename2 | 1639.709 | 1740.926 | 3.534× | 3.668× |
| data_mix | 3048.258 | 3094.442 | 0.666× | 0.651× |
| data_create1M | 2443.787 | 2408.447 | 0.491× | 0.575× |
| data_append | 41.199 | 38.167 | 4.251× | 4.020× |

## Concurrency, VFS protocol & transient reclaim stress

[summary.csv](stress/summary.csv) · [stress.log](stress/stress.log) · [stress.c](stress/stress.c)

Dedicated slab caches observed in `/proc/slabinfo`: `isolview_obj` = **344 B** (23 objs/slab), `isolview_node` = **64 B** (64 objs/slab). `CONFIG_ISOLVIEW_DEBUG=n` (zero per-CPU lock-order/sleep guard overhead in `#190`).

### Reclaim & protocol matrix (shared `wdir`, double `drop_caches` after each step)

| Step | Result | Elapsed (ms) | `live_objects` | `live_nodes` | Δ objects | Δ nodes | `isolview_obj` active | `isolview_node` active | Temp (°C) |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| baseline | OK | 0 | 226131 | 226132 | — | — | 226602 | 227437 | 20.5 |
| SYS_TRUE_20 | PASS | 1153 | 226133 | 226134 | +2 | +2 | 226508 | 227347 | 20.5 |
| SH_CAT_PROC_SELF_CMDLINE_20 | PASS | 2343 | 226133 | 226134 | +0 | +0 | 226471 | 227366 | 20.4 |
| NLINK_CHECK | PASS | 188 | 226133 | 226134 | +0 | +0 | 226464 | 227366 | 20.4 |
| STRESS_R1 | PASS | 19848 | 226956 | 226957 | +823 | +823 | 227426 | 227838 | 20.4 |
| STRESS_R2 | PASS | 20845 | 226956 | 226957 | +0 | +0 | 227342 | 227915 | 20.4 |

### Suite coverage inside `mt_default` (`isolview_stress`, both rounds `TOTAL FAILS: 0`)

| Suite | Workload | Round 1 | Round 2 |
|---|---|---|---|
| Suite 1 | Concurrent passthrough `/dev`, `/apex`, `/linkerconfig`, `/data/app` + `rewinddir` | `ops=63200`, `mode_zero=0`, `bad_eof=0` (539 ms) | `ops=63200`, `mode_zero=0`, `bad_eof=0` (589 ms) |
| Suite 2 | Concurrent `O_TMPFILE` + zero-len `iovec` + `mmap`/`msync` + `linkat` + 50× `NODE_GONE` tombstone reuse | `ops=800`, `leaks=0`, `fails=0`, `tomb_fails=0` (12456 ms) | `ops=800`, `leaks=0`, `fails=0`, `tomb_fails=0` (13415 ms) |
| Suite 3 | Concurrent `rename` / `RENAME_EXCHANGE` / `symlink` / `ioctl` + `readdir` | `mut_ops=7770`, `rd_entries=28936`, `fails=0` | `mut_ops=8125`, `rd_entries=29276`, `fails=0` |
| Suite 4 | Concurrent xattr storm + `/proc/<pid>` dying-PID RCU race | `xattr_ops=59073`, `proc_race_ops=849897` | `xattr_ops=53115`, `proc_race_ops=817733` |
| Suite 5 | `/proc/self/{exe,cwd,fd/0}` magic links + 600 short-lived PID churn | `spawned=600`, `walk_ops=660` (583 ms) | `spawned=600`, `walk_ops=720` (571 ms) |
| Suite 6 | `/proc/{stat,meminfo,uptime}` + `sysinfo` + `/sys` GPU utilization probe | `ops=2400`, `btime_bad=0` (111 ms) | `ops=2400`, `btime_bad=0` (90 ms) |

### Notes on `NODE_GONE` tombstone retention & full unmount

- In `fs/isolview/tree.c:iso_name_dead()`, unlinked `O_TMPFILE`+`linkat` files (`private_leaf == false`) and directories containing `NODE_GONE` children stay in their parent's rb-tree as `NODE_GONE` tombstones so name reuse remains coherent across base/delta layers. When Round 1 and Round 2 ran in *distinct* directories (`ivbm_stress_r1_20261223` vs `ivbm_stress_r2_20261223`), each unique subtree added an identical `+823` objects/nodes (`224487 → 225310 → 226133`); when Round 2 reused the *same* directory (`ivbm_stress_20261223`), delta was **exact `+0`**, proving zero transient `/proc/<pid>` or passthrough leak.
- `nlink_check` verified `O_TMPFILE` (`st_nlink=0`) → `linkat` (`1`) → `link` (`2`) → `drop_caches` (`2`) → `rename` overwrite (`1`) → `drop_caches` (`1`). Running `nlink_check` in a *new* directory left `+2` tombstones (`nlink_a` + dir); re-running in the same directory left **`+0`**.
- Full container unmount zero-return was verified prior to `#190` on `#188` (same `tree.c` reclaim logic): `live_objects` `225378 → 0`, `live_nodes` `225379 → 0`, `views 0`, `isolview_active 0`, zero `dmesg` warnings.
- `dmesg` audit after the stress start marker reported zero `isolview`, `SLUB`, `BUG:`, `Oops`, `KASAN`, or `lockdep` entries. Two unrelated `dhd_rpm_state_t` (`bcmdhd4398` Wi-Fi runtime PM) hung-task prints (`t=861s`, `t=1168s`) and `init: Untracked process` logs from Suite 5 child exits were observed.

## Reproducibility

Compiled patched copies of [probe.c](../2026-12-13/methods/probe.c), [steady.c](../2026-12-13/methods/steady.c) and [focus.c](../2026-12-13/methods/focus.c) (updating only `BASE`, holder PID `9652`, and `mnt_ns` `4026536960UL`) plus [stress.c](stress/stress.c) with `aarch64-linux-gnu-gcc -O2 -static -Wall` (`-pthread` for `stress.c`).

- Host-side benchmarks ran `data-{probe,steady,focus}` and `fuse-{probe,steady,focus}` from `/data/local/tmp/ivbm_bin_20261223`, calling `setns()` for view rounds and pinning CPU 4. Results were aggregated with the unmodified [analyze.py](../2026-12-13/methods/analyze.py).
- Stress binaries (`isolview_stress`, `nlink_check`) were temporarily staged inside the container view's `/data/local/tmp/ivbm_bin_20261223` via `busybox nsenter -t 9652 -m` (since host `/data/local/tmp` is isolated) and deleted immediately after completion.
