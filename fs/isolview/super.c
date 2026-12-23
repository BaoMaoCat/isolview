// SPDX-License-Identifier: GPL-2.0
/*
 * IsolView: Android kernel-level filesystem view isolation
 * Copyright (C) 2026 BaoMaoCat
 *
 * isolview superblock: fs_context mount, optional static, virtual, and storage regions per root
 * (D-12).  Instance identity (s_dev / s_id / statfs) comes from the M
 * row of its node table -- never synthesised (D-3).  show_options
 * reports active mount options; isolated views replay frozen mountinfo.
 */
#include <linux/fs.h>
#include <linux/fs_struct.h>
#include <linux/utsname.h>
#include <linux/file.h>
#include <linux/fs_context.h>
#include <linux/fs_parser.h>
#include <linux/seq_file.h>
#include <linux/statfs.h>
#include <linux/module.h>
#include <linux/namei.h>
#include <linux/dcache.h>
#include <linux/limits.h>
#include <linux/math64.h>
#include <linux/quota.h>
#include <linux/magic.h>
#include <linux/slab.h>
#include <linux/user_namespace.h>
#include <linux/isolation_table.h>
#include <linux/isolation.h>

#include "isolview.h"
#include "../mount.h"

enum isolview_opt {
	Opt_view,
	Opt_region,
	Opt_region_base,
	Opt_nodes,
	Opt_scope,
	Opt_base,
	Opt_delta,
	Opt_live,
	Opt_mntinfo,
	Opt_servelist,
	Opt_casefold,
	Opt_apk_pkg,
	Opt_pt,
	Opt_pt_hide,
	Opt_pt_allow,
	Opt_dyn,
	Opt_dyn_mem_mb,
	Opt_dyn_uptime_off,
	Opt_dyn_batt_cap,
	Opt_dyn_temp_off,
	Opt_dyn_gpu_bias,
	Opt_space_mb,
	Opt_space_base_mb,
	Opt_space_rsv_mb,
	Opt_space_enforce,
	Opt_space_clamp_phys,
	Opt_boot_id,
	Opt_uts_release,
	Opt_uts_version,
	Opt_gpu_node,
	Opt_bat_node,
};

static const struct fs_parameter_spec isolview_fs_parameters[] = {
	fsparam_string("region", Opt_region),
	fsparam_string("region_base", Opt_region_base),
	fsparam_string("view",	Opt_view),
	fsparam_string("nodes",	Opt_nodes),
	fsparam_string("scope",	Opt_scope),
	fsparam_string("base",	Opt_base),
	fsparam_string("delta",	Opt_delta),
	fsparam_string("live",	Opt_live),
	fsparam_string("mntinfo",	Opt_mntinfo),
	fsparam_string("servelist",	Opt_servelist),
	fsparam_u32("casefold",	Opt_casefold),
	fsparam_string("apk_pkg",	Opt_apk_pkg),
	fsparam_string("pt",	Opt_pt),
	fsparam_string("pt_hide",	Opt_pt_hide),
	fsparam_string("pt_allow",	Opt_pt_allow),
	fsparam_u32("dyn",	Opt_dyn),
	fsparam_u32("dyn_mem_mb",	Opt_dyn_mem_mb),
	fsparam_s32("dyn_uptime_off",	Opt_dyn_uptime_off),
	fsparam_u32("dyn_batt_cap",	Opt_dyn_batt_cap),
	fsparam_s32("dyn_temp_off",	Opt_dyn_temp_off),
	fsparam_u32("dyn_gpu_bias",	Opt_dyn_gpu_bias),
	fsparam_u32("space_mb",		Opt_space_mb),
	fsparam_u32("space_base_mb",	Opt_space_base_mb),
	fsparam_u32("space_rsv_mb",	Opt_space_rsv_mb),
	fsparam_u32("space_enforce",	Opt_space_enforce),
	fsparam_u32("space_clamp_phys",	Opt_space_clamp_phys),
	fsparam_string("boot_id",	Opt_boot_id),
	fsparam_string("uts_release",	Opt_uts_release),
	fsparam_string("uts_version",	Opt_uts_version),
	fsparam_string("gpu_node",	Opt_gpu_node),
	fsparam_string("bat_node",	Opt_bat_node),
	{}
};

static const char * const region_scopes[] = {
	"/system", "/vendor", "/product", "/system_ext",
	"/vendor_dlkm", "/system_dlkm",
	"/proc", "/sys",
	"/data", "/storage",
};

/* Valid region counts: 6 static, +2 virtual (/proc,/sys), +2 storage (/data,/storage). */
#define ISO_STATIC_COUNT	6
#define ISO_PROC_SYS_COUNT	8

struct isolview_opts {
	char *regions[ARRAY_SIZE(region_scopes)];
	char *region_bases[ARRAY_SIZE(region_scopes)];
	unsigned int nr_regions;
	char *view;
	char *nodes;
	char *scope;
	char *base;
	char *delta;
	char *live;
	char *mntinfo;
	char *servelist;
	u32 casefold;	/* 1 enables normalization for the whole instance. */
	char *apk_pkgs[ISO_APK_PKG_MAX];
	unsigned int nr_apk_pkgs;
	char *pt_paths[ISO_PT_RULE_MAX];
	u32 pt_flags[ISO_PT_RULE_MAX];
	unsigned int nr_pt_rules;
	char *pt_hides[ISO_PT_HIDE_MAX];
	unsigned int nr_pt_hides;
	char *pt_allows[ISO_PT_ALLOW_MAX];
	unsigned int nr_pt_allows;
	struct iso_dyn_cfg dyn;
	struct iso_space space;
	char *boot_id;
	char *uts_release;
	char *uts_version;
	char *gpu_node;
	char *bat_node;
};

