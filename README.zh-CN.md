# isolview — Android 文件系统视图与写层隔离实验

[English](README.md) | 简体中文

版权所有 (C) 2026 BaoMaoCat。

> **当前源码基线为开发内核 #176 的文件视图部分，配套命名视图管理端和独立存储守护进程。** 已发布的 `v0.1.0-preview` 镜像、APK 和 run-101 数据对应旧版。请按[集成说明](docs/integration.zh-CN.md)成套构建和验证，勿将旧版二进制与当前源码混用。

`isolview` 是一个面向 Android 内核（6.1 GKI）的文件系统视图隔离实验项目。它通过独立的挂载命名空间与自定义内核文件系统 `isolview`，把目标应用看到的文件树拆成三层：

- **只读快照层（base）**：由采集表与只读 EROFS 镜像提供既有文件的元数据与内容（T0 快照项默认不可改写或改名）。
- **独立增量层（delta）**：承接视图内新建文件、目录、符号链接及目录元数据的写入，与宿主原目录物理分路径存放。
- **实时委托层（forward / live）**：对必须保持实时性的系统接口（如 `/proc` 进程树、选定 `/sys` 节点）按策略委托给宿主内核对象，同时对命名空间身份文件（如 `mountinfo`、`mounts`、`mountstats`）进行按名拦截回放。

这里的「物理分路径」指增量数据与宿主原始文件分开存放，两者仍可能位于同一块存储介质并共用同一个内核；它**不是**硬件或虚拟化级别的强安全边界。

---

## 项目现状与使用边界

- **实验性源码预览**：本仓库面向内核研究与实验复现，不是可直接刷入的成品发行版，也不适合用于保护真实业务数据。
- **验证范围有限**：目前仅在 Pixel 8 Pro 的指定 6.1 内核环境下做过有限的功能与性能测试。
- **分发范围**：仓库包含 6.1.172 [集成补丁](patches/README.zh-CN.md)、内核源码快照、[管理端](android-app/README.zh-CN.md)、[Rust 存储守护进程](android-app/storage/README.zh-CN.md)及采集和镜像工具。APK 不包含守护进程。
- **存储边界**：文件路径访问和 Android 系统服务代办操作走不同的路径。视图内删除外部缓存目录后，调用 `getExternalCacheDir()` 可能在宿主创建目录并修改宿主包目录的项目编号和默认 ACL。请只用可恢复的测试数据。
- **维护边界**：项目聚焦于 Android 文件系统视图与读写分层机制本身，不针对任何第三方应用的风控或检测机制提供绕过支持。

---

## 工作机制概览

```text
Zygote 子进程执行 setresuid()
   │  kernel/sys.c -> isolation_handle_setid()
   ▼
匹配命名视图的 UID 绑定 → 切入对应挂载命名空间
   │
   ▼
isolview 根实例（可同时管理多个逻辑区域）
   ├── /storage/emulated → 独立 FUSE 挂载，使用每个视图自己的后端
   ├── 快照节点（NODE_BASE）        只读元数据来自采集表，文件内容委托 EROFS（nid）
   ├── 增量层（NODE_DELTA 等）      新建与目录变异落入独立 delta 目录，不写宿主原路径
   ├── 委托层（FWD_LIVE / PERM / ALIAS）按策略表与挂载选项决定活体透传或权限委托
   └── 身份回放（I 行 + 内核钩子）  对视图内读者回放 mountinfo/mnt_id/statfs/uts 等身份面
```

---

## 仓库目录

```text
isolview/
├── android-app/       Android 管理端与单元测试
│   └── storage/       独立 Rust 工程、存储策略与修改过的 fuser
├── docs/              架构说明、透传与身份回放、装配参考与性能基准（含 6.1.172 实测数据）
├── fs/isolview/       文件系统实现、区域委托、动态内容与容量记账
├── kernel/            UID 触发、/proc/isolation/* 控制面与 mount-ns 切入（isolation*.c）
├── include/linux/     内核对外头文件（isolation.h / isolation_table.h / isolation_carrier.h）
├── patches/           6.1.172 完整集成补丁及应用说明
├── tools/             快照采集（snapcopy）、EROFS 打包（mkimg）及透传策略校验工具
├── sepolicy.rule      测试设备的 SELinux 模块规则快照（适用范围见 docs/integration.md）
├── LICENSE            内核及配套工具的 GPL-2.0-only 许可
└── NOTICE             第三方组件与补丁修改范围声明
```

---

## 内核开发历史

[kernel-history 分支](https://github.com/BaoMaoCat/isolview/tree/kernel-history)保留了精简仓库的 [21 个提交](https://github.com/BaoMaoCat/isolview/commits/kernel-history/)，可逐次查看隔离文件系统、内核控制接口和集成补丁的演进。该分支与 `main` 的提交历史独立，仅包含隔离相关源码、配置和集成补丁，不含完整内核树。

构建当前版本请使用 `main` 的[完整补丁与构建说明](patches/README.zh-CN.md)。

---

## 文档导航

- [Android 管理端构建、运行与授权](android-app/README.zh-CN.md)
- [架构与核心实现](docs/architecture.zh-CN.md)
- [透传、别名与身份回放机制](docs/passthrough.zh-CN.md)
- [实验装配与维护参考](docs/integration.zh-CN.md)
- [设备侧 SELinux 规则](sepolicy.rule)及[适用范围](docs/integration.zh-CN.md#selinux)
- [补丁说明与应用方式](patches/README.zh-CN.md)
- [性能测试与待复测项](docs/benchmark.zh-CN.md) · [#190 文件视图、FUSE 与压力测试](docs/benchmarks/2026-12-23/README.zh-CN.md) · [#176 文件视图和公共存储实测](docs/benchmarks/2026-12-22/README.zh-CN.md) · [历史 run-101 数据](docs/benchmarks/2026-12-14/)

---

## 许可证

| 范围 | 许可证 |
| --- | --- |
| 内核、补丁与配套工具中的项目自有代码 | [GPL-2.0-only](LICENSE) |
| `android-app/` 中的管理端、存储守护进程自有代码及测试 | [AGPL-3.0-only](android-app/LICENSE) |
| fuser 0.22.0 上游代码 | [MIT](android-app/storage/vendor/fuser/LICENSE.md) |
| [IsolView 新增的 Android Backing 回复方法及测试](android-app/storage/README.zh-CN.md#许可范围) | [AGPL-3.0-only](android-app/LICENSE) |

第三方组件保留原有许可。Kyant 的液态玻璃组件及其改编文件沿用 Apache-2.0，详见[前端声明](android-app/NOTICE)和[仓库声明](NOTICE.zh-CN)。

---

## 免责声明

本项目按「现状（AS IS）」提供，不附带任何明示或默示的担保（包括但不限于适销性、特定用途适用性、稳定性与数据安全性）。

- **设备与数据风险**：内核修改、刷机与文件系统实验存在导致数据丢失、系统崩溃或设备无法启动的风险，请仅在专用测试设备上使用，并自行做好完整备份。
- **合规与使用责任**：使用者应自行确保其使用、修改与分发行为符合所在地区的法律法规及相关平台规则；作者不对任何使用者或第三方基于本项目代码产生的行为及后果承担责任。
- 本声明仅用于重申风险提示与无担保边界，不对各许可证授予的权利附加额外限制。
