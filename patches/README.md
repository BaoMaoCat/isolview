# Applying the IsolView kernel patch

English | [简体中文](README.zh-CN.md)

[Project home](../README.md) · [Experimental setup](../docs/integration.md)

---

## 1. Full integration patch for Android 14 GKI · Linux 6.1.172 · ARM64

[isolview-6.1.172.patch](isolview-6.1.172.patch) includes the file view from build #176. The earlier preview images correspond to an older source revision.

| Item | Target kernel baseline |
| --- | --- |
| Upstream repository | [Android Common Kernel](https://android.googlesource.com/kernel/common) |
| GKI branch | `android14-6.1-2026-06` |
| Base commit | `492b7ab4e83995a332fe7f78defc0e98fe78840b` |
| Commit subject | `ANDROID: fuse-bpf: fix ERR_PTR fput crash and ref leaks in lookup paths` |
| Kernel version | `6.1.172` (`VERSION=6`, `PATCHLEVEL=1`, `SUBLEVEL=172`, empty `EXTRAVERSION`) |
| Architecture and configuration | `ARCH=arm64`. The patch sets `CONFIG_ISOLVIEW=y` in `arch/arm64/configs/gki_defconfig`. |
| Toolchain | Clang 21.1.5, LLD 21.1.5 |

The patch updates 24 existing files and adds 18 files, for a total of 42. The additions match the files in `fs/isolview/`, `include/linux/isolation*.h`, and `kernel/isolation*.c` in this repository byte for byte. No separate copy step is necessary. The patch includes the F2FS fix for the first link to a temporary file and excludes the boot fault tolerance experiments and Binder self-tests.

### Check and apply the patch

Set `ISOLVIEW_DIR` to the absolute path of this repository. Run the following commands from the root of a clean kernel checkout at the base commit.

```sh
set -e
test "$(git rev-parse HEAD)" = "492b7ab4e83995a332fe7f78defc0e98fe78840b"
PATCH="$ISOLVIEW_DIR/patches/isolview-6.1.172.patch"
git apply --check --whitespace=error-all "$PATCH"
git apply "$PATCH"
```

### Build the ARM64 kernel

Add the toolchain to PATH and use an empty output directory. These settings reproduce the embedded configuration of build #176 used for verification.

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

The SHA-256 digest of the embedded configuration is `95108d4aefea1730c826937a32a97aa556f8252827f6a23db5053f17c58657a9`. Verification did not cover booting the new image or checking compatibility with device modules.
