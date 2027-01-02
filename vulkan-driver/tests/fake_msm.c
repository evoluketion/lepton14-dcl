/* A stand-in for the msm kernel driver that applies its checks and aborts on a request it would refuse.
 * It runs nothing. GPU memory is memfds; finished work is signalled at once, or by fake_finish(). */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "drm.h"
#include "msm_drm.h"
#include "shim.h"
#include "fake_msm.h"
#define DIE(...) do { printf("FAKE KERNEL REFUSES: " __VA_ARGS__); printf("\n"); fflush(stdout); abort(); } while (0)
#define NEED(x) do { if (!(x)) DIE("%s (line %d)", #x, __LINE__); } while (0)
#define VA_START 0x100000000ull
#define VA_SIZE 0x7f00000000ull
enum { BOS = 8192, MAPS = 65536, QUEUES = 64, SYNCS = 256 };
struct bo { int fd, mem; uint64_t size; ino_t inode; int open; };
struct map { int fd; uint64_t iova, size, offset; uint32_t handle; };
static struct bo bos[BOS];
static struct map maps[MAPS];
static int map_count;
static struct { int fd; uint32_t flags; } queues[QUEUES];
static struct { int fd, used; uint64_t last, done; } syncs[SYNCS];
static int vm_bind_fds[1024], has_vm[1024], is_gpu[1024], lost[1024];
struct fake_stats fake;
int fake_hold;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int err(int e) { errno = e; return -1; }
static int memfd(void) { return (int)syscall(SYS_memfd_create, "gpu", 1u); }

