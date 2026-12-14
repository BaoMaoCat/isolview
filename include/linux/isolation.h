/* SPDX-License-Identifier: GPL-2.0 */
/*
 * IsolView: Android kernel-level filesystem view isolation
 * Copyright (C) 2026 BaoMaoCat
 */
#ifndef _LINUX_ISOLATION_H
#define _LINUX_ISOLATION_H

#include <linux/cred.h>
#include <linux/types.h>

struct nsproxy;
struct inode;

/* isolview: per-node captured st_dev.  The view
 * flattens many real filesystems into one superblock, so i_sb->s_dev is
 * the instance M-row dev and is wrong for nodes owned by another real
 * mount; this returns the owning mount's captured dev. */
dev_t isolview_inode_dev(struct inode *inode);

struct mnt_namespace;

/* isolview instance readout (D件): iterate the live isolview instances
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

/* isolview mount accounting (fill_super +1 / put_super -1) so unregister
 * can refuse (-EBUSY) while a view is still mounted.  A mount in a
 * not-yet-registered ns creates a count-only entry. */
struct mnt_namespace;
int isolation_view_mnt_ref(struct mnt_namespace *mnt_ns, int delta);

struct vfsmount;

/* Live capacity source for the virtual disk: an f2fs-backed
 * mount inside the registered ns whose statfs reflects the real /data
 * f2fs.  Subtract foreign project deltas here. */
struct path;
const struct path *isolation_disk_src(void);

/* isolation_ns_is: is @ns one of the view mount-namespaces
 * (registered or merely mounted)? */
bool isolation_ns_is(struct mnt_namespace *ns);

/* Captured uts (uname(2) release/version replay).  Readers
 * in a view ns get the ktrace-frozen stock strings; everyone
 * else sees the live kernel identity (negative control). */
struct new_utsname;
void isolation_uts_fill(struct new_utsname *name);

/* Project-registry delta.  Usage growth of every non-self project
 * on @sb since deploy, in fs blocks -- added back to live capacity so
 * foreign containers stay invisible. */
struct super_block;
long isolation_proj_foreign_delta_blocks(struct super_block *sb);

/* Register captured mount IDs when loading devmap. Repeated registrations
 * are idempotent. Host readers get -1 to keep the original mount ID. */
struct path;
void isolation_golden_register_dev(dev_t dev, int mnt_id);
int isolation_golden_mnt_id(struct path *path);

struct inode;

/* Reader-in-isolated-view predicate (lockless,
 * atomic-safe).  True when current's mnt_ns is ANY view
 * (registered ∪ mounted).  Identity replays gate on this so
 * host-side tools see local truth while the isolated view keeps
 * the replay. */
bool isolation_view_reader(void);

extern void (*isolation_handler)(uid_t uid);

#endif /* _LINUX_ISOLATION_H */
