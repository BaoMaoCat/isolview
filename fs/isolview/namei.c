// SPDX-License-Identifier: GPL-2.0
/*
 * IsolView: Android kernel-level filesystem view isolation
 * Copyright (C) 2026 BaoMaoCat
 *
 * isolview namei: lookup + readdir + write semantics (V2 五件套).
 *
 * lookup（§1.1 查找序）：delta 命中 → delta 真值；
 * 未命中 → 树节点（base 采集值）；皆无 → ENOENT。delta 件
 * 不回落 base（名字存在只因 delta 有）。
 * unlink/rename：delta 项真操作；base 项返 EROFS（§1.7）。
 * readdir：树子项 + delta 目录列合并排序，delta 优先。
 */
#include <linux/fs.h>
#include <linux/fs_types.h>
#include <linux/fs_struct.h>
#include <linux/mount.h>
#include <linux/file.h>
#include <linux/falloc.h>
#include <linux/mm.h>
#include <linux/isolation.h>
#include <linux/namei.h>
#include <linux/delayed_call.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/list.h>
#include <linux/user_namespace.h>

#include "isolview.h"

extern struct vfsmount *lookup_mnt(const struct path *path);

/*
 * 活体字段随 delta 刷新（V2.3）；身份字段分层（④' 收口，0009）：
 * base=采集行值恒冻结（stat-lies-by-design），delta 出生件=合成 ino +
 * 属主随 backing 刷新（setattr chown 后显示与 DAC 基准同步）。
 */
void node_paint_stat(struct isolview_info *info, struct iso_node *node,
		     struct kstat *st)
{
	node->obj->mode = st->mode;
	node->obj->size = st->size;
	node->obj->blocks = st->blocks;
	node->obj->atime = st->atime;
	node->obj->mtime = st->mtime;
	node->obj->ctime = st->ctime;
	if (!node->obj->ino) {
		node->obj->ino = ISO_INO_SYNTH_BASE +
			    atomic64_inc_return(&info->new_ino);
		node->obj->nlink = st->nlink;
		node->obj->btime = st->btime;
		node->obj->uid = from_kuid(&init_user_ns, st->uid);
		node->obj->gid = from_kgid(&init_user_ns, st->gid);
	} else if (node->obj->ino >= ISO_INO_SYNTH_BASE) {
		/* delta 出生件：身份随 backing（0009，chown 可见）；
		 * 捕获件（采集 ino）恒冻结 */
		node->obj->uid = from_kuid(&init_user_ns, st->uid);
		node->obj->gid = from_kgid(&init_user_ns, st->gid);
	}
}

/* 从活体 kstat 涂 node 形态（绑定即涂装）：fwd_lookup 与 serve_pass 共用——
 * 节点形态在出生口一次定好，不在查询期或旁路各自补。 */
void node_paint_live(struct iso_node *node, struct kstat *st)
{
	node->obj->mode = st->mode;
	node->obj->size = st->size;
	node->obj->blocks = st->blocks;
	node->obj->uid = from_kuid(&init_user_ns, st->uid);
	node->obj->gid = from_kgid(&init_user_ns, st->gid);
	node->obj->nlink = st->nlink;
	node->obj->atime = st->atime;
	node->obj->mtime = st->mtime;
	node->obj->ctime = st->ctime;
	node->obj->btime = st->btime;
}

/* attach 双腿涂装（形态+标签）唯一入口——D8 教训：分腿调用必漏。
 * 标签真源 = 真件 LSM 在核 SID（genfscon/xattr 通吃），落
 * node->obj->label 走既有 xattr 通道；形态取真件 kstat。
 * 调用方不得拆腿再补，新出生口一律走此口。 */
void node_paint_attach(struct iso_node *node, struct inode *src,
		       struct kstat *st)
{
	node_paint_live(node, st);
	node_paint_label_live(node, src);
}

void fwd_unbind(struct iso_node *node)
{
	struct iso_object *obj = node->obj;
	struct path old;
	bool put = false;

	/* 指针清零锁内、path_put 锁外（可睡）——A 换绑原子形 */
	spin_lock(&obj->bind_lock);
	/* 守恒式：fwd.dentry 非空 ⟺ 持有引用要放（含绑而不活的权限专委件） */
	if (obj->fwd.dentry) {
		old = obj->fwd;
		/* 解绑即清（卫生账）：指针置空，防重绑路径把陈尸当已绑 */
		obj->fwd.dentry = NULL;
		obj->fwd.mnt = NULL;
		obj->fwd_state = FWD_NONE;
		put = true;
	}
	spin_unlock(&obj->bind_lock);
	if (put)
		path_put(&old);
}

/* binding 读者助手（A）：锁内 path_get 采样 fwd 绑定。
 * 未绑返 false；调用方用毕 path_put。 */
bool fwd_get(struct iso_object *obj, struct path *out)
{
	spin_lock(&obj->bind_lock);
	/* 活委托语义：fwd_content_live（LIVE∨ALIAS）放行——映射委托（iget/mmap 换 i_mapping）
	 * 等内容面读者全走此口，绑而不活的权限专委件不得入（防冻结面漏真值）。 */
	if (fwd_content_live(obj) && obj->fwd.dentry) {
		*out = obj->fwd;
		path_get(out);
		spin_unlock(&obj->bind_lock);
		return true;
	}
	spin_unlock(&obj->bind_lock);
	return false;
}

/* 000D-b 洞内容面取源：绑真件取 path，不要求 FWD_LIVE——身份面冻结
 * 不转活（paint 谎言保持），只兜 nid=0 无捕获内容的内容面。
 * 与 fwd_get 的差别：fwd_get 只放行 FWD_LIVE（防冻结面漏真值）；
 * 洞件本无冻结内容可保护，故显式开口。成功持引用；0=ok，负=fail。 */
int fwd_get_hole(struct isolview_info *info, struct iso_node *node,
		 struct path *out)
{
	int ret;

	if (node->obj->nid)
		return -EINVAL;
	ret = fwd_bind_live(info, node);
	if (ret)
		return ret;
	spin_lock(&node->obj->bind_lock);
	if (!node->obj->fwd.dentry) {
		spin_unlock(&node->obj->bind_lock);
		return -ENOENT;
	}
	*out = node->obj->fwd;
	path_get(out);
	spin_unlock(&node->obj->bind_lock);
	return 0;
}

