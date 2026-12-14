// SPDX-License-Identifier: GPL-2.0
/*
 * IsolView: Android kernel-level filesystem view isolation
 * Copyright (C) 2026 BaoMaoCat
 *
 * isolview inode: lazy instantiation (kernfs_get_inode shape,
 * fs/kernfs/inode.c:250) and capture-value painting (D-3).
 *
 * Deviations from procfs PDE (任务书 §1.8):
 *  1. timestamps are capture values, never current_time()
 *  2. i_ino is the captured real ino (reported; iget key is node identity)
 *  3. S_IFCHR / S_IFBLK are supported (i_rdev from the row)
 *
 * btime/attributes are painted here: generic_fillattr() has no btime
 * (fs/stat.c:44) and only synthesises VFS-enforced attrs.
 */
#include <linux/fs.h>
#include <linux/fileattr.h>
#include <linux/hash.h>
#include <linux/kdev_t.h>
#include <linux/namei.h>
#include <linux/sched.h>
#include <linux/security.h>
#include <linux/slab.h>
#include <linux/user_namespace.h>

#include "isolview.h"

static int isolview_getattr(struct user_namespace *mnt_userns,
			    const struct path *path, struct kstat *stat,
			    u32 request_mask, unsigned int flags)
{
	struct inode *inode = d_inode(path->dentry);
	struct iso_node *node = iso_inode_node(inode);

	/* FORWARD 活体件：全量委托真 fs（bind 面=系统给的）。
	 * stx_mnt_id 由 vfs_statx 无条件覆盖为本挂载 id（fs/stat.c:235），
	 * 与树面同源（D-13 对位表 1:1）。 */
	if (fwd_content_live(node->obj)) {
		struct path fp;
		int fret;

		/* fwd_get 持引用采样（A）：getattr 期间绑定不可被解 */
		if (!fwd_get(node->obj, &fp)) {
			return -ENOENT;
		}
		fret = vfs_getattr(&fp, stat, request_mask, flags);
		path_put(&fp);
		if (fret) {
			return -ENOENT;
		}
		stat->result_mask |= STATX_BASIC_STATS | STATX_BTIME;
		return 0;
	}

	/* FWD_ALIAS：身份/时间戳归位视图树规范节点，与 stat(规范名) 严格一致 */
	if (node->obj->fwd_state == FWD_ALIAS) {
		node = iso_alias_canon(node->obj->info, node);
		if (!node)
			return -ENOENT;
	}

	/*
	 * 物化口径：活体字段由变异点涂进 node/inode，查询路径纯读
	 * （无 delta 探测、无字段合并）。已删件按名不可达（lookup
	 * 负口，D-10 不回落 base）；GONE 僵尸经 fd 留活面伺服涂装值
	 * （#20），此处只挡半成品 ABSENT。
	 */
	if (iso_node_state(node) == NODE_ABSENT) {
		return -ENOENT;
	}

	/* P1 面伺服：旧名未哈希 dentry（被删 fd 的 detached 面）精确伺服其
	 * 捕获件——与 fd 读（private_data）同面，消灭 read/fstat 分裂。
	 * 活名走涂装路径不变（性能口径）；fwd 面同型（vfs_getattr 真件）。 */
	if (d_unhashed(path->dentry)) {
		struct dentry *face = delta_dget_face(node, path->dentry);

		if (face) {
			struct isolview_info *info = node->obj->info;
			struct path fp = { .mnt = info->delta_root.mnt,
					   .dentry = face };
			int fret = vfs_getattr(&fp, stat, request_mask, flags);

			dput(face);
			if (fret)
				return -ENOENT;
			stat->result_mask |= STATX_BASIC_STATS | STATX_BTIME;
			return 0;
		}
	}

	/* A canonical inode reached through an alias may be evicted. */
	spin_lock(&node->obj->bind_lock);
	generic_fillattr(mnt_userns, node->obj->inode ?: inode, stat);
	spin_unlock(&node->obj->bind_lock);
	/* D-3 冻结语义：四时戳恒取采集值。touch_atime 会把 current_time()
	 * 烙进 inode 活字段（§1.8 点名的伪造源），node 是唯一非合成来源。
	 * V2 的 delta 是真文件树，活文件另行定义活时间戳；冻结只限 base。 */
	stat->atime = node->obj->atime;
	stat->mtime = node->obj->mtime;
	stat->ctime = node->obj->ctime;
	stat->btime = node->obj->btime;
	stat->dev = node->obj->dev;	/* D-12 per-mount 归属，覆盖 sb 级 s_dev */
	stat->attributes = node->obj->attr;
	stat->attributes_mask = node->obj->amask;
	stat->result_mask |= STATX_BASIC_STATS | STATX_BTIME;
	return 0;
}

