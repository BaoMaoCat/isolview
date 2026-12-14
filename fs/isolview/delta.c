// SPDX-License-Identifier: GPL-2.0
/*
 * IsolView: Android kernel-level filesystem view isolation
 * Copyright (C) 2026 BaoMaoCat
 *
 * 每个容器使用独立目录作为可写增量层。
 * 通过 O_TMPFILE 创建匿名文件，再由 vfs_link 将其链接到目标名称。
 * 路径缓冲区在堆上分配，避免占用内核栈。
 */
#include <linux/fs.h>
#include <linux/namei.h>
#include <linux/cred.h>
#include <linux/file.h>
#include <linux/slab.h>
#include <linux/uio.h>
#include <linux/xattr.h>
#include <linux/pagemap.h>
#include <linux/highmem.h>
#include <linux/mm.h>

#include "isolview.h"

/*
 * 解析结果必须位于指定根目录下，否则返回 -EACCES。
 * 初始化时使用 delta_abs，运行时使用 info->delta_root.dentry。
 * 绑定挂载和移动挂载可为同一 dentry 树引入不同的 vfsmount，
 * 因此以 is_subdir 检查目录关系，不能仅比较挂载对象。
 */
static bool delta_contained(struct dentry *anchor, struct dentry *d)
{
	return is_subdir(d, anchor);
}

/*
 * 以路径分量为边界截取相对路径。后续查找从保存的挂载根开始，
 * 避免调用者的挂载命名空间改变解析结果。
 */
static int delta_rel_root(const char *root_abs, const char *path,
			  const char **rel_out)
{
	size_t rootlen = strlen(root_abs);
	const char *rel;

	if (strncmp(path, root_abs, rootlen) ||
	    (path[rootlen] && path[rootlen] != '/'))
		return -EACCES;
	rel = path + rootlen;
	while (*rel == '/')
		rel++;
	*rel_out = rel;
	return 0;
}

static int delta_kern_path(struct path *root, const char *root_abs,
			   const char *path, struct path *out)
{
	const char *rel;
	int ret;

	ret = delta_rel_root(root_abs, path, &rel);
	if (ret)
		return ret;
	if (!rel[0]) {
		*out = *root;
		path_get(out);
	} else {
		ret = vfs_path_lookup(root->dentry, root->mnt, rel, 0, out);
		if (ret)
			return ret;
	}
	if (!delta_contained(root->dentry, out->dentry)) {
		pr_warn("isolview: delta path escaped: %s\n", path);
		path_put(out);
		return -EACCES;
	}
	return 0;
}

#define DELTA_PATH_MAX 2048

static struct file *delta_filp_open(struct path *root, const char *root_abs,
				    const char *rel, int flags, umode_t mode)
{
	struct file *f;

	if (!*rel)
		return ERR_PTR(-ENOENT);
	if (strlen(root_abs) + 1 + strlen(rel) >= DELTA_PATH_MAX)
		return ERR_PTR(-ENAMETOOLONG);
	while (*rel == '/')
		rel++;
	if (!*rel)
		return ERR_PTR(-EISDIR);
	/* file_open_root 在指定根下执行 O_CREAT/O_TRUNC，创建时使用当前凭证。 */
	f = file_open_root(root, rel, flags, mode);

	if (!IS_ERR(f) && !delta_contained(root->dentry, f->f_path.dentry)) {
		pr_warn("isolview: delta open escaped: %s/%s\n", root_abs, rel);
		fput(f);
		return ERR_PTR(-EACCES);
	}
	return f;
}

/*
 * 父路径必须解析为目录。delta_kern_path 检查路径范围，
 * 此处另行排除末段符号链接等不支持子项查找的对象。
 */
static int delta_kern_path_dir(struct path *root, const char *root_abs,
			       const char *path, struct path *out)
{
	int ret = delta_kern_path(root, root_abs, path, out);

	if (ret)
		return ret;
	if (!d_can_lookup(out->dentry)) {
		pr_warn("isolview: delta parent not dir: %s\n", path);
		path_put(out);
		return -ENOTDIR;
	}
	return 0;
}

static void __delta_bind(struct isolview_info *info, struct iso_node *node,
			 struct dentry *d, bool revive);
static void delta_bind(struct isolview_info *info, struct iso_node *node,
		       struct dentry *d);
static void delta_bind_revive(struct isolview_info *info, struct iso_node *node,
			      struct dentry *d);
void node_kill(struct iso_node *node);

char *delta_path_dup(struct isolview_info *info, struct iso_node *node)
{
	char *buf, *rel;
	int n;

	if (!info->delta_abs)
		return ERR_PTR(-ENODEV);
	buf = kmalloc(DELTA_PATH_MAX, GFP_KERNEL);
	if (!buf)
		return ERR_PTR(-ENOMEM);
	rel = iso_node_rel_dup(node);
	if (!rel) {
		kfree(buf);
		return ERR_PTR(-ENOMEM);
	}
	if (!rel[0]) {
		/* 未挂接到树上的节点可能没有相对路径，不能将其当作增量层根目录打开。 */
		kfree(buf);
		kfree(rel);
		return ERR_PTR(-ENOENT);
	}
	n = snprintf(buf, DELTA_PATH_MAX, "%s/%s", info->delta_root_str, rel);
	kfree(rel);
	if (n < 0 || n >= DELTA_PATH_MAX) {
		kfree(buf);
		return ERR_PTR(-ENAMETOOLONG);
	}
	return buf;
}

