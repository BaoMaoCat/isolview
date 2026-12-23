#define _GNU_SOURCE
#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/fs.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE (1 << 0)
#endif
#ifndef RENAME_EXCHANGE
#define RENAME_EXCHANGE (1 << 1)
#endif
#ifndef O_TMPFILE
#define O_TMPFILE (020000000 | O_DIRECTORY)
#endif

static const char *g_base = NULL;

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static int remove_tree(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0)
        return errno == ENOENT ? 0 : -1;
    if (!S_ISDIR(st.st_mode))
        return unlink(path);
    DIR *d = opendir(path);
    if (!d)
        return -1;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
            continue;
        char child[PATH_MAX];
        int n = snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
        if (n > 0 && n < (int)sizeof(child))
            remove_tree(child);
    }
    closedir(d);
    return rmdir(path);
}

/* ==================== Suite 1: Passthrough ==================== */
struct s1_ctx {
    atomic_long ops;
    atomic_long mode_zero;
    atomic_long bad_eof;
};

static void *s1_worker(void *arg) {
    struct s1_ctx *c = arg;
    const char *dirs[] = { "/dev", "/apex", "/linkerconfig", "/data/app" };
    char buf[PATH_MAX];

    for (int r = 0; r < 200; r++) {
        const char *dp = dirs[r % 4];
        DIR *d = opendir(dp);
        if (!d)
            continue;
        int pass1 = 0, pass2 = 0;
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            pass1++;
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
                continue;
            if ((pass1 & 7) == 1) {
                int n = snprintf(buf, sizeof(buf), "%s/%s", dp, de->d_name);
                if (n > 0 && n < (int)sizeof(buf)) {
                    struct stat st;
                    if (lstat(buf, &st) == 0 && st.st_mode == 0)
                        atomic_fetch_add(&c->mode_zero, 1);
                }
            }
            atomic_fetch_add(&c->ops, 1);
        }
        rewinddir(d);
        while ((de = readdir(d)) != NULL)
            pass2++;
        if (pass1 > 0 && pass2 == 0)
            atomic_fetch_add(&c->bad_eof, 1);
        closedir(d);
    }
    return NULL;
}

static int run_suite1(void) {
    printf("[Suite 1] Passthrough /dev /apex /linkerconfig /data/app\n");
    int fails = 0;

    /* Sanity: /dev/null */
    int fd = open("/dev/null", O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "  FAIL open /dev/null: %s\n", strerror(errno));
        fails++;
    } else {
        char b[16] = "hello";
        if (write(fd, b, 5) != 5 || read(fd, b, sizeof(b)) != 0) {
            fprintf(stderr, "  FAIL /dev/null rw\n");
            fails++;
        }
        close(fd);
    }
    /* /dev/zero */
    fd = open("/dev/zero", O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "  FAIL open /dev/zero: %s\n", strerror(errno));
        fails++;
    } else {
        char b[64];
        memset(b, 0xaa, sizeof(b));
        ssize_t n = read(fd, b, sizeof(b));
        if (n != (ssize_t)sizeof(b)) {
            fprintf(stderr, "  FAIL /dev/zero read=%zd\n", n);
            fails++;
        } else {
            for (size_t i = 0; i < sizeof(b); i++) {
                if (b[i] != 0) {
                    fprintf(stderr, "  FAIL /dev/zero nonzero\n");
                    fails++;
                    break;
                }
            }
        }
        close(fd);
    }
    /* /dev/urandom */
    fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "  FAIL open /dev/urandom: %s\n", strerror(errno));
        fails++;
    } else {
        char b[32];
        ssize_t n = read(fd, b, sizeof(b));
        if (n != (ssize_t)sizeof(b)) {
            fprintf(stderr, "  FAIL /dev/urandom read=%zd\n", n);
            fails++;
        }
        close(fd);
    }
    /* char devices */
    const char *devs[] = { "/dev/binder", "/dev/mali0" };
    for (int i = 0; i < 2; i++) {
        struct stat st;
        if (stat(devs[i], &st) != 0) {
            printf("  INFO stat %s: %s\n", devs[i], strerror(errno));
        } else if (!S_ISCHR(st.st_mode)) {
            fprintf(stderr, "  FAIL %s not S_ISCHR (mode=0%o)\n", devs[i], st.st_mode);
            fails++;
        }
    }

    struct s1_ctx ctx = {0};
    pthread_t th[8];
    uint64_t t0 = now_ms();
    for (int i = 0; i < 8; i++)
        pthread_create(&th[i], NULL, s1_worker, &ctx);
    for (int i = 0; i < 8; i++)
        pthread_join(th[i], NULL);
    uint64_t dt = now_ms() - t0;

    long mode_zero = atomic_load(&ctx.mode_zero);
    long bad_eof = atomic_load(&ctx.bad_eof);
    if (mode_zero || bad_eof)
        fails++;
    printf("  %s ops=%ld mode_zero=%ld bad_eof=%ld time=%llums\n",
           fails ? "FAIL" : "PASS", atomic_load(&ctx.ops),
           mode_zero, bad_eof, (unsigned long long)dt);
    return fails;
}

