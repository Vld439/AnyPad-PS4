#include "lock.h"
#include "log.h"

#include <sys/stat.h>
#if defined(__has_include)
#if __has_include(<sys/sysctl.h>)
#include <sys/sysctl.h>
#endif
#endif
#include <sys/time.h>
#include <sys/types.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>

static int g_fd = -1;
static char g_path[256];
static dev_t g_dev;
static ino_t g_ino;
static long g_boot;
static int g_suspended;

/* A copy touches the lock once a second while it runs. A lock updated a moment
 * ago belongs to a copy that is still starting up, even when its process id
 * cannot be checked (that is how two copies once ran together: the second one
 * saw the id as dead because kill() could not tell). */
#define LOCK_FRESH_S 4

static int lock_is_fresh(const struct stat *st)
{
    time_t now = time(NULL);

    return (long)(now - st->st_mtime) < LOCK_FRESH_S;
}

static int port_8095_open(void)
{
    struct sockaddr_in sin;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return 0;
    memset(&sin, 0, sizeof sin);
    sin.sin_family = AF_INET;
    sin.sin_port = htons(8095);
    sin.sin_addr.s_addr = inet_addr("127.0.0.1");
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    int res = connect(fd, (struct sockaddr *)&sin, sizeof sin);
    close(fd);
    return res == 0 || errno == EINPROGRESS || errno == EALREADY;
}

long lock_boot_time(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        time_t now = time(NULL);
        if (now > ts.tv_sec) return (long)(now - ts.tv_sec);
    }
#if defined(CTL_KERN) && defined(KERN_BOOTTIME)
    int mib[2] = { CTL_KERN, KERN_BOOTTIME };
    struct timeval tv;
    size_t len = sizeof tv;

    if (sysctl(mib, 2, &tv, &len, NULL, 0) == 0) return (long)tv.tv_sec;
#elif defined(__linux__)
    struct timespec ts_boot, ts_now;
    if (clock_gettime(CLOCK_BOOTTIME, &ts_boot) == 0 && clock_gettime(CLOCK_REALTIME, &ts_now) == 0) {
        return (long)(ts_now.tv_sec - ts_boot.tv_sec);
    }
#endif
    return 0;
}

/* Is the lock at `path` held by a copy that is really running? */
static int lock_is_live(const char *path, long boot)
{
    char buf[64];
    struct stat st;
    long pid = 0, lock_boot = 0;
    int fd = open(path, O_RDONLY), fields;
    ssize_t n;

    if (fd < 0) return 0;
    n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = '\0';

    fields = sscanf(buf, "%ld %ld", &pid, &lock_boot);
    if (fields < 1 || pid <= 0 || pid == (long)getpid()) return 0;

    if (fields == 2) {
        if (boot && labs(lock_boot - boot) > 5) return 0; /* from another boot */
    } else if (boot && stat(path, &st) == 0 && (long)st.st_mtime < boot) {
        return 0;                       /* an older lock (id only), written before this boot */
    }

    if (stat(path, &st) == 0 && lock_is_fresh(&st)) return 1;
    if (kill((pid_t)pid, 0) == 0) return 1;
    if (errno == EPERM) return port_8095_open();
    return 0;
}

int lock_take(const char *path)
{
    char buf[64];
    long boot = lock_boot_time();
    int attempt;

    snprintf(g_path, sizeof g_path, "%s", path);
    for (attempt = 0; attempt < 2; attempt++) {
        int fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0644);
        if (fd >= 0) {
            struct stat st;
            int n = snprintf(buf, sizeof buf, "%d %ld\n", (int)getpid(), boot);
            if (write(fd, buf, (size_t)n) != n) {
                close(fd);
                unlink(path);
                return 0;
            }
            if (fstat(fd, &st) == 0) {
                g_dev = st.st_dev;
                g_ino = st.st_ino;
            }
            g_fd = fd;
            g_boot = boot;
            g_suspended = 0;
            return 1;
        }
        if (errno != EEXIST) return 0;
        if (lock_is_live(path, boot)) return 0;         /* another copy runs */
        log_line("stale lock, taking it over");
        unlink(path);
    }
    return 0;
}

