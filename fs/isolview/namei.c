// SPDX-License-Identifier: GPL-2.0
/*
 * IsolView: Android kernel-level filesystem view isolation
 * Copyright (C) 2026 BaoMaoCat
 *
 * Lookup, directory enumeration and write operations.
 *
 * Delta entries take priority over the captured tree. If neither
 * layer contains a name, lookup returns ENOENT. A delta entry never
 * falls back to its base counterpart.
 * Unlink and rename operate on the delta backing store. Immutable
 * base entries return EROFS. Directory listings merge both layers
 * in sorted order, preferring delta entries.
 */
#include <linux/fs.h>
#include <linux/fs_types.h>
#include <linux/mount.h>
#include <linux/file.h>
#include <linux/falloc.h>
#include <linux/mm.h>
#include <linux/isolation.h>
#include <linux/namei.h>
#include <linux/delayed_call.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/list.h>
#include <linux/user_namespace.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/pid.h>
#include <linux/nsproxy.h>

#include "isolview.h"

/*
 * Refresh live fields from the delta backing file. Snapshot entries retain their
 * captured identity. New delta entries use synthetic inode numbers and track
 * backing ownership so chown and DAC checks agree.
 */
void node_paint_stat(struct isolview_info *info, struct iso_node *node,
		     struct kstat *st)
{
	node->obj->mode = st->mode;
	node->obj->size = st->size;
	node->obj->blocks = st->blocks;
	node->obj->atime = st->atime;
	node->obj->mtime = st->mtime;
	node->obj->ctime = st->ctime;
	if (!node->obj->ino) {
		node->obj->ino = ISO_INO_SYNTH_BASE +
			    atomic64_inc_return(&info->new_ino);
		node->obj->nlink = st->nlink;
		node->obj->btime = st->btime;
		node->obj->uid = from_kuid(&init_user_ns, st->uid);
		node->obj->gid = from_kgid(&init_user_ns, st->gid);
	} else if (node->obj->ino >= ISO_INO_SYNTH_BASE) {
		/*
		 * Refresh ownership and nlink after chown/link/unlink only for
		 * delta entries. Captured identities stay fixed.
		 */
		node->obj->uid = from_kuid(&init_user_ns, st->uid);
		node->obj->gid = from_kgid(&init_user_ns, st->gid);
		node->obj->nlink = st->nlink;
	}
}

/*
 * Initialize node metadata from live kstat once at bind time. Both fwd_lookup and
 * serve_pass use this path.
 */
void node_paint_live(struct iso_node *node, struct kstat *st)
{
	node->obj->mode = st->mode;
	node->obj->size = st->size;
	node->obj->blocks = st->blocks;
	node->obj->uid = from_kuid(&init_user_ns, st->uid);
	node->obj->gid = from_kgid(&init_user_ns, st->gid);
	node->obj->nlink = st->nlink;
	node->obj->atime = st->atime;
	node->obj->mtime = st->mtime;
	node->obj->ctime = st->ctime;
	node->obj->btime = st->btime;
	if (S_ISCHR(st->mode) || S_ISBLK(st->mode)) {
		node->obj->rdev_major = MAJOR(st->rdev);
		node->obj->rdev_minor = MINOR(st->rdev);
	}
}

/*
 * Always bind metadata and label together. Read kstat and the inode's LSM SID
 * (genfscon or xattr) from the same backing object. The xattr path exposes
 * node->obj->label.
 */
void node_paint_attach(struct iso_node *node, struct inode *src,
		       struct kstat *st)
{
	node_paint_live(node, st);
	node_paint_label_live(node, src);
}

void fwd_unbind(struct iso_node *node)
{
	struct iso_object *obj = node->obj;
	struct path old;
	struct inode *inode = NULL;
	bool put = false;

	iso_might_sleep();
	/* Clear pointers under lock, then call path_put outside it as it may sleep. */
	iso_bind_lock(obj);
	/* A non-NULL fwd.dentry owns a reference even for permission-only bindings. */
	if (obj->fwd.dentry) {
		old = obj->fwd;
		/* Clear stale pointers so a later bind sees an unbound node. */
		obj->fwd.dentry = NULL;
		obj->fwd.mnt = NULL;
		obj->fwd_state = FWD_NONE;
		if (obj->inode && !obj->delta_d)
			inode = igrab(obj->inode);
		put = true;
	}
	iso_bind_unlock(obj);
	if (put) {
		if (inode) {
			if (old.dentry->d_inode &&
			    inode->i_mapping == old.dentry->d_inode->i_mapping) {
				inode->i_data.a_ops = &isolview_a_ops;
				WRITE_ONCE(inode->i_mapping, &inode->i_data);
			}
			iput(inode);
		}
		path_put(&old);
	}
}

/* Pin the binding under lock. Return false if unbound. On success the caller must call path_put. */
bool fwd_get(struct iso_object *obj, struct path *out)
{
	iso_bind_lock(obj);
	/*
	 * Only LIVE and ALIAS permit content access, including i_mapping delegation
	 * at iget or mmap. Permission-only bindings must keep snapshot contents
	 * frozen.
	 */
	if (fwd_content_live(obj) && obj->fwd.dentry) {
		*out = obj->fwd;
		path_get(out);
		iso_bind_unlock(obj);
		return true;
	}
	iso_bind_unlock(obj);
	return false;
}

static bool name_is_numeric(const char *s)
{
	if (!*s)
		return false;
	for (; *s; s++)
		if (*s < '0' || *s > '9')
			return false;
	return true;
}

/*
 * Dynamic PID set P(V)
 *
 * A task belongs to the view if it shares the view's mount namespace. Like procfs
 * (fs/proc/base.c), derive the PID set on each access. Native readdir, lookup,
 * getattr and permission checks use has_pid_permissions() to hide inaccessible
 * PIDs.
 *
 * Enumerating children cached by fwd_lookup would include dead tasks and tasks
 * outside the view, so readdir could list a PID that stat cannot find. Derive the
 * PID listing from P(V) independently of cached nodes.
 */
bool isolview_pid_visible(struct isolview_info *info,
			  struct task_struct *task)
{
	struct nsproxy *n;
	bool ok = false;

	if (!task || !info->view_ns)
		return false;
	/* switch_task_namespaces() protects task->nsproxy with task_lock. */
	task_lock(task);
	n = task->nsproxy;
	if (n && isolation_owner(n->mnt_ns) == info->view_ns)
		ok = pid_alive(task);
	task_unlock(task);
	return ok;
}

static struct task_struct *isolview_task_by_name(const char *name)
{
	struct task_struct *task;
	int tgid;

	if (kstrtoint(name, 10, &tgid) || tgid <= 0)
		return NULL;
	rcu_read_lock();
	task = find_task_by_vpid((pid_t)tgid);
	if (task)
		get_task_struct(task);
	rcu_read_unlock();
	return task;
}

/* Only the procfs root has a dynamic PID range. */
static bool isolview_is_proc_root(struct iso_node *dirn)
{
	return dirn == iso_backend(dirn)->root && !strcmp(iso_backend(dirn)->scope, "/proc");
}

static bool isolview_is_mali_kprcs(struct iso_node *dirn)
{
	return dirn && dirn->name && !strcmp(dirn->name, "kprcs") &&
	       dirn->parent && dirn->parent->name &&
	       !strcmp(dirn->parent->name, iso_backend(dirn)->info->gpu_node) &&
	       !strcmp(iso_backend(dirn)->scope, "/sys");
}

/*
 * Derive PID directory metadata from the task, just as proc_pid_make_inode() and
 * pid_getattr() use the task and task_dump_owner() in fs/proc/base.c. This uses the
 * same source as readdir. Host hidepid or SELinux policy can deny live lookups even
 * when the task is visible in the view.
 */
