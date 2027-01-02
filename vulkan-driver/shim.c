/* Lets a Turnip built only for Qualcomm's KGSL kernel driver run on the upstream msm one.
 *
 * The driver's own open, close, ioctl and mmap calls are redirected here. Everything that is not about the
 * GPU goes straight to libc. KGSL picks GPU addresses in the kernel and numbers each context's submits;
 * msm leaves both to us, through VM_BIND and one timeline syncobj per context. */
#include "shim.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "drm.h"
#include "msm_drm.h"
#include "msm_kgsl.h"
#include <linux/dma-heap.h>
#include <linux/sync_file.h>

#ifdef __ANDROID__
#include <android/log.h>
#define LOG(...) __android_log_print(ANDROID_LOG_WARN, "dcl-kgsl", __VA_ARGS__)
#else
#define LOG(...) (fprintf(stderr, "dcl-kgsl: " __VA_ARGS__), fputc('\n', stderr))
#endif

#define IOCTL_MSM(nr, type, dir) DRM_##dir(DRM_COMMAND_BASE + nr, type)
#define MSM_GET_PARAM IOCTL_MSM(DRM_MSM_GET_PARAM, struct drm_msm_param, IOWR)
#define MSM_SET_PARAM IOCTL_MSM(DRM_MSM_SET_PARAM, struct drm_msm_param, IOW)
#define MSM_GEM_NEW IOCTL_MSM(DRM_MSM_GEM_NEW, struct drm_msm_gem_new, IOWR)
#define MSM_GEM_INFO IOCTL_MSM(DRM_MSM_GEM_INFO, struct drm_msm_gem_info, IOWR)
#define MSM_GEM_SUBMIT IOCTL_MSM(DRM_MSM_GEM_SUBMIT, struct drm_msm_gem_submit, IOWR)
#define MSM_QUEUE_NEW IOCTL_MSM(DRM_MSM_SUBMITQUEUE_NEW, struct drm_msm_submitqueue, IOWR)
#define MSM_QUEUE_CLOSE IOCTL_MSM(DRM_MSM_SUBMITQUEUE_CLOSE, __u32, IOW)
#define MSM_QUEUE_QUERY IOCTL_MSM(DRM_MSM_SUBMITQUEUE_QUERY, struct drm_msm_submitqueue_query, IOW)
#define MSM_BIND IOCTL_MSM(DRM_MSM_VM_BIND, struct drm_msm_vm_bind, IOWR)

#define PAGE 4096ull
#define GIB4 (1ull << 32)
#define MAX_DEVICES 64
#define MAX_CONTEXTS 32
#define ALIGN_UP(x, a) (((x) + (a) - 1) & ~((uint64_t)(a) - 1))

struct range {
    uint64_t start, size;
};

struct object {
    bool used, is_virtual, zero_fill;
    uint32_t handle; /* 0 for a virtual object */
    uint64_t iova, size, flags;
};

struct context {
    bool used, closing; /* closing: destroyed, but the GPU was not done with it */
    uint32_t queue, bind_queue, syncobj, faults;
    uint64_t last; /* the newest submitted point on syncobj */
    pthread_mutex_t lock;
};

/* A freed object whose GPU address stays mapped until the work submitted before then is done, as KGSL does. */
struct zombie {
    struct zombie *next;
    uint64_t iova, size;
    uint32_t handle;
    uint64_t points[MAX_CONTEXTS];
};

struct device {
    int fd;
    uint32_t bind_queue, bind_syncobj;
    uint64_t bind_last;
    bool has_prr, has_coherent;
    _Atomic bool lost; /* msm gives up on an address space for good after a GPU fault; the app has to be restarted */
    uint32_t closing;
    uint64_t va_start, va_size;
    struct object *objects;
    uint32_t object_count, next_free_id;
    uint32_t *handle_refs; /* importing one dma-buf twice gives one GEM handle */
    uint32_t handle_count;
    struct range *ranges; /* free GPU addresses, sorted */
    size_t range_count, range_room;
    struct zombie *zombies, **zombies_tail;
    struct context contexts[MAX_CONTEXTS];
    pthread_mutex_t lock; /* taken after a context's lock */
};

static struct shim_system sys;
static pthread_once_t once = PTHREAD_ONCE_INIT;
static pthread_mutex_t devices_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic(struct device *) devices[MAX_DEVICES];
static _Atomic int device_fds[MAX_DEVICES]; /* plus one. Apart, as another thread can free a device that is not ours */
static _Atomic int heap_fds[MAX_DEVICES];             /* stand-ins for /dev/dma_heap/system, plus one */

static void load_system(void)
{
#ifdef SHIM_TEST
    sys = *shim_test_system();
#else
    void *libc = dlopen("libc.so", RTLD_NOW);
    sys.open = (int (*)(const char *, int, ...))dlsym(libc, "open");
    sys.openat = (int (*)(int, const char *, int, ...))dlsym(libc, "openat");
    sys.close = (int (*)(int))dlsym(libc, "close");
    sys.ioctl = (int (*)(int, int, ...))dlsym(libc, "ioctl");
    sys.mmap = (void *(*)(void *, size_t, int, int, int, off_t))dlsym(libc, "mmap");
#endif
}

static int gpu(int fd, unsigned long request, void *argument)
{
    int result;
    do
        result = sys.ioctl(fd, (int)request, argument);
    while (result == -1 && (errno == EINTR || errno == EAGAIN));
    return result;
}

static int fail(int error)
{
    errno = error;
    return -1;
}

static struct device *find_device(int fd)
{
    for (int i = 0; fd >= 0 && i < MAX_DEVICES; i++)
        if (device_fds[i] == fd + 1)
            return devices[i];
    return NULL;
}

/* GPU addresses */

static bool add_range(struct device *d, uint64_t start, uint64_t size)
{
    size_t low = 0, high = d->range_count;
    while (low < high) {
        size_t middle = (low + high) / 2;
        if (d->ranges[middle].start < start)
            low = middle + 1;
        else
            high = middle;
    }
    struct range *at = d->ranges + low;
    bool joins_before = low > 0 && at[-1].start + at[-1].size == start;
    bool joins_after = low < d->range_count && start + size == at->start;
    if (joins_before && joins_after) {
        at[-1].size += size + at->size;
        memmove(at, at + 1, (--d->range_count - low) * sizeof(*at));
    } else if (joins_before) {
        at[-1].size += size;
    } else if (joins_after) {
        at->start = start;
        at->size += size;
    } else {
        if (d->range_count == d->range_room) {
            size_t room = d->range_room ? d->range_room * 2 : 256;
            struct range *grown = realloc(d->ranges, room * sizeof(*grown));
            if (!grown)
                return false;
            d->ranges = grown;
            d->range_room = room;
            at = grown + low;
        }
        memmove(at + 1, at, (d->range_count++ - low) * sizeof(*at));
        *at = (struct range){start, size};
    }
    return true;
}

