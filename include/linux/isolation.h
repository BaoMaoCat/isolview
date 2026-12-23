/* SPDX-License-Identifier: GPL-2.0 */
/*
 * IsolView: Android kernel-level filesystem view isolation
 * Copyright (C) 2026 BaoMaoCat
 */
#ifndef _LINUX_ISOLATION_H
#define _LINUX_ISOLATION_H

#include <linux/cred.h>
#include <linux/mutex.h>
#include <linux/rcupdate.h>
#include <linux/refcount.h>
#include <linux/sched.h>
#include <linux/types.h>

struct mnt_namespace;
struct isolview_snapshot;
struct nsproxy;
struct inode;
struct path;
extern const struct super_operations isolview_sops;

/* isolview: per-node captured st_dev (D-12 per-mount).  The view
 * flattens many real filesystems into one superblock, so i_sb->s_dev is
 * the instance M-row dev and is wrong for nodes owned by another real
 * mount; this returns the owning mount's captured dev. */
dev_t isolview_inode_dev(struct inode *inode);

/* Iterate over live isolview instances
 * mounted into @ns.  @fn receives each instance's option identity;
 * the callback runs in process context with the superblock pinned
 * (may sleep) and must not be called under isolation_views_lock. */
struct isolview_inst_info {
	dev_t sdev;
	const char *scope;
	const char *base;
	const char *delta;
	const char *nodes;
	const char *live;
	const char *servelist;
	const char *boot_id;
	const char *dyn;
	const char *space;
};

int isolview_active_instances(void);
int isolview_iter_instances(struct mnt_namespace *ns,
			    int (*fn)(const struct isolview_inst_info *inst,
				      void *ctx),
			    void *ctx);

void isolation_handle_setid(uid_t uid);
const struct cred *isolation_get_cred(void);
int isolation_container_build(uid_t uid);
int isolation_cfg_get(char **targets_out, char **baseline_out);

/*
 * isolation_ns_get: resolve @uid to its container's nsproxy via the
 * config policy ("<uid>" legacy sole, or "<uid> <ns_inum>") joined with
 * the multi-container view registry.  One extra ref for the caller;
 * isolation_switch_mntns() consumes it on success.
 *   nsproxy*           success
 *   NULL               uid not in policy (not targeted)
 *   ERR_PTR(-ENOENT)   policy hit, no matching view
 *   ERR_PTR(-EINVAL)   legacy line with 0 or >1 registered views
 */
struct nsproxy *isolation_ns_get(uid_t uid);
int isolation_switch_mntns(struct nsproxy *new_ns);
int isolation_switch_mntns_group(struct nsproxy *new_ns);

/* isolview mount accounting (fill_super +1 / put_super -1) so unregister
 * can refuse (-EBUSY) while a view is still mounted.  A mount in a
 * not-yet-registered ns creates a count-only entry. */
int isolation_view_mnt_ref(struct mnt_namespace *mnt_ns, int delta);

struct vfsmount;

/* Live capacity source for the virtual disk (S7c' L1): an f2fs-backed
 * mount inside the registered ns whose statfs reflects the real /data
 * f2fs.  L2 hook: subtract foreign project deltas here. */
struct path;
const struct path *isolation_disk_src(void);

/* Paths are immutable after define. Active mounts share a snapshot;
 * the final unmount releases it so a later assembly can reload files.
 */
struct isolview_res {
	char		*baseline;	/* base= EROFS content source */
	char		*mntmap;	/* nodes= mount map */
	char		*delta;		/* delta= writable directory */
	char		*mntinfo;	/* Optional mount ID baseline */
	char		*servelist;	/* Optional identity replay manifest */
	refcount_t	refs;
	struct mutex	snapshot_lock;
	struct isolview_snapshot *snapshot;
};

struct isolview_res *isolation_view_res_get(const char *name);
void isolation_view_res_put(struct isolview_res *res);

int isolation_view_attach(struct mnt_namespace *ns, struct isolview_res *res,
			  u64 *cookie);
void isolation_view_detach(struct mnt_namespace *ns, u64 cookie);