static void node_paint_from_task(struct iso_node *node,
				 struct task_struct *task, int tgid)
{
	const struct cred *cred;

	node->obj->ino = ISO_INO_PID(tgid);
	node->obj->mode = S_IFDIR | 0555;
	node->obj->nlink = ISO_PID_DIR_NLINK;
	node->obj->size = 0;
	node->obj->blocks = 0;
	/* task_dump_owner defaults to cred->euid and cred->egid. */
	rcu_read_lock();
	cred = __task_cred(task);
	node->obj->uid = from_kuid(&init_user_ns, cred->euid);
	node->obj->gid = from_kgid(&init_user_ns, cred->egid);
	rcu_read_unlock();
}

/* A PID directory has fwd_pid set and is a direct child of /proc. */
bool iso_node_is_pid_dir(struct iso_node *node)
{
	return node->obj->fwd_pid && node->parent &&
	       isolview_is_proc_root(node->parent);
}

/* Report the creator as owner even if the mounter owns the backing file. */
static void node_paint_creator(struct iso_node *node)
{
	node->obj->uid = from_kuid(&init_user_ns, current_fsuid());
	node->obj->gid = from_kgid(&init_user_ns, current_fsgid());
}

/*
 * Bind a forwarded node on a successful backing lookup. Check procfs again on each
 * lookup so exited PIDs return ENOENT. Forward getattr and open to the live backing
 * object.
 */
static struct dentry *fwd_lookup(struct dentry *dentry, struct path *base,
				 struct iso_node *parent)
{
	struct path real;
	struct dentry *d;
	struct kstat st;

	inode_lock(base->dentry->d_inode);
	d = lookup_one_len(dentry->d_name.name, base->dentry,
			   dentry->d_name.len);
	inode_unlock(base->dentry->d_inode);
	if (IS_ERR(d))
		return d;
	if (d_is_negative(d)) {
		dput(d);
		return ERR_PTR(-ENOENT);
	}
	real.dentry = d;
	real.mnt = mntget(base->mnt);
	{
		int gerr = vfs_getattr(&real, &st, STATX_BASIC_STATS | STATX_BTIME, 0);

		if (gerr) {
			path_put(&real);
			return ERR_PTR((gerr == -EACCES || gerr == -EPERM) ?
				       gerr : -ENOENT);
		}
	}
	/* Preserve owning task across proc pid subtrees (task/<tid> shares cred). */
	return isolview_fwd_publish(dentry, parent, &real, &st, NULL, 0,
				    parent->obj->live_readonly,
				    parent->obj->fwd_pid,
				    parent->obj->face_start);
}

static void iso_paint_from_canon(struct iso_node *dst, struct iso_node *canon)
{
	dst->obj->ino = canon->obj->ino;
	dst->obj->mode = canon->obj->mode;
	dst->obj->uid = canon->obj->uid;
	dst->obj->gid = canon->obj->gid;
	dst->obj->nlink = canon->obj->nlink;
	dst->obj->size = canon->obj->size;
	dst->obj->blocks = canon->obj->blocks;
	dst->obj->atime = canon->obj->atime;
	dst->obj->mtime = canon->obj->mtime;
	dst->obj->ctime = canon->obj->ctime;
	dst->obj->btime = canon->obj->btime;
	dst->obj->dev = canon->obj->dev;
	dst->obj->attr = canon->obj->attr;
	dst->obj->amask = canon->obj->amask;
	dst->obj->rdev_major = canon->obj->rdev_major;
	dst->obj->rdev_minor = canon->obj->rdev_minor;
	{
		char *lbl = iso_label_dup(canon->obj);

		if (lbl)
			iso_label_take(dst, lbl, ISO_LABEL_LIVE);
	}
}

