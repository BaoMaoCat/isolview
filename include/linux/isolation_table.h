/* SPDX-License-Identifier: GPL-2.0 */
/*
 * IsolView: Android kernel-level filesystem view isolation
 * Copyright (C) 2026 BaoMaoCat
 */
#ifndef _LINUX_ISOLATION_TABLE_H
#define _LINUX_ISOLATION_TABLE_H

/*
 * isolview node table -- single source of truth for the row layout
 * (决策 D-3/D-7, 任务书 docs/身份面单源化任务书.md).
 *
 * Writers: tools/snapcopy.c (entries / forge emitters).
 * Readers: fs/isolview/tree.c (kernel parser).
 *
 * Format: text lines, space separated, \n terminated.  First line is
 * the version banner "#ISOL_ENTRIES v1" (or "#ISOL_TABLE v1" for the
 * forge/content form).  Two row kinds:
 *
 *   M row -- mount identity of ONE isolview instance (exactly one,
 *            must precede all E rows):
 *
 *     M <maj> <min> <s_id> <f_type_hex> <f_flags> <fsid0> <fsid1>
 *       <f_bsize> <f_blocks> <f_bfree> <f_bavail> <f_files> <f_ffree>
 *
 *     s_id has no spaces (kernel bdev name or a virtual fs name).
 *     f_type is printed in %llx (captured statfs magic, e.g. f2f52010).
 *
 *   E row -- one tree entry (snapcopy entries_emit, v3):
 *
 *     E <esc-path> <t> <mode> <uid> <gid> <nlink> <ino> <size>
 *       <blocks> <nid> <ats> <atn> <mts> <mtn> <cts> <ctn> <bts> <btn>
 *       <mask> <attr> <amask> <rdev> [<esc-target>]
 *
 *     t      d=dir f=reg l=symlink c=chr b=blk ?=other
 *     mode   full stx_mode (type bits + perms)
 *     blocks stx_blocks (512B units); 0 in v1 rows
 *     nid    erofs content id (0 = no content).  实测 mkfs 1.8.3 按
 *            打包顺序分配 nid，与源 ino 不同（源 809785 -> nid 42），
 *            故 nid 显式入表，不依赖 "nid == ino" 假设。
 *     ts     4 x (sec %lld, nsec %u): atime mtime ctime btime
 *     rdev   (major << 20) | minor, 0 for non-device nodes
 *     target symlink target, only for t=l, optional
 *
 * Version banner is "#ISOL_ENTRIES v3"; the parser accepts v1 (20
 * fields: no blocks/nid) and v2 (21: +blocks) for older captures.
 * A file mixing versions is invalid.
 *
 * HARD RULES (违反即退化成「瞎编」):
 *  - every field is a real-device capture value.  no default, no
 *    derivation, no zero-fill.  missing capture = row absent = entry
 *    does not exist in the view (default deny).
 *  - path and target are escaped with the kernel seq_escape
 *    convention (fs/seq_file.c, the one mountinfo uses):
 *      '\\' -> "\\\\"   ' ' -> "\\040"   '\t' -> "\\011"   '\n' -> "\\012"
 *    Writers escape; readers unescape.  Every other byte is literal.
 *    Escaped fields contain no raw whitespace, so space-tokenising
 *    stays safe (/proc/irq action names carry spaces on husky).
 *  - ino / size / 4 timestamps are real-device readings, NOT
 *    inode-creation time (procfs stamps current_time() -- that is the
 *    forgery source being removed).
 *  - E rows are emitted parent-first (snapcopy walk order); the parser
 *    treats a missing parent as -EINVAL, never invents one.
 *  - SELinux label is NOT in this table: getxattr serves the captured
 *    label through the xattr channel (任务书 §1.6).
 *
 * Instance rule (装配 N 挂载): one file per isolview mount.  The file
 * carries exactly one M row (this mount's captured dev/s_id/statfs
 * identity) and the E rows of that mount's scope subtree, rebased so
 * the scope root row is the instance root.  The assembler splits the
 * full capture per real mount root; the kernel never filters.
 */

#define ISOL_TABLE_VERSION	1

#define ISOL_ROW_MOUNT		'M'
#define ISOL_ROW_ENTRY		'E'
#define ISOL_ROW_FORGE		'F'	/* forge/content form (V0.2) */

#define ISOL_ENTRIES_MAGIC	"#ISOL_ENTRIES"
#define ISOL_TABLE_MAGIC	"#ISOL_TABLE"

/* seq_escape output buffer sizing: every input byte can become 4 */
#define ISOL_ESC_MULT		4

#endif /* _LINUX_ISOLATION_TABLE_H */