static bool isolview_regions_valid(const struct isolview_opts *o)
{
	unsigned int i;

	if (!o->nr_regions)
		return true;
	if (strcmp(o->scope, "/") || o->casefold ||
	    (o->nr_regions != ISO_STATIC_COUNT &&
	     o->nr_regions != ISO_PROC_SYS_COUNT &&
	     o->nr_regions != ARRAY_SIZE(region_scopes)))
		return false;
	for (i = 0; i < o->nr_regions; i++)
		if (!o->regions[i])
			return false;
	return true;
}

/* region=/scope:/absolute/table, exactly once per selected scope. */
static int isolview_parse_region(struct isolview_opts *o, char *value)
{
	char *path = strchr(value, ':');
	int idx;

	if (!path || path[1] != '/' || strchr(path + 1, ':'))
		return -EINVAL;
	*path++ = '\0';
	idx = match_string(region_scopes, ARRAY_SIZE(region_scopes), value);
	if (idx < 0 || o->regions[idx])
		return -EINVAL;
	o->regions[idx] = kstrdup(path, GFP_KERNEL);
	if (!o->regions[idx])
		return -ENOMEM;
	o->nr_regions++;
	return 0;
}

/* region_base=/scope:/absolute/erofs_mnt, optional per-region content base. */
static int isolview_parse_region_base(struct isolview_opts *o, char *value)
{
	char *path = strchr(value, ':');
	int idx;

	if (!path || path[1] != '/' || strchr(path + 1, ':'))
		return -EINVAL;
	*path++ = '\0';
	idx = match_string(region_scopes, ARRAY_SIZE(region_scopes), value);
	if (idx < 0 || o->region_bases[idx])
		return -EINVAL;
	o->region_bases[idx] = kstrdup(path, GFP_KERNEL);
	if (!o->region_bases[idx])
		return -ENOMEM;
	return 0;
}

static int isolview_parse_apk_pkg(struct isolview_opts *o, const char *value)
{
	size_t len = strlen(value), i;
	bool has_dot = false;

	if (!len || len >= 256 || value[0] == '.' || value[len - 1] == '.')
		return -EINVAL;
	if (o->nr_apk_pkgs >= ISO_APK_PKG_MAX)
		return -EINVAL;
	for (i = 0; i < len; i++) {
		unsigned char c = value[i];

		if (c == '.') {
			if (i > 0 && value[i - 1] == '.')
				return -EINVAL;
			has_dot = true;
		} else if (!((c >= 'a' && c <= 'z') ||
			     (c >= 'A' && c <= 'Z') ||
			     (c >= '0' && c <= '9') || c == '_')) {
			return -EINVAL;
		}
	}
	if (!has_dot)
		return -EINVAL;
	for (i = 0; i < o->nr_apk_pkgs; i++)
		if (!strcmp(o->apk_pkgs[i], value))
			return -EINVAL;
	o->apk_pkgs[o->nr_apk_pkgs] = kstrdup(value, GFP_KERNEL);
	if (!o->apk_pkgs[o->nr_apk_pkgs])
		return -ENOMEM;
	o->nr_apk_pkgs++;
	return 0;
}

