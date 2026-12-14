// SPDX-License-Identifier: GPL-2.0
/*
 * IsolView: Android kernel-level filesystem view isolation
 * Copyright (C) 2026 BaoMaoCat
 *
 * 按需实例化视图 inode，并提供采集属性。
 * 普通节点使用对象和 inode 号共同识别，设备节点从采集记录取得 i_rdev。
 * generic_fillattr 不提供 btime，部分文件属性也需从节点补充。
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

#include "isolview.h"

static int isolview_getattr(struct user_namespace *mnt_userns,
			    const struct path *path, struct kstat *stat,
			    u32 request_mask, unsigned int flags)
{
	struct inode *inode = d_inode(path->dentry);
	struct iso_node *node = iso_inode_node(inode);

	/* FWD_LIVE 的属性由底层文件系统提供。vfs_statx 会用当前挂载 ID 覆盖 stx_mnt_id。 */
	if (fwd_content_live(node->obj)) {
		struct path fp;
		int fret;

		/* 在 getattr 期间持有底层路径引用。 */
		if (!fwd_get(node->obj, &fp)) {
			return -ENOENT;
		}
		fret = vfs_getattr(&fp, stat, request_mask, flags);
		path_put(&fp);
		if (fret) {
			return -ENOENT;
		}
		stat->result_mask |= STATX_BASIC_STATS | STATX_BTIME;
		return 0;
	}

	/* 别名使用规范节点的身份属性和时间戳。 */
	if (node->obj->fwd_state == FWD_ALIAS) {
		node = iso_alias_canon(node->obj->info, node);
		if (!node)
			return -ENOENT;
	}

	/*
	 * 写操作已同步节点属性，查询时无需探测 delta。
	 * 已删除的对象仍可能由打开的描述符引用，因此仅拒绝 NODE_ABSENT。
	 */
	if (iso_node_state(node) == NODE_ABSENT) {
		return -ENOENT;
	}

	/*
	 * 对于已从哈希表移除的目录项，使用其保留的底层对象，
	 * 确保旧文件描述符的 fstat 与 read 访问同一文件。
	 */
	if (d_unhashed(path->dentry)) {
		struct dentry *face = delta_dget_face(node, path->dentry);

		if (face) {
			struct isolview_info *info = node->obj->info;
			struct path fp = { .mnt = info->delta_root.mnt,
					   .dentry = face };
			int fret = vfs_getattr(&fp, stat, request_mask, flags);

			dput(face);
			if (fret)
				return -ENOENT;
			stat->result_mask |= STATX_BASIC_STATS | STATX_BTIME;
			return 0;
		}
	}

	/* 通过别名访问时，规范节点的 inode 可能已被回收。 */
	spin_lock(&node->obj->bind_lock);
	generic_fillattr(mnt_userns, node->obj->inode ?: inode, stat);
	spin_unlock(&node->obj->bind_lock);
	/*
	 * touch_atime 会更新 inode 的访问时间。使用节点中的时间戳，
	 * 使 base 保留采集值，delta 使用最近一次刷新时的值。
	 */
	stat->atime = node->obj->atime;
	stat->mtime = node->obj->mtime;
	stat->ctime = node->obj->ctime;
	stat->btime = node->obj->btime;
	stat->dev = node->obj->dev;	/* 采用节点所属挂载的设备号。 */
	stat->attributes = node->obj->attr;
	stat->attributes_mask = node->obj->amask;
	stat->result_mask |= STATX_BASIC_STATS | STATX_BTIME;
	return 0;
}

/*
 * 按需在 delta 层创建底层对象，notify_change 成功后刷新节点。
 * 锁顺序为 VFS 持有的视图 inode 在前，底层 inode 在后。
 */
static int isolview_setattr(struct user_namespace *mnt_userns,
			    struct dentry *dentry, struct iattr *attr)
{
	struct inode *inode = d_inode(dentry);
	struct iso_node *node = iso_inode_node(inode);
	struct isolview_info *info = inode->i_sb->s_fs_info;
	struct dentry *tgt, *dd = NULL;
	struct path fp;
	bool is_fwd = false;
	int ret;

