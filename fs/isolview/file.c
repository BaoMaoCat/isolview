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

	/* FWD_ALIAS 文件打开归位视图树规范节点（内容走 erofs/delta，不逃逸宿主） */
	if (node->obj->fwd_state == FWD_ALIAS) {
		node = iso_alias_canon(info, node);
		if (!node)
			return -ENOENT;
	}

	/* FORWARD 活体件：直接开真对象（procfs 写权限由真 fs 把关）。
	 * fwd_get 持引用采样（A）：dentry_open 持自身引用后放。 */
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
		/* 纯 base 实例（V1 形态）：写一律拒 */
		return write ? -EACCES : 0;
	}

	if (write && !delta_backed(node)) {
		ret = delta_materialize(info, node);
		if (ret)
			return ret;
	}

	/*
	 * 物化口径不变式（查询路径纯读）：delta 件只经变异点入树
	 * （bind/create/copy_up）并物化进 node，无绑定即无 delta 件
	 * 可开。读开 base 内容件（nid>0）直走 erofs 委托——原路径经
	 * delta_open 拿 -ENOENT 再回退到同一结果，纯浪费一次 delta 树走
	 * （性能基准 open 单元实测的固定开销来源之一）。
	 */
	/* erofs 早退：无 delta 且非 LIVE 委托的捕获内容件——内容面走捕获。
	 * 「绑而不活不进内容面」不变式落此：PERM 权限专委不改内容面，
	 * face 节点（D-13 回放文本）由此走 erofs_read_iter。
	 * LIVE/delta 件必开真件设 private_data（ioctl/mmap/fsync 同源契约）。 */
	if (!write && !delta_backed(node) &&
	    node->obj->fwd_state != FWD_LIVE && node->obj->nid)
		return 0;

	/* 纯洞读（nid=0 且无 delta 件）：零 delta 接触，直走 live 兜底。
	 * 契约：冻结面=捕获覆盖、live 面=显式登记、洞=live 兜底。
	 * 必须短路——delta 管线的 filp_open 会走 mt_delta 路径，
	 * 部分域下 -EACCES，而洞本无 delta 件可开（A/B 实证）。 */
	if (!write && !delta_backed(node) && !node->obj->nid)
		goto hole_live;

	/* 确保 delta 父路径在（与 isolview_create 同构）——否则
	 * filp_open 撞 ENOENT，delta_bind 不跑，delta_d 悬空 */
	ret = delta_mkdir_p(info, node, false);
	if (ret)
		return ret;
	real = delta_open(info, node, file->f_flags, 0);
	if (IS_ERR(real)) {
		if (PTR_ERR(real) == -ENOENT && !write && node->obj->nid)
			return 0;	/* base 内容路径（erofs 委托） */
		if (PTR_ERR(real) == -ENOENT && !write && !node->obj->nid)
			goto hole_live;
		return PTR_ERR(real);
	}
	file->private_data = real;
	delta_face_stamp(file->f_path.dentry, real->f_path.dentry);
	return 0;

hole_live:
	/* 洞内容面 live 兜底（与短路共用）：fwd 绑定开真件。
	 * 身份面不动（paint 保持冻结）——只兜内容面。 */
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

	if (!real)
		return -EROFS;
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
			target->mnt = info->delta_root.mnt;
			target->dentry = bd;
			mntget(target->mnt);
			return 0;
		}
	}
	/* base：采集路径 → 真根解析 */
	if (!info->real_root.dentry)
		return -ENOENT;
	rel = iso_node_rel_dup(node);
	if (IS_ERR(rel))
		return PTR_ERR(rel);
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
		/* 变异点物化：真写后刷新 node/inode 活体字段（#20：GONE
		 * 僵尸写后同刷，涂装值保新鲜）。FWD 件 stat 由 fwd 现取 */
		delta_refresh(info, node);
	return done;
}

/* ---------- a_ops (mmap 路径，V1.6) ---------- */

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

	/* FWD_LIVE：内容与 getattr/open 同源，读真 mapping（审计表）。
	 * 持引用采样（A）：映射源持到 read_mapping_folio 返回（folio
	 * 取得自身引用后即可放）。 */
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
			/* delta 件：内容在真文件 page cache，与 delta_read_iter 同源 */
			bd = delta_dget(node->obj);
			if (!bd) {
				err = -EIO;
				goto out_unlock;
			}
			src_map = bd->d_inode->i_mapping;
		} else if (!node->obj->nid) {
			/* 000D-b：洞内容面兜底（mmap 未换 mapping 时的安全网） */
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
	/* A1：filemap_read_folio 契约「The read will unlock the page」
	 * （mm/filemap.c:2514）——错误口同样必须解锁，漏解锁 = folio 永锁
	 * → filemap_fault→folio_wait_bit_common 永等（M4 挂死放大器）。 */
	folio_unlock(folio);
	return err;
}

const struct address_space_operations isolview_a_ops = {
	.read_folio	= isolview_read_folio,
};
