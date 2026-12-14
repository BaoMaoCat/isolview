// SPDX-License-Identifier: GPL-2.0
/*
 * IsolView: Android kernel-level filesystem view isolation
 * Copyright (C) 2026 BaoMaoCat
 *
 * isolview superblock: fs_context mount, one instance per real mount.
 * Instance identity (s_dev / s_id / statfs) comes from the M
 * row of its node table -- never synthesised.  show_options
 * reports active mount options; isolated views replay frozen mountinfo.
 */
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/fs_context.h>
#include <linux/fs_parser.h>
#include <linux/seq_file.h>
#include <linux/statfs.h>
#include <linux/module.h>
#include <linux/namei.h>
#include <linux/dcache.h>
#include <linux/limits.h>
#include <linux/quota.h>
#include <linux/magic.h>
#include <linux/slab.h>
#include <linux/user_namespace.h>
#include <linux/isolation_table.h>
#include <linux/isolation.h>

#include "isolview.h"

enum isolview_opt {
	Opt_nodes,
	Opt_scope,
	Opt_base,
	Opt_delta,
	Opt_live,
	Opt_mntinfo,
	Opt_servelist,
	Opt_casefold,
};

static const struct fs_parameter_spec isolview_fs_parameters[] = {
	fsparam_string("nodes",	Opt_nodes),
	fsparam_string("scope",	Opt_scope),
	fsparam_string("base",	Opt_base),
	fsparam_string("delta",	Opt_delta),
	fsparam_string("live",	Opt_live),
	fsparam_string("mntinfo",	Opt_mntinfo),
	fsparam_string("servelist",	Opt_servelist),
	fsparam_u32("casefold",	Opt_casefold),
	{}
};

struct isolview_opts {
	char *nodes;
	char *scope;
	char *base;
	char *delta;
	char *live;
	char *mntinfo;
	char *servelist;
	u32 casefold;	/* 1 表示对整个实例启用 casefold。 */
};

