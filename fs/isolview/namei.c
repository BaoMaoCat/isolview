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
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/pid.h>
#include <linux/nsproxy.h>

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
	if (S_ISCHR(st->mode) || S_ISBLK(st->mode)) {
		node->obj->rdev_major = MAJOR(st->rdev);
		node->obj->rdev_minor = MINOR(st->rdev);
	}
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

static bool name_is_numeric(const char *s)
{
	if (!*s)
		return false;
	for (; *s; s++)
		if (*s < '0' || *s > '9')
			return false;
	return true;
}

/* ========== 动态 pid 树 P(V)（收口「列得出但 stat 说没有」） ==========
 *
 * 视图 pid 集 P(V) = { task | task 的 mnt ns == 本视图 mnt ns }。
 *
 * 真机语义（fs/proc/base.c）：pid 段是每次访问现算的动态集合，不是一张表；
 * readdir / lookup / getattr / permission 四面共用同一可见性判据
 * has_pid_permissions()（base.c:760-777）；不可见一律 -ENOENT——
 * 「列不出 = stat 不到 = 打不开」（base.c:793-802 与 2050-2056 的一致性契约）。
 *
 * 此前的缺陷：fwd_lookup() 内的 iso_node_attach() 把每次 lookup 的数字名
 * 物化进视图树 children，而 build_list() 枚举的正是这棵树——两边不同源，
 * 于是死 pid 与越界 pid 都表现为「列得出但 stat 说没有」。
 * 此处收口：pid 段不落树，按 P(V) 现算。
 */
bool isolview_pid_visible(struct isolview_info *info,
			  struct task_struct *task)
{
	struct nsproxy *n;
	bool ok = false;

	if (!task || !info->view_ns)
		return false;
	/* switch_task_namespaces() 以 task_lock 保护 task->nsproxy */
	task_lock(task);
	n = task->nsproxy;
	if (n && isolation_owner(n->mnt_ns) == info->view_ns)
		ok = pid_alive(task);
	task_unlock(task);
	return ok;
}

static struct task_struct *isolview_task_by_name(const char *name)
{
	struct task_struct *task;
	int tgid;

	if (kstrtoint(name, 10, &tgid) || tgid <= 0)
		return NULL;
	rcu_read_lock();
	task = find_task_by_vpid((pid_t)tgid);
	if (task)
		get_task_struct(task);
	rcu_read_unlock();
	return task;
}

/* /proc 实例根：pid 段只在此目录生效 */
static bool isolview_is_proc_root(struct iso_node *dirn)
{
	return dirn == iso_backend(dirn)->root && !strcmp(iso_backend(dirn)->scope, "/proc");
}

static bool isolview_is_mali_kprcs(struct iso_node *dirn)
{
	return dirn && dirn->name && !strcmp(dirn->name, "kprcs") &&
	       dirn->parent && dirn->parent->name &&
	       !strcmp(dirn->parent->name, iso_backend(dirn)->info->gpu_node) &&
	       !strcmp(iso_backend(dirn)->scope, "/sys");
}

/* task 派生 pid 目录（C9：视图 = 一台独立机器）。
 * 真机 procfs 从不「转发」——proc_pid_make_inode(sb, task, mode) 从 task 建
 * inode，pid_getattr 用 task_dump_owner 填属主（base.c:1891/1962/2036），
 * 身份面与 readdir 的可见性判据同源于 task，故「列出 = 能 stat」是结构上
 * 成立的。此处对齐：pid 目录身份面从 task 现算，不依赖 live lookup。
 * （live lookup 会被 host 的 hidepid + SELinux 拒，那正是残差 3 条的来源。） */
static void node_paint_from_task(struct iso_node *node,
				 struct task_struct *task, int tgid)
{
	const struct cred *cred;

	node->obj->ino = ISO_INO_PID(tgid);
	node->obj->mode = S_IFDIR | 0555;
	node->obj->nlink = ISO_PID_DIR_NLINK;
	node->obj->size = 0;
	node->obj->blocks = 0;
	/* 真机 task_dump_owner 默认面 = cred->euid / cred->egid */
	rcu_read_lock();
	cred = __task_cred(task);
	node->obj->uid = from_kuid(&init_user_ns, cred->euid);
	node->obj->gid = from_kgid(&init_user_ns, cred->egid);
	rcu_read_unlock();
}

