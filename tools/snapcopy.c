// SPDX-License-Identifier: GPL-2.0-only
/*
 * IsolView: Android kernel-level filesystem view isolation
 * Copyright (C) 2026 BaoMaoCat
 */
/*
 * snapcopy.c - fast snapshot capture with xattr/metadata preservation
 * Avoids starting a shell for each file.
 *
 * Usage: snapcopy test    -> xattr round-trip smoke test
 *        snapcopy tsbackfill -> stamp user.statx onto an existing staging
 *                               tree (same payload as capture)
 *        snapcopy         -> full capture to /data/local/tmp/staging
 *
 * dst = STAGE + abs_src_path  (mirror layout)
 * Capture rules:
 *   copy: static subtrees; skip: app-private/dynamic/leaks/third-party/identity;
 *   shells: empty public dirs; bind_list.txt for live bind mounts.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <errno.h>
#include <glob.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/time.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <sys/sysmacros.h>
#include <sys/vfs.h>
#include <sys/utsname.h>
#include <stdint.h>
#include <limits.h>

#define STAGE "/data/local/tmp/staging"
#define PKG "com.example.test.app.syscalldemo"

static long long g_files = 0, g_bytes = 0, g_dirs = 0, g_skip = 0;

/* every node's timestamps align to the factory build time -- the
 * image is the FACTORY state of the device; the live clock is a
 * fingerprint.  Read once from the ROM (ro.build.date.utc). */
static long long g_factory_epoch;
static FILE *g_bind;

/* ---------- identity file names (bind live at assembly, skip at capture) ---------- */
static const char *ID_NAMES[] = {
	"settings_ssaid.xml", "settings_ssaid.xml.fallback",
	"settings_secure.xml", "settings_secure.xml.fallback",
	"settings_system.xml", "settings_system.xml.fallback",
	"settings_fingerprint_0.xml",
	"settings_config.xml", "settings_config.xml.fallback",
	"settings_global.xml", "settings_global.xml.fallback",
	"packages.xml", "packages.list",
	"serial_blacklist.txt", ".database_uuid", "init_boot.img",
	"adservices", "74c617be7ff3e16b",
	NULL
};

/* root tooling never ships in the image.  Matched by ABSOLUTE
 * path -- a content file legitimately named "su" must copy, only the
 * root helper is excluded (measured location: /system/bin/su). */
static const char *SKIP_PATHS[] = {
	"/system/bin/su",
	NULL
};

static int skip_path(const char *path)
{
	for (int i = 0; SKIP_PATHS[i]; i++)
		if (!strcmp(path, SKIP_PATHS[i]))
			return 1;
	return 0;
}

static int is_id_name(const char *name)
{
	for (int i = 0; ID_NAMES[i]; i++)
		if (!strcmp(name, ID_NAMES[i]))
			return 1;
	return 0;
}

/* ---------- metadata + xattr ---------- */
static void copy_xattrs(const char *src, const char *dst)
{
	char names[8192];
	ssize_t n = llistxattr(src, names, sizeof(names));
	if (n <= 0)
		return;
	for (ssize_t i = 0; i < n; ) {
		const char *nm = names + i;
		size_t nl = strlen(nm) + 1;
		char val[16384];
		ssize_t vn = lgetxattr(src, nm, val, sizeof(val));
		if (vn > 0)
			lsetxattr(dst, nm, val, vn, 0);
		i += nl;
	}
}

/* ---------- per-file real identity carrier (user.statx) ----------
 * 64-byte little-endian payload, read back by erofs_getattr tail hook.
 * erofs drops atime and cannot preserve ctime/btime, and its getattr
 * advertises IMMUTABLE|COMPRESSED unconditionally -- so the real statx
 * answer (timestamps + attributes) rides in the xattr (invisible in the
 * view: the snapshot erofs is mounted without -o user_xattr, and
 * erofs_xattr_user_list then vetoes the name from listxattr/getxattr).
 *   0  u64 atime_sec   8 u32 atime_nsec  12 u32 mask (real STATX_*)
 *   16 u64 ctime_sec  24 u32 ctime_nsec  28 u32 pad
 *   32 u64 btime_sec  40 u32 btime_nsec  44 u32 pad
 *   48 u64 attributes  56 u64 attributes_mask (real STATX_ATTR_*)
 *   64 u64 size  72 u64 blocks  80 u32 mode  84 u32 uid  88 u32 gid  92 u32 nlink
 *   96 u64 ino (real inode number)
 *   104 char real_s_id[16] (the string a real avc prints as dev=)
 * Symlinks refuse non-security xattrs (EPERM) -> skipped. */
#define TS_XATTR_NAME "user.statx"

struct ts_xattr {
	uint64_t atime_sec;
	uint32_t atime_nsec;
	uint32_t mask;
	uint64_t ctime_sec;
	uint32_t ctime_nsec;
	uint32_t pad0;
	uint64_t btime_sec;
	uint32_t btime_nsec;
	uint32_t pad1;
	uint64_t attributes;
	uint64_t attributes_mask;
	uint64_t size;
	uint64_t blocks;
	uint32_t mode;
	uint32_t uid;
	uint32_t gid;
	uint32_t nlink;
	uint64_t ino;
	char real_s_id[16];
};
/* mirrors include/linux/isolation_carrier.h -- drift is a
 * build failure, not a silent corruption. */
_Static_assert(sizeof(struct ts_xattr) == 120, "carrier layout");
_Static_assert(__builtin_offsetof(struct ts_xattr, ino) == 96,
	       "carrier layout");
_Static_assert(__builtin_offsetof(struct ts_xattr, real_s_id) == 104,
	       "carrier layout");

/* real s_id for an avc dev= column.  Block devices: the kernel's
 * bdev name (/sys/dev/block/maj:min -> basename, e.g. dm-10).  Virtual
 * filesystems: the fs-magic map (devtmpfs reports TMPFS_MAGIC and its
 * s_id is "tmpfs" -- measured). */