/* Nothing up to 4 GiB crosses a 4 GiB line: some of the GPU's address arithmetic is 32-bit, and KGSL's
 * way to ask for that (addresses under 4 GiB) doesn't exist on msm, whose range starts there. */
static uint64_t take_range(struct device *d, uint64_t size, uint64_t align)
{
    for (size_t i = 0; i < d->range_count; i++) {
        struct range range = d->ranges[i];
        uint64_t start = ALIGN_UP(range.start, align);
        if (size <= GIB4 && start / GIB4 != (start + size - 1) / GIB4)
            start = ALIGN_UP(start, GIB4);
        uint64_t before = start - range.start;
        if (before > range.size || range.size - before < size)
            continue;
        uint64_t after = range.size - before - size;
        if (before) {
            d->ranges[i].size = before;
            if (after && !add_range(d, start + size, after)) {
                d->ranges[i].size = range.size;
                return 0;
            }
        } else if (after) {
            d->ranges[i] = (struct range){start + size, after};
        } else {
            memmove(d->ranges + i, d->ranges + i + 1, (--d->range_count - i) * sizeof(range));
        }
        return start;
    }
    return 0;
}

/* Changes to the GPU's page tables */

static int bind(struct device *d, uint32_t queue, struct drm_msm_vm_bind_op *ops, uint32_t count,
                struct drm_msm_syncobj *in, uint32_t in_count, int fence, struct drm_msm_syncobj *out)
{
    struct drm_msm_vm_bind request = {
        .flags = fence >= 0 ? MSM_VM_BIND_FENCE_FD_IN : 0,
        .nr_ops = count,
        .fence_fd = fence,
        .queue_id = queue,
        .in_syncobjs = in_count ? (uintptr_t)in : 0,
        .out_syncobjs = (uintptr_t)out,
        .nr_in_syncobjs = in_count,
        .nr_out_syncobjs = out ? 1 : 0,
        .syncobj_stride = sizeof(*in),
        .op_stride = sizeof(*ops),
    };
    if (count == 1)
        request.op = *ops;
    else
        request.ops = (uintptr_t)ops;
    int result = gpu(d->fd, MSM_BIND, &request);
    if (result && errno == EPIPE)
        d->lost = true;
    return result;
}

/* With d->lock held. Later submits wait for this through bind_last. */
static int bind_now(struct device *d, uint32_t op, uint32_t handle, uint64_t offset, uint64_t iova, uint64_t size)
{
    struct drm_msm_vm_bind_op request = {
        .op = op, .handle = handle, .obj_offset = offset, .iova = iova, .range = size};
    struct drm_msm_syncobj out = {.handle = d->bind_syncobj, .point = d->bind_last + 1};
    if (bind(d, d->bind_queue, &request, 1, NULL, 0, -1, &out))
        return -1;
    d->bind_last++;
    return 0;
}

static bool hold_handle(struct device *d, uint32_t handle)
{
    if (handle >= d->handle_count) {
        uint32_t count = d->handle_count ? d->handle_count : 1024;
        while (count <= handle)
            count *= 2;
        uint32_t *grown = realloc(d->handle_refs, count * sizeof(*grown));
        if (!grown)
            return false;
        memset(grown + d->handle_count, 0, (count - d->handle_count) * sizeof(*grown));
        d->handle_refs = grown;
        d->handle_count = count;
    }
    d->handle_refs[handle]++;
    return true;
}

static void drop_handle(struct device *d, uint32_t handle)
{
    if (!handle || --d->handle_refs[handle])
        return;
    struct drm_gem_close request = {.handle = handle};
    gpu(d->fd, DRM_IOCTL_GEM_CLOSE, &request);
}

static void release(struct device *d, uint64_t iova, uint64_t size, uint32_t handle)
{
    /* An address that could not be unmapped must not be handed out again. */
    if (!d->lost && !bind_now(d, MSM_VM_BIND_OP_UNMAP, 0, 0, iova, size))
        add_range(d, iova, size);
    else if (!d->lost)
        LOG("unmap failed: %s", strerror(errno));
    drop_handle(d, handle);
}

static void close_queue(struct device *d, uint32_t id)
{
    if (id)
        gpu(d->fd, MSM_QUEUE_CLOSE, &id);
}

static void destroy_syncobj(struct device *d, uint32_t handle)
{
    struct drm_syncobj_destroy request = {.handle = handle};
    if (handle)
        gpu(d->fd, DRM_IOCTL_SYNCOBJ_DESTROY, &request);
}

/* With d->lock held, once the GPU is done with the context. */
static void end_context(struct device *d, uint32_t index)
{
    struct context *c = &d->contexts[index];
    for (struct zombie *zombie = d->zombies; zombie; zombie = zombie->next)
        zombie->points[index] = 0;
    d->closing -= c->closing;
    c->used = c->closing = false;
    close_queue(d, c->queue);
    close_queue(d, c->bind_queue);
    destroy_syncobj(d, c->syncobj);
}

/* Frees what the GPU is done with. With d->lock held. */
static void reap(struct device *d)
{
    if (!d->zombies && !d->closing)
        return;
    uint32_t handles[MAX_CONTEXTS], slots[MAX_CONTEXTS], count = 0;
    uint64_t points[MAX_CONTEXTS] = {0}, done[MAX_CONTEXTS];
    for (uint32_t i = 0; i < MAX_CONTEXTS; i++) {
        done[i] = UINT64_MAX;
        if (d->contexts[i].used) {
            slots[count] = i;
            handles[count++] = d->contexts[i].syncobj;
        }
    }
    if (count) {
        struct drm_syncobj_timeline_array query = {
            .handles = (uintptr_t)handles, .points = (uintptr_t)points, .count_handles = count};
        if (gpu(d->fd, DRM_IOCTL_SYNCOBJ_QUERY, &query))
            return;
        for (uint32_t i = 0; i < count; i++) {
            struct context *c = &d->contexts[slots[i]];
            done[slots[i]] = points[i];
            if (c->closing && points[i] >= c->last)
                end_context(d, slots[i]);
        }
    }
    while (d->zombies) {
        struct zombie *zombie = d->zombies;
        for (uint32_t i = 0; i < MAX_CONTEXTS; i++)
            if (zombie->points[i] > done[i])
                return;
        d->zombies = zombie->next;
        if (!d->zombies)
            d->zombies_tail = &d->zombies;
        release(d, zombie->iova, zombie->size, zombie->handle);
        free(zombie);
    }
}