static int isolview_parse_param(struct fs_context *fc, struct fs_parameter *param)
{
	struct isolview_opts *o = fc->s_fs_info;
	struct fs_parse_result result;
	char *s;
	int opt;

	opt = fs_parse(fc, isolview_fs_parameters, param, &result);
	if (opt < 0)
		return opt;

	/* Normalize names throughout a FUSE region marked casefold=1. */
	if (opt == Opt_casefold) {
		o->casefold = result.uint_32;
		return 0;
	}
	switch (opt) {
	case Opt_dyn:
		o->dyn.enabled = !!result.uint_32;
		return 0;
	case Opt_dyn_mem_mb:
		if (result.uint_32 > 262144)
			return -EINVAL;
		o->dyn.mem_total_mb = result.uint_32;
		if (result.uint_32)
			o->dyn.enabled = true;
		return 0;
	case Opt_dyn_uptime_off:
		o->dyn.uptime_off_sec = result.int_32;
		if (result.int_32)
			o->dyn.enabled = true;
		return 0;
	case Opt_dyn_batt_cap:
		if (result.uint_32 > 100)
			return -EINVAL;
		o->dyn.batt_cap = result.uint_32;
		if (result.uint_32)
			o->dyn.enabled = true;
		return 0;
	case Opt_dyn_temp_off:
		o->dyn.temp_off_mc = result.int_32;
		if (result.int_32)
			o->dyn.enabled = true;
		return 0;
	case Opt_dyn_gpu_bias:
		if (result.uint_32 > 100)
			return -EINVAL;
		o->dyn.gpu_bias = result.uint_32;
		if (result.uint_32)
			o->dyn.enabled = true;
		return 0;
	case Opt_space_mb:
		if (result.uint_32 > 16777216U)
			return -EINVAL;
		o->space.total_mb = result.uint_32;
		if (result.uint_32)
			o->space.enabled = true;
		return 0;
	case Opt_space_base_mb:
		if (result.uint_32 > 16777216U)
			return -EINVAL;
		o->space.base_mb = result.uint_32;
		return 0;
	case Opt_space_rsv_mb:
		if (result.uint_32 > 1048576U)
			return -EINVAL;
		o->space.rsv_mb = result.uint_32;
		return 0;
	case Opt_space_enforce:
		o->space.enforce = !!result.uint_32;
		return 0;
	case Opt_space_clamp_phys:
		o->space.clamp_phys = !!result.uint_32;
		return 0;
	default:
		break;
	}

	s = kstrdup(param->string, GFP_KERNEL);
	if (!s)
		return -ENOMEM;

	switch (opt) {
	case Opt_region:
		opt = isolview_parse_region(o, s);
		kfree(s);
		return opt;
	case Opt_region_base:
		opt = isolview_parse_region_base(o, s);
		kfree(s);
		return opt;
	case Opt_apk_pkg:
		opt = isolview_parse_apk_pkg(o, s);
		kfree(s);
		return opt;
	case Opt_pt: {
		char *path;
		u32 flags;
		unsigned int i;

		if (o->nr_pt_rules >= ISO_PT_RULE_MAX) {
			kfree(s);
			return -EINVAL;
		}
		opt = isolview_pt_parse_rule(s, &path, &flags);
		kfree(s);
		if (opt)
			return opt;
		for (i = 0; i < o->nr_pt_rules; i++) {
			if (!strcmp(o->pt_paths[i], path)) {
				kfree(path);
				return -EINVAL;
			}
		}
		o->pt_paths[o->nr_pt_rules] = path;
		o->pt_flags[o->nr_pt_rules] = flags;
		o->nr_pt_rules++;
		return 0;
	}
	case Opt_pt_hide: {
		unsigned int i;

		if (o->nr_pt_hides >= ISO_PT_HIDE_MAX ||
		    !isolview_pt_valid_path(s)) {
			kfree(s);
			return -EINVAL;
		}
		for (i = 0; i < o->nr_pt_hides; i++) {
			if (!strcmp(o->pt_hides[i], s)) {
				kfree(s);
				return 0;
			}
		}
		o->pt_hides[o->nr_pt_hides++] = s;
		return 0;
	}
	case Opt_pt_allow: {
		unsigned int i;

		if (o->nr_pt_allows >= ISO_PT_ALLOW_MAX ||
		    !isolview_pt_valid_path(s)) {
			kfree(s);
			return -EINVAL;
		}
		for (i = 0; i < o->nr_pt_allows; i++) {
			if (!strcmp(o->pt_allows[i], s)) {
				kfree(s);
				return 0;
			}
		}
		o->pt_allows[o->nr_pt_allows++] = s;
		return 0;
	}
	case Opt_boot_id:
		if (!isolview_valid_uuid(s)) {
			kfree(s);
			return -EINVAL;
		}
		kfree(o->boot_id);
		o->boot_id = s;
		break;
	case Opt_uts_release:
		if (!s[0] || strlen(s) >= 65 || strchr(s, '\n') || strchr(s, '\r')) {
			kfree(s);
			return -EINVAL;
		}
		kfree(o->uts_release);
		o->uts_release = s;
		break;
	case Opt_uts_version:
		if (!s[0] || strlen(s) >= 65 || strchr(s, '\n') || strchr(s, '\r')) {
			kfree(s);
			return -EINVAL;
		}
		kfree(o->uts_version);
		o->uts_version = s;
		break;
	case Opt_gpu_node:
		if (!s[0] || strlen(s) >= 64 || strchr(s, '/') || strstr(s, "..") ||
		    strchr(s, '\n') || strchr(s, '\r')) {
			kfree(s);
			return -EINVAL;
		}
		kfree(o->gpu_node);
		o->gpu_node = s;
		break;
	case Opt_bat_node:
		if (!s[0] || strlen(s) >= 64 || strchr(s, '/') || strstr(s, "..") ||
		    strchr(s, '\n') || strchr(s, '\r')) {
			kfree(s);
			return -EINVAL;
		}
		kfree(o->bat_node);
		o->bat_node = s;
		break;
	case Opt_view:
		kfree(o->view);
		o->view = s;
		break;
	case Opt_nodes:
		kfree(o->nodes);
		o->nodes = s;
		break;
	case Opt_scope:
		kfree(o->scope);
		o->scope = s;
		break;
	case Opt_base:
		kfree(o->base);
		o->base = s;
		break;
	case Opt_delta:
		kfree(o->delta);
		o->delta = s;
		break;
	case Opt_live:
		kfree(o->live);
		o->live = s;
		break;
	case Opt_mntinfo:
		kfree(o->mntinfo);
		o->mntinfo = s;
		break;
	case Opt_servelist:
		kfree(o->servelist);
		o->servelist = s;
		break;
	default:
		kfree(s);
		return -EINVAL;
	}
	return 0;
}

