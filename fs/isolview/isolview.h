/* SPDX-License-Identifier: GPL-2.0 */
/*
 * IsolView: Android kernel-level filesystem view isolation
 * Copyright (C) 2026 BaoMaoCat
 */
#ifndef _FS_ISOLVIEW_H
#define _FS_ISOLVIEW_H

#include <linux/types.h>
#include <linux/fs.h>
#include <linux/statfs.h>
#include <linux/atomic.h>
#include <linux/cred.h>
#include <linux/list.h>
#include <linux/rbtree.h>
#include <linux/spinlock.h>
#include <linux/percpu.h>
#include <linux/preempt.h>
#include <linux/rcupdate.h>
#include <linux/string.h>

/*
 * isolview -- identity superblock (base + delta + superblock).
 *
 * One mount may serve several independently sourced subtrees.  The node
 * table is the whitelist: in the tree = visible, not in the tree =
 * ENOENT (D-7).  Metadata is painted from capture values only (D-3);
 * content is delegated to erofs (V1.6, not wired yet).
 */

#define ISOLVIEW_MAGIC		0x69736f6c	/* "isol", internal only */
#define ISOLVIEW_NAME_MAX	255
/* Synthetic delta inode numbers start above the 32-bit capture range. */
#define ISO_INO_SYNTH_BASE	(1ULL << 32)
/* Derive PID directory inode numbers from the tgid for both stat and readdir.
 * Reserve high bits beyond the range of the zero-based new_ino counter. */
#define ISO_INO_PID_BASE	(1ULL << 42)
#define ISO_INO_PID(tgid)	(ISO_INO_PID_BASE + (u64)(tgid))
/* pid_entry_nlink(tgid_base_stuff) = 2 + 7 directories on the test device. */
#define ISO_PID_DIR_NLINK	9

#define ISO_APK_PKG_MAX		64
#define ISO_PT_RULE_MAX		32
#define ISO_PT_HIDE_MAX		64
#define ISO_PT_ALLOW_MAX	64

/* Unified read-only live passthrough rule flags (pt= mount option). */
#define ISO_PT_RO		BIT(0)	/* read-only subtree */
#define ISO_PT_CROSS_MNT	BIT(1)	/* cross host submounts */
#define ISO_PT_REAL_MMAP	BIT(2)	/* ovl_mmap: vma_set_file(vma, real) */
#define ISO_PT_REVAL_PATH	BIT(3)	/* revalidate path+mnt under parent */
#define ISO_PT_APK_WHITELIST	BIT(4)	/* two-level /data/app apk_pkg= filter */
#define ISO_PT_DEV		BIT(5)	/* /dev passthrough: chr/blk special + sock deref + ro reg/dir */
#define ISO_PT_DEV_WL		BIT(6)	/* /dev allowlist filter (with optional pt_allow=) */

struct isolview_info;
struct iso_node;

struct iso_pt_ops {
	bool (*allow_name)(struct isolview_info *info, struct iso_node *dir,
			   const char *name, int len, u8 depth);
	bool (*allow_lookup)(struct isolview_info *info, struct iso_node *parent,
			     const char *name, int len, u8 depth,
			     const struct path *real);
	bool (*need_filter_dir)(u8 depth);
	bool (*need_reval_path)(u8 depth);
};

struct iso_pt_rule {
	char			*path;
	u32			flags;
	const struct iso_pt_ops	*ops;
};

/* Single-source mount snapshot override (mntinfo= overrides EROFS nid). */
enum iso_baseline_kind {
	ISO_BASE_NONE = 0,
	ISO_BASE_MOUNTINFO = 1,
	ISO_BASE_MOUNTS = 2,
	ISO_BASE_OVERRIDE = 3,
	ISO_BASE_MOUNTSTATS = 4,
};

enum iso_dyn_kind {
	ISO_DYN_NONE = 0,
	ISO_DYN_MEMINFO,
	ISO_DYN_UPTIME,
	ISO_DYN_STAT,
	ISO_DYN_LOADAVG,
	ISO_DYN_BATT_CAP,
	ISO_DYN_BATT_STATUS,
	ISO_DYN_BATT_VOLT,
	ISO_DYN_BATT_CURR,
	ISO_DYN_BATT_TEMP,
	ISO_DYN_BATT_CHARGE,
	ISO_DYN_THERMAL_TEMP,
	ISO_DYN_MALI_FREQ,
	ISO_DYN_MALI_UTIL,
	ISO_DYN_UUID,
	ISO_DYN_CPU_FREQ,
	ISO_DYN_CPU_MIN_FREQ,
	ISO_DYN_CPU_MAX_FREQ,
	ISO_DYN_CPU_TIME_IN_STATE,
	ISO_DYN_CPU_TOTAL_TRANS,
};

struct iso_dyn_state;

