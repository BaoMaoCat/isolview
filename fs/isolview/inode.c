// SPDX-License-Identifier: GPL-2.0
/*
 * IsolView: Android kernel-level filesystem view isolation
 * Copyright (C) 2026 BaoMaoCat
 *
 * isolview inode: lazy instantiation (kernfs_get_inode shape,
 * fs/kernfs/inode.c:250) and capture-value painting (D-3).
 *
 * Deviations from procfs PDE:
 *  1. timestamps are capture values, never current_time()
 *  2. i_ino is the captured real ino (reported; iget key is node identity)
 *  3. S_IFCHR / S_IFBLK are supported (i_rdev from the row)
 *
 * btime/attributes are painted here: generic_fillattr() has no btime
 * (fs/stat.c:44) and only synthesises VFS-enforced attrs.
 */
#include <linux/fs.h>
#include <linux/fileattr.h>
#include <linux/hash.h>
#include <linux/kdev_t.h>
#include <linux/namei.h>
#include <linux/sched.h>
#include <linux/security.h>
#include <linux/slab.h>
#include <linux/user_namespace.h>
#include <linux/mount.h>

#include "isolview.h"

int iso_getattr_painted(struct iso_node *node, struct user_namespace *mnt_userns,
			const struct path *path, struct kstat *stat)
{
	struct inode *inode = d_inode(path->dentry);

	/* A canonical inode reached through an alias may be evicted. */
	iso_bind_lock(node->obj);
	generic_fillattr(mnt_userns, node->obj->inode ?: inode, stat);
	iso_bind_unlock(node->obj);
	/* Keep all four timestamps at their captured values. */
	stat->atime = node->obj->atime;
	stat->mtime = node->obj->mtime;
	stat->ctime = node->obj->ctime;
	stat->btime = node->obj->btime;
	stat->dev = node->obj->dev;	/* Use the mount's device, not s_dev. */
	stat->attributes = node->obj->attr;
	stat->attributes_mask = node->obj->amask;
	stat->result_mask |= STATX_BASIC_STATS | STATX_BTIME;
	return 0;
}

int iso_getattr_unhashed_or_painted(struct iso_node *node,
				    struct user_namespace *mnt_userns,
				    const struct path *path, struct kstat *stat,
				    u32 request_mask, unsigned int flags)
{
	if (iso_node_state(node) == NODE_ABSENT)
		return -ENOENT;

	/* An unhashed dentry can still serve its captured metadata to an open fd. */
	if (d_unhashed(path->dentry)) {
		struct dentry *face = delta_dget_face(node, path->dentry);

		if (face) {
			struct path fp = { .mnt = iso_backend(node)->delta_root.mnt,
					   .dentry = face };
			int fret = vfs_getattr(&fp, stat, request_mask, flags);

			dput(face);
			if (fret)
				return -ENOENT;
			stat->result_mask |= STATX_BASIC_STATS | STATX_BTIME;
			return 0;
		}
	}

	return iso_getattr_painted(node, mnt_userns, path, stat);
}

static int isolview_getattr(struct user_namespace *mnt_userns,
			    const struct path *path, struct kstat *stat,
			    u32 request_mask, unsigned int flags)
{
	struct iso_node *node = iso_inode_node(d_inode(path->dentry));

	/* Task-derived PID directories keep the node's identity even when forwarded. */
	if (iso_node_is_pid_dir(node))
		return iso_getattr_painted(node, mnt_userns, path, stat);

	/* Use the canonical node's identity and timestamps for both alias and target. */
	if (node->obj->fwd_state == FWD_ALIAS) {
		node = iso_alias_canon(iso_backend(node)->info, node);
		if (!node)
			return -ENOENT;
	}

	return iso_node_ops(node)->getattr(node, mnt_userns, path, stat,
					   request_mask, flags);
}

/* Dispatch setattr by policy. Forward it or materialize and refresh the node.
 * Lock the backing inode after the view inode, which the VFS already holds. */
static int isolview_setattr(struct user_namespace *mnt_userns,
			    struct dentry *dentry, struct iattr *attr)
{
	struct inode *inode = d_inode(dentry);
	struct iso_node *node = iso_inode_node(inode);
	struct isolview_info *info = inode->i_sb->s_fs_info;

	if (node->obj->fwd_state == FWD_ALIAS) {
		node = iso_alias_canon(info, node);
		if (!node)
			return -ENOENT;
	}
	if (iso_readonly(node))
		return -EROFS;