/* Objects */

static struct object *find_object(struct device *d, uint64_t id)
{
    return id && id < d->object_count && d->objects[id].used ? &d->objects[id] : NULL;
}

/* KGSL's numbers are also mmap offsets in pages, which the driver works out in 32 bits, so they stay low. */
static uint32_t new_id(struct device *d)
{
    uint32_t id = d->next_free_id ? d->next_free_id : 1;
    while (id < d->object_count && d->objects[id].used)
        id++;
    if (id >= d->object_count) {
        uint32_t count = d->object_count ? d->object_count * 2 : 1024;
        struct object *grown = count <= 1u << 20 ? realloc(d->objects, count * sizeof(*grown)) : NULL;
        if (!grown)
            return 0;
        memset(grown + d->object_count, 0, (count - d->object_count) * sizeof(*grown));
        d->objects = grown;
        d->object_count = count;
    }
    d->next_free_id = id + 1;
    return id;
}

static uint64_t wanted_alignment(uint64_t flags, uint64_t size)
{
    uint32_t shift = (flags & KGSL_MEMALIGN_MASK) >> KGSL_MEMALIGN_SHIFT;
    uint64_t align = shift > 12 && shift < 32 ? 1ull << shift : PAGE;
    /* Lets the kernel use large pages, which the GPU looks up faster. */
    uint64_t natural = size >= 2u << 20 ? 2u << 20 : size >= 64u << 10 ? 64u << 10 : PAGE;
    return align > natural ? align : natural;
}

/* Gives an object an address and a number. Takes over one reference to handle, also on failure. */
static uint32_t add_object(struct device *d, uint32_t handle, uint64_t size, uint64_t flags)
{
    bool is_virtual = !handle, zero_fill = is_virtual && !(flags & KGSL_MEMFLAGS_VBO_NO_MAP_ZERO);
    uint32_t id = new_id(d);
    uint64_t iova = id ? take_range(d, size, wanted_alignment(flags, size)) : 0;
    if (!iova) {
        drop_handle(d, handle);
        errno = ENOMEM;
        return 0;
    }
    int result = 0;
    if (handle)
        result = bind_now(d, MSM_VM_BIND_OP_MAP, handle, 0, iova, size);
    else if (zero_fill)
        result = bind_now(d, MSM_VM_BIND_OP_MAP_NULL, 0, 0, iova, size);
    if (result) {
        int error = errno;
        LOG("map of %llu bytes failed: %s", (unsigned long long)size, strerror(error));
        add_range(d, iova, size);
        drop_handle(d, handle);
        errno = error;
        return 0;
    }
    d->objects[id] = (struct object){
        .used = true, .is_virtual = is_virtual, .zero_fill = zero_fill,
        .handle = handle, .iova = iova, .size = size, .flags = flags};
    return id;
}

/* *flags becomes what the object really got, which is how the driver finds out what is supported. */
static uint32_t allocate(struct device *d, uint64_t size, uint64_t *flags)
{
    if (!size || size > d->va_size) {
        errno = EINVAL;
        return 0;
    }
    size = ALIGN_UP(size, PAGE);
    /* This asks for one address on both the CPU and the GPU. The driver then drops the optional feature. */
    if (*flags & KGSL_MEMFLAGS_USE_CPU_MAP) {
        errno = EOPNOTSUPP;
        return 0;
    }
    uint32_t handle = 0;
    if (*flags & KGSL_MEMFLAGS_VBO) {
        if (!d->has_prr) {
            errno = EOPNOTSUPP;
            return 0;
        }
    } else {
        bool cached = (*flags & KGSL_CACHEMODE_MASK) >> KGSL_CACHEMODE_SHIFT == KGSL_CACHEMODE_WRITEBACK;
        struct drm_msm_gem_new request = {.size = size, .flags = MSM_BO_NO_SHARE};
        if (!d->has_coherent)
            *flags &= ~KGSL_MEMFLAGS_IOCOHERENT;
        /* Coherent also when the driver would flush by hand: that only costs it the needless flushes. */
        request.flags |= cached && d->has_coherent ? MSM_BO_CACHED_COHERENT : MSM_BO_WC;
        if (*flags & KGSL_MEMFLAGS_GPUREADONLY)
            request.flags |= MSM_BO_GPU_READONLY;
        if (gpu(d->fd, MSM_GEM_NEW, &request))
            return 0;
        handle = request.handle;
    }
    pthread_mutex_lock(&d->lock);
    reap(d);
    uint32_t id = 0;
    if (handle && !hold_handle(d, handle)) {
        struct drm_gem_close request = {.handle = handle};
        gpu(d->fd, DRM_IOCTL_GEM_CLOSE, &request);
        errno = ENOMEM;
    } else {
        id = add_object(d, handle, size, *flags);
    }
    pthread_mutex_unlock(&d->lock);
    return id;
}

static int import_dmabuf(struct device *d, struct kgsl_gpuobj_import *request)
{
    if (request->type != KGSL_USER_MEM_TYPE_DMABUF || request->priv_len < sizeof(struct kgsl_gpuobj_import_dma_buf))
        return fail(EOPNOTSUPP);
    int fd = ((struct kgsl_gpuobj_import_dma_buf *)(uintptr_t)request->priv)->fd;
    off_t size = lseek(fd, 0, SEEK_END);
    if (size <= 0)
        return fail(EINVAL);
    lseek(fd, 0, SEEK_SET);
    struct drm_prime_handle prime = {.fd = fd};
    uint32_t id = 0;
    /* The lock also keeps another thread from closing this handle in between. */
    pthread_mutex_lock(&d->lock);
    reap(d);
    if (!gpu(d->fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &prime)) {
        if (hold_handle(d, prime.handle))
            id = add_object(d, prime.handle, ALIGN_UP((uint64_t)size, PAGE), request->flags);
        else
            errno = ENOMEM;
    }
    pthread_mutex_unlock(&d->lock);
    request->id = id;
    return id ? 0 : -1;
}

static int free_object(struct device *d, uint32_t id)
{
    pthread_mutex_lock(&d->lock);
    struct object *object = find_object(d, id);
    if (!object) {
        pthread_mutex_unlock(&d->lock);
        return fail(EINVAL);
    }
    struct object freed = *object;
    *object = (struct object){0};
    if (id < d->next_free_id)
        d->next_free_id = id;
    struct zombie *zombie = calloc(1, sizeof(*zombie));
    if (zombie) {
        zombie->iova = freed.iova;
        zombie->size = freed.size;
        zombie->handle = freed.handle;
        for (uint32_t i = 0; i < MAX_CONTEXTS; i++)
            zombie->points[i] = d->contexts[i].used ? __atomic_load_n(&d->contexts[i].last, __ATOMIC_ACQUIRE) : 0;
        *d->zombies_tail = zombie;
        d->zombies_tail = &zombie->next;
    } /* Without memory for a note, the address is lost until the driver closes the GPU. */
    reap(d);
    pthread_mutex_unlock(&d->lock);
    return 0;
}