static int isolview_statfs(struct dentry *dentry, struct kstatfs *buf)
{
	struct inode *inode = d_inode(dentry);
	struct isolview_backend *be;
	struct kstatfs live;

	if (!inode || !iso_inode_obj(inode))
		return -ESTALE;
	be = iso_inode_obj(inode)->backend;

	/* Report the captured M-row mount type, fsid and flags. */
	buf->f_type = be->mnt.f_type;
	buf->f_fsid.val[0] = be->mnt.fsid[0];
	buf->f_fsid.val[1] = be->mnt.fsid[1];
	buf->f_namelen = ISOLVIEW_NAME_MAX;
	buf->f_flags = be->mnt.f_flags;

	/* F3: per-view internal virtual storage pool for /data and /storage. */
	if (be->info->space.enabled && isolview_space_owns(be)) {
		isolview_space_statfs(be->info, be, buf);
		return 0;
	}

	/* Forward statfs for live passthrough rules (e.g. /dev -> tmpfs, /apex). */
	{
		struct iso_object *obj = iso_inode_obj(inode);
		struct path fp;

		if (obj->pt_rule && fwd_get(obj, &fp)) {
			struct kstatfs pt_live = {};
			const struct cred *old = override_creds(be->info->cred);
			int ret = vfs_statfs(&fp, &pt_live);

			revert_creds(old);
			path_put(&fp);
			if (!ret) {
				*buf = pt_live;
				return 0;
			}
		}
	}

	/*
	 * Start with the backing filesystem's current free space and add back
	 * the blocks charged to other containers (sum of curspace / 4096).
	 * This keeps the view's own writes and system activity visible.
	 * Adjust bavail by the same amount. Use live f_files and f_ffree.
	 * Fall back to the captured M row if the backing source is unavailable.
	 */
	if (be->statfs_root.dentry) {
		const struct cred *old = override_creds(be->info->cred);
		int ret = vfs_statfs(&be->statfs_root, &live);

		revert_creds(old);
		if (!ret) {
			long add = isolation_proj_foreign_delta_blocks(
					be->statfs_root.dentry->d_sb);
			u64 add_blk;

			if (add < 0)
				add = 0;
			add_blk = live.f_bsize ?
				  div64_u64((u64)add * 4096ULL, live.f_bsize) :
				  (u64)add;
			buf->f_bsize = live.f_bsize;
			buf->f_frsize = live.f_frsize ? live.f_frsize : live.f_bsize;
			buf->f_blocks = live.f_blocks;
			buf->f_bfree = min_t(u64, live.f_bfree + add_blk,
					     live.f_blocks);
			buf->f_bavail = min_t(u64, live.f_bavail + add_blk,
					      buf->f_bfree);
			buf->f_files = live.f_files;
			buf->f_ffree = live.f_ffree;
			return 0;
		}
	}

	buf->f_bsize = be->mnt.f_bsize;
	buf->f_blocks = be->mnt.f_blocks;
	buf->f_bfree = be->mnt.f_bfree;
	buf->f_bavail = be->mnt.f_bavail;
	buf->f_files = be->mnt.f_files;
	buf->f_ffree = be->mnt.f_ffree;
	buf->f_frsize = be->mnt.f_bsize;
	return 0;
}

static int isolview_show_options(struct seq_file *m, struct dentry *root)
{
	struct isolview_info *info = root->d_sb->s_fs_info;
	struct isolview_backend *be;

	if (!info)
		return 0;
	be = iso_primary(info);
	if (be->nodes_str)
		seq_show_option(m, "nodes", be->nodes_str);
	if (be->scope)
		seq_show_option(m, "scope", be->scope);
	if (be->delta_abs)
		seq_show_option(m, "delta", be->delta_abs);
	if (be->live_str)
		seq_show_option(m, "live", be->live_str);
	if (info->servelist_str)
		seq_show_option(m, "servelist", info->servelist_str);
	if (be->casefold_default)
		seq_puts(m, ",casefold=1");
	{
		unsigned int i;

		for (i = 0; i < info->nr_apk_pkgs; i++)
			seq_show_option(m, "apk_pkg", info->apk_pkgs[i]);
		for (i = 0; i < info->nr_pt_rules; i++)
			seq_show_option(m, "pt", info->pt_rules[i].path);
	}
	return 0;
}

static void isolview_put_super(struct super_block *sb);

/* Resolve only the backing path. The kernel handles quota decisions.
 * Without forwarding or get_dqblk, queries fall back to ENOSYS. */
static const struct quotactl_ops isolview_qops = {
	.resolve_quota_target	= isolview_quota_target,
};

const struct super_operations isolview_sops = {
	.statfs		= isolview_statfs,
	.show_options	= isolview_show_options,
	.drop_inode	= generic_delete_inode,
	.evict_inode	= isolview_evict_inode,
	.put_super	= isolview_put_super,
};

static void isolview_opts_free(struct isolview_opts *o)
{
	unsigned int i;

	if (!o)
		return;
	for (i = 0; i < ARRAY_SIZE(o->regions); i++) {
		kfree(o->regions[i]);
		kfree(o->region_bases[i]);
	}
	for (i = 0; i < o->nr_apk_pkgs; i++)
		kfree(o->apk_pkgs[i]);
	for (i = 0; i < o->nr_pt_rules; i++)
		kfree(o->pt_paths[i]);
	for (i = 0; i < o->nr_pt_hides; i++)
		kfree(o->pt_hides[i]);
	for (i = 0; i < o->nr_pt_allows; i++)
		kfree(o->pt_allows[i]);
	kfree(o->nodes);
	kfree(o->scope);
	kfree(o->base);
	kfree(o->delta);
	kfree(o->live);
	kfree(o->mntinfo);
	kfree(o->servelist);
	kfree(o->boot_id);
	kfree(o->uts_release);
	kfree(o->uts_version);
	kfree(o->gpu_node);
	kfree(o->bat_node);
	kfree(o->view);
	kfree(o);
}

/* A partially initialized backend belongs to info as well. */
static int isolview_backend_init(struct isolview_backend *be,
				 struct isolview_info *info,
				 const char *scope, const char *live,
				 const char *nodes, const char *base,
				 const char *delta)
{
	int ret;

	be->info = info;
	be->scope = kstrdup(scope, GFP_KERNEL);
	if (!be->scope)
		return -ENOMEM;
	be->scope_len = strlen(be->scope);
	be->nodes_str = kstrdup(nodes, GFP_KERNEL);
	if (!be->nodes_str)
		return -ENOMEM;
	if (live) {
		be->live_str = kstrdup(live, GFP_KERNEL);
		if (!be->live_str)
			return -ENOMEM;
	}

	/* Pin and validate the EROFS content source before importing rows. */
	if (base) {
		ret = kern_path(base, LOOKUP_FOLLOW, &be->base_root);
		if (ret)
			return ret;
		if (be->base_root.dentry->d_sb->s_magic != EROFS_SUPER_MAGIC_V1)
			return -EINVAL;
	}

	if (live) {
		struct file *lf;

		ret = kern_path(live, LOOKUP_FOLLOW, &be->live_root);
		if (ret)
			return ret;
		/* Keep the original mount pinned across the root move. */
		lf = filp_open(live, O_PATH, 0);
		if (IS_ERR(lf))
			pr_warn("isolview: filp_open(%s) failed rc=%ld\n",
				live, PTR_ERR(lf));
		else
			be->live_root_file = lf;
	}

	if (delta) {
		be->delta_abs = kstrdup(delta, GFP_KERNEL);
		if (!be->delta_abs)
			return -ENOMEM;
		/* The root scope uses the delta directory itself. */
		if (scope[1] != '\0')
			be->delta_root_str = kasprintf(GFP_KERNEL, "%s%s",
							be->delta_abs, scope);
		else
			be->delta_root_str = kstrdup(be->delta_abs, GFP_KERNEL);
		if (!be->delta_root_str)
			return -ENOMEM;
	}
	return 0;
}

