# File view benchmarks for kernel #176 · 2026-12-22

English | [简体中文](README.zh-CN.md)

We ran the [published benchmark suite](../2026-12-13/methods/) on a Pixel 8 Pro with development kernel 6.1.172 #176 and the existing `mt_default` view. A single process ran as root on CPU 4. We did not flash the device. The SHA-256 digest of the running `isolview-storage` binary was `c8ca357701b5635b539d06c1314ff8185bbc253ad255be53f529fa7f8b4ce7be`, which differs from the local rebuild. These results apply only to this device configuration.

- For each path, the host and view alternated first place across 8 pairs in phase `r` and 10 in phase `s`. Phase `s` added 250 ms of CPU warm-up per round. Both phases used warm caches. Each suite recorded 1,534,000 timed operations excluding timer controls but including repeated system tests and expected errors, plus 19,200 operations in a separate filename test. We did not test ordinary app identities, cold caches, concurrency or sustained workloads.
- Latencies are medians of per-round percentiles in microseconds. The ratio is the median of view p50 divided by host p50 for each pair. The last column counts pairs in which the view was slower. `SIZE` means the calls returned different amounts of data. `ENOENT` indicates an expected missing path. Its ratio compares lookup misses only. Failed calls do not count toward successful throughput. Each directory test makes one `getdents64` call, so it cannot measure a full traversal.
- Each raw CSV row records one result for one round. `runs.log` records execution order, isolation markers, temperature and thermal status at the end of each pair. The first host trial emitted its marker on stderr. After correcting the collector, we restarted at pair 1 and excluded the trial.

## Key findings

- In `/data/local/tmp`, opening and closing a file after warm-up took 17.863 µs, up from 3.988 µs on #101. The paired ratio rose from 1.849× to 8.000×. A 4 KiB positional read on an open file took about 1.07 times as long as on the host. The next step is to time path resolution, backend open and close separately.
- In `Download`, repeated `stat` calls and 4 KiB positional writes after warm-up took 268.171 and 51.431 times as long as on the host, respectively. The ratios for open/close and a 4 KiB create/write/delete cycle were 0.416 and 0.389. Operations on the `user.ivbench` attribute returned errno 95 on both sides. Single directory reads returned different amounts of data, so these results cannot establish full traversal speed.
- On both paths, median latency for create/write/delete cycles reusing one filename in the view differed by less than 1% between the first and last 3 batches. We saw no clear cumulative slowdown in this run. Sustained workloads still need testing.
- Both sides passed the final marker checks. We removed the temporary directories and confirmed that the digests of `config`, `views` and `status` under `/proc/isolation` matched their initial values.

## File view · /data/local/tmp

[summary.csv](data/summary.csv) · [raw.csv](data/raw.csv) · [focus.csv](data/focus.csv) · [focus.log](data/focus.log) · [runs.log](data/runs.log)

The battery reported 9.8–9.9 °C. Thermal status was 0.

### Phase s · 10 pairs

Of 33 successful tests with matching return sizes, 24 were slower in the view in every pair.

