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
 * Each mount covers one subtree. The node table provides the base
 * namespace and captured metadata. EROFS supplies snapshot contents,
 * while the delta tree stores changes made in this view.
 */

#define ISOLVIEW_MAGIC		0x69736f6c	/* "isol", internal only */
#define ISOLVIEW_NAME_MAX	255
/* 增量 inode 号从采集值的 32 位范围之外开始分配。 */
#define ISO_INO_SYNTH_BASE	(1ULL << 32)

/* 节点生命周期独立于委托状态。绑定或解除委托时保留对象来源。 */
enum node_state {
	NODE_ABSENT = 0,	/* 尚未创建 */
	NODE_BASE,		/* 仅有基础快照 */
	NODE_DELTA,		/* 仅有增量对象 */
	NODE_BASE_DELTA,	/* 基础快照已绑定增量对象 */
	NODE_GONE,		/* 增量对象已删除，不回退到基础快照 */
};

/*
 * NONE 未绑定，LIVE 委托内容和权限，PERM 仅委托权限。
 * DEAD 缓存未找到底层对象的结果。ALIAS 按原始名称检查权限，
 * 内容和子目录查找使用视图内的规范节点。
 */
#define FWD_NONE	0
#define FWD_LIVE	1
#define FWD_PERM	2
#define FWD_DEAD	3
#define FWD_ALIAS	4

/* 视图标签由 iso_label_take 更新。扫描或重新绑定时不能用增量文件
 * 自身的 SELinux 标签覆盖视图标签。
 */
enum iso_label_src {
	ISO_LABEL_NONE = 0,	/* 无视图标签 */
	ISO_LABEL_T0,		/* 采集的标签优先于派生值 */
	ISO_LABEL_BIRTH,	/* 创建时继承父类型 */
	ISO_LABEL_LIVE,		/* 随委托源刷新 */
	ISO_LABEL_SET,		/* 显式 setxattr 可覆盖采集值 */
};

/*
 * FWD_LIVE 的委托操作及引用管理。增加操作时应同步检查标签和内容来源。
 *
 *   getattr        inode.c  vfs_getattr(&node->obj->fwd)
 *   lookup 族      namei.c  fwd_lookup(&parent->obj->fwd)
 *   rename         namei.c  fwd_lookup(op/np)
 *   iterate        namei.c  iterate_dir(real)
 *   dir release    namei.c  fput(private_data)
 *   open           file.c   dentry_open(&node->obj->fwd) -> private_data
 *   file release   file.c   fput(private_data)
 *   read_iter      file.c   private_data（open 持底层 file）
 *   write_iter     file.c   private_data（同上）
 *   get_link       inode.c  ri->i_op->get_link(rd, ri, done)
 *   read_folio     file.c   read_mapping_folio(底层 mapping)
 *   xattr get      xattr.c  node->obj->label，attach 时经
 *                          security_inode_getsecurity 取自底层 inode
 *   listxattr      xattr.c  同上（node->obj->label 非空即列）
 *
 * FWD_LIVE 从委托路径获取属性、内容和链接目标。genfscon 标签
 * 不一定存储在磁盘 xattr 中，绑定时通过安全接口获取。
 */

/* 路径边（link）前向声明：iso_object.home 回指规范链接 */
struct iso_node;
struct isolview_info;
struct mnt_namespace;

/* 同一对象的多个链接共享元数据、可变状态及目录内容。 */
struct iso_object {
	u64			ino;
	u64			nid;	/* EROFS content ID, independent of ino; 0 if absent */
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
	dev_t			dev;	/* mountinfo 设备号，无映射时取 M 行 */
	enum node_state		state;	/* 当前生命周期状态 */
	/* bind_lock 保护 delta_d、state 和 fwd 的同步更新。
	 * 读取时通过 delta_dget 或 fwd_get 取得引用，dput 和 path_put
	 * 可能睡眠，须在锁外执行。先取 VFS 目录锁，再取 bind_lock，
	 * 不与 tree_lock 嵌套。
	 */
	spinlock_t		bind_lock;
	struct dentry		*delta_d;	/* 持有引用的增量 dentry */
	char			*target;/* symlink target or NULL */
	char			*label;		/* 视图中的 SELinux 上下文 */
	u8			label_src;	/* ISO_LABEL_* 权威源 */
	struct inode		*inode;	/* current generation, under bind_lock */
	u32			inode_count; /* all generations, under tree_lock */
	u32			detached_children; /* pins the parent of open unlinks */
	bool			private_leaf; /* created here, never shared */
	bool			alias_exposed; /* borrowed outside the canonical dir lock */
	bool			detached; /* removed from rb tree, awaiting last inode */
	struct path		fwd;		/* 委托路径（dentry+mnt） */
	u8			fwd_state;	/* FWD_* */
	u8			casefold;	/* 0=unknown 1=no 2=yes（live IS_CASEFOLDED） */
	pid_t			fwd_pid;	/* 所属任务（创建时定，见 fwd_lookup） */
	struct rb_root		children;
	/* 按名称、tgid 和 start_time 区分任务的 inode，避免 PID 复用。 */
	bool			face_inst;
	u8			face_idx;
	pid_t			face_tgid;
	u64			face_start;
	/* nlinks 统计引用此对象的节点数，独立于采集的 st_nlink。
	 * home 指向规范链接，link 将对象接入所属实例的 objects 链表。
	 */
	u32			nlinks;
	struct iso_node		*home;
	union {
		struct list_head link;
		struct rcu_head rcu; /* only after removal from info->objects */
	};
	struct isolview_info	*info;
};

