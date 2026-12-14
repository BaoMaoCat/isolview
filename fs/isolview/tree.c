// SPDX-License-Identifier: GPL-2.0
/*
 * IsolView: Android kernel-level filesystem view isolation
 * Copyright (C) 2026 BaoMaoCat
 *
 * isolview node tree: parse the captured node table (#ISOL_ENTRIES v2,
 * include/linux/isolation_table.h) and materialise the whitelist as an
 * in-memory rb-tree.  tree == whitelist (D-7): a path not in the tree
 * does not exist.  The parser never invents, filters or derives a row
 * (D-3): a row with a missing parent is -EINVAL.
 *
 * Node shape follows kernfs_node (parent + name + rb, no ns/hash).
 */
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/magic.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/string.h>
#include <linux/kstrtox.h>
#include <linux/stat.h>
#include <linux/sched/task.h>
#include <linux/isolation_table.h>
#include <linux/isolation.h>
#ifdef CONFIG_UNICODE
#include <linux/unicode.h>
#endif

#include "isolview.h"

/* ---------- escaping (seq_escape convention, see isolation_table.h) ---------- */

static char *iso_unescape(const char *in, size_t len)
{
	char *out = kmalloc(len + 1, GFP_KERNEL);
	size_t i = 0, o = 0;

	if (!out)
		return NULL;
	while (i < len && o < len) {
		if (in[i] == '\\' && i + 1 < len) {
			i++;
			if (in[i] == '\\') {
				out[o++] = '\\';
				i++;
			} else if (i + 2 < len && in[i] == '0' &&
				   in[i + 1] == '4' && in[i + 2] == '0') {
				out[o++] = ' ';
				i += 3;
			} else if (i + 2 < len && in[i] == '0' &&
				   in[i + 1] == '1' && in[i + 2] == '1') {
				out[o++] = '\t';
				i += 3;
			} else if (i + 2 < len && in[i] == '0' &&
				   in[i + 1] == '1' && in[i + 2] == '2') {
				out[o++] = '\n';
				i += 3;
			} else {
				out[o++] = in[i++];
			}
		} else {
			out[o++] = in[i++];
		}
	}
	out[o] = '\0';
	return out;
}

/* ---------- tree ---------- */

/* 锁内 rb 遍历（M5fix-1）：调用方持 tree_lock，或装载/teardown 单线程期。 */
/* ---------- D8-B: casefold 门控归一 ----------
 * 宿主 f2fs encoding=UTF-8 只在 casefold 目录归一（Default_Ignorable
 * 剥除，U+200B 等）。视图对齐：casefold 目录用 utf8_strncasecmp，否则 strcmp。
 * casefold 态懒探测（live inode IS_CASEFOLDED），可睡眠——锁外调用。 */
static void iso_dir_probe_casefold(struct isolview_info *info,
				   struct iso_node *dir)
{
	struct path lp;
	char *prel;

	if (dir->obj->casefold)
		return;
	/* 实例面恒归一（FUSE 手动标记，D8-B） */
	if (info->casefold_default) {
		dir->obj->casefold = 2;
		return;
	}
	if (!info->live_root.dentry) {
			if (dir->parent) {
				iso_dir_probe_casefold(info, dir->parent);
				dir->obj->casefold = dir->parent->obj->casefold == 2 ? 2 : 1;
			} else {
				dir->obj->casefold = 1;
			}
		return;
	}
	prel = iso_node_rel_dup(dir);
	if (!prel)
		return;
	if (prel[0]) {
		if (vfs_path_lookup(info->live_root.dentry, info->live_root.mnt,
				    prel, 0, &lp)) {
			kfree(prel);
			/* D10b：live 缺名 = delta 出生目录——继承父目录
			 * casefold（真机 f2fs 子目录继承 encoding），否则
			 * 归一碰撞判定在新生子树里整片失明。 */
			if (dir->parent) {
				iso_dir_probe_casefold(info, dir->parent);
				dir->obj->casefold = dir->parent->obj->casefold == 2 ? 2 : 1;
			} else {
				dir->obj->casefold = 1;
			}
			return;
		}
	} else {
		lp.mnt = info->live_root.mnt;
		lp.dentry = info->live_root.dentry;
		mntget(lp.mnt);
		dget(lp.dentry);
	}
	kfree(prel);

	/* FUSE 面全量 casefold（实测：daemon/FUSE 归一），自动标记 */
	if (lp.mnt->mnt_sb->s_magic == FUSE_SUPER_MAGIC) {
		dir->obj->casefold = 2;
		path_put(&lp);
		return;
	}
	if (lp.dentry->d_inode && IS_CASEFOLDED(lp.dentry->d_inode))
		dir->obj->casefold = 2;
	else
		dir->obj->casefold = 1;
	path_put(&lp);
}

#ifdef CONFIG_UNICODE
static struct unicode_map *isolview_utf8;
static DEFINE_MUTEX(isolview_utf8_lock);

static struct unicode_map *isolview_get_utf8(void)
{
	mutex_lock(&isolview_utf8_lock);
	if (!isolview_utf8)
		isolview_utf8 = utf8_load(0x000C0100);	/* Unicode 12.1.0 */
	mutex_unlock(&isolview_utf8_lock);
	return isolview_utf8;
}

static int iso_name_cmp_map(struct unicode_map *um, const char *n1,
			    const char *n2)
{
	struct qstr q1 = QSTR_INIT(n1, strlen(n1));
	struct qstr q2 = QSTR_INIT(n2, strlen(n2));

	return utf8_strncasecmp(um, &q1, &q2);
}

/* D10-fix：归一碰撞判定（真机 f2fs 同名语义）。casefold 目录下，与存活
 * 子名「归一等价」（大小写 + Default_Ignorable 折叠）即同名——建名族
 * 必须 -EEXIST，否则视图会造出真机不存在的第二节点（foo/Foo、
 * foo/ZWSP-foo 实测分歧）。字节等价由 iso_node_find_raw 判（byte
 * miss 后才进这里）；GONE/ABSENT 名死可复用，不参与碰撞（000A
 * revive 复建不受影响）。unicode map 预载在锁外（utf8_load 可睡眠），
 * 锁内仅 utf8_strncasecmp（不睡）；rb 遍历与变异同锁（M5fix-1）。 */
struct iso_node *iso_name_collides(struct isolview_info *info,
			      struct iso_node *dir, const char *name)
{
	struct unicode_map *um;
	struct rb_node *n;

	if (dir->obj->casefold != 2)
		return NULL;
	um = info->live_root.mnt ? info->live_root.mnt->mnt_sb->s_encoding :
				  NULL;
	if (!um)
		um = isolview_get_utf8();
	if (!um)
		return NULL;
	spin_lock(&info->tree_lock);
	for (n = rb_first(&dir->obj->children); n; n = rb_next(n)) {
		struct iso_node *s = rb_entry(n, struct iso_node, rb);

		if (s->obj->state == NODE_GONE || s->obj->state == NODE_ABSENT)
			continue;
		if (strcmp(name, s->name) != 0 &&
		    iso_name_cmp_map(um, name, s->name) == 0) {
			spin_unlock(&info->tree_lock);
			return s;
		}
	}
	spin_unlock(&info->tree_lock);
	return NULL;
}
#else
struct iso_node *iso_name_collides(struct isolview_info *info,
			      struct iso_node *dir, const char *name)
{
	return NULL;
}
#endif

