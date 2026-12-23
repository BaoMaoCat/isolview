# Filesystem benchmark results

English | [简体中文](benchmark.zh-CN.md)

[Project home](../README.md)

## 2026-12-22 · Performance issues to investigate in #176

The [full report and per-round data](benchmarks/2026-12-22/README.md) cover a Pixel 8 Pro running development kernel #176 and the daemon already on the device. Its hash differs from the binary rebuilt from public sources. The results below come from a single process running as root with warm caches and CPU warm-up. The causes remain unknown. Each ratio is the median of the view p50 divided by the host p50 across 10 pairs.

| Priority | Operation | View p50 | Paired ratio | Next step |
|---|---|---:|---:|---|
| P0 | Repeated stat in Download | 421.021 µs | 268.171× | Time path lookup and attribute queries separately |
| P0 | Positional write of 4 KiB in Download | 59.876 µs | 51.431× | Compare write sizes and synchronization methods |
| P1 | Open and close in /data/local/tmp | 17.863 µs | 8.000× | Time open, close and reads on an open file separately |
| P1 | Directory creation/removal and round-trip rename in /data/local/tmp | 90.33, 53.12 µs | 4.12×, 3.53× | Retest fixed and rotating names separately |

Record the kernel and daemon versions on retest. Keep paired host results and p99 values. Also test ordinary app identities, cold caches, concurrency, prolonged use and the Backing path for app-private directories on external storage. The historical results below provide context for comparisons across versions.

---

## 2026-12-14 · run-101 (Android 14 GKI, Linux 6.1.172)

