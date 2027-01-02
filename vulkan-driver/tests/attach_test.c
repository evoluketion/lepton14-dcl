/* A library's calls must still reach the shim after an app has put libc's functions back in its table. */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "shim.h"
static int calls;
int shim_open(const char *p, int f, ...) { calls++; return 11; }
int shim_openat(int d, const char *p, int f, ...) { calls++; return 12; }
int shim_close(int fd) { calls++; return 13; }
int shim_ioctl(int fd, int r, ...) { calls++; return 14; }
void *shim_mmap(void *a, size_t n, int p, int f, int fd, off_t o) { calls++; return (void *)15; }
int main(int c, char **v)
{
    void *l = dlopen(v[1], RTLD_NOW); int (*use)(void) = (int (*)(void))dlsym(l, "use"); Dl_info d; dladdr((void *)use, &d);
    printf("before: %d\n", use()); printf("attached: %d\n", shim_attach((void *)use)); calls = 0; printf("after: %d (%d calls)\n", use(), calls);
    uintptr_t slot = (uintptr_t)d.dli_fbase + strtoul(v[2], NULL, 16); mprotect((void *)(slot & ~4095ul), 4096, 3); *(void **)slot = dlsym(RTLD_DEFAULT, "ioctl");
    calls = 0; printf("table overwritten: %d (%d calls)\n", use(), calls); return calls == 3 ? 0 : 1;
}
