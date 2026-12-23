// SPDX-License-Identifier: GPL-2.0
/*
 * IsolView: Android kernel-level filesystem view isolation
 * Copyright (C) 2026 BaoMaoCat
 *
 * SELinux labels for isolview.
 * security.selinux reads the captured node->obj->label. Under
 * fs_use_xattr the LSM uses it as the inode context. Include the
 * trailing NUL as on ext4/f2fs for inode_doinit_use_xattr.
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
 * Forward user.*, trusted.* and other security.* xattrs to delta.
 * For security.selinux, read node->obj->label. Writes update both
 * the persistent delta xattr and the label visible in the view.
 * VFS strips the prefix before dispatch. xattr_full_name restores it.
 */
/* Check a NUL-separated list for an exact name. */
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
	if (node->obj->fwd_state == FWD_ALIAS) {
		node = iso_alias_canon(iso_backend(node)->info, node);
		if (!node)
			return -ENODATA;
	}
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
	/* A GONE node retains its backing file for open descriptors.
	 * delta_dget keeps the dentry alive across vfs_getxattr. */
	if (!delta_bound(node))
		return -ENODATA;
	{
		struct isolview_info *info = inode->i_sb->s_fs_info;
		struct dentry *bd = delta_dget_face(node, dentry);
		const struct cred *old;

		if (!bd)
			return -ENODATA;
		old = override_creds(info->cred);
		ret = vfs_getxattr(&init_user_ns, bd, full, buffer, size);
		revert_creds(old);
		dput(bd);
		return ret;
	}
}

/* __vfs_removexattr calls set(NULL, 0, XATTR_REPLACE) for removal.
 * Treat setxattr as a write and copy up base files as in file.c. */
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
	if (node->obj->fwd_state == FWD_ALIAS) {
		node = iso_alias_canon(info, node);
		if (!node)
			return -ENODATA;
	}
	if (iso_readonly(node))
		return -EROFS;
	full = xattr_full_name(handler, name);

	/* Hold the fwd_get or delta_dget reference across vfs_*xattr. */
	if (node->obj->fwd_state == FWD_LIVE) {
		struct path fp;

		if (!fwd_get(node->obj, &fp))
			return -ENODATA;
		ret = mnt_want_write(fp.mnt);
		if (ret) {
			path_put(&fp);
			return ret;
		}
		if (!buffer)
			ret = vfs_removexattr(&init_user_ns, fp.dentry, full);
		else
			ret = vfs_setxattr(&init_user_ns, fp.dentry, full,
					   buffer, size, flags);
		mnt_drop_write(fp.mnt);
		path_put(&fp);
		return ret;
	}
	if (!iso_backend(node)->delta_abs)
		return -ENODEV;
	/* Use the retained binding even for a GONE node. Materialize
	 * only unbound files. Materialization also rejects GONE nodes. */
	if (!delta_bound(node)) {
		ret = delta_materialize(info, node);
		if (ret)
			return ret;
	}
	{
		struct vfsmount *dmnt = iso_backend(node)->delta_root.mnt;
		struct dentry *bd = delta_dget_face(node, dentry);

		if (!bd)
			return -ENODATA;
		ret = mnt_want_write(dmnt);
		if (ret) {
			dput(bd);
			return ret;
		}
		old = override_creds(info->cred);
		if (!buffer)
			ret = vfs_removexattr(&init_user_ns, bd, full);
		else
			ret = vfs_setxattr(&init_user_ns, bd, full,
					   buffer, size, flags);
		revert_creds(old);
		mnt_drop_write(dmnt);
		dput(bd);
	}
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

static enum iso_label_src iso_label_src_get(struct iso_object *obj)
{
	enum iso_label_src src;

	iso_bind_lock(obj);
	src = obj->label_src;
	iso_bind_unlock(obj);
	return src;
}