static void isolview_backend_release(struct isolview_backend *be)
{
	if (be->delta_root.dentry)
		path_put(&be->delta_root);
	if (be->base_root.dentry)
		path_put(&be->base_root);
	if (be->statfs_root.dentry)
		path_put(&be->statfs_root);
	if (be->live_root.dentry)
		path_put(&be->live_root);
	if (be->live_root_file)
		fput(be->live_root_file);
	kfree(be->scope);
	kfree(be->nodes_str);
	kfree(be->live_str);
	kfree(be->delta_abs);
	kfree(be->delta_root_str);
}

/* Shared by fill_super failure and put_super. Drop nodes before their anchors. */
static void isolview_info_release(struct isolview_info *info)
{
	unsigned int i;

	if (info->view_ns)
		isolation_view_detach(info->view_ns, info->view_cookie);
	isolview_faces_free(info);
	isolview_tree_free(info);
	if (info->cred)
		put_cred(info->cred);
	for (i = 0; i < info->nr_backends; i++)
		isolview_backend_release(&info->backends[i]);
	if (info->real_root.dentry)
		path_put(&info->real_root);
	if (info->sys_root.dentry)
		path_put(&info->sys_root);
	isolview_pt_release(info);
	for (i = 0; i < info->nr_apk_pkgs; i++)
		kfree(info->apk_pkgs[i]);
	kfree(info->apk_pkgs);
	isolview_dyn_exit(info);
	isolview_snapshot_release(info);
	isolation_view_res_put(info->res);
	kfree(info);
}

/* Count from setup through teardown, independently of registry unlink. */
static atomic_t active_instances = ATOMIC_INIT(0);

int isolview_active_instances(void)
{
	return atomic_read(&active_instances);
}

