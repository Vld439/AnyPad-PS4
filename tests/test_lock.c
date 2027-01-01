/* The instance lock: live, dead, from another boot, and in the old format. */
#include "../src/lock.h"

#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int g_fail;
#define CHECK(c) do { if (!(c)) { printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

#define LOCK "build/test_lock.lock"

static void write_lock(const char *text)
{
    FILE *f = fopen(LOCK, "w");
    fputs(text, f);
    fclose(f);
}

static pid_t dead_pid(void)
{
    pid_t p = fork();
    if (p == 0) _exit(0);
    waitpid(p, NULL, 0);
    return p;
}

int main(void)
{
    char text[64];
    long boot = lock_boot_time();
    struct timeval old[2];

    printf("the instance lock\n");
    CHECK(boot > 1000000000L);                      /* the boot time is readable */
    unlink(LOCK);

    CHECK(lock_take(LOCK));                         /* free: taken */
    {
        FILE *f = fopen(LOCK, "r");
        long pid = 0, b = 0;
        CHECK(f && fscanf(f, "%ld %ld", &pid, &b) == 2 && pid == (long)getpid() && b == boot);
        if (f) fclose(f);
    }
    lock_release();
    CHECK(access(LOCK, F_OK) != 0);                 /* released: gone */

    snprintf(text, sizeof text, "%d %ld\n", (int)getppid(), boot);
    write_lock(text);
    CHECK(!lock_take(LOCK));                        /* a live owner of this boot: refused */
    CHECK(access(LOCK, F_OK) == 0);                 /* and its lock is left alone */

    snprintf(text, sizeof text, "%d %ld\n", (int)dead_pid(), boot);
    write_lock(text);
    CHECK(!lock_take(LOCK));                        /* its id is dead, but it said "here" a moment ago */
    old[0].tv_sec = old[1].tv_sec = time(NULL) - 10; /* a crashed copy stops saying it */
    old[0].tv_usec = old[1].tv_usec = 0;
    utimes(LOCK, old);
    CHECK(lock_take(LOCK));                         /* its process is gone and it is not fresh: stale */
    lock_release();

    snprintf(text, sizeof text, "%d %ld\n", (int)getppid(), boot - 100);
    write_lock(text);
    CHECK(lock_take(LOCK));                         /* a live id, but from another boot: stale */
    lock_release();

    snprintf(text, sizeof text, "%d\n", (int)getppid());
    write_lock(text);                               /* old format, written just now */
    CHECK(!lock_take(LOCK));                        /* live: refused */
    old[0].tv_sec = old[1].tv_sec = boot - 3600;    /* ... and the same file from before the boot */
    old[0].tv_usec = old[1].tv_usec = 0;
    utimes(LOCK, old);
    CHECK(lock_take(LOCK));                         /* stale by its age */
    lock_release();

    write_lock("garbage\n");
    CHECK(lock_take(LOCK));                         /* unreadable: stale */
    lock_release();
    write_lock("");
    CHECK(lock_take(LOCK));                         /* empty: stale */
    lock_release();

    /* Rest Mode wake: refresh updates mtime and boot time in place */
    CHECK(lock_take(LOCK));
    old[0].tv_sec = old[1].tv_sec = time(NULL) - 30;
    old[0].tv_usec = old[1].tv_usec = 0;
    utimes(LOCK, old);
    CHECK(lock_refresh() == 1);
    {
        struct stat st;
        FILE *f = fopen(LOCK, "r");
        long pid = 0, b = 0;
        CHECK(stat(LOCK, &st) == 0 && (long)(time(NULL) - st.st_mtime) < 4);
        CHECK(f && fscanf(f, "%ld %ld", &pid, &b) == 2 && pid == (long)getpid() &&
              b >= boot - 2 && b <= boot + 5);
        if (f) fclose(f);
    }

    /* Missing lock file during sleep: lock_refresh re-acquires cleanly */
    unlink(LOCK);
    CHECK(lock_refresh() == 1);
    CHECK(access(LOCK, F_OK) == 0);

    /* Displaced during sleep by another live instance: lock_refresh yields and
     * neither lock_refresh() nor lock_release() removes the live owner's lock */
    unlink(LOCK);
    snprintf(text, sizeof text, "%d %ld\n", (int)getppid(), lock_boot_time());
    write_lock(text);
    lock_keepalive();                               /* orphaned: must not touch successor */
    CHECK(lock_refresh() == 0);
    CHECK(access(LOCK, F_OK) == 0);
    lock_release();
    CHECK(access(LOCK, F_OK) == 0);

    /* Displaced by a stale/dead lock: lock_refresh reclaims it */
    unlink(LOCK);
    snprintf(text, sizeof text, "%d %ld\n", (int)dead_pid(), lock_boot_time());
    write_lock(text);
    old[0].tv_sec = old[1].tv_sec = time(NULL) - 10;
    old[0].tv_usec = old[1].tv_usec = 0;
    utimes(LOCK, old);
    CHECK(lock_refresh() == 1);
    lock_release();
    CHECK(access(LOCK, F_OK) != 0);

    /* Zero-IO silent park: lock_suspend() closes FD without unlinking, makes
     * lock_keepalive() a pure no-op (zero disk touches), and lock_refresh()
     * verifies the inode and reopens/rewrites in place on wake. */
    CHECK(lock_take(LOCK));
    {
        struct stat st_before, st_mid, st_after;
        CHECK(stat(LOCK, &st_before) == 0);
        old[0].tv_sec = old[1].tv_sec = time(NULL) - 30;
        old[0].tv_usec = old[1].tv_usec = 0;
        utimes(LOCK, old);
        lock_suspend();
        CHECK(access(LOCK, F_OK) == 0);
        lock_keepalive();                           /* must NOT touch disk while suspended */
        CHECK(stat(LOCK, &st_mid) == 0 && (long)(time(NULL) - st_mid.st_mtime) >= 25);
        CHECK(lock_refresh() == 1);
        CHECK(stat(LOCK, &st_after) == 0 && st_after.st_ino == st_before.st_ino &&
              (long)(time(NULL) - st_after.st_mtime) < 4);
    }

    /* Suspended, then displaced by a live successor: lock_refresh yields and
     * neither lock_refresh() nor lock_release() removes the successor's lock. */
    lock_suspend();
    unlink(LOCK);
    snprintf(text, sizeof text, "%d %ld\n", (int)getppid(), lock_boot_time());
    write_lock(text);
    CHECK(lock_refresh() == 0);
    CHECK(access(LOCK, F_OK) == 0);
    lock_release();
    CHECK(access(LOCK, F_OK) == 0);
    unlink(LOCK);

    /* Signal while silently parked (without displacement): lock_release()
     * unlinks our own lock file via saved dev/ino. */
    CHECK(lock_take(LOCK));
    lock_suspend();
    lock_release();
    CHECK(access(LOCK, F_OK) != 0);

    /* Signal while silently parked (after displacement): lock_release() must
     * NOT unlink the successor's lock file. */
    CHECK(lock_take(LOCK));
    lock_suspend();
    unlink(LOCK);
    snprintf(text, sizeof text, "%d %ld\n", (int)getppid(), lock_boot_time());
    write_lock(text);
    lock_release();
    CHECK(access(LOCK, F_OK) == 0);
    unlink(LOCK);

    printf(g_fail ? "%d check(s) failed\n" : "all lock checks passed\n", g_fail);
    return g_fail != 0;
}