static void real_s_id_of(const char *path, char *out)
{
	static const struct { unsigned int magic; const char *id; } map[] = {
		{ 0x9fa0, "proc" }, { 0x62656572, "sysfs" },
		{ 0x01021994, "tmpfs" }, { 0x65735546, "fuse" },
		{ 0x794c7630, "overlay" }, { 0xf97cff8c, "selinuxfs" },
		{ 0x64626720, "debugfs" }, { 0x74726163, "tracefs" },
		{ 0x61656720, "pstore" }, { 0x62656570, "configfs" },
		{ 0x73636673, "securityfs" }, { 0x858458f6, "ramfs" },
		{ 0x63677270, "cgroup2" }, { 0, NULL }
	};
	struct stat st;
	struct statfs sf;

	memset(out, 0, 16);
	if (stat(path, &st) == 0 && major(st.st_dev)) {
		char lnk[128], cmd[64], *b;
		ssize_t n;

		snprintf(cmd, sizeof(cmd), "/sys/dev/block/%u:%u",
			 major(st.st_dev), minor(st.st_dev));
		n = readlink(cmd, lnk, sizeof(lnk) - 1);
		if (n > 0) {
			lnk[n] = '\0';
			b = strrchr(lnk, '/');
			snprintf(out, 16, "%s", b ? b + 1 : lnk);
			return;
		}
		snprintf(out, 16, "%u:%u", major(st.st_dev), minor(st.st_dev));
		return;
	}
	if (statfs(path, &sf) == 0) {
		unsigned int t = (unsigned int)sf.f_type;
		int i;

		for (i = 0; map[i].id; i++)
			if (map[i].magic == t) {
				snprintf(out, 16, "%s", map[i].id);
				return;
			}
		snprintf(out, 16, "fs%08x", t);	/* unmapped: never the real name */
	}
}

static int copy_ts_xattr(const char *src, const char *dst)
{
	struct statx sx;
	struct ts_xattr v;

	memset(&sx, 0, sizeof(sx));
	if (syscall(__NR_statx, AT_FDCWD, src, AT_SYMLINK_NOFOLLOW,
		    STATX_BASIC_STATS | STATX_BTIME, &sx) < 0)
		return -1;
	memset(&v, 0, sizeof(v));
	/* the three carrier stamps align to factory -- the identity
	 * fields below stay the live real values (size/blocks/mode/uid/
	 * gid/nlink/ino/s_id). */
	v.atime_sec = v.ctime_sec = v.btime_sec = g_factory_epoch;
	v.atime_nsec = v.ctime_nsec = v.btime_nsec = 0;
	v.mask = sx.stx_mask;
	v.attributes = sx.stx_attributes;
	v.attributes_mask = sx.stx_attributes_mask;
	v.size = sx.stx_size;
	v.blocks = sx.stx_blocks;
	v.mode = sx.stx_mode;
	v.uid = sx.stx_uid;
	v.gid = sx.stx_gid;
	v.nlink = sx.stx_nlink;
	v.ino = sx.stx_ino;
	real_s_id_of(src, v.real_s_id);
	return lsetxattr(dst, TS_XATTR_NAME, &v, sizeof(v), 0);
}

static void copy_meta(const char *src, const char *dst)
{
	struct stat st;
	if (lstat(src, &st) < 0)
		return;
	lchown(dst, st.st_uid, st.st_gid);
	fchmodat(AT_FDCWD, dst, st.st_mode & 07777, AT_SYMLINK_NOFOLLOW);
	/* timestamps align to factory, not the live source */
	struct timespec ts[2];
	ts[0].tv_sec = ts[1].tv_sec = g_factory_epoch;
	ts[0].tv_nsec = ts[1].tv_nsec = 0;
	utimensat(AT_FDCWD, dst, ts, AT_SYMLINK_NOFOLLOW);
	if (!S_ISLNK(st.st_mode))
		copy_ts_xattr(src, dst);
}

static void ensure_parent(const char *dst)
{
	char buf[PATH_MAX];
	snprintf(buf, sizeof(buf), "%s", dst);
	char *slash = strrchr(buf, '/');
	if (!slash || slash == buf)
		return;
	*slash = 0;
	for (char *p = buf + 1; *p; p++) {
		if (*p == '/') {
			*p = 0;
			mkdir(buf, 0755);
			*p = '/';
		}
	}
	mkdir(buf, 0755);
}

static void ensure_dir(const char *path)
{
	char buf[PATH_MAX];
	snprintf(buf, sizeof(buf), "%s", path);
	for (char *p = buf + 1; *p; p++) {
		if (*p == '/') {
			*p = 0;
			mkdir(buf, 0755);
			*p = '/';
		}
	}
	mkdir(buf, 0755);
}

static void dst_of(const char *abs, char *out, size_t sz)
{
	snprintf(out, sz, "%s%s", STAGE, abs);
}

static void copy_one_file(const char *src, const char *dst)
{
	int in = open(src, O_RDONLY | O_NOFOLLOW);
	if (in < 0)
		return;
	struct stat st;
	if (fstat(in, &st) < 0 || !S_ISREG(st.st_mode)) {
		close(in);
		return;
	}
	ensure_parent(dst);
	int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (out < 0) {
		close(in);
		return;
	}
	char buf[262144];
	ssize_t n;
	long long sz = 0;
	while ((n = read(in, buf, sizeof(buf))) > 0) {
		ssize_t off = 0;
		while (off < n) {
			ssize_t w = write(out, buf + off, n - off);
			if (w < 0)
				goto done;
			off += w;
		}
		sz += n;
	}
done:
	close(out);
	close(in);
	copy_meta(src, dst);
	copy_xattrs(src, dst);
	g_files++;
	g_bytes += sz;
}

static void copy_one_link(const char *src, const char *dst)
{
	char tgt[PATH_MAX];
	ssize_t n = readlink(src, tgt, sizeof(tgt) - 1);
	if (n < 0)
		return;
	tgt[n] = 0;
	ensure_parent(dst);
	unlink(dst);
	if (symlink(tgt, dst) == 0) {
		copy_meta(src, dst);
		copy_xattrs(src, dst);
		g_files++;
	}
}

/* ---------- walker with prune/skip rules ---------- */
struct rules {
	const char *prune[32];	/* abs path prefixes to skip entirely */
	int skip_id;		/* skip ID_NAMES by basename */
	int skip_at;		/* skip @* names (apex dedup) */
	int maxdepth;		/* 0 = unlimited; 1 = this dir only */
};

static int pruned(const struct rules *r, const char *path)
{
	for (int i = 0; r->prune[i]; i++) {
		size_t l = strlen(r->prune[i]);
		if (!strncmp(path, r->prune[i], l) &&
		    (path[l] == 0 || path[l] == '/'))
			return 1;
	}
	return 0;
}