| Test | Status | Host p50 | View p50 | Ratio | Host p99 | View p99 | Pairs with slower view |
|---|---|---:|---:|---:|---:|---:|---:|
| system_stat | OK | 0.936 | 3.418 | 3.652× | 0.977 | 3.499 | 10 |
| system_access | OK | 1.099 | 1.709 | 1.555× | 1.180 | 1.790 | 10 |
| system_read4K | OK | 2.889 | 3.987 | 1.409× | 5.351 | 6.327 | 10 |
| system_read64K | OK | 6.327 | 8.076 | 1.281× | 9.948 | 12.634 | 10 |
| system_attr | OK | 1.180 | 1.708 | 1.448× | 1.221 | 1.750 | 10 |
| system_dir | OK | 5.574 | 4.984 | 0.887× | 10.193 | 8.159 | 2 |
| sys_dir | OK | 5.493 | 8.646 | 1.561× | 7.812 | 12.756 | 10 |
| proc_stat | OK | 1.017 | 2.727 | 2.701× | 1.058 | 2.808 | 10 |
| proc_read | SIZE | 2.645 | 2.442 | — | 4.150 | 4.293 | — |
| proc_live | SIZE | 3.662 | 3.215 | — | 5.920 | 5.250 | — |
| deep_stat | OK | 2.035 | 4.435 | 2.190× | 2.076 | 4.537 | 10 |
| deep_read | SIZE | 4.577 | 4.476 | — | 8.483 | 5.901 | — |
| sys_link | OK | 1.506 | 1.790 | 1.189× | 1.627 | 1.872 | 10 |
| data_statfs | OK | 0.733 | 4.476 | 6.106× | 0.814 | 4.598 | 10 |
| storage_stat | OK | 0.814 | 2.930 | 3.600× | 0.814 | 3.011 | 10 |
| data_stat | OK | 1.384 | 3.581 | 2.574× | 1.465 | 3.682 | 10 |
| data_read4K | OK | 2.787 | 19.044 | 6.961× | 4.293 | 32.735 | 10 |
| data_dir64 | OK | 26.733 | 19.185 | 0.722× | 35.726 | 38.859 | 0 |
| data_open | OK | 2.238 | 17.863 | 8.000× | 3.479 | 23.865 | 10 |
| data_random4K | OK | 0.773 | 0.814 | 1.053× | 1.750 | 1.831 | 6 |
| data_seq1M | OK | 153.727 | 162.435 | 1.010× | 200.419 | 198.466 | 5 |
| data_pread4K | OK | 0.570 | 0.610 | 1.070× | 0.611 | 0.651 | 6 |
| data_pread1M | OK | 71.899 | 77.046 | 1.012× | 89.376 | 96.029 | 5 |
| data_mmap4K | OK | 5.391 | 5.676 | 1.022× | 8.911 | 9.623 | 7 |
| data_mmap1M | OK | 63.721 | 64.249 | 1.013× | 82.133 | 85.246 | 7 |
| miss_stat | ENOENT | 1.139 | 1.810 | 1.572× | 1.221 | 1.872 | 10 |
| miss_open | ENOENT | 1.506 | 2.259 | 1.486× | 2.747 | 3.072 | 10 |
| data_pwrite4K | OK | 0.976 | 1.221 | 1.251× | 1.058 | 1.323 | 10 |
| data_pwrite1M | OK | 95.052 | 103.149 | 1.090× | 129.293 | 129.781 | 10 |
| data_sync4K | OK | 86.344 | 118.448 | 1.382× | 399.983 | 934.692 | 7 |
| data_create4K | OK | 40.405 | 111.918 | 2.727× | 66.569 | 156.434 | 10 |
| data_mkdir | OK | 21.851 | 90.332 | 4.118× | 31.108 | 115.540 | 10 |
| data_rename2 | OK | 14.995 | 53.121 | 3.528× | 29.032 | 80.505 | 10 |
| data_setx | OK | 2.156 | 2.889 | 1.340× | 2.258 | 2.991 | 10 |
| data_getx | OK | 1.750 | 2.441 | 1.372× | 1.871 | 2.483 | 10 |
| data_mix | OK | 56.478 | 169.535 | 2.991× | 84.799 | 209.880 | 10 |
| data_create1M | OK | 427.613 | 498.474 | 1.166× | 476.217 | 561.625 | 10 |
| data_append | OK | 2.360 | 2.645 | 1.121× | 8.444 | 8.668 | 10 |

### Phase r · 8 pairs

Of 28 successful tests with matching return sizes, 13 were slower in the view in every pair.

