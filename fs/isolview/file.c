// SPDX-License-Identifier: GPL-2.0
/*
 * IsolView: Android kernel-level filesystem view isolation
 * Copyright (C) 2026 BaoMaoCat
 *
 * Open, read, write and release.
 *
 * read_iter streams the EROFS content independently of the captured
 * i_size. For example, /proc/version can report size zero but return
 * 326 bytes on read. Generic mmap remains bounded by i_size.
 *
 * Delta entries use their backing file for reads and writes.
 * Immutable base snapshots reject writes.
 */
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/falloc.h>
#include <linux/magic.h>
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
	file->f_mapping = real->f_mapping;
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
	file->f_mapping = real->f_mapping;
	return 0;
}

int isolview_open(struct inode *inode, struct file *file)
{
	struct iso_node *node = iso_inode_node(inode);
	struct isolview_info *info = inode->i_sb->s_fs_info;
	bool write = (file->f_flags & O_ACCMODE) != O_RDONLY;

	/* Resolve aliases to the canonical EROFS or delta node within the view. */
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
		file->f_mapping = inode->i_mapping;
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
	/*
	 * Base snapshots reject writes and writable shared mappings, so no pages
	 * need flushing. For delta and forwarded files, call the backing fsync to
	 * commit the journal and flush beyond generic writeback.
	 */
	if (!real)
		return 0;
	return vfs_fsync_range(real, start, end, datasync);
}

/*
 * As for fsync, use the backing file in private_data. Reject base snapshots and let
 * the backing filesystem validate modes such as KEEP_SIZE and PUNCH_HOLE. Refresh
 * live node and inode fields after mutation as in write_iter.
 */
long isolview_fallocate(struct file *file, int mode, loff_t offset, loff_t len)
{
	struct inode *inode = file_inode(file);
	struct iso_node *node = iso_inode_node(inode);
	struct isolview_info *info = inode->i_sb->s_fs_info;
	struct file *real = file->private_data;
	int ret;

	if (node->obj->fwd_state == FWD_ALIAS) {
		node = iso_alias_canon(info, node);
		if (!node)
			return -ENOENT;
	}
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

/*
 * Let the backing superblock handle quota queries using native kernel rules. Use
 * bindings for forwarded and delta entries. For base entries, resolve the captured
 * path from the backing root. On success *target holds a reference.
 */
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

	/*
	 * Transfer the fwd_get or delta_dget reference to *target. The caller must
	 * call path_put on success.
	 */
	if (fwd_get(node->obj, target))
		return 0;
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

/* kernel_read and kernel_write take raw buffers rather than an iov_iter. */
/*
 * Pass the user iov directly to the backing file's native I/O methods.
 * kernel_read() and kernel_write() require iterator methods and reject ambiguous
 * combinations with ->read or ->write (fs/read_write.c). Procfs callbacks such as
 * seq_read and proc_pid_attr_write expect __user pointers. Passing the original
 * user buffers supports both interfaces without a kernel bounce buffer.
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
			ret = real->f_op->write(real,
						iter->ubuf + iter->iov_offset,
						iter->count, pos);
			if (ret > 0)
				iov_iter_advance(iter, ret);
			return ret;
		}
		if (real->f_op->write && iter_is_iovec(iter)) {
			ssize_t total = 0;

			while (iov_iter_count(iter) > 0 && iter->nr_segs > 0) {
				const struct iovec *iov = iter->iov;
				size_t off = iter->iov_offset;
				size_t len = min(iov->iov_len - off,
						 iter->count);

				if (!len) {
					iter->iov++;
					iter->nr_segs--;
					iter->iov_offset = 0;
					continue;
				}
				ret = real->f_op->write(real,
							iov->iov_base + off,
							len, pos);
				if (ret <= 0)
					return total ? total : ret;
				iov_iter_advance(iter, ret);
				total += ret;
				if ((size_t)ret < len)
					break;
			}
			return total;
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
	if (real->f_op->read && iter_is_ubuf(iter)) {
		ret = real->f_op->read(real, iter->ubuf + iter->iov_offset,
				       iter->count, pos);
		if (ret > 0)
			iov_iter_advance(iter, ret);
		return ret;
	}
	if (real->f_op->read && iter_is_iovec(iter)) {
		ssize_t total = 0;

		while (iov_iter_count(iter) > 0 && iter->nr_segs > 0) {
			const struct iovec *iov = iter->iov;
			size_t off = iter->iov_offset;
			size_t len = min(iov->iov_len - off, iter->count);

			if (!len) {
				iter->iov++;
				iter->nr_segs--;
				iter->iov_offset = 0;
				continue;
			}
			ret = real->f_op->read(real, iov->iov_base + off,
					       len, pos);
			if (ret <= 0)
				return total ? total : ret;
			iov_iter_advance(iter, ret);
			total += ret;
			if ((size_t)ret < len)
				break;
		}
		return total;
	}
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

	if (node->obj->fwd_state == FWD_ALIAS) {
		node = iso_alias_canon(info, node);
		if (!node)
			return -ENOENT;
	}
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
		/*
		 * Refresh live fields after backing writes, including on open GONE
		 * entries. Forwarded stat reads the current backing values
		 * directly.
		 */
		delta_refresh(info, node);
	return done;
}