/* setattr 即可表达变异点：保证 delta 在（base 件按写路径语义 copy_up），
 * 下穿真件后 delta_refresh 涂装——快照单一来源，simple_setattr 不再是
 * 第二写者。身份面（uid/gid）paint 守卫天然冻结 = stat-lies-by-design。
 * 不可表达变异（unlink/rmdir）仍 -EROFS，见 namei（T0 名不可变面）。
 * 锁序恒为 视图 inode（VFS 持）→ 真件 inode，与 write/rename 同形。 */
static int isolview_setattr(struct user_namespace *mnt_userns,
			    struct dentry *dentry, struct iattr *attr)
{
	struct inode *inode = d_inode(dentry);
	struct iso_node *node = iso_inode_node(inode);
	struct isolview_info *info = inode->i_sb->s_fs_info;
	struct dentry *tgt, *dd = NULL;
	struct path fp;
	bool is_fwd = false;
	int ret;

	/* FWD 活体件：状态面全量委托真 fs（与 getattr 对称）。
	 * 持引用采样（A）：notify_change 期间绑定不可被解。 */
	if (node->obj->fwd_state == FWD_LIVE) {
		if (!fwd_get(node->obj, &fp))
			return -ENOENT;
		tgt = fp.dentry;
		is_fwd = true;
	} else {
		if (iso_node_state(node) == NODE_ABSENT)
			return -ENOENT;
		/* 0009：捕获件身份恒冻结（stat-lies-by-design）——chown 显式拒，
		 * 不再隐性下穿改 backing 属主；delta 出生件走 notify_change
		 * →delta_refresh→paint 跟随 */
		if ((attr->ia_valid & (ATTR_UID | ATTR_GID)) &&
		    node->obj->ino && node->obj->ino < ISO_INO_SYNTH_BASE)
			return -EPERM;
		if (!info->delta_abs)
			return -ENODEV;
		/* 绑定优先伺服（#20）：GONE 僵尸经保留绑定直改真件；
		 * 未绑定才物化（物化点拒 GONE——禁复活双保险） */
		if (!delta_bound(node)) {
			ret = delta_materialize(info, node);
			if (ret)
				return ret;
		}
		dd = delta_dget_face(node, dentry);
		if (!dd)
			return -ENOENT;
		tgt = dd;
	}

	inode_lock(tgt->d_inode);
	ret = notify_change(mnt_userns, tgt, attr, NULL);
	inode_unlock(tgt->d_inode);
	if (is_fwd)
		path_put(&fp);
	else
		dput(dd);
	if (!ret && !is_fwd)
		delta_refresh(info, node);
	return ret;
}

/* 变异点把 node 活体字段同步进已物化的 inode（捕获件身份字段不动；
 * 合成 ino 件身份随 0009 分层同步——getattr 走 generic_fillattr 读 inode）。 */
void isolview_inode_sync(struct iso_node *node)
{
	struct inode *inode;

	spin_lock(&node->obj->bind_lock);
	inode = node->obj->inode;
	if (!inode)
		goto out;
	inode->i_size = node->obj->size;
	inode->i_blocks = node->obj->blocks;
	inode->i_mode = node->obj->mode;
	inode->i_atime = node->obj->atime;
	inode->i_mtime = node->obj->mtime;
	inode->i_ctime = node->obj->ctime;
	if (node->obj->ino >= ISO_INO_SYNTH_BASE) {
		i_uid_write(inode, node->obj->uid);
		i_gid_write(inode, node->obj->gid);
	}
out:
	spin_unlock(&node->obj->bind_lock);
}

/* FWD_LIVE 的权限判定委托真 inode：真机 /proc/<pid> 走 proc_pid_permission
 * （hidepid=INVISIBLE 对无权限者返 -ENOENT，「看不见=不存在」）；包装节点走
 * 通用 LSM 面只能给 EACCES——1415 族 Y 判据翻车的根因。inode_permission 的
 * 序是 do_inode_permission 先于 security_inode_permission，委托先行返回即
 * 可完整复刻真机判定（标签对错不再影响权限果）。 */