/* ==================== Suite 2: O_TMPFILE + Tombstone + iovec + mmap ==================== */
struct s2_ctx {
    char dir[PATH_MAX];
    char subdir[PATH_MAX];
    atomic_long ops;
    atomic_long tmpfile_leaks;
    atomic_long fails;
    atomic_int tmpfile_unsupported;
};

static void *s2_worker(void *arg) {
    struct s2_ctx *c = arg;
    int tid = (int)(uintptr_t)pthread_self() & 0xffff;
    static int next_id = 0;
    int id = __sync_fetch_and_add(&next_id, 1);

    for (int r = 0; r < 100; r++) {
        int fd = open(c->dir, O_TMPFILE | O_RDWR, 0600);
        if (fd < 0) {
            if (errno == EOPNOTSUPP || errno == EISDIR || errno == EINVAL) {
                atomic_store(&c->tmpfile_unsupported, 1);
                return NULL;
            }
            atomic_fetch_add(&c->fails, 1);
            continue;
        }
        /* writev with leading zero-len iovec */
        char payload[64];
        int plen = snprintf(payload, sizeof(payload), "S2-%d-%d-%d-PAYLOAD", tid, id, r);
        struct iovec wiov[2] = {
            { .iov_base = NULL, .iov_len = 0 },
            { .iov_base = payload, .iov_len = (size_t)plen },
        };
        ssize_t wn = writev(fd, wiov, 2);
        if (wn != plen) {
            atomic_fetch_add(&c->fails, 1);
            close(fd);
            continue;
        }
        /* readv with leading zero-len iovec */
        char rbuf[64] = {0};
        struct iovec riov[2] = {
            { .iov_base = NULL, .iov_len = 0 },
            { .iov_base = rbuf, .iov_len = (size_t)plen },
        };
        if (lseek(fd, 0, SEEK_SET) != 0 || readv(fd, riov, 2) != plen ||
            memcmp(rbuf, payload, (size_t)plen) != 0) {
            atomic_fetch_add(&c->fails, 1);
        }
        /* mmap write + msync + munmap */
        if (ftruncate(fd, 4096) == 0) {
            char *m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (m != MAP_FAILED) {
                m[4095] = 'Z';
                msync(m, 4096, MS_SYNC);
                munmap(m, 4096);
            } else {
                atomic_fetch_add(&c->fails, 1);
            }
        }
        /* Check no ".tmpfile" appears in readdir */
        if ((r % 10) == 0) {
            DIR *d = opendir(c->dir);
            if (d) {
                struct dirent *de;
                while ((de = readdir(d)) != NULL) {
                    if (!strcmp(de->d_name, ".tmpfile"))
                        atomic_fetch_add(&c->tmpfile_leaks, 1);
                }
                closedir(d);
            }
        }
        /* linkat same-dir or cross-dir */
        char procfd[64], name[64], full[PATH_MAX];
        snprintf(procfd, sizeof(procfd), "/proc/self/fd/%d", fd);
        const char *target_dir = (r & 1) ? c->subdir : c->dir;
        snprintf(name, sizeof(name), "t_%d_%d", id, r);
        int dfd = open(target_dir, O_RDONLY | O_DIRECTORY);
        if (dfd >= 0) {
            if (linkat(AT_FDCWD, procfd, dfd, name, AT_SYMLINK_FOLLOW) == 0) {
                snprintf(full, sizeof(full), "%s/%s", target_dir, name);
                int rfd = open(full, O_RDONLY);
                if (rfd >= 0) {
                    char check[64] = {0};
                    char z = 0;
                    if (read(rfd, check, (size_t)plen) != plen ||
                        memcmp(check, payload, (size_t)plen) != 0 ||
                        pread(rfd, &z, 1, 4095) != 1 || z != 'Z') {
                        atomic_fetch_add(&c->fails, 1);
                    }
                    close(rfd);
                } else {
                    atomic_fetch_add(&c->fails, 1);
                }
                unlink(full);
            } else {
                atomic_fetch_add(&c->fails, 1);
            }
            close(dfd);
        } else {
            atomic_fetch_add(&c->fails, 1);
        }
        close(fd);
        atomic_fetch_add(&c->ops, 1);
    }
    return NULL;
}