	/* FWD_LIVE 委托底层文件系统更新属性，持有路径引用直到 notify_change 完成。 */
	if (node->obj->fwd_state == FWD_LIVE) {
		if (!fwd_get(node->obj, &fp))
			return -ENOENT;
		tgt = fp.dentry;
		is_fwd = true;
	} else {
		if (iso_node_state(node) == NODE_ABSENT)
			return -ENOENT;
		/* 采集对象的属主固定。仅允许对使用合成 inode 号的对象修改属主。 */
		if ((attr->ia_valid & (ATTR_UID | ATTR_GID)) &&
		    node->obj->ino && node->obj->ino < ISO_INO_SYNTH_BASE)
			return -EPERM;
		if (!info->delta_abs)
			return -ENODEV;
		/* 已删除但仍打开的对象可继续使用原绑定，不能重新物化。 */
		if (!delta_bound(node)) {
			ret = delta_materialize(info, node);
			if (ret)
				return ret;
		}
		dd = delta_dget_face(node, dentry);
		if (!dd)
			return -ENOENT;
		tgt = dd;
	}

	inode_lock(tgt->d_inode);
	ret = notify_change(mnt_userns, tgt, attr, NULL);
	inode_unlock(tgt->d_inode);
	if (is_fwd)
		path_put(&fp);
	else
		dput(dd);
	if (!ret && !is_fwd)
		delta_refresh(info, node);
	return ret;
}

/* 将更新后的节点属性同步到已实例化的 inode。仅合成 inode 同步属主。 */
void isolview_inode_sync(struct iso_node *node)
{
	struct inode *inode;

	spin_lock(&node->obj->bind_lock);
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
	spin_unlock(&node->obj->bind_lock);
}

/*
 * 优先使用底层文件系统的权限回调，保留其特有的返回值。
 * 例如，proc_pid_permission 在 hidepid=INVISIBLE 下可返回 -ENOENT。
 */
static int isolview_permission(struct user_namespace *mnt_userns,
			       struct inode *inode, int mask)
{
	struct iso_node *node = iso_inode_node(inode);
	struct isolview_info *info = node->obj->info;
	struct path fp;
	struct inode *ri;
	int ret;

	/* FUSE 的访问检查交由底层 inode 的 fuse_permission 处理。 */

	/*
	 * 先于 DAC 拒绝对只读快照内容的写入。目录项变更由各目录操作检查。
	 * FWD_LIVE 和 delta 节点沿用底层权限规则。
	 */
	if ((mask & MAY_WRITE) && !S_ISDIR(inode->i_mode) &&
	    node->obj->fwd_state != FWD_LIVE && !delta_backed(node) &&
	    t0_content_ro(node)) {
		return -EROFS;
	}

	/* 底层路径查找和权限回调可能睡眠，不能在 RCU-walk 中执行。 */
	if (mask & MAY_NOT_BLOCK) {
		/* 已绑定或需要绑定的节点退回 ref-walk，其余节点使用通用权限检查。 */
		if (fwd_is_bound(node->obj) ||
		    (info->live_root.dentry && node->obj->fwd_state == FWD_NONE &&
		     READ_ONCE(node->obj->state) != NODE_DELTA))
			return -ECHILD;
		return generic_permission(mnt_userns, inode, mask);
	}
	/*
	 * 首次检查权限时按需绑定底层路径，不改变采集内容。
	 * NODE_DELTA 只存在于 delta 层。NODE_BASE_DELTA 仍有原始路径，
	 * 因此保留底层文件系统的权限检查。
	 */
	if (node->obj->fwd_state == FWD_NONE &&
	    node->obj->state != NODE_DELTA &&
	    info->live_root.dentry) {
		if (fwd_bind_live(info, node) == 0) {
			/* 保留并发设置的 FWD_LIVE 状态。 */
			spin_lock(&node->obj->bind_lock);
			if (node->obj->fwd_state == FWD_NONE)
				node->obj->fwd_state = FWD_PERM;
			spin_unlock(&node->obj->bind_lock);
		}
	}
	/* 权限检查可使用任意有效绑定，包括 fwd_get 不返回的 FWD_PERM。 */
	spin_lock(&node->obj->bind_lock);
	if (node->obj->fwd.dentry) {
		fp = node->obj->fwd;
		path_get(&fp);
		spin_unlock(&node->obj->bind_lock);
	} else {
		spin_unlock(&node->obj->bind_lock);
		return generic_permission(mnt_userns, inode, mask);
	}
	ri = fp.dentry->d_inode;
	/* 同一超级块上的权限委托会递归调用 isolview_permission。 */
	if (ri->i_sb == inode->i_sb) {
		path_put(&fp);
		return generic_permission(mnt_userns, inode, mask);
	}
	if (ri->i_op->permission)
		ret = ri->i_op->permission(mnt_userns, ri, mask);
	else
		ret = generic_permission(mnt_userns, ri, mask);
	path_put(&fp);
	return ret;
}

