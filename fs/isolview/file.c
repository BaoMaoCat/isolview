// SPDX-License-Identifier: GPL-2.0
/*
 * IsolView: Android kernel-level filesystem view isolation
 * Copyright (C) 2026 BaoMaoCat
 *
 * 文件打开、读写和关闭。
 * 部分 procfs 文件的 stat 大小为零，但仍有可读内容。
 * 快照读取以 EROFS 内容长度为准，mmap 仍受采集的 i_size 限制。
 * 增量层文件的读写委托给底层文件，首次写入前按需物化。
 */
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/slab.h>
#include <linux/pagemap.h>
#include <linux/highmem.h>
#include <linux/uio.h>

#include "isolview.h"

int isolview_open(struct inode *inode, struct file *file)
{
	struct iso_node *node = iso_inode_node(inode);
	struct isolview_info *info = inode->i_sb->s_fs_info;
	bool write = (file->f_flags & O_ACCMODE) != O_RDONLY;
	struct file *real;
	int ret;

	/* 打开别名时使用视图中的规范节点，从 EROFS 或增量层读取内容。 */
	if (node->obj->fwd_state == FWD_ALIAS) {
		node = iso_alias_canon(info, node);
		if (!node)
			return -ENOENT;
	}

	/*
	 * FWD_LIVE 直接打开底层文件，由底层文件系统检查权限。
	 * dentry_open 取得引用后释放 fwd_get 返回的临时引用。
	 */
	if (node->obj->fwd_state == FWD_LIVE) {
		struct path fp;

		if (!fwd_get(node->obj, &fp))
			return -ENOENT;
		real = dentry_open(&fp, file->f_flags | O_NOATIME,
				   current_cred());
		path_put(&fp);
		if (IS_ERR(real))
			return PTR_ERR(real);
		file->private_data = real;
		return 0;
	}

	if (!info->delta_abs) {
		/* 未配置增量层时只允许读取。 */
		return write ? -EACCES : 0;
	}

	if (write && !delta_backed(node)) {
		ret = delta_materialize(info, node);
		if (ret)
			return ret;
	}

	/* 只有修改路径会建立增量层绑定，读取未绑定的节点无需查找增量层。 */
	/*
	 * 非 FWD_LIVE 的已捕获内容由 erofs_read_iter 读取。
	 * 仅委托权限检查不改变内容来源。增量层和 FWD_LIVE 通过
	 * private_data 保存底层文件，供 ioctl、mmap 和 fsync 使用。
	 */
	if (!write && !delta_backed(node) &&
	    node->obj->fwd_state != FWD_LIVE && node->obj->nid)
		return 0;

	/*
	 * 无捕获内容且未绑定增量层的节点直接尝试读取底层文件，
	 * 避免对无关的增量层路径执行权限检查。
	 */
	if (!write && !delta_backed(node) && !node->obj->nid)
		goto hole_live;

	/* 打开增量层文件前补齐父目录。 */
	ret = delta_mkdir_p(info, node, false);
	if (ret)
		return ret;
	real = delta_open(info, node, file->f_flags, 0);
	if (IS_ERR(real)) {
		if (PTR_ERR(real) == -ENOENT && !write && node->obj->nid)
			return 0;	/* 由 EROFS 提供内容。 */
		if (PTR_ERR(real) == -ENOENT && !write && !node->obj->nid)
			goto hole_live;
		return PTR_ERR(real);
	}
	file->private_data = real;
	delta_face_stamp(file->f_path.dentry, real->f_path.dentry);
	return 0;

hole_live:
	/* 仅委托内容读取，保留采集的身份属性。 */
	{
		struct path fp;

		if (fwd_get_hole(info, node, &fp))
			return -ENOENT;
		real = dentry_open(&fp, file->f_flags | O_NOATIME,
				   current_cred());
		path_put(&fp);
		if (IS_ERR(real))
			return PTR_ERR(real);
		file->private_data = real;
		return 0;
	}
}

int isolview_file_release(struct inode *inode, struct file *file)
{
	if (file->private_data) {
		fput(file->private_data);
		file->private_data = NULL;
	}
	return 0;
}

long isolview_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct file *real = file->private_data;

	if (real && real->f_op->unlocked_ioctl)
		return real->f_op->unlocked_ioctl(real, cmd, arg);
	return -ENOTTY;
}

int isolview_fsync(struct file *file, loff_t start, loff_t end, int datasync)
{
	struct file *real = file->private_data;

	/*
	 * 只读快照没有脏页。增量层和转发文件必须调用底层 fsync，
	 * 以便底层文件系统提交日志并刷新设备缓存。
	 */
	if (!real)
		return 0;
	return vfs_fsync_range(real, start, end, datasync);
}

/*
 * 由底层文件系统检查 fallocate 模式并执行预分配或打洞。
 * 操作成功后刷新增量层节点及 inode 属性。
 */
long isolview_fallocate(struct file *file, int mode, loff_t offset, loff_t len)
{
	struct inode *inode = file_inode(file);
	struct iso_node *node = iso_inode_node(inode);
	struct isolview_info *info = inode->i_sb->s_fs_info;
	struct file *real = file->private_data;
	int ret;

	if (!real)
		return -EROFS;
	ret = vfs_fallocate(real, mode, offset, len);
	if (!ret && delta_bound(node))
		delta_refresh(info, node);
	return ret;
}

/*
 * 将配额查询转发到底层超级块。转发和增量层节点使用现有绑定，
 * 基础层节点从底层根目录按采集路径解析。成功时 *target 持有引用。
 */