static struct file *delta_open_impl(struct isolview_info *info,
				    struct iso_node *node,
				    int flags, umode_t mode)
{
	char *path;
	struct file *f;

	/* 优先复用已绑定的 dentry。dentry_open 取得引用后释放临时引用。 */
	if (delta_backed(node)) {
		struct dentry *bd = delta_dget(node->obj);

		if (bd) {
			struct path p = {
				.mnt = info->delta_root.mnt,
				.dentry = bd,
			};
			struct file *f = dentry_open(&p, flags | O_NOATIME,
						    current_cred());

			dput(bd);
			return f;
		}
	}
	path = iso_node_rel_dup(node);
	if (!path)
		return ERR_PTR(-ENOMEM);
	f = delta_filp_open(&info->delta_root, info->delta_root_str,
			    path, flags, mode);
	kfree(path);
	if (!IS_ERR(f)) {
		f->f_flags |= O_NOATIME;	/* 打开时已检查权限，读取时不更新 atime。 */
		if (!delta_backed(node)) {
			delta_bind_revive(info, node, f->f_path.dentry);
			delta_refresh(info, node);
		}
	}
	return f;
}

/* 在父目录锁保护下查找子项。 */
static int delta_child(struct isolview_info *info, const char *rel,
		       struct path *ppath, struct dentry **child)
{
	char *path;
	struct path pp;
	struct dentry *d;
	char *slash;
	int n, ret;

	path = kmalloc(DELTA_PATH_MAX, GFP_KERNEL);
	if (!path)
		return -ENOMEM;
	n = snprintf(path, DELTA_PATH_MAX, "%s/%s", info->delta_root_str, rel);
	if (n < 0 || n >= DELTA_PATH_MAX) {
		kfree(path);
		return -ENAMETOOLONG;
	}
	slash = strrchr(path, '/');
	*slash = '\0';
	ret = delta_kern_path_dir(&info->delta_root, info->delta_root_str,
			       path, &pp);
	*slash = '/';
	if (ret) {
		kfree(path);
		return ret;
	}
	/* 调用 lookup_one_len 时必须持有父 inode 锁。 */
	inode_lock(pp.dentry->d_inode);
	d = lookup_one_len(slash + 1, pp.dentry, strlen(slash + 1));
	inode_unlock(pp.dentry->d_inode);
	kfree(path);	/* name 指向 path 内部，查找结束后才能释放。 */
	if (IS_ERR(d)) {
		path_put(&pp);
		return PTR_ERR(d);
	}
	*ppath = pp;
	*child = d;
	return 0;
}

static int delta_mkdir_at(struct path *root, const char *root_abs,
			  const char *abspath, bool plumbing,
			  const struct cred *mounter_cred)
{
	const struct cred *old = NULL;
	char *parent;
	struct path pp;
	struct dentry *nd;
	char *slash;
	int ret;

	parent = kstrdup(abspath, GFP_KERNEL);
	if (!parent)
		return -ENOMEM;
	slash = strrchr(parent, '/');
	if (!slash) {
		kfree(parent);
		return -EINVAL;
	}
	/* 单分量绝对路径的父目录是根目录，不能传入空字符串。 */
	if (slash == parent)
		*(slash + 1) = '\0';
	else
		*slash = '\0';
	ret = delta_kern_path_dir(root, root_abs, parent, &pp);
	if (ret) {
		kfree(parent);
		return ret;
	}
	inode_lock(pp.dentry->d_inode);
	/*
	 * 共享祖先目录使用挂载者凭证创建，保留挂载时的 SELinux 上下文。
	 * 以 root 为属主并设置 01777，限制成员修改权限或删除其他成员的文件。
	 * 创建后恢复被 umask 屏蔽的权限位。已存在的目录不修改，
	 * 显式创建的末级目录仍使用创建者凭证和默认模式 0755。
	 */
	if (plumbing && mounter_cred)
		old = override_creds(mounter_cred);
	nd = lookup_one_len(slash + 1, pp.dentry, strlen(slash + 1));
	kfree(parent);	/* lookup 完成后 d_alloc 已复制名称。 */
	if (IS_ERR(nd)) {
		ret = PTR_ERR(nd);
	} else {
		ret = vfs_mkdir(&init_user_ns, pp.dentry->d_inode, nd,
				plumbing ? 01777 : 0755);
		if (ret == -EEXIST) {
			ret = 0;
		} else if (!ret && plumbing) {
			struct iattr attr = {
				.ia_valid = ATTR_UID | ATTR_GID | ATTR_MODE,
				.ia_uid = GLOBAL_ROOT_UID,
				.ia_gid = GLOBAL_ROOT_GID,
				.ia_mode = S_IFDIR | 01777,
			};

			inode_lock(nd->d_inode);
			if (notify_change(&init_user_ns, nd, &attr, NULL))
				pr_warn("isolview: delta plumbing attr force fail\n");
			inode_unlock(nd->d_inode);
		}
		dput(nd);
	}
	if (old)
		revert_creds(old);
	inode_unlock(pp.dentry->d_inode);
	path_put(&pp);
	return ret;
}

/* 从根目录一次检查已有祖先。遇到符号链接或跨挂载点时回退到逐段解析。 */
static bool delta_existing_dir(struct isolview_info *info, const char *rel,
			       struct path *dir)
{
	struct path *root = &info->delta_root;

	if (!*rel || strlen(info->delta_root_str) + 1 + strlen(rel) >= DELTA_PATH_MAX)
		return false;
	if (vfs_path_lookup(root->dentry, root->mnt, rel,
			    LOOKUP_DIRECTORY | LOOKUP_NO_SYMLINKS | LOOKUP_NO_XDEV, dir))
		return false;
	if (d_can_lookup(dir->dentry) && delta_contained(root->dentry, dir->dentry))
		return true;
	path_put(dir);
	return false;
}

