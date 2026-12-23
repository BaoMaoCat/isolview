# IsolView 外部存储

[English](README.md) | 简体中文

[管理端](../README.zh-CN.md) · [设备装配](../../docs/integration.zh-CN.md) · [许可与第三方声明](../NOTICE)

`isolview-storage` 为命名视图提供独立的 `/storage/emulated` 挂载。当前实现针对 Android 用户 0。应用通过文件路径读写视图后端。系统服务、媒体数据库和 Binder 仍由宿主提供。

## 许可范围

- `isolview-storage` 自有代码采用 [AGPL-3.0-only](../LICENSE)。
- 随附的 fuser 0.22.0 上游代码继续适用 [MIT 许可](vendor/fuser/LICENSE.md)。分发时请保留原作者的版权声明及许可全文。
- BaoMaoCat 在 [reply.rs](vendor/fuser/src/reply.rs) 中新增的 `ReplyEntry::entry_android_backing` 方法和 `android_backing_lookup_wire` 测试采用 [AGPL-3.0-only](../LICENSE)。

修改版 fuser 的 [Cargo.toml](vendor/fuser/Cargo.toml) 使用 `MIT AND AGPL-3.0-only`。分发包含这两部分的版本时须同时遵守两份许可，不能任选其一。本次声明保留此前版本已授予的许可。

## 构建

在 Linux 或 WSL 下进入本目录，使用支持 Rust 2024 的工具链、Android NDK 和 cargo-ndk。验证环境使用 NDK 27.0.12077973，目标为 arm64-v8a，平台级别 31。设置 `ANDROID_NDK_HOME` 指向 NDK 根目录。首次构建需有网络或本地依赖缓存。

```sh
rustup target add aarch64-linux-android
cargo test --locked
cargo clippy --locked --no-deps --target aarch64-linux-android -- -D warnings
cargo ndk -t arm64-v8a --platform 31 build --release --locked
cargo ndk -t arm64-v8a --platform 31 test --release --no-run --locked
```

要执行设备测试，还需将交叉编译的测试程序部署到专用测试机。`--no-run` 只验证编译。不要将 `vendor/fuser` 直接换成 crates.io 的同版本包，[reply.rs](vendor/fuser/src/reply.rs) 提供 Android Backing 所需的扩展回复。

## 设备条件和数据布局

- 核对 `/dev/fuse` 和 `/sys/fs/fuse/features/fuse_bpf`。后者应返回 `supported`。后端需要 F2FS Casefold、项目配额、ACL 和兼容的 SELinux 标签。只有空目录可以原地启用 Casefold。
- 管理端要求 `/data/adb/isolview/isolview-storage` 可执行。由设备管理员把 `target/aarch64-linux-android/release/isolview-storage` 部署到该位置，目录与程序由 root 持有且仅 root 可写。按设备策略审查 [存储规则](sepolicy.rule) 和[基础规则](../../sepolicy.rule)，不要假定旧版规则已包含存储类型。
- 管理端在私有命名空间调用 `mount` 子命令，目标固定为 `/mnt/.new/storage/emulated`，传入视图名和包名、UID 对。工作进程通过文件描述符接管 FUSE 会话。请使用管理端装配和拆卸，不要直接在宿主根目录运行挂载命令。
- 后端位于 `/data/adb/isolview/views/<视图名>/emulated/0`。运行日志为 `/data/adb/isolview/storage.log`。视图后端和文件视图 delta 是不同目录。
- `/data/adb/isolview/projects.v1` 保存项目编号映射。公共目录按视图记账，应用的 data 和 media 共用数据项目，cache 和 obb 各自独立。项目编号从区间 `[0x70000000, 0x71000000)` 分配，跳过已登记或已有使用量、限额的项目。应同时核对设备上其他分配器的编号范围。

## 升级与限制

先停止目标应用并拆卸视图，备份原程序、项目映射及完整后端，保留所有权、标签、ACL 和项目属性。出现 `offline migration required`、已有同名冲突或 Casefold 缺失时，先保留原树，在离线副本上核对目录与记账。不要删除映射或清空后端来消除错误。

在已授权的包目录下，内核 Backing 可直接处理子项操作。运行期删除并直接重建 cache 根目录时，它可能继承 data 项目。Framework 代办目录创建或修复还可能落到宿主。测试应同时检查视图和宿主的目录、Project ID 与默认 ACL，不能仅凭 API 返回路径判定隔离成功。
