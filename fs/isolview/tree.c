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
#include <linux/statfs.h>
#include <linux/file.h>
#include <linux/magic.h>
#include <linux/moduleparam.h>
#include <linux/sysfs.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/string.h>
#include <linux/kstrtox.h>
#include <linux/stat.h>
#include <linux/sched/task.h>
#include <linux/cred.h>
#include <linux/dcache.h>
#include <linux/fs_struct.h>
#include <linux/mount.h>
#include <linux/isolation_table.h>
#include <linux/isolation.h>
#ifdef CONFIG_UNICODE
#include <linux/unicode.h>
#endif

#include "isolview.h"

/* ---------- per-CPU lock-order guards & dedicated slab caches ---------- */

#ifdef CONFIG_ISOLVIEW_DEBUG
DEFINE_PER_CPU(int, iso_tree_depth);
DEFINE_PER_CPU(int, iso_bind_depth);
#endif

static struct kmem_cache *iso_obj_cache;
static struct kmem_cache *iso_node_cache;
static atomic64_t iso_live_objects = ATOMIC64_INIT(0);
static atomic64_t iso_live_nodes = ATOMIC64_INIT(0);

static int iso_live_objects_get(char *buffer, const struct kernel_param *kp)
{
	return sysfs_emit(buffer, "%lld\n",
			  (long long)atomic64_read(&iso_live_objects));
}

static const struct kernel_param_ops iso_live_objects_ops = {
	.get = iso_live_objects_get,
};
module_param_cb(live_objects, &iso_live_objects_ops, NULL, 0444);

static int iso_live_nodes_get(char *buffer, const struct kernel_param *kp)
{
	return sysfs_emit(buffer, "%lld\n",
			  (long long)atomic64_read(&iso_live_nodes));
}

static const struct kernel_param_ops iso_live_nodes_ops = {
	.get = iso_live_nodes_get,
};
module_param_cb(live_nodes, &iso_live_nodes_ops, NULL, 0444);

int isolview_cache_init(void)
{
	iso_obj_cache = kmem_cache_create("isolview_obj",
					  sizeof(struct iso_object), 0,
					  SLAB_RECLAIM_ACCOUNT, NULL);
	if (!iso_obj_cache)
		return -ENOMEM;
	iso_node_cache = kmem_cache_create("isolview_node",
					   sizeof(struct iso_node), 0,
					   SLAB_RECLAIM_ACCOUNT, NULL);
	if (!iso_node_cache) {
		kmem_cache_destroy(iso_obj_cache);
		iso_obj_cache = NULL;
		return -ENOMEM;
	}
	return 0;
}

void isolview_cache_destroy(void)
{
	rcu_barrier();
	kmem_cache_destroy(iso_node_cache);
	kmem_cache_destroy(iso_obj_cache);
	iso_node_cache = NULL;
	iso_obj_cache = NULL;
}

static struct iso_object *iso_obj_alloc(void)
{
	struct iso_object *obj = kmem_cache_zalloc(iso_obj_cache, GFP_KERNEL);

	if (obj)
		atomic64_inc(&iso_live_objects);
	return obj;
}

static struct iso_node *iso_node_alloc_raw(void)
{
	struct iso_node *node = kmem_cache_zalloc(iso_node_cache, GFP_KERNEL);

	if (node)
		atomic64_inc(&iso_live_nodes);
	return node;
}

static void iso_obj_free_raw(struct iso_object *obj)
{
	if (!obj)
		return;
	atomic64_dec(&iso_live_objects);
	kmem_cache_free(iso_obj_cache, obj);
}

static void iso_node_free_raw(struct iso_node *node)
{
	if (!node)
		return;
	atomic64_dec(&iso_live_nodes);
	kmem_cache_free(iso_node_cache, node);
}

static void iso_obj_rcu_cb(struct rcu_head *head)
{
	struct iso_object *obj = container_of(head, struct iso_object, rcu);

	atomic64_dec(&iso_live_objects);
	kmem_cache_free(iso_obj_cache, obj);
}

static void iso_node_rcu_cb(struct rcu_head *head)
{
	struct iso_node *node = container_of(head, struct iso_node, rcu);

	atomic64_dec(&iso_live_nodes);
	kmem_cache_free(iso_node_cache, node);
}

static void iso_obj_free_rcu(struct iso_object *obj)
{
	call_rcu(&obj->rcu, iso_obj_rcu_cb);
}

static void iso_node_free_rcu(struct iso_node *node)
{
	call_rcu(&node->rcu, iso_node_rcu_cb);
}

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

/* Traverse under tree_lock except during serial load and teardown. */
/* Match the host's UTF-8 f2fs policy. Only casefolded directories
 * ignore Default_Ignorable characters such as U+200B. Compare names
 * with utf8_strncasecmp there and strcmp elsewhere. Lazy detection
 * via IS_CASEFOLDED on the live inode can sleep, so probe outside locks. */
static void iso_dir_probe_casefold(struct iso_node *dir)
{
	struct isolview_backend *be = iso_backend(dir);
	struct path lp;
	char *prel;

	if (dir->obj->casefold)
		return;
	/* Honor the explicit instance-wide FUSE setting. */
	if (be->casefold_default) {
		dir->obj->casefold = 2;
		return;
	}
	if (!be->live_root.dentry)
		goto inherit;
	prel = iso_node_rel_dup(dir);
	if (!prel)
		return;
	if (prel[0]) {
		if (vfs_path_lookup(be->live_root.dentry, be->live_root.mnt,
				    prel, 0, &lp)) {
			kfree(prel);
			goto inherit;
		}
	} else {
		lp.mnt = be->live_root.mnt;
		lp.dentry = be->live_root.dentry;
		mntget(lp.mnt);
		dget(lp.dentry);
	}
	kfree(prel);

	/* Automatically enable casefolding for FUSE as observed on the device. */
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
	return;

inherit:
	/* A delta-only directory inherits the parent's casefold policy. */
	if (dir != be->root && dir->parent)
		iso_dir_probe_casefold(dir->parent);
	if (dir != be->root && dir->parent && dir->parent->obj->casefold == 2)
		dir->obj->casefold = 2;
	else
		dir->obj->casefold = 1;
}

#ifdef CONFIG_UNICODE
static struct unicode_map *isolview_utf8;
static DEFINE_MUTEX(isolview_utf8_lock);

static struct unicode_map *isolview_get_utf8(void)
{
	mutex_lock(&isolview_utf8_lock);
	if (!isolview_utf8) {
		struct unicode_map *um = utf8_load(0x000C0100);	/* Unicode 12.1.0 */

		if (!IS_ERR(um))
			isolview_utf8 = um;
	}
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

/* Match f2fs collision rules after iso_node_find_raw misses an exact name.
 * In a casefolded directory, reject creation with -EEXIST if a live child
 * matches after folding case and ignoring Default_Ignorable characters.
 * Otherwise foo, Foo and a ZWSP-prefixed foo could become separate nodes.
 * Ignore GONE and ABSENT entries so their names can be reused.
 * Load the Unicode map before locking since utf8_load can sleep. Only
 * run utf8_strncasecmp under the lock shared with tree updates. */
struct iso_node *iso_name_collides(struct isolview_info *info,
			      struct iso_node *dir, const char *name)
{
	struct unicode_map *um;
	struct rb_node *n;

	if (dir->obj->casefold != 2)
		return NULL;
	um = iso_backend(dir)->live_root.mnt ?
		iso_backend(dir)->live_root.mnt->mnt_sb->s_encoding : NULL;
	if (!um)
		um = isolview_get_utf8();
	if (!um)
		return NULL;
	iso_tree_lock(info);
	for (n = rb_first(&dir->obj->children); n; n = rb_next(n)) {
		struct iso_node *s = rb_entry(n, struct iso_node, rb);

		if (s->obj->state == NODE_GONE || s->obj->state == NODE_ABSENT)
			continue;
		if (strcmp(name, s->name) != 0 &&
		    iso_name_cmp_map(um, name, s->name) == 0) {
			/* Alias callers can retain a raw pointer across sleeping I/O. */
			s->obj->alias_exposed = true;
			iso_tree_unlock(info);
			return s;
		}
	}
	iso_tree_unlock(info);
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

	/* Keep byte-exact names, including ZWSP variants, for permission
	 * checks. Leave normalization to the live filesystem. */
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
	struct isolview_info *info = iso_backend(dir)->info;
	struct iso_node *node;