/* @self 为 false 时只补齐祖先目录，为 true 时也创建节点自身。 */
static int delta_mkdir_p_impl(struct isolview_info *info, struct iso_node *node, bool self)
{
	char local[128];
	char *acc, *work, *rel, *heap = NULL;
	int n, ret = 0;

	if (!info->delta_abs)
		return -ENODEV;
	work = iso_rel_into(node, NULL, local, sizeof(local));
	if (!work) {
		heap = iso_node_rel_dup(node);
		if (!heap)
			return -ENOMEM;
		work = heap;
	}

	rel = work;
	if (*work) {
		struct path parent;
		char *cut = strrchr(work, '/');

		if (!cut && !self)
			goto done;
		if (cut) {
			*cut = '\0';
			if (delta_existing_dir(info, work, &parent)) {
				path_put(&parent);
				if (!self)
					goto done;
				/* 祖先目录已检查，只需处理末级目录。 */
				rel = cut + 1;
			}
			if (self)
				*cut = '/';
		}
	}
	acc = kmalloc(DELTA_PATH_MAX, GFP_KERNEL);
	if (!acc) {
		ret = -ENOMEM;
		goto done;
	}
	if (rel == work)
		n = snprintf(acc, DELTA_PATH_MAX, "%s", info->delta_root_str);
	else
		n = snprintf(acc, DELTA_PATH_MAX, "%s/%.*s", info->delta_root_str,
			     (int)(rel - work - 1), work);
	if (n < 0 || n >= DELTA_PATH_MAX) {
		ret = -ENAMETOOLONG;
		goto out;
	}
	while (rel && *rel) {
		char *cut = strchr(rel, '/');
		size_t seglen = cut ? (size_t)(cut - rel) : strlen(rel);
		struct path pp;

		if (n + 1 + (int)seglen >= DELTA_PATH_MAX) {
			ret = -ENAMETOOLONG;
			break;
		}
		acc[n] = '/';
		memcpy(acc + n + 1, rel, seglen);
		n += 1 + seglen;
		acc[n] = '\0';

		ret = delta_kern_path_dir(&info->delta_root, info->delta_root_str,
			       acc, &pp);
		if (!ret) {
			path_put(&pp);
		} else if (ret == -ENOENT) {
			ret = delta_mkdir_at(&info->delta_root,
				     info->delta_root_str, acc,
					     !self || cut, info->cred);
			if (ret)
				break;
		} else {
			break;
		}
		rel = cut ? cut + 1 : NULL;
	}
out:
	kfree(acc);
done:
	kfree(heap);
	return ret;
}

/* 按需构造节点相对路径，交给 delta_child 解析。 */
static int delta_child_node(struct isolview_info *info, struct iso_node *node,
			    struct path *pp, struct dentry **d)
{
	char local[128], *heap = NULL, *rel, *cut;
	int ret;

	rel = iso_rel_into(node, NULL, local, sizeof(local));
	if (!rel) {
		heap = iso_node_rel_dup(node);
		if (!heap)
			return -ENOMEM;
		rel = heap;
	}
	cut = strrchr(rel, '/');
	if (cut && strlen(info->delta_root_str) + 1 + strlen(rel) < DELTA_PATH_MAX) {
		*cut = '\0';
		if (delta_existing_dir(info, rel, pp)) {
			inode_lock(d_inode(pp->dentry));
			*d = lookup_one_len(cut + 1, pp->dentry, strlen(cut + 1));
			inode_unlock(d_inode(pp->dentry));
			kfree(heap);
			if (!IS_ERR(*d))
				return 0;
			path_put(pp);
			return PTR_ERR(*d);
		}
		*cut = '/';
	}
	ret = delta_child(info, rel, pp, d);
	kfree(heap);
	return ret;
}

static int delta_unlink_impl(struct isolview_info *info, struct iso_node *node)
{
	/* 删除成功后在此更新节点状态。 */
	struct path pp;
	struct dentry *d;
	int ret;

	if (!info->delta_abs)
		return -ENODEV;
	ret = delta_child_node(info, node, &pp, &d);
	if (ret)
		return ret;
	inode_lock(pp.dentry->d_inode);
	ret = vfs_unlink(&init_user_ns, pp.dentry->d_inode, d, NULL);
	inode_unlock(pp.dentry->d_inode);
	dput(d);
	path_put(&pp);
	if (!ret)
		iso_name_dead(node, true);	/* 最后一个名称保留节点供重建，其他情况只移除该名称。 */
	return ret;
}

/* 由 vfs_rmdir 检查目录是否为空并返回相应错误。 */
static int delta_rmdir_impl(struct isolview_info *info, struct iso_node *node)
{
	struct path pp;
	struct dentry *d;
	int ret;

	if (!info->delta_abs)
		return -ENODEV;
	ret = delta_child_node(info, node, &pp, &d);
	if (ret)
		return ret;
	inode_lock(pp.dentry->d_inode);
	ret = vfs_rmdir(&init_user_ns, pp.dentry->d_inode, d);
	inode_unlock(pp.dentry->d_inode);
	dput(d);
	path_put(&pp);
	if (!ret)
		iso_name_dead(node, true);
	return ret;
}