| Test | Status | Host p50 | View p50 | Ratio | Host p99 | View p99 | Pairs with slower view |
|---|---|---:|---:|---:|---:|---:|---:|
| system_stat | OK | 5.371 | 19.511 | 3.633× | 5.676 | 20.813 | 8 |
| system_access | OK | 4.455 | 5.656 | 1.255× | 5.168 | 7.120 | 8 |
| system_read4K | OK | 9.969 | 10.457 | 1.051× | 18.168 | 18.250 | 5 |
| system_read64K | OK | 16.297 | 17.558 | 1.073× | 25.899 | 27.404 | 6 |
| system_attr | OK | 2.685 | 3.112 | 1.169× | 2.848 | 3.703 | 8 |
| system_dir | OK | 11.271 | 8.809 | 0.754× | 18.026 | 13.184 | 1 |
| sys_dir | OK | 9.887 | 12.553 | 1.254× | 15.950 | 27.893 | 6 |
| proc_stat | OK | 1.729 | 3.580 | 2.086× | 1.872 | 3.662 | 8 |
| proc_read | SIZE | 4.232 | 3.092 | — | 8.138 | 7.019 | — |
| proc_live | SIZE | 5.432 | 3.906 | — | 11.068 | 7.345 | — |
| deep_stat | OK | 2.645 | 4.944 | 1.875× | 2.727 | 5.432 | 8 |
| deep_read | SIZE | 6.795 | 4.679 | — | 16.459 | 9.989 | — |
| sys_link | OK | 1.913 | 1.831 | 0.938× | 2.054 | 1.933 | 1 |
| data_statfs | OK | 0.976 | 4.619 | 4.724× | 1.058 | 5.534 | 8 |
| storage_stat | OK | 1.017 | 2.929 | 2.881× | 1.018 | 2.971 | 8 |
| data_stat | OK | 1.688 | 3.540 | 2.188× | 1.831 | 3.622 | 8 |
| data_read4K | OK | 3.195 | 18.453 | 5.916× | 4.904 | 33.630 | 8 |
| data_dir | SIZE | 4.313 | 3.703 | — | 5.575 | 5.330 | — |
| data_pread4K | OK | 0.610 | 0.570 | 0.934× | 0.651 | 0.611 | 1 |
| data_pread1M | OK | 79.264 | 75.297 | 0.939× | 109.233 | 101.808 | 3 |
| data_mmap4K | OK | 5.636 | 5.636 | 1.021× | 10.132 | 9.806 | 5 |
| data_mmap1M | OK | 62.622 | 62.093 | 0.995× | 75.643 | 78.023 | 4 |
| miss_stat | ENOENT | 1.139 | 1.770 | 1.563× | 1.221 | 1.831 | 8 |
| miss_open | ENOENT | 1.506 | 2.197 | 1.433× | 2.624 | 3.784 | 8 |
| data_pwrite4K | OK | 0.976 | 1.200 | 1.229× | 1.058 | 1.302 | 8 |
| data_pwrite1M | OK | 95.724 | 102.803 | 1.070× | 121.115 | 129.720 | 8 |
| data_sync4K | OK | 115.418 | 154.969 | 1.370× | 337.057 | 446.147 | 7 |
| data_create4K | OK | 94.462 | 130.432 | 1.370× | 190.470 | 433.086 | 8 |
| data_mkdir | OK | 33.122 | 90.433 | 2.708× | 67.240 | 114.013 | 8 |
| data_rename2 | OK | 17.538 | 52.572 | 2.972× | 31.148 | 81.584 | 7 |
| data_setx | OK | 2.360 | 2.889 | 1.224× | 2.503 | 2.971 | 6 |
| data_getx | OK | 1.913 | 2.421 | 1.266× | 2.055 | 2.483 | 7 |
| data_create1M | OK | 433.024 | 497.904 | 1.140× | 503.397 | 544.801 | 7 |
| data_append | OK | 2.360 | 2.645 | 1.121× | 5.493 | 7.487 | 7 |

### Filename reuse

The host ran first, then the view. Each naming strategy ran for 10 batches of 300 create/write/delete cycles with 4 KiB files. The order of the three strategies rotated. See `focus.log` for two additional checks of 300 cycles each.

