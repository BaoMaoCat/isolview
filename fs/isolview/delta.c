// SPDX-License-Identifier: GPL-2.0
/*
 * IsolView: Android kernel-level filesystem view isolation
 * Copyright (C) 2026 BaoMaoCat
 *
 * isolview delta (V2): per-container writable layer = REAL directory
 * tree (like an overlayfs upper layer). Link unnamed files into place
 * with vfs_link for sparse materialization.
 *
 * Allocate path buffers on the heap to stay within FRAME_WARN (2048).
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

/* Resolve delta paths relative to an explicit anchor.
 * Every result must be reachable from the anchor. A stale alias symlink
 * can take the walk outside the delta tree. Binding that result would
 * let later fast-path accesses reach the host directly.
 * Require each caller to supply the anchor: be->delta_root.dentry at
 * runtime, or the dentry for delta_abs during bootstrap.
 * Check dentry ancestry rather than mount topology. Production paths
 * pass through recursive bind mounts and mount --move, so the vfsmount
 * can differ from the delta_root.mnt saved by fill_super even though
 * the dentry tree is the same. is_subdir tolerates these bind mounts
 * while rejecting symlinks that resolve outside the anchor.
 * Return -EACCES on escape. Never fall back to the host file. */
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

/* Lookup, tmpfile and mkdir require a directory as the parent.
 * kern_path without LOOKUP_FOLLOW can return a final symlink.
 * Using it as a parent would make __lookup_slow call a NULL
 * i_op->lookup. delta_kern_path rejects intermediate symlinks
 * that escape the tree. Reject non-directory final components here. */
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
		/* Detached nodes (face variants with no parent) have no
		 * relative delta path. Falling back to the delta root
		 * would open a directory fd and cause EISDIR. */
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

	iso_might_sleep();
	/* Reuse a live binding instead of walking the path. Drop the
	 * delta_dget reference once dentry_open holds its own. Switch to
	 * info->cred only when opening an already-bound delta file; new file
	 * creation preserves the writer's ownership and fscreate label. */
	if (delta_backed(node)) {
		struct dentry *bd = delta_dget(node->obj);

		if (bd) {
			struct path p = {
				.mnt = be->delta_root.mnt,
				.dentry = bd,
			};
			const struct cred *old = override_creds(info->cred);
			/* Strip creation/O_TMPFILE flags so post-tmpfile
			 * finish_open_simple() opens the regular file cleanly. */
			int dflags = (flags & ~(O_TMPFILE | O_DIRECTORY |
						O_CREAT | O_EXCL)) | O_NOATIME;
			struct file *df = dentry_open(&p, dflags, info->cred);

			revert_creds(old);
			dput(bd);
			return df;
		}
	}
	path = iso_node_rel_dup(node);
	if (!path)
		return ERR_PTR(-ENOMEM);
	f = delta_filp_open(&be->delta_root, be->delta_root_str,
			    path, flags, mode);
	kfree(path);
	if (!IS_ERR(f)) {
		f->f_flags |= O_NOATIME;	/* Preserve atime after access checks. */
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
	/* lookup_one_len requires the parent inode lock. */
	inode_lock(pp.dentry->d_inode);
	d = lookup_one_len(slash + 1, pp.dentry, strlen(slash + 1));
	inode_unlock(pp.dentry->d_inode);
	kfree(path);	/* Keep path alive until done with the name after slash. */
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
			  umode_t mode,
			  const struct cred *mounter_cred)
{
	const struct cred *old = NULL;
	char *parent;
	struct path pp;
	struct dentry *nd;
	const char *leaf;
	char *slash;
	int ret;

	leaf = strrchr(abspath, '/');
	if (!leaf)
		return -EINVAL;
	parent = kstrdup(abspath, GFP_KERNEL);
	if (!parent)
		return -ENOMEM;
	slash = parent + (leaf - abspath);
	/* For a single-component absolute path such as "/x", the parent
	 * is "/". Passing an empty string instead leaves lookup undefined
	 * and produces an empty path in containment diagnostics. */
	if (slash == parent)
		*(slash + 1) = '\0';
	else
		*slash = '\0';
	ret = delta_kern_path_dir(root, root_abs, parent, &pp);
	if (ret) {
		kfree(parent);
		return ret;
	}
	ret = mnt_want_write(pp.mnt);
	if (ret) {
		kfree(parent);
		path_put(&pp);
		return ret;
	}
	inode_lock(pp.dentry->d_inode);
	/* Create shared ancestors under mounter credentials (info->cred),
	 * like overlayfs creator_cred. UID 0 in the mount domain avoids
	 * SELinux denials for u:r:kernel:s0 on mt_delta_file under init_cred.
	 * Root ownership prevents the first writer from locking out peers
	 * with chmod. The sticky bit restricts deletion by other apps.
	 * Restore 01777 after mkdir since umask 0077 would leave 01700.
	 * Leave existing paths and caller-owned 0755 leaves alone. */
	if (plumbing && mounter_cred)
		old = override_creds(mounter_cred);
	nd = lookup_one_len(leaf + 1, pp.dentry, strlen(leaf + 1));
	kfree(parent);	/* d_alloc has copied the name by now. */
	if (IS_ERR(nd)) {
		ret = PTR_ERR(nd);
	} else {
		ret = vfs_mkdir(&init_user_ns, pp.dentry->d_inode, nd,
				plumbing ? 01777 : (mode & 0777));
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
	mnt_drop_write(pp.mnt);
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
 * @self=false: prepare ancestors only for file copy-up
 * @self=true:  include @node itself for mkdir
 */
static int delta_mkdir_p_impl(struct isolview_info *info, struct iso_node *node,
			      bool self, umode_t mode)
{
	struct isolview_backend *be = iso_backend(node);
	char local[128];
	char *acc, *work, *rel, *heap = NULL;
	int n, ret = 0;

	if (!be->delta_abs)
		return -ENODEV;
	if (!node->parent && !self)
		return 0;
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
					     !self || cut, mode, info->cred);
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

/* Build the relative path on demand for the four delta_child callers. */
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
	/* Update state here as part of deletion. */
	struct path pp;
	struct dentry *d;
	int ret;

	if (!iso_backend(node)->delta_abs)
		return -ENODEV;
	ret = delta_child_node(node, &pp, &d);
	if (ret)
		return ret;
	ret = mnt_want_write(pp.mnt);
	if (ret) {
		dput(d);
		path_put(&pp);
		return ret;
	}
	inode_lock(pp.dentry->d_inode);
	if (d->d_parent != pp.dentry || d_is_negative(d))
		ret = -ENOENT;
	else
		ret = vfs_unlink(&init_user_ns, pp.dentry->d_inode, d, NULL);
	inode_unlock(pp.dentry->d_inode);
	mnt_drop_write(pp.mnt);
	dput(d);
	path_put(&pp);
	if (!ret)
		iso_name_dead(node, true);	/* Retain the last name for reuse. */
	return ret;
}

/* Remove the delta directory. vfs_rmdir returns ENOTEMPTY if needed. */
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
	ret = mnt_want_write(pp.mnt);
	if (ret) {
		dput(d);
		path_put(&pp);
		return ret;
	}
	inode_lock(pp.dentry->d_inode);
	if (d->d_parent != pp.dentry || d_is_negative(d))
		ret = -ENOENT;
	else
		ret = vfs_rmdir(&init_user_ns, pp.dentry->d_inode, d);
	inode_unlock(pp.dentry->d_inode);
	mnt_drop_write(pp.mnt);
	dput(d);
	path_put(&pp);
	if (!ret)
		iso_name_dead(node, true);
	return ret;
}

