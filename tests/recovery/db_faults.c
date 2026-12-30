// SPDX-License-Identifier: Apache-2.0
// LD_PRELOAD helper for db_keep.py: counts the calls that change (or read) files below FAULT_DIR and, at call FAULT_AT,
// lets the disk be full from then on (FAULT_MODE=full), kills the process like a power cut (kill), or makes every read
// fail with EIO (eio, counts reads). Touches FAULT_MARK when it happens.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static long count_;

static int watched(const char* p) {
    const char* d = getenv("FAULT_DIR");
    if (!d || strncmp(p, d, strlen(d)) != 0) return 0;
    const char* r = p + strlen(d);
    return strncmp(r, "/library.db", 11) == 0 || strncmp(r, "/backups", 8) == 0;
}
static int watched_fd(int fd) {
    char l[64], p[4096];
    snprintf(l, sizeof l, "/proc/self/fd/%d", fd);
    ssize_t n = readlink(l, p, sizeof p - 1);
    if (n <= 0) return 0;
    p[n] = 0;
    return watched(p);
}
// 1 = this call fails.
static int fault(int reading) {
    const char *m = getenv("FAULT_MODE"), *at = getenv("FAULT_AT");
    if (!m || !at || reading != (strcmp(m, "eio") == 0)) return 0;
    pthread_mutex_lock(&mu);
    long n = ++count_, a = atol(at);
    pthread_mutex_unlock(&mu);
    if (n < a) return 0;
    if (n == a) {
        int fd = (int)((int (*)(const char*, int, ...))dlsym(RTLD_NEXT, "open"))(getenv("FAULT_MARK"), O_CREAT | O_WRONLY, 0600);
        if (fd >= 0) close(fd);
        if (strcmp(m, "kill") == 0) { kill(getpid(), SIGKILL); pause(); }
    }
    errno = reading ? EIO : ENOSPC;
    return 1;
}
#define REAL(name) ((__typeof__(&name))dlsym(RTLD_NEXT, #name))
#define CHANGE_FD(fd) if (watched_fd(fd) && fault(0)) return -1

ssize_t write(int fd, const void* b, size_t n) { CHANGE_FD(fd); return REAL(write)(fd, b, n); }
ssize_t pwrite(int fd, const void* b, size_t n, off_t o) { CHANGE_FD(fd); return REAL(pwrite)(fd, b, n, o); }
ssize_t pwrite64(int fd, const void* b, size_t n, off64_t o) { CHANGE_FD(fd); return REAL(pwrite64)(fd, b, n, o); }
int ftruncate(int fd, off_t n) { CHANGE_FD(fd); return REAL(ftruncate)(fd, n); }
int ftruncate64(int fd, off64_t n) { CHANGE_FD(fd); return REAL(ftruncate64)(fd, n); }
int fallocate(int fd, int m, off_t o, off_t n) { CHANGE_FD(fd); return REAL(fallocate)(fd, m, o, n); }
int fallocate64(int fd, int m, off64_t o, off64_t n) { CHANGE_FD(fd); return REAL(fallocate64)(fd, m, o, n); }
int posix_fallocate(int fd, off_t o, off_t n) { if (watched_fd(fd) && fault(0)) return ENOSPC; return REAL(posix_fallocate)(fd, o, n); }
int posix_fallocate64(int fd, off64_t o, off64_t n) { if (watched_fd(fd) && fault(0)) return ENOSPC; return REAL(posix_fallocate64)(fd, o, n); }
int fsync(int fd) { CHANGE_FD(fd); return REAL(fsync)(fd); }
int fdatasync(int fd) { CHANGE_FD(fd); return REAL(fdatasync)(fd); }
int rename(const char* a, const char* b) { if ((watched(a) || watched(b)) && fault(0)) return -1; return REAL(rename)(a, b); }
int unlink(const char* p) {   // a full disk does not stop a removal, a power cut may come before it
    const char* m = getenv("FAULT_MODE");
    if (m && strcmp(m, "kill") == 0 && watched(p)) fault(0);
    return REAL(unlink)(p);
}
static int create_fault(const char* p, int f) { return (f & O_CREAT) && watched(p) && access(p, F_OK) != 0 && fault(0); }
int open(const char* p, int f, ...) {
    va_list v; va_start(v, f); mode_t m = (f & (O_CREAT | O_TMPFILE)) ? va_arg(v, mode_t) : 0; va_end(v);
    return create_fault(p, f) ? -1 : REAL(open)(p, f, m);
}
int open64(const char* p, int f, ...) {
    va_list v; va_start(v, f); mode_t m = (f & (O_CREAT | O_TMPFILE)) ? va_arg(v, mode_t) : 0; va_end(v);
    return create_fault(p, f) ? -1 : REAL(open64)(p, f, m);
}
FILE* fopen(const char* p, const char* m) { if (m[0] == 'w' && watched(p) && fault(0)) return NULL; return REAL(fopen)(p, m); }
FILE* fopen64(const char* p, const char* m) { if (m[0] == 'w' && watched(p) && fault(0)) return NULL; return REAL(fopen64)(p, m); }
ssize_t read(int fd, void* b, size_t n) { if (watched_fd(fd) && fault(1)) return -1; return REAL(read)(fd, b, n); }
ssize_t pread(int fd, void* b, size_t n, off_t o) { if (watched_fd(fd) && fault(1)) return -1; return REAL(pread)(fd, b, n, o); }
ssize_t pread64(int fd, void* b, size_t n, off64_t o) { if (watched_fd(fd) && fault(1)) return -1; return REAL(pread64)(fd, b, n, o); }
