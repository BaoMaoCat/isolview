// SPDX-License-Identifier: GPL-2.0
/*
 * IsolView: Android kernel-level filesystem view isolation
 * Copyright (C) 2026 BaoMaoCat
 *
 * kernel/isolation_container.c - attach pre-built mount namespace
 *
 * Path C: userspace (root) pre-builds each curated mount namespace
 * (unshare + MS_PRIVATE + cleanup) and registers it via
 * /proc/isolation/ns.  Policy (which uid lands in which container)
 * lives in /proc/isolation/config targets: "<uid>" (legacy sole) or
 * "<uid> <ns_inum>".  The kernel trigger path only attaches with
 * isolation_switch_mntns() - no mount ops here, so SELinux
 * kernel-domain cap restrictions do not apply (switch_task_namespaces
 * has no capability check).
 */
#include <linux/cred.h>
#include <linux/mm.h>
#include <linux/mnt_namespace.h>
#include <linux/init_task.h>
#include <linux/isolation.h>
#include <linux/nsproxy.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/err.h>
#include <linux/printk.h>
#include <linux/kernel.h>

int isolation_container_build(uid_t uid)
{
	struct nsproxy *ns;
	int ret;

	/* isolation_ns_get() joins config policy against the view
	 * registry: NULL = not targeted, ERR_PTR = policy/registry miss. */
	ns = isolation_ns_get(uid);
	if (IS_ERR(ns)) {
		pr_warn("isolation: container lookup uid=%u ret=%ld\n",
			uid, PTR_ERR(ns));
		return PTR_ERR(ns);
	}
	if (!ns) {
		pr_debug("isolation: uid=%u not targeted\n", uid);
		return 0;
	}

	/* isolation_switch_mntns() also re-roots fs->root/pwd; a bare
	 * switch_task_namespaces() would leave stale vfsmounts and hang
	 * the app at startup (verified: "failed to attach").  On success
	 * it consumes the nsproxy ref; on failure we must drop it. */
	ret = isolation_switch_mntns(ns);
	if (ret) {
		put_nsproxy(ns);
		pr_warn("isolation: ns switch failed: uid=%u ret=%d\n",
			uid, ret);
		return ret;
	}
	pr_info("isolation: container uid=%u ns-attached\n", uid);
	return 0;
}

/* Multiple ART threads may issue PR_SET_NAME concurrently. */
static DEFINE_MUTEX(isolation_group_lock);

void isolation_handle_isolated_name(void)
{
	uid_t uid, appid;
	struct mnt_namespace *mnt_ns;
	struct nsproxy *ns;
	char cmd[128], *colon;
	int len, ret;

	if (READ_ONCE(current->isol_view_ns))
		return;
	uid = from_kuid_munged(&init_user_ns, current_uid());
	appid = uid % 100000U;
	if (appid < 90000U || appid > 99999U)
		return;
	len = get_cmdline(current, cmd, sizeof(cmd) - 1);
	if (len <= 0)
		return;
	if (len >= (int)sizeof(cmd))
		len = sizeof(cmd) - 1;
	cmd[len] = '\0';
	colon = strchr(cmd, ':');
	if (colon)
		*colon = '\0';
	if (!cmd[0])
		return;
	mnt_ns = isolview_find_ns_for_pkg(cmd);
	if (!mnt_ns)
		return;
	ns = isolation_ns_get_by_mntns(mnt_ns);
	put_mnt_ns(mnt_ns);
	if (!ns)
		return;
	mutex_lock(&isolation_group_lock);
	if (READ_ONCE(current->isol_view_ns)) {
		put_nsproxy(ns);
		goto unlock;
	}
	ns = isolation_app_proxy(ns);
	if (IS_ERR(ns)) {
		pr_err("isolation: isolated private mounts uid=%u ret=%ld\n",
		       uid, PTR_ERR(ns));
		goto unlock;
	}
	ret = isolation_switch_mntns_group(ns);
	if (ret) {
		put_nsproxy(ns);
		pr_warn("isolation: isolated attach failed pkg=%s uid=%u ret=%d\n",
			cmd, uid, ret);
		goto unlock;
	}
	pr_info("isolation: isolated pkg=%s uid=%u pid=%d ns-attached\n",
		cmd, uid, task_pid_nr(current));
unlock:
	mutex_unlock(&isolation_group_lock);
}
EXPORT_SYMBOL_GPL(isolation_handle_isolated_name);