static struct iso_node *iso_node_find_raw(struct iso_node *dir,
					  const char *name)
{
	struct rb_node *n;

	/* D8-fix: byte-exact 查找, raw_name 独立追踪（ZWSP 变体不并入）。
	 * 归一由 live fs (f2fs casefold) 做, 节点各持原名供权限判定。 */
	n = dir->obj->children.rb_node;
	while (n) {
		struct iso_node *s = rb_entry(n, struct iso_node, rb);
		int c = strcmp(name, s->name);

		if (c < 0)
			n = n->rb_left;
		else if (c > 0)
			n = n->rb_right;
		else
			return s;
	}
	return NULL;
}

struct iso_node *iso_node_find(struct iso_node *dir, const char *name)
{
	struct isolview_info *info = dir->obj->info;
	struct iso_node *node;

	/* 懒探测 casefold（可睡眠，锁外） */
	iso_dir_probe_casefold(info, dir);
	/* M2：children 随身份体共享，别名目录直查即中，委托消亡。
	 * M5fix-1：rb 遍历与 insert/drop 的 rb 变异同锁（共享 dir 锁下
	 * 并发 lookup 可同树读写，dir 锁消不掉）。 */
	spin_lock(&info->tree_lock);
	node = iso_node_find_raw(dir, name);
	spin_unlock(&info->tree_lock);
	return node;
}

/*
 * Snapshot a relative path under tree_lock so rekey cannot change a
 * component while it is copied. Build backwards, allocating outside the
 * lock once for common paths. A supplied leaf is relative to node.
 */
static char *iso_rel_snapshot(struct iso_node *node, const char *leaf)
{
	struct isolview_info *info = node->obj->info;
	size_t capacity = 128;

	for (;;) {
		struct iso_node *it = node;
		const char *part = leaf;
		char *buf, *p;

		buf = kmalloc(capacity, GFP_KERNEL);
		if (!buf)
			return NULL;
		p = buf + capacity - 1;
		*p = '\0';
		spin_lock(&info->tree_lock);
		while (part || it->parent) {
			size_t len;

			if (!part) {
				part = it->name;
				it = it->parent;
			}
			len = strlen(part);
			if (len + !!it->parent > p - buf)
				break;
			p -= len;
			memcpy(p, part, len);
			if (it->parent)
				*--p = '/';
			part = NULL;
		}
		spin_unlock(&info->tree_lock);
		if (!part) {
			memmove(buf, p, buf + capacity - p);
			return buf;
		}
		kfree(buf);
		if (capacity > KMALLOC_MAX_SIZE / 2)
			return NULL;
		capacity *= 2;
	}
}

char *iso_rel_join(struct iso_node *parent, const char *name)
{
	return iso_rel_snapshot(parent, name);
}

char *iso_node_rel_dup(struct iso_node *node)
{
	return iso_rel_snapshot(node, NULL);
}

/* 身份体摘链：持 tree_lock（链变异锁内，M5fix-1）。 */
static void iso_obj_unchain(struct iso_object *obj)
{
	list_del(&obj->link);
}

/* 身份体释放（含睡眠型解绑）：锁外调用——path_put/dput 可睡眠。
 * 别名持共享体时不经此路（home 不早释，drop 只在 nlinks==1 收）。 */
static void iso_obj_free(struct iso_object *obj)
{
	/* 守恒式：fwd.dentry 非空 ⟺ 持有引用要放 */
	if (obj->fwd.dentry)
		path_put(&obj->fwd);
	kfree(obj->target);
	kfree(obj->label);
	if (obj->delta_d)
		dput(obj->delta_d);
	kfree(obj);
}

/* 路径边单收（link/name/node）：持 tree_lock——摘链锁内，kfree 自旋安全。
 * 身份体不经此路——drop 早释锁内摘链、锁外 iso_obj_free；umount 由
 * obj 平铺链收（两平铺收）。 */
static void iso_node_free(struct iso_node *node)
{
	list_del(&node->link);
	kfree(node->name);
	kfree(node);
}

static struct iso_node *iso_node_insert(struct isolview_info *info,
					struct iso_node *parent, const char *name)
{
	struct rb_node **p, *q = NULL;
	struct iso_node *s, *node;

	/* 先分配后入链（M5fix-1）：锁内禁睡眠，alloc 恒在锁外 */
	node = kzalloc(sizeof(*node), GFP_KERNEL);
	if (!node)
		return NULL;
	node->obj = kzalloc(sizeof(*node->obj), GFP_KERNEL);
	if (!node->obj) {
		kfree(node);
		return NULL;
	}
	node->name = kstrdup(name, GFP_KERNEL);
	if (!node->name) {
		kfree(node->obj);
		kfree(node);
		return NULL;
	}
	node->parent = parent;
	node->obj->dev = parent ? parent->obj->dev : 0;	/* delta 新件随父归属 */
	/* D10c：casefold 出生即随父（f2fs 子目录继承 encoding 语义）。
	 * 懒探测的坏首访会被永久缓存（casefold 一锤定音），新生子树的
	 * 归一碰撞判定随之失明——出生涂装从根上绕开探测缓存。 */
	node->obj->casefold = parent ? parent->obj->casefold : 0;
	node->obj->children = RB_ROOT;
	node->obj->home = node;
	node->obj->nlinks = 1;
	node->obj->info = info;
	spin_lock_init(&node->obj->bind_lock);

	spin_lock(&info->tree_lock);
	if (parent) {
		p = &parent->obj->children.rb_node;
		while (*p) {
			q = *p;
			s = rb_entry(q, struct iso_node, rb);
			if (strcmp(name, s->name) < 0)
				p = &q->rb_left;
			else if (strcmp(name, s->name) > 0)
				p = &q->rb_right;
			else {
				spin_unlock(&info->tree_lock);
				/* dup：shell 未入链，原样释放 */
				kfree(node->name);
				kfree(node->obj);
				kfree(node);
				return s;	/* already present */
			}
		}
	}
	list_add_tail(&node->link, &info->nodes);
	list_add_tail(&node->obj->link, &info->objects);
	if (parent) {
		rb_link_node(&node->rb, q, p);
		rb_insert_color(&node->rb, &parent->obj->children);
	}
	spin_unlock(&info->tree_lock);
	return node;
}

struct iso_node *iso_node_attach(struct isolview_info *info,
				 struct iso_node *parent, const char *name)
{
	parent = parent->obj->home;
	return iso_node_insert(info, parent, name);
}

/* F5 rename：node 从 (old parent, old name) 挂到 (np, new_name)——
 * 单 node 语义（同 ino 延续，与真机 d_move 对齐）。目标位必须空
 * （覆盖目标由调用方先摘）。alloc 先行：失败树不动。rel 惰性：
 * 只动 parent/name 两字段，子树零重算（F5 级联债消亡）。 */
