// A stand-in for the bottom screen's compositor, on libwayland's own server so that it checks every
// request. It logs what it is asked, and runs the script on its command line one step per frame shown:
//   release        give the frame before the last one back
//   down:ID:X:Y, move:ID:X:Y, up:ID, cancel, notouch    touches on the window
//   ping           check the client answers
//   quit           close the connection
// Environment: SIZE=WxH window size (0x0 for none), OUTPUT=WxH and TRANSFORM of the output,
// SHM=xbgr adds that format, DMABUF=ok|fail|implicit offers zwp_linux_dmabuf_v1.
#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-server.h>
#include "xdg-shell.h"
#include "dmabuf.h"

#define XBGR 0x34324258

static struct wl_display *display;
static char **script;
static struct wl_resource *touch, *seat, *wm;
static struct surface { struct wl_resource *surface, *xdg, *top, *pending, *shown; bool acked, touchable; } *mapped;
static struct wl_resource *buffers[64];
static int frames, width, height;

static struct wl_listener buffer_gone[64];
static void forget_buffer(struct wl_listener *l, void *data)
{
    wl_list_remove(&l->link);
    buffers[l - buffer_gone] = NULL;
}

static void done(struct wl_client *c, struct wl_resource *r) { wl_resource_destroy(r); }
static const char *env(const char *name, const char *otherwise) { return getenv(name) ? getenv(name) : otherwise; }

static void step(void)
{
    char *s = *script;
    int id, x, y;
    if (!s) return;
    script++;
    if (!strcmp(s, "release")) {
        assert(frames >= 2 && buffers[frames - 2]);
        wl_buffer_send_release(buffers[frames - 2]);
    } else if (sscanf(s, "down:%d:%d:%d", &id, &x, &y) == 3) {
        wl_touch_send_down(touch, 1, 1, mapped->surface, id, wl_fixed_from_int(x), wl_fixed_from_int(y));
        step();
    } else if (sscanf(s, "move:%d:%d:%d", &id, &x, &y) == 3) {
        wl_touch_send_motion(touch, 1, id, wl_fixed_from_int(x), wl_fixed_from_int(y));
        step();
    } else if (sscanf(s, "up:%d", &id) == 1) {
        wl_touch_send_up(touch, 1, 1, id);
        step();
    } else if (!strcmp(s, "cancel")) {
        wl_touch_send_cancel(touch);
        step();
    } else if (!strcmp(s, "notouch")) {
        wl_seat_send_capabilities(seat, 0);
    } else if (!strcmp(s, "ping")) {
        xdg_wm_base_send_ping(wm, 77);
    } else if (!strcmp(s, "quit")) {
        wl_display_terminate(display);
    } else assert(strcmp(s, "nothing") == 0);
}

// Surfaces
static void attach(struct wl_client *c, struct wl_resource *r, struct wl_resource *b, int x, int y)
{ ((struct surface *)wl_resource_get_user_data(r))->pending = b; }
static void damage(struct wl_client *c, struct wl_resource *r, int x, int y, int w, int h) {}
static void ignore_callback(struct wl_client *c, struct wl_resource *r, uint32_t id) {}
static void ignore_region(struct wl_client *c, struct wl_resource *r, struct wl_resource *region) {}
static void ignore_int(struct wl_client *c, struct wl_resource *r, int v) {}
static void show_pixels(struct wl_resource *b)
{
    struct wl_shm_buffer *shm = wl_shm_buffer_get(b);
    if (!shm) { printf("frame %d dmabuf\n", frames); return; }
    int stride = wl_shm_buffer_get_stride(shm), w = wl_shm_buffer_get_width(shm), h = wl_shm_buffer_get_height(shm);
    wl_shm_buffer_begin_access(shm);
    unsigned char *p = wl_shm_buffer_get_data(shm), *q = p + (h - 1) * stride + (w - 1) * 4;
    printf("frame %d shm %dx%d format %x first %02x%02x%02x last %02x%02x%02x\n", frames, w, h,
           wl_shm_buffer_get_format(shm), p[0], p[1], p[2], q[0], q[1], q[2]);
    wl_shm_buffer_end_access(shm);
}
static void commit(struct wl_client *c, struct wl_resource *r)
{
    struct surface *s = wl_resource_get_user_data(r);
    if (!s->acked) {
        assert(!s->pending && s->top);
        printf("initial commit\n");
        struct wl_array states;
        wl_array_init(&states);
        xdg_toplevel_send_configure(s->top, width, height, &states);
        xdg_surface_send_configure(s->xdg, 5);
        return;
    }
    if (!s->pending) return;
    for (int i = 0; i < frames; i++) {
        // gamescope keeps what it read from a buffer in shared memory for as long as the buffer exists.
        if (buffers[i] == s->pending && wl_shm_buffer_get(s->pending)) printf("STALE\n");
    }
    s->shown = s->pending;
    s->pending = NULL;
    mapped = s;
    wl_resource_add_destroy_listener(s->shown, &buffer_gone[frames]);
    buffer_gone[frames].notify = forget_buffer;
    show_pixels(s->shown);
    buffers[frames++] = s->shown;
    step();
}
static void gone(struct wl_resource *r)
{
    struct surface *s = wl_resource_get_user_data(r);
    if (mapped == s) mapped = NULL;
}
static void destroy_surface(struct wl_client *c, struct wl_resource *r)
{
    struct surface *s = wl_resource_get_user_data(r);
    if (mapped == s) printf("window gone\n");
    if (s->shown && !wl_shm_buffer_get(s->shown)) wl_buffer_send_release(s->shown);
    wl_resource_destroy(r);
}
static const struct wl_surface_interface surface_impl = { destroy_surface, attach, damage, ignore_callback, ignore_region,
    ignore_region, commit, ignore_int, ignore_int, damage };
