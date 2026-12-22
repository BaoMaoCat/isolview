// SPDX-License-Identifier: GPL-2.0
/*
 * IsolView: Android kernel-level filesystem view isolation
 * Copyright (C) 2026 BaoMaoCat
 *
 * isolview file: open/read/write/release.
 *
 * read_iter streams by EROFS content length, not by our i_size --
 * procfs semantics are "stat lies, read streams" (真机 /proc/version
 * stat=0/read=326), and our i_size holds the captured (lying) value.
 * mmap keeps the generic path (i_size-bounded), same as real procfs.
 *
 * V2: delta-backed files read/write through their REAL file (live);
 * write to a base node triggers copy-up first (ovl 触发形态).
 */
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/falloc.h>
#include <linux/slab.h>
#include <linux/pagemap.h>
#include <linux/highmem.h>
#include <linux/cacheflush.h>
#include <linux/uio.h>
#include <linux/isolation.h>
#include <linux/mnt_namespace.h>

#include "isolview.h"

static int iso_delta_open_real(struct isolview_info *info, struct iso_node *node,
			       struct file *file)
{
	struct file *real;
	int ret;

	ret = delta_mkdir_p(info, node, false);
	if (ret)
		return ret;
	real = delta_open(info, node, file->f_flags, 0);
	/* A disappearing delta must not reveal the old snapshot or live file. */
	if (IS_ERR(real))
		return PTR_ERR(real);
	file->private_data = real;
	delta_face_stamp(file->f_path.dentry, real->f_path.dentry);
	return 0;
}

static int iso_delta_open(struct isolview_info *info, struct iso_node *node,
			  struct file *file)
{
	bool write = (file->f_flags & O_ACCMODE) != O_RDONLY;

	if (write && !iso_backend(node)->delta_abs)
		return -EACCES;
	return iso_delta_open_real(info, node, file);
}

static int iso_erofs_open(struct isolview_info *info, struct iso_node *node,
			  struct file *file)
{
	bool write = (file->f_flags & O_ACCMODE) != O_RDONLY;
	int ret;

	if (!write) {
		if (node->obj->live_readonly && !node->obj->nid)
			return -ENOENT;
		return node->obj->nid && iso_backend(node)->base_root.dentry ? 0 : -EIO;
	}
	if (!iso_backend(node)->delta_abs)
		return -EACCES;
	ret = delta_materialize(info, node);
	if (ret)
		return ret;
	return iso_delta_open_real(info, node, file);
}

static int iso_override_open(struct isolview_info *info, struct iso_node *node,
			     struct file *file)
{
	bool write = (file->f_flags & O_ACCMODE) != O_RDONLY;

	if (!write && !delta_backed(node))
		return 0;
	if (delta_backed(node))
		return iso_delta_open(info, node, file);
	return iso_erofs_open(info, node, file);
}

static int iso_passthrough_open(struct isolview_info *info, struct iso_node *node,
				struct file *file)
{
	struct path fp;
	struct file *real;

	if (!fwd_get(node->obj, &fp))
		return -ENOENT;
	real = dentry_open(&fp, file->f_flags | O_NOATIME, current_cred());
	path_put(&fp);
	if (IS_ERR(real))
		return PTR_ERR(real);
	file->private_data = real;
	return 0;
}

int isolview_open(struct inode *inode, struct file *file)
{
	struct iso_node *node = iso_inode_node(inode);
	struct isolview_info *info = inode->i_sb->s_fs_info;
	bool write = (file->f_flags & O_ACCMODE) != O_RDONLY;

	/* FWD_ALIAS 文件打开归位视图树规范节点（内容走 erofs/delta，不逃逸宿主） */
	if (node->obj->fwd_state == FWD_ALIAS) {
		node = iso_alias_canon(info, node);
		if (!node)
			return -ENOENT;
	}

	if (iso_node_state(node) == NODE_GONE)
		return -ENOENT;
	if (write && iso_readonly(node))
		return -EROFS;

	if (!write && node->obj->baseline && isolation_private_reader()) {
		switch (node->obj->baseline) {
		case ISO_BASE_MOUNTINFO:
			return isolation_open_mounts(file, &proc_mountinfo_operations,
						     info->mntinfo_text, info->mntinfo_len);
		case ISO_BASE_MOUNTS:
			return isolation_open_mounts(file, &proc_mounts_operations,
						     info->mounts_text, info->mounts_len);
		case ISO_BASE_MOUNTSTATS:
			return isolation_open_mounts(file, &proc_mountstats_operations,
						     info->mountstats_text, info->mountstats_len);
		}
	}
	return iso_node_ops(node)->open(info, node, file);
}