int iso_node_rekey(struct iso_node *node, struct iso_node *np,
		   const char *new_name)
{
	struct rb_node **p, *q = NULL;
	struct iso_node *s;
	struct isolview_info *info = node->obj->info;
	char *nname;

	np = np->obj->home;
	nname = kstrdup(new_name, GFP_KERNEL);	/* alloc 锁外（M5fix-1） */
	if (!nname)
		return -ENOMEM;
	spin_lock(&info->tree_lock);
	if (iso_node_find_raw(np, new_name)) {
		spin_unlock(&info->tree_lock);
		kfree(nname);
		return -EEXIST;
	}
	rb_erase(&node->rb, &node->parent->obj->children);
	kfree(node->name);
	node->name = nname;
	node->parent = np;

	p = &np->obj->children.rb_node;
	while (*p) {
		q = *p;
		s = rb_entry(q, struct iso_node, rb);
		if (strcmp(node->name, s->name) < 0)
			p = &q->rb_left;
		else
			p = &q->rb_right;
	}
	rb_link_node(&node->rb, q, p);
	rb_insert_color(&node->rb, &np->obj->children);
	spin_unlock(&info->tree_lock);
	return 0;
}

/* F5 rename 覆盖目标 / 半成品回滚：摘树让位。早释条件 = nlinks==1（无别名）
 * 且所有代际 inode 均已回收且无子树；否则标死留活（unlinked-but-open / 非空防御 /
 * 别名存活——home 不早释，A2 共享体搁浅 UAF 候选关闭）。标死件挂 node
 * 平铺链，umount 平铺收必达（旧树遍历收不到 rb_erase 后的僵尸边，
 * 「umount 收尸」自此与实现相符）。 */
/* 名亡唯一口（D1 口径：名边归名、体归体、home=拥有者标签）。
 *   别名/硬链接余名 → 消本名边，obj 不动（home 仅移交）
 *   末名+inode      → 僵尸 GONE（keep_in_tree 伺服 revive/僵尸 fd）
 *   末名+无引用      → 释放 obj
 * keep_in_tree：unlink 末名留树伺服 000A revive；drop（rename 覆盖/
 * 回滚）彻底消名。判断只在此一处，调用方不重复。 */
void iso_name_dead(struct iso_node *node, bool keep_in_tree)
{
	struct iso_object *obj = node->obj;
	struct isolview_info *info = obj->info;
	bool free_obj = false;

	spin_lock(&info->tree_lock);
	if (node != obj->home || obj->nlinks > 1) {
		/* 别名 或 硬链接余名仍在：只消本名边，共享体不动 */
		if (node == obj->home) {
			struct iso_node *it, *other = NULL;

			list_for_each_entry(it, &info->nodes, link) {
				if (it != node && it->obj == obj) {
					other = it;
					break;
				}
			}
			if (other)
				obj->home = other;
		}
		obj->nlinks--;
		rb_erase(&node->rb, &node->parent->obj->children);
		iso_node_free(node);
		spin_unlock(&info->tree_lock);
		return;
	}
	/* 末名 */
	if (!obj->inode_count && RB_EMPTY_ROOT(&obj->children)) {
		rb_erase(&node->rb, &node->parent->obj->children);
		iso_node_free(node);
		iso_obj_unchain(obj);
		free_obj = true;
	} else if (READ_ONCE(obj->delta_d) || READ_ONCE(obj->state) == NODE_GONE) {
		/* 僵尸（#20）：名死绑定活，delta_d 留给 fd 伺服。
		 * GONE 写走 node_kill（bind_lock 口径），不在此裸写 state。 */
		if (!keep_in_tree) {
			rb_erase(&node->rb, &node->parent->obj->children);
			/* node 留 info->nodes 平铺链，umount 收 */
		}
		spin_unlock(&info->tree_lock);
		node_kill(node);
		return;
	}
	spin_unlock(&info->tree_lock);
	if (free_obj)
		iso_obj_free(obj);	/* 睡眠型解绑，锁外（M5fix-1） */
}

void iso_node_drop(struct iso_node *node)
{
	/* rename 覆盖/半成品回滚：彻底消名（不留 revive 口） */
	iso_name_dead(node, false);
}

/* 运行期别名（硬链接同构）：D1 口径——node 持路径边、obj 归 home、
 * nlinks 计名。插入新名→弃空壳 obj→挂共享体→nlinks++。
 * 仅对新名调用（VFS ->link 保证负 dentry）；装载期走 iso_make_alias。 */
struct iso_node *iso_node_alias(struct isolview_info *info,
				struct iso_node *parent, const char *name,
				struct iso_node *target)
{
	struct iso_node *node;
	struct iso_object *fresh;

	parent = parent->obj->home;
	target = target->obj->home;
	node = iso_node_insert(info, parent, name);
	if (!node)
		return NULL;
	if (node->obj == target->obj)
		return node;
	fresh = node->obj;
	spin_lock(&info->tree_lock);
	iso_obj_unchain(fresh);
	node->obj = target->obj;
	node->obj->nlinks++;
	spin_unlock(&info->tree_lock);
	iso_obj_free(fresh);
	return node;
}

/* D1 双别名：把 (parent, name) 挂成 target 的第二条路径（别名链接）。
 * M2：别名与规范节点共享同一身份体（21 项快照消亡）——children/inode/
 * delta_d/label/fwd 天然同体。身份体归规范节点收（node == obj->home），
 * 别名链接只持路径边（node != obj->home）；drop 别名只消名不伤身份。
 * 双名经共享生命周期态同死（角例，真机挂载点 rmdir=EBUSY
 * 不可观测，保留）。假设：make_alias 只对新名字调用（install_data_aliases
 * 对既有行早退），接管既有节点的 obj 置换不可达。 */
static struct iso_node *iso_make_alias(struct isolview_info *info,
				       struct iso_node *parent, const char *name,
				       struct iso_node *target)
{
	struct iso_node *node = iso_node_find_raw(parent, name);

	if (!node) {
		node = iso_node_insert(info, parent, name);
		if (!node)
			return NULL;
	}
	target = target->obj->home;
	if (node->obj != target->obj) {
		/* insert 出生的空壳弃掉，改持共享体（快照语义消亡）。
		 * 装载期单线程豁免持锁（不变式），unchain 仍照做。 */
		iso_obj_unchain(node->obj);
		iso_obj_free(node->obj);
		node->obj = target->obj;
		node->obj->nlinks++;
	}
	return node;
}

/* 绝对路径定位：仅查不建（D-3 缺段即 NULL，不发明中间节点）。
 * scope 前缀剥离后逐段 find_raw。 */
static struct iso_node *iso_find_abs(struct iso_node *root, const char *scope,
				     const char *abspath)
{
	struct iso_node *cur = root;
	const char *rel;
	char *copy, *p, *next;

	if (!strcmp(scope, "/"))
		rel = abspath + 1;
	else if (!strncmp(abspath, scope, strlen(scope)) &&
		 abspath[strlen(scope)] == '/')
		rel = abspath + strlen(scope) + 1;
	else
		return NULL;

	copy = kstrdup(rel, GFP_KERNEL);
	if (!copy)
		return NULL;
	p = copy;
	while (p && *p) {
		next = strchr(p, '/');
		if (next)
			*next++ = '\0';
		cur = iso_node_find_raw(cur, p);
		if (!cur)
			break;
		p = next;
	}
	kfree(copy);
	return cur;
}

