// SPDX-License-Identifier: GPL-2.0
/*
 * IsolView: internal virtual storage accounting engine (F3)
 * Copyright (C) 2026 BaoMaoCat
 *
 * Computes /data and /storage pool capacity and usage purely from 4 internal
 * components (zero host-disk noise):
 *   used = base_blocks + delta_blocks + view_uid_quota_blocks - reclaimed_blocks
 */
#include <linux/fs.h>
#include <linux/fs_struct.h>
#include <linux/isolation.h>
#include <linux/math64.h>
#include <linux/mount.h>
#include <linux/statfs.h>
#include <linux/string.h>

#include "isolview.h"

bool isolview_space_owns(const struct isolview_backend *be)
{
	return be && be->scope &&
	       (!strcmp(be->scope, "/data") || !strcmp(be->scope, "/storage"));
}

void isolview_space_init(struct isolview_info *info)
{
	struct iso_space *sp = &info->space;
	struct iso_object *obj;
	u64 t0_sectors = 0, t0_inodes = 0;
	u64 d_sectors = 0, d_inodes = 0, r_sectors = 0;
	u32 rsv_mb;

	if (!sp->enabled || !sp->total_mb)
		return;

	sp->total_blocks = (u64)sp->total_mb * 256ULL;	/* 4 KiB blocks */
	rsv_mb = sp->rsv_mb ? sp->rsv_mb : 128;
	sp->rsv_blocks = min_t(u64, (u64)rsv_mb * 256ULL,
			       sp->total_blocks / 10);
	sp->total_inodes = max_t(u64, sp->total_blocks / 4, 65536ULL);

	/* Mount-time scan before sb is published: no concurrent mutations. */
	list_for_each_entry(obj, &info->objects, link) {
		if (!isolview_space_owns(obj->backend))
			continue;
		if (obj->state == NODE_BASE) {
			t0_sectors += obj->blocks;
			t0_inodes++;
		} else if (obj->state == NODE_DELTA ||
			   obj->state == NODE_BASE_DELTA) {
			d_sectors += obj->blocks;
			d_inodes++;
			if (obj->state == NODE_BASE_DELTA && sp->base_mb)
				r_sectors += obj->blocks;
		}
	}

	sp->base_blocks = sp->base_mb ? ((u64)sp->base_mb * 256ULL) :
					((t0_sectors + 7) >> 3);
	sp->base_inodes = t0_inodes;
	atomic64_set(&sp->delta_sectors, (s64)d_sectors);
	atomic64_set(&sp->reclaimed_sectors, (s64)r_sectors);
	atomic64_set(&sp->delta_inodes, (s64)d_inodes);

	pr_info("isolview: space_init pool=%uMiB base=%llu blk delta=%llu sec rsv=%llu blk enforce=%u clamp=%u\n",
		sp->total_mb, sp->base_blocks, d_sectors, sp->rsv_blocks,
		sp->enforce, sp->clamp_phys);
}

static void isolview_space_used(struct isolview_info *info,
				struct super_block *sb,
				u64 *used_blocks, u64 *used_inodes)
{
	struct iso_space *sp = &info->space;
	s64 dsec = atomic64_read(&sp->delta_sectors);
	s64 rsec = atomic64_read(&sp->reclaimed_sectors);
	s64 din = atomic64_read(&sp->delta_inodes);
	u64 app_blocks = 0, app_inodes = 0;
	u64 d_blocks, r_blocks;
	s64 net;

	if (dsec < 0)
		dsec = 0;
	if (rsec < 0)
		rsec = 0;
	if (din < 0)
		din = 0;

	if (sb)
		isolation_view_uids_quota(info->view_cookie, sb,
					  &app_blocks, &app_inodes);

	d_blocks = ((u64)dsec + 7) >> 3;
	r_blocks = ((u64)rsec + 7) >> 3;
	net = (s64)sp->base_blocks + (s64)d_blocks + (s64)app_blocks -
	      (s64)r_blocks;
	*used_blocks = (net > 0) ? (u64)net : 0;
	*used_inodes = sp->base_inodes + (u64)din + app_inodes;
}

void isolview_space_account_delta_blocks(struct isolview_info *info,
					 const struct isolview_backend *be,
					 u64 old_sectors, u64 new_sectors)
{
	if (!info->space.enabled || !isolview_space_owns(be))
		return;
	if (new_sectors == old_sectors)
		return;
	atomic64_add((s64)new_sectors - (s64)old_sectors,
		     &info->space.delta_sectors);
}

void isolview_space_on_delta_create(struct isolview_info *info,
				    const struct isolview_backend *be,
				    enum node_state prev_state,
				    u64 prev_base_sectors)
{
	if (!info->space.enabled || !isolview_space_owns(be))
		return;
	if (prev_state == NODE_BASE) {
		/*
		 * Transfer baseline sectors into delta+reclaimed together so
		 * net change is 0 until delta_refresh updates real delta size.
		 * Increment delta_inodes to match space_init and on_kill.
		 */
		atomic64_add((s64)prev_base_sectors,
			     &info->space.reclaimed_sectors);
		atomic64_add((s64)prev_base_sectors,
			     &info->space.delta_sectors);
		atomic64_inc(&info->space.delta_inodes);
	} else if (prev_state == NODE_ABSENT || prev_state == NODE_GONE) {
		atomic64_inc(&info->space.delta_inodes);
	}
}