/* Turns KGSL's bind list into msm's. Returns the number of operations, or -1. */
static int bind_ops(struct device *d, uint32_t target, uint64_t list, uint32_t count, uint32_t stride,
                    struct drm_msm_vm_bind_op **out)
{
    if (!count || count > 1u << 20 || stride < sizeof(struct kgsl_gpumem_bind_range))
        return fail(EINVAL);
    struct drm_msm_vm_bind_op *ops = calloc(count, sizeof(*ops));
    if (!ops)
        return fail(ENOMEM);
    pthread_mutex_lock(&d->lock);
    struct object *parent = find_object(d, target);
    bool valid = parent && parent->is_virtual;
    for (uint32_t i = 0; valid && i < count; i++) {
        struct kgsl_gpumem_bind_range *range = (void *)(uintptr_t)(list + (uint64_t)i * stride);
        struct object *child = find_object(d, range->child_id);
        bool unbind = range->op == KGSL_GPUMEM_RANGE_OP_UNBIND;
        valid = range->length && range->target_offset <= parent->size &&
                range->length <= parent->size - range->target_offset &&
                (unbind || (child && child->handle && range->child_offset <= child->size &&
                            range->length <= child->size - range->child_offset));
        if (!valid)
            break;
        ops[i].iova = parent->iova + range->target_offset;
        ops[i].range = range->length;
        if (unbind) {
            ops[i].op = parent->zero_fill ? MSM_VM_BIND_OP_MAP_NULL : MSM_VM_BIND_OP_UNMAP;
        } else {
            ops[i].op = MSM_VM_BIND_OP_MAP;
            ops[i].handle = child->handle;
            ops[i].obj_offset = range->child_offset;
        }
    }
    pthread_mutex_unlock(&d->lock);
    if (!valid) {
        free(ops);
        return fail(EINVAL);
    }
    *out = ops;
    return (int)count;
}

static int bind_ranges(struct device *d, struct kgsl_gpumem_bind_ranges *request)
{
    struct drm_msm_vm_bind_op *ops;
    int count = bind_ops(d, request->id, request->ranges, request->ranges_nents, request->ranges_size, &ops);
    if (count < 0)
        return -1;
    int result = 0;
    pthread_mutex_lock(&d->lock);
    for (int i = 0; !result && i < count; i++)
        result = bind_now(d, ops[i].op, ops[i].handle, ops[i].obj_offset, ops[i].iova, ops[i].range);
    pthread_mutex_unlock(&d->lock);
    free(ops);
    return result;
}

/* Contexts, submits and waits */

static struct context *find_context(struct device *d, uint32_t id)
{
    struct context *c = id && id <= MAX_CONTEXTS ? &d->contexts[id - 1] : NULL;
    return c && c->used && !c->closing ? c : NULL;
}

/* The driver sees only the low half of a point. */
static uint64_t full_point(uint64_t last, uint32_t timestamp)
{
    int64_t point = (int64_t)last + (int32_t)(timestamp - (uint32_t)last);
    return point < 0 ? 0 : (uint64_t)point;
}

static uint32_t create_syncobj(struct device *d, uint32_t flags)
{
    struct drm_syncobj_create request = {.flags = flags};
    return gpu(d->fd, DRM_IOCTL_SYNCOBJ_CREATE, &request) ? 0 : request.handle;
}

static int wait_point(struct device *d, uint32_t syncobj, uint64_t point, uint32_t milliseconds)
{
    int64_t deadline = INT64_MAX;
    if (milliseconds != UINT32_MAX) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        deadline = now.tv_sec * 1000000000ll + now.tv_nsec + milliseconds * 1000000ll;
    }
    struct drm_syncobj_timeline_wait request = {
        .handles = (uintptr_t)&syncobj, .points = (uintptr_t)&point, .timeout_nsec = deadline, .count_handles = 1};
    if (!gpu(d->fd, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &request))
        return 0;
    return errno == ETIME ? fail(ETIMEDOUT) : -1;
}

static uint32_t new_queue(struct device *d, uint32_t flags, uint32_t priority)
{
    struct drm_msm_submitqueue request = {.flags = flags, .prio = priority};
    return gpu(d->fd, MSM_QUEUE_NEW, &request) ? 0 : request.id;
}

static uint64_t get_param(int fd, uint32_t param, uint64_t otherwise)
{
    struct drm_msm_param request = {.pipe = MSM_PIPE_3D0, .param = param};
    return gpu(fd, MSM_GET_PARAM, &request) ? otherwise : request.value;
}

/* Gives a new file its address space, a queue for binds and its syncobj. Returns what failed, or NULL. */
static const char *set_up(struct device *d, int fd)
{
    /* This must come first: reading any parameter creates an address space without VM_BIND. */
    struct drm_msm_param enable = {.pipe = MSM_PIPE_3D0, .param = MSM_PARAM_EN_VM_BIND, .value = 1};
    if (gpu(fd, MSM_SET_PARAM, &enable))
        return "no VM_BIND";
    struct drm_msm_submitqueue queue = {.flags = MSM_SUBMITQUEUE_VM_BIND};
    if (gpu(fd, MSM_QUEUE_NEW, &queue))
        return "no bind queue";
    struct drm_syncobj_create syncobj = {0};
    if (gpu(fd, DRM_IOCTL_SYNCOBJ_CREATE, &syncobj))
        return "no syncobj";
    d->bind_queue = queue.id;
    d->bind_syncobj = syncobj.handle;
    d->bind_last = 0;
    return NULL;
}

static int open_msm(void);

static int create_context(struct device *d, struct kgsl_drawctxt_create *request)
{
    int result = -1, error = EMFILE;
    pthread_mutex_lock(&d->lock);
    for (uint32_t i = 0; i < MAX_CONTEXTS; i++) {
        struct context *c = &d->contexts[i];
        if (c->used)
            continue;
        uint32_t priority = get_param(d->fd, MSM_PARAM_PRIORITIES, 1) / 2; /* the middle, as Mesa does on msm */
        c->queue = new_queue(d, MSM_SUBMITQUEUE_ALLOW_PREEMPT, priority);
        if (!c->queue)
            c->queue = new_queue(d, 0, priority);
        c->bind_queue = c->queue ? new_queue(d, MSM_SUBMITQUEUE_VM_BIND, 0) : 0;
        c->syncobj = c->bind_queue ? create_syncobj(d, 0) : 0;
        if (!c->syncobj) {
            error = errno;
            LOG("no work queue (queue %u, bind queue %u): %s", c->queue, c->bind_queue, strerror(error));
            close_queue(d, c->bind_queue);
            close_queue(d, c->queue);
            break;
        }
        c->faults = 0;
        c->last = 0;
        c->used = true;
        request->drawctxt_id = i + 1;
        result = 0;
        break;
    }
    pthread_mutex_unlock(&d->lock);
    if (error == EMFILE && result)
        LOG("no room for another work queue");
    return result ? fail(error) : 0;
}