/* D1：/data/user/0 与 /data/data 是同一 inode 的 bind 双名。
 * 采集行已在 iso_parse_e 折叠成单树；此处补挂第二条路径链接。
 * F1 别名目标=/data/data 节点；F2 /data/user 只查不涂（真节点身份不动）；
 * F3 两路径组件必须真实存在，缺任一静默不装（绝不发明 /user）。 */
static int iso_install_data_aliases(struct isolview_info *info)
{
	struct iso_node *root = info->root;
	struct iso_node *data, *user, *zero;

	data = iso_find_abs(root, info->scope, "/data/data");
	user = iso_find_abs(root, info->scope, "/data/user");
	if (!data || !user)
		return 0;

	zero = iso_node_find_raw(user, "0");
	if (zero)
		return 0;	/* captured row wins; never repaint it */
	zero = iso_make_alias(info, user, "0", data);
	if (!zero)
		return -ENOMEM;
	return 0;
}

void isolview_tree_free(struct isolview_info *info)
{
	struct iso_node *node, *nnode;
	struct iso_object *obj, *nobj;

	/* 两平铺收：路径层（info->nodes）与身份层（info->objects）各走平铺链。
	 * 递归 free_all 与别名守卫（children 共享双走 = UAF/双放）一并退役；
	 * drop 标死的僵尸边挂 node 链，umount 必达。teardown 单线程豁免
	 * 持锁（put_super 不变式），摘链仍照做（防二次 tree_free 走悬挂头）。 */
	list_for_each_entry_safe(node, nnode, &info->nodes, link)
		iso_node_free(node);
	list_for_each_entry_safe(obj, nobj, &info->objects, link) {
		iso_obj_unchain(obj);
		iso_obj_free(obj);
	}
	info->root = NULL;
}

/* ---------- rows ---------- */

struct iso_row {
	u64 ino, size, blocks, attr, amask, rdev, nid;
	u32 mode, uid, gid, nlink, mask;
	u32 atn, mtn, ctn, btn;
	long long ats, mts, cts, bts;
	char t;
	char *path;	/* unescaped */
	char *target;	/* unescaped or NULL */
	char *label;	/* u:object_r:...:s0（§1.6 R2）或 NULL */
};

static void iso_row_release(struct iso_row *r)
{
	kfree(r->path);
	kfree(r->target);
	kfree(r->label);
	r->path = r->target = r->label = NULL;
}

/* ---------- tokenising ----------
 *
 * vsscanf's %s stops at isspace(), and lib/ctype.c marks 0xA0 as
 * _S|_SP (Latin-1 NBSP habit).  Any UTF-8 name carrying 0xA0 (e.g.
 * U+26A0 -> E2 9A A0, many CJK/emoji continuation bytes) therefore
 * truncates the path field and silently shifts every later column:
 * sscanf returns n < expected and iso_parse_e fails -EINVAL with no
 * log.  isolation_table.h guarantees escaped fields contain no raw
 * whitespace, so splitting on literal space/tab is exact.  Numeric
 * fields go through kstrto* (no isspace() involved).
 */
static char *iso_tok(char **pp)
{
	char *s = *pp, *e;

	while (*s == ' ' || *s == '\t')
		s++;
	if (!*s) {
		*pp = s;
		return NULL;
	}
	e = s;
	while (*e && *e != ' ' && *e != '\t')
		e++;
	if (*e)
		*e++ = '\0';
	*pp = e;
	return s;
}

static int iso_tok_u32(char **cur, u32 *dst)
{
	char *t = iso_tok(cur);
	unsigned int v;

	if (!t)
		return -EINVAL;
	if (kstrtouint(t, 10, &v))
		return -EINVAL;
	*dst = v;
	return 0;
}

static int iso_tok_u64(char **cur, u64 *dst)
{
	char *t = iso_tok(cur);
	unsigned long long v;

	if (!t)
		return -EINVAL;
	if (kstrtoull(t, 10, &v))
		return -EINVAL;
	*dst = v;
	return 0;
}

/* M row f_type is %llx (isolation_table.h): bare hex or 0x-prefixed. */
static int iso_tok_u64hex(char **cur, u64 *dst)
{
	char *t = iso_tok(cur);
	unsigned long long v;

	if (!t)
		return -EINVAL;
	if (kstrtoull(t, 16, &v))
		return -EINVAL;
	*dst = v;
	return 0;
}

static int iso_tok_ll(char **cur, long long *dst)
{
	char *t = iso_tok(cur);
	long long v;

	if (!t)
		return -EINVAL;
	if (kstrtoll(t, 10, &v))
		return -EINVAL;
	*dst = v;
	return 0;
}

static int iso_tok_int(char **cur, int *dst)
{
	char *t = iso_tok(cur);
	int v;

	if (!t)
		return -EINVAL;
	if (kstrtoint(t, 10, &v))
		return -EINVAL;
	*dst = v;
	return 0;
}

/* ---------- dev map (D-12 per-mount 归属) ----------
 *
 * The view flattens many real filesystems into one superblock, so
 * i_sb->s_dev is the instance's M-row dev and is wrong for nodes that
 * belong to another real mount (/proc /sys /dev /apex /data_mirror ...
 * each carry their own dev on the real machine).  The capture already
 * records the mount table in proc/self/mountinfo: field 3 is
 * "major:minor", field 5 is the seq_escape'd mount point.  Build a
 * longest-prefix map so every node reports its owning mount's captured
 * dev -- the same number the replayed mountinfo shows, so the two never
 * contradict each other.
 */
static int devmap_add(struct isolview_info *info, dev_t dev, const char *esc,
		      int mnt_id)
{
	struct isolview_devent *e;
	char *path;
	int i;

	path = iso_unescape(esc, strlen(esc));
	if (!path)
		return -ENOMEM;

	/* mount stacking: a later entry for the same mount point wins */
	for (i = 0; i < info->ndevmap; i++) {
		if (!strcmp(info->devmap[i].path, path)) {
			info->devmap[i].dev = dev;
			info->devmap[i].mnt_id = mnt_id;
			kfree(path);
			return 0;
		}
	}

	e = krealloc_array(info->devmap, info->ndevmap + 1, sizeof(*e),
			   GFP_KERNEL);
	if (!e) {
		kfree(path);
		return -ENOMEM;
	}
	info->devmap = e;
	info->devmap[info->ndevmap].dev = dev;
	info->devmap[info->ndevmap].path = path;
	info->devmap[info->ndevmap].mnt_id = mnt_id;
	info->ndevmap++;
	return 0;
}

