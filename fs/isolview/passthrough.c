// SPDX-License-Identifier: GPL-2.0
/*
 * IsolView: Android kernel-level filesystem view isolation
 * Copyright (C) 2026 BaoMaoCat
 *
 * Unified read-only live passthrough engine.
 *
 * A mount declares subtrees via pt=<path>[:flag1+flag2...] (or legacy
 * apk_pkg=<pkg>, which auto-registers /data/app with the APK whitelist
 * policy).  Each node in a passthrough subtree borrows its immutable
 * iso_pt_rule pointer and depth, avoiding per-path special cases in
 * namei.c, inode.c, and delta.c.
 */
#include <linux/cred.h>
#include <linux/ctype.h>
#include <linux/dcache.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/mount.h>
#include <linux/namei.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "isolview.h"

/* ---------- rule parsing ---------- */

bool isolview_pt_valid_path(const char *path)
{
	const char *p, *seg;
	size_t len = strlen(path);

	if (len < 2 || path[0] != '/' || path[len - 1] == '/')
		return false;
	if (strchr(path, ','))
		return false;
	p = path + 1;
	while (*p) {
		size_t slen;

		seg = p;
		while (*p && *p != '/')
			p++;
		slen = p - seg;
		if (!slen)
			return false;
		if (slen == 1 && seg[0] == '.')
			return false;
		if (slen == 2 && seg[0] == '.' && seg[1] == '.')
			return false;
		if (*p == '/')
			p++;
	}
	return true;
}

static int pt_parse_flags(const char *str, u32 *flags_out)
{
	u32 flags = 0;
	const char *p = str;

	if (!*p)
		return -EINVAL;
	while (*p) {
		const char *end = strchr(p, '+');
		size_t len = end ? (size_t)(end - p) : strlen(p);

		if (!len)
			return -EINVAL;
		if (len == 2 && !memcmp(p, "ro", 2))
			flags |= ISO_PT_RO;
		else if (len == 4 && !memcmp(p, "xmnt", 4))
			flags |= ISO_PT_CROSS_MNT;
		else if (len == 5 && !memcmp(p, "rmmap", 5))
			flags |= ISO_PT_REAL_MMAP;
		else if (len == 5 && !memcmp(p, "reval", 5))
			flags |= ISO_PT_REVAL_PATH;
		else if (len == 3 && !memcmp(p, "dev", 3))
			flags |= ISO_PT_DEV | ISO_PT_REAL_MMAP;
		else if (len == 2 && !memcmp(p, "wl", 2))
			flags |= ISO_PT_DEV_WL;
		else if (len == 3 && !memcmp(p, "apk", 3))
			flags |= ISO_PT_APK_WHITELIST | ISO_PT_RO |
				 ISO_PT_CROSS_MNT | ISO_PT_REAL_MMAP;
		else
			return -EINVAL;
		if (!end)
			break;
		p = end + 1;
	}
	if (!(flags & (ISO_PT_RO | ISO_PT_DEV)))
		return -EINVAL;
	if ((flags & ISO_PT_DEV_WL) && !(flags & ISO_PT_DEV))
		return -EINVAL;
	*flags_out = flags;
	return 0;
}

int isolview_pt_parse_rule(const char *spec, char **path_out, u32 *flags_out)
{
	const char *colon = strchr(spec, ':');
	u32 flags = ISO_PT_RO;
	char *path;
	int ret;

	if (colon) {
		if (strchr(colon + 1, ':'))
			return -EINVAL;
		path = kmemdup_nul(spec, colon - spec, GFP_KERNEL);
		if (!path)
			return -ENOMEM;
		ret = pt_parse_flags(colon + 1, &flags);
		if (ret) {
			kfree(path);
			return ret;
		}
	} else {
		path = kstrdup(spec, GFP_KERNEL);
		if (!path)
			return -ENOMEM;
	}
	if (!isolview_pt_valid_path(path)) {
		kfree(path);
		return -EINVAL;
	}
	*path_out = path;
	*flags_out = flags;
	return 0;
}

/* ---------- shared child resolution ---------- */

/* Uniform refcount contract: returns 0 with both out->mnt and out->dentry pinned. */
int isolview_pt_resolve_child(const struct iso_pt_rule *rule,
			    const struct path *base,
			    const char *name, int len,
			    struct path *out)
{
	struct dentry *d;
	int ret;