| Naming strategy | Host p50 | View p50 | View, first 3 batches | View, last 3 batches |
|---|---:|---:|---:|---:|
| Same name | 35.828 | 108.968 | 108.277 | 109.008 |
| Rotate 32 names | 36.011 | 109.029 | 109.171 | 108.439 |
| Fresh name | 38.961 | 109.863 | 110.474 | 110.230 |

### Warmed-up results compared with [#101](../2026-12-14/run-101-view-summary.csv)

Host and device conditions varied between runs. This comparison covers only matching operations and round sizes. It cannot isolate the effect of a specific commit.

| Operation | #101 view p50 | #176 view p50 | #101 paired ratio | #176 paired ratio |
|---|---:|---:|---:|---:|
| system_stat | 1.424 | 3.418 | 1.458 | 3.652 |
| system_access | 1.505 | 1.709 | 1.321 | 1.555 |
| system_read4K | 2.909 | 3.987 | 1.137 | 1.409 |
| system_read64K | 6.816 | 8.076 | 1.073 | 1.281 |
| system_attr | 1.506 | 1.708 | 1.276 | 1.448 |
| system_dir | 5.391 | 4.984 | 1.069 | 0.887 |
| sys_dir | 5.412 | 8.646 | 1.064 | 1.561 |
| proc_stat | 1.465 | 2.727 | 1.501 | 2.701 |
| deep_stat | 2.320 | 4.435 | 1.163 | 2.190 |
| sys_link | 1.749 | 1.790 | 1.161 | 1.189 |
| data_statfs | 1.139 | 4.476 | 1.556 | 6.106 |
| storage_stat | 1.261 | 2.930 | 1.631 | 3.600 |
| data_stat | 1.994 | 3.581 | 1.485 | 2.574 |
| data_read4K | 4.659 | 19.044 | 1.674 | 6.961 |
| data_dir64 | 11.861 | 19.185 | 0.440 | 0.722 |
| data_open | 3.988 | 17.863 | 1.849 | 8.000 |
| data_random4K | 0.753 | 0.814 | 0.974 | 1.053 |
| data_seq1M | 158.610 | 162.435 | 0.965 | 1.010 |
| data_pread4K | 0.570 | 0.610 | 1.000 | 1.070 |
| data_pread1M | 86.751 | 77.046 | 1.010 | 1.012 |
| data_mmap4K | 5.290 | 5.676 | 0.996 | 1.022 |
| data_mmap1M | 69.275 | 64.249 | 0.887 | 1.013 |
| data_pwrite4K | 1.221 | 1.221 | 1.250 | 1.251 |
| data_pwrite1M | 104.309 | 103.149 | 1.072 | 1.090 |
| data_sync4K | 89.905 | 118.448 | 1.010 | 1.382 |
| data_create4K | 56.153 | 111.918 | 1.479 | 2.727 |
| data_mkdir | 36.234 | 90.332 | 1.725 | 4.118 |
| data_rename2 | 21.037 | 53.121 | 1.453 | 3.528 |
| data_setx | 3.092 | 2.889 | 1.434 | 1.340 |
| data_getx | 2.441 | 2.441 | 1.428 | 1.372 |
| data_mix | 82.703 | 169.535 | 1.508 | 2.991 |
| data_create1M | 446.940 | 498.474 | 0.991 | 1.166 |
| data_append | 2.747 | 2.645 | 1.108 | 1.121 |

## Shared storage · /storage/emulated/0/Download

[summary.csv](fuse/summary.csv) · [raw.csv](fuse/raw.csv) · [focus.csv](fuse/focus.csv) · [focus.log](fuse/focus.log) · [runs.log](fuse/runs.log)

The battery reported 9.9–12.0 °C. Thermal status was 0.

Only the working directory changed to `Download`. The original suite still tests `/data` for `data_statfs` and `/storage` for `storage_stat`. System results appear only in the CSV files. This path uses shared FUSE storage. The results do not measure the Backing path for package directories under `Android/data` or `obb`.

### Phase s · 10 pairs