static void walk(const char *path, const struct rules *r, int depth)
{
	if (pruned(r, path))
		return;
	if (skip_path(path)) {
		g_skip++;
		return;
	}

	struct stat st;
	if (lstat(path, &st) < 0)
		return;

	char dst[PATH_MAX];
	dst_of(path, dst, sizeof(dst));
	const char *name = strrchr(path, '/');
	name = name ? name + 1 : path;

	if (S_ISREG(st.st_mode)) {
		if (r->skip_id && is_id_name(name)) {
			g_skip++;
			return;
		}
		copy_one_file(path, dst);
	} else if (S_ISLNK(st.st_mode)) {
		copy_one_link(path, dst);
	} else if (S_ISDIR(st.st_mode)) {
		if (r->skip_at && strchr(name, '@'))
			return;
		mkdir(dst, 0755);
		copy_meta(path, dst);
		copy_xattrs(path, dst);
		g_dirs++;
		if (r->maxdepth && depth >= r->maxdepth)
			return;
		DIR *d = opendir(path);
		if (!d)
			return;
		struct dirent *de;
		while ((de = readdir(d))) {
			if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
				continue;
			char child[PATH_MAX];
			snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
			walk(child, r, depth + 1);
		}
		closedir(d);
		/* child creation bumped the dir's mtime -- re-apply
		 * the real meta after the subtree is complete (post-order). */
		copy_meta(path, dst);
	}
	/* sockets/fifos/devices: skip */
}

static void add_bind(const char *p)
{
	fprintf(g_bind, "%s\n", p);
}

/* ---------- tsbackfill: stamp user.statx onto an existing staging tree ----------
 * staging path mirrors the real path (dst = STAGE + abs), so the real
 * source is recovered by skipping the STAGE prefix. */
static long long g_bf_ok, g_bf_skip;

static void backfill_walk(const char *stg)
{
	struct stat st;

	/* /data/local/tmp stays pinned.  Its live counterpart is
	 * the dev workspace (constantly touched), so re-stamping from it
	 * would leak a rebuild-time mtime into the frozen view every run.
	 * The pin mode owns this dir's metadata; skip it here. */
	if (!strcmp(stg, STAGE "/data/local/tmp")) {
		g_bf_skip++;
		return;
	}
	if (lstat(stg, &st) < 0)
		return;
	if (S_ISDIR(st.st_mode)) {
		DIR *d;
		struct dirent *de;

		d = opendir(stg);
		if (!d)
			return;
		while ((de = readdir(d))) {
			char child[PATH_MAX];
			if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
				continue;
			snprintf(child, sizeof(child), "%s/%s", stg, de->d_name);
			backfill_walk(child);
		}
		closedir(d);
	} else if (!S_ISREG(st.st_mode)) {
		g_bf_skip++;
		return;
	}
	{
		const char *real = stg + strlen(STAGE);

		if (real[0] != '/' || access(real, F_OK) < 0) {
			g_bf_skip++;
			return;
		}
		/* copy_meta re-applies mode/uid/gid/mtime/atime and the
		 * user.statx carrier -- heals dirs whose mtime the original
		 * walk bumped and any meta drift since capture. */
		copy_meta(real, stg);
		g_bf_ok++;
	}
}

static int run_tsbackfill(void)
{
	printf("[+] tsbackfill start -> %s\n", STAGE);
	backfill_walk(STAGE);
	printf("[+] tsbackfill done: stamped=%lld skipped=%lld\n",
	       g_bf_ok, g_bf_skip);
	return 0;
}

/* pin <staging-path> <epoch>: freeze one node's time identity to a fixed
 * epoch (mtime/atime on the inode, the full carrier with atime/ctime/
 * btime = epoch).  copy_meta cannot do this: it stamps from a live
 * source and ctime is always "now" on metadata change. */
static int run_pin(const char *path, const char *epoch_str)
{
	unsigned long long e = strtoull(epoch_str, NULL, 10);
	struct timespec ts[2];
	struct ts_xattr v;
	struct stat st;

	if (!e || lstat(path, &st) < 0)
		return 1;
	memset(&v, 0, sizeof(v));
	v.atime_sec = e;
	v.ctime_sec = e;
	v.btime_sec = e;
	v.mask = 0xfff;	/* BASIC | BTIME: everything we pin is "real" */
	v.size = st.st_size;
	v.blocks = st.st_blocks;
	v.mode = st.st_mode;
	v.uid = st.st_uid;
	v.gid = st.st_gid;
	v.nlink = st.st_nlink;
	/* ino and s_id are stable identities: take them from the real
	 * counterpart (staging mirrors it); the rest comes from the
	 * staging node (empty-dir semantics for a pruned dir). */
	v.ino = st.st_ino;
	{
		const char *real = path;

		if (!strncmp(path, STAGE "/", strlen(STAGE) + 1))
			real = path + strlen(STAGE);
		if (stat(real, &st) == 0)
			v.ino = st.st_ino;
		real_s_id_of(real, v.real_s_id);
	}
	if (lsetxattr(path, TS_XATTR_NAME, &v, sizeof(v), 0) < 0) {
		perror("pin xattr");
		return 1;
	}
	ts[0].tv_sec = (time_t)e;
	ts[0].tv_nsec = 0;
	ts[1] = ts[0];
	if (utimensat(AT_FDCWD, path, ts, AT_SYMLINK_NOFOLLOW) < 0) {
		perror("pin utimensat");
		return 1;
	}
	printf("[+] pin %s epoch=%llu\n", path, e);
	return 0;
}

static int run_test(void)
{
	mkdir(STAGE "/_t", 0755);
	unlink(STAGE "/_t/tf");
	copy_one_file("/data/local/tmp/s1_dryrun.sh", STAGE "/_t/tf");
	char a[256], b[256];
	FILE *fp = popen("ls -Z /data/local/tmp/s1_dryrun.sh", "r");
	if (fp) {
		if (fgets(a, sizeof(a), fp))
			printf("src: %s", a);
		pclose(fp);
	}
	fp = popen("ls -Z " STAGE "/_t/tf", "r");
	if (fp) {
		if (fgets(b, sizeof(b), fp))
			printf("dst: %s", b);
		pclose(fp);
	}
	{
		struct ts_xattr v;
		ssize_t n = lgetxattr(STAGE "/_t/tf", TS_XATTR_NAME, &v, sizeof(v));

		printf("ts_xattr: len=%zd mask=0x%x atime=%llu.%u btime=%llu.%u %s\n",
		       n, (unsigned)v.mask,
		       (unsigned long long)v.atime_sec, v.atime_nsec,
		       (unsigned long long)v.btime_sec, v.btime_nsec,
		       (n == (ssize_t)sizeof(v) && v.mask) ? "PASS" : "FAIL");
	}
	unlink(STAGE "/_t/tf");
	rmdir(STAGE "/_t");
	return 0;
}