struct iso_dyn_cfg {
	bool	enabled;
	u32	mem_total_mb;	/* 0 = follow host */
	s64	uptime_off_sec;	/* signed offset in seconds */
	u32	batt_cap;	/* 0 = follow host; 1..100 = virtualized battery */
	s32	temp_off_mc;	/* millidegrees C offset */
	u32	gpu_bias;	/* 0..100 utilization bias */
	u64	mount_ktime_ns;	/* ktime_get_boottime_ns() at mount */
	struct iso_dyn_state *state;
};

struct iso_space {
	bool		enabled;
	bool		enforce;	/* return -ENOSPC when exceeding pool */
	bool		clamp_phys;	/* cap bfree/bavail by physical live statfs */
	u32		total_mb;	/* virtual /data+/storage pool MiB */
	u32		base_mb;	/* 0 = auto-sum T0 blocks */
	u32		rsv_mb;		/* reserved margin MiB (default 128) */
	u64		total_blocks;	/* 4 KiB blocks */
	u64		base_blocks;
	u64		rsv_blocks;
	u64		total_inodes;
	u64		base_inodes;
	atomic64_t	delta_sectors;		/* live 512B sectors in delta */
	atomic64_t	reclaimed_sectors;	/* 512B sectors reclaimed from T0 */
	atomic64_t	delta_inodes;		/* live delta entries */
};

/* Track delta state and base provenance in one lifecycle state.
 * Keep forwarding separate so an alias lookup can bind and unbind
 * FWD_LIVE on a captured entry without losing its provenance. */
enum node_state {
	NODE_ABSENT = 0,	/* No identity yet. */
	NODE_BASE,		/* Frozen snapshot entry. */
	NODE_DELTA,		/* New or revived delta entry. */
	NODE_BASE_DELTA,	/* Base row with a materialized or promoted binding. */
	NODE_GONE,		/* Delta deleted. Never fall back to base. */
};

/* Forwarding state is independent of node lifetime.
 * NONE has no binding. LIVE forwards content. PERM forwards only
 * permission checks. DEAD caches a miss to avoid repeating the lookup.
 * A non-NULL fwd.dentry always holds a reference to release. */
#define FWD_NONE	0
#define FWD_LIVE	1
#define FWD_PERM	2
#define FWD_DEAD	3
#define FWD_ALIAS	4	/* Casefold or ZWSP alias. Check permissions
				 * using its raw name on the live filesystem
				 * (e.g. FUSE Android/<ZWSP>data). Use the canonical
				 * node for data and lookup. Omit aliases from readdir. */

/* Only iso_label_take() in xattr.c sets the label exposed to readers.
 * The backing xattr identifies the delta domain (mt_delta_file).
 * Never copy it into the view label during a rebind or scan. */
enum iso_label_src {
	ISO_LABEL_NONE = 0,	/* No view label. */
	ISO_LABEL_T0,		/* Frozen capture. Derived labels cannot replace it. */
	ISO_LABEL_BIRTH,	/* Type inherited from parent at creation. */
	ISO_LABEL_LIVE,		/* Refreshed from the live source. */
	ISO_LABEL_SET,		/* Only explicit setxattr can override T0. */
};

/*
 * Audit each new FWD_LIVE/FWD_ALIAS operation here. Missing forwarding can
 * cause EIO, empty targets or missing labels that prevent zygote startup.
 *
 *   getattr        inode.c  vfs_getattr(&node->obj->fwd)
 *   lookup         namei.c  fwd_lookup(&parent->obj->fwd)
 *   rename         namei.c  fwd_lookup(op/np)
 *   iterate        namei.c  iterate_dir(real)
 *   dir release    namei.c  fput(private_data)
 *   open           file.c   dentry_open(&node->obj->fwd) -> private_data
 *   file release   file.c   fput(private_data)
 *   read_iter      file.c   private_data (real file held since open)
 *   write_iter     file.c   private_data (same file)
 *   get_link       inode.c  ri->i_op->get_link(rd, ri, done)
 *   read_folio     file.c   read_mapping_folio(real mapping)
 *   xattr get      xattr.c  node->obj->label from the real inode via
 *                          security_inode_getsecurity at attach time
 *   listxattr      xattr.c  list if node->obj->label is set
 *
 * For FWD_LIVE, get stat data, content, links and labels from the real
 * inode via node->obj->fwd, never from captured fields. Cache the label
 * at attach time since genfscon has no on-disk xattr for vfs_getxattr.
 */

/* iso_object.home points back to the canonical link. */
struct iso_node;
struct isolview_info;
struct isolview_backend;
struct mnt_namespace;

/* An object holds identity, mutable state and directory children.
 * All links to the same object share these fields without copying them. */