	if (rule->flags & ISO_PT_CROSS_MNT) {
		/* Cross host submounts (e.g. incremental-fs, APEX) without
		 * following final symlinks.
		 */
		ret = vfs_path_lookup(base->dentry, base->mnt, name, 0, out);
		if (ret)
			return ret;
		if (d_is_negative(out->dentry)) {
			path_put(out);
			return -ENOENT;
		}
		return 0;
	}

	inode_lock(base->dentry->d_inode);
	d = lookup_one_len(name, base->dentry, len);
	inode_unlock(base->dentry->d_inode);
	if (IS_ERR(d))
		return PTR_ERR(d);
	if (d_is_negative(d)) {
		dput(d);
		return -ENOENT;
	}
	out->dentry = d;
	out->mnt = mntget(base->mnt);
	return 0;
}

/* ---------- built-in /data/app APK whitelist policy ---------- */

static bool iso_apk_name_matches(struct isolview_info *info,
				 const char *name, int len)
{
	unsigned int i;

	if (len <= 0 || memchr(name, '/', len))
		return false;
	for (i = 0; i < info->nr_apk_pkgs; i++) {
		const char *pkg = info->apk_pkgs[i];
		size_t plen = strlen(pkg);

		if ((size_t)len > plen + 1 && !memcmp(name, pkg, plen) &&
		    name[plen] == '-')
			return true;
	}
	return false;
}

struct apk_scan_ctx {
	struct dir_context ctx;
	struct isolview_info *info;
	bool found;
};

static bool apk_hash_actor(struct dir_context *ctx, const char *name, int len,
			   loff_t offset, u64 ino, unsigned int d_type)
{
	struct apk_scan_ctx *ac = container_of(ctx, struct apk_scan_ctx, ctx);

	if ((len == 1 && name[0] == '.') ||
	    (len == 2 && name[0] == '.' && name[1] == '.'))
		return true;
	if (iso_apk_name_matches(ac->info, name, len)) {
		ac->found = true;
		return false;
	}
	return true;
}

/* Open hash dir with mount cred so --x app lookups can check ownership. */
static bool iso_apk_hash_allowed(struct isolview_info *info,
				 const struct path *hash_path)
{
	struct apk_scan_ctx ac = {
		.ctx.actor = apk_hash_actor,
		.info = info,
	};
	struct file *f;

	if (!hash_path->dentry || !d_is_dir(hash_path->dentry))
		return false;
	f = dentry_open(hash_path, O_RDONLY | O_DIRECTORY | O_NOATIME,
			info->cred);
	if (IS_ERR(f))
		return false;
	iterate_dir(f, &ac.ctx);
	fput(f);
	return ac.found;
}

static bool apk_allow_name(struct isolview_info *info, struct iso_node *dir,
			   const char *name, int len, u8 depth)
{
	if (depth == 1)
		return iso_apk_name_matches(info, name, len);
	return true;
}

static bool apk_allow_lookup(struct isolview_info *info, struct iso_node *parent,
			     const char *name, int len, u8 depth,
			     const struct path *real)
{
	if (depth == 0)
		return d_is_dir(real->dentry) &&
		       iso_apk_hash_allowed(info, real);
	if (depth == 1)
		return d_is_dir(real->dentry) &&
		       iso_apk_name_matches(info, name, len);
	return true;
}

static bool apk_need_filter_dir(u8 depth)
{
	return depth <= 1;
}

static bool apk_need_reval_path(u8 depth)
{
	return depth == 1;
}

static const struct iso_pt_ops iso_pt_apk_ops = {
	.allow_name		= apk_allow_name,
	.allow_lookup		= apk_allow_lookup,
	.need_filter_dir	= apk_need_filter_dir,
	.need_reval_path	= apk_need_reval_path,
};

/* ---------- built-in /dev allowlist policy ---------- */

static bool iso_pt_match_path(struct iso_node *parent, const char *name,
			      int len, const char *target_path);

static bool isolview_pt_allowed_extra(struct isolview_info *info,
				      struct iso_node *parent,
				      const char *name, int len)
{
	unsigned int i;

	if (!info->nr_pt_allows)
		return false;
	for (i = 0; i < info->nr_pt_allows; i++) {
		if (iso_pt_match_path(parent, name, len, info->pt_allows[i]))
			return true;
	}
	return false;
}

