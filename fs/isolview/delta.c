// SPDX-License-Identifier: GPL-2.0
/*
 * IsolView: Android kernel-level filesystem view isolation
 * Copyright (C) 2026 BaoMaoCat
 *
 * isolview delta (V2): per-container writable layer = REAL directory
 * tree (ovl-upper 形态, D-5).  copy-up writes a temp sibling then
 * vfs_rename into place (overlay-style copy-up).
 *
 * 路径缓冲一律堆分配（FRAME_WARN 2048，大缓冲不上栈）。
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

/* ---------- delta 路径解析收口（γ：锚显式入参） ----------
 * 解析结果必须从锚可达：delta 树内符号链接逃逸（如别名 symlink
 * 残留）会把 walk 带出 delta 层，绑定后快路径直通真盘（2026-11-21 真穿
 * 事件根因，probe_escape.sh 确定性复现）。契约随解析器走——锚是每个
 * 解析调用的显式参数（运行期传 be->delta_root.dentry，bootstrap 传
 * delta_abs），新调用点无从绕过也不可忘传。
 * 锚 dentry（非 mount 拓扑）：生产链的 delta 路径经
 * rbind / mount --move 解析，vfsmount 与 fill_super 捕获的
 * delta_root.mnt 不同（同 dentry 树、异 struct mount）——
 * mount 走查会全判逃逸（T18 误伤实证）。is_subdir 对 bind
 * 包裹免疫；逃逸到锚外的 dentry（symlink 逃逸）仍拒。
 * 错误码口径：逃逸 = -EACCES（不静默转真件）。 */
static bool delta_contained(struct dentry *anchor, struct dentry *d)
{
	return is_subdir(d, anchor);
}

/* D9-fix: delta paths resolve against the delta_root mount (anchor), not
 * via absolute kern_path on current's ns: the assembly shield (tmpfs over
 * mt_delta) makes runtime resolution land on a different mount and every
 * delta write failed with "delta path escaped". Anchor resolution is immune
 * to that mismatch; the containment contract is kept as defense-in-depth.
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
	/* file_open_root walks the anchor mount; O_CREAT/O_TRUNC semantics are
	 * equivalent to filp_open (create cred = current = writer, K2 kept).
	 */
	f = file_open_root(root, rel, flags, mode);

	if (!IS_ERR(f) && !delta_contained(root->dentry, f->f_path.dentry)) {
		pr_warn("isolview: delta open escaped: %s/%s\n", root_abs, rel);
		fput(f);
		return ERR_PTR(-EACCES);
	}
	return f;
}

/* 父位解析：结果须为目录（lookup 父 / tmpfile 父 / mkdir 段）。
 * kern_path 不跟末段——symlink 会被原样返回并当 lookup 父用，
 * __lookup_slow 间接调 NULL 的 i_op->lookup（CFI 探针 panic，
 * comm:mkdir PC:__lookup_slow 实证）。symlink 位于中间段的逃逸
 * 由 delta_kern_path 的容器契约拒；位于末段的非目录由这里拒。 */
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

