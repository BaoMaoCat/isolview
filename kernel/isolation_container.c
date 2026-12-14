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
