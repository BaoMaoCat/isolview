// SPDX-License-Identifier: GPL-2.0
/*
 * isolview xattr: SELinux 标签通道（任务书 §1.6 R2）。
 * security.selinux 读 node->obj->label（采集值）；配合 S16 注入的
 * fs_use_xattr behaviour，LSM 以此为 inode 上下文。值含尾 NUL
 * （与 ext4/f2fs 盘上约定一致，inode_doinit_use_xattr 直接解析）。
 */
#include <linux/fs.h>
#include <linux/security.h>
#include <linux/xattr.h>
#include <linux/string.h>
#include <linux/user_namespace.h>
#include <linux/sched.h>
#include <linux/cred.h>
#include <linux/security.h>

#include "isolview.h"

/*
 * 通用 xattr 命名空间（user/trusted + security 非 selinux）：代理到 delta 件
 * （真 fs xattr）。security.selinux 是唯一特例——读走 node->obj->label，
 * 写落 delta xattr 并同步 label（视图即时 + 持久化）。
 * VFS 调 handler 时已剥 prefix；内核 xattr_full_name() 回溯返回全名。
 */
/* NUL 分隔名列表是否含 name */
static bool xattr_list_has(const char *list, size_t len, const char *name)
{
	size_t nlen = strlen(name) + 1;
	size_t off = 0;

	if (!list)
		return false;
	while (off + nlen <= len) {
		if (!memcmp(list + off, name, nlen))
			return true;
		off += strlen(list + off) + 1;
	}
	return false;
}

static int isolview_xattr_get_delta(const struct xattr_handler *handler,
				    struct dentry *dentry, struct inode *inode,
				    const char *name, void *buffer, size_t size)
{
	struct iso_node *node = iso_inode_node(inode);
	const char *full;
	int ret;

	if (!node)
		return -ENODATA;
	full = xattr_full_name(handler, name);
	if (node->obj->fwd_state == FWD_LIVE) {
		struct path fp;

		if (!fwd_get(node->obj, &fp))
			return -ENODATA;
		ret = vfs_getxattr(&init_user_ns, fp.dentry, full,
				   buffer, size);
		path_put(&fp);
		return ret;
	}
	/* 绑定伺服（#20）：GONE 僵尸经保留绑定取真件 xattr。
	 * delta_dget 持引用采样（A）：vfs_getxattr 期间绑定稳。 */
	if (!delta_bound(node))
		return -ENODATA;
	{
		struct dentry *bd = delta_dget_face(node, dentry);

		if (!bd)
			return -ENODATA;
		ret = vfs_getxattr(&init_user_ns, bd, full, buffer, size);
		dput(bd);
		return ret;
	}
}

/* set(NULL,0,XATTR_REPLACE) 承接 remove（fs/xattr.c __vfs_removexattr）。
 * base 件 copy_up 后写——setxattr 是写非删，与 file.c 写路径同径。 */
static int isolview_xattr_set_delta(const struct xattr_handler *handler,
				    struct user_namespace *mnt_userns,
				    struct dentry *dentry, struct inode *inode,
				    const char *name, const void *buffer,
				    size_t size, int flags)
{
	struct iso_node *node = iso_inode_node(inode);
	struct isolview_info *info = inode->i_sb->s_fs_info;
	const char *full;
	const struct cred *old;
	int ret;

	if (!node)
		return -ENODATA;
	full = xattr_full_name(handler, name);

	/* 持引用采样（A）：fwd_get/delta_dget 覆盖 vfs_*xattr 全程 */
	if (node->obj->fwd_state == FWD_LIVE) {
		struct path fp;

		if (!fwd_get(node->obj, &fp))
			return -ENODATA;
		if (!buffer)
			ret = vfs_removexattr(&init_user_ns, fp.dentry, full);
		else
			ret = vfs_setxattr(&init_user_ns, fp.dentry, full,
					   buffer, size, flags);
		path_put(&fp);
		return ret;
	}
	if (!info->delta_abs)
		return -ENODEV;
	/* 绑定优先伺服（#20）：GONE 僵尸经保留绑定直改真件；
	 * 未绑定才物化（物化点拒 GONE——禁复活双保险） */
	if (!delta_bound(node)) {
		ret = delta_materialize(info, node);
		if (ret)
			return ret;
	}
	old = override_creds(info->cred);
	{
		struct dentry *bd = delta_dget_face(node, dentry);

		if (!bd) {
			revert_creds(old);
			return -ENODATA;
		}
		if (!buffer)
			ret = vfs_removexattr(&init_user_ns, bd, full);
		else
			ret = vfs_setxattr(&init_user_ns, bd, full,
					   buffer, size, flags);
		dput(bd);
	}
	revert_creds(old);
	return ret;
}