struct iso_object {
	u64			ino;
	u64			nid;	/* erofs content id (0 = no content;
					 * mkfs may assign a nid different from ino) */
	u32			mode;	/* stx_mode: type + perms */
	u32			uid;
	u32			gid;
	u32			nlink;
	u64			size;
	u64			blocks;
	struct timespec64	atime;
	struct timespec64	mtime;
	struct timespec64	ctime;
	struct timespec64	btime;
	u32			mask;
	u64			attr;
	u64			amask;
	u32			rdev_major;
	u32			rdev_minor;
	dev_t			dev;	/* Real device from mountinfo field 3.
					 * Fall back to the M row without a devmap. */
	enum node_state		state;	/* Authoritative state during this mount. */
	/* bind_lock guards delta_d, state, fwd, label, label_src and target.
	 * Binding, unbinding, label/target updates and node_kill update
	 * pointers and state together. Readers take references via delta_dget,
	 * fwd_get or iso_label_dup. Lock order:
	 *   VFS dir inode_lock -> info->tree_lock -> obj->bind_lock.
	 * Never nest bind_lock -> tree_lock. Only dget/memcpy is safe under
	 * spinlocks. Run dput, path_put and kfree after unlocking. */
	spinlock_t		bind_lock;
	struct dentry		*delta_d;	/* Referenced backing dentry. */
	char			*target;/* symlink target or NULL */
	char			*label;		/* SELinux context exposed to readers. */
	u8			label_src;	/* Authoritative ISO_LABEL_* source. */
	struct inode		*inode;	/* current generation, under bind_lock */
	u32			inode_count; /* all generations, under tree_lock */
	u32			detached_children; /* pins the parent of open unlinks */
	bool			private_leaf; /* created here, never shared */
	bool			alias_exposed; /* borrowed outside the canonical dir lock */
	bool			detached; /* removed from rb tree, awaiting last inode */
	struct path		fwd;		/* Real dentry and mount. */
	u8			fwd_state;	/* FWD_* */
	u8			casefold;	/* 0=unknown 1=no 2=yes（live IS_CASEFOLDED） */
	pid_t			fwd_pid;	/* Task fixed at creation by fwd_lookup. */
	struct rb_root		children;
	/* Per-task faces follow the procfs task_to_inode model.
	 * iget5 distinguishes objects by name, tgid and start_time.
	 * The start time prevents matches after PID reuse. */
	u8			baseline; /* ISO_BASE_*: per-view read-only override */
	const char		*override_data; /* borrowed from info->snapshot */
	size_t			override_len;
	bool			live_readonly;
	u8			dyn_kind;	/* ISO_DYN_* */
	u8			dyn_idx;	/* zone/sensor index */
	const struct iso_pt_rule *pt_rule;
	u8			pt_depth;
	bool			face_inst;
	u8			face_idx;
	pid_t			face_tgid;
	u64			face_start;
	/* Object lifetime is independent of the captured stat link count.
	 * nlinks counts nodes (home and aliases) and drops with each link.
	 * home identifies the canonical link in O(1) via node == node->obj->home.
	 * link tracks every object, including orphans, for teardown.
	 * backend identifies the region chosen at creation and shared by aliases.
	 */
	u32			nlinks;
	struct iso_node		*home;
	union {
		struct list_head link;
		struct rcu_head rcu; /* only after removal from info->objects */
	};
	struct isolview_backend	*backend;
};

/* Each path component has a node with its own name, parent and rb link.
 * iso_node_rel_dup builds relative paths on demand so rename need not
 * update descendants. An alias has node != node->obj->home and needs
 * no separate pointer to the canonical link. */
struct iso_node {
	struct rb_node		rb;	/* sibling linkage in parent */
	struct iso_node		*parent;
	char			*name;	/* unescaped single component */
	union {
		struct list_head link;
		struct rcu_head rcu; /* only after removal from info->nodes */
	};
	struct iso_object	*obj;
};

static inline bool fwd_is_live(const struct iso_object *obj)
{
	return READ_ONCE(obj->fwd_state) == FWD_LIVE;
}

/* Only FWD_LIVE forwards content. FWD_ALIAS delegates permission checks
 * only. Use the canonical node for data and listings to keep reads in view. */
static inline bool fwd_content_live(const struct iso_object *obj)
{
	return READ_ONCE(obj->fwd_state) == FWD_LIVE;
}

static inline bool fwd_is_bound(const struct iso_object *obj)
{
	return READ_ONCE(obj->fwd.dentry) != NULL;
}

/* Keep T0 name and content protection separate.
 * Reject unlink, rmdir, rename and link with -EROFS at the operation
 * layer where the victim is known. IS_IMMUTABLE would instead return
 * -EPERM before DAC checks.
 * Reject write opens and setattr materialization on captured content
 * with -EROFS in the permission hook, before DAC, matching the order
 * of sb_permission and mnt_want_write on a read-only mount.
 * T0 directories (nid == 0) still support create and chmod in the
 * delta layer even though their names remain immutable. */