static int isolview_permission(struct user_namespace *mnt_userns,
			       struct inode *inode, int mask)
{
	struct iso_node *node = iso_inode_node(inode);
	struct isolview_info *info = node->obj->info;
	struct path fp;
	struct inode *ri;
	int ret;

	/* D8-fix: 与真机 fuse_permission 对齐——不在此跳 DAC。
	 * 权限判定落到 live inode 委托（下方 ri->i_op->permission）：
	 * FUSE live inode → fuse_permission → daemon pf_access（①②③ raw 名）。
	 * T0/RCU/lazy-bind 仅作用于非 FUSE 面（冻结件/委托绑定）。 */

	/* T0 内容件写拒（全族归位·内容面）：pre-DAC 位，仿 sb_permission——
	 * 真机 ro 挂载同貌（mnt_want_write 先于 DAC 的等价位次）。
	 * FWD_LIVE 走委托不拦；delta 件与 T0 目录不在此拒
	 * （create/chmod 走 delta 语义，名面变异在 op 层拒）。 */
	if ((mask & MAY_WRITE) && !S_ISDIR(inode->i_mode) &&
	    node->obj->fwd_state != FWD_LIVE && !delta_backed(node) &&
	    t0_content_ro(node)) {
		return -EROFS;
	}

	/* RCU-walk 不可持引用/不可绑定（path_put/lookup 可睡）：回退 ref-walk（A）。
	 * 未绑且无 live 基址时 unix 判定不睡，可走快径。 */
	if (mask & MAY_NOT_BLOCK) {
		/* 已绑（委托可睡）或待绑（行走可睡）才回退 ref-walk；
		 * DEAD/无基址走 unix 快径不睡 */
		if (fwd_is_bound(node->obj) ||
		    (info->live_root.dentry && node->obj->fwd_state == FWD_NONE))
			return -ECHILD;
		return generic_permission(mnt_userns, inode, mask);
	}
	/* lazy-bind：捕获件首次查权限时绑真件，不置 FWD_LIVE——内容照旧
	 * 冻结。权限面恒真值（1415 族同型病的结构性收口：generic_permission
	 * 对非 generic 仲裁的真 fs 必翻车，FUSE/proc 同理）。纯新建的 NODE_DELTA
	 * 真身只在 delta 树不在 live 基址，不绑；T0 基底目录即使下挂 delta 子项
	 * 升格为 NODE_BASE_DELTA（如 Android/data），权限仍须委托 live FUSE。 */
	if (node->obj->fwd_state == FWD_NONE &&
	    node->obj->state != NODE_DELTA &&
	    info->live_root.dentry) {
		if (fwd_bind_live(info, node) == 0) {
			/* 升格 PERM：并发下 LIVE 优先，不得降级 */
			spin_lock(&node->obj->bind_lock);
			if (node->obj->fwd_state == FWD_NONE)
				node->obj->fwd_state = FWD_PERM;
			spin_unlock(&node->obj->bind_lock);
		}
	}
	/* 权限专委件采样（守恒式直采）：绑而不活不进 fwd_get——那个口是
	 * 活委托语义（映射/内容面），此处任意真件绑定即可问权限。 */
	spin_lock(&node->obj->bind_lock);
	if (node->obj->fwd.dentry) {
		fp = node->obj->fwd;
		path_get(&fp);
		spin_unlock(&node->obj->bind_lock);
	} else {
		spin_unlock(&node->obj->bind_lock);
		return generic_permission(mnt_userns, inode, mask);
	}
	ri = fp.dentry->d_inode;
	/* 自委托防线：委托目标必须是异 sb 真件——同 sb = 绑到视图自身，
	 * 直调 i_op->permission 即 isolview_permission 递归（panic 实证）。 */
	if (ri->i_sb == inode->i_sb) {
		path_put(&fp);
		return generic_permission(mnt_userns, inode, mask);
	}
	if (ri->i_op->permission)
		ret = ri->i_op->permission(mnt_userns, ri, mask);
	else
		ret = generic_permission(mnt_userns, ri, mask);
	path_put(&fp);
	return ret;
}

