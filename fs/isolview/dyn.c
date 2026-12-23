// SPDX-License-Identifier: GPL-2.0
/*
 * IsolView: dynamic telemetry content generation / view-driven synthesis (F2)
 * Copyright (C) 2026 BaoMaoCat
 */
#include <linux/cred.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/fs_struct.h>
#include <linux/isolation.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/mm.h>
#include <linux/mm_types.h>
#include <linux/mount.h>
#include <linux/mutex.h>
#include <linux/nsproxy.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/string.h>
#include <linux/sysinfo.h>
#include <linux/timekeeping.h>
#include <linux/uio.h>
#include <linux/uuid.h>

#include "isolview.h"

#define ISO_DYN_BUF_MAX		(32 * 1024)
#define ISO_DYN_MEMINFO_MAX	(16 * 1024)
#define ISO_DYN_STAT_MAX	(24 * 1024)
#define ISO_DYN_SMALL_MAX	512

#define ISO_DYN_MAX_CLUSTERS	16
#define ISO_DYN_MAX_OPPS	32
#define ISO_DYN_MAX_TRACK	64
#define ISO_DYN_SAMPLE_NS	(250ULL * NSEC_PER_MSEC)

struct iso_dyn_opp {
	u32	freqs[ISO_DYN_MAX_OPPS];
	u64	time_in_state_cs[ISO_DYN_MAX_OPPS];
	u32	count;
	u32	n_cpus;
	u32	ema_util;
	u32	cur_freq;
	u32	last_idx;
	u32	total_trans;
};

struct iso_dyn_pid_sample {
	pid_t	tgid;
	u64	exec_ns;
};

struct iso_dyn_state {
	struct mutex			lock;
	u64				last_sample_ns;
	u64				view_anon_kb;
	u64				view_file_kb;
	u64				view_shmem_kb;
	u64				view_swap_kb;
	u32				view_procs;
	u32				view_runnable;
	u32				view_nr_threads;
	u32				view_last_pid;
	u32				view_procs_seen;
	u32				ncpus;
	u32				max_cpu_util;
	u32				load1_x100;
	u32				load5_x100;
	u32				load15_x100;
	u64				cpu_user_cs[ISO_DYN_MAX_CLUSTERS];
	u64				cpu_sys_cs[ISO_DYN_MAX_CLUSTERS];
	u64				cpu_idle_cs[ISO_DYN_MAX_CLUSTERS];
	u64				total_busy_cs;
	u64				total_intr;
	u64				total_ctxt;
	u64				total_softirq;
	bool				stat_inited;
	s64				boot_btime;
	u64				dt_rem_ns;
	struct iso_dyn_opp		cpu_pol[ISO_DYN_MAX_CLUSTERS];
	u8				cpu_to_pol[ISO_DYN_MAX_CLUSTERS];
	struct iso_dyn_opp		gpu;
	u64				prev_gpu_mem_bytes;
	struct iso_dyn_pid_sample	prev[ISO_DYN_MAX_TRACK];
	u32				prev_nr;
	/* Scratch buffers kept off kernel stack (guarded by lock). */
	struct iso_dyn_pid_sample	cur[ISO_DYN_MAX_TRACK];
	u64				pol_delta[ISO_DYN_MAX_CLUSTERS];
};

struct iso_dyn_mem_stats {
	u64	total_kb;
	u64	free_kb;
	u64	avail_kb;
	u64	buf_kb;
	u64	cached_kb;
	u64	anon_kb;
	u64	shmem_kb;
	u64	slab_kb;
	u64	srecl_kb;
	u64	sunrecl_kb;
	u64	active_anon_kb;
	u64	inactive_anon_kb;
	u64	active_file_kb;
	u64	inactive_file_kb;
	u64	swap_total_kb;
	u64	swap_free_kb;
	u64	mapped_kb;
	u64	kstack_kb;
	u64	ptables_kb;
	u64	committed_kb;
	u64	commit_lim_kb;
};

struct iso_dyn_file {
	struct mutex	lock;
	char		*buf;
	size_t		len;
	bool		populated;
};

struct iso_dyn_entry {
	const char	*path;
	u8		kind;
	u8		idx;
};

static const struct iso_dyn_entry iso_dyn_table[] = {
	{ "/proc/meminfo",	ISO_DYN_MEMINFO,	0 },
	{ "/proc/uptime",	ISO_DYN_UPTIME,		0 },
	{ "/proc/stat",		ISO_DYN_STAT,		0 },
	{ "/proc/loadavg",	ISO_DYN_LOADAVG,	0 },
	{ "/proc/sys/kernel/random/uuid", ISO_DYN_UUID, 0 },
	{ "/sys/devices/virtual/thermal/thermal_zone0/temp",
	  ISO_DYN_THERMAL_TEMP, 0 },
	{ "/sys/devices/virtual/thermal/thermal_zone1/temp",
	  ISO_DYN_THERMAL_TEMP, 1 },
	{ "/sys/devices/virtual/thermal/thermal_zone2/temp",
	  ISO_DYN_THERMAL_TEMP, 2 },
};

static int iso_u32_cmp(const void *a, const void *b)
{
	u32 va = *(const u32 *)a;
	u32 vb = *(const u32 *)b;

	return (va > vb) - (va < vb);
}

static ssize_t iso_dyn_read_host_path(struct isolview_info *info,
				      const char *path,
				      char *out_buf, size_t max_len)
{
	struct file *f;
	const struct cred *old;
	const struct path *anchor;
	const char *rel;
	loff_t pos = 0;
	size_t got = 0;
	ssize_t n;

	if (!out_buf || max_len < 2)
		return -EINVAL;
	if (!strncmp(path, "/sys/", 5) && info->sys_root.dentry) {
		anchor = &info->sys_root;
		rel = path + 5;
	} else if (info->real_root.dentry) {
		anchor = &info->real_root;
		rel = path;
	} else {
		return -ENOENT;
	}
	while (*rel == '/')
		rel++;
	old = override_creds(info->cred);
	f = file_open_root(anchor, rel, O_RDONLY, 0);
	if (IS_ERR(f)) {
		revert_creds(old);
		return PTR_ERR(f);
	}
	while (got < max_len - 1) {
		n = kernel_read(f, out_buf + got, max_len - 1 - got, &pos);
		if (n <= 0)
			break;
		got += n;
	}
	fput(f);
	revert_creds(old);
	out_buf[got] = '\0';
	return (ssize_t)got;
}

static unsigned int iso_dyn_parse_u32_list(const char *raw, u32 *out,
					   unsigned int max_n)
{
	const char *p = raw;
	unsigned int n = 0;

	while (*p && n < max_n) {
		u64 v = 0;

		while (*p && (*p < '0' || *p > '9'))
			p++;
		if (!*p)
			break;
		while (*p >= '0' && *p <= '9') {
			v = v * 10ULL + (*p - '0');
			p++;
		}
		if (v < U32_MAX)
			out[n++] = (u32)v;
	}
	return n;
}

