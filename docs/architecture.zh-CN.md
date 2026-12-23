# 架构与核心实现

[English](architecture.md) | 简体中文

[返回项目首页](../README.zh-CN.md)

> 透传与身份回放细节见 [透传机制](passthrough.zh-CN.md)，装配流程见 [实验装配参考](integration.zh-CN.md)，实测性能见 [性能测试报告](benchmark.zh-CN.md)。

---

## 1. 设计目标与边界

`isolview` 的核心思路是在内核 VFS 层构造一个**由采集表驱动的白名单文件系统视图**，并将其挂载在独立的 mount namespace 中：

- **可见性受控**：每个 `isolview` 实例接管一个挂载范围（`scope`，例如 `/`、`/system`、`/vendor`、`/data`、`/proc`、`/sys`、`/dev`）。默认只有出现在节点表、增量层或活体委托规则里的路径可见，其余路径返回 `ENOENT`。
- **读写分层**：只读快照内容由 EROFS 镜像承接，视图内新建和允许变更的对象落入独立的 `delta` 宿主目录，避免写入污染宿主原目录。
- **非强安全沙箱**：视图内的进程与宿主共用同一个 Linux 内核，透传路径与直接绑定挂载也仍由宿主内核对象提供服务；设计目标在于文件系统视图与写路径分层，而非防内核逃逸。

---

## 2. 进程接入与控制面

目标应用如何进入隔离视图由 `kernel/isolation.c` 与 `kernel/isolation_container.c` 协同完成：

1. 管理端在私有挂载命名空间内装配根实例、逻辑区域、应用私有挂载和独立外部存储。
2. 命名视图通过 `/proc/isolation/views` 定义视图并绑定 UID。旧流程使用 `ns` 和 `config`。
3. **触发切入**：`kernel/sys.c` 在 `__sys_setresuid()` 提交新凭证后调用 `isolation_handle_setid()`。内核仅对 Zygote 子进程生效，查表命中后调用 `isolation_switch_mntns()` 切换任务的 `mnt_ns` 并同步更新 `fs->root` / `fs->pwd`（不涉及在应用域执行 `mount` 系统调用，避免触发 SELinux mount 能力限制）。

`/proc/isolation/` 目录在源码中提供 7 个控制与观测接口（[isolation.c](../kernel/isolation.c)）：

| 接口 | 权限 | 用途 |
| --- | --- | --- |
| `config` | `0600` | 读写目标 UID 与基准配置策略 |
| `ns` | `0200` | 注册 / 注销已装配的视图 mount namespace |
| `views` | `0600` | 命名视图的 define、bind、unbind、drop 与查询 |
| `proj` | `0200` | 登记外部容器配额项目，用于 `statfs` 容量扣除/回补 |
| `uts` | `0200` | 写入视图内 `uname(2)` 回放用的内核版本字符串 |
| `status` | `0400` | 只读查看已注册视图、活跃 `isolview` 实例与挂载参数 |
| `events` | `0400` | 只读输出触发与接入事件日志 |

---

## 3. `isolview` 文件系统内部模型

### 3.1 路径边与身份体分离

源码将目录树拆分为两层结构（[isolview.h](../fs/isolview/isolview.h)）：

- **`struct iso_node`（路径边）**：表示父目录下的一个名字条目（红黑树子节点），不直接保存文件内容与生命周期状态。重命名时仅调整树边，无需递归重写子树路径字符串。
- **`struct iso_object`（身份体）**：保存元数据（`ino`、`nid`、`mode`、`uid/gid`、时间戳、`dev`、SELinux 标签）、子节点红黑树、`state`、`delta_d` 绑定与 `fwd` 委托引用。硬链接或别名边共享同一个 `iso_object`，由 `home` 指向规范边，`inode->i_private` 绑定 `iso_object` 而非 `iso_node`，避免删除规范名时产生悬垂指针。

### 3.2 节点生命周期状态（`enum node_state`）

每个 `iso_object` 通过单值状态机管理本地生命周期（[isolview.h](../fs/isolview/isolview.h)）：

| 状态 | 含义 |
| --- | --- |
| `NODE_ABSENT` | 尚未具备有效身份面（新建前占位） |
| `NODE_BASE` | 仅来自 T0 采集表，元数据与内容均冻结 |
| `NODE_DELTA` | 仅存在于增量层（视图内新建或重建的对象） |
| `NODE_BASE_DELTA` | 来自 T0 采集表且已在 delta 层物化（如 T0 目录变更属性或承接新建子项） |
| `NODE_GONE` | 曾有 delta 实体但已被删除；保留 `delta_d` 绑定以继续服务已打开的僵尸 fd，不再回落到 base |

