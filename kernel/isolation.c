// SPDX-License-Identifier: GPL-2.0
/*
 * IsolView: Android kernel-level filesystem view isolation
 * Copyright (C) 2026 BaoMaoCat
 *
 * kernel/isolation.c - application isolation trigger (in-tree hook point)
 *
 * Called from __sys_setresuid() after commit_creds(). Detects zygote
 * specialisation (fork+setid of an app process) and dispatches to the
 * registered isolation handler (built-in or module).
 *
 * Also owns the shared config buffer (targets + baseline) exposed at
 * /proc/isolation/config: userspace fills it via write()/mmap(), the
 * container builder reads the same memory at trigger time (no VFS I/O
 * on the app-start path - kernel domain cannot read /data).
 */
#include <linux/cred.h>
#include <linux/fs.h>
#include <linux/init_task.h>
#include <linux/isolation.h>
#include <linux/quota.h>
#include <linux/quotaops.h>
#include <linux/xarray.h>
#include <linux/math64.h>
#include <linux/uidgid.h>
#include <linux/kdev_t.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/nsproxy.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/uidgid.h>
#include <linux/vmalloc.h>
#include <linux/utsname.h>
#include <linux/magic.h>
#include <linux/xattr.h>
#include <linux/rcupdate.h>
#include <linux/rculist.h>
#include <linux/list.h>
#include <linux/err.h>
#include <linux/kstrtox.h>
#include <linux/workqueue.h>
#include <linux/spinlock.h>
#include <linux/ktime.h>
#include <linux/mnt_namespace.h>
#include <linux/ns_common.h>
#include <asm/unaligned.h>
#include <linux/isolation_carrier.h>

void (*isolation_handler)(uid_t uid);
EXPORT_SYMBOL_GPL(isolation_handler);

const struct cred *isolation_get_cred(void)
{
	return &init_cred;
}
EXPORT_SYMBOL_GPL(isolation_get_cred);

/* ========== shared config buffer (/proc/isolation/config) ========== */
/*
 * Layout: plain text, two sections separated by a line "#BASELINE":
 *   <targets lines>     one uid per line, '#' comments
 *   #BASELINE
 *   <baseline lines>    fstype\tsource\troot\tmountpoint per line
 * 16 KiB, physically contiguous so it can be mmap'ed.
 */
#define ISOL_CFG_SIZE		(16 * 1024)
#define ISOL_CFG_ORDER		2	/* 16 KiB */
#define ISOL_CFG_MAGIC		0x49534f43	/* 'ISOC' */
#define ISOL_CFG_TAG_BASE	"#BASELINE"

/* ========== event ring (/proc/isolation/events) ==========
 * Format v1 (header line freezes semantics):
 *   #ISOL_EVENTS v1
 *   <seq> <ts_ns> <verb> <args...>     one line per event
 *   #gap <n>                            reader fell behind the ring
 * Ring: 256 slots, overwrite-oldest.  Single-reader tail semantics:
 * each open starts at the window bottom and consumes forward (read
 * advances the per-open cursor; no partial lines are ever emitted).
 * Producers: spinlock + vsnprintf, leaf lock (taken under cfg/uts/
 * proj/views mutexes is fine -- the event lock never nests outside). */
#define ISOL_EV_MAX	256
#define ISOL_EV_LINE	96

static char isol_ev_ring[ISOL_EV_MAX][ISOL_EV_LINE];
static u64 isol_ev_seq;
static DEFINE_SPINLOCK(isol_ev_lock);

static void isol_event(const char *verb, const char *fmt, ...)
{
	u64 seq;
	int off;

	spin_lock(&isol_ev_lock);
	seq = isol_ev_seq++;
	off = snprintf(isol_ev_ring[seq % ISOL_EV_MAX], ISOL_EV_LINE,
		       "%llu %llu %s ", seq, ktime_get_mono_fast_ns(), verb);
	if (fmt && off > 0 && off < ISOL_EV_LINE) {
		va_list args;

		va_start(args, fmt);
		vsnprintf(isol_ev_ring[seq % ISOL_EV_MAX] + off,
			  ISOL_EV_LINE - off, fmt, args);
		va_end(args);
	}
	spin_unlock(&isol_ev_lock);
}

struct isol_ev_reader {
	u64 next;
	bool hdr;	/* v1 header line not yet emitted */
};

static int isolation_events_open(struct inode *inode, struct file *file)
{
	struct isol_ev_reader *r = kzalloc(sizeof(*r), GFP_KERNEL);
	u64 seq;

	if (!r)
		return -ENOMEM;
	seq = READ_ONCE(isol_ev_seq);
	r->next = (seq > ISOL_EV_MAX) ? seq - ISOL_EV_MAX : 0;
	r->hdr = true;
	file->private_data = r;
	return 0;
}

static ssize_t isolation_events_read(struct file *file, char __user *buf,
				     size_t count, loff_t *ppos)
{
	struct isol_ev_reader *r = file->private_data;
	size_t used = 0;

	while (used < count) {
		char line[ISOL_EV_LINE + 32];
		int n;

		if (r->hdr) {
			r->hdr = false;
			n = snprintf(line, sizeof(line), "#ISOL_EVENTS v1\n");
			if (n < 0 || used + n > count) {
				r->hdr = true;
				break;
			}
			if (copy_to_user(buf + used, line, n))
				return used ? used : -EFAULT;
			used += n;
			continue;
		}
		spin_lock(&isol_ev_lock);
		if (r->next + ISOL_EV_MAX < isol_ev_seq) {
			u64 skipped = isol_ev_seq - ISOL_EV_MAX - r->next;

			r->next = isol_ev_seq - ISOL_EV_MAX;
			spin_unlock(&isol_ev_lock);
			n = snprintf(line, sizeof(line), "#gap %llu\n", skipped);
		} else if (r->next < isol_ev_seq) {
			n = snprintf(line, sizeof(line), "%s\n",
				     isol_ev_ring[r->next % ISOL_EV_MAX]);
			r->next++;
			spin_unlock(&isol_ev_lock);
		} else {
			spin_unlock(&isol_ev_lock);
			break;
		}
		if (n < 0 || used + n > count)
			break;
		if (copy_to_user(buf + used, line, n))
			return used ? used : -EFAULT;
		used += n;
	}
	return used;
}

static int isolation_events_release(struct inode *inode, struct file *file)
{
	kfree(file->private_data);
	return 0;
}

static const struct proc_ops isolation_events_pops = {
	.proc_open	= isolation_events_open,
	.proc_read	= isolation_events_read,
	.proc_release	= isolation_events_release,
};

static char *isolation_cfg_buf;
static size_t isolation_cfg_len;
static DEFINE_MUTEX(isolation_cfg_lock);

static int isolation_cfg_show(struct seq_file *m, void *v)
{
	mutex_lock(&isolation_cfg_lock);
	seq_write(m, isolation_cfg_buf, isolation_cfg_len);
	mutex_unlock(&isolation_cfg_lock);
	return 0;
}

static int isolation_cfg_open(struct inode *inode, struct file *file)
{
	return single_open(file, isolation_cfg_show, NULL);
}

/* One targets policy line "<uid>[ <ns_inum>]":
 *   0       valid policy line (uid filled; inum optional)
 *   -ENOENT not a policy line (empty / '#' comment)
 *   -EINVAL malformed (bad uid / bad or extra token / oversized token)
 * Single parser shared by cfg_write (fail-fast validate) and the status
 * readout -- one semantic, no drift between writer and reader. */
static int isolation_policy_parse_line(const char *line, size_t len,
				       uid_t *uid, unsigned int *inum,
				       bool *have_inum);

/* Validate a config image's targets section (everything before the
 * first "#BASELINE" substring -- same split rule as isolation_cfg_get).
 * Returns 0, or -EINVAL with *@bad set to the 1-based bad line number. */
