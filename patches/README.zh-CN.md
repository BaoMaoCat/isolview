# 补丁说明与应用方式

[English](README.md) | 简体中文

[返回项目首页](../README.zh-CN.md) · [实验装配参考](../docs/integration.zh-CN.md)

---

## 1. Android 14 GKI · Linux 6.1.172 · ARM64 完整集成补丁

[isolview-6.1.172.patch](isolview-6.1.172.patch) 包含 #176 文件视图。旧版预览镜像对应历史源码。

| 项目 | 适用内核基线 |
| --- | --- |
| 上游仓库 | [Android Common Kernel](https://android.googlesource.com/kernel/common) |
| GKI 分支 | `android14-6.1-2026-06` |
| 基线提交 | `492b7ab4e83995a332fe7f78defc0e98fe78840b` |
| 基线提交标题 | `ANDROID: fuse-bpf: fix ERR_PTR fput crash and ref leaks in lookup paths` |
| 内核版本 | `6.1.172`（`VERSION=6`、`PATCHLEVEL=1`、`SUBLEVEL=172`，`EXTRAVERSION` 为空） |
| 架构与配置 | `ARCH=arm64`，补丁在 `arch/arm64/configs/gki_defconfig` 中启用 `CONFIG_ISOLVIEW=y` |
| 编译工具链 | Clang 21.1.5、LLD 21.1.5 |

补丁涉及 42 个文件，包括 24 个已有文件和 18 个新增文件。新增文件与本仓库的 `fs/isolview/`、`include/linux/isolation*.h`、`kernel/isolation*.c` 逐字节一致，无需重复复制。保留 F2FS 临时文件首次链接修复，排除启动容错实验和 Binder 自测。

### 检查与应用

在干净的基线仓库根目录执行，先将 `ISOLVIEW_DIR` 设为本仓库的绝对路径。

```sh
set -e
test "$(git rev-parse HEAD)" = "492b7ab4e83995a332fe7f78defc0e98fe78840b"
PATCH="$ISOLVIEW_DIR/patches/isolview-6.1.172.patch"
git apply --check --whitespace=error-all "$PATCH"
git apply "$PATCH"
```

### 构建 ARM64 内核

将工具链加入 PATH，使用空输出目录。以下配置与本次验证使用的 #176 内嵌配置相同。

```sh
set -e
export ARCH=arm64 LLVM=1 LLVM_IAS=1 LOCALVERSION=""
export KBUILD_BUILD_USER=isolview KBUILD_BUILD_HOST=builder
OUT="$PWD/out-preview"
make O="$OUT" gki_defconfig
scripts/config --file "$OUT/.config" -e USER_NS -e PID_NS -d MODULE_SIG_PROTECT -d NINTENDO_FF \
    --set-val GKI_TASK_STRUCT_VENDOR_SIZE_MAX 512 --set-val KFENCE_NUM_OBJECTS 1023 \
    --set-str CMDLINE "console=ttynull stack_depot_disable=on cgroup_disable=pressure kasan.page_alloc.sample=10 kasan.stacktrace=off kvm-arm.mode=protected bootconfig ioremap_guard kfence.sample_interval=10"
make O="$OUT" olddefconfig
make O="$OUT" -j"$(nproc)" Image
scripts/extract-ikconfig "$OUT/arch/arm64/boot/Image" | sha256sum
```

内嵌配置的 SHA-256 为 `95108d4aefea1730c826937a32a97aa556f8252827f6a23db5053f17c58657a9`。本次未验证新镜像启动或设备模块兼容性。
