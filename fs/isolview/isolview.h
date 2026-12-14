/* SPDX-License-Identifier: GPL-2.0 */
/*
 * IsolView: Android kernel-level filesystem view isolation
 * Copyright (C) 2026 BaoMaoCat
 */
#ifndef _FS_ISOLVIEW_H
#define _FS_ISOLVIEW_H

#include <linux/types.h>
#include <linux/fs.h>
#include <linux/atomic.h>
#include <linux/cred.h>
#include <linux/list.h>
#include <linux/rbtree.h>
#include <linux/spinlock.h>
#include <linux/string.h>

/*
 * isolview -- identity superblock (base + delta + superblock, 任务书).
 *
 * One mount instance serves one real-mount scope subtree.  The node
 * table is the whitelist: in the tree = visible, not in the tree =
 * ENOENT (D-7).  Metadata is painted from capture values only (D-3);
 * content is delegated to erofs (V1.6, not wired yet).
 */

#define ISOLVIEW_MAGIC		0x69736f6c	/* "isol", internal only */
#define ISOLVIEW_NAME_MAX	255
/* delta 新件合成 ino 基址：与采集 ino（32 位域）天然隔离（④' 身份面） */
#define ISO_INO_SYNTH_BASE	(1ULL << 32)

/* node 生命周期单值态（#16 下半场）：合并原 delta_state × in_base 两 flag。
 * fwd_state 是正交委托叠层（可逆绑定），不入本枚举——namei 别名入口
 * 采集件可绑/解绑 FWD_LIVE，强行并入会丢 provenance。 */
enum node_state {
	NODE_ABSENT = 0,	/* 无身份面（半成品/新建前） */
	NODE_BASE,		/* 仅 base 快照（收集行，冻结） */
	NODE_DELTA,		/* 仅 delta 层（新建/复活） */
	NODE_BASE_DELTA,	/* base 行 + delta 件（ghost 物化/绑定升格） */
	NODE_GONE,		/* 曾有 delta 件已删（D-10 不回落 base） */
};

/* node 级 FORWARD 绑定状态——单轴生命周期四态（D-9 真 fs bind 进树）：
 *   NONE 未绑 / LIVE 绑且内容活 / PERM 绑而内容冻（仅权限委托）/
 *   DEAD 已试无真件（负缓存，不再重走）。
 * 守恒式：fwd.dentry 非空 ⟺ state ∈ {LIVE, PERM} ⟺ 持有引用要放。 */
#define FWD_NONE	0
#define FWD_LIVE	1
#define FWD_PERM	2
#define FWD_DEAD	3
#define FWD_ALIAS	4	/* 视图树归一别名（casefold/ZWSP 变体）：
				 * 权限经自身 raw 名 fwd 委托 live fs（如 FUSE
				 * 放行 Android/\u{200B}data），内容/目录枚举/子查找
				 * 恒归视图树规范节点 canon（防逃逸、不进父 ls） */

/* 伺服标签权威源（单源口：xattr.c iso_label_take 唯一写点）。
 * backing 件 xattr 是 delta 自己的域标签（mt_delta_file），另一层，
 * 永不作为伺服标签源——换绑/扫描不得从它回填。 */
enum iso_label_src {
	ISO_LABEL_NONE = 0,	/* 无伺服标签 */
	ISO_LABEL_T0,		/* 采集行——身份冻结，派生源永不可盖 */
	ISO_LABEL_BIRTH,	/* 出生涂装（父类型继承，xattr.c） */
	ISO_LABEL_LIVE,		/* 活体委托（fwd/face，随源刷新） */
	ISO_LABEL_SET,		/* 显式 setxattr——挂载期内唯一可盖 T0 */
};