static int isolation_cfg_validate(const char *text, int *bad)
{
	const char *sep = strstr(text, ISOL_CFG_TAG_BASE);
	size_t tlen = sep ? (size_t)(sep - text) : strlen(text);
	const char *p = text;
	int lineno = 0;

	while ((size_t)(p - text) < tlen && *p) {
		const char *nl = strchr(p, '\n');
		size_t len = nl ? (size_t)(nl - p) : strlen(p);
		uid_t uid;
		unsigned int inum;
		bool have_inum;
		int ret;

		lineno++;
		if ((size_t)(p - text) + len > tlen)
			len = tlen - (size_t)(p - text);
		ret = isolation_policy_parse_line(p, len, &uid, &inum,
						  &have_inum);
		if (ret == -EINVAL) {
			if (bad)
				*bad = lineno;
			return -EINVAL;
		}
		if (!nl)
			break;
		p = nl + 1;
	}
	return 0;
}

static ssize_t isolation_cfg_write(struct file *file, const char __user *buf,
				   size_t count, loff_t *ppos)
{
	char *scratch;
	size_t len;
	int bad = 0;

	if (count >= ISOL_CFG_SIZE)
		return -ENOSPC;
	scratch = kmalloc(ISOL_CFG_SIZE, GFP_KERNEL);
	if (!scratch)
		return -ENOMEM;

	/* build the candidate image in scratch first: a rejected write
	 * never touches the shared buffer (fail-atomic). */
	mutex_lock(&isolation_cfg_lock);
	len = (*ppos == 0) ? 0 : isolation_cfg_len;
	if (len + count >= ISOL_CFG_SIZE) {
		mutex_unlock(&isolation_cfg_lock);
		kfree(scratch);
		return -ENOSPC;
	}
	if (len)
		memcpy(scratch, isolation_cfg_buf, len);
	if (copy_from_user(scratch + len, buf, count)) {
		mutex_unlock(&isolation_cfg_lock);
		kfree(scratch);
		return -EFAULT;
	}
	scratch[len + count] = '\0';

	if (isolation_cfg_validate(scratch, &bad)) {
		mutex_unlock(&isolation_cfg_lock);
		kfree(scratch);
		isol_event("cfg", "reject line=%d", bad);
		pr_warn("isolation: config reject bad line %d\n", bad);
		return -EINVAL;
	}

	/* commit window: valid -> valid; concurrent mmap readers may see
	 * a torn mix of old/new lines mid-memcpy (deploy-time only --
	 * full line-atomicity needs double-buffering, deliberately not
	 * paid for here). */
	memcpy(isolation_cfg_buf, scratch, len + count);
	isol_event("cfg", "bytes=%zu", len + count);
	isolation_cfg_len = len + count;
	isolation_cfg_buf[isolation_cfg_len] = '\0';
	mutex_unlock(&isolation_cfg_lock);
	kfree(scratch);
	*ppos = len + count;
	return count;
}

static int isolation_cfg_mmap(struct file *file, struct vm_area_struct *vma)
{
	unsigned long size = vma->vm_end - vma->vm_start;

	if (size > ISOL_CFG_SIZE)
		return -EINVAL;
	if (!isolation_cfg_buf)
		return -ENOMEM;
	return remap_pfn_range(vma, vma->vm_start,
			       virt_to_phys(isolation_cfg_buf) >> PAGE_SHIFT,
			       size, vma->vm_page_prot);
}

static const struct proc_ops isolation_cfg_pops = {
	.proc_open	= isolation_cfg_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
	.proc_write	= isolation_cfg_write,
	.proc_mmap	= isolation_cfg_mmap,
};