删除后同名重建时，`isolview_iget()` 使用对象指针和本次的合成 inode 号共同计算哈希并匹配代际。旧文件描述符对应的 inode 被回收时，只有它仍是当前代际才会清除对象的 inode 指针。

对符合 [iso_private_leaf()](../fs/isolview/tree.c) 条件的私有普通文件，删除最后一个名字时先从父目录红黑树移除目录项。同名新文件可以取得独立对象。旧对象在最后一个关联 inode 释放后进入回收流程，节点和对象内存由 RCU 延迟释放。目录、硬链接及共享别名不适用该私有文件路径。

### 3.3 T0 快照只读边界（与 overlayfs 的关键区别）

当前实现**并不是**通用的 overlayfs 写时拷贝（copy-up）语义，而是对 T0 快照施加了明确的不变约束（[isolview.h](../fs/isolview/isolview.h)）：

- **T0 内容文件只读（`t0_content_ro`）**：具有 EROFS 索引、基线内容或动态内容来源的 T0 文件，在权限检查与物化阶段直接返回 `-EROFS`，不支持对既有快照内容文件直接覆写或 copy-up。
- **T0 名称不可变（`t0_name_immutable`）**：状态为 `NODE_BASE` 或 `NODE_BASE_DELTA` 的既有条目，在 `unlink` / `rmdir` / `rename` / `link` 操作中返回 `-EROFS`。
- **增量层承接范围**：在 T0 目录（`nid == 0`）下新建的文件、目录、符号链接与硬链接落入 `delta` 目录（`NODE_DELTA`，分配 `1ULL << 32` 以上的合成 `ino` 以隔离 32 位采集 `ino`）；这些 delta 对象支持正常的读写、改名、xattr、删除等操作。

---

## 4. 挂载选项与内核集成点

挂载参数由 [super.c](../fs/isolview/super.c) 解析。

- **必需**：`nodes=`（采集节点表路径）、`scope=`（本实例负责的逻辑根路径，如 `/data` 或 `/`）。
- **区域**：根实例可按顺序接入 6 个静态区域，再成对加入 /proc、/sys 和 /data、/storage。对应参数为 `region`、`region_base`。逻辑区域共享根实例的超级块。
- **来源与策略**：`view` 指定视图名，`base`、`delta`、`live`、`mntinfo` 和 `servelist` 描述内容与元数据来源。`pt`、`pt_allow`、`pt_hide` 控制透传范围。容量和动态内容参数见 `space_*` 与 `dyn*`。外部存储另由 [Rust 守护进程](../android-app/storage/README.zh-CN.md) 装配。

除了 `fs/isolview/` 和 `kernel/isolation*.c`，6.1.172 完整补丁还在既有内核子系统中接入了以下最小钩子：

- **EROFS**：`fs/erofs/inode.c` 导出 `erofs_iget`，供 `isolview` 按 `nid` 直接读取只读镜像内容。
- **F2FS**：`fs/f2fs/dir.c` 补齐 `O_TMPFILE` 首次链接时的 ACL、SELinux 与 fscrypt 上下文持久化，避免 delta 侧临时文件链接后打开报加密上下文不一致。
- **命名空间与身份出口**：`fs/namespace.c`、`fs/stat.c`、`fs/proc/fd.c`、`fs/proc/task_mmu.c`、`kernel/sys.c` 对视图内读者执行挂载切换、`st_dev` / `mnt_id` 与 `uname` 回放。
- **配额归属转发**：`fs/quota/quota.c`、`include/linux/quota.h` 利用 KABI 保留槽增加 `resolve_quota_target`，将 `isolview` 上的配额查询转发到底层真实文件系统。
- **SELinux**：`security/selinux/ss/services.c` 内置 `selinux_fsuse_builtin()`，让 `isolview` 沿用 `ext4`/`f2fs` 的 `SECURITY_FS_USE_XATTR` 标签处理方式，无需为此修改出厂策略。`security/selinux/hooks.c` 放行新旧 SID 相同的 no-op `setxattr`。测试环境对增量层等对象的访问授权另见[设备侧 SELinux 规则](integration.zh-CN.md#selinux)。