/*
 * FWD_LIVE/FWD_ALIAS 委托面审计表（fwd_content_live 共享）—— 每加一口必须补行；漏口 = unlabeled / EIO /
 * 空目标 类 bug（xattr 漏口曾致 zygote 拿不到上下文、app 起不来）。
 *
 *   getattr        inode.c  vfs_getattr(&node->obj->fwd)
 *   lookup 族      namei.c  fwd_lookup(&parent->obj->fwd)
 *   rename         namei.c  fwd_lookup(op/np)
 *   iterate        namei.c  iterate_dir(real)
 *   dir release    namei.c  fput(private_data)
 *   open           file.c   dentry_open(&node->obj->fwd) -> private_data
 *   file release   file.c   fput(private_data)
 *   read_iter      file.c   private_data（open 持真 file）
 *   write_iter     file.c   private_data（同上）
 *   get_link       inode.c  ri->i_op->get_link(rd, ri, done)
 *   read_folio     file.c   read_mapping_folio(真 mapping)
 *   xattr get      xattr.c  node->obj->label，attach 时经
 *                          security_inode_getsecurity 取自真 inode
 *   listxattr      xattr.c  同上（node->obj->label 非空即列）
 *
 * 不变式：FWD_LIVE 节点的任何对外值（stat/内容/链接/标签）都必须来自
 * node->obj->fwd / 真 inode，不得读 node 自己的捕获字段。标签例外地在
 * attach 时一次性取（genfscon 不落盘 xattr，逐次 vfs_getxattr 拿不到）。
 */

/* 路径边（link）前向声明：iso_object.home 回指规范链接 */
struct iso_node;
struct isolview_info;
struct mnt_namespace;

/* 身份体（iso_object）：身份字段 + 可变状态 + 目录内容（D1 children 归身份）。
 * M1 阶段 1:1 随 link 分配；M2 起别名链接共享同一 obj（21 项快照随之消亡）。 */
struct iso_object {
	u64			ino;
	u64			nid;	/* erofs content id (0 = no content;
					 * 实测 mkfs nid != 源 ino，显式携带) */
	u32			mode;	/* stx_mode: type + perms */
	u32			uid;
	u32			gid;
	u32			nlink;
	u64			size;
	u64			blocks;
	struct timespec64	atime;
	struct timespec64	mtime;
	struct timespec64	ctime;
	struct timespec64	btime;
	u32			mask;
	u64			attr;
	u64			amask;
	u32			rdev_major;
	u32			rdev_minor;
	dev_t			dev;	/* 所属真实 fs 的 dev（D-12 per-mount），
					 * 来自 mountinfo 字段3；无 devmap 时回落 M 行 */
	enum node_state		state;	/* 生命周期单值态（挂载期唯一真相） */
	/* bind_lock：binding 状态族（delta_d/state/fwd）的唯一并发点（A）。
	 * 写者（delta_bind/node_kill/fwd 绑定/解绑）锁内做指针+状态原子
	 * 迁移，可睡的 dput/path_put 恒锁外；读者经 delta_dget/fwd_get
	 * 持引用采样。锁序恒为 VFS dir 锁 → bind_lock，无反向、不嵌套
	 * tree_lock。dget 可入自旋锁（原子计数），dput 不可（可睡）。 */
	spinlock_t		bind_lock;
	struct dentry		*delta_d;	/* 绑定真 dentry（LIVE 时持有） */
	char			*target;/* symlink target or NULL */
	char			*label;		/* 伺服 SELinux 上下文（§1.6 R2） */
	u8			label_src;	/* ISO_LABEL_* 权威源 */
	struct inode		*inode;	/* current generation, under bind_lock */
	u32			inode_count; /* all generations, under tree_lock */
	struct path		fwd;		/* FORWARD：真 fs 对象（dentry+mnt） */
	u8			fwd_state;	/* FWD_* */
	u8			casefold;	/* 0=unknown 1=no 2=yes（live IS_CASEFOLDED） */
	pid_t			fwd_pid;	/* 所属任务（创建时定，见 fwd_lookup） */
	struct rb_root		children;
	/* D4 face per-task 变体身份（procfs task_to_inode 同构）：
	 * 变体 obj 按 (name, tgid, start_time) 区分，iget5 test 据此
	 * 分流 per-task inode；start_time 挡 pid 复用串号。 */
	bool			face_inst;
	u8			face_idx;
	pid_t			face_tgid;
	u64			face_start;
	/* M5 生命周期面（与采集 nlink/stat 面无关）：
	 * nlinks = 持本 obj 的 iso_node 数（home + 别名），drop 时减；
	 * home = 规范链接，canon 判定 O(1)：node == node->obj->home；
	 * link = info->objects 平铺链，teardown 身份层平铺收（含搁浅体）；
	 * info = 所属实例（tree_lock 取道，insert 出生即定，只读）。 */
	u32			nlinks;
	struct iso_node		*home;
	struct list_head	link;
	struct isolview_info	*info;
};