	/* Probe outside the lock since this can sleep. */
	iso_dir_probe_casefold(dir);
	/* Directory aliases share their object's children. Parallel lookups
	 * under a shared directory lock can also modify the tree, so use
	 * the same lock for traversal, insertion and removal. */
	iso_tree_lock(info);
	node = iso_node_find_raw(dir, name);
	iso_tree_unlock(info);
	return node;
}

/*
 * Snapshot a relative path under tree_lock so rekey cannot change a
 * component while it is copied. Build backwards, allocating outside the
 * lock once for common paths. A supplied leaf is relative to node.
 */
char *iso_rel_into(struct iso_node *node, const char *leaf, char *buf, size_t size)
{
	struct isolview_info *info = iso_backend(node)->info;
	struct iso_node *it = node, *root = iso_backend(node)->root;
	const char *part = leaf;
	char *p;

	if (!size)
		return NULL;
	p = buf + size - 1;
	*p = '\0';
	iso_tree_lock(info);
	while (part || (it != root && it->parent)) {
		size_t len;

		if (!part) {
			part = it->name;
			it = it->parent;
		}
		len = strlen(part);
		if (len + (it != root && it->parent) > p - buf)
			break;
		p -= len;
		memcpy(p, part, len);
		if (it != root && it->parent)
			*--p = '/';
		part = NULL;
	}
	iso_tree_unlock(info);
	return part ? NULL : p;
}

static char *iso_rel_snapshot(struct iso_node *node, const char *leaf)
{
	size_t capacity = 128;

	for (;;) {
		char *buf, *p;

		buf = kmalloc(capacity, GFP_KERNEL);
		if (!buf)
			return NULL;
		p = iso_rel_into(node, leaf, buf, capacity);
		if (p) {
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

/* Caller holds tree_lock while unlinking the object. */
static void iso_obj_unchain(struct iso_object *obj)
{
	list_del(&obj->link);
}

/* Release outside tree_lock since path_put and dput can sleep.
 * Drop frees an object only at its last link, never while aliases remain. */
static void iso_obj_release(struct iso_object *obj)
{
	iso_might_sleep();
	/* A non-NULL dentry holds a reference. */
	if (obj->fwd.dentry)
		path_put(&obj->fwd);
	kfree(obj->target);
	kfree(obj->label);
	if (obj->delta_d)
		dput(obj->delta_d);
}

static void iso_obj_free(struct iso_object *obj)
{
	iso_obj_release(obj);
	iso_obj_free_raw(obj);
}

/* Only the unlink/overwrite path removes the rb entry, with the VFS
 * parent locked. Eviction may run on another CPU before node_kill()
 * returns. Publish detached only after the latter's last use.
 */
static bool iso_transient_reclaimable(struct iso_object *obj)
{
	struct iso_node *node = obj->home;

	return node && node->parent && obj->nlinks == 1 &&
	       !obj->detached_children && RB_EMPTY_ROOT(&obj->children) &&
	       READ_ONCE(obj->state) == NODE_ABSENT &&
	       (READ_ONCE(obj->fwd_state) == FWD_LIVE ||
		READ_ONCE(obj->fwd_pid) != 0) &&
	       !obj->baseline && !obj->face_inst &&
	       (!obj->pt_rule || obj->pt_depth > 0);
}

static void iso_finish_detach(struct iso_object *obj, bool last_name)
{
	struct isolview_info *info = obj->backend->info;
	struct iso_object *cur = obj, *tmp;
	LIST_HEAD(dead_objs);
	bool first = true;

	iso_tree_lock(info);
	for (;;) {
		struct iso_object *parent_obj = NULL;
		struct iso_node *node;
		bool was_detached;

		if (first) {
			first = false;
			if (last_name)
				cur->detached = true;
			else
				cur->inode_count--;
			if (cur->inode_count)
				break;
			was_detached = cur->detached;
			if (was_detached &&
			    (cur->detached_children ||
			     !RB_EMPTY_ROOT(&cur->children)))
				break;
			if (!was_detached && !iso_transient_reclaimable(cur))
				break;
		} else {
			if (cur->inode_count)
				break;
			was_detached = cur->detached;
			if (was_detached) {
				if (cur->detached_children ||
				    !RB_EMPTY_ROOT(&cur->children) ||
				    cur->nlinks != 1)
					break;
			} else if (!iso_transient_reclaimable(cur)) {
				break;
			}
		}

		node = cur->home;
		if (was_detached) {
			if (node->parent) {
				parent_obj = node->parent->obj;
				parent_obj->detached_children--;
			}
		} else if (node->parent && !RB_EMPTY_NODE(&node->rb)) {
			parent_obj = node->parent->obj;
			rb_erase(&node->rb, &parent_obj->children);
			RB_CLEAR_NODE(&node->rb);
		}
		list_del(&node->link);
		list_move_tail(&cur->link, &dead_objs);
		if (!parent_obj)
			break;
		cur = parent_obj;
	}
	iso_tree_unlock(info);

	list_for_each_entry_safe(cur, tmp, &dead_objs, link) {
		struct iso_node *node = cur->home;
		enum node_state st = READ_ONCE(cur->state);

		list_del(&cur->link);
		if (st == NODE_DELTA || st == NODE_BASE_DELTA) {
			WRITE_ONCE(cur->state, NODE_GONE);
			isolview_space_on_kill(info, cur->backend, st,
					       cur->blocks);
		}
		iso_obj_release(cur);
		kfree(node->name);
		iso_node_free_rcu(node);
		iso_obj_free_rcu(cur);
	}
}

/* Race-free acquire for transient FWD_LIVE nodes.  Returns a node with a
 * temporary lookup pin (inode_count++) so concurrent evict_inode cannot
 * reclaim it before isolview_iget() finishes.  Caller must drop the pin
 * via iso_obj_put_inode().
 */
struct iso_node *iso_transient_acquire(struct iso_node *parent,
				       const char *name,
				       struct path *real,
				       struct kstat *st,
				       const struct iso_pt_rule *rule,
				       u8 depth, bool readonly,
				       pid_t fwd_pid, u64 face_start)
{
	struct isolview_backend *be = iso_backend(parent);
	struct isolview_info *info = be->info;
	struct iso_node *reclaim = NULL;
	struct iso_node *fresh, *cur;
	struct rb_node **p, *q = NULL;

	iso_might_sleep();
	fresh = iso_node_alloc_raw();
	if (!fresh) {
		path_put(real);
		return NULL;
	}
	fresh->obj = iso_obj_alloc();
	if (!fresh->obj) {
		iso_node_free_raw(fresh);
		path_put(real);
		return NULL;
	}
	fresh->name = kstrdup(name, GFP_KERNEL);
	if (!fresh->name) {
		iso_obj_free_raw(fresh->obj);
		iso_node_free_raw(fresh);
		path_put(real);
		return NULL;
	}
	fresh->parent = parent;
	fresh->obj->dev = parent->obj->dev;
	fresh->obj->casefold = parent->obj->casefold;
	fresh->obj->children = RB_ROOT;
	fresh->obj->home = fresh;
	fresh->obj->nlinks = 1;
	fresh->obj->inode_count = 1;
	fresh->obj->backend = be;
	spin_lock_init(&fresh->obj->bind_lock);

	/* Fully initialize fresh before publishing it in the rb-tree so
	 * concurrent lookup/readdir never observe mode==0 or missing label. */
	node_paint_attach(fresh, real->dentry->d_inode, st);
	if (rule) {
		dev_t vdev = isolview_dev_for_node(info, fresh);

		if (vdev)
			fresh->obj->dev = vdev;
	}
	fresh->obj->fwd = *real;
	fresh->obj->fwd_state = FWD_LIVE;
	fresh->obj->live_readonly = readonly;
	fresh->obj->pt_rule = rule;
	fresh->obj->pt_depth = depth;
	fresh->obj->fwd_pid = fwd_pid;
	fresh->obj->face_start = face_start;

	iso_tree_lock(info);
	p = &parent->obj->children.rb_node;
	while (*p) {
		int cmp;

		q = *p;
		cur = rb_entry(q, struct iso_node, rb);
		cmp = strcmp(name, cur->name);
		if (cmp < 0) {
			p = &q->rb_left;
		} else if (cmp > 0) {
			p = &q->rb_right;
		} else {
			bool match = false;

			iso_bind_lock(cur->obj);
			if (cur->obj->state == NODE_ABSENT &&
			    cur->obj->fwd_state == FWD_LIVE &&
			    cur->obj->fwd.dentry == real->dentry &&
			    cur->obj->fwd.mnt == real->mnt)
				match = true;
			iso_bind_unlock(cur->obj);
			if (match) {
				cur->obj->inode_count++;
				iso_tree_unlock(info);
				iso_obj_release(fresh->obj);
				kfree(fresh->name);
				iso_obj_free_raw(fresh->obj);
				iso_node_free_raw(fresh);
				return cur;
			}
			/* Keep overrides, delta/tombstone entries, dyn nodes,
			 * pt roots / O-override ancestors, and multi-link nodes;
			 * allow live passthrough to shadow plain table NODE_BASE
			 * rows (e.g. /dev/null, /dev/binder, /apex/...) and replace
			 * stale transient NODE_ABSENT entries. */
			if (cur->obj->baseline ||
			    cur->obj->dyn_kind != ISO_DYN_NONE ||
			    cur->obj->face_inst ||
			    cur->obj->nlinks != 1 ||
			    READ_ONCE(cur->obj->state) == NODE_DELTA ||
			    READ_ONCE(cur->obj->state) == NODE_BASE_DELTA ||
			    READ_ONCE(cur->obj->state) == NODE_GONE ||
			    (cur->obj->pt_rule &&
			     (cur->obj->pt_depth == 0 ||
			      READ_ONCE(cur->obj->state) == NODE_BASE))) {
				cur->obj->inode_count++;
				iso_tree_unlock(info);
				iso_obj_release(fresh->obj);
				kfree(fresh->name);
				iso_obj_free_raw(fresh->obj);
				iso_node_free_raw(fresh);
				return cur;
			}
			rb_erase(&cur->rb, &parent->obj->children);
			RB_CLEAR_NODE(&cur->rb);
			if (READ_ONCE(cur->obj->state) == NODE_ABSENT) {
				cur->obj->detached = true;
				if (!cur->obj->inode_count &&
				    !cur->obj->detached_children &&
				    RB_EMPTY_ROOT(&cur->obj->children)) {
					list_del(&cur->link);
					iso_obj_unchain(cur->obj);
					reclaim = cur;
				} else {
					parent->obj->detached_children++;
				}
			}
			break;
		}
	}
	/* Recompute insertion slot if a stale entry was just erased. */
	p = &parent->obj->children.rb_node;
	q = NULL;
	while (*p) {
		int cmp;

		q = *p;
		cur = rb_entry(q, struct iso_node, rb);
		cmp = strcmp(name, cur->name);
		p = cmp < 0 ? &q->rb_left : &q->rb_right;
	}
	list_add_tail(&fresh->link, &info->nodes);
	list_add_tail(&fresh->obj->link, &info->objects);
	rb_link_node(&fresh->rb, q, p);
	rb_insert_color(&fresh->rb, &parent->obj->children);
	iso_tree_unlock(info);

	if (reclaim) {
		struct iso_object *robj = reclaim->obj;

		iso_obj_release(robj);
		kfree(reclaim->name);
		iso_node_free_rcu(reclaim);
		iso_obj_free_rcu(robj);
	}
	return fresh;
}

/* Race-free acquire for /proc/<pid> nodes. Returns a node with a temporary
 * lookup pin (inode_count++) so concurrent evict_inode cannot reclaim it
 * before isolview_iget() finishes. Caller must drop the pin via
 * iso_obj_put_inode(). On PID reuse, detach the old node cleanly. */
struct iso_node *iso_pid_acquire(struct iso_node *parent, const char *name,
				 u64 start_time)
{
	struct isolview_backend *be = iso_backend(parent);
	struct isolview_info *info = be->info;
	struct iso_node *reclaim = NULL;
	struct iso_node *fresh, *cur;
	struct rb_node **p, *q = NULL;

	iso_might_sleep();
	parent = parent->obj->home;
	fresh = iso_node_alloc_raw();
	if (!fresh)
		return NULL;
	fresh->obj = iso_obj_alloc();
	if (!fresh->obj) {
		iso_node_free_raw(fresh);
		return NULL;
	}
	fresh->name = kstrdup(name, GFP_KERNEL);
	if (!fresh->name) {
		iso_obj_free_raw(fresh->obj);
		iso_node_free_raw(fresh);
		return NULL;
	}
	fresh->parent = parent;
	fresh->obj->dev = parent->obj->dev;
	fresh->obj->casefold = parent->obj->casefold;
	fresh->obj->children = RB_ROOT;
	fresh->obj->home = fresh;
	fresh->obj->nlinks = 1;
	fresh->obj->inode_count = 1;
	fresh->obj->backend = be;
	spin_lock_init(&fresh->obj->bind_lock);

	iso_tree_lock(info);
	p = &parent->obj->children.rb_node;
	while (*p) {
		int cmp;

		q = *p;
		cur = rb_entry(q, struct iso_node, rb);
		cmp = strcmp(name, cur->name);
		if (cmp < 0) {
			p = &q->rb_left;
		} else if (cmp > 0) {
			p = &q->rb_right;
		} else {
			bool reused;

			iso_bind_lock(cur->obj);
			reused = cur->obj->fwd_pid &&
				 cur->obj->face_start != start_time;
			iso_bind_unlock(cur->obj);
			if (!reused) {
				cur->obj->inode_count++;
				iso_tree_unlock(info);
				kfree(fresh->name);
				iso_obj_free_raw(fresh->obj);
				iso_node_free_raw(fresh);
				return cur;
			}
			rb_erase(&cur->rb, &parent->obj->children);
			RB_CLEAR_NODE(&cur->rb);
			cur->obj->detached = true;
			if (!cur->obj->inode_count && cur->obj->nlinks == 1 &&
			    !cur->obj->detached_children &&
			    RB_EMPTY_ROOT(&cur->obj->children)) {
				list_del(&cur->link);
				iso_obj_unchain(cur->obj);
				reclaim = cur;
			} else {
				parent->obj->detached_children++;
			}
			break;
		}
	}
	p = &parent->obj->children.rb_node;
	q = NULL;
	while (*p) {
		int cmp;

		q = *p;
		cur = rb_entry(q, struct iso_node, rb);
		cmp = strcmp(name, cur->name);
		p = cmp < 0 ? &q->rb_left : &q->rb_right;
	}
	list_add_tail(&fresh->link, &info->nodes);
	list_add_tail(&fresh->obj->link, &info->objects);
	rb_link_node(&fresh->rb, q, p);
	rb_insert_color(&fresh->rb, &parent->obj->children);
	iso_tree_unlock(info);

	if (reclaim) {
		struct iso_object *robj = reclaim->obj;

		iso_obj_release(robj);
		kfree(reclaim->name);
		iso_node_free_rcu(reclaim);
		iso_obj_free_rcu(robj);
	}
	return fresh;
}

void iso_obj_put_inode(struct iso_object *obj)
{
	iso_finish_detach(obj, false);
}

static bool iso_private_leaf(struct iso_node *node)
{
	struct iso_object *obj = node->obj;
	struct iso_object *parent;

	if (!node->parent)
		return false;
	parent = node->parent->obj;

	return obj->private_leaf && !obj->alias_exposed &&
	       !parent->alias_exposed && parent->inode_count == 1 &&
	       parent->nlinks == 1 && obj->inode_count <= 1 &&
	       READ_ONCE(obj->state) == NODE_DELTA &&
	       READ_ONCE(obj->fwd_state) == FWD_NONE &&
	       S_ISREG(READ_ONCE(obj->mode)) && RB_EMPTY_ROOT(&obj->children) &&
	       !obj->detached_children;
}

/* Free just the node and name under tree_lock. kfree cannot sleep.
 * Drop unlinks the object under lock and frees it after unlocking.
 * Unmount walks the separate object list. */
static void iso_node_free(struct iso_node *node)
{
	list_del(&node->link);
	kfree(node->name);
	iso_node_free_raw(node);
}

static struct iso_node *iso_node_insert(struct isolview_backend *be,
					struct iso_node *parent, const char *name)
{
	struct isolview_info *info = be->info;
	struct rb_node **p, *q = NULL;
	struct iso_node *s, *node;

	/* Allocate before taking the spinlock to link the node. */
	node = iso_node_alloc_raw();
	if (!node)
		return NULL;
	node->obj = iso_obj_alloc();
	if (!node->obj) {
		iso_node_free_raw(node);
		return NULL;
	}
	node->name = kstrdup(name, GFP_KERNEL);
	if (!node->name) {
		iso_obj_free_raw(node->obj);
		iso_node_free_raw(node);
		return NULL;
	}
	node->parent = parent;
	node->obj->dev = parent ? parent->obj->dev : 0;	/* Inherit the parent device. */
	/* Inherit casefolding like an f2fs subdirectory. A failed first
	 * probe would otherwise cache a negative result permanently and
	 * disable folded-name collision checks across the new subtree. */
	if (parent && iso_backend(parent) == be)
		node->obj->casefold = parent->obj->casefold;
	node->obj->children = RB_ROOT;
	node->obj->home = node;
	node->obj->nlinks = 1;
	node->obj->backend = be;
	spin_lock_init(&node->obj->bind_lock);

	iso_tree_lock(info);
	if (parent) {
		p = &parent->obj->children.rb_node;
		while (*p) {
			int cmp;

			q = *p;
			s = rb_entry(q, struct iso_node, rb);
			cmp = strcmp(name, s->name);
			if (cmp < 0)
				p = &q->rb_left;
			else if (cmp > 0)
				p = &q->rb_right;
			else {
				iso_tree_unlock(info);
				/* Duplicate. Free the unlinked node. */
				kfree(node->name);
				iso_obj_free_raw(node->obj);
				iso_node_free_raw(node);
				return s;	/* already present */
			}
		}
	}
	list_add_tail(&node->link, &info->nodes);
	list_add_tail(&node->obj->link, &info->objects);
	if (parent) {
		rb_link_node(&node->rb, q, p);
		rb_insert_color(&node->rb, &parent->obj->children);
	} else {
		RB_CLEAR_NODE(&node->rb);
	}
	iso_tree_unlock(info);
	return node;
}

struct iso_node *iso_node_attach(struct iso_node *parent, const char *name)
{
	parent = parent->obj->home;
	return iso_node_insert(iso_backend(parent), parent, name);
}

struct iso_node *iso_node_alloc_detached(struct iso_node *parent)
{
	struct iso_node *node;

	parent = parent->obj->home;
	node = iso_node_insert(iso_backend(parent), NULL, "");
	if (!node)
		return NULL;
	node->obj->dev = parent->obj->dev;
	node->obj->casefold = parent->obj->casefold;
	node->obj->detached = true;
	return node;
}

/* Move this node to (np, new_name), keeping its inode as d_move does.
 * The caller must detach any existing target first. Allocate before
 * changing the tree so failure leaves it intact. Relative paths are
 * built lazily, so only the parent and name change. */
int iso_node_rekey(struct iso_node *node, struct iso_node *np,
		   const char *new_name)
{
	struct rb_node **p, *q = NULL;
	struct iso_node *s;
	struct isolview_info *info = iso_backend(node)->info;
	char *nname;

	np = np->obj->home;
	nname = kstrdup(new_name, GFP_KERNEL);	/* Allocate outside tree_lock. */
	if (!nname)
		return -ENOMEM;
	iso_tree_lock(info);
	if (iso_node_find_raw(np, new_name)) {
		iso_tree_unlock(info);
		kfree(nname);
		return -EEXIST;
	}
	rb_erase(&node->rb, &node->parent->obj->children);
	kfree(node->name);
	node->name = nname;
	if (node->parent != np)
		node->obj->private_leaf = false;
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
	iso_tree_unlock(info);
	return 0;
}

/* Detach a rename victim or roll back a partial insertion. Only free
 * an object immediately if it has no aliases, no remaining inodes of
 * any generation and no children. Retained nodes stay on the flat list
 * so unmount can reach them even after rb_erase. This also protects
 * open files and objects still shared by aliases. */
/* Centralize name removal and home transfer here.
 *   Other names remain: remove only this link and transfer home if needed.
 *   Last name with a live inode: retain the binding for open files.
 *   Last name without references or children: free the object.
 * keep_in_tree allows reuse of the last unlinked name. Rename replacement
 * and rollback remove it from the tree entirely. */
void iso_name_dead(struct iso_node *node, bool keep_in_tree)
{
	struct iso_object *obj = node->obj;
	struct isolview_info *info = obj->backend->info;
	bool free_obj = false;

	iso_tree_lock(info);
	if (node != obj->home || obj->nlinks > 1) {
		/* Another link still references this object. Remove only this name. */
		if (node == obj->home) {
			struct iso_node *it, *other = NULL;

			list_for_each_entry(it, &info->nodes, link) {
				if (it != node && it->obj == obj) {
					other = it;
					break;
				}
			}
			if (other)
				WRITE_ONCE(obj->home, other);
		}
		obj->nlinks--;
		if (node->parent && !RB_EMPTY_NODE(&node->rb)) {
			rb_erase(&node->rb, &node->parent->obj->children);
			RB_CLEAR_NODE(&node->rb);
		}
		list_del(&node->link);
		iso_tree_unlock(info);
		kfree(node->name);
		iso_node_free_rcu(node);
		return;
	}
	/* Private regular files have no base entry to mask. A new file
	 * with this name gets a distinct object even while old fds live.
	 */
	if (iso_private_leaf(node)) {
		if (node->parent && !RB_EMPTY_NODE(&node->rb)) {
			rb_erase(&node->rb, &node->parent->obj->children);
			RB_CLEAR_NODE(&node->rb);
		}
		node->parent->obj->detached_children++;
		iso_tree_unlock(info);
		node_kill(node);
		iso_finish_detach(obj, true);
		return;
	}
	obj->private_leaf = false;
	if (!obj->inode_count && !obj->detached_children &&
	    RB_EMPTY_ROOT(&obj->children)) {
		if (node->parent && !RB_EMPTY_NODE(&node->rb)) {
			rb_erase(&node->rb, &node->parent->obj->children);
			RB_CLEAR_NODE(&node->rb);
		}
		list_del(&node->link);
		iso_obj_unchain(obj);
		free_obj = true;
	} else if (READ_ONCE(obj->delta_d) || READ_ONCE(obj->state) == NODE_GONE) {
		/* Keep delta_d for open files after unlink. Mark the object
		 * GONE through node_kill so bind_lock protects the change. */
		if (!keep_in_tree && node->parent && !RB_EMPTY_NODE(&node->rb)) {
			rb_erase(&node->rb, &node->parent->obj->children);
			RB_CLEAR_NODE(&node->rb);
			/* Keep on info->nodes for unmount. */
		}
		iso_tree_unlock(info);
		node_kill(node);
		return;
	}
	iso_tree_unlock(info);
	if (free_obj) {
		enum node_state st = READ_ONCE(obj->state);

		if (st == NODE_DELTA || st == NODE_BASE_DELTA) {
			WRITE_ONCE(obj->state, NODE_GONE);
			isolview_space_on_kill(info, obj->backend, st,
					       obj->blocks);
		}
		iso_obj_release(obj);	/* Release outside the lock. This can sleep. */
		kfree(node->name);
		iso_node_free_rcu(node);
		iso_obj_free_rcu(obj);
	}
}

void iso_node_drop(struct iso_node *node)
{
	/* Rename replacement and rollback leave no name to revive. */
	iso_name_dead(node, false);
}

/* Create a runtime alias like a hard link. Insert a new node, discard
 * its empty object, share the target object and increment nlinks.
 * VFS ->link supplies a negative dentry. Use iso_make_alias at load time. */
struct iso_node *iso_node_alias(struct isolview_info *info,
				struct iso_node *parent, const char *name,
				struct iso_node *target)
{
	struct iso_node *node, *s;
	struct rb_node **p, *q = NULL;

	parent = parent->obj->home;
	target = target->obj->home;
	node = iso_node_alloc_raw();
	if (!node)
		return NULL;
	node->name = kstrdup(name, GFP_KERNEL);
	if (!node->name) {
		iso_node_free_raw(node);
		return NULL;
	}
	node->parent = parent;

	iso_tree_lock(info);
	p = &parent->obj->children.rb_node;
	while (*p) {
		int cmp;

		q = *p;
		s = rb_entry(q, struct iso_node, rb);
		cmp = strcmp(name, s->name);
		if (cmp < 0)
			p = &q->rb_left;
		else if (cmp > 0)
			p = &q->rb_right;
		else {
			struct iso_node *ret_node =
				(s->obj == target->obj) ? s : NULL;

			iso_tree_unlock(info);
			kfree(node->name);
			iso_node_free_raw(node);
			return ret_node;
		}
	}
	node->obj = target->obj;
	node->obj->private_leaf = false;
	node->obj->nlinks++;
	list_add_tail(&node->link, &info->nodes);
	rb_link_node(&node->rb, q, p);
	rb_insert_color(&node->rb, &parent->obj->children);
	iso_tree_unlock(info);
	return node;
}

/* Add (parent, name) as another path to target. Both links share the
 * same children, inode, delta_d, label and forwarding state. The home
 * link is node == obj->home. Dropping an alias removes just its name.
 * Both names observe the same object lifetime, though rmdir on a real
 * mount point returns EBUSY before this matters. Only call this for
 * new names. iso_install_data_aliases skips existing entries so we
 * never replace an existing object's identity. */
static struct iso_node *iso_make_alias(struct iso_node *parent, const char *name,
				       struct iso_node *target)
{
	struct iso_node *node = iso_node_find_raw(parent, name);

	if (!node) {
		node = iso_node_insert(iso_backend(parent), parent, name);
		if (!node)
			return NULL;
	}
	target = target->obj->home;
	if (node->obj != target->obj) {
		/* Replace the new empty object with the shared one. Unlink
		 * it even during single-threaded load when no lock is needed. */
		iso_obj_unchain(node->obj);
		iso_obj_free(node->obj);
		node->obj = target->obj;
		node->obj->nlinks++;
	}
	return node;
}

/* Strip the scope prefix and look up each component with find_raw.
 * Return NULL on a miss without creating intermediate nodes. */
struct iso_node *iso_find_abs(struct iso_node *root, const char *scope,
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

/* Android bind mounts expose the same inode at /data/user/0 and
 * /data/data. iso_parse_e already merged both paths into one tree.
 * Add a link to /data/data without changing the identity of /data/user.
 * Skip the alias if either node is absent. Never synthesize /data/user. */
static int iso_install_data_aliases(struct isolview_info *info)
{
	struct iso_node *root = info->root;
	struct iso_node *data, *user, *zero;

	data = iso_find_abs(root, iso_primary(info)->scope, "/data/data");
	user = iso_find_abs(root, iso_primary(info)->scope, "/data/user");
	if (!data || !user)
		return 0;

	zero = iso_node_find_raw(user, "0");
	if (zero)
		return 0;	/* captured row wins; never repaint it */
	zero = iso_make_alias(user, "0", data);
	if (!zero)
		return -ENOMEM;
	return 0;
}

void isolview_tree_free(struct isolview_info *info)
{
	struct iso_node *node, *nnode;
	struct iso_object *obj, *nobj;

	/* Walk the node and object lists separately. Recursing through shared
	 * children could free them twice and miss detached nodes. put_super
	 * runs without concurrent users, but still unlink each entry so a
	 * second call to tree_free cannot follow a stale list head. */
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
	struct isolview_backend *backend;
	u64 ino, size, blocks, attr, amask, rdev, nid;
	u32 mode, uid, gid, nlink, mask;
	u32 atn, mtn, ctn, btn;
	long long ats, mts, cts, bts;
	char t;
	char *path;	/* unescaped */
	char *target;	/* unescaped or NULL */
	char *label;	/* u:object_r:...:s0 or NULL */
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

/* ---------- Map devices by mount ----------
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
/* Published only after both parsers succeed. A named view keeps the
 * same inputs until the last mount goes away, including failed fills.
 */
struct isolview_override {
	char *scope;
	char *target;
	char *data;
	size_t len;
};

struct isolview_snapshot {
	refcount_t users;
	char *mntinfo;
	char *servelist;
	char *mntinfo_text;
	size_t mntinfo_len;
	char *mounts_text;
	size_t mounts_len;
	char *mountstats_text;
	size_t mountstats_len;
	struct isolview_devent *devmap;
	int ndevmap;
	const char **serve_pats;
	int n_serve_pats;
	const char **face_rels;
	int n_face_rels;
	struct isolview_override *overrides;
	int n_overrides;
};

static int devmap_add(struct isolview_snapshot *snap, dev_t dev, const char *esc,
		      int mnt_id, bool readonly)
{
	struct isolview_devent *e;
	char *path;
	int i;

	path = iso_unescape(esc, strlen(esc));
	if (!path)
		return -ENOMEM;

	/* mount stacking: a later entry for the same mount point wins */
	for (i = 0; i < snap->ndevmap; i++) {
		if (!strcmp(snap->devmap[i].path, path)) {
			snap->devmap[i].dev = dev;
			snap->devmap[i].mnt_id = mnt_id;
			snap->devmap[i].readonly = readonly;
			kfree(path);
			return 0;
		}
	}

	e = krealloc_array(snap->devmap, snap->ndevmap + 1, sizeof(*e),
			   GFP_KERNEL);
	if (!e) {
		kfree(path);
		return -ENOMEM;
	}
	snap->devmap = e;
	snap->devmap[snap->ndevmap].dev = dev;
	snap->devmap[snap->ndevmap].path = path;
	snap->devmap[snap->ndevmap].mnt_id = mnt_id;
	snap->devmap[snap->ndevmap].readonly = readonly;
	snap->ndevmap++;
	return 0;
}

static bool iso_opt_contains(const char *opts, const char *tok, size_t tlen)
{
	const char *p = opts;

	while (*p) {
		const char *c = strchr(p, ',');
		size_t n = c ? (size_t)(c - p) : strlen(p);

		if (n == tlen && !strncmp(p, tok, n))
			return true;
		if (!c)
			break;
		p = c + 1;
	}
	return false;
}

static int iso_mounts_append(char **mbuf, size_t *mlen, size_t *mcap,
			     const char *src, size_t slen)
{
	if (*mlen + slen > *mcap) {
		size_t ncap = max(*mcap * 2, *mlen + slen + 256);
		char *nbuf = kvrealloc(*mbuf, *mcap, ncap, GFP_KERNEL);

		if (!nbuf)
			return -ENOMEM;
		*mbuf = nbuf;
		*mcap = ncap;
	}
	memcpy(*mbuf + *mlen, src, slen);
	*mlen += slen;
	return 0;
}

/* Derive a /proc/mounts line directly from the parsed mountinfo fields so
 * devmap, /proc/self/mountinfo, and /proc/self/mounts share one source.
 */
static int iso_mounts_emit_line(char **mbuf, size_t *mlen, size_t *mcap,
				const char *source, const char *mp,
				const char *fstype, const char *mopts,
				const char *sopts)
{
	bool has_rw = iso_opt_contains(mopts, "ro", 2) ||
		      iso_opt_contains(mopts, "rw", 2);
	const char *p = sopts;
	int ret;

	ret = iso_mounts_append(mbuf, mlen, mcap, source, strlen(source));
	if (ret)
		return ret;
	ret = iso_mounts_append(mbuf, mlen, mcap, " ", 1);
	if (ret)
		return ret;
	ret = iso_mounts_append(mbuf, mlen, mcap, mp, strlen(mp));
	if (ret)
		return ret;
	ret = iso_mounts_append(mbuf, mlen, mcap, " ", 1);
	if (ret)
		return ret;
	ret = iso_mounts_append(mbuf, mlen, mcap, fstype, strlen(fstype));
	if (ret)
		return ret;
	ret = iso_mounts_append(mbuf, mlen, mcap, " ", 1);
	if (ret)
		return ret;
	ret = iso_mounts_append(mbuf, mlen, mcap, mopts, strlen(mopts));
	if (ret)
		return ret;
	while (*p) {
		const char *c = strchr(p, ',');
		size_t n = c ? (size_t)(c - p) : strlen(p);
		bool is_rw = n == 2 && (!strncmp(p, "ro", 2) || !strncmp(p, "rw", 2));

		if (n && !(has_rw && is_rw) && !iso_opt_contains(mopts, p, n)) {
			ret = iso_mounts_append(mbuf, mlen, mcap, ",", 1);
			if (ret)
				return ret;
			ret = iso_mounts_append(mbuf, mlen, mcap, p, n);
			if (ret)
				return ret;
		}
		if (!c)
			break;
		p = c + 1;
	}
	return iso_mounts_append(mbuf, mlen, mcap, " 0 0\n", 5);
}

/* Use the escaped mountinfo fields verbatim. Filesystem-specific
 * show_stats counters are not available in a mountinfo snapshot.
 */
static int iso_mountstats_emit_line(struct isolview_snapshot *snap, size_t *cap,
				    const char *source, const char *mp,
				    const char *fstype)
{
	char *line;
	int ret;

	line = kasprintf(GFP_KERNEL, "device %s mounted on %s with fstype %s\n",
			 source, mp, fstype);
	if (!line)
		return -ENOMEM;
	ret = iso_mounts_append(&snap->mountstats_text, &snap->mountstats_len,
				cap, line, strlen(line));
	kfree(line);
	return ret;
}

static int isolview_devmap_load(struct isolview_snapshot *snap, const char *path)
{
	struct file *f;
	loff_t size, ppos = 0;
	char *buf, *p, *nl;
	char *mbuf = NULL;
	size_t mlen = 0, mcap = 0, stats_cap = 0;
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
		if (!r) {
			ret = -EIO;
			goto out;
		}
	}
	buf[size] = '\0';
	fput(f);
	f = NULL;

	/* The parser modifies delimiters. Keep the same snapshot for reads
	 * instead of reopening a path that may now name another file.
	 */
	snap->mntinfo_text = kvmalloc(size, GFP_KERNEL);
	if (!snap->mntinfo_text) {
		ret = -ENOMEM;
		goto out;
	}
	memcpy(snap->mntinfo_text, buf, size);
	snap->mntinfo_len = size;

	p = buf;
	while (*p) {
		char *cur, *t, *colon, *mp, *idt, *mopts;
		char *fstype = NULL, *source = NULL, *sopts = NULL;
		unsigned int maj, mino;

		nl = strchr(p, '\n');
		if (nl)
			*nl = '\0';

		/* The first six mountinfo fields precede all optional fields:
		 * 0=mount_id 1=parent 2=maj:min 3=root 4=mount_point 5=mount_opts */
		cur = p;
		mp = NULL;
		colon = NULL;
		idt = NULL;
		mopts = NULL;
		for (i = 0; i < 6; i++) {
			t = iso_tok(&cur);
			if (!t)
				break;
			if (i == 0)
				idt = t;
			else if (i == 2)
				colon = t;
			else if (i == 4)
				mp = t;
			else if (i == 5)
				mopts = t;
		}
		while ((t = iso_tok(&cur)) != NULL) {
			if (!strcmp(t, "-")) {
				fstype = iso_tok(&cur);
				source = iso_tok(&cur);
				sopts = iso_tok(&cur);
				break;
			}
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
					ret = devmap_add(snap, MKDEV(maj, mino),
							 mp, mid,
							 mopts ? iso_opt_contains(mopts, "ro", 2) : false);
			}
		}
		if (!ret && mp && mopts && fstype && source && sopts) {
			ret = iso_mounts_emit_line(&mbuf, &mlen, &mcap,
						   source, mp, fstype,
						   mopts, sopts);
			if (!ret)
				ret = iso_mountstats_emit_line(snap, &stats_cap,
							       source, mp, fstype);
		}
		if (ret)
			goto out;
		if (!nl)
			break;
		p = nl + 1;
	}
	if (mlen) {
		snap->mounts_text = mbuf;
		snap->mounts_len = mlen;
		mbuf = NULL;
	}

	/* Sort by descending path length for longest-prefix matching. */
	for (i = 1; i < snap->ndevmap; i++) {
		struct isolview_devent key = snap->devmap[i];
		int j = i - 1;

		while (j >= 0 && strlen(snap->devmap[j].path) <
			       strlen(key.path)) {
			snap->devmap[j + 1] = snap->devmap[j];
			j--;
		}
		snap->devmap[j + 1] = key;
	}

out:
	if (f)
		fput(f);
	kvfree(mbuf);
	kvfree(buf);
	return ret;
}

static const struct isolview_devent *
isolview_devmap_find(const struct isolview_snapshot *snap, const char *path,
		     bool *is_root)
{
	int i;

	if (!snap || !path || path[0] != '/')
		return NULL;
	for (i = 0; i < snap->ndevmap; i++) {
		const struct isolview_devent *entry = &snap->devmap[i];
		const char *mp = entry->path;
		size_t len = strlen(mp);

		if (len == 1 && mp[0] == '/') {
			if (is_root)
				*is_root = (path[1] == '\0');
			return entry;
		}
		if (!strncmp(path, mp, len) && (!path[len] || path[len] == '/')) {
			if (is_root)
				*is_root = (path[len] == '\0');
			return entry;
		}
	}
	return NULL;
}

static dev_t isolview_dev_of(struct isolview_backend *be, const char *path)
{
	const struct isolview_devent *entry;

	entry = isolview_devmap_find(be->info->snapshot, path, NULL);
	if (entry)
		return entry->dev;
	return MKDEV(be->mnt.dev_major, be->mnt.dev_minor);
}

dev_t isolview_dev_for_abs(struct isolview_info *info, const char *path)
{
	const struct isolview_devent *entry;

	if (!info || !info->snapshot)
		return 0;
	entry = isolview_devmap_find(info->snapshot, path, NULL);
	return entry ? entry->dev : 0;
}

dev_t isolview_dev_for_node(struct isolview_info *info, struct iso_node *node)
{
	char *buf, *p;
	struct iso_node *cur;
	dev_t dev = 0;

	if (!info || !info->snapshot || !node)
		return 0;
	buf = __getname();
	if (!buf)
		return 0;
	p = buf + PATH_MAX - 1;
	*p = '\0';
	iso_tree_lock(info);
	for (cur = node; cur && cur->parent; cur = cur->parent) {
		size_t nlen = strlen(cur->name);

		if ((size_t)(p - buf) < nlen + 1) {
			iso_tree_unlock(info);
			__putname(buf);
			return 0;
		}
		p -= nlen;
		memcpy(p, cur->name, nlen);
		*--p = '/';
	}
	iso_tree_unlock(info);
	if (!*p)
		*--p = '/';
	dev = isolview_dev_for_abs(info, p);
	__putname(buf);
	return dev;
}

/* Unified mount-identity lookup for isolated views (single source: devmap).
 * Returns virtual mnt_id (>= 0) on hit, or -1 for host / non-view paths.
 */
int isolview_path_mnt_id(const struct path *path, bool *is_root)
{
	struct isolview_info *info = NULL;
	const struct isolview_devent *entry;
	struct path root = {};
	char *buf, *p;
	size_t plen;
	bool deleted = false;
	int ret = -1;

	if (!current->isol_view_ns || !path || !path->dentry || !path->mnt ||
	    !path->mnt->mnt_sb)
		return -1;
	if (isolation_current_data_mount(path->mnt))
		return -1;
	if (path->mnt->mnt_sb->s_magic == ISOLVIEW_MAGIC) {
		info = path->mnt->mnt_sb->s_fs_info;
	} else if (current->fs) {
		get_fs_root(current->fs, &root);
		if (root.mnt && root.mnt->mnt_sb &&
		    root.mnt->mnt_sb->s_magic == ISOLVIEW_MAGIC)
			info = root.mnt->mnt_sb->s_fs_info;
	}
	if (!info || !info->snapshot || !info->snapshot->ndevmap)
		goto out_put_root;

	buf = __getname();
	if (!buf)
		goto out_put_root;
	p = d_path(path, buf, PATH_MAX);
	if (IS_ERR(p) || p[0] != '/')
		goto out;
	plen = strlen(p);
	if (plen > 10 && !memcmp(p + plen - 10, " (deleted)", 10)) {
		p[plen - 10] = '\0';
		deleted = true;
	}
	entry = isolview_devmap_find(info->snapshot, p, is_root);
	if (entry && entry->mnt_id >= 0) {
		if (deleted && is_root)
			*is_root = false;
		ret = entry->mnt_id;
	}
out:
	__putname(buf);
out_put_root:
	if (root.mnt)
		path_put(&root);
	return ret;
}
EXPORT_SYMBOL_GPL(isolview_path_mnt_id);

bool isolview_node_mnt_ro(struct isolview_info *info, struct iso_node *node)
{
	char *buf, *p;
	struct iso_node *cur;
	const struct isolview_devent *entry;
	bool ro = true;

	if (!info || !info->snapshot || !info->snapshot->ndevmap || !node)
		return true;
	if (!node->parent && node->obj && node->obj->backend &&
	    node->obj->backend->scope) {
		entry = isolview_devmap_find(info->snapshot,
					     node->obj->backend->scope, NULL);
		return entry ? entry->readonly : true;
	}
	buf = __getname();
	if (!buf)
		return true;
	p = buf + PATH_MAX - 1;
	*p = '\0';
	iso_tree_lock(info);
	for (cur = node; cur && cur->parent; cur = cur->parent) {
		size_t nlen = strlen(cur->name);

		if ((size_t)(p - buf) < nlen + 1) {
			iso_tree_unlock(info);
			goto out;
		}
		p -= nlen;
		memcpy(p, cur->name, nlen);
		*--p = '/';
	}
	iso_tree_unlock(info);
	if (!*p)
		*--p = '/';
	entry = isolview_devmap_find(info->snapshot, p, NULL);
	if (entry)
		ro = entry->readonly;
out:
	__putname(buf);
	return ro;
}

bool isolview_hide_sibling_app(const struct path *path)
{
	char *buf, *p;
	bool hide = false;

	if (!path || !path->dentry || !path->mnt)
		return false;
	buf = __getname();
	if (!buf)
		return false;
	p = d_path(path, buf, PATH_MAX);
	if (!IS_ERR(p)) {
		if ((!strncmp(p, "/data/user/0/", 13) && p[13] != '\0') ||
		    (!strncmp(p, "/data/data/", 11) && p[11] != '\0'))
			hide = true;
	}
	__putname(buf);
	return hide;
}
EXPORT_SYMBOL_GPL(isolview_hide_sibling_app);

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

/* Only resolve absolute paths while importing a table. Match whole
 * components: /system must never claim /system_ext. Lookups and new
 * names inherit the stored binding instead of scanning the regions.
 */
struct isolview_backend *
iso_backend_for_path(struct isolview_info *info, const char *path)
{
	struct isolview_backend *best = NULL;
	unsigned int i;

	if (*path != '/')
		return NULL;
	for (i = 0; i < info->nr_backends; i++) {
		struct isolview_backend *be = &info->backends[i];
		size_t len = be->scope_len;

		if (best && len <= best->scope_len)
			continue;
		if (len == 1 || (!strncmp(path, be->scope, len) &&
				 (!path[len] || path[len] == '/')))
			best = be;
	}
	return best;
}

/* returns 0 (row parsed), 1 (skip: outside scope), negative (error).
 * @esc is a caller-owned 4096B scratch (kmalloc(4096) in tree_load;
 * 4K buffers stay off the stack: FRAME_WARN).  Row versions: v1 (no
 * blocks/nid), v2 (+blocks), v3 (+nid = EROFS content ID, stored
 * explicitly because mkfs can assign a different ID from the source ino). */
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
	/* Determine type from mode & S_IFMT, never the textual type column.
	 * Accept REG, DIR, LNK, CHR and BLK, plus SOCK and FIFO for faithful
	 * stat results on transient snapshot entries. Opening the latter two
	 * returns -ENXIO via isolview_special_open. Reject zero mode and
	 * unknown types so corrupt rows fail explicitly. */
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

	/* Fold /data/user/0 into /data/data before path resolution. The two
	 * bind paths refer to the same inode and must share one subtree even
	 * when captured separately. iso_install_data_aliases adds the second
	 * link after loading the canonical tree. */
	if (!strncmp(r->path, "/data/user/0", 12) &&
	    (r->path[12] == '\0' || r->path[12] == '/')) {
		char *canon = kasprintf(GFP_KERNEL, "/data/data%s",
					r->path + 12);

		if (!canon) {
			kfree(r->path);
			r->path = NULL;
			return -ENOMEM;
		}
		kfree(r->path);
		r->path = canon;
	}

	/* Optional u: label between rdev and target. */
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

	/* Parse the target only if mode identifies a symlink. A stray
	 * type letter 'l' must not supply a target for another file type. */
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

	/* Ignore rows outside this mount, as for legacy mixed-scope tables. */
	if (iso_primary(info)->scope_len == 1 && r->path[0] != '/')
		return -EINVAL;
	r->backend = iso_backend_for_path(info, r->path);
	return r->backend ? 0 : 1;
}

/* resolve the node for a row path under the scope root.  Intermediates
 * must already have rows. Skip paths with missing ancestors since
 * only the final component may be created. */
static struct iso_node *iso_resolve(struct isolview_backend *be,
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
			cur = iso_node_insert(be, cur, seg);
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
static void iso_paint(struct iso_node *node, struct iso_row *r)
{
	node->obj->dev = isolview_dev_of(r->backend, r->path);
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
	/* Captured attribute bit 30 is FS_CASEFOLD_FL on f2fs. */
	if (r->attr & (1ULL << 30))
		node->obj->casefold = 2;
	node->obj->rdev_major = r->rdev >> 20;
	node->obj->rdev_minor = r->rdev & 0xfffff;
	kfree(node->obj->target);
	node->obj->target = r->target;
	r->target = NULL;
	/* iso_label_take owns the captured label and freezes its source. */
	iso_label_take(node, r->label, ISO_LABEL_T0);
	r->label = NULL;
}

/* ---------- load ---------- */

static int iso_load_region(struct isolview_backend *be)
{
	struct isolview_info *info = be->info;
	const char *path = be->nodes_str;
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
		if (!n) {
			ret = -EIO;
			goto out;
		}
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
			ret = iso_parse_m(&be->mnt, rest);
			if (ret)
				goto out;
			have_m = true;
		} else if (*p == ISOL_ROW_ENTRY) {
			struct iso_row r;
			struct iso_node *node;

			if (!p[1]) {
				ret = -EINVAL;
				goto out;
			}
			ret = iso_parse_e(info, p + 2, ver, &r, esc);
			/* A dedicated table owns the entire subtree, including
			 * its root. Never fall back to stale entries in the root table.
			 */
			if (ret > 0 || (!ret && r.backend != be)) {
				if (be != iso_primary(info)) {
					iso_row_release(&r);
					ret = -EINVAL;
					goto out;
				}
				iso_row_release(&r);
				ret = 0;
				goto next;
			}
			if (ret) {
				iso_row_release(&r);
				goto out;
			}
			if (!have_root) {
				if (strcmp(r.path, be->scope) ||
				    (info->nr_backends > 1 && !S_ISDIR(r.mode))) {
					pr_err("isolview: first row: %s != scope: %s\n",
					       r.path, be->scope);
					iso_row_release(&r);
					ret = -EINVAL;
					goto out;
				}
				if (be == iso_primary(info)) {
					be->root = iso_node_insert(be, NULL, "");
					info->root = be->root;
				} else {
					be->root = iso_node_insert(be, info->root,
								   be->scope + 1);
				}
				if (!be->root) {
					iso_row_release(&r);
					ret = -ENOMEM;
					goto out;
				}
				have_root = true;
				iso_paint(be->root, &r);
			} else {
				node = iso_resolve(be, be->root, r.path, be->scope);
				if (IS_ERR(node)) {
					ret = PTR_ERR(node);
					iso_row_release(&r);
					goto out;
				}
				iso_paint(node, &r);
			}
			iso_row_release(&r);
		}
next:
		if (!nl)
			break;
		p = nl + 1;
	}

	if (!have_m) {
		pr_err("isolview: no M row: %s\n", path);
		ret = -EINVAL;
	} else if (!have_root) {
		pr_err("isolview: no scope root row: %s\n", be->scope);
		ret = -EINVAL;
	}
out:
	if (f)
		fput(f);
	kvfree(buf);
	kfree(esc);
	return ret;
}

int isolview_tree_load(struct isolview_info *info)
{
	unsigned int i;
	int ret;

	for (i = 0; i < info->nr_backends; i++) {
		struct isolview_backend *be = &info->backends[i];

		ret = iso_load_region(be);
		if (ret)
			return ret;
	}
	return iso_install_data_aliases(info);
}


/* The built-in list authorizes individual files, never directory discovery.
 * Tag the object even if the same path is also listed in an L row.
 */
static int iso_register_live_readonly(struct isolview_info *info)
{
	static const char * const paths[] = {
		"/proc/uptime", "/proc/stat", "/proc/loadavg",
		"/sys/devices/system/cpu/online",
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(paths); i++) {
		const char *path = paths[i];
		struct isolview_backend *be = iso_backend_for_path(info, path);
		struct iso_node *node;
		int ret;

		if (!be || (strcmp(be->scope, "/proc") && strcmp(be->scope, "/sys")))
			continue;
		node = iso_find_abs(be->root, be->scope, path);
		if (!node || !S_ISREG(node->obj->mode))
			continue;
		node->obj->live_readonly = true;
		if (!be->live_root.dentry || node->obj->nid)
			continue;
		ret = fwd_bind_live(node);
		if (ret == -ENOENT)
			continue;
		if (ret)
			return ret;
		if (!S_ISREG(d_inode(node->obj->fwd.dentry)->i_mode))
			return -EINVAL;
		node->obj->fwd_state = FWD_LIVE;
	}
	return 0;
}

/* An O row for a direct /proc/self child installs its own face. */
static bool iso_face_override(const struct isolview_snapshot *snap,
			      const char *path)
{
	int i;

	if (strncmp(path, "/proc/self/", 11) || !path[11] || strchr(path + 11, '/'))
		return false;
	for (i = 0; i < snap->n_overrides; i++) {
		const struct isolview_override *ov = &snap->overrides[i];

		if (!strcmp(ov->scope, "/proc") && !strcmp(ov->target, path))
			return true;
	}
	return false;
}

/* Process serve_list L rows once after loading the tree. Create missing
 * leaves only under existing ancestors. Bind the real path, obtain its
 * SID label if no captured root label exists and mark it FWD_LIVE.
 * try_fwd propagates forwarding to descendants. */
int isolview_serve_pass(struct isolview_info *info)
{
	const struct isolview_snapshot *snap = info->snapshot;
	int i, ret;

	for (i = 0; i < snap->n_serve_pats; i++) {
		const char *path = snap->serve_pats[i];
		struct isolview_backend *be = iso_backend_for_path(info, path);
		struct iso_node *cur, *node;
		char *buf, *seg, *next;
		size_t sl;
		bool ok;

		if (!be)
			continue;
		cur = be->root;
		sl = be->scope_len;
		if (!strcmp(be->scope, "/"))
			buf = kstrdup(path + 1, GFP_KERNEL);
		else if (!strncmp(path, be->scope, sl) && path[sl] == '/')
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
					/* Never invent missing parents. */
					pr_err("isolview: serve mid-miss: %s\n", path);
					ok = false;
					break;
				}
				node = iso_node_insert(iso_backend(cur), cur, seg);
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
			continue;	/* Skip paths with missing parents. */
		if (!fwd_bind_live(cur)) {
			struct kstat st;

			if (!vfs_getattr(&cur->obj->fwd, &st,
					 STATX_BASIC_STATS | STATX_BTIME, 0))
				node_paint_live(cur, &st);
			node_paint_label_live(cur, cur->obj->fwd.dentry->d_inode);
			cur->obj->fwd_state = FWD_LIVE;
		}
	}

	ret = iso_register_live_readonly(info);
	if (ret)
		return ret;

	/* For I rows, map the basename to a canonical node for lookup.
	 * Require an existing E row at the tree key. */
	if (snap->n_face_rels) {
		info->faces = kcalloc(snap->n_face_rels,
				      sizeof(*info->faces), GFP_KERNEL);
		if (!info->faces)
			return -ENOMEM;
		for (i = 0; i < snap->n_face_rels; i++) {
			const char *path = snap->face_rels[i];
			struct isolview_backend *be = iso_backend_for_path(info, path);
			struct iso_node *cur, *nd;
			const char *bn;
			char *buf, *seg, *next;
			size_t sl;
			bool ok = true;

			if (!be || strcmp(be->scope, "/proc"))
				continue;
			cur = be->root;
			sl = be->scope_len;
			if (!strcmp(be->scope, "/"))
				buf = kstrdup(path + 1, GFP_KERNEL);
			else if (!strncmp(path, be->scope, sl) && path[sl] == '/')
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
			bn = strrchr(path, '/');
			bn = bn ? bn + 1 : path;
			/* Per-view mntinfo= overrides EROFS nid by role (not disk
			 * filename), keeping devmap, mountinfo, and mounts aligned.
			 */
			{
				u8 base_kind = ISO_BASE_NONE;

				if (info->mntinfo_text && !strcmp(bn, "mountinfo"))
					base_kind = ISO_BASE_MOUNTINFO;
				else if (info->mounts_text && !strcmp(bn, "mounts"))
					base_kind = ISO_BASE_MOUNTS;
				else if (info->mountstats_text && !strcmp(bn, "mountstats"))
					base_kind = ISO_BASE_MOUNTSTATS;
				if (!ok || !S_ISREG(cur->obj->mode)) {
					pr_err("isolview: missing identity node: %s\n", path);
					return -ENOENT;
				}
				if (!base_kind && (!cur->obj->nid || !be->base_root.dentry)) {
					if (iso_face_override(snap, path))
						continue;
					pr_err("isolview: missing identity content: %s\n", path);
					return -ENODATA;
				}
				if (fwd_is_live(cur->obj))
					fwd_unbind(cur);
				info->faces[info->n_faces].name = kstrdup(bn, GFP_KERNEL);
				if (!info->faces[info->n_faces].name)
					return -ENOMEM;
				cur->obj->baseline = base_kind;
				info->faces[info->n_faces].node = cur;
				info->n_faces++;
			}
		}
	}

	/* O rows: per-view generic read-only file overrides. Target MUST
	 * exist in this instance's node table (*.mnt.fixed); nid==0 is
	 * allowed and populated with the immutable override buffer.
	 */
	for (i = 0; i < snap->n_overrides; i++) {
		const struct isolview_override *ov = &snap->overrides[i];
		struct isolview_backend *be = iso_backend_for_path(info, ov->target);
		struct iso_node *cur, *nd;
		size_t sl;
		char *buf, *seg, *next;
		bool ok = true;

		if (!be || strcmp(ov->scope, be->scope))
			continue;
		cur = be->root;
		sl = be->scope_len;
		if (!strcmp(be->scope, "/"))
			buf = kstrdup(ov->target + 1, GFP_KERNEL);
		else if (!strncmp(ov->target, be->scope, sl) &&
			 ov->target[sl] == '/')
			buf = kstrdup(ov->target + sl + 1, GFP_KERNEL);
		else
			return -EINVAL;
		if (!buf)
			return -ENOMEM;
		if (!*buf) {
			kfree(buf);
			return -EISDIR;
		}
		seg = buf;
		while (seg && *seg) {
			next = strchr(seg, '/');
			if (next)
				*next++ = '\0';
			if (!*seg) {
				seg = next;
				continue;
			}
			nd = iso_node_find(cur, seg);
			if (!nd && cur->obj->pt_rule && cur->obj->fwd.dentry) {
				struct path real;
				struct kstat st;
				int rrc;

				nd = iso_node_insert(iso_backend(cur), cur, seg);
				if (!nd) {
					kfree(buf);
					return -ENOMEM;
				}
				rrc = isolview_pt_resolve_child(cur->obj->pt_rule,
								&cur->obj->fwd,
								seg, strlen(seg),
								&real);
				if (next && *next) {
					if (rrc || !d_is_dir(real.dentry)) {
						if (!rrc)
							path_put(&real);
						ok = false;
						break;
					}
					if (vfs_getattr(&real, &st,
							STATX_BASIC_STATS | STATX_BTIME, 0)) {
						path_put(&real);
						ok = false;
						break;
					}
					node_paint_attach(nd, d_inode(real.dentry), &st);
					nd->obj->fwd = real;
					nd->obj->fwd_state = FWD_LIVE;
					nd->obj->live_readonly = cur->obj->live_readonly;
					nd->obj->pt_rule = cur->obj->pt_rule;
					nd->obj->pt_depth = cur->obj->pt_depth < 255 ?
							     cur->obj->pt_depth + 1 : 255;
					nd->obj->state = NODE_BASE;
				} else {
					if (!rrc) {
						if (d_is_dir(real.dentry)) {
							path_put(&real);
							kfree(buf);
							return -EISDIR;
						}
						if (!vfs_getattr(&real, &st,
								 STATX_BASIC_STATS | STATX_BTIME, 0))
							node_paint_attach(nd, d_inode(real.dentry), &st);
						path_put(&real);
					} else {
						char *lbl;

						nd->obj->mode = S_IFREG | 0444;
						nd->obj->nlink = 1;
						nd->obj->dev = cur->obj->dev;
						lbl = iso_label_dup(cur->obj);
						if (lbl)
							iso_label_take(nd, lbl,
								ISO_LABEL_LIVE);
					}
					nd->obj->state = NODE_BASE;
				}
			}
			if (!nd) {
				ok = false;
				break;
			}
			cur = nd;
			seg = next;
		}
		kfree(buf);
		if (!ok) {
			pr_err("isolview: override node-miss: %s (scope=%s)\n",
			       ov->target, be->scope);
			return -ENOENT;
		}
		if (S_ISDIR(cur->obj->mode)) {
			pr_err("isolview: override target is dir: %s\n",
			       ov->target);
			return -EISDIR;
		}
		if (cur->obj->fwd.dentry)
			fwd_unbind(cur);
		cur->obj->override_data = ov->data;
		cur->obj->override_len = ov->len;
		cur->obj->baseline = ISO_BASE_OVERRIDE;
		if (strcmp(be->scope, "/proc"))
			cur->obj->size = ov->len;
		if (!strcmp(be->scope, "/proc") &&
		    !strncmp(ov->target, "/proc/self/", 11) &&
		    ov->target[11] && !strchr(ov->target + 11, '/')) {
			const char *bn = ov->target + 11;
			bool updated = false;
			int fi;

			for (fi = 0; fi < info->n_faces; fi++) {
				if (!strcmp(info->faces[fi].name, bn)) {
					info->faces[fi].node = cur;
					updated = true;
					break;
				}
			}
			if (!updated) {
				struct isolview_face *nf;

				nf = krealloc_array(info->faces,
						    info->n_faces + 1,
						    sizeof(*nf), GFP_KERNEL);
				if (!nf)
					return -ENOMEM;
				info->faces = nf;
				info->faces[info->n_faces].name =
					kstrdup(bn, GFP_KERNEL);
				if (!info->faces[info->n_faces].name)
					return -ENOMEM;
				info->faces[info->n_faces].node = cur;
				info->n_faces++;
			}
		}
	}
	return 0;
}

static void snapshot_free_lists(struct isolview_snapshot *snap)
{
	int i;

	for (i = 0; i < snap->n_serve_pats; i++)
		kfree(snap->serve_pats[i]);
	kfree(snap->serve_pats);
	snap->serve_pats = NULL;
	snap->n_serve_pats = 0;
	for (i = 0; i < snap->n_face_rels; i++)
		kfree(snap->face_rels[i]);
	kfree(snap->face_rels);
	snap->face_rels = NULL;
	snap->n_face_rels = 0;
}

/* Release lookup state from put_super. */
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

/* Per-task faces follow the procfs task_to_inode model.
 * Each (face_idx, tgid, start_time) gets its own object and inode
 * but shares the template nid and captured text. Set SID and label
 * once at creation so concurrent readers never race on refresh.
 * These parentless nodes live only on the node and object lists.
 * Free on eviction to bound memory as PIDs churn. The iget5 cache
 * serializes lookup and eviction using face_iget_test in inode.c.
 * The start time distinguishes tasks that reuse a PID. */
static struct iso_node *iso_face_node_clone(struct iso_node *tpl,
					    int face_idx, pid_t tgid, u64 ts)
{
	struct iso_node *node;

	node = iso_node_insert(iso_backend(tpl), NULL, tpl->name);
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
	node->obj->baseline = tpl->obj->baseline;
	node->obj->override_data = tpl->obj->override_data;
	node->obj->override_len = tpl->obj->override_len;
	node->obj->face_inst = true;
	node->obj->face_idx = (u8)face_idx;
	node->obj->face_tgid = tgid;
	node->obj->face_start = ts;
	return node;
}

/* Release a detached face at eviction or a spare after an iget hit.
 * Unlink both list entries and run iso_obj_free outside the lock. */
void iso_face_node_free(struct iso_node *node)
{
	struct isolview_info *info = iso_backend(node)->info;
	struct iso_object *obj = node->obj;

	iso_tree_lock(info);
	list_del(&node->link);
	list_del(&obj->link);
	iso_tree_unlock(info);
	iso_obj_release(obj);
	kfree(node->name);
	iso_node_free_rcu(node);
	iso_obj_free_rcu(obj);
}

struct inode *isolview_face_inode_get(struct isolview_info *info,
				     struct super_block *sb, int face_idx,
				     struct iso_node *parent)
{
	struct iso_node *tpl = info->faces[face_idx].node;
	struct iso_node *node;
	struct inode *inode;
	struct task_struct *t;
	const struct cred *cred;
	u32 uid = tpl ? tpl->obj->uid : 0;
	u32 gid = tpl ? tpl->obj->gid : 0;
	u64 ts = 0;
	pid_t tgid;