static bool iso_name_in_list(const char * const *list, unsigned int count,
			     const char *name, int len)
{
	unsigned int i;

	for (i = 0; i < count; i++) {
		if (strlen(list[i]) == (size_t)len &&
		    !memcmp(list[i], name, len))
			return true;
	}
	return false;
}

static bool dev_wl_allow_name(struct isolview_info *info, struct iso_node *dir,
			      const char *name, int len, u8 depth)
{
	static const char * const dev_root_allow[] = {
		/* Android bionic property area */
		"__properties__",
		/* POSIX / stdio */
		"null", "zero", "full", "random", "urandom",
		"tty", "ptmx", "fd", "stdin", "stdout", "stderr",
		/* Binder / IPC */
		"binder", "hwbinder", "vndbinder", "binderfs",
		/* Ashmem */
		"ashmem", "ashmem_ignore_unset_prot_exec",
		"ashmem_ignore_unset_prot_read", "ashmem_unpinning_enable",
		/* GPU / DMA / log */
		"mali0", "dma_heap", "g2d", "fimg2d", "pmsg0",
		/* Submount roots & socket dir */
		"pts", "blkio", "cpuctl", "cpuset", "socket",
	};
	static const char * const dev_sock_allow[] = {
		"logd", "logdr", "logdw",
		"dnsproxyd", "fwmarkd", "mdns",
		"property_service", "prng_seeder", "statsdw",
		"tombstoned_crash", "tombstoned_java_trace", "traced_producer",
	};

	if (isolview_pt_allowed_extra(info, dir, name, len))
		return true;
	if (depth == 0) {
		if (iso_name_in_list(dev_root_allow,
				     ARRAY_SIZE(dev_root_allow), name, len))
			return true;
		if (info->view_ashmem_name[0] &&
		    strlen(info->view_ashmem_name) == (size_t)len &&
		    !memcmp(info->view_ashmem_name, name, len))
			return true;
		if (info->host_ashmem_name[0] &&
		    strlen(info->host_ashmem_name) == (size_t)len &&
		    !memcmp(info->host_ashmem_name, name, len))
			return true;
		return false;
	}
	if (depth == 1) {
		if (!strcmp(dir->name, "socket"))
			return iso_name_in_list(dev_sock_allow,
						ARRAY_SIZE(dev_sock_allow),
						name, len);
		if (!strcmp(dir->name, "dma_heap"))
			return true;
		return true;
	}
	return true;
}

static bool dev_wl_need_filter_dir(u8 depth)
{
	return depth <= 1;
}

static const struct iso_pt_ops iso_pt_dev_wl_ops = {
	.allow_name		= dev_wl_allow_name,
	.need_filter_dir	= dev_wl_need_filter_dir,
};

/* ---------- lifecycle ---------- */

int isolview_pt_init(struct isolview_info *info)
{
	unsigned int i;

	for (i = 0; i < info->nr_pt_rules; i++) {
		struct iso_pt_rule *rule = &info->pt_rules[i];
		struct iso_node *node;
		int ret;

		if (rule->flags & ISO_PT_APK_WHITELIST) {
			if (!info->nr_apk_pkgs) {
				pr_err("isolview: pt=%s:apk requires apk_pkg=\n",
				       rule->path);
				return -EINVAL;
			}
			rule->ops = &iso_pt_apk_ops;
		} else if (rule->flags & ISO_PT_DEV_WL) {
			rule->ops = &iso_pt_dev_wl_ops;
		}
		{
			struct path real, old = {};
			struct kstat st;

			node = iso_find_abs(info->root, iso_primary(info)->scope,
					    rule->path);
			if (!node || !S_ISDIR(node->obj->mode)) {
				pr_err("isolview: pt=%s requires dir node\n",
				       rule->path);
				return -EINVAL;
			}
			/* Bind directly to the live host mountpoint so separate mounts
			 * (e.g. /linkerconfig, /apex) are visible without rbind into /mnt/.live.
			 */
			ret = kern_path(rule->path, LOOKUP_FOLLOW | LOOKUP_DIRECTORY,
					&real);
			if (ret) {
				pr_err("isolview: pt=%s kern_path failed rc=%d\n",
				       rule->path, ret);
				return ret;
			}
			if (vfs_getattr(&real, &st,
					STATX_BASIC_STATS | STATX_BTIME, 0)) {
				path_put(&real);
				return -ENOENT;
			}
			node_paint_attach(node, d_inode(real.dentry), &st);
			{
				dev_t vdev = isolview_dev_for_abs(info, rule->path);

				if (vdev)
					node->obj->dev = vdev;
			}
			iso_bind_lock(node->obj);
			old = node->obj->fwd;
			node->obj->fwd = real;
			node->obj->fwd_state = FWD_LIVE;
			node->obj->live_readonly = !!(rule->flags & (ISO_PT_RO | ISO_PT_DEV));
			node->obj->pt_rule = rule;
			node->obj->pt_depth = 0;
			iso_bind_unlock(node->obj);
			if (old.dentry)
				path_put(&old);
		}
	}
	return 0;
}