/* ---------- FORGE identity capture (forge) ----------
 * Captures the FORGE identity surface ONLY -- a fixed, known-safe list.
 *
 *   snapcopy forge -> /data/local/tmp/isol_forge.txt
 *                     /data/local/tmp/isol_forge.bin
 *
 * Capture safety rule:
 *   Read file contents only for entries in FORGE_PATHS. Reading arbitrary
 *   sysfs attributes can invoke device-specific callbacks with side effects.
 *
 * Every field is a real-device reading (statx at capture time).  no
 * default, no derivation, no factory-epoch alignment (factory
 * stamping is for the erofs IMAGE, not this table).  SELinux label is
 * NOT stored (genfscon owns it).
 *
 * Output rows (include/linux/isolation_table.h):
 *   F <22 fields>   one per captured file
 *   U <2 fields>    uname(2) release / version
 *   R <3 fields>    replay files (fmt, coff, clen) -> content blob
 * paths are escaped with the kernel seq_escape convention.
 */
#define FORGE_TXT	"/data/local/tmp/isol_forge.txt"
#define FORGE_BIN	"/data/local/tmp/isol_forge.bin"

/* mirrors include/linux/isolation_table.h */
#define ISOL_T_REG	'f'
#define ISOL_T_DIR	'd'
#define ISOL_T_LNK	'l'
#define ISOL_T_CHR	'c'
#define ISOL_T_BLK	'b'
#define ISOL_TABLE_VERSION	1
#define ISOL_UTS_FIELD_LEN	65

/*
 * FORGE_PATHS -- the identity surface.  each entry is read for content
 * AND stat.  adding an entry is a deliberate act: verify the file is
 * safe to read before adding it.
 */
static const char *FORGE_PATHS[] = {
	"/proc/version",
	"/proc/cmdline",
	"/proc/modules",
	"/proc/config.gz",
	"/proc/filesystems",
	"/proc/cpuinfo",
	"/proc/sys/kernel/osrelease",
	"/proc/sys/kernel/ostype",
	"/proc/sys/kernel/version",
	"/proc/sys/kernel/hostname",
	"/proc/sys/kernel/domainname",
	"/proc/sys/kernel/tainted",
	"/proc/sys/kernel/kptr_restrict",
	"/proc/sys/kernel/dmesg_restrict",
	"/proc/sys/kernel/perf_event_paranoid",
	"/proc/device-tree",
	"/sys/kernel/kheaders.tar.xz",
	"/proc/kallsyms",
	"/sys/kernel/osrelease",
	"/sys/kernel/version",
	"/proc/mounts",
	"/proc/self/mountinfo",
	"/proc/self/mountstats",
	NULL
};

static FILE *g_ftxt;
static FILE *g_fblob;
static unsigned long long g_fbloff;
static long long g_fnrow, g_fncont;

static char forge_type(uint32_t mode)
{
	if (S_ISREG(mode))	return ISOL_T_REG;
	if (S_ISDIR(mode))	return ISOL_T_DIR;
	if (S_ISLNK(mode))	return ISOL_T_LNK;
	if (S_ISCHR(mode))	return ISOL_T_CHR;
	if (S_ISBLK(mode))	return ISOL_T_BLK;
	return '?';
}

/* kernel seq_escape convention (fs/seq_file.c) -- writers escape,
 * readers unescape.  '\' -> "\\", ' ' -> "\040", tab -> "\011",
 * newline -> "\012". */
static void forge_escape(const char *in, char *out, size_t sz)
{
	size_t o = 0;

	for (; *in && o + 5 < sz; in++) {
		if (*in == '\\') {
			out[o++] = '\\'; out[o++] = '\\';
		} else if (*in == ' ') {
			out[o++] = '\\'; out[o++] = '0';
			out[o++] = '4'; out[o++] = '0';
		} else if (*in == '\t') {
			out[o++] = '\\'; out[o++] = '0';
			out[o++] = '1'; out[o++] = '1';
		} else if (*in == '\n') {
			out[o++] = '\\'; out[o++] = '0';
			out[o++] = '1'; out[o++] = '2';
		} else {
			out[o++] = *in;
		}
	}
	out[o] = '\0';
}

static unsigned long long forge_blob_put(const void *p, size_t n)
{
	unsigned long long off = g_fbloff;

	if (n == 0)
		return 0;
	fwrite(p, 1, n, g_fblob);
	g_fbloff += n;
	return off;
}

static int forge_name_cmp(const void *a, const void *b)
{
	return strcmp(*(const char *const *)a, *(const char *const *)b);
}

/* one captured file: statx + content, both from this one read */
static void forge_emit(const char *path)
{
	struct statx sx;
	char esc[1024];
	unsigned long long coff = 0, clen = 0, rdev = 0;
	char t;

	memset(&sx, 0, sizeof(sx));
	if (syscall(__NR_statx, AT_FDCWD, path, AT_SYMLINK_NOFOLLOW,
		    STATX_BASIC_STATS | STATX_BTIME, &sx) < 0) {
		fprintf(stderr, "forge: statx failed %s\n", path);
		return;
	}
	t = forge_type(sx.stx_mode);
	forge_escape(path, esc, sizeof(esc));
	if (t == ISOL_T_CHR || t == ISOL_T_BLK)
		rdev = ((unsigned long long)sx.stx_rdev_major << 20) |
		       sx.stx_rdev_minor;

	if (t == ISOL_T_REG) {
		int fd = open(path, O_RDONLY);
		if (fd >= 0) {
			/* chunked read: kallsyms is 13MB.  these are the
			 * known-safe identity files, never unknown trees. */
			char buf[1 << 16];
			ssize_t n;
			long long total = 0;
			unsigned long long base = g_fbloff;

			while ((n = read(fd, buf, sizeof(buf))) > 0) {
				fwrite(buf, 1, n, g_fblob);
				g_fbloff += n;
				total += n;
			}
			if (total > 0) {
				coff = base;
				clen = (unsigned long long)total;
				g_fncont++;
			}
			close(fd);
		} else {
			fprintf(stderr, "forge: open failed %s\n", path);
		}
	} else if (t == ISOL_T_LNK) {
		char tgt[512];
		ssize_t n = readlink(path, tgt, sizeof(tgt) - 1);
		if (n > 0) {
			coff = forge_blob_put(tgt, (size_t)n);
			clen = (unsigned long long)n;
		}
	}

	fprintf(g_ftxt,
		"F %s %c %u %u %u %u %llu %llu "
		"%lld %u %lld %u %lld %u %lld %u "
		"%u %llu %llu %llu %llu %llu\n",
		esc, t, sx.stx_mode, sx.stx_uid, sx.stx_gid, sx.stx_nlink,
		(unsigned long long)sx.stx_ino,
		(unsigned long long)sx.stx_size,
		(long long)sx.stx_atime.tv_sec, sx.stx_atime.tv_nsec,
		(long long)sx.stx_mtime.tv_sec, sx.stx_mtime.tv_nsec,
		(long long)sx.stx_ctime.tv_sec, sx.stx_ctime.tv_nsec,
		(long long)sx.stx_btime.tv_sec, sx.stx_btime.tv_nsec,
		sx.stx_mask, (unsigned long long)sx.stx_attributes,
		(unsigned long long)sx.stx_attributes_mask,
		rdev, coff, clen);
	g_fnrow++;
}

