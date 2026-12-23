# Architecture and implementation

English | [简体中文](architecture.zh-CN.md)

[Project home](../README.md)

> See [Passthrough and identity replay](passthrough.md) for forwarding details, [Integration](integration.md) for assembly instructions, and [Benchmarks](benchmark.md) for measurements.

---

## 1. Goals and limits

At the VFS layer, `isolview` builds **a filesystem view from an allowlist derived from captured node tables** and mounts it in a separate mount namespace.

- **Visibility.** Each `isolview` instance manages a mount scope (`scope`), such as `/`, `/system`, `/vendor`, `/data`, `/proc`, `/sys`, or `/dev`. By default, only paths in the node table, the delta layer, or the live forwarding rules are visible. Other paths return `ENOENT`.
- **Read and write layers.** EROFS images store the read-only snapshot. New objects and permitted changes go to a separate `delta` directory on the host, leaving the original host directories untouched by those writes.
- **Security boundary.** Processes in the view share the host Linux kernel. Host kernel objects still serve passthrough paths and direct bind mounts. The design separates filesystem views and write paths. It provides no protection against kernel escapes.

---

## 2. How processes enter a view

`kernel/isolation.c` and `kernel/isolation_container.c` coordinate entry into the target app's view.

1. The manager assembles the root instance, logical regions, app-private mounts, and independent external storage in a private mount namespace.
2. The manager defines named views and binds UIDs through `/proc/isolation/views`. The legacy workflow uses `ns` and `config`.
3. After `__sys_setresuid()` commits the new credentials, `kernel/sys.c` calls `isolation_handle_setid()`. Only Zygote children qualify. On a match, `isolation_switch_mntns()` switches the task's `mnt_ns` and updates both `fs->root` and `fs->pwd`. This requires no `mount` syscall in the app domain, where SELinux restricts mount privileges.

The kernel exposes seven control and monitoring interfaces under `/proc/isolation/` (see [isolation.c](../kernel/isolation.c)).

| Interface | Mode | Purpose |
| --- | --- | --- |
| `config` | `0600` | Read and write target UIDs and baseline policy |
| `ns` | `0200` | Register or unregister the mount namespace of an assembled view |
| `views` | `0600` | Define, bind, unbind, drop, and query named views |
| `proj` | `0200` | Register external container quota projects for deductions and credits in `statfs` capacity accounting |
| `uts` | `0200` | Supply the kernel version string for `uname(2)` replay inside the view |
| `status` | `0400` | Inspect registered views, active `isolview` instances, and mount parameters |
| `events` | `0400` | Read the log of triggers and view entries |

---

## 3. The `isolview` filesystem model

### 3.1 Directory entries and object identity

The directory tree uses two structures defined in [isolview.h](../fs/isolview/isolview.h).

- **`struct iso_node` (path edge)** represents one name in a parent directory's red-black tree. It stores no file contents or lifecycle state. A rename changes the tree edges without rewriting path strings throughout the subtree.
- **`struct iso_object` (object identity)** holds metadata (`ino`, `nid`, `mode`, `uid/gid`, timestamps, `dev`, and the SELinux label), the red-black tree of children, `state`, the `delta_d` binding, and the `fwd` forwarding reference. Hard links and aliases share an `iso_object`. Its `home` points to the canonical edge. Storing the `iso_object` in `inode->i_private` keeps the inode independent of any one `iso_node`, preventing a dangling pointer when the canonical name disappears.

### 3.2 Node lifecycle (`enum node_state`)

Each `iso_object` has one local lifecycle state at a time (see [isolview.h](../fs/isolview/isolview.h)).

| State | Meaning |
| --- | --- |
| `NODE_ABSENT` | Placeholder with no valid identity yet, pending creation |
| `NODE_BASE` | Present only in the initial (T0) capture, with frozen metadata and contents |
| `NODE_DELTA` | Present only in the delta layer, created or recreated inside the view |
| `NODE_BASE_DELTA` | Captured at T0 and materialized in the delta layer, for example when a T0 directory gains a child or its attributes change |
| `NODE_GONE` | The delta object has been deleted. The `delta_d` binding remains available to open file descriptors, with no fallback to the base layer. |