/* A② serve-typed（SOCK/FIFO）：stat 型字保真，无内容面/无变异面。
 * open 恒 -ENXIO——socket 与真机同貌；fifo 无端时 O_NONBLOCK 形态同貌，
 * 阻塞形态以 ENXIO 代防挂死（冻结件永无对端）。setattr 走 VFS
 * simple_setattr 回落（chmod 内存态，近真机）。 */
static int isolview_special_open(struct inode *inode, struct file *file)
{
	return -ENXIO;
}

static const struct file_operations isolview_special_ops = {
	.open		= isolview_special_open,
	.llseek		= generic_file_llseek,
};

static const struct inode_operations isolview_special_inode_ops = {
	.getattr	= isolview_getattr,
	.listxattr	= isolview_listxattr,
	.permission	= isolview_permission,
};

/* fileattr 三态同源（open/getattr 口径）：delta 背盘 → fwd 背盘 → 冻结。
 * hole（nid=0 无 delta）走 fwd 兜底（000D-b 同向），不落「冻结返 0」。 */
static struct dentry *fileattr_backing(struct iso_node *node)
{
	struct dentry *bd = delta_dget(node->obj);

	if (bd)
		return bd;
	if (node->obj->fwd_state == FWD_LIVE && node->obj->fwd.dentry)
		return dget(node->obj->fwd.dentry);
	return NULL;
}

static int isolview_fileattr_get(struct dentry *dentry,
				struct fileattr *fa)
{
	struct inode *inode = d_inode(dentry);
	struct iso_node *node = iso_inode_node(inode);
	struct dentry *bd;
	int ret;

	bd = fileattr_backing(node);
	if (bd) {
		ret = vfs_fileattr_get(bd, fa);
		dput(bd);
		return ret;
	}
	fa->flags = 0;
	fa->flags_valid = true;
	return 0;
}

static int isolview_fileattr_set(struct user_namespace *mnt_userns,
				 struct dentry *dentry,
				 struct fileattr *fa)
{
	struct inode *inode = d_inode(dentry);
	struct iso_node *node = iso_inode_node(inode);
	struct dentry *bd;
	int ret;

	bd = fileattr_backing(node);
	if (bd) {
		ret = vfs_fileattr_set(mnt_userns, bd, fa);
		dput(bd);
		return ret;
	}
	return -EOPNOTSUPP;
}

const struct inode_operations isolview_file_inode_ops = {
	.getattr	= isolview_getattr,
	.setattr	= isolview_setattr,
	.listxattr	= isolview_listxattr,
	.permission	= isolview_permission,
	.fileattr_get	= isolview_fileattr_get,
	.fileattr_set	= isolview_fileattr_set,
};

const struct inode_operations isolview_dir_inode_ops = {
	.lookup		= isolview_lookup,
	.getattr	= isolview_getattr,
	.setattr	= isolview_setattr,
	.create		= isolview_create,
	.mkdir		= isolview_mkdir,
	.symlink	= isolview_symlink,
	.link		= isolview_link,
	.tmpfile	= isolview_tmpfile,
	.unlink		= isolview_unlink,
	.rmdir		= isolview_rmdir,
	.rename		= isolview_rename,
	.listxattr	= isolview_listxattr,
	.permission	= isolview_permission,
	.fileattr_get	= isolview_fileattr_get,
	.fileattr_set	= isolview_fileattr_set,
};

/* 链接目标单一来源：get_link 与 readlink 同源伺服，两口互证一致。
 * procfs 魔法链接（fs/proc/self.c:11 / thread_self.c:11 原样语义）：
 * self → "<tgid>"；thread-self → "<tgid>/task/<tid>"，目标解析经
 * lookup 委托（数字名→真 procfs），readlink 逐字节同真机；现算串由
 * delayed_call 释放。其余伺服 node->obj->target（D-3 采集值）。 */