static inline bool t0_name_immutable(struct iso_node *node)
{
	enum node_state st = READ_ONCE(node->obj->state);

	return st == NODE_BASE || st == NODE_BASE_DELTA;
}

static inline bool t0_content_ro(struct iso_node *node)
{
	return READ_ONCE(node->obj->nid) != 0 ||
	       READ_ONCE(node->obj->baseline) ||
	       READ_ONCE(node->obj->dyn_kind) != ISO_DYN_NONE;
}

/* Store the object (the iget key) in i_private for the inode lifetime.
 * A hard link can outlive the original home node. Resolve the current
 * node via obj->home so removing that link leaves no stale pointer. */
static inline struct iso_object *iso_inode_obj(const struct inode *inode)
{
	return inode->i_private;
}

static inline struct iso_node *iso_inode_node(const struct inode *inode)
{
	struct iso_object *obj = inode->i_private;

	return obj ? READ_ONCE(obj->home) : NULL;
}


/* Map each mount point to its real device and captured mount ID
 * for consistent reporting across mountinfo and inode queries. */
struct isolview_devent {
	dev_t		dev;
	char		*path;	/* unescaped mount point */
	int		mnt_id;	/* Captured ID used for replay and reporting. */
	bool		readonly;	/* mountinfo field 4 contains "ro" */
};

/* For serve_list I rows, intercept basenames under forwarded directories
 * and serve the captured E node (nid > 0). Do not forward mountinfo,
 * mountstats or mounts from the live PID tree. Like L entries, these
 * mappings are populated at load time and read only during lookup. */
struct isolview_face {
	char		*name;	/* Basename, e.g. "mountinfo". */
	struct iso_node	*node;	/* Canonical node. */
};

/* M row: captured mount identity of this instance */
struct isolview_mnt {
	u32	dev_major;
	u32	dev_minor;
	char	s_id[32];
	long	f_type;
	long	f_flags;
	int	fsid[2];
	long	f_bsize;
	u64	f_blocks;
	u64	f_bfree;
	u64	f_bavail;
	u64	f_files;
	u64	f_ffree;
};

struct isolview_res;
struct isolview_snapshot;

/* One region owns its paths. The array is fixed before tree construction;
 * nodes borrow entries until tree teardown, including aliases and open unlinks.
 */
struct isolview_backend {
	struct iso_node		*root;	/* borrowed from the instance tree */
	struct isolview_info	*info;
	size_t			scope_len;
	char			*scope;	  /* unescaped, e.g. "/data" or "/" */
	char			*nodes_str;	/* mount opt: nodes= (.mnt.fixed) */
	char			*live_str;	/* mount opt: live= (delegate root) */
	u8			casefold_default; /* Fold all names on this FUSE instance. */
	struct isolview_mnt	mnt;
	struct path		base_root;	/* pinned EROFS content source */
	struct path		statfs_root;	/* optional, falls back to M row */
	char			*delta_abs;	/* view-wide delta directory */
	char			*delta_root_str; /* Absolute delta path plus scope. */
	struct path		delta_root;	/* Lookup root held by fill_super. */
	struct path		live_root; /* procfs root for PID forwarding (live=). */
	struct file		*live_root_file; /* Pinned across moves by filp_open. */
};

struct isolview_info {
	struct iso_node		*root;	/* scope node == instance root */
	/* tree_lock protects the child rb trees and node and object lists.
	 * fwd_lookup can attach nodes under a shared directory lock. The VFS
	 * requires ->lookup to return with that lock still shared, so the
	 * filesystem must serialize its own changes.
	 *   - Only change tree/list pointers and call kfree under the lock.
	 *     Allocate and run iso_obj_free (path_put/dput) outside it.
	 *   - Lock order: VFS dir inode_lock -> info->tree_lock -> obj->bind_lock.
	 *   - Single-threaded fill_super and put_super after shrink and
	 *     eviction need no locking. */
	spinlock_t		tree_lock;
	struct list_head	nodes;	/* All nodes for teardown. */
	struct list_head	objects;/* All objects for teardown. */
	dev_t			anon_dev; /* get_anon_bdev value, restored at kill */
	const char		*servelist_str;	/* mount opt: servelist= (NULL if off) */
	struct mnt_namespace	*view_ns; /* S12/MC: ns this view was mounted
					 * into; gate accounting hold/drop.
					 * Pinned by the view entry. */
	atomic64_t		new_ino;  /* Inode sequence for new delta entries. */
	const struct cred	*cred;	  /* Mounter credentials for backing I/O. */
	struct path		real_root; /* Real root pinned at mount for quota
					    * lookup of captured files. */
	struct path		sys_root;  /* Host /sys pinned at mount (survives
					    * MNT_DETACH of old root). */
	struct isolview_face	*faces;		/* serve_pass basename to node map. */
	int			n_faces;
	struct isolview_res	*res;
	u64			view_cookie;
	struct isolview_snapshot *snapshot;
	/* Borrowed aliases keep regular reads independent of snapshot locking. */
	const char		*mntinfo_text;
	size_t			mntinfo_len;
	const char		*mounts_text;
	size_t			mounts_len;
	const char		*mountstats_text;
	size_t			mountstats_len;
	char			**apk_pkgs;
	unsigned int		nr_apk_pkgs;
	struct iso_pt_rule	*pt_rules;
	unsigned int		nr_pt_rules;
	char			**pt_hides;
	unsigned int		nr_pt_hides;
	char			**pt_allows;
	unsigned int		nr_pt_allows;
	struct iso_dyn_cfg	dyn;
	struct iso_space	space;
	char			uts_release[65];
	char			uts_version[65];
	char			gpu_node[64];
	char			bat_node[64];
	char			view_boot_id[37];
	char			view_boot_id_line[38];
	char			host_boot_id[37];
	char			view_ashmem_name[44];
	char			host_ashmem_name[44];
	unsigned int		nr_backends;
	struct isolview_backend	backends[];
};