int isolview_file_release(struct inode *inode, struct file *file)
{
	struct iso_node *node = iso_inode_node(inode);
	const struct iso_obj_ops *ops = node ? iso_node_ops(node) : NULL;

	if (ops && ops->release)
		return ops->release(node, file);
	if (file->private_data) {
		fput(file->private_data);
		file->private_data = NULL;
	}
	return 0;
}

long isolview_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct iso_node *node = iso_inode_node(file_inode(file));
	struct file *real = file->private_data;

	if (node->obj->live_readonly || node->obj->dyn_kind)
		return -ENOTTY;
	if (real && real->f_op->unlocked_ioctl)
		return real->f_op->unlocked_ioctl(real, cmd, arg);
	return -ENOTTY;
}

int isolview_fsync(struct file *file, loff_t start, loff_t end, int datasync)
{
	struct iso_node *node = iso_inode_node(file_inode(file));
	struct file *real = file->private_data;

	if (node->obj->dyn_kind)
		return 0;
	/* base 件快照不可写（write_iter 拒 + mmap SHARED 写拒），无脏页可刷。
	 * delta/FWD 件委托真文件真 fsync（journal commit + flush）——
	 * 通用路径只做 writeback 不进真 fs，落盘保证不成立 */
	if (!real)
		return 0;
	return vfs_fsync_range(real, start, end, datasync);
}

/* fallocate 委托 private_data（同 fsync 口径）：预分配/打洞落真 fs。
 * base 件快照不可写，拒；mode 语义（KEEP_SIZE/PUNCH_HOLE…）由真 fs 校验。
 * 变异点契约（同 write_iter）：真变后 delta_refresh 刷 node/inode 活体字段 */
long isolview_fallocate(struct file *file, int mode, loff_t offset, loff_t len)
{
	struct inode *inode = file_inode(file);
	struct iso_node *node = iso_inode_node(inode);
	struct isolview_info *info = inode->i_sb->s_fs_info;
	struct file *real = file->private_data;
	int ret;

	if (iso_readonly(node) || node->obj->dyn_kind || !real)
		return -EROFS;
	if (!(mode & (FALLOC_FL_PUNCH_HOLE | FALLOC_FL_COLLAPSE_RANGE)) &&
	    len > 0) {
		ret = isolview_space_check_write(info, iso_backend(node),
						 (u64)len);
		if (ret)
			return ret;
	}
	ret = vfs_fallocate(real, mode, offset, len);
	if (!ret && delta_bound(node))
		delta_refresh(info, node);
	return ret;
}

/* 配额归属转发（#12）：视图件的 quota 查询归真 sb，判定树由内核原生
 * 执行（零复刻零漂移）。FWD/delta 走绑定；base 件经真根按采集路径
 * 解析出真对照（真机同款答案的来源）。返回 0 时 *target 持引用。 */
int isolview_quota_target(const struct path *path, struct path *target)
{
	struct inode *inode = d_inode(path->dentry);
	struct isolview_info *info;
	struct path *root;
	struct iso_node *node;
	char *rel;
	int ret;

	if (!inode || !inode->i_private)
		return -ENOENT;
	node = iso_inode_node(inode);
	info = inode->i_sb->s_fs_info;

	/* 持引用采样（A）：fwd_get/delta_dget 的 ref 转移给 target
	 * （调用方按「返回 0 时 *target 持引用」契约 path_put）。 */
	if (node->obj->fwd_state == FWD_LIVE && node->obj->fwd.dentry) {
		if (fwd_get(node->obj, target))
			return 0;
	}
	{
		struct dentry *bd = delta_dget(node->obj);

		if (bd) {
			target->mnt = iso_backend(node)->delta_root.mnt;
			target->dentry = bd;
			mntget(target->mnt);
			return 0;
		}
	}
	/* Relative paths stop at the backend root, not the merged mount. */
	root = iso_backend(node) == iso_primary(info) ? &info->real_root :
		&iso_backend(node)->statfs_root;
	if (!root->dentry)
		return -ENOENT;
	rel = iso_node_rel_dup(node);
	if (!rel)
		return -ENOMEM;
	if (!rel[0]) {
		*target = *root;
		path_get(target);
		kfree(rel);
		return 0;
	}
	ret = vfs_path_lookup(root->dentry, root->mnt, rel, 0, target);
	kfree(rel);
	return ret;
}