void fake_finish(void) { pthread_mutex_lock(&lock); for (int i = 1; i < SYNCS; i++) syncs[i].done = syncs[i].last; pthread_mutex_unlock(&lock); }
int fake_mapped(uint64_t iova, uint64_t size)
{
    while (size) {
        int hit = -1;
        for (int i = 0; i < map_count; i++) if (iova >= maps[i].iova && iova < maps[i].iova + maps[i].size) hit = i;
        if (hit < 0) return 0;
        uint64_t n = maps[hit].iova + maps[hit].size - iova; if (n > size) n = size;
        iova += n; size -= n;
    }
    return 1;
}
static void unmap(int fd, uint64_t a, uint64_t n)
{
    for (int i = 0; i < map_count; i++) {
        struct map m = maps[i];
        if (m.fd != fd || m.iova >= a + n || m.iova + m.size <= a) continue;
        maps[i--] = maps[--map_count];
        if (m.iova < a) { struct map b = m; b.size = a - m.iova; maps[map_count++] = b; }
        if (m.iova + m.size > a + n) { struct map b = m; b.iova = a + n; b.size = m.iova + m.size - b.iova; b.offset += b.iova - m.iova; maps[map_count++] = b; }
        i = -1;
    }
}
static void check_syncs(int fd, uint64_t list, uint32_t count, uint32_t stride, int out)
{
    for (uint32_t i = 0; i < count; i++) {
        struct drm_msm_syncobj *s = (void *)(uintptr_t)(list + (uint64_t)i * stride);
        NEED(s->handle && s->handle < SYNCS && syncs[s->handle].used && syncs[s->handle].fd == fd && !s->flags);
        if (out) { NEED(s->point > syncs[s->handle].last); syncs[s->handle].last = s->point; if (!fake_hold) syncs[s->handle].done = s->point; }
        else { NEED(s->point && s->point <= syncs[s->handle].last); }
    }
}
static int queue_ok(int fd, uint32_t q, uint32_t want) { return q && q < QUEUES && queues[q].fd == fd && (queues[q].flags & MSM_SUBMITQUEUE_VM_BIND) == want; }
void fake_lose(int fd) { pthread_mutex_lock(&lock); lost[fd] = 1; pthread_mutex_unlock(&lock); }
static int vm_bind(int fd, struct drm_msm_vm_bind *r)
{
    if (lost[fd]) return err(EPIPE);
    NEED(vm_bind_fds[fd] && !(r->flags & ~MSM_VM_BIND_FLAGS) && queue_ok(fd, r->queue_id, MSM_SUBMITQUEUE_VM_BIND) && r->nr_ops);
    NEED(r->op_stride == sizeof(struct drm_msm_vm_bind_op));
    if (r->flags & MSM_VM_BIND_FENCE_FD_IN) NEED(fcntl(r->fence_fd, F_GETFD) >= 0);
    if (fake.refuse_long_lists && r->nr_ops > 1) return err(ENOMEM);
    check_syncs(fd, r->in_syncobjs, r->nr_in_syncobjs, r->syncobj_stride, 0);
    check_syncs(fd, r->out_syncobjs, r->nr_out_syncobjs, r->syncobj_stride, 1);
    for (uint32_t i = 0; i < r->nr_ops; i++) {
        struct drm_msm_vm_bind_op *o = r->nr_ops == 1 ? &r->op : (struct drm_msm_vm_bind_op *)(uintptr_t)r->ops + i;
        NEED(!(o->iova & 4095) && !(o->obj_offset & 4095) && !(o->range & 4095) && o->range && !(o->flags & ~1u) && o->op <= 2);
        NEED(o->iova >= VA_START && o->iova + o->range <= VA_START + VA_SIZE);
        if (o->op == MSM_VM_BIND_OP_MAP) NEED(o->handle && o->handle < BOS && bos[o->handle].open && bos[o->handle].fd == fd && o->range + o->obj_offset <= bos[o->handle].size);
        else NEED(!o->handle);
        unmap(fd, o->iova, o->range);
        NEED(map_count < MAPS - 2);
        if (o->op != MSM_VM_BIND_OP_UNMAP) maps[map_count++] = (struct map){fd, o->iova, o->range, o->obj_offset, o->handle};
        fake.binds++;
    }
    return 0;
}
static int submit(int fd, struct drm_msm_gem_submit *r)
{
    if (lost[fd]) return err(EPIPE);
    NEED(!r->pad && !r->nr_bos && (r->flags & 0xffff) == MSM_PIPE_3D0 && !((r->flags & ~0xffffu) & ~MSM_SUBMIT_FLAGS) && queue_ok(fd, r->queueid, 0));
    if (r->flags & MSM_SUBMIT_FENCE_FD_IN) { NEED(fcntl(r->fence_fd, F_GETFD) >= 0); fake.fence_waits++; }
    if (r->flags & MSM_SUBMIT_SYNCOBJ_IN) { NEED(r->nr_in_syncobjs); check_syncs(fd, r->in_syncobjs, r->nr_in_syncobjs, r->syncobj_stride, 0); }
    fake.last_wait_count = r->nr_in_syncobjs;
    if (r->flags & MSM_SUBMIT_SYNCOBJ_OUT) check_syncs(fd, r->out_syncobjs, r->nr_out_syncobjs, r->syncobj_stride, 1);
    for (uint32_t i = 0; i < r->nr_cmds; i++) {
        struct drm_msm_gem_submit_cmd *c = (struct drm_msm_gem_submit_cmd *)(uintptr_t)r->cmds + i;
        NEED(c->type == MSM_SUBMIT_CMD_BUF && !(c->size % 4) && c->size && !c->nr_relocs && !c->submit_idx && !c->submit_offset);
        if (!fake_mapped(c->iova, c->size)) DIE("command at %#llx + %u is not mapped", (unsigned long long)c->iova, c->size);
        fake.commands++;
    }
    fake.submits++;
    return 0;
}
static int new_bo(int fd, int mem, uint64_t size)
{
    struct stat st; fstat(mem, &st);
    for (int i = 1; i < BOS; i++) if (!bos[i].open) { bos[i] = (struct bo){fd, mem, size, st.st_ino, 1}; fake.live++; return i; }
    DIE("out of buffers");
}
static int request(int fd, unsigned r, void *a)
{
    switch (_IOC_NR(r)) {
    case _IOC_NR(DRM_IOCTL_VERSION): { struct drm_version *v = a; NEED(v->name_len >= 3); memcpy(v->name, "msm", 3); v->name_len = 3; return 0; }
    case _IOC_NR(DRM_IOCTL_GEM_CLOSE): { uint32_t h = ((struct drm_gem_close *)a)->handle; NEED(h && h < BOS && bos[h].open && bos[h].fd == fd); bos[h].open = 0; close(bos[h].mem); fake.live--; return 0; }
    case _IOC_NR(DRM_IOCTL_PRIME_HANDLE_TO_FD): { struct drm_prime_handle *p = a; NEED(bos[p->handle].open && bos[p->handle].fd == fd); p->fd = fcntl(bos[p->handle].mem, F_DUPFD_CLOEXEC, 0); return 0; }
    case _IOC_NR(DRM_IOCTL_PRIME_FD_TO_HANDLE): { struct drm_prime_handle *p = a; struct stat st; NEED(!fstat(p->fd, &st));
        for (int i = 1; i < BOS; i++) if (bos[i].open && bos[i].fd == fd && bos[i].inode == st.st_ino) { p->handle = i; return 0; }
        p->handle = new_bo(fd, dup(p->fd), st.st_size); return 0; }
    case _IOC_NR(DRM_IOCTL_SYNCOBJ_CREATE): { struct drm_syncobj_create *c = a; for (int i = 1; i < SYNCS; i++) if (!syncs[i].used) { syncs[i].used = 1; syncs[i].fd = fd; syncs[i].last = syncs[i].done = 0; c->handle = i; fake.syncobjs++; return 0; } DIE("out of syncobjs"); }
    case _IOC_NR(DRM_IOCTL_SYNCOBJ_DESTROY): { uint32_t h = ((struct drm_syncobj_destroy *)a)->handle; NEED(h && h < SYNCS && syncs[h].used); syncs[h].used = 0; fake.syncobjs--; return 0; }
    case _IOC_NR(DRM_IOCTL_SYNCOBJ_QUERY): { struct drm_syncobj_timeline_array *q = a; NEED(!q->flags && q->count_handles); for (uint32_t i = 0; i < q->count_handles; i++) { uint32_t h = ((uint32_t *)(uintptr_t)q->handles)[i]; NEED(syncs[h].used); ((uint64_t *)(uintptr_t)q->points)[i] = syncs[h].done; } return 0; }
    case _IOC_NR(DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT): { struct drm_syncobj_timeline_wait *w = a; uint32_t h = *(uint32_t *)(uintptr_t)w->handles; uint64_t p = *(uint64_t *)(uintptr_t)w->points; NEED(w->count_handles == 1 && !w->pad && syncs[h].used); if (p > syncs[h].last) return err(EINVAL); return p <= syncs[h].done ? 0 : err(ETIME); }
    case _IOC_NR(DRM_IOCTL_SYNCOBJ_TRANSFER): { struct drm_syncobj_transfer *t = a; NEED(!t->pad && syncs[t->src_handle].used && syncs[t->dst_handle].used && t->src_point <= syncs[t->src_handle].last); return 0; }
    case _IOC_NR(DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD): { struct drm_syncobj_handle *h = a; NEED(!h->pad && h->flags == 1 && syncs[h->handle].used); h->fd = memfd(); return 0; }
    case DRM_COMMAND_BASE + DRM_MSM_GET_PARAM: { struct drm_msm_param *p = a; NEED(p->pipe == MSM_PIPE_3D0 && !p->len); has_vm[fd] = 1;
        switch (p->param) {
        case MSM_PARAM_CHIP_ID: p->value = 0x143050a01ull; return 0; case MSM_PARAM_GMEM_SIZE: p->value = 3 << 20; return 0;
        case MSM_PARAM_GMEM_BASE: p->value = 0; return 0; case MSM_PARAM_TIMESTAMP: p->value = 12345; return 0;
        case MSM_PARAM_PRIORITIES: p->value = 12; return 0; case MSM_PARAM_VA_START: p->value = VA_START; return 0; case MSM_PARAM_VA_SIZE: p->value = VA_SIZE; return 0;
        case MSM_PARAM_HIGHEST_BANK_BIT: p->value = 16; return 0; case MSM_PARAM_RAYTRACING: p->value = 1; return 0; case MSM_PARAM_UBWC_SWIZZLE: p->value = 6; return 0;
        case MSM_PARAM_MACROTILE_MODE: p->value = 1; return 0; case MSM_PARAM_UCHE_TRAP_BASE: p->value = 0x1fffffffff000ull; return 0; case MSM_PARAM_HAS_PRR: p->value = 1; return 0; }
        return err(EINVAL); }
    case DRM_COMMAND_BASE + DRM_MSM_SET_PARAM: { struct drm_msm_param *p = a; NEED(p->param == MSM_PARAM_EN_VM_BIND && p->value == 1 && !vm_bind_fds[fd]); if (has_vm[fd]) return err(EBUSY); vm_bind_fds[fd] = 1; return 0; }
    case DRM_COMMAND_BASE + DRM_MSM_GEM_NEW: { struct drm_msm_gem_new *n = a; uint32_t c = n->flags & MSM_BO_CACHE_MASK; NEED(n->size && !(n->size & 4095) && !(n->flags & ~MSM_BO_FLAGS) && (c == MSM_BO_WC || c == MSM_BO_CACHED || c == MSM_BO_CACHED_COHERENT)); int m = memfd(); NEED(m >= 0 && !ftruncate(m, n->size)); n->handle = new_bo(fd, m, n->size); return 0; }
    case DRM_COMMAND_BASE + DRM_MSM_GEM_INFO: { struct drm_msm_gem_info *i = a; NEED(!i->pad && i->info == MSM_INFO_GET_OFFSET && bos[i->handle].open && bos[i->handle].fd == fd); i->value = (uint64_t)i->handle << 40; return 0; }
    case DRM_COMMAND_BASE + DRM_MSM_SUBMITQUEUE_NEW: { struct drm_msm_submitqueue *q = a; NEED(!(q->flags & ~MSM_SUBMITQUEUE_FLAGS) && q->prio < 12); for (int i = 1; i < QUEUES; i++) if (!queues[i].fd) { queues[i].fd = fd; queues[i].flags = q->flags; q->id = i; return 0; } DIE("out of queues"); }
    case DRM_COMMAND_BASE + DRM_MSM_SUBMITQUEUE_CLOSE: { uint32_t q = *(uint32_t *)a; NEED(q && q < QUEUES && queues[q].fd == fd); queues[q].fd = 0; return 0; }
    case DRM_COMMAND_BASE + DRM_MSM_SUBMITQUEUE_QUERY: { struct drm_msm_submitqueue_query *q = a; NEED(!q->pad && q->len == 4 && queue_ok(fd, q->id, 0)); *(uint32_t *)(uintptr_t)q->data = fake.faults; return 0; }
    case DRM_COMMAND_BASE + DRM_MSM_VM_BIND: return vm_bind(fd, a);
    case DRM_COMMAND_BASE + DRM_MSM_GEM_SUBMIT: return submit(fd, a);
    }
    DIE("unknown request %#x", r);
}
static int fake_ioctl(int fd, int r, ...)
{
    va_list l; va_start(l, r); void *a = va_arg(l, void *); va_end(l);
    if (fd >= 0 && fd < 1024 && is_gpu[fd]) { pthread_mutex_lock(&lock); int x = request(fd, (unsigned)r, a); pthread_mutex_unlock(&lock); return x; }
    if (_IOC_TYPE((unsigned)r) == '>') { struct { char n[32]; int fd2, fence; } *m = a; NEED(fcntl(fd, F_GETFD) >= 0 && fcntl(m->fd2, F_GETFD) >= 0); m->fence = memfd(); return 0; }
    return ioctl(fd, r, a);
}
static int fake_open(const char *p, int f, ...)
{
    va_list l; va_start(l, f); int mode = va_arg(l, int); va_end(l);
    if (strcmp(p, "/dev/kgsl-3d0")) return open(p, f, mode);
    int fd = memfd(); pthread_mutex_lock(&lock); is_gpu[fd] = 1; vm_bind_fds[fd] = has_vm[fd] = lost[fd] = 0; pthread_mutex_unlock(&lock); return fd;
}
static int fake_openat(int d, const char *p, int f, ...) { va_list l; va_start(l, f); int mode = va_arg(l, int); va_end(l); return openat(d, p, f, mode); }
static void drop_all(int fd)
{
    for (int i = 1; i < BOS; i++) if (bos[i].open && bos[i].fd == fd) { bos[i].open = 0; close(bos[i].mem); fake.live--; }
    for (int i = 1; i < QUEUES; i++) if (queues[i].fd == fd) queues[i].fd = 0;
    for (int i = 1; i < SYNCS; i++) if (syncs[i].used && syncs[i].fd == fd) { syncs[i].used = 0; fake.syncobjs--; }
    unmap(fd, 0, UINT64_MAX / 2);
}
static int fake_close(int fd)
{
    if (fd >= 0 && fd < 1024 && is_gpu[fd]) {
        pthread_mutex_lock(&lock); is_gpu[fd] = 0; drop_all(fd); pthread_mutex_unlock(&lock);
    }
    return close(fd);
}
static void *fake_mmap(void *a, size_t n, int p, int f, int fd, off_t o)
{
    if (fd >= 0 && fd < 1024 && is_gpu[fd]) { int h = o >> 40; NEED(h > 0 && h < BOS && bos[h].open && n <= bos[h].size); fd = bos[h].mem; o &= (1ll << 40) - 1; }
    return mmap(a, n, p, f, fd, o);
}
static const struct shim_system table = {fake_open, fake_openat, fake_close, fake_ioctl, fake_mmap};
const struct shim_system *shim_test_system(void) { return &table; }