static int isolview_fill_super(struct super_block *sb, struct fs_context *fc)
{
	/* sget_fc() moves fc->s_fs_info to sb->s_fs_info and clears fc
	 * before fill_super runs (fs/super.c:604-612) -- same shape as
	 * ramfs_fill_super().  Take ownership immediately so kill_sb()
	 * never sees the opts as an isolview_info on failure paths. */
	struct isolview_opts *o = sb->s_fs_info;
	struct mnt_namespace *ns = current->nsproxy ? current->nsproxy->mnt_ns : NULL;
	struct isolview_info *info;
	struct isolview_res *res;
	struct isolview_backend *be;
	const char *nodes, *base, *delta, *mntinfo, *servelist;
	struct inode *root;
	unsigned int i;
	int ret;

	sb->s_fs_info = NULL;
	if (!ns || !o || !o->scope || o->scope[0] != '/') {
		isolview_opts_free(o);
		return -EINVAL;
	}

	if (!isolview_regions_valid(o)) {
		isolview_opts_free(o);
		return -EINVAL;
	}
	info = kzalloc(struct_size(info, backends, 1 + o->nr_regions), GFP_KERNEL);
	if (!info) {
		isolview_opts_free(o);
		return -ENOMEM;
	}
	info->nr_backends = 1 + o->nr_regions;
	atomic_inc(&active_instances);
	atomic64_set(&info->new_ino, 0);
	spin_lock_init(&info->tree_lock);
	INIT_LIST_HEAD(&info->nodes);
	INIT_LIST_HEAD(&info->objects);
	/* Borrow immutable defaults until the mount owns its paths. */
	nodes = o->nodes;
	base = o->base;
	delta = o->delta;
	mntinfo = o->mntinfo;
	servelist = o->servelist;
	if (o->view) {
		res = isolation_view_res_get(o->view);
		if (IS_ERR(res)) {
			ret = PTR_ERR(res);
			goto out_err;
		}
		info->res = res;
		nodes = nodes ?: res->mntmap;
		base = base ?: res->baseline;
		delta = delta ?: res->delta;
		if ((mntinfo && res->mntinfo && strcmp(mntinfo, res->mntinfo)) ||
		    (servelist && res->servelist && strcmp(servelist, res->servelist))) {
			ret = -EINVAL;
			goto out_err;
		}
		mntinfo = mntinfo ?: res->mntinfo;
		servelist = servelist ?: res->servelist;
	}
	if (!nodes) {
		ret = -EINVAL;
		goto out_err;
	}
	be = iso_primary(info);
	be->casefold_default = !!o->casefold;
	ret = isolview_backend_init(be, info, o->scope, o->live, nodes, base, delta);
	if (ret)
		goto out_err;

	for (i = 0; i < o->nr_regions; i++) {
		const char *scope = region_scopes[i];
		const char *live = !strcmp(scope, "/proc") ? "/mnt/.rp" : scope;
		const char *rbase = o->region_bases[i] ? o->region_bases[i] : base;

		ret = isolview_backend_init(&info->backends[i + 1], info,
					    scope, live, o->regions[i], rbase, delta);
		if (ret)
			goto out_err;
	}

	ret = isolview_snapshot_load(info, mntinfo, servelist);
	if (ret)
		goto out_err;
	ret = isolview_tree_load(info);
	if (ret)
		goto out_err;

	/* Transfer validated /data/app APK package whitelist. */
	if (o->nr_apk_pkgs) {
		info->apk_pkgs = kcalloc(o->nr_apk_pkgs, sizeof(char *), GFP_KERNEL);
		if (!info->apk_pkgs) {
			ret = -ENOMEM;
			goto out_err;
		}
		for (i = 0; i < o->nr_apk_pkgs; i++) {
			info->apk_pkgs[i] = o->apk_pkgs[i];
			o->apk_pkgs[i] = NULL;
		}
		info->nr_apk_pkgs = o->nr_apk_pkgs;
		o->nr_apk_pkgs = 0;
	}

	/* Transfer pt= rules; auto-register /data/app when apk_pkg= is used alone. */
	{
		bool need_apk_rule = info->nr_apk_pkgs > 0;
		unsigned int total;

		for (i = 0; i < o->nr_pt_rules; i++) {
			if (!strcmp(o->pt_paths[i], "/data/app")) {
				need_apk_rule = false;
				if (info->nr_apk_pkgs > 0)
					o->pt_flags[i] |= ISO_PT_CROSS_MNT |
							  ISO_PT_REAL_MMAP |
							  ISO_PT_APK_WHITELIST;
			}
		}
		total = o->nr_pt_rules + (need_apk_rule ? 1 : 0);
		if (total) {
			info->pt_rules = kcalloc(total, sizeof(*info->pt_rules), GFP_KERNEL);
			if (!info->pt_rules) {
				ret = -ENOMEM;
				goto out_err;
			}
			for (i = 0; i < o->nr_pt_rules; i++) {
				info->pt_rules[i].path = o->pt_paths[i];
				info->pt_rules[i].flags = o->pt_flags[i];
				o->pt_paths[i] = NULL;
			}
			info->nr_pt_rules = o->nr_pt_rules;
			o->nr_pt_rules = 0;
			if (need_apk_rule) {
				char *ap = kstrdup("/data/app", GFP_KERNEL);

				if (!ap) {
					ret = -ENOMEM;
					goto out_err;
				}
				info->pt_rules[info->nr_pt_rules].path = ap;
				info->pt_rules[info->nr_pt_rules].flags =
					ISO_PT_RO | ISO_PT_CROSS_MNT |
					ISO_PT_REAL_MMAP | ISO_PT_APK_WHITELIST;
				info->nr_pt_rules++;
			}
		}
	}

	if (o->nr_pt_hides) {
		info->pt_hides = kcalloc(o->nr_pt_hides, sizeof(char *), GFP_KERNEL);
		if (!info->pt_hides) {
			ret = -ENOMEM;
			goto out_err;
		}
		for (i = 0; i < o->nr_pt_hides; i++) {
			info->pt_hides[i] = o->pt_hides[i];
			o->pt_hides[i] = NULL;
		}
		info->nr_pt_hides = o->nr_pt_hides;
		o->nr_pt_hides = 0;
	}

	if (o->nr_pt_allows) {
		info->pt_allows = kcalloc(o->nr_pt_allows, sizeof(char *), GFP_KERNEL);
		if (!info->pt_allows) {
			ret = -ENOMEM;
			goto out_err;
		}
		for (i = 0; i < o->nr_pt_allows; i++) {
			info->pt_allows[i] = o->pt_allows[i];
			o->pt_allows[i] = NULL;
		}
		info->nr_pt_allows = o->nr_pt_allows;
		o->nr_pt_allows = 0;
	}

	/* cred, real_root & sys_root run before pt_init/serve_pass/dyn_init so
	 * mount-time and runtime host sysfs reads survive MNT_DETACH of old root. */
	info->cred = get_current_cred();
	if (kern_path("/", 0, &info->real_root))
		info->real_root.dentry = NULL;
	if (kern_path("/sys", 0, &info->sys_root))
		info->sys_root.dentry = NULL;
	ret = isolview_pt_init(info);
	if (ret)
		goto out_err;

	ret = isolview_serve_pass(info);	/* Apply the manifest once. */
	isolview_serve_free(info);
	if (ret)
		goto out_err;

	if (o->gpu_node &&
	    (!o->gpu_node[0] || !strcmp(o->gpu_node, ".") ||
	     !strcmp(o->gpu_node, "..") || strchr(o->gpu_node, '/'))) {
		ret = -EINVAL;
		goto out_err;
	}
	if (o->bat_node &&
	    (!o->bat_node[0] || !strcmp(o->bat_node, ".") ||
	     !strcmp(o->bat_node, "..") || strchr(o->bat_node, '/'))) {
		ret = -EINVAL;
		goto out_err;
	}
	strscpy(info->gpu_node, o->gpu_node ? o->gpu_node : "1f000000.mali",
		sizeof(info->gpu_node));
	strscpy(info->bat_node, o->bat_node ? o->bat_node : "google,battery",
		sizeof(info->bat_node));

	info->dyn = o->dyn;
	ret = isolview_dyn_init(info);
	if (ret)
		goto out_err;

	if (o->boot_id) {
		strscpy(info->view_boot_id, o->boot_id,
			sizeof(info->view_boot_id));
		ret = isolview_boot_id_init(info);
		if (ret)
			goto out_err;
	}
	if (o->uts_release)
		strscpy(info->uts_release, o->uts_release,
			sizeof(info->uts_release));
	if (o->uts_version)
		strscpy(info->uts_version, o->uts_version,
			sizeof(info->uts_version));

	/* Only a uniformly read-only tree can use the superblock barrier.
	 * Never clear a caller-supplied SB_RDONLY on a mixed mount.
	 */
	for (i = 0; i < info->nr_backends; i++) {
		if (i <= ISO_STATIC_COUNT && info->nr_backends > 1 &&
		    !(info->backends[i].mnt.f_flags & ST_RDONLY)) {
			ret = -EINVAL;
			goto out_err;
		}
		if (!(info->backends[i].mnt.f_flags & ST_RDONLY))
			break;
	}
	if (i == info->nr_backends)
		sb->s_flags |= SB_RDONLY;
	/* Bind existing delta entries before enforcing exclusive access at mount time. */
	for (i = 0; i < info->nr_backends; i++) {
		struct isolview_backend *region = &info->backends[i];

		ret = delta_scan_root(region);
		if (ret)
			goto out_err;
		if (kern_path(region->scope, LOOKUP_FOLLOW, &region->statfs_root))
			region->statfs_root = (struct path){};
	}

	info->space = o->space;
	isolview_space_init(info);

	sb->s_magic = ISOLVIEW_MAGIC;
	sb->s_op = &isolview_sops;
	sb->s_d_op = &isolview_dentry_ops;
	sb->s_xattr = isolview_xattr_handlers;
	sb->s_time_gran = 1;
	sb->s_maxbytes = MAX_LFS_FILESIZE;
	sb->s_blocksize = PAGE_SIZE;
	sb->s_blocksize_bits = PAGE_SHIFT;
	sb->s_fs_info = info;

	root = isolview_iget(sb, info->root);
	if (IS_ERR(root)) {
		ret = PTR_ERR(root);
		goto out_err;
	}
	sb->s_root = d_make_root(root);
	if (!sb->s_root) {
		ret = -ENOMEM;
		goto out_err;
	}

	/* D-12: instance identity is the captured mount identity.  The
	 * anon dev handed out by get_anon_bdev must be given back under
	 * its own number at kill_sb (kill_anon_super frees s_dev).
	 * Override s_dev only after the last fallible step. Restore it in kill_sb. */
	info->anon_dev = sb->s_dev;
	{
		dev_t mdev = MKDEV(be->mnt.dev_major, be->mnt.dev_minor);

		if (mdev)
			sb->s_dev = mdev;
	}
	strscpy(sb->s_id, be->mnt.s_id, sizeof(sb->s_id));
	sb->s_qcop = &isolview_qops;
	sb->s_quota_types = (1 << USRQUOTA) | (1 << GRPQUOTA) | (1 << PRJQUOTA);
	/* Once s_root exists, vfs_get_super() tears down a failed mount
	 * through kill_sb. Only a successful attach owns a matching detach.
	 */
	ret = isolation_view_attach(ns, info->res, &info->view_cookie);
	if (!ret)
		info->view_ns = ns;
	isolview_opts_free(o);
	return ret;

out_err:
	/* Share teardown with put_super so both paths release the same resources. */
	sb->s_fs_info = NULL;
	isolview_opts_free(o);
	isolview_info_release(info);
	atomic_dec(&active_instances);
	return ret;
}
static int isolview_get_tree(struct fs_context *fc)
{
	return get_tree_nodev(fc, isolview_fill_super);
}