/* Create and bind a delta symlink. Refresh sets S_IFLNK and the caller
 * stores the link target in node->obj->target. */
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
	ret = mnt_want_write(pp.mnt);
	if (ret) {
		dput(d);
		path_put(&pp);
		return ret;
	}
	inode_lock(pp.dentry->d_inode);
	if (d->d_parent != pp.dentry)
		ret = -ENOENT;
	else if (d_is_negative(d))
		ret = vfs_symlink(&init_user_ns, pp.dentry->d_inode, d, symname);
	else
		ret = -EEXIST;
	inode_unlock(pp.dentry->d_inode);
	mnt_drop_write(pp.mnt);
	if (!ret) {
		delta_bind_revive(info, node, d); /* Bind takes a reference. */
		delta_refresh(info, node);
	}
	dput(d);
	path_put(&pp);
	return ret;
}

/*
 * Materialize metadata-only entries (nid == 0) as sparse files of the
 * captured size without copying data. Content copy-up is disabled.
 * Link the unnamed O_TMPFILE directly into place with vfs_link.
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

	/* Content-bearing base files are read-only, even for root.
	 * In the tested data.mnt and root.mnt tables, no T0 entry had
	 * both uid 10025 and nid > 0. Only root and test tools reached
	 * this point past may_open in that setup. Reject copy-up after
	 * permission checks but before copying any data. The old copy
	 * loop below is retained for testing. */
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

	/* For a metadata-only T0 entry (nid == 0), extend the unnamed
	 * file to its captured size without copying unreadable data.
	 * Holes read as zeros. This preserves the reported size and
	 * normal POSIX size semantics for partial writes and appends. */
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
	/* Absolute parent path for the unnamed O_TMPFILE. */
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

	/* vfs_prepare_mode takes the type bits from mode. Without S_IFREG,
	 * shmem skips f_op setup and open fails with -ENXIO. */
	out = vfs_tmpfile_open(&init_user_ns, &ppp,
			       S_IFREG | (node->obj->mode & 0777),
			       O_WRONLY, current_cred());
	if (IS_ERR(out)) {
		ret = PTR_ERR(out);
		goto out_mnt;
	}

	/* Link the unnamed file directly under its final name. */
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
		 * Restore captured atime and mtime after linking, as in
		 * ovl_copy_up_meta. Without ATTR_*_SET, notify_change uses
		 * the current time. VFS owns ctime and updates it on status
		 * changes. Leave the backing file owned by the writer.
		 * getattr supplies the UID visible in the view.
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
			/* Roll back or the next copy-up would hit EEXIST. */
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