static bool name_is_numeric(const char *s)
{
	if (!*s)
		return false;
	for (; *s; s++)
		if (*s < '0' || *s > '9')
			return false;
	return true;
}

/* 新建件身份 = 创建者（真机语义；真文件属主=挂载者是实现细节） */
static void node_paint_creator(struct iso_node *node)
{
	node->obj->uid = from_kuid(&init_user_ns, current_fsuid());
	node->obj->gid = from_kgid(&init_user_ns, current_fsgid());
}

/*
 * FORWARD 委托（D-9 内核形态，delta_bind 同型骨架）：真 fs lookup
 * 命中即绑定伺服。不缓存消失语义——每次 lookup 重走真 procfs，
 * 死 pid 查无 = ENOENT（与真机同向）；活体值全量委托（getattr/open）。
 */
static struct dentry *fwd_lookup(struct dentry *dentry, struct path *base,
				 struct iso_node *parent)
{
	struct isolview_info *info = dentry->d_sb->s_fs_info;
	struct iso_node *node;
	struct inode *inode;
	struct path real;
	struct dentry *d;
	struct kstat st;

	real = *base;
	inode_lock(real.dentry->d_inode);
	d = lookup_one_len(dentry->d_name.name, real.dentry,
			   dentry->d_name.len);
	inode_unlock(real.dentry->d_inode);
	if (IS_ERR(d))
		return d;
	if (d_is_negative(d)) {
		dput(d);
		return ERR_PTR(-ENOENT);
	}
	real.dentry = d;
	if (vfs_getattr(&real, &st, STATX_BASIC_STATS | STATX_BTIME, 0)) {
		dput(d);
		return ERR_PTR(-ENOENT);
	}
	node = iso_node_attach(info, parent, dentry->d_name.name);
	if (!node) {
		dput(d);
		return ERR_PTR(-ENOMEM);
	}
	/* 活体字段一次性落 node（审计表不变式）：mmap/read_folio 的尺寸与
	 * 属主取自 node，不取会退化成 0。内容/标签仍走委托，不缓存。
	 * 形态+标签双腿收口 node_paint_attach（标签真源 = 真 inode SID）。 */
	node_paint_attach(node, real.dentry->d_inode, &st);
	/* 已绑不重绑（卫生账）：attach-dup 竞态守卫——锁内判定（A），
	 * 双线程同过 else 的 mntget 泄漏窗关闭。已绑时放掉本次查找
	 * 的引用，旧绑定保留；未绑才接（real 的 dget 引用转移 + mntget）。 */
	spin_lock(&node->obj->bind_lock);
	if (node->obj->fwd_state == FWD_LIVE || node->obj->fwd.dentry) {
		spin_unlock(&node->obj->bind_lock);
		/* Only the dentry is owned. The mount is borrowed from base. */
		dput(real.dentry);
	} else {
		node->obj->fwd = real;
		mntget(real.mnt);
		node->obj->fwd_state = FWD_LIVE;
		spin_unlock(&node->obj->bind_lock);
	}
	/* 所属任务在此定：proc 根数字名即 pid，子树继承（task/<tid> 与
	 * tgid 共享 cred，SID 同值）。查询侧不再从 rel 反推。 */
	if (!parent->parent) {
		if (kstrtoint((const char *)dentry->d_name.name, 10,
			      &node->obj->fwd_pid))
			node->obj->fwd_pid = 0;
	} else {
		node->obj->fwd_pid = parent->obj->fwd_pid;
	}
	/* 标签已随 attach 收口（node_paint_attach），此处不复涂 */
	inode = isolview_iget(dentry->d_sb, node);
	if (IS_ERR(inode))
		return ERR_CAST(inode);
	d_add(dentry, inode);
	return NULL;
}

/* proc 魔法链（self/thread-self）：目标现算非采集串，无漂移，不参与绑定 */
static bool iso_magic_link(struct isolview_info *info, struct iso_node *node)
{
	return !strcmp(info->scope, "/proc") &&
	       (iso_node_is_root_named(node, "self") ||
		iso_node_is_root_named(node, "thread-self"));
}

static void iso_paint_from_canon(struct iso_node *dst, struct iso_node *canon)
{
	dst->obj->ino = canon->obj->ino;
	dst->obj->mode = canon->obj->mode;
	dst->obj->uid = canon->obj->uid;
	dst->obj->gid = canon->obj->gid;
	dst->obj->nlink = canon->obj->nlink;
	dst->obj->size = canon->obj->size;
	dst->obj->blocks = canon->obj->blocks;
	dst->obj->atime = canon->obj->atime;
	dst->obj->mtime = canon->obj->mtime;
	dst->obj->ctime = canon->obj->ctime;
	dst->obj->btime = canon->obj->btime;
	dst->obj->dev = canon->obj->dev;
	dst->obj->attr = canon->obj->attr;
	dst->obj->amask = canon->obj->amask;
	dst->obj->rdev_major = canon->obj->rdev_major;
	dst->obj->rdev_minor = canon->obj->rdev_minor;
	if (canon->obj->label)
		iso_label_take(dst, kstrdup(canon->obj->label, GFP_KERNEL),
			       ISO_LABEL_LIVE);
}