	return iso_node_ops(node)->setattr(info, node, mnt_userns, dentry, attr);
}

/* Sync mutable fields to the cached inode. Preserve captured identity, but
 * update synthetic inode numbers for getattr's generic_fillattr path. */
void isolview_inode_sync(struct iso_node *node)
{
	struct inode *inode;

	iso_bind_lock(node->obj);
	inode = node->obj->inode;
	if (!inode)
		goto out;
	inode->i_size = node->obj->size;
	inode->i_blocks = node->obj->blocks;
	inode->i_mode = node->obj->mode;
	inode->i_atime = node->obj->atime;
	inode->i_mtime = node->obj->mtime;
	inode->i_ctime = node->obj->ctime;
	if (node->obj->ino >= ISO_INO_SYNTH_BASE) {
		i_uid_write(inode, node->obj->uid);
		i_gid_write(inode, node->obj->gid);
	}
out:
	iso_bind_unlock(node->obj);
}

/* A live filesystem may enforce policies not represented by i_mode. */
static int isolview_permission(struct user_namespace *mnt_userns,
			       struct inode *inode, int mask)
{
	struct iso_node *node = iso_inode_node(inode);
	struct iso_object *obj = node->obj;
	struct inode *real;
	struct path fp;
	bool bind, live, ro_node;
	int ret;

	ro_node = iso_readonly(node) ||
		  (!S_ISDIR(inode->i_mode) && obj->fwd_state != FWD_LIVE &&
		   !delta_backed(node) && t0_content_ro(node));
	if ((mask & MAY_WRITE) && ro_node) {
		if (mask & MAY_NOT_BLOCK)
			return -ECHILD;
		if (isolview_node_mnt_ro(obj->backend->info, node))
			return -EROFS;
	}

	/* New delta files have no counterpart in the live tree. */
	bind = !obj->baseline && obj->backend->live_root.dentry &&
	       READ_ONCE(obj->fwd_state) == FWD_NONE &&
	       READ_ONCE(obj->state) != NODE_DELTA &&
	       READ_ONCE(obj->state) != NODE_GONE;
	if (mask & MAY_NOT_BLOCK) {
		if (bind || fwd_is_bound(obj))
			return -ECHILD;
		return generic_permission(mnt_userns, inode, mask);
	}

	if (bind) {
		ret = fwd_bind_live(node);
		if (ret && ret != -ENOENT)
			return ret;
	}

	iso_bind_lock(obj);
	fp = obj->fwd;
	live = fwd_content_live(obj);
	if (fp.dentry) {
		if (obj->fwd_state == FWD_NONE)
			obj->fwd_state = FWD_PERM;
		path_get(&fp);
	}
	iso_bind_unlock(obj);

	if (live && !fp.dentry)
		return -ENOENT;
	if (!fp.dentry) {
		ret = generic_permission(mnt_userns, inode, mask);
		if (!ret && (mask & MAY_WRITE) && ro_node)
			return -EROFS;
		return ret;
	}

	real = d_inode(fp.dentry);
	if (!real)
		ret = -ENOENT;
	else if (real->i_sb->s_magic == ISOLVIEW_MAGIC)
		ret = -ELOOP;
	else if (real->i_op->permission || live)
		ret = inode_permission(mnt_user_ns(fp.mnt), real, mask);
	else
		ret = generic_permission(mnt_userns, inode, mask);
	path_put(&fp);
	if (!ret && (mask & MAY_WRITE) && ro_node)
		return -EROFS;
	return ret;
}

/* Snapshot sockets and FIFOs retain their type but have no live peer.
 * Return -ENXIO on open, including blocking FIFO opens that would otherwise
 * wait forever. The VFS falls back to simple_setattr for metadata changes,
 * so chmod affects only the in-memory inode. */
static int isolview_special_open(struct inode *inode, struct file *file)
{
	return -ENXIO;
}

static const struct file_operations isolview_special_ops = {
	.open		= isolview_special_open,
	.llseek		= generic_file_llseek,
};

static const struct inode_operations isolview_special_inode_ops = {
	.getattr	= isolview_getattr,
	.listxattr	= isolview_listxattr,
	.permission	= isolview_permission,
};