static const char *iso_link_target(struct iso_node *node,
				   struct isolview_info *info,
				   struct delayed_call *done)
{
	if (info->live_root.dentry && !strcmp(info->scope, "/proc")) {
		char *name;
		pid_t tgid, tid;

		if (iso_node_is_root_named(node, "self")) {
			tgid = task_tgid_nr(current);
			if (!tgid)
				return ERR_PTR(-ENOENT);
			name = kmalloc(12, GFP_KERNEL);
			if (!name)
				return ERR_PTR(-ENOMEM);
			sprintf(name, "%u", tgid);
			set_delayed_call(done, kfree_link, name);
			return name;
		}
		if (iso_node_is_root_named(node, "thread-self")) {
			tgid = task_tgid_nr(current);
			tid = task_pid_nr(current);
			if (!tid)
				return ERR_PTR(-ENOENT);
			name = kmalloc(32, GFP_KERNEL);
			if (!name)
				return ERR_PTR(-ENOMEM);
			sprintf(name, "%u/task/%u", tgid, tid);
			set_delayed_call(done, kfree_link, name);
			return name;
		}
	}
	return node->obj->target ? node->obj->target : "";
}

static const char *isolview_get_link(struct dentry *dentry, struct inode *inode,
				     struct delayed_call *done)
{
	struct iso_node *node = iso_inode_node(inode);
	struct isolview_info *info = inode->i_sb->s_fs_info;

	/* FWD_LIVE：链接目标与 getattr/open 同源，委托真 fs（审计表）。
	 * 先于 procfs 魔法链判定——活体符号链接（如 /proc/<pid>/exe）的目标
	 * 来自真 fs，node->obj->target 不伺服。 */
	if (node->obj->fwd_state == FWD_LIVE) {
		struct path fp;
		struct dentry *rd;
		struct inode *ri;
		const char *lret;

		if (!dentry) {
			/* RCU 模式：dget 入段安全（原子计数），dput 段外；
			 * dentry 经 dcache RCU 延迟释放，rcu 段内指针稳（A）。
			 * A4：透传 NULL——真 fs 按自身契约处置（kernfs: NULL
			 * → -ECHILD）。代填 rd 会绕过对方守卫，睡在 RCU 段。 */
			rcu_read_lock();
			rd = node->obj->fwd.dentry;
			if (rd)
				dget(rd);
			rcu_read_unlock();
			if (!rd)
				return ERR_PTR(-ECHILD);
			ri = rd->d_inode;
			lret = (ri && ri->i_op->get_link) ?
				ri->i_op->get_link(NULL, ri, done) :
				ERR_PTR(-EINVAL);
			dput(rd);
			return lret;
		}
		if (!fwd_get(node->obj, &fp))
			return ERR_PTR(-ECHILD);
		ri = fp.dentry->d_inode;
		if (ri->i_op->get_link)
			lret = ri->i_op->get_link(fp.dentry, ri, done);
		else
			lret = ERR_PTR(-EINVAL);
		path_put(&fp);
		return lret;
	}
	/* 自源不冒充 RCU 安全：现算串 kmalloc 可睡；captured 串虽查询纯读
	 * 但 delta_refresh 可换写，无 RCU 不可变发布——一律 -ECHILD 回落
	 * ref-walk。规则：委托透传模式，自源不冒充 RCU 安全。 */
	if (!dentry)
		return ERR_PTR(-ECHILD);
	return iso_link_target(node, info, done);
}

/*
 * VFS 两口分工：readlink() 走 .readlink，路径解析走 .get_link。
 * procfs 的 .get_link 用 nd_jump_link（只在 nameidata 上下文安全），
 * readlink() 场景无 nameidata，落到它会解引用空指针。委托件 readlink
 * 直接走 VFS 通用口 vfs_readlink（带真 dentry，proc_get_link 内部按
 * dentry->d_sb 推 pid ns，传视图 dentry 会取到 isolview 的 sb；procfs
 * 自带 .readlink，kernfs 落 i_link/get_link 纯串口）。冻结件与 get_link
 * 同源（iso_link_target），不再 -EINVAL——两口伺服不同串即可被
 * ls/readlink 与 follow 互证为假。
 */
