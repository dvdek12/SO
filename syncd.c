#define _XOPEN_SOURCE 700
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <syslog.h>
#include <errno.h>
#include <time.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/mman.h>
#include <utime.h>

/* ── globals ─────────────────────────────────────────────────────────────── */
static volatile sig_atomic_t g_wakeup = 0;  /* SIGUSR1 flag */

static char   g_src[4096];
static char   g_dst[4096];
static int    g_sleep_secs  = 300;          /* default 5 min */
static int    g_recursive   = 0;
static size_t g_mmap_thresh = 1048576;      /* 1 MiB default */

/* ── signal handler ──────────────────────────────────────────────────────── */
static void sigusr1_handler(int sig) { (void)sig; g_wakeup = 1; }

/* ── helpers ─────────────────────────────────────────────────────────────── */
static void log_action(const char *fmt, ...)
{
    va_list ap;
    char buf[2048];
    time_t now = time(NULL);
    struct tm *tm = localtime(&now);
    char timebuf[64];
    strftime(timebuf, sizeof(timebuf), "%Y-%m-%d %H:%M:%S", tm);

    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    syslog(LOG_INFO, "[%s] %s", timebuf, buf);
}

/* copy one regular file src_path → dst_path, update mtime */
static int copy_file(const char *src_path, const char *dst_path)
{
    struct stat st;
    if (stat(src_path, &st) < 0) return -1;

    int src_fd = open(src_path, O_RDONLY);
    if (src_fd < 0) return -1;

    int dst_fd = open(dst_path, O_WRONLY | O_CREAT | O_TRUNC, st.st_mode & 0777);
    if (dst_fd < 0) { close(src_fd); return -1; }

    int ret = 0;
    if ((size_t)st.st_size >= g_mmap_thresh && st.st_size > 0) {
        /* large file: mmap source, write to destination */
        void *map = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, src_fd, 0);
        if (map == MAP_FAILED) { ret = -1; goto done; }

        size_t remaining = (size_t)st.st_size;
        char  *ptr       = (char *)map;
        while (remaining > 0) {
            ssize_t w = write(dst_fd, ptr, remaining);
            if (w <= 0) { ret = -1; munmap(map, (size_t)st.st_size); goto done; }
            ptr += w; remaining -= (size_t)w;
        }
        munmap(map, (size_t)st.st_size);
        log_action("COPY(mmap) %s -> %s", src_path, dst_path);
    } else {
        /* small file: read/write */
        char buf[65536];
        ssize_t r;
        while ((r = read(src_fd, buf, sizeof(buf))) > 0) {
            char *p = buf; size_t left = (size_t)r;
            while (left > 0) {
                ssize_t w = write(dst_fd, p, left);
                if (w <= 0) { ret = -1; goto done; }
                p += w; left -= (size_t)w;
            }
        }
        if (r < 0) ret = -1;
        log_action("COPY(read/write) %s -> %s", src_path, dst_path);
    }

done:
    close(src_fd);
    close(dst_fd);

    if (ret == 0) {
        /* set mtime of destination to match source */
        struct utimbuf ut;
        ut.actime  = st.st_atime;
        ut.modtime = st.st_mtime;
        utime(dst_path, &ut);
    }
    return ret;
}

/* remove directory tree recursively (using only POSIX API) */
static int remove_tree(const char *path)
{
    struct stat st;
    if (lstat(path, &st) < 0) return -1;

    if (!S_ISDIR(st.st_mode)) {
        log_action("REMOVE file %s", path);
        return unlink(path);
    }

    DIR *d = opendir(path);
    if (!d) return -1;

    struct dirent *ent;
    int ret = 0;
    while ((ent = readdir(d)) != NULL) {
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
        char child[4096];
        snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
        if (remove_tree(child) < 0) ret = -1;
    }
    closedir(d);
    log_action("RMDIR %s", path);
    if (rmdir(path) < 0) ret = -1;
    return ret;
}

/* ── core sync logic ─────────────────────────────────────────────────────── */
/*
 * sync_dirs: synchronise src_dir → dst_dir (one level or recursive)
 *
 * Pass-1: iterate src, copy new/modified files (and recurse into subdirs if -R).
 * Pass-2: iterate dst, remove files/dirs absent from src.
 */