	/* Global entries have no parent fwd_pid. Return NULL to use the
	 * template label and preserve the original read restrictions. */
	if (!tpl || !t0_content_ro(tpl) || !parent->obj->fwd_pid)
		return NULL;
	tgid = parent->obj->fwd_pid;
	rcu_read_lock();
	t = find_task_by_vpid(tgid);
	if (t) {
		ts = t->start_time;
		cred = __task_cred(t);
		uid = from_kuid(&init_user_ns, cred->euid);
		gid = from_kgid(&init_user_ns, cred->egid);
	}
	rcu_read_unlock();
	if (!ts)
		return NULL;
	node = iso_face_node_clone(tpl, face_idx, tgid, ts);
	if (!node)
		return NULL;
	node->obj->uid = uid;
	node->obj->gid = gid;
	inode = isolview_face_iget(sb, node);
	return IS_ERR(inode) ? NULL : inode;
}

static int iso_override_load_file(const char *src, char **data_out,
				  size_t *len_out)
{
	struct file *f;
	loff_t size, ppos = 0;
	char *buf;
	int ret = 0;

	f = filp_open(src, O_RDONLY, 0);
	if (IS_ERR(f)) {
		pr_err("isolview: override open failed: %s (%ld)\n",
		       src, PTR_ERR(f));
		return PTR_ERR(f);
	}
	if (!S_ISREG(file_inode(f)->i_mode)) {
		fput(f);
		return -EINVAL;
	}
	size = i_size_read(file_inode(f));
	if (size < 0 || size > (16L << 20)) {
		fput(f);
		return -EFBIG;
	}
	buf = kvmalloc(size ? size : 1, GFP_KERNEL);
	if (!buf) {
		fput(f);
		return -ENOMEM;
	}
	if (!size)
		buf[0] = '\0';
	while (ppos < size) {
		ssize_t n = kernel_read(f, buf + ppos, size - ppos, &ppos);

		if (n < 0) {
			ret = n;
			goto fail;
		}
		if (!n) {
			ret = -EIO;
			goto fail;
		}
	}
	fput(f);
	*data_out = buf;
	*len_out = size;
	return 0;
fail:
	kvfree(buf);
	fput(f);
	return ret;
}

static int isolview_serve_load(struct isolview_snapshot *snap, const char *path)
{
	struct file *f;
	loff_t size, ppos = 0;
	size_t ov_total = 0;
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
		if (!n) {
			ret = -EIO;
			goto out;
		}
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

			if (snap->n_serve_pats == cap) {
				cap = cap ? cap * 2 : 32;
				tmp = krealloc(snap->serve_pats,
					       cap * sizeof(char *), GFP_KERNEL);
				if (!tmp) {
					ret = -ENOMEM;
					goto out;
				}
				snap->serve_pats = tmp;
			}
			snap->serve_pats[snap->n_serve_pats] =
				kstrdup(p + 2, GFP_KERNEL);
			if (!snap->serve_pats[snap->n_serve_pats]) {
				ret = -ENOMEM;
				goto out;
			}
			snap->n_serve_pats++;
		}
		if (p[0] == 'I' && p[1] == ' ' && p[2] == '/') {
			const char **tmp;

			if (snap->n_face_rels == icap) {
				icap = icap ? icap * 2 : 8;
				tmp = krealloc(snap->face_rels,
					       icap * sizeof(char *), GFP_KERNEL);
				if (!tmp) {
					ret = -ENOMEM;
					goto out;
				}
				snap->face_rels = tmp;
			}
			snap->face_rels[snap->n_face_rels] =
				kstrdup(p + 2, GFP_KERNEL);
			if (!snap->face_rels[snap->n_face_rels]) {
				ret = -ENOMEM;
				goto out;
			}
			snap->n_face_rels++;
		}
		if (p[0] == 'O' && p[1] == ' ') {
			char *sc = p + 2, *t1, *t2, *odata = NULL;
			size_t olen = 0, slen;
			struct isolview_override *no;

			slen = strlen(sc);
			if (slen && sc[slen - 1] == '\r')
				sc[slen - 1] = '\0';
			t1 = strchr(sc, '\t');
			t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
			if (!t1 || !t2 || sc[0] != '/' || t1[1] != '/' ||
			    t2[1] != '/') {
				ret = -EINVAL;
				goto out;
			}
			*t1 = '\0';
			*t2 = '\0';
			ret = iso_override_load_file(t2 + 1, &odata, &olen);
			if (ret)
				goto out;
			if (ov_total + olen > (64L << 20) ||
			    snap->n_overrides >= 1024) {
				kvfree(odata);
				ret = -EFBIG;
				goto out;
			}
			no = krealloc_array(snap->overrides,
					    snap->n_overrides + 1,
					    sizeof(*no), GFP_KERNEL);
			if (!no) {
				kvfree(odata);
				ret = -ENOMEM;
				goto out;
			}
			snap->overrides = no;
			no = &snap->overrides[snap->n_overrides];
			no->scope = kstrdup(sc, GFP_KERNEL);
			no->target = kstrdup(t1 + 1, GFP_KERNEL);
			no->data = odata;
			no->len = olen;
			snap->n_overrides++;
			if (!no->scope || !no->target) {
				ret = -ENOMEM;
				goto out;
			}
			ov_total += olen;
		}
		p = nl ? nl + 1 : p + strlen(p);
	}