/* 创建并绑定增量层符号链接，刷新节点类型。调用者负责记录链接目标。 */
static int delta_symlink_impl(struct isolview_info *info, struct iso_node *node,
			      const char *symname)
{
	struct path pp;
	struct dentry *d;
	int ret;

	if (!info->delta_abs)
		return -ENODEV;
	ret = delta_child_node(info, node, &pp, &d);
	if (ret)
		return ret;
	inode_lock(pp.dentry->d_inode);
	if (d_is_negative(d))
		ret = vfs_symlink(&init_user_ns, pp.dentry->d_inode, d, symname);
	else
		ret = -EEXIST;
	inode_unlock(pp.dentry->d_inode);
	if (!ret) {
		delta_bind_revive(info, node, d); /* delta_bind_revive 在 dput 前取得自己的引用。 */
		delta_refresh(info, node);
	}
	dput(d);
	path_put(&pp);
	return ret;
}

/* 使用 O_TMPFILE 创建稀疏文件，再通过 vfs_link 发布最终名称。 */
static int delta_materialize_impl(struct isolview_info *info, struct iso_node *node)
{
	char *ppath;
	struct file *out;
	struct path ppp;
	struct dentry *nd;
	const char *base;
	char *rel;
	int n, ret;

	if (!info->delta_abs)
		return -ENODEV;

	/* 已捕获内容的基础层文件只读，不允许复制到增量层。 */
	if (t0_content_ro(node)) {
		return -EROFS;
	}

	/*
	 * 未捕获内容的节点按采集大小创建稀疏文件，未写入区域读取为零。
	 * 这样可保留原始大小和部分写入、追加写入的语义。
	 */
	ret = delta_mkdir_p(info, node, false);
	if (ret)
		return ret;

	rel = iso_node_rel_dup(node);
	if (!rel)
		return -ENOMEM;
	base = strrchr(rel, '/');
	base = base ? base + 1 : rel;
	ppath = kmalloc(DELTA_PATH_MAX, GFP_KERNEL);
	if (!ppath) {
		kfree(rel);
		return -ENOMEM;
	}
	/* O_TMPFILE 需要父目录的绝对路径。 */
	if (base == rel)
		n = snprintf(ppath, DELTA_PATH_MAX, "%s",
			     info->delta_root_str);
	else
		n = snprintf(ppath, DELTA_PATH_MAX, "%s/%.*s",
			     info->delta_root_str, (int)(base - rel - 1),
			     rel);
	kfree(rel);
	if (n < 0 || n >= DELTA_PATH_MAX) {
		kfree(ppath);
		return -ENAMETOOLONG;
	}

	ret = delta_kern_path_dir(&info->delta_root, info->delta_root_str,
			       ppath, &ppp);
	kfree(ppath);
	if (ret)
		return ret;
	ret = mnt_want_write(ppp.mnt);
	if (ret) {
		path_put(&ppp);
		return ret;
	}

	/* 模式必须包含 S_IFREG，shmem 依此为普通文件设置 f_op。 */
	out = vfs_tmpfile_open(&init_user_ns, &ppp,
			       S_IFREG | (node->obj->mode & 0777),
			       O_WRONLY, current_cred());
	if (IS_ERR(out)) {
		ret = PTR_ERR(out);
		goto out_mnt;
	}

	/* 将匿名文件链接到最终名称。 */
	inode_lock(ppp.dentry->d_inode);
	nd = lookup_one_len(node->name, ppp.dentry, strlen(node->name));
	if (IS_ERR(nd)) {
		ret = PTR_ERR(nd);
		inode_unlock(ppp.dentry->d_inode);
		goto out_file;
	}
	ret = vfs_link(out->f_path.dentry, &init_user_ns,
		       ppp.dentry->d_inode, nd, NULL);
	inode_unlock(ppp.dentry->d_inode);
	if (!ret) {
		/*
		 * 使用 ATTR_*_SET 恢复采集的 atime 和 mtime，ctime 由 VFS 更新。
		 * 底层文件保留写入者的属主信息，视图中的 uid 由 getattr 提供。
		 */
		struct iattr attr = {
			.ia_valid = ATTR_ATIME | ATTR_MTIME |
				    ATTR_ATIME_SET | ATTR_MTIME_SET |
				    ATTR_CTIME | ATTR_MODE | ATTR_SIZE,
			.ia_atime = node->obj->atime,
			.ia_mtime = node->obj->mtime,
			.ia_mode = node->obj->mode,
			.ia_size = node->obj->size,
		};

		inode_lock(file_inode(out));
		ret = notify_change(&init_user_ns, out->f_path.dentry,
				    &attr, NULL);
		inode_unlock(file_inode(out));
		if (!ret) {
			delta_bind(info, node, nd);
			delta_refresh(info, node);
		} else {
			/* 恢复属性失败时移除已创建的文件，避免重试时返回 -EEXIST。 */
			inode_lock(ppp.dentry->d_inode);
			vfs_unlink(&init_user_ns, ppp.dentry->d_inode, nd,
				   NULL);
			inode_unlock(ppp.dentry->d_inode);
		}
	}
	dput(nd);
out_file:
	fput(out);
out_mnt:
	mnt_drop_write(ppp.mnt);
	path_put(&ppp);
	return ret;
}

/*
 * src_rel 是独立的可写快照。仅当两个路径的父目录前缀完全一致时
 * 才复用父目录，回滚时同样适用。
 */
static bool delta_rename_parent(struct isolview_info *info, char *src_rel,
				const char *dst_rel, struct path *parent)
{
	char *slash = strrchr(src_rel, '/');
	const char *dst = strrchr(dst_rel, '/');
	size_t limit = DELTA_PATH_MAX - 1;
	bool found;

	if (!slash || !dst || slash - src_rel != dst - dst_rel ||
	    memcmp(src_rel, dst_rel, slash - src_rel))
		return false;
	if (strlen(info->delta_root_str) + max(strlen(src_rel), strlen(dst_rel)) >= limit)
		return false;
	*slash = '\0';
	found = delta_existing_dir(info, src_rel, parent);
	*slash = '/';
	return found;
}

