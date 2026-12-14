// SPDX-License-Identifier: GPL-2.0
/*
 * IsolView: Android kernel-level filesystem view isolation
 * Copyright (C) 2026 BaoMaoCat
 *
 * isolview 的 SELinux 扩展属性。
 * security.selinux 读取 node->obj->label。在 fs_use_xattr 模式下，
 * LSM 使用该值初始化 inode 安全上下文。标签包含末尾 NUL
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
 * 将 user、trusted 和非 SELinux 的 security 属性转发到增量层。
 * security.selinux 从对象标签读取，写入增量层后同步对象标签。
 * VFS 已移除命名空间前缀，xattr_full_name() 可还原完整名称。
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
	/*
	 * GONE 节点仍可通过保留的绑定读取属性。
	 * delta_dget 持有引用，直到 vfs_getxattr 完成。
	 */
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

/*
 * __vfs_removexattr 通过 set(NULL, 0, XATTR_REPLACE) 删除属性。
 * 基础层文件须先复制到增量层，再修改属性。
 */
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

	/* 在 vfs_*xattr 调用期间持有 fwd_get 或 delta_dget 返回的引用。 */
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
	/*
	 * 优先使用已有绑定，包括 GONE 节点。
	 * 仅在缺少绑定时物化，物化操作会拒绝 GONE 节点。
	 */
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
		if (!strcmp(x->name, XATTR_NAME_SELINUX))
			iso_label_take(node,
				       kstrndup(x->value, x->value_len,
						GFP_KERNEL),
				       ISO_LABEL_BIRTH);
	}
	return 0;
}

/*
 * 接管由 kmalloc 分配的 owned，拒绝时释放并返回 false。
 * 仅显式设置的标签可以替换采集或显式设置的标签。
 * 增量层文件自身的标签不作为视图标签来源。
 */
bool iso_label_take(struct iso_node *node, char *owned,
		    enum iso_label_src src)
{
	if (!owned)
		return false;
	if (src != ISO_LABEL_SET &&
	    (node->obj->label_src == ISO_LABEL_T0 ||
	     node->obj->label_src == ISO_LABEL_SET)) {
		kfree(owned);
		return false;
	}
	kfree(node->obj->label);
	node->obj->label = owned;
	node->obj->label_src = src;
	return true;
}

void iso_label_clear(struct iso_node *node)
{
	kfree(node->obj->label);
	node->obj->label = NULL;
	node->obj->label_src = ISO_LABEL_NONE;
}

/*
 * 新节点继承父节点的完整标签。父节点无标签时，
 * 使用 app_data_file 类型和创建者上下文中的 MLS 字段。
 */
void iso_label_birth(struct iso_node *node, struct iso_node *parent,
		     struct inode *inode)
{
	char *tctx = NULL, *nctx;
	u32 sid = 0, tlen = 0;
	const char *mls;
	int ncolon;

	if (parent && parent->obj->label) {
		nctx = kstrdup(parent->obj->label, GFP_KERNEL);
		if (!nctx)
			return;
		if (!iso_label_take(node, nctx, ISO_LABEL_BIRTH))
			return;
		if (inode)
			security_inode_setsecurity(inode, "selinux", nctx,
						  strlen(nctx) + 1, 0);
		return;
	}
	security_cred_getsecid(current_cred(), &sid);
	if (!sid)
		return;
	if (security_secid_to_secctx(sid, &tctx, &tlen) < 0 || !tctx)
		return;
	mls = tctx;
	for (ncolon = 0; *mls && ncolon < 3; mls++) {
		if (*mls == ':')
			ncolon++;
	}
	if (ncolon < 3) {
		kfree(tctx);
		return;
	}
	nctx = kasprintf(GFP_KERNEL, "u:object_r:app_data_file:%s", mls);
	kfree(tctx);
	if (!nctx)
		return;
	if (!iso_label_take(node, nctx, ISO_LABEL_BIRTH))
		return;
	if (inode)
		security_inode_setsecurity(inode, "selinux", nctx,
					  strlen(nctx) + 1, 0);
}

void node_paint_label(struct inode *inode, struct inode *dir,
		      struct iso_node *node, const struct qstr *name)
{
	if (node->obj->label_src != ISO_LABEL_NONE)
		return;
	if (delta_backed(node)) {
		/* 先执行 LSM 初始化，由 iso_label_birth 确定视图标签。 */
		security_inode_init_security(inode, dir, name,
					     isolview_initxattrs, node);
		iso_label_birth(node, iso_inode_node(dir), inode);
		return;
	}
	security_inode_init_security(inode, dir, name,
				     isolview_initxattrs, node);
}

/*
 * 通过 LSM 读取底层标签，兼容使用 genfscon 的 procfs 和 sysfs。
 * security_inode_getsecurity 使用后缀 "selinux"，返回长度含末尾 NUL。
 * alloc=true 时由调用方接管返回的缓冲区。
 */
void node_paint_label_live(struct iso_node *node, struct inode *src)
{
	void *ctx = NULL;
	int n;

	if (node->obj->label_src != ISO_LABEL_NONE)
		return;
	n = security_inode_getsecurity(&init_user_ns, src, "selinux",
				      &ctx, true);
	if (n > 0)
		iso_label_take(node, ctx, ISO_LABEL_LIVE);
	else
		kfree(ctx);
}

/*
 * 每个任务的独立 inode 在创建时用任务 SID 初始化标签和 inode 安全上下文。
 * 任务切换安全域后，该 inode 的 SID 仍保留创建时的值。全局节点使用采集标签。
 */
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
	if (!iso_label_take(node, kmemdup_nul(ctx, len, GFP_KERNEL),
			    ISO_LABEL_LIVE)) {
		kfree(ctx);
		return;
	}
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
	 * FWD_LIVE 标签应反映进程当前安全域。inode 缓存的 SID 可能已过期，
	 * 因此通过查找时保存的 fwd_pid 获取任务的当前 SID，无需访问 procfs 私有结构。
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
	/* 其他 security 属性由增量层处理。 */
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

/*
 * 先写入增量层，再为 security.selinux 同步对象标签。
 * VFS 在写入成功后调用 security_inode_post_setxattr 更新 SID，
 * 此处不再调用 security_inode_setsecurity，以免递归。
 */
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
	if (!buffer)
		iso_label_clear(node);
	else if (!iso_label_take(node, kstrndup(buffer, size, GFP_KERNEL),
				ISO_LABEL_SET))
		return -ENOMEM;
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

/* 列出增量层扩展属性，存在视图标签时补充 security.selinux。 */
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

	/* 优先查询底层文件系统，不支持时仅返回可用的 SELinux 标签。 */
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