/* 每个目录项对应一个节点。相对路径由 iso_node_rel_dup 按需构造。
 * node != node->obj->home 表示该节点是别名。
 */
struct iso_node {
	struct rb_node		rb;	/* sibling linkage in parent */
	struct iso_node		*parent;
	char			*name;	/* unescaped single component */
	union {
		struct list_head link;
		struct rcu_head rcu; /* only after removal from info->nodes */
	};
	struct iso_object	*obj;
};

/* 仅匹配挂载范围根目录的直接子节点。 */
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

/* 只有 FWD_LIVE 委托内容。FWD_ALIAS 使用规范节点的内容和目录项。 */
static inline bool fwd_content_live(const struct iso_object *obj)
{
	return obj->fwd_state == FWD_LIVE;
}

static inline bool fwd_is_bound(const struct iso_object *obj)
{
	return obj->fwd.dentry != NULL;
}

/*
 * 分别检查快照名称与内容。unlink、rmdir、rename 和 link 在操作时
 * 检查目标名称；有采集内容的对象在权限检查阶段返回 -EROFS。
 * 无内容的快照目录仍允许通过增量层创建子项或修改属性。
 */
static inline bool t0_name_immutable(struct iso_node *node)
{
	return node->obj->state == NODE_BASE ||
	       node->obj->state == NODE_BASE_DELTA;
}

static inline bool t0_content_ro(struct iso_node *node)
{
	return node->obj->nid != 0;
}

/* i_private 保存共享对象。删除硬链接可能改变规范链接，
 * 需要节点时应读取当前的 obj->home。
 */
static inline struct iso_object *iso_inode_obj(const struct inode *inode)
{
	return inode->i_private;
}

static inline struct iso_node *iso_inode_node(const struct inode *inode)
{
	struct iso_object *obj = inode->i_private;

	return obj ? obj->home : NULL;
}


/* 从 mountinfo 获取挂载点、设备号和挂载 ID。 */
struct isolview_devent {
	dev_t		dev;
	char		*path;	/* unescaped mount point */
	int		mnt_id;	/* 采集的挂载 ID */
};