Of 18 successful tests with matching return sizes, 6 were slower in the view in every pair.

| Test | Status | Host p50 | View p50 | Ratio | Host p99 | View p99 | Pairs with slower view |
|---|---|---:|---:|---:|---:|---:|---:|
| data_stat | OK | 1.567 | 421.021 | 268.171× | 1.628 | 489.889 | 10 |
| data_read4K | OK | 979.472 | 474.772 | 0.524× | 2573.160 | 574.422 | 0 |
| data_dir64 | SIZE | 3470.764 | 670.980 | — | 5730.815 | 769.612 | — |
| data_open | OK | 948.954 | 389.649 | 0.416× | 2579.712 | 467.651 | 0 |
| data_random4K | OK | 3.174 | 4.090 | 1.299× | 8.952 | 61.422 | 10 |
| data_seq1M | OK | 430.887 | 487.834 | 1.162× | 757.304 | 967.672 | 8 |
| data_pread4K | OK | 1.200 | 1.221 | 1.034× | 1.282 | 1.262 | 7 |
| data_pread1M | OK | 127.380 | 137.899 | 1.156× | 250.122 | 259.135 | 8 |
| data_mmap4K | OK | 9.948 | 11.352 | 1.058× | 23.479 | 24.618 | 7 |
| data_mmap1M | OK | 80.200 | 81.421 | 1.031× | 110.799 | 120.076 | 6 |
| miss_stat | ENOENT | 61.157 | 339.823 | 5.020× | 106.181 | 504.008 | 10 |
| miss_open | ENOENT | 59.998 | 343.303 | 5.597× | 98.612 | 402.995 | 10 |
| data_pwrite4K | OK | 1.099 | 59.876 | 51.431× | 1.180 | 88.074 | 10 |
| data_pwrite1M | OK | 100.159 | 413.900 | 4.201× | 142.334 | 669.352 | 10 |
| data_sync4K | OK | 561.483 | 585.896 | 0.858× | 3944.296 | 1227.275 | 4 |
| data_create4K | OK | 2927.409 | 1134.419 | 0.389× | 5560.242 | 1283.712 | 0 |
| data_mkdir | OK | 1643.758 | 842.692 | 0.521× | 3210.205 | 976.522 | 0 |
| data_rename2 | OK | 467.774 | 1639.709 | 3.534× | 1624.430 | 1927.755 | 10 |
| data_setx | EOPNOTSUPP | 1.831 | 338.155 | — | 1.913 | 404.826 | — |
| data_getx | EOPNOTSUPP | 1.668 | 336.670 | — | 1.729 | 411.499 | — |
| data_mix | OK | 4609.395 | 3048.258 | 0.666× | 7731.283 | 3303.589 | 1 |
| data_create1M | OK | 5254.863 | 2443.787 | 0.491× | 8557.597 | 6409.038 | 0 |
| data_append | OK | 10.559 | 41.199 | 4.251× | 30.334 | 96.721 | 10 |

### Phase r · 8 pairs

Of 14 successful tests with matching return sizes, 7 were slower in the view in every pair.

