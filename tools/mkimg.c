// SPDX-License-Identifier: GPL-2.0-only
/*
 * IsolView: Android kernel-level filesystem view isolation
 * Copyright (C) 2026 BaoMaoCat
 */
/* mkimg.c - quiet snapshot.erofs packer
 *
 * Streams nothing over the console (the default mkfs.erofs verbosity
 * prints one "Processing" line per node -- 300k+ lines over adb is the
 * real bottleneck), uses the fast lz4 compressor, then fsck and an
 * atomic swap.  Usage:
 *     mkimg [src=/data/local/tmp/staging] [out=/data/local/tmp/snapshot.erofs]
 *
 * Compile: aarch64-linux-android34-clang -O2 -static -Wall -o mkimg mkimg.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>

static int run_quiet(char *const argv[])
{
    pid_t pid = fork();
    int st, dn;
    if (pid < 0) return -1;
    if (pid == 0) {
        dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) { dup2(dn, 1); dup2(dn, 2); if (dn > 2) close(dn); }
        execv(argv[0], argv);
        _exit(127);
    }
    if (waitpid(pid, &st, 0) < 0) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

int main(int argc, char **argv)
{
    const char *src = argc > 1 ? argv[1] : "/data/local/tmp/staging";
    const char *out = argc > 2 ? argv[2] : "/data/local/tmp/snapshot.erofs";
    char tmp[512], cmd[] = "/system/bin/mkfs.erofs";
    char chk[] = "/system/bin/fsck.erofs";
    char opt_z[] = "-zlz4", opt_q[] = "-d0";
    struct stat st;
    int rc;

    snprintf(tmp, sizeof(tmp), "%s.new", out);
    unlink(tmp);

    char *mkfs_argv[] = { cmd, opt_q, opt_z, tmp, (char *)src, NULL };
    rc = run_quiet(mkfs_argv);
    if (rc != 0) {
        printf("{\"error\":\"mkfs rc=%d\"}\n", rc);
        return 1;
    }

    char *fsck_argv[] = { chk, tmp, NULL };
    rc = run_quiet(fsck_argv);
    if (rc != 0) {
        printf("{\"error\":\"fsck rc=%d\"}\n", rc);
        return 1;
    }

    if (rename(tmp, out) < 0) {
        printf("{\"error\":\"rename: %s\"}\n", strerror(errno));
        return 1;
    }
    stat(out, &st);
    printf("{\"result\":0,\"bytes\":%lld}\n", (long long)st.st_size);
    return 0;
}