/* Pure in-module lock-order and atomic-sleep guards (KMI-safe).
 * Compiles to plain spin_lock/spin_unlock when CONFIG_ISOLVIEW_DEBUG=n. */
#ifdef CONFIG_ISOLVIEW_DEBUG
DECLARE_PER_CPU(int, iso_tree_depth);
DECLARE_PER_CPU(int, iso_bind_depth);

static inline void iso_tree_lock(struct isolview_info *info)
{
	preempt_disable();
	WARN_ON_ONCE(__this_cpu_read(iso_bind_depth) > 0);
	WARN_ON_ONCE(__this_cpu_read(iso_tree_depth) > 0);
	preempt_enable();
	spin_lock(&info->tree_lock);
	__this_cpu_inc(iso_tree_depth);
}

static inline void iso_tree_unlock(struct isolview_info *info)
{
	WARN_ON_ONCE(__this_cpu_read(iso_tree_depth) <= 0);
	__this_cpu_dec(iso_tree_depth);
	spin_unlock(&info->tree_lock);
}

static inline void iso_bind_lock(struct iso_object *obj)
{
	preempt_disable();
	WARN_ON_ONCE(__this_cpu_read(iso_bind_depth) > 0);
	preempt_enable();
	spin_lock(&obj->bind_lock);
	__this_cpu_inc(iso_bind_depth);
}

static inline void iso_bind_unlock(struct iso_object *obj)
{
	WARN_ON_ONCE(__this_cpu_read(iso_bind_depth) <= 0);
	__this_cpu_dec(iso_bind_depth);
	spin_unlock(&obj->bind_lock);
}

static inline void iso_might_sleep(void)
{
	WARN_ON_ONCE(in_atomic() || irqs_disabled() || rcu_preempt_depth());
}
#else
static inline void iso_tree_lock(struct isolview_info *info)
{
	spin_lock(&info->tree_lock);
}

static inline void iso_tree_unlock(struct isolview_info *info)
{
	spin_unlock(&info->tree_lock);
}

static inline void iso_bind_lock(struct iso_object *obj)
{
	spin_lock(&obj->bind_lock);
}

static inline void iso_bind_unlock(struct iso_object *obj)
{
	spin_unlock(&obj->bind_lock);
}

static inline void iso_might_sleep(void)
{
}
#endif

int isolview_cache_init(void);
void isolview_cache_destroy(void);

/* Legacy mount options describe exactly one region. */
static inline struct isolview_backend *iso_primary(struct isolview_info *info)
{
	return &info->backends[0];
}

static inline struct isolview_backend *iso_backend(const struct iso_node *node)
{
	return node->obj->backend;
}

static inline bool iso_pt_dev_rw(const struct iso_node *node)
{
	return node->obj->pt_rule &&
	       (node->obj->pt_rule->flags & ISO_PT_DEV) &&
	       (S_ISCHR(node->obj->mode) || S_ISBLK(node->obj->mode) ||
		S_ISSOCK(node->obj->mode) || S_ISFIFO(node->obj->mode));
}

static inline bool iso_readonly(const struct iso_node *node)
{
	if (iso_pt_dev_rw(node))
		return false;
	return (iso_backend(node)->mnt.f_flags & ST_RDONLY) ||
	       node->obj->baseline || node->obj->live_readonly ||
	       node->obj->dyn_kind != ISO_DYN_NONE;
}

/* Match only immediate children of the owning region root. */
static inline bool iso_node_is_root_named(struct iso_node *node,
					  const char *name)
{
	return node->parent && node->parent == iso_backend(node)->root &&
	       !strcmp(node->name, name);
}