int isolview_devmap_load(struct isolview_info *info, const char *path)
{
	struct file *f;
	loff_t size, ppos = 0;
	char *buf, *p, *nl;
	int i, ret = 0;

	f = filp_open(path, O_RDONLY, 0);
	if (IS_ERR(f))
		return PTR_ERR(f);
	size = i_size_read(file_inode(f));
	if (size <= 0 || size > (16L << 20)) {
		fput(f);
		return -EFBIG;
	}
	buf = kvmalloc(size + 1, GFP_KERNEL);
	if (!buf) {
		fput(f);
		return -ENOMEM;
	}
	while (ppos < size) {
		ssize_t r = kernel_read(f, buf + ppos, size - ppos, &ppos);

		if (r < 0) {
			ret = r;
			goto out;
		}
		if (r == 0)
			break;
	}
	buf[size] = '\0';
	fput(f);
	f = NULL;

	p = buf;
	while (*p) {
		char *cur, *t, *colon, *mp, *idt;
		unsigned int maj, mino;

		nl = strchr(p, '\n');
		if (nl)
			*nl = '\0';

		/* mountinfo 前 5 字段位置固定（optional fields 在其后）：
		 * 0=mount_id 1=parent 2=maj:min 3=root 4=mount_point */
		cur = p;
		mp = NULL;
		colon = NULL;
		idt = NULL;
		for (i = 0; i < 5; i++) {
			t = iso_tok(&cur);
			if (!t)
				break;
			if (i == 0)
				idt = t;
			else if (i == 2)
				colon = t;
			else if (i == 4)
				mp = t;
		}
		if (mp && colon) {
			char *c = strchr(colon, ':');

			if (c) {
				int mid = -1;

				*c = '\0';
				if (idt && kstrtoint(idt, 10, &mid))
					mid = -1;
				if (!kstrtouint(colon, 10, &maj) &&
				    !kstrtouint(c + 1, 10, &mino))
					ret = devmap_add(info, MKDEV(maj, mino),
							 mp, mid);
			}
		}
		if (ret)
			goto out;
		if (!nl)
			break;
		p = nl + 1;
	}

	/* 最长前缀优先：sort by descending path length */
	for (i = 1; i < info->ndevmap; i++) {
		struct isolview_devent key = info->devmap[i];
		int j = i - 1;

		while (j >= 0 && strlen(info->devmap[j].path) <
			       strlen(key.path)) {
			info->devmap[j + 1] = info->devmap[j];
			j--;
		}
		info->devmap[j + 1] = key;
	}

	/* D-13: golden mnt_id 对位登记（⑤出口查表源）。
	 * 键=真实 dev（视图实例 s_dev 经 D-12 涂装同号、bind 共享 sb 同号，
	 * 全挂载面一个键控）；devmap 源即采集 mountinfo，其 mount id 就是
	 * 回放所见口径——呈现口天然 1:1。幂等：七实例同表重复登记同值。 */
	for (i = 0; i < info->ndevmap; i++)
		isolation_golden_register_dev(info->devmap[i].dev,
					      info->devmap[i].mnt_id);
out:
	if (f)
		fput(f);
	kvfree(buf);
	if (ret)
		isolview_devmap_free(info);
	return ret;
}

void isolview_devmap_free(struct isolview_info *info)
{
	int i;

	for (i = 0; i < info->ndevmap; i++)
		kfree(info->devmap[i].path);
	kfree(info->devmap);
	info->devmap = NULL;
	info->ndevmap = 0;
}

dev_t isolview_dev_of(struct isolview_info *info, const char *path)
{
	int i;

	for (i = 0; i < info->ndevmap; i++) {
		const char *mp = info->devmap[i].path;
		size_t len = strlen(mp);

		if (len == 1 && mp[0] == '/')
			return info->devmap[i].dev;
		if (!strcmp(path, mp))
			return info->devmap[i].dev;
		if (!strncmp(path, mp, len) && path[len] == '/')
			return info->devmap[i].dev;
	}
	return MKDEV(info->mnt.dev_major, info->mnt.dev_minor);
}

static int iso_parse_m(struct isolview_mnt *m, char *p)
{
	char *cur = p, *tok;
	unsigned long long f_type;
	long long f_flags, f_bsize;

	if (iso_tok_u32(&cur, &m->dev_major) ||
	    iso_tok_u32(&cur, &m->dev_minor))
		return -EINVAL;

	tok = iso_tok(&cur);
	if (!tok || strscpy(m->s_id, tok, sizeof(m->s_id)) < 0)
		return -EINVAL;

	if (iso_tok_u64hex(&cur, &f_type) ||
	    iso_tok_ll(&cur, &f_flags) ||
	    iso_tok_int(&cur, &m->fsid[0]) ||
	    iso_tok_int(&cur, &m->fsid[1]) ||
	    iso_tok_ll(&cur, &f_bsize) ||
	    iso_tok_u64(&cur, &m->f_blocks) ||
	    iso_tok_u64(&cur, &m->f_bfree) ||
	    iso_tok_u64(&cur, &m->f_bavail) ||
	    iso_tok_u64(&cur, &m->f_files) ||
	    iso_tok_u64(&cur, &m->f_ffree))
		return -EINVAL;

	m->f_type = (long)f_type;
	m->f_flags = (long)f_flags;
	m->f_bsize = (long)f_bsize;
	return 0;
}

/* returns 0 (row parsed), 1 (skip: outside scope), negative (error).
 * @esc is a caller-owned 4096B scratch (kmalloc(4096) in tree_load;
 * 4K buffers stay off the stack: FRAME_WARN).  Row versions: v1 (no
 * blocks/nid), v2 (+blocks), v3 (+nid = erofs content id; 实测 mkfs
 * nid != 源 ino，显式携带). */
static int iso_parse_e(struct isolview_info *info, char *p, int ver,
		       struct iso_row *r, char *esc)
{
	char *cur = p, *tok;

	memset(r, 0, sizeof(*r));

	/* path: seq_escape'd, so one token (isolation_table.h HARD RULES) */
	tok = iso_tok(&cur);
	if (!tok || strscpy(esc, tok, 4096) < 0)
		return -EINVAL;

	tok = iso_tok(&cur);
	if (!tok || !tok[0])
		return -EINVAL;
	r->t = tok[0];

	if (iso_tok_u32(&cur, &r->mode) ||
	    iso_tok_u32(&cur, &r->uid) ||
	    iso_tok_u32(&cur, &r->gid) ||
	    iso_tok_u32(&cur, &r->nlink) ||
	    iso_tok_u64(&cur, &r->ino) ||
	    iso_tok_u64(&cur, &r->size))
		return -EINVAL;
	/* 伺服集白名单（#25；A② serve-typed 放宽）：类型真源是 mode 的
	 * S_IFMT，不信类型字标签。七型伺服：五型（REG/DIR/LNK/CHR/BLK）
	 * 全量 + SOCK/FIFO 按型伺服（stat 保真——T0 瞬态件呈现语义；
	 * open 恒 -ENXIO，见 isolview_special_open）。mode=0/未知型仍拒
	 * （损坏行响亮失败，不静默）。 */
	switch (r->mode & S_IFMT) {
	case S_IFREG:
	case S_IFDIR:
	case S_IFLNK:
	case S_IFCHR:
	case S_IFBLK:
	case S_IFSOCK:
	case S_IFIFO:
		break;
	default:
		return -EINVAL;
	}
	if (ver >= 2 && iso_tok_u64(&cur, &r->blocks))
		return -EINVAL;
	if (ver >= 3 && iso_tok_u64(&cur, &r->nid))
		return -EINVAL;
	if (iso_tok_ll(&cur, &r->ats) || iso_tok_u32(&cur, &r->atn) ||
	    iso_tok_ll(&cur, &r->mts) || iso_tok_u32(&cur, &r->mtn) ||
	    iso_tok_ll(&cur, &r->cts) || iso_tok_u32(&cur, &r->ctn) ||
	    iso_tok_ll(&cur, &r->bts) || iso_tok_u32(&cur, &r->btn) ||
	    iso_tok_u32(&cur, &r->mask) ||
	    iso_tok_u64(&cur, &r->attr) ||
	    iso_tok_u64(&cur, &r->amask) ||
	    iso_tok_u64(&cur, &r->rdev))
		return -EINVAL;