static u32 iso_dyn_util_to_freq(const struct iso_dyn_opp *opp, u32 util)
{
	u32 idx;

	if (!opp->count)
		return 0;
	if (opp->count == 1)
		return opp->freqs[0];
	idx = (util * (opp->count - 1) + 50U) / 100U;
	if (idx >= opp->count)
		idx = opp->count - 1;
	return opp->freqs[idx];
}

static u32 iso_dyn_ema_asym(u32 old_val, u32 new_val)
{
	/* Ramp up fast (70/30), ramp down slowly (35/65) like schedutil. */
	if (new_val >= old_val)
		return (new_val * 70U + old_val * 30U + 50U) / 100U;
	return (new_val * 35U + old_val * 65U + 50U) / 100U;
}

static void iso_dyn_sample_view(struct isolview_info *info)
{
	struct iso_dyn_state *st = info->dyn.state;
	struct mnt_namespace *target_ns;
	struct task_struct *p, *t;
	u64 now, dt_ns, anon_pg = 0, file_pg = 0, shmem_pg = 0, swap_pg = 0;
	u32 cur_nr = 0, procs = 0, max_cpu_util = 0;
	u32 runnable = 0, nr_threads = 0, last_pid = 0;
	u64 gpu_mem_bytes = 0, step_busy_cs = 0;
	u32 gpu_active = 0;
	u32 i, j, pol, c;
	bool first_sample;
	u64 dt_cs, total_ns;
	pid_t *tgids = NULL;
	char buf[160];

	if (!st)
		return;

	mutex_lock(&st->lock);
	now = ktime_get_boottime_ns();
	if (st->last_sample_ns && now >= st->last_sample_ns &&
	    now - st->last_sample_ns < ISO_DYN_SAMPLE_NS) {
		mutex_unlock(&st->lock);
		return;
	}
	first_sample = (st->last_sample_ns == 0);
	dt_ns = first_sample ? ISO_DYN_SAMPLE_NS :
		(now > st->last_sample_ns ? now - st->last_sample_ns : 1ULL);

	target_ns = info->view_ns;
	if (!target_ns && current->nsproxy)
		target_ns = current->nsproxy->mnt_ns;
	if (!target_ns) {
		mutex_unlock(&st->lock);
		return;
	}

	memset(st->pol_delta, 0, sizeof(st->pol_delta));

	rcu_read_lock();
	for_each_process(p) {
		struct mnt_namespace *owner = READ_ONCE(p->isol_view_ns);
		struct mm_struct *mm;
		u64 proc_exec_ns = 0;
		u32 pw[ISO_DYN_MAX_CLUSTERS];
		u32 pw_sum = 0;
		pid_t tgid;

		if (owner && owner != target_ns)
			continue;

		task_lock(p);
		if (!p->nsproxy || isolation_owner(p->nsproxy->mnt_ns) != target_ns) {
			task_unlock(p);
			continue;
		}
		procs++;
		nr_threads += get_nr_threads(p);
		mm = p->mm;
		if (mm) {
			anon_pg += get_mm_counter(mm, MM_ANONPAGES);
			file_pg += get_mm_counter(mm, MM_FILEPAGES);
			shmem_pg += get_mm_counter(mm, MM_SHMEMPAGES);
			swap_pg += get_mm_counter(mm, MM_SWAPENTS);
		}
		memset(pw, 0, sizeof(pw));
		tgid = p->tgid;
		if ((u32)tgid > last_pid)
			last_pid = (u32)tgid;
		for_each_thread(p, t) {
			unsigned int tc = task_cpu(t);
			u8 tp;
			u32 w;
			bool running = (READ_ONCE(t->__state) == TASK_RUNNING);

			proc_exec_ns += t->se.sum_exec_runtime;
			if (running)
				runnable++;
			if (tc >= ISO_DYN_MAX_CLUSTERS)
				tc = ISO_DYN_MAX_CLUSTERS - 1;
			tp = st->cpu_to_pol[tc];
			if (tp >= ISO_DYN_MAX_CLUSTERS)
				tp = 0;
			w = running ? 4U : 1U;
			pw[tp] += w;
			pw_sum += w;
		}
		task_unlock(p);

		if (cur_nr < ISO_DYN_MAX_TRACK) {
			st->cur[cur_nr].tgid = tgid;
			st->cur[cur_nr].exec_ns = proc_exec_ns;
			cur_nr++;
		}

		if (!first_sample && pw_sum > 0) {
			u64 prev_ns = proc_exec_ns;
			bool found = false;

			for (j = 0; j < st->prev_nr; j++) {
				if (st->prev[j].tgid == tgid) {
					prev_ns = st->prev[j].exec_ns;
					found = true;
					break;
				}
			}
			if (found && proc_exec_ns > prev_ns) {
				u64 delta = proc_exec_ns - prev_ns;

				for (pol = 0; pol < ISO_DYN_MAX_CLUSTERS; pol++) {
					if (!pw[pol])
						continue;
					st->pol_delta[pol] +=
						div64_u64(delta * pw[pol], pw_sum);
				}
			}
		}
	}
	rcu_read_unlock();

	/* Save process exec snapshot for next window. */
	memcpy(st->prev, st->cur, cur_nr * sizeof(st->cur[0]));
	st->prev_nr = cur_nr;

	total_ns = dt_ns + st->dt_rem_ns;
	dt_cs = div64_u64_rem(total_ns, 10ULL * NSEC_PER_MSEC, &st->dt_rem_ns);

	/* Convert per-cluster deltas into smoothed OPP frequencies. */
	for (pol = 0; pol < ISO_DYN_MAX_CLUSTERS; pol++) {
		struct iso_dyn_opp *opp = &st->cpu_pol[pol];
		u64 cap_ns;
		u32 raw_util;

		if (!opp->count)
			continue;
		cap_ns = dt_ns * (opp->n_cpus ? opp->n_cpus : 1U);
		if (!cap_ns)
			cap_ns = 1ULL;
		raw_util = (u32)min_t(u64,
				      div64_u64(st->pol_delta[pol] * 100ULL, cap_ns),
				      100ULL);
		if (first_sample)
			opp->ema_util = raw_util;
		else
			opp->ema_util = iso_dyn_ema_asym(opp->ema_util, raw_util);
		{
			u32 new_idx = (opp->count <= 1) ? 0 :
				min_t(u32,
				      (opp->ema_util * (opp->count - 1) + 50U) / 100U,
				      opp->count - 1);

			opp->time_in_state_cs[opp->last_idx] += dt_cs;
			if (!first_sample && new_idx != opp->last_idx)
				opp->total_trans++;
			opp->last_idx = new_idx;
			opp->cur_freq = opp->freqs[new_idx];
		}
		if (opp->ema_util > max_cpu_util)
			max_cpu_util = opp->ema_util;
	}

	/* Update view-local stat, uptime-idle, and loadavg counters. */
	st->view_runnable = runnable;
	st->view_nr_threads = nr_threads;
	if (last_pid)
		st->view_last_pid = last_pid;
	st->max_cpu_util = max_cpu_util;
	if (procs > st->view_procs_seen)
		st->view_procs_seen = procs;

	{
		u32 ncpus = st->ncpus ? st->ncpus : 1U;

		if (!st->stat_inited) {
			s64 up_cs = (s64)div64_u64(now, 10ULL * NSEC_PER_MSEC) +
				    (s64)info->dyn.uptime_off_sec * 100LL;
			u64 init_u, init_s, init_i;

			if (up_cs < 100)
				up_cs = 100;
			init_u = div64_u64((u64)up_cs * 5ULL, 100ULL);
			init_s = div64_u64((u64)up_cs * 2ULL, 100ULL);
			init_i = (u64)up_cs - init_u - init_s;
			for (c = 0; c < ncpus; c++) {
				st->cpu_user_cs[c] = init_u;
				st->cpu_sys_cs[c] = init_s;
				st->cpu_idle_cs[c] = init_i;
			}
			st->total_busy_cs = (init_u + init_s) * ncpus;
			st->total_intr = (u64)up_cs * 120ULL;
			st->total_ctxt = (u64)up_cs * 250ULL;
			st->total_softirq = (u64)up_cs * 35ULL;
			st->stat_inited = true;
		} else if (dt_cs > 0) {
			for (c = 0; c < ncpus; c++) {
				u8 cp = st->cpu_to_pol[c];
				u64 p_busy_cs = 0, u_cs, s_cs;

				if (cp < ISO_DYN_MAX_CLUSTERS &&
				    st->cpu_pol[cp].count > 0) {
					u32 pc = st->cpu_pol[cp].n_cpus ?: 1U;

					p_busy_cs = div64_u64(st->pol_delta[cp],
						      10ULL * NSEC_PER_MSEC * pc);
					if (p_busy_cs > dt_cs)
						p_busy_cs = dt_cs;
				}
				u_cs = div64_u64(p_busy_cs * 70ULL, 100ULL);
				s_cs = p_busy_cs - u_cs;
				st->cpu_user_cs[c] += u_cs;
				st->cpu_sys_cs[c] += s_cs;
				st->cpu_idle_cs[c] += dt_cs - p_busy_cs;
				step_busy_cs += p_busy_cs;
			}
			st->total_busy_cs += step_busy_cs;
			st->total_intr += dt_cs * 15ULL + step_busy_cs * 40ULL;
			st->total_ctxt += dt_cs * 25ULL + step_busy_cs * 90ULL;
			st->total_softirq += dt_cs * 4ULL + step_busy_cs * 12ULL;
		}
		{
			u32 inst = max_t(u32, runnable * 100U + max_cpu_util, 10U);

			st->load1_x100 = (st->load1_x100 * 96U + inst * 4U + 50U) / 100U;
			st->load5_x100 = (st->load5_x100 * 99U + inst * 1U + 50U) / 100U;
			st->load15_x100 = (st->load15_x100 * 996U + inst * 4U + 500U) / 1000U;
		}
	}

	/* Update cached view memory counters (KiB). */
	st->view_anon_kb = anon_pg << (PAGE_SHIFT - 10);
	st->view_file_kb = file_pg << (PAGE_SHIFT - 10);
	st->view_shmem_kb = shmem_pg << (PAGE_SHIFT - 10);
	st->view_swap_kb = swap_pg << (PAGE_SHIFT - 10);
	st->view_procs = procs;

	/* Snapshot tgids and read host kprcs outside st->lock. */
	if (cur_nr) {
		tgids = kmalloc_array(cur_nr, sizeof(*tgids), GFP_KERNEL);
		if (tgids) {
			for (i = 0; i < cur_nr; i++)
				tgids[i] = st->cur[i].tgid;
		}
	}
	st->last_sample_ns = now;
	mutex_unlock(&st->lock);

	if (tgids) {
		for (i = 0; i < cur_nr; i++) {
			ssize_t rlen;
			u64 mem = 0;

			snprintf(buf, sizeof(buf),
				 "/sys/devices/platform/%s/kprcs/%d/total_gpu_mem",
				 info->gpu_node, tgids[i]);
			rlen = iso_dyn_read_host_path(info, buf, buf, sizeof(buf));
			if (rlen > 0) {
				strim(buf);
				if (!kstrtou64(buf, 10, &mem)) {
					gpu_active++;
					gpu_mem_bytes += mem;
				}
			}
		}
		kfree(tgids);
	}

	mutex_lock(&st->lock);
	{
		s64 mem_score = 0, mem_burst = 0, cpu_couple = 0, raw_gpu;

		if (gpu_mem_bytes)
			mem_score = clamp_t(s64, gpu_mem_bytes >> 21, 5, 45);
		if (gpu_mem_bytes > st->prev_gpu_mem_bytes)
			mem_burst = min_t(s64,
					  ((gpu_mem_bytes - st->prev_gpu_mem_bytes) >> 20) * 4LL,
					  30);
		if (gpu_active)
			cpu_couple = min_t(s64, st->max_cpu_util / 2U, 45);
		raw_gpu = clamp_t(s64,
				  mem_score + mem_burst + cpu_couple +
				  (s64)info->dyn.gpu_bias,
				  0, 100);
		if (first_sample)
			st->gpu.ema_util = (u32)raw_gpu;
		else
			st->gpu.ema_util = iso_dyn_ema_asym(st->gpu.ema_util,
							    (u32)raw_gpu);
		st->gpu.cur_freq = iso_dyn_util_to_freq(&st->gpu, st->gpu.ema_util);
		st->prev_gpu_mem_bytes = gpu_mem_bytes;
	}
	mutex_unlock(&st->lock);
}