/* Rename within delta, copying up a base source first.
 * Move the file to (dst_parent, new_name) and rebind it to bind.
 * The caller rekeys the same node, preserving its inode number.
 * src_rel names the current source, or the moved target on rollback. */
static int delta_parent_dir(struct isolview_backend *be, const char *rel,
			    struct path *ppath, const char **leaf_out)
{
	char *path, *slash;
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
	if (!slash || !slash[1]) {
		kfree(path);
		return -EINVAL;
	}
	*slash = '\0';
	ret = delta_kern_path_dir(&be->delta_root, be->delta_root_str,
				  path, ppath);
	kfree(path);
	if (!ret) {
		const char *leaf = strrchr(rel, '/');

		*leaf_out = leaf ? leaf + 1 : rel;
	}
	return ret;
}

static int delta_rename_impl(struct isolview_info *info, struct iso_node *bind,
			     char *src_rel, struct iso_node *dst_parent,
			     const char *dst_rel, unsigned int flags)
{
	struct isolview_backend *be = iso_backend(bind);
	struct path op, np;
	struct dentry *od = NULL, *nd = NULL, *trap;
	const char *from, *to;
	struct renamedata rd = {};
	int ret;

	iso_might_sleep();
	if (!be->delta_abs)
		return -ENODEV;

	/* T0 names are immutable, just as for write, chmod, unlink and
	 * rmdir. Only names created in delta can move, so no whiteout is
	 * needed to track deleted T0 names. Test before materialization
	 * or binding, which changes BASE to BASE_DELTA. */
	if (t0_name_immutable(bind))
		return -EROFS;
	if (!delta_backed(bind)) {
		ret = delta_materialize(info, bind);
		if (ret)
			return ret;
	}
	if (!flags && delta_rename_parent(be, src_rel, dst_rel, &op)) {
		from = strrchr(src_rel, '/') + 1;
		to = strrchr(dst_rel, '/') + 1;
		np = op;
		path_get(&np);
	} else {
		ret = delta_mkdir_p(info, dst_parent, true);
		if (ret)
			return ret;
		ret = delta_parent_dir(be, src_rel, &op, &from);
		if (ret)
			return ret;
		ret = delta_parent_dir(be, dst_rel, &np, &to);
		if (ret) {
			path_put(&op);
			return ret;
		}
	}

	ret = mnt_want_write(op.mnt);
	if (ret) {
		path_put(&np);
		path_put(&op);
		return ret;
	}
	trap = lock_rename(np.dentry, op.dentry);
	od = lookup_one_len(from, op.dentry, strlen(from));
	if (IS_ERR(od)) {
		ret = PTR_ERR(od);
		od = NULL;
		goto unlock_out;
	}
	/* Require a source like do_renameat2. lookup_one_len may return a
	 * negative dentry. With two negative dentries, vfs_rename can see
	 * NULL == NULL and succeed, leaving bind without a source inode. */
	if (d_is_negative(od)) {
		ret = -ENOENT;
		goto unlock_out;
	}
	nd = lookup_one_len(to, np.dentry, strlen(to));
	if (IS_ERR(nd)) {
		ret = PTR_ERR(nd);
		nd = NULL;
		goto unlock_out;
	}
	if ((flags & RENAME_EXCHANGE) && d_is_negative(nd)) {
		ret = -ENOENT;
		goto unlock_out;
	}
	if (trap == od || trap == nd) {
		ret = -EINVAL;
		goto unlock_out;
	}
	rd.old_mnt_userns = &init_user_ns;
	rd.old_dir = op.dentry->d_inode;
	rd.old_dentry = od;
	rd.new_mnt_userns = &init_user_ns;
	rd.new_dir = np.dentry->d_inode;
	rd.new_dentry = nd;
	rd.delegated_inode = NULL;
	rd.flags = flags;
	ret = vfs_rename(&rd);
unlock_out:
	unlock_rename(np.dentry, op.dentry);
	mnt_drop_write(op.mnt);

	if (!ret) {
		delta_bind(info, bind, od);	/* d_move moved od to the target.
						 * Bind replaces the old reference. */
		delta_refresh(info, bind);
	}
	dput(nd);
	dput(od);
	path_put(&np);
	path_put(&op);
	return ret;
}