bool iso_label_has(struct iso_object *obj)
{
	bool has;

	iso_bind_lock(obj);
	has = obj->label != NULL;
	iso_bind_unlock(obj);
	return has;
}

char *iso_label_dup(struct iso_object *obj)
{
	size_t len;
	char *buf;

	for (;;) {
		iso_bind_lock(obj);
		if (!obj->label) {
			iso_bind_unlock(obj);
			return NULL;
		}
		len = strlen(obj->label) + 1;
		iso_bind_unlock(obj);

		buf = kmalloc(len, GFP_KERNEL);
		if (!buf)
			return NULL;

		iso_bind_lock(obj);
		if (!obj->label) {
			iso_bind_unlock(obj);
			kfree(buf);
			return NULL;
		}
		if (strlen(obj->label) + 1 <= len) {
			memcpy(buf, obj->label, strlen(obj->label) + 1);
			iso_bind_unlock(obj);
			return buf;
		}
		iso_bind_unlock(obj);
		kfree(buf);
	}
}

/* Consume a kmalloc string for the view label. Only SET may replace
 * an existing T0 or SET label. Other labels may be recomputed.
 * On rejection free owned and return false. NULL also returns false.
 * Never derive this label from the backing file's delta-domain xattr. */
bool iso_label_take(struct iso_node *node, char *owned,
		    enum iso_label_src src)
{
	struct iso_object *obj = node->obj;
	char *old;

	if (!owned)
		return false;
	iso_bind_lock(obj);
	if (src != ISO_LABEL_SET &&
	    (obj->label_src == ISO_LABEL_T0 ||
	     obj->label_src == ISO_LABEL_SET)) {
		iso_bind_unlock(obj);
		kfree(owned);
		return false;
	}
	old = obj->label;
	obj->label = owned;
	obj->label_src = src;
	iso_bind_unlock(obj);
	kfree(old);
	return true;
}

void iso_label_clear(struct iso_node *node)
{
	struct iso_object *obj = node->obj;
	char *old;

	iso_bind_lock(obj);
	old = obj->label;
	obj->label = NULL;
	obj->label_src = ISO_LABEL_NONE;
	iso_bind_unlock(obj);
	kfree(old);
}

/* Inherit the entire parent label, including categories. Children of
 * fuse directories keep the fuse type and those of app directories
 * inherit app_data_file with the same categories. Without a parent
 * label, use app_data_file with the writer's categories. node_paint_label
 * still calls init_security for the may_create and associate checks. */
void iso_label_birth(struct iso_node *node, struct iso_node *parent,
		     struct inode *inode)
{
	char *tctx = NULL, *nctx, *copy;
	u32 sid = 0, tlen = 0;
	const char *mls;
	int ncolon;

	nctx = parent ? iso_label_dup(parent->obj) : NULL;
	if (nctx) {
		if (!iso_label_take(node, nctx, ISO_LABEL_BIRTH))
			return;
		if (inode) {
			copy = iso_label_dup(node->obj);
			if (copy) {
				security_inode_setsecurity(inode, "selinux",
							   copy,
							   strlen(copy) + 1, 0);
				kfree(copy);
			}
		}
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
		security_release_secctx(tctx, tlen);
		return;
	}
	nctx = kasprintf(GFP_KERNEL, "u:object_r:app_data_file:%s", mls);
	security_release_secctx(tctx, tlen);
	if (!nctx)
		return;
	if (!iso_label_take(node, nctx, ISO_LABEL_BIRTH))
		return;
	if (inode) {
		copy = iso_label_dup(node->obj);
		if (copy) {
			security_inode_setsecurity(inode, "selinux", copy,
						   strlen(copy) + 1, 0);
			kfree(copy);
		}
	}
}

void node_paint_label(struct inode *inode, struct inode *dir,
		      struct iso_node *node, const struct qstr *name)
{
	int ret;