/* 路径边（link）：一条名字 = 一个 node。name/parent/rb 属路径层；
 * rel 按需构造（iso_node_rel_dup），rename 不再级联重算（F5 债消亡）。
 * M5：别名判定反转到身份体（node != node->obj->home 即别名链接），
 * node 侧不再持指针。 */
struct iso_node {
	struct rb_node		rb;	/* sibling linkage in parent */
	struct iso_node		*parent;
	char			*name;	/* unescaped single component */
	struct list_head	link;	/* info->nodes 平铺链（teardown 路径层
					 * 平铺收，含 drop 标死的僵尸边） */
	struct iso_object	*obj;
};

/* true iff @node sits directly under the scope root（rel == name 等价形；
 * 深层同名件不命中——语义与全 rel 等值一致） */
static inline bool iso_node_is_root_named(struct iso_node *node,
					  const char *name)
{
	return node->parent && !node->parent->parent &&
	       !strcmp(node->name, name);
}

static inline bool fwd_is_live(const struct iso_object *obj)
{
	return obj->fwd_state == FWD_LIVE;
}

/* 内容活判据（仅 FWD_LIVE）：FWD_ALIAS 的内容/枚举归视图树规范节点，
 * 仅权限经自身 fwd 委托（彻底收口宿主枚举逃逸与 D9 private_data 二型风险）。 */
static inline bool fwd_content_live(const struct iso_object *obj)
{
	return obj->fwd_state == FWD_LIVE;
}

static inline bool fwd_is_bound(const struct iso_object *obj)
{
	return obj->fwd.dentry != NULL;
}

/* T0 面变异拒判单点（全族归位）。
 * 名面（unlink/rmdir/rename/link）：T0 名不可变 → op 层 -EROFS
 *   （VFS 契约：victim 只在 op 层可见；pre-DAC victim 通道
 *   IS_IMMUTABLE=EPERM≠ro 同源，弃用）。
 * 内容面（write-open/setattr materialize）：捕获内容件只读 →
 *   permission 层 -EROFS（pre-DAC 仿 sb_permission 位次，
 *   真机 ro 挂载同貌：mnt_want_write 先于 DAC）。
 * 两谓词分立是有意的：T0 目录（nid=0）的 create/chmod 走 delta
 * 语义不拒；名仍不可变。 */
static inline bool t0_name_immutable(struct iso_node *node)
{
	return node->obj->state == NODE_BASE ||
	       node->obj->state == NODE_BASE_DELTA;
}

static inline bool t0_content_ro(struct iso_node *node)
{
	return node->obj->nid != 0;
}

/* i_private 持 obj（与 inode 同寿，M3 iget 键=obj）——不再持 node，
 * 根治「home 消亡悬垂 i_private」（硬链接删 home panic 实证）。
 * 要 node 一律走 obj->home（canonical，home 移交后恒为活边）。 */
static inline struct iso_object *iso_inode_obj(const struct inode *inode)
{
	return inode->i_private;
}

static inline struct iso_node *iso_inode_node(const struct inode *inode)
{
	struct iso_object *obj = inode->i_private;

	return obj ? obj->home : NULL;
}


/* mountinfo 字段0/3/5：挂载点 → 所属真实 fs 的 dev + 采集 mount id
 * （D-12 per-mount 归属 + D-13 ⑤出口对位的 golden mnt_id） */
struct isolview_devent {
	dev_t		dev;
	char		*path;	/* unescaped mount point */
	int		mnt_id;	/* 采集口径 mount id（回放/呈现口同源） */
};

/* 身份面伺服点（serve_list I 行）：委托区按 basename 拦截，伺服规范捕获
 * 节点（E 行，nid>0）。mountinfo/mountstats/mounts 类命名空间身份文本
 * 不得随 pid 树委托漏出活体挂载面（fstype 自证为假）。与 L 同构：
 * 装载期盖章、查询纯读。 */
struct isolview_face {
	char		*name;	/* basename，如 "mountinfo" */
	struct iso_node	*node;	/* 规范节点 */
};

/* M row: captured mount identity of this instance */
struct isolview_mnt {
	u32	dev_major;
	u32	dev_minor;
	char	s_id[32];
	long	f_type;
	long	f_flags;
	int	fsid[2];
	long	f_bsize;
	u64	f_blocks;
	u64	f_bfree;
	u64	f_bavail;
	u64	f_files;
	u64	f_ffree;
};