	r->path = iso_unescape(esc, strlen(esc));
	if (!r->path)
		return -ENOMEM;

	/* Android 包数据双名折叠（D1）：/data/user/0 与 /data/data 是同一
	 * inode 的 bind 双名（真机同 ino 必互见）。路径解析前折进规范路径，
	 * 使 base 行不可能造出两棵独立子树；第二条名字由
	 * iso_install_data_aliases 以别名链接补挂。 */
	if (!strncmp(r->path, "/data/user/0", 12) &&
	    (r->path[12] == '\0' || r->path[12] == '/')) {
		char *canon = kasprintf(GFP_KERNEL, "/data/data%s",
					r->path + 12);

		if (!canon) {
			kfree(r->path);
			return -ENOMEM;
		}
		kfree(r->path);
		r->path = canon;
	}

	/* 可选 label 列（rdev 后、target 前）：u: 开头 token（§1.6 R2） */
	{
		char *lp = cur;
		size_t ll;

		while (*lp == ' ' || *lp == '\t')
			lp++;
		if (!strncmp(lp, "u:", 2)) {
			ll = strcspn(lp, " \t");
			r->label = kmemdup_nul(lp, ll, GFP_KERNEL);
			if (!r->label)
				return -ENOMEM;
			cur = lp + ll;
		}
	}

	/* 跟 mode 走（#25）：类型字冗余列无行为权，target 解析以
	 * 实体类型为准（t='l'+mode=非LNK 的 target 注入面随之关闭） */
	if (S_ISLNK(r->mode)) {
		char *tp = cur;

		while (*tp == ' ' || *tp == '\t')
			tp++;
		if (*tp) {
			r->target = iso_unescape(tp, strlen(tp));
			if (!r->target)
				return -ENOMEM;
		}
	}

	/* scope rebase: 1 = outside this instance */
	{
		const char *scope = info->scope;
		size_t sl = strlen(scope);

		if (!strcmp(r->path, scope)) {
			/* root row: handled by caller */
		} else if (!strcmp(scope, "/")) {
			if (r->path[0] != '/' || r->path[1] == '\0')
				return -EINVAL;
		} else if (!strncmp(r->path, scope, sl) && r->path[sl] == '/') {
			/* under scope: ok */
		} else {
			return 1;
		}
	}
	return 0;
}

/* resolve the node for a row path under the scope root.  Intermediates
 * must already have rows (D-3: 缺采集项 = 条目不进树，禁止发明);
 * only the final component may be created. */
static struct iso_node *iso_resolve(struct isolview_info *info,
				    struct iso_node *root, const char *path,
				    const char *scope)
{
	const char *rel;
	struct iso_node *cur = root;
	char *buf, *seg, *next;

	if (!strcmp(path, scope))
		return root;
	if (!strcmp(scope, "/"))
		rel = path + 1;
	else
		rel = path + strlen(scope) + 1;

	buf = kstrdup(rel, GFP_KERNEL);
	if (!buf)
		return ERR_PTR(-ENOMEM);
	seg = buf;
	while (seg && *seg) {
		next = strchr(seg, '/');
		if (next)
			*next++ = '\0';
		if (next && *next) {
			struct iso_node *child = iso_node_find(cur, seg);

			if (!child) {
				pr_err("isolview: missing parent: %s in %s\n",
				       seg, path);
				kfree(buf);
				return ERR_PTR(-EINVAL);
			}
			cur = child;
		} else {
			cur = iso_node_insert(info, cur, seg);
			if (!cur) {
				kfree(buf);
				return ERR_PTR(-ENOMEM);
			}
		}
		seg = next;
	}
	kfree(buf);
	return cur;
}

/* node takes ownership of r->target on paint */
static void iso_paint(struct isolview_info *info, struct iso_node *node,
			  struct iso_row *r)
{
	node->obj->dev = isolview_dev_of(info, r->path);
	node->obj->ino = r->ino;
	node->obj->nid = r->nid;
	node->obj->state = NODE_BASE;
	node->obj->mode = r->mode;
	node->obj->uid = r->uid;
	node->obj->gid = r->gid;
	node->obj->nlink = r->nlink;
	node->obj->size = r->size;
	node->obj->blocks = r->blocks;
	node->obj->atime.tv_sec = r->ats;
	node->obj->atime.tv_nsec = r->atn;
	node->obj->mtime.tv_sec = r->mts;
	node->obj->mtime.tv_nsec = r->mtn;
	node->obj->ctime.tv_sec = r->cts;
	node->obj->ctime.tv_nsec = r->ctn;
	node->obj->btime.tv_sec = r->bts;
	node->obj->btime.tv_nsec = r->btn;
	node->obj->mask = r->mask;
	node->obj->attr = r->attr;
	node->obj->amask = r->amask;
	/* 采集口：attr bit30 = FS_CASEFOLD_FL（f2fs 自动，D8-B） */
	if (r->attr & (1ULL << 30))
		node->obj->casefold = 2;
	node->obj->rdev_major = r->rdev >> 20;
	node->obj->rdev_minor = r->rdev & 0xfffff;
	kfree(node->obj->target);
	node->obj->target = r->target;
	r->target = NULL;
	/* T0 捕获标签：身份冻结源（iso_label_take 接管行串所有权） */
	iso_label_take(node, r->label, ISO_LABEL_T0);
	r->label = NULL;
}

/* ---------- load ---------- */