static bool iso_dyn_compute_mem(struct isolview_info *info,
				struct iso_dyn_mem_stats *m)
{
	const struct iso_dyn_cfg *cfg = &info->dyn;
	struct iso_dyn_state *st = cfg->state;
	u64 total, sys_anon, sys_cache, sys_slab, sys_buf;
	u64 view_anon, view_file, view_shmem, view_swap;
	u64 used_fixed, used_reclaim, min_free, raw_free;
	u32 procs;

	if (!st)
		return false;

	iso_dyn_sample_view(info);

	mutex_lock(&st->lock);
	view_anon = st->view_anon_kb;
	view_file = st->view_file_kb;
	view_shmem = st->view_shmem_kb;
	view_swap = st->view_swap_kb;
	procs = st->view_procs;
	mutex_unlock(&st->lock);

	if (cfg->mem_total_mb)
		total = (u64)cfg->mem_total_mb * 1024ULL;
	else
		total = (u64)totalram_pages() << (PAGE_SHIFT - 10);
	sys_anon = div64_u64(total * 12ULL, 100ULL);
	sys_cache = div64_u64(total * 14ULL, 100ULL);
	sys_slab = div64_u64(total * 4ULL, 100ULL);
	sys_buf = div64_u64(total, 100ULL);

	m->total_kb = total;
	m->anon_kb = sys_anon + view_anon;
	m->shmem_kb = view_shmem;
	m->buf_kb = sys_buf;
	m->cached_kb = sys_cache + view_file + view_shmem;
	m->slab_kb = sys_slab;
	m->srecl_kb = (sys_slab * 3ULL) / 4ULL;
	m->sunrecl_kb = sys_slab - m->srecl_kb;
	m->kstack_kb = 16384ULL + (u64)procs * 16ULL;
	m->ptables_kb = 16384ULL + (m->anon_kb >> 8);