/* pid 目录识别：/proc 根下、fwd_pid 已定的节点 */
bool iso_node_is_pid_dir(struct iso_node *node)
{
	return node->obj->fwd_pid && node->parent &&
	       isolview_is_proc_root(node->parent);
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
	struct path real;
	struct dentry *d;
	struct kstat st;

	inode_lock(base->dentry->d_inode);
	d = lookup_one_len(dentry->d_name.name, base->dentry,
			   dentry->d_name.len);
	inode_unlock(base->dentry->d_inode);
	if (IS_ERR(d))
		return d;
	if (d_is_negative(d)) {
		dput(d);
		return ERR_PTR(-ENOENT);
	}
	real.dentry = d;
	real.mnt = mntget(base->mnt);
	{
		int gerr = vfs_getattr(&real, &st, STATX_BASIC_STATS | STATX_BTIME, 0);

		if (gerr) {
			path_put(&real);
			return ERR_PTR((gerr == -EACCES || gerr == -EPERM) ?
				       gerr : -ENOENT);
		}
	}
	/* Preserve owning task across proc pid subtrees (task/<tid> shares cred). */
	return isolview_fwd_publish(dentry, parent, &real, &st, NULL, 0,
				    parent->obj->live_readonly,
				    parent->obj->fwd_pid,
				    parent->obj->face_start);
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
	if (iso_backend(parent)->live_root.dentry && isolview_is_proc_root(parent) &&
	    name_is_numeric(dentry->d_name.name)) {
		/* P(V)：与 readdir 同一可见性判据、同一结果。真机契约
		 * （base.c:793-802）「看不见 = 不存在」——不可见一律负
		 * dentry（-ENOENT），绝不落树；可见才转发真 procfs。
		 * 原实现无此闸，数字名无条件 fwd_lookup 且物化进树，
		 * 于是 readdir 列得出、stat 说没有。 */
		struct task_struct *t =
			isolview_task_by_name(dentry->d_name.name);
		struct iso_node *node;
		struct inode *inode;
		int tgid = 0;

		if (!t || !isolview_pid_visible(info, t)) {
			bool is_parent = false;

			if (t) {
				rcu_read_lock();
				is_parent = isolview_is_real_parent(t);
				rcu_read_unlock();
				put_task_struct(t);
			}
			return ERR_PTR(is_parent ? -EACCES : -ENOENT);
		}
		if (kstrtoint(dentry->d_name.name, 10, &tgid))
			tgid = 0;
		/* task 派生身份面（C9）：不 fwd_lookup。那条路的 live lookup
		 * 会被 host 的 hidepid + SELinux 拒，正是「列得出但 stat 说
		 * 没有」的来源。身份面从 task 现算，与 readdir 的 P(V) 同源。 */
		/* A reused PID must not inherit the old task's pinned subtree.
		 * Only detach its name; open files retain the old objects until
		 * teardown. Parallel same-name lookups are serialized by VFS.
		 */
		node = iso_node_find(parent, dentry->d_name.name);
		if (node) {
			spin_lock(&info->tree_lock);
			if (RB_EMPTY_NODE(&node->rb)) {
				node = NULL;
			} else if (node->obj->fwd_pid &&
				   node->obj->face_start != t->start_time) {
				rb_erase(&node->rb, &parent->obj->children);
				RB_CLEAR_NODE(&node->rb);
				node = NULL;
			}
			spin_unlock(&info->tree_lock);
		}
		if (!node)
			node = iso_node_attach(parent, dentry->d_name.name);
		if (!node) {
			put_task_struct(t);
			return ERR_PTR(-ENOMEM);
		}
		/* 标签面必须取真 procfs 的 SID（回归教训，勿删）：原 fwd_lookup
		 * 经 node_paint_attach 会从真 inode 取标签；若不涂，节点是
		 * unlabeled，zygote 的 selinux_android_setcontext 会被拒，
		 * app 直接 SIGABRT 起不来（实测）。故先绑 live 取标签，再涂身份。
		 *
		 * 取 live 的进程域标签（ksu / untrusted_app_30）是**正确**的，
		 * 与真机 ls -Z /proc 同貌。跨域 getattr 被 SELinux 拒（EACCES）
		 * 属真机一致形态：真机 readdir 过滤器只看 hidepid
		 * （base.c:3757 has_pid_permissions），SELinux 的 inode_getattr
		 * 拒绝不参与 readdir 取舍，故「列出但 stat=EACCES」真机亦然，
		 * 不是缺陷，不得为此削弱标签（勿改回 /proc 根标签）。 */
		if (!fwd_bind_live(node)) {
			struct inode *ri = node->obj->fwd.dentry->d_inode;

			if (ri) {
				node_paint_label_live(node, ri);
				spin_lock(&node->obj->bind_lock);
				node->obj->fwd_state = FWD_LIVE;
				spin_unlock(&node->obj->bind_lock);
			} else {
				fwd_unbind(node);
			}
		}
		/* 绑不到 live 时退回父（/proc 根）的标签，绝不留 unlabeled */
		if (!node->obj->label)
			iso_label_take(node,
				       kstrdup(parent->obj->label, GFP_KERNEL),
				       ISO_LABEL_LIVE);
		/* C9：身份面仍从 task 现算（覆盖 live 身份，保留 live 标签） */
		node_paint_from_task(node, t, tgid);
		spin_lock(&node->obj->bind_lock);
		node->obj->face_start = t->start_time;
		node->obj->fwd_pid = tgid;
		spin_unlock(&node->obj->bind_lock);
		put_task_struct(t);
		inode = isolview_iget(dentry->d_sb, node);
		if (IS_ERR(inode))
			return ERR_CAST(inode);
		d_add(dentry, inode);
		return NULL;
	}

	/*
	 * 身份面（I 行，serve_pass 盖章）：按 basename 拦截，**与 parent 的
	 * 委托态无关**——pid 目录（task 派生，非 FWD_LIVE）下的 /proc/self/mountinfo
	 * 同样必须伺服回放，不得随 D-9 委托漏出活体挂载面（fstype 自证为假）。
	 * 名字集来自 serve_list，零硬编码；G9：nid=0 但有基线原文亦伺服。
	 * S12 读者门控：宿主读者不拦截（见真值），视图读者取回放。
	 */
	if (info->n_faces && parent->obj->fwd_pid &&
	    !strcmp(iso_backend(parent)->scope, "/proc") &&
	    isolation_view_reader()) {
		int fi;

		for (fi = 0; fi < info->n_faces; fi++)
			if (!strcmp(dentry->d_name.name,
				    info->faces[fi].name)) {
				struct inode *fin;

				node = info->faces[fi].node;
				if (!node)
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
	/*
	 * 纯树查找（D-7 查询 0）：delta 状态已由变异点/挂载对账物化进
	 * node，不再逐名探测真目录。delta 新件由 create/对账挂节点。
	 */
	if (isolview_is_mali_kprcs(parent) &&
	    name_is_numeric(dentry->d_name.name)) {
		struct task_struct *kt = isolview_task_by_name(dentry->d_name.name);
		bool vis = kt && isolview_pid_visible(info, kt);

		if (kt)
			put_task_struct(kt);
		if (!vis)
			return ERR_PTR(-ENOENT);
	}
	if (parent->obj->pt_rule)
		return isolview_pt_lookup(dentry, parent);
	if (parent->obj->fwd_state == FWD_LIVE) {
		/* 全委托目录：delta 写入层优先，其余随真机（动态命名对齐） */
		node = iso_node_find(parent, dentry->d_name.name);
		if (node && node->obj->state == NODE_GONE)
			return ERR_PTR(-ENOENT);
		if (node && (delta_backed(node) || node->obj->baseline))
			goto hit;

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
				iso_node_attach(parent,
						dentry->d_name.name);

			if (n2) {
				iso_paint_from_canon(n2, canon);
				/* 尽力以 raw 名绑 live 供 permission 委托（delta 独有件无 live 则回落 generic） */
				fwd_bind_live(n2);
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
	if (iso_readonly(parent))
		return -EROFS;
	if (parent->obj->fwd_state == FWD_LIVE)
		return -EPERM;	/* procfs 语义：目录内禁 create */
	if (!iso_backend(parent)->delta_abs)
		return -ENODEV;	/* delta 层未配置，非权限问题 */
	node = iso_node_find(parent, dentry->d_name.name);
	if (!node || node->obj->state == NODE_GONE ||
	    node->obj->state == NODE_ABSENT) {
		if (iso_name_collides(info, parent, dentry->d_name.name))
			return -EEXIST;
	}
	if (!node) {
		node = iso_node_attach(parent, dentry->d_name.name);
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
	if (is_new) {
		spin_lock(&info->tree_lock);
		node->obj->private_leaf = !parent->obj->alias_exposed &&
					  parent->obj->inode_count == 1;
		spin_unlock(&info->tree_lock);
	}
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
	if (iso_readonly(parent))
		return -EROFS;
	if (parent->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (!iso_backend(parent)->delta_abs)
		return -ENODEV;	/* delta 层未配置，非权限问题 */
	node = iso_node_find(parent, dentry->d_name.name);
	if (!node || node->obj->state == NODE_GONE ||
	    node->obj->state == NODE_ABSENT) {
		if (iso_name_collides(info, parent, dentry->d_name.name))
			return -EEXIST;
	}
	if (!node) {
		node = iso_node_attach(parent, dentry->d_name.name);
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
	if (iso_readonly(parent))
		return -EROFS;
	if (parent->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (!iso_backend(parent)->delta_abs)
		return -ENODEV;	/* delta 层未配置，非权限问题 */
	node = iso_node_find(parent, dentry->d_name.name);
	if (!node)
		return -ENOENT;
	/* 两层门（#16/#21）：FWD 委托件不支持变异（EPERM，490 父门同向）；
	 * T0 名不可变 EROFS（全族归位·名面单点）；仅 delta 件可删 */
	if (node->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (iso_readonly(node) || t0_name_immutable(node))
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
	if (iso_readonly(parent))
		return -EROFS;
	if (parent->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (!iso_backend(parent)->delta_abs)
		return -ENODEV;	/* delta 层未配置，非权限问题 */
	node = iso_node_find(parent, dentry->d_name.name);
	if (!node)
		return -ENOENT;
	/* 两层门（#16/#21）：FWD→EPERM；T0 名不可变→EROFS（名面单点）；仅 delta 目录可删 */
	if (node->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (iso_readonly(node) || t0_name_immutable(node))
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
	if (iso_readonly(parent))
		return -EROFS;
	if (parent->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (!iso_backend(parent)->delta_abs)
		return -ENODEV;
	node = iso_node_attach(parent, ".tmpfile");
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
	if (!src)
		return -ENOENT;
	if (iso_backend(src) != iso_backend(parent))
		return -EXDEV;
	if (iso_readonly(parent) || iso_readonly(src))
		return -EROFS;
	if (parent->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (!iso_backend(parent)->delta_abs)
		return -ENODEV;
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
	if (iso_readonly(parent))
		return -EROFS;
	if (parent->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (!iso_backend(parent)->delta_abs)
		return -ENODEV;	/* delta 层未配置，非权限问题 */
	node = iso_node_find(parent, dentry->d_name.name);
	if (!node || node->obj->state == NODE_GONE ||
	    node->obj->state == NODE_ABSENT) {
		if (iso_name_collides(info, parent, dentry->d_name.name))
			return -EEXIST;
	}
	if (!node) {
		node = iso_node_attach(parent, dentry->d_name.name);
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
	if (iso_backend(op) != iso_backend(np))
		return -EXDEV;
	if (iso_readonly(op) || iso_readonly(np))
		return -EROFS;
	if (op->obj->fwd_state == FWD_LIVE || np->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (!iso_backend(op)->delta_abs)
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
	if (iso_backend(src) != iso_backend(op) ||
	    (dst && iso_backend(dst) != iso_backend(np)))
		return -EXDEV;
	if (iso_readonly(src) || (dst && iso_readonly(dst)))
		return -EROFS;
	if (dst == src)
		return 0;
	/* D10d/D10f：目标名按真机语义解析。真机实测 mv foo→ZWSP-foo
	 * = EINVAL（归一自改名，同 inode）；撞他节点 = f2fs_set_link
	 * 原地替换并保留目标原始名（实测 mv bar→Foo 后名仍 foo）；
	 * 死名（GONE/ABSENT）不参与碰撞，其槽位不挡路（真机无墓碑）。 */
	if (!dst || dst->obj->state == NODE_GONE ||
	    dst->obj->state == NODE_ABSENT) {
		struct iso_node *hit = iso_name_collides(info, np, new_name);

		if (hit && iso_readonly(hit))
			return -EROFS;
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
	old_rel = iso_node_rel_dup(src);
	if (!new_rel || !old_rel) {
		ret = -ENOMEM;
		goto out_rel;
	}

	/* F5 单 node 语义：delta 搬家先做（树不动，失败干净返回），
	 * 绑定回 src；名字由 rekey 承接——同 ino 延续，与 d_move 对齐 */
	ret = delta_rename(info, src, old_rel, np, new_rel, flags);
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
		if (src->parent != dst->parent) {
			src->obj->private_leaf = false;
			dst->obj->private_leaf = false;
		}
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
		if (delta_rename(info, src, new_rel, op, old_rel, 0))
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

/* P(V) 现算：视图内线程组组长，pid 升序写入 dirlist（真机 next_tgid 口径）。
 * ino=0：目录项 ino 由调用侧在命中时补真值（pid 段不落树、无自有 ino）。 */
static int build_list_pids(struct isolview_info *info,
			   struct isolview_dirlist *list)
{
	struct task_struct *p;
	pid_t *ids = NULL;
	int n = 0, cap = 0, i, j, ret = 0;

	rcu_read_lock();
	for_each_process(p) {
		pid_t *tmp;
		pid_t id;

		if (!isolview_pid_visible(info, p))
			continue;
		id = task_pid_nr(p);
		if (id <= 0)
			continue;
		if (n == cap) {
			int ncap = cap ? cap * 2 : 32;

			tmp = krealloc(ids, ncap * sizeof(*ids),
				       GFP_ATOMIC | __GFP_NOWARN);
			if (!tmp)
				break;
			ids = tmp;
			cap = ncap;
		}
		ids[n++] = id;
	}
	rcu_read_unlock();

	/* 插入排序升序（真机 next_tgid 按 pid 递增，pos 可断点续扫） */
	for (i = 1; i < n; i++) {
		pid_t v = ids[i];

		for (j = i - 1; j >= 0 && ids[j] > v; j--)
			ids[j + 1] = ids[j];
		ids[j + 1] = v;
	}

	for (i = 0; i < n; i++) {
		char num[12];
		snprintf(num, sizeof(num), "%u", ids[i]);
		/* ino 取 task 派生号 ISO_INO_PID(tgid)，与 node_paint_from_task
		 * 同源（C9）。真机 proc_fill_cache 的用意是「readdir 报的 ino 与
		 * stat 报的 ino 必须同源」（base.c:2123-2134）；此前在此直采 live
		 * 真值，但 live lookup 会被 hidepid/SELinux 拒 → ino 退化为 0，
		 * 又造出 readdir/stat 分裂。纯函数 of tgid 让两侧天然一致。 */
		ret = list_add_ent(list, num, ISO_INO_PID(ids[i]), DT_DIR);
		if (ret)
			break;
	}
	kfree(ids);
	return ret;
}

/* delta 优先，delta 件不回落 base */
static struct isolview_dirlist *build_list(struct iso_node *dirn)
{
	struct isolview_dirlist *list;
	struct isolview_info *info = iso_backend(dirn)->info;
	struct rb_node *n;
	int ret;
	bool proc_root, mali_kprcs;

	dirn = dirn->obj->home;
	proc_root = isolview_is_proc_root(dirn);
	mali_kprcs = isolview_is_mali_kprcs(dirn);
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
	spin_lock(&info->tree_lock);
	for (n = rb_first(&dirn->obj->children); n; n = rb_next(n)) {
		struct iso_node *s = rb_entry(n, struct iso_node, rb);

		if (!node_exists(s))
			continue;
		/* P(V)：/proc 根的数字名不落树，按视图内进程现算。树里可能
		 * 残留历史物化（fwd_lookup 曾 iso_node_attach），此处按同一
		 * 可见性判据过滤掉幽灵；真实 pid 改由 build_list_pids 统一出。 */
		if (proc_root && name_is_numeric(s->name))
			continue;
		/* The shared directory lock pins non-PID names while
		 * list_add_ent allocates memory. PID entries never reach here.
		 */
		spin_unlock(&info->tree_lock);
		if (mali_kprcs && name_is_numeric(s->name)) {
			struct task_struct *kt = isolview_task_by_name(s->name);
			bool vis = kt && isolview_pid_visible(info, kt);

			if (kt)
				put_task_struct(kt);
			if (!vis) {
				spin_lock(&info->tree_lock);
				continue;
			}
		}
		ret = list_add_ent(list, s->name, s->obj->ino,
				   fs_umode_to_dtype(s->obj->mode));
		if (ret) {
			list_free(list);
			return ERR_PTR(ret);
		}
		spin_lock(&info->tree_lock);
	}
	spin_unlock(&info->tree_lock);
	/* 动态 pid 段：真机「静态段 + pid 段」两段拼接（root.c:330-340）。
	 * 追加在静态条目之后，pid 升序（base.c:3696-3721 next_tgid 口径）。 */
	if (proc_root) {
		ret = build_list_pids(iso_backend(dirn)->info, list);
		if (ret) {
			list_free(list);
			return ERR_PTR(ret);
		}
	}
	return list;
}

/* A live directory can still own local overrides and Delta entries.
 * Reserve a prefix of the directory cookies for these names. Keep
 * forwarding the rest of the stream, skipping shadowed host names.
 */
struct iso_live_iter {
	struct dir_context ctx;
	struct dir_context *out;
	struct iso_node **local;
	unsigned int count;
	unsigned int prefix;
	int error;
};

static bool iso_emit_live(struct dir_context *ctx, const char *name, int len,
			  loff_t off, u64 ino, unsigned int type)
{
	struct iso_live_iter *it = container_of(ctx, struct iso_live_iter, ctx);
	unsigned int i;

	for (i = 0; i < it->count; i++) {
		const char *key = it->local[i]->name;

		if (strlen(key) == len && !memcmp(key, name, len))
			return true;
	}
	if (off > MAX_LFS_FILESIZE - it->prefix) {
		it->error = -EOVERFLOW;
		return false;
	}
	it->out->pos = off + it->prefix;
	return dir_emit(it->out, name, len, ino, type);
}

static bool iso_local_entry(struct iso_node *node)
{
	return node->obj->baseline || delta_backed(node) ||
	       node->obj->state == NODE_GONE;
}

int iso_iterate_live(struct iso_node *dir, struct file *real,
			    struct dir_context *ctx)
{
	struct iso_live_iter it = { .ctx.actor = iso_emit_live, .out = ctx };
	struct isolview_info *info = iso_backend(dir)->info;
	struct rb_node *rb;
	unsigned int count = 0, i;
	int ret = 0;

	/* The directory lock excludes mutations. Concurrent lookups may
	 * insert forwarded names, so protect rb traversal with tree_lock.
	 */
	spin_lock(&info->tree_lock);
	for (rb = rb_first(&dir->obj->children); rb; rb = rb_next(rb))
		if (iso_local_entry(rb_entry(rb, struct iso_node, rb)))
			count++;
	spin_unlock(&info->tree_lock);
	if (!count) {
		real->f_pos = ctx->pos;
		return iterate_dir(real, ctx);
	}

	it.local = kcalloc(count, sizeof(*it.local), GFP_KERNEL);
	if (!it.local)
		return -ENOMEM;
	spin_lock(&info->tree_lock);
	for (rb = rb_first(&dir->obj->children); rb; rb = rb_next(rb)) {
		struct iso_node *node = rb_entry(rb, struct iso_node, rb);

		if (iso_local_entry(node) && it.count < count)
			it.local[it.count++] = node;
	}
	spin_unlock(&info->tree_lock);
	for (i = 0; i < it.count; i++) {
		struct iso_node *node = it.local[i];

		if (node->obj->state == NODE_GONE)
			continue;
		if (ctx->pos == it.prefix) {
			if (!dir_emit(ctx, node->name, strlen(node->name), node->obj->ino,
				      fs_umode_to_dtype(node->obj->mode)))
				goto out;
			ctx->pos++;
		}
		it.prefix++;
	}

	real->f_pos = ctx->pos - it.prefix;
	ret = iterate_dir(real, &it.ctx);
	if (it.error || it.ctx.pos > MAX_LFS_FILESIZE - it.prefix)
		ret = -EOVERFLOW;
	else if (!ret)
		ctx->pos = it.ctx.pos + it.prefix;
out:
	kfree(it.local);
	return ret;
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
		if (dirn->obj->pt_rule)
			return isolview_pt_iterate(dirn, real, ctx);
		return iso_iterate_live(dirn, real, ctx);
	}
	if (!list) {
		struct iso_node *list_dir = dirn;

		/* FWD_ALIAS 目录枚举走视图树规范节点的 children（不透宿主 live 目录） */
		if (dirn->obj->fwd_state == FWD_ALIAS) {
			list_dir = iso_alias_canon(iso_backend(dirn)->info, dirn);
			if (!list_dir)
				return -ENOENT;
		}
		list = build_list(list_dir);
		if (IS_ERR(list))
			return PTR_ERR(list);
		file->private_data = list;
	}
	/* P(V) 每次现算（真机 proc_pid_readdir 无状态、按 pos 断点续扫）：
	 * /proc 根的 pid 集随进程生死变化，不得沿用 open 期缓存，
	 * 否则长时间持有的 DIR* 会看到过期 pid 集。
	 * static 段顺序确定（rb 序），故 ctx->pos 索引语义不变。 */
	if (list && isolview_is_proc_root(dirn)) {
		struct isolview_dirlist *fresh = build_list(dirn);

		if (IS_ERR(fresh))
			return PTR_ERR(fresh);
		list_free(list);
		list = fresh;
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
		fp.mnt = iso_backend(node)->delta_root.mnt;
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

	if (!real || iso_readonly(iso_inode_node(file_inode(vmf->vma->vm_file))))
		return VM_FAULT_SIGBUS;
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
int iso_mmap_delegated(struct file *file, struct vm_area_struct *vma,
		       struct address_space *mapping)
{
	struct inode *inode = file_inode(file);
	int ret;

	inode->i_mapping = mapping;
	file->f_mapping = mapping;
	ret = generic_file_mmap(file, vma);
	if (ret)
		return ret;
	/* 委托映射装专用 vm_ops：洞位 mkwrite 先落块。 */
	vma->vm_ops = &isolview_vm_ops;
	return 0;
}

int iso_mmap_generic(struct file *file, struct vm_area_struct *vma)
{
	struct iso_node *node = iso_inode_node(file_inode(file));

	if ((vma->vm_flags & VM_WRITE) && (vma->vm_flags & VM_SHARED) &&
	    !delta_backed(node) && node->obj->fwd_state != FWD_LIVE)
		return -EACCES;
	return generic_file_mmap(file, vma);
}

static int isolview_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct iso_node *node = iso_inode_node(file_inode(file));

	if ((vma->vm_flags & VM_SHARED) && iso_readonly(node)) {
		if (vma->vm_flags & VM_WRITE)
			return -EROFS;
		vm_flags_clear(vma, VM_MAYWRITE);
	}

	return iso_node_ops(node)->mmap(node, file, vma);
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
int fwd_bind_live(struct iso_node *node)
{
	struct path *root = &iso_backend(node)->live_root;
	struct path p;
	char *buf;
	int ret = 0;

	if (node->obj->fwd.dentry)
		return 0;
	/* Negative cache for stable paths only. */
	if (node->obj->fwd_state == FWD_DEAD)
		return -ENOENT;
	if (!root->dentry)
		return -ENOENT;
	buf = iso_node_rel_dup(node);
	if (!buf)
		return -ENOMEM;
	if (!buf[0]) {
		/* 视图根 = live_root 本身 */
		kfree(buf);
		p.mnt = root->mnt;
		p.dentry = root->dentry;
		mntget(p.mnt);
		dget(p.dentry);
		goto publish;
	}
	/* 不带 LOOKUP_DOWN：move 后视图挂在 live_root 根 dentry 之上，
	 * 起点下钻会走进视图自身（自绑→自委托→递归炸栈，实证 panic）。
	 * 目标是旧根自己的子树。 */
	ret = vfs_path_lookup(root->dentry, root->mnt,
			      buf, 0, &p);
	kfree(buf);
	if (ret) {
		/* 无真件 = 终态负缓存；瞬态错（ENOMEM/EACCES）保持可重试 */
		if (ret == -ENOENT && strcmp(iso_backend(node)->scope, "/proc") &&
		    strcmp(iso_backend(node)->scope, "/sys")) {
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
		if (!strcmp(iso_backend(node)->scope, "/proc") ||
		    !strcmp(iso_backend(node)->scope, "/sys"))
			return -ENOENT;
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