static void create_surface(struct wl_client *c, struct wl_resource *r, uint32_t id)
{
    struct surface *s = calloc(1, sizeof(*s));
    s->surface = wl_resource_create(c, &wl_surface_interface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(s->surface, &surface_impl, s, gone);
}
static const struct wl_compositor_interface compositor_impl = { create_surface, ignore_callback };

// Windows
static void set_text(struct wl_client *c, struct wl_resource *r, const char *t) { printf("text %s\n", t); }
static void fullscreen(struct wl_client *c, struct wl_resource *r, struct wl_resource *o) { printf("fullscreen\n"); }
static const struct xdg_toplevel_interface toplevel_impl = { .destroy = done, .set_title = set_text,
    .set_app_id = set_text, .set_fullscreen = fullscreen };
static void get_toplevel(struct wl_client *c, struct wl_resource *r, uint32_t id)
{
    struct surface *s = wl_resource_get_user_data(r);
    s->top = wl_resource_create(c, &xdg_toplevel_interface, 1, id);
    wl_resource_set_implementation(s->top, &toplevel_impl, s, NULL);
}
static void ack(struct wl_client *c, struct wl_resource *r, uint32_t serial)
{ assert(serial == 5); ((struct surface *)wl_resource_get_user_data(r))->acked = true; }
static const struct xdg_surface_interface xdg_surface_impl = { .destroy = done, .get_toplevel = get_toplevel,
    .ack_configure = ack };
static void get_xdg_surface(struct wl_client *c, struct wl_resource *r, uint32_t id, struct wl_resource *surface)
{
    struct surface *s = wl_resource_get_user_data(surface);
    s->xdg = wl_resource_create(c, &xdg_surface_interface, 1, id);
    wl_resource_set_implementation(s->xdg, &xdg_surface_impl, s, NULL);
}
static void pong(struct wl_client *c, struct wl_resource *r, uint32_t serial) { printf("pong %d\n", serial); }
static const struct xdg_wm_base_interface wm_impl = { .destroy = done, .get_xdg_surface = get_xdg_surface, .pong = pong };

// Touch
static void get_touch(struct wl_client *c, struct wl_resource *r, uint32_t id)
{ touch = wl_resource_create(c, &wl_touch_interface, wl_resource_get_version(r), id); }
static const struct wl_seat_interface seat_impl = { .get_touch = get_touch };

// Shared memory of another device: a file stands in for the dmabuf.
static struct { int fd, stride; uint32_t high, low; } plane;
static void add(struct wl_client *c, struct wl_resource *r, int fd, uint32_t index, uint32_t offset, uint32_t stride,
                uint32_t high, uint32_t low)
{ assert(index == 0 && offset == 0); plane.fd = fd; plane.stride = stride; plane.high = high; plane.low = low; }
static const struct wl_buffer_interface buffer_impl = { done };
static void create(struct wl_client *c, struct wl_resource *r, int w, int h, uint32_t format, uint32_t flags)
{
    struct stat s;
    assert(fstat(plane.fd, &s) == 0 && s.st_size == plane.stride * h);
    unsigned char first[4];
    assert(pread(plane.fd, first, 4, 0) == 4);
    close(plane.fd);
    printf("dmabuf %dx%d stride %d format %x modifier %x:%x first %02x\n", w, h, plane.stride, format, plane.high,
           plane.low, first[0]);
    if (!strcmp(getenv("DMABUF"), "fail")) { zwp_linux_buffer_params_v1_send_failed(r); return; }
    struct wl_resource *b = wl_resource_create(c, &wl_buffer_interface, 1, 0);
    wl_resource_set_implementation(b, &buffer_impl, NULL, NULL);
    zwp_linux_buffer_params_v1_send_created(r, b);
}
static const struct zwp_linux_buffer_params_v1_interface params_impl = { .destroy = done, .add = add, .create = create };
static void create_params(struct wl_client *c, struct wl_resource *r, uint32_t id)
{ wl_resource_set_implementation(wl_resource_create(c, &zwp_linux_buffer_params_v1_interface, 3, id), &params_impl, NULL, NULL); }
static const struct zwp_linux_dmabuf_v1_interface dmabuf_impl = { .destroy = done, .create_params = create_params };

static void bind_any(struct wl_client *c, void *data, uint32_t version, uint32_t id)
{
    const struct wl_interface *type = data;
    struct wl_resource *r = wl_resource_create(c, type, version, id);
    int w, h;
    if (type == &wl_compositor_interface) wl_resource_set_implementation(r, &compositor_impl, NULL, NULL);
    if (type == &xdg_wm_base_interface) wl_resource_set_implementation(wm = r, &wm_impl, NULL, NULL);
    if (type == &wl_seat_interface) {
        wl_resource_set_implementation(seat = r, &seat_impl, NULL, NULL);
        wl_seat_send_capabilities(r, 7);
    }
    if (type == &wl_output_interface) {
        wl_output_send_geometry(r, 0, 0, 10, 10, 0, "a maker", "", atoi(env("TRANSFORM", "0")));
        sscanf(env("OUTPUT", "64x48"), "%dx%d", &w, &h);
        wl_output_send_mode(r, 0, 9, 9, 1);
        wl_output_send_mode(r, 1, w, h, 60000);
    }
    if (type == &zwp_linux_dmabuf_v1_interface) {
        wl_resource_set_implementation(r, &dmabuf_impl, NULL, NULL);
        zwp_linux_dmabuf_v1_send_modifier(r, 0x34324241, 0x00ffffff, 0xffffffff);
        zwp_linux_dmabuf_v1_send_modifier(r, XBGR, 0x00ffffff, 0xffffffff);
        zwp_linux_dmabuf_v1_send_modifier(r, XBGR, 0x05000000, 1);
        if (strcmp(getenv("DMABUF"), "implicit")) {
            zwp_linux_dmabuf_v1_send_modifier(r, 0x34324241, 0, 0);
            zwp_linux_dmabuf_v1_send_modifier(r, XBGR, 0, 0);
        }
    }
}

int main(int argc, char **argv)
{
    script = argv + 2;
    setvbuf(stdout, NULL, _IOLBF, 0);
    display = wl_display_create();
    assert(wl_display_add_socket(display, argv[1]) == 0);
    sscanf(env("SIZE", "64x48"), "%dx%d", &width, &height);
    wl_display_init_shm(display);
    if (getenv("SHM")) wl_display_add_shm_format(display, XBGR);
    const struct { const struct wl_interface *type; int version; } globals[] = {
        { &wl_compositor_interface, 6 }, { &xdg_wm_base_interface, 3 }, { &wl_seat_interface, 9 },
        { &wl_output_interface, 4 }, { &zwp_linux_dmabuf_v1_interface, 4 } };
    for (int i = 0; i < (getenv("DMABUF") ? 5 : 4); i++)
        wl_global_create(display, globals[i].type, globals[i].version, (void *)globals[i].type, bind_any);
    wl_display_run(display);
    wl_display_destroy_clients(display);
    return 0;
}