/* /sys/module: the module NAME LIST is an identity leak (a custom
 * kernel carries kernelsu etc. that stock does not).  capture the
 * directory structure and the KNOWN-SAFE attribute basenames; any
 * other file is left to FORWARD so we never read a tree we have not
 * vetted (see capture safety rule above).  directories have no content, so every
 * captured entry still has a single source (stat+content from the
 * table for what we capture; nothing is captured half-way). */
static const char *MOD_SAFE_ATTRS[] = {
	"refcnt", "coresize", "initsize", "initstate",
	"srcversion", "version", "taint", "uevent",
	NULL
};

static int forge_mod_attr_safe(const char *name)
{
	int i;

	for (i = 0; MOD_SAFE_ATTRS[i]; i++)
		if (!strcmp(name, MOD_SAFE_ATTRS[i]))
			return 1;
	return 0;
}

static void forge_modules_walk(const char *path, int depth)
{
	DIR *d;
	struct dirent *de;
	char **names = NULL;
	size_t n = 0, cap = 0, i;

	forge_emit(path);
	if (depth > 5)
		return;
	d = opendir(path);
	if (!d)
		return;
	while ((de = readdir(d))) {
		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
			continue;
		if (n == cap) {
			cap = cap ? cap * 2 : 128;
			names = realloc(names, cap * sizeof(*names));
			if (!names) {
				closedir(d);
				return;
			}
		}
		names[n] = strdup(de->d_name);
		if (names[n])
			n++;
	}
	closedir(d);
	if (!n) {
		free(names);
		return;
	}
	qsort(names, n, sizeof(*names), forge_name_cmp);
	for (i = 0; i < n; i++) {
		char child[1024];
		struct stat st;

		snprintf(child, sizeof(child), "%s/%s", path, names[i]);
		if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
			forge_modules_walk(child, depth + 1);
		} else if (forge_mod_attr_safe(names[i])) {
			forge_emit(child);
		}
		/* else: unknown attribute -> leave to FORWARD, never read */
		free(names[i]);
	}
	free(names);
}

static int run_forge(void)
{
	struct utsname un;
	int i;

	g_fblob = fopen(FORGE_BIN, "wb");
	if (!g_fblob) {
		perror(FORGE_BIN);
		return 1;
	}
	g_ftxt = fopen(FORGE_TXT, "w");
	if (!g_ftxt) {
		perror(FORGE_TXT);
		return 1;
	}
	fprintf(g_ftxt, "#ISOL_TABLE v%d\n", ISOL_TABLE_VERSION);
	fprintf(g_ftxt, "#F path type mode uid gid nlink ino size "
		"ats atn mts mtn cts ctn bts btn mask attr amask "
		"rdev coff clen\n");

	printf("[+] forge: %d identity paths (no other reads)\n",
	       (int)(sizeof(FORGE_PATHS) / sizeof(FORGE_PATHS[0]) - 1));
	for (i = 0; FORGE_PATHS[i]; i++)
		forge_emit(FORGE_PATHS[i]);

	printf("[+] forge: /sys/module tree (dirs + safe attrs only)\n");
	forge_modules_walk("/sys/module", 0);

	/* U row: real uname(2) readings (no derivation) */
	memset(&un, 0, sizeof(un));
	if (uname(&un) == 0) {
		int k;
		for (k = 0; un.release[k] && k < ISOL_UTS_FIELD_LEN - 1; k++)
			if (un.release[k] == ' ') un.release[k] = '_';
		for (k = 0; un.version[k] && k < ISOL_UTS_FIELD_LEN - 1; k++)
			if (un.version[k] == ' ') un.version[k] = '_';
		fprintf(g_ftxt, "U %s %s\n", un.release, un.version);
	}

	fclose(g_ftxt);
	fclose(g_fblob);
	printf("[+] forge: rows=%lld content=%lluB with_content=%lld\n",
	       g_fnrow, g_fbloff, g_fncont);
	printf("[+] forge: %s + %s\n", FORGE_TXT, FORGE_BIN);
	return 0;
}
/* ---------- Full entry table (entries) ----------
 * Record names and metadata under /proc, /sys and /dev without opening
 * regular files. The forge pass captures selected file contents separately.
 *
 *   snapcopy entries -> /data/local/tmp/isol_entries.txt
 *
 * Row (include/linux/isolation_table.h F-row + optional link target):
 *   E <escaped-path> <type> <mode> <uid> <gid> <nlink> <ino> <size>
 *     <ats> <atn> <mts> <mtn> <cts> <ctn> <bts> <btn>
 *     <mask> <attr> <amask> <rdev> [<escaped-target>]
 *
 * streamed, never held in RAM.  deterministic pre-order DFS (each
 * directory's children sorted) -- stable across runs, diffable.
 */
#define ENTRIES_TXT	"/data/local/tmp/isol_entries.txt"

static FILE *g_etxt;
static long long g_erow, g_edir, g_efile, g_elink;

static void entries_escape(const char *in, char *out, size_t sz)
{
	size_t o = 0;

	for (; *in && o + 5 < sz; in++) {
		if (*in == '\\') {
			out[o++] = '\\'; out[o++] = '\\';
		} else if (*in == ' ') {
			out[o++] = '\\'; out[o++] = '0';
			out[o++] = '4'; out[o++] = '0';
		} else if (*in == '\t') {
			out[o++] = '\\'; out[o++] = '0';
			out[o++] = '1'; out[o++] = '1';
		} else if (*in == '\n') {
			out[o++] = '\\'; out[o++] = '0';
			out[o++] = '1'; out[o++] = '2';
		} else {
			out[o++] = *in;
		}
	}
	out[o] = '\0';
}

