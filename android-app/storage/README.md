# IsolView external storage

English | [简体中文](README.zh-CN.md)

[Android manager](../README.md) · [Device setup](../../docs/integration.md) · [Licensing and third-party notices](../NOTICE)

`isolview-storage` gives each named view its own `/storage/emulated` mount. The current implementation targets Android user 0. Apps that access files by path read from and write to the view's storage backend. The host still provides system services, the media database, and Binder.

## Licensing

- The original `isolview-storage` code uses [AGPL-3.0-only](../LICENSE).
- Upstream fuser 0.22.0 code retains its [MIT license](vendor/fuser/LICENSE.md). Keep the original copyright and permission notices when redistributing it.
- BaoMaoCat licenses the added `ReplyEntry::entry_android_backing` method and `android_backing_lookup_wire` test in [reply.rs](vendor/fuser/src/reply.rs) under [AGPL-3.0-only](../LICENSE).

The modified fuser [manifest](vendor/fuser/Cargo.toml) uses `MIT AND AGPL-3.0-only`. Both licenses apply when distributing the combined copy. This notice leaves permissions already granted for earlier versions intact.

## Build

From this directory on Linux or WSL, use a toolchain that supports Rust 2024, the Android NDK, and cargo-ndk. The verified build used NDK 27.0.12077973, targeting arm64-v8a at API level 31. Set `ANDROID_NDK_HOME` to the NDK root. The first build requires network access or a local dependency cache.

```sh
rustup target add aarch64-linux-android
cargo test --locked
cargo clippy --locked --no-deps --target aarch64-linux-android -- -D warnings
cargo ndk -t arm64-v8a --platform 31 build --release --locked
cargo ndk -t arm64-v8a --platform 31 test --release --no-run --locked
```

To run the tests on a device, deploy the cross-compiled test binaries to a dedicated test device. The `--no-run` flag checks compilation only. Keep the vendored copy of `vendor/fuser` even if crates.io offers the same version. Its [reply.rs](vendor/fuser/src/reply.rs) provides the extended replies required for Android Backing.

## Device requirements and data layout

- Check `/dev/fuse` and `/sys/fs/fuse/features/fuse_bpf`. The latter should report `supported`. The backend requires F2FS casefolding, project quotas, ACLs, and compatible SELinux labels. You can enable casefolding in place only on an empty directory.
- The manager requires an executable at `/data/adb/isolview/isolview-storage`. The device administrator must deploy `target/aarch64-linux-android/release/isolview-storage` there. Only root may write to the directory and executable, and root must own both. Review the [storage rules](sepolicy.rule) and [base rules](../../sepolicy.rule) against the device policy. Older rules may lack the storage types.
- The manager invokes the `mount` subcommand in a private mount namespace with the fixed target `/mnt/.new/storage/emulated`. It passes the view name and package name/UID pairs. A worker takes over the FUSE session through a file descriptor. Use the manager to assemble and tear down views. Do not run the mount command directly at the host root.
- The backend resides at `/data/adb/isolview/views/<view-name>/emulated/0`. The runtime log is `/data/adb/isolview/storage.log`. The storage backend and the file view's delta layer use separate directories.
- `/data/adb/isolview/projects.v1` stores project ID mappings. The daemon tracks public directories per view. An app's data and media share one project, while cache and obb each have their own. The allocator draws IDs from `[0x70000000, 0x71000000)`, skipping registered projects and those with existing usage or quota limits. Check the ranges used by other allocators on the device as well.

## Upgrades and limitations

Stop the target apps and tear down the view first. Back up the original executable, project mappings, and entire backend, preserving ownership, labels, ACLs, and project attributes. If you see `offline migration required`, find a name collision, or discover that casefolding is missing, preserve the original tree and inspect the directories and quota accounting on an offline copy. Do not delete the mappings or clear the backend to suppress errors.

The kernel's Backing mechanism can handle operations on entries under authorized package directories directly. If the cache root is deleted and recreated directly at runtime, it may inherit the data project ID. The Android framework may also create or repair directories on the host on behalf of an app. Verify directories, project IDs, and default ACLs in both the view and the host. An API's return path alone cannot establish isolation.