/* Materialization and cached delta bindings.
 * During the mount, node->obj->delta_d and state are authoritative.
 * Mutations update the binding, call node_paint_stat and sync via
 * isolview_inode_sync. Readers must take a reference via delta_dget. */

/* delta_bind rejects GONE nodes. Only delta_bind_revive may transition
 * GONE to DELTA when creating a name via create, symlink or open.
 * Separate entry points keep this choice out of the caller's flags. */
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

/* Pin the binding once per view dentry at open. Replacing obj->delta_d
 * on name reuse must leave existing descriptors on their original file. */
void delta_face_stamp(struct dentry *view_dentry, struct dentry *real)
{
	struct iso_node *node = iso_inode_node(view_dentry->d_inode);

	if (!node)
		return;
	iso_bind_lock(node->obj);
	if (!view_dentry->d_fsdata && real) {
		dget(real);
		view_dentry->d_fsdata = real;
	}
	iso_bind_unlock(node->obj);
}

/* Prefer the binding captured by the open dentry, even after unlink.
 * Otherwise use the current binding. The caller must dput the result. */
struct dentry *delta_dget_face(struct iso_node *node,
			       struct dentry *view_dentry)
{
	struct dentry *face;

	if (!node)
		return NULL;
	if (view_dentry && view_dentry->d_inode) {
		iso_bind_lock(node->obj);
		face = view_dentry->d_fsdata;
		if (face)
			dget(face);
		iso_bind_unlock(node->obj);
		if (face)
			return face;
	}
	return delta_dget(node->obj);
}

/* Take a reference under the spinlock. dget is atomic and keeps
 * the sampled dentry alive until the caller drops it with dput. */
struct dentry *delta_dget(struct iso_object *obj)
{
	struct dentry *d;

	iso_bind_lock(obj);
	d = obj->delta_d;
	if (d)
		dget(d);
	iso_bind_unlock(obj);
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

	/* Recheck the resolver's containment rule before binding. A negative
	 * dentry has no inode, and one outside delta_root would give the
	 * fast path direct access to the host filesystem. */
	if (WARN_ON_ONCE(d_is_negative(d)))
		return;
	if (WARN_ON_ONCE(!delta_contained(iso_backend(node)->delta_root.dentry, d)))
		return;
	iso_bind_lock(obj);
	/* Only name creation may revive a GONE node. Materializing,
	 * refreshing or replacing a binding cannot revive it. */
	if (!revive && obj->state == NODE_GONE) {
		iso_bind_unlock(obj);
		return;
	}
	/* Unlink leaves the GONE node in the tree for later name reuse.
	 * A new file can replace its binding. Swap references under the
	 * lock and drop the old one outside it. Readers hold their own
	 * delta_dget references across the replacement. */
	old = obj->delta_d;
	dget(d);
	obj->delta_d = d;
	/* Each revival starts a new inode generation. Allocate a synthetic
	 * inode number and detach the old inode so iget5 rejects it.
	 * The new name gets a fresh inode and mapping without S_DEAD.
	 * Existing descriptors keep the old inode and its mapping, which
	 * must remain unchanged when the node is rebound. */
	if (revive && obj->state == NODE_GONE) {
		obj->ino = ISO_INO_SYNTH_BASE +
			   atomic64_inc_return(&info->new_ino);
		obj->inode = NULL;
	}
	/* Promote BASE to BASE_DELTA and use DELTA for new or revived
	 * nodes. Publish delta_d before state so readers checking state
	 * first never see a bound node with a missing dentry. */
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
	iso_bind_unlock(obj);
	if (did_create)
		isolview_space_on_delta_create(info, iso_backend(node),
					       prev_state, prev_blocks);
	if (old)
		dput(old);
	/* On copy-up, flush stale EROFS folios from inode->i_data.
	 * Do not repoint inode->i_mapping to the backing inode: open files
	 * delegate file->f_mapping to their pinned real file instead. */
	if (inode) {
		struct address_space *mapping = inode->i_mapping;

		filemap_invalidate_lock(mapping);
		invalidate_inode_pages2(mapping);
		filemap_invalidate_unlock(mapping);
		iput(inode);
	}
}

