# 透传、别名与身份回放机制

[返回项目首页](../README.md)

> 整体设计见 [架构与核心实现](architecture.md)，装配与策略维护见 [实验装配参考](integration.md)。

---

## 1. 正交委托状态（`fwd_state`）

与本地生命周期（`NODE_BASE` / `NODE_DELTA` 等）正交，每个 `iso_object` 还维护一个宿主对象委托状态 `fwd_state`（[isolview.h](../fs/isolview/isolview.h#L43-L54)）：

| 状态 | 绑定宿主对象 | 行为语义 |
| --- | --- | --- |
| `FWD_NONE` | 否 | 纯视图节点：元数据取自采集表或 delta，内容走 EROFS 或 delta。 |
| `FWD_LIVE` | 是 | **完全活体透传**：`getattr`、`lookup`、`readdir`、`open/read/write`、`readlink`、SELinux 标签均直接委托宿主真实对象（例如 `/proc/<pid>`、选定 `/sys` 节点）。 |
| `FWD_PERM` | 是 | **仅权限委托**：访问权限检查借助宿主对象完成，但对外呈现的元数据与内容仍保持 T0 冻结值。 |
| `FWD_ALIAS` | 是 | **视图内归一别名**：在开启 `casefold=1`（如 FUSE 存储面）时，允许大小写或零宽字符变体路径先经宿主完成权限判定，但后续 `stat`、打开、目录枚举与子查找全部归位到视图树中的规范节点（`iso_alias_canon`），防止通过变体路径逃逸读取宿主目录。 |
| `FWD_DEAD` | 否 | 负缓存：已确认宿主不存在对应活体对象，避免重复穿透查找。 |

> 任何配置为 `FWD_LIVE` 的路径以及直接 bind-mount 进视图命名空间的设备/接口，均由宿主内核对象直接承接，**不属于**增量层写入隔离范围。

---

## 2. `servelist` 的三类条目（`L` / `F` / `I`）

装配时通过 `servelist=` 传入的清单与 [tools/serve_policy.tsv](../tools/serve_policy.tsv) 对应，内核装载期解析两类活跃规则（[tree.c](../fs/isolview/tree.c)）：

- **`L` 行（活体前缀）**：命中前缀的节点在装载期或查找期绑定为 `FWD_LIVE`，实时透传宿主内容。
- **`F` 行（冻结清单）**：由工具链生成并保存在 [tools/serve_frozen_F.txt](../tools/serve_frozen_F.txt)，用于将无需活体透传的 `/proc`、`/sys` 路径锚定为快照冻结项。
- **`I` 行（身份面按名拦截）**：登记在 `info->faces` 中，用于在活体委托区（尤其是 `/proc/<pid>` 进程树）按 basename 拦截 `mountinfo`、`mounts`、`mountstats` 等命名空间身份文件，强制回放采集到的规范节点，防止活体挂载表泄露视图内部结构。变体 inode 按 `(name, tgid, start_time)` 区分，避免 PID 复用串号。

---

## 3. 读者门控与身份面回放

内核通过无锁、原子上下文安全的谓词 [isolation_view_reader()](../kernel/isolation.c#L1434-L1452) 判断当前进程是否位于任意已注册或已挂载的 `isolview` 挂载命名空间内：

- **视图内读者**（目标应用，或通过 `nsenter` 进入视图命名空间的观测进程）：看到回放后的身份面。
- **宿主侧读者**：继续看到宿主的真实状态，便于对照与运维。

各身份面的具体来源如下：

| 身份面 | 实现位置 | 视图内读者看到的值 |
| --- | --- | --- |
| `stat` / `st_dev` | `fs/stat.c`、`isolview_inode_dev()` | 由 `mntinfo=` 构建的 `devmap` 返回对应真实挂载点的采集设备号，而不是 `isolview` 匿名超级块设备号。 |
| `statfs` | [super.c](../fs/isolview/super.c#L121-L165) | `f_type`、`f_fsid`、`f_flags` 恒取采集表 M 行；容量字段优先读宿主实时 `statfs` 并叠加 `/proc/isolation/proj` 登记的外部容器增量块数（使其他容器写入对本视图不可见），真源不可达时降级回 M 行采集值。 |
| `mnt_id` | `fs/proc/fd.c`、`fs/stat.c`、`isolation_golden_mnt_id()` | 视图内读者看到 `devmap` 登记的采集 `mnt_id`，宿主读者看到真实 `mnt_id`。 |
| `mounts` / `mountinfo` / `mountstats` | `servelist` `I` 行 | 均回放采集原文（早期 `mounts` 由 `mountinfo` 投影合成的方案已废除，现直接按真机 `/proc/self/mounts` 原文补采）。 |
| `uname(2)` | `kernel/sys.c`、`isolation_uts_fill()` | 若已通过 `/proc/isolation/uts` 写入基准版本串，视图内读者获取冻结后的内核版本信息。 |
| SELinux 标签 | `fs/isolview/xattr.c` | 按优先级来源管理（`ISO_LABEL_T0` 采集冻结 / `ISO_LABEL_BIRTH` 继承 / `ISO_LABEL_LIVE` 活体刷新 / `ISO_LABEL_SET` 显式 `setxattr`），不从 delta 底层文件自身的域标签反填。 |

---

## 4. 已知行为约束

- 未配置为 `FWD_LIVE` 的目录不会自动感知宿主侧后续新建的文件名。
- 部分虚拟文件（如部分 `/proc` 文件）的采集 `stat` 大小可能为 0，与实际可读字节数不同。
- 修改 [tools/serve_policy.tsv](../tools/serve_policy.tsv) 后需重新生成清单并重新装配挂载命名空间才能生效。