static int run_suite2(void) {
    printf("[Suite 2] O_TMPFILE + linkat + NODE_GONE tombstone + iovec + mmap\n");
    struct s2_ctx ctx = {0};
    snprintf(ctx.dir, sizeof(ctx.dir), "%s/s2", g_base);
    snprintf(ctx.subdir, sizeof(ctx.subdir), "%s/s2_sub", g_base);
    mkdir(ctx.dir, 0755);
    mkdir(ctx.subdir, 0755);

    int fails = 0;
    uint64_t t0 = now_ms();
    pthread_t th[8];
    for (int i = 0; i < 8; i++)
        pthread_create(&th[i], NULL, s2_worker, &ctx);
    for (int i = 0; i < 8; i++)
        pthread_join(th[i], NULL);

    /* Deterministic tombstone test (50 rounds) */
    int tomb_fails = 0;
    char tdir[PATH_MAX], pfoo[PATH_MAX], pbar[PATH_MAX];
    snprintf(tdir, sizeof(tdir), "%s/s2_tomb", g_base);
    mkdir(tdir, 0755);
    snprintf(pfoo, sizeof(pfoo), "%s/foo", tdir);
    snprintf(pbar, sizeof(pbar), "%s/bar", tdir);

    for (int i = 0; i < 50; i++) {
        unlink(pfoo);
        unlink(pbar);
        int fd_old = open(pfoo, O_CREAT | O_RDWR | O_TRUNC, 0600);
        if (fd_old < 0 || write(fd_old, "OLD", 3) != 3) {
            tomb_fails++;
            if (fd_old >= 0) close(fd_old);
            continue;
        }
        struct stat st_old, st_bar, st_new;
        fstat(fd_old, &st_old);
        if (unlink(pfoo) != 0) {
            tomb_fails++;
            close(fd_old);
            continue;
        }
        int fd_bar = open(pbar, O_CREAT | O_RDWR | O_TRUNC, 0600);
        if (fd_bar < 0 || write(fd_bar, "NEW", 3) != 3) {
            tomb_fails++;
            if (fd_bar >= 0) close(fd_bar);
            close(fd_old);
            continue;
        }
        fstat(fd_bar, &st_bar);
        close(fd_bar);

        if (link(pbar, pfoo) != 0) {
            fprintf(stderr, "  FAIL tombstone link round %d: %s\n", i, strerror(errno));
            tomb_fails++;
            close(fd_old);
            continue;
        }
        char oldbuf[4] = {0}, newbuf[4] = {0};
        if (pread(fd_old, oldbuf, 3, 0) != 3 || memcmp(oldbuf, "OLD", 3) != 0) {
            fprintf(stderr, "  FAIL tombstone old fd corrupted round %d\n", i);
            tomb_fails++;
        }
        int fd_new = open(pfoo, O_RDONLY);
        if (fd_new < 0) {
            tomb_fails++;
        } else {
            fstat(fd_new, &st_new);
            if (pread(fd_new, newbuf, 3, 0) != 3 || memcmp(newbuf, "NEW", 3) != 0 ||
                st_new.st_ino != st_bar.st_ino) {
                fprintf(stderr, "  FAIL tombstone new foo mismatch round %d (ino %lu vs %lu, data=%s)\n",
                        i, (unsigned long)st_new.st_ino, (unsigned long)st_bar.st_ino, newbuf);
                tomb_fails++;
            }
            close(fd_new);
        }
        close(fd_old);
        unlink(pfoo);
        unlink(pbar);
    }
    uint64_t dt = now_ms() - t0;

    long s2_fails = atomic_load(&ctx.fails);
    long leaks = atomic_load(&ctx.tmpfile_leaks);
    if (s2_fails || leaks || tomb_fails)
        fails = 1;
    printf("  %s ops=%ld tmpfile_unsupported=%d tmpfile_leaks=%ld worker_fails=%ld tomb_fails=%d time=%llums\n",
           fails ? "FAIL" : "PASS", atomic_load(&ctx.ops),
           atomic_load(&ctx.tmpfile_unsupported), leaks, s2_fails, tomb_fails,
           (unsigned long long)dt);
    return fails;
}

