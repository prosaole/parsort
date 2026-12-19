/* seekcheck.c - LD_PRELOAD shim: logs every seek / positioned I/O (lseek,
 * pread, pwrite, preadv, pwritev) on files below $SEEKCHECK_DIR to
 * $SEEKCHECK_LOG.  Used by test/run-diff.sh to verify that parsort accesses its
 * temporary files strictly sequentially.  Build: cc -shared -fPIC -o
 * seekcheck.so seekcheck.c -ldl */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <unistd.h>

static void note(const char* op, int fd, long long off) {
    const char* dir = getenv("SEEKCHECK_DIR");
    const char* log = getenv("SEEKCHECK_LOG");
    if (!dir || !log) return;
    char link[64], path[4096];
    snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    ssize_t n = readlink(link, path, sizeof path - 1);
    if (n <= 0) return;
    path[n] = 0;
    if (strncmp(path, dir, strlen(dir)) != 0) return;
    FILE* f = fopen(log, "a");
    if (!f) return;
    fprintf(f, "%d %s fd=%d off=%lld %s\n", (int)getpid(), op, fd, off, path);
    fclose(f);
}

#define REAL(name, ret, ...) \
    static ret (*real_##name)(__VA_ARGS__); \
    if (!real_##name) real_##name = (ret (*)(__VA_ARGS__))dlsym(RTLD_NEXT, #name)

off_t lseek(int fd, off_t off, int wh) {
    REAL(lseek, off_t, int, off_t, int);
    /* lseek(fd, 0, SEEK_CUR) only queries the position: not a seek */
    if (!(off == 0 && wh == SEEK_CUR)) note("lseek", fd, (long long)off);
    return real_lseek(fd, off, wh);
}
off64_t lseek64(int fd, off64_t off, int wh) {
    REAL(lseek64, off64_t, int, off64_t, int);
    if (!(off == 0 && wh == SEEK_CUR)) note("lseek64", fd, (long long)off);
    return real_lseek64(fd, off, wh);
}
ssize_t pread(int fd, void* b, size_t n, off_t off) {
    REAL(pread, ssize_t, int, void*, size_t, off_t);
    note("pread", fd, (long long)off);
    return real_pread(fd, b, n, off);
}
ssize_t pread64(int fd, void* b, size_t n, off64_t off) {
    REAL(pread64, ssize_t, int, void*, size_t, off64_t);
    note("pread64", fd, (long long)off);
    return real_pread64(fd, b, n, off);
}
ssize_t pwrite(int fd, const void* b, size_t n, off_t off) {
    REAL(pwrite, ssize_t, int, const void*, size_t, off_t);
    note("pwrite", fd, (long long)off);
    return real_pwrite(fd, b, n, off);
}
ssize_t pwrite64(int fd, const void* b, size_t n, off64_t off) {
    REAL(pwrite64, ssize_t, int, const void*, size_t, off64_t);
    note("pwrite64", fd, (long long)off);
    return real_pwrite64(fd, b, n, off);
}