static void entries_emit(const char *path)
{
	struct statx sx;
	char esc[1024], t, tail[2048];
	unsigned long long rdev = 0;

	memset(&sx, 0, sizeof(sx));
	if (syscall(__NR_statx, AT_FDCWD, path, AT_SYMLINK_NOFOLLOW,
		    STATX_BASIC_STATS | STATX_BTIME, &sx) < 0)
		return;
	entries_escape(path, esc, sizeof(esc));
	if (S_ISREG(sx.stx_mode))		t = ISOL_T_REG;
	else if (S_ISDIR(sx.stx_mode))		t = ISOL_T_DIR;
	else if (S_ISLNK(sx.stx_mode))		t = ISOL_T_LNK;
	else if (S_ISCHR(sx.stx_mode))		t = ISOL_T_CHR;
	else if (S_ISBLK(sx.stx_mode))		t = ISOL_T_BLK;
	else					t = '?';
	if (t == ISOL_T_CHR || t == ISOL_T_BLK)
		rdev = ((unsigned long long)sx.stx_rdev_major << 20) |
		       sx.stx_rdev_minor;

	tail[0] = '\0';
	if (t == ISOL_T_LNK) {
		char tg[512];
		ssize_t n = readlink(path, tg, sizeof(tg) - 1);
		if (n > 0) {
			tg[n] = '\0';
			entries_escape(tg, tail, sizeof(tail));
		}
	}

	fprintf(g_etxt,
		"E %s %c %u %u %u %u %llu %llu "
		"%lld %u %lld %u %lld %u %lld %u "
		"%u %llu %llu %llu%s%s\n",
		esc, t, sx.stx_mode, sx.stx_uid, sx.stx_gid, sx.stx_nlink,
		(unsigned long long)sx.stx_ino,
		(unsigned long long)sx.stx_size,
		(long long)sx.stx_atime.tv_sec, sx.stx_atime.tv_nsec,
		(long long)sx.stx_mtime.tv_sec, sx.stx_mtime.tv_nsec,
		(long long)sx.stx_ctime.tv_sec, sx.stx_ctime.tv_nsec,
		(long long)sx.stx_btime.tv_sec, sx.stx_btime.tv_nsec,
		sx.stx_mask, (unsigned long long)sx.stx_attributes,
		(unsigned long long)sx.stx_attributes_mask, rdev,
		tail[0] ? " " : "", tail);
	g_erow++;
	if (t == ISOL_T_DIR)	g_edir++;
	else if (t == ISOL_T_LNK) g_elink++;
	else			g_efile++;
}

static int entries_name_cmp(const void *a, const void *b)
{
	return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void entries_walk(const char *path, int depth)
{
	DIR *d;
	struct dirent *de;
	char **names = NULL;
	size_t n = 0, cap = 0, i;

	entries_emit(path);
	if (depth > 12)
		return;
	d = opendir(path);
	if (!d)
		return;
	while ((de = readdir(d))) {
		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
			continue;
		if (n == cap) {
			cap = cap ? cap * 2 : 256;
			names = realloc(names, cap * sizeof(*names));
			if (!names) {
				closedir(d);
				return;
			}
		}
		names[n] = strdup(de->d_name);
		if (names[n])
			n++;
	}
	closedir(d);
	if (!n) {
		free(names);
		return;
	}
	qsort(names, n, sizeof(*names), entries_name_cmp);
	for (i = 0; i < n; i++) {
		char child[1024];
		struct stat st;

		snprintf(child, sizeof(child), "%s/%s", path, names[i]);
		if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode))
			entries_walk(child, depth + 1);
		else
			entries_emit(child);
		free(names[i]);
	}
	free(names);
}

static int run_entries(void)
{
	g_etxt = fopen(ENTRIES_TXT, "w");
	if (!g_etxt) {
		perror(ENTRIES_TXT);
		return 1;
	}
	fprintf(g_etxt, "#ISOL_ENTRIES v1  (E path type mode uid gid nlink ino "
		"size ats atn mts mtn cts ctn bts btn mask attr amask rdev "
		"[target])\n");
	printf("[+] entries: /proc\n");
	entries_walk("/proc", 0);
	printf("[+] entries: /sys\n");
	entries_walk("/sys", 0);
	printf("[+] entries: /dev\n");
	entries_walk("/dev", 0);
	fclose(g_etxt);
	printf("[+] entries: rows=%lld dirs=%lld files=%lld symlinks=%lld\n",
	       g_erow, g_edir, g_efile, g_elink);
	printf("[+] entries: %s\n", ENTRIES_TXT);
	return 0;
}
/* ---------- Base capture: statx, readlink and labels; no file-content reads ----------
 * Capture statx and readlink metadata throughout the tree. The forge
 * command reads content only for FORGE paths. Emit v3 rows with labels
 * and nid=0 for fill_nids. Skip devices and kernel interfaces in BASE_FORBID. */
static const char *const BASE_FORBID[] = {
	"/sys/devices/system/exynos-adv-tracer-ehld",
	"/proc/kcore",
	"/dev/kmsg",
	"/dev/mem",
	NULL
};

static int base_forbidden(const char *path)
{
	int i;

	for (i = 0; BASE_FORBID[i]; i++) {
		size_t n = strlen(BASE_FORBID[i]);

		if (!strncmp(path, BASE_FORBID[i], n) &&
		    (path[n] == '\0' || path[n] == '/'))
			return 1;
	}
	return 0;
}

static void base_emit(const char *path, FILE *out)
{
	struct statx sx;
	char esc[1024], labesc[320], t;
	unsigned long long rdev = 0;
	char lab[256];
	ssize_t ln;

	memset(&sx, 0, sizeof(sx));
	if (syscall(__NR_statx, AT_FDCWD, path, AT_SYMLINK_NOFOLLOW,
		    STATX_BASIC_STATS | STATX_BTIME, &sx) < 0)
		return;
	entries_escape(path, esc, sizeof(esc));
	if (S_ISREG(sx.stx_mode))		t = ISOL_T_REG;
	else if (S_ISDIR(sx.stx_mode))		t = ISOL_T_DIR;
	else if (S_ISLNK(sx.stx_mode))		t = ISOL_T_LNK;
	else if (S_ISCHR(sx.stx_mode))		t = ISOL_T_CHR;
	else if (S_ISBLK(sx.stx_mode))		t = ISOL_T_BLK;
	else					t = '?';
	if (t == ISOL_T_CHR || t == ISOL_T_BLK)
		rdev = ((unsigned long long)sx.stx_rdev_major << 20) |
		       sx.stx_rdev_minor;

	labesc[0] = '\0';
	ln = lgetxattr(path, "security.selinux", lab, sizeof(lab) - 1);
	if (ln > 0) {
		lab[ln] = '\0';
		entries_escape(lab, labesc, sizeof(labesc));
	}

	/* v3 row with trailing label: E path t mode uid gid nlink ino size blocks
	 * nid  ts*4  mask attr amask rdev [label] [link-target] */
	fprintf(out,
		"E %s %c %u %u %u %u %llu %llu %llu 0 "
		"%lld %u %lld %u %lld %u %lld %u "
		"%u %llu %llu %llu%s%s",
		esc, t, sx.stx_mode, sx.stx_uid, sx.stx_gid, sx.stx_nlink,
		(unsigned long long)sx.stx_ino,
		(unsigned long long)sx.stx_size,
		(unsigned long long)sx.stx_blocks,
		(long long)sx.stx_atime.tv_sec, sx.stx_atime.tv_nsec,
		(long long)sx.stx_mtime.tv_sec, sx.stx_mtime.tv_nsec,
		(long long)sx.stx_ctime.tv_sec, sx.stx_ctime.tv_nsec,
		(long long)sx.stx_btime.tv_sec, sx.stx_btime.tv_nsec,
		sx.stx_mask, (unsigned long long)sx.stx_attributes,
		(unsigned long long)sx.stx_attributes_mask, rdev,
		labesc[0] ? " " : "", labesc);
	if (t == ISOL_T_LNK) {
		char tg[512], tesc[1024];
		ssize_t n = readlink(path, tg, sizeof(tg) - 1);

		if (n > 0) {
			tg[n] = '\0';
			entries_escape(tg, tesc, sizeof(tesc));
			fprintf(out, " %s", tesc);
		}
	}
	fprintf(out, "\n");
}