static int destroy_context(struct device *d, uint32_t id)
{
    struct context *c = find_context(d, id);
    if (!c)
        return fail(EINVAL);
    pthread_mutex_lock(&c->lock);
    bool busy = c->last && wait_point(d, c->syncobj, c->last, 2000) && errno == ETIMEDOUT;
    pthread_mutex_lock(&d->lock);
    if (busy) {
        c->closing = true;
        d->closing++;
    } else {
        end_context(d, id - 1);
    }
    reap(d);
    pthread_mutex_unlock(&d->lock);
    pthread_mutex_unlock(&c->lock);
    return 0;
}

struct waits {
    struct drm_msm_syncobj *syncobjs;
    uint32_t count;
    int fence;
    bool owns_fence;
};

static void free_waits(struct waits *waits)
{
    if (waits->owns_fence)
        sys.close(waits->fence);
    free(waits->syncobjs);
}

static int collect_waits(struct device *d, uint64_t list, uint32_t count, uint32_t stride, struct waits *waits)
{
    *waits = (struct waits){.fence = -1};
    if (count > 4096 || (count && stride < sizeof(struct kgsl_command_syncpoint)))
        return fail(EINVAL);
    waits->syncobjs = calloc(count + 1, sizeof(*waits->syncobjs));
    if (!waits->syncobjs)
        return fail(ENOMEM);
    pthread_mutex_lock(&d->lock);
    uint64_t bound = d->bind_last;
    pthread_mutex_unlock(&d->lock);
    if (bound)
        waits->syncobjs[waits->count++] = (struct drm_msm_syncobj){.handle = d->bind_syncobj, .point = bound};
    for (uint32_t i = 0; i < count; i++) {
        struct kgsl_command_syncpoint *sync = (void *)(uintptr_t)(list + (uint64_t)i * stride);
        if (sync->type == KGSL_CMD_SYNCPOINT_TYPE_TIMESTAMP) {
            struct kgsl_cmd_syncpoint_timestamp *wait = (void *)(uintptr_t)sync->priv;
            struct context *c = find_context(d, wait->context_id);
            if (!c)
                continue; /* a destroyed context has finished */
            uint64_t last = __atomic_load_n(&c->last, __ATOMIC_ACQUIRE), point = full_point(last, wait->timestamp);
            if (point && point <= last)
                waits->syncobjs[waits->count++] = (struct drm_msm_syncobj){.handle = c->syncobj, .point = point};
        } else if (sync->type == KGSL_CMD_SYNCPOINT_TYPE_FENCE) {
            int fence = ((struct kgsl_cmd_syncpoint_fence *)(uintptr_t)sync->priv)->fd;
            if (waits->fence < 0) {
                waits->fence = fence;
                continue;
            }
            struct sync_merge_data merge = {.name = "dcl", .fd2 = fence};
            if (gpu(waits->fence, SYNC_IOC_MERGE, &merge)) {
                free_waits(waits);
                return -1;
            }
            if (waits->owns_fence)
                sys.close(waits->fence);
            waits->fence = merge.fence;
            waits->owns_fence = true;
        } else {
            free_waits(waits);
            return fail(EOPNOTSUPP);
        }
    }
    return 0;
}

static int submit(struct device *d, struct kgsl_gpu_command *request)
{
    struct context *c = find_context(d, request->context_id);
    if (!c || (request->numcmds && request->cmdsize < sizeof(struct kgsl_command_object)))
        return fail(EINVAL);
    struct drm_msm_gem_submit_cmd *commands = calloc(request->numcmds + 1, sizeof(*commands));
    if (!commands)
        return fail(ENOMEM);
    for (uint32_t i = 0; i < request->numcmds; i++) {
        struct kgsl_command_object *object =
            (void *)(uintptr_t)(request->cmdlist + (uint64_t)i * request->cmdsize);
        commands[i].type = MSM_SUBMIT_CMD_BUF;
        commands[i].size = object->size;
        commands[i].iova = object->gpuaddr;
    }
    pthread_mutex_lock(&c->lock); /* points must reach the kernel in order */
    struct waits waits;
    int result = collect_waits(d, request->synclist, request->numsyncs, request->syncsize, &waits), error = errno;
    if (!result) {
        struct drm_msm_syncobj out = {.handle = c->syncobj, .point = c->last + 1};
        struct drm_msm_gem_submit command = {
            .flags = MSM_PIPE_3D0 | MSM_SUBMIT_NO_IMPLICIT | MSM_SUBMIT_SYNCOBJ_OUT |
                     (waits.count ? MSM_SUBMIT_SYNCOBJ_IN : 0) | (waits.fence >= 0 ? MSM_SUBMIT_FENCE_FD_IN : 0),
            .nr_cmds = request->numcmds,
            .cmds = (uintptr_t)commands,
            .fence_fd = waits.fence,
            .queueid = c->queue,
            .in_syncobjs = (uintptr_t)waits.syncobjs,
            .out_syncobjs = (uintptr_t)&out,
            .nr_in_syncobjs = waits.count,
            .nr_out_syncobjs = 1,
            .syncobj_stride = sizeof(out),
        };
        result = gpu(d->fd, MSM_GEM_SUBMIT, &command);
        error = errno;
        if (!result) {
            request->timestamp = (uint32_t)out.point;
            __atomic_store_n(&c->last, out.point, __ATOMIC_RELEASE);
        } else {
            LOG("submit of %u commands failed: %s", request->numcmds, strerror(error));
            if (error == EPIPE)
                d->lost = true;
        }
        free_waits(&waits);
    }
    pthread_mutex_unlock(&c->lock);
    free(commands);
    return result ? fail(error) : 0;
}