static int lock_owns_path(void)
{
    struct stat fd_st, path_st;

    if (g_fd < 0 || !g_path[0]) return 0;
    if (fstat(g_fd, &fd_st) != 0 || stat(g_path, &path_st) != 0) return 0;
    return fd_st.st_dev == path_st.st_dev && fd_st.st_ino == path_st.st_ino;
}

/* Verifies that an opened lock file is still our own (dev/ino AND stored
 * pid + boot), guarding against filesystem inode recycling after close(). */
static int lock_fd_matches_ours(int fd)
{
    struct stat fd_st;
    char buf[64];
    long pid = 0, lock_boot = 0;
    ssize_t n;

    if (fstat(fd, &fd_st) != 0) return 0;
    if (fd_st.st_dev != g_dev || fd_st.st_ino != g_ino) return 0;
    if (lseek(fd, 0, SEEK_SET) != 0) return 0;
    n = read(fd, buf, sizeof buf - 1);
    if (n <= 0) return 0;
    buf[n] = '\0';
    return sscanf(buf, "%ld %ld", &pid, &lock_boot) == 2 &&
           pid == (long)getpid() && lock_boot == g_boot;
}

void lock_keepalive(void)
{
    if (g_suspended || !lock_owns_path()) return;
    (void)utimes(g_path, NULL);         /* both times to now: "still here" */
}

void lock_suspend(void)
{
    struct stat fd_st;

    if (g_fd < 0) return;
    if (fstat(g_fd, &fd_st) == 0) {
        g_dev = fd_st.st_dev;
        g_ino = fd_st.st_ino;
        g_suspended = 1;
    }
    close(g_fd);
    g_fd = -1;
}

static int lock_rewrite_fd(int fd, long boot)
{
    char buf[64];
    int n = snprintf(buf, sizeof buf, "%d %ld\n", (int)getpid(), boot);

    if (lseek(fd, 0, SEEK_SET) == 0 && ftruncate(fd, 0) == 0 &&
        write(fd, buf, (size_t)n) == n) {
        (void)fsync(fd);
        (void)utimes(g_path, NULL);
        g_boot = boot;
        return 1;
    }
    return 0;
}

int lock_refresh(void)
{
    long boot = lock_boot_time();

    if (!g_path[0]) return 0;
    if (g_fd < 0 && g_suspended) {
        int fd;
        g_suspended = 0;
        fd = open(g_path, O_RDWR);
        if (fd >= 0) {
            if (lock_fd_matches_ours(fd) && lock_rewrite_fd(fd, boot)) {
                g_fd = fd;
                return 1;
            }
            close(fd);
        }
        /* File vanished or was replaced by another instance while we slept. */
        {
            char saved[sizeof g_path];
            snprintf(saved, sizeof saved, "%s", g_path);
            return lock_take(saved);
        }
    }
    if (lock_owns_path()) {
        /* Rewrite pid + updated boot time in place: CLOCK_MONOTONIC vs
         * CLOCK_REALTIME shifts across Rest Mode suspend, so keeping the
         * old boot value would let a newly started copy treat us as stale. */
        if (lock_rewrite_fd(g_fd, boot)) return 1;
    }
    /* Path disappeared, was replaced by another instance while we slept, or
     * could not be updated in place. Drop our orphaned fd without unlinking
     * g_path (it may belong to a live successor) and try to take it cleanly. */
    if (g_fd >= 0) {
        close(g_fd);
        g_fd = -1;
    }
    {
        char saved[sizeof g_path];
        snprintf(saved, sizeof saved, "%s", g_path);
        return lock_take(saved);
    }
}

void lock_release(void)
{
    if (g_fd >= 0) {
        int own = lock_owns_path();
        close(g_fd);
        if (own) unlink(g_path);
        g_fd = -1;
        g_suspended = 0;
        return;
    }
    if (g_suspended && g_path[0]) {
        int fd = open(g_path, O_RDONLY);
        int own = 0;
        if (fd >= 0) {
            own = lock_fd_matches_ours(fd);
            close(fd);
        }
        if (own) unlink(g_path);
        g_suspended = 0;
    }
}