/* serve_list 的 I 行将文件名映射到采集节点。委托目录下的
 * mountinfo、mountstats 和 mounts 使用视图内的挂载信息。
 */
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
	/* 共享目录锁允许并发 lookup，fwd_lookup 插入节点时需用
	 * tree_lock 保护 children 红黑树和 nodes、objects 链表。
	 * 先取 VFS 目录锁，再取 tree_lock。可能睡眠的分配与引用释放
	 * 在锁外执行。单线程装载和无并发访问的卸载阶段无需持锁。
	 */
	spinlock_t		tree_lock;
	struct list_head	nodes;	/* 实例的全部节点 */
	struct list_head	objects;/* 实例的全部对象 */
	struct isolview_mnt	mnt;
	struct path		base_root;	/* EROFS 内容源。
						 * 持挂载引用（与 delta_root 同型），
						 * base 在本实例存活期内不可卸。 */
	struct path		statfs_root;	/* statfs 的底层路径：fill_super
						 * 期解析 scope 真路径（同 base_root
						 * 同型持引用）；解析失败 dentry=NULL，
						 * statfs 降级 M 行。 */
	char			*delta_abs;	/* Absolute path of delta
						 * dir (real fs, ovl-upper 形态) */
	char			*delta_root_str; /* 全路径键：delta_abs⊕scope 前缀 */
	struct path		delta_root;	/* 绑定解析根（fill_super 持有） */
	dev_t			anon_dev; /* get_anon_bdev value, restored at kill */
	char			*scope;	  /* unescaped, e.g. "/data" or "/" */
	char			*nodes_str;	/* mount opt: nodes= (.mnt.fixed) */
	char			*live_str;	/* mount opt: live= (delegate root) */
	char			*servelist_str;	/* mount opt: servelist= (NULL if off) */
	u8			casefold_default; /* 1=实例面恒归一（FUSE 标记） */
	struct mnt_namespace	*view_ns; /* Namespace this view was mounted
					 * into; gate accounting hold/drop.
					 * Pinned by the view entry. */
	atomic64_t		new_ino;  /* 合成 ino 序列（delta 新件） */
	const struct cred	*cred;	  /* 挂载者凭证：真文件操作用（ovl 同型） */
	struct path		live_root; /* 真 procfs 根（live= 选项，pid 树委托源） */
	struct file		*live_root_file; /* filp_open 钉住，move 后不受影响 */
	struct path		real_root; /* 真根引用（挂载期捕获）：base 件
					    * 真对照解析（配额归属转发） */
	const char		**serve_pats;	/* serve_list L 项（绝对路径前缀，装载完成后释放） */
	int			n_serve_pats;
	const char		**face_rels;	/* serve_list I 项（身份面规范树键，绝对路径） */
	int			n_face_rels;
	struct isolview_face	*faces;		/* serve_pass 建立映射：basename→规范节点 */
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
char *iso_rel_into(struct iso_node *node, const char *leaf, char *buf, size_t size);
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
void iso_obj_put_inode(struct iso_object *obj);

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

/* file.c: EROFS content delegation and delta I/O */
extern const struct address_space_operations isolview_a_ops;
int isolview_open(struct inode *inode, struct file *file);
int isolview_file_release(struct inode *inode, struct file *file);
int isolview_fsync(struct file *file, loff_t start, loff_t end, int datasync);
long isolview_fallocate(struct file *file, int mode, loff_t offset, loff_t len);
int isolview_quota_target(const struct path *path, struct path *target);
extern ssize_t isolview_read_iter(struct kiocb *iocb, struct iov_iter *to);
extern ssize_t isolview_write_iter(struct kiocb *iocb, struct iov_iter *from);
extern struct inode *erofs_iget(struct super_block *sb, u64 nid);

/* delta.c */
char *delta_path_dup(struct isolview_info *info, struct iso_node *node);
/* 读取绑定时在锁内取得引用，调用方用完后调用 dput 或 path_put。 */
struct dentry *delta_dget(struct iso_object *obj);
/* 优先使用打开时记录的绑定，使重命名后的 read 和 fstat 指向
 * 同一对象。没有记录时使用当前绑定。
 */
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
/* 标记 NODE_GONE 后保留 delta_d，供打开的文件描述符访问。
 * iso_obj_free 最终释放该引用。
 */
void node_kill(struct iso_node *node);

/* 实时委托或处于有效生命周期的节点可见。 */
static inline bool node_exists(struct iso_node *s)
{
	return s->obj->fwd_state == FWD_LIVE ||
	       (s->obj->state != NODE_ABSENT && s->obj->state != NODE_GONE);
}

/* 已删除的节点即使仍有绑定，也不能再次物化。 */
static inline bool delta_backed(struct iso_node *s)
{
	return s->obj->state == NODE_DELTA ||
	       s->obj->state == NODE_BASE_DELTA;
}

/* 刷新和委托可使用尚未释放的绑定，包括已删除但仍打开的对象。 */
static inline bool delta_bound(struct iso_node *s)
{
	return s->obj->delta_d != NULL;
}

/* 在锁内读取生命周期状态，与 delta_dget 使用同一把锁。 */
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

/* xattr.c：SELinux 标签管理 */
extern const struct xattr_handler *isolview_xattr_handlers[];
ssize_t isolview_listxattr(struct dentry *dentry, char *buf, size_t size);
void node_paint_live(struct iso_node *node, struct kstat *st);
void node_paint_attach(struct iso_node *node, struct inode *src,
		       struct kstat *st);
void node_paint_label(struct inode *inode, struct inode *dir,
		      struct iso_node *node, const struct qstr *name);
/* iso_label_take 接管 kmalloc 字符串，并按标签来源决定是否更新。 */
bool iso_label_take(struct iso_node *node, char *owned,
		    enum iso_label_src src);
void iso_label_clear(struct iso_node *node);
void iso_label_birth(struct iso_node *node, struct iso_node *parent,
		     struct inode *inode);

#endif /* _FS_ISOLVIEW_H */
