/* SPDX-License-Identifier: GPL-2.0 */
/*
 * IsolView: Android kernel-level filesystem view isolation
 * Copyright (C) 2026 BaoMaoCat
 */
#ifndef _LINUX_ISOLATION_CARRIER_H
#define _LINUX_ISOLATION_CARRIER_H

#include <linux/types.h>
#include <linux/stddef.h>
#include <linux/build_bug.h>

/*
 * user.statx carrier -- single source of truth for the on-disk layout.
 *
 * Readers: fs/erofs/inode.c (erofs_golden_ts_read(), the internal API --
 * the only reader that can see the carrier on the capture mounts, which
 * are mounted nouser_xattr on purpose so the app can never listxattr it)
 * and kernel/isolation.c (identity replays).  Writer: tools/snapcopy.c
 * (userspace mirror, layout asserted at compile time there).
 *
 * Evolution: 96B (S8, through nlink) -> 104B (S10, + ino) ->
 * 120B (S11, + real_s_id).  Presence tests are per-FIELD (S13): a 104B
 * carrier carries ino, only s_id needs 120B.
 */
#define ISOLATION_CARRIER_NAME	"statx"
#define ISOLATION_CARRIER_MIN	96	/* through nlink */
#define ISOLATION_CARRIER_INO	104	/* ino complete at 104 (S10+) */
#define ISOLATION_CARRIER_SID	104	/* real_s_id offset */
#define ISOLATION_CARRIER_LEN	120	/* real_s_id complete at 120 (S11+) */

struct isolation_carrier {
	__le64 atime_sec;
	__le32 atime_nsec;
	__le32 mask;
	__le64 ctime_sec;
	__le32 ctime_nsec;
	__le32 pad0;
	__le64 btime_sec;
	__le32 btime_nsec;
	__le32 pad1;
	__le64 attributes;
	__le64 attributes_mask;
	__le64 size;
	__le64 blocks;
	__le32 mode;
	__le32 uid;
	__le32 gid;
	__le32 nlink;
	__le64 ino;
	__u8   real_s_id[16];
} __packed;

static_assert(sizeof(struct isolation_carrier) == ISOLATION_CARRIER_LEN);
static_assert(offsetof(struct isolation_carrier, ino) == 96);
static_assert(offsetof(struct isolation_carrier, real_s_id) ==
	      ISOLATION_CARRIER_SID);
static_assert(ISOLATION_CARRIER_INO ==
	      offsetof(struct isolation_carrier, ino) + 8);

/* S14: internal carrier read (erofs inodes only).  Returns the stored
 * length or a negative errno; non-erofs inodes give -ENODATA.  Shared
 * by the identity replays so none of them depend on the mount's
 * user_xattr policy. */
struct inode;
int erofs_golden_ts_read(struct inode *inode, void *buf, size_t len);

#endif /* _LINUX_ISOLATION_CARRIER_H */
