// SPDX-License-Identifier: GPL-2.0
/*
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

/*
 * 活体字段随 delta 刷新（V2.3）；身份字段（ino/uid/gid/nlink/btime）出生即定：
 * base=采集行值（永不动），delta 新件=合成 ino + 创建属主（④' 字段级分层）。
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
		node->obj->uid = from_kuid(&init_user_ns, st->uid);
		node->obj->gid = from_kgid(&init_user_ns, st->gid);
		node->obj->nlink = st->nlink;
		node->obj->btime = st->btime;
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

void fwd_unbind(struct iso_node *node)
{
	struct iso_object *obj = node->obj;
	struct path old;
	bool put = false;

	/* 指针清零锁内、path_put 锁外（可睡）——A 换绑原子形 */
	spin_lock(&obj->bind_lock);
	if (obj->fwd_state == FWD_LIVE) {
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
	if (obj->fwd_state == FWD_LIVE && obj->fwd.dentry) {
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
	 * 属主取自 node，不取会退化成 0。内容/标签仍走委托，不缓存。 */
	node_paint_live(node, &st);
	/* 已绑不重绑（卫生账）：attach-dup 竞态守卫——锁内判定（A），
	 * 双线程同过 else 的 mntget 泄漏窗关闭。已绑时放掉本次查找
	 * 的引用，旧绑定保留；未绑才接（real 的 dget 引用转移 + mntget）。 */
	spin_lock(&node->obj->bind_lock);
	if (node->obj->fwd_state == FWD_LIVE) {
		spin_unlock(&node->obj->bind_lock);
		dput(real.dentry);
		mntput(real.mnt);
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
	/* 标签真源 = LSM 在核 SID（genfscon/xattr 通吃），落 node->obj->label */
	node_paint_label_live(node, real.dentry->d_inode);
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

struct dentry *isolview_lookup(struct inode *dir, struct dentry *dentry,
			       unsigned int flags)
{
	struct iso_node *parent = dir->i_private;
	struct isolview_info *info = dir->i_sb->s_fs_info;
	struct iso_node *node;
	struct inode *inode;

	parent = parent->obj->home;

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
	 * FWD_LIVE 活体件（L 根/pid/B''）必须豁免——它们无 delta 身份 */
	if (!node_exists(node))
		goto try_fwd;
hit:
	/*
	 * 链接口补全：活体实例上的表 symlink，真机对应件存在且同型 →
	 * 出生口绑定全委托（与 serve L 同三连：bind + paint + label +
	 * FWD_LIVE）。冻结 target 解析进 live 树会过期（NN 重分配族，
	 * /sys/class/regulator），readlink/get_link 必须同源现行值。
	 * proc 魔法链目标现算不绑；delta 件不绑（绑定面只收采集表件）。
	 */
	if (info->live_root.dentry && node->obj->fwd_state != FWD_LIVE &&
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
	d_add(dentry, inode);
	return NULL;
try_fwd:
	/* fwd 子树下任意名（proc pid 子树）继续委托 */
	if (parent->obj->fwd_state == FWD_LIVE)
		return fwd_lookup(dentry, &parent->obj->fwd, parent);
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
	struct iso_node *parent = dir->i_private;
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
	struct iso_node *parent = dir->i_private;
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
	if (!node) {
		node = iso_node_attach(info, parent, dentry->d_name.name);
		if (!node)
			return -ENOMEM;
		is_new = true;
	}
	ret = delta_mkdir_p(info, node, true);
	if (ret)
		goto out_drop;
	delta_refresh(info, node);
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
	struct iso_node *parent = dir->i_private;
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
	 * base 面冻结 EROFS；仅 delta 件可删 */
	if (node->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	switch (node->obj->state) {
	case NODE_DELTA:
		return delta_unlink(info, node);
	case NODE_BASE:
	case NODE_BASE_DELTA:
		return -EROFS;	/* base 件在只读快照，权限归 LSM 管 */
	case NODE_ABSENT:
	case NODE_GONE:
	default:
		return -ENOENT;
	}
}

/* rmdir：unlink 的目录版。非空 ENOTEMPTY（树活项先查，delta 层
 * vfs_rmdir 兜底）；base 目录返 EROFS。 */
int isolview_rmdir(struct inode *dir, struct dentry *dentry)
{
	struct iso_node *parent = dir->i_private;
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
	/* 两层门（#16/#21）：FWD→EPERM；base 面→EROFS；仅 delta 目录可删 */
	if (node->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	switch (node->obj->state) {
	case NODE_DELTA:
		break;
	case NODE_BASE:
	case NODE_BASE_DELTA:
		return -EROFS;	/* base 目录在只读快照，权限归 LSM 管 */
	case NODE_ABSENT:
	case NODE_GONE:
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

/* symlink 变异点：delta 层落链 + target 落 node（创建侧闭合旧债#3） */
int isolview_symlink(struct user_namespace *mnt_userns, struct inode *dir,
		     struct dentry *dentry, const char *symname)
{
	struct iso_node *parent = dir->i_private;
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
	struct iso_node *op = old_dir->i_private;
	struct iso_node *np = new_dir->i_private;
	struct isolview_info *info = old_dir->i_sb->s_fs_info;
	struct iso_node *src, *dst;
	const char *old_name = old_dentry->d_name.name;
	const char *new_name = new_dentry->d_name.name;
	char *new_rel, *old_rel;
	int ret;

	op = op->obj->home;
	np = np->obj->home;
	if (op->obj->fwd_state == FWD_LIVE || np->obj->fwd_state == FWD_LIVE)
		return -EPERM;
	if (!info->delta_abs)
		return -ENODEV;	/* delta 层未配置，非权限问题 */
	if (flags)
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

	new_rel = iso_rel_join(np, new_name);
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
	ret = delta_rename(info, src, old_rel, np, new_name);
	if (ret)
		goto out_rel;

	/* 覆盖目标让位 → node 树搬家。
	 * base 源与 delta 源同路径，单挂载 mv 语义正确；
	 * 债 #16 收窄为跨挂载残留（remount 时 T0 base 旧名复活）。 */
	if (dst)
		iso_node_drop(dst);
	ret = iso_node_rekey(src, np, new_name);
	if (ret) {
		/* rekey 失败（ENOMEM）：delta 已搬，补偿搬回旧名 */
		if (delta_rename(info, src, new_rel, op, old_name))
			pr_warn("isolview: rekey failed: %d, delta moved\n",
				ret);
		goto out_rel;
	}
	ret = 0;
out_rel:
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
	struct iso_node *dirn = file_inode(file)->i_private;
	struct isolview_dirlist *list = file->private_data;
	loff_t i;

	if (dirn->obj->fwd_state == FWD_LIVE) {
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
		list = build_list(dirn);
		if (IS_ERR(list))
			return PTR_ERR(list);
		file->private_data = list;
	}

	if (ctx->pos == 0) {
		if (!dir_emit(ctx, ".", 1, dirn->obj->ino, DT_DIR))
			return 0;
		ctx->pos = 1;
	}
	if (ctx->pos == 1) {
		if (!dir_emit(ctx, "..", 2,
			      dirn->parent ? dirn->parent->obj->ino : dirn->obj->ino,
			      DT_DIR))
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
	struct iso_node *dirn = inode->i_private;

	if (dirn && dirn->obj->fwd_state == FWD_LIVE) {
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

const struct file_operations isolview_dir_ops = {
	.iterate_shared	= isolview_iterate,
	.release	= isolview_dir_release,
	.llseek		= generic_file_llseek,
	.read		= generic_read_dir,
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
	struct iso_node *node = inode->i_private;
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
	.fallocate	= isolview_fallocate,
	.llseek		= generic_file_llseek,
};
/* serve_live 懒绑定：live_root⊕rel 逐段走真 fs，持 node->obj->fwd（同 FWD_LIVE 引用形
 * 态）。只绑内容源——getattr/xattr 仍走采集值（冻结管身份、转发管状态）。 */
int fwd_bind_live(struct isolview_info *info, struct iso_node *node)
{
	struct path p;
	struct dentry *d;
	char *buf, *seg, *next;
	int ret = 0;

	if (node->obj->fwd.dentry)
		return 0;
	if (!info->live_root.dentry)
		return -ENOENT;
	buf = iso_node_rel_dup(node);
	if (!buf)
		return -ENOMEM;
	p.mnt = info->live_root.mnt;
	p.dentry = info->live_root.dentry;
	mntget(p.mnt);
	dget(p.dentry);
	seg = buf;
	while (seg && *seg) {
		next = strchr(seg, '/');
		if (next)
			*next++ = '\0';
		inode_lock(p.dentry->d_inode);
		d = lookup_one_len(seg, p.dentry, strlen(seg));
		inode_unlock(p.dentry->d_inode);
		if (IS_ERR(d)) {
			ret = PTR_ERR(d);
			goto fail;
		}
		if (d_is_negative(d)) {
			/* 真机名已消失（动态命名漂移）：不得入链，负 dentry 无 inode */
			dput(d);
			ret = -ENOENT;
			goto fail;
		}
		dput(p.dentry);
		p.dentry = d;
		seg = next;
	}
	kfree(buf);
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
fail:
	path_put(&p);
	kfree(buf);
	return ret;
}