/* ==================== Suite 3: rename/exchange/symlink/ioctl + readdir ==================== */
struct s3_ctx {
    char dir[PATH_MAX];
    atomic_int stop;
    atomic_long mut_ops;
    atomic_long rd_ops;
    atomic_long fails;
};

static int s3_id = 0;

static void *s3_mutator(void *arg) {
    struct s3_ctx *c = arg;
    int id = __sync_fetch_and_add(&s3_id, 1);
    char a[PATH_MAX], b[PATH_MAX], d[PATH_MAX], l[PATH_MAX], target[128];
    unsigned int rng = (unsigned int)(time(NULL) ^ (id * 2654435761u));

    snprintf(a, sizeof(a), "%s/f_%d_a", c->dir, id);
    snprintf(b, sizeof(b), "%s/f_%d_b", c->dir, id);
    snprintf(d, sizeof(d), "%s/d_%d", c->dir, id);
    snprintf(l, sizeof(l), "%s/l_%d", c->dir, id);

    while (!atomic_load_explicit(&c->stop, memory_order_relaxed)) {
        rng = rng * 1664525u + 1013904223u;
        int op = (int)(rng % 10);
        if (op == 0) {
            mkdir(d, 0755);
            rmdir(d);
        } else if (op == 1) {
            int fd = open(a, O_CREAT | O_RDWR, 0644);
            if (fd >= 0) {
                write(fd, "abc", 3);
                ftruncate(fd, 64);
                fallocate(fd, 0, 0, 4096);
                unsigned int fl = 0;
                if (ioctl(fd, FS_IOC_GETFLAGS, &fl) == 0)
                    ioctl(fd, FS_IOC_SETFLAGS, &fl);
                close(fd);
            }
            chmod(a, 0640);
            utimensat(AT_FDCWD, a, NULL, 0);
        } else if (op == 2) {
            unlink(a);
        } else if (op == 3) {
            snprintf(target, sizeof(target), "target_%u", rng);
            unlink(l);
            if (symlink(target, l) == 0) {
                char rbuf[128] = {0};
                readlink(l, rbuf, sizeof(rbuf) - 1);
                unlink(l);
            }
        } else if (op == 4) {
            int fd1 = open(a, O_CREAT | O_RDWR, 0644);
            int fd2 = open(b, O_CREAT | O_RDWR, 0644);
            if (fd1 >= 0) close(fd1);
            if (fd2 >= 0) close(fd2);
            syscall(SYS_renameat2, AT_FDCWD, a, AT_FDCWD, b, RENAME_EXCHANGE);
        } else if (op == 5) {
            syscall(SYS_renameat2, AT_FDCWD, a, AT_FDCWD, b, RENAME_NOREPLACE);
        } else if (op == 6) {
            rename(a, b);
        } else if (op == 7) {
            rename(b, a);
        } else if (op == 8) {
            /* RENAME_EXCHANGE against potentially missing dst (must not panic) */
            char missing[PATH_MAX];
            snprintf(missing, sizeof(missing), "%s/miss_%d", c->dir, id);
            unlink(missing);
            syscall(SYS_renameat2, AT_FDCWD, a, AT_FDCWD, missing, RENAME_EXCHANGE);
        } else {
            unlink(b);
        }
        atomic_fetch_add(&c->mut_ops, 1);
    }
    return NULL;
}

static void *s3_reader(void *arg) {
    struct s3_ctx *c = arg;
    while (!atomic_load_explicit(&c->stop, memory_order_relaxed)) {
        DIR *d = opendir(c->dir);
        if (!d) {
            atomic_fetch_add(&c->fails, 1);
            continue;
        }
        struct dirent *de;
        while ((de = readdir(d)) != NULL)
            atomic_fetch_add(&c->rd_ops, 1);
        closedir(d);
    }
    return NULL;
}