char *delta_path_dup(struct iso_node *node)
{
	struct isolview_backend *be = iso_backend(node);
	char *buf, *rel;
	int n;

	if (!be->delta_abs)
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
		/* 浮动节点（face 变体，parent=NULL 无树挂接）rel 空——
		 * 无 delta 路径可言，拒之。原「退化为 delta 根」会静默
		 * 开出目录 fd（EISDIR 源，000G 探针实证）。 */
		kfree(buf);
		kfree(rel);
		return ERR_PTR(-ENOENT);
	}
	n = snprintf(buf, DELTA_PATH_MAX, "%s/%s", be->delta_root_str, rel);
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
	struct isolview_backend *be = iso_backend(node);
	char *path;
	struct file *f;

	/* 预绑定快路径：活体件免路径重走。delta_dget 持引用（A）——
	 * dentry_open 持自身引用后即可放。 */
	if (delta_backed(node)) {
		struct dentry *bd = delta_dget(node->obj);

		if (bd) {
			struct path p = {
				.mnt = be->delta_root.mnt,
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
	f = delta_filp_open(&be->delta_root, be->delta_root_str,
			    path, flags, mode);
	kfree(path);
	if (!IS_ERR(f)) {
		f->f_flags |= O_NOATIME;	/* 读不漂 atime；open 权限已过 */
		if (!delta_backed(node)) {
			delta_bind_revive(info, node, f->f_path.dentry);
			delta_refresh(info, node);
		}
	}
	return f;
}

/* locked child resolution: parent path + child dentry */
static int delta_child(struct isolview_backend *be, const char *rel,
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
	n = snprintf(path, DELTA_PATH_MAX, "%s/%s", be->delta_root_str, rel);
	if (n < 0 || n >= DELTA_PATH_MAX) {
		kfree(path);
		return -ENAMETOOLONG;
	}
	slash = strrchr(path, '/');
	*slash = '\0';
	ret = delta_kern_path_dir(&be->delta_root, be->delta_root_str,
			       path, &pp);
	*slash = '/';
	if (ret) {
		kfree(path);
		return ret;
	}
	/* lookup_one_len 要求父 inode 锁在手（namei.c:2740 WARN） */
	inode_lock(pp.dentry->d_inode);
	d = lookup_one_len(slash + 1, pp.dentry, strlen(slash + 1));
	inode_unlock(pp.dentry->d_inode);
	kfree(path);	/* slash 指向 path 内部——name 用毕才放 */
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
	/* 空 parent 边（A③ 同族加固）：单段绝对路径（"/x"）的 parent
	 * 是真实根 "/"，不是空串——空串解析语义未定义且曾喂出
	 * 「delta path escaped: %s」空串怪相 */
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
	/* plumbing=共享管线段（auto 祖先）：统一使用挂载者凭证 mounter_cred
	 * （info->cred，与 ovl creator_cred 同构：uid=0 且持挂载域 SELinux
	 * 上下文，避免切 init_cred 触发 u:r:kernel:s0 对 mt_delta_file 的拒判）。
	 * root 属主 + 01777 sticky——成员不可改权（防首写者 chmod 锁死兄弟 app）、
	 * sticky 防互删；leaf=mkdir 目标自身不动（创建者+0755，显式私有目录语义）。
	 * umask 会啃位（app 0077：01777→01700）故 mkdir 后强制回属性；
	 * EEXIST=存量不回改（装配垫板管存量）。 */
	if (plumbing && mounter_cred)
		old = override_creds(mounter_cred);
	nd = lookup_one_len(slash + 1, pp.dentry, strlen(slash + 1));
	kfree(parent);	/* d_alloc 已拷名，lookup 后方可释放 */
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

/* A single rooted walk checks all existing parent components. Reject
 * symlinks and mount crossings here; the normal walk handles exceptions.
 */
static bool delta_existing_dir(struct isolview_backend *be, const char *rel,
			       struct path *dir)
{
	struct path *root = &be->delta_root;

	if (!*rel || strlen(be->delta_root_str) + 1 + strlen(rel) >= DELTA_PATH_MAX)
		return false;
	if (vfs_path_lookup(root->dentry, root->mnt, rel,
			    LOOKUP_DIRECTORY | LOOKUP_NO_SYMLINKS | LOOKUP_NO_XDEV, dir))
		return false;
	if (d_can_lookup(dir->dentry) && delta_contained(root->dentry, dir->dentry))
		return true;
	path_put(dir);
	return false;
}

/*
 * @self=false: 祖先链目录就位（文件 copy-up 用）
 * @self=true:  含 @node 自身（mkdir 用）
 */
static int delta_mkdir_p_impl(struct isolview_info *info, struct iso_node *node, bool self)
{
	struct isolview_backend *be = iso_backend(node);
	char local[128];
	char *acc, *work, *rel, *heap = NULL;
	int n, ret = 0;

	if (!be->delta_abs)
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
			if (delta_existing_dir(be, work, &parent)) {
				path_put(&parent);
				if (!self)
					goto done;
				/* Existing ancestors checked. Only process the leaf. */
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
		n = snprintf(acc, DELTA_PATH_MAX, "%s", be->delta_root_str);
	else
		n = snprintf(acc, DELTA_PATH_MAX, "%s/%.*s", be->delta_root_str,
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

		ret = delta_kern_path_dir(&be->delta_root, be->delta_root_str,
			       acc, &pp);
		if (!ret) {
			path_put(&pp);
		} else if (ret == -ENOENT) {
			ret = delta_mkdir_at(&be->delta_root,
				     be->delta_root_str, acc,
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

/* M4：node 版 delta_child——rel 按需构造后转调（4 个变异点共用） */
static int delta_child_node(struct iso_node *node,
			    struct path *pp, struct dentry **d)
{
	struct isolview_backend *be = iso_backend(node);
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
	if (cut && strlen(be->delta_root_str) + 1 + strlen(rel) < DELTA_PATH_MAX) {
		*cut = '\0';
		if (delta_existing_dir(be, rel, pp)) {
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
	ret = delta_child(be, rel, pp, d);
	kfree(heap);
	return ret;
}

static int delta_unlink_impl(struct isolview_info *info, struct iso_node *node)
{
	/* 状态翻转归删除动作本身——调用方不管 */
	struct path pp;
	struct dentry *d;
	int ret;

	if (!iso_backend(node)->delta_abs)
		return -ENODEV;
	ret = delta_child_node(node, &pp, &d);
	if (ret)
		return ret;
	inode_lock(pp.dentry->d_inode);
	ret = vfs_unlink(&init_user_ns, pp.dentry->d_inode, d, NULL);
	inode_unlock(pp.dentry->d_inode);
	dput(d);
	path_put(&pp);
	if (!ret)
		iso_name_dead(node, true);	/* 末名留树伺服 revive；多名只消名边 */
	return ret;
}

/* rmdir：delta 目录本体删除（非空 ENOTEMPTY 由 vfs_rmdir 复刻） */
static int delta_rmdir_impl(struct isolview_info *info, struct iso_node *node)
{
	struct path pp;
	struct dentry *d;
	int ret;

	if (!iso_backend(node)->delta_abs)
		return -ENODEV;
	ret = delta_child_node(node, &pp, &d);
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

/* symlink 变异点：delta 层落符号链 + 绑定 + 物化刷新（mode=S_IFLNK 随
 * refresh 入 node；target 由调用方落 node->obj->target——创建侧闭合旧债#3） */
static int delta_symlink_impl(struct isolview_info *info, struct iso_node *node,
			      const char *symname)
{
	struct path pp;
	struct dentry *d;
	int ret;

	if (!iso_backend(node)->delta_abs)
		return -ENODEV;
	ret = delta_child_node(node, &pp, &d);
	if (ret)
		return ret;
	inode_lock(pp.dentry->d_inode);
	if (d_is_negative(d))
		ret = vfs_symlink(&init_user_ns, pp.dentry->d_inode, d, symname);
	else
		ret = -EEXIST;
	inode_unlock(pp.dentry->d_inode);
	if (!ret) {
		delta_bind_revive(info, node, d); /* bind 先于 dput（内部 dget） */
		delta_refresh(info, node);
	}
	dput(d);
	path_put(&pp);
	return ret;
}

/*
 * 材料化：幽灵件（nid=0）稀疏直落——tmpfile 就位 + 按捕获 size 稀疏成形，
 * 零拷贝；内容拷已禁用（见下，仅 root/测试可达面，一律拒绝）。
 * O_TMPFILE 无名 temp -> vfs_link 就位（构造名零存在）。
 */
static int delta_materialize_impl(struct isolview_info *info, struct iso_node *node)
{
	struct isolview_backend *be = iso_backend(node);
	char *ppath;
	struct file *out;
	struct path ppp;
	struct dentry *nd;
	const char *base;
	char *rel;
	int n, ret;

	if (!be->delta_abs)
		return -ENODEV;

	/* ---------- 内容拷（copy_up COW）：仅 root/测试可达，已禁用 ----------
	 * 可达面（2026-11-28 审查实证）：T0 表 uid=10025 且 nid>0 的行数 = 0
	 * （data.mnt/root.mnt），app 经 may_open 权限面不可达；触达者仅
	 * root/测试工具。产品语义：base 有内容件 = 只读面，一律拒绝——
	 * 拒绝点 = 权限效验通过后、内容拷执行前。原拷贝实现保留于下（注释），
	 * 测试场景可恢复。 */
	if (t0_content_ro(node)) {
		return -EROFS;
		/*
		struct inode *ei;
		loff_t pos = 0;

		ei = erofs_iget(be->base_root.dentry->d_sb, node->obj->nid);
		if (IS_ERR(ei)) {
			ret = PTR_ERR(ei);
			goto out_file;
		}
		while (pos < ei->i_size) {
			struct page *page;
			size_t off = pos & ~PAGE_MASK, len;
			void *src;

			page = read_mapping_page(ei->i_mapping, pos >> PAGE_SHIFT, NULL);
			if (IS_ERR(page)) {
				ret = PTR_ERR(page);
				break;
			}
			len = PAGE_SIZE - off;
			if (len > ei->i_size - pos)
				len = ei->i_size - pos;
			src = kmap_local_page(page);
			ret = kernel_write(out, src + off, len, &pos);
			kunmap_local(src);
			put_page(page);
			if (ret < 0)
				break;
			ret = 0;
		}
		iput(ei);
		if (ret)
			goto out_file;
		*/
	}

	/* 幽灵件（nid=0，T0 结构行）稀疏直落：tmpfile 就位后按捕获 size
	 * 稀疏成形（空洞=零，内容本就不可读）。零拷贝；材料化在观测面
	 * 等价（stat size 不变）；POSIX 部分写/append 的 size 语义由稀疏
	 * 件天然保持。 */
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
	/* 父目录绝对路径（temp 无名：O_TMPFILE） */
	if (base == rel)
		n = snprintf(ppath, DELTA_PATH_MAX, "%s",
			     be->delta_root_str);
	else
		n = snprintf(ppath, DELTA_PATH_MAX, "%s/%.*s",
			     be->delta_root_str, (int)(base - rel - 1),
			     rel);
	kfree(rel);
	if (n < 0 || n >= DELTA_PATH_MAX) {
		kfree(ppath);
		return -ENAMETOOLONG;
	}

	ret = delta_kern_path_dir(&be->delta_root, be->delta_root_str,
			       ppath, &ppp);
	kfree(ppath);
	if (ret)
		return ret;
	ret = mnt_want_write(ppp.mnt);
	if (ret) {
		path_put(&ppp);
		return ret;
	}

	/* mode 须带 S_IFREG：vfs_prepare_mode 的 type 位取自入参，
	 * shmem 按 S_ISREG 分支挂 f_op（缺 type → f_op NULL → -ENXIO） */
	out = vfs_tmpfile_open(&init_user_ns, &ppp,
			       S_IFREG | (node->obj->mode & 0777),
			       O_WRONLY, current_cred());
	if (IS_ERR(out)) {
		ret = PTR_ERR(out);
		goto out_mnt;
	}

	/* link 就位（无名 temp → 最终名，D-10 构造名零存在） */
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
		 * 口径 c（ovl_copy_up_meta 形状）：就位后回填采集
		 * atime/mtime（须 ATTR_*_SET，否则 notify_change 改
		 * now）；ctime 属 VFS 不可显式设置（POSIX：状态变更
		 * 即 now，utimes 同）。属主保持写者，身份 uid 由
		 * getattr 层画。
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
			/* 回填失败回滚：不留无主件（否则下次 copy-up 撞 EEXIST） */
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

/* src_rel is a private, writable snapshot. Only share a parent when
 * both paths have exactly the same prefix, including during rollback.
 */
static bool delta_rename_parent(struct isolview_backend *be, char *src_rel,
				const char *dst_rel, struct path *parent)
{
	char *slash = strrchr(src_rel, '/');
	const char *dst = strrchr(dst_rel, '/');
	size_t limit = DELTA_PATH_MAX - 1;
	bool found;

	if (!slash || !dst || slash - src_rel != dst - dst_rel ||
	    memcmp(src_rel, dst_rel, slash - src_rel))
		return false;
	if (strlen(be->delta_root_str) + max(strlen(src_rel), strlen(dst_rel)) >= limit)
		return false;
	*slash = '\0';
	found = delta_existing_dir(be, src_rel, parent);
	*slash = '/';
	return found;
}

/* rename inside delta；base 源先 copy-up。
 * F5 单 node 语义：delta 件搬到 (dst_parent, new_name)，绑定回 bind
 * （调用方随后 rekey，同 node 承接名字——同 ino 延续）。src_rel 显式
 * 传入（正向=源 node 现 rel；补偿回滚=已搬去的目标 rel）。 */
static int delta_rename_impl(struct isolview_info *info, struct iso_node *bind,
			     char *src_rel, struct iso_node *dst_parent,
			     const char *dst_rel, unsigned int flags)
{
	struct isolview_backend *be = iso_backend(bind);
	struct path op, np;
	struct dentry *od, *nd;
	struct renamedata rd = {};
	int ret;

	if (!be->delta_abs)
		return -ENODEV;

	/* B：T0 源名判据——T0 名不可变（write/chmod/unlink/rmdir/rename
	 * 全拒，B4 面同构收齐）；delta 自生名正常搬。原 D2 whiteout 留痕
	 * 机制随此拒判整体拆除（T0 名无死亡即无复活）。采样须在
	 * materialize/bind 之前——bind 会把 BASE 翻成 BASE_DELTA。 */
	if (t0_name_immutable(bind))
		return -EROFS;
	if (!delta_backed(bind)) {
		ret = delta_materialize(info, bind);
		if (ret)
			return ret;
	}
	if (!flags && delta_rename_parent(be, src_rel, dst_rel, &op)) {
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

	ret = delta_child(be, src_rel, &op, &od);
	if (ret)
		return ret;
	/* 源必须存在——与 do_renameat2 的 source-must-exist 同口径。
	 * lookup_one_len 对缺失名返负 dentry（ret=0）；内层 vfs_rename
	 * 对双负会 NULL==NULL 静默返 0，随后 bind 负 dentry 解引用崩溃 */
	if (d_is_negative(od)) {
		dput(od);
		path_put(&op);
		return -ENOENT;
	}
	ret = delta_child(be, dst_rel, &np, &nd);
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
		delta_bind(info, bind, od);	/* od 经 d_move 跟到目标名；
						 * bind 自带旧绑定替换，无需瞬态解绑 */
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

/* ---------- 物化 + 预绑定缓存 ----------
 * node->obj->delta_d/state 是挂载期唯一真相（禁旁路写契约）；变异点绑定/
 * 解绑 + node_paint_stat + isolview_inode_sync，查询路径经 delta_dget
 * 持引用读（A：无状态读者禁裸取指针）。 */

/* D1 API 拆分：delta_bind=活体绑定（拒 GONE）；delta_bind_revive=名复活
 * 专用口（GONE→DELTA，create/symlink/open 建名族）。不变量在函数名，
 * 调用方无参数可误传。 */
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

/* P1 面捕获：open 期把当前绑定钉成该 view dentry 的面（一次成形）。
 * 复活重绑换 obj->delta_d 不动已捕获面——旧 fd 从此自带时代。 */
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

/* P1 面化采样：捕获面优先（旧名 fd 的 detached 面），无面回落当前绑定。
 * 调用方用毕 dput。 */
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

/* binding 读者助手（A）：锁内 dget 采样——指针在持引用期间不可被释放。
 * dget 入自旋锁安全（原子计数）；调用方用毕 dput。 */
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
	enum node_state prev_state;
	u64 prev_blocks;
	bool did_create = false;

	/* 调用方契约：d 必正且从 delta_root 可达（与解析收口同谓词同
	 * mount 口径）。负 dentry 无 inode；逃逸 dentry 绑入 = 快路径
	 * 直通真盘（sink 兜底，解析收口在上游） */
	if (WARN_ON_ONCE(d_is_negative(d)))
		return;
	if (WARN_ON_ONCE(!delta_contained(iso_backend(node)->delta_root.dentry, d)))
		return;
	spin_lock(&obj->bind_lock);
	/* D1 禁复活能力隔离：GONE→DELTA 只经 revive 口（create/symlink/
	 * open 建名族）；物化/刷新/换绑面物理上无复活能力 */
	if (!revive && obj->state == NODE_GONE) {
		spin_unlock(&obj->bind_lock);
		return;
	}
	/* 复活重绑（#20）：unlink 的 node_kill 不 rb_erase——GONE 节点
	 * 留树，create/refresh 找回它并重绑新件（换绑可达，write-once
	 * 断言曾误拒）。换绑锁内原子、旧引用锁外放——读者经 delta_dget
	 * 持引用，UAF 窗口由引用防护闭合，非由禁换绑。 */
	old = obj->delta_d;
	dget(d);
	obj->delta_d = d;
	/* 000B：复生=新生（inode 私有快照契约）——GONE 复活发新合成
	 * ino 并摘下旧 inode（归僵尸 fd）：iget5 按 ino 拒陈代，新名得
	 * 新 inode（新 ino/新 mapping/无 S_DEAD），僵尸 fd 持旧 inode
	 * 快照冻结（mapping 换绑不触达）。身份面「出生即定」扩展为
	 * 「出生/复生即定」（0009 合同修订）。 */
	if (revive && obj->state == NODE_GONE) {
		obj->ino = ISO_INO_SYNTH_BASE +
			   atomic64_inc_return(&info->new_ino);
		obj->inode = NULL;
	}
	/* 生命周期转移：base 面升 BASE_DELTA，余者立 DELTA（新建/复活）。
	 * delta_d 先于 state 发布——读者序（先 state 后 delta_d）不会
	 * 看到 state=已绑但 delta_d 仍空。 */
	prev_state = obj->state;
	prev_blocks = obj->blocks;
	if (obj->state == NODE_BASE) {
		obj->state = NODE_BASE_DELTA;
		did_create = true;
	} else if (obj->state != NODE_BASE_DELTA) {
		if (prev_state == NODE_ABSENT || prev_state == NODE_GONE) {
			did_create = true;
			if (prev_state == NODE_GONE)
				obj->blocks = 0;
		}
		obj->state = NODE_DELTA;
	}
	inode = obj->inode ? igrab(obj->inode) : NULL;
	spin_unlock(&obj->bind_lock);
	if (did_create)
		isolview_space_on_delta_create(info, iso_backend(node),
					       prev_state, prev_blocks);
	if (old)
		dput(old);
	/* copy-up 场景：inode 已存在，冲旧页再切映射（方案 B）。
	 * 锁外做——filemap_invalidate_lock 可睡；write-once 保证映射
	 * 源 dentry 不被提前释放（换绑被拒）。 */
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
	/* 僵尸标记（#20）：名死绑定活。多一名时体不死——统一决策见
	 * iso_name_dead（此口仅剩末名 GONE，nlinks 守卫防误伤余名）。 */
	struct iso_object *obj = node->obj;
	struct inode *inode = NULL;
	enum node_state prev_state = NODE_ABSENT;
	u64 sectors = 0;
	bool killed = false;

	spin_lock(&obj->bind_lock);
	if (obj->nlinks <= 1) {
		if (obj->state != NODE_GONE) {
			prev_state = obj->state;
			sectors = obj->blocks;
			killed = true;
		}
		obj->state = NODE_GONE;
		if (obj->inode)
			inode = igrab(obj->inode);
	}
	spin_unlock(&obj->bind_lock);
	if (killed)
		isolview_space_on_kill(iso_backend(node)->info,
				       iso_backend(node), prev_state, sectors);

	/* Let VFS evict on the final put, including delayed fd/mmap users. */
	if (inode) {
		d_mark_dontcache(inode);
		iput(inode);
	}
}

void delta_refresh(struct isolview_info *info, struct iso_node *node)
{
	struct isolview_backend *be = iso_backend(node);
	struct kstat st;
	struct path p;
	struct dentry *d;
	const struct cred *old = override_creds(info->cred);

	/* 刷新用绑定事实（delta_bound，含 GONE 僵尸）而非物化门
	 * （delta_backed 对 GONE 恒 false，会误走重绑致僵尸涂装停滞） */
	if (!delta_bound(node)) {
		char *path = delta_path_dup(node);

		if (IS_ERR(path))
			goto out;
		if (delta_kern_path(&be->delta_root, be->delta_root_str,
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
	p.mnt = be->delta_root.mnt;
	p.dentry = d;
	if (vfs_getattr(&p, &st, STATX_BASIC_STATS | STATX_BTIME, 0)) {
		dput(d);
		goto out;
	}
	{
		u64 old_blocks = node->obj->blocks;
		enum node_state cur_state = iso_node_state(node);

		node_paint_stat(info, node, &st);
		if (cur_state == NODE_DELTA || cur_state == NODE_BASE_DELTA)
			isolview_space_account_delta_blocks(info, be,
							   old_blocks,
							   node->obj->blocks);
	}
	isolview_inode_sync(node);
	dput(d);
out:
	revert_creds(old);
}

/* 000A：建名族复活口（mkdir 落 backing 后）——GONE→DELTA 换绑新件。
 * 与 delta_symlink_impl / delta_open_impl 的 bind_revive 同口径。
 * 病灶：node_kill 不 rb_erase（僵尸留树伺服旧 fd），mkdir 找回 GONE
 * 件重建 backing 后若不 revive，node 留 GONE → lookup 切负 → 其内
 * 建件恒 ENOENT（rm→同名重建）。 */
void delta_revive_dir(struct isolview_info *info, struct iso_node *node)
{
	struct path pp;
	struct dentry *d;

	if (!iso_backend(node)->delta_abs)
		return;
	if (delta_child_node(node, &pp, &d))
		return;
	if (!d_is_negative(d)) {
		delta_bind_revive(info, node, d); /* bind 先于 dput（内部 dget） */
		/* 000C：S_DEAD 双清已撤——000B 代际（iget_test 拒陈代）后
		 * 复生恒发新 inode，清 flag 成死代码 */
		delta_refresh(info, node);
	}
	dput(d);
	path_put(&pp);
}

struct scan_ctx {
	int			error;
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
		int ncap;

		if (c->cap > INT_MAX / 2) {
			c->error = -EOVERFLOW;
			return false;
		}
		ncap = c->cap ? c->cap * 2 : 64;
		tmp = krealloc_array(c->names, ncap, sizeof(char *), GFP_KERNEL);
		if (!tmp) {
			c->error = -ENOMEM;
			return false;
		}
		c->names = tmp;
		c->cap = ncap;
	}
	s = kmemdup_nul(name, namelen, GFP_KERNEL);
	if (!s) {
		c->error = -ENOMEM;
		return false;
	}
	c->names[c->n++] = s;
	return true;
}

/* 挂载对账：扫真 delta 目录，把既有内容物化成 node 绑定（O(delta 内容)）。 */
/* 扫描 work 项：目录任务（迭代驱动，替代递归——22 层 lbuf[256] 爆栈实证） */
struct scan_work {
	struct list_head link;
	struct iso_node *dirn;
	struct dentry *real_dir;
};

static int delta_scan_one(struct isolview_info *info, struct iso_node *dirn,
			  struct dentry *real_dir, struct list_head *work)
{
	struct isolview_backend *be = iso_backend(dirn);
	struct scan_ctx sc = { .ctx.actor = scan_actor };
	struct path dp = { .mnt = be->delta_root.mnt, .dentry = real_dir };
	struct file *df;
	int i, ret = 0;

	if (dirn->obj->pt_rule)
		return 0;
	df = dentry_open(&dp, O_RDONLY | O_DIRECTORY, info->cred);
	if (IS_ERR(df))
		return PTR_ERR(df);
	ret = iterate_dir(df, &sc.ctx);
	fput(df);
	if (ret < 0 || sc.error) {
		ret = sc.error ?: ret;
		goto out;
	}
	ret = 0;

	for (i = 0; i < sc.n; i++) {
		struct iso_node *child;
		struct dentry *d;
		struct inode *in;
		struct kstat st;
		struct path p;

		inode_lock_shared(real_dir->d_inode);
		d = lookup_one_len(sc.names[i], real_dir, strlen(sc.names[i]));
		inode_unlock_shared(real_dir->d_inode);
		if (IS_ERR(d)) {
			ret = PTR_ERR(d);
			goto out;
		}
		in = d_inode(d);
		if (d_is_negative(d)) {
			dput(d);
			continue;
		}
		child = iso_node_find(dirn, sc.names[i]);
		/* D1：别名链接不绑 delta——绑定归规范节点，防止双绑 */
		if (child && (child->obj->pt_rule ||
			      iso_backend(child) != be || child != child->obj->home)) {
			dput(d);
			continue;
		}
		if (!child) {
			child = iso_node_attach(dirn, sc.names[i]);
			if (!child) {
				dput(d);
				ret = -ENOMEM;
				goto out;
			}
		}
		/* 树结构即类型：有子节点必为 dir。delta 侧类型冲突 = 状态污染
		 * （别名 symlink 残留类）——涂成 symlink 会让 VFS 跟随走出视图
		 * （非根挂载点，2026-11-21 真穿事件形态）。冲突则不绑不涂。 */
		if (!RB_EMPTY_ROOT(&child->obj->children) &&
		    !S_ISDIR(d->d_inode->i_mode)) {
			pr_warn("isolview: scan type-conflict: %s\n", sc.names[i]);
			dput(d);
			continue;
		}
		/* Do not hide a saved file behind an immutable override or
		 * replace a captured entry with a different file type.
		 */
		if (child->obj->baseline ||
		    (child->obj->mode && ((in->i_mode ^ child->obj->mode) & S_IFMT))) {
			pr_err("isolview: delta conflict in %s: %s\n",
			       be->scope, sc.names[i]);
			dput(d);
			ret = -EEXIST;
			goto out;
		}
		/* A saved file wins over live fallback. Keep directory
		 * delegation for new names alongside saved children.
		 */
		if (fwd_is_live(child->obj) && !S_ISDIR(in->i_mode))
			fwd_unbind(child);
		p.mnt = be->delta_root.mnt;
		p.dentry = d;
		ret = vfs_getattr(&p, &st, STATX_BASIC_STATS | STATX_BTIME, 0);
		if (ret) {
			dput(d);
			goto out;
		}
		delta_bind(info, child, d);
		node_paint_stat(info, child, &st);
		isolview_inode_sync(child);
		/* T0 冻结/显式 SET 不动（身份面④'「采集行值恒冻结」）；
		 * 骨架件（无伺服标签）走出生涂装（父类型继承）。
		 * backing 件 xattr 是 delta 域标签（mt_delta_file），另一层，
		 * 永不回填伺服面——此处原「出身即来源」覆盖是层级泄漏源。 */
		if (child->obj->label_src == ISO_LABEL_NONE)
			iso_label_birth(child, dirn, child->obj->inode);
		/* symlink target 身份恢复（readlink/get_link 同源伺服的源） */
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
	w->real_dir = dget(real_dir); /* queue owns a separate ref */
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

/* 锚下逐段补 rel（scope 后缀，绝对形如 "/data"）——A③ bootstrap：
 * 每段 parent ≥ 锚，逃逸守卫全程有效；不重建锚前缀链（前缀链是
 * 锚存在的必要条件，重走反而把守卫锚定问题踩成空串怪相）。 */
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

int delta_scan_root(struct isolview_backend *be)
{
	struct isolview_info *info = be->info;
	int ret;

	if (!be->delta_abs)
		return 0;
	/* 全路径键：scope 根缺则补建（键=delta_abs⊕scope） */
	ret = kern_path(be->delta_root_str, 0, &be->delta_root);
	if (ret == -ENOENT) {
		struct path anchor;

		/* A③：补建前先锚定 delta_abs（守卫契约全程成立），只补
		 * 锚后缀段；完成后登记真锚。delta_abs 缺失=配置错，响亮
		 * 失败（挂载契约件）。 */
		ret = kern_path(be->delta_abs, 0, &anchor);
		if (ret)
			return ret;
		ret = delta_mkdir_p_rel(&anchor, be->delta_abs,
					be->delta_root_str +
					strlen(be->delta_abs), info->cred);
		path_put(&anchor);
		if (ret)
			return ret;
		ret = kern_path(be->delta_root_str, 0, &be->delta_root);
	}
	if (ret)
		return ret;
	/* The backend owns the anchor even if scanning aborts. */
	return delta_scan_dir(info, be->root, be->delta_root.dentry);
}

/* ---------- 凭证口径（ovl 同型，copy_up.c override_creds） ----------
 * 既有件操作以挂载者凭证执行（真件属主不拦路）；新件创建走写者凭证
 * （真件属主+标签=写者，身份跨挂载持久——K2：出生涂装取真件 kstat）。
 * delta 目录管理仍与容器 uid 无关；视图身份面由 getattr 层画（④'）。
 * wrapper-split 保证 revert 不漏。 */
struct file *delta_open(struct isolview_info *info, struct iso_node *node,
			int flags, umode_t mode)
{
	struct file *f;

	if (delta_backed(node)) {
		/* 既有件：挂载者代开（真件属主不拦路，读写既有内容） */
		const struct cred *old = override_creds(info->cred);

		f = delta_open_impl(info, node, flags, mode);
		revert_creds(old);
	} else {
		/* 新件创建：写者凭证落真件（K2）——真件属主 + fscreate 标签
		 * = 写者，跨挂载出生涂装（扫描 kstat，node_paint_stat 出生
		 * 即定）取到正确身份与标签，重开权限不再被挂载者属主覆写
		 * （SharedPreferences 二次保存 EACCES 的根因）。对齐
		 * delta_materialize 的 current_cred 口径。 */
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

	if (!iso_backend(src)->delta_abs)
		return -ENODEV;
	ret = delta_child_node(src, &sp, &sd);
	if (ret)
		return ret;
	if (d_is_negative(sd)) {
		dput(sd);
		path_put(&sp);
		return -ENOENT;
	}
	ret = delta_child_node(dst, &dp, &dd);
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

/* O_TMPFILE：树内占位名 .tmpfile，背盘无名（VFS tmpfile 语义）。
 * 直打 vfs_tmpfile_open——零字符串路径解析，凭证走 info->cred（同 delta）。 */
int delta_tmpfile(struct isolview_info *info, struct iso_node *node,
		  umode_t mode)
{
	struct isolview_backend *be = iso_backend(node);
	struct iso_node *parent = node->parent ? node->parent->obj->home : NULL;
	struct dentry *pd;
	struct path pp;
	struct file *f;

	if (!be->delta_abs)
		return -ENODEV;
	if (!parent)
		return -ENOENT;
	/* 父应在扫描期已绑（delta_dget）；未绑 = 无背盘可建临时 */
	pd = delta_dget(parent->obj);
	if (!pd)
		return -ENOENT;
	pp.mnt = be->delta_root.mnt;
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
	/* 符号链=新建名恒走写者凭证（同 delta_open 新件口径，K2 同类） */
	return delta_symlink_impl(info, node, symname);
}

int delta_materialize(struct isolview_info *info, struct iso_node *node)
{
	const struct cred *old;
	int ret;

	/* 禁复活（#20）：GONE 僵尸绑定在伺服 fd，绝不物化重建（早检，
	 * 提交面由 delta_bind 拒 GONE 兜底——能力隔离双层） */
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