/* ---------- read ---------- */

/* kernel_read/kernel_write 收裸缓冲（fs.h:3152 已核），iov_iter 经 bounce */
/*
 * 真文件 I/O：把用户态 iov 直接交给真文件的原生入口，不做 bounce buffer。
 *
 * kernel_read()/kernel_write() 只接受 *_iter（fs/read_write.c 明说
 * .read/.write 与 *_iter 并存属语义混乱），而 procfs 全系只有
 * ->read/->write 且签名是 __user 指针（seq_read /
 * proc_pid_attr_write ...）。任何 bounce 到内核缓冲的委托都对不上：
 * *_iter 路径吃不到 kvec，.read/.write 路径只认 __user。转发用户 iov
 * 则两种形态天然通——连 I/O 缓冲都属于活体委托。
 */
static ssize_t fwd_io(struct file *real, struct iov_iter *iter, loff_t *pos,
		      bool wr)
{
	struct kiocb kio;
	ssize_t ret;

	if (wr) {
		if (real->f_op->write_iter) {
			init_sync_kiocb(&kio, real);
			kio.ki_pos = *pos;
			ret = call_write_iter(real, &kio, iter);
			*pos = kio.ki_pos;
			return ret;
		}
		if (real->f_op->write && iter_is_ubuf(iter)) {
			ret = real->f_op->write(real, iter->ubuf, iter->count, pos);
			return ret;
		}
		return -EINVAL;
	}
	if (real->f_op->read_iter) {
		init_sync_kiocb(&kio, real);
		kio.ki_pos = *pos;
		ret = call_read_iter(real, &kio, iter);
		*pos = kio.ki_pos;
		return ret;
	}
	if (real->f_op->read && iter_is_ubuf(iter))
		return real->f_op->read(real, iter->ubuf, iter->count, pos);
	return -EINVAL;
}

static ssize_t delta_read_iter(struct kiocb *iocb, struct iov_iter *to,
			       struct file *real)
{
	loff_t pos = iocb->ki_pos;
	ssize_t ret;

	ret = fwd_io(real, to, &pos, false);
	iocb->ki_pos = pos;
	return ret;
}

static bool isolview_baseline_buf(struct isolview_info *info,
				  struct iso_node *node,
				  const char **data, size_t *len)
{
	switch (node->obj->baseline) {
	case ISO_BASE_MOUNTINFO:
		*data = info->mntinfo_text;
		*len = info->mntinfo_len;
		return *data != NULL;
	case ISO_BASE_MOUNTS:
		*data = info->mounts_text;
		*len = info->mounts_len;
		return *data != NULL;
	case ISO_BASE_MOUNTSTATS:
		*data = info->mountstats_text;
		*len = info->mountstats_len;
		return *data != NULL;
	case ISO_BASE_OVERRIDE:
		*data = node->obj->override_data;
		*len = node->obj->override_len;
		return *data != NULL;
	default:
		return false;
	}
}

static ssize_t erofs_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	struct iso_node *node = iso_inode_node(inode);
	struct isolview_info *info = inode->i_sb->s_fs_info;
	struct inode *ei;
	const char *bdata;
	size_t blen;
	loff_t pos = iocb->ki_pos;
	size_t done = 0;
	int err = 0;

	if (isolview_baseline_buf(info, node, &bdata, &blen)) {
		size_t avail;

		if (pos < 0)
			return -EINVAL;
		if (pos >= blen || !iov_iter_count(to))
			return 0;
		avail = min_t(size_t, blen - pos, iov_iter_count(to));
		done = copy_to_iter(bdata + pos, avail, to);
		if (!done)
			return -EFAULT;
		iocb->ki_pos += done;
		return done;
	}
	if (!iso_backend(node)->base_root.dentry || !node->obj->nid)
		return -EIO;

	ei = erofs_iget(iso_backend(node)->base_root.dentry->d_sb, node->obj->nid);
	if (IS_ERR(ei))
		return PTR_ERR(ei);

	while (iov_iter_count(to) && pos < ei->i_size) {
		struct page *page;
		size_t offset = pos & ~PAGE_MASK;
		size_t n;
		void *src;

		page = read_mapping_page(ei->i_mapping, pos >> PAGE_SHIFT, NULL);
		if (IS_ERR(page)) {
			err = PTR_ERR(page);
			break;
		}
		n = PAGE_SIZE - offset;
		if (n > ei->i_size - pos)
			n = ei->i_size - pos;
		if (n > iov_iter_count(to))
			n = iov_iter_count(to);
		src = kmap_local_page(page);
		n = copy_to_iter(src + offset, n, to);
		kunmap_local(src);
		put_page(page);
		if (n == 0)
			break;
		pos += n;
		done += n;
	}
	iput(ei);
	iocb->ki_pos = pos;
	if (err && !done)
		return err;
	return done;
}