static int run_suite3(void) {
    printf("[Suite 3] Concurrent rename/exchange/symlink/ioctl + readdir\n");
    struct s3_ctx ctx = {0};
    snprintf(ctx.dir, sizeof(ctx.dir), "%s/s3", g_base);
    mkdir(ctx.dir, 0755);

    pthread_t mut[8], rd[2];
    for (int i = 0; i < 8; i++)
        pthread_create(&mut[i], NULL, s3_mutator, &ctx);
    for (int i = 0; i < 2; i++)
        pthread_create(&rd[i], NULL, s3_reader, &ctx);
    sleep(3);
    atomic_store(&ctx.stop, 1);
    for (int i = 0; i < 8; i++)
        pthread_join(mut[i], NULL);
    for (int i = 0; i < 2; i++)
        pthread_join(rd[i], NULL);

    long fails = atomic_load(&ctx.fails);
    printf("  %s mut_ops=%ld rd_entries=%ld fails=%ld\n",
           fails ? "FAIL" : "PASS",
           atomic_load(&ctx.mut_ops), atomic_load(&ctx.rd_ops), fails);
    return fails ? 1 : 0;
}

/* ==================== Suite 4: xattr storm + /proc/<pid> RCU race ==================== */
struct s4_ctx {
    char files[4][PATH_MAX];
    atomic_int stop;
    atomic_int latest_pid;
    atomic_long xattr_ops;
    atomic_long proc_ops;
};

static int s4_id = 0;

static void *s4_xattr_worker(void *arg) {
    struct s4_ctx *c = arg;
    int id = __sync_fetch_and_add(&s4_id, 1);
    char buf[256], val[64];
    for (int i = 0; !atomic_load_explicit(&c->stop, memory_order_relaxed); i++) {
        const char *f = c->files[(id + i) & 3];
        int vn = snprintf(val, sizeof(val), "val_%d_%d", id, i);
        setxattr(f, "user.stress", val, (size_t)vn, 0);
        getxattr(f, "user.stress", buf, sizeof(buf));
        listxattr(f, buf, sizeof(buf));
        getxattr(f, "security.selinux", buf, sizeof(buf));
        if ((i & 3) == 0)
            setxattr(f, "security.selinux", "u:object_r:app_data_file:s0",
                     strlen("u:object_r:app_data_file:s0") + 1, 0);
        if ((i & 7) == 0)
            removexattr(f, "user.stress");
        atomic_fetch_add(&c->xattr_ops, 1);
    }
    return NULL;
}

static void *s4_forker(void *arg) {
    struct s4_ctx *c = arg;
    while (!atomic_load_explicit(&c->stop, memory_order_relaxed)) {
        pid_t p = fork();
        if (p == 0) {
            _exit(0);
        } else if (p > 0) {
            atomic_store_explicit(&c->latest_pid, (int)p, memory_order_relaxed);
            waitpid(p, NULL, 0);
        } else {
            usleep(1000);
        }
    }
    return NULL;
}

static void *s4_proc_racer(void *arg) {
    struct s4_ctx *c = arg;
    char pbuf[64], out[256];
    while (!atomic_load_explicit(&c->stop, memory_order_relaxed)) {
        int pid = atomic_load_explicit(&c->latest_pid, memory_order_relaxed);
        if (pid <= 0)
            continue;
        snprintf(pbuf, sizeof(pbuf), "/proc/%d", pid);
        lgetxattr(pbuf, "security.selinux", out, sizeof(out));
        snprintf(pbuf, sizeof(pbuf), "/proc/%d/exe", pid);
        readlink(pbuf, out, sizeof(out) - 1);
        atomic_fetch_add(&c->proc_ops, 1);
    }
    return NULL;
}