/* File attributes follow Delta or explicit live bindings only. */
static int isolview_fileattr_get(struct dentry *dentry,
				 struct fileattr *fa)
{
	struct inode *inode = d_inode(dentry);
	struct iso_node *node = iso_inode_node(inode);
	struct dentry *bd;
	struct path fp;
	int ret;

	bd = delta_dget(node->obj);
	if (bd) {
		struct isolview_info *info = iso_backend(node)->info;
		const struct cred *old = override_creds(info->cred);

		ret = vfs_fileattr_get(bd, fa);
		revert_creds(old);
		dput(bd);
		return ret;
	}
	if (fwd_get(node->obj, &fp)) {
		ret = vfs_fileattr_get(fp.dentry, fa);
		path_put(&fp);
		return ret;
	}
	fa->flags = 0;
	fa->flags_valid = true;
	return 0;
}

static int isolview_fileattr_set(struct user_namespace *mnt_userns,
				 struct dentry *dentry,
				 struct fileattr *fa)
{
	struct inode *inode = d_inode(dentry);
	struct iso_node *node = iso_inode_node(inode);
	struct isolview_info *info;
	struct dentry *bd;
	struct path fp;
	int ret;

	if (node->obj->fwd_state == FWD_ALIAS) {
		node = iso_alias_canon(iso_backend(node)->info, node);
		if (!node)
			return -ENOENT;
	}
	if (iso_readonly(node))
		return -EROFS;
	info = iso_backend(node)->info;
	bd = delta_dget(node->obj);
	if (bd) {
		struct vfsmount *dmnt = iso_backend(node)->delta_root.mnt;
		const struct cred *old;

		ret = mnt_want_write(dmnt);
		if (ret) {
			dput(bd);
			return ret;
		}
		old = override_creds(info->cred);
		ret = vfs_fileattr_set(&init_user_ns, bd, fa);
		revert_creds(old);
		mnt_drop_write(dmnt);
		dput(bd);
		return ret;
	}
	if (fwd_get(node->obj, &fp)) {
		ret = mnt_want_write(fp.mnt);
		if (ret) {
			path_put(&fp);
			return ret;
		}
		ret = vfs_fileattr_set(mnt_user_ns(fp.mnt), fp.dentry, fa);
		mnt_drop_write(fp.mnt);
		path_put(&fp);
		return ret;
	}
	return -EOPNOTSUPP;
}

const struct inode_operations isolview_file_inode_ops = {
	.getattr	= isolview_getattr,
	.setattr	= isolview_setattr,
	.listxattr	= isolview_listxattr,
	.permission	= isolview_permission,
	.fileattr_get	= isolview_fileattr_get,
	.fileattr_set	= isolview_fileattr_set,
};

const struct inode_operations isolview_dir_inode_ops = {
	.lookup		= isolview_lookup,
	.getattr	= isolview_getattr,
	.setattr	= isolview_setattr,
	.create		= isolview_create,
	.mkdir		= isolview_mkdir,
	.symlink	= isolview_symlink,
	.link		= isolview_link,
	.tmpfile	= isolview_tmpfile,
	.unlink		= isolview_unlink,
	.rmdir		= isolview_rmdir,
	.rename		= isolview_rename,
	.listxattr	= isolview_listxattr,
	.permission	= isolview_permission,
	.fileattr_get	= isolview_fileattr_get,
	.fileattr_set	= isolview_fileattr_set,
};

static char *iso_target_dup(struct iso_object *obj)
{
	size_t len;
	char *buf;

	for (;;) {
		iso_bind_lock(obj);
		if (!obj->target) {
			iso_bind_unlock(obj);
			return NULL;
		}
		len = strlen(obj->target) + 1;
		iso_bind_unlock(obj);

		buf = kmalloc(len, GFP_KERNEL);
		if (!buf)
			return NULL;

		iso_bind_lock(obj);
		if (!obj->target) {
			iso_bind_unlock(obj);
			kfree(buf);
			return NULL;
		}
		if (strlen(obj->target) + 1 <= len) {
			memcpy(buf, obj->target, strlen(obj->target) + 1);
			iso_bind_unlock(obj);
			return buf;
		}
		iso_bind_unlock(obj);
		kfree(buf);
	}
}

static const char *iso_link_target(struct iso_node *node,
				   struct delayed_call *done)
{
	char *copy;