static int isolview_initxattrs(struct inode *inode, const struct xattr *xattrs,
			       void *fs_data)
{
	struct iso_node *node = fs_data;
	const struct xattr *x;

	for (x = xattrs; x->name; x++) {
		if (!strcmp(x->name, XATTR_NAME_SELINUX) && !node->obj->label)
			node->obj->label = kstrndup(x->value, x->value_len,
					       GFP_KERNEL);
	}
	return 0;
}

/* 新建件标签 = 策略 type_transition（security_inode_init_security，
 * 与 ext4/f2fs create 同一官方缝隙；may_create 的 associate 判定同源） */
/* delta 出生件唯一真相：type=app_data_file（策略常量）× category=任务 MLS。
 * 不走 face_born 口径（那是 task domain，proc face 用）；不走 type_transition
 * （parent SID 链已坏，init_security 产出不可信——15 字节笔误时代的遗产）。
 * init_security 仍跑：只为 may_create/associate 官方缝隙；label 以本函数为准。
 * 任务 ctx 格式：user:role:type:mls，mls=s0[:cats]（第 4 段起）。 */
static int paint_delta_birth(struct inode *inode, struct iso_node *node)
{
	char *tctx = NULL, *nctx;
	u32 sid = 0, tlen = 0;
	const char *mls;
	int ncolon;

	security_cred_getsecid(current_cred(), &sid);
	if (!sid)
		return -EINVAL;
	if (security_secid_to_secctx(sid, &tctx, &tlen) < 0 || !tctx)
		return -EINVAL;
	mls = tctx;
	for (ncolon = 0; *mls && ncolon < 3; mls++) {
		if (*mls == ':')
			ncolon++;
	}
	if (ncolon < 3) {
		kfree(tctx);
		return -EINVAL;
	}
	nctx = kasprintf(GFP_KERNEL, "u:object_r:app_data_file:%s", mls);
	kfree(tctx);
	if (!nctx)
		return -ENOMEM;
	kfree(node->obj->label);
	node->obj->label = nctx;
	security_inode_setsecurity(inode, "selinux", nctx, strlen(nctx) + 1, 0);
	return 0;
}

void node_paint_label(struct inode *inode, struct inode *dir,
		      struct iso_node *node, const struct qstr *name)
{
	if (node->obj->label)
		return;
	if (delta_backed(node)) {
		/* 唯一真相=paint_delta_birth；init_security 仅 associate 缝隙 */
		security_inode_init_security(inode, dir, name,
					     isolview_initxattrs, node);
		paint_delta_birth(inode, node);
		return;
	}
	security_inode_init_security(inode, dir, name,
				     isolview_initxattrs, node);
}

/* 活体件标签：真 fs 可能走 genfscon（proc/sysfs 不落盘 xattr），
 * fs 层 vfs_getxattr 取不到；统一取 LSM 在核 SID 上下文（genfscon 与
 * xattr 两路通吃），落进 node->obj->label 走既有 xattr 通道。
 * security_inode_getsecurity 的 name 是后缀 "selinux"（非全名），
 * 返回长度含尾 NUL，alloc=true 时 *buffer 为 kmalloc 串——直接接管。 */
void node_paint_label_live(struct iso_node *node, struct inode *src)
{
	void *ctx = NULL;
	int n;

	if (node->obj->label)
		return;
	n = security_inode_getsecurity(&init_user_ns, src, "selinux",
				      &ctx, true);
	if (n > 0)
		node->obj->label = ctx;
	else
		kfree(ctx);
}