static ssize_t iso_fd_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	struct file *real = iocb->ki_filp->private_data;

	if (!real)
		return -EIO;
	return delta_read_iter(iocb, to, real);
}

static ssize_t iso_override_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	struct iso_node *node = iso_inode_node(inode);
	struct isolview_info *info = inode->i_sb->s_fs_info;
	const char *bdata;
	size_t blen, avail, done;
	loff_t pos = iocb->ki_pos;

	if (!isolview_baseline_buf(info, node, &bdata, &blen))
		return erofs_read_iter(iocb, to);
	if (pos < 0)
		return -EINVAL;
	if (pos >= blen || !iov_iter_count(to))
		return 0;
	avail = min_t(size_t, blen - pos, iov_iter_count(to));
	done = copy_to_iter(bdata + pos, avail, to);
	if (!done)
		return -EFAULT;
	iocb->ki_pos += done;
	return done;
}

ssize_t isolview_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	struct file *file = iocb->ki_filp;
	struct iso_node *node = iso_inode_node(file_inode(file));

	if (node->obj->dyn_kind)
		return iso_dyn_ops.read_iter(iocb, to);
	/* Open/zombie fds keep serving their bound real file directly. */
	if (file->private_data)
		return delta_read_iter(iocb, to, file->private_data);
	return iso_node_ops(node)->read_iter(iocb, to);
}

ssize_t isolview_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
	struct file *real = iocb->ki_filp->private_data;
	struct iso_node *node = iso_inode_node(iocb->ki_filp->f_inode);
	struct isolview_info *info = iocb->ki_filp->f_inode->i_sb->s_fs_info;
	loff_t pos = iocb->ki_pos;
	ssize_t done;

	if (iso_readonly(node))
		return -EROFS;
	if (!real)
		return -EIO;
	{
		int sret = isolview_space_check_write(info, iso_backend(node),
						      iov_iter_count(from));
		if (sret)
			return sret;
	}
	done = fwd_io(real, from, &pos, true);
	iocb->ki_pos = pos;
	if (done > 0 && delta_bound(node))
		/* 变异点物化：真写后刷新 node/inode 活体字段（#20：GONE
		 * 僵尸写后同刷，涂装值保新鲜）。FWD 件 stat 由 fwd 现取 */
		delta_refresh(info, node);
	return done;
}

/* ---------- a_ops (mmap 路径，V1.6) ---------- */

static int iso_folio_finish(struct inode *inode, struct folio *folio,
			    struct folio *efolio)
{
	void *src, *dst;
	size_t n, want;

	if (IS_ERR(efolio))
		return PTR_ERR(efolio);
	want = folio_size(folio);
	if (want > inode->i_size - folio_pos(folio))
		want = inode->i_size - folio_pos(folio);
	n = folio_size(efolio);
	if (n > want)
		n = want;
	src = kmap_local_folio(efolio, 0);
	dst = kmap_local_folio(folio, 0);
	memcpy(dst, src, n);
	if (n < want)
		memset(dst + n, 0, want - n);
	kunmap_local(dst);
	kunmap_local(src);
	folio_put(efolio);
	folio_mark_uptodate(folio);
	return 0;
}

static int iso_erofs_read_folio(struct isolview_info *info, struct iso_node *node,
				struct file *file, struct folio *folio)
{
	struct inode *inode = folio->mapping->host;
	struct inode *ei;
	struct folio *efolio;