static void isolview_free_fc(struct fs_context *fc)
{
	/* Use the fill_super cleanup for all options, including live, mntinfo and servelist. */
	isolview_opts_free(fc->s_fs_info);
}

static const struct fs_context_operations isolview_context_ops = {
	.free		= isolview_free_fc,
	.parse_param	= isolview_parse_param,
	.get_tree	= isolview_get_tree,
};

static int isolview_init_fs_context(struct fs_context *fc)
{
	struct isolview_opts *o = kzalloc(sizeof(*o), GFP_KERNEL);

	if (!o)
		return -ENOMEM;
	fc->s_fs_info = o;
	fc->ops = &isolview_context_ops;
	return 0;
}

/* Follow the overlayfs teardown order (fs/overlayfs/super.c).
 * kill_anon_super avoids the d_genocide bookkeeping cycle.
 * Like ovl_put_super, release private data only after shrinking and
 * evicting inodes so i_private stays valid throughout eviction. */
static void isolview_put_super(struct super_block *sb)
{
	struct isolview_info *info = sb->s_fs_info;

	if (info) {
		sb->s_fs_info = NULL;
		/* kill_sb has already restored s_dev for kill_anon_super.
		 * Share isolview_info_release with the fill_super error path
		 * to release view_ns, devmap, faces, the tree, credentials,
		 * all path references (including live_root) and allocated buffers. */
		isolview_info_release(info);
	}
}

static void isolview_kill_sb(struct super_block *sb)
{
	struct isolview_info *info = sb->s_fs_info;

	/*
	 * kill_anon_super saves s_dev before shutdown. Restore the allocated
	 * anonymous device number here to avoid freeing the captured number,
	 * which may belong to another instance or trigger an ida_free warning.
	 */
	if (info)
		sb->s_dev = info->anon_dev;
	kill_anon_super(sb);
	/* Pre-root failures already dropped their count in out_err. */
	if (info)
		atomic_dec(&active_instances);
}

static struct file_system_type isolview_fs_type = {
	.name		= "isolview",
	.init_fs_context = isolview_init_fs_context,
	.parameters	= isolview_fs_parameters,
	.kill_sb	= isolview_kill_sb,
	.owner		= THIS_MODULE,
};