	if (iso_backend(node)->live_root.dentry && !strcmp(iso_backend(node)->scope, "/proc")) {
		char *name;
		pid_t tgid, tid;

		if (iso_node_is_root_named(node, "self")) {
			tgid = task_tgid_nr(current);
			if (!tgid)
				return ERR_PTR(-ENOENT);
			name = kmalloc(12, GFP_KERNEL);
			if (!name)
				return ERR_PTR(-ENOMEM);
			sprintf(name, "%u", tgid);
			set_delayed_call(done, kfree_link, name);
			return name;
		}
		if (iso_node_is_root_named(node, "thread-self")) {
			tgid = task_tgid_nr(current);
			tid = task_pid_nr(current);
			if (!tid)
				return ERR_PTR(-ENOENT);
			name = kmalloc(32, GFP_KERNEL);
			if (!name)
				return ERR_PTR(-ENOMEM);
			sprintf(name, "%u/task/%u", tgid, tid);
			set_delayed_call(done, kfree_link, name);
			return name;
		}
	}
	/* Propagate the error instead of returning an empty link target. */
	copy = iso_target_dup(node->obj);
	if (!copy)
		return ERR_PTR(-ENOENT);
	set_delayed_call(done, kfree_link, copy);
	return copy;
}

static const char *isolview_get_link(struct dentry *dentry, struct inode *inode,
				     struct delayed_call *done)
{
	struct iso_node *node = iso_inode_node(inode);
	struct path fp;
	struct inode *real;
	const char *target;

	/* A live link needs a stable backing path. Let procfs itself check
	 * ptrace and map_files permissions before it calls nd_jump_link().
	 */
	if (!dentry)
		return ERR_PTR(-ECHILD);
	if (fwd_content_live(node->obj)) {
		if (!fwd_get(node->obj, &fp))
			return ERR_PTR(-ENOENT);
		real = d_inode(fp.dentry);
		if (real && real->i_op->get_link) {
			DEFINE_DELAYED_CALL(inner_done);

			target = real->i_op->get_link(fp.dentry, real,
						      &inner_done);
			if (!IS_ERR_OR_NULL(target)) {
				char *copy = kstrdup(target, GFP_KERNEL);

				do_delayed_call(&inner_done);
				if (!copy) {
					target = ERR_PTR(-ENOMEM);
				} else {
					set_delayed_call(done, kfree_link,
							 copy);
					target = copy;
				}
			} else {
				do_delayed_call(&inner_done);
			}
		} else {
			target = ERR_PTR(-EINVAL);
		}
		path_put(&fp);
		return target;
	}
	return iso_link_target(node, done);
}

/*
 * The VFS calls .readlink for readlink() and .get_link for path walks.
 * procfs .get_link uses nd_jump_link, which requires a nameidata context.
 * Calling it directly from readlink() would dereference a NULL pointer.
 * Pass the backing dentry to vfs_readlink so proc_get_link can derive the
 * PID namespace from the procfs superblock. A view dentry has the wrong sb.
 * procfs supplies .readlink, while kernfs can return a string via i_link
 * or get_link. For frozen links, use iso_link_target for both operations
 * so readlink and path traversal agree on the target.
 */
static int isolview_readlink(struct dentry *dentry, char __user *buf,
			     int buflen)
{
	struct inode *inode = d_inode(dentry);
	struct iso_node *node = iso_inode_node(inode);
	DEFINE_DELAYED_CALL(done);
	const char *link;
	int ret;

	if (!node)
		return -EINVAL;
	if (node->obj->fwd_state == FWD_LIVE) {
		struct path fp;

		/* Pin the binding with fwd_get across vfs_readlink. */
		if (!fwd_get(node->obj, &fp))
			return -EINVAL;
		if (!fp.dentry->d_inode) {
			path_put(&fp);
			return -EINVAL;
		}
		ret = vfs_readlink(fp.dentry, buf, buflen);
		path_put(&fp);
		return ret;
	}
	link = iso_link_target(node, &done);
	if (IS_ERR(link))
		return PTR_ERR(link);
	ret = readlink_copy(buf, buflen, link);
	do_delayed_call(&done);
	return ret;
}

const struct inode_operations isolview_symlink_inode_ops = {
	.readlink	= isolview_readlink,
	.get_link	= isolview_get_link,
	.getattr	= isolview_getattr,
	.setattr	= isolview_setattr,
	.listxattr	= isolview_listxattr,
	.permission	= isolview_permission,
};