/*
 * 快照中的 socket 和 FIFO 仅保留类型，没有可连接的对端。
 * 打开时返回 -ENXIO，避免阻塞等待。属性更新由 VFS 的 simple_setattr 处理。
 */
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

/* fileattr 优先使用 delta，其次使用 FWD_LIVE。无底层文件时读取返回零标志，写入不受支持。 */
static struct dentry *fileattr_backing(struct iso_node *node)
{
	struct dentry *bd = delta_dget(node->obj);

	if (bd)
		return bd;
	if (node->obj->fwd_state == FWD_LIVE && node->obj->fwd.dentry)
		return dget(node->obj->fwd.dentry);
	return NULL;
}

static int isolview_fileattr_get(struct dentry *dentry,
				struct fileattr *fa)
{
	struct inode *inode = d_inode(dentry);
	struct iso_node *node = iso_inode_node(inode);
	struct dentry *bd;
	int ret;

	bd = fileattr_backing(node);
	if (bd) {
		ret = vfs_fileattr_get(bd, fa);
		dput(bd);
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
	struct dentry *bd;
	int ret;

	bd = fileattr_backing(node);
	if (bd) {
		ret = vfs_fileattr_set(mnt_userns, bd, fa);
		dput(bd);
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

/*
 * readlink 和 get_link 共用链接目标。procfs 的 self 和 thread-self
 * 根据当前任务生成 <tgid> 和 <tgid>/task/<tid>，由 delayed_call
 * 释放动态字符串。其他非委托链接使用节点中保存的目标。
 */
static const char *iso_link_target(struct iso_node *node,
				   struct isolview_info *info,
				   struct delayed_call *done)
{
	if (info->live_root.dentry && !strcmp(info->scope, "/proc")) {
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
	return node->obj->target ? node->obj->target : "";
}

static const char *isolview_get_link(struct dentry *dentry, struct inode *inode,
				     struct delayed_call *done)
{
	struct iso_node *node = iso_inode_node(inode);
	struct isolview_info *info = inode->i_sb->s_fs_info;

	/* 优先委托 FWD_LIVE 链接，例如 /proc/<pid>/exe 使用当前的底层链接目标。 */
	if (node->obj->fwd_state == FWD_LIVE) {
		struct path fp;
		struct dentry *rd;
		struct inode *ri;
		const char *lret;

		if (!dentry) {
			/*
			 * 在 RCU 读侧获取 dentry 引用，并将 NULL 原样传给底层 get_link，
			 * 以便底层判断能否在 RCU-walk 中完成查找，必要时返回 -ECHILD。
			 */
			rcu_read_lock();
			rd = node->obj->fwd.dentry;
			if (rd)
				dget(rd);
			rcu_read_unlock();
			if (!rd)
				return ERR_PTR(-ECHILD);
			ri = rd->d_inode;
			lret = (ri && ri->i_op->get_link) ?
				ri->i_op->get_link(NULL, ri, done) :
				ERR_PTR(-EINVAL);
			dput(rd);
			return lret;
		}
		if (!fwd_get(node->obj, &fp))
			return ERR_PTR(-ECHILD);
		ri = fp.dentry->d_inode;
		if (ri->i_op->get_link)
			lret = ri->i_op->get_link(fp.dentry, ri, done);
		else
			lret = ERR_PTR(-EINVAL);
		path_put(&fp);
		return lret;
	}
	/*
	 * 生成目标字符串可能睡眠，已保存的目标也可能被 delta_refresh 替换。
	 * 非委托链接统一退回 ref-walk。
	 */
	if (!dentry)
		return ERR_PTR(-ECHILD);
	return iso_link_target(node, info, done);
}

/*
 * 路径解析通过 get_link，readlink 系统调用通过 readlink。
 * procfs 的 get_link 可以调用依赖 nameidata 的 nd_jump_link。
 * 读取委托链接时使用 vfs_readlink 和底层 dentry，保证 procfs 能从
 * 正确的超级块获取 PID 命名空间。非委托链接共用 iso_link_target。
 */
static int isolview_readlink(struct dentry *dentry, char __user *buf,
			     int buflen)
{
	struct inode *inode = d_inode(dentry);
	struct iso_node *node = iso_inode_node(inode);
	struct isolview_info *info = inode->i_sb->s_fs_info;
	DEFINE_DELAYED_CALL(done);
	const char *link;
	int ret;

	if (!node)
		return -EINVAL;
	if (node->obj->fwd_state == FWD_LIVE) {
		struct path fp;

		/* 在 vfs_readlink 期间持有底层路径引用。 */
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
	link = iso_link_target(node, info, &done);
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
 * 与 procfs 的 pid_revalidate 一样，按任务当前的安全上下文刷新 inode 标签。
 * 任务切换安全域后初始标签可能已过期。任务不存在时返回 0，使 dentry 失效。
 */
static int isolview_d_revalidate(struct dentry *dentry, unsigned int flags)
{
	struct inode *inode;
	struct iso_node *node;
	struct task_struct *task;

	/*
	 * 只有关联 PID 的委托节点需要查询任务并写入标签，必须退回 ref-walk。
	 * 其他节点和负 dentry 可直接在 RCU-walk 中完成验证。
	 */
	if (flags & LOOKUP_RCU) {
		inode = d_inode_rcu(dentry);
		if (!inode)
			return 1;
		node = iso_inode_node(inode);
		if (node && node->obj->fwd_state == FWD_LIVE && node->obj->fwd_pid)
			return -ECHILD;
		return 1;
	}

	inode = d_inode(dentry);
	if (!inode)
		return 1;
	node = iso_inode_node(inode);
	if (!node || node->obj->fwd_state != FWD_LIVE || !node->obj->fwd_pid)
		return 1;

	rcu_read_lock();
	task = find_task_by_vpid(node->obj->fwd_pid);
	if (task)
		get_task_struct(task);
	rcu_read_unlock();
	if (!task)
		return 0;
	security_task_to_inode(task, inode);
	/*
	 * 同时刷新底层 inode 标签。fwd_lookup 调用 lookup_one_len 时，
	 * 底层父目录的 MAY_EXEC 检查也需要当前任务的安全上下文。
	 */
	{
		struct path fp;

		if (fwd_get(node->obj, &fp)) {
			if (fp.dentry->d_inode)
				security_task_to_inode(task,
						       fp.dentry->d_inode);
			path_put(&fp);
		}
	}
	put_task_struct(task);
	return 1;
}

static void isolview_d_release(struct dentry *dentry)
{
	/* 释放此 dentry 保留的底层对象引用。打开的文件持有独立引用。 */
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
 * 同一视图可以覆盖多个挂载，单独的 inode 号无法区分跨挂载的对象。
 * 用对象指针和当前 inode 号共同匹配缓存，使别名共享同一代 inode，
 * 同时区分同名重建前后的对象。i_private 保存对象指针，路径节点由
 * obj->home 提供。卸载时先回收 inode，再释放节点树。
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

/* 回收 inode 时清除对象中的对应引用，避免后续同步访问已释放的 inode。 */
void isolview_evict_inode(struct inode *inode)
{
	struct iso_object *obj = iso_inode_obj(inode);
	struct dentry *dead = NULL;

	if (obj) {
		spin_lock(&obj->bind_lock);
		/* 旧文件描述符释放时不得清除新一代 inode 的引用。 */
		if (obj->inode == inode) {
			obj->inode = NULL;
			if (obj->state == NODE_GONE) {
				dead = obj->delta_d;
				obj->delta_d = NULL;
			}
		}
		spin_unlock(&obj->bind_lock);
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

/* /proc/self/maps 默认使用超级块的设备号。视图 inode 使用节点设备号，与 stat 一致。 */
dev_t isolview_inode_dev(struct inode *inode)
{
	struct iso_node *node;

	if (inode->i_sb->s_magic != ISOLVIEW_MAGIC)
		return inode->i_sb->s_dev;
	node = iso_inode_node(inode);
	return node && node->obj->dev ? node->obj->dev : inode->i_sb->s_dev;
}
EXPORT_SYMBOL_GPL(isolview_inode_dev);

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
		struct isolview_info *info = node->obj->info;

		spin_lock(&info->tree_lock);
		node->obj->inode_count++;
		spin_unlock(&info->tree_lock);
	}
	spin_lock(&node->obj->bind_lock);
	if (node->obj->ino == inode->i_ino)
		node->obj->inode = inode;
	spin_unlock(&node->obj->bind_lock);

	if (S_ISDIR(node->obj->mode)) {
		inode->i_op = &isolview_dir_inode_ops;
		inode->i_fop = &isolview_dir_ops;
	} else if (S_ISLNK(node->obj->mode)) {
		inode->i_op = &isolview_symlink_inode_ops;
	} else if (S_ISSOCK(node->obj->mode) || S_ISFIFO(node->obj->mode)) {
		/* 保留 socket 和 FIFO 的类型，打开时返回 -ENXIO。 */
		inode->i_op = &isolview_special_inode_ops;
		inode->i_fop = &isolview_special_ops;
	} else {
		inode->i_op = &isolview_file_inode_ops;
		inode->i_fop = &isolview_file_ops;
		/*
		 * delta 和委托文件使用底层页缓存。获取映射时持有 dentry 引用，
		 * 不得向用户空间暴露 i_mapping->host。
		 */
		{
			struct dentry *bd = delta_dget(node->obj);
			struct path fp;

			if (bd) {
				inode->i_mapping =
					bd->d_inode->i_mapping;
				dput(bd);
			} else if (fwd_get(node->obj, &fp)) {
				inode->i_mapping =
					fp.dentry->d_inode->i_mapping;
				path_put(&fp);
			} else {
				inode->i_mapping->a_ops = &isolview_a_ops;
			}
		}
	}
}

struct inode *isolview_iget(struct super_block *sb, struct iso_node *node)
{
	struct isolview_iget_key key = { .obj = node->obj };
	struct inode *inode;
	unsigned long hashval;

	spin_lock(&key.obj->bind_lock);
	if (!key.obj->ino) {
		struct isolview_info *info = sb->s_fs_info;

		key.obj->ino = ISO_INO_SYNTH_BASE +
			       atomic64_inc_return(&info->new_ino);
	}
	/*
	 * 同名重建可复用对象，但需分配新的 inode 号。
	 * 哈希、比较和插入使用同一份快照，以区分各代 inode。
	 */
	key.ino = key.obj->ino;
	spin_unlock(&key.obj->bind_lock);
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

/*
 * 按 (face_idx, tgid, start_time) 复用任务对应的 inode。
 * 缓存未命中时由 inode 接管变体节点并在回收时释放。
 * 命中时 iget5_locked 不调用 set，调用方负责释放备用节点。
 */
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
		/* 缓存已命中，释放未使用的备用节点。 */
		iso_face_node_free(node);
		return inode;
	}
	isolview_inode_fill(inode, node);
	/* 根据任务上下文初始化新节点的安全标签。 */
	isolview_face_born(node);
	unlock_new_inode(inode);
	return inode;
}