static int isolview_readlink(struct dentry *dentry, char __user *buf,
			     int buflen)
{
	struct inode *inode = d_inode(dentry);
	struct iso_node *node = iso_inode_node(inode);
	struct isolview_info *info = inode->i_sb->s_fs_info;
	DEFINE_DELAYED_CALL(done);
	const char *link;
	int ret;

	if (!node)
		return -EINVAL;
	if (node->obj->fwd_state == FWD_LIVE) {
		struct path fp;

		/* fwd_get 持引用采样（A）：vfs_readlink 期间绑定稳 */
		if (!fwd_get(node->obj, &fp))
			return -EINVAL;
		if (!fp.dentry->d_inode) {
			path_put(&fp);
			return -EINVAL;
		}
		ret = vfs_readlink(fp.dentry, buf, buflen);
		path_put(&fp);
		return ret;
	}
	link = iso_link_target(node, info, &done);
	if (IS_ERR(link))
		return PTR_ERR(link);
	ret = readlink_copy(buf, buflen, link);
	do_delayed_call(&done);
	return ret;
}

const struct inode_operations isolview_symlink_inode_ops = {
	.readlink	= isolview_readlink,
	.get_link	= isolview_get_link,
	.getattr	= isolview_getattr,
	.setattr	= isolview_setattr,
	.listxattr	= isolview_listxattr,
	.permission	= isolview_permission,
};

/*
 * 复验：FWD_LIVE 节点的标签 = 所属任务的当前上下文（procfs pid_revalidate
 * 同款，fs/proc/base.c 经 pid_update_inode -> security_task_to_inode）。
 * inode 的 isec->sid 首次初始化后不再跟域变（zygote -> untrusted_app），
 * 不复验则 app 连自己 /proc/<pid> 都 search 不了（/proc/self/exe 等全
 * EACCES）。任务死则返 0 作废 dentry，与真机死 pid 查无同向。
 */
static int isolview_d_revalidate(struct dentry *dentry, unsigned int flags)
{
	struct inode *inode;
	struct iso_node *node;
	struct task_struct *task;

	/*
	 * RCU 道直通：冻结件与非 pid 转发件身份不变，缓存有效性无需
	 * 重量级复验，返 1 让路径行走留在 lookup_fast/RCU 快速道（原先
	 * 无条件 -ECHILD 把视图所有行走踢出 RCU，每组件多付 ref-walk）。
	 * pid 转发件需任务查验并写 inode 标签（不可在 RCU 下做），退回
	 * ref-walk 慢道。负项语义与 ref-walk 同（恒有效）。
	 */
	if (flags & LOOKUP_RCU) {
		inode = d_inode_rcu(dentry);
		if (!inode)
			return 1;
		node = iso_inode_node(inode);
		if (node && node->obj->fwd_state == FWD_LIVE && node->obj->fwd_pid)
			return -ECHILD;
		return 1;
	}

	inode = d_inode(dentry);
	if (!inode)
		return 1;
	node = iso_inode_node(inode);
	if (!node || node->obj->fwd_state != FWD_LIVE || !node->obj->fwd_pid)
		return 1;

	rcu_read_lock();
	task = find_task_by_vpid(node->obj->fwd_pid);
	if (task)
		get_task_struct(task);
	rcu_read_unlock();
	if (!task)
		return 0;
	security_task_to_inode(task, inode);
	/* 真 inode 同样保鲜：fwd_lookup 经 lookup_one_len 对真父目录做
	 * MAY_EXEC（fs/namei.c lookup_one_common），真标签定格在 setcon 期
	 * 则在此误拒。同一 LSM 钩子、同一语义（标签=任务当前上下文），
	 * 与 procfs pid_update_inode 同源。fwd_get 持引用采样（A）。 */
	{
		struct path fp;

		if (fwd_get(node->obj, &fp)) {
			if (fp.dentry->d_inode)
				security_task_to_inode(task,
						       fp.dentry->d_inode);
			path_put(&fp);
		}
	}
	put_task_struct(task);
	return 1;
}

static void isolview_d_release(struct dentry *dentry)
{
	/* P1 面生命周期：dentry 死期收捕获面（与 fd 读的文件引用并行存活） */
	if (dentry->d_fsdata) {
		dput(dentry->d_fsdata);
		dentry->d_fsdata = NULL;
	}
}

const struct dentry_operations isolview_dentry_ops = {
	.d_revalidate	= isolview_d_revalidate,
	.d_release	= isolview_d_release,
};