/*
 * Refresh the label of a live PID inode from the task's current context,
 * as procfs does via pid_revalidate, pid_update_inode and security_task_to_inode.
 * A cached isec->sid can outlive a domain transition from zygote to untrusted_app.
 * A stale label can deny the app search access to its own /proc/<pid> and
 * cause EACCES on /proc/self/exe. Invalidate the dentry if the task is gone.
 */
static int isolview_d_revalidate(struct dentry *dentry, unsigned int flags)
{
	struct inode *inode;
	struct iso_node *node;
	struct task_struct *task;

	/*
	 * Frozen entries and non-PID forwards have stable identities. Keep them
	 * on the lookup_fast RCU path instead of forcing a ref-walk per component.
	 * PID forwards must check the task and update the inode label, so they
	 * need a ref-walk. Negative dentries remain valid in either walk mode.
	 * Return -ECHILD only when revalidation needs the slow path.
	 */
	if (flags & LOOKUP_RCU) {
		inode = d_inode_rcu(dentry);
		if (!inode)
			return 1;
		node = iso_inode_node(inode);
		if (node && (READ_ONCE(node->obj->fwd_pid) ||
			     (READ_ONCE(node->obj->fwd_state) == FWD_LIVE &&
			      READ_ONCE(node->obj->state) == NODE_ABSENT)))
			return -ECHILD;
		return 1;
	}

	inode = d_inode(dentry);
	if (!inode)
		return 1;
	node = iso_inode_node(inode);
	if (!node)
		return 1;
	if (!node->obj->fwd_pid) {
		struct path fp;
		int valid = 1;

		/* Names discovered by live lookup can disappear independently
		 * of the view tree. Let the source filesystem validate them.
		 */
		if (node->obj->state == NODE_ABSENT && fwd_get(node->obj, &fp)) {
			if (node->obj->pt_rule)
				valid = isolview_pt_revalidate(node, &fp, flags);
			else if (d_unhashed(fp.dentry))
				valid = 0;
			else if (fp.dentry->d_flags & DCACHE_OP_REVALIDATE)
				valid = fp.dentry->d_op->d_revalidate(fp.dentry, flags);
			path_put(&fp);
		}
		return valid;
	}

	rcu_read_lock();
	task = find_task_by_vpid(node->obj->fwd_pid);
	if (task)
		get_task_struct(task);
	rcu_read_unlock();
	if (!task)
		return 0;
	/* Do not reuse a cached PID after exit, reuse or namespace switch. */
	if (node->obj->face_start != task->start_time ||
	    !isolview_pid_visible(iso_backend(node)->info, task)) {
		put_task_struct(task);
		return 0;
	}
	security_task_to_inode(task, inode);
	/* Refresh the backing inode as well. lookup_one_len checks MAY_EXEC
	 * on the backing parent in lookup_one_common. A stale label from setcon
	 * could deny this lookup. Pin the binding with fwd_get and use the same
	 * LSM hook as procfs pid_update_inode to apply the current task context. */
	{
		struct path fp;
		int valid = 1;

		if (fwd_get(node->obj, &fp)) {
			if (fp.dentry->d_inode)
				security_task_to_inode(task,
						       fp.dentry->d_inode);
			if (!iso_node_is_pid_dir(node)) {
				if (d_unhashed(fp.dentry))
					valid = 0;
				else if (fp.dentry->d_flags & DCACHE_OP_REVALIDATE)
					valid = fp.dentry->d_op->d_revalidate(
						fp.dentry, flags);
			}
			path_put(&fp);
		} else if (!iso_node_is_pid_dir(node)) {
			valid = 0;
		}
		put_task_struct(task);
		return valid;
	}
}

static void isolview_d_release(struct dentry *dentry)
{
	/* Release captured metadata with the dentry. Open files hold their own refs. */
	if (dentry->d_fsdata) {
		dput(dentry->d_fsdata);
		dentry->d_fsdata = NULL;
	}
}

const struct dentry_operations isolview_dentry_ops = {
	.d_revalidate	= isolview_d_revalidate,
	.d_release	= isolview_d_release,
};

