#define _XOPEN_SOURCE 700
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <syslog.h>
#include <dirent.h>
#include <utime.h>
#include <sys/stat.h>
#include <sys/mman.h>

static volatile sig_atomic_t wakeup = 0;
static int   recursive   = 0;
static int   sleep_secs  = 300;
static size_t mmap_thr   = 1048576;

static void handler(int s) { (void)s; wakeup = 1; }

static void copy(const char *src, const char *dst)
{
    struct stat st;
    stat(src, &st);
    int fi = open(src, O_RDONLY);
    int fo = open(dst, O_WRONLY|O_CREAT|O_TRUNC, st.st_mode & 0777);

    if ((size_t)st.st_size >= mmap_thr && st.st_size > 0) {
        char *m = mmap(NULL, st.st_size, PROT_READ, MAP_SHARED, fi, 0);
        write(fo, m, st.st_size);
        munmap(m, st.st_size);
        syslog(LOG_INFO, "COPY(mmap) %s -> %s", src, dst);
    } else {
        char buf[65536]; ssize_t r;
        while ((r = read(fi, buf, sizeof buf)) > 0) write(fo, buf, r);
        syslog(LOG_INFO, "COPY(rw) %s -> %s", src, dst);
    }

    close(fi); close(fo);
    struct utimbuf ut = { st.st_atime, st.st_mtime };
    utime(dst, &ut);
}

static void rmtree(const char *path)
{
    struct stat st; 
    lstat(path, &st);
    if (!S_ISDIR(st.st_mode)) { unlink(path); return; }
    DIR *d = opendir(path); 
    struct dirent *e;
    while ((e = readdir(d)))
        if (strcmp(e->d_name,".") && strcmp(e->d_name,"..")) {
            char c[4096]; 
            snprintf(c, sizeof c, "%s/%s", path, e->d_name);
            rmtree(c);
        }
    closedir(d); rmdir(path);
}

static void sync_dirs(const char *src, const char *dst)
{
    /* pass 1: src -> dst */
    DIR *d = opendir(src); 
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name,".") || !strcmp(e->d_name,"..")) continue;
        char sp[4096], dp[4096];
        snprintf(sp, sizeof sp, "%s/%s", src, e->d_name);
        snprintf(dp, sizeof dp, "%s/%s", dst, e->d_name);
        struct stat ss, ds;
        lstat(sp, &ss);
        if (S_ISDIR(ss.st_mode)) {
            if (!recursive) continue;
            if (stat(dp, &ds) < 0) mkdir(dp, ss.st_mode & 0777);
            sync_dirs(sp, dp);
        } else if (S_ISREG(ss.st_mode)) {
            if (stat(dp, &ds) < 0 || ss.st_mtime > ds.st_mtime)
                copy(sp, dp);
        }
    }
    closedir(d);

    /* pass 2: usun sieroty z dst */
    d = opendir(dst);
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name,".") || !strcmp(e->d_name,"..")) continue;
        char sp[4096], dp[4096];
        snprintf(sp, sizeof sp, "%s/%s", src, e->d_name);
        snprintf(dp, sizeof dp, "%s/%s", dst, e->d_name);
        struct stat ss, ds; lstat(dp, &ds);
        if (stat(sp, &ss) == 0) continue;
        if (S_ISDIR(ds.st_mode) && recursive) { syslog(LOG_INFO,"RMDIR %s",dp); rmtree(dp); }
        else if (S_ISREG(ds.st_mode)) { syslog(LOG_INFO,"RM %s",dp); unlink(dp); }
    }
    closedir(d);
}

int main(int argc, char *argv[])
{
    int o;
    while ((o = getopt(argc, argv, "Rs:t:")) != -1)
        switch (o) {
        case 'R': recursive  = 1;             break;
        case 's': sleep_secs = atoi(optarg);  break;
        case 't': mmap_thr   = atol(optarg);  break;
        default: fprintf(stderr,"uzycie: %s [-R] [-s sek] [-t prog] SRC DST\n",argv[0]); return 1;
        }

    if (optind+2 > argc) { fprintf(stderr,"podaj SRC i DST\n"); return 1; }

    char src[4096], dst[4096];
    realpath(argv[optind],   src);
    realpath(argv[optind+1], dst);

    struct stat st;
    if (stat(src,&st)<0 || !S_ISDIR(st.st_mode)) { fprintf(stderr,"%s nie jest katalogiem\n",src); return 1; }
    if (stat(dst,&st)<0 || !S_ISDIR(st.st_mode)) { fprintf(stderr,"%s nie jest katalogiem\n",dst); return 1; }

    /* daemonizacja */
    pid_t pid = fork(); if (pid>0) return 0; if (pid<0) return 1;
    setsid();
    pid = fork(); if (pid>0) return 0; if (pid<0) return 1;
    int nul = open("/dev/null", O_RDWR);
    dup2(nul,0); dup2(nul,1); dup2(nul,2); close(nul);
    umask(0); chdir("/");

    openlog("syncd", LOG_PID, LOG_DAEMON);

    struct sigaction sa = {0};
    sa.sa_handler = handler; sa.sa_flags = SA_RESTART;
    sigaction(SIGUSR1, &sa, NULL);

    syslog(LOG_INFO, "start src=%s dst=%s", src, dst);

    for (;;) {
        syslog(LOG_INFO, "spi %d sek", sleep_secs);
        int rem = sleep_secs;
        while (rem > 0 && !wakeup) rem = sleep(rem);
        wakeup = 0;
        syslog(LOG_INFO, "synchronizuje");
        sync_dirs(src, dst);
        syslog(LOG_INFO, "gotowe");
    }
}