void isolview_space_on_kill(struct isolview_info *info,
			    const struct isolview_backend *be,
			    enum node_state prev_state,
			    u64 sectors)
{
	if (!info->space.enabled || !isolview_space_owns(be))
		return;
	if (prev_state == NODE_DELTA || prev_state == NODE_BASE_DELTA) {
		atomic64_sub((s64)sectors, &info->space.delta_sectors);
		atomic64_dec(&info->space.delta_inodes);
	} else if (prev_state == NODE_BASE) {
		atomic64_add((s64)sectors, &info->space.reclaimed_sectors);
	}
}

static struct isolview_backend *iso_data_backend(struct isolview_info *info,
						 struct isolview_backend *fallback)
{
	unsigned int i;

	for (i = 0; i < info->nr_backends; i++) {
		if (info->backends[i].scope &&
		    !strcmp(info->backends[i].scope, "/data"))
			return &info->backends[i];
	}
	return fallback;
}

int isolview_space_check_write(struct isolview_info *info,
			       const struct isolview_backend *be,
			       u64 add_bytes)
{
	struct iso_space *sp = &info->space;
	struct isolview_backend *pbe;
	struct super_block *sb;
	u64 used_blocks, used_inodes, add_blocks;

	if (!sp->enabled || !sp->enforce || !isolview_space_owns(be))
		return 0;
	add_blocks = (add_bytes + 4095ULL) >> 12;
	if (!add_blocks)
		return 0;
	pbe = iso_data_backend(info, (struct isolview_backend *)be);
	sb = pbe->statfs_root.dentry ? pbe->statfs_root.dentry->d_sb : NULL;
	isolview_space_used(info, sb, &used_blocks, &used_inodes);
	if (used_blocks >= sp->total_blocks ||
	    add_blocks > sp->total_blocks - used_blocks)
		return -ENOSPC;
	return 0;
}

void isolview_space_statfs(struct isolview_info *info,
			   struct isolview_backend *be,
			   struct kstatfs *buf)
{
	struct iso_space *sp = &info->space;
	struct isolview_backend *pbe = iso_data_backend(info, be);
	struct super_block *sb = pbe->statfs_root.dentry ?
				 pbe->statfs_root.dentry->d_sb : NULL;
	u64 used_blocks, used_inodes, bfree, bavail, ffree;
	struct kstatfs live;

	isolview_space_used(info, sb, &used_blocks, &used_inodes);
	bfree = (used_blocks >= sp->total_blocks) ? 0 :
		(sp->total_blocks - used_blocks);
	bavail = (bfree > sp->rsv_blocks) ? (bfree - sp->rsv_blocks) : 0;

	if (sp->clamp_phys && pbe->statfs_root.dentry) {
		const struct cred *old = override_creds(info->cred);
		int ret = vfs_statfs(&pbe->statfs_root, &live);

		revert_creds(old);
		if (!ret) {
			u64 lfree = live.f_bfree;
			u64 lavail = live.f_bavail;

			if (live.f_bsize && live.f_bsize != 4096) {
				lfree = div64_u64(lfree * live.f_bsize, 4096ULL);
				lavail = div64_u64(lavail * live.f_bsize, 4096ULL);
			}
			bfree = min_t(u64, bfree, lfree);
			bavail = min_t(u64, bavail, lavail);
			if (bavail > bfree)
				bavail = bfree;
		}
	}

	ffree = (used_inodes >= sp->total_inodes) ? 0 :
		(sp->total_inodes - used_inodes);

	buf->f_bsize = 4096;
	buf->f_frsize = 4096;
	buf->f_blocks = sp->total_blocks;
	buf->f_bfree = bfree;
	buf->f_bavail = bavail;
	buf->f_files = sp->total_inodes;
	buf->f_ffree = ffree;
}

void isolview_vfs_statfs_fixup(const struct path *path, struct kstatfs *buf)
{
	struct isolview_info *info = NULL;
	struct path root = {};
	char *namebuf, *p;
	bool is_emulated, is_data;

	if (!current->isol_view_ns || !path || !path->dentry || !path->mnt ||
	    !path->mnt->mnt_sb || !buf)
		return;
	if (path->mnt->mnt_sb->s_magic == ISOLVIEW_MAGIC) {
		info = path->mnt->mnt_sb->s_fs_info;
	} else if (current->fs) {
		get_fs_root(current->fs, &root);
		if (root.mnt && root.mnt->mnt_sb &&
		    root.mnt->mnt_sb->s_magic == ISOLVIEW_MAGIC)
			info = root.mnt->mnt_sb->s_fs_info;
	}
	if (!info)
		goto out;
	namebuf = __getname();
	if (!namebuf)
		goto out;
	p = d_path(path, namebuf, PATH_MAX);
	if (!IS_ERR(p)) {
		is_emulated = !strcmp(p, "/storage/emulated") ||
			      !strncmp(p, "/storage/emulated/", 18);
		is_data = !strcmp(p, "/data") || !strncmp(p, "/data/", 6);
		if (is_emulated) {
			buf->f_type = 0x65735546; /* FUSE_SUPER_MAGIC */
			if (info->space.enabled)
				isolview_space_statfs(info,
					iso_data_backend(info, iso_primary(info)),
					buf);
		} else if (is_data && info->space.enabled) {
			isolview_space_statfs(info,
				iso_data_backend(info, iso_primary(info)),
				buf);
		}
	}
	__putname(namebuf);
out:
	if (root.mnt)
		path_put(&root);
}
EXPORT_SYMBOL_GPL(isolview_vfs_statfs_fixup);