void node_kill(struct iso_node *node)
{
	/* Keep the binding when the last name disappears. iso_name_dead
	 * handles aliases. Check nlinks to protect any remaining names. */
	struct iso_object *obj = node->obj;
	struct inode *inode = NULL;
	enum node_state prev_state = NODE_ABSENT;
	u64 sectors = 0;
	bool killed = false;

	iso_bind_lock(obj);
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
	iso_bind_unlock(obj);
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

	/* Refresh retained bindings even for GONE nodes. delta_backed
	 * rejects them and would trigger a futile attempt to rebind. */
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
		u64 old_blocks, new_blocks;
		enum node_state cur_state;

		iso_bind_lock(node->obj);
		old_blocks = node->obj->blocks;
		cur_state = node->obj->state;
		node_paint_stat(info, node, &st);
		new_blocks = node->obj->blocks;
		iso_bind_unlock(node->obj);
		if (cur_state == NODE_DELTA || cur_state == NODE_BASE_DELTA)
			isolview_space_account_delta_blocks(info, be,
							   old_blocks,
							   new_blocks);
	}
	isolview_inode_sync(node);
	dput(d);
out:
	revert_creds(old);
}

/* After mkdir creates the backing directory, revive its name just as
 * delta_symlink_impl and delta_open_impl do. node_kill leaves a GONE
 * node in the tree for open descriptors. Without an explicit revival,
 * lookup would still return a negative dentry after recreating the
 * directory, and every child creation would fail with ENOENT. */