/* The original define API supplies no optional snapshot paths. */
int isolation_view_define(const char *name, const char *baseline,
			  const char *mntmap, const char *delta);
int isolation_view_bind_app(const char *name, uid_t uid);
int isolation_view_unbind_app(const char *name, uid_t uid);
int isolation_view_drop(const char *name);
bool isolation_view_app_ns(uid_t uid, struct mnt_namespace *ns);

/* isolation_ns_is: is @ns one of the view mount-namespaces
 * (registered or merely mounted)? */
bool isolation_ns_is(struct mnt_namespace *ns);
struct mnt_namespace *isolation_owner(struct mnt_namespace *ns);
struct mnt_namespace *isolation_copy_app_mounts(struct mnt_namespace *view);
struct nsproxy *isolation_app_proxy(struct nsproxy *view);
struct nsproxy *isolation_ns_get_by_mntns(struct mnt_namespace *mnt_ns);
void isolation_handle_isolated_name(void);

/* S9-L1/L2: golden uts (uname(2) release/version replay).  Readers
 * in a view ns get the ktrace-frozen stock strings; everyone
 * else sees the live kernel identity (negative control). */
struct new_utsname;
void isolation_uts_fill(struct new_utsname *name);

/* L2: project-registry delta.  Usage growth of every non-self project
 * on @sb since deploy, in fs blocks -- added back to live capacity so
 * foreign containers stay invisible. */
struct super_block;
long isolation_proj_foreign_delta_blocks(struct super_block *sb);
void isolation_view_uids_quota(u64 view_cookie, struct super_block *sb,
			       u64 *blocks_out, u64 *inodes_out);
struct new_utsname;
struct sysinfo;
#ifdef CONFIG_ISOLVIEW
struct kstatfs;
struct inode *isolview_real_sock_inode(struct inode *inode);
bool isolview_uts_fill(struct new_utsname *name);
void isolview_sysinfo_adjust(struct sysinfo *si);
struct mnt_namespace *isolview_find_ns_for_pkg(const char *pkg);
int isolview_path_mnt_id(const struct path *path, bool *is_root);
void isolview_vfs_statfs_fixup(const struct path *path, struct kstatfs *buf);
bool isolview_hide_sibling_app(const struct path *path);
/* Caller must hold rcu_read_lock(). */
static inline bool isolview_is_real_parent(const struct task_struct *t)
{
	return t && t == rcu_dereference(current->real_parent);
}
#else
static inline struct inode *isolview_real_sock_inode(struct inode *inode)
{
	return NULL;
}
static inline bool isolview_uts_fill(struct new_utsname *name)
{
	return false;
}
static inline void isolview_sysinfo_adjust(struct sysinfo *si)
{
}
static inline struct mnt_namespace *isolview_find_ns_for_pkg(const char *pkg)
{
	return NULL;
}
static inline int isolview_path_mnt_id(const struct path *path, bool *is_root)
{
	return -1;
}
struct kstatfs;
static inline void isolview_vfs_statfs_fixup(const struct path *path,
					     struct kstatfs *buf)
{
}
static inline bool isolview_hide_sibling_app(const struct path *path)
{
	return false;
}
#endif

/* Register captured mount IDs idempotently when loading the device map.
 * Return -1 for host readers so they use the actual mount ID. */
struct path;
void isolation_golden_register_dev(dev_t dev, int mnt_id);
int isolation_golden_mnt_id(struct path *path);

struct inode;

/* S12: reader-in-isolated-view predicate (lockless,
 * atomic-safe).  True when current's mnt_ns is ANY view
 * (registered ∪ mounted).  Identity replays gate on this so
 * host-side tools see local truth while the isolated view keeps
 * the replay. */
bool isolation_view_reader(void);
bool isolation_private_reader(void);
bool isolation_data_mount(struct mnt_namespace *ns, struct vfsmount *mnt);
bool isolation_current_data_mount(struct vfsmount *mnt);
int isolation_open_mounts(struct file *file, const struct file_operations *ops,
			  const char *base, size_t len);

extern void (*isolation_handler)(uid_t uid);

#endif /* _LINUX_ISOLATION_H */