static bool iso_pt_match_path(struct iso_node *parent, const char *name,
			      int len, const char *hide_path)
{
	size_t hlen = strlen(hide_path);
	struct iso_node *cur;
	size_t pos;

	if (hlen < (size_t)len + 1 || memcmp(hide_path + hlen - len, name, len))
		return false;
	pos = hlen - len;
	if (!pos || hide_path[pos - 1] != '/')
		return false;
	pos--;
	if (parent) {
		struct isolview_info *info = iso_backend(parent)->info;

		iso_tree_lock(info);
		for (cur = parent; cur && cur->parent; cur = cur->parent) {
			size_t clen = strlen(cur->name);

			if (pos < clen + 1 ||
			    memcmp(hide_path + pos - clen, cur->name, clen)) {
				iso_tree_unlock(info);
				return false;
			}
			pos -= clen;
			if (!pos || hide_path[pos - 1] != '/') {
				iso_tree_unlock(info);
				return false;
			}
			pos--;
		}
		iso_tree_unlock(info);
	}
	return pos == 0;
}

bool isolview_pt_hidden(struct isolview_info *info, struct iso_node *parent,
			const char *name, int len)
{
	unsigned int i;

	if (!info->nr_pt_hides)
		return false;
	for (i = 0; i < info->nr_pt_hides; i++) {
		if (iso_pt_match_path(parent, name, len, info->pt_hides[i]))
			return true;
	}
	return false;
}

bool isolview_valid_uuid(const char *s)
{
	int i;

	if (!s || strlen(s) != 36)
		return false;
	for (i = 0; i < 36; i++) {
		char c = s[i];

		if (i == 8 || i == 13 || i == 18 || i == 23) {
			if (c != '-')
				return false;
		} else if (!((c >= '0' && c <= '9') ||
			     (c >= 'a' && c <= 'f'))) {
			return false;
		}
	}
	return true;
}

int isolview_boot_id_init(struct isolview_info *info)
{
	struct isolview_backend *be;
	struct iso_node *node;
	struct path fp;
	struct file *f;
	const struct cred *old;
	char raw[64];
	loff_t pos = 0;
	ssize_t n;

	if (!info->view_boot_id[0])
		return 0;
	if (!isolview_valid_uuid(info->view_boot_id))
		return -EINVAL;
	snprintf(info->view_boot_id_line, sizeof(info->view_boot_id_line),
		 "%s\n", info->view_boot_id);

	be = iso_backend_for_path(info, "/proc/sys/kernel/random/boot_id");
	if (!be)
		return -ENOENT;
	node = iso_find_abs(be->root, be->scope,
			    "/proc/sys/kernel/random/boot_id");
	if (!node || !S_ISREG(node->obj->mode))
		return -ENOENT;

	/* Capture real host boot_id before replacing with view override. */
	if (!node->obj->fwd.dentry)
		fwd_bind_live(node);
	node->obj->fwd_state = FWD_LIVE;
	if (fwd_get(node->obj, &fp)) {
		old = override_creds(info->cred);
		f = dentry_open(&fp, O_RDONLY, info->cred);
		if (!IS_ERR(f)) {
			n = kernel_read(f, raw, sizeof(raw) - 1, &pos);
			if (n > 0) {
				raw[n] = '\0';
				strim(raw);
				if (isolview_valid_uuid(raw))
					strscpy(info->host_boot_id, raw,
						sizeof(info->host_boot_id));
			}
			fput(f);
		}
		revert_creds(old);
		path_put(&fp);
	}
	if (node->obj->fwd.dentry)
		fwd_unbind(node);

	node->obj->override_data = info->view_boot_id_line;
	node->obj->override_len = 37;
	node->obj->baseline = ISO_BASE_OVERRIDE;
	node->obj->live_readonly = true;

	if (info->host_boot_id[0] &&
	    strcmp(info->host_boot_id, info->view_boot_id) != 0) {
		snprintf(info->host_ashmem_name,
			 sizeof(info->host_ashmem_name),
			 "ashmem%s", info->host_boot_id);
		snprintf(info->view_ashmem_name,
			 sizeof(info->view_ashmem_name),
			 "ashmem%s", info->view_boot_id);
		pr_info("isolview: boot_id=%s ashmem_alias=%s -> %s\n",
			info->view_boot_id, info->view_ashmem_name,
			info->host_ashmem_name);
	}
	return 0;
}