int isolview_tree_load(struct isolview_info *info, const char *path)
{
	struct file *f;
	loff_t size, ppos = 0;
	char *buf, *p, *nl, *esc;
	bool have_root = false, have_m = false;
	int ver = 1;
	int ret = 0;

	esc = kmalloc(4096, GFP_KERNEL);
	if (!esc)
		return -ENOMEM;
	f = filp_open(path, O_RDONLY, 0);
	if (IS_ERR(f)) {
		kfree(esc);
		return PTR_ERR(f);
	}
	size = i_size_read(file_inode(f));
	if (size <= 0 || size > (512L << 20)) {
		fput(f);
		kfree(esc);
		return -EFBIG;
	}
	buf = kvmalloc(size + 1, GFP_KERNEL);
	if (!buf) {
		fput(f);
		kfree(esc);
		return -ENOMEM;
	}
	while (ppos < size) {
		ssize_t n = kernel_read(f, buf + ppos, size - ppos, &ppos);

		if (n < 0) {
			ret = n;
			goto out;
		}
		if (n == 0)
			break;
	}
	buf[size] = '\0';
	fput(f);
	f = NULL;

	p = buf;
	while (*p) {
		nl = strchr(p, '\n');
		if (nl)
			*nl = '\0';

		if (!strncmp(p, ISOL_ENTRIES_MAGIC, strlen(ISOL_ENTRIES_MAGIC))) {
			if (strstr(p, "v3"))
				ver = 3;
			else if (strstr(p, "v2"))
				ver = 2;
			else
				ver = 1;
		} else if (*p == ISOL_ROW_MOUNT) {
			char *rest = p + 1;

			if (*rest == ' ')
				rest++;
			ret = iso_parse_m(&info->mnt, rest);
			if (ret)
				goto out;
			have_m = true;
		} else if (*p == ISOL_ROW_ENTRY) {
			struct iso_row r;
			struct iso_node *node;

			ret = iso_parse_e(info, p + 2, ver, &r, esc);
			if (ret > 0) {
				iso_row_release(&r);
				ret = 0;
				goto next;
			}
			if (ret) {
				iso_row_release(&r);
				goto out;
			}
			if (!have_root) {
				if (strcmp(r.path, info->scope)) {
					pr_err("isolview: first row: %s != scope: %s\n",
					       r.path, info->scope);
					iso_row_release(&r);
					ret = -EINVAL;
					goto out;
				}
				info->root = iso_node_insert(info, NULL, "");
				if (!info->root) {
					iso_row_release(&r);
					ret = -ENOMEM;
					goto out;
				}
				have_root = true;
				iso_paint(info, info->root, &r);
			} else {
				node = iso_resolve(info, info->root, r.path, info->scope);
				if (IS_ERR(node)) {
					ret = PTR_ERR(node);
					iso_row_release(&r);
					goto out;
				}
				iso_paint(info, node, &r);
			}
			iso_row_release(&r);
		}
next:
		if (!nl)
			break;
		p = nl + 1;
	}

	/* D1：别名安装——全部行 paint 完成后补挂双名链接 */
	if (have_root) {
		ret = iso_install_data_aliases(info);
		if (ret)
			goto out;
	}

	if (!have_m) {
		pr_err("isolview: no M row: %s\n", path);
		ret = -EINVAL;
	} else if (!have_root) {
		pr_err("isolview: no scope root row: %s\n", info->scope);
		ret = -EINVAL;
	}
out:
	if (f)
		fput(f);
	kvfree(buf);
	kfree(esc);
	if (ret)
		isolview_tree_free(info);
	return ret;
}
/* serve_list：L <path> = 内容委托真 fs（活体值件）；F 行仅供采集侧，内核忽略。
 * 装载期一次性解析（iso_paint 盖章 node->serve_live），用毕即焚。 */
/* serve_list L 项物化：清单即树的输入（与表行同级，出生即定）。
 * 每条确保节点存在（缺则建，中间段须有行——D-3 禁发明）、绑真、
 * 取真 SID 标签（行缺失根无采集标签时）、标 FWD_LIVE。
 * 装载后单遍执行，唯一盖章点；子树经 try_fwd 级联跟随。 */
int isolview_serve_pass(struct isolview_info *info)
{
	int i;

	for (i = 0; i < info->n_serve_pats; i++) {
		const char *path = info->serve_pats[i];
		struct iso_node *cur = info->root, *node;
		char *buf, *seg, *next;
		size_t sl = strlen(info->scope);
		bool ok;

		if (!strcmp(info->scope, "/"))
			buf = kstrdup(path + 1, GFP_KERNEL);
		else if (!strncmp(path, info->scope, sl) && path[sl] == '/')
			buf = kstrdup(path + sl + 1, GFP_KERNEL);
		else
			continue;
		if (!buf)
			return -ENOMEM;
		seg = buf;
		ok = true;
		while (seg && *seg) {
			next = strchr(seg, '/');
			if (next)
				*next++ = '\0';
			node = iso_node_find(cur, seg);
			if (!node) {
				if (next && *next) {
					/* 中间段缺行：D-3 禁发明 */
					pr_err("isolview: serve mid-miss: %s\n", path);
					ok = false;
					break;
				}
				node = iso_node_insert(info, cur, seg);
				if (!node) {
					kfree(buf);
					return -ENOMEM;
				}
			}
			cur = node;
			seg = next;
		}
		kfree(buf);
		if (!ok)
			continue;	/* 中段缺失，整条跳过 */
		if (!fwd_bind_live(info, cur)) {
			struct kstat st;

			if (!vfs_getattr(&cur->obj->fwd, &st,
					 STATX_BASIC_STATS | STATX_BTIME, 0))
				node_paint_live(cur, &st);
			node_paint_label_live(cur, cur->obj->fwd.dentry->d_inode);
			cur->obj->fwd_state = FWD_LIVE;
		}
	}

	/* I 项：身份面规范节点盖章。树键须已有 E 行（禁发明，D-3），
	 * 只记 basename→node，查询侧按名拦截伺服。 */
	if (info->n_face_rels) {
		info->faces = kcalloc(info->n_face_rels,
				      sizeof(*info->faces), GFP_KERNEL);
		if (!info->faces)
			return -ENOMEM;
		for (i = 0; i < info->n_face_rels; i++) {
			const char *path = info->face_rels[i];
			struct iso_node *cur = info->root, *nd;
			const char *bn;
			char *buf, *seg, *next;
			size_t sl = strlen(info->scope);
			bool ok = true;

			if (!strcmp(info->scope, "/"))
				buf = kstrdup(path + 1, GFP_KERNEL);
			else if (!strncmp(path, info->scope, sl) && path[sl] == '/')
				buf = kstrdup(path + sl + 1, GFP_KERNEL);
			else
				continue;
			if (!buf)
				return -ENOMEM;
			seg = buf;
			while (seg && *seg) {
				next = strchr(seg, '/');
				if (next)
					*next++ = '\0';
				nd = iso_node_find(cur, seg);
				if (!nd) {
					ok = false;
					break;
				}
				cur = nd;
				seg = next;
			}
			kfree(buf);
			if (!ok || !cur->obj->nid) {
				pr_err("isolview: face-miss: %s\n", path);
				continue;
			}
			bn = strrchr(path, '/');
			bn = bn ? bn + 1 : path;
			info->faces[info->n_faces].name = kstrdup(bn, GFP_KERNEL);
			if (!info->faces[info->n_faces].name)
				return -ENOMEM;
			info->faces[info->n_faces].node = cur;
			info->n_faces++;
		}
	}
	return 0;
}