struct isolview_info {
	struct iso_node		*root;	/* scope node == instance root */
	/* tree_lock：children rb 与 nodes/objects 双链的唯一并发序列化点
	 * （M5fix-1）。fwd_lookup 在共享 dir 锁下 lazy attach——变异发生在
	 * ->lookup 契约（共享进入、原样返回）之下，dir 锁消不掉竞态，fs
	 * 内部锁是被 VFS 契约强制的。不变式：
	 *   - 锁内只做指针级 rb/链操作与 kfree，禁睡眠（alloc 与
	 *     iso_obj_free 的 path_put/dput 恒在锁外）；
	 *   - 锁序恒为 VFS dir 锁 → tree_lock，无反向；
	 *   - 装载期（fill_super 单线程）与 teardown 期（put_super 在
	 *     shrink/evict 后）无并发，豁免持锁。 */
	spinlock_t		tree_lock;
	struct list_head	nodes;	/* 全部 iso_node 平铺链（M5 两平铺收） */
	struct list_head	objects;/* 全部 iso_object 平铺链 */
	struct isolview_mnt	mnt;
	struct path		base_root;	/* erofs content backend (V1.6)。
						 * 持挂载引用（与 delta_root 同型），
						 * base 在本实例存活期内不可卸。 */
	struct path		statfs_root;	/* 容量/状态面真源（b+L2）：fill_super
						 * 期解析 scope 真路径（同 base_root
						 * 同型持引用）；解析失败 dentry=NULL，
						 * statfs 降级 M 行。 */
	char			*delta_abs;	/* V2: absolute path of delta
						 * dir (real fs, ovl-upper 形态) */
	char			*delta_root_str; /* 全路径键：delta_abs⊕scope 前缀 */
	struct path		delta_root;	/* 绑定解析根（fill_super 持有） */
	dev_t			anon_dev; /* get_anon_bdev value, restored at kill */
	char			*scope;	  /* unescaped, e.g. "/data" or "/" */
	char			*nodes_str;	/* mount opt: nodes= (.mnt.fixed) */
	char			*live_str;	/* mount opt: live= (delegate root) */
	char			*servelist_str;	/* mount opt: servelist= (NULL if off) */
	u8			casefold_default; /* 1=实例面恒归一（FUSE 标记） */
	struct mnt_namespace	*view_ns; /* S12/MC: ns this view was mounted
					 * into; gate accounting hold/drop.
					 * Pinned by the view entry. */
	atomic64_t		new_ino;  /* 合成 ino 序列（delta 新件） */
	const struct cred	*cred;	  /* 挂载者凭证：真文件操作用（ovl 同型） */
	struct path		live_root; /* 真 procfs 根（live= 选项，pid 树委托源） */
	struct file		*live_root_file; /* filp_open 钉住，move 后不受影响 */
	struct path		real_root; /* 真根引用（挂载期捕获）：base 件
					    * 真对照解析（quota 归属转发 #12） */
	const char		**serve_pats;	/* serve_list L 项（绝对路径前缀，装载期用毕即焚） */
	int			n_serve_pats;
	const char		**face_rels;	/* serve_list I 项（身份面规范树键，绝对路径） */
	int			n_face_rels;
	struct isolview_face	*faces;		/* serve_pass 盖章：basename→规范节点 */
	int			n_faces;
	struct isolview_devent	*devmap;	/* mountinfo 派生：挂载点→真实 dev */
	int			ndevmap;
};

/* tree.c */
int isolview_tree_load(struct isolview_info *info, const char *path);
int isolview_serve_load(struct isolview_info *info, const char *path);
void isolview_serve_free(struct isolview_info *info);
void isolview_faces_free(struct isolview_info *info);
int isolview_serve_pass(struct isolview_info *info);
int fwd_bind_live(struct isolview_info *info, struct iso_node *node);
int isolview_devmap_load(struct isolview_info *info, const char *path);
void isolview_devmap_free(struct isolview_info *info);
dev_t isolview_dev_of(struct isolview_info *info, const char *path);
void isolview_tree_free(struct isolview_info *info);
struct iso_node *iso_node_find(struct iso_node *dir, const char *name);
struct iso_node *iso_name_collides(struct isolview_info *info,
			      struct iso_node *dir, const char *name);