	if (!node->obj->nid || !iso_backend(node)->base_root.dentry)
		return -EIO;
	ei = erofs_iget(iso_backend(node)->base_root.dentry->d_sb, node->obj->nid);
	if (IS_ERR(ei))
		return PTR_ERR(ei);
	efolio = read_mapping_folio(ei->i_mapping, folio->index, NULL);
	iput(ei);
	return iso_folio_finish(inode, folio, efolio);
}

static int iso_override_read_folio(struct isolview_info *info, struct iso_node *node,
				   struct file *file, struct folio *folio)
{
	const char *bdata;
	size_t blen;

	if (!isolview_baseline_buf(info, node, &bdata, &blen))
		return iso_erofs_read_folio(info, node, file, folio);
	{
		loff_t off = folio_pos(folio);
		size_t pos = 0;

		while (pos < folio_size(folio)) {
			size_t n = 0;
			void *dst;

			if (off < blen)
				n = min_t(size_t, PAGE_SIZE, blen - off);
			dst = kmap_local_folio(folio, pos);
			if (n)
				memcpy(dst, bdata + off, n);
			memset(dst + n, 0, PAGE_SIZE - n);
			kunmap_local(dst);
			pos += PAGE_SIZE;
			off += PAGE_SIZE;
		}
		flush_dcache_folio(folio);
		folio_mark_uptodate(folio);
		return 0;
	}
}

static int iso_passthrough_read_folio(struct isolview_info *info, struct iso_node *node,
				      struct file *file, struct folio *folio)
{
	struct inode *inode = folio->mapping->host;
	struct folio *efolio;
	struct path fp;

	if (!fwd_get(node->obj, &fp))
		return -EIO;
	efolio = read_mapping_folio(fp.dentry->d_inode->i_mapping, folio->index, NULL);
	path_put(&fp);
	return iso_folio_finish(inode, folio, efolio);
}

static int iso_delta_read_folio(struct isolview_info *info, struct iso_node *node,
				struct file *file, struct folio *folio)
{
	struct inode *inode = folio->mapping->host;
	struct folio *efolio;
	struct dentry *bd;

	bd = delta_dget(node->obj);
	if (!bd)
		return -EIO;
	efolio = read_mapping_folio(bd->d_inode->i_mapping, folio->index, NULL);
	dput(bd);
	return iso_folio_finish(inode, folio, efolio);
}

static int iso_delta_mmap(struct iso_node *node, struct file *file,
			  struct vm_area_struct *vma)
{
	struct dentry *bd = delta_dget(node->obj);

	if (bd) {
		struct address_space *mapping = bd->d_inode->i_mapping;

		dput(bd);
		return iso_mmap_delegated(file, vma, mapping);
	}
	if (!t0_content_ro(node))
		return -EIO;
	return iso_mmap_generic(file, vma);
}

static int iso_override_mmap(struct iso_node *node, struct file *file,
			     struct vm_area_struct *vma)
{
	if (delta_bound(node))
		return iso_delta_mmap(node, file, vma);
	if (!t0_content_ro(node))
		return -EIO;
	return iso_mmap_generic(file, vma);
}

static int iso_passthrough_mmap(struct iso_node *node, struct file *file,
				struct vm_area_struct *vma)
{
	struct path fp;

	if (node->obj->pt_rule && (node->obj->pt_rule->flags & ISO_PT_REAL_MMAP))
		return isolview_pt_mmap(file, vma);
	if (fwd_get(node->obj, &fp)) {
		struct address_space *mapping = fp.dentry->d_inode->i_mapping;

		path_put(&fp);
		return iso_mmap_delegated(file, vma, mapping);
	}
	if (!t0_content_ro(node))
		return -EIO;
	return iso_mmap_generic(file, vma);
}

static int iso_erofs_mmap(struct iso_node *node, struct file *file,
			  struct vm_area_struct *vma)
{
	if (!t0_content_ro(node))
		return -EIO;
	return iso_mmap_generic(file, vma);
}

static int iso_passthrough_getattr(struct iso_node *node,
				   struct user_namespace *mnt_userns,
				   const struct path *path, struct kstat *stat,
				   u32 request_mask, unsigned int flags)
{
	struct path fp;
	int fret;

	if (iso_node_is_pid_dir(node))
		return iso_getattr_painted(node, mnt_userns, path, stat);
	if (!fwd_get(node->obj, &fp))
		return -ENOENT;
	fret = vfs_getattr(&fp, stat, request_mask, flags);
	path_put(&fp);
	if (fret)
		return -ENOENT;
	stat->result_mask |= STATX_BASIC_STATS | STATX_BTIME;
	return 0;
}