static int run_suite4(void) {
    printf("[Suite 4] xattr storm + /proc/<pid> dying-PID RCU race\n");
    struct s4_ctx ctx = {0};
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s/s4", g_base);
    mkdir(dir, 0755);
    for (int i = 0; i < 4; i++) {
        snprintf(ctx.files[i], sizeof(ctx.files[i]), "%s/x_%d", dir, i);
        int fd = open(ctx.files[i], O_CREAT | O_RDWR, 0644);
        if (fd >= 0) close(fd);
    }

    pthread_t xw[8], fk[2], pr[4];
    for (int i = 0; i < 8; i++)
        pthread_create(&xw[i], NULL, s4_xattr_worker, &ctx);
    for (int i = 0; i < 2; i++)
        pthread_create(&fk[i], NULL, s4_forker, &ctx);
    for (int i = 0; i < 4; i++)
        pthread_create(&pr[i], NULL, s4_proc_racer, &ctx);
    sleep(3);
    atomic_store(&ctx.stop, 1);
    for (int i = 0; i < 8; i++)
        pthread_join(xw[i], NULL);
    for (int i = 0; i < 2; i++)
        pthread_join(fk[i], NULL);
    for (int i = 0; i < 4; i++)
        pthread_join(pr[i], NULL);

    printf("  PASS xattr_ops=%ld proc_race_ops=%ld\n",
           atomic_load(&ctx.xattr_ops), atomic_load(&ctx.proc_ops));
    return 0;
}

/* ==================== Suite 5: /proc magic links + 600 PID churn ==================== */
struct s5_ctx {
    atomic_int stop;
    atomic_long walk_ops;
};

static void *s5_walker(void *arg) {
    struct s5_ctx *c = arg;
    char pbuf[128], rbuf[256];
    while (!atomic_load_explicit(&c->stop, memory_order_relaxed)) {
        DIR *d = opendir("/proc");
        if (!d)
            continue;
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (de->d_name[0] < '0' || de->d_name[0] > '9')
                continue;
            const char *leafs[] = { "status", "cmdline", "stat" };
            for (int i = 0; i < 3; i++) {
                snprintf(pbuf, sizeof(pbuf), "/proc/%s/%s", de->d_name, leafs[i]);
                int fd = open(pbuf, O_RDONLY);
                if (fd >= 0) {
                    read(fd, rbuf, sizeof(rbuf));
                    close(fd);
                }
            }
            snprintf(pbuf, sizeof(pbuf), "/proc/%s/fd", de->d_name);
            DIR *fd_d = opendir(pbuf);
            if (fd_d) {
                while (readdir(fd_d) != NULL) {}
                closedir(fd_d);
            }
            atomic_fetch_add(&c->walk_ops, 1);
        }
        closedir(d);
    }
    return NULL;
}

static int run_suite5(void) {
    printf("[Suite 5] /proc magic links + 600 short-lived PID churn\n");
    int fails = 0;
    const char *mlinks[] = { "/proc/self/exe", "/proc/self/cwd", "/proc/self/fd/0" };
    for (int i = 0; i < 3; i++) {
        char buf[PATH_MAX] = {0};
        ssize_t n = readlink(mlinks[i], buf, sizeof(buf) - 1);
        if (n < 0) {
            fprintf(stderr, "  FAIL readlink %s: %s\n", mlinks[i], strerror(errno));
            fails++;
        } else {
            printf("  INFO %s -> %s\n", mlinks[i], buf);
        }
    }

    struct s5_ctx ctx = {0};
    pthread_t w[4];
    for (int i = 0; i < 4; i++)
        pthread_create(&w[i], NULL, s5_walker, &ctx);

    int spawned = 0;
    uint64_t t0 = now_ms();
    for (int wave = 0; wave < 38; wave++) { /* 38 * 16 = 608 */
        pid_t pids[16];
        int n = 0;
        for (int j = 0; j < 16 && spawned < 600; j++) {
            pid_t p = fork();
            if (p == 0) {
                _exit(0);
            } else if (p > 0) {
                pids[n++] = p;
                spawned++;
            }
        }
        for (int j = 0; j < n; j++)
            waitpid(pids[j], NULL, 0);
    }
    atomic_store(&ctx.stop, 1);
    for (int i = 0; i < 4; i++)
        pthread_join(w[i], NULL);
    uint64_t dt = now_ms() - t0;

    printf("  %s spawned=%d walk_ops=%ld time=%llums\n",
           fails ? "FAIL" : "PASS", spawned, atomic_load(&ctx.walk_ops),
           (unsigned long long)dt);
    return fails;
}

