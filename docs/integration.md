# Assembling and maintaining a test view

English | [简体中文](integration.zh-CN.md)

[Project home](../README.md)

> This guide describes the assembly and validation steps used in the test environment. The [Android manager](../android-app/README.md) can edit plans, assemble views, and read kernel status. The repository does not include the earlier app-domain probes. Use a dedicated test device. Do not rely on this setup to protect real data.

---

## 1. Prerequisites

You can build the manager independently. Assembling a view requires root access on the device, matching kernel interfaces, and the data described below. Installing the APK does not flash the kernel or create snapshots.

- **Kernel integration.** Use an Android 6.1 kernel tree compatible with the [full 6.1.172 patch](../patches/README.md). The patch includes the changes to `gki_defconfig`, `fs/Kconfig`, `fs/Makefile`, and `kernel/Makefile` and exports `erofs_iget`. The project supplies no universal flashing or module installation script.
- **Userspace data.** Prepare node tables for the root and selected regions, corresponding EROFS images, view-specific delta directories, mount tables, and passthrough policies. One root instance can load multiple regions, so the number of node tables can differ from the number of mounts.
- **Independent storage.** Build and deploy the daemon first using the [Rust project instructions](../android-app/storage/README.md). Before starting a named view, check the storage executable, policy, filesystem capabilities, and target package UID. The earlier preview APK does not perform these steps.

<a id="selinux"></a>

### Device SELinux rules

The repository's top-level [sepolicy.rule](../sepolicy.rule) preserves an early snapshot of the rules used on the Pixel 8 Pro. For the new storage backend, separately review the `isolview_storage_file` type and permissions in [storage/sepolicy.rule](../android-app/storage/sepolicy.rule). If that type already exists, compare the existing rules first to avoid a duplicate declaration. Building the kernel does not load either file.

The top-level policy declares the delta file type `mt_delta_file` and grants access to specific app domains, `ksu`, and `fuse`. Some rules also reference `adb_data_file` and `app_data_file`. **These permissions apply by SELinux domain and type and may extend beyond the apps selected for the view.** On another device, check its domains, file labels, and actual access requirements before applying any rules. Avoid applying the entire file unchanged.

The `tools/serve_policy.tsv` file described below generates the filesystem passthrough list. It is maintained separately from SELinux access control.

---

## 2. Assembly workflow

1. **Capture data and build images**
   - Use [tools/snapcopy.c](../tools/snapcopy.c) to capture metadata and the original contents of identity files. Prepare the image source directory from the captured table and supplementary lists. When rebuilding an image, collect files such as `mounts` directly from the device again. Do not synthesize them from `mountinfo`.
   - Use [tools/mkimg.c](../tools/mkimg.c), which invokes `mkfs.erofs`, to create read-only EROFS images. Verify that each image `nid` matches the value written back to the node table.
2. **Generate and validate the passthrough list**
   - Treat [tools/serve_policy.tsv](../tools/serve_policy.tsv) as the authoritative policy. Generate `serve_list` with [tools/t132_wl_gen.sh](../tools/t132_wl_gen.sh) and use [tools/wl_check.py](../tools/wl_check.py) to check the policy table against `snapcopy.c`.
3. **Prepare and register the namespace**
   - The current manager defines named views through `/proc/isolation/views` and checks that their write layers do not overlap. It assembles the root instance, regions, required bind mounts, and independent external storage in a private namespace. It checks package directories before binding UIDs. See [NamedAssembly.kt](../android-app/app/src/main/java/com/isolview/manager/NamedAssembly.kt) and [PlanExecutor.kt](../android-app/app/src/main/java/com/isolview/manager/PlanExecutor.kt) for the control flow.
   - The global `ns` and `config` workflow on older kernels cannot manage named views. Do not mix the two configuration methods on the same device.
   - Repeat assembly and registration after each reboot. At runtime, use the read-only `/proc/isolation/status` and `/proc/isolation/events` interfaces to monitor mounted instances and view entry events.

---

## 3. Validation and interpretation

- **System services.** Even when the view backend handles file I/O, the Android framework can still ask the host's vold to modify directories. Check both host and view metadata when testing a package. In tests with a missing external cache directory, the host created a directory and changed the project ID and default ACL.
- **Reader namespace.** When checking `mountinfo`, `mnt_id`, `statfs`, or `uname`, establish whether the observer runs in the view or host mount namespace. A device number or successful app launch alone cannot establish isolation.
- **Path comparisons.** Distinguish paths missing from the view (`GAP`), paths missing from the host (`REV`), failures on both sides (`DEAD`), and mode differences (`MODE`). Compare `errno` when both calls fail. For symbolic links, compare `readlink` targets, return codes, and the results of following the links.
- **Write isolation.** Reading data back inside the view is only one check. Verify that the data reached the `delta` directory on disk and that the original host path remained unchanged.
- **Policy changes.** After editing [tools/serve_policy.tsv](../tools/serve_policy.tsv), regenerate the list and reassemble the namespace. Running instances do not reload `servelist` automatically.
- **Performance retests.** See [Benchmarks](benchmark.md) for sampling and round selection in the native filesystem baseline on 6.1.172.