static int iso_passthrough_setattr(struct isolview_info *info, struct iso_node *node,
				   struct user_namespace *mnt_userns,
				   struct dentry *dentry, struct iattr *attr)
{
	struct path fp;
	int ret;

	if (!fwd_get(node->obj, &fp))
		return -ENOENT;
	inode_lock(fp.dentry->d_inode);
	ret = notify_change(mnt_userns, fp.dentry, attr, NULL);
	inode_unlock(fp.dentry->d_inode);
	path_put(&fp);
	return ret;
}

static int iso_delta_setattr(struct isolview_info *info, struct iso_node *node,
			     struct user_namespace *mnt_userns,
			     struct dentry *dentry, struct iattr *attr)
{
	struct dentry *dd;
	int ret;

	if (iso_node_state(node) == NODE_ABSENT)
		return -ENOENT;
	/* 0009：捕获件身份恒冻结（stat-lies-by-design）——chown 显式拒。 */
	if ((attr->ia_valid & (ATTR_UID | ATTR_GID)) &&
	    node->obj->ino && node->obj->ino < ISO_INO_SYNTH_BASE)
		return -EPERM;
	if (!iso_backend(node)->delta_abs)
		return -ENODEV;
	if (!delta_bound(node)) {
		ret = delta_materialize(info, node);
		if (ret)
			return ret;
	}
	dd = delta_dget_face(node, dentry);
	if (!dd)
		return -ENOENT;
	inode_lock(dd->d_inode);
	ret = notify_change(mnt_userns, dd, attr, NULL);
	inode_unlock(dd->d_inode);
	dput(dd);
	if (!ret)
		delta_refresh(info, node);
	return ret;
}

const struct iso_obj_ops iso_override_ops = {
	.name		= "override",
	.open		= iso_override_open,
	.read_iter	= iso_override_read_iter,
	.read_folio	= iso_override_read_folio,
	.mmap		= iso_override_mmap,
	.getattr	= iso_getattr_unhashed_or_painted,
	.setattr	= iso_delta_setattr,
};

const struct iso_obj_ops iso_passthrough_ops = {
	.name		= "passthrough",
	.open		= iso_passthrough_open,
	.read_iter	= iso_fd_read_iter,
	.read_folio	= iso_passthrough_read_folio,
	.mmap		= iso_passthrough_mmap,
	.getattr	= iso_passthrough_getattr,
	.setattr	= iso_passthrough_setattr,
};

const struct iso_obj_ops iso_delta_ops = {
	.name		= "delta",
	.open		= iso_delta_open,
	.read_iter	= iso_fd_read_iter,
	.read_folio	= iso_delta_read_folio,
	.mmap		= iso_delta_mmap,
	.getattr	= iso_getattr_unhashed_or_painted,
	.setattr	= iso_delta_setattr,
};

const struct iso_obj_ops iso_erofs_ops = {
	.name		= "erofs",
	.open		= iso_erofs_open,
	.read_iter	= erofs_read_iter,
	.read_folio	= iso_erofs_read_folio,
	.mmap		= iso_erofs_mmap,
	.getattr	= iso_getattr_unhashed_or_painted,
	.setattr	= iso_delta_setattr,
};

const struct iso_obj_ops *iso_node_ops(struct iso_node *node)
{
	if (node->obj->dyn_kind)
		return &iso_dyn_ops;
	if (node->obj->baseline)
		return &iso_override_ops;
	if (node->obj->fwd_state == FWD_LIVE)
		return &iso_passthrough_ops;
	if (delta_backed(node) ||
	    (iso_node_state(node) == NODE_GONE && delta_bound(node)))
		return &iso_delta_ops;
	return &iso_erofs_ops;
}

static int isolview_read_folio(struct file *file, struct folio *folio)
{
	struct inode *inode = folio->mapping->host;
	struct iso_node *node = iso_inode_node(inode);
	struct isolview_info *info = inode->i_sb->s_fs_info;
	int err;

	err = iso_node_ops(node)->read_folio(info, node, file, folio);
	/* A1：filemap_read_folio 契约「The read will unlock the page」——错误口同样必须解锁。 */
	folio_unlock(folio);
	return err;
}

const struct address_space_operations isolview_a_ops = {
	.read_folio	= isolview_read_folio,
};