struct dentry *isolview_lookup(struct inode *dir, struct dentry *dentry,
			       unsigned int flags)
{
	struct iso_node *parent = iso_inode_node(dir);
	struct isolview_info *info = dir->i_sb->s_fs_info;
	struct iso_node *node;
	struct inode *inode;

	parent = parent->obj->home;
	/* FWD_ALIAS 目录的子查找归位到视图树规范节点（防穿过别名逃逸到宿主） */
	if (parent->obj->fwd_state == FWD_ALIAS) {
		parent = iso_alias_canon(info, parent);
		if (!parent) {
			d_add(dentry, NULL);
			return NULL;
		}
		parent = parent->obj->home;
	}

	/*
	 * proc 根下数字名（pid 树）恒委托真 procfs：树里的冻结 pid 行
	 * 不伺服（死 pid 语义以真 procfs 为准，D-9 OPEN 活体）。
	 */
	if (info->live_root.dentry && !parent->parent &&
	    name_is_numeric(dentry->d_name.name))
		return fwd_lookup(dentry, &info->live_root, parent);

	/*
	 * 纯树查找（D-7 查询 0）：delta 状态已由变异点/挂载对账物化进
	 * node，不再逐名探测真目录。delta 新件由 create/对账挂节点。
	 */
	if (parent->obj->fwd_state == FWD_LIVE) {
		/* 全委托目录：delta 写入层优先，其余随真机（动态命名对齐） */
		node = iso_node_find(parent, dentry->d_name.name);
		if (node && delta_backed(node))
			goto hit;
		/*
		 * 身份面（I 行，serve_pass 盖章）：委托区按 basename 拦截，
		 * 伺服规范捕获节点——mountinfo/mountstats/mounts 类命名空间
		 * 身份文本不得随 D-9 委托漏出活体挂载面（fstype 自证为假），
		 * 且与 /proc/mounts 回放、D-12/13/14 涂装同源（D-13 配套）。
		 * 名字集来自 serve_list，零硬编码；无捕获内容（nid=0）落回 live。
		 * S12 读者门控：宿主读者不拦截（见真值），视图读者取回放。
		 */
		if (info->n_faces && isolation_view_reader()) {
			int fi;

			for (fi = 0; fi < info->n_faces; fi++)
				if (!strcmp(dentry->d_name.name,
					    info->faces[fi].name)) {
					struct inode *fin;

					node = info->faces[fi].node;
					if (!node || !node->obj->nid)
						break;
					/* D4：per-task 变体（iget 缓存即注册
					 * 表，命中共享 per-task inode）；全局件
					 * （parent 无 fwd_pid）回落模板伺服
					 * （行标签，拒读=真机同貌 #9） */
					fin = isolview_face_inode_get(info,
						dir->i_sb, fi, parent);
					if (fin) {
						d_add(dentry, fin);
						return NULL;
					}
					goto hit;
				}
		}
		return fwd_lookup(dentry, &parent->obj->fwd, parent);
	}
	node = iso_node_find(parent, dentry->d_name.name);
	if (!node)
		goto try_fwd;
	/* 非 base 非活 = 不存在（半成品/已删统一切负，口径与 build_list 同）；
	 * FWD_LIVE 活体件（L 根/pid/B''）必须豁免——它们无 delta 身份；
	 * 已建立的 FWD_ALIAS 只要规范节点仍在位即直接命中（免重复绑定）。 */
	if (!node_exists(node)) {
		if (node->obj->fwd_state == FWD_ALIAS &&
		    iso_alias_canon(info, node))
			goto hit;
		goto try_fwd;
	}
hit:
	/*
	 * 链接口补全：活体实例上的表 symlink，真机对应件存在且同型 →
	 * 出生口绑定全委托（与 serve L 同三连：bind + paint + label +
	 * FWD_LIVE）。冻结 target 解析进 live 树会过期（NN 重分配族，
	 * /sys/class/regulator），readlink/get_link 必须同源现行值。
	 * proc 魔法链目标现算不绑；delta 件不绑（绑定面只收采集表件）。
	 * 门到 proc scope：root 实例的 live_root 只做权限委托（见
	 * isolview_permission），冻结 symlink 不得随 live 基址转活。
	 */
	if (!strcmp(info->scope, "/proc") && info->live_root.dentry &&
	    node->obj->fwd_state != FWD_LIVE &&
	    !delta_backed(node) && S_ISLNK(node->obj->mode) &&
	    !iso_magic_link(info, node) &&
	    !fwd_bind_live(info, node)) {
		/* 本线程刚发布的绑定（fwd_bind_live 锁内落位）——
		 * 自读自写安全；并发验证者看同一 d_inode 决策同向 */
		struct inode *ri = node->obj->fwd.dentry->d_inode;

		if (ri && S_ISLNK(ri->i_mode)) {
			struct kstat st;

			if (!vfs_getattr(&node->obj->fwd, &st,
					 STATX_BASIC_STATS | STATX_BTIME, 0))
				node_paint_live(node, &st);
			node_paint_label_live(node, ri);
			spin_lock(&node->obj->bind_lock);
			node->obj->fwd_state = FWD_LIVE;
			spin_unlock(&node->obj->bind_lock);
		} else {
			fwd_unbind(node);
		}
	}
	/* 别名入口与规范名共享同一 inode（真机 bind 双名=两 dentry 一
	 * inode）——iget 键=obj（M3）结构保证，免快照过期 */
	inode = isolview_iget(dir->i_sb, node);
	if (IS_ERR(inode))
		return ERR_CAST(inode);
	/* 【E】bind-mount 让行：树节点不遮蔽活绑定。
	 * 若本 dentry 是 mountpoint（装配期 bind），返绑定根——子层走真盘。 */
	if (d_mountpoint(dentry)) {
		struct path p;

		p.mnt = current->fs->pwd.mnt;
		p.dentry = dentry;
		{
			struct vfsmount *m = lookup_mnt(&p);

			if (m) {
				struct dentry *root = m->mnt_root;

				mntput(m);
				iput(inode);
				d_drop(dentry);
				dget(root);
				return root;
			}
		}
	}
	d_add(dentry, inode);
	return NULL;
try_fwd:
	/* fwd 子树下任意名（proc pid 子树）继续委托 */
	if (parent->obj->fwd_state == FWD_LIVE)
		return fwd_lookup(dentry, &parent->obj->fwd, parent);
	/* D8-fix 视图内归一别名：仅当视图树中存在归一等价的规范节点 canon 时
	 * 才建 FWD_ALIAS（视图外宿主名一律 ENOENT，绝不逃逸）。
	 * 权限经 n2 自身 raw 名绑定 live fs 委托；内容/枚举/子查找归位 canon。 */
	{
		struct iso_node *canon =
			iso_name_collides(info, parent, dentry->d_name.name);

		if (canon) {
			struct iso_node *n2 =
				iso_node_attach(info, parent,
						dentry->d_name.name);

			if (n2) {
				iso_paint_from_canon(n2, canon);
				/* 尽力以 raw 名绑 live 供 permission 委托（delta 独有件无 live 则回落 generic） */
				fwd_bind_live(info, n2);
				spin_lock(&n2->obj->bind_lock);
				if (n2->obj->fwd_state == FWD_NONE ||
				    n2->obj->fwd_state == FWD_DEAD)
					n2->obj->fwd_state = FWD_ALIAS;
				spin_unlock(&n2->obj->bind_lock);
				node = n2;
				goto hit;
			}
		}
	}
	pr_debug("isolview: lookup-miss parent=%s name=%.*s ret=-2\n",
		 parent->name, (int)dentry->d_name.len,
		 (const char *)dentry->d_name.name);
	d_add(dentry, NULL);
	return NULL;
}