/*
 * 在增量层中重命名，保留节点和 inode 号，由调用者更新索引键。
 * src_rel 指明当前源路径，回滚时指向正向操作的目标路径。
 */
static int delta_rename_impl(struct isolview_info *info, struct iso_node *bind,
			     char *src_rel, struct iso_node *dst_parent,
			     const char *dst_rel, unsigned int flags)
{
	struct path op, np;
	struct dentry *od, *nd;
	struct renamedata rd = {};
	int ret;

	if (!info->delta_abs)
		return -ENODEV;

	/*
	 * 基础快照中的名称不可移动。必须在物化和绑定之前判断，
	 * 因为绑定会把 NODE_BASE 转为 NODE_BASE_DELTA。
	 */
	if (t0_name_immutable(bind))
		return -EROFS;
	if (!delta_backed(bind)) {
		ret = delta_materialize(info, bind);
		if (ret)
			return ret;
	}
	if (!flags && delta_rename_parent(info, src_rel, dst_rel, &op)) {
		const char *from = strrchr(src_rel, '/') + 1;
		const char *to = strrchr(dst_rel, '/') + 1;

		lock_rename(op.dentry, op.dentry);
		od = lookup_one_len(from, op.dentry, strlen(from));
		if (IS_ERR(od)) {
			ret = PTR_ERR(od);
			od = NULL;
			goto unlock_parent;
		}
		if (d_is_negative(od)) {
			ret = -ENOENT;
			goto unlock_parent;
		}
		nd = lookup_one_len(to, op.dentry, strlen(to));
		if (IS_ERR(nd)) {
			ret = PTR_ERR(nd);
			goto unlock_parent;
		}
		np = op;
		path_get(&np);
		goto rename_locked;
	}

	ret = delta_mkdir_p(info, dst_parent, true);
	if (ret)
		return ret;

	ret = delta_child(info, src_rel, &op, &od);
	if (ret)
		return ret;
	/*
	 * 源名称必须存在。lookup_one_len 可返回负 dentry，
	 * 两个负 dentry 的 inode 均为 NULL，不能据此判断重命名成功。
	 */
	if (d_is_negative(od)) {
		dput(od);
		path_put(&op);
		return -ENOENT;
	}
	ret = delta_child(info, dst_rel, &np, &nd);
	if (ret) {
		dput(od);
		path_put(&op);
		return ret;
	}

	lock_rename(np.dentry, op.dentry);
rename_locked:
	rd.old_mnt_userns = &init_user_ns;
	rd.old_dir = op.dentry->d_inode;
	rd.old_dentry = od;
	rd.new_mnt_userns = &init_user_ns;
	rd.new_dir = np.dentry->d_inode;
	rd.new_dentry = nd;
	rd.delegated_inode = NULL;
	rd.flags = flags;
	ret = vfs_rename(&rd);
	unlock_rename(np.dentry, op.dentry);

	if (!ret) {
		delta_bind(info, bind, od);	/* d_move 后 od 对应目标名称，由 delta_bind 替换旧绑定。 */
		delta_refresh(info, bind);
	}
	dput(nd);
	dput(od);
	path_put(&np);
	path_put(&op);
	return ret;

unlock_parent:
	unlock_rename(op.dentry, op.dentry);
	dput(od);
	path_put(&op);
	return ret;
}

/*
 * 增量层绑定与生命周期由对象的 delta_d 和 state 记录。
 * 修改路径负责更新绑定并同步属性，读取路径通过 delta_dget 获取引用。
 */

/*
 * delta_bind 拒绝绑定已删除的节点。只有创建名称时才能通过
 * delta_bind_revive 将 NODE_GONE 转为 NODE_DELTA。
 */
static void delta_bind(struct isolview_info *info, struct iso_node *node,
		       struct dentry *d)
{
	__delta_bind(info, node, d, false);
}

static void delta_bind_revive(struct isolview_info *info, struct iso_node *node,
			      struct dentry *d)
{
	__delta_bind(info, node, d, true);
}

/* 打开时为视图 dentry 保存当前绑定。同名重建后旧文件描述符仍指向原对象。 */
void delta_face_stamp(struct dentry *view_dentry, struct dentry *real)
{
	struct iso_node *node = iso_inode_node(view_dentry->d_inode);

	if (!node)
		return;
	spin_lock(&node->obj->bind_lock);
	if (!view_dentry->d_fsdata && real) {
		dget(real);
		view_dentry->d_fsdata = real;
	}
	spin_unlock(&node->obj->bind_lock);
}

/* 优先返回打开时保存的绑定，否则使用当前绑定。调用者负责 dput。 */
struct dentry *delta_dget_face(struct iso_node *node,
			       struct dentry *view_dentry)
{
	struct dentry *face;

	if (!node)
		return NULL;
	if (view_dentry && view_dentry->d_inode) {
		spin_lock(&node->obj->bind_lock);
		face = view_dentry->d_fsdata;
		if (face)
			dget(face);
		spin_unlock(&node->obj->bind_lock);
		if (face)
			return face;
	}
	return delta_dget(node->obj);
}

/* 在锁内取得 dentry 引用，确保换绑后仍可访问。调用者负责 dput。 */
struct dentry *delta_dget(struct iso_object *obj)
{
	struct dentry *d;

	spin_lock(&obj->bind_lock);
	d = obj->delta_d;
	if (d)
		dget(d);
	spin_unlock(&obj->bind_lock);
	return d;
}

static void __delta_bind(struct isolview_info *info, struct iso_node *node,
			 struct dentry *d, bool revive)
{
	struct iso_object *obj = node->obj;
	struct inode *inode;
	struct dentry *old;