bool isolview_pid_visible(struct isolview_info *info, struct task_struct *task);
/* getattr skips live forwarding for task-derived PID directories. */
bool iso_node_is_pid_dir(struct iso_node *node);

/* tree.c */
int isolview_tree_load(struct isolview_info *info);
struct iso_node *iso_find_abs(struct iso_node *root, const char *scope,
			      const char *abspath);
struct isolview_backend *iso_backend_for_path(struct isolview_info *info,
					      const char *path);

/* passthrough.c */
bool isolview_pt_valid_path(const char *path);
int isolview_pt_parse_rule(const char *spec, char **path_out, u32 *flags_out);
int isolview_pt_resolve_child(const struct iso_pt_rule *rule,
			      const struct path *base,
			      const char *name, int len,
			      struct path *out);
bool isolview_pt_hidden(struct isolview_info *info, struct iso_node *parent,
			const char *name, int len);
int isolview_pt_init(struct isolview_info *info);
bool isolview_valid_uuid(const char *s);
int isolview_boot_id_init(struct isolview_info *info);
void isolview_pt_release(struct isolview_info *info);
struct dentry *isolview_pt_lookup(struct dentry *dentry, struct iso_node *parent);
int isolview_pt_iterate(struct iso_node *dirn, struct file *real,
			struct dir_context *ctx);
int isolview_pt_mmap(struct file *file, struct vm_area_struct *vma);
int isolview_pt_revalidate(struct iso_node *node, const struct path *fp,
			   unsigned int flags);
struct dentry *isolview_fwd_publish(struct dentry *dentry,
				    struct iso_node *parent,
				    struct path *real,
				    struct kstat *st,
				    const struct iso_pt_rule *rule,
				    u8 depth, bool readonly,
				    pid_t fwd_pid, u64 face_start);
struct iso_node *iso_transient_acquire(struct iso_node *parent,
				       const char *name,
				       struct path *real,
				       struct kstat *st,
				       const struct iso_pt_rule *rule,
				       u8 depth, bool readonly,
				       pid_t fwd_pid, u64 face_start);
struct iso_node *iso_pid_acquire(struct iso_node *parent, const char *name,
				 u64 start_time);
int iso_iterate_live(struct iso_node *dir, struct file *real,
		     struct dir_context *ctx);
int isolview_snapshot_load(struct isolview_info *info, const char *mntinfo,
			   const char *servelist);
void isolview_snapshot_release(struct isolview_info *info);
dev_t isolview_dev_for_node(struct isolview_info *info, struct iso_node *node);
dev_t isolview_dev_for_abs(struct isolview_info *info, const char *path);
bool isolview_node_mnt_ro(struct isolview_info *info, struct iso_node *node);
void isolview_serve_free(struct isolview_info *info);
void isolview_faces_free(struct isolview_info *info);
int isolview_serve_pass(struct isolview_info *info);
int fwd_bind_live(struct iso_node *node);
void isolview_tree_free(struct isolview_info *info);
struct iso_node *iso_node_find(struct iso_node *dir, const char *name);
struct iso_node *iso_name_collides(struct isolview_info *info,
			      struct iso_node *dir, const char *name);
/* Resolve FWD_ALIAS by folded name under its parent to avoid stale pointers. */
static inline struct iso_node *iso_alias_canon(struct isolview_info *info,
					       struct iso_node *alias)
{
	if (!alias || !alias->parent)
		return NULL;
	return iso_name_collides(info, alias->parent, alias->name);
}
char *iso_node_rel_dup(struct iso_node *node);
char *iso_rel_into(struct iso_node *node, const char *leaf, char *buf, size_t size);
/* fs/internal.h helper exported by namei.c for dentry/mount-relative lookup. */
extern int vfs_path_lookup(struct dentry *, struct vfsmount *, const char *,
			   unsigned int, struct path *);
char *iso_rel_join(struct iso_node *parent, const char *name);
struct iso_node *iso_node_attach(struct iso_node *parent, const char *name);
struct iso_node *iso_node_alloc_detached(struct iso_node *parent);
int iso_node_rekey(struct iso_node *node, struct iso_node *np,
		   const char *new_name);
void iso_name_dead(struct iso_node *node, bool keep_in_tree);
void iso_node_drop(struct iso_node *node);
void iso_obj_put_inode(struct iso_object *obj);

/* inode.c + namei.c */
struct inode *isolview_iget(struct super_block *sb, struct iso_node *node);
struct inode *isolview_face_iget(struct super_block *sb, struct iso_node *node);
struct inode *isolview_face_inode_get(struct isolview_info *info,
				     struct super_block *sb, int face_idx,
				     struct iso_node *parent);
void iso_face_node_free(struct iso_node *node);
void isolview_evict_inode(struct inode *inode);
void node_paint_stat(struct isolview_info *info, struct iso_node *node,
		     struct kstat *st);