struct dentry *isolview_lookup(struct inode *dir, struct dentry *dentry,
			       unsigned int flags)
{
	struct iso_node *parent = iso_inode_node(dir);
	struct isolview_info *info = dir->i_sb->s_fs_info;
	struct iso_node *node;
	struct inode *inode;

	parent = parent->obj->home;
	/* Resolve alias children under the canonical view node to stay inside the view. */
	if (parent->obj->fwd_state == FWD_ALIAS) {
		parent = iso_alias_canon(info, parent);
		if (!parent) {
			d_add(dentry, NULL);
			return NULL;
		}
		parent = parent->obj->home;
	}

	/*
	 * Resolve numeric names under /proc from live tasks. Snapshot PID entries
	 * may refer to processes that have already exited.
	 */
	if (iso_backend(parent)->live_root.dentry && isolview_is_proc_root(parent) &&
	    name_is_numeric(dentry->d_name.name)) {
		/*
		 * Apply the same visibility test as readdir before attaching a
		 * node. Hidden PIDs return ENOENT except for the real parent, which
		 * returns EACCES. Otherwise a cached numeric name could survive
		 * after the PID disappears.
		 */
		struct task_struct *t =
			isolview_task_by_name(dentry->d_name.name);
		struct iso_node *node;
		struct inode *inode;
		int tgid = 0;

		if (!t || !isolview_pid_visible(info, t)) {
			bool is_parent = false;

			if (t) {
				rcu_read_lock();
				is_parent = isolview_is_real_parent(t);
				rcu_read_unlock();
				put_task_struct(t);
			}
			return ERR_PTR(is_parent ? -EACCES : -ENOENT);
		}
		if (kstrtoint(dentry->d_name.name, 10, &tgid))
			tgid = 0;
		/*
		 * Acquire with a temporary lookup pin (inode_count++) so
		 * concurrent evict_inode cannot reclaim the node before
		 * isolview_iget() finishes. PID reuse detaches the old node
		 * cleanly via iso_pid_acquire().
		 */
		node = iso_pid_acquire(parent, dentry->d_name.name,
				       t->start_time);
		if (!node) {
			put_task_struct(t);
			return ERR_PTR(-ENOMEM);
		}
		/*
		 * Bind first to get the procfs inode SID, then set task metadata.
		 * An unlabeled node can cause SELinux to deny
		 * selinux_android_setcontext in zygote and abort app startup with
		 * SIGABRT.
		 *
		 * Keep the live process domain (e.g. ksu or untrusted_app_30).
		 * Native procfs filters readdir through has_pid_permissions()
		 * independently of SELinux inode_getattr checks. A listed PID can
		 * therefore return EACCES on cross-domain stat. Do not replace its
		 * label with the /proc root label to avoid that denial.
		 */
		if (!fwd_bind_live(node)) {
			struct path fp = {};

			iso_bind_lock(node->obj);
			if (node->obj->fwd.dentry) {
				fp = node->obj->fwd;
				path_get(&fp);
			}
			iso_bind_unlock(node->obj);
			if (fp.dentry) {
				struct inode *ri = d_inode(fp.dentry);

				if (ri) {
					node_paint_label_live(node, ri);
					iso_bind_lock(node->obj);
					node->obj->fwd_state = FWD_LIVE;
					iso_bind_unlock(node->obj);
				} else {
					fwd_unbind(node);
				}
				path_put(&fp);
			}
		}
		/*
		 * If binding fails, inherit the /proc label instead of leaving the
		 * node unlabeled.
		 */
		if (!iso_label_has(node->obj)) {
			char *lbl = iso_label_dup(parent->obj);

			if (lbl)
				iso_label_take(node, lbl, ISO_LABEL_LIVE);
		}
		/* Override live identity with task metadata but keep the label. */
		node_paint_from_task(node, t, tgid);
		iso_bind_lock(node->obj);
		node->obj->face_start = t->start_time;
		node->obj->fwd_pid = tgid;
		iso_bind_unlock(node->obj);
		put_task_struct(t);
		inode = isolview_iget(dentry->d_sb, node);
		iso_obj_put_inode(node->obj);
		if (IS_ERR(inode))
			return ERR_CAST(inode);
		d_add(dentry, inode);
		return NULL;
	}

	/*
	 * Match I entries by basename regardless of the parent's forwarding state.
	 * Even under a task-derived PID directory, /proc/self/mountinfo must replay
	 * the view's mount data. serve_list supplies the names. Baseline text is
	 * sufficient even with nid zero. Only view readers get replayed data. Host
	 * readers see live data.
	 */
	if (info->n_faces && parent->obj->fwd_pid &&
	    !strcmp(iso_backend(parent)->scope, "/proc") &&
	    isolation_view_reader()) {
		int fi;

		for (fi = 0; fi < info->n_faces; fi++)
			if (!strcmp(dentry->d_name.name,
				    info->faces[fi].name)) {
				struct inode *fin;

				node = info->faces[fi].node;
				if (!node)
					break;
				/*
				 * iget caches a shared inode per task. Without a
				 * parent fwd_pid, use the global template and its
				 * label so access checks still apply.
				 */
				fin = isolview_face_inode_get(info,
					dir->i_sb, fi, parent);
				if (fin) {
					d_add(dentry, fin);
					return NULL;
				}
				goto hit;
			}
	}
	/*
	 * Look up the materialized tree. Mutations and mount-time reconciliation
	 * already track delta entries, so no per-name disk probe is needed.
	 */
	if (isolview_is_mali_kprcs(parent) &&
	    name_is_numeric(dentry->d_name.name)) {
		struct task_struct *kt = isolview_task_by_name(dentry->d_name.name);
		bool vis = kt && isolview_pid_visible(info, kt);

		if (kt)
			put_task_struct(kt);
		if (!vis)
			return ERR_PTR(-ENOENT);
	}
	if (parent->obj->pt_rule)
		return isolview_pt_lookup(dentry, parent);
	if (parent->obj->fwd_state == FWD_LIVE) {
		/* In forwarded directories, delta entries take precedence over live names. */
		node = iso_node_find(parent, dentry->d_name.name);
		if (node && node->obj->state == NODE_GONE)
			return ERR_PTR(-ENOENT);
		if (node && (delta_backed(node) || node->obj->baseline ||
			     node->obj->dyn_kind != ISO_DYN_NONE))
			goto hit;

		{
			struct path pfp;
			struct dentry *res;

			if (!fwd_get(parent->obj, &pfp))
				return ERR_PTR(-ENOENT);
			res = fwd_lookup(dentry, &pfp, parent);
			path_put(&pfp);
			return res;
		}
	}
	node = iso_node_find(parent, dentry->d_name.name);
	if (!node)
		goto try_fwd;
	/*
	 * Hide incomplete and deleted entries as build_list does. FWD_LIVE needs no
	 * delta identity. Reuse FWD_ALIAS while the canonical node remains present.
	 */
	if (!node_exists(node)) {
		if (node->obj->fwd_state == FWD_ALIAS &&
		    iso_alias_canon(info, node))
			goto hit;
		goto try_fwd;
	}
hit:
	/* iget keys on the object, so both names share one inode as on a bind mount. */
	inode = isolview_iget(dir->i_sb, node);
	if (IS_ERR(inode))
		return ERR_CAST(inode);
	d_add(dentry, inode);
	return NULL;
try_fwd:
	/* Continue forwarding names under live subtrees such as /proc/<pid>. */
	if (parent->obj->fwd_state == FWD_LIVE) {
		struct path pfp;
		struct dentry *res;

		if (!fwd_get(parent->obj, &pfp))
			return ERR_PTR(-ENOENT);
		res = fwd_lookup(dentry, &pfp, parent);
		path_put(&pfp);
		return res;
	}
	/*
	 * Create FWD_ALIAS only for a normalized match in the view. Host-only names
	 * return ENOENT. Use the raw name for permission checks and the canonical
	 * node for content, enumeration and child lookups.
	 */
	{
		struct iso_node *canon =
			iso_name_collides(info, parent, dentry->d_name.name);

		if (canon) {
			struct iso_node *n2 =
				iso_node_attach(parent,
						dentry->d_name.name);

			if (n2) {
				iso_paint_from_canon(n2, canon);
				/*
				 * Bind the raw name if possible. Delta-only names
				 * use generic permission checks.
				 */
				fwd_bind_live(n2);
				iso_bind_lock(n2->obj);
				if (n2->obj->fwd_state == FWD_NONE ||
				    n2->obj->fwd_state == FWD_DEAD)
					n2->obj->fwd_state = FWD_ALIAS;
				iso_bind_unlock(n2->obj);
				node = n2;
				goto hit;
			}
		}
	}
	pr_debug("isolview: lookup-miss parent=%s name=%.*s ret=-2\n",
		 parent->name, (int)dentry->d_name.len,
		 (const char *)dentry->d_name.name);
	d_add(dentry, NULL);
	return NULL;
}

/* ---------- Write operations ---------- */

int isolview_create(struct user_namespace *mnt_userns, struct inode *dir,
		    struct dentry *dentry, umode_t mode, bool excl)
{
	struct iso_node *parent = iso_inode_node(dir);
	struct isolview_info *info = dir->i_sb->s_fs_info;
	struct iso_node *node;
	struct inode *inode;
	struct file *f;
	bool is_new = false;
	int ret;

	parent = parent->obj->home;
	if (iso_readonly(parent))
		return -EROFS;
	if (parent->obj->fwd_state == FWD_LIVE)
		return -EPERM;	/* As in procfs, disallow creation in this directory. */
	if (!iso_backend(parent)->delta_abs)
		return -ENODEV;	/* No delta layer is configured. */
	node = iso_node_find(parent, dentry->d_name.name);
	if (!node || node->obj->state == NODE_GONE ||
	    node->obj->state == NODE_ABSENT) {
		if (iso_name_collides(info, parent, dentry->d_name.name))
			return -EEXIST;
	}
	if (!node) {
		node = iso_node_attach(parent, dentry->d_name.name);
		if (!node)
			return -ENOMEM;
		is_new = true;
	}
	ret = delta_mkdir_p(info, node, false);
	if (ret)
		goto out_drop;
	/* delta_open(O_CREAT) binds the file and refreshes metadata. */
	f = delta_open(info, node, O_CREAT | O_WRONLY |
		       (excl ? O_EXCL : O_TRUNC), mode);
	if (IS_ERR(f)) {
		ret = PTR_ERR(f);
		goto out_drop;
	}
	fput(f);
	if (is_new) {
		iso_tree_lock(info);
		node->obj->private_leaf = !parent->obj->alias_exposed &&
					  parent->obj->inode_count == 1;
		iso_tree_unlock(info);
	}
	node_paint_creator(node);
	inode = isolview_iget(dir->i_sb, node);
	if (IS_ERR(inode))
		return PTR_ERR(inode);
	node_paint_label(inode, dir, node, &dentry->d_name);
	/*
	 * The VFS has already hashed the negative dentry. Instantiate it in place.
	 * Calling d_add would rehash the same node and create an hlist cycle.
	 */
	d_instantiate(dentry, inode);
	return 0;
out_drop:
	/* Remove the incomplete node on failure so lookup sees no entry. */
	if (is_new)
		iso_node_drop(node);
	return ret;
}

int isolview_mkdir(struct user_namespace *mnt_userns, struct inode *dir,
		   struct dentry *dentry, umode_t mode)
{
	struct iso_node *parent = iso_inode_node(dir);
	struct isolview_info *info = dir->i_sb->s_fs_info;
	struct iso_node *node;
	struct inode *inode;
	bool is_new = false;
	int ret;