	/* 只允许绑定增量层根目录内的正 dentry，后续访问可以直接复用该绑定。 */
	if (WARN_ON_ONCE(d_is_negative(d)))
		return;
	if (WARN_ON_ONCE(!delta_contained(info->delta_root.dentry, d)))
		return;
	spin_lock(&obj->bind_lock);
	/* 只有创建名称时可以重新启用已删除的节点。 */
	if (!revive && obj->state == NODE_GONE) {
		spin_unlock(&obj->bind_lock);
		return;
	}
	/* 在锁内替换绑定，解锁后释放旧引用。并发读取者持有各自的引用。 */
	old = obj->delta_d;
	dget(d);
	obj->delta_d = d;
	/*
	 * 同名重建时分配新的合成 inode 号，避免 iget5 复用旧 inode。
	 * 已打开的文件描述符仍持有原 inode 及其映射。
	 */
	if (revive && obj->state == NODE_GONE) {
		obj->ino = ISO_INO_SYNTH_BASE +
			   atomic64_inc_return(&info->new_ino);
		obj->inode = NULL;
	}
	/* 先发布 delta_d，再更新状态，使按相反顺序读取的调用者可获取绑定。 */
	if (obj->state == NODE_BASE)
		obj->state = NODE_BASE_DELTA;
	else if (obj->state != NODE_BASE_DELTA)
		obj->state = NODE_DELTA;
	inode = obj->inode ? igrab(obj->inode) : NULL;
	spin_unlock(&obj->bind_lock);
	if (old)
		dput(old);
	/*
	 * 切换映射前使旧缓存页失效。filemap_invalidate_lock 可能睡眠，
	 * 必须先释放 bind_lock。
	 */
	if (inode) {
		struct address_space *mapping = inode->i_mapping;

		if (mapping != d->d_inode->i_mapping) {
			filemap_invalidate_lock(mapping);
			invalidate_inode_pages2(mapping);
			inode->i_mapping = d->d_inode->i_mapping;
			filemap_invalidate_unlock(mapping);
		}
		iput(inode);
	}
}

void node_kill(struct iso_node *node)
{
	/* 最后一个名称删除后保留绑定，供已打开的文件描述符使用。 */
	struct iso_object *obj = node->obj;
	struct inode *inode = NULL;

	spin_lock(&obj->bind_lock);
	if (obj->nlinks <= 1) {
		obj->state = NODE_GONE;
		if (obj->inode)
			inode = igrab(obj->inode);
	}
	spin_unlock(&obj->bind_lock);

	/* 由 VFS 在最后一次释放引用时回收 inode，包括延迟关闭和 mmap 引用。 */
	if (inode) {
		d_mark_dontcache(inode);
		iput(inode);
	}
}

void delta_refresh(struct isolview_info *info, struct iso_node *node)
{
	struct kstat st;
	struct path p;
	struct dentry *d;
	const struct cred *old = override_creds(info->cred);

	/* NODE_GONE 仍可能持有有效绑定。刷新时检查 delta_bound，避免重新物化。 */
	if (!delta_bound(node)) {
		char *path = delta_path_dup(info, node);

		if (IS_ERR(path))
			goto out;
		if (delta_kern_path(&info->delta_root, info->delta_root_str,
				    path, &p)) {
			kfree(path);
			goto out;
		}
		kfree(path);
		delta_bind(info, node, p.dentry);
		path_put(&p);
	}
	d = delta_dget(node->obj);
	if (!d)
		goto out;
	p.mnt = info->delta_root.mnt;
	p.dentry = d;
	if (vfs_getattr(&p, &st, STATX_BASIC_STATS | STATX_BTIME, 0)) {
		dput(d);
		goto out;
	}
	node_paint_stat(info, node, &st);
	isolview_inode_sync(node);
	dput(d);
out:
	revert_creds(old);
}

/*
 * mkdir 重建同名目录后必须恢复 NODE_GONE 节点的绑定，
 * 以便后续查找可见并允许在其下创建子项。
 */
void delta_revive_dir(struct isolview_info *info, struct iso_node *node)
{
	struct path pp;
	struct dentry *d;

	if (!info->delta_abs)
		return;
	if (delta_child_node(info, node, &pp, &d))
		return;
	if (!d_is_negative(d)) {
		delta_bind_revive(info, node, d); /* delta_bind_revive 在 dput 前取得自己的引用。 */
		delta_refresh(info, node);
	}
	dput(d);
	path_put(&pp);
}

struct scan_ctx {
	struct dir_context	ctx;
	int			n;
	int			cap;
	char			**names;
};

static bool scan_actor(struct dir_context *ctx, const char *name,
		       int namelen, loff_t off, u64 ino, unsigned int dt)
{
	struct scan_ctx *c = container_of(ctx, struct scan_ctx, ctx);
	char **tmp;
	char *s;

	if (namelen == 1 && name[0] == '.')
		return true;
	if (namelen == 2 && name[0] == '.' && name[1] == '.')
		return true;
	if (c->n == c->cap) {
		int ncap = c->cap ? c->cap * 2 : 64;

		tmp = krealloc(c->names, ncap * sizeof(char *), GFP_KERNEL);
		if (!tmp)
			return false;
		c->names = tmp;
		c->cap = ncap;
	}
	s = kmemdup_nul(name, namelen, GFP_KERNEL);
	if (!s)
		return false;
	c->names[c->n++] = s;
	return true;
}

/* 挂载时扫描增量层，将已有名称与视图节点绑定。 */
/* 使用迭代工作队列，避免内核栈用量随目录深度增长。 */
struct scan_work {
	struct list_head link;
	struct iso_node *dirn;
	struct dentry *real_dir;
};