	if (iso_label_src_get(node->obj) != ISO_LABEL_NONE)
		return;
	if (delta_backed(node)) {
		/* iso_label_birth supplies the view label. init_security
		 * only handles the may_create and associate checks. */
		ret = security_inode_init_security(inode, dir, name,
						   isolview_initxattrs, node);
		if (ret && ret != -EOPNOTSUPP)
			pr_debug("isolview: init_security failed: %d\n", ret);
		iso_label_birth(node, iso_inode_node(dir), inode);
		return;
	}
	ret = security_inode_init_security(inode, dir, name,
					   isolview_initxattrs, node);
	if (ret && ret != -EOPNOTSUPP)
		pr_debug("isolview: init_security failed: %d\n", ret);
}

/* Live files on procfs or sysfs may use genfscon without an on-disk
 * xattr. Get the context from the LSM for both genfscon and xattr
 * labels and store it in node->obj->label. security_inode_getsecurity
 * takes the suffix "selinux" and includes the trailing NUL in its
 * result length. With alloc=true we take ownership of the buffer. */
void node_paint_label_live(struct iso_node *node, struct inode *src)
{
	void *ctx = NULL;
	int n;

	if (iso_label_src_get(node->obj) != ISO_LABEL_NONE)
		return;
	n = security_inode_getsecurity(&init_user_ns, src, "selinux",
				      &ctx, true);
	if (n > 0)
		iso_label_take(node, ctx, ISO_LABEL_LIVE);
	else
		kfree(ctx);
}

/* Like procfs task_to_inode, set both the xattr label and the inode
 * SID used by AVC from the task credentials at inode creation.
 * Each task has its own inode. Lookup hits leave it untouched.
 * Global objects keep their table labels. As on procfs, the inode
 * SID retains its initial value even if the task changes domains. */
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
	rcu_read_lock();
	t = find_task_by_vpid(node->obj->face_tgid);
	if (t && t->start_time == READ_ONCE(node->obj->face_start) &&
	    isolview_pid_visible(iso_backend(node)->info, t)) {
		cred = __task_cred(t);
		security_cred_getsecid(cred, &sid);
	}
	rcu_read_unlock();
	if (!sid)
		return;
	err = security_secid_to_secctx(sid, &ctx, &len);
	if (err < 0)
		return;
	if (!iso_label_take(node, kmemdup_nul(ctx, len, GFP_KERNEL),
			    ISO_LABEL_LIVE)) {
		security_release_secctx(ctx, len);
		return;
	}
	security_inode_setsecurity(node->obj->inode, "selinux", ctx, len, 0);
	security_release_secctx(ctx, len);
}

static int isolview_xattr_get(const struct xattr_handler *handler,
			      struct dentry *dentry, struct inode *inode,
			      const char *name, void *buffer, size_t size)
{
	struct iso_node *node = iso_inode_node(inode);
	size_t len;

	/*
	 * FWD_LIVE labels follow task domain changes (zygote to untrusted_app).
	 * The cached inode isec->sid used by AVC can be stale after first access.
	 * All 60 device samples of /proc/<pid> matched the current task context,
	 * so read the SID directly from the task.
	 *
	 * fwd_lookup records the owning task in fwd_pid at creation. No need
	 * to parse rel or access private procfs data via PROC_I.
	 */
	if (node && node->obj->fwd_state == FWD_LIVE && node->obj->fwd_pid) {
		struct task_struct *t;
		const struct cred *cred;
		u32 sid = 0;
		char *ctx = NULL;
		u32 len;
		pid_t pid;
		bool found = false;
		int err;

		if (strcmp(name, "selinux"))
			return isolview_xattr_get_delta(handler, dentry,
							inode, name,
							buffer, size);

		pid = READ_ONCE(node->obj->fwd_pid);
		if (!pid)
			return -ENODATA;
		rcu_read_lock();
		t = find_task_by_vpid(pid);
		if (t && t->start_time == READ_ONCE(node->obj->face_start) &&
		    isolview_pid_visible(iso_backend(node)->info, t)) {
			cred = __task_cred(t);
			security_cred_getsecid(cred, &sid);
			found = true;
		}
		rcu_read_unlock();
		if (!found || !sid)
			return -ENODATA;
		err = security_secid_to_secctx(sid, &ctx, &len);
		if (err < 0)
			return -ENODATA;
		if (buffer) {
			if (size < len) {
				security_release_secctx(ctx, len);
				return -ERANGE;
			}
			memcpy(buffer, ctx, len);
		}
		security_release_secctx(ctx, len);
		return len;
	}


	if (!node)
		return -ENODATA;
	if (node->obj->fwd_state == FWD_ALIAS) {
		node = iso_alias_canon(iso_backend(node)->info, node);
		if (!node)
			return -ENODATA;
	}
	/* Forward other security.* attributes, including capability. */
	if (strcmp(name, "selinux"))
		return isolview_xattr_get_delta(handler, dentry, inode, name,
						buffer, size);
	iso_bind_lock(node->obj);
	if (!node->obj->label) {
		iso_bind_unlock(node->obj);
		return -ENODATA;
	}
	len = strlen(node->obj->label) + 1;
	if (buffer) {
		if (size < len) {
			iso_bind_unlock(node->obj);
			return -ERANGE;
		}
		memcpy(buffer, node->obj->label, len);
	}
	iso_bind_unlock(node->obj);
	return (int)len;
}