void isolview_pt_release(struct isolview_info *info)
{
	unsigned int i;

	for (i = 0; i < info->nr_pt_rules; i++)
		kfree(info->pt_rules[i].path);
	kfree(info->pt_rules);
	info->pt_rules = NULL;
	info->nr_pt_rules = 0;
	for (i = 0; i < info->nr_pt_hides; i++)
		kfree(info->pt_hides[i]);
	kfree(info->pt_hides);
	info->pt_hides = NULL;
	info->nr_pt_hides = 0;
	for (i = 0; i < info->nr_pt_allows; i++)
		kfree(info->pt_allows[i]);
	kfree(info->pt_allows);
	info->pt_allows = NULL;
	info->nr_pt_allows = 0;
}

/* ---------- VFS hooks ---------- */

/* Shared publish path for transient FWD_LIVE lookups (both pt= and legacy
 * fwd_lookup).  Takes ownership of *real (both mnt and dentry pinned).
 */
struct dentry *isolview_fwd_publish(struct dentry *dentry,
				    struct iso_node *parent,
				    struct path *real,
				    struct kstat *st,
				    const struct iso_pt_rule *rule,
				    u8 depth, bool readonly,
				    pid_t fwd_pid, u64 face_start)
{
	struct iso_node *node;
	struct inode *inode;

	node = iso_transient_acquire(parent, dentry->d_name.name, real, st,
				     rule, depth, readonly, fwd_pid,
				     face_start);
	if (!node)
		return ERR_PTR(-ENOMEM);
	inode = isolview_iget(dentry->d_sb, node);
	/* Drop temporary lookup pin; on iget failure, reclaims node cleanly. */
	iso_obj_put_inode(node->obj);
	if (IS_ERR(inode))
		return ERR_CAST(inode);
	d_add(dentry, inode);
	return NULL;
}

struct dentry *isolview_pt_lookup(struct dentry *dentry, struct iso_node *parent)
{
	const struct iso_pt_rule *rule = parent->obj->pt_rule;
	struct isolview_info *info = iso_backend(parent)->info;
	u8 depth = parent->obj->pt_depth;
	u8 child_depth = depth < 255 ? depth + 1 : 255;
	struct path real;
	struct kstat st;
	int ret;

	if (!rule)
		return ERR_PTR(-ENOENT);
	if (isolview_pt_hidden(info, parent, dentry->d_name.name, dentry->d_name.len))
		return ERR_PTR(-ENOENT);
	{
		struct iso_node *ov = iso_node_find(parent, dentry->d_name.name);

		if (ov && (ov->obj->baseline == ISO_BASE_OVERRIDE ||
			   (ov->obj->state == NODE_BASE && ov->obj->pt_rule))) {
			struct inode *inode = isolview_iget(dentry->d_sb, ov);

			if (IS_ERR(inode))
				return ERR_CAST(inode);
			d_add(dentry, inode);
			return NULL;
		}
	}
	if (rule->ops && rule->ops->allow_name &&
	    !rule->ops->allow_name(info, parent, dentry->d_name.name,
				   dentry->d_name.len, depth))
		return ERR_PTR(-ENOENT);