out:
	if (f)
		fput(f);
	kvfree(buf);
	return ret;
}

void isolview_serve_free(struct isolview_info *info)
{
	/* Anonymous mounts never reuse the lists after tree construction. */
	if (!info->res && info->snapshot)
		snapshot_free_lists(info->snapshot);
}

static void snapshot_free(struct isolview_snapshot *snap)
{
	int i;

	snapshot_free_lists(snap);
	for (i = 0; i < snap->ndevmap; i++)
		kfree(snap->devmap[i].path);
	kfree(snap->devmap);
	for (i = 0; i < snap->n_overrides; i++) {
		kfree(snap->overrides[i].scope);
		kfree(snap->overrides[i].target);
		kvfree(snap->overrides[i].data);
	}
	kfree(snap->overrides);
	kvfree(snap->mountstats_text);
	kvfree(snap->mounts_text);
	kvfree(snap->mntinfo_text);
	kfree(snap->mntinfo);
	kfree(snap->servelist);
	kfree(snap);
}

static struct isolview_snapshot *snapshot_create(const char *mntinfo,
						 const char *servelist)
{
	struct isolview_snapshot *snap;
	int err = -ENOMEM;

	snap = kzalloc(sizeof(*snap), GFP_KERNEL);
	if (!snap)
		return ERR_PTR(-ENOMEM);
	refcount_set(&snap->users, 1);
	snap->mntinfo = kstrdup(mntinfo, GFP_KERNEL);
	snap->servelist = kstrdup(servelist, GFP_KERNEL);
	if ((mntinfo && !snap->mntinfo) || (servelist && !snap->servelist))
		goto fail;
	if (mntinfo) {
		err = isolview_devmap_load(snap, snap->mntinfo);
		if (err)
			goto fail;
	}
	if (servelist) {
		err = isolview_serve_load(snap, snap->servelist);
		if (err)
			goto fail;
	}
	return snap;
fail:
	snapshot_free(snap);
	return ERR_PTR(err);
}