	/* Keep MemFree >= 64 MiB floor; trim reclaimable cache if needed. */
	min_free = min_t(u64, 65536ULL, total / 8ULL);
	used_fixed = m->anon_kb + m->slab_kb + m->buf_kb;
	used_reclaim = m->cached_kb;
	if (used_fixed + min_free >= total) {
		m->free_kb = min_free;
		m->cached_kb = 0;
		m->anon_kb = total > (min_free + m->slab_kb + m->buf_kb) ?
			     total - min_free - m->slab_kb - m->buf_kb : 0;
	} else if (used_fixed + used_reclaim + min_free > total) {
		raw_free = min_free;
		m->cached_kb = total - used_fixed - min_free;
		m->free_kb = raw_free;
	} else {
		m->free_kb = total - used_fixed - used_reclaim;
	}

	m->avail_kb = m->free_kb +
		      ((m->cached_kb > m->shmem_kb ?
			m->cached_kb - m->shmem_kb : 0) * 3ULL) / 4ULL +
		      m->srecl_kb / 2ULL;
	if (m->avail_kb > total)
		m->avail_kb = total;
	if (m->avail_kb < m->free_kb)
		m->avail_kb = m->free_kb;

	m->active_anon_kb = (m->anon_kb * 3ULL) / 5ULL;
	m->inactive_anon_kb = m->anon_kb - m->active_anon_kb;
	m->active_file_kb = (m->cached_kb * 2ULL) / 5ULL;
	m->inactive_file_kb = m->cached_kb - m->active_file_kb;
	m->mapped_kb = (m->cached_kb * 2ULL) / 5ULL;
	m->swap_total_kb = total / 2ULL;
	m->swap_free_kb = m->swap_total_kb > view_swap ?
			  m->swap_total_kb - view_swap : 0;
	m->commit_lim_kb = total / 2ULL + m->swap_total_kb;
	m->committed_kb = m->anon_kb + m->shmem_kb + view_swap;
	return true;
}

static int iso_dyn_append(char *out, size_t cap, size_t *pos,
			  const char *fmt, ...)
{
	va_list ap;
	int n;

	if (*pos >= cap)
		return -ENOSPC;
	va_start(ap, fmt);
	n = vsnprintf(out + *pos, cap - *pos, fmt, ap);
	va_end(ap);
	if (n < 0)
		return n;
	if ((size_t)n >= cap - *pos)
		return -ENOSPC;
	*pos += n;
	return 0;
}

static int iso_dyn_gen_meminfo(struct isolview_info *info,
			       struct iso_node *node,
			       char **out_buf, size_t *out_len)
{
	struct iso_dyn_mem_stats m;
	char *res;
	size_t pos = 0;

	if (!iso_dyn_compute_mem(info, &m))
		return -EIO;

	res = kvmalloc(4096, GFP_KERNEL);
	if (!res)
		return -ENOMEM;

	iso_dyn_append(res, 4096, &pos, "MemTotal:       %8llu kB\n", m.total_kb);
	iso_dyn_append(res, 4096, &pos, "MemFree:        %8llu kB\n", m.free_kb);
	iso_dyn_append(res, 4096, &pos, "MemAvailable:   %8llu kB\n", m.avail_kb);
	iso_dyn_append(res, 4096, &pos, "Buffers:        %8llu kB\n", m.buf_kb);
	iso_dyn_append(res, 4096, &pos, "Cached:         %8llu kB\n", m.cached_kb);
	iso_dyn_append(res, 4096, &pos, "SwapCached:            0 kB\n");
	iso_dyn_append(res, 4096, &pos, "Active:         %8llu kB\n",
		       m.active_anon_kb + m.active_file_kb);
	iso_dyn_append(res, 4096, &pos, "Inactive:       %8llu kB\n",
		       m.inactive_anon_kb + m.inactive_file_kb);
	iso_dyn_append(res, 4096, &pos, "Active(anon):   %8llu kB\n", m.active_anon_kb);
	iso_dyn_append(res, 4096, &pos, "Inactive(anon): %8llu kB\n", m.inactive_anon_kb);
	iso_dyn_append(res, 4096, &pos, "Active(file):   %8llu kB\n", m.active_file_kb);
	iso_dyn_append(res, 4096, &pos, "Inactive(file): %8llu kB\n", m.inactive_file_kb);
	iso_dyn_append(res, 4096, &pos, "Unevictable:           0 kB\n");
	iso_dyn_append(res, 4096, &pos, "Mlocked:               0 kB\n");
	iso_dyn_append(res, 4096, &pos, "SwapTotal:      %8llu kB\n", m.swap_total_kb);
	iso_dyn_append(res, 4096, &pos, "SwapFree:       %8llu kB\n", m.swap_free_kb);
	iso_dyn_append(res, 4096, &pos, "Dirty:                64 kB\n");
	iso_dyn_append(res, 4096, &pos, "Writeback:             0 kB\n");
	iso_dyn_append(res, 4096, &pos, "AnonPages:      %8llu kB\n", m.anon_kb);
	iso_dyn_append(res, 4096, &pos, "Mapped:         %8llu kB\n", m.mapped_kb);
	iso_dyn_append(res, 4096, &pos, "Shmem:          %8llu kB\n", m.shmem_kb);
	iso_dyn_append(res, 4096, &pos, "KReclaimable:   %8llu kB\n", m.srecl_kb);
	iso_dyn_append(res, 4096, &pos, "Slab:           %8llu kB\n", m.slab_kb);
	iso_dyn_append(res, 4096, &pos, "SReclaimable:   %8llu kB\n", m.srecl_kb);
	iso_dyn_append(res, 4096, &pos, "SUnreclaim:     %8llu kB\n", m.sunrecl_kb);
	iso_dyn_append(res, 4096, &pos, "KernelStack:    %8llu kB\n", m.kstack_kb);
	iso_dyn_append(res, 4096, &pos, "PageTables:     %8llu kB\n", m.ptables_kb);
	iso_dyn_append(res, 4096, &pos, "CommitLimit:    %8llu kB\n", m.commit_lim_kb);
	iso_dyn_append(res, 4096, &pos, "Committed_AS:   %8llu kB\n", m.committed_kb);
	iso_dyn_append(res, 4096, &pos, "VmallocTotal:   262144000 kB\n");
	iso_dyn_append(res, 4096, &pos, "VmallocUsed:       65536 kB\n");
	iso_dyn_append(res, 4096, &pos, "VmallocChunk:          0 kB\n");
	iso_dyn_append(res, 4096, &pos, "CmaTotal:              0 kB\n");
	iso_dyn_append(res, 4096, &pos, "CmaFree:               0 kB\n");

	*out_buf = res;
	*out_len = pos;
	return 0;
}

