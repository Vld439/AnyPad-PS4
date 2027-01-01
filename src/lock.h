/* One running copy of AnyPad PS4 at a time.
 *
 * The lock is a file holding the owner's process id and the console's boot
 * time. It lives on persistent storage, so after a reboot or a crash it is
 * still there; a lock from another boot, or whose process is gone, is stale
 * and is taken over. (Process ids start again at every boot, so the id alone
 * says nothing: a stale lock once looked like a running copy.) */
#ifndef ANYPAD_LOCK_H
#define ANYPAD_LOCK_H

/* Returns 1 with the lock held, 0 if another copy is running or the file
 * cannot be created. */
int  lock_take(const char *path);
/* Says "still here" while running; call it once a second. */
void lock_keepalive(void);
/* Closes the lock file descriptor without removing the lock file, so zero
 * open descriptors or metadata writes touch /data during Rest Mode suspend.
 * Call lock_refresh() after waking to re-verify ownership and reopen it. */
void lock_suspend(void);
/* Verifies lock ownership after waking from Rest Mode and refreshes its
 * boot timestamp and mtime. Returns 1 if this process still owns the lock
 * (or cleanly re-acquired it), 0 if another live copy now holds it. */
int  lock_refresh(void);
void lock_release(void);

/* The boot time of this machine, in seconds since 1970; 0 if unknown. */
long lock_boot_time(void);

#endif
