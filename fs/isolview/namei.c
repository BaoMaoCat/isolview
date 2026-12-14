// SPDX-License-Identifier: GPL-2.0
/*
 * IsolView: Android kernel-level filesystem view isolation
 * Copyright (C) 2026 BaoMaoCat
 *
 * 目录项查找、目录枚举和写操作。
 * 查找优先使用 delta 中的节点。已删除的节点不回退到 base。
 * 目录枚举按名称排序，动态目录按需委托底层文件系统。
 */
#include <linux/fs.h>
#include <linux/fs_types.h>
#include <linux/fs_struct.h>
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

#include "isolview.h"

extern struct vfsmount *lookup_mnt(const struct path *path);

/*
 * 从 delta 更新文件属性。新建对象分配合成 inode 号，
 * 采集对象保留原有 inode 号和属主。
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
		/* 同步 delta 新建对象的属主，使 chown 结果对后续查询可见。 */
		node->obj->uid = from_kuid(&init_user_ns, st->uid);
		node->obj->gid = from_kgid(&init_user_ns, st->gid);
	}
}

/* fwd_lookup 和 serve_pass 在绑定时从底层 kstat 初始化节点属性。 */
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
}

/*
 * 绑定时同时更新文件属性和安全标签。属性来自 kstat，
 * 标签取自底层 inode 的 LSM SID，可覆盖 genfscon 和 xattr 两种来源。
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
	bool put = false;

	/* 锁内清除绑定，锁外调用可能睡眠的 path_put。 */
	spin_lock(&obj->bind_lock);
	/* 非空 dentry 表示持有路径引用，包括仅用于权限检查的绑定。 */
	if (obj->fwd.dentry) {
		old = obj->fwd;
		/* 清空路径，允许后续重新绑定。 */
		obj->fwd.dentry = NULL;
		obj->fwd.mnt = NULL;
		obj->fwd_state = FWD_NONE;
		put = true;
	}
	spin_unlock(&obj->bind_lock);
	if (put)
		path_put(&old);
}

/* 在锁内获取内容委托路径的引用。成功时调用方负责 path_put。 */
bool fwd_get(struct iso_object *obj, struct path *out)
{
	spin_lock(&obj->bind_lock);
	/* 仅用于权限检查的绑定不能作为内容或映射来源。 */
	if (fwd_content_live(obj) && obj->fwd.dentry) {
		*out = obj->fwd;
		path_get(out);
		spin_unlock(&obj->bind_lock);
		return true;
	}
	spin_unlock(&obj->bind_lock);
	return false;
}

/*
 * nid 为 0 时没有采集内容，可单独引用底层路径而不改变身份属性。
 * 成功返回 0，调用方负责 path_put。失败返回负错误码。
 */
int fwd_get_hole(struct isolview_info *info, struct iso_node *node,
		 struct path *out)
{
	int ret;

	if (node->obj->nid)
		return -EINVAL;
	ret = fwd_bind_live(info, node);
	if (ret)
		return ret;
	spin_lock(&node->obj->bind_lock);
	if (!node->obj->fwd.dentry) {
		spin_unlock(&node->obj->bind_lock);
		return -ENOENT;
	}
	*out = node->obj->fwd;
	path_get(out);
	spin_unlock(&node->obj->bind_lock);
	return 0;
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

/* 视图中新建对象归创建者所有，底层文件的属主可能是挂载者。 */
static void node_paint_creator(struct iso_node *node)
{
	node->obj->uid = from_kuid(&init_user_ns, current_fsuid());
	node->obj->gid = from_kgid(&init_user_ns, current_fsgid());
}

/*
 * 在底层文件系统查找并绑定节点。每次查找都重新查询 procfs，
 * 使已退出任务的 PID 路径返回 -ENOENT。
 */
static struct dentry *fwd_lookup(struct dentry *dentry, struct path *base,
				 struct iso_node *parent)
{
	struct isolview_info *info = dentry->d_sb->s_fs_info;
	struct iso_node *node;
	struct inode *inode;
	struct path real;
	struct dentry *d;
	struct kstat st;