static u64 iso_dyn_uptime_cs(const struct isolview_info *info)
{
	s64 cs = (s64)div64_u64(ktime_get_boottime_ns(), 10ULL * NSEC_PER_MSEC) +
		 (s64)info->dyn.uptime_off_sec * 100LL;

	return cs < 100 ? 100ULL : (u64)cs;
}

static int iso_dyn_gen_uptime(struct isolview_info *info,
			      struct iso_node *node,
			      char **out_buf, size_t *out_len)
{
	struct iso_dyn_state *st = info->dyn.state;
	u64 up_cs, idle_cs = 0;
	u32 c, ncpus;
	char *res;

	iso_dyn_sample_view(info);
	up_cs = iso_dyn_uptime_cs(info);
	if (st) {
		mutex_lock(&st->lock);
		ncpus = st->ncpus ? st->ncpus : 1U;
		for (c = 0; c < ncpus; c++)
			idle_cs += st->cpu_idle_cs[c];
		mutex_unlock(&st->lock);
	}
	res = kvmalloc(128, GFP_KERNEL);
	if (!res)
		return -ENOMEM;
	*out_len = scnprintf(res, 128, "%llu.%02llu %llu.%02llu\n",
			     (unsigned long long)div64_u64(up_cs, 100ULL),
			     (unsigned long long)(up_cs % 100ULL),
			     (unsigned long long)div64_u64(idle_cs, 100ULL),
			     (unsigned long long)(idle_cs % 100ULL));
	*out_buf = res;
	return 0;
}

static int iso_dyn_gen_stat(struct isolview_info *info,
			    struct iso_node *node,
			    char **out_buf, size_t *out_len)
{
	struct iso_dyn_state *st = info->dyn.state;
	u64 sum_u = 0, sum_s = 0, sum_i = 0;
	u64 intr = 0, ctxt = 0, softirq = 0, up_cs;
	u32 ncpus = 1, procs = 1, running = 1, c;
	u64 cu[ISO_DYN_MAX_CLUSTERS] = {};
	u64 cs[ISO_DYN_MAX_CLUSTERS] = {};
	u64 ci[ISO_DYN_MAX_CLUSTERS] = {};
	s64 btime = 0;
	char *res;
	size_t pos = 0;

	iso_dyn_sample_view(info);
	up_cs = iso_dyn_uptime_cs(info);
	if (st) {
		mutex_lock(&st->lock);
		btime = st->boot_btime;
		if (!btime) {
			btime = ktime_get_real_seconds() -
				(s64)div64_u64(up_cs, 100ULL);
			if (btime < 0)
				btime = 0;
			st->boot_btime = btime;
		}
		ncpus = st->ncpus ? st->ncpus : 1U;
		for (c = 0; c < ncpus; c++) {
			cu[c] = st->cpu_user_cs[c];
			cs[c] = st->cpu_sys_cs[c];
			ci[c] = st->cpu_idle_cs[c];
			sum_u += cu[c];
			sum_s += cs[c];
			sum_i += ci[c];
		}
		intr = st->total_intr;
		ctxt = st->total_ctxt;
		softirq = st->total_softirq;
		procs = max_t(u32, st->view_procs_seen + 32U, st->view_nr_threads);
		running = max_t(u32, st->view_runnable, 1U);
		mutex_unlock(&st->lock);
	}

	res = kvmalloc(4096, GFP_KERNEL);
	if (!res)
		return -ENOMEM;

	iso_dyn_append(res, 4096, &pos,
		       "cpu  %llu 0 %llu %llu 0 0 0 0 0 0\n",
		       (unsigned long long)sum_u,
		       (unsigned long long)sum_s,
		       (unsigned long long)sum_i);
	for (c = 0; c < ncpus; c++) {
		iso_dyn_append(res, 4096, &pos,
			       "cpu%u %llu 0 %llu %llu 0 0 0 0 0 0\n",
			       c,
			       (unsigned long long)cu[c],
			       (unsigned long long)cs[c],
			       (unsigned long long)ci[c]);
	}
	iso_dyn_append(res, 4096, &pos, "intr %llu\n", (unsigned long long)intr);
	iso_dyn_append(res, 4096, &pos, "ctxt %llu\n", (unsigned long long)ctxt);
	iso_dyn_append(res, 4096, &pos, "btime %lld\n", (long long)btime);
	iso_dyn_append(res, 4096, &pos, "processes %u\n", procs);
	iso_dyn_append(res, 4096, &pos, "procs_running %u\n", running);
	iso_dyn_append(res, 4096, &pos, "procs_blocked 0\n");
	iso_dyn_append(res, 4096, &pos, "softirq %llu 0 0 0 0 0 0 0 0 0 0\n",
		       (unsigned long long)softirq);
	*out_buf = res;
	*out_len = pos;
	return 0;
}