/* Never overwrite the backing file's security.selinux (which identifies
 * mt_delta_file). For security.selinux update only the in-memory view label.
 * For other security.* attributes forward to delta. After handler->set
 * succeeds, VFS calls security_inode_post_setxattr to update the SID. */
static int isolview_xattr_set_security(const struct xattr_handler *handler,
				       struct user_namespace *mnt_userns,
				       struct dentry *dentry, struct inode *inode,
				       const char *name, const void *buffer,
				       size_t size, int flags)
{
	struct iso_node *node = iso_inode_node(inode);

	if (!node)
		return -ENODATA;
	if (node->obj->fwd_state == FWD_ALIAS) {
		node = iso_alias_canon(iso_backend(node)->info, node);
		if (!node)
			return -ENODATA;
	}
	if (!strcmp(name, "selinux")) {
		if (iso_readonly(node))
			return -EROFS;
		if (!buffer)
			iso_label_clear(node);
		else if (!iso_label_take(node, kstrndup(buffer, size, GFP_KERNEL),
					ISO_LABEL_SET))
			return -ENOMEM;
		return 0;
	}
	return isolview_xattr_set_delta(handler, mnt_userns, dentry, inode,
					name, buffer, size, flags);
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

/* List delta xattrs plus security.selinux if a label exists. */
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
	if (node->obj->fwd_state == FWD_ALIAS) {
		node = iso_alias_canon(iso_backend(node)->info, node);
		if (!node)
			return 0;
	}

	/* For live files, fall back to SELinux alone if listing is unsupported. */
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
		struct isolview_info *info = dentry->d_sb->s_fs_info;
		struct dentry *dd = delta_dget_face(node, dentry);
		const struct cred *old;

		if (!dd)
			return 0;
		old = override_creds(info->cred);
		dlen = vfs_listxattr(dd, NULL, 0);
		if (dlen < 0) {
			revert_creds(old);
			dput(dd);
			return dlen;
		}
		if (dlen) {
			dbuf = kmalloc(dlen, GFP_KERNEL);
			if (!dbuf) {
				revert_creds(old);
				dput(dd);
				return -ENOMEM;
			}
			dlen = vfs_listxattr(dd, dbuf, dlen);
			revert_creds(old);
			dput(dd);
			if (dlen < 0) {
				kfree(dbuf);
				return dlen;
			}
		} else {
			revert_creds(old);
			dput(dd);
		}
	}

	if (iso_label_has(node->obj) &&
	    !xattr_list_has(dbuf, dlen, selinux_name))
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