/* D4 face 变体出生口（procfs task_to_inode 同构）：任务 cred SID 同时
 * 进 label（xattr 显示面）与 inode SID（AVC 面）——每任务独立 inode，
 * 建即定、运行期零写（A① 的 lookup-hit 刷退役到此）。全局件不经此路
 * （行标签保持=真机同貌 #9）。已知限与 procfs 同款：任务域变后 inode
 * SID 保持出生值（procfs 亦在 inode 创建期定格）。 */
void isolview_face_born(struct iso_node *node)
{
	struct task_struct *t;
	const struct cred *cred;
	u32 sid = 0;
	char *ctx = NULL;
	u32 len = 0;
	int err;

	if (!node || !node->obj || !node->obj->inode || !node->obj->face_tgid)
		return;
	t = find_task_by_vpid(node->obj->face_tgid);
	if (!t)
		return;
	get_task_struct(t);
	rcu_read_lock();
	cred = __task_cred(t);
	security_cred_getsecid(cred, &sid);
	rcu_read_unlock();
	put_task_struct(t);
	if (!sid)
		return;
	err = security_secid_to_secctx(sid, &ctx, &len);
	if (err < 0) {
		kfree(ctx);
		return;
	}
	kfree(node->obj->label);
	node->obj->label = kmemdup_nul(ctx, len, GFP_KERNEL);
	security_inode_setsecurity(node->obj->inode, "selinux", ctx, len, 0);
	kfree(ctx);
}

static int isolview_xattr_get(const struct xattr_handler *handler,
			      struct dentry *dentry, struct inode *inode,
			      const char *name, void *buffer, size_t size)
{
	struct iso_node *node = iso_inode_node(inode);
	size_t len;

	/*
	 * FWD_LIVE：标签随进程域变（zygote -> untrusted_app）。inode 的
	 * isec->sid 在首次访问时定格，此后陈旧——AVC 读的正是它。真机上
	 * /proc/<pid> 目录标签全程等于任务当前上下文（实测 60 采样无一
	 * 例外），故从 task 取实时 SID，不经 inode 缓存。
	 *
	 * 所属任务由 fwd_lookup 创建时定（fwd_pid），查询侧不解析 rel；
	 * 不碰 procfs 私有结构（PROC_I）。
	 */
	if (node && node->obj->fwd_state == FWD_LIVE && node->obj->fwd_pid) {
		struct task_struct *t;
		const struct cred *cred;
		u32 sid;
		char *ctx = NULL;
		u32 len;
		pid_t pid;
		int err;

		if (strcmp(name, "selinux"))
			return isolview_xattr_get_delta(handler, dentry,
							inode, name,
							buffer, size);

		if (!node->obj->fwd_pid)
			return -ENODATA;
		pid = node->obj->fwd_pid;
		t = find_task_by_vpid(pid);
		if (!t)
			return -ENODATA;
		get_task_struct(t);
		rcu_read_lock();
		cred = __task_cred(t);
		security_cred_getsecid(cred, &sid);
		rcu_read_unlock();
		err = security_secid_to_secctx(sid, &ctx, &len);
		put_task_struct(t);
		if (err < 0) {
			kfree(ctx);
			return -ENODATA;
		}
		if (buffer) {
			if (size < len) {
				kfree(ctx);
				return -ERANGE;
			}
			memcpy(buffer, ctx, len);
		}
		kfree(ctx);
		return len;
	}


	if (!node)
		return -ENODATA;
	/* 非 selinux 的 security.*（capability 等）：代理 delta 件 */
	if (strcmp(name, "selinux"))
		return isolview_xattr_get_delta(handler, dentry, inode, name,
						buffer, size);
	if (!node->obj->label)
		return -ENODATA;
	len = strlen(node->obj->label) + 1;
	if (buffer) {
		if (size < len)
			return -ERANGE;
		memcpy(buffer, node->obj->label, len);
	}
	return (int)len;
}

/* security.* 写：先落 delta 件，security.selinux 再同步 node->obj->label。
 * LSM 的 in-kernel SID 由 VFS 在 handler->set 成功后自动调
 * security_inode_post_setxattr 承接，此处不调 security_inode_setsecurity
 * （那才是递归源）。 */