static int iso_dyn_generate(struct isolview_info *info, struct iso_node *node,
			    char **out_buf, size_t *out_len)
{
	const struct iso_dyn_cfg *cfg = &info->dyn;
	struct iso_dyn_state *st = cfg->state;
	u8 kind = node->obj->dyn_kind;
	u64 elapsed_sec = 0;
	s32 wave;
	char *res;
	s64 real_val = 0;

	if (cfg->mount_ktime_ns) {
		u64 now = ktime_get_boottime_ns();

		if (now >= cfg->mount_ktime_ns)
			elapsed_sec = div64_u64(now - cfg->mount_ktime_ns,
						NSEC_PER_SEC);
	}
	wave = (s32)((elapsed_sec * 17ULL) % 11ULL) - 5;

	switch (kind) {
	case ISO_DYN_MEMINFO:
		return iso_dyn_gen_meminfo(info, node, out_buf, out_len);
	case ISO_DYN_UPTIME:
		return iso_dyn_gen_uptime(info, node, out_buf, out_len);
	case ISO_DYN_STAT:
		return iso_dyn_gen_stat(info, node, out_buf, out_len);
	case ISO_DYN_LOADAVG: {
		u32 l1 = 35, l5 = 30, l15 = 25, run = 1, thr = 1, lpid = 1;

		if (st) {
			iso_dyn_sample_view(info);
			mutex_lock(&st->lock);
			l1 = st->load1_x100;
			l5 = st->load5_x100;
			l15 = st->load15_x100;
			run = max_t(u32, st->view_runnable, 1U);
			thr = max_t(u32, st->view_nr_threads, 1U);
			lpid = st->view_last_pid ?: (u32)task_pid_nr(current);
			mutex_unlock(&st->lock);
		}
		res = kvmalloc(128, GFP_KERNEL);
		if (!res)
			return -ENOMEM;
		*out_len = scnprintf(res, 128, "%u.%02u %u.%02u %u.%02u %u/%u %u\n",
				     l1 / 100U, l1 % 100U,
				     l5 / 100U, l5 % 100U,
				     l15 / 100U, l15 % 100U,
				     run, thr, lpid);
		*out_buf = res;
		return 0;
	}
	case ISO_DYN_UUID: {
		u8 uuid[16];

		generate_random_uuid(uuid);
		res = kvmalloc(64, GFP_KERNEL);
		if (!res)
			return -ENOMEM;
		*out_len = scnprintf(res, 64, "%pUb\n", uuid);
		*out_buf = res;
		return 0;
	}
	case ISO_DYN_BATT_CAP:
	case ISO_DYN_BATT_STATUS:
	case ISO_DYN_BATT_VOLT:
	case ISO_DYN_BATT_CURR:
	case ISO_DYN_BATT_CHARGE: {
		u32 cap = cfg->batt_cap ? clamp_t(u32, cfg->batt_cap, 1, 100) : 85U;

		res = kvmalloc(64, GFP_KERNEL);
		if (!res)
			return -ENOMEM;
		if (kind == ISO_DYN_BATT_CAP) {
			*out_len = scnprintf(res, 64, "%u\n", cap);
		} else if (kind == ISO_DYN_BATT_STATUS) {
			*out_len = scnprintf(res, 64, "%s\n",
					     cap >= 100 ? "Full" : "Discharging");
		} else if (kind == ISO_DYN_BATT_VOLT) {
			u32 uv = 3400000U + cap * 9500U + (u32)(wave * 4000);

			*out_len = scnprintf(res, 64, "%u\n", uv);
		} else if (kind == ISO_DYN_BATT_CURR) {
			s32 ua = cap >= 100 ? 0 : -280000 + wave * 12000;

			*out_len = scnprintf(res, 64, "%d\n", ua);
		} else {
			u32 uah = cap * 45000U;

			*out_len = scnprintf(res, 64, "%u\n", uah);
		}
		*out_buf = res;
		return 0;
	}
	case ISO_DYN_BATT_TEMP: {
		u32 util = 0;

		if (st) {
			iso_dyn_sample_view(info);
			mutex_lock(&st->lock);
			util = st->max_cpu_util;
			mutex_unlock(&st->lock);
		}
		res = kvmalloc(64, GFP_KERNEL);
		if (!res)
			return -ENOMEM;
		real_val = 295 + (s64)(util * 3U) / 5 + wave / 2;
		if (cfg->temp_off_mc)
			real_val += cfg->temp_off_mc / 100;
		real_val = clamp_t(s64, real_val, -200, 900);
		*out_len = scnprintf(res, 64, "%lld\n", (long long)real_val);
		*out_buf = res;
		return 0;
	}
	case ISO_DYN_THERMAL_TEMP: {
		u32 util = 0;

		if (st) {
			iso_dyn_sample_view(info);
			mutex_lock(&st->lock);
			util = st->max_cpu_util;
			mutex_unlock(&st->lock);
		}
		res = kvmalloc(64, GFP_KERNEL);
		if (!res)
			return -ENOMEM;
		real_val = 34000 + (s64)node->obj->dyn_idx * 1500 +
			   (s64)util * 180 + wave * 150;
		if (cfg->temp_off_mc)
			real_val += cfg->temp_off_mc;
		real_val = clamp_t(s64, real_val, -20000, 125000);
		*out_len = scnprintf(res, 64, "%lld\n", (long long)real_val);
		*out_buf = res;
		return 0;
	}
	case ISO_DYN_CPU_MIN_FREQ:
	case ISO_DYN_CPU_MAX_FREQ:
	case ISO_DYN_CPU_TOTAL_TRANS: {
		u32 val = 0;
		u8 pol = node->obj->dyn_idx;

		if (pol >= ISO_DYN_MAX_CLUSTERS)
			pol = 0;
		if (st) {
			if (kind == ISO_DYN_CPU_TOTAL_TRANS)
				iso_dyn_sample_view(info);
			mutex_lock(&st->lock);
			if (st->cpu_pol[pol].count > 0) {
				if (kind == ISO_DYN_CPU_MIN_FREQ)
					val = st->cpu_pol[pol].freqs[0];
				else if (kind == ISO_DYN_CPU_MAX_FREQ)
					val = st->cpu_pol[pol].freqs[st->cpu_pol[pol].count - 1];
				else
					val = st->cpu_pol[pol].total_trans;
			}
			mutex_unlock(&st->lock);
		}
		res = kvmalloc(64, GFP_KERNEL);
		if (!res)
			return -ENOMEM;
		*out_len = scnprintf(res, 64, "%u\n", val);
		*out_buf = res;
		return 0;
	}
	case ISO_DYN_CPU_TIME_IN_STATE: {
		u8 pol = node->obj->dyn_idx;
		size_t pos = 0;
		u32 i;

		if (pol >= ISO_DYN_MAX_CLUSTERS)
			pol = 0;
		res = kvmalloc(2048, GFP_KERNEL);
		if (!res)
			return -ENOMEM;
		if (st) {
			iso_dyn_sample_view(info);
			mutex_lock(&st->lock);
			for (i = 0; i < st->cpu_pol[pol].count; i++)
				iso_dyn_append(res, 2048, &pos, "%u %llu\n",
					       st->cpu_pol[pol].freqs[i],
					       st->cpu_pol[pol].time_in_state_cs[i]);
			mutex_unlock(&st->lock);
		}
		*out_buf = res;
		*out_len = pos;
		return 0;
	}
	case ISO_DYN_CPU_FREQ: {
		u32 freq = 0;
		u8 pol = node->obj->dyn_idx;

		if (pol >= ISO_DYN_MAX_CLUSTERS)
			pol = 0;
		if (st) {
			iso_dyn_sample_view(info);
			mutex_lock(&st->lock);
			freq = st->cpu_pol[pol].cur_freq;
			mutex_unlock(&st->lock);
		}
		res = kvmalloc(64, GFP_KERNEL);
		if (!res)
			return -ENOMEM;
		if (freq > 0) {
			*out_len = scnprintf(res, 64, "%u\n", freq);
			*out_buf = res;
			return 0;
		}
		*out_len = scnprintf(res, 64, "0\n");
		*out_buf = res;
		return 0;
	}
	case ISO_DYN_MALI_UTIL:
	case ISO_DYN_MALI_FREQ: {
		u32 val = 0;

		if (st) {
			iso_dyn_sample_view(info);
			mutex_lock(&st->lock);
			val = (kind == ISO_DYN_MALI_UTIL) ?
			      st->gpu.ema_util : st->gpu.cur_freq;
			mutex_unlock(&st->lock);
		}
		res = kvmalloc(64, GFP_KERNEL);
		if (!res)
			return -ENOMEM;
		*out_len = scnprintf(res, 64, "%u\n", val);
		*out_buf = res;
		return 0;
	}
	default:
		return -EINVAL;
	}
}