/*
 * iget matches object and generation, never ino alone: st_ino is
 * unique only within one real filesystem and a view spans many (/proc /sys
 * /dev /apex /data_mirror ... all carry ino=1; 11492 colliding ino groups
 * in root.mnt).  iget_locked() matches on i_ino (fs/inode.c:find_inode_fast),
 * so keying it by the capture value aliased every cross-mount collision
 * onto the first node materialised -- all of them then served that node's
 * children through i_private.  The captured ino stays the REPORTED i_ino
 * (D-3), so stat / maps / file handles keep the real-machine value.
 * Keying on obj makes the D1 dual-name contract structural: alias link
 * and canonical link share one obj (M2), so both names materialise one
 * inode (two dentries one inode) with no call-site canon discipline.
 * i_private holds the obj (same lifetime as inode); node = obj->home --
 * path-level (M4 revisits).  Object memory outlives every inode on it
 * (put_super frees the tree after shrink/evict, see isolview_put_super),
 * so pointer identity is stable.
 */
struct isolview_iget_key {
	struct iso_object *obj;
	unsigned long ino;
};

static int isolview_iget_test(struct inode *inode, void *data)
{
	const struct isolview_iget_key *key = data;

	return inode->i_private == key->obj && inode->i_ino == key->ino;
}

static int isolview_iget_set(struct inode *inode, void *data)
{
	const struct isolview_iget_key *key = data;

	inode->i_ino = key->ino;
	inode->i_private = key->obj;
	return 0;
}

/* Clear obj->inode on eviction. After a replacing rename, d_delete may
 * drop the last inode reference. Leaving the pointer in place would let
 * early release checks or inode sync access a freed inode. */
void isolview_evict_inode(struct inode *inode)
{
	struct iso_object *obj = iso_inode_obj(inode);
	struct dentry *dead = NULL;

	if (obj) {
		iso_bind_lock(obj);
		/* An old fd must never detach a newly created generation. */
		if (obj->inode == inode) {
			obj->inode = NULL;
			if (obj->state == NODE_GONE) {
				dead = obj->delta_d;
				obj->delta_d = NULL;
			}
		}
		iso_bind_unlock(obj);
	}
	truncate_inode_pages_final(&inode->i_data);
	clear_inode(inode);
	if (dead)
		dput(dead);
	if (!obj)
		return;
	if (obj->face_inst) {
		iso_face_node_free(obj->home);
		return;
	}

	iso_obj_put_inode(obj);
}

/* /proc/self/maps normally reads i_sb->s_dev directly. Use the per-node
 * device for isolview inodes so maps and stat report the same value. */
dev_t isolview_inode_dev(struct inode *inode)
{
	struct iso_node *node;

	if (inode->i_sb->s_magic != ISOLVIEW_MAGIC)
		return inode->i_sb->s_dev;
	node = iso_inode_node(inode);
	return node && node->obj->dev ? node->obj->dev : inode->i_sb->s_dev;
}
EXPORT_SYMBOL_GPL(isolview_inode_dev);

struct inode *isolview_real_sock_inode(struct inode *inode)
{
	struct iso_node *node;
	struct path fp;
	struct inode *real;

	if (!inode || inode->i_sb->s_magic != ISOLVIEW_MAGIC)
		return NULL;
	node = iso_inode_node(inode);
	if (!node || !fwd_get(node->obj, &fp))
		return NULL;
	real = d_backing_inode(fp.dentry);
	if (real)
		real = igrab(real);
	path_put(&fp);
	return real;
}
EXPORT_SYMBOL_GPL(isolview_real_sock_inode);