| Test | Status | Host p50 | View p50 | Ratio | Host p99 | View p99 | Pairs with slower view |
|---|---|---:|---:|---:|---:|---:|---:|
| data_stat | OK | 1.831 | 421.692 | 221.314× | 1.974 | 473.714 | 8 |
| data_read4K | OK | 948.019 | 457.296 | 0.488× | 3170.532 | 566.936 | 0 |
| data_dir | SIZE | 1228.149 | 366.882 | — | 3746.765 | 457.438 | — |
| data_pread4K | OK | 2.523 | 2.706 | 0.886× | 3.642 | 2.788 | 3 |
| data_pread1M | OK | 248.738 | 332.194 | 1.291× | 497.701 | 517.049 | 8 |
| data_mmap4K | OK | 13.793 | 14.627 | 1.052× | 29.236 | 30.029 | 7 |
| data_mmap1M | OK | 122.151 | 131.857 | 1.075× | 166.036 | 191.060 | 8 |
| miss_stat | ENOENT | 61.808 | 351.481 | 5.673× | 149.760 | 407.634 | 8 |
| miss_open | ENOENT | 59.834 | 352.925 | 5.952× | 97.290 | 403.687 | 8 |
| data_pwrite4K | OK | 1.098 | 61.258 | 55.766× | 1.180 | 93.526 | 8 |
| data_pwrite1M | OK | 100.260 | 509.685 | 5.171× | 134.969 | 678.447 | 8 |
| data_sync4K | OK | 665.487 | 633.443 | 0.958× | 3023.091 | 2581.828 | 2 |
| data_create4K | OK | 2626.139 | 1114.949 | 0.428× | 5145.874 | 1273.214 | 0 |
| data_mkdir | OK | 1693.400 | 851.583 | 0.497× | 2798.727 | 958.008 | 0 |
| data_rename2 | OK | 464.579 | 1664.652 | 3.596× | 2060.058 | 1798.340 | 8 |
| data_setx | EOPNOTSUPP | 1.790 | 350.199 | — | 1.872 | 399.454 | — |
| data_getx | EOPNOTSUPP | 1.628 | 347.636 | — | 1.709 | 398.010 | — |
| data_create1M | OK | 4050.110 | 2508.280 | 0.600× | 7060.689 | 6288.940 | 0 |
| data_append | OK | 10.681 | 41.422 | 3.932× | 30.436 | 86.446 | 8 |

### Filename reuse

The host ran first, then the view. Each naming strategy ran for 10 batches of 300 create/write/delete cycles with 4 KiB files. The order of the three strategies rotated. See `focus.log` for two additional checks of 300 cycles each.

| Naming strategy | Host p50 | View p50 | View, first 3 batches | View, last 3 batches |
|---|---:|---:|---:|---:|
| Same name | 2703.043 | 1154.846 | 1157.918 | 1158.365 |
| Rotate 32 names | 2628.907 | 1155.659 | 1154.663 | 1165.812 |
| Fresh name | 2797.567 | 1151.896 | 1150.106 | 1162.964 |

## Reproducing the measurements

Run the following commands in the build directory and the separate collection directories for each path, as appropriate. `src` is a copy with the path and namespace parameters replaced. `bin` is its output file. Set `b` to the temporary directory on the device host, `d` to `data` or `fuse`, `x` to `probe`, `steady` or `focus`, and `v` to 0 or 1. Set `methods` to the absolute path of the historical suite.

```sh
aarch64-linux-android35-clang -O2 -static -Wall -o "$bin" "$src"
adb push "$bin" "$b/$d-$x"
adb shell "chmod 700 $b/$d-$x"
adb shell "$b/$d-probe $v init"
adb shell "$b/$d-probe $v verify"
adb shell "$b/$d-$x $v run"
python "$methods/analyze.py"
adb shell "$b/$d-probe $v verify"
adb shell "$b/$d-probe $v clean"
```

Run these individual commands in the stages described below. Before analysis, put `analyze.py` in the collection directory or invoke it by absolute path.

Follow the [original procedure](../2026-12-13/commands.md) in separate directories. Compile copies of `probe.c`, `steady.c` and `focus.c` with NDK 27.0.12077973 using `aarch64-linux-android35-clang -O2 -static -Wall`. Replace only `BASE`, the namespace PID and the inode. Read the last two values from the device for each run. Place the probe marker in the host working directory before testing. External storage disallows direct execution, so launch both probe variants from the host's `/data/local/tmp`.

For each path, run `init` and `verify` on both sides, then issue `run` for `probe`, `steady` and `focus` in order. For odd-numbered pairs, start with the host in phase `r` and the view in phase `s`. Capture stdout and stderr for each round. Check CPU affinity, isolation markers, exit status and readback. Use the original `analyze.py` to summarize both sides in phases `r` and `s`. Run `verify` again, then `clean` the view followed by the host. Remove only files from this run.