static int iso_dyn_open(struct isolview_info *info, struct iso_node *node,
			struct file *file)
{
	struct iso_dyn_file *df;

	if ((file->f_flags & O_ACCMODE) != O_RDONLY)
		return -EROFS;
	df = kzalloc(sizeof(*df), GFP_KERNEL);
	if (!df)
		return -ENOMEM;
	mutex_init(&df->lock);
	file->private_data = df;
	return 0;
}

static int iso_dyn_release(struct iso_node *node, struct file *file)
{
	struct iso_dyn_file *df = file->private_data;

	if (df) {
		kvfree(df->buf);
		kfree(df);
		file->private_data = NULL;
	}
	return 0;
}

static ssize_t iso_dyn_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	struct file *file = iocb->ki_filp;
	struct inode *inode = file_inode(file);
	struct iso_node *node = iso_inode_node(inode);
	struct isolview_info *info = inode->i_sb->s_fs_info;
	struct iso_dyn_file *df = file->private_data;
	size_t avail, done;
	int ret = 0;

	if (!df)
		return -EIO;
	if (!iov_iter_count(to))
		return 0;
	if (iocb->ki_pos < 0)
		return -EINVAL;

	mutex_lock(&df->lock);
	if (!df->populated || iocb->ki_pos == 0) {
		char *new_buf = NULL;
		size_t new_len = 0;

		ret = iso_dyn_generate(info, node, &new_buf, &new_len);
		if (ret) {
			mutex_unlock(&df->lock);
			return ret;
		}
		kvfree(df->buf);
		df->buf = new_buf;
		df->len = new_len;
		df->populated = true;
	}
	if ((size_t)iocb->ki_pos >= df->len) {
		mutex_unlock(&df->lock);
		return 0;
	}
	avail = min_t(size_t, df->len - (size_t)iocb->ki_pos,
		      iov_iter_count(to));
	done = copy_to_iter(df->buf + iocb->ki_pos, avail, to);
	if (!done) {
		mutex_unlock(&df->lock);
		return -EFAULT;
	}
	iocb->ki_pos += done;
	mutex_unlock(&df->lock);
	return (ssize_t)done;
}

static int iso_dyn_read_folio(struct isolview_info *info, struct iso_node *node,
			      struct file *file, struct folio *folio)
{
	return -EIO;
}

static int iso_dyn_mmap(struct iso_node *node, struct file *file,
			struct vm_area_struct *vma)
{
	return -ENODEV;
}

static int iso_dyn_setattr(struct isolview_info *info, struct iso_node *node,
			   struct user_namespace *mnt_userns,
			   struct dentry *dentry, struct iattr *attr)
{
	return -EROFS;
}

const struct iso_obj_ops iso_dyn_ops = {
	.name		= "dyn",
	.open		= iso_dyn_open,
	.release	= iso_dyn_release,
	.read_iter	= iso_dyn_read_iter,
	.read_folio	= iso_dyn_read_folio,
	.mmap		= iso_dyn_mmap,
	.getattr	= iso_getattr_unhashed_or_painted,
	.setattr	= iso_dyn_setattr,
};

static void iso_dyn_bind_one(struct isolview_info *info, const char *path,
			     u8 kind, u8 idx, unsigned int *bound)
{
	struct isolview_backend *be = iso_backend_for_path(info, path);
	struct iso_node *node;

	if (!be)
		return;
	node = iso_find_abs(be->root, be->scope, path);
	if (!node || !S_ISREG(node->obj->mode))
		return;
	if (node->obj->baseline == ISO_BASE_OVERRIDE)
		return;
	if (node->obj->fwd.dentry)
		fwd_unbind(node);
	node->obj->fwd_state = FWD_NONE;
	node->obj->baseline = ISO_BASE_NONE;
	node->obj->dyn_kind = kind;
	node->obj->dyn_idx = idx;
	node->obj->live_readonly = true;
	(*bound)++;
}