/* ---------- write semantics (V2 五件套) ---------- */

int isolview_create(struct user_namespace *mnt_userns, struct inode *dir,
		    struct dentry *dentry, umode_t mode, bool excl)
{
	struct iso_node *parent = iso_inode_node(dir);
	struct isolview_info *info = dir->i_sb->s_fs_info;
	struct iso_node *node;
	struct inode *inode;
	struct file *f;
	bool is_new = false;
	int ret;

	parent = parent->obj->home;
	if (parent->obj->fwd_state == FWD_LIVE)
		return -EPERM;	/* procfs 语义：目录内禁 create */
	if (!info->delta_abs)
		return -ENODEV;	/* delta 层未配置，非权限问题 */
	node = iso_node_find(parent, dentry->d_name.name);
	if (!node || node->obj->state == NODE_GONE ||
	    node->obj->state == NODE_ABSENT) {
		if (iso_name_collides(info, parent, dentry->d_name.name))
			return -EEXIST;
	}
	if (!node) {
		node = iso_node_attach(info, parent, dentry->d_name.name);
		if (!node)
			return -ENOMEM;
		is_new = true;
	}
	ret = delta_mkdir_p(info, node, false);
	if (ret)
		goto out_drop;
	/* delta_open(O_CREAT) 内部完成绑定 + 物化刷新 */
	f = delta_open(info, node, O_CREAT | O_WRONLY |
		       (excl ? O_EXCL : O_TRUNC), mode);
	if (IS_ERR(f)) {
		ret = PTR_ERR(f);
		goto out_drop;
	}
	fput(f);
	node_paint_creator(node);
	inode = isolview_iget(dir->i_sb, node);
	if (IS_ERR(inode))
		return PTR_ERR(inode);
	node_paint_label(inode, dir, node, &dentry->d_name);
	/* VFS 契约：->create 族完成时负项已在链，只实例化不动链位——
	 * d_add 含 __d_rehash，对已入链负项=同节点双挂（hlist 2-环），
	 * A5 链圈之源（写侧回执 121 次实证）。 */
	d_instantiate(dentry, inode);
	return 0;
out_drop:
	/* 半成品回滚：失败的新 node 不得留树（查询口径「不存在」） */
	if (is_new)
		iso_node_drop(node);
	return ret;
}

int isolview_mkdir(struct user_namespace *mnt_userns, struct inode *dir,
		   struct dentry *dentry, umode_t mode)
{
	struct iso_node *parent = iso_inode_node(dir);
	struct isolview_info *info = dir->i_sb->s_fs_info;
	struct iso_node *node;
	struct inode *inode;
	bool is_new = false;
	int ret;

