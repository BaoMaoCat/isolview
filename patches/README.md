# 补丁说明与应用方式

[返回项目首页](../README.md) · [实验装配参考](../docs/integration.md)

---

## 1. Android 14 GKI · Linux 6.1.172 · ARM64 完整集成补丁

[isolview-6.1.172.patch](isolview-6.1.172.patch) 包含 2026-12-14 开发内核 `#101` 的隔离代码。更新后的 `v0.1.0-preview` 镜像使用本补丁构建。使用早期预览镜像的用户请按 Release 中的 SHA-256 区分版本。应用补丁前，请自行准备以下版本的 Android Common Kernel 源码。

| 项目 | 适用内核基线 |
| --- | --- |
| 上游仓库 | [Android Common Kernel](https://android.googlesource.com/kernel/common) |
| GKI 分支 | `android14-6.1-2026-06` |
| 基线提交 | `492b7ab4e83995a332fe7f78defc0e98fe78840b` |
| 基线提交标题 | `ANDROID: fuse-bpf: fix ERR_PTR fput crash and ref leaks in lookup paths` |
| 内核版本 | `6.1.172`（`VERSION=6`、`PATCHLEVEL=1`、`SUBLEVEL=172`，`EXTRAVERSION` 为空） |
| 架构与配置 | `ARCH=arm64`，补丁在 `arch/arm64/configs/gki_defconfig` 中启用 `CONFIG_ISOLVIEW=y` |
| 编译工具链 | Clang 17.0.2、LLD 17.0.2 |

镜像文件名中的 `android14` 指 GKI 内核基线。设备运行的 Android 版本和 `uname -r` 显示的版本号都不足以确定源码是否匹配。分支可能更新，请以完整提交号为准。上表依据本地构建记录整理，尚未在线确认该提交的可下载性。

补丁共涉及 **30 个文件**（`+9215 / -17` 行），应用后无需再手工复制本仓库中的内核源码文件：

- **15 个新增独立文件**：`fs/isolview/`（10 个文件）、`include/linux/isolation*.h`（3 个文件）、`kernel/isolation*.c`（2 个文件）。
- **15 个既有内核文件改动**：
  - 构建与配置：`arch/arm64/configs/gki_defconfig`、`fs/Kconfig`、`fs/Makefile`、`kernel/Makefile`
  - 文件系统接入：`fs/erofs/inode.c`（导出 `erofs_iget`）、`fs/f2fs/dir.c`（`O_TMPFILE` 首次链接元数据/加密上下文持久化）
  - 命名空间、进程与身份面：`fs/namespace.c`、`fs/proc/fd.c`、`fs/proc/task_mmu.c`、`fs/stat.c`、`kernel/sys.c`
  - 配额归属转发：`fs/quota/quota.c`、`include/linux/quota.h`（复用 KABI 保留槽）
  - SELinux：`security/selinux/hooks.c`（放行同 SID no-op `setxattr`）、`security/selinux/ss/services.c`（内置 `isolview` `fs_use` 规则）

补丁已排除开发树中无关的 `fs/f2fs/{checkpoint,recovery,super}.c` 实验性修改。

### 检查与应用命令

在干净的基线内核源码根目录执行。先将 `ISOLVIEW_DIR` 设为本仓库的绝对路径。以下命令仅在当前提交与基线一致且补丁检查通过后才应用补丁。

```sh
BASE=492b7ab4e83995a332fe7f78defc0e98fe78840b
test "$(git rev-parse HEAD)" = "$BASE" &&
git apply --check "$ISOLVIEW_DIR/patches/isolview-6.1.172.patch" &&
git apply "$ISOLVIEW_DIR/patches/isolview-6.1.172.patch"
```

在上述基线的临时 Git 索引中，补丁已通过应用检查。公开版整理了源码注释和 Kconfig 帮助文本，30 个文件排除这些说明和空行并忽略行首尾空白后，均与开发内核 `#101` 的对应文件一致。该检查不验证设备启动兼容性。

### 构建预览内核

本次发布沿用开发内核 `#101` 的配置，和默认 `gki_defconfig` 有 7 项差异。应用补丁后，在内核源码根目录执行以下命令。请将 Clang 和 LLD 17.0.2 加入 `PATH`，并使用空的输出目录。

```sh
set -e
export ARCH=arm64 LLVM=1 LOCALVERSION=""
export KBUILD_BUILD_USER=isolview KBUILD_BUILD_HOST=builder KBUILD_BUILD_VERSION=1
export KBUILD_BUILD_TIMESTAMP="Mon Dec 14 12:00:00 UTC 2026"
OUT="$PWD/out-preview"
make O="$OUT" gki_defconfig
scripts/config --file "$OUT/.config" -e USER_NS -e PID_NS -d MODULE_SIG_PROTECT -d NINTENDO_FF \
    --set-val GKI_TASK_STRUCT_VENDOR_SIZE_MAX 512 --set-val KFENCE_NUM_OBJECTS 1023 \
    --set-str CMDLINE "console=ttynull stack_depot_disable=on cgroup_disable=pressure kasan.page_alloc.sample=10 kasan.stacktrace=off kvm-arm.mode=protected bootconfig ioremap_guard kfence.sample_interval=10"
make O="$OUT" olddefconfig
make O="$OUT" -j"$(nproc)" Image Image.gz
```

产物位于 `$OUT/arch/arm64/boot/`。可用 `scripts/extract-ikconfig "$OUT/arch/arm64/boot/Image" | sha256sum` 检查内嵌配置，本次发布值为 `91e81bf2aef5a83a0eca4719291e4c4ed5c215587051976a335c945cdb75cf59`。内核构建会生成签名密钥，重新构建的镜像哈希可能不同。发布构建在无 Git 元数据的源码目录中完成，内核版本字符串为 `6.1.172`。

---

## 2. 独立源码快照说明

本仓库的 `fs/isolview/`、`include/linux/isolation*.h` 与 `kernel/isolation*.c` 同完整补丁中的 15 个新增文件逐字节一致。相较于早期预览镜像，本轮改动集中在 `delta.c`、`file.c`、`inode.c`、`isolview.h`、`namei.c` 和 `tree.c`，包括 inode 代际、删除后对象回收、增量层路径解析与重命名。性能数据见 [run-101 对照报告](../docs/benchmark.md)。开发内核的无关 F2FS 实验改动仍排除在补丁之外。

快照已包含 `/proc/isolation/status` 与 `/proc/isolation/events` 接口；请直接以本仓库文件或完整补丁为准。