void node_paint_label_live(struct iso_node *node, struct inode *src);
void isolview_face_born(struct iso_node *node);
void fwd_unbind(struct iso_node *node);
struct dentry *isolview_lookup(struct inode *dir, struct dentry *dentry,
			       unsigned int flags);
int isolview_create(struct user_namespace *mnt_userns, struct inode *dir,
		    struct dentry *dentry, umode_t mode, bool excl);
int isolview_mkdir(struct user_namespace *mnt_userns, struct inode *dir,
		   struct dentry *dentry, umode_t mode);
long isolview_ioctl(struct file *file, unsigned int cmd, unsigned long arg);
int isolview_tmpfile(struct user_namespace *mnt_userns, struct inode *dir,
		     struct file *file, umode_t mode);
int isolview_link(struct dentry *old_dentry, struct inode *dir,
		  struct dentry *dentry);
int isolview_unlink(struct inode *dir, struct dentry *dentry);
int isolview_rmdir(struct inode *dir, struct dentry *dentry);
int isolview_symlink(struct user_namespace *mnt_userns, struct inode *dir,
		     struct dentry *dentry, const char *symname);
int isolview_rename(struct user_namespace *mnt_userns, struct inode *old_dir,
		    struct dentry *old_dentry, struct inode *new_dir,
		    struct dentry *new_dentry, unsigned int flags);
struct iso_node *iso_node_alias(struct isolview_info *info,
				struct iso_node *parent, const char *name,
				struct iso_node *target);
extern const struct inode_operations isolview_dir_inode_ops;
extern const struct inode_operations isolview_file_inode_ops;
extern const struct inode_operations isolview_symlink_inode_ops;
extern const struct dentry_operations isolview_dentry_ops;
extern const struct file_operations isolview_dir_ops;
extern const struct file_operations isolview_file_ops;

/* file.c: polymorphic object strategy ops + erofs/delta I/O */
struct iso_obj_ops {
	const char *name;
	int (*open)(struct isolview_info *info, struct iso_node *node,
		    struct file *file);
	int (*release)(struct iso_node *node, struct file *file);
	ssize_t (*read_iter)(struct kiocb *iocb, struct iov_iter *to);
	int (*read_folio)(struct isolview_info *info, struct iso_node *node,
			  struct file *file, struct folio *folio);
	int (*mmap)(struct iso_node *node, struct file *file,
		    struct vm_area_struct *vma);
	int (*getattr)(struct iso_node *node, struct user_namespace *mnt_userns,
		       const struct path *path, struct kstat *stat,
		       u32 request_mask, unsigned int flags);
	int (*setattr)(struct isolview_info *info, struct iso_node *node,
		       struct user_namespace *mnt_userns,
		       struct dentry *dentry, struct iattr *attr);
};

extern const struct iso_obj_ops iso_override_ops;
extern const struct iso_obj_ops iso_passthrough_ops;
extern const struct iso_obj_ops iso_delta_ops;
extern const struct iso_obj_ops iso_erofs_ops;
extern const struct iso_obj_ops iso_dyn_ops;
int isolview_dyn_init(struct isolview_info *info);
void isolview_dyn_exit(struct isolview_info *info);
bool isolview_space_owns(const struct isolview_backend *be);
void isolview_space_init(struct isolview_info *info);
void isolview_space_account_delta_blocks(struct isolview_info *info,
					 const struct isolview_backend *be,
					 u64 old_sectors, u64 new_sectors);
void isolview_space_on_delta_create(struct isolview_info *info,
				    const struct isolview_backend *be,
				    enum node_state prev_state,
				    u64 prev_base_sectors);
void isolview_space_on_kill(struct isolview_info *info,
			    const struct isolview_backend *be,
			    enum node_state prev_state,
			    u64 sectors);
int isolview_space_check_write(struct isolview_info *info,
			       const struct isolview_backend *be,
			       u64 add_bytes);
void isolview_space_statfs(struct isolview_info *info,
			   struct isolview_backend *be,
			   struct kstatfs *buf);
const struct iso_obj_ops *iso_node_ops(struct iso_node *node);

/* Shared helpers exported by inode.c / namei.c for strategy tables */
int iso_getattr_painted(struct iso_node *node, struct user_namespace *mnt_userns,
			const struct path *path, struct kstat *stat);
int iso_getattr_unhashed_or_painted(struct iso_node *node,
				    struct user_namespace *mnt_userns,
				    const struct path *path, struct kstat *stat,
				    u32 request_mask, unsigned int flags);
int iso_mmap_delegated(struct file *file, struct vm_area_struct *vma,
		       struct address_space *mapping);
int iso_mmap_generic(struct file *file, struct vm_area_struct *vma);

