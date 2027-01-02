#pragma once
#include <stddef.h>
#include <sys/types.h>

int shim_open(const char *path, int flags, ...);
int shim_openat(int directory, const char *path, int flags, ...);
int shim_close(int fd);
int shim_ioctl(int fd, int request, ...);
void *shim_mmap(void *address, size_t size, int protection, int flags, int fd, off_t offset);

/* Redirects the calls of one loaded library. symbol is any address in it. Returns how many it redirected. */
int shim_attach(const void *symbol);

struct shim_system {
    int (*open)(const char *, int, ...);
    int (*openat)(int, const char *, int, ...);
    int (*close)(int);
    int (*ioctl)(int, int, ...);
    void *(*mmap)(void *, size_t, int, int, int, off_t);
};
#ifdef SHIM_TEST
const struct shim_system *shim_test_system(void);
#endif