/* ==================== Suite 6: /proc/stat, meminfo, uptime, /sys telemetry ==================== */
struct s6_ctx {
    atomic_long ops;
    atomic_long btime_bad;
    atomic_long first_btime;
};

static long parse_btime(const char *s) {
    const char *p = strstr(s, "\nbtime ");
    if (!p && !strncmp(s, "btime ", 6))
        p = s;
    else if (p)
        p++;
    if (!p)
        return -1;
    return strtol(p + 6, NULL, 10);
}

static void *s6_worker(void *arg) {
    struct s6_ctx *c = arg;
    char buf[8192];
    struct sysinfo si;

    for (int i = 0; i < 300; i++) {
        int fd = open("/proc/stat", O_RDONLY);
        if (fd >= 0) {
            ssize_t n = read(fd, buf, sizeof(buf) - 1);
            close(fd);
            if (n > 0) {
                buf[n] = '\0';
                long bt = parse_btime(buf);
                if (bt <= 0) {
                    atomic_fetch_add(&c->btime_bad, 1);
                } else {
                    long expected = 0;
                    if (!atomic_compare_exchange_strong(&c->first_btime, &expected, bt)) {
                        if (labs(bt - expected) > 2)
                            atomic_fetch_add(&c->btime_bad, 1);
                    }
                }
            }
        }
        fd = open("/proc/meminfo", O_RDONLY);
        if (fd >= 0) {
            read(fd, buf, sizeof(buf));
            close(fd);
        }
        fd = open("/proc/uptime", O_RDONLY);
        if (fd >= 0) {
            read(fd, buf, sizeof(buf));
            close(fd);
        }
        sysinfo(&si);
        atomic_fetch_add(&c->ops, 1);
    }
    return NULL;
}

static int run_suite6(void) {
    printf("[Suite 6] /proc/{stat,meminfo,uptime} + sysinfo + /sys GPU probe\n");
    struct s6_ctx ctx = {0};
    pthread_t th[8];
    uint64_t t0 = now_ms();
    for (int i = 0; i < 8; i++)
        pthread_create(&th[i], NULL, s6_worker, &ctx);
    for (int i = 0; i < 8; i++)
        pthread_join(th[i], NULL);
    uint64_t dt = now_ms() - t0;

    glob_t g;
    if (glob("/sys/devices/platform/*/utilization", 0, NULL, &g) == 0) {
        for (size_t i = 0; i < g.gl_pathc; i++) {
            int fd = open(g.gl_pathv[i], O_RDONLY);
            if (fd >= 0) {
                char u[64] = {0};
                ssize_t n = read(fd, u, sizeof(u) - 1);
                close(fd);
                if (n > 0 && u[n - 1] == '\n') u[n - 1] = '\0';
                printf("  INFO %s = '%s'\n", g.gl_pathv[i], u);
            } else {
                printf("  INFO %s open err: %s\n", g.gl_pathv[i], strerror(errno));
            }
        }
        globfree(&g);
    } else {
        printf("  INFO no /sys/devices/platform/*/utilization visible in view\n");
    }

    long bad = atomic_load(&ctx.btime_bad);
    long bt = atomic_load(&ctx.first_btime);
    printf("  %s ops=%ld btime=%ld btime_bad=%ld time=%llums\n",
           (bad || bt <= 0) ? "FAIL" : "PASS",
           atomic_load(&ctx.ops), bt, bad, (unsigned long long)dt);
    return (bad || bt <= 0) ? 1 : 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <writable_dir>\n", argv[0]);
        return 2;
    }
    g_base = argv[1];
    remove_tree(g_base);
    if (mkdir(g_base, 0755) != 0) {
        fprintf(stderr, "mkdir %s failed: %s\n", g_base, strerror(errno));
        return 2;
    }

    int fails = 0;
    fails += run_suite1();
    fails += run_suite2();
    fails += run_suite3();
    fails += run_suite4();
    fails += run_suite5();
    fails += run_suite6();

    printf("[Suite 7] Cleanup %s\n", g_base);
    if (remove_tree(g_base) != 0) {
        fprintf(stderr, "  WARN cleanup failed: %s\n", strerror(errno));
    } else {
        printf("  PASS cleaned\n");
    }
    printf("=== TOTAL FAILS: %d ===\n", fails);
    return fails ? 1 : 0;
}