extern const struct address_space_operations isolview_a_ops;
int isolview_open(struct inode *inode, struct file *file);
int isolview_file_release(struct inode *inode, struct file *file);
int isolview_fsync(struct file *file, loff_t start, loff_t end, int datasync);
long isolview_fallocate(struct file *file, int mode, loff_t offset, loff_t len);
int isolview_quota_target(const struct path *path, struct path *target);
extern ssize_t isolview_read_iter(struct kiocb *iocb, struct iov_iter *to);
extern ssize_t isolview_write_iter(struct kiocb *iocb, struct iov_iter *from);
extern struct inode *erofs_iget(struct super_block *sb, u64 nid);

/* delta.c (V2) */
char *delta_path_dup(struct iso_node *node);
/* Take binding references under lock and release with dput/path_put.
 * Use these helpers for xattr, getattr, mmap, quota and open to avoid
 * dereferencing stale obj->delta_d or obj->fwd pointers. */
struct dentry *delta_dget(struct iso_object *obj);
/* Use the binding saved on open so read and fstat agree after detach.
 * Fall back to the current binding when the dentry has no saved face. */
struct dentry *delta_dget_face(struct iso_node *node,
				   struct dentry *view_dentry);
void delta_face_stamp(struct dentry *view_dentry, struct dentry *real);
bool fwd_get(struct iso_object *obj, struct path *out);
struct file *delta_open(struct isolview_info *info, struct iso_node *node,
			int flags, umode_t mode);
int delta_mkdir_p(struct isolview_info *info, struct iso_node *node, bool self);
int delta_mkdir_p_mode(struct isolview_info *info, struct iso_node *node,
		       bool self, umode_t mode);
int delta_unlink(struct isolview_info *info, struct iso_node *node);
int delta_rmdir(struct isolview_info *info, struct iso_node *node);
int delta_link(struct isolview_info *info, struct iso_node *src,
	       struct iso_node *dst);
int delta_symlink(struct isolview_info *info, struct iso_node *node,
		  const char *symname);
int delta_tmpfile(struct isolview_info *info, struct iso_node *parent,
		  struct iso_node *node, umode_t mode);
int delta_rename(struct isolview_info *info, struct iso_node *bind,
		 char *src_rel, struct iso_node *dst_parent,
		 const char *dst_rel, unsigned int flags);
int delta_materialize(struct isolview_info *info, struct iso_node *node);
/* Mark the name NODE_GONE but retain delta_d for fstat, ftruncate
 * and xattr operations on open descriptors. iso_obj_free in tree.c
 * releases the final backing reference via dput. */
void node_kill(struct iso_node *node);

/* Live forwarding or a state other than ABSENT or GONE implies existence. */
static inline bool node_exists(struct iso_node *s)
{
	enum node_state st = READ_ONCE(s->obj->state);

	return READ_ONCE(s->obj->fwd_state) == FWD_LIVE ||
	       (st != NODE_ABSENT && st != NODE_GONE);
}

/* GONE may retain a binding but cannot be materialized again. */
static inline bool delta_backed(struct iso_node *s)
{
	enum node_state st = READ_ONCE(s->obj->state);

	return st == NODE_DELTA || st == NODE_BASE_DELTA;
}

/* Refresh and forwarding can use delta_d even after unlink. */
static inline bool delta_bound(struct iso_node *s)
{
	return READ_ONCE(s->obj->delta_d) != NULL;
}

/* Sample state under the same lock as delta_dget before making decisions. */
static inline enum node_state iso_node_state(struct iso_node *s)
{
	enum node_state st;

	iso_bind_lock(s->obj);
	st = s->obj->state;
	iso_bind_unlock(s->obj);
	return st;
}
/* Materialization, mount reconciliation, mutation refresh and inode sync. */
int delta_scan_root(struct isolview_backend *be);
void delta_refresh(struct isolview_info *info, struct iso_node *node);
void delta_revive_dir(struct isolview_info *info, struct iso_node *node);
void isolview_inode_sync(struct iso_node *node);

/* SELinux label helpers in xattr.c. */
extern const struct xattr_handler *isolview_xattr_handlers[];
ssize_t isolview_listxattr(struct dentry *dentry, char *buf, size_t size);
void node_paint_live(struct iso_node *node, struct kstat *st);
void node_paint_attach(struct iso_node *node, struct inode *src,
		       struct kstat *st);
void node_paint_label(struct inode *inode, struct inode *dir,
		      struct iso_node *node, const struct qstr *name);
/* Take ownership of a kmalloc string and enforce label precedence. */
bool iso_label_take(struct iso_node *node, char *owned,
		    enum iso_label_src src);
void iso_label_clear(struct iso_node *node);
bool iso_label_has(struct iso_object *obj);
char *iso_label_dup(struct iso_object *obj);
void iso_label_birth(struct iso_node *node, struct iso_node *parent,
		     struct inode *inode);

#endif /* _FS_ISOLVIEW_H */