static int isolview_xattr_set_security(const struct xattr_handler *handler,
				       struct user_namespace *mnt_userns,
				       struct dentry *dentry, struct inode *inode,
				       const char *name, const void *buffer,
				       size_t size, int flags)
{
	struct iso_node *node = iso_inode_node(inode);
	int ret;

	ret = isolview_xattr_set_delta(handler, mnt_userns, dentry, inode,
				       name, buffer, size, flags);
	if (ret)
		return ret;
	if (!node || strcmp(name, "selinux"))
		return 0;
	if (!buffer) {
		kfree(node->obj->label);
		node->obj->label = NULL;
	} else {
		char *nl = kstrndup(buffer, size, GFP_KERNEL);

		if (!nl)
			return -ENOMEM;
		kfree(node->obj->label);
		node->obj->label = nl;
	}
	return 0;
}

static const struct xattr_handler isolview_xattr_handler = {
	.prefix = XATTR_SECURITY_PREFIX,
	.get = isolview_xattr_get,
	.set = isolview_xattr_set_security,
};

static const struct xattr_handler isolview_user_xattr_handler = {
	.prefix = XATTR_USER_PREFIX,
	.get = isolview_xattr_get_delta,
	.set = isolview_xattr_set_delta,
};

static const struct xattr_handler isolview_trusted_xattr_handler = {
	.prefix = XATTR_TRUSTED_PREFIX,
	.get = isolview_xattr_get_delta,
	.set = isolview_xattr_set_delta,
};

const struct xattr_handler *isolview_xattr_handlers[] = {
	&isolview_xattr_handler,
	&isolview_user_xattr_handler,
	&isolview_trusted_xattr_handler,
	NULL,
};

/* i_op->listxattr：delta 件 xattr 列表 ∪ security.selinux（label 非空时） */
ssize_t isolview_listxattr(struct dentry *dentry, char *buf, size_t size)
{
	struct inode *inode = d_inode(dentry);
	struct iso_node *node = iso_inode_node(inode);
	static const char selinux_name[] = XATTR_NAME_SELINUX;
	const size_t slen = sizeof(selinux_name);
	char *dbuf = NULL;
	ssize_t dlen = 0, total;
	bool has_selinux = false;

	if (!node)
		return 0;

	/* FWD_LIVE：委托真 fs；不支持时退化为 selinux 单列（与 get 同源） */
	if (node->obj->fwd_state == FWD_LIVE) {
		struct path fp;

		if (!fwd_get(node->obj, &fp))
			return 0;
		dlen = vfs_listxattr(fp.dentry, buf, size);
		path_put(&fp);
		if (dlen >= 0)
			return dlen;
		if (buf) {
			if (size < slen)
				return -ERANGE;
			memcpy(buf, selinux_name, slen);
		}
		return slen;
	}

	if (delta_backed(node)) {
		struct dentry *dd = delta_dget_face(node, dentry);

		if (!dd)
			return 0;
		dlen = vfs_listxattr(dd, NULL, 0);
		if (dlen < 0) {
			dput(dd);
			return dlen;
		}
		if (dlen) {
			dbuf = kmalloc(dlen, GFP_KERNEL);
			if (!dbuf) {
				dput(dd);
				return -ENOMEM;
			}
			dlen = vfs_listxattr(dd, dbuf, dlen);
			dput(dd);
			if (dlen < 0) {
				kfree(dbuf);
				return dlen;
			}
		} else {
			dput(dd);
		}
	}

	if (node->obj->label && !xattr_list_has(dbuf, dlen, selinux_name))
		has_selinux = true;

	total = (has_selinux ? slen : 0) + dlen;
	if (buf) {
		if (size < total) {
			kfree(dbuf);
			return -ERANGE;
		}
		if (has_selinux) {
			memcpy(buf, selinux_name, slen);
			buf += slen;
		}
		if (dlen)
			memcpy(buf, dbuf, dlen);
	}
	kfree(dbuf);
	return total;
}