/* Sparse binds that must happen in step with the GPU */
static int submit_bind(struct device *d, struct kgsl_gpu_aux_command *request)
{
    struct context *c = find_context(d, request->context_id);
    struct kgsl_gpu_aux_command_generic *generic = (void *)(uintptr_t)request->cmdlist;
    if (!c || request->numcmds != 1 || request->cmdsize < sizeof(*generic) ||
        generic->type != KGSL_GPU_AUX_COMMAND_BIND || generic->size < sizeof(struct kgsl_gpu_aux_command_bind))
        return fail(EOPNOTSUPP);
    struct kgsl_gpu_aux_command_bind *list = (void *)(uintptr_t)generic->priv;
    struct drm_msm_vm_bind_op *ops;
    int count = bind_ops(d, list->target, list->rangeslist, list->numranges, list->rangesize, &ops);
    if (count < 0)
        return -1;
    pthread_mutex_lock(&c->lock);
    struct waits waits;
    int result = collect_waits(d, request->synclist, request->numsyncs, request->syncsize, &waits), error = errno;
    if (!result) {
        struct drm_msm_syncobj out = {.handle = c->syncobj, .point = c->last + 1};
        result = bind(d, c->bind_queue, ops, count, waits.syncobjs, waits.count, waits.fence, &out);
        if (result && errno == ENOMEM && count > 1) {
            /* The kernel sets aside far too much memory for a long list, so go one by one. */
            result = 0;
            for (int i = 0; !result && i < count; i++)
                result = bind(d, c->bind_queue, ops + i, 1, waits.syncobjs, waits.count, waits.fence,
                              i == count - 1 ? &out : NULL);
        }
        error = errno;
        if (!result) {
            request->timestamp = (uint32_t)out.point;
            __atomic_store_n(&c->last, out.point, __ATOMIC_RELEASE);
        } else {
            LOG("bind of %d ranges failed: %s", count, strerror(error));
        }
        free_waits(&waits);
    }
    pthread_mutex_unlock(&c->lock);
    free(ops);
    return result ? fail(error) : 0;
}

static int wait_timestamp(struct device *d, struct kgsl_device_waittimestamp_ctxtid *request)
{
    struct context *c = find_context(d, request->context_id);
    if (!c)
        return fail(ENOENT);
    uint64_t last = __atomic_load_n(&c->last, __ATOMIC_ACQUIRE), point = full_point(last, request->timestamp);
    if (point > last)
        return fail(EINVAL);
    return point ? wait_point(d, c->syncobj, point, request->timeout) : 0;
}

static int read_timestamp(struct device *d, struct kgsl_cmdstream_readtimestamp_ctxtid *request)
{
    struct context *c = find_context(d, request->context_id);
    if (!c)
        return fail(EINVAL);
    uint64_t point = __atomic_load_n(&c->last, __ATOMIC_ACQUIRE);
    if (request->type == KGSL_TIMESTAMP_RETIRED && point) {
        struct drm_syncobj_timeline_array query = {
            .handles = (uintptr_t)&c->syncobj, .points = (uintptr_t)&point, .count_handles = 1};
        if (gpu(d->fd, DRM_IOCTL_SYNCOBJ_QUERY, &query))
            return -1;
    }
    request->timestamp = (uint32_t)point;
    return 0;
}

static int timestamp_fence(struct device *d, struct kgsl_timestamp_event *request)
{
    struct context *c = find_context(d, request->context_id);
    if (!c || request->type != KGSL_TIMESTAMP_EVENT_FENCE || request->len < sizeof(int))
        return fail(EINVAL);
    uint64_t last = __atomic_load_n(&c->last, __ATOMIC_ACQUIRE), point = full_point(last, request->timestamp);
    if (point > last)
        return fail(EINVAL);
    uint32_t copy = create_syncobj(d, point ? 0 : DRM_SYNCOBJ_CREATE_SIGNALED);
    if (!copy)
        return -1;
    struct drm_syncobj_transfer transfer = {.src_handle = c->syncobj, .dst_handle = copy, .src_point = point};
    struct drm_syncobj_handle export = {
        .handle = copy, .flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE, .fd = -1};
    int result = point ? gpu(d->fd, DRM_IOCTL_SYNCOBJ_TRANSFER, &transfer) : 0;
    if (!result)
        result = gpu(d->fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &export);
    int error = errno;
    destroy_syncobj(d, copy);
    if (result)
        return fail(error);
    *(int *)request->priv = export.fd;
    return 0;
}

/* Questions about the GPU */

static int reset_status(struct device *d, uint32_t *value)
{
    struct context *c = find_context(d, *value);
    uint32_t faults = 0;
    if (!c)
        return fail(EINVAL);
    struct drm_msm_submitqueue_query query = {
        .data = (uintptr_t)&faults, .id = c->queue, .param = MSM_SUBMITQUEUE_PARAM_FAULTS, .len = sizeof(faults)};
    if (gpu(d->fd, MSM_QUEUE_QUERY, &query))
        return -1;
    *value = faults != c->faults ? KGSL_CTX_STAT_GUILTY_CONTEXT_RESET_EXT : KGSL_CTX_STAT_NO_ERROR;
    c->faults = faults;
    return 0;
}

static int get_property(struct device *d, struct kgsl_device_getproperty *request)
{
    uint64_t value;
    switch (request->type) {
    case KGSL_PROP_DEVICE_INFO: {
        struct kgsl_devinfo info = {.mmu_enabled = 1};
        if (request->sizebytes != sizeof(info))
            return fail(EINVAL);
        info.chip_id = (uint32_t)get_param(d->fd, MSM_PARAM_CHIP_ID, 0); /* the speed bin is above 32 bits */
        info.gmem_sizebytes = get_param(d->fd, MSM_PARAM_GMEM_SIZE, 0);
        memcpy(request->value, &info, sizeof(info));
        return info.chip_id && info.gmem_sizebytes ? 0 : fail(EIO);
    }
    case KGSL_PROP_GPU_RESET_STAT:
        return request->sizebytes == sizeof(uint32_t) ? reset_status(d, request->value) : fail(EINVAL);
    case KGSL_PROP_UCHE_GMEM_VADDR:
        value = get_param(d->fd, MSM_PARAM_GMEM_BASE, UINT64_MAX);
        break;
    case KGSL_PROP_HIGHEST_BANK_BIT:
        value = get_param(d->fd, MSM_PARAM_HIGHEST_BANK_BIT, UINT64_MAX);
        break;
    case KGSL_PROP_UBWC_MODE: {
        /* The driver derives these two settings back from the version. */
        uint64_t swizzle = get_param(d->fd, MSM_PARAM_UBWC_SWIZZLE, UINT64_MAX);
        uint64_t macrotile = get_param(d->fd, MSM_PARAM_MACROTILE_MODE, UINT64_MAX);
        if (swizzle == 6 && macrotile <= 1)
            value = macrotile ? KGSL_UBWC_4_0 : KGSL_UBWC_3_0;
        else if (swizzle == 7 && !macrotile)
            value = KGSL_UBWC_1_0;
        else {
            LOG("no KGSL name for swizzle %llu, macrotile mode %llu", (unsigned long long)swizzle,
                (unsigned long long)macrotile);
            return fail(EOPNOTSUPP);
        }
        break;
    }
    case KGSL_PROP_UCHE_TRAP_BASE:
        value = get_param(d->fd, MSM_PARAM_UCHE_TRAP_BASE, UINT64_MAX);
        break;
    case KGSL_PROP_GPU_VA64_SIZE:
        value = d->va_size;
        break;
    case KGSL_PROP_IS_RAYTRACING_ENABLED:
        value = get_param(d->fd, MSM_PARAM_RAYTRACING, 0);
        break;
    default:
        return fail(EOPNOTSUPP);
    }
    if (value == UINT64_MAX || (request->sizebytes != 4 && request->sizebytes != 8))
        return fail(EINVAL);
    memcpy(request->value, &value, request->sizebytes); /* little-endian */
    return 0;
}