/*
 * iget matches object and generation, never ino alone: st_ino is
 * unique only within one real filesystem and a view spans many (/proc /sys
 * /dev /apex /data_mirror ... all carry ino=1; 11492 colliding ino groups
 * in root.mnt).  iget_locked() matches on i_ino (fs/inode.c:find_inode_fast),
 * so keying it by the capture value aliased every cross-mount collision
 * onto the first node materialised -- all of them then served that node's
 * children through i_private.  The captured ino stays the REPORTED i_ino
 * (D-3), so stat / maps / file handles keep the real-machine value.
 * Keying on obj makes the D1 dual-name contract structural: alias link
 * and canonical link share one obj (M2), so both names materialise one
 * inode (two dentries one inode) with no call-site canon discipline.
 * i_private holds the obj (same lifetime as inode); node = obj->home --
 * path-level (M4 revisits).  Object memory outlives every inode on it
 * (put_super frees the tree after shrink/evict, see isolview_put_super),
 * so pointer identity is stable.
 */
struct isolview_iget_key {
	struct iso_object *obj;
	unsigned long ino;
};

static int isolview_iget_test(struct inode *inode, void *data)
{
	const struct isolview_iget_key *key = data;

	return inode->i_private == key->obj && inode->i_ino == key->ino;
}

static int isolview_iget_set(struct inode *inode, void *data)
{
	const struct isolview_iget_key *key = data;

	inode->i_ino = key->ino;
	inode->i_private = key->obj;
	return 0;
}

/* A6 卫生账：evict 即清——inode 亡时撤 obj->inode（否则悬垂：
 * 覆盖 rename 的 d_delete→iput 后无人清，早释判据与 inode_sync 面
 * 都可能踩到陈尸）。 */
void isolview_evict_inode(struct inode *inode)
{
	struct iso_object *obj = iso_inode_obj(inode);
	struct dentry *dead = NULL;
	struct isolview_info *info;

	if (obj) {
		spin_lock(&obj->bind_lock);
		/* An old fd must never detach a newly created generation. */
		if (obj->inode == inode) {
			obj->inode = NULL;
			if (obj->state == NODE_GONE) {
				dead = obj->delta_d;
				obj->delta_d = NULL;
			}
		}
		spin_unlock(&obj->bind_lock);
	}
	truncate_inode_pages_final(&inode->i_data);
	clear_inode(inode);
	if (dead)
		dput(dead);
	if (!obj)
		return;
	if (obj->face_inst) {
		iso_face_node_free(obj->home);
		return;
	}

	/* iso_name_dead() may free obj as soon as we release tree_lock. */
	info = obj->info;
	spin_lock(&info->tree_lock);
	obj->inode_count--;
	spin_unlock(&info->tree_lock);
}

/* maps(/proc/self/maps) 读 i_sb->s_dev（sb 级），看不见 getattr 涂装。
 * 对 isolview inode 改读 node->obj->dev，与 stat 同源，避免自相矛盾。 */
dev_t isolview_inode_dev(struct inode *inode)
{
	struct iso_node *node;

	if (inode->i_sb->s_magic != ISOLVIEW_MAGIC)
		return inode->i_sb->s_dev;
	node = iso_inode_node(inode);
	return node && node->obj->dev ? node->obj->dev : inode->i_sb->s_dev;
}
EXPORT_SYMBOL_GPL(isolview_inode_dev);