static void sync_dirs(const char *src_dir, const char *dst_dir)
{
    DIR *src_d = opendir(src_dir);
    if (!src_d) {
        syslog(LOG_ERR, "opendir(%s): %s", src_dir, strerror(errno));
        return;
    }

    /* ── Pass 1: src → dst ─────────────────────────────────────────────── */
    struct dirent *ent;
    while ((ent = readdir(src_d)) != NULL) {
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;

        char src_path[4096], dst_path[4096];
        snprintf(src_path, sizeof(src_path), "%s/%s", src_dir, ent->d_name);
        snprintf(dst_path, sizeof(dst_path), "%s/%s", dst_dir, ent->d_name);

        struct stat src_st;
        if (lstat(src_path, &src_st) < 0) continue;

        if (S_ISDIR(src_st.st_mode)) {
            if (!g_recursive) continue;   /* ignore dirs in non-recursive mode */

            /* ensure destination subdirectory exists */
            struct stat dst_st;
            if (stat(dst_path, &dst_st) < 0) {
                if (mkdir(dst_path, src_st.st_mode & 0777) < 0) {
                    syslog(LOG_ERR, "mkdir(%s): %s", dst_path, strerror(errno));
                    continue;
                }
                log_action("MKDIR %s", dst_path);
            }
            sync_dirs(src_path, dst_path);   /* recurse */
            continue;
        }

        if (!S_ISREG(src_st.st_mode)) continue;  /* skip symlinks etc. */

        /* check whether copy is needed */
        struct stat dst_st;
        int need_copy = 0;
        if (stat(dst_path, &dst_st) < 0) {
            need_copy = 1;   /* (a) file absent in dst */
        } else if (src_st.st_mtime > dst_st.st_mtime) {
            need_copy = 1;   /* (b) src newer */
        }

        if (need_copy) {
            if (copy_file(src_path, dst_path) < 0)
                syslog(LOG_ERR, "copy_file(%s->%s): %s", src_path, dst_path, strerror(errno));
        }
    }
    closedir(src_d);

    /* ── Pass 2: dst → remove orphans ──────────────────────────────────── */
    DIR *dst_d = opendir(dst_dir);
    if (!dst_d) return;

    while ((ent = readdir(dst_d)) != NULL) {
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;

        char src_path[4096], dst_path[4096];
        snprintf(src_path, sizeof(src_path), "%s/%s", src_dir, ent->d_name);
        snprintf(dst_path, sizeof(dst_path), "%s/%s", dst_dir, ent->d_name);

        struct stat dst_st;
        if (lstat(dst_path, &dst_st) < 0) continue;

        /* check existence in src */
        struct stat src_st;
        if (stat(src_path, &src_st) == 0) continue;  /* still exists in src */

        /* orphan: remove */
        if (S_ISDIR(dst_st.st_mode)) {
            if (g_recursive) {
                log_action("REMOVE orphan dir tree %s", dst_path);
                remove_tree(dst_path);
            }
            /* non-recursive: ignore dirs */
        } else if (S_ISREG(dst_st.st_mode)) {
            log_action("REMOVE orphan file %s", dst_path);
            if (unlink(dst_path) < 0)
                syslog(LOG_ERR, "unlink(%s): %s", dst_path, strerror(errno));
        }
        /* skip symlinks etc. */
    }
    closedir(dst_d);
}

/* ── daemonise (without daemon(3)) ──────────────────────────────────────── */
static void daemonise(void)
{
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); exit(EXIT_FAILURE); }
    if (pid > 0) exit(EXIT_SUCCESS);   /* parent exits */

    if (setsid() < 0) { perror("setsid"); exit(EXIT_FAILURE); }

    /* second fork: ensure no controlling terminal */
    pid = fork();
    if (pid < 0) { perror("fork2"); exit(EXIT_FAILURE); }
    if (pid > 0) exit(EXIT_SUCCESS);

    /* redirect std{in,out,err} to /dev/null */
    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
        dup2(devnull, STDIN_FILENO);
        dup2(devnull, STDOUT_FILENO);
        dup2(devnull, STDERR_FILENO);
        if (devnull > 2) close(devnull);
    }

    umask(0);
    chdir("/");
}

/* ── main ────────────────────────────────────────────────────────────────── */
int main(int argc, char *argv[])
{
    int opt;
    while ((opt = getopt(argc, argv, "Rs:t:")) != -1) {
        switch (opt) {
        case 'R': g_recursive   = 1;                         break;
        case 's': g_sleep_secs  = atoi(optarg);              break;
        case 't': g_mmap_thresh = (size_t)atol(optarg);      break;
        default:
            fprintf(stderr,
                "Usage: %s [-R] [-s sleep_secs] [-t mmap_threshold] SRC DST\n",
                argv[0]);
            return EXIT_FAILURE;
        }
    }

    if (optind + 2 > argc) {
        fprintf(stderr, "Usage: %s [-R] [-s secs] [-t bytes] SRC DST\n", argv[0]);
        return EXIT_FAILURE;
    }

    /* resolve paths */
    if (!realpath(argv[optind],   g_src) ||
        !realpath(argv[optind+1], g_dst)) {
        perror("realpath");
        return EXIT_FAILURE;
    }

    /* verify both are directories */
    struct stat st;
    if (stat(g_src, &st) < 0 || !S_ISDIR(st.st_mode)) {
        fprintf(stderr, "Error: '%s' is not a directory\n", g_src);
        return EXIT_FAILURE;
    }
    if (stat(g_dst, &st) < 0 || !S_ISDIR(st.st_mode)) {
        fprintf(stderr, "Error: '%s' is not a directory\n", g_dst);
        return EXIT_FAILURE;
    }

    printf("Starting daemon: src=%s dst=%s sleep=%ds recursive=%s mmap_thresh=%zu\n",
           g_src, g_dst, g_sleep_secs, g_recursive ? "yes" : "no", g_mmap_thresh);

    daemonise();

    openlog("syncd", LOG_PID | LOG_NDELAY, LOG_DAEMON);

    /* install SIGUSR1 handler */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sigusr1_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(SIGUSR1, &sa, NULL);

    log_action("Daemon started: src=%s dst=%s sleep=%ds recursive=%s mmap_thresh=%zu",
               g_src, g_dst, g_sleep_secs, g_recursive ? "yes" : "no", g_mmap_thresh);

    /* ── main loop ─────────────────────────────────────────────────────── */
    for (;;) {
        log_action("Sleeping for %d seconds", g_sleep_secs);

        /* interruptible sleep: wake on SIGUSR1 */
        int remaining = g_sleep_secs;
        while (remaining > 0 && !g_wakeup) {
            remaining = (int)sleep((unsigned)remaining);
        }

        if (g_wakeup) {
            g_wakeup = 0;
            log_action("Woken by SIGUSR1");
        } else {
            log_action("Woken naturally after %d seconds", g_sleep_secs);
        }

        log_action("Starting sync: %s -> %s", g_src, g_dst);
        sync_dirs(g_src, g_dst);
        log_action("Sync complete");
    }

    closelog();
    return EXIT_SUCCESS;
}