static int read_clocks(struct device *d, struct kgsl_read_calibrated_timestamps *request)
{
    const uint32_t *sources = (void *)(uintptr_t)request->sources;
    uint64_t *out = (void *)(uintptr_t)request->ts;
    for (uint32_t i = 0; i < request->count; i++) {
        struct timespec now;
        if (sources[i] == KGSL_CALIBRATED_TIME_DOMAIN_DEVICE) {
            out[i] = get_param(d->fd, MSM_PARAM_TIMESTAMP, UINT64_MAX);
            if (out[i] == UINT64_MAX)
                return fail(EIO);
        } else if (sources[i] < KGSL_CALIBRATED_TIME_DOMAIN_MAX) {
            clock_gettime(sources[i] == KGSL_CALIBRATED_TIME_DOMAIN_MONOTONIC ? CLOCK_MONOTONIC
                                                                              : CLOCK_MONOTONIC_RAW, &now);
            out[i] = now.tv_sec * 1000000000ull + now.tv_nsec;
        } else {
            return fail(EINVAL);
        }
    }
    return 0;
}

static struct object object_info(struct device *d, uint32_t id)
{
    pthread_mutex_lock(&d->lock);
    struct object *object = find_object(d, id), copy = object ? *object : (struct object){0};
    pthread_mutex_unlock(&d->lock);
    return copy;
}

static int device_ioctl(struct device *d, unsigned request, void *argument)
{
    switch (request) {
    case IOCTL_KGSL_DEVICE_GETPROPERTY:
        return get_property(d, argument);
    case IOCTL_KGSL_DRAWCTXT_CREATE:
        return create_context(d, argument);
    case IOCTL_KGSL_DRAWCTXT_DESTROY:
        return destroy_context(d, ((struct kgsl_drawctxt_destroy *)argument)->drawctxt_id);
    case IOCTL_KGSL_GPU_COMMAND:
        return submit(d, argument);
    case IOCTL_KGSL_GPU_AUX_COMMAND:
        return submit_bind(d, argument);
    case IOCTL_KGSL_DEVICE_WAITTIMESTAMP_CTXTID:
        return wait_timestamp(d, argument);
    case IOCTL_KGSL_CMDSTREAM_READTIMESTAMP_CTXTID:
        return read_timestamp(d, argument);
    case IOCTL_KGSL_TIMESTAMP_EVENT:
        return timestamp_fence(d, argument);
    case IOCTL_KGSL_READ_CALIBRATED_TIMESTAMPS:
        return read_clocks(d, argument);
    case IOCTL_KGSL_GPUOBJ_IMPORT:
        return import_dmabuf(d, argument);
    case IOCTL_KGSL_GPUMEM_BIND_RANGES:
        return bind_ranges(d, argument);
    case IOCTL_KGSL_GPUMEM_FREE_ID:
        return free_object(d, ((struct kgsl_gpumem_free_id *)argument)->id);
    case IOCTL_KGSL_GPUOBJ_FREE:
        return free_object(d, ((struct kgsl_gpuobj_free *)argument)->id);
    case IOCTL_KGSL_GPUMEM_ALLOC_ID: {
        struct kgsl_gpumem_alloc_id *alloc = argument;
        uint64_t flags = alloc->flags;
        alloc->id = allocate(d, alloc->size, &flags);
        if (!alloc->id)
            return -1;
        struct object object = object_info(d, alloc->id);
        alloc->flags = (uint32_t)flags;
        alloc->mmapsize = object.size;
        alloc->gpuaddr = object.iova;
        return 0;
    }
    case IOCTL_KGSL_GPUOBJ_ALLOC: {
        struct kgsl_gpuobj_alloc *alloc = argument;
        uint64_t flags = alloc->flags;
        alloc->id = allocate(d, alloc->size, &flags);
        if (!alloc->id)
            return -1;
        alloc->flags = flags;
        alloc->mmapsize = object_info(d, alloc->id).size;
        return 0;
    }
    case IOCTL_KGSL_GPUMEM_GET_INFO: {
        struct kgsl_gpumem_get_info *info = argument;
        struct object object = object_info(d, info->id);
        if (!object.used)
            return fail(EINVAL);
        info->gpuaddr = object.iova;
        info->flags = (uint32_t)object.flags;
        info->size = info->mmapsize = object.size;
        info->useraddr = 0;
        return 0;
    }
    case IOCTL_KGSL_GPUOBJ_INFO: {
        struct kgsl_gpuobj_info *info = argument;
        struct object object = object_info(d, info->id);
        if (!object.used)
            return fail(EINVAL);
        info->gpuaddr = object.iova;
        info->flags = object.flags;
        info->size = info->va_len = object.size;
        info->va_addr = 0;
        return 0;
    }
    }
    LOG("unknown KGSL request %#x", request);
    return fail(ENOTTY);
}

/* Opening and closing */

static bool is_msm(int fd)
{
    char name[16] = "";
    struct drm_version version = {.name_len = sizeof(name) - 1, .name = name};
    return !gpu(fd, DRM_IOCTL_VERSION, &version) && !strcmp(name, "msm");
}

static int open_msm(void)
{
    char path[32];
    /* Lepton also puts the msm device at KGSL's path. */
    int fd = sys.open("/dev/kgsl-3d0", O_RDWR | O_CLOEXEC);
    for (int i = 128; i < 136; i++) {
        if (fd >= 0 && is_msm(fd))
            return fd;
        if (fd >= 0)
            sys.close(fd);
        snprintf(path, sizeof(path), "/dev/dri/renderD%d", i);
        fd = sys.open(path, O_RDWR | O_CLOEXEC);
    }
    if (fd >= 0)
        sys.close(fd);
    return fail(ENOENT);
}