When a name is reused after deletion, `isolview_iget()` hashes the object pointer together with the current synthetic inode number and checks the generation. When the kernel evicts an inode associated with an old descriptor, it clears the object's inode pointer only if that inode still belongs to the current generation.

For private regular files that satisfy [iso_private_leaf()](../fs/isolview/tree.c), unlinking the last name first removes the entry from the parent directory's red-black tree. A new file of the same name can then get its own object. Reclamation of the old object begins when the last associated inode is released. RCU defers freeing the node and object memory. Directories, hard links, and shared aliases follow other paths.

### 3.3 Read-only T0 snapshot and differences from overlayfs

The snapshot has explicit immutability rules that preclude general overlayfs-style copy-up (see [isolview.h](../fs/isolview/isolview.h)).

- **Read-only T0 contents (`t0_content_ro`).** For T0 files with an EROFS index, baseline contents, or a dynamic content source, permission checks and materialization return `-EROFS` on attempts to overwrite or copy up existing snapshot contents.
- **Immutable T0 names (`t0_name_immutable`).** For existing `NODE_BASE` or `NODE_BASE_DELTA` entries, `unlink`, `rmdir`, `rename`, and `link` return `-EROFS`.
- **Delta writes.** New files, directories, symbolic links, and hard links under T0 directories (`nid == 0`) go to `delta`. New `NODE_DELTA` objects receive synthetic `ino` values starting at `1ULL << 32`, outside the captured 32-bit `ino` range. Delta objects support normal reads, writes, renames, extended attributes, and deletion.

---

## 4. Mount options and kernel integration

[super.c](../fs/isolview/super.c) parses the mount options.

- **Required options.** `nodes=` supplies the captured node table path. `scope=` sets the logical root of the instance, such as `/data` or `/`.
- **Regions.** The root instance can load six static regions in order, then add /proc and /sys as one pair and /data and /storage as another. The options are `region` and `region_base`. Logical regions share the root instance's superblock.
- **Sources and policy.** `view` names the view. `base`, `delta`, `live`, `mntinfo`, and `servelist` describe content and metadata sources. `pt`, `pt_allow`, and `pt_hide` control passthrough. See `space_*` for capacity settings and `dyn*` for dynamic content. The [Rust daemon](../android-app/storage/README.md) handles external storage separately.

In addition to `fs/isolview/` and `kernel/isolation*.c`, the full 6.1.172 patch integrates with these kernel subsystems.

- **EROFS.** `fs/erofs/inode.c` exports `erofs_iget` so `isolview` can read the image directly by `nid`.
- **F2FS.** `fs/f2fs/dir.c` persists the ACL, SELinux context, and fscrypt context on the first link of an `O_TMPFILE` file. This prevents encryption context mismatches when opening a delta temporary file after linking it.
- **Namespaces and identity.** `fs/namespace.c`, `fs/stat.c`, `fs/proc/fd.c`, `fs/proc/task_mmu.c`, and `kernel/sys.c` implement mount namespace switching and replay of `st_dev`, `mnt_id`, and `uname` for readers inside the view.
- **Quota forwarding.** `fs/quota/quota.c` and `include/linux/quota.h` use a reserved KABI slot for `resolve_quota_target` to forward quota queries on `isolview` to the underlying filesystem.
- **SELinux.** The built-in `selinux_fsuse_builtin()` in `security/selinux/ss/services.c` gives `isolview` the same `SECURITY_FS_USE_XATTR` labeling behavior as `ext4` and `f2fs` without a change to the stock policy for this purpose. `security/selinux/hooks.c` allows a no-op `setxattr` when the old and new SIDs match. See [Device SELinux rules](integration.md#selinux) for access to the delta layer and other objects in the test environment.
