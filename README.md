# IsolView — Per-app filesystem views for Android

English | [简体中文](README.zh-CN.md)

IsolView is an experimental Android GKI filesystem that gives selected apps a read-only snapshot, a separate layer for writes, and per-view FUSE storage.

> **Build the components together.** The file view in `main` is based on development kernel #176. It works with the named-view manager and a standalone storage daemon. The [v0.1.0-preview release](https://github.com/BaoMaoCat/isolview/releases/tag/v0.1.0-preview) and run-101 measurements cover an older implementation. Do not mix the preview kernel or APK with the current sources.

[Build the kernel](patches/README.md) · [Build the manager](android-app/README.md) · [Build the daemon](android-app/storage/README.md) · [Assemble and verify a view](docs/integration.md)

## Before you start

- Use a dedicated test device and back up its data. This source preview is for kernel research and reproducing experiments. It requires a custom kernel and manual setup. Functional and performance testing has been limited to a Pixel 8 Pro with a specific 6.1 kernel configuration.
- **The APK does not include the storage daemon.** The repository ships the IsolView kernel sources, a complete integration patch for Linux 6.1.172, the Android manager, the Rust daemon, and snapshot and image tools.
- **Android services can still modify the host.** For example, after an app deletes its external cache directory inside a view, calling `getExternalCacheDir()` may recreate the directory on the host and change the project ID and default ACL of the host package directory. Use only disposable or recoverable data.
- The view and host share a kernel and may share a storage device. Separate paths for writes do not provide hardware or virtual machine isolation. Do not rely on IsolView to protect production data.
- The project focuses on filesystem views and write isolation. Bypassing detection or risk controls in third-party apps is outside its scope.

## How a view works

On Android GKI 6.1, IsolView combines a private mount namespace with the `isolview` filesystem. Each view can use three sources for the files an app sees.

| Layer | What the app sees |
| --- | --- |
| Read-only snapshot (`base`) | The capture table supplies metadata and a read-only EROFS image supplies file contents. By default, entries captured at T0 cannot be overwritten or renamed. |
| Writable layer (`delta`) | New files, directories, symbolic links, and directory metadata changes go to a separate directory, leaving the original host paths untouched for these operations. |
| Live forwarding (`forward` / `live`) | Policy selects host kernel objects for interfaces that need live data, including the process tree in `/proc` and selected `/sys` nodes. For namespace identity files such as `mountinfo`, `mounts`, and `mountstats`, the kernel intercepts reads by name and replays the view's data. |

```text
Zygote child calls setresuid()
   │  kernel/sys.c -> isolation_handle_setid()
   ▼
Match UID to a named view and enter its mount namespace
   │
   ▼
One isolview root instance can manage multiple logical regions
   ├── /storage/emulated       Separate FUSE mount with a per-view backend
   ├── NODE_BASE               Captured metadata and EROFS content by nid
   ├── NODE_DELTA and related  New entries and directory changes in the delta layer
   ├── FWD_LIVE / PERM / ALIAS Forward operations or permission checks by policy and mount options
   └── I rows and kernel hooks Replay mountinfo, mnt_id, statfs and UTS data for readers in the view
```

## Documentation

- [Architecture and implementation](docs/architecture.md)
- [Passthrough, aliases, and identity replay](docs/passthrough.md)
- [Integration and maintenance](docs/integration.md), including [when the device SELinux rules apply](docs/integration.md#selinux)
- [Performance and open questions](docs/benchmark.md) · [#190 file view, FUSE, and stress results](docs/benchmarks/2026-12-23/README.md) · [#176 file view and shared storage results](docs/benchmarks/2026-12-22/README.md) · [Historical run-101 data](docs/benchmarks/2026-12-14/)

## Repository layout

| Path | Contents |
| --- | --- |
| [android-app/](android-app/) | Android manager and unit tests |
| [android-app/storage/](android-app/storage/) | Standalone Rust project, storage policy, and modified fuser |
| [docs/](docs/) | Design, integration instructions, and benchmarks for 6.1.172 |
| [fs/isolview/](fs/isolview/) | Filesystem, region forwarding, dynamic content, and space accounting |
| [kernel/](kernel/) | UID handling, the `/proc/isolation/*` control interface, and mount namespace switching in `isolation*.c` |
| [include/linux/](include/linux/) | Kernel headers `isolation.h`, `isolation_table.h`, and `isolation_carrier.h` |
| [patches/](patches/) | Full integration patch for 6.1.172 and instructions |
| [tools/](tools/) | Snapshot capture (`snapcopy`), EROFS image creation (`mkimg`), and policy checks |
| [sepolicy.rule](sepolicy.rule) | SELinux module rules from the test device |
| [LICENSE](LICENSE) | GPL-2.0-only for the kernel components and tools |
| [NOTICE](NOTICE) | Third-party components and files changed by the patch |

## Kernel development history

The [kernel-history branch](https://github.com/BaoMaoCat/isolview/tree/kernel-history) preserves [21 commits](https://github.com/BaoMaoCat/isolview/commits/kernel-history/) showing how the filesystem, kernel control interface, and integration patch evolved. Its history is independent of `main`. It contains only the isolation sources, configuration, and integration patch. For a current build, follow the [patch and build instructions on main](patches/README.md).

## Licensing

Copyright (C) 2026 BaoMaoCat.

| Component | License |
| --- | --- |
| Original kernel code, patches, and tools | [GPL-2.0-only](LICENSE) |
| Original manager, storage daemon, and test code under `android-app/` | [AGPL-3.0-only](android-app/LICENSE) |
| Upstream fuser 0.22.0 code | [MIT](android-app/storage/vendor/fuser/LICENSE.md) |
| [IsolView’s Android Backing reply method and test](android-app/storage/README.md#licensing) | [AGPL-3.0-only](android-app/LICENSE) |

Third-party components retain their original licenses. Kyant's liquid glass components and adaptations remain under Apache-2.0. See the [manager notice](android-app/NOTICE) and [repository notice](NOTICE).

## Disclaimer

IsolView is provided **as is**, without express or implied warranties, including merchantability, fitness for a particular purpose, stability, or data security. Kernel changes, flashing, and filesystem experiments can cause data loss, crashes, or boot failure.

Users are responsible for complying with applicable laws and platform rules when using, modifying, or distributing this project. The author accepts no responsibility for actions taken by users or third parties based on this code or for their consequences. This disclaimer adds no restrictions to the rights granted by the licenses.