static int delta_scan_one(struct isolview_info *info, struct iso_node *dirn,
			  struct dentry *real_dir, struct list_head *work)
{
	struct scan_ctx sc = { .ctx.actor = scan_actor };
	struct path dp = { .mnt = info->delta_root.mnt, .dentry = real_dir };
	struct file *df;
	int i, ret = 0;

	df = dentry_open(&dp, O_RDONLY | O_DIRECTORY, info->cred);
	if (IS_ERR(df))
		return PTR_ERR(df);
	iterate_dir(df, &sc.ctx);
	fput(df);

	for (i = 0; i < sc.n; i++) {
		struct iso_node *child;
		struct dentry *d;
		struct inode *in;
		struct kstat st;
		struct path p;

		inode_lock_shared(real_dir->d_inode);
		d = lookup_one_len(sc.names[i], real_dir, strlen(sc.names[i]));
		inode_unlock_shared(real_dir->d_inode);
		if (IS_ERR(d))
			continue;
		in = d_inode(d);
		if (d_is_negative(d)) {
			dput(d);
			continue;
		}
		child = iso_node_find(dirn, sc.names[i]);
		/* 别名与规范节点共享绑定，只处理规范节点。 */
		if (child && child != child->obj->home) {
			dput(d);
			continue;
		}
		if (!child) {
			child = iso_node_attach(info, dirn, sc.names[i]);
			if (!child) {
				dput(d);
				ret = -ENOMEM;
				goto out;
			}
		}
		/*
		 * 有子节点的节点必须是目录。跳过类型冲突的增量层条目，
		 * 避免把视图中的目录替换为可指向外部的符号链接。
		 */
		if (!RB_EMPTY_ROOT(&child->obj->children) &&
		    !S_ISDIR(d->d_inode->i_mode)) {
			pr_warn("isolview: scan type-conflict: %s\n", sc.names[i]);
			dput(d);
			continue;
		}
		delta_bind(info, child, d);
		p.mnt = info->delta_root.mnt;
		p.dentry = d;
		if (!vfs_getattr(&p, &st, STATX_BASIC_STATS | STATX_BTIME, 0)) {
			node_paint_stat(info, child, &st);
			isolview_inode_sync(child);
		}
		/*
		 * 保留采集或显式设置的标签，无标签的节点继承父目录类型。
		 * 底层文件的 SELinux 标签属于增量层，不用于视图。
		 */
		if (child->obj->label_src == ISO_LABEL_NONE)
			iso_label_birth(child, dirn, child->obj->inode);
		/* 恢复供 readlink 和 get_link 使用的链接目标。 */
		if (S_ISLNK(in->i_mode) && !child->obj->target) {
			struct delayed_call done;
			const char *lnk = vfs_get_link(d, &done);

			if (!IS_ERR(lnk) && lnk) {
				kfree(child->obj->target);
				child->obj->target = kstrdup(lnk, GFP_KERNEL);
				do_delayed_call(&done);
			}
		}
		if (S_ISDIR(in->i_mode)) {
			struct scan_work *w = kzalloc(sizeof(*w), GFP_KERNEL);

			if (!w) {
				dput(d);
				ret = -ENOMEM;
				goto out;
			}
			w->dirn = child;
			w->real_dir = d;	/* 接管 d 引用 */
			list_add_tail(&w->link, work);
			continue;
		}
		dput(d);
	}
out:
	for (i = 0; i < sc.n; i++)
		kfree(sc.names[i]);
	kfree(sc.names);
	return ret;
}

static int delta_scan_dir(struct isolview_info *info, struct iso_node *dirn,
			  struct dentry *real_dir)
{
	LIST_HEAD(work);
	struct scan_work *w, *tmp;
	int ret = 0;

	w = kzalloc(sizeof(*w), GFP_KERNEL);
	if (!w)
		return -ENOMEM;
	w->dirn = dirn;
	w->real_dir = dget(real_dir); /* 工作队列持有独立引用。 */
	list_add_tail(&w->link, &work);

	while (!list_empty(&work)) {
		w = list_first_entry(&work, struct scan_work, link);
		list_del(&w->link);
		ret = delta_scan_one(info, w->dirn, w->real_dir, &work);
		dput(w->real_dir);
		kfree(w);
		if (ret)
			break;
	}
	list_for_each_entry_safe(w, tmp, &work, link) {
		list_del(&w->link);
		dput(w->real_dir);
		kfree(w);
	}
	return ret;
}

/*
 * 以已存在的增量层根目录为起点，逐段创建 scope 后缀目录。
 * 每次解析均在根目录的范围内进行。
 */
static int delta_mkdir_p_rel(struct path *anchor, const char *anchor_abs,
			     const char *rel, const struct cred *mounter_cred)
{
	char *acc, *cur;
	int ret = 0;

	acc = kasprintf(GFP_KERNEL, "%s%s", anchor_abs, rel);
	if (!acc)
		return -ENOMEM;
	cur = acc + strlen(anchor_abs);
	while (*cur == '/')
		cur++;
	while (*cur) {
		char *cut = strchr(cur, '/');

		if (cut)
			*cut = '\0';
		ret = delta_mkdir_at(anchor, anchor_abs, acc, true,
				     mounter_cred);
		if (ret || !cut)
			break;
		*cut = '/';
		cur = cut + 1;
	}
	kfree(acc);
	return ret;
}