void delta_revive_dir(struct isolview_info *info, struct iso_node *node)
{
	struct path pp;
	struct dentry *d;

	if (!iso_backend(node)->delta_abs)
		return;
	if (delta_child_node(node, &pp, &d))
		return;
	if (!d_is_negative(d)) {
		delta_bind_revive(info, node, d); /* Bind takes a reference. */
		/* iget_test rejects the old generation. Revival always
		 * gets a fresh inode, so there is no S_DEAD bit to clear. */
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

/* At mount, scan delta and bind existing files in linear time. */
/* Use directory work items. Recursion with lbuf[256] overflowed at depth 22. */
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

		inode_lock(real_dir->d_inode);
		d = lookup_one_len(sc.names[i], real_dir, strlen(sc.names[i]));
		inode_unlock(real_dir->d_inode);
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
		/* Bind only the canonical node to avoid duplicate bindings. */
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
		/* A node with children must remain a directory. A conflicting
		 * delta entry, such as a stale alias symlink, could redirect
		 * VFS outside the view. Skip both binding and metadata updates. */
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
		/* Keep captured T0 and explicit SET labels. Unlabelled
		 * skeleton entries inherit the parent's type at creation.
		 * Never expose the backing xattr here. It describes the
		 * delta domain (mt_delta_file), not the view. */
		if (child->obj->label_src == ISO_LABEL_NONE)
			iso_label_birth(child, dirn, child->obj->inode);
		/* Restore the shared target for readlink and get_link. */
		if (S_ISLNK(in->i_mode) && !child->obj->target) {
			DEFINE_DELAYED_CALL(done);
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
			w->real_dir = d;	/* Take ownership of the reference. */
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

/* Create the scope suffix (e.g. "/data") component by component below
 * the anchor. Each parent must stay at or below it. The anchor already
 * exists, so do not walk its prefix or attempt an empty parent lookup. */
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
		ret = delta_mkdir_at(anchor, anchor_abs, acc, true, 01777,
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

	iso_might_sleep();
	if (!be->delta_abs)
		return 0;
	/* Create the scope root at delta_abs plus scope if missing. */
	ret = kern_path(be->delta_root_str, 0, &be->delta_root);
	if (ret == -ENOENT) {
		struct path anchor;

		/* Anchor the walk at delta_abs before creating the suffix.
		 * Register the final anchor once the scope exists. A missing
		 * delta_abs violates the mount contract and must fail. */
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

/* Credential handling follows the overlayfs override_creds pattern.
 * Use mounter credentials for existing files regardless of backing owner.
 * Create as the writer so owner and label survive remounts. Initial view
 * metadata comes from kstat. Delta management is independent of container
 * UID. getattr supplies the view identity. Wrappers always revert credentials. */
struct file *delta_open(struct isolview_info *info, struct iso_node *node,
			int flags, umode_t mode)
{
	/* Cred switching happens inside delta_open_impl() once the final
	 * branch (existing binding vs new file creation) is chosen, avoiding
	 * a double-check TOCTOU on delta_backed(node). */
	return delta_open_impl(info, node, flags, mode);
}

int delta_mkdir_p_mode(struct isolview_info *info, struct iso_node *node,
		       bool self, umode_t mode)
{
	iso_might_sleep();
	return delta_mkdir_p_impl(info, node, self, mode);
}

int delta_mkdir_p(struct isolview_info *info, struct iso_node *node, bool self)
{
	return delta_mkdir_p_impl(info, node, self, 0755);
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
	struct path sp = {}, dp;
	struct dentry *sd, *dd;
	int ret;

	if (!iso_backend(src)->delta_abs)
		return -ENODEV;
	if (!src->parent) {
		sd = delta_dget(src->obj);
		if (!sd)
			return -ENOENT;
	} else {
		ret = delta_child_node(src, &sp, &sd);
		if (ret)
			return ret;
	}
	if (d_is_negative(sd)) {
		dput(sd);
		if (sp.dentry)
			path_put(&sp);
		return -ENOENT;
	}
	ret = delta_child_node(dst, &dp, &dd);
	if (ret) {
		dput(sd);
		if (sp.dentry)
			path_put(&sp);
		return ret;
	}
	ret = mnt_want_write(dp.mnt);
	if (ret) {
		dput(dd);
		path_put(&dp);
		dput(sd);
		if (sp.dentry)
			path_put(&sp);
		return ret;
	}
	inode_lock(dp.dentry->d_inode);
	if (dd->d_parent != dp.dentry)
		ret = -ENOENT;
	else if (d_is_negative(dd))
		ret = vfs_link(sd, &init_user_ns, dp.dentry->d_inode, dd, NULL);
	else
		ret = -EEXIST;
	inode_unlock(dp.dentry->d_inode);
	mnt_drop_write(dp.mnt);
	if (!ret) {
		delta_bind_revive(info, dst, dd);
		delta_refresh(info, dst);
	}
	dput(dd);
	path_put(&dp);
	dput(sd);
	if (sp.dentry)
		path_put(&sp);
	return ret;
}

/* O_TMPFILE uses an anonymous detached node with no tree name.
 * Call vfs_tmpfile_open directly under info->cred without a path walk. */
int delta_tmpfile(struct isolview_info *info, struct iso_node *parent,
		  struct iso_node *node, umode_t mode)
{
	struct isolview_backend *be = iso_backend(node);
	struct dentry *pd;
	struct path pp;
	struct file *f;

	if (!be->delta_abs)
		return -ENODEV;
	if (!parent)
		return -ENOENT;
	parent = parent->obj->home;
	/* The scan must have bound the parent before tmpfile creation. */
	pd = delta_dget(parent->obj);
	if (!pd)
		return -ENOENT;
	pp.mnt = be->delta_root.mnt;
	pp.dentry = pd;
	{
		int wret = mnt_want_write(pp.mnt);

		if (wret) {
			dput(pd);
			return wret;
		}
	}
	f = vfs_tmpfile_open(&init_user_ns, &pp, S_IFREG | (mode & 0777),
			     O_RDWR, info->cred);
	mnt_drop_write(pp.mnt);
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
	/* Create symlinks as the writer, just like new files in delta_open. */
	return delta_symlink_impl(info, node, symname);
}

int delta_materialize(struct isolview_info *info, struct iso_node *node)
{
	const struct cred *old;
	int ret;

	/* A GONE node still serves existing descriptors. Never recreate
	 * its backing file. delta_bind also rejects GONE at commit time. */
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
