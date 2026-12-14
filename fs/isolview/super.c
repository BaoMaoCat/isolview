// SPDX-License-Identifier: GPL-2.0
/*
 * IsolView: Android kernel-level filesystem view isolation
 * Copyright (C) 2026 BaoMaoCat
 *
 * isolview superblock: fs_context mount, one instance per real mount
 * (D-12).  Instance identity (s_dev / s_id / statfs) comes from the M
 * row of its node table -- never synthesised (D-3).  show_options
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
	u32 casefold;	/* 1 = 实例面恒归一（FUSE 面手动标记） */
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

	/* casefold=1：实例面恒归一（FUSE 面手动标记，D8-B） */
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

	/* D-12/14 身份面：挂载身份恒 M 行采集值（type/fsid/flags 涂装） */
	buf->f_type = info->mnt.f_type;
	buf->f_fsid.val[0] = info->mnt.fsid[0];
	buf->f_fsid.val[1] = info->mnt.fsid[1];
	buf->f_namelen = ISOLVIEW_NAME_MAX;
	buf->f_flags = info->mnt.f_flags;

	/*
	 * 容量/状态面（b+L2，S7 语义回归）：真源直供 Bnow + 外容器加回——
	 *   bfree_v = Bnow + Σ_加回清单(curspace/4096)
	 * 单容器隔离：自身写入经 Bnow 显示、外容器写入加回后不可见、
	 * 系统/框架噪声透出（真机同貌）。bavail 同步加回保持内洽；
	 * f_files/f_ffree 真值（S8f 原案）。真源不可达降级 M 行采集值。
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

/* 配额归属转发（#12）：只挂 resolve 面；get_dqblk=NULL → 无转发回落
 * ENOSYS（与无 qcop 同款）。判定树归内核，本层只答「真件在哪」 */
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