void isolview_serve_free(struct isolview_info *info)
{
	int i;

	/* 装载缓存（路径清单）用毕即焚；faces 是查询期拦截状态，
	 * 不在此烧——由 put_super 收（见 isolview_put_super）。 */
	for (i = 0; i < info->n_serve_pats; i++)
		kfree(info->serve_pats[i]);
	kfree(info->serve_pats);
	info->serve_pats = NULL;
	info->n_serve_pats = 0;
	for (i = 0; i < info->n_face_rels; i++)
		kfree(info->face_rels[i]);
	kfree(info->face_rels);
	info->face_rels = NULL;
	info->n_face_rels = 0;
}

/* 查询期状态收尾（put_super 调用） */
void isolview_faces_free(struct isolview_info *info)
{
	int i;

	if (info->faces) {
		for (i = 0; i < info->n_faces; i++)
			kfree(info->faces[i].name);
		kfree(info->faces);
	}
	info->faces = NULL;
	info->n_faces = 0;
}

/* ---------- D4：face per-task 变体（procfs task_to_inode 同构） ----------
 * face 伺服节点按 (face_idx, tgid, start_time) 实例化独立身份体：内容
 * 共享模板 nid（同一采集文本），inode 身份 per-task（SID/label 建即定，
 * 运行期零写、跨读者竞态消失——A① 的 lookup-hit 刷随之退役）。
 * 变体是浮动节点（parent=NULL 不进 rb 树），仅挂 nodes/objects 平铺链；
 * 生命周期=inode（evict 即释放，pid 翻转不积累）。iget5 缓存即注册表
 * （face_iget_test 比对身份字段，见 inode.c）：find/evict 由 inode 缓存
 * 锁天然串行，无独立锁面。start_time 挡 pid 复用串号。 */
static struct iso_node *iso_face_node_clone(struct isolview_info *info,
					    struct iso_node *tpl,
					    int face_idx, pid_t tgid, u64 ts)
{
	struct iso_node *node;

	node = iso_node_insert(info, NULL, tpl->name);
	if (!node)
		return NULL;
	node->obj->ino = tpl->obj->ino;
	node->obj->nid = tpl->obj->nid;
	node->obj->mode = tpl->obj->mode;
	node->obj->uid = tpl->obj->uid;
	node->obj->gid = tpl->obj->gid;
	node->obj->nlink = tpl->obj->nlink;
	node->obj->size = tpl->obj->size;
	node->obj->blocks = tpl->obj->blocks;
	node->obj->atime = tpl->obj->atime;
	node->obj->mtime = tpl->obj->mtime;
	node->obj->ctime = tpl->obj->ctime;
	node->obj->btime = tpl->obj->btime;
	node->obj->mask = tpl->obj->mask;
	node->obj->attr = tpl->obj->attr;
	node->obj->amask = tpl->obj->amask;
	node->obj->rdev_major = tpl->obj->rdev_major;
	node->obj->rdev_minor = tpl->obj->rdev_minor;
	node->obj->dev = tpl->obj->dev;
	node->obj->state = tpl->obj->state;
	node->obj->face_inst = true;
	node->obj->face_idx = (u8)face_idx;
	node->obj->face_tgid = tgid;
	node->obj->face_start = ts;
	return node;
}

/* D4 变体单收（evict 命中 / iget 命中时的 spare）：浮动节点无树挂接，
 * 平铺链摘除后 node/obj 两清（iso_obj_free 睡眠型，锁外）。 */
void iso_face_node_free(struct iso_node *node)
{
	struct isolview_info *info = node->obj->info;
	struct iso_object *obj = node->obj;

	spin_lock(&info->tree_lock);
	iso_node_free(node);
	list_del(&obj->link);
	spin_unlock(&info->tree_lock);
	iso_obj_free(obj);
}

struct inode *isolview_face_inode_get(struct isolview_info *info,
				     struct super_block *sb, int face_idx,
				     struct iso_node *parent)
{
	struct iso_node *tpl = info->faces[face_idx].node;
	struct iso_node *node;
	struct inode *inode;
	struct task_struct *t;
	u64 ts = 0;
	pid_t tgid;

	/* 全局件（parent 无 fwd_pid）不实例化——返 NULL，调用方回落
	 * 模板伺服（行标签，拒读=真机同貌 #9） */
	if (!tpl || !tpl->obj->nid || !parent->obj->fwd_pid)
		return NULL;
	tgid = parent->obj->fwd_pid;
	rcu_read_lock();
	t = find_task_by_vpid(tgid);
	if (t)
		ts = t->start_time;
	rcu_read_unlock();
	if (!ts)
		return NULL;
	node = iso_face_node_clone(info, tpl, face_idx, tgid, ts);
	if (!node)
		return NULL;
	inode = isolview_face_iget(sb, node);
	return IS_ERR(inode) ? NULL : inode;
}

int isolview_serve_load(struct isolview_info *info, const char *path)
{
	struct file *f;
	loff_t size, ppos = 0;
	char *buf, *p, *nl;
	int cap = 0, icap = 0, ret = 0;

	f = filp_open(path, O_RDONLY, 0);
	if (IS_ERR(f))
		return PTR_ERR(f);
	size = i_size_read(file_inode(f));
	if (size <= 0 || size > (1L << 20)) {
		fput(f);
		return -EFBIG;
	}
	buf = kvmalloc(size + 1, GFP_KERNEL);
	if (!buf) {
		fput(f);
		return -ENOMEM;
	}
	while (ppos < size) {
		ssize_t n = kernel_read(f, buf + ppos, size - ppos, &ppos);

		if (n < 0) {
			ret = n;
			goto out;
		}
		if (n == 0)
			break;
	}
	buf[size] = '\0';
	fput(f);
	f = NULL;

	p = buf;
	while (*p) {
		nl = strchr(p, '\n');
		if (nl)
			*nl = '\0';
		if (p[0] == 'L' && p[1] == ' ' && p[2] == '/') {
			const char **tmp;

			if (info->n_serve_pats == cap) {
				cap = cap ? cap * 2 : 32;
				tmp = krealloc(info->serve_pats,
					       cap * sizeof(char *), GFP_KERNEL);
				if (!tmp) {
					ret = -ENOMEM;
					goto out;
				}
				info->serve_pats = tmp;
			}
			info->serve_pats[info->n_serve_pats] =
				kstrdup(p + 2, GFP_KERNEL);
			if (!info->serve_pats[info->n_serve_pats]) {
				ret = -ENOMEM;
				goto out;
			}
			info->n_serve_pats++;
		}
		if (p[0] == 'I' && p[1] == ' ' && p[2] == '/') {
			const char **tmp;

			if (info->n_face_rels == icap) {
				icap = icap ? icap * 2 : 8;
				tmp = krealloc(info->face_rels,
					       icap * sizeof(char *), GFP_KERNEL);
				if (!tmp) {
					ret = -ENOMEM;
					goto out;
				}
				info->face_rels = tmp;
			}
			info->face_rels[info->n_face_rels] =
				kstrdup(p + 2, GFP_KERNEL);
			if (!info->face_rels[info->n_face_rels]) {
				ret = -ENOMEM;
				goto out;
			}
			info->n_face_rels++;
		}
		p = nl ? nl + 1 : p + strlen(p);
	}
out:
	if (f)
		fput(f);
	kvfree(buf);
	if (ret)
		isolview_serve_free(info);
	return ret;
}