/* Snapshot config into caller-provided buffers (kstrdup sections). */
int isolation_cfg_get(char **targets_out, char **baseline_out)
{
	char *base, *sep;
	int ret = 0;

	*targets_out = NULL;
	*baseline_out = NULL;

	mutex_lock(&isolation_cfg_lock);
	if (!isolation_cfg_buf || !isolation_cfg_len)
		goto out;

	sep = strstr(isolation_cfg_buf, ISOL_CFG_TAG_BASE);
	if (!sep) {
		/* whole buffer is targets */
		*targets_out = kstrndup(isolation_cfg_buf, ISOL_CFG_SIZE,
					GFP_KERNEL);
		if (!*targets_out)
			ret = -ENOMEM;
		goto out;
	}

	*targets_out = kmemdup_nul(isolation_cfg_buf,
				   sep - isolation_cfg_buf, GFP_KERNEL);
	base = sep + strlen(ISOL_CFG_TAG_BASE);
	if (*base == '\n')
		base++;
	*baseline_out = kstrndup(base, ISOL_CFG_SIZE, GFP_KERNEL);
	if (!*targets_out || !*baseline_out) {
		kfree(*targets_out);
		kfree(*baseline_out);
		*targets_out = *baseline_out = NULL;
		ret = -ENOMEM;
	}
out:
	mutex_unlock(&isolation_cfg_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(isolation_cfg_get);

/* ========== multi-container view registry (/proc/isolation/ns) ==========
 * A view = one curated mount namespace carrying isolview instances and
 * identity replay.  Multi-container: each container registers its own
 * nsproxy; the gate is set membership on *mnt_namespace*.
 *
 * Entry lifetime (struct isolation_view):
 *   born   - /proc/isolation/ns register (registered=true), or isolview
 *            fill_super hold (count-only, registered=false);
 *   killed - unregister/clear when mnt_refs==0, or drop when mnt_refs
 *            falls to 0 and the entry was never registered.
 *
 * Gate semantics: reader is in ANY view ns (registered ∪ mounted).
 * Registering alone keeps the gate live before assembly so apps already
 * attached to the curated ns see identity replay from the first syscall.
 *
 * Attach: isolation_ns_get(uid) joins the config policy line
 * ("<uid>" legacy sole, or "<uid> <ns_inum>") against the registry.
 *
 * Locking: writers take isolation_views_lock (mutex); readers walk under
 * rcu_read_lock.  Teardown invariant (B): put_nsproxy() NEVER runs under
 * isolation_views_lock -- a pin drop can cascade into ns teardown ->
 * mount dissolve -> isolview_info_release -> isolation_view_detach()
 * which re-enters this mutex (and would sleep in atomic from an RCU
 * callback).  view_unlink_locked() therefore only unlinks; the grace
 * period + pin drop + free run in workqueue process context.  Readers
 * stay safe: entries outlive them via the deferred retire.
 */
struct isolation_view {
	struct list_head	link;
	struct work_struct	work;	/* retire tail (B: see invariant) */
	struct nsproxy		*ns;	/* pinned; ns->mnt_ns is the key */
	int			mnt_refs;
	bool			registered;
	u64			cookie;
	struct view_definition	*definition; /* non-NULL while named mounts exist */
};

/* Definitions survive namespace teardown. All links between the two
 * registries and all UID lookups are protected by isolation_views_lock.
 * RCU readers may only test whether definition is NULL, never follow it.
 */
struct view_definition {
	struct list_head link;
	char *name;
	struct isolview_res *res;
	struct isolation_view *runtime;
	unsigned int apps;
};

static LIST_HEAD(view_definitions);
static DEFINE_XARRAY(view_uids);
static u64 next_cookie;
static LIST_HEAD(isolation_views);
static DEFINE_MUTEX(isolation_views_lock);

/* caller holds isolation_views_lock */
static struct isolation_view *view_find_ns(struct mnt_namespace *mnt_ns)
{
	struct isolation_view *v;

	list_for_each_entry(v, &isolation_views, link)
		if (v->ns && v->ns->mnt_ns == mnt_ns)
			return v;
	return NULL;
}

/* caller holds isolation_views_lock */
static struct isolation_view *view_find_inum(unsigned int inum)
{
	struct isolation_view *v;

	list_for_each_entry(v, &isolation_views, link)
		if (v->ns && from_mnt_ns(v->ns->mnt_ns)->inum == inum)
			return v;
	return NULL;
}

/* caller holds isolation_views_lock; @ns ref is consumed on success */
static struct isolation_view *view_create(struct nsproxy *ns)
{
	struct isolation_view *v;

	v = kzalloc(sizeof(*v), GFP_KERNEL);
	if (!v)
		return NULL;
	v->ns = ns;
	v->cookie = ++next_cookie;
	list_add_rcu(&v->link, &isolation_views);
	return v;
}

/* Retire tail: process context, no lock held.  The grace period lets
 * RCU readers finish dereferencing v->ns before the pin is dropped;
 * the drop itself may cascade into isolation_view_detach() -- which
 * is exactly why it must not run under isolation_views_lock. */
static void view_retire_work(struct work_struct *work)
{
	struct isolation_view *v = container_of(work, struct isolation_view,
						work);

	synchronize_rcu();
	put_nsproxy(v->ns);
	kfree(v);
}

/* caller holds isolation_views_lock; unlink now, retire later */
static void view_unlink_locked(struct isolation_view *v)
{
	if (v->definition)
		v->definition->runtime = NULL;
	list_del_rcu(&v->link);
	INIT_WORK(&v->work, view_retire_work);
	schedule_work(&v->work);
}

static struct view_definition *definition_find(const char *name)
{
	struct view_definition *d;

	lockdep_assert_held(&isolation_views_lock);
	list_for_each_entry(d, &view_definitions, link)
		if (!strcmp(name, d->name))
			return d;
	return NULL;
}

void isolation_view_res_put(struct isolview_res *r)
{
	if (!r || !refcount_dec_and_test(&r->refs))
		return;
	kfree(r->baseline);
	kfree(r->mntmap);
	kfree(r->delta);
	kfree(r->mntinfo);
	kfree(r->servelist);
	kfree(r);
}
EXPORT_SYMBOL_GPL(isolation_view_res_put);

struct isolview_res *isolation_view_res_get(const char *name)
{
	struct isolview_res *r = ERR_PTR(-ENOENT);
	struct view_definition *d;

	if (!name || !*name)
		return ERR_PTR(-EINVAL);
	mutex_lock(&isolation_views_lock);
	d = definition_find(name);
	if (d) {
		r = d->res;
		refcount_inc(&r->refs);
	}
	mutex_unlock(&isolation_views_lock);
	return r;
}
EXPORT_SYMBOL_GPL(isolation_view_res_get);

static void definition_free(struct view_definition *d)
{
	isolation_view_res_put(d->res);
	kfree(d->name);
	kfree(d);
}

static int view_define(const char *name, const char *base, const char *nodes,
		       const char *delta, const char *mntinfo, const char *servelist)
{
	struct view_definition *d;
	struct isolview_res *r;
	int ret = -ENOMEM;

	if (!name || !*name || !base || !*base || !nodes || !*nodes ||
	    !delta || !*delta)
		return -EINVAL;
	d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;
	r = kzalloc(sizeof(*r), GFP_KERNEL);
	if (!r)
		goto fail;
	refcount_set(&r->refs, 1);
	mutex_init(&r->snapshot_lock);
	d->res = r;
	d->name = kstrdup(name, GFP_KERNEL);
	r->baseline = kstrdup(base, GFP_KERNEL);
	r->mntmap = kstrdup(nodes, GFP_KERNEL);
	r->delta = kstrdup(delta, GFP_KERNEL);
	r->mntinfo = kstrdup(mntinfo, GFP_KERNEL);
	r->servelist = kstrdup(servelist, GFP_KERNEL);
	if (!d->name || !r->baseline || !r->mntmap || !r->delta ||
	    (mntinfo && !r->mntinfo) || (servelist && !r->servelist))
		goto fail;

	mutex_lock(&isolation_views_lock);
	if (definition_find(name)) {
		mutex_unlock(&isolation_views_lock);
		ret = -EEXIST;
		goto fail;
	}
	list_add_tail(&d->link, &view_definitions);
	mutex_unlock(&isolation_views_lock);
	return 0;
fail:
	definition_free(d);
	return ret;
}

int isolation_view_define(const char *name, const char *baseline,
			  const char *mntmap, const char *delta)
{
	return view_define(name, baseline, mntmap, delta, NULL, NULL);
}
EXPORT_SYMBOL_GPL(isolation_view_define);

static int view_set_app(const char *name, uid_t uid, bool bind)
{
	struct view_definition *d, *owner;
	int ret = -ENOENT;

	if (!name || !*name || uid == (uid_t)-1)
		return -EINVAL;
	mutex_lock(&isolation_views_lock);
	d = definition_find(name);
	if (!d)
		goto out;
	owner = xa_load(&view_uids, uid);
	if (bind && !owner) {
		ret = xa_insert(&view_uids, uid, d, GFP_KERNEL);
		if (!ret)
			d->apps++;
	} else if (owner == d) {
		if (!bind) {
			xa_erase(&view_uids, uid);
			d->apps--;
		}
		ret = 0;
	} else if (bind) {
		ret = -EBUSY;
	}
out:
	mutex_unlock(&isolation_views_lock);
	return ret;
}

int isolation_view_bind_app(const char *name, uid_t uid)
{
	return view_set_app(name, uid, true);
}
EXPORT_SYMBOL_GPL(isolation_view_bind_app);

int isolation_view_unbind_app(const char *name, uid_t uid)
{
	return view_set_app(name, uid, false);
}
EXPORT_SYMBOL_GPL(isolation_view_unbind_app);

bool isolation_view_app_ns(uid_t uid, struct mnt_namespace *ns)
{
	struct view_definition *d;
	bool ok;

	mutex_lock(&isolation_views_lock);
	d = xa_load(&view_uids, uid);
	ok = d && d->runtime && d->runtime->ns->mnt_ns == isolation_owner(ns);
	mutex_unlock(&isolation_views_lock);
	return ok;
}
EXPORT_SYMBOL_GPL(isolation_view_app_ns);

int isolation_view_drop(const char *name)
{
	struct view_definition *d;
	int ret = -ENOENT;

	if (!name || !*name)
		return -EINVAL;
	mutex_lock(&isolation_views_lock);
	d = definition_find(name);
	if (d) {
		/* Include mounts in progress and force-retired superblocks. */
		if (d->runtime || d->apps || refcount_read(&d->res->refs) != 1) {
			/* Auto-retire orphan dead-holder nsproxy<->mnt_ns<->sb cycle. */
			if (d->runtime && !d->apps && !d->runtime->registered &&
			    d->runtime->ns && d->runtime->ns->mnt_ns &&
			    atomic_read(&d->runtime->ns->count) == 1 &&
			    refcount_read(&from_mnt_ns(d->runtime->ns->mnt_ns)->count) == 1) {
				isol_event("force", "drop=%s inum=%u",
					   d->name,
					   (unsigned int)from_mnt_ns(d->runtime->ns->mnt_ns)->inum);
				view_unlink_locked(d->runtime);
			}
			ret = -EBUSY;
		} else {
			list_del(&d->link);
			ret = 0;
		}
	}
	mutex_unlock(&isolation_views_lock);
	if (!ret)
		definition_free(d);
	return ret;
}
EXPORT_SYMBOL_GPL(isolation_view_drop);

static struct nsproxy *nsproxy_get_ref(struct task_struct *task)
{
	struct nsproxy *ns = NULL;

	task_lock(task);
	if (task->nsproxy) {
		ns = task->nsproxy;
		get_nsproxy(ns);
	}
	task_unlock(task);
	return ns;
}

/*
 * Targets policy line lookup: "<uid>" or "<uid> <ns_inum>".
 * Returns 0 on match (fills *inum / *have_inum), -ENOENT if absent.
 * ns_inum is the nsfs inode of the container's /proc/PID/ns/mnt
 * (stat -Lc %i): a userspace-stable key, not an invented id space.
 */
static int isolation_uid_policy(const char *targets, uid_t uid,
				unsigned int *inum, bool *have_inum)
{
	const char *p = targets;

	while (*p) {
		const char *nl = strchr(p, '\n');
		size_t len = nl ? (size_t)(nl - p) : strlen(p);
		uid_t parsed;

		if (!isolation_policy_parse_line(p, len, &parsed, inum, have_inum) &&
		    parsed == uid)
			return 0;
		if (!nl)
			break;
		p = nl + 1;
	}
	return -ENOENT;
}

/*
 * /proc/isolation/ns write commands (pure resource port -- no uid here):
 *   self | "" | "\n"   register current's mnt ns
 *   <pid>              register that task's mnt ns
 *   -self              unregister current's mnt ns
 *   -<pid>             unregister that task's mnt ns
 *   0                  unregister all (every entry must have mnt_refs==0)
 * Registration is idempotent on mnt_ns.  Unregister of a mounted view
 * returns -EBUSY: identity replay must not be pulled out from under
 * live isolview instances.
 */
static ssize_t isolation_ns_write(struct file *file, const char __user *buf,
				  size_t count, loff_t *ppos)
{
	char tmp[16];
	struct task_struct *task;
	struct nsproxy *ns;
	struct nsproxy *defer_put = NULL;
	bool unreg = false;
	int pid, ret = 0;

	if (count >= sizeof(tmp))
		return -EINVAL;
	if (copy_from_user(tmp, buf, count))
		return -EFAULT;
	tmp[count] = '\0';
	if (count && tmp[count - 1] == '\n')
		tmp[count - 1] = '\0';

	mutex_lock(&isolation_views_lock);
	if (!strcmp(tmp, "0") || !strcmp(tmp, "!0") || !strcmp(tmp, "!")) {
		struct isolation_view *v, *n;
		bool force = tmp[0] == '!';

		list_for_each_entry(v, &isolation_views, link) {
			if (!force && v->mnt_refs > 0) {
				ret = -EBUSY;
				goto out_unlock;
			}
		}
		list_for_each_entry_safe(v, n, &isolation_views, link)
			view_unlink_locked(v);
		isol_event(force ? "force-all" : "clear", NULL);
		goto out_unlock;
	}

	if (tmp[0] == '!') {
		/* !<inum> = force-retire one view by nsfs inum.  The pid
		 * may be dead (that is the point); the registry key is
		 * the inum, same key space as the config policy. */
		struct isolation_view *v;
		unsigned int inum;

		if (kstrtouint(tmp + 1, 10, &inum)) {
			ret = -EINVAL;
			goto out_unlock;
		}
		v = view_find_inum(inum);
		if (!v) {
			ret = -ENOENT;
			goto out_unlock;
		}
		view_unlink_locked(v);
		isol_event("force", "inum=%u", inum);
		goto out_unlock;
	}

	task = current;
	if (!strcmp(tmp, "-self")) {
		unreg = true;
	} else if (!strcmp(tmp, "self") || tmp[0] == '\0') {
		/* register current */
	} else {
		char *s = tmp;

		if (s[0] == '-') {
			unreg = true;
			s++;
		}
		if (kstrtoint(s, 10, &pid)) {
			ret = -EINVAL;
			goto out_unlock;
		}
		rcu_read_lock();
		task = find_task_by_vpid(pid);
		if (task)
			get_task_struct(task);
		rcu_read_unlock();
		if (!task) {
			ret = -ESRCH;
			goto out_unlock;
		}
	}

	ns = nsproxy_get_ref(task);
	if (task != current)
		put_task_struct(task);
	if (!ns) {
		ret = -ESRCH;
		goto out_unlock;
	}

	if (unreg) {
		struct isolation_view *v = view_find_ns(ns->mnt_ns);

		defer_put = ns;
		if (!v) {
			ret = -ENOENT;
			goto out_unlock;
		}
		if (v->mnt_refs > 0) {
			ret = -EBUSY;
			goto out_unlock;
		}
		view_unlink_locked(v);
		isol_event("unregister", "inum=%u",
			   (unsigned int)from_mnt_ns(ns->mnt_ns)->inum);
	} else {
		struct isolation_view *v = view_find_ns(ns->mnt_ns);

		if (v) {
			v->registered = true;
			defer_put = ns;	/* entry already pins one */
		} else {
			v = view_create(ns);	/* consumes the ref */
			if (!v) {
				defer_put = ns;
				ret = -ENOMEM;
				goto out_unlock;
			}
			v->registered = true;
		}
		isol_event("register", "mounted=%d", v->mnt_refs > 0);
		pr_info("isolation: view-ns registered%s\n",
			v->mnt_refs ? " (mounted)" : "");
	}
out_unlock:
	mutex_unlock(&isolation_views_lock);
	if (defer_put)
		put_nsproxy(defer_put);
	return ret ? ret : count;
}

static const struct proc_ops isolation_ns_pops = {
	.proc_write	= isolation_ns_write,
};

/* /proc/isolation/views: define name= baseline= mntmap= delta=
 * [mntinfo=] [servelist=], bind/unbind name= uid=, drop name=.
 * Keys may be in any order. Values are single tokens.
 */
enum view_key {
	VK_NAME, VK_BASE, VK_MAP, VK_DELTA, VK_INFO, VK_SERVE, VK_UID, VK_MAX,
};

static const char * const view_keys[VK_MAX] = {
	[VK_NAME] = "name", [VK_BASE] = "baseline", [VK_MAP] = "mntmap",
	[VK_DELTA] = "delta", [VK_INFO] = "mntinfo", [VK_SERVE] = "servelist",
	[VK_UID] = "uid",
};

static int view_command(char *p)
{
	const char *val[VK_MAX] = {}, *cmd = NULL;
	unsigned int uid, keys = 0;
	char *tok;

	while ((tok = strsep(&p, " ")) != NULL) {
		char *key;
		int i;

		if (!*tok)
			continue;
		key = strsep(&tok, "=");
		if (!tok && !cmd) {
			cmd = key;
			continue;
		}
		if (!tok || !*tok)
			return -EINVAL;
		i = match_string(view_keys, VK_MAX, key);
		if (i < 0 || val[i])
			return -EINVAL;
		val[i] = tok;
		keys |= BIT(i);
	}

	if (!cmd || !val[VK_NAME])
		return -EINVAL;
	if (!strcmp(cmd, "define") && !val[VK_UID])
		return view_define(val[VK_NAME], val[VK_BASE], val[VK_MAP],
				   val[VK_DELTA], val[VK_INFO], val[VK_SERVE]);
	if (!strcmp(cmd, "drop") && keys == BIT(VK_NAME))
		return isolation_view_drop(val[VK_NAME]);
	if (keys != (BIT(VK_NAME) | BIT(VK_UID)) ||
	    kstrtouint(val[VK_UID], 10, &uid))
		return -EINVAL;
	if (!strcmp(cmd, "bind"))
		return isolation_view_bind_app(val[VK_NAME], uid);
	if (!strcmp(cmd, "unbind"))
		return isolation_view_unbind_app(val[VK_NAME], uid);
	return -EINVAL;
}

static ssize_t isolation_views_write(struct file *file, const char __user *buf,
				     size_t count, loff_t *ppos)
{
	char *orig;
	int ret = -EINVAL;

	if (!count || count > PAGE_SIZE)
		return -EINVAL;
	orig = memdup_user_nul(buf, count);
	if (IS_ERR(orig))
		return PTR_ERR(orig);
	if (!memchr(orig, '\0', count)) {
		if (orig[count - 1] == '\n')
			orig[count - 1] = '\0';
		if (!strpbrk(orig, "\t\r\n\v\f"))
			ret = view_command(orig);
	}
	kfree(orig);
	return ret ? ret : count;
}

static int isolation_views_show(struct seq_file *m, void *v)
{
	struct view_definition *d;

	mutex_lock(&isolation_views_lock);
	list_for_each_entry(d, &view_definitions, link) {
		struct isolview_res *r = d->res;

		seq_printf(m, "%s\t%s\t%s\t%s\tapps=%u\trefs=%u\n",
			   d->name, r->baseline, r->mntmap, r->delta, d->apps,
			   refcount_read(&r->refs));
	}
	mutex_unlock(&isolation_views_lock);
	return 0;
}

static int isolation_views_open(struct inode *inode, struct file *file)
{
	return single_open(file, isolation_views_show, NULL);
}

static const struct proc_ops isolation_views_pops = {
	.proc_open	= isolation_views_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
	.proc_write	= isolation_views_write,
};


/* Called under isolation_views_lock by both attach and status. */
static struct isolation_view *policy_view_locked(unsigned int inum,
					       bool have_inum)
{
	struct isolation_view *ve, *hit;
	int n;

	if (have_inum)
		return view_find_inum(inum);
	hit = NULL;
	n = 0;
	list_for_each_entry(ve, &isolation_views, link) {
		if (!ve->registered)
			continue;
		n++;
		hit = ve;
	}
	return n == 1 ? hit : NULL;
}

/*
 * Resolve @uid to its container's nsproxy.  Returns one extra ref for
 * the caller (isolation_switch_mntns() consumes it on success; the
 * caller must put it on failure).
 *
 * Policy (config targets section) and registry are joined here -- one
 * truth path, no silent fallback:
 *   <uid>           legacy single-container: the sole registered view
 *                   (-EINVAL if zero or several registered)
 *   <uid> <ns_inum> the view whose mnt_namespace nsfs inode is inum
 *
 *   nsproxy*           success
 *   NULL               uid not in policy (not targeted)
 *   ERR_PTR(-ENOENT)   policy hit, no matching view
 *   ERR_PTR(-EINVAL)   legacy line with 0 or >1 registered views
 */
struct nsproxy *isolation_ns_get(uid_t uid)
{
	struct view_definition *d;
	struct isolation_view *v;
	struct nsproxy *ns = NULL;
	char *targets, *baseline;
	unsigned int inum = 0;
	bool have_inum = false;
	int ret;

	mutex_lock(&isolation_views_lock);
	d = xa_load(&view_uids, uid);
	if (d) {
		if (!d->runtime) {
			mutex_unlock(&isolation_views_lock);
			return ERR_PTR(-ENOENT);
		}
		ns = d->runtime->ns;
		goto pin;
	}
	mutex_unlock(&isolation_views_lock);

	ret = isolation_cfg_get(&targets, &baseline);
	kfree(baseline);
	if (ret || !targets) {
		kfree(targets);
		return NULL;
	}
	ret = isolation_uid_policy(targets, uid, &inum, &have_inum);
	kfree(targets);
	if (ret)
		return NULL;

	mutex_lock(&isolation_views_lock);
	d = xa_load(&view_uids, uid);
	v = d ? d->runtime : policy_view_locked(inum, have_inum);
	if (!v) {
		int err = d || have_inum ? -ENOENT : -EINVAL;

		mutex_unlock(&isolation_views_lock);
		return ERR_PTR(err);
	}
	ns = v->ns;
pin:
	get_nsproxy(ns);
	mutex_unlock(&isolation_views_lock);
	return d ? isolation_app_proxy(ns) : ns;
}
EXPORT_SYMBOL_GPL(isolation_ns_get);

/* S7d gate: is @ns one of the view mount-namespaces? */
bool isolation_ns_is(struct mnt_namespace *mnt_ns)
{
	struct isolation_view *v;
	bool ok = false;

	if (!mnt_ns)
		return false;
	mnt_ns = isolation_owner(mnt_ns);
	rcu_read_lock();
	list_for_each_entry_rcu(v, &isolation_views, link) {
		if (v->ns && v->ns->mnt_ns == mnt_ns) {
			ok = true;
			break;
		}
	}
	rcu_read_unlock();
	return ok;
}

struct nsproxy *isolation_ns_get_by_mntns(struct mnt_namespace *mnt_ns)
{
	struct isolation_view *v;
	struct nsproxy *ns = NULL;

	if (!mnt_ns)
		return NULL;
	mutex_lock(&isolation_views_lock);
	list_for_each_entry(v, &isolation_views, link) {
		if (v->ns && v->ns->mnt_ns == mnt_ns) {
			get_nsproxy(v->ns);
			ns = v->ns;
			break;
		}
	}
	mutex_unlock(&isolation_views_lock);
	return ns;
}
EXPORT_SYMBOL_GPL(isolation_ns_get_by_mntns);

/*
 * isolview mount accounting: fill_super (+1) / put_super (-1).
 * A mount in a not-yet-registered ns creates a count-only entry so the
 * -EBUSY unregister guard works in any SOP order; the gate treats it
 * like a view (mounted ∪ registered).
 */
static int view_mnt_update(struct mnt_namespace *mnt_ns, int delta,
			   struct isolview_res *res, u64 *cookie)
{
	struct view_definition *d = NULL, *entry;
	struct nsproxy *put = NULL;
	struct isolation_view *v;
	int ret = 0;

	if (!mnt_ns || !delta)
		return -EINVAL;
	mutex_lock(&isolation_views_lock);
	v = view_find_ns(mnt_ns);
	if (res) {
		list_for_each_entry(entry, &view_definitions, link) {
			if (entry->res == res) {
				d = entry;
				break;
			}
		}
		if (!d) {
			ret = -ENOENT;
			goto out;
		}
		if (d->runtime && d->runtime != v) {
			ret = -EBUSY;
			goto out;
		}
	}
	if (delta < 0) {
		/* A force-retired superblock must not debit a new runtime. */
		if (!v || (cookie && *cookie != v->cookie)) {
			ret = -ENOENT;
			goto out;
		}
		if (delta < -v->mnt_refs) {
			ret = -EINVAL;
			goto out;
		}
	} else if (!v) {
		put = nsproxy_get_ref(current);
		if (!put || put->mnt_ns != mnt_ns) {
			ret = -ESRCH;
			goto out;
		}
		v = view_create(put);
		if (!v) {
			ret = -ENOMEM;
			goto out;
		}
		put = NULL;
	} else if (v->mnt_refs && v->definition != d) {
		ret = -EBUSY;
		goto out;
	} else if (delta > INT_MAX - v->mnt_refs) {
		ret = -EOVERFLOW;
		goto out;
	}

	if (d) {
		WRITE_ONCE(v->definition, d);
		d->runtime = v;
	}
	if (cookie && delta > 0)
		*cookie = v->cookie;
	v->mnt_refs += delta;
	isol_event(delta > 0 ? "mount" : "umount", "refs=%d", v->mnt_refs);
	if (!v->mnt_refs) {
		if (v->definition) {
			v->definition->runtime = NULL;
			WRITE_ONCE(v->definition, NULL);
		}
		if (!v->registered)
			view_unlink_locked(v);
	}
out:
	mutex_unlock(&isolation_views_lock);
	if (put)
		put_nsproxy(put);
	return ret;
}

int isolation_view_attach(struct mnt_namespace *ns, struct isolview_res *res,
			  u64 *cookie)
{
	if (!cookie)
		return -EINVAL;
	return view_mnt_update(ns, 1, res, cookie);
}
EXPORT_SYMBOL_GPL(isolation_view_attach);

void isolation_view_detach(struct mnt_namespace *ns, u64 cookie)
{
	view_mnt_update(ns, -1, NULL, &cookie);
}
EXPORT_SYMBOL_GPL(isolation_view_detach);

int isolation_view_mnt_ref(struct mnt_namespace *mnt_ns, int delta)
{
	return view_mnt_update(mnt_ns, delta, NULL, NULL);
}
EXPORT_SYMBOL_GPL(isolation_view_mnt_ref);

/* ========== L2: add-back registry (/proc/isolation/proj) ==========
 * One FOREIGN container project id per line -- usage of these projects
 * is added back to live capacity so the foreign container's writes stay
 * invisible.  Everything else (id 0 system bucket, self, Android's own
 * framework projects, unknown ids) stays visible as shared-disk noise. */
#define PROJ_MAX	64
static u32 proj_hide[PROJ_MAX];
static int proj_cnt;
static DEFINE_MUTEX(proj_lock);

long isolation_proj_foreign_delta_blocks(struct super_block *sb)
{
	long delta = 0;
	struct kqid qid;
	int i, ret, guard;

	if (!sb)
		return 0;
	mutex_lock(&proj_lock);
	if (!proj_cnt) {
		mutex_unlock(&proj_lock);
		return 0;
	}
	qid = make_kqid_projid(make_kprojid(&init_user_ns, 0));
	/* qtree_get_next_id finds the first id >= qid, so advance past
	 * each hit or the walk re-samples the same record forever. */
	for (guard = 0; guard < 4096; guard++) {
		u32 id;
		struct kqid found, next;
		bool hide = false;
		struct dquot *dq;

		ret = dquot_get_next_id(sb, &qid);
		if (ret)
			break;
		found = qid;
		id = from_kprojid(&init_user_ns, qid.projid);
		next = make_kqid_projid(make_kprojid(&init_user_ns, id + 1));
		qid = next;
		if (!id)
			continue;
		for (i = 0; i < proj_cnt; i++)
			if (proj_hide[i] == id)
				hide = true;
		if (!hide)
			continue;
		dq = dqget(sb, found);
		if (!IS_ERR(dq)) {
			delta += div_u64(dq->dq_dqb.dqb_curspace,
					 sb->s_blocksize);
			dqput(dq);
		}
	}
	mutex_unlock(&proj_lock);
	return delta;
}

void isolation_view_uids_quota(u64 view_cookie, struct super_block *sb,
			       u64 *blocks_out, u64 *inodes_out)
{
	uid_t uids[64];
	int i, nr = 0;
	u64 blocks = 0, inodes = 0;

	*blocks_out = 0;
	*inodes_out = 0;
	if (!view_cookie || !sb)
		return;

	mutex_lock(&isolation_views_lock);
	{
		struct isolation_view *v;
		struct view_definition *def = NULL;

		list_for_each_entry(v, &isolation_views, link) {
			if (v->cookie == view_cookie) {
				def = v->definition;
				break;
			}
		}
		if (def) {
			unsigned long idx;
			struct view_definition *entry;

			xa_for_each(&view_uids, idx, entry) {
				if (entry == def && nr < ARRAY_SIZE(uids))
					uids[nr++] = (uid_t)idx;
			}
		}
	}
	mutex_unlock(&isolation_views_lock);

	for (i = 0; i < nr; i++) {
		struct dquot *dq;

		dq = dqget(sb, make_kqid_uid(make_kuid(&init_user_ns, uids[i])));
		if (!IS_ERR(dq)) {
			blocks += (dq->dq_dqb.dqb_curspace + 4095ULL) >> 12;
			inodes += dq->dq_dqb.dqb_curinodes;
			dqput(dq);
		}
	}
	*blocks_out = blocks;
	*inodes_out = inodes;
}
EXPORT_SYMBOL_GPL(isolation_view_uids_quota);

static ssize_t isolation_proj_write(struct file *file, const char __user *buf,
				    size_t count, loff_t *ppos)
{
	char kbuf[512], *p;
	u32 ids[PROJ_MAX];
	int n = 0;

	if (count == 0 || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	kbuf[count] = '\0';

	/* "!" = explicit clear verb */
	p = kbuf;
	while (*p == ' ' || *p == '\t')
		p++;
	if (p[0] == '!' && (p[1] == '\0' || p[1] == '\n')) {
		mutex_lock(&proj_lock);
		proj_cnt = 0;
		mutex_unlock(&proj_lock);
		isol_event("proj", "clear");
		pr_info("isolation: proj hide-list cleared\n");
		return count;
	}

	p = kbuf;
	while (p && *p) {
		char *nl = strchr(p, '\n');
		size_t len = nl ? (size_t)(nl - p) : strlen(p);
		char tok[32];
		unsigned int id;

		while (len && (p[len - 1] == '\r' || p[len - 1] == ' '))
			len--;
		if (len) {
			if (n >= PROJ_MAX || len >= sizeof(tok))
				return -EINVAL;
			memcpy(tok, p, len);
			tok[len] = '\0';
			if (kstrtouint(tok, 10, &id))
				return -EINVAL;
			ids[n++] = id;
		}
		if (!nl)
			break;
		p = nl + 1;
	}

	mutex_lock(&proj_lock);
	memcpy(proj_hide, ids, n * sizeof(u32));
	proj_cnt = n;
	mutex_unlock(&proj_lock);
	isol_event("proj", "n=%d", n);
	pr_info("isolation: proj hide-list %d ids\n", n);
	return count;
}

static const struct proc_ops isolation_proj_pops = {
	.proc_write	= isolation_proj_write,
};

/* Keep mount IDs consistent across statx, fdinfo and mountinfo replay.
 * Index the captured IDs by sb->s_dev. View instances use the captured
 * device number, and bind mounts share their superblock's key.
 * Multiple instances can register the same device map idempotently.
 * Look up IDs for view readers only. Host readers get -1 to use native IDs. */
#define GOLDEN_MNT_MAX 256
static struct {
	dev_t	dev;
	int	mnt_id;
} golden_mnt[GOLDEN_MNT_MAX];
static int golden_cnt;
static DEFINE_SPINLOCK(golden_lock);

void isolation_golden_register_dev(dev_t dev, int mnt_id)
{
	int i;

	spin_lock(&golden_lock);
	for (i = 0; i < golden_cnt; i++) {
		if (golden_mnt[i].dev == dev) {
			golden_mnt[i].mnt_id = mnt_id;
			spin_unlock(&golden_lock);
			return;
		}
	}
	if (golden_cnt < GOLDEN_MNT_MAX) {
		golden_mnt[golden_cnt].dev = dev;
		golden_mnt[golden_cnt].mnt_id = mnt_id;
		golden_cnt++;
	}
	spin_unlock(&golden_lock);
}

static bool view_reader_matches(bool anonymous_only);

int isolation_golden_mnt_id(struct path *path)
{
	dev_t dev;
	int i, ret = -1;

	if (!view_reader_matches(true))
		return -1;
	if (!path || !path->mnt || !path->mnt->mnt_sb)
		return -1;
	dev = path->mnt->mnt_sb->s_dev;
	spin_lock(&golden_lock);
	for (i = 0; i < golden_cnt; i++) {
		if (golden_mnt[i].dev == dev) {
			ret = golden_mnt[i].mnt_id;
			break;
		}
	}
	spin_unlock(&golden_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(isolation_golden_mnt_id);

/* ========== golden uts (/proc/isolation/uts) ==========
 * Two text lines pushed at deploy from the ktrace-frozen capture:
 *   line 1: release  (ktrace /proc/sys/kernel/osrelease)
 *   line 2: version  (banner trailer of ktrace /proc/version)
 * newuname() replays both for readers in the registered ns so the
 * live kernel build identity (-dirty, build host, build date) never
 * reaches the isolated view.  Write-once per deploy; empty state =
 * passthrough (negative control).
 */
#define UTS_FIELD_LEN 65
static char uts_golden_release[UTS_FIELD_LEN];
static char uts_golden_version[UTS_FIELD_LEN];
static bool uts_have;
static DEFINE_MUTEX(uts_lock);

static ssize_t isolation_uts_write(struct file *file,
				   const char __user *buf,
				   size_t count, loff_t *ppos)
{
	char kbuf[256], *p, *nl, *ver;
	int ne = 0;

	if (count == 0 || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	kbuf[count] = '\0';

	/* "!" = explicit clear verb */
	p = kbuf;
	while (*p == ' ' || *p == '\t')
		p++;
	if (p[0] == '!' && (p[1] == '\0' || p[1] == '\n')) {
		mutex_lock(&uts_lock);
		memset(uts_golden_release, 0, sizeof(uts_golden_release));
		memset(uts_golden_version, 0, sizeof(uts_golden_version));
		uts_have = false;
		mutex_unlock(&uts_lock);
		isol_event("uts", "clear");
		pr_info("isolation: golden uts cleared\n");
		return count;
	}

	/* validate shape first: 1-2 non-empty lines, each < UTS_FIELD_LEN */
	p = kbuf;
	while (*p) {
		char *e = strchr(p, '\n');
		size_t l = e ? (size_t)(e - p) : strlen(p);

		while (l && (p[l - 1] == '\r' || p[l - 1] == ' '))
			l--;
		if (l) {
			if (l >= UTS_FIELD_LEN || ++ne > 2)
				return -EINVAL;
		}
		if (!e)
			break;
		p = e + 1;
	}
	if (ne < 1)
		return -EINVAL;

	mutex_lock(&uts_lock);
	memset(uts_golden_release, 0, sizeof(uts_golden_release));
	memset(uts_golden_version, 0, sizeof(uts_golden_version));
	p = kbuf;
	nl = strchr(p, '\n');
	if (nl) {
		*nl = '\0';
		strscpy(uts_golden_release, p, UTS_FIELD_LEN);
		ver = nl + 1;
		nl = strchr(ver, '\n');
		if (nl)
			*nl = '\0';
		if (*ver)
			strscpy(uts_golden_version, ver, UTS_FIELD_LEN);
	} else {
		strscpy(uts_golden_release, p, UTS_FIELD_LEN);
	}
	uts_have = uts_golden_release[0] != '\0';
	mutex_unlock(&uts_lock);
	isol_event("uts", "set=%d", uts_have);
	pr_info("isolation: golden uts set (%d)\n", uts_have);
	return count;
}

static const struct proc_ops isolation_uts_pops = {
	.proc_write	= isolation_uts_write,
};

void isolation_uts_fill(struct new_utsname *name)
{
	if (!isolation_view_reader())
		return;
	if (isolview_uts_fill(name))
		return;
	mutex_lock(&uts_lock);
	if (uts_have) {
		memcpy(name->release, uts_golden_release,
		       sizeof(name->release));
		memcpy(name->version, uts_golden_version,
		       sizeof(name->version));
	}
	mutex_unlock(&uts_lock);
}
EXPORT_SYMBOL_GPL(isolation_uts_fill);

/* ========== status readout (/proc/isolation/status) ==========
 * Frontend read source: container registry, golden-uts state and
 * policy join in one snapshot.  Command ports (ns/proj/uts) stay
 * write-only (0200 verbs); this node is the single read face.
 *
 * Format v2 -- the header line freezes semantics, bump vN on change:
 *   #ISOL_STATUS v2
 *   cfg_bytes <n>          raw config length as loaded
 *   cfg_targets <n>        policy lines (non-empty, non-comment)
 *   cfg_baseline <n>       baseline lines (non-empty, non-comment)
 *   uts_have <0|1>
 *   uts_release <str>      golden values (empty when uts_have=0)
 *   uts_version <str>
 *   views <n>              registry entries (registered | count-only)
 *   V <ns_inum> <registered 0|1> <mnt_refs>
 *   I <maj:min> <scope>\t<base>\t<delta>\t<nodes>\t<live>\t<servelist>   (per live instance)
 *   bind <n>               policy uids resolved to a view
 *   C <uid> <ns_inum> <registered> <mnt_refs>
 *   proj <n>
 *   P <id>
 *
 * C rows include explicit bindings, which take precedence over config
 * lines for the same UID. cfg_targets still counts only config lines.
 *
 * Locking: per-segment (cfg -> uts -> views -> proj), each segment
 * internally consistent, never nested, cross-segment atomicity not
 * promised (ops snapshot, not a transaction).
 */

/* Definition of the single policy-line parser (contract above). */
static int isolation_policy_parse_line(const char *line, size_t len, uid_t *uid,
				       unsigned int *inum, bool *have_inum)
{
	char tok[32];
	unsigned int val;
	size_t ulen;

	while (len && (*line == ' ' || *line == '\t')) {
		line++;
		len--;
	}
	while (len && (line[len - 1] == '\r' || line[len - 1] == ' '))
		len--;
	if (!len || line[0] == '#')
		return -ENOENT;

	ulen = 0;
	while (ulen < len && line[ulen] != ' ' && line[ulen] != '\t')
		ulen++;
	if (!ulen || ulen >= sizeof(tok))
		return -EINVAL;
	memcpy(tok, line, ulen);
	tok[ulen] = '\0';
	if (kstrtouint(tok, 10, &val))
		return -EINVAL;
	*uid = val;

	line += ulen;
	len -= ulen;
	while (len && (*line == ' ' || *line == '\t')) {
		line++;
		len--;
	}
	*have_inum = false;
	*inum = 0;
	if (len) {
		if (len >= sizeof(tok))
			return -EINVAL;
		memcpy(tok, line, len);
		tok[len] = '\0';
		if (kstrtouint(tok, 10, inum))
			return -EINVAL;
		*have_inum = true;
	}
	return 0;
}

static int status_count_lines(const char *s, bool skip_comments)
{
	const char *p = s;
	int n = 0;

	while (p && *p) {
		const char *nl = strchr(p, '\n');
		size_t len = nl ? (size_t)(nl - p) : strlen(p);

		while (len && (p[len - 1] == '\r' || p[len - 1] == ' '))
			len--;
		if (len && (!skip_comments || p[0] != '#'))
			n++;
		if (!nl)
			break;
		p = nl + 1;
	}
	return n;
}

/* caller holds isolation_views_lock; @emit=false counts only (the
 * "bind N" line must precede the C rows). */
static int status_bind_rows(struct seq_file *m, const char *targets, bool emit)
{
	struct view_definition *d;
	unsigned long index;
	const char *p = targets;
	int hitn = 0;

	xa_for_each(&view_uids, index, d) {
		struct isolation_view *hit = d->runtime;

		if (!hit)
			continue;
		hitn++;
		if (emit)
			seq_printf(m, "C %u %u %d %d\n", (uid_t)index,
				   from_mnt_ns(hit->ns->mnt_ns)->inum,
				   hit->registered, hit->mnt_refs);
	}

	while (p && *p) {
		const char *nl = strchr(p, '\n');
		size_t len = nl ? (size_t)(nl - p) : strlen(p);
		struct isolation_view *hit;
		unsigned int inum;
		bool have_inum;
		uid_t uid;

		if (!isolation_policy_parse_line(p, len, &uid, &inum, &have_inum)) {
			hit = xa_load(&view_uids, uid) ? NULL :
				policy_view_locked(inum, have_inum);
			if (hit) {
				hitn++;
				if (emit)
					seq_printf(m, "C %u %u %d %d\n",
						   (unsigned int)uid,
						   from_mnt_ns(hit->ns->mnt_ns)->inum,
						   hit->registered ? 1 : 0,
						   hit->mnt_refs);
			}
		}
		if (!nl)
			break;
		p = nl + 1;
	}
	return hitn;
}

/* Print an I row for isolview_iter_instances. */
static int status_instance_row(const struct isolview_inst_info *inst, void *ctx)
{
	struct seq_file *m = ctx;

	seq_printf(m, "I %u:%u %s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n",
		   MAJOR(inst->sdev), MINOR(inst->sdev),
		   inst->scope, inst->base, inst->delta,
		   inst->nodes, inst->live, inst->servelist,
		   inst->boot_id ? inst->boot_id : "",
		   inst->dyn ? inst->dyn : "",
		   inst->space ? inst->space : "");
	return 0;
}

static int isolation_status_show(struct seq_file *m, void *v)
{
	char *targets = NULL, *baseline = NULL;
	char rel[UTS_FIELD_LEN], ver[UTS_FIELD_LEN];
	struct isolation_view *ve;
	size_t cfg_len;
	bool have_uts;
	int t_cnt = 0, b_cnt = 0, v_cnt = 0, hitn, i;

	mutex_lock(&isolation_cfg_lock);
	cfg_len = isolation_cfg_len;
	mutex_unlock(&isolation_cfg_lock);
	isolation_cfg_get(&targets, &baseline);

	if (targets)
		t_cnt = status_count_lines(targets, true);
	if (baseline)
		b_cnt = status_count_lines(baseline, true);

	mutex_lock(&uts_lock);
	have_uts = uts_have;
	if (uts_have) {
		strscpy(rel, uts_golden_release, sizeof(rel));
		strscpy(ver, uts_golden_version, sizeof(ver));
	}
	mutex_unlock(&uts_lock);
	if (!have_uts) {
		rel[0] = '\0';
		ver[0] = '\0';
	}

	seq_printf(m, "#ISOL_STATUS v3\n");
	seq_printf(m, "cfg_bytes %zu\n", cfg_len);
	seq_printf(m, "cfg_targets %d\n", t_cnt);
	seq_printf(m, "cfg_baseline %d\n", b_cnt);
	seq_printf(m, "uts_have %d\n", have_uts ? 1 : 0);
	seq_printf(m, "uts_release %s\n", rel);
	seq_printf(m, "uts_version %s\n", ver);

	/* views segment: snapshot under the lock (with nsproxy pins),
	 * print outside -- isolview_iter_instances takes s_umount and
	 * fill_super nests views_lock under s_umount, never the reverse. */
	{
		struct status_snap {
			unsigned int inum;
			int registered;
			int mnt_refs;
			struct nsproxy *ns;
		} *snap = NULL;
		int i = 0;

		mutex_lock(&isolation_views_lock);
		list_for_each_entry(ve, &isolation_views, link)
			v_cnt++;
		if (v_cnt) {
			snap = kcalloc(v_cnt, sizeof(*snap), GFP_KERNEL);
			if (!snap) {
				mutex_unlock(&isolation_views_lock);
				kfree(targets);
				kfree(baseline);
				return -ENOMEM;
			}
		}
		list_for_each_entry(ve, &isolation_views, link) {
			snap[i].inum = from_mnt_ns(ve->ns->mnt_ns)->inum;
			snap[i].registered = ve->registered;
			snap[i].mnt_refs = ve->mnt_refs;
			snap[i].ns = ve->ns;
			get_nsproxy(snap[i].ns);
			i++;
		}
		mutex_unlock(&isolation_views_lock);

		seq_printf(m, "views %d\n", v_cnt);
		seq_printf(m, "isolview_active %d\n", isolview_active_instances());
		for (i = 0; i < v_cnt; i++) {
			seq_printf(m, "V %u %d %d\n", snap[i].inum,
				   snap[i].registered, snap[i].mnt_refs);
			isolview_iter_instances(snap[i].ns->mnt_ns,
						status_instance_row, m);
		}
		for (i = 0; i < v_cnt; i++)
			put_nsproxy(snap[i].ns);
		kfree(snap);
	}

	mutex_lock(&isolation_views_lock);
	hitn = status_bind_rows(m, targets, false);
	seq_printf(m, "bind %d\n", hitn);
	status_bind_rows(m, targets, true);
	mutex_unlock(&isolation_views_lock);

	mutex_lock(&proj_lock);
	seq_printf(m, "proj %d\n", proj_cnt);
	for (i = 0; i < proj_cnt; i++)
		seq_printf(m, "P %u\n", proj_hide[i]);
	mutex_unlock(&proj_lock);

	kfree(targets);
	kfree(baseline);
	return 0;
}

static int isolation_status_open(struct inode *inode, struct file *file)
{
	return single_open(file, isolation_status_show, NULL);
}

static const struct proc_ops isolation_status_pops = {
	.proc_open	= isolation_status_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

/*
 * Zygote process names observed on Pixel 8 Pro / Android 17:
 *   main          (zygote64, cmdline zygote64, ppid 1)
 *   zygote_next   (ppid 1)
 *   webview_zygote (ppid zygote64)
 * An app being specialised has one of these as real_parent.
 * Grandparent must be init, or (for webview) another zygote —
 * this excludes unrelated processes that merely share a comm.
 */
static bool isolation_comm_match(const char *comm, const char *name)
{
	return strncmp(comm, name, TASK_COMM_LEN) == 0;
}

static bool isolation_is_zygote_comm(const char *comm)
{
	return isolation_comm_match(comm, "main") ||
	       isolation_comm_match(comm, "zygote_next") ||
	       isolation_comm_match(comm, "webview_zygote");
}

static bool isolation_is_zygote_child(void)
{
	struct task_struct *parent = current->real_parent;
	struct task_struct *gparent;
	bool ret = false;

	if (!parent)
		return false;

	rcu_read_lock();
	if (isolation_is_zygote_comm(parent->comm)) {
		gparent = parent->real_parent;
		if (gparent && (gparent->pid == 1 ||
		    isolation_is_zygote_comm(gparent->comm)))
			ret = true;
	}
	rcu_read_unlock();

	return ret;
}

/* The gate may run inside a filesystem iterate actor (atomic context),
 * so it must stay lockless.  A view entry pins its nsproxy, which pins
 * the mnt_namespace; the pointer is compare-only, never dereferenced
 * beyond that -- no lock, no UAF window.  Retired entries outlive every
 * reader via the retire work in view_unlink_locked(). */
/* S12: the single view-reader predicate for every identity
 * and visibility hook.  Lockless and safe in atomic context.
 * Semantics: the reader is in ANY isolated view mount namespace
 * (registered ∪ mounted), not a particular uid -- nsenter(8)
 * judging therefore sees the same replay the app does. */
static bool view_reader_matches(bool anonymous_only)
{
	struct nsproxy *n = current->nsproxy;
	struct isolation_view *v;
	bool ok = false;

	if (!n)
		return false;
	rcu_read_lock();
	list_for_each_entry_rcu(v, &isolation_views, link) {
		if (v->ns->mnt_ns == isolation_owner(n->mnt_ns)) {
			ok = !anonymous_only || !READ_ONCE(v->definition);
			break;
		}
	}
	rcu_read_unlock();
	return ok;
}

bool isolation_current_data_mount(struct vfsmount *mnt)
{
	return current->nsproxy && isolation_data_mount(current->nsproxy->mnt_ns, mnt);
}

bool isolation_private_reader(void)
{
	return current->isol_view_ns && current->nsproxy &&
	       current->nsproxy->mnt_ns != current->isol_view_ns;
}

bool isolation_view_reader(void)
{
	return view_reader_matches(false);
}
EXPORT_SYMBOL_GPL(isolation_view_reader);


void isolation_handle_setid(uid_t uid)
{
	if (!isolation_is_zygote_child())
		return;

	isol_event("attach", "uid=%u", uid);
	pr_info("isolation: setid uid=%u pid=%d comm=%s\n",
		uid, task_pid_nr(current), current->comm);

	isolation_container_build(uid);

	if (isolation_handler)
		isolation_handler(uid);
}
EXPORT_SYMBOL_GPL(isolation_handle_setid);

static int __init isolation_init(void)
{
	struct proc_dir_entry *dir, *ent;

	isolation_cfg_buf = (char *)__get_free_pages(GFP_KERNEL | __GFP_ZERO,
						    ISOL_CFG_ORDER);
	if (!isolation_cfg_buf) {
		pr_err("isolation: config buffer alloc failed\n");
		return -ENOMEM;
	}

	dir = proc_mkdir("isolation", NULL);
	if (!dir) {
		free_pages((unsigned long)isolation_cfg_buf, ISOL_CFG_ORDER);
		isolation_cfg_buf = NULL;
		return -ENOMEM;
	}

	ent = proc_create("config", 0600, dir, &isolation_cfg_pops);
	if (!ent) {
		proc_remove(dir);
		free_pages((unsigned long)isolation_cfg_buf, ISOL_CFG_ORDER);
		isolation_cfg_buf = NULL;
		return -ENOMEM;
	}

	ent = proc_create("ns", 0200, dir, &isolation_ns_pops);
	if (!ent) {
		proc_remove(dir);
		free_pages((unsigned long)isolation_cfg_buf, ISOL_CFG_ORDER);
		isolation_cfg_buf = NULL;
		return -ENOMEM;
	}

	ent = proc_create("views", 0600, dir, &isolation_views_pops);
	if (!ent) {
		proc_remove(dir);
		free_pages((unsigned long)isolation_cfg_buf, ISOL_CFG_ORDER);
		isolation_cfg_buf = NULL;
		return -ENOMEM;
	}

	proc_create("proj", 0200, dir, &isolation_proj_pops);

	proc_create("uts", 0200, dir, &isolation_uts_pops);

	proc_create("status", 0400, dir, &isolation_status_pops);

	proc_create("events", 0400, dir, &isolation_events_pops);

	pr_info("isolation: config buffer ready (%d KiB)\n",
		ISOL_CFG_SIZE / 1024);
	return 0;
}
late_initcall(isolation_init);