/* 全量回收：fill_super 失败路径与 put_super 共用的唯一 teardown（B 收口）。
 * 未持有的资源天然为空跳过（kzalloc 保证）——任意构造深度可安全调用，
 * 消灭「清理体复制漂移」缺陷类。view_ns drop 一并收（hold 在 fill_super
 * 尾，未持有时为 NULL）。live_root 此前成功/失败路径均漏 path_put（实测
 * 钉死真 proc 挂载），随共享助手一并闭合。 */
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

	/* V1.6: erofs content backend.  base= 指向已挂载的 erofs（装配期
	 * 先挂）。持 struct path（与 delta_root 同型同生命周期）：挂载引用
	 * 让 base 在本实例存活期内不可卸，契约由内核强制（umount -> EBUSY），
	 * 不再依赖装配自觉。错型在边界即拒，热路径零校验。 */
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

	/* V3: live= 真 procfs 隐藏挂载点（pid 树委托源，D-9），同 base 装配契约 */
	if (o->live) {
		ret = kern_path(o->live, LOOKUP_FOLLOW, &info->live_root);
		if (ret)
			goto out_err;
		/* D8-fix: filp_open 钉住 live_root 的 mount，move 后不受 mount 树重排影响 */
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

	/* V2: delta= 真文件树根（ovl-upper 形态），同 base 装配契约 */
	if (o->delta) {
		info->delta_abs = kstrdup(o->delta, GFP_KERNEL);
		if (!info->delta_abs) {
			ret = -ENOMEM;
			goto out_err;
		}
		/* 全路径键（A 方案）：scope 根 = delta_abs⊕scope（scope 带前导 '/'） */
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

	/* D-12: per-mount dev 归属先于建树（iso_paint 要用） */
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
		ret = isolview_serve_pass(info);	/* 清单物化，唯一盖章点 */
	isolview_serve_free(info);	/* 装载期用毕即焚 */
	if (ret)
		goto out_err;

	/* B4（ro 位判变异）：采集 f_flags 的 ST_RDONLY 位 → sb 只读。
	 * 变异 errno 与 stock 同机制同源（mnt_want_write→EROFS）——ro 族
	 * （/、/system、/vendor）一次修齐，标签面零触碰（标签真继续成立，
	 * 「标签真 vs errno 真不可兼得」论作废）。rw 实例（/data 族）不受
	 * 影响，delta 变异照常。 */
	if (info->mnt.f_flags & ST_RDONLY)
		sb->s_flags |= SB_RDONLY;

	/* cred 必须先于 delta_scan_root（dentry_open 用；顺序教训见 panic） */
	info->cred = get_current_cred();
	/* 物化对账：扫 delta 目录绑定既有内容（挂载期禁旁路契约的起点） */
	ret = delta_scan_root(info);
	if (ret)
		goto out_err;

	/* b+L2: 容量/状态面真源（Bnow）。挂载期解析 scope 真路径——此刻
	 * 真 fs 尚未被遮蔽（move 到 / 在装配末步），与 base_root 同型持
	 * 挂载引用。解析失败不致命：statfs 降级 M 行采集值。 */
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

	/* D-12: instance identity is the captured mount identity.  The
	 * anon dev handed out by get_anon_bdev must be given back under
	 * its own number at kill_sb (kill_anon_super frees s_dev).
	 * 涂装起为最后失败点之后——out_err 不涉 s_dev（kill_sb 入口还原）。 */
	info->anon_dev = sb->s_dev;
	sb->s_dev = MKDEV(info->mnt.dev_major, info->mnt.dev_minor);
	strscpy(sb->s_id, info->mnt.s_id, sizeof(sb->s_id));
	/* 真根捕获（#12）：T6 装配 mount 早于 mount --move，此刻 / 即真根。
	 * 捕获失败则 base 件 quota 转发回落 ENOSYS */
	if (kern_path("/", 0, &info->real_root))
		info->real_root.dentry = NULL;
	sb->s_qcop = &isolview_qops;
	sb->s_quota_types = (1 << USRQUOTA) | (1 << GRPQUOTA) | (1 << PRJQUOTA);
	/* S12/MC gate accounting: pin this ns as a view so identity replay
	 * is live for readers here (registered or not).  Held ref is dropped
	 * in put_super; the view entry pins mnt_ns meanwhile. */
	info->view_ns = current->nsproxy ? current->nsproxy->mnt_ns : NULL;
	if (info->view_ns)
		isolation_view_mnt_ref(info->view_ns, 1);
	isolview_opts_free(o);
	return 0;

out_err:
	/* 失败路径与 put_super 共用同一 teardown——清理体无从漂移 */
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
	/* 与 fill_super 同一 opts teardown（单一真相源，补漏 live/mntinfo/servelist） */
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

/* teardown 模型对齐 ovl（fs/overlayfs/super.c）：
 * - kill_anon_super（super.c:2214 形态）绕开 d_genocide 簿记环；
 * - fs 私有数据由 put_super 在 shrink/evict 之后收（ovl_put_super 形态，
 *   super.c:431），teardown 期 i_private 不悬垂（所有权表 §4#1）。 */
static void isolview_put_super(struct super_block *sb)
{
	struct isolview_info *info = sb->s_fs_info;

	if (info) {
		sb->s_fs_info = NULL;
		/* s_dev 还原已在 kill_sb 入口（kill_anon_super 先抓号）。
		 * teardown 与 fill_super 失败路径共用 isolview_info_release（B）：
		 * view_ns drop / devmap / faces / tree / cred / 五 path_put（含
		 * 此前成功路径也漏的 live_root）/ 三 kfree。 */
		isolview_info_release(info);
	}
}

static void isolview_kill_sb(struct super_block *sb)
{
	struct isolview_info *info = sb->s_fs_info;

	/*
	 * kill_anon_super 先抓 dev=s_dev 再 shutdown（super.c:1130），
	 * 还原必须在入口做：s_dev 此刻是采集值（D-12 涂装），放行会
	 * free 错号（ida_free(20) WARN / 与他实例互踩）。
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

/* ========== instance readout iterator (D件) ==========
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