static void isolview_inode_fill(struct inode *inode, struct iso_node *node)
{
	inode->i_mode = node->obj->mode;
	i_uid_write(inode, node->obj->uid);
	i_gid_write(inode, node->obj->gid);
	set_nlink(inode, node->obj->nlink);
	i_size_write(inode, node->obj->size);
	inode->i_blocks = node->obj->blocks;
	inode->i_atime = node->obj->atime;
	inode->i_mtime = node->obj->mtime;
	inode->i_ctime = node->obj->ctime;
	if (S_ISCHR(node->obj->mode) || S_ISBLK(node->obj->mode))
		inode->i_rdev = MKDEV(node->obj->rdev_major, node->obj->rdev_minor);
	if (!node->obj->face_inst) {
		struct isolview_info *info = iso_backend(node)->info;

		iso_tree_lock(info);
		node->obj->inode_count++;
		iso_tree_unlock(info);
	}
	iso_bind_lock(node->obj);
	if (node->obj->ino == inode->i_ino)
		node->obj->inode = inode;
	iso_bind_unlock(node->obj);

	if (S_ISDIR(node->obj->mode)) {
		inode->i_op = &isolview_dir_inode_ops;
		inode->i_fop = &isolview_dir_ops;
	} else if (S_ISLNK(node->obj->mode)) {
		inode->i_op = &isolview_symlink_inode_ops;
	} else if (S_ISSOCK(node->obj->mode) || S_ISFIFO(node->obj->mode)) {
		/* Preserve the type for stat and fail open with -ENXIO. */
		inode->i_op = &isolview_special_inode_ops;
		inode->i_fop = &isolview_special_ops;
	} else if ((S_ISCHR(node->obj->mode) || S_ISBLK(node->obj->mode)) &&
		   node->obj->pt_rule &&
		   (node->obj->pt_rule->flags & ISO_PT_DEV)) {
		inode->i_op = &isolview_special_inode_ops;
		init_special_inode(inode, node->obj->mode,
				   MKDEV(node->obj->rdev_major,
					 node->obj->rdev_minor));
	} else {
		inode->i_op = &isolview_file_inode_ops;
		inode->i_fop = &isolview_file_ops;
		/* Keep inode->i_mapping pointing to &inode->i_data for the
		 * entire inode lifetime. Never alias a backing inode's
		 * i_mapping without pinning it; open files delegate
		 * file->f_mapping to their own pinned real file instead. */
		inode->i_mapping->a_ops = &isolview_a_ops;
	}
}

struct inode *isolview_iget(struct super_block *sb, struct iso_node *node)
{
	struct isolview_iget_key key = { .obj = node->obj };
	struct inode *inode;
	unsigned long hashval;

	iso_might_sleep();
	iso_bind_lock(key.obj);
	if (!key.obj->ino) {
		struct isolview_info *info = sb->s_fs_info;

		key.obj->ino = ISO_INO_SYNTH_BASE +
			       atomic64_inc_return(&info->new_ino);
	}
	/* Recreating a name reuses the object but assigns a new ino.
	 * Spread old generations across buckets, using the same snapshot
	 * for the hash, comparison and insertion.
	 */
	key.ino = key.obj->ino;
	iso_bind_unlock(key.obj);
	hashval = (unsigned long)key.obj ^ hash_64(key.ino, 32);
	inode = iget5_locked(sb, hashval, isolview_iget_test,
			     isolview_iget_set, &key);
	if (!inode)
		return ERR_PTR(-ENOMEM);
	if (!(inode->i_state & I_NEW))
		return inode;
	isolview_inode_fill(inode, node);
	unlock_new_inode(inode);
	return inode;
}

/* Use the iget5 cache as the registry for per-task variants. Match
 * (face_idx, tgid, start_time) in face_iget_test to share an inode.
 * Only a miss calls the set callback and consumes the spare node.
 * The caller frees unused spares. Eviction frees the attached variant.
 * The inode cache lock serializes lookup and eviction. */
static int face_iget_test(struct inode *inode, void *data)
{
	struct iso_node *n = iso_inode_node(inode);
	struct iso_node *p = data;

	return n->obj->face_inst && n->obj->face_idx == p->obj->face_idx &&
	       n->obj->face_tgid == p->obj->face_tgid &&
	       n->obj->face_start == p->obj->face_start;
}

static int face_iget_set(struct inode *inode, void *data)
{
	struct iso_node *n = data;

	inode->i_ino = n->obj->ino;
	inode->i_private = n->obj;
	return 0;
}

struct inode *isolview_face_iget(struct super_block *sb, struct iso_node *node)
{
	struct inode *inode;
	unsigned long key;

	key = (unsigned long)node->obj->face_start ^
	      ((unsigned long)node->obj->face_tgid << 20) ^
	      node->obj->face_idx;
	inode = iget5_locked(sb, key, face_iget_test, face_iget_set, node);
	if (!inode) {
		iso_face_node_free(node);
		return ERR_PTR(-ENOMEM);
	}
	if (!(inode->i_state & I_NEW)) {
		/* Cache hit. The set callback did not consume the spare. */
		iso_face_node_free(node);
		return inode;
	}
	isolview_inode_fill(inode, node);
	/* Set the SID from the task context at creation and leave it unchanged. */
	isolview_face_born(node);
	unlock_new_inode(inode);
	return inode;
}