	{
		const char *lname = dentry->d_name.name;
		int llen = dentry->d_name.len;
		bool child_ro;

		if ((rule->flags & ISO_PT_DEV) && depth == 0 &&
		    info->host_ashmem_name[0]) {
			size_t hlen = strlen(info->host_ashmem_name);
			size_t vlen = strlen(info->view_ashmem_name);

			if (llen == (int)hlen &&
			    !memcmp(lname, info->host_ashmem_name, hlen))
				return ERR_PTR(-ENOENT);
			if (llen == (int)vlen &&
			    !memcmp(lname, info->view_ashmem_name, vlen)) {
				lname = info->host_ashmem_name;
				llen = (int)hlen;
			}
		}

		{
			struct path pfp;

			if (!fwd_get(parent->obj, &pfp))
				return ERR_PTR(-ENOENT);
			ret = isolview_pt_resolve_child(rule, &pfp,
							lname, llen, &real);
			path_put(&pfp);
		}
		if (ret)
			return ERR_PTR(ret);

		if (rule->ops && rule->ops->allow_lookup &&
		    !rule->ops->allow_lookup(info, parent, lname,
					     llen, depth, &real)) {
			path_put(&real);
			return ERR_PTR(-ENOENT);
		}
		{
			const struct cred *old = override_creds(info->cred);
			int gret = vfs_getattr(&real, &st,
					       STATX_BASIC_STATS | STATX_BTIME, 0);

			revert_creds(old);
			if (gret) {
				path_put(&real);
				return ERR_PTR(-ENOENT);
			}
		}
		child_ro = !!(rule->flags & ISO_PT_RO);
		if (rule->flags & ISO_PT_DEV)
			child_ro = S_ISDIR(st.mode) || S_ISREG(st.mode);
		return isolview_fwd_publish(dentry, parent, &real, &st, rule,
					    child_depth, child_ro, 0, 0);
	}
}

struct pt_dir_entry {
	char *name;
	u64 ino;
	unsigned int type;
};

struct pt_list_ctx {
	struct dir_context ctx;
	struct pt_dir_entry *entries;
	int n;
	int cap;
	int error;
};

static bool pt_list_actor(struct dir_context *ctx, const char *name, int len,
			  loff_t offset, u64 ino, unsigned int d_type)
{
	struct pt_list_ctx *lc = container_of(ctx, struct pt_list_ctx, ctx);
	char *copy;

	if ((len == 1 && name[0] == '.') ||
	    (len == 2 && name[0] == '.' && name[1] == '.'))
		return true;
	if (lc->n >= lc->cap) {
		int ncap = lc->cap ? lc->cap * 2 : 64;
		struct pt_dir_entry *ne = krealloc(lc->entries,
						   ncap * sizeof(*ne),
						   GFP_KERNEL);

		if (!ne) {
			lc->error = -ENOMEM;
			return false;
		}
		lc->entries = ne;
		lc->cap = ncap;
	}
	copy = kmemdup_nul(name, len, GFP_KERNEL);
	if (!copy) {
		lc->error = -ENOMEM;
		return false;
	}
	lc->entries[lc->n].name = copy;
	lc->entries[lc->n].ino = ino;
	lc->entries[lc->n].type = d_type;
	lc->n++;
	return true;
}

int isolview_pt_iterate(struct iso_node *dirn, struct file *real,
			struct dir_context *ctx)
{
	const struct iso_pt_rule *rule = dirn->obj->pt_rule;
	struct isolview_info *info = iso_backend(dirn)->info;
	u8 depth = dirn->obj->pt_depth;
	struct pt_list_ctx lc = { .ctx.actor = pt_list_actor };
	struct pt_dir_entry *kept = NULL;
	int n_kept = 0, i, ret;

	if ((!rule->ops || !rule->ops->need_filter_dir ||
	     !rule->ops->need_filter_dir(depth)) && !info->nr_pt_hides &&
	    !((rule->flags & ISO_PT_DEV) && depth == 0 &&
	      info->host_ashmem_name[0]))
		return iso_iterate_live(dirn, real, ctx);

	if (ctx->pos == S64_MAX)
		return 0;
	if (ctx->pos == 0) {
		bool ok = (depth == 0) ?
			dir_emit(ctx, ".", 1, dirn->obj->ino, DT_DIR) :
			dir_emit_dot(real, ctx);

		if (!ok)
			return 0;
		ctx->pos = 1;
	}
	if (ctx->pos == 1) {
		u64 pino = dirn->parent ? dirn->parent->obj->ino :
					  dirn->obj->ino;
		bool ok = (depth == 0) ?
			dir_emit(ctx, "..", 2, pino, DT_DIR) :
			dir_emit_dotdot(real, ctx);

		if (!ok)
			return 0;
		ctx->pos = 2;
	}