/* ---------- Address space operations for mmap ---------- */

static int iso_folio_finish(struct inode *inode, struct folio *folio,
			    struct folio *efolio)
{
	loff_t isize, pos;
	size_t fsize, want, eoff, eavail, n, off;

	if (IS_ERR(efolio))
		return PTR_ERR(efolio);
	isize = i_size_read(inode);
	pos = folio_pos(folio);
	fsize = folio_size(folio);
	if (pos >= isize) {
		folio_zero_range(folio, 0, fsize);
		folio_put(efolio);
		flush_dcache_folio(folio);
		folio_mark_uptodate(folio);
		return 0;
	}
	want = min_t(size_t, fsize, (size_t)(isize - pos));
	eoff = (folio->index - efolio->index) << PAGE_SHIFT;
	eavail = (eoff < folio_size(efolio)) ? (folio_size(efolio) - eoff) : 0;
	n = min(want, eavail);
	for (off = 0; off < fsize; off += PAGE_SIZE) {
		size_t chunk = (off < n) ? min_t(size_t, PAGE_SIZE, n - off) : 0;
		void *dst = kmap_local_folio(folio, off);

		if (chunk) {
			void *src = kmap_local_folio(efolio, eoff + off);

			memcpy(dst, src, chunk);
			kunmap_local(src);
		}
		if (chunk < PAGE_SIZE)
			memset(dst + chunk, 0, PAGE_SIZE - chunk);
		kunmap_local(dst);
	}
	folio_put(efolio);
	flush_dcache_folio(folio);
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
	struct file *real = file->private_data;

	if (real) {
		if (file_inode(real)->i_sb->s_magic == FUSE_SUPER_MAGIC)
			return isolview_pt_mmap(file, vma);
		return iso_mmap_delegated(file, vma, real->f_mapping);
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
	struct file *real = file->private_data;

	if (node->obj->pt_rule && (node->obj->pt_rule->flags & ISO_PT_REAL_MMAP))
		return isolview_pt_mmap(file, vma);
	if (real) {
		if (file_inode(real)->i_sb->s_magic == FUSE_SUPER_MAGIC)
			return isolview_pt_mmap(file, vma);
		return iso_mmap_delegated(file, vma, real->f_mapping);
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
	struct iattr newattr = *attr;
	struct path fp;
	int ret;

	newattr.ia_valid &= ~ATTR_FILE;
	newattr.ia_file = NULL;
	if (!fwd_get(node->obj, &fp))
		return -ENOENT;
	ret = mnt_want_write(fp.mnt);
	if (ret) {
		path_put(&fp);
		return ret;
	}
	inode_lock(fp.dentry->d_inode);
	ret = notify_change(mnt_user_ns(fp.mnt), fp.dentry, &newattr, NULL);
	inode_unlock(fp.dentry->d_inode);
	mnt_drop_write(fp.mnt);
	path_put(&fp);
	return ret;
}

static int iso_delta_setattr(struct isolview_info *info, struct iso_node *node,
			     struct user_namespace *mnt_userns,
			     struct dentry *dentry, struct iattr *attr)
{
	struct iattr newattr = *attr;
	struct vfsmount *dmnt;
	const struct cred *old;
	struct dentry *dd;
	int ret;

	newattr.ia_valid &= ~ATTR_FILE;
	newattr.ia_file = NULL;
	if (iso_node_state(node) == NODE_ABSENT)
		return -ENOENT;
	/* Reject chown to preserve the captured identity. */
	if ((newattr.ia_valid & (ATTR_UID | ATTR_GID)) &&
	    node->obj->ino && node->obj->ino < ISO_INO_SYNTH_BASE)
		return -EPERM;
	if (!iso_backend(node)->delta_abs)
		return -ENODEV;
	if ((newattr.ia_valid & ATTR_SIZE) &&
	    newattr.ia_size > node->obj->size) {
		ret = isolview_space_check_write(info, iso_backend(node),
						 (u64)(newattr.ia_size -
						       node->obj->size));
		if (ret)
			return ret;
	}
	if (!delta_bound(node)) {
		ret = delta_materialize(info, node);
		if (ret)
			return ret;
	}
	dmnt = iso_backend(node)->delta_root.mnt;
	dd = delta_dget_face(node, dentry);
	if (!dd)
		return -ENOENT;
	ret = mnt_want_write(dmnt);
	if (ret) {
		dput(dd);
		return ret;
	}
	old = override_creds(info->cred);
	inode_lock(dd->d_inode);
	ret = notify_change(&init_user_ns, dd, &newattr, NULL);
	inode_unlock(dd->d_inode);
	revert_creds(old);
	mnt_drop_write(dmnt);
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
	/* filemap_read_folio requires the page to be unlocked even on failure. */
	folio_unlock(folio);
	return err;
}

const struct address_space_operations isolview_a_ops = {
	.read_folio	= isolview_read_folio,
};