	real = *base;
	inode_lock(real.dentry->d_inode);
	d = lookup_one_len(dentry->d_name.name, real.dentry,
			   dentry->d_name.len);
	inode_unlock(real.dentry->d_inode);
	if (IS_ERR(d))
		return d;
	if (d_is_negative(d)) {
		dput(d);
		return ERR_PTR(-ENOENT);
	}
	real.dentry = d;
	if (vfs_getattr(&real, &st, STATX_BASIC_STATS | STATX_BTIME, 0)) {
		dput(d);
		return ERR_PTR(-ENOENT);
	}
	node = iso_node_attach(info, parent, dentry->d_name.name);
	if (!node) {
		dput(d);
		return ERR_PTR(-ENOMEM);
	}
	/* 绑定时初始化 mmap 和 read_folio 所需的属性以及安全标签。 */
	node_paint_attach(node, real.dentry->d_inode, &st);
	/*
	 * 在锁内检查并发布绑定。若已有绑定，释放本次查找的引用。
	 * 首次绑定接管 dentry 引用并获取挂载引用。
	 */
	spin_lock(&node->obj->bind_lock);
	if (node->obj->fwd_state == FWD_LIVE || node->obj->fwd.dentry) {
		spin_unlock(&node->obj->bind_lock);
		/* 这里只持有 dentry 引用，挂载由 base 持有。 */
		dput(real.dentry);
	} else {
		node->obj->fwd = real;
		mntget(real.mnt);
		node->obj->fwd_state = FWD_LIVE;
		spin_unlock(&node->obj->bind_lock);
	}
	/* proc 根目录下的数字名称指定 PID，子节点继承父节点的任务标识。 */
	if (!parent->parent) {
		if (kstrtoint((const char *)dentry->d_name.name, 10,
			      &node->obj->fwd_pid))
			node->obj->fwd_pid = 0;
	} else {
		node->obj->fwd_pid = parent->obj->fwd_pid;
	}
	/* node_paint_attach 已设置标签。 */
	inode = isolview_iget(dentry->d_sb, node);
	if (IS_ERR(inode))
		return ERR_CAST(inode);
	d_add(dentry, inode);
	return NULL;
}

/* self 和 thread-self 的目标由当前任务决定，无需绑定。 */
static bool iso_magic_link(struct isolview_info *info, struct iso_node *node)
{
	return !strcmp(info->scope, "/proc") &&
	       (iso_node_is_root_named(node, "self") ||
		iso_node_is_root_named(node, "thread-self"));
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
	if (canon->obj->label)
		iso_label_take(dst, kstrdup(canon->obj->label, GFP_KERNEL),
			       ISO_LABEL_LIVE);
}

struct dentry *isolview_lookup(struct inode *dir, struct dentry *dentry,
			       unsigned int flags)
{
	struct iso_node *parent = iso_inode_node(dir);
	struct isolview_info *info = dir->i_sb->s_fs_info;
	struct iso_node *node;
	struct inode *inode;

	parent = parent->obj->home;
	/* 别名目录的子节点必须在视图内的规范目录中查找。 */
	if (parent->obj->fwd_state == FWD_ALIAS) {
		parent = iso_alias_canon(info, parent);
		if (!parent) {
			d_add(dentry, NULL);
			return NULL;
		}
		parent = parent->obj->home;
	}

	/* proc 根目录下的 PID 以当前 procfs 为准，忽略采集时的 PID 记录。 */
	if (info->live_root.dentry && !parent->parent &&
	    name_is_numeric(dentry->d_name.name))
		return fwd_lookup(dentry, &info->live_root, parent);

	/* 挂载扫描和写操作已将 delta 状态同步到节点树，查找时无需逐项访问底层目录。 */
	if (parent->obj->fwd_state == FWD_LIVE) {
		/* 委托目录优先查找 delta 节点，其余名称由底层文件系统解析。 */
		node = iso_node_find(parent, dentry->d_name.name);
		if (node && delta_backed(node))
			goto hit;
		/*
		 * 视图内读取 mounts、mountinfo 等文件时，按 serve_list 中的文件名
		 * 选择对应的采集内容。宿主读取或缺少采集内容时使用底层文件系统。
		 */
		if (info->n_faces && isolation_view_reader()) {
			int fi;

			for (fi = 0; fi < info->n_faces; fi++)
				if (!strcmp(dentry->d_name.name,
					    info->faces[fi].name)) {
					struct inode *fin;

					node = info->faces[fi].node;
					if (!node || !node->obj->nid)
						break;
					/* 按任务复用 inode。无关联 PID 的全局文件使用模板及其标签。 */
					fin = isolview_face_inode_get(info,
						dir->i_sb, fi, parent);
					if (fin) {
						d_add(dentry, fin);
						return NULL;
					}
					goto hit;
				}
		}
		return fwd_lookup(dentry, &parent->obj->fwd, parent);
	}
	node = iso_node_find(parent, dentry->d_name.name);
	if (!node)
		goto try_fwd;
	/* 普通节点必须存在。已有别名只要仍能解析到规范节点，就可复用绑定。 */
	if (!node_exists(node)) {
		if (node->obj->fwd_state == FWD_ALIAS &&
		    iso_alias_canon(info, node))
			goto hit;
		goto try_fwd;
	}
hit:
	/*
	 * 仅在 /proc 实例中委托采集的普通符号链接，并核对底层类型。
	 * readlink 和 get_link 需使用同一当前目标。魔法链接和 delta 链接
	 * 单独处理，根实例的权限绑定不影响采集的链接目标。
	 */
	if (!strcmp(info->scope, "/proc") && info->live_root.dentry &&
	    node->obj->fwd_state != FWD_LIVE &&
	    !delta_backed(node) && S_ISLNK(node->obj->mode) &&
	    !iso_magic_link(info, node) &&
	    !fwd_bind_live(info, node)) {
		/* fwd_bind_live 已在锁内发布绑定。 */
		struct inode *ri = node->obj->fwd.dentry->d_inode;

		if (ri && S_ISLNK(ri->i_mode)) {
			struct kstat st;

			if (!vfs_getattr(&node->obj->fwd, &st,
					 STATX_BASIC_STATS | STATX_BTIME, 0))
				node_paint_live(node, &st);
			node_paint_label_live(node, ri);
			spin_lock(&node->obj->bind_lock);
			node->obj->fwd_state = FWD_LIVE;
			spin_unlock(&node->obj->bind_lock);
		} else {
			fwd_unbind(node);
		}
	}
	/* 别名与规范名共享对象，同一代对象使用同一个 inode。 */
	inode = isolview_iget(dir->i_sb, node);
	if (IS_ERR(inode))
		return ERR_CAST(inode);
	/* 遇到绑定挂载点时返回挂载根，后续查找由该挂载处理。 */
	if (d_mountpoint(dentry)) {
		struct path p;

		p.mnt = current->fs->pwd.mnt;
		p.dentry = dentry;
		{
			struct vfsmount *m = lookup_mnt(&p);

			if (m) {
				struct dentry *root = m->mnt_root;

				mntput(m);
				iput(inode);
				d_drop(dentry);
				dget(root);
				return root;
			}
		}
	}
	d_add(dentry, inode);
	return NULL;
try_fwd:
	/* 继续委托 proc PID 子树内的查找。 */
	if (parent->obj->fwd_state == FWD_LIVE)
		return fwd_lookup(dentry, &parent->obj->fwd, parent);
	/*
	 * 仅为视图内已存在的规范节点创建归一化别名。权限检查使用原始名称，
	 * 内容读取、枚举和子节点查找使用规范节点。
	 */
	{
		struct iso_node *canon =
			iso_name_collides(info, parent, dentry->d_name.name);

		if (canon) {
			struct iso_node *n2 =
				iso_node_attach(info, parent,
						dentry->d_name.name);

			if (n2) {
				iso_paint_from_canon(n2, canon);
				/* 尝试绑定底层路径以委托权限检查，未绑定时使用通用权限检查。 */
				fwd_bind_live(info, n2);
				spin_lock(&n2->obj->bind_lock);
				if (n2->obj->fwd_state == FWD_NONE ||
				    n2->obj->fwd_state == FWD_DEAD)
					n2->obj->fwd_state = FWD_ALIAS;
				spin_unlock(&n2->obj->bind_lock);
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

/* 目录写操作 */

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
	if (parent->obj->fwd_state == FWD_LIVE)
		return -EPERM;	/* procfs 语义：目录内禁 create */
	if (!info->delta_abs)
		return -ENODEV;	/* delta 层未配置，非权限问题 */
	node = iso_node_find(parent, dentry->d_name.name);
	if (!node || node->obj->state == NODE_GONE ||
	    node->obj->state == NODE_ABSENT) {
		if (iso_name_collides(info, parent, dentry->d_name.name))
			return -EEXIST;
	}
	if (!node) {
		node = iso_node_attach(info, parent, dentry->d_name.name);
		if (!node)
			return -ENOMEM;
		is_new = true;
	}
	ret = delta_mkdir_p(info, node, false);
	if (ret)
		goto out_drop;
	/* delta_open(O_CREAT) 负责绑定并刷新节点属性。 */
	f = delta_open(info, node, O_CREAT | O_WRONLY |
		       (excl ? O_EXCL : O_TRUNC), mode);
	if (IS_ERR(f)) {
		ret = PTR_ERR(f);
		goto out_drop;
	}
	fput(f);
	if (is_new) {
		spin_lock(&info->tree_lock);
		node->obj->private_leaf = !parent->obj->alias_exposed &&
					  parent->obj->inode_count == 1;
		spin_unlock(&info->tree_lock);
	}
	node_paint_creator(node);
	inode = isolview_iget(dir->i_sb, node);
	if (IS_ERR(inode))
		return PTR_ERR(inode);
	node_paint_label(inode, dir, node, &dentry->d_name);
	/* 负 dentry 已在哈希表中，仅实例化 inode。使用 d_add 会重复插入。 */
	d_instantiate(dentry, inode);
	return 0;
out_drop:
	/* 创建失败时从树中移除未完成的节点。 */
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
	if (parent->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (!info->delta_abs)
		return -ENODEV;	/* delta 层未配置，非权限问题 */
	node = iso_node_find(parent, dentry->d_name.name);
	if (!node || node->obj->state == NODE_GONE ||
	    node->obj->state == NODE_ABSENT) {
		if (iso_name_collides(info, parent, dentry->d_name.name))
			return -EEXIST;
	}
	if (!node) {
		node = iso_node_attach(info, parent, dentry->d_name.name);
		if (!node)
			return -ENOMEM;
		is_new = true;
	}
	ret = delta_mkdir_p(info, node, true);
	if (ret)
		goto out_drop;
	/* 同名目录重建时需重新绑定并恢复 delta 状态，确保其子项可查找。 */
	delta_revive_dir(info, node);
	node_paint_creator(node);
	inode = isolview_iget(dir->i_sb, node);
	if (IS_ERR(inode))
		return PTR_ERR(inode);
	node_paint_label(inode, dir, node, &dentry->d_name);
	/* 负 dentry 已在哈希表中，仅实例化 inode。使用 d_add 会重复插入。 */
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
	if (parent->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (!info->delta_abs)
		return -ENODEV;	/* delta 层未配置，非权限问题 */
	node = iso_node_find(parent, dentry->d_name.name);
	if (!node)
		return -ENOENT;
	/* 委托节点返回 -EPERM，快照原名返回 -EROFS，仅允许删除 delta 项。 */
	if (node->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (t0_name_immutable(node))
		return -EROFS;
	switch (node->obj->state) {
	case NODE_DELTA:
		return delta_unlink(info, node);
	default:
		return -ENOENT;
	}
}

/* 删除目录前检查树中的有效子项，再由底层 vfs_rmdir 检查目录是否为空。 */
int isolview_rmdir(struct inode *dir, struct dentry *dentry)
{
	struct iso_node *parent = iso_inode_node(dir);
	struct isolview_info *info = dir->i_sb->s_fs_info;
	struct iso_node *node;
	struct rb_node *n;

	parent = parent->obj->home;
	if (parent->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (!info->delta_abs)
		return -ENODEV;	/* delta 层未配置，非权限问题 */
	node = iso_node_find(parent, dentry->d_name.name);
	if (!node)
		return -ENOENT;
	/* 委托目录返回 -EPERM，快照原名返回 -EROFS，仅允许删除 delta 目录。 */
	if (node->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (t0_name_immutable(node))
		return -EROFS;
	switch (node->obj->state) {
	case NODE_DELTA:
		break;
	default:
		return -ENOENT;
	}
	for (n = rb_first(&node->obj->children); n; n = rb_next(n)) {
		struct iso_node *s = rb_entry(n, struct iso_node, rb);

		if (node_exists(s))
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
	if (parent->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (!info->delta_abs)
		return -ENODEV;
	node = iso_node_attach(info, parent, ".tmpfile");
	if (!node)
		return -ENOMEM;
	ret = delta_tmpfile(info, node, mode);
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
	d_tmpfile(file, inode);
	return finish_open_simple(file, 0);
}

/*
 * 硬链接共享同一对象和 inode，delta_link 在底层创建新名称。
 * 委托节点和快照原名的限制与 unlink 一致。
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
	if (parent->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (!info->delta_abs)
		return -ENODEV;
	if (!src)
		return -ENOENT;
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
	if (iso_name_collides(info, parent, dentry->d_name.name))
		return -EEXIST;
	alias = iso_node_alias(info, parent, dentry->d_name.name, src);
	if (!alias)
		return -ENOMEM;
	ret = delta_link(info, src, alias);
	if (ret) {
		iso_node_drop(alias);
		return ret;
	}
	inc_nlink(old_dentry->d_inode);
	ihold(old_dentry->d_inode);
	d_instantiate(dentry, old_dentry->d_inode);
	return 0;
}

/* 在 delta 层创建符号链接，并将目标保存到节点。 */
int isolview_symlink(struct user_namespace *mnt_userns, struct inode *dir,
		     struct dentry *dentry, const char *symname)
{
	struct iso_node *parent = iso_inode_node(dir);
	struct isolview_info *info = dir->i_sb->s_fs_info;
	struct iso_node *node;
	struct inode *inode;
	bool is_new = false;
	int ret;

	parent = parent->obj->home;
	if (parent->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (!info->delta_abs)
		return -ENODEV;	/* delta 层未配置，非权限问题 */
	node = iso_node_find(parent, dentry->d_name.name);
	if (!node || node->obj->state == NODE_GONE ||
	    node->obj->state == NODE_ABSENT) {
		if (iso_name_collides(info, parent, dentry->d_name.name))
			return -EEXIST;
	}
	if (!node) {
		node = iso_node_attach(info, parent, dentry->d_name.name);
		if (!node)
			return -ENOMEM;
		is_new = true;
	}
	ret = delta_mkdir_p(info, node, false);
	if (ret)
		goto out_drop;
	ret = delta_symlink(info, node, symname);
	if (ret)
		goto out_drop;
	kfree(node->obj->target);
	node->obj->target = kstrdup(symname, GFP_KERNEL);
	node_paint_creator(node);
	inode = isolview_iget(dir->i_sb, node);
	if (IS_ERR(inode))
		return PTR_ERR(inode);
	node_paint_label(inode, dir, node, &dentry->d_name);
	/* 负 dentry 已在哈希表中，仅实例化 inode。使用 d_add 会重复插入。 */
	d_instantiate(dentry, inode);
	return 0;
out_drop:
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
	char *new_rel, *old_rel;
	const char *tgt_name = new_name;
	char *tgt_alloc = NULL;
	int ret;

	op = op->obj->home;
	np = np->obj->home;
	if (op->obj->fwd_state == FWD_LIVE || np->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (!info->delta_abs)
		return -ENODEV;	/* delta 层未配置，非权限问题 */
	/* 仅接受 RENAME_EXCHANGE 标志，不支持 whiteout。 */
	if (flags & ~RENAME_EXCHANGE)
		return -EINVAL;
	src = iso_node_find(op, old_name);
	if (!src)
		return -ENOENT;
	/*
	 * 委托节点返回 -EPERM，不存在或已删除的节点返回 -ENOENT。
	 * 快照节点能否移动由物化时的 nid 检查决定。
	 */
	if (src->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (src->obj->state == NODE_ABSENT || src->obj->state == NODE_GONE)
		return -ENOENT;
	dst = iso_node_find(np, new_name);
	if (dst == src)
		return 0;
	/*
	 * 归一化名称匹配源节点时返回 -EINVAL。匹配其他有效节点时，
	 * 保留目标原始名称并替换其内容。已删除或尚未创建的节点不参与匹配。
	 */
	if (!dst || dst->obj->state == NODE_GONE ||
	    dst->obj->state == NODE_ABSENT) {
		struct iso_node *hit = iso_name_collides(info, np, new_name);

		if (hit == src)
			return -EINVAL;
		if (hit) {
			if (dst)
				iso_node_drop(dst);	/* 移除无效槽位。 */
			tgt_alloc = kstrdup(hit->name, GFP_KERNEL);
			if (!tgt_alloc)
				return -ENOMEM;
			tgt_name = tgt_alloc;
			dst = hit;
		} else if (dst) {
			iso_node_drop(dst);	/* 清除失效的目标名称。 */
			dst = NULL;
		}
	}

	new_rel = iso_rel_join(np, tgt_name);
	old_rel = iso_node_rel_dup(src);
	if (!new_rel || !old_rel) {
		ret = -ENOMEM;
		goto out_rel;
	}

	/* 先重命名底层文件，失败时节点树保持不变。成功后更新源节点的键，保留 inode 号。 */
	ret = delta_rename(info, src, old_rel, np, new_rel, flags);
	if (ret)
		goto out_rel;

	/*
	 * 底层重命名成功后更新节点树。快照原名的移除仅对本次挂载有效，
	 * 重新挂载后原名可能再次出现。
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
		spin_lock(&info->tree_lock);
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
		spin_unlock(&info->tree_lock);
		goto out_rel;
	}
	if (dst)
		iso_node_drop(dst);
	ret = iso_node_rekey(src, np, tgt_name);
	if (ret) {
		/* 更新树键失败时尝试撤销底层重命名。 */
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

/* 合并目录枚举结果 */

struct isolview_dirent {
	u64		ino;
	unsigned char	type;
	char		name[];
};

struct isolview_dirlist {
	int			n;
	int			cap;
	u64			pino;	/* 保存父目录的 inode 号，用于返回 .. */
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

/* 优先使用 delta 节点，不回退到 base。 */
static struct isolview_dirlist *build_list(struct iso_node *dirn)
{
	struct isolview_dirlist *list;
	struct rb_node *n;
	int ret;

	dirn = dirn->obj->home;
	list = kzalloc(sizeof(*list), GFP_KERNEL);
	if (!list)
		return ERR_PTR(-ENOMEM);
	/* 保存父目录的 inode 号，避免父目录重建后旧描述符的 .. 指向新代。 */
	list->pino = dirn->parent ? dirn->parent->obj->ino : dirn->obj->ino;

	/* 按红黑树的字典序收集有效节点，跳过已删除的 delta 项。 */
	for (n = rb_first(&dirn->obj->children); n; n = rb_next(n)) {
		struct iso_node *s = rb_entry(n, struct iso_node, rb);

		if (!node_exists(s))
			continue;
		ret = list_add_ent(list, s->name, s->obj->ino,
				   fs_umode_to_dtype(s->obj->mode));
		if (ret) {
			list_free(list);
			return ERR_PTR(ret);
		}
	}
	return list;
}

static int isolview_iterate(struct file *file, struct dir_context *ctx)
{
	struct iso_node *dirn = iso_inode_node(file_inode(file));
	struct isolview_dirlist *list = file->private_data;
	loff_t i;

	if (fwd_content_live(dirn->obj)) {
		struct file *real = file->private_data;

		if (!real) {
			/* dentry_open 获取自己的引用后即可释放 fwd_get 返回的引用。 */
			struct path fp;

			if (!fwd_get(dirn->obj, &fp))
				return -ENOENT;
			real = dentry_open(&fp,
					   O_RDONLY | O_DIRECTORY | O_NOATIME,
					   current_cred());
			path_put(&fp);
			if (IS_ERR(real))
				return PTR_ERR(real);
			file->private_data = real;
		}
		return iterate_dir(real, ctx);
	}
	if (!list) {
		struct iso_node *list_dir = dirn;

		/* 别名目录只枚举视图内规范节点的子项。 */
		if (dirn->obj->fwd_state == FWD_ALIAS) {
			list_dir = iso_alias_canon(dirn->obj->info, dirn);
			if (!list_dir)
				return -ENOENT;
		}
		list = build_list(list_dir);
		if (IS_ERR(list))
			return PTR_ERR(list);
		file->private_data = list;
	}

	if (ctx->pos == 0) {
		/* 使用打开目录时的 inode 号，避免同名重建后旧描述符的 . 随之变化。 */
		if (!dir_emit(ctx, ".", 1, file_inode(file)->i_ino, DT_DIR))
			return 0;
		ctx->pos = 1;
	}
	if (ctx->pos == 1) {
		/* 同样使用保存的父目录 inode 号返回 .. */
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
	struct iso_node *dirn = iso_inode_node(inode);

	if (dirn && fwd_content_live(dirn->obj)) {
		if (file->private_data) {
			fput(file->private_data);
			file->private_data = NULL;
		}
		return 0;
	}
	if (file->private_data) {
		list_free(file->private_data);
		file->private_data = NULL;
	}
	return 0;
}

/*
 * 目录 fsync 委托给底层目录。冻结目录没有待写回的目录项，可直接成功。
 * 目录 private_data 指向 dirlist，不能复用以 file 为参数的文件同步路径。
 */
static int isolview_dir_fsync(struct file *file, loff_t start, loff_t end,
			      int datasync)
{
	struct inode *inode = file_inode(file);
	struct iso_node *node = iso_inode_node(inode);
	struct isolview_info *info = inode->i_sb->s_fs_info;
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
		bd = delta_dget(node->obj);
		if (!bd)
			return 0;	/* 冻结目录：无脏 dirent */
		fp.mnt = info->delta_root.mnt;
		fp.dentry = bd;
		real = dentry_open(&fp, O_RDONLY | O_DIRECTORY | O_NOATIME,
				   current_cred());
		dput(bd);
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
 * 通用 page_mkwrite 只标记脏页，不能为稀疏文件分配数据块。
 * 在 folio 加锁前通过底层文件预分配块，保持 i_size 不变。
 * vma->vm_file 指向视图 inode，不能直接调用依赖 F2FS inode 的回调。
 */
static vm_fault_t isolview_page_mkwrite(struct vm_fault *vmf)
{
	struct file *real = vmf->vma->vm_file->private_data;
	loff_t start = (loff_t)vmf->pgoff << PAGE_SHIFT;
	int err;

	err = vfs_fallocate(real, FALLOC_FL_KEEP_SIZE,
			    start, page_size(vmf->page));
	if (err)
		return vmf_error(err);
	return filemap_page_mkwrite(vmf);
}

static const struct vm_operations_struct isolview_vm_ops = {
	.fault		= filemap_fault,
	.map_pages	= filemap_map_pages,
	.page_mkwrite	= isolview_page_mkwrite,
};

/* base 快照没有写入路径，禁止共享写映射。委托映射由底层文件处理写入。 */
static int isolview_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct inode *inode = file_inode(file);
	struct iso_node *node = iso_inode_node(inode);
	bool delegated;
	int ret;

	/*
	 * 根据当前绑定选择映射来源。delta_dget 和 fwd_get 在锁内获取引用，
	 * 确保选取映射时底层 dentry 有效。
	 */
	{
		struct dentry *bd = delta_dget(node->obj);
		struct path fp;

		if (bd) {
			inode->i_mapping = bd->d_inode->i_mapping;
			dput(bd);
			delegated = true;
		} else if (fwd_get(node->obj, &fp)) {
			inode->i_mapping = fp.dentry->d_inode->i_mapping;
			path_put(&fp);
			delegated = true;
		} else if (!node->obj->nid &&
			   !fwd_get_hole(inode->i_sb->s_fs_info, node, &fp)) {
			/* 缺少采集内容时使用与 open 相同的底层映射。 */
			inode->i_mapping = fp.dentry->d_inode->i_mapping;
			path_put(&fp);
			delegated = true;
		} else {
			delegated = false;
		}
		if (delegated)
			file->f_mapping = inode->i_mapping;
	}

	if ((vma->vm_flags & VM_WRITE) && (vma->vm_flags & VM_SHARED) &&
	    !delta_backed(node) && node->obj->fwd_state != FWD_LIVE)
		return -EACCES;
	ret = generic_file_mmap(file, vma);
	if (ret)
		return ret;
	/* 委托映射在首次写入前分配数据块，快照只读映射使用通用操作。 */
	if (delegated)
		vma->vm_ops = &isolview_vm_ops;
	return 0;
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
/* 相对于 live_root 延迟解析并保存底层路径。绑定本身不改变采集属性。 */
int fwd_bind_live(struct isolview_info *info, struct iso_node *node)
{
	struct path p;
	char *buf;
	int ret = 0;

	if (node->obj->fwd.dentry)
		return 0;
	/* 已确定不存在的路径返回 -ENOENT，调用方仅在成功时访问绑定。 */
	if (node->obj->fwd_state == FWD_DEAD)
		return -ENOENT;
	if (!info->live_root.dentry)
		return -ENOENT;
	buf = iso_node_rel_dup(node);
	if (!buf)
		return -ENOMEM;
	if (!buf[0]) {
		/* 视图根直接引用 live_root。 */
		kfree(buf);
		p.mnt = info->live_root.mnt;
		p.dentry = info->live_root.dentry;
		mntget(p.mnt);
		dget(p.dentry);
		goto publish;
	}
	/*
	 * 视图可能已挂载在 live_root 上。省略 LOOKUP_DOWN，从原挂载根
	 * 解析子路径，避免递归委托给视图自身。
	 */
	ret = vfs_path_lookup(info->live_root.dentry, info->live_root.mnt,
			      buf, 0, &p);
	kfree(buf);
	if (ret) {
		/* 仅缓存路径不存在的结果，允许重试 ENOMEM 和 EACCES 等错误。 */
		if (ret == -ENOENT) {
			spin_lock(&node->obj->bind_lock);
			if (node->obj->fwd_state == FWD_NONE)
				node->obj->fwd_state = FWD_DEAD;
			spin_unlock(&node->obj->bind_lock);
		}
		return ret;
	}
	if (d_is_negative(p.dentry)) {
		/* 名称已失效，不能绑定没有 inode 的负 dentry。 */
		path_put(&p);
		spin_lock(&node->obj->bind_lock);
		if (node->obj->fwd_state == FWD_NONE)
			node->obj->fwd_state = FWD_DEAD;
		spin_unlock(&node->obj->bind_lock);
		return -ENOENT;
	}
publish:
	/* 锁内发布绑定。若另一线程已完成绑定，保留原绑定并释放本次路径引用。 */
	spin_lock(&node->obj->bind_lock);
	if (node->obj->fwd.dentry) {
		spin_unlock(&node->obj->bind_lock);
		path_put(&p);
		return 0;
	}
	node->obj->fwd = p;
	spin_unlock(&node->obj->bind_lock);
	return 0;
}
