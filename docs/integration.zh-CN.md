# 实验装配与维护参考

[English](integration.md) | 简体中文

[返回项目首页](../README.zh-CN.md)

> 本文记录已有实验环境的装配流程与检查口径。[Android 管理端](../android-app/README.zh-CN.md)可编辑方案、执行装配并读取内核状态。历史应用域探针未随仓库分发。请在专用测试设备上实验，切勿用于保护真实数据。

---

## 1. 前置条件

管理端可以独立构建。实际装配还需要设备上的 Root 授权、匹配的内核接口和下列配套数据。安装 APK 不会自动刷入内核或生成快照。

- **内核集成**：需使用与 [6.1.172 完整补丁](../patches/README.zh-CN.md) 匹配的 Android 6.1 内核树。补丁已包含 `gki_defconfig`、`fs/Kconfig`、`fs/Makefile`、`kernel/Makefile` 及 `erofs_iget` 导出等接入项，但未提供面向任意设备的通用刷机/模块安装脚本。
- **用户态配套数据**：准备根节点表及所选区域的节点表、对应 EROFS 镜像、视图专用增量目录、挂载表和透传策略。一个根实例可同时加载多个区域。节点表数量与实际挂载数量可以不同。
- **独立存储**：先按 [Rust 工程说明](../android-app/storage/README.zh-CN.md) 构建和部署。命名视图启动前应检查存储程序、策略、文件系统能力和目标包 UID。历史预览 APK 不包含这些步骤。

<a id="selinux"></a>

### 设备侧 SELinux 规则

仓库根目录的 [sepolicy.rule](../sepolicy.rule) 保留早期 Pixel 8 Pro 设备规则快照。新存储后端还需单独评估 [storage/sepolicy.rule](../android-app/storage/sepolicy.rule) 的 `isolview_storage_file` 类型及访问权限。若已有同名类型，请先对照现有规则，避免重复声明。内核构建不会自动加载这些文件。

这份规则声明了增量层文件类型 `mt_delta_file`，并为特定应用域、`ksu` 和 `fuse` 定义访问权限。部分规则还涉及 `adb_data_file` 和 `app_data_file`。**这些授权按 SELinux 域和类型生效，范围可能超出视图中选定的应用。** 在其他设备上评估时，请先核对目标系统的域、文件标签和实际权限需求，避免直接套用整份规则。

下文的 `tools/serve_policy.tsv` 用于生成文件系统透传清单，与 SELinux 访问控制分开维护。

---

## 2. 装配流程概览

1. **采集与构建镜像**
   - 使用 [tools/snapcopy.c](../tools/snapcopy.c) 采集元数据与身份面原文，并按采集表及补充清单准备打包源目录（`mounts` 等身份面文件在重建镜像时需从真机原文补采，不要通过 `mountinfo` 投影合成）。
   - 使用 [tools/mkimg.c](../tools/mkimg.c)（底层调用 `mkfs.erofs`）生成只读 EROFS 镜像，并核对镜像 `nid` 与节点表中的回填值一致。
2. **生成并校验透传清单**
   - 策略以 [tools/serve_policy.tsv](../tools/serve_policy.tsv) 为单一权威源；使用 [tools/t132_wl_gen.sh](../tools/t132_wl_gen.sh) 生成 `serve_list`，并用 [tools/wl_check.py](../tools/wl_check.py) 检查策略表与 `snapcopy.c` 的一致性。
3. **预建命名空间并注册**
   - 当前管理端通过 `/proc/isolation/views` 定义命名视图，校验各视图的写层不重叠。在私有命名空间装配根实例、区域、必要的绑定挂载和独立外部存储，检查包目录后再绑定 UID。控制流程见 [NamedAssembly.kt](../android-app/app/src/main/java/com/isolview/manager/NamedAssembly.kt) 与 [PlanExecutor.kt](../android-app/app/src/main/java/com/isolview/manager/PlanExecutor.kt)。
   - 使用旧内核时的 `ns`、`config` 全局装配流程不能替代命名视图管理。不要在同一设备上混用两种配置方式。
   - 设备重启后需重新装配与注册；运行期可通过只读接口 `/proc/isolation/status` 与 `/proc/isolation/events` 观察挂载实例与切入事件。

---

## 3. 日常验证与判读要点

- **系统服务边界**：即使文件读写已落到视图后端，Framework 仍可能请求宿主 vold 修改目录。用测试包验证时请同时核对宿主与视图的元数据。外部 cache 缺失时已观察到宿主目录创建、Project ID 和默认 ACL 改变。

- **区分读者视角**：验证 `mountinfo`、`mnt_id`、`statfs`、`uname` 等身份面时，必须明确观测进程是处于视图命名空间内还是宿主命名空间内，不能仅凭设备号或应用启动成功下结论。
- **路径对照口径**：对比视图与宿主路径时，建议区分视图缺失（`GAP`）、宿主缺失（`REV`）、双侧均失败（`DEAD`）与模式差异（`MODE`）；双侧失败时需核对 `errno`，符号链接测试应同时比较 `readlink` 目标、返回码及跟随结果。
- **写入隔离核查**：验证写层分离时，不能只看视图内能否读回，必须同时检查 `delta` 目录是否落盘以及宿主原路径是否保持未变。
- **策略更新生效方式**：修改 [tools/serve_policy.tsv](../tools/serve_policy.tsv) 后需重新生成清单并重新装配命名空间，运行中的实例不会热重载 `servelist`。
- **性能复测口径**：6.1.172 原生文件系统性能基准的采样与分轮规则详见 [性能测试报告](benchmark.zh-CN.md)。