static void isolview_inode_fill(struct inode *inode, struct iso_node *node)
{
	inode->i_mode = node->obj->mode;
	i_uid_write(inode, node->obj->uid);
	i_gid_write(inode, node->obj->gid);
	set_nlink(inode, node->obj->nlink);
	i_size_write(inode, node->obj->size);
	inode->i_blocks = node->obj->blocks;
	inode->i_atime = node->obj->atime;
	inode->i_mtime = node->obj->mtime;
	inode->i_ctime = node->obj->ctime;
	if (S_ISCHR(node->obj->mode) || S_ISBLK(node->obj->mode))
		inode->i_rdev = MKDEV(node->obj->rdev_major, node->obj->rdev_minor);
	if (!node->obj->face_inst) {
		struct isolview_info *info = node->obj->info;

		spin_lock(&info->tree_lock);
		node->obj->inode_count++;
		spin_unlock(&info->tree_lock);
	}
	spin_lock(&node->obj->bind_lock);
	if (node->obj->ino == inode->i_ino)
		node->obj->inode = inode;
	spin_unlock(&node->obj->bind_lock);

	if (S_ISDIR(node->obj->mode)) {
		inode->i_op = &isolview_dir_inode_ops;
		inode->i_fop = &isolview_dir_ops;
	} else if (S_ISLNK(node->obj->mode)) {
		inode->i_op = &isolview_symlink_inode_ops;
	} else if (S_ISSOCK(node->obj->mode) || S_ISFIFO(node->obj->mode)) {
		/* A② serve-typed：按型伺服（stat 保真），open ENXIO */
		inode->i_op = &isolview_special_inode_ops;
		inode->i_fop = &isolview_special_ops;
	} else {
		inode->i_op = &isolview_file_inode_ops;
		inode->i_fop = &isolview_file_ops;
		/* 映射委托：delta/FWD 件直用真实文件页缓存（方案 B）。
		 * 不变量：i_mapping->host 永不外泄到用户态。
		 * 持引用采样（A）：映射源 dentry 在采样期间稳。 */
		{
			struct dentry *bd = delta_dget(node->obj);
			struct path fp;

			if (bd) {
				inode->i_mapping =
					bd->d_inode->i_mapping;
				dput(bd);
			} else if (fwd_get(node->obj, &fp)) {
				inode->i_mapping =
					fp.dentry->d_inode->i_mapping;
				path_put(&fp);
			} else {
				inode->i_mapping->a_ops = &isolview_a_ops;
			}
		}
	}
}

struct inode *isolview_iget(struct super_block *sb, struct iso_node *node)
{
	struct isolview_iget_key key = { .obj = node->obj };
	struct inode *inode;
	unsigned long hashval;

	spin_lock(&key.obj->bind_lock);
	if (!key.obj->ino) {
		struct isolview_info *info = sb->s_fs_info;

		key.obj->ino = ISO_INO_SYNTH_BASE +
			       atomic64_inc_return(&info->new_ino);
	}
	/* Recreating a name reuses the object but assigns a new ino.
	 * Spread old generations across buckets, using the same snapshot
	 * for the hash, comparison and insertion.
	 */
	key.ino = key.obj->ino;
	spin_unlock(&key.obj->bind_lock);
	hashval = (unsigned long)key.obj ^ hash_64(key.ino, 32);
	inode = iget5_locked(sb, hashval, isolview_iget_test,
			     isolview_iget_set, &key);
	if (!inode)
		return ERR_PTR(-ENOMEM);
	if (!(inode->i_state & I_NEW))
		return inode;
	isolview_inode_fill(inode, node);
	unlock_new_inode(inode);
	return inode;
}

/* D4 face 变体：iget5 缓存即注册表——test 比对 (face_idx, tgid,
 * start_time) 三元身份（face_iget_test），命中即共享同一 per-task
 * inode；miss 时 set 挂上变体 node（iget5 语义：命中时 data 不被
 * set 消费，调用方释放 spare 变体）。evict 释放变体（生命周期=
 * inode），与 iget 由 inode 缓存锁天然串行，无独立锁面。 */
static int face_iget_test(struct inode *inode, void *data)
{
	struct iso_node *n = iso_inode_node(inode);
	struct iso_node *p = data;

	return n->obj->face_inst && n->obj->face_idx == p->obj->face_idx &&
	       n->obj->face_tgid == p->obj->face_tgid &&
	       n->obj->face_start == p->obj->face_start;
}

static int face_iget_set(struct inode *inode, void *data)
{
	struct iso_node *n = data;

	inode->i_ino = n->obj->ino;
	inode->i_private = n->obj;
	return 0;
}

struct inode *isolview_face_iget(struct super_block *sb, struct iso_node *node)
{
	struct inode *inode;
	unsigned long key;

	key = (unsigned long)node->obj->face_start ^
	      ((unsigned long)node->obj->face_tgid << 20) ^
	      node->obj->face_idx;
	inode = iget5_locked(sb, key, face_iget_test, face_iget_set, node);
	if (!inode) {
		iso_face_node_free(node);
		return ERR_PTR(-ENOMEM);
	}
	if (!(inode->i_state & I_NEW)) {
		/* 命中：spare 变体未被挂用，释放 */
		iso_face_node_free(node);
		return inode;
	}
	isolview_inode_fill(inode, node);
	/* D4 出生口：SID/label = 任务上下文（A① 刷移驻出生点，运行期零写） */
	isolview_face_born(node);
	unlock_new_inode(inode);
	return inode;
}
