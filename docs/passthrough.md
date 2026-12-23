# Passthrough, aliases, and identity replay

English | [简体中文](passthrough.zh-CN.md)

[Project home](../README.md)

> See [Architecture and implementation](architecture.md) for the overall design and [Integration](integration.md) for assembly and policy maintenance.

---

## 1. Independent forwarding state (`fwd_state`)

Each `iso_object` tracks forwarding to a host object in `fwd_state`, independently of its local lifecycle state (`NODE_BASE`, `NODE_DELTA`, etc.). See [isolview.h](../fs/isolview/isolview.h).

| State | Host object bound | Behavior |
| --- | --- | --- |
| `FWD_NONE` | No | A view-only node gets metadata from the captured table or delta layer and contents from EROFS or the delta layer. |
| `FWD_LIVE` | Yes | **Full live passthrough.** The host object handles `getattr`, `lookup`, `readdir`, `open/read/write`, `readlink`, and SELinux labels directly. Examples include `/proc/<pid>` and selected `/sys` nodes. |
| `FWD_PERM` | Yes | **Permission checks only.** The host object supplies access checks. Readers see the metadata and contents frozen at T0. |
| `FWD_ALIAS` | Yes | **Canonical aliases within the view.** With `casefold=1` enabled, for example on FUSE storage, the host can check permissions for path variants involving case or zero-width characters. Subsequent `stat` calls, opens, directory listings, and child lookups use the canonical view node (`iso_alias_canon`). This keeps variant paths from exposing host directories. |
| `FWD_DEAD` | No | A negative cache entry records that the host has no corresponding live object, avoiding repeated host lookups. |

> **Delta write isolation does not cover `FWD_LIVE` paths or devices and interfaces bind-mounted directly into the view namespace.** Host kernel objects serve them directly.

---

## 2. The three `servelist` entry types (`L` / `F` / `I`)

The list supplied via `servelist=` at assembly time corresponds to [tools/serve_policy.tsv](../tools/serve_policy.tsv). The kernel parses two active rule types at load time (see [tree.c](../fs/isolview/tree.c)).

- **`L` (live prefix).** Nodes matching the prefix bind as `FWD_LIVE` at load time or during lookup and serve current host contents.
- **`F` (frozen list).** The tools generate [tools/serve_frozen_F.txt](../tools/serve_frozen_F.txt) to keep `/proc` and `/sys` paths that need no live passthrough frozen in the snapshot.
- **`I` (identity files by name).** Entries in `info->faces` intercept namespace identity files such as `mountinfo`, `mounts`, and `mountstats` by basename in live regions, especially the `/proc/<pid>` process tree. Replaying the captured canonical node prevents the live mount table from exposing the view's internal layout. Variant inodes use `(name, tgid, start_time)` to distinguish processes when the kernel reuses a PID.

---

## 3. Reader selection and identity replay

The kernel uses [isolation_view_reader()](../kernel/isolation.c) to check whether the current process belongs to a mount namespace registered with `isolview` or containing an `isolview` mount. This lock-free predicate is safe in atomic context.

- **Readers inside the view** see replayed identity information. These include the target app and observers that enter the view namespace with `nsenter`.
- **Host readers** continue to see the actual host state for comparison and maintenance.

| Identity information | Implementation | Result inside the view |
| --- | --- | --- |
| `stat` / `st_dev` | `fs/stat.c`, `isolview_inode_dev()` | The `devmap` built from `mntinfo=` supplies the device number captured for the corresponding real mount point in place of the anonymous `isolview` superblock's device number. |
| `statfs` | [super.c](../fs/isolview/super.c), [space.c](../fs/isolview/space.c) | With capacity pools enabled, the view's capacity settings apply. Passthrough paths may delegate to the backend. The legacy path uses the captured table and live statistics. |
| `mnt_id` | `fs/proc/fd.c`, `fs/stat.c`, `isolation_golden_mnt_id()` | View readers see the captured `mnt_id` in `devmap`. Host readers see the actual `mnt_id`. |
| `mounts` / `mountinfo` / `mountstats` | View baseline and runtime mount information | Results depend on the node's content source and mount mapping. Some fields are generated during assembly or at read time. |
| `uname(2)` | `kernel/sys.c`, `isolation_uts_fill()` | If a baseline version string has been written to `/proc/isolation/uts`, readers in the view receive the frozen kernel version. |
| SELinux labels | `fs/isolview/xattr.c` | Label sources follow a priority scheme covering captured values (`ISO_LABEL_T0`), inheritance (`ISO_LABEL_BIRTH`), live refresh (`ISO_LABEL_LIVE`), and explicit `setxattr` (`ISO_LABEL_SET`). The underlying delta file's own security label never supplies a fallback. |

---

## 4. Known limitations

- Directories without `FWD_LIVE` do not automatically pick up names subsequently created on the host.
- Some virtual files, including some under `/proc`, may have a captured `stat` size of 0 even when they contain readable bytes.
- After editing [tools/serve_policy.tsv](../tools/serve_policy.tsv), regenerate the list and reassemble the mount namespace for the changes to take effect.