int delta_scan_root(struct isolview_info *info)
{
	int ret;

	if (!info->delta_abs)
		return 0;
	/* 使用完整路径作为键，必要时创建 scope 根目录。 */
	ret = kern_path(info->delta_root_str, 0, &info->delta_root);
	if (ret == -ENOENT) {
		struct path anchor;

		/*
		 * 先解析 delta_abs，只补齐其下缺少的路径分量。
		 * 如果 delta_abs 不存在则挂载失败。
		 */
		ret = kern_path(info->delta_abs, 0, &anchor);
		if (ret)
			return ret;
		ret = delta_mkdir_p_rel(&anchor, info->delta_abs,
					info->delta_root_str +
					strlen(info->delta_abs), info->cred);
		path_put(&anchor);
		if (ret)
			return ret;
		ret = kern_path(info->delta_root_str, 0, &info->delta_root);
	}
	if (ret)
		return ret;
	ret = delta_scan_dir(info, info->root, info->delta_root.dentry);
	if (ret)
		path_put(&info->delta_root);
	return ret;
}

/*
 * 操作已有文件时使用挂载者凭证。新建普通文件时使用写入者凭证，
 * 使底层属主和创建标签在重新挂载后仍可恢复。
 * 视图属性由 getattr 提供，临时凭证由各包装函数负责恢复。
 */
struct file *delta_open(struct isolview_info *info, struct iso_node *node,
			int flags, umode_t mode)
{
	struct file *f;

	if (delta_backed(node)) {
		/* 使用挂载者凭证打开已有文件。 */
		const struct cred *old = override_creds(info->cred);

		f = delta_open_impl(info, node, flags, mode);
		revert_creds(old);
	} else {
		/* 使用写入者凭证创建文件，使重新扫描时能够恢复属主和创建标签。 */
		f = delta_open_impl(info, node, flags, mode);
	}
	return f;
}

int delta_mkdir_p(struct isolview_info *info, struct iso_node *node, bool self)
{
	return delta_mkdir_p_impl(info, node, self);
}

int delta_unlink(struct isolview_info *info, struct iso_node *node)
{
	const struct cred *old = override_creds(info->cred);
	int ret = delta_unlink_impl(info, node);

	revert_creds(old);
	return ret;
}

int delta_rmdir(struct isolview_info *info, struct iso_node *node)
{
	const struct cred *old = override_creds(info->cred);
	int ret = delta_rmdir_impl(info, node);

	revert_creds(old);
	return ret;
}

static int delta_link_impl(struct isolview_info *info, struct iso_node *src,
			   struct iso_node *dst)
{
	struct path sp, dp;
	struct dentry *sd, *dd;
	int ret;

	if (!info->delta_abs)
		return -ENODEV;
	ret = delta_child_node(info, src, &sp, &sd);
	if (ret)
		return ret;
	if (d_is_negative(sd)) {
		dput(sd);
		path_put(&sp);
		return -ENOENT;
	}
	ret = delta_child_node(info, dst, &dp, &dd);
	if (ret) {
		dput(sd);
		path_put(&sp);
		return ret;
	}
	inode_lock(dp.dentry->d_inode);
	if (d_is_negative(dd))
		ret = vfs_link(sd, &init_user_ns, dp.dentry->d_inode, dd, NULL);
	else
		ret = -EEXIST;
	inode_unlock(dp.dentry->d_inode);
	if (!ret) {
		delta_bind_revive(info, dst, dd);
		delta_refresh(info, dst);
	}
	dput(dd);
	path_put(&dp);
	dput(sd);
	path_put(&sp);
	return ret;
}

/*
 * O_TMPFILE 在视图中使用占位名 .tmpfile，底层文件保持匿名。
 * 使用挂载者凭证直接调用 vfs_tmpfile_open。
 */
int delta_tmpfile(struct isolview_info *info, struct iso_node *node,
		  umode_t mode)
{
	struct iso_node *parent = node->parent ? node->parent->obj->home : NULL;
	struct dentry *pd;
	struct path pp;
	struct file *f;

	if (!info->delta_abs)
		return -ENODEV;
	if (!parent)
		return -ENOENT;
	/* 创建临时文件需要已绑定的父目录。 */
	pd = delta_dget(parent->obj);
	if (!pd)
		return -ENOENT;
	pp.mnt = info->delta_root.mnt;
	pp.dentry = pd;
	f = vfs_tmpfile_open(&init_user_ns, &pp, mode & 0777, O_RDWR,
			     info->cred);
	dput(pd);
	if (IS_ERR(f))
		return PTR_ERR(f);
	delta_bind_revive(info, node, f->f_path.dentry);
	delta_refresh(info, node);
	fput(f);
	return 0;
}

int delta_link(struct isolview_info *info, struct iso_node *src,
	       struct iso_node *dst)
{
	return delta_link_impl(info, src, dst);
}

int delta_symlink(struct isolview_info *info, struct iso_node *node,
		  const char *symname)
{
	/* 使用写入者凭证创建符号链接。 */
	return delta_symlink_impl(info, node, symname);
}

int delta_materialize(struct isolview_info *info, struct iso_node *node)
{
	const struct cred *old;
	int ret;

	/* 已删除节点的绑定仅供现有文件描述符使用，不能重新物化。 */
	if (iso_node_state(node) == NODE_GONE)
		return -ENOENT;
	old = override_creds(info->cred);
	ret = delta_materialize_impl(info, node);
	revert_creds(old);
	return ret;
}

int delta_rename(struct isolview_info *info, struct iso_node *bind,
		 char *src_rel, struct iso_node *dst_parent,
		 const char *dst_rel, unsigned int flags)
{
	const struct cred *old = override_creds(info->cred);
	int ret = delta_rename_impl(info, bind, src_rel, dst_parent, dst_rel, flags);

	revert_creds(old);
	return ret;
}