static bool snapshot_path_matches(const char *path, const char *loaded)
{
	return !path || (loaded && !strcmp(path, loaded));
}

int isolview_snapshot_load(struct isolview_info *info, const char *mntinfo,
			   const char *servelist)
{
	struct isolview_res *res = info->res;
	struct isolview_snapshot *snap;
	int i;

	if (!res) {
		snap = snapshot_create(mntinfo, servelist);
		if (IS_ERR(snap))
			return PTR_ERR(snap);
		/* Only legacy mounts participate in the global device table. */
		for (i = 0; i < snap->ndevmap; i++)
			isolation_golden_register_dev(snap->devmap[i].dev,
						      snap->devmap[i].mnt_id);
	} else {
		mutex_lock(&res->snapshot_lock);
		snap = res->snapshot;
		if (!snap) {
			snap = snapshot_create(mntinfo, servelist);
			if (!IS_ERR(snap))
				res->snapshot = snap;
		} else if (!snapshot_path_matches(mntinfo, snap->mntinfo) ||
			   !snapshot_path_matches(servelist, snap->servelist)) {
			snap = ERR_PTR(-EINVAL);
		} else {
			refcount_inc(&snap->users);
		}
		mutex_unlock(&res->snapshot_lock);
		if (IS_ERR(snap))
			return PTR_ERR(snap);
	}
	info->snapshot = snap;
	info->servelist_str = snap->servelist;
	info->mntinfo_text = snap->mntinfo_text;
	info->mntinfo_len = snap->mntinfo_len;
	info->mounts_text = snap->mounts_text;
	info->mounts_len = snap->mounts_len;
	info->mountstats_text = snap->mountstats_text;
	info->mountstats_len = snap->mountstats_len;
	return 0;
}

void isolview_snapshot_release(struct isolview_info *info)
{
	struct isolview_snapshot *snap = info->snapshot;
	struct isolview_res *res = info->res;

	if (!snap)
		return;
	if (res) {
		mutex_lock(&res->snapshot_lock);
		if (refcount_dec_and_test(&snap->users))
			res->snapshot = NULL;
		else
			snap = NULL;
		mutex_unlock(&res->snapshot_lock);
	}
	if (snap)
		snapshot_free(snap);
}
