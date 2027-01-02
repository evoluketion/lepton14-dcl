/* Calls the adapter the way a KGSL Turnip does, on top of the fake kernel. */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include "msm_kgsl.h"
#include <linux/dma-heap.h>
#include "shim.h"
#include "fake_msm.h"
#define OK(x) do { if (!(x)) { printf("FAIL line %d: %s (errno %d)\n", __LINE__, #x, errno); exit(1); } } while (0)
static int fd;
static struct kgsl_gpumem_alloc_id get(uint64_t size, unsigned flags) { struct kgsl_gpumem_alloc_id a = {.size = size, .flags = flags}; OK(!shim_ioctl(fd, IOCTL_KGSL_GPUMEM_ALLOC_ID, &a)); return a; }
static void put(unsigned id) { struct kgsl_gpumem_free_id f = {.id = id}; OK(!shim_ioctl(fd, IOCTL_KGSL_GPUMEM_FREE_ID, &f)); }
static unsigned context(void) { struct kgsl_drawctxt_create c = {0}; OK(!shim_ioctl(fd, IOCTL_KGSL_DRAWCTXT_CREATE, &c)); return c.drawctxt_id; }
static unsigned run(unsigned ctx, uint64_t at, struct kgsl_command_syncpoint *s, int n)
{
    struct kgsl_command_object o = {.gpuaddr = at, .size = 64, .flags = KGSL_CMDLIST_IB};
    struct kgsl_gpu_command r = {.cmdlist = (uintptr_t)&o, .cmdsize = sizeof o, .numcmds = 1, .synclist = (uintptr_t)s, .syncsize = sizeof *s, .numsyncs = n, .context_id = ctx};
    OK(!shim_ioctl(fd, IOCTL_KGSL_GPU_COMMAND, &r)); return r.timestamp;
}
static int wait_ts(unsigned ctx, unsigned ts, unsigned ms) { struct kgsl_device_waittimestamp_ctxtid w = {ctx, ts, ms}; return shim_ioctl(fd, IOCTL_KGSL_DEVICE_WAITTIMESTAMP_CTXTID, &w) ? errno : 0; }
static unsigned retired(unsigned ctx) { struct kgsl_cmdstream_readtimestamp_ctxtid r = {.context_id = ctx, .type = KGSL_TIMESTAMP_RETIRED}; OK(!shim_ioctl(fd, IOCTL_KGSL_CMDSTREAM_READTIMESTAMP_CTXTID, &r)); return r.timestamp; }
static int fence(unsigned ctx, unsigned ts) { int f = -1; struct kgsl_timestamp_event e = {.type = KGSL_TIMESTAMP_EVENT_FENCE, .timestamp = ts, .context_id = ctx, .priv = &f, .len = sizeof f}; OK(!shim_ioctl(fd, IOCTL_KGSL_TIMESTAMP_EVENT, &e)); return f; }
static void *stress(void *seed)
{
    unsigned r = (unsigned)(uintptr_t)seed, ctx = context(); struct kgsl_gpumem_alloc_id b[64] = {0};
    for (int i = 0; i < 20000; i++) {
        r = r * 1103515245 + 12345; int k = r >> 16 & 63;
        if (b[k].id) { if (r & 256) run(ctx, b[k].gpuaddr, NULL, 0); put(b[k].id); b[k].id = 0; }
        else { b[k] = get((r >> 8 & 0xfffff) + 1, 0); for (int j = 0; j < 64; j++) if (j != k && b[j].id) OK(b[k].gpuaddr + b[k].mmapsize <= b[j].gpuaddr || b[j].gpuaddr + b[j].mmapsize <= b[k].gpuaddr); }
    }
    for (int k = 0; k < 64; k++) if (b[k].id) put(b[k].id);
    struct kgsl_drawctxt_destroy d = {ctx}; OK(!shim_ioctl(fd, IOCTL_KGSL_DRAWCTXT_DESTROY, &d)); return NULL;
}
static void *reopen(void *arg)
{
    for (int i = 0; i < 3000; i++) { int other = shim_open("/dev/kgsl-3d0", O_RDWR | O_CLOEXEC); OK(other >= 0 && other != fd && !shim_close(other)); }
    __atomic_store_n((int *)arg, 1, __ATOMIC_RELEASE); return NULL;
}
int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    fd = shim_open("/dev/kgsl-3d0", O_RDWR | O_CLOEXEC); OK(fd >= 0);
    struct kgsl_devinfo info; struct kgsl_device_getproperty p = {KGSL_PROP_DEVICE_INFO, &info, sizeof info};
    OK(!shim_ioctl(fd, IOCTL_KGSL_DEVICE_GETPROPERTY, &p) && info.chip_id == 0x43050a01 && info.gmem_sizebytes == 3 << 20);
    uint32_t mode = 0; p = (struct kgsl_device_getproperty){KGSL_PROP_UBWC_MODE, &mode, 4}; OK(!shim_ioctl(fd, IOCTL_KGSL_DEVICE_GETPROPERTY, &p) && mode == KGSL_UBWC_4_0);
    uint64_t trap = 0; p = (struct kgsl_device_getproperty){KGSL_PROP_UCHE_TRAP_BASE, &trap, 8}; OK(!shim_ioctl(fd, IOCTL_KGSL_DEVICE_GETPROPERTY, &p) && trap == 0x1fffffffff000ull);
    puts("ok  GPU details");

    unsigned base = fake.live, ctx = context(), other = context();
    struct kgsl_gpumem_alloc_id a = get(5000, 0), b = get(100, KGSL_CACHEMODE_WRITEBACK << KGSL_CACHEMODE_SHIFT | KGSL_MEMFLAGS_IOCOHERENT);
    OK(a.mmapsize == 8192 && a.gpuaddr && a.id != b.id && (b.flags & KGSL_MEMFLAGS_IOCOHERENT) && fake_mapped(a.gpuaddr, 8192));
    uint32_t *m = shim_mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)a.id << 12), *n = shim_mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)a.id << 12);
    OK(m != MAP_FAILED && n != MAP_FAILED); m[7] = 42; OK(n[7] == 42); munmap(m, 8192); munmap(n, 8192);
    OK(shim_mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 999 << 12) == MAP_FAILED);
    struct kgsl_gpumem_alloc_id svm = {.size = 4096, .flags = KGSL_MEMFLAGS_USE_CPU_MAP}; OK(shim_ioctl(fd, IOCTL_KGSL_GPUMEM_ALLOC_ID, &svm));
    puts("ok  memory and mapping");

    unsigned t1 = run(ctx, a.gpuaddr, NULL, 0), t2 = run(ctx, a.gpuaddr, NULL, 0); OK(t2 == t1 + 1 && !wait_ts(ctx, t2, UINT32_MAX) && retired(ctx) == t2);
    fake_hold = 1; unsigned t3 = run(ctx, a.gpuaddr, NULL, 0);
    OK(wait_ts(ctx, t3, 1) == ETIMEDOUT && retired(ctx) == t2 && !wait_ts(ctx, t2, 1) && wait_ts(ctx, t3 + 1, 1) == EINVAL);
    int f1 = fence(ctx, t3), f2 = fence(ctx, t2), f0 = fence(ctx, 0); OK(f1 >= 0 && f2 >= 0 && f0 >= 0);
    struct kgsl_cmd_syncpoint_timestamp ts = {ctx, t3}; struct kgsl_cmd_syncpoint_fence s1 = {f1}, s2 = {f2};
    struct kgsl_command_syncpoint s[3] = {{(uintptr_t)&ts, sizeof ts, KGSL_CMD_SYNCPOINT_TYPE_TIMESTAMP}, {(uintptr_t)&s1, sizeof s1, KGSL_CMD_SYNCPOINT_TYPE_FENCE}, {(uintptr_t)&s2, sizeof s2, KGSL_CMD_SYNCPOINT_TYPE_FENCE}};
    run(other, a.gpuaddr, s, 3); OK(fake.fence_waits == 1 && fake.last_wait_count == 2); close(f0); close(f1); close(f2);
    puts("ok  submits, waits and fences");

    unsigned live = fake.live; put(b.id); put(a.id); OK(fake.live == live && fake_mapped(a.gpuaddr, 8192));
    struct kgsl_gpumem_alloc_id c = get(8192, 0); OK(c.gpuaddr != a.gpuaddr); put(c.id);
    fake_finish(); fake_hold = 0; c = get(4096, 0); OK(fake.live == base + 1); put(c.id); OK(fake.live == base);
    puts("ok  freed memory stays until the GPU is done, then goes");

    struct kgsl_gpuobj_alloc v = {.size = 1 << 20, .flags = KGSL_MEMFLAGS_VBO}; OK(!shim_ioctl(fd, IOCTL_KGSL_GPUOBJ_ALLOC, &v));
    struct kgsl_gpumem_get_info gi = {.id = v.id}; OK(!shim_ioctl(fd, IOCTL_KGSL_GPUMEM_GET_INFO, &gi) && fake_mapped(gi.gpuaddr, 1 << 20));
    struct kgsl_gpumem_alloc_id k = get(65536, 0);
    struct kgsl_gpumem_bind_range br[2] = {{0, 65536, 32768, k.id, KGSL_GPUMEM_RANGE_OP_BIND}, {32768, 262144, 32768, k.id, KGSL_GPUMEM_RANGE_OP_BIND}};
    struct kgsl_gpumem_bind_ranges bind = {.ranges = (uintptr_t)br, .ranges_nents = 2, .ranges_size = sizeof *br, .id = v.id}; OK(!shim_ioctl(fd, IOCTL_KGSL_GPUMEM_BIND_RANGES, &bind));
    for (int i = 0; i < 2; i++) {
        fake.refuse_long_lists = i;
        struct kgsl_gpu_aux_command_bind list = {(uintptr_t)br, 2, sizeof *br, v.id, 0}; struct kgsl_gpu_aux_command_generic g = {(uintptr_t)&list, sizeof list, KGSL_GPU_AUX_COMMAND_BIND, 0};
        struct kgsl_gpu_aux_command x = {.flags = KGSL_GPU_AUX_COMMAND_BIND, .cmdlist = (uintptr_t)&g, .cmdsize = sizeof g, .numcmds = 1, .synclist = (uintptr_t)s, .syncsize = sizeof *s, .numsyncs = 1, .context_id = ctx};
        unsigned before = retired(ctx); OK(!shim_ioctl(fd, IOCTL_KGSL_GPU_AUX_COMMAND, &x) && x.timestamp == before + 1 && !wait_ts(ctx, x.timestamp, 10));
    }
    fake.refuse_long_lists = 0; br[1].op = KGSL_GPUMEM_RANGE_OP_UNBIND; br[1].child_id = 0; OK(!shim_ioctl(fd, IOCTL_KGSL_GPUMEM_BIND_RANGES, &bind) && fake_mapped(gi.gpuaddr, 1 << 20));
    br[0].length = 1 << 20; OK(shim_ioctl(fd, IOCTL_KGSL_GPUMEM_BIND_RANGES, &bind));
    put(k.id); struct kgsl_gpuobj_free vf = {.id = v.id}; OK(!shim_ioctl(fd, IOCTL_KGSL_GPUOBJ_FREE, &vf) && !fake_mapped(gi.gpuaddr, 4096));
    puts("ok  sparse memory");

    int heap = shim_open("/dev/dma_heap/system", O_RDONLY); OK(heap >= 0 && heap != fd);
    struct dma_heap_allocation_data h = {.len = 10000, .fd_flags = O_RDWR | O_CLOEXEC}; OK(!shim_ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &h));
    struct kgsl_gpuobj_import_dma_buf dma = {h.fd}; struct kgsl_gpuobj_import i1 = {.priv = (uintptr_t)&dma, .priv_len = sizeof dma, .type = KGSL_USER_MEM_TYPE_DMABUF}, i2 = i1;
    OK(!shim_ioctl(fd, IOCTL_KGSL_GPUOBJ_IMPORT, &i1) && !shim_ioctl(fd, IOCTL_KGSL_GPUOBJ_IMPORT, &i2) && i1.id != i2.id);
    struct kgsl_gpuobj_info oi = {.id = i1.id}; OK(!shim_ioctl(fd, IOCTL_KGSL_GPUOBJ_INFO, &oi) && oi.size == 12288);
    put(i1.id); oi.id = i2.id; OK(!shim_ioctl(fd, IOCTL_KGSL_GPUOBJ_INFO, &oi)); run(ctx, oi.gpuaddr, NULL, 0); OK(shim_mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, (off_t)i2.id << 12) != MAP_FAILED);
    put(i2.id); OK(fake.live == base); close(h.fd); OK(!shim_close(heap));
    puts("ok  shared memory, also imported twice");

    fake.faults = 1; uint32_t st = ctx; p = (struct kgsl_device_getproperty){KGSL_PROP_GPU_RESET_STAT, &st, 4}; OK(!shim_ioctl(fd, IOCTL_KGSL_DEVICE_GETPROPERTY, &p) && st == KGSL_CTX_STAT_GUILTY_CONTEXT_RESET_EXT);
    st = ctx; OK(!shim_ioctl(fd, IOCTL_KGSL_DEVICE_GETPROPERTY, &p) && st == 0); puts("ok  GPU reset report"); fake.faults = 0;
    uint64_t line = 0; unsigned big[12]; for (int i = 0; i < 12; i++) { a = get(700u << 20, 0); big[i] = a.id; line += a.gpuaddr >> 32 != (a.gpuaddr + a.mmapsize - 1) >> 32; } OK(!line); for (int i = 0; i < 12; i++) put(big[i]); OK(fake.live == base); puts("ok  no allocation crosses 4 GiB");
    pthread_t th[6]; for (long i = 0; i < 6; i++) pthread_create(&th[i], NULL, stress, (void *)(i + 1)); for (int i = 0; i < 6; i++) pthread_join(th[i], NULL); OK(fake.live == base); puts("ok  6 threads, 120000 steps, nothing leaked");
    int stop = 0; pthread_t opener; pthread_create(&opener, NULL, reopen, &stop);
    while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE)) { a = get(4096, 0); put(a.id); }
    pthread_join(opener, NULL); OK(fake.live == base); puts("ok  another GPU file opened and closed meanwhile");

    unsigned slow = context(); a = get(4096, 0); fake_hold = 1; run(slow, a.gpuaddr, NULL, 0); put(a.id);
    struct kgsl_drawctxt_destroy gone = {slow}; OK(!shim_ioctl(fd, IOCTL_KGSL_DRAWCTXT_DESTROY, &gone));
    OK(fake_mapped(a.gpuaddr, 4096) && shim_ioctl(fd, IOCTL_KGSL_DRAWCTXT_DESTROY, &gone));
    int kept = fake.syncobjs; fake_finish(); fake_hold = 0; b = get(4096, 0); put(b.id); OK(fake.live == base && fake.syncobjs == kept - 1);
    puts("ok  a context destroyed while the GPU is busy keeps its memory until then");

    a = get(8192, 0); fake_lose(fd);
    struct kgsl_command_object o = {.gpuaddr = a.gpuaddr, .size = 64}; struct kgsl_gpu_command r = {.cmdlist = (uintptr_t)&o, .cmdsize = sizeof o, .numcmds = 1, .context_id = ctx};
    OK(shim_ioctl(fd, IOCTL_KGSL_GPU_COMMAND, &r)); put(a.id);
    struct kgsl_gpumem_alloc_id no = {.size = 4096}; OK(shim_ioctl(fd, IOCTL_KGSL_GPUMEM_ALLOC_ID, &no));
    struct kgsl_drawctxt_destroy d1 = {ctx}, d2 = {other}; OK(!shim_ioctl(fd, IOCTL_KGSL_DRAWCTXT_DESTROY, &d1) && !shim_ioctl(fd, IOCTL_KGSL_DRAWCTXT_DESTROY, &d2));
    puts("ok  requests fail after the GPU was lost");
    OK(!shim_close(fd) && !fake.syncobjs && !fake.live); puts("ok  closed clean"); return 0;
}