static void base_walk(const char *path, int depth, FILE *out)
{
	DIR *d;
	struct dirent *de;
	char **names = NULL;
	size_t n = 0, cap = 0, i;

	if (base_forbidden(path))
		return;
	base_emit(path, out);
	if (depth > 16)
		return;
	d = opendir(path);
	if (!d)
		return;
	while ((de = readdir(d))) {
		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
			continue;
		if (n == cap) {
			cap = cap ? cap * 2 : 256;
			names = realloc(names, cap * sizeof(*names));
			if (!names) {
				closedir(d);
				return;
			}
		}
		names[n] = strdup(de->d_name);
		if (names[n])
			n++;
	}
	closedir(d);
	if (!n) {
		free(names);
		return;
	}
	qsort(names, n, sizeof(*names), entries_name_cmp);
	for (i = 0; i < n; i++) {
		char child[1024];
		struct stat st;

		if (path[0] && path[strlen(path) - 1] == '/')
			snprintf(child, sizeof(child), "%s%s", path, names[i]);
		else
			snprintf(child, sizeof(child), "%s/%s", path, names[i]);
		if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode))
			base_walk(child, depth + 1, out);
		else
			base_emit(child, out);
		free(names[i]);
	}
	free(names);
}

static int run_base(int argc, char **argv)
{
	/* usage: snapcopy base <out_dir> [root ...] */
	static const char *const dfl[] = {
		"/", "/system", "/vendor", "/data", "/proc", "/sys", "/dev", NULL
	};
	const char *out_dir = argv[0];
	const char *const *roots = argc > 1 ? (const char *const *)(argv + 1) : dfl;
	int i;

	for (i = 0; roots[i]; i++) {
		char outf[512], name[64], sid[32];
		struct statfs sfs;
		struct stat st;
		FILE *out;
		const char *b;

		b = strrchr(roots[i], '/');
		snprintf(name, sizeof(name), "%s", b && b[1] ? b + 1 : "root");
		snprintf(outf, sizeof(outf), "%s/%s.mnt", out_dir, name);
		out = fopen(outf, "w");
		if (!out) {
			perror(outf);
			return 1;
		}
		fprintf(out, "#ISOL_ENTRIES v3\n");
		if (statfs(roots[i], &sfs) == 0 &&
		    stat(roots[i], &st) == 0) {
			int fsid[2];

			memcpy(fsid, &sfs.f_fsid, sizeof(fsid));
			real_s_id_of(roots[i], sid);
			fprintf(out,
				"M %u %u %s %llx %ld %d %d %ld %llu %llu %llu %llu %llu\n",
				major(st.st_dev), minor(st.st_dev), sid,
				(unsigned long long)sfs.f_type, sfs.f_flags,
				fsid[0], fsid[1], sfs.f_bsize,
				(unsigned long long)sfs.f_blocks,
				(unsigned long long)sfs.f_bfree,
				(unsigned long long)sfs.f_bavail,
				(unsigned long long)sfs.f_files,
				(unsigned long long)sfs.f_ffree);
		}
		base_walk(roots[i], 0, out);
		fclose(out);
		printf("[+] base %s -> %s\n", roots[i], outf);
	}
	return 0;
}