	/* Collect raw names first so post-filtering runs outside dir lock. */
	real->f_pos = 0;
	ret = iterate_dir(real, &lc.ctx);
	if (ret < 0 || lc.error) {
		ret = lc.error ?: ret;
		goto out;
	}
	if (lc.n) {
		kept = kcalloc(lc.n, sizeof(*kept), GFP_KERNEL);
		if (!kept) {
			ret = -ENOMEM;
			goto out;
		}
	}
	for (i = 0; i < lc.n; i++) {
		struct pt_dir_entry *e = &lc.entries[i];
		int elen = strlen(e->name);

		if (isolview_pt_hidden(info, dirn, e->name, elen))
			continue;
		if (rule->ops && rule->ops->allow_name &&
		    !rule->ops->allow_name(info, dirn, e->name, elen, depth))
			continue;
		if (rule->ops && rule->ops->allow_lookup) {
			struct path child;
			bool allow;

			if (isolview_pt_resolve_child(rule, &real->f_path,
					     e->name, elen, &child))
				continue;
			allow = rule->ops->allow_lookup(info, dirn, e->name,
							elen, depth, &child);
			if (allow) {
				e->ino = d_inode(child.dentry)->i_ino;
				e->type = fs_umode_to_dtype(
					d_inode(child.dentry)->i_mode);
			}
			path_put(&child);
			if (!allow)
				continue;
		}
		if ((rule->flags & ISO_PT_DEV) && depth == 0 &&
		    info->host_ashmem_name[0] &&
		    !strcmp(e->name, info->host_ashmem_name)) {
			char *alias = kstrdup(info->view_ashmem_name, GFP_KERNEL);

			if (!alias) {
				ret = -ENOMEM;
				goto out;
			}
			kfree(e->name);
			e->name = alias;
		}
		kept[n_kept++] = *e;
	}
	ret = 0;
	for (i = 0; i < n_kept; i++) {
		if (i + 2 < ctx->pos)
			continue;
		if (!dir_emit(ctx, kept[i].name, strlen(kept[i].name),
			      kept[i].ino, kept[i].type))
			break;
		ctx->pos = i + 3;
	}
	if (i == n_kept)
		ctx->pos = S64_MAX;
out:
	kfree(kept);
	for (i = 0; i < lc.n; i++)
		kfree(lc.entries[i].name);
	kfree(lc.entries);
	return ret;
}

int isolview_pt_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct file *real = file->private_data;

	int ret;

	if (!real || !real->f_op->mmap)
		return -ENODEV;
	if (WARN_ON(file != vma->vm_file))
		return -EIO;
	/* Upstream ovl_mmap pattern: swap vm_file so filesystem-specific
	 * vm_ops/fault (e.g. incfs) see their own inode.
	 */
	vma_set_file(vma, real);
	ret = call_mmap(vma->vm_file, vma);
	if (ret)
		vma_set_file(vma, file);
	return ret;
}

int isolview_pt_revalidate(struct iso_node *node, const struct path *fp,
			   unsigned int flags)
{
	const struct iso_pt_rule *rule = node->obj->pt_rule;
	struct isolview_info *info = iso_backend(node)->info;
	bool check_path;

	if (d_unhashed(fp->dentry))
		return 0;
	check_path = (rule->flags & ISO_PT_REVAL_PATH) ||
		     (rule->ops && rule->ops->need_reval_path &&
		      rule->ops->need_reval_path(node->obj->pt_depth));
	if (check_path && node->obj->pt_depth > 0 && node->parent) {
		struct path pfp, cur;
		int valid = 1;

		if (!fwd_get(node->parent->obj, &pfp))
			return 0;
		const char *rname = node->name;

		if ((rule->flags & ISO_PT_DEV) && node->obj->pt_depth == 1 &&
		    info->view_ashmem_name[0] &&
		    !strcmp(node->name, info->view_ashmem_name))
			rname = info->host_ashmem_name;
		if (isolview_pt_resolve_child(rule, &pfp, rname,
				     strlen(rname), &cur)) {
			valid = 0;
		} else {
			if (cur.dentry != fp->dentry || cur.mnt != fp->mnt)
				valid = 0;
			path_put(&cur);
		}
		path_put(&pfp);
		return valid;
	}
	if (fp->dentry->d_flags & DCACHE_OP_REVALIDATE)
		return fp->dentry->d_op->d_revalidate(fp->dentry, flags);
	return 1;
}