static int isolview_parse_param(struct fs_context *fc, struct fs_parameter *param)
{
	struct isolview_opts *o = fc->s_fs_info;
	struct fs_parse_result result;
	char *s;
	int opt;

	opt = fs_parse(fc, isolview_fs_parameters, param, &result);
	if (opt < 0)
		return opt;

	/* casefold=1 对整个实例生效。 */
	if (opt == Opt_casefold) {
		o->casefold = result.uint_32;
		return 0;
	}

	s = kstrdup(param->string, GFP_KERNEL);
	if (!s)
		return -ENOMEM;

	switch (opt) {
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
	struct isolview_info *info = dentry->d_sb->s_fs_info;
	struct kstatfs live;

	/* 挂载类型、文件系统 ID 和标志取自采集表的 M 行。 */
	buf->f_type = info->mnt.f_type;
	buf->f_fsid.val[0] = info->mnt.fsid[0];
	buf->f_fsid.val[1] = info->mnt.fsid[1];
	buf->f_namelen = ISOLVIEW_NAME_MAX;
	buf->f_flags = info->mnt.f_flags;

	/*
	 * 容量和 inode 计数取自底层 statfs，查询失败时使用 M 行。
	 * 将其他容器的增量块数加回 f_bfree 和 f_bavail，
	 * 保留本容器及系统写入产生的变化。
	 */
	if (info->statfs_root.dentry &&
	    !vfs_statfs(&info->statfs_root, &live)) {
		long add = isolation_proj_foreign_delta_blocks(
				info->statfs_root.dentry->d_sb);

		if (add < 0)
			add = 0;
		buf->f_bsize = live.f_bsize;
		buf->f_frsize = live.f_frsize ? live.f_frsize : live.f_bsize;
		buf->f_blocks = live.f_blocks;
		buf->f_bfree = live.f_bfree + add;
		buf->f_bavail = live.f_bavail + add;
		buf->f_files = live.f_files;
		buf->f_ffree = live.f_ffree;
		return 0;
	}

	buf->f_bsize = info->mnt.f_bsize;
	buf->f_blocks = info->mnt.f_blocks;
	buf->f_bfree = info->mnt.f_bfree;
	buf->f_bavail = info->mnt.f_bavail;
	buf->f_files = info->mnt.f_files;
	buf->f_ffree = info->mnt.f_ffree;
	buf->f_frsize = info->mnt.f_bsize;
	return 0;
}

static int isolview_show_options(struct seq_file *m, struct dentry *root)
{
	struct isolview_info *info = root->d_sb->s_fs_info;

	if (!info)
		return 0;
	if (info->nodes_str)
		seq_show_option(m, "nodes", info->nodes_str);
	if (info->scope)
		seq_show_option(m, "scope", info->scope);
	if (info->delta_abs)
		seq_show_option(m, "delta", info->delta_abs);
	if (info->live_str)
		seq_show_option(m, "live", info->live_str);
	if (info->servelist_str)
		seq_show_option(m, "servelist", info->servelist_str);
	if (info->casefold_default)
		seq_puts(m, ",casefold=1");
	return 0;
}

static void isolview_put_super(struct super_block *sb);

/* 仅提供配额目标解析。未转发时因缺少 get_dqblk 返回 -ENOSYS。 */
static const struct quotactl_ops isolview_qops = {
	.resolve_quota_target	= isolview_quota_target,
};

static const struct super_operations isolview_sops = {
	.statfs		= isolview_statfs,
	.show_options	= isolview_show_options,
	.evict_inode	= isolview_evict_inode,
	.put_super	= isolview_put_super,
};

static void isolview_opts_free(struct isolview_opts *o)
{
	if (!o)
		return;
	kfree(o->nodes);
	kfree(o->scope);
	kfree(o->base);
	kfree(o->delta);
	kfree(o->live);
	kfree(o->mntinfo);
	kfree(o->servelist);
	kfree(o);
}

/*
 * 挂载失败与 put_super 共用清理逻辑，包括 view_ns 和 live_root。
 * 结构体由 kzalloc 分配，可跳过未初始化的资源。
 */
static void isolview_info_release(struct isolview_info *info)
{
	if (info->view_ns)
		isolation_view_mnt_ref(info->view_ns, -1);
	isolview_devmap_free(info);
	isolview_faces_free(info);
	isolview_tree_free(info);
	if (info->cred)
		put_cred(info->cred);
	if (info->delta_root.dentry)
		path_put(&info->delta_root);
	if (info->base_root.dentry)
		path_put(&info->base_root);
	if (info->statfs_root.dentry)
		path_put(&info->statfs_root);
	if (info->real_root.dentry)
		path_put(&info->real_root);
	if (info->live_root.dentry)
		path_put(&info->live_root);
	if (info->live_root_file)
		fput(info->live_root_file);
	kfree(info->scope);
	kfree(info->nodes_str);
	kfree(info->live_str);
	kfree(info->servelist_str);
	kfree(info->delta_abs);
	kfree(info->delta_root_str);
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
	struct isolview_info *info;
	struct inode *root;
	int ret;

	sb->s_fs_info = NULL;
	if (!o || !o->nodes || !o->scope) {
		isolview_opts_free(o);
		return -EINVAL;
	}

	info = kzalloc(sizeof(*info), GFP_KERNEL);
	if (!info) {
		isolview_opts_free(o);
		return -ENOMEM;
	}
	atomic_inc(&active_instances);
	atomic64_set(&info->new_ino, 0);
	spin_lock_init(&info->tree_lock);
	INIT_LIST_HEAD(&info->nodes);
	INIT_LIST_HEAD(&info->objects);
	info->scope = kstrdup(o->scope, GFP_KERNEL);
	if (!info->scope) {
		ret = -ENOMEM;
		goto out_err;
	}
	info->nodes_str = kstrdup(o->nodes, GFP_KERNEL);
	if (!info->nodes_str) {
		ret = -ENOMEM;
		goto out_err;
	}
	if (o->live) {
		info->live_str = kstrdup(o->live, GFP_KERNEL);
		if (!info->live_str) {
			ret = -ENOMEM;
			goto out_err;
		}
	}
	if (o->servelist) {
		info->servelist_str = kstrdup(o->servelist, GFP_KERNEL);
		if (!info->servelist_str) {
			ret = -ENOMEM;
			goto out_err;
		}
	}
	info->casefold_default = o->casefold ? 1 : 0;

	/*
	 * base 指向已挂载的 EROFS。挂载时检查类型，
	 * 实例存续期间持有路径引用，防止底层挂载被正常卸载。
	 */
	if (o->base) {
		ret = kern_path(o->base, LOOKUP_FOLLOW, &info->base_root);
		if (ret)
			goto out_err;
		if (info->base_root.dentry->d_sb->s_magic !=
		    EROFS_SUPER_MAGIC_V1) {
			ret = -EINVAL;
			goto out_err;
		}
	}

	/* live 指向委托查询使用的底层挂载点。 */
	if (o->live) {
		ret = kern_path(o->live, LOOKUP_FOLLOW, &info->live_root);
		if (ret)
			goto out_err;
		/* 持有 live_root 挂载引用，避免移动挂载点时改变查找起点。 */
		{
			struct file *lf = filp_open(o->live, O_PATH, 0);

			if (IS_ERR(lf)) {
				pr_warn("isolview: filp_open(%s) failed rc=%ld\n",
					o->live, PTR_ERR(lf));
				info->live_root_file = NULL;
			} else {
				info->live_root_file = lf;
			}
		}
	}

	/* delta 指向增量目录树的根。 */
	if (o->delta) {
		info->delta_abs = kstrdup(o->delta, GFP_KERNEL);
		if (!info->delta_abs) {
			ret = -ENOMEM;
			goto out_err;
		}
		/* 将带前导斜杠的 scope 追加到 delta_abs。 */
		if (o->scope[1] != '\0')
			info->delta_root_str = kasprintf(GFP_KERNEL, "%s%s",
							info->delta_abs, o->scope);
		else
			info->delta_root_str = kstrdup(info->delta_abs,
						       GFP_KERNEL);
		if (!info->delta_root_str) {
			ret = -ENOMEM;
			goto out_err;
		}
	}

	/* iso_paint 需要设备映射，必须先于建树完成。 */
	if (o->mntinfo) {
		ret = isolview_devmap_load(info, o->mntinfo);
		if (ret)
			goto out_err;
	}

	if (o->servelist) {
		ret = isolview_serve_load(info, o->servelist);
		if (ret)
			goto out_err;
	}
	ret = isolview_tree_load(info, o->nodes);
	if (!ret)
		ret = isolview_serve_pass(info);	/* 将清单中的委托关系应用到节点。 */
	isolview_serve_free(info);	/* 释放装载期清单。 */
	if (ret)
		goto out_err;

	/*
	 * 将采集的 ST_RDONLY 映射为超级块只读标志，
	 * 使 VFS 在 mnt_want_write 阶段返回 -EROFS。
	 */
	if (info->mnt.f_flags & ST_RDONLY)
		sb->s_flags |= SB_RDONLY;

	/* 扫描增量目录时 dentry_open 需要使用此凭据。 */
	info->cred = get_current_cred();
	/* 绑定增量目录中已存在的内容。 */
	ret = delta_scan_root(info);
	if (ret)
		goto out_err;

	/*
	 * 在视图覆盖底层路径前解析 scope 并持有挂载引用。
	 * 解析失败时 statfs 使用 M 行的采集值。
	 */
	if (kern_path(info->scope, LOOKUP_FOLLOW, &info->statfs_root)) {
		info->statfs_root.dentry = NULL;
		info->statfs_root.mnt = NULL;
	}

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

	/*
	 * 所有可能失败的步骤完成后才将 s_dev 切换为采集值。
	 * kill_sb 必须先恢复原匿名设备号，供 kill_anon_super 释放。
	 */
	info->anon_dev = sb->s_dev;
	sb->s_dev = MKDEV(info->mnt.dev_major, info->mnt.dev_minor);
	strscpy(sb->s_id, info->mnt.s_id, sizeof(sb->s_id));
	/* 在移动挂载点之前保存原根目录，失败时基础层配额转发返回 -ENOSYS。 */
	if (kern_path("/", 0, &info->real_root))
		info->real_root.dentry = NULL;
	sb->s_qcop = &isolview_qops;
	sb->s_quota_types = (1 << USRQUOTA) | (1 << GRPQUOTA) | (1 << PRJQUOTA);
	/* Pin this ns as a view so identity replay
	 * is live for readers here (registered or not).  Held ref is dropped
	 * in put_super; the view entry pins mnt_ns meanwhile. */
	info->view_ns = current->nsproxy ? current->nsproxy->mnt_ns : NULL;
	if (info->view_ns)
		isolation_view_mnt_ref(info->view_ns, 1);
	isolview_opts_free(o);
	return 0;

out_err:
	/* 与 put_super 共用资源释放路径。 */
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
	/* 挂载选项与 fill_super 共用释放逻辑。 */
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

/*
 * 由 kill_anon_super 执行卸载，put_super 在 inode 驱逐后释放私有数据，
 * 确保驱逐期间 i_private 仍有效。
 */
static void isolview_put_super(struct super_block *sb)
{
	struct isolview_info *info = sb->s_fs_info;

	if (info) {
		sb->s_fs_info = NULL;
		/* 设备号已在 kill_sb 入口恢复。 */
		isolview_info_release(info);
	}
}

static void isolview_kill_sb(struct super_block *sb)
{
	struct isolview_info *info = sb->s_fs_info;

	/*
	 * kill_anon_super 在关闭超级块之前读取 s_dev，
	 * 必须先恢复分配时的匿名设备号。
	 */
	if (info)
		sb->s_dev = info->anon_dev;
	kill_anon_super(sb);
	/* Failed fills already dropped their count in out_err. */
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

/* ========== instance readout iterator ==========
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
	char *bbuf, *bstr = "";

	if (!info || info->view_ns != a->ns)
		return;
	bbuf = kmalloc(PATH_MAX, GFP_KERNEL);
	if (bbuf && info->base_root.dentry) {
		char *r = d_path(&info->base_root, bbuf, PATH_MAX);

		if (!IS_ERR(r))
			bstr = r;
	}
	inst.sdev = info->anon_dev;
	inst.scope = info->scope ? info->scope : "";
	inst.base = bstr;
	inst.delta = info->delta_abs ? info->delta_abs : "";
	inst.nodes = info->nodes_str ? info->nodes_str : "";
	inst.live = info->live_str ? info->live_str : "";
	inst.servelist = info->servelist_str ? info->servelist_str : "";
	a->n++;
	a->fn(&inst, a->ctx);
	kfree(bbuf);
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

static int __init isolview_init(void)
{
	return register_filesystem(&isolview_fs_type);
}

static void __exit isolview_exit(void)
{
	unregister_filesystem(&isolview_fs_type);
}

module_init(isolview_init);
module_exit(isolview_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("isolview identity superblock (base+delta single-source view)");