	parent = parent->obj->home;
	if (iso_readonly(parent))
		return -EROFS;
	if (parent->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (!iso_backend(parent)->delta_abs)
		return -ENODEV;	/* No delta layer is configured. */
	node = iso_node_find(parent, dentry->d_name.name);
	if (!node || node->obj->state == NODE_GONE ||
	    node->obj->state == NODE_ABSENT) {
		if (iso_name_collides(info, parent, dentry->d_name.name))
			return -EEXIST;
	}
	if (!node) {
		node = iso_node_attach(parent, dentry->d_name.name);
		if (!node)
			return -ENOMEM;
		is_new = true;
	}
	ret = delta_mkdir_p_mode(info, node, true, mode & 0777);
	if (ret)
		goto out_drop;
	/*
	 * Rebind a reused GONE node and switch it to DELTA. Otherwise lookup and
	 * creation under the new directory fail with ENOENT.
	 */
	delta_revive_dir(info, node);
	node_paint_creator(node);
	inode = isolview_iget(dir->i_sb, node);
	if (IS_ERR(inode))
		return PTR_ERR(inode);
	node_paint_label(inode, dir, node, &dentry->d_name);
	/*
	 * The VFS has already hashed the negative dentry. Instantiate it in place.
	 * Calling d_add would rehash the same node and create an hlist cycle.
	 */
	d_instantiate(dentry, inode);
	return 0;
out_drop:
	if (is_new)
		iso_node_drop(node);
	return ret;
}

int isolview_unlink(struct inode *dir, struct dentry *dentry)
{
	struct iso_node *parent = iso_inode_node(dir);
	struct isolview_info *info = dir->i_sb->s_fs_info;
	struct iso_node *node;

	parent = parent->obj->home;
	if (iso_readonly(parent))
		return -EROFS;
	if (parent->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (!iso_backend(parent)->delta_abs)
		return -ENODEV;	/* No delta layer is configured. */
	node = iso_node_find(parent, dentry->d_name.name);
	if (!node)
		return -ENOENT;
	/*
	 * Only delta entries may be removed. Forwarded entries return EPERM and
	 * immutable snapshot names return EROFS.
	 */
	if (node->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (iso_readonly(node) || t0_name_immutable(node))
		return -EROFS;
	switch (node->obj->state) {
	case NODE_DELTA: {
		struct iso_object *obj = node->obj;
		struct inode *inode = d_inode(dentry);
		int ret = delta_unlink(info, node);

		if (!ret) {
			if (inode && inode->i_nlink > 0)
				drop_nlink(inode);
			iso_bind_lock(obj);
			if (obj->nlink > 0)
				obj->nlink--;
			iso_bind_unlock(obj);
		}
		return ret;
	}
	default:
		return -ENOENT;
	}
}

/*
 * Reject base directories with EROFS. For ENOTEMPTY check live tree entries first,
 * then rely on vfs_rmdir in the delta layer.
 */
int isolview_rmdir(struct inode *dir, struct dentry *dentry)
{
	struct iso_node *parent = iso_inode_node(dir);
	struct isolview_info *info = dir->i_sb->s_fs_info;
	struct iso_node *node;
	struct rb_node *n;

	parent = parent->obj->home;
	if (iso_readonly(parent))
		return -EROFS;
	if (parent->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (!iso_backend(parent)->delta_abs)
		return -ENODEV;	/* No delta layer is configured. */
	node = iso_node_find(parent, dentry->d_name.name);
	if (!node)
		return -ENOENT;
	/*
	 * Only delta directories can be removed. Return EPERM for forwarded entries
	 * and EROFS for snapshot names.
	 */
	if (node->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (iso_readonly(node) || t0_name_immutable(node))
		return -EROFS;
	switch (node->obj->state) {
	case NODE_DELTA:
		break;
	default:
		return -ENOENT;
	}
	{
		bool nonempty = false;

		iso_tree_lock(info);
		for (n = rb_first(&node->obj->children); n; n = rb_next(n)) {
			struct iso_node *s = rb_entry(n, struct iso_node, rb);

			if (node_exists(s)) {
				nonempty = true;
				break;
			}
		}
		iso_tree_unlock(info);
		if (nonempty)
			return -ENOTEMPTY;
	}
	return delta_rmdir(info, node);
}

int isolview_tmpfile(struct user_namespace *mnt_userns, struct inode *dir,
		     struct file *file, umode_t mode)
{
	struct iso_node *parent = iso_inode_node(dir);
	struct isolview_info *info = dir->i_sb->s_fs_info;
	struct iso_node *node;
	struct inode *inode;
	int ret;

	parent = parent->obj->home;
	if (iso_readonly(parent))
		return -EROFS;
	if (parent->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (!iso_backend(parent)->delta_abs)
		return -ENODEV;
	node = iso_node_alloc_detached(parent);
	if (!node)
		return -ENOMEM;
	ret = delta_tmpfile(info, parent, node, mode);
	if (ret) {
		iso_node_drop(node);
		return ret;
	}
	node_paint_creator(node);
	inode = isolview_iget(dir->i_sb, node);
	if (IS_ERR(inode)) {
		iso_node_drop(node);
		return PTR_ERR(inode);
	}
	node_paint_label(inode, dir, node, &file->f_path.dentry->d_name);
	/* d_tmpfile() calls inode_dec_link_count(), expecting i_nlink == 1. */
	if (inode->i_nlink == 0)
		set_nlink(inode, 1);
	d_tmpfile(file, inode);
	return finish_open_simple(file, 0);
}

/*
 * iso_node_alias shares the object between two names. delta_link adds the backing
 * name. As for unlink, reject forwarded entries with EPERM and base entries with
 * EROFS.
 */
int isolview_link(struct dentry *old_dentry, struct inode *dir,
		  struct dentry *dentry)
{
	struct iso_node *src = iso_inode_node(old_dentry->d_inode);
	struct iso_node *parent = iso_inode_node(dir);
	struct isolview_info *info = dir->i_sb->s_fs_info;
	struct iso_node *alias;
	int ret;

	parent = parent->obj->home;
	if (!src)
		return -ENOENT;
	if (iso_backend(src) != iso_backend(parent))
		return -EXDEV;
	if (iso_readonly(parent) || iso_readonly(src))
		return -EROFS;
	if (parent->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (!iso_backend(parent)->delta_abs)
		return -ENODEV;
	if (src->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (t0_name_immutable(src))
		return -EROFS;
	switch (src->obj->state) {
	case NODE_DELTA:
		break;
	default:
		return -ENOENT;
	}
	{
		struct iso_node *existing =
			iso_node_find(parent, dentry->d_name.name);

		if (existing) {
			if (node_exists(existing))
				return -EEXIST;
			iso_node_drop(existing);
		}
	}
	if (iso_name_collides(info, parent, dentry->d_name.name))
		return -EEXIST;
	{
		bool from_anon = !src->parent;

		alias = iso_node_alias(info, parent, dentry->d_name.name, src);
		if (!alias)
			return -ENOMEM;
		ret = delta_mkdir_p(info, alias, false);
		if (ret) {
			iso_node_drop(alias);
			return ret;
		}
		ret = delta_link(info, src, alias);
		if (ret) {
			iso_node_drop(alias);
			return ret;
		}
		if (from_anon) {
			iso_tree_lock(info);
			alias->obj->detached = false;
			iso_tree_unlock(info);
			iso_node_drop(src);
		}
	}
	inc_nlink(old_dentry->d_inode);
	ihold(old_dentry->d_inode);
	d_instantiate(dentry, old_dentry->d_inode);
	return 0;
}

/* Create the symlink in the delta layer and store its target in the node. */
int isolview_symlink(struct user_namespace *mnt_userns, struct inode *dir,
		     struct dentry *dentry, const char *symname)
{
	struct iso_node *parent = iso_inode_node(dir);
	struct isolview_info *info = dir->i_sb->s_fs_info;
	struct iso_node *node;
	struct inode *inode;
	char *ntgt;
	bool is_new = false;
	int ret;

	parent = parent->obj->home;
	if (iso_readonly(parent))
		return -EROFS;
	if (parent->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (!iso_backend(parent)->delta_abs)
		return -ENODEV;	/* No delta layer is configured. */
	node = iso_node_find(parent, dentry->d_name.name);
	if (!node || node->obj->state == NODE_GONE ||
	    node->obj->state == NODE_ABSENT) {
		if (iso_name_collides(info, parent, dentry->d_name.name))
			return -EEXIST;
	}
	ntgt = kstrdup(symname, GFP_KERNEL);
	if (!ntgt)
		return -ENOMEM;
	if (!node) {
		node = iso_node_attach(parent, dentry->d_name.name);
		if (!node) {
			kfree(ntgt);
			return -ENOMEM;
		}
		is_new = true;
	}
	ret = delta_mkdir_p(info, node, false);
	if (ret)
		goto out_drop;
	ret = delta_symlink(info, node, symname);
	if (ret)
		goto out_drop;
	{
		char *old_tgt;

		iso_bind_lock(node->obj);
		old_tgt = node->obj->target;
		node->obj->target = ntgt;
		iso_bind_unlock(node->obj);
		kfree(old_tgt);
	}
	node_paint_creator(node);
	inode = isolview_iget(dir->i_sb, node);
	if (IS_ERR(inode))
		return PTR_ERR(inode);
	node_paint_label(inode, dir, node, &dentry->d_name);
	/*
	 * The VFS has already hashed the negative dentry. Instantiate it in place.
	 * Calling d_add would rehash the same node and create an hlist cycle.
	 */
	d_instantiate(dentry, inode);
	return 0;
out_drop:
	kfree(ntgt);
	if (is_new)
		iso_node_drop(node);
	return ret;
}

int isolview_rename(struct user_namespace *mnt_userns, struct inode *old_dir,
		    struct dentry *old_dentry, struct inode *new_dir,
		    struct dentry *new_dentry, unsigned int flags)
{
	struct iso_node *op = iso_inode_node(old_dir);
	struct iso_node *np = iso_inode_node(new_dir);
	struct isolview_info *info = old_dir->i_sb->s_fs_info;
	struct iso_node *src, *dst;
	const char *old_name = old_dentry->d_name.name;
	const char *new_name = new_dentry->d_name.name;
	char *new_rel = NULL, *old_rel = NULL;
	const char *tgt_name = new_name;
	char *tgt_alloc = NULL;
	int ret;

	op = op->obj->home;
	np = np->obj->home;
	if (iso_backend(op) != iso_backend(np))
		return -EXDEV;
	if (iso_readonly(op) || iso_readonly(np))
		return -EROFS;
	if (op->obj->fwd_state == FWD_LIVE || np->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (!iso_backend(op)->delta_abs)
		return -ENODEV;	/* No delta layer is configured. */
	/* Allow only EXCHANGE. This filesystem does not support whiteouts. */
	if (flags & ~RENAME_EXCHANGE)
		return -EINVAL;
	src = iso_node_find(op, old_name);
	if (!src)
		return -ENOENT;
	/*
	 * Reject forwarded entries with EPERM and ABSENT or GONE entries with
	 * ENOENT. Check the base nid at materialization, where ghost entries can
	 * move but content-backed entries return EROFS.
	 */
	if (src->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (src->obj->state == NODE_ABSENT || src->obj->state == NODE_GONE)
		return -ENOENT;
	dst = iso_node_find(np, new_name);
	if (iso_backend(src) != iso_backend(op) ||
	    (dst && iso_backend(dst) != iso_backend(np)))
		return -EXDEV;
	if (iso_readonly(src) || (dst && iso_readonly(dst)))
		return -EROFS;
	if (dst == src)
		return 0;
	/*
	 * Match F2FS target resolution. Renaming foo to ZWSP-foo resolves to the
	 * same inode and returns EINVAL. On collision with another inode,
	 * f2fs_set_link replaces it in place, preserving the target spelling (bar
	 * to Foo keeps foo). Ignore GONE and ABSENT slots.
	 */
	if (!dst || dst->obj->state == NODE_GONE ||
	    dst->obj->state == NODE_ABSENT) {
		struct iso_node *hit = iso_name_collides(info, np, new_name);

		if (hit && iso_readonly(hit))
			return -EROFS;
		if (hit == src)
			return -EINVAL;
		if (hit) {
			if (dst)
				iso_node_drop(dst);	/* Vacate the tombstone slot. */
			tgt_alloc = kstrdup(hit->name, GFP_KERNEL);
			if (!tgt_alloc)
				return -ENOMEM;
			tgt_name = tgt_alloc;
			dst = hit;
		} else if (dst) {
			iso_node_drop(dst);	/* Drop a target that only exists as a tombstone. */
			dst = NULL;
		}
	}

	if (dst && dst->obj->fwd_state == FWD_LIVE) {
		ret = -EPERM;
		goto out_rel;
	}
	if (dst && t0_name_immutable(dst)) {
		ret = -EROFS;
		goto out_rel;
	}
	if (flags & RENAME_EXCHANGE) {
		if (!dst) {
			ret = -ENOENT;
			goto out_rel;
		}
		if (!delta_backed(dst)) {
			ret = delta_materialize(info, dst);
			if (ret)
				goto out_rel;
		}
	}

	new_rel = iso_rel_join(np, tgt_name);
	old_rel = iso_node_rel_dup(src);
	if (!new_rel || !old_rel) {
		ret = -ENOMEM;
		goto out_rel;
	}

	/*
	 * Move the delta entry first so failure leaves the tree intact. Rebind the
	 * source and rekey it to preserve the inode across d_move.
	 */
	ret = delta_rename(info, src, old_rel, np, new_rel, flags);
	if (ret)
		goto out_rel;

	/*
	 * Remove the overwritten target, then move the node. Both base and delta
	 * sources follow this path. A remount can still restore the original
	 * snapshot name.
	 */
	if (flags & RENAME_EXCHANGE) {
		char *tname;
		struct iso_node *tp;
		struct rb_node **p, *q = NULL;
		struct iso_node *s;

		if (!dst) {
			ret = -ENOENT;
			goto out_rel;
		}
		iso_tree_lock(info);
		rb_erase(&src->rb, &src->parent->obj->children);
		rb_erase(&dst->rb, &dst->parent->obj->children);
		if (src->parent != dst->parent) {
			src->obj->private_leaf = false;
			dst->obj->private_leaf = false;
		}
		tname = src->name;
		src->name = dst->name;
		dst->name = tname;
		tp = src->parent;
		src->parent = dst->parent;
		dst->parent = tp;
		p = &src->parent->obj->children.rb_node;
		while (*p) {
			q = *p;
			s = rb_entry(q, struct iso_node, rb);
			if (strcmp(src->name, s->name) < 0)
				p = &q->rb_left;
			else
				p = &q->rb_right;
		}
		rb_link_node(&src->rb, q, p);
		rb_insert_color(&src->rb, &src->parent->obj->children);
		p = &dst->parent->obj->children.rb_node;
		q = NULL;
		while (*p) {
			q = *p;
			s = rb_entry(q, struct iso_node, rb);
			if (strcmp(dst->name, s->name) < 0)
				p = &q->rb_left;
			else
				p = &q->rb_right;
		}
		rb_link_node(&dst->rb, q, p);
		rb_insert_color(&dst->rb, &dst->parent->obj->children);
		iso_tree_unlock(info);
		goto out_rel;
	}
	if (dst) {
		struct inode *dst_inode = d_inode(new_dentry);

		if (dst_inode && dst_inode->i_nlink > 0)
			drop_nlink(dst_inode);
		iso_bind_lock(dst->obj);
		if (dst->obj->nlink > 0)
			dst->obj->nlink--;
		iso_bind_unlock(dst->obj);
		iso_node_drop(dst);
	}
	ret = iso_node_rekey(src, np, tgt_name);
	if (ret) {
		/* Undo the backing rename if rekey fails with ENOMEM. */
		if (delta_rename(info, src, new_rel, op, old_rel, 0))
			pr_warn("isolview: rekey failed: %d, delta moved\n",
				ret);
		goto out_rel;
	}
	ret = 0;
out_rel:
	kfree(tgt_alloc);
	kfree(old_rel);
	kfree(new_rel);
	return ret;
}

/* ---------- merged readdir ---------- */

struct isolview_dirent {
	u64		ino;
	unsigned char	type;
	char		name[];
};

struct isolview_dirlist {
	int			n;
	int			cap;
	u64			pino;	/* Snapshot the parent inode number for .. at creation. */
	struct isolview_dirent	**e;
};

static int list_add_ent(struct isolview_dirlist *list, const char *name,
			u64 ino, unsigned char type)
{
	struct isolview_dirent *e;
	struct isolview_dirent **tmp;
	int len = strlen(name);

	e = kmalloc(sizeof(*e) + len + 1, GFP_KERNEL);
	if (!e)
		return -ENOMEM;
	e->ino = ino;
	e->type = type;
	memcpy(e->name, name, len + 1);
	if (list->n == list->cap) {
		int ncap = list->cap ? list->cap * 2 : 64;

		tmp = krealloc(list->e, ncap * sizeof(*tmp), GFP_KERNEL);
		if (!tmp) {
			kfree(e);
			return -ENOMEM;
		}
		list->e = tmp;
		list->cap = ncap;
	}
	list->e[list->n++] = e;
	return 0;
}

static void list_free(struct isolview_dirlist *list)
{
	int i;

	for (i = 0; i < list->n; i++)
		kfree(list->e[i]);
	kfree(list->e);
	kfree(list);
}

/*
 * List thread group leaders visible in this view in ascending PID order, as
 * next_tgid does. Compute each inode number from its TGID.
 */
static int build_list_pids(struct isolview_info *info,
			   struct isolview_dirlist *list)
{
	struct task_struct *p;
	pid_t *ids = NULL;
	int n = 0, cap = 0, i, j, ret = 0;

	rcu_read_lock();
	for_each_process(p) {
		pid_t *tmp;
		pid_t id;

		if (!isolview_pid_visible(info, p))
			continue;
		id = task_pid_nr(p);
		if (id <= 0)
			continue;
		if (n == cap) {
			int ncap = cap ? cap * 2 : 32;

			tmp = krealloc(ids, ncap * sizeof(*ids),
				       GFP_ATOMIC | __GFP_NOWARN);
			if (!tmp)
				break;
			ids = tmp;
			cap = ncap;
		}
		ids[n++] = id;
	}
	rcu_read_unlock();

	/* Insertion sort by PID to support resuming from the directory position. */
	for (i = 1; i < n; i++) {
		pid_t v = ids[i];

		for (j = i - 1; j >= 0 && ids[j] > v; j--)
			ids[j + 1] = ids[j];
		ids[j + 1] = v;
	}

	for (i = 0; i < n; i++) {
		char num[12];
		snprintf(num, sizeof(num), "%u", ids[i]);
		/*
		 * Use ISO_INO_PID(tgid) as in node_paint_from_task. Like
		 * proc_fill_cache, readdir must report the same inode as stat. A
		 * live lookup could fail under hidepid or SELinux and return inode
		 * zero.
		 */
		ret = list_add_ent(list, num, ISO_INO_PID(ids[i]), DT_DIR);
		if (ret)
			break;
	}
	kfree(ids);
	return ret;
}

/* Delta entries take precedence and never fall back to base. */
struct iso_dir_snap {
	u64		ino;
	unsigned char	type;
	size_t		name_off;
};

static struct isolview_dirlist *build_list(struct iso_node *dirn)
{
	struct isolview_dirlist *list;
	struct isolview_info *info = iso_backend(dirn)->info;
	struct iso_dir_snap *ents = NULL;
	char *names = NULL;
	size_t n = 0, cap_n = 0, used = 0, cap_bytes = 0, i;
	struct rb_node *rb;
	int ret;
	bool proc_root, mali_kprcs;

	dirn = dirn->obj->home;
	proc_root = isolview_is_proc_root(dirn);
	mali_kprcs = isolview_is_mali_kprcs(dirn);
	list = kzalloc(sizeof(*list), GFP_KERNEL);
	if (!list)
		return ERR_PTR(-ENOMEM);
	/*
	 * Snapshot under tree_lock without dropping it mid-traversal so
	 * concurrent lookup (iso_transient_acquire) or evict_inode
	 * (iso_finish_detach) cannot erase the current rb_node between steps.
	 */
	for (;;) {
		size_t need_n = 0, need_bytes = 0;
		bool overflow = false;

		iso_tree_lock(info);
		list->pino = dirn->parent ? dirn->parent->obj->ino :
					    dirn->obj->ino;
		for (rb = rb_first(&dirn->obj->children); rb; rb = rb_next(rb)) {
			struct iso_node *s = rb_entry(rb, struct iso_node, rb);

			if (!node_exists(s))
				continue;
			if (proc_root && name_is_numeric(s->name))
				continue;
			need_n++;
			need_bytes += strlen(s->name) + 1;
		}
		iso_tree_unlock(info);

		if (!need_n) {
			n = 0;
			break;
		}

		cap_n = need_n + 16;
		cap_bytes = need_bytes + 256;
		ents = kvmalloc_array(cap_n, sizeof(*ents), GFP_KERNEL);
		names = kvmalloc(cap_bytes, GFP_KERNEL);
		if (!ents || !names) {
			kvfree(ents);
			kvfree(names);
			list_free(list);
			return ERR_PTR(-ENOMEM);
		}

		n = 0;
		used = 0;
		iso_tree_lock(info);
		list->pino = dirn->parent ? dirn->parent->obj->ino :
					    dirn->obj->ino;
		for (rb = rb_first(&dirn->obj->children); rb; rb = rb_next(rb)) {
			struct iso_node *s = rb_entry(rb, struct iso_node, rb);
			size_t len;

			if (!node_exists(s))
				continue;
			if (proc_root && name_is_numeric(s->name))
				continue;
			len = strlen(s->name) + 1;
			if (n >= cap_n || used + len > cap_bytes) {
				overflow = true;
				break;
			}
			ents[n].ino = s->obj->ino;
			ents[n].type = fs_umode_to_dtype(s->obj->mode);
			ents[n].name_off = used;
			memcpy(names + used, s->name, len);
			used += len;
			n++;
		}
		iso_tree_unlock(info);

		if (!overflow)
			break;
		kvfree(ents);
		kvfree(names);
		ents = NULL;
		names = NULL;
	}

	for (i = 0; i < n; i++) {
		const char *name = names + ents[i].name_off;

		if (mali_kprcs && name_is_numeric(name)) {
			struct task_struct *kt = isolview_task_by_name(name);
			bool vis = kt && isolview_pid_visible(info, kt);

			if (kt)
				put_task_struct(kt);
			if (!vis)
				continue;
		}
		ret = list_add_ent(list, name, ents[i].ino, ents[i].type);
		if (ret) {
			kvfree(ents);
			kvfree(names);
			list_free(list);
			return ERR_PTR(ret);
		}
	}
	kvfree(ents);
	kvfree(names);
	/*
	 * Follow procfs root ordering. Append the dynamic PID range in ascending
	 * order after the static entries.
	 */
	if (proc_root) {
		ret = build_list_pids(iso_backend(dirn)->info, list);
		if (ret) {
			list_free(list);
			return ERR_PTR(ret);
		}
	}
	return list;
}

/* A live directory can still own local overrides and Delta entries.
 * Reserve a prefix of the directory cookies for these names. Keep
 * forwarding the rest of the stream, skipping shadowed host names.
 */
struct iso_live_iter {
	struct dir_context ctx;
	struct dir_context *out;
	struct iso_node **local;
	unsigned int count;
	unsigned int prefix;
	int error;
};

static bool iso_emit_live(struct dir_context *ctx, const char *name, int len,
			  loff_t off, u64 ino, unsigned int type)
{
	struct iso_live_iter *it = container_of(ctx, struct iso_live_iter, ctx);
	unsigned int i;

	for (i = 0; i < it->count; i++) {
		const char *key = it->local[i]->name;

		if (strlen(key) == len && !memcmp(key, name, len))
			return true;
	}
	if (off > MAX_LFS_FILESIZE - it->prefix) {
		it->error = -EOVERFLOW;
		return false;
	}
	it->out->pos = off + it->prefix;
	return dir_emit(it->out, name, len, ino, type);
}

static bool iso_local_entry(struct iso_node *node)
{
	return node->obj->baseline || delta_backed(node) ||
	       node->obj->state == NODE_GONE;
}

int iso_iterate_live(struct iso_node *dir, struct file *real,
			    struct dir_context *ctx)
{
	struct iso_live_iter it = { .ctx.actor = iso_emit_live, .out = ctx };
	struct isolview_info *info = iso_backend(dir)->info;
	struct rb_node *rb;
	unsigned int count = 0, i;
	int ret = 0;

	/* The directory lock excludes mutations. Concurrent lookups may
	 * insert forwarded names, so protect rb traversal with tree_lock.
	 */
	iso_tree_lock(info);
	for (rb = rb_first(&dir->obj->children); rb; rb = rb_next(rb))
		if (iso_local_entry(rb_entry(rb, struct iso_node, rb)))
			count++;
	iso_tree_unlock(info);
	if (!count) {
		real->f_pos = ctx->pos;
		return iterate_dir(real, ctx);
	}

	it.local = kcalloc(count, sizeof(*it.local), GFP_KERNEL);
	if (!it.local)
		return -ENOMEM;
	iso_tree_lock(info);
	for (rb = rb_first(&dir->obj->children); rb; rb = rb_next(rb)) {
		struct iso_node *node = rb_entry(rb, struct iso_node, rb);

		if (iso_local_entry(node) && it.count < count)
			it.local[it.count++] = node;
	}
	iso_tree_unlock(info);
	for (i = 0; i < it.count; i++) {
		struct iso_node *node = it.local[i];

		if (node->obj->state == NODE_GONE)
			continue;
		if (ctx->pos == it.prefix) {
			if (!dir_emit(ctx, node->name, strlen(node->name), node->obj->ino,
				      fs_umode_to_dtype(node->obj->mode)))
				goto out;
			ctx->pos++;
		}
		it.prefix++;
	}

	real->f_pos = (ctx->pos >= it.prefix) ? (ctx->pos - it.prefix) : 0;
	ret = iterate_dir(real, &it.ctx);
	if (it.error || it.ctx.pos > MAX_LFS_FILESIZE - it.prefix)
		ret = -EOVERFLOW;
	else if (!ret)
		ctx->pos = it.ctx.pos + it.prefix;
out:
	kfree(it.local);
	return ret;
}

enum iso_dir_priv_kind {
	ISO_DIR_LIVE_FILE = 1,
	ISO_DIR_LIST = 2,
};

struct iso_dir_priv {
	enum iso_dir_priv_kind kind;
	union {
		struct file *real;
		struct isolview_dirlist *list;
	};
};

static int isolview_iterate(struct file *file, struct dir_context *ctx)
{
	struct iso_node *dirn = iso_inode_node(file_inode(file));
	struct iso_dir_priv *priv = file->private_data;
	struct isolview_dirlist *list;
	loff_t i;

	if (!priv) {
		priv = kzalloc(sizeof(*priv), GFP_KERNEL);
		if (!priv)
			return -ENOMEM;
		if (fwd_content_live(dirn->obj)) {
			/* Drop the fwd_get reference once dentry_open holds its own. */
			struct path fp;
			struct file *real;

			if (!fwd_get(dirn->obj, &fp)) {
				kfree(priv);
				return -ENOENT;
			}
			real = dentry_open(&fp,
					   O_RDONLY | O_DIRECTORY | O_NOATIME,
					   current_cred());
			path_put(&fp);
			if (IS_ERR(real)) {
				kfree(priv);
				return PTR_ERR(real);
			}
			priv->kind = ISO_DIR_LIVE_FILE;
			priv->real = real;
		} else {
			struct iso_node *list_dir = dirn;

			/* List the canonical view node's children for aliases, never the host directory. */
			if (dirn->obj->fwd_state == FWD_ALIAS) {
				list_dir = iso_alias_canon(iso_backend(dirn)->info, dirn);
				if (!list_dir) {
					kfree(priv);
					return -ENOENT;
				}
			}
			list = build_list(list_dir);
			if (IS_ERR(list)) {
				kfree(priv);
				return PTR_ERR(list);
			}
			priv->kind = ISO_DIR_LIST;
			priv->list = list;
		}
		file->private_data = priv;
	}

	if (priv->kind == ISO_DIR_LIVE_FILE) {
		if (dirn->obj->pt_rule)
			return isolview_pt_iterate(dirn, priv->real, ctx);
		return iso_iterate_live(dirn, priv->real, ctx);
	}

	list = priv->list;
	/*
	 * Recompute the PID set on each call so long-lived directory streams track
	 * task creation and exit. As in proc_pid_readdir, resume at ctx->pos. The
	 * static prefix stays in rb-tree order.
	 */
	if (list && isolview_is_proc_root(dirn)) {
		struct isolview_dirlist *fresh = build_list(dirn);

		if (IS_ERR(fresh))
			return PTR_ERR(fresh);
		list_free(list);
		list = fresh;
		priv->list = list;
	}

	if (ctx->pos == 0) {
		/*
		 * For an open descriptor, . keeps its original inode number even if
		 * a recreated object has a new obj->ino.
		 */
		if (!dir_emit(ctx, ".", 1, file_inode(file)->i_ino, DT_DIR))
			return 0;
		ctx->pos = 1;
	}
	if (ctx->pos == 1) {
		/* Use the saved .. number even if the parent has been recreated. */
		if (!dir_emit(ctx, "..", 2, list->pino, DT_DIR))
			return 0;
		ctx->pos = 2;
	}

	for (i = 0; i < list->n; i++) {
		struct isolview_dirent *e = list->e[i];

		if (i + 2 < ctx->pos)
			continue;
		if (!dir_emit(ctx, e->name, strlen(e->name), e->ino, e->type))
			return 0;
		ctx->pos = i + 3;
	}
	return 0;
}

static int isolview_dir_release(struct inode *inode, struct file *file)
{
	struct iso_dir_priv *priv = file->private_data;

	if (!priv)
		return 0;
	if (priv->kind == ISO_DIR_LIVE_FILE) {
		if (priv->real)
			fput(priv->real);
	} else if (priv->kind == ISO_DIR_LIST) {
		if (priv->list)
			list_free(priv->list);
	}
	kfree(priv);
	file->private_data = NULL;
	return 0;
}

/*
 * Like ext4 and F2FS, support directory fsync instead of returning EINVAL. Sync
 * live or delta directories and return success for frozen ones. Unlike regular
 * files, directory private_data holds a dirlist, so isolview_fsync cannot be
 * reused.
 */
static int isolview_dir_fsync(struct file *file, loff_t start, loff_t end,
			      int datasync)
{
	struct inode *inode = file_inode(file);
	struct iso_node *node = iso_inode_node(inode);
	struct file *real = NULL;
	struct path fp;
	struct dentry *bd;
	int ret;

	if (node->obj->fwd_state == FWD_LIVE) {
		if (!fwd_get(node->obj, &fp))
			return 0;
		real = dentry_open(&fp, O_RDONLY | O_DIRECTORY | O_NOATIME,
				   current_cred());
		path_put(&fp);
	} else {
		struct isolview_info *info = iso_backend(node)->info;
		const struct cred *old;

		bd = delta_dget(node->obj);
		if (!bd)
			return 0;	/* Frozen directories have no dirty entries. */
		fp.mnt = iso_backend(node)->delta_root.mnt;
		fp.dentry = bd;
		old = override_creds(info->cred);
		real = dentry_open(&fp, O_RDONLY | O_DIRECTORY | O_NOATIME,
				   info->cred);
		revert_creds(old);
		dput(bd);
		if (IS_ERR(real))
			return PTR_ERR(real);
		old = override_creds(info->cred);
		ret = vfs_fsync(real, datasync);
		revert_creds(old);
		fput(real);
		return ret;
	}
	if (IS_ERR(real))
		return PTR_ERR(real);
	ret = vfs_fsync(real, datasync);
	fput(real);
	return ret;
}

const struct file_operations isolview_dir_ops = {
	.iterate_shared	= isolview_iterate,
	.release	= isolview_dir_release,
	.llseek		= generic_file_llseek,
	.read		= generic_read_dir,
	.fsync		= isolview_dir_fsync,
};

/*
 * Allocate backing blocks before dirtying a hole in a delta or forwarded mapping.
 * F2FS may discard dirty folios without blocks even if msync succeeds.
 * f2fs_vm_page_mkwrite would pass the view inode to F2FS_I_SB. do_shared_fault
 * unlocks the folio before this call, so we can sleep. KEEP_SIZE preserves i_size.
 */
static vm_fault_t isolview_page_mkwrite(struct vm_fault *vmf)
{
	struct file *real = vmf->vma->vm_file->private_data;
	struct inode *inode = file_inode(vmf->vma->vm_file);
	struct iso_node *node = iso_inode_node(inode);
	struct isolview_info *info = inode->i_sb->s_fs_info;
	loff_t start = (loff_t)vmf->pgoff << PAGE_SHIFT;
	size_t psz = page_size(vmf->page);
	int err;

	if (!real || !node || iso_readonly(node))
		return VM_FAULT_SIGBUS;
	if (isolview_space_check_write(info, iso_backend(node), psz))
		return VM_FAULT_SIGBUS;
	err = vfs_fallocate(real, FALLOC_FL_KEEP_SIZE, start, psz);
	if (err && err != -EOPNOTSUPP)
		return vmf_error(err);
	return filemap_page_mkwrite(vmf);
}

static const struct vm_operations_struct isolview_vm_ops = {
	.fault		= filemap_fault,
	.map_pages	= filemap_map_pages,
	.page_mkwrite	= isolview_page_mkwrite,
};

/*
 * Reject writable shared mappings of read-only snapshots. Their a_ops lack write
 * support. Delta and forwarded mappings use the backing file's a_ops.
 */
int iso_mmap_delegated(struct file *file, struct vm_area_struct *vma,
		       struct address_space *mapping)
{
	int ret;

	file->f_mapping = mapping;
	ret = generic_file_mmap(file, vma);
	if (ret)
		return ret;
	/* Use dedicated vm_ops to allocate blocks on write faults in holes. */
	vma->vm_ops = &isolview_vm_ops;
	return 0;
}

int iso_mmap_generic(struct file *file, struct vm_area_struct *vma)
{
	struct iso_node *node = iso_inode_node(file_inode(file));

	if ((vma->vm_flags & VM_WRITE) && (vma->vm_flags & VM_SHARED) &&
	    !delta_backed(node) && node->obj->fwd_state != FWD_LIVE)
		return -EACCES;
	return generic_file_mmap(file, vma);
}

static int isolview_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct iso_node *node = iso_inode_node(file_inode(file));

	if (node->obj->fwd_state == FWD_ALIAS) {
		node = iso_alias_canon(iso_backend(node)->info, node);
		if (!node)
			return -ENOENT;
	}
	if ((vma->vm_flags & VM_SHARED) && iso_readonly(node)) {
		if (vma->vm_flags & VM_WRITE)
			return -EROFS;
		vm_flags_clear(vma, VM_MAYWRITE);
	}

	return iso_node_ops(node)->mmap(node, file, vma);
}

const struct file_operations isolview_file_ops = {
	.open		= isolview_open,
	.release	= isolview_file_release,
	.read_iter	= isolview_read_iter,
	.write_iter	= isolview_write_iter,
	.mmap		= isolview_mmap,
	.fsync		= isolview_fsync,
	.unlocked_ioctl	= isolview_ioctl,
	.fallocate	= isolview_fallocate,
	.llseek		= generic_file_llseek,
};
/*
 * Resolve live_root plus the relative path lazily, pinning the result in
 * node->obj->fwd as for FWD_LIVE. Only content is live. getattr and xattr retain
 * the captured values.
 */
int fwd_bind_live(struct iso_node *node)
{
	struct path *root = &iso_backend(node)->live_root;
	struct path p;
	char *buf;
	int ret = 0;

	iso_might_sleep();
	if (node->obj->fwd.dentry)
		return 0;
	/* Negative cache for stable paths only. */
	if (node->obj->fwd_state == FWD_DEAD)
		return -ENOENT;
	if (!root->dentry)
		return -ENOENT;
	buf = iso_node_rel_dup(node);
	if (!buf)
		return -ENOMEM;
	if (!buf[0]) {
		/* The view root maps to live_root itself. */
		kfree(buf);
		p.mnt = root->mnt;
		p.dentry = root->dentry;
		mntget(p.mnt);
		dget(p.dentry);
		goto publish;
	}
	/*
	 * Omit LOOKUP_DOWN. After the move the view covers live_root, so descending
	 * there would bind the view to itself and recurse until stack overflow.
	 * Walk the original subtree.
	 */
	ret = vfs_path_lookup(root->dentry, root->mnt,
			      buf, 0, &p);
	kfree(buf);
	if (ret) {
		/* Cache a missing object, but retry transient errors such as ENOMEM or EACCES. */
		if (ret == -ENOENT && strcmp(iso_backend(node)->scope, "/proc") &&
		    strcmp(iso_backend(node)->scope, "/sys")) {
			iso_bind_lock(node->obj);
			if (node->obj->fwd_state == FWD_NONE)
				node->obj->fwd_state = FWD_DEAD;
			iso_bind_unlock(node->obj);
		}
		return ret;
	}
	if (d_is_negative(p.dentry)) {
		/* A disappearing name can yield a negative dentry. Never bind it. */
		path_put(&p);
		if (!strcmp(iso_backend(node)->scope, "/proc") ||
		    !strcmp(iso_backend(node)->scope, "/sys"))
			return -ENOENT;
		iso_bind_lock(node->obj);
		if (node->obj->fwd_state == FWD_NONE)
			node->obj->fwd_state = FWD_DEAD;
		iso_bind_unlock(node->obj);
		return -ENOENT;
	}
publish:
	/*
	 * Publish under lock. If another thread bound the path first, keep its
	 * binding and drop our reference.
	 */
	iso_bind_lock(node->obj);
	if (node->obj->fwd.dentry) {
		iso_bind_unlock(node->obj);
		path_put(&p);
		return 0;
	}
	node->obj->fwd = p;
	iso_bind_unlock(node->obj);
	return 0;
}