[Paired host and view summary](benchmarks/2026-12-14/run-101-view-summary.csv) · [Separate host retest](benchmarks/2026-12-14/run-101-host-summary.csv) · [December 13 baseline](benchmarks/2026-12-13/summary.csv) · [Kernel patch at the time](https://github.com/BaoMaoCat/isolview/blob/e1564ef0f645f97500c9edc903dee26a455bd5ef/patches/README.md)

**Operations that reused file and directory names saw the largest latency reductions.** In phase `s`, view p50 fell from 576.396 µs to 56.153 µs for a 4 KiB create/write/delete cycle and from 213.095 µs to 36.235 µs for directory creation and removal. The view was still slower than the paired host in 8/10 and 10/10 pairs, respectively. The highest ratio for directory operations in a single pair was 5.23×.

### Comparison with December 13

The comparison includes only entries with the same name, phase and iteration count per round in both summaries. Percentage changes use view p50. Negative values indicate lower latency. Host timings also varied between runs, so the differences cannot be attributed entirely to any single code change.

| Operation (s) | Previous view p50 (µs) | New view p50 (µs) | Change | Previous paired ratio | New paired ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| `data_create4K` Create/write/delete with reused name 4 KiB | 576.396 | 56.153 | -90.3% | 12.549× | 1.479× |
| `data_mkdir` Create/remove directory with reused name | 213.095 | 36.235 | -83.0% | 8.898× | 1.725× |
| `data_open` Open and close | 6.369 | 3.988 | -37.4% | 2.701× | 1.849× |
| `data_read4K` Delta file open/read/close 4 KiB | 7.548 | 4.659 | -38.3% | 2.508× | 1.674× |
| `data_rename2` Rename out and back | 37.476 | 21.037 | -43.9% | 2.375× | 1.453× |
| `data_mix` Lookup, read, write, rename and delete | 92.895 | 82.703 | -11.0% | 1.573× | 1.508× |

### Reading the tables

- The paired host, view and ratio columns all come from the view summary. For each pair, divide view p50 by host p50, then take the median of those ratios. Dividing the two displayed p50 columns can yield a different result.
- The last two columns come from a separate host retest. The percentage change uses the paired host value (`previous_host_p50_us`) as its baseline and cannot estimate view overhead. For example, the host retest for a 4 KiB synchronous write in phase `s` took 20.60% less time, while the view was slower in 5/10 pairs.
- Phase `s` has 10 pairs and `r` has 8. Multiplying rounds by iterations per round and excluding timer controls gives 1,534,000 operations across both sides of the paired tests and 767,000 in the separate host retest. Latencies are in µs. See the CSV files for p95, means and ratio ranges.
- `SIZE` marks different return sizes. In both phases, `proc_read` returned 221 bytes on the host and 326 in the view. In phase `r`, `data_dir` returned 96 bytes on the host and 104 in the view. `ENOENT` marks a missing path. Both categories and timer controls are excluded from successful tests with matching return sizes.
- These measurements used the development kernel. We did not repeat them on the separate release build that excludes experimental F2FS changes. Only two summaries remain, without per-round records, dedicated filename reuse tests, temperatures or device logs. We cannot determine whether latency still increases across rounds when names are reused or assess ordinary apps, cold caches or concurrency. The environment details in the older report below apply only to December 13.

### Phase s · 10 pairs

Of 35 successful tests with matching return sizes, 20 were slower in the view in all 10 pairs. The paired ratio was 1.849× for opening and closing a file, 1.000× for a 4 KiB positional read (`pread`) on an open file and 0.440× for listing a directory with 64 entries.

| Operation | Pair status | Iterations per round | Host p50 | View p50 | Paired ratio | Pairs with slower view | Host p99 | View p99 | Host retest p50 | Retest change |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `timer` Timer overhead | Control | 3000 | 0.081 | 0.081 | 1.000× | 0/10 | 0.082 | 0.082 | 0.081 | +0.00% |
| `system_stat` System file stat | OK | 2000 | 0.977 | 1.424 | 1.458× | 10/10 | 1.018 | 1.505 | 0.977 | -0.05% |
| `system_access` System file access | OK | 2000 | 1.139 | 1.505 | 1.321× | 10/10 | 1.180 | 1.547 | 1.139 | +0.00% |
| `system_read4K` System file open/read/close 4 KiB | OK | 2000 | 2.604 | 2.910 | 1.137× | 8/10 | 5.148 | 5.107 | 2.706 | +3.92% |
| `system_read64K` System file open/read/close 64 KiB | OK | 1000 | 6.307 | 6.816 | 1.073× | 10/10 | 12.004 | 25.879 | 6.287 | -0.33% |
| `system_attr` System file label lookup | OK | 1500 | 1.180 | 1.506 | 1.276× | 10/10 | 1.262 | 1.607 | 1.180 | +0.00% |
| `system_dir` List /system | OK | 1000 | 5.025 | 5.391 | 1.069× | 9/10 | 6.490 | 7.609 | 5.046 | +0.41% |
| `sys_dir` List CPU directory | OK | 1000 | 5.087 | 5.412 | 1.064× | 10/10 | 6.673 | 6.775 | 5.209 | +2.40% |
| `proc_stat` /proc/version stat | OK | 1500 | 0.976 | 1.465 | 1.501× | 10/10 | 1.018 | 1.526 | 0.977 | +0.05% |
| `proc_read` Read /proc/version | SIZE | 1000 | 2.604 | 2.726 | 1.047× | 10/10 | 3.825 | 3.947 | 2.604 | +0.00% |
| `proc_live` Read /proc/uptime | OK | 1000 | 3.662 | 4.557 | 1.239× | 10/10 | 5.127 | 9.074 | 3.663 | +0.01% |
| `deep_stat` Deep sysfs stat | OK | 1500 | 1.994 | 2.320 | 1.163× | 10/10 | 2.076 | 2.401 | 2.034 | +2.01% |
| `deep_read` Deep sysfs read | OK | 1000 | 4.354 | 4.680 | 1.080× | 10/10 | 6.999 | 8.179 | 4.537 | +4.20% |
| `sys_link` Read battery symlink | OK | 1500 | 1.506 | 1.749 | 1.161× | 10/10 | 1.587 | 1.791 | 1.526 | +1.33% |
| `data_statfs` /data statfs | OK | 1000 | 0.732 | 1.139 | 1.556× | 10/10 | 0.773 | 1.200 | 0.733 | +0.14% |
| `storage_stat` /storage stat | OK | 1500 | 0.773 | 1.261 | 1.631× | 10/10 | 0.814 | 1.303 | 0.773 | +0.00% |
| `data_stat` Delta file stat | OK | 2000 | 1.343 | 1.994 | 1.485× | 10/10 | 1.424 | 2.096 | 1.383 | +2.98% |
| `data_read4K` Delta file open/read/close 4 KiB | OK | 1500 | 2.727 | 4.659 | 1.674× | 10/10 | 3.927 | 6.287 | 2.767 | +1.47% |
| `data_dir64` List 64 delta directory entries | OK | 1000 | 26.958 | 11.862 | 0.440× | 0/10 | 48.727 | 20.345 | 27.038 | +0.30% |
| `data_open` Open and close | OK | 2000 | 2.157 | 3.988 | 1.849× | 10/10 | 3.256 | 7.467 | 2.238 | +3.76% |
| `data_random4K` Random pread 4 KiB | OK | 3000 | 0.773 | 0.753 | 0.974× | 2/10 | 2.421 | 2.380 | 0.773 | +0.00% |
| `data_seq1M` Sequential 256 × 4 KiB | OK | 100 | 165.935 | 158.610 | 0.965× | 2/10 | 212.158 | 206.991 | 168.213 | +1.37% |
| `data_pread4K` pread 4 KiB | OK | 3000 | 0.570 | 0.570 | 1.000× | 1/10 | 0.611 | 0.570 | 0.570 | +0.00% |
| `data_pread1M` pread 1 MiB | OK | 120 | 88.440 | 86.751 | 1.010× | 6/10 | 128.357 | 113.485 | 85.449 | -3.38% |
| `data_mmap4K` mmap 4 KiB Touch page | OK | 1000 | 5.311 | 5.290 | 0.996× | 4/10 | 10.031 | 9.277 | 5.066 | -4.60% |
| `data_mmap1M` mmap 1 MiB Read each page | OK | 120 | 79.549 | 69.276 | 0.887× | 3/10 | 126.567 | 108.725 | 70.903 | -10.87% |
| `miss_stat` Missing file stat | ENOENT | 2000 | 1.139 | 1.811 | 1.600× | 10/10 | 1.180 | 1.913 | 1.139 | +0.00% |
| `miss_open` Missing file open | ENOENT | 2000 | 1.465 | 2.259 | 1.542× | 10/10 | 2.543 | 3.174 | 1.505 | +2.73% |
| `data_pwrite4K` pwrite 4 KiB | OK | 1500 | 0.977 | 1.221 | 1.250× | 10/10 | 1.058 | 1.384 | 0.977 | +0.00% |
| `data_pwrite1M` pwrite 1 MiB | OK | 100 | 97.555 | 104.310 | 1.072× | 9/10 | 158.732 | 142.375 | 98.450 | +0.92% |
| `data_sync4K` Write 4 KiB + fsync | OK | 100 | 93.425 | 89.905 | 1.010× | 5/10 | 328.838 | 241.069 | 74.178 | -20.60% |
| `data_create4K` Create/write/delete with reused name 4 KiB | OK | 1000 | 38.758 | 56.153 | 1.479× | 8/10 | 62.968 | 93.323 | 38.778 | +0.05% |
| `data_mkdir` Create/remove directory with reused name | OK | 500 | 20.996 | 36.235 | 1.725× | 10/10 | 35.787 | 61.015 | 22.542 | +7.36% |
| `data_rename2` Rename out and back | OK | 500 | 14.283 | 21.037 | 1.453× | 9/10 | 35.319 | 37.781 | 14.649 | +2.56% |
| `data_setx` Set user xattr | OK | 500 | 2.156 | 3.092 | 1.434× | 9/10 | 2.238 | 3.235 | 2.157 | +0.05% |
| `data_getx` Get user xattr | OK | 1000 | 1.709 | 2.441 | 1.428× | 10/10 | 1.811 | 2.544 | 1.729 | +1.17% |
| `data_mix` Lookup, read, write, rename and delete | OK | 500 | 55.522 | 82.703 | 1.508× | 10/10 | 83.781 | 123.311 | 55.746 | +0.40% |
| `data_create1M` Create/write/delete with reused name 1 MiB | OK | 60 | 462.057 | 446.940 | 0.991× | 4/10 | 518.840 | 535.095 | 458.110 | -0.85% |
| `data_append` Append 4 KiB | OK | 1000 | 2.482 | 2.747 | 1.108× | 10/10 | 20.223 | 12.309 | 2.462 | -0.81% |

<details>
<summary>Phase r · 8 pairs and separate host retest (expand all 35 tests)</summary>

| Operation | Pair status | Iterations per round | Host p50 | View p50 | Paired ratio | Pairs with slower view | Host p99 | View p99 | Host retest p50 | Retest change |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `timer` Timer overhead | Control | 3000 | 0.305 | 0.306 | 1.000× | 3/8 | 0.347 | 0.347 | 0.326 | +6.89% |
| `system_stat` System file stat | OK | 2000 | 5.310 | 7.019 | 1.456× | 7/8 | 5.677 | 8.484 | 5.433 | +2.31% |
| `system_access` System file access | OK | 2000 | 4.516 | 5.290 | 1.090× | 5/8 | 6.246 | 6.287 | 4.558 | +0.92% |
| `system_read4K` System file open/read/close 4 KiB | OK | 2000 | 8.871 | 8.566 | 0.982× | 3/8 | 14.710 | 12.390 | 10.112 | +14.00% |
| `system_read64K` System file open/read/close 64 KiB | OK | 1000 | 16.561 | 15.422 | 0.942× | 1/8 | 36.926 | 26.673 | 16.439 | -0.73% |
| `system_attr` System file label lookup | OK | 1500 | 2.645 | 2.991 | 1.139× | 7/8 | 2.910 | 3.520 | 2.746 | +3.84% |
| `system_dir` List /system | OK | 1000 | 10.865 | 10.173 | 0.924× | 1/8 | 15.523 | 13.082 | 10.234 | -5.80% |
| `sys_dir` List CPU directory | OK | 1000 | 9.562 | 9.115 | 0.967× | 2/8 | 13.265 | 12.166 | 9.644 | +0.85% |
| `proc_stat` /proc/version stat | OK | 1500 | 1.790 | 2.238 | 1.388× | 7/8 | 2.096 | 2.381 | 1.851 | +3.41% |
| `proc_read` Read /proc/version | SIZE | 1000 | 4.354 | 4.273 | 0.958× | 3/8 | 6.592 | 6.368 | 4.354 | -0.01% |
| `proc_live` Read /proc/uptime | OK | 1000 | 5.636 | 6.144 | 1.090× | 7/8 | 8.179 | 11.414 | 5.839 | +3.61% |
| `deep_stat` Deep sysfs stat | OK | 1500 | 2.666 | 3.093 | 1.154× | 8/8 | 4.355 | 3.276 | 2.645 | -0.77% |
| `deep_read` Deep sysfs read | OK | 1000 | 5.860 | 5.860 | 1.018× | 6/8 | 11.312 | 10.844 | 6.734 | +14.92% |
| `sys_link` Read battery symlink | OK | 1500 | 1.994 | 2.177 | 1.073× | 6/8 | 2.096 | 2.279 | 1.994 | +0.00% |
| `data_statfs` /data statfs | OK | 1000 | 1.017 | 1.384 | 1.418× | 8/8 | 1.099 | 1.485 | 0.997 | -1.97% |
| `storage_stat` /storage stat | OK | 1500 | 0.977 | 1.485 | 1.460× | 8/8 | 1.058 | 1.587 | 0.977 | +0.00% |
| `data_stat` Delta file stat | OK | 2000 | 1.710 | 2.299 | 1.349× | 8/8 | 1.852 | 2.442 | 1.750 | +2.37% |
| `data_read4K` Delta file open/read/close 4 KiB | OK | 1500 | 3.337 | 5.372 | 1.598× | 8/8 | 5.086 | 7.344 | 3.154 | -5.47% |
| `data_dir` List directory | SIZE | 1000 | 4.171 | 3.805 | 0.877× | 0/8 | 5.677 | 5.025 | 4.232 | +1.46% |
| `data_pread4K` pread 4 KiB | OK | 3000 | 0.651 | 0.570 | 0.876× | 0/8 | 0.652 | 0.672 | 0.611 | -6.22% |
| `data_pread1M` pread 1 MiB | OK | 120 | 79.468 | 76.681 | 0.958× | 2/8 | 121.094 | 101.339 | 89.824 | +13.03% |
| `data_mmap4K` mmap 4 KiB Touch page | OK | 1000 | 5.188 | 5.432 | 0.996× | 3/8 | 10.987 | 10.193 | 5.372 | +3.54% |
| `data_mmap1M` mmap 1 MiB Read each page | OK | 120 | 59.469 | 61.483 | 1.032× | 4/8 | 78.085 | 109.091 | 76.538 | +28.70% |
| `miss_stat` Missing file stat | ENOENT | 2000 | 1.139 | 1.791 | 1.582× | 8/8 | 1.180 | 1.974 | 1.139 | +0.00% |
| `miss_open` Missing file open | ENOENT | 2000 | 1.689 | 2.197 | 1.401× | 8/8 | 2.726 | 3.480 | 1.526 | -9.62% |
| `data_pwrite4K` pwrite 4 KiB | OK | 1500 | 0.977 | 1.180 | 1.208× | 8/8 | 1.119 | 1.323 | 0.977 | -0.05% |
| `data_pwrite1M` pwrite 1 MiB | OK | 100 | 99.244 | 103.089 | 1.036× | 7/8 | 129.354 | 129.863 | 113.851 | +14.72% |
| `data_sync4K` Write 4 KiB + fsync | OK | 100 | 192.302 | 181.966 | 1.089× | 4/8 | 487.060 | 465.027 | 149.598 | -22.21% |
| `data_create4K` Create/write/delete with reused name 4 KiB | OK | 1000 | 93.303 | 94.299 | 1.199× | 6/8 | 204.753 | 214.905 | 95.235 | +2.07% |
| `data_mkdir` Create/remove directory with reused name | OK | 500 | 29.358 | 38.920 | 1.343× | 5/8 | 56.092 | 62.480 | 31.087 | +5.89% |
| `data_rename2` Rename out and back | OK | 500 | 16.887 | 21.180 | 1.256× | 6/8 | 32.532 | 32.512 | 15.992 | -5.30% |
| `data_setx` Set user xattr | OK | 500 | 2.523 | 3.154 | 1.286× | 6/8 | 2.706 | 3.378 | 2.319 | -8.09% |
| `data_getx` Get user xattr | OK | 1000 | 1.933 | 2.462 | 1.317× | 6/8 | 2.137 | 2.889 | 1.831 | -5.25% |
| `data_create1M` Create/write/delete with reused name 1 MiB | OK | 60 | 456.319 | 445.537 | 0.978× | 4/8 | 608.175 | 534.160 | 450.907 | -1.19% |
| `data_append` Append 4 KiB | OK | 1000 | 2.462 | 2.848 | 1.147× | 7/8 | 10.458 | 10.519 | 2.442 | -0.81% |

</details>

---

## 2026-12-13 · Native filesystem comparison (historical baseline)

> **Environment** — Pixel 8 Pro · Android 17 · kernel `6.1.172` · ARM64 · single thread pinned to CPU 4 · UID 0.
> **Scope** — 18 pairs across 8 rounds with standard warm-up (`r`) and 10 rounds with an extra 250 ms of CPU warm-up (`s`), plus a filename reuse test (`focus`). The main test timed 1,534,000 operations excluding warm-up and timer controls. All thermal status samples were 0. Battery temperature ranged from 21.2–21.3 °C.
> **Data and reproduction materials** — [Summary](benchmarks/2026-12-13/summary.csv) · [Raw data](benchmarks/2026-12-13/raw.csv) · [Filename reuse data](benchmarks/2026-12-13/focus.csv) · [Visual report](benchmarks/2026-12-13/report.html) · [Command log](benchmarks/2026-12-13/commands.md) · [Probes and analysis scripts](benchmarks/2026-12-13/methods/)

### 1. Key findings

- **Reads and writes approached host latency when reusing file descriptors.** Random 4 KiB `pread` had a p50 of `0.773 µs` on both sides (`1.000×`). For 1 MiB operations, median paired ratios were `1.012×` for `pread`, `1.062×` for `pwrite` and `0.959×` for `mmap`. These page-cache reads and buffered writes do not measure sustained flash bandwidth.
- **Opening and closing files in the delta layer added fixed overhead.** Repeated `open+close` took `2.360 µs` on the host and `6.369 µs` in the view at p50 (`2.701×`). For `open+read 4 KiB+close`, the values were `3.011 µs` and `7.548 µs` (`2.508×`, about `4.54 µs` extra).
- **Listing a directory with 64 entries was faster in the view.** Both sides returned 1,584 bytes. View p50 was `12.085 µs` against `27.588 µs` on the host (`0.433×`). The view was faster in 10/10 pairs. This test covers a single `getdents64` call on a newly created directory.
- **Repeatedly creating and deleting a file under one name grew slower across rounds.** For a 4 KiB create/write/delete cycle at the same path, view p50 rose from `125.7 µs` in round 1 to `986.5 µs` in round 18. The host showed no such trend.
  - A separate directory test rotated three strategies over 10 consecutive batches of 300 operations each. In the view, **one fixed name** rose from `64.5 µs` to `126.9 µs`, **32 rotating names** stayed within `60.2–64.6 µs` and **a fresh name each time** stayed within `52.6–55.9 µs`. Switching to a fresh name in the same directory then took `70.4 µs`. Switching back immediately returned latency to `129.2 µs`. The results suggest a slowdown when reusing paths. The underlying kernel cause remains unknown.
- **`fsync` varied widely.** Paired ratios for a 4 KiB write followed by `fsync` ranged from `0.196×–4.321×`. The view was slower in only 3/10 pairs, but this does not establish a consistent advantage for durable writes.

### 2. Main results (second phase, 10 pairs with extra CPU warm-up, µs)

> Each latency column gives the median of per-round percentiles. The paired ratio is the median of `view p50 ÷ host p50` across rounds (`>1.000×` means the view was slower). Of 35 successful tests with matching return sizes, 21 were slower in the view in all 10 pairs. See [summary.csv](benchmarks/2026-12-13/summary.csv) and [report.html](benchmarks/2026-12-13/report.html) for the first 8 pairs with standard warm-up.

| Operation | Status | Iterations per round | Host p50 | View p50 | Paired ratio | Pairs with slower view | Host p99 | View p99 |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `timer` Timer overhead | Control | 3000 | 0.081 | 0.081 | 1.000× | 0/10 | 0.082 | 0.082 |
| `system_stat` System file stat | OK | 2000 | 0.977 | 1.465 | 1.499× | 10/10 | 1.058 | 1.506 |
| `system_access` System file access | OK | 2000 | 1.180 | 1.546 | 1.310× | 10/10 | 1.221 | 1.587 |
| `system_read4K` System file open/read/close 4 KiB | OK | 2000 | 3.215 | 3.743 | 1.183× | 10/10 | 5.554 | 6.246 |
| `system_read64K` System file open/read/close 64 KiB | OK | 1000 | 7.386 | 7.874 | 1.067× | 10/10 | 10.071 | 11.414 |
| `system_attr` System file label lookup | OK | 1500 | 1.180 | 1.546 | 1.310× | 10/10 | 1.262 | 1.628 |
| `system_dir` List /system | OK | 1000 | 5.208 | 5.575 | 1.082× | 8/10 | 7.711 | 9.908 |
| `sys_dir` List CPU directory | OK | 1000 | 5.452 | 5.616 | 1.030× | 9/10 | 8.687 | 7.813 |
| `proc_stat` /proc/version stat | OK | 1500 | 1.017 | 1.445 | 1.440× | 10/10 | 1.058 | 1.506 |
| `proc_read` Read /proc/version | SIZE | 1000 | 2.645 | 2.767 | 1.046× | 9/10 | 4.273 | 4.110 |
| `proc_live` Read /proc/uptime | OK | 1000 | 3.765 | 4.680 | 1.242× | 10/10 | 5.452 | 6.734 |
| `deep_stat` Deep sysfs stat | OK | 1500 | 2.075 | 2.400 | 1.155× | 10/10 | 2.136 | 2.483 |
| `deep_read` Deep sysfs read | OK | 1000 | 4.618 | 4.822 | 1.060× | 10/10 | 7.772 | 7.651 |
| `sys_link` Read battery symlink | OK | 1500 | 1.567 | 1.770 | 1.130× | 10/10 | 1.628 | 1.831 |
| `data_statfs` /data statfs | OK | 1000 | 0.814 | 1.180 | 1.450× | 10/10 | 0.855 | 1.261 |
| `storage_stat` /storage stat | OK | 1500 | 0.855 | 1.262 | 1.476× | 10/10 | 0.896 | 1.343 |
| `data_stat` Delta file stat | OK | 2000 | 1.424 | 2.055 | 1.443× | 10/10 | 1.465 | 2.198 |
| `data_read4K` Delta file open/read/close 4 KiB | OK | 1500 | 3.011 | 7.548 | **2.508×** | 10/10 | 4.598 | 9.054 |
| `data_dir64` List 64 delta directory entries | OK | 1000 | 27.588 | 12.085 | **0.433×** | 0/10 | 45.227 | 15.727 |
| `data_open` Open and close | OK | 2000 | 2.360 | 6.369 | **2.701×** | 10/10 | 3.215 | 10.194 |
| `data_random4K` Random pread 4 KiB | OK | 3000 | 0.773 | 0.773 | 1.000× | 0/10 | 1.790 | 1.892 |
| `data_seq1M` Sequential 256 × 4 KiB | OK | 100 | 164.165 | 162.395 | 0.987× | 2/10 | 198.914 | 194.804 |
| `data_pread4K` pread 4 KiB | OK | 3000 | 0.570 | 0.569 | 0.998× | 0/10 | 0.610 | 0.570 |
| `data_pread1M` pread 1 MiB | OK | 120 | 79.305 | 79.529 | 1.012× | 7/10 | 99.528 | 99.854 |
| `data_mmap4K` mmap 4 KiB Touch page | OK | 1000 | 5.737 | 5.961 | 1.028× | 7/10 | 9.867 | 10.356 |
| `data_mmap1M` mmap 1 MiB Read each page | OK | 120 | 64.962 | 62.236 | 0.959× | 3/10 | 88.623 | 80.587 |
| `miss_stat` Missing file stat | ENOENT | 2000 | 1.220 | 1.913 | 1.568× | 10/10 | 1.262 | 2.076 |
| `miss_open` Missing file open | ENOENT | 2000 | 1.628 | 2.442 | 1.469× | 10/10 | 2.848 | 3.113 |
| `data_pwrite4K` pwrite 4 KiB | OK | 1500 | 0.997 | 1.180 | 1.201× | 10/10 | 1.058 | 1.302 |
| `data_pwrite1M` pwrite 1 MiB | OK | 100 | 97.412 | 103.129 | 1.062× | 10/10 | 130.331 | 134.156 |
| `data_sync4K` Write 4 KiB + fsync | OK | 100 | 285.706 | 213.624 | 0.859× | 3/10 | 723.918 | 528.016 |
| `data_create4K` Create/write/delete with reused name 4 KiB | OK | 1000 | 43.742 | 576.396 | **12.549×** | 10/10 | 68.420 | 653.971 |
| `data_mkdir` Create/remove directory with reused name | OK | 500 | 24.028 | 213.095 | **8.898×** | 10/10 | 32.959 | 256.877 |
| `data_rename2` Rename out and back | OK | 500 | 15.381 | 37.476 | **2.375×** | 9/10 | 21.322 | 55.380 |
| `data_setx` Set user xattr | OK | 500 | 2.238 | 3.215 | 1.445× | 9/10 | 2.320 | 3.337 |
| `data_getx` Get user xattr | OK | 1000 | 1.790 | 2.482 | 1.398× | 9/10 | 1.872 | 2.604 |
| `data_mix` Lookup, read, write, rename and delete | OK | 500 | 57.862 | 92.895 | **1.573×** | 10/10 | 86.324 | 126.933 |
| `data_create1M` Create/write/delete with reused name 1 MiB | OK | 60 | 428.142 | 475.301 | 1.111× | 9/10 | 472.087 | 520.508 |
| `data_append` Append 4 KiB | OK | 1000 | 2.401 | 2.666 | 1.110× | 10/10 | 10.010 | 14.364 |

### 3. Scope and limitations

- Both sides used the same logical working directory (`/data/local/tmp/ivbm_01a26d08`) and alternated which side ran first. Each round checked that each side could see only its own marker. The host read 220 bytes and the view read 326 bytes in `proc_read`, marked separately as `SIZE`.
- The second phase reused the working directory from the first. The high ratios for `data_create4K` and `data_mkdir` include cumulative effects across rounds and cannot be generalized to all file creation workloads.
- This run measured native system calls as UID 0. It did not cover ordinary app domains, cold starts, cache eviction, concurrent loads, initial copy-up or deletion of existing snapshot files. The host also ran the modified kernel, so the results cannot measure overhead relative to the stock kernel.