/* ========== Instance readout iterator ==========
 * Walk live isolview instances mounted into @ns and report each one's
 * mount-option identity (scope, base, delta) plus its anon dev.  Zero
 * ownership crossing: every field is the info's own, read while the
 * superblock is pinned (iterate_supers_type holds s_umount).  Sleeps
 * (d_path) -- callers must NOT hold isolation_views_lock: fill_super
 * nests that mutex under s_umount, so holding both here would invert
 * the order. */
struct isol_iter_arg {
	struct mnt_namespace *ns;
	int (*fn)(const struct isolview_inst_info *inst, void *ctx);
	void *ctx;
	int n;
};

static void isol_iter_one(struct super_block *sb, void *p)
{
	struct isol_iter_arg *a = p;
	struct isolview_info *info = sb->s_fs_info;
	struct isolview_inst_info inst;
	struct isolview_backend *be;
	char *bbuf, *bstr;
	char dyn_buf[96], space_buf[96];

	if (!info || info->view_ns != a->ns)
		return;
	/* One I row per logical scope. Shared anon dev identifies one mount. */
	for (be = info->backends; be < info->backends + info->nr_backends; be++) {
		bstr = "";
		bbuf = kmalloc(PATH_MAX, GFP_KERNEL);
		if (bbuf && be->base_root.dentry) {
			char *r = d_path(&be->base_root, bbuf, PATH_MAX);

			if (!IS_ERR(r))
				bstr = r;
		}
		inst.sdev = info->anon_dev;
		inst.scope = be->scope ? be->scope : "";
		inst.base = bstr;
		inst.delta = be->delta_abs ? be->delta_abs : "";
		inst.nodes = be->nodes_str ? be->nodes_str : "";
		inst.live = be->live_str ? be->live_str : "";
		inst.servelist = info->servelist_str ? info->servelist_str : "";
		if (be == info->backends) {
			inst.boot_id = info->view_boot_id;
			if (info->dyn.enabled)
				snprintf(dyn_buf, sizeof(dyn_buf),
					 "1,%u,%lld,%u,%d,%u",
					 info->dyn.mem_total_mb,
					 (long long)info->dyn.uptime_off_sec,
					 info->dyn.batt_cap,
					 info->dyn.temp_off_mc,
					 info->dyn.gpu_bias);
			else
				dyn_buf[0] = '\0';
			if (info->space.enabled)
				snprintf(space_buf, sizeof(space_buf),
					 "1,%u,%u,%u,%u,%u",
					 info->space.total_mb,
					 info->space.base_mb,
					 info->space.rsv_mb,
					 info->space.enforce ? 1U : 0U,
					 info->space.clamp_phys ? 1U : 0U);
			else
				space_buf[0] = '\0';
			inst.dyn = dyn_buf;
			inst.space = space_buf;
		} else {
			inst.boot_id = "";
			inst.dyn = "";
			inst.space = "";
		}
		a->n++;
		a->fn(&inst, a->ctx);
		kfree(bbuf);
	}
}

int isolview_iter_instances(struct mnt_namespace *ns,
			    int (*fn)(const struct isolview_inst_info *inst,
				      void *ctx),
			    void *ctx)
{
	struct isol_iter_arg a = { .ns = ns, .fn = fn, .ctx = ctx };

	if (!ns || !fn)
		return 0;
	iterate_supers_type(&isolview_fs_type, isol_iter_one, &a);
	return a.n;
}
EXPORT_SYMBOL_GPL(isolview_iter_instances);

struct isol_pkg_find {
	const char *pkg;
	struct mnt_namespace *ns;
};

static void isol_find_pkg_one(struct super_block *sb, void *arg)
{
	struct isol_pkg_find *f = arg;
	struct isolview_info *info = sb->s_fs_info;
	unsigned int i;

	if (f->ns || !info || !info->view_ns)
		return;
	for (i = 0; i < info->nr_apk_pkgs; i++) {
		if (info->apk_pkgs[i] && !strcmp(info->apk_pkgs[i], f->pkg)) {
			get_mnt_ns(info->view_ns);
			f->ns = info->view_ns;
			return;
		}
	}
}

struct mnt_namespace *isolview_find_ns_for_pkg(const char *pkg)
{
	struct isol_pkg_find f = { .pkg = pkg, .ns = NULL };

	if (!pkg || !*pkg)
		return NULL;
	iterate_supers_type(&isolview_fs_type, isol_find_pkg_one, &f);
	return f.ns;
}
EXPORT_SYMBOL_GPL(isolview_find_ns_for_pkg);

static int __init isolview_init(void)
{
	int ret;

	ret = isolview_cache_init();
	if (ret)
		return ret;
	ret = register_filesystem(&isolview_fs_type);
	if (ret)
		isolview_cache_destroy();
	return ret;
}

static void __exit isolview_exit(void)
{
	unregister_filesystem(&isolview_fs_type);
	isolview_cache_destroy();
}

module_init(isolview_init);
module_exit(isolview_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("isolview identity superblock (base+delta single-source view)");

bool isolview_uts_fill(struct new_utsname *name)
{
	struct path root;
	struct super_block *sb;
	struct isolview_info *info;
	bool applied = false;

	if (!current->fs || !name)
		return false;
	get_fs_root(current->fs, &root);
	sb = root.mnt ? root.mnt->mnt_sb : NULL;
	if (sb && sb->s_op == &isolview_sops) {
		info = sb->s_fs_info;
		if (info && (info->uts_release[0] || info->uts_version[0])) {
			if (info->uts_release[0])
				strscpy(name->release, info->uts_release,
					sizeof(name->release));
			if (info->uts_version[0])
				strscpy(name->version, info->uts_version,
					sizeof(name->version));
			applied = true;
		}
	}
	path_put(&root);
	return applied;
}
EXPORT_SYMBOL_GPL(isolview_uts_fill);