/* FWD_ALIAS 规范节点动态解析：无裸指针，经父树按归一名实时定位，防 canon 删改 UAF */
static inline struct iso_node *iso_alias_canon(struct isolview_info *info,
					       struct iso_node *alias)
{
	if (!alias || !alias->parent)
		return NULL;
	return iso_name_collides(info, alias->parent, alias->name);
}
char *iso_node_rel_dup(struct iso_node *node);
/* fs/internal.h 的导出面（namei.c EXPORT_SYMBOL）：相对 dentry-mnt 解析 */
extern int vfs_path_lookup(struct dentry *, struct vfsmount *, const char *,
			   unsigned int, struct path *);
char *iso_rel_join(struct iso_node *parent, const char *name);
struct iso_node *iso_node_attach(struct isolview_info *info,
				 struct iso_node *parent, const char *name);
int iso_node_rekey(struct iso_node *node, struct iso_node *np,
		   const char *new_name);
void iso_name_dead(struct iso_node *node, bool keep_in_tree);
void iso_node_drop(struct iso_node *node);

/* inode.c + namei.c */
struct inode *isolview_iget(struct super_block *sb, struct iso_node *node);
struct inode *isolview_face_iget(struct super_block *sb, struct iso_node *node);
struct inode *isolview_face_inode_get(struct isolview_info *info,
				     struct super_block *sb, int face_idx,
				     struct iso_node *parent);
void iso_face_node_free(struct iso_node *node);
void isolview_evict_inode(struct inode *inode);
void node_paint_stat(struct isolview_info *info, struct iso_node *node,
		     struct kstat *st);
void node_paint_label_live(struct iso_node *node, struct inode *src);
void isolview_face_born(struct iso_node *node);
void fwd_unbind(struct iso_node *node);
struct dentry *isolview_lookup(struct inode *dir, struct dentry *dentry,
			       unsigned int flags);
int isolview_create(struct user_namespace *mnt_userns, struct inode *dir,
		    struct dentry *dentry, umode_t mode, bool excl);
int isolview_mkdir(struct user_namespace *mnt_userns, struct inode *dir,
		   struct dentry *dentry, umode_t mode);
long isolview_ioctl(struct file *file, unsigned int cmd, unsigned long arg);
int isolview_tmpfile(struct user_namespace *mnt_userns, struct inode *dir,
		     struct file *file, umode_t mode);
int isolview_link(struct dentry *old_dentry, struct inode *dir,
		  struct dentry *dentry);
int isolview_unlink(struct inode *dir, struct dentry *dentry);
int isolview_rmdir(struct inode *dir, struct dentry *dentry);
int isolview_symlink(struct user_namespace *mnt_userns, struct inode *dir,
		     struct dentry *dentry, const char *symname);
int isolview_rename(struct user_namespace *mnt_userns, struct inode *old_dir,
		    struct dentry *old_dentry, struct inode *new_dir,
		    struct dentry *new_dentry, unsigned int flags);
struct iso_node *iso_node_alias(struct isolview_info *info,
				struct iso_node *parent, const char *name,
				struct iso_node *target);
extern const struct inode_operations isolview_dir_inode_ops;
extern const struct inode_operations isolview_file_inode_ops;
extern const struct inode_operations isolview_symlink_inode_ops;
extern const struct dentry_operations isolview_dentry_ops;
extern const struct file_operations isolview_dir_ops;
extern const struct file_operations isolview_file_ops;

/* file.c: erofs content delegation (V1.6) + delta read/write (V2) */
extern const struct address_space_operations isolview_a_ops;
int isolview_open(struct inode *inode, struct file *file);
int isolview_file_release(struct inode *inode, struct file *file);
int isolview_fsync(struct file *file, loff_t start, loff_t end, int datasync);
long isolview_fallocate(struct file *file, int mode, loff_t offset, loff_t len);
int isolview_quota_target(const struct path *path, struct path *target);
extern ssize_t isolview_read_iter(struct kiocb *iocb, struct iov_iter *to);
extern ssize_t isolview_write_iter(struct kiocb *iocb, struct iov_iter *from);
extern struct inode *erofs_iget(struct super_block *sb, u64 nid);

/* delta.c (V2) */
char *delta_path_dup(struct isolview_info *info, struct iso_node *node);
/* binding 读者助手（A）：锁内持引用采样，调用方用毕 dput/path_put。
 * 无状态读者（xattr/getattr/mmap 采样/quota/open 采样）必须经此——
 * 裸取 obj->delta_d / obj->fwd 的写法是 UAF 面。 */