int main(int argc, char **argv)
{
	/* factory epoch for every timestamp we stamp */
	{
		FILE *fp = popen("getprop ro.build.date.utc", "r");
		char b[32];

		if (fp) {
			if (fgets(b, sizeof(b), fp))
				g_factory_epoch = strtoll(b, NULL, 10);
			pclose(fp);
		}
		if (g_factory_epoch <= 0) {
			fprintf(stderr, "no ro.build.date.utc\n");
			return 1;
		}
	}
	if (argc > 1 && !strcmp(argv[1], "base"))
		return run_base(argc - 2, argv + 2);
	if (argc > 1 && !strcmp(argv[1], "test"))
		return run_test();
	if (argc > 1 && !strcmp(argv[1], "tsbackfill"))
		return run_tsbackfill();
	if (argc > 1 && !strcmp(argv[1], "forge"))
		return run_forge();
	if (argc > 1 && !strcmp(argv[1], "entries"))
		return run_entries();
	if (argc > 1 && !strcmp(argv[1], "pin")) {
		/* never fall through to capture -- capture starts with
		 * rm -rf of the staging tree (measured incident: a missing
		 * epoch argument silently wiped 312K nodes). */
		if (argc < 4) {
			fprintf(stderr, "usage: snapcopy pin <path> <epoch>\n");
			return 2;
		}
		return run_pin(argv[2], argv[3]);
	}

	printf("[+] capture (C) start -> %s\n", STAGE);
	/* clean stage */
	if (!system("rm -rf " STAGE))
		;
	mkdir(STAGE, 0755);
	g_bind = fopen("/data/local/tmp/bind_list.txt", "w");
	if (!g_bind) {
		perror("bind_list");
		return 1;
	}

	struct rules r0 = { .skip_id = 0 };

	/* clean partitions */
	const char *parts[] = { "/system_ext", "/system_dlkm", "/vendor",
		"/vendor_dlkm", "/product", "/odm", "/odm_dlkm", NULL };
	for (int i = 0; parts[i]; i++) {
		printf("[+] %s\n", parts[i]);
		walk(parts[i], &r0, 0);
	}

	/* /system minus /system/apex */
	printf("[+] /system\n");
	struct rules rsys = { .prune = { "/system/apex", NULL } };
	walk("/system", &rsys, 0);

	/* apex dedup: skip @* entries */
	printf("[+] /apex dedup\n");
	struct rules rapex = { .skip_at = 1 };
	walk("/apex", &rapex, 0);
	walk("/bootstrap-apex", &rapex, 0);

	/* root skeleton with REAL meta -- top-level dirs (factory
	 * shape: tmp shell:shell 0770 etc.), symlinks (bin -> /system/bin,
	 * etc, init, sdcard,...) and files, one level only; the walks
	 * above filled the subtrees.  The old regular-file loop skipped
	 * root symlinks and left dirs absent -- the deploy cannot mkdir
	 * them (the image mounts read-only) and a root without /bin /etc
	 * /init is a fingerprint. */
	printf("[+] root skeleton\n");
	struct rules rroot = { .maxdepth = 1 };
	walk("/", &rroot, 0);

	/* metadata minus password_slots */
	printf("[+] /metadata\n");
	struct rules rmeta = { .prune = { "/metadata/password_slots", NULL } };
	walk("/metadata", &rmeta, 0);
	add_bind("/metadata/password_slots");

	/* /data/data + /data/user_de/0 + /data/app + /data/adb +
	 * /data/local/tmp: excluded entirely -- mounted live at
	 * deploy.  /data/apex, rollback, app-staging, dalvik-cache: (#2).
	 * /data/media: excluded -- the factory state is the
	 * standard empty dirs only (shells below; measured: every file
	 * under /data/media on this device is user content, so no factory
	 * files are copied); user media arrives by overlay/mount. */
	printf("[+] /data rest\n");
	struct rules rrest = {
		.prune = {
			"/data/adb", "/data/local/tmp", "/data/data", "/data/user",
			"/data/user_de", "/data/app", "/data/apex", "/data/rollback",
			"/data/app-staging", "/data/dalvik-cache",
			"/data/media", NULL
		},
		.skip_id = 1
	};
	walk("/data", &rrest, 0);

	/* empty shells -- deploy mountpoints (bare) */
	printf("[+] shells\n");
	const char *shells[] = {
		"/data/adb", "/data/local/tmp",
		"/data/user/0", "/data/data", "/data/user_de/0", "/data/app",
		"/proc", "/sys", "/dev", "/storage", "/storage/emulated",
		"/storage/emulated/0", "/mnt", "/mnt/vendor", "/mnt/vendor/persist",
		"/.oldroot",
		NULL
	};
	for (int i = 0; shells[i]; i++) {
		char dst[PATH_MAX];
		dst_of(shells[i], dst, sizeof(dst));
		char tmp[PATH_MAX];
		snprintf(tmp, sizeof(tmp), "%s", dst);
		for (char *p = tmp + 1; *p; p++) {
			if (*p == '/') {
				*p = 0;
				mkdir(tmp, 0755);
				*p = '/';
			}
		}
		mkdir(tmp, 0755);
	}

	/* factory media dirs carry their REAL metadata (owner/mode/
	 * selinux) -- a bare mkdir stamps defaults and the directory's
	 * own stat is a fingerprint.  Content stays out (user media
	 * arrives by overlay/mount); nothing else under /data/media
	 * ships. */
	printf("[+] factory media dirs\n");
	const char *meta_shells[] = {
		"/data/media/0/Alarms", "/data/media/0/Android",
		"/data/media/0/Audiobooks",
		"/data/media/0/DCIM", "/data/media/0/DCIM/Camera",
		"/data/media/0/Documents", "/data/media/0/Download",
		"/data/media/0/Movies", "/data/media/0/Music",
		"/data/media/0/Notifications",
		"/data/media/0/Pictures", "/data/media/0/Pictures/Screenshots",
		"/data/media/0/Podcasts", "/data/media/0/Recordings",
		"/data/media/0/Ringtones",
		NULL
	};
	for (int i = 0; meta_shells[i]; i++) {
		char dst[PATH_MAX];
		dst_of(meta_shells[i], dst, sizeof(dst));
		char tmp[PATH_MAX];
		snprintf(tmp, sizeof(tmp), "%s", dst);
		for (char *p = tmp + 1; *p; p++) {
			if (*p == '/') {
				*p = 0;
				mkdir(tmp, 0755);
				*p = '/';
			}
		}
		mkdir(dst, 0755);
		copy_meta(meta_shells[i], dst);
		copy_xattrs(meta_shells[i], dst);
	}

	/* bind list */
	const char *binds[] = {
		"/metadata/password_slots",
		"/data/data/" PKG,
		"/data/user_de/0/" PKG,
		"/data/user/0/" PKG,
		"/data/app/*/com.example.test.app.syscalldemo*",
		"/data/data/com.google.android.deskclock",
		"/data/user_de/0/com.google.android.deskclock",
		"/data/user/0/com.google.android.deskclock",
		"/data/app/*/com.google.android.deskclock*",
		"/data/media/0/Android",
		"/data/system/users/0/settings_ssaid.xml",
		"/data/system/users/0/settings_ssaid.xml.fallback",
		"/data/system/users/0/settings_secure.xml",
		"/data/system/users/0/settings_secure.xml.fallback",
		"/data/system/users/0/settings_system.xml",
		"/data/system/users/0/settings_system.xml.fallback",
		"/data/system/users/0/settings_fingerprint_0.xml",
		"/data/system/users/0/settings_config.xml",
		"/data/system/users/0/settings_config.xml.fallback",
		"/data/system/users/0/settings_global.xml",
		"/data/system/packages.xml",
		"/data/system/packages.list",
		"/data/system/adservices",
		"/data/system/74c617be7ff3e16b",
		"/data/misc/keychain/serial_blacklist.txt",
		"/mnt/vendor/persist",
		NULL
	};
	for (int i = 0; binds[i]; i++)
		add_bind(binds[i]);
	fclose(g_bind);

	/* placeholders: bind targets must exist as dentries on the RO image */
	printf("[+] bind placeholders\n");
	for (int i = 0; binds[i]; i++) {
		char dst[PATH_MAX];
		if (strchr(binds[i], '*')) {
			glob_t gl;
			if (glob(binds[i], 0, NULL, &gl) == 0) {
				for (size_t j = 0; j < gl.gl_pathc; j++) {
					dst_of(gl.gl_pathv[j], dst, sizeof(dst));
					ensure_dir(dst);
				}
				globfree(&gl);
			}
			continue;
		}
		struct stat st;
		dst_of(binds[i], dst, sizeof(dst));
		if (stat(binds[i], &st) == 0 && S_ISDIR(st.st_mode)) {
			ensure_dir(dst);
		} else {
			ensure_parent(dst);
			int fd = open(dst, O_CREAT | O_WRONLY, 0644);
			if (fd >= 0)
				close(fd);
		}
	}

	printf("[+] totals: files=%lld bytes=%lld dirs=%lld skipped=%lld\n",
	       g_files, g_bytes, g_dirs, g_skip);
	printf("=== done ===\n");
	return 0;
}