static void free_device(struct device *d)
{
    while (d->zombies) {
        struct zombie *next = d->zombies->next;
        free(d->zombies);
        d->zombies = next;
    }
    free(d->objects);
    free(d->handle_refs);
    free(d->ranges);
    free(d);
}

static int open_gpu(void)
{
    int fd = open_msm();
    if (fd < 0)
        return -1;
    struct device *d = calloc(1, sizeof(*d));
    if (!d) {
        sys.close(fd);
        return fail(ENOMEM);
    }
    d->fd = fd;
    d->zombies_tail = &d->zombies;
    pthread_mutex_init(&d->lock, NULL);
    for (int i = 0; i < MAX_CONTEXTS; i++)
        pthread_mutex_init(&d->contexts[i].lock, NULL);
    const char *error = set_up(d, fd);
    if (!error) {
        d->has_prr = get_param(fd, MSM_PARAM_HAS_PRR, 0);
        d->va_start = get_param(fd, MSM_PARAM_VA_START, 0);
        d->va_size = get_param(fd, MSM_PARAM_VA_SIZE, 0);
        if (!d->va_start || !d->va_size || !add_range(d, d->va_start, d->va_size))
            error = "no address range";
    }
    if (!error) {
        struct drm_msm_gem_new probe = {.size = PAGE, .flags = MSM_BO_CACHED_COHERENT};
        if (!gpu(fd, MSM_GEM_NEW, &probe)) {
            struct drm_gem_close request = {.handle = probe.handle};
            gpu(fd, DRM_IOCTL_GEM_CLOSE, &request);
            d->has_coherent = true;
        }
        pthread_mutex_lock(&devices_lock);
        for (int i = 0; i < MAX_DEVICES; i++) {
            if (!devices[i]) {
                devices[i] = d;
                device_fds[i] = fd + 1;
                pthread_mutex_unlock(&devices_lock);
                return fd;
            }
        }
        pthread_mutex_unlock(&devices_lock);
        error = "too many open";
    }
    LOG("cannot use this kernel's GPU driver: %s", error);
    free_device(d);
    sys.close(fd);
    return fail(ENODEV);
}

/* Shareable memory comes from Android's DMA heap, which Lepton doesn't have. msm can make it too. */
static int open_heap(void)
{
    int fd = open_msm();
    if (fd < 0)
        return -1;
    for (int i = 0; i < MAX_DEVICES; i++) {
        int unused = 0;
        if (__atomic_compare_exchange_n((int *)&heap_fds[i], &unused, fd + 1, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE))
            return fd;
    }
    sys.close(fd);
    return fail(EMFILE);
}

static int find_heap(int fd)
{
    for (int i = 0; fd >= 0 && i < MAX_DEVICES; i++)
        if (heap_fds[i] == fd + 1)
            return i;
    return -1;
}

static int heap_allocate(int fd, struct dma_heap_allocation_data *request)
{
    struct drm_msm_gem_new create = {.size = ALIGN_UP(request->len, PAGE), .flags = MSM_BO_WC};
    if (!request->len)
        return fail(EINVAL);
    if (gpu(fd, MSM_GEM_NEW, &create))
        return -1;
    struct drm_prime_handle prime = {.handle = create.handle, .flags = DRM_RDWR | DRM_CLOEXEC, .fd = -1};
    int result = gpu(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime), error = errno;
    struct drm_gem_close close = {.handle = create.handle};
    gpu(fd, DRM_IOCTL_GEM_CLOSE, &close);
    if (result)
        return fail(error);
    request->fd = (uint32_t)prime.fd;
    return 0;
}

static int open_path(int directory, const char *path, int flags, mode_t mode)
{
    pthread_once(&once, load_system);
    if (!strcmp(path, "/dev/kgsl-3d0"))
        return open_gpu();
    if (!strcmp(path, "/dev/dma_heap/system"))
        return open_heap();
    return sys.openat(directory, path, flags, mode);
}

int shim_open(const char *path, int flags, ...)
{
    va_list list;
    va_start(list, flags);
    mode_t mode = flags & (O_CREAT | O_TMPFILE) ? va_arg(list, int) : 0;
    va_end(list);
    return open_path(AT_FDCWD, path, flags, mode);
}

int shim_openat(int directory, const char *path, int flags, ...)
{
    va_list list;
    va_start(list, flags);
    mode_t mode = flags & (O_CREAT | O_TMPFILE) ? va_arg(list, int) : 0;
    va_end(list);
    return open_path(directory, path, flags, mode);
}

int shim_close(int fd)
{
    pthread_once(&once, load_system);
    int heap = find_heap(fd);
    if (heap >= 0)
        heap_fds[heap] = 0;
    pthread_mutex_lock(&devices_lock);
    for (int i = 0; fd >= 0 && i < MAX_DEVICES; i++) {
        struct device *d = devices[i];
        if (d && device_fds[i] == fd + 1) {
            device_fds[i] = 0;
            devices[i] = NULL;
            free_device(d);
        }
    }
    pthread_mutex_unlock(&devices_lock);
    return sys.close(fd);
}

int shim_ioctl(int fd, int request, ...)
{
    va_list list;
    va_start(list, request);
    void *argument = va_arg(list, void *);
    va_end(list);
    pthread_once(&once, load_system);
    unsigned type = _IOC_TYPE((unsigned)request);
    if (type == KGSL_IOC_TYPE) {
        struct device *d = find_device(fd);
        if (d)
            return device_ioctl(d, (unsigned)request, argument);
        LOG("KGSL request %#x on file %d, which is not an open GPU", (unsigned)request, fd);
    } else if (type == DMA_HEAP_IOC_MAGIC && (unsigned)request == DMA_HEAP_IOCTL_ALLOC && find_heap(fd) >= 0) {
        return heap_allocate(fd, argument);
    }
    return sys.ioctl(fd, request, argument);
}

void *shim_mmap(void *address, size_t size, int protection, int flags, int fd, off_t offset)
{
    pthread_once(&once, load_system);
    struct device *d = find_device(fd);
    if (d) {
        struct object object = object_info(d, (uint64_t)offset >> 12);
        struct drm_msm_gem_info info = {.handle = object.handle, .info = MSM_INFO_GET_OFFSET};
        if (!object.handle) {
            errno = EINVAL;
            return MAP_FAILED;
        }
        if (gpu(d->fd, MSM_GEM_INFO, &info))
            return MAP_FAILED;
        offset = (off_t)info.value;
    }
    return sys.mmap(address, size, protection, flags, fd, offset);
}