struct dentry *delta_dget(struct iso_object *obj);
/* P1 面化绑定：view dentry 的捕获面（open 期 stamp）与 fd 读的 private_data
 * 同源——旧名 fd 的 detached 面消灭 read/fstat 分裂。无面回落当前绑定。 */
struct dentry *delta_dget_face(struct iso_node *node,
				   struct dentry *view_dentry);
void delta_face_stamp(struct dentry *view_dentry, struct dentry *real);
bool fwd_get(struct iso_object *obj, struct path *out);
int fwd_get_hole(struct isolview_info *info, struct iso_node *node,
		 struct path *out);
struct file *delta_open(struct isolview_info *info, struct iso_node *node,
			int flags, umode_t mode);
int delta_mkdir_p(struct isolview_info *info, struct iso_node *node, bool self);
int delta_unlink(struct isolview_info *info, struct iso_node *node);
int delta_rmdir(struct isolview_info *info, struct iso_node *node);
int delta_link(struct isolview_info *info, struct iso_node *src,
	       struct iso_node *dst);
int delta_symlink(struct isolview_info *info, struct iso_node *node,
		  const char *symname);
int delta_tmpfile(struct isolview_info *info, struct iso_node *node,
		  umode_t mode);
int delta_rename(struct isolview_info *info, struct iso_node *bind,
		 char *src_rel, struct iso_node *dst_parent,
		 const char *dst_rel, unsigned int flags);
int delta_materialize(struct isolview_info *info, struct iso_node *node);
/* 标死留活件（#20 B 形态）：只记 NODE_GONE（名死），**保留 delta_d 绑定**
 * 伺服僵尸 fd（fstat/ftruncate/xattr 经绑定走真件）。灭失点在
 * iso_obj_free 的 dput（tree.c）。 */
void node_kill(struct iso_node *node);

/* 存在判据：委托活体 ∨ 生命周期在位（ABSENT/GONE 即不存在） */
static inline bool node_exists(struct iso_node *s)
{
	return s->obj->fwd_state == FWD_LIVE ||
	       (s->obj->state != NODE_ABSENT && s->obj->state != NODE_GONE);
}

/* delta 件在位判据（生命周期）：物化门用——GONE 绑定在但拒物化（禁复活） */
static inline bool delta_backed(struct iso_node *s)
{
	return s->obj->state == NODE_DELTA ||
	       s->obj->state == NODE_BASE_DELTA;
}

/* 绑定事实（#20）：delta_d 在位即可伺服（含 GONE 僵尸），刷新/委托用 */
static inline bool delta_bound(struct iso_node *s)
{
	return s->obj->delta_d != NULL;
}

/* state 读者助手（D1）：锁内采样——与 delta_dget 同口径，决策读禁裸取 */
static inline enum node_state iso_node_state(struct iso_node *s)
{
	enum node_state st;

	spin_lock(&s->obj->bind_lock);
	st = s->obj->state;
	spin_unlock(&s->obj->bind_lock);
	return st;
}
/* 物化+预绑定：挂载对账 / 变异点刷新 / inode 同步 */
int delta_scan_root(struct isolview_info *info);
void delta_refresh(struct isolview_info *info, struct iso_node *node);
void delta_revive_dir(struct isolview_info *info, struct iso_node *node);
void isolview_inode_sync(struct iso_node *node);

/* xattr.c：SELinux 标签通道（§1.6 R2） */
extern const struct xattr_handler *isolview_xattr_handlers[];
ssize_t isolview_listxattr(struct dentry *dentry, char *buf, size_t size);
void node_paint_live(struct iso_node *node, struct kstat *st);
void node_paint_attach(struct iso_node *node, struct inode *src,
		       struct kstat *st);
void node_paint_label(struct inode *inode, struct inode *dir,
		      struct iso_node *node, const struct qstr *name);
/* 伺服标签单源口（xattr.c）：take 接管 kmalloc 串所有权，写口内部裁决 */
bool iso_label_take(struct iso_node *node, char *owned,
		    enum iso_label_src src);
void iso_label_clear(struct iso_node *node);
void iso_label_birth(struct iso_node *node, struct iso_node *parent,
		     struct inode *inode);

#endif /* _FS_ISOLVIEW_H */