	parent = parent->obj->home;
	if (parent->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (!info->delta_abs)
		return -ENODEV;	/* delta 层未配置，非权限问题 */
	node = iso_node_find(parent, dentry->d_name.name);
	if (!node || node->obj->state == NODE_GONE ||
	    node->obj->state == NODE_ABSENT) {
		if (iso_name_collides(info, parent, dentry->d_name.name))
			return -EEXIST;
	}
	if (!node) {
		node = iso_node_attach(info, parent, dentry->d_name.name);
		if (!node)
			return -ENOMEM;
		is_new = true;
	}
	ret = delta_mkdir_p(info, node, true);
	if (ret)
		goto out_drop;
	/* 000A：建名族 revive 口——rm→同名重建（GONE 僵尸找回）必须
	 * 换绑+转 DELTA，否则 lookup 切负、其内建件 ENOENT */
	delta_revive_dir(info, node);
	node_paint_creator(node);
	inode = isolview_iget(dir->i_sb, node);
	if (IS_ERR(inode))
		return PTR_ERR(inode);
	node_paint_label(inode, dir, node, &dentry->d_name);
	/* VFS 契约：->create 族完成时负项已在链，只实例化不动链位——
	 * d_add 含 __d_rehash，对已入链负项=同节点双挂（hlist 2-环），
	 * A5 链圈之源（写侧回执 121 次实证）。 */
	d_instantiate(dentry, inode);
	return 0;
out_drop:
	if (is_new)
		iso_node_drop(node);
	return ret;
}

int isolview_unlink(struct inode *dir, struct dentry *dentry)
{
	struct iso_node *parent = iso_inode_node(dir);
	struct isolview_info *info = dir->i_sb->s_fs_info;
	struct iso_node *node;

	parent = parent->obj->home;
	if (parent->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (!info->delta_abs)
		return -ENODEV;	/* delta 层未配置，非权限问题 */
	node = iso_node_find(parent, dentry->d_name.name);
	if (!node)
		return -ENOENT;
	/* 两层门（#16/#21）：FWD 委托件不支持变异（EPERM，490 父门同向）；
	 * T0 名不可变 EROFS（全族归位·名面单点）；仅 delta 件可删 */
	if (node->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (t0_name_immutable(node))
		return -EROFS;
	switch (node->obj->state) {
	case NODE_DELTA:
		return delta_unlink(info, node);
	default:
		return -ENOENT;
	}
}

/* rmdir：unlink 的目录版。非空 ENOTEMPTY（树活项先查，delta 层
 * vfs_rmdir 兜底）；base 目录返 EROFS。 */
int isolview_rmdir(struct inode *dir, struct dentry *dentry)
{
	struct iso_node *parent = iso_inode_node(dir);
	struct isolview_info *info = dir->i_sb->s_fs_info;
	struct iso_node *node;
	struct rb_node *n;

	parent = parent->obj->home;
	if (parent->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (!info->delta_abs)
		return -ENODEV;	/* delta 层未配置，非权限问题 */
	node = iso_node_find(parent, dentry->d_name.name);
	if (!node)
		return -ENOENT;
	/* 两层门（#16/#21）：FWD→EPERM；T0 名不可变→EROFS（名面单点）；仅 delta 目录可删 */
	if (node->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (t0_name_immutable(node))
		return -EROFS;
	switch (node->obj->state) {
	case NODE_DELTA:
		break;
	default:
		return -ENOENT;
	}
	for (n = rb_first(&node->obj->children); n; n = rb_next(n)) {
		struct iso_node *s = rb_entry(n, struct iso_node, rb);

		if (node_exists(s))
			return -ENOTEMPTY;
	}
	return delta_rmdir(info, node);
}

int isolview_tmpfile(struct user_namespace *mnt_userns, struct inode *dir,
		     struct file *file, umode_t mode)
{
	struct iso_node *parent = iso_inode_node(dir);
	struct isolview_info *info = dir->i_sb->s_fs_info;
	struct iso_node *node;
	struct inode *inode;
	int ret;

	parent = parent->obj->home;
	if (parent->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (!info->delta_abs)
		return -ENODEV;
	node = iso_node_attach(info, parent, ".tmpfile");
	if (!node)
		return -ENOMEM;
	ret = delta_tmpfile(info, node, mode);
	if (ret) {
		iso_node_drop(node);
		return ret;
	}
	node_paint_creator(node);
	inode = isolview_iget(dir->i_sb, node);
	if (IS_ERR(inode)) {
		iso_node_drop(node);
		return PTR_ERR(inode);
	}
	node_paint_label(inode, dir, node, &file->f_path.dentry->d_name);
	d_tmpfile(file, inode);
	return finish_open_simple(file, 0);
}

/* 硬链接：一 inode 双名（D1 同构）——iso_node_alias 挂路径边共享 obj，
 * delta_link 落背盘第二名。两层门同 unlink：FWD→EPERM、base→EROFS。 */
int isolview_link(struct dentry *old_dentry, struct inode *dir,
		  struct dentry *dentry)
{
	struct iso_node *src = iso_inode_node(old_dentry->d_inode);
	struct iso_node *parent = iso_inode_node(dir);
	struct isolview_info *info = dir->i_sb->s_fs_info;
	struct iso_node *alias;
	int ret;

	parent = parent->obj->home;
	if (parent->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (!info->delta_abs)
		return -ENODEV;
	if (!src)
		return -ENOENT;
	if (src->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (t0_name_immutable(src))
		return -EROFS;
	switch (src->obj->state) {
	case NODE_DELTA:
		break;
	default:
		return -ENOENT;
	}
	if (iso_name_collides(info, parent, dentry->d_name.name))
		return -EEXIST;
	alias = iso_node_alias(info, parent, dentry->d_name.name, src);
	if (!alias)
		return -ENOMEM;
	ret = delta_link(info, src, alias);
	if (ret) {
		iso_node_drop(alias);
		return ret;
	}
	inc_nlink(old_dentry->d_inode);
	ihold(old_dentry->d_inode);
	d_instantiate(dentry, old_dentry->d_inode);
	return 0;
}

/* symlink 变异点：delta 层落链 + target 落 node（创建侧闭合旧债#3） */
int isolview_symlink(struct user_namespace *mnt_userns, struct inode *dir,
		     struct dentry *dentry, const char *symname)
{
	struct iso_node *parent = iso_inode_node(dir);
	struct isolview_info *info = dir->i_sb->s_fs_info;
	struct iso_node *node;
	struct inode *inode;
	bool is_new = false;
	int ret;

	parent = parent->obj->home;
	if (parent->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (!info->delta_abs)
		return -ENODEV;	/* delta 层未配置，非权限问题 */
	node = iso_node_find(parent, dentry->d_name.name);
	if (!node || node->obj->state == NODE_GONE ||
	    node->obj->state == NODE_ABSENT) {
		if (iso_name_collides(info, parent, dentry->d_name.name))
			return -EEXIST;
	}
	if (!node) {
		node = iso_node_attach(info, parent, dentry->d_name.name);
		if (!node)
			return -ENOMEM;
		is_new = true;
	}
	ret = delta_mkdir_p(info, node, false);
	if (ret)
		goto out_drop;
	ret = delta_symlink(info, node, symname);
	if (ret)
		goto out_drop;
	kfree(node->obj->target);
	node->obj->target = kstrdup(symname, GFP_KERNEL);
	node_paint_creator(node);
	inode = isolview_iget(dir->i_sb, node);
	if (IS_ERR(inode))
		return PTR_ERR(inode);
	node_paint_label(inode, dir, node, &dentry->d_name);
	/* VFS 契约：->create 族完成时负项已在链，只实例化不动链位——
	 * d_add 含 __d_rehash，对已入链负项=同节点双挂（hlist 2-环），
	 * A5 链圈之源（写侧回执 121 次实证）。 */
	d_instantiate(dentry, inode);
	return 0;
out_drop:
	if (is_new)
		iso_node_drop(node);
	return ret;
}

int isolview_rename(struct user_namespace *mnt_userns, struct inode *old_dir,
		    struct dentry *old_dentry, struct inode *new_dir,
		    struct dentry *new_dentry, unsigned int flags)
{
	struct iso_node *op = iso_inode_node(old_dir);
	struct iso_node *np = iso_inode_node(new_dir);
	struct isolview_info *info = old_dir->i_sb->s_fs_info;
	struct iso_node *src, *dst;
	const char *old_name = old_dentry->d_name.name;
	const char *new_name = new_dentry->d_name.name;
	char *new_rel, *old_rel;
	const char *tgt_name = new_name;
	char *tgt_alloc = NULL;
	int ret;

	op = op->obj->home;
	np = np->obj->home;
	if (op->obj->fwd_state == FWD_LIVE || np->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (!info->delta_abs)
		return -ENODEV;	/* delta 层未配置，非权限问题 */
	/* 项目不支持 whiteout（overlayfs copy-up 专用）；只放行 EXCHANGE */
	if (flags & ~RENAME_EXCHANGE)
		return -EINVAL;
	src = iso_node_find(op, old_name);
	if (!src)
		return -ENOENT;
	/* 两层门（#16/#21）：FWD→EPERM（原谎报 ENOENT）；ABSENT/GONE→ENOENT。
	 * base 面不在此拒——物化点按 nid 判（ghost 可物化挪、内容件 EROFS） */
	if (src->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (src->obj->state == NODE_ABSENT || src->obj->state == NODE_GONE)
		return -ENOENT;
	dst = iso_node_find(np, new_name);
	if (dst == src)
		return 0;
	/* D10d/D10f：目标名按真机语义解析。真机实测 mv foo→ZWSP-foo
	 * = EINVAL（归一自改名，同 inode）；撞他节点 = f2fs_set_link
	 * 原地替换并保留目标原始名（实测 mv bar→Foo 后名仍 foo）；
	 * 死名（GONE/ABSENT）不参与碰撞，其槽位不挡路（真机无墓碑）。 */
	if (!dst || dst->obj->state == NODE_GONE ||
	    dst->obj->state == NODE_ABSENT) {
		struct iso_node *hit = iso_name_collides(info, np, new_name);

		if (hit == src)
			return -EINVAL;
		if (hit) {
			if (dst)
				iso_node_drop(dst);	/* 墓碑槽位让位 */
			tgt_alloc = kstrdup(hit->name, GFP_KERNEL);
			if (!tgt_alloc)
				return -ENOMEM;
			tgt_name = tgt_alloc;
			dst = hit;
		} else if (dst) {
			iso_node_drop(dst);	/* 纯墓碑目标：彻底消名 */
			dst = NULL;
		}
	}

	new_rel = iso_rel_join(np, tgt_name);
	if (!new_rel)
		return -ENOMEM;
	/* src_rel 须 rekey 前取旧路径（M4 惰性 rel 按需构造） */
	old_rel = iso_node_rel_dup(src);
	if (!old_rel) {
		kfree(new_rel);
		return -ENOMEM;
	}

	/* F5 单 node 语义：delta 搬家先做（树不动，失败干净返回），
	 * 绑定回 src；名字由 rekey 承接——同 ino 延续，与 d_move 对齐 */
	ret = delta_rename(info, src, old_rel, np, tgt_name, flags);
	if (ret)
		goto out_rel;

	/* 覆盖目标让位 → node 树搬家。
	 * base 源与 delta 源同路径，单挂载 mv 语义正确；
	 * 债 #16 收窄为跨挂载残留（remount 时 T0 base 旧名复活）。 */
	if (flags & RENAME_EXCHANGE) {
		char *tname;
		struct iso_node *tp;
		struct rb_node **p, *q = NULL;
		struct iso_node *s;

		if (!dst) {
			ret = -ENOENT;
			goto out_rel;
		}
		spin_lock(&info->tree_lock);
		rb_erase(&src->rb, &src->parent->obj->children);
		rb_erase(&dst->rb, &dst->parent->obj->children);
		tname = src->name;
		src->name = dst->name;
		dst->name = tname;
		tp = src->parent;
		src->parent = dst->parent;
		dst->parent = tp;
		p = &src->parent->obj->children.rb_node;
		while (*p) {
			q = *p;
			s = rb_entry(q, struct iso_node, rb);
			if (strcmp(src->name, s->name) < 0)
				p = &q->rb_left;
			else
				p = &q->rb_right;
		}
		rb_link_node(&src->rb, q, p);
		rb_insert_color(&src->rb, &src->parent->obj->children);
		p = &dst->parent->obj->children.rb_node;
		q = NULL;
		while (*p) {
			q = *p;
			s = rb_entry(q, struct iso_node, rb);
			if (strcmp(dst->name, s->name) < 0)
				p = &q->rb_left;
			else
				p = &q->rb_right;
		}
		rb_link_node(&dst->rb, q, p);
		rb_insert_color(&dst->rb, &dst->parent->obj->children);
		spin_unlock(&info->tree_lock);
		goto out_rel;
	}
	if (dst)
		iso_node_drop(dst);
	ret = iso_node_rekey(src, np, tgt_name);
	if (ret) {
		/* rekey 失败（ENOMEM）：delta 已搬，补偿搬回旧名 */
		if (delta_rename(info, src, new_rel, op, old_name, 0))
			pr_warn("isolview: rekey failed: %d, delta moved\n",
				ret);
		goto out_rel;
	}
	ret = 0;
out_rel:
	kfree(tgt_alloc);
	kfree(old_rel);
	kfree(new_rel);
	return ret;
}

/* ---------- merged readdir ---------- */

struct isolview_dirent {
	u64		ino;
	unsigned char	type;
	char		name[];
};

struct isolview_dirlist {
	int			n;
	int			cap;
	u64			pino;	/* 000C：.. 快照（出生时父号冻结） */
	struct isolview_dirent	**e;
};

static int list_add_ent(struct isolview_dirlist *list, const char *name,
			u64 ino, unsigned char type)
{
	struct isolview_dirent *e;
	struct isolview_dirent **tmp;
	int len = strlen(name);

	e = kmalloc(sizeof(*e) + len + 1, GFP_KERNEL);
	if (!e)
		return -ENOMEM;
	e->ino = ino;
	e->type = type;
	memcpy(e->name, name, len + 1);
	if (list->n == list->cap) {
		int ncap = list->cap ? list->cap * 2 : 64;

		tmp = krealloc(list->e, ncap * sizeof(*tmp), GFP_KERNEL);
		if (!tmp) {
			kfree(e);
			return -ENOMEM;
		}
		list->e = tmp;
		list->cap = ncap;
	}
	list->e[list->n++] = e;
	return 0;
}

static void list_free(struct isolview_dirlist *list)
{
	int i;

	for (i = 0; i < list->n; i++)
		kfree(list->e[i]);
	kfree(list->e);
	kfree(list);
}

/* delta 优先，delta 件不回落 base */
static struct isolview_dirlist *build_list(struct iso_node *dirn)
{
	struct isolview_dirlist *list;
	struct rb_node *n;
	int ret;

	dirn = dirn->obj->home;
	list = kzalloc(sizeof(*list), GFP_KERNEL);
	if (!list)
		return ERR_PTR(-ENOMEM);
	/* 000C：
	 * .. 号出生快照（真机孤儿 d_parent 冻结语义）——父此后复生
	 * 换号不回灌僵尸 fd 的 .. */
	list->pino = dirn->parent ? dirn->parent->obj->ino : dirn->obj->ino;

	/*
	 * 纯树归并（物化口径）：rb 序即字典序，单趟收集；
	 * 已删 delta 件天然不出现（node 状态已定生死）。
	 */
	for (n = rb_first(&dirn->obj->children); n; n = rb_next(n)) {
		struct iso_node *s = rb_entry(n, struct iso_node, rb);

		if (!node_exists(s))
			continue;
		ret = list_add_ent(list, s->name, s->obj->ino,
				   fs_umode_to_dtype(s->obj->mode));
		if (ret) {
			list_free(list);
			return ERR_PTR(ret);
		}
	}
	return list;
}

static int isolview_iterate(struct file *file, struct dir_context *ctx)
{
	struct iso_node *dirn = iso_inode_node(file_inode(file));
	struct isolview_dirlist *list = file->private_data;
	loff_t i;

	if (fwd_content_live(dirn->obj)) {
		struct file *real = file->private_data;

		if (!real) {
			/* fwd_get 持引用采样（A）：dentry_open 持自身引用后放 */
			struct path fp;

			if (!fwd_get(dirn->obj, &fp))
				return -ENOENT;
			real = dentry_open(&fp,
					   O_RDONLY | O_DIRECTORY | O_NOATIME,
					   current_cred());
			path_put(&fp);
			if (IS_ERR(real))
				return PTR_ERR(real);
			file->private_data = real;
		}
		return iterate_dir(real, ctx);
	}
	if (!list) {
		struct iso_node *list_dir = dirn;

		/* FWD_ALIAS 目录枚举走视图树规范节点的 children（不透宿主 live 目录） */
		if (dirn->obj->fwd_state == FWD_ALIAS) {
			list_dir = iso_alias_canon(dirn->obj->info, dirn);
			if (!list_dir)
				return -ENOENT;
		}
		list = build_list(list_dir);
		if (IS_ERR(list))
			return PTR_ERR(list);
		file->private_data = list;
	}

	if (ctx->pos == 0) {
		/* 000B：.
		 * ino 取 inode 快照（出生冻结值）——复生后 obj->ino 换新号，
		 * 僵尸 fd 的 . 应仍示旧号（真机同构） */
		if (!dir_emit(ctx, ".", 1, file_inode(file)->i_ino, DT_DIR))
			return 0;
		ctx->pos = 1;
	}
	if (ctx->pos == 1) {
		/* 000C：.. 取快照（同 . 口径）——父复生后 obj->ino 换新号 */
		if (!dir_emit(ctx, "..", 2, list->pino, DT_DIR))
			return 0;
		ctx->pos = 2;
	}

	for (i = 0; i < list->n; i++) {
		struct isolview_dirent *e = list->e[i];

		if (i + 2 < ctx->pos)
			continue;
		if (!dir_emit(ctx, e->name, strlen(e->name), e->ino, e->type))
			return 0;
		ctx->pos = i + 3;
	}
	return 0;
}

static int isolview_dir_release(struct inode *inode, struct file *file)
{
	struct iso_node *dirn = iso_inode_node(inode);

	if (dirn && fwd_content_live(dirn->obj)) {
		if (file->private_data) {
			fput(file->private_data);
			file->private_data = NULL;
		}
		return 0;
	}
	if (file->private_data) {
		list_free(file->private_data);
		file->private_data = NULL;
	}
	return 0;
}

/* 目录 fsync：真机 ext4/f2fs 合法（刷 dirent）。视图缺此口时 VFS 回
 * -EINVAL——MT「sync recovery directory」踩中。口径同 isolview_fsync：
 * 有 backing（FWD_LIVE/delta）则真 fsync；冻结面无脏 dirent，返 0。
 * 不复用 isolview_fsync：目录 private_data 是 dirlist*，不是 file*。 */
static int isolview_dir_fsync(struct file *file, loff_t start, loff_t end,
			      int datasync)
{
	struct inode *inode = file_inode(file);
	struct iso_node *node = iso_inode_node(inode);
	struct isolview_info *info = inode->i_sb->s_fs_info;
	struct file *real = NULL;
	struct path fp;
	struct dentry *bd;
	int ret;

	if (node->obj->fwd_state == FWD_LIVE) {
		if (!fwd_get(node->obj, &fp))
			return 0;
		real = dentry_open(&fp, O_RDONLY | O_DIRECTORY | O_NOATIME,
				   current_cred());
		path_put(&fp);
	} else {
		bd = delta_dget(node->obj);
		if (!bd)
			return 0;	/* 冻结目录：无脏 dirent */
		fp.mnt = info->delta_root.mnt;
		fp.dentry = bd;
		real = dentry_open(&fp, O_RDONLY | O_DIRECTORY | O_NOATIME,
				   current_cred());
		dput(bd);
	}
	if (IS_ERR(real))
		return PTR_ERR(real);
	ret = vfs_fsync(real, datasync);
	fput(real);
	return ret;
}

const struct file_operations isolview_dir_ops = {
	.iterate_shared	= isolview_iterate,
	.release	= isolview_dir_release,
	.llseek		= generic_file_llseek,
	.read		= generic_read_dir,
	.fsync		= isolview_dir_fsync,
};

/* delta/FWD 洞位 mkwrite：generic 只标脏不落块，f2fs 对无块脏 folio
 * 回写静默丢（msync 假成功、od 读回零——T2b 真因）。先落块再转正。
 * 不借 f2fs_vm_page_mkwrite：其 file_inode(vma->vm_file) 是视图 inode，
 * F2FS_I_SB 取错崩。mkwrite 进入时 folio 未锁可睡眠（do_shared_fault
 * 先 unlock_page）。KEEP_SIZE 不越 i_size。 */
static vm_fault_t isolview_page_mkwrite(struct vm_fault *vmf)
{
	struct file *real = vmf->vma->vm_file->private_data;
	loff_t start = (loff_t)vmf->pgoff << PAGE_SHIFT;
	int err;

	err = vfs_fallocate(real, FALLOC_FL_KEEP_SIZE,
			    start, page_size(vmf->page));
	if (err)
		return vmf_error(err);
	return filemap_page_mkwrite(vmf);
}

static const struct vm_operations_struct isolview_vm_ops = {
	.fault		= filemap_fault,
	.map_pages	= filemap_map_pages,
	.page_mkwrite	= isolview_page_mkwrite,
};

/* mmap 守卫：base 件只读快照且 a_ops 无写路径，拒 SHARED 写防 panic。
 * delta/FWD 件 i_mapping 已委托真实文件，写路径由真 a_ops 承接。 */
static int isolview_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct inode *inode = file_inode(file);
	struct iso_node *node = iso_inode_node(inode);
	bool delegated;
	int ret;

	/* 映射派生收口：以绑定态为真相源现算（delta_d/fwd），历史派生
	 * 时序不可依赖（防御纵深）。T2b 真因不在切换失效——是 generic
	 * mkwrite 洞位不落块，见 isolview_page_mkwrite。
	 * 持引用采样（A）：delta_dget/fwd_get 锁内取+ref，映射源 dentry
	 * 在采样期间不可被释放。 */
	{
		struct dentry *bd = delta_dget(node->obj);
		struct path fp;

		if (bd) {
			inode->i_mapping = bd->d_inode->i_mapping;
			dput(bd);
			delegated = true;
		} else if (fwd_get(node->obj, &fp)) {
			inode->i_mapping = fp.dentry->d_inode->i_mapping;
			path_put(&fp);
			delegated = true;
		} else if (!node->obj->nid &&
			   !fwd_get_hole(inode->i_sb->s_fs_info, node, &fp)) {
			/* 000D-b：洞映射委托——与 open 同源真 mapping */
			inode->i_mapping = fp.dentry->d_inode->i_mapping;
			path_put(&fp);
			delegated = true;
		} else {
			delegated = false;
		}
		if (delegated)
			file->f_mapping = inode->i_mapping;
	}

	if ((vma->vm_flags & VM_WRITE) && (vma->vm_flags & VM_SHARED) &&
	    !delta_backed(node) && node->obj->fwd_state != FWD_LIVE)
		return -EACCES;
	ret = generic_file_mmap(file, vma);
	if (ret)
		return ret;
	/* 委托映射装专用 vm_ops（与映射委托同判据）：洞位 mkwrite 先落块。
	 * 基件读映射无写路径，generic 足够。 */
	if (delegated)
		vma->vm_ops = &isolview_vm_ops;
	return 0;
}

const struct file_operations isolview_file_ops = {
	.open		= isolview_open,
	.release	= isolview_file_release,
	.read_iter	= isolview_read_iter,
	.write_iter	= isolview_write_iter,
	.mmap		= isolview_mmap,
	.fsync		= isolview_fsync,
	.unlocked_ioctl	= isolview_ioctl,
	.fallocate	= isolview_fallocate,
	.llseek		= generic_file_llseek,
};
/* serve_live 懒绑定：live_root⊕rel 逐段走真 fs，持 node->obj->fwd（同 FWD_LIVE 引用形
 * 态）。只绑内容源——getattr/xattr 仍走采集值（冻结管身份、转发管状态）。 */
int fwd_bind_live(struct isolview_info *info, struct iso_node *node)
{
	struct path p;
	char *buf;
	int ret = 0;

	if (node->obj->fwd.dentry)
		return 0;
	/* 负缓存：已试无真件不再重走（调用方靠返回值判成败，返 -ENOENT
	 * 保持「未绑定」语义——symlink 路径 !fwd_bind_live() 后解引用安全） */
	if (node->obj->fwd_state == FWD_DEAD)
		return -ENOENT;
	if (!info->live_root.dentry)
		return -ENOENT;
	buf = iso_node_rel_dup(node);
	if (!buf)
		return -ENOMEM;
	if (!buf[0]) {
		/* 视图根 = live_root 本身 */
		kfree(buf);
		p.mnt = info->live_root.mnt;
		p.dentry = info->live_root.dentry;
		mntget(p.mnt);
		dget(p.dentry);
		goto publish;
	}
	/* 不带 LOOKUP_DOWN：move 后视图挂在 live_root 根 dentry 之上，
	 * 起点下钻会走进视图自身（自绑→自委托→递归炸栈，实证 panic）。
	 * 目标是旧根自己的子树。 */
	ret = vfs_path_lookup(info->live_root.dentry, info->live_root.mnt,
			      buf, 0, &p);
	kfree(buf);
	if (ret) {
		/* 无真件 = 终态负缓存；瞬态错（ENOMEM/EACCES）保持可重试 */
		if (ret == -ENOENT) {
			spin_lock(&node->obj->bind_lock);
			if (node->obj->fwd_state == FWD_NONE)
				node->obj->fwd_state = FWD_DEAD;
			spin_unlock(&node->obj->bind_lock);
		}
		return ret;
	}
	if (d_is_negative(p.dentry)) {
		/* 真机名已消失（动态命名漂移）：不得入链，负 dentry 无 inode */
		path_put(&p);
		spin_lock(&node->obj->bind_lock);
		if (node->obj->fwd_state == FWD_NONE)
			node->obj->fwd_state = FWD_DEAD;
		spin_unlock(&node->obj->bind_lock);
		return -ENOENT;
	}
publish:
	/* 发布锁内（A）：双线程同过早退检查时，后到者放掉自己的 path，
	 * 旧绑定保留——裸 assign 的覆盖泄漏窗关闭 */
	spin_lock(&node->obj->bind_lock);
	if (node->obj->fwd.dentry) {
		spin_unlock(&node->obj->bind_lock);
		path_put(&p);
		return 0;
	}
	node->obj->fwd = p;
	spin_unlock(&node->obj->bind_lock);
	return 0;
}