int isolview_dyn_init(struct isolview_info *info)
{
	static const u32 mali_fallback[] = {
		150000, 302000, 467000, 676000, 890000
	};
	struct iso_dyn_state *st;
	unsigned int i, j, cpu, bound = 0, pol_cnt = 0;
	char path[160], raw[ISO_DYN_SMALL_MAX];

	if (!info->dyn.enabled)
		return 0;

	st = kvzalloc(sizeof(*st), GFP_KERNEL);
	if (!st)
		return -ENOMEM;
	mutex_init(&st->lock);
	st->ncpus = clamp_t(u32, num_possible_cpus(), 1U, ISO_DYN_MAX_CLUSTERS);
	st->load1_x100 = 35;
	st->load5_x100 = 30;
	st->load15_x100 = 25;
	info->dyn.mount_ktime_ns = ktime_get_boottime_ns();
	st->boot_btime = ktime_get_real_seconds() -
			 (s64)div64_u64(iso_dyn_uptime_cs(info), 100ULL);
	if (st->boot_btime < 0)
		st->boot_btime = 0;

	/* Cache CPU OPP tables and affected_cpus -> policy mapping once. */
	for (cpu = 0; cpu < ISO_DYN_MAX_CLUSTERS; cpu++) {
		ssize_t rlen;
		u32 aff[ISO_DYN_MAX_CLUSTERS];
		unsigned int na;

		snprintf(path, sizeof(path),
			 "/sys/devices/system/cpu/cpufreq/policy%u/scaling_available_frequencies",
			 cpu);
		rlen = iso_dyn_read_host_path(info, path, raw, sizeof(raw));
		if (rlen > 0) {
			unsigned int nf = iso_dyn_parse_u32_list(
				raw, st->cpu_pol[cpu].freqs, ISO_DYN_MAX_OPPS);

			if (nf > 0) {
				sort(st->cpu_pol[cpu].freqs, nf, sizeof(u32),
				     iso_u32_cmp, NULL);
				st->cpu_pol[cpu].count = nf;
				st->cpu_pol[cpu].cur_freq =
					st->cpu_pol[cpu].freqs[0];
				st->cpu_pol[cpu].last_idx = 0;
				st->cpu_pol[cpu].time_in_state_cs[0] = 100;
				st->cpu_pol[cpu].n_cpus = 1;
				pol_cnt++;
			}
		}

		if (st->cpu_pol[cpu].count > 0) {
			snprintf(path, sizeof(path),
				 "/sys/devices/system/cpu/cpufreq/policy%u/affected_cpus",
				 cpu);
			rlen = iso_dyn_read_host_path(info, path, raw,
						      sizeof(raw));
			if (rlen > 0) {
				na = iso_dyn_parse_u32_list(raw, aff,
							    ARRAY_SIZE(aff));
				if (na > 0) {
					st->cpu_pol[cpu].n_cpus = na;
					for (j = 0; j < na; j++) {
						if (aff[j] < ISO_DYN_MAX_CLUSTERS)
							st->cpu_to_pol[aff[j]] = (u8)cpu;
					}
				}
			}
		}
	}

	/* Cache GPU OPP table once; fallback if unavailable. */
	{
		ssize_t rlen;

		snprintf(path, sizeof(path),
			 "/sys/devices/platform/%s/available_frequencies",
			 info->gpu_node);
		rlen = iso_dyn_read_host_path(info, path, raw, sizeof(raw));
		unsigned int nf = 0;

		if (rlen > 0)
			nf = iso_dyn_parse_u32_list(raw, st->gpu.freqs,
						    ISO_DYN_MAX_OPPS);
		if (nf > 0) {
			sort(st->gpu.freqs, nf, sizeof(u32), iso_u32_cmp, NULL);
			st->gpu.count = nf;
		} else {
			memcpy(st->gpu.freqs, mali_fallback,
			       sizeof(mali_fallback));
			st->gpu.count = ARRAY_SIZE(mali_fallback);
		}
		st->gpu.n_cpus = 1;
		st->gpu.cur_freq = st->gpu.freqs[0];
	}

	info->dyn.state = st;

	for (i = 0; i < ARRAY_SIZE(iso_dyn_table); i++) {
		const struct iso_dyn_entry *e = &iso_dyn_table[i];

		iso_dyn_bind_one(info, e->path, e->kind, e->idx, &bound);
	}

	if (info->bat_node[0]) {
		static const struct {
			const char *leaf;
			u8 kind;
		} bat_leaves[] = {
			{ "capacity", ISO_DYN_BATT_CAP },
			{ "status", ISO_DYN_BATT_STATUS },
			{ "voltage_now", ISO_DYN_BATT_VOLT },
			{ "current_now", ISO_DYN_BATT_CURR },
			{ "temp", ISO_DYN_BATT_TEMP },
			{ "charge_counter", ISO_DYN_BATT_CHARGE },
		};

		for (i = 0; i < ARRAY_SIZE(bat_leaves); i++) {
			snprintf(path, sizeof(path),
				 "/sys/devices/platform/%s/power_supply/battery/%s",
				 info->bat_node, bat_leaves[i].leaf);
			iso_dyn_bind_one(info, path, bat_leaves[i].kind, 0,
					 &bound);
		}
	}

	if (info->gpu_node[0]) {
		snprintf(path, sizeof(path),
			 "/sys/devices/platform/%s/utilization",
			 info->gpu_node);
		iso_dyn_bind_one(info, path, ISO_DYN_MALI_UTIL, 0, &bound);
		snprintf(path, sizeof(path),
			 "/sys/devices/platform/%s/cur_freq",
			 info->gpu_node);
		iso_dyn_bind_one(info, path, ISO_DYN_MALI_FREQ, 0, &bound);
	}

	for (cpu = 0; cpu < ISO_DYN_MAX_CLUSTERS; cpu++) {
		if (!st->cpu_pol[cpu].count)
			continue;
		snprintf(path, sizeof(path),
			 "/sys/devices/system/cpu/cpufreq/policy%u/scaling_cur_freq",
			 cpu);
		iso_dyn_bind_one(info, path, ISO_DYN_CPU_FREQ, (u8)cpu, &bound);
		snprintf(path, sizeof(path),
			 "/sys/devices/system/cpu/cpufreq/policy%u/scaling_min_freq",
			 cpu);
		iso_dyn_bind_one(info, path, ISO_DYN_CPU_MIN_FREQ, (u8)cpu, &bound);
		snprintf(path, sizeof(path),
			 "/sys/devices/system/cpu/cpufreq/policy%u/scaling_max_freq",
			 cpu);
		iso_dyn_bind_one(info, path, ISO_DYN_CPU_MAX_FREQ, (u8)cpu, &bound);
		snprintf(path, sizeof(path),
			 "/sys/devices/system/cpu/cpufreq/policy%u/stats/time_in_state",
			 cpu);
		iso_dyn_bind_one(info, path, ISO_DYN_CPU_TIME_IN_STATE, (u8)cpu, &bound);
		snprintf(path, sizeof(path),
			 "/sys/devices/system/cpu/cpufreq/policy%u/stats/total_trans",
			 cpu);
		iso_dyn_bind_one(info, path, ISO_DYN_CPU_TOTAL_TRANS, (u8)cpu, &bound);
	}

	pr_info("isolview: dyn_init bound %u nodes (view-driven pols=%u gpu_opps=%u)\n",
		bound, pol_cnt, st->gpu.count);
	return 0;
}

void isolview_dyn_exit(struct isolview_info *info)
{
	if (!info || !info->dyn.state)
		return;
	kvfree(info->dyn.state);
	info->dyn.state = NULL;
}

void isolview_sysinfo_adjust(struct sysinfo *si)
{
	struct path root;
	struct super_block *sb;
	struct isolview_info *info;
	const struct iso_dyn_cfg *cfg;

	if (!si || !isolation_view_reader() || !current->fs)
		return;
	get_fs_root(current->fs, &root);
	sb = root.mnt ? root.mnt->mnt_sb : NULL;
	if (!sb || sb->s_op != &isolview_sops)
		goto out;
	info = sb->s_fs_info;
	if (!info || !info->dyn.enabled)
		goto out;
	cfg = &info->dyn;

	if (cfg->uptime_off_sec != 0) {
		s64 v_up = (s64)si->uptime + cfg->uptime_off_sec;

		if (v_up < 1)
			v_up = 1;
		si->uptime = (long)v_up;
	}

	{
		struct iso_dyn_mem_stats m;

		if (iso_dyn_compute_mem(info, &m)) {
			u64 unit = si->mem_unit ? si->mem_unit : 1;

			si->totalram = div64_u64(m.total_kb * 1024ULL, unit);
			si->freeram = div64_u64(m.free_kb * 1024ULL, unit);
			si->sharedram = div64_u64(m.shmem_kb * 1024ULL, unit);
			si->bufferram = div64_u64(m.buf_kb * 1024ULL, unit);
			si->totalswap = div64_u64(m.swap_total_kb * 1024ULL, unit);
			si->freeswap = div64_u64(m.swap_free_kb * 1024ULL, unit);
		}
	}
	if (cfg->state) {
		mutex_lock(&cfg->state->lock);
		si->procs = max_t(u32, cfg->state->view_procs, 1U);
		mutex_unlock(&cfg->state->lock);
	}
out:
	path_put(&root);
}
EXPORT_SYMBOL_GPL(isolview_sysinfo_adjust);