int isolview_quota_target(const struct path *path, struct path *target)
{
	struct inode *inode = d_inode(path->dentry);
	struct isolview_info *info;
	struct iso_node *node;
	char *rel;
	int ret;

	if (!inode || !inode->i_private)
		return -ENOENT;
	node = iso_inode_node(inode);
	info = inode->i_sb->s_fs_info;

	/* 将取得的引用转交给 target，调用者负责 path_put。 */
	if (node->obj->fwd_state == FWD_LIVE && node->obj->fwd.dentry) {
		if (fwd_get(node->obj, target))
			return 0;
	}
	{
		struct dentry *bd = delta_dget(node->obj);

		if (bd) {
			target->mnt = info->delta_root.mnt;
			target->dentry = bd;
			mntget(target->mnt);
			return 0;
		}
	}
	/* 从底层根目录解析基础层节点的采集路径。 */
	if (!info->real_root.dentry)
		return -ENOENT;
	rel = iso_node_rel_dup(node);
	if (!rel)
		return -ENOMEM;
	if (!rel[0]) {
		*target = info->real_root;
		path_get(target);
		kfree(rel);
		return 0;
	}
	ret = vfs_path_lookup(info->real_root.dentry, info->real_root.mnt,
			      rel, 0, target);
	kfree(rel);
	return ret;
}


/*
 * 优先调用底层文件的迭代读写接口。部分 procfs 文件仅提供
 * 接受 __user 指针的 read 或 write，只有用户缓冲区迭代器能直接转发。
 * kernel_read 和 kernel_write 无法替代这些接口。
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

static ssize_t erofs_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	struct iso_node *node = iso_inode_node(inode);
	struct isolview_info *info = inode->i_sb->s_fs_info;
	struct inode *ei;
	loff_t pos = iocb->ki_pos;
	size_t done = 0;
	int err = 0;

	if (!info->base_root.dentry || !node->obj->nid)
		return -EIO;

	ei = erofs_iget(info->base_root.dentry->d_sb, node->obj->nid);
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

ssize_t isolview_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	struct file *file = iocb->ki_filp;

	if (file->private_data)
		return delta_read_iter(iocb, to, file->private_data);
	return erofs_read_iter(iocb, to);
}

ssize_t isolview_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
	struct file *real = iocb->ki_filp->private_data;
	struct iso_node *node = iso_inode_node(iocb->ki_filp->f_inode);
	struct isolview_info *info = iocb->ki_filp->f_inode->i_sb->s_fs_info;
	loff_t pos = iocb->ki_pos;
	ssize_t done;

	if (!real)
		return -EIO;
	done = fwd_io(real, from, &pos, true);
	iocb->ki_pos = pos;
	if (done > 0 && delta_bound(node))
		/*
		 * 写入后刷新增量层属性，包括已删除但仍打开的文件。
		 * 转发文件的属性由底层文件系统提供。
		 */
		delta_refresh(info, node);
	return done;
}

/* 内存映射的地址空间操作。 */

static int isolview_read_folio(struct file *file, struct folio *folio)
{
	struct inode *inode = folio->mapping->host;
	struct iso_node *node = iso_inode_node(inode);
	struct isolview_info *info = inode->i_sb->s_fs_info;
	struct inode *ei = NULL;
	struct address_space *src_map;
	struct folio *efolio;
	void *src, *dst;
	size_t n, want;
	int err = 0;

	/*
	 * FWD_LIVE 使用与 getattr 和 open 相同的底层映射。
	 * 保留映射来源的引用，直到 read_mapping_folio 返回。
	 */
	{
		struct dentry *bd = NULL;
		struct path fp;
		bool is_fwd = false;

		if (node->obj->fwd_state == FWD_LIVE) {
			if (!fwd_get(node->obj, &fp)) {
				err = -EIO;
				goto out_unlock;
			}
			src_map = fp.dentry->d_inode->i_mapping;
			is_fwd = true;
		} else if (delta_backed(node)) {
			/* 增量层文件使用与 delta_read_iter 相同的底层页缓存。 */
			bd = delta_dget(node->obj);
			if (!bd) {
				err = -EIO;
				goto out_unlock;
			}
			src_map = bd->d_inode->i_mapping;
		} else if (!node->obj->nid) {
			/* 尚未切换映射时，尝试从底层文件读取未捕获的内容。 */
			if (fwd_get_hole(info, node, &fp)) {
				err = -EIO;
				goto out_unlock;
			}
			src_map = fp.dentry->d_inode->i_mapping;
			is_fwd = true;
		} else {
			if (!info->base_root.dentry) {
				err = -EIO;
				goto out_unlock;
			}
			ei = erofs_iget(info->base_root.dentry->d_sb,
					node->obj->nid);
			if (IS_ERR(ei)) {
				err = PTR_ERR(ei);
				ei = NULL;
				goto out_unlock;
			}
			src_map = ei->i_mapping;
		}
		efolio = read_mapping_folio(src_map, folio->index, NULL);
		if (is_fwd)
			path_put(&fp);
		else if (bd)
			dput(bd);
	}
	if (ei)
		iput(ei);
	if (IS_ERR(efolio)) {
		err = PTR_ERR(efolio);
		goto out_unlock;
	}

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
out_unlock:
	/*
	 * 按 filemap_read_folio 的约定，读取失败时也必须解锁 folio，
	 * 否则缺页处理可能一直等待该锁。
	 */
	folio_unlock(folio);
	return err;
}

const struct address_space_operations isolview_a_ops = {
	.read_folio	= isolview_read_folio,
};
