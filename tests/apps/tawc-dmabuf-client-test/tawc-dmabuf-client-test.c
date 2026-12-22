/*
 * Submit a gralloc buffer to the compositor over zwp_linux_dmabuf_v1 and keep
 * it on screen.
 *
 * This is the client that closes the loop the other dmabuf tests each cover
 * half of. tawc-app-egl-probe proved Android's EGL imports a dmabuf that
 * another process allocated; tawc-dmabuf-test proved a gralloc handle carries
 * an importable dmabuf fd. Neither goes through the protocol, so until this
 * existed nothing had ever travelled zwp_linux_buffer_params_v1 end to end and
 * the compositor's advertisement was a claim rather than a measurement.
 *
 * Nothing else on the device can do this. Every dmabuf producer in the rootfs
 * allocates through GBM, which needs a DRM render node, and this phone has
 * none (/dev/dri holds only card0, system:system 0660) -- weston-simple-dmabuf-egl
 * dies with "Failed to open drm render node". Going through gralloc via
 * libhybris is the only route to a dmabuf here.
 *
 * What it does:
 *   1. Binds zwp_linux_dmabuf_v1 at version 3, so the format/modifier events
 *      arrive directly. Version 4+ moves that behind a feedback object and a
 *      format table in a memfd, which is a lot of parsing for no extra
 *      coverage -- the global's version is asserted separately by
 *      tawc-globals-test.
 *   2. Allocates through hybris_gralloc_allocate with CPU usage flags (forces
 *      a linear layout), fills a solid known colour through the CPU mapping.
 *   3. Sends the dmabuf over zwp_linux_buffer_params_v1.add + .create -- the
 *      non-immed form on purpose, because the compositor imports eagerly and
 *      so answers created/failed truthfully. A `failed` is retried with the
 *      next candidate modifier.
 *   4. Attaches, commits, and stays up rendering frame callbacks until its
 *      timeout, so the harness can query compositor state and screencap while
 *      the buffer is live.
 *
 * The dmabuf fd is picked by reading /proc/self/fd, never by index: on this
 * MediaTek gralloc data[0] is an anon_inode "gralloc_extra" metadata fd and
 * the pixels live in data[1]. See issues/ahb-export-picks-the-wrong-native-handle-fd.md.
 *
 * Output is tagged `DMABUF_CLIENT <key> ...` lines, one per step.
 *
 * Usage: tawc-dmabuf-client-test [--seconds N] [--width W] [--height H]
 *
 * Exit codes:
 *   0  buffer created, attached, and at least one frame callback arrived
 *   2  could not connect / no wl_compositor or xdg_wm_base
 *   3  no zwp_linux_dmabuf_v1 global
 *   4  gralloc allocation failed, or its handle carries no dmabuf
 *   5  every candidate modifier was rejected by the compositor
 *   6  buffer created but no frame callback within the timeout
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <poll.h>

#include <wayland-client.h>

#include "xdg-shell-client-protocol.h"
#include "linux-dmabuf-v1-client-protocol.h"

/* From <cutils/native_handle.h>; layout is ABI-fixed. */
typedef struct native_handle {
	int version;
	int numFds;
	int numInts;
	int data[0];
} native_handle_t;

/* libhybris /usr/lib/hybris/libgralloc.so */
extern void hybris_gralloc_initialize(int framebuffer);
extern int hybris_gralloc_allocate(int width, int height, int format, int usage,
                                   const native_handle_t **handle, uint32_t *stride);
extern int hybris_gralloc_lock(const native_handle_t *handle, int usage,
                               int l, int t, int w, int h, void **vaddr);
extern int hybris_gralloc_unlock(const native_handle_t *handle);

/* system/graphics.h */
#define HAL_PIXEL_FORMAT_RGBA_8888 1
#define GRALLOC_USAGE_SW_READ_OFTEN  0x00000003
#define GRALLOC_USAGE_SW_WRITE_OFTEN 0x00000030
#define GRALLOC_USAGE_HW_TEXTURE     0x00000100
#define GRALLOC_USAGE_HW_RENDER      0x00000200

/* drm_fourcc.h -- spelled out so the test needs no libdrm headers */
#define FOURCC(a,b,c,d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | \
                         ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
/* HAL_PIXEL_FORMAT_RGBA_8888 is R,G,B,A in memory order, which DRM spells
 * ABGR8888 (its fourccs name channels from the high bits down). */
#define DRM_FORMAT_ABGR8888 FOURCC('A','B','2','4')
#define DRM_FORMAT_MOD_LINEAR 0ULL

/* The solid colour the buffer is filled with, as memory-order R,G,B,A. Picked
 * to be nothing else tawc draws: not the magenta SHM tint, not the orange
 * dmabuf tint, not the lime AHB one. The tint only touches a 10% band along
 * each buffer edge (render.rs TINT_EDGE_FADE), so the centre of the window
 * reads back as exactly this, which is what makes a pixel assertion possible. */
#define FILL_R 0x1e
#define FILL_G 0x7a
#define FILL_B 0xd2
#define FILL_A 0xff

#define MAX_MODIFIERS 64

struct app {
	struct wl_display *display;
	struct wl_compositor *compositor;
	struct xdg_wm_base *wm_base;
	struct zwp_linux_dmabuf_v1 *dmabuf;
	uint32_t dmabuf_version;

	struct wl_surface *surface;
	struct xdg_surface *xdg_surface;
	struct xdg_toplevel *toplevel;

	int configured;
	int win_w, win_h;

	/* Modifiers the compositor advertised for DRM_FORMAT_ABGR8888. */
	uint64_t modifiers[MAX_MODIFIERS];
	int n_modifiers;
	int n_format_events;

	/* Result of the current create() round-trip. */
	struct wl_buffer *buffer;
	int create_done;
	int create_failed;

	int frames;
};

static uint64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/* A dmabuf shows up in /proc/self/fd as anon_inode:dmabuf or /dmabuf:<name>;
 * gralloc's metadata fd does not. */
static int fd_is_dmabuf(int fd, char *link, size_t link_size)
{
	char proc[64];
	ssize_t n;

	snprintf(proc, sizeof(proc), "/proc/self/fd/%d", fd);
	n = readlink(proc, link, link_size - 1);
	if (n <= 0) {
		snprintf(link, link_size, "(unreadable)");
		return 0;
	}
	link[n] = '\0';
	return strstr(link, "dmabuf") != NULL;
}

/* ---- registry ---- */

static void dmabuf_format(void *data, struct zwp_linux_dmabuf_v1 *d, uint32_t format)
{
	(void)d;
	(void)format;
	((struct app *)data)->n_format_events++;
}

static void dmabuf_modifier(void *data, struct zwp_linux_dmabuf_v1 *d, uint32_t format,
                            uint32_t hi, uint32_t lo)
{
	struct app *app = data;
	(void)d;

	app->n_format_events++;
	if (format != DRM_FORMAT_ABGR8888 || app->n_modifiers >= MAX_MODIFIERS)
		return;
	app->modifiers[app->n_modifiers++] = ((uint64_t)hi << 32) | lo;
}

static const struct zwp_linux_dmabuf_v1_listener dmabuf_listener = {
	.format = dmabuf_format,
	.modifier = dmabuf_modifier,
};

static void wm_base_ping(void *data, struct xdg_wm_base *wm_base, uint32_t serial)
{
	(void)data;
	xdg_wm_base_pong(wm_base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = { .ping = wm_base_ping };

static void registry_global(void *data, struct wl_registry *registry, uint32_t name,
                            const char *interface, uint32_t version)
{
	struct app *app = data;

	if (strcmp(interface, "wl_compositor") == 0) {
		app->compositor = wl_registry_bind(registry, name, &wl_compositor_interface,
		                                   version < 4 ? version : 4);
	} else if (strcmp(interface, "xdg_wm_base") == 0) {
		app->wm_base = wl_registry_bind(registry, name, &xdg_wm_base_interface, 1);
		xdg_wm_base_add_listener(app->wm_base, &wm_base_listener, app);
	} else if (strcmp(interface, "zwp_linux_dmabuf_v1") == 0) {
		/* v3 on purpose: the format/modifier events stop at v3, and v4+
		 * feedback would need a format-table memfd parser for nothing. */
		app->dmabuf_version = version;
		app->dmabuf = wl_registry_bind(registry, name, &zwp_linux_dmabuf_v1_interface,
		                               version < 3 ? version : 3);
		zwp_linux_dmabuf_v1_add_listener(app->dmabuf, &dmabuf_listener, app);
	}
}

static void registry_global_remove(void *data, struct wl_registry *r, uint32_t name)
{
	(void)data; (void)r; (void)name;
}

static const struct wl_registry_listener registry_listener = {
	.global = registry_global,
	.global_remove = registry_global_remove,
};

/* ---- xdg shell ---- */

static void xdg_surface_configure(void *data, struct xdg_surface *xdg_surface, uint32_t serial)
{
	struct app *app = data;
	xdg_surface_ack_configure(xdg_surface, serial);
	app->configured = 1;
}

static const struct xdg_surface_listener xdg_surface_listener = {
	.configure = xdg_surface_configure,
};

static void toplevel_configure(void *data, struct xdg_toplevel *toplevel,
                               int32_t width, int32_t height, struct wl_array *states)
{
	struct app *app = data;
	(void)toplevel; (void)states;

	if (width > 0 && height > 0) {
		app->win_w = width;
		app->win_h = height;
	}
}

static void toplevel_close(void *data, struct xdg_toplevel *toplevel)
{
	(void)data; (void)toplevel;
}

static const struct xdg_toplevel_listener toplevel_listener = {
	.configure = toplevel_configure,
	.close = toplevel_close,
};

/* ---- buffer params ---- */

static void params_created(void *data, struct zwp_linux_buffer_params_v1 *params,
                           struct wl_buffer *buffer)
{
	struct app *app = data;
	(void)params;
	app->buffer = buffer;
	app->create_done = 1;
}

static void params_failed(void *data, struct zwp_linux_buffer_params_v1 *params)
{
	struct app *app = data;
	(void)params;
	app->create_failed = 1;
	app->create_done = 1;
}

static const struct zwp_linux_buffer_params_v1_listener params_listener = {
	.created = params_created,
	.failed = params_failed,
};

/* ---- frame callbacks ---- */

static void frame_done(void *data, struct wl_callback *cb, uint32_t time);

static const struct wl_callback_listener frame_listener = { .done = frame_done };

static void frame_done(void *data, struct wl_callback *cb, uint32_t time)
{
	struct app *app = data;
	(void)time;

	wl_callback_destroy(cb);
	app->frames++;
	if (app->frames == 1)
		printf("DMABUF_CLIENT ready\n"), fflush(stdout);

	cb = wl_surface_frame(app->surface);
	wl_callback_add_listener(cb, &frame_listener, app);
	wl_surface_commit(app->surface);
}

int main(int argc, char **argv)
{
	struct app app;
	int seconds = 30;
	int want_w = 0, want_h = 0;
	const native_handle_t *handle = NULL;
	uint32_t stride_px = 0;
	int dmabuf_fd = -1;
	char link[256] = "";
	int i;

	memset(&app, 0, sizeof app);

	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--seconds") == 0 && i + 1 < argc)
			seconds = atoi(argv[++i]);
		else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc)
			want_w = atoi(argv[++i]);
		else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc)
			want_h = atoi(argv[++i]);
		else {
			fprintf(stderr, "unknown argument '%s'\n", argv[i]);
			return 2;
		}
	}

	app.display = wl_display_connect(NULL);
	if (!app.display) {
		fprintf(stderr, "wl_display_connect failed (WAYLAND_DISPLAY=%s)\n",
		        getenv("WAYLAND_DISPLAY") ? getenv("WAYLAND_DISPLAY") : "<unset>");
		return 2;
	}

	struct wl_registry *registry = wl_display_get_registry(app.display);
	wl_registry_add_listener(registry, &registry_listener, &app);
	wl_display_roundtrip(app.display); /* globals */
	wl_display_roundtrip(app.display); /* format/modifier events */

	if (!app.compositor || !app.wm_base) {
		fprintf(stderr, "missing wl_compositor or xdg_wm_base\n");
		return 2;
	}
	if (!app.dmabuf) {
		printf("DMABUF_CLIENT no-global\n");
		fprintf(stderr, "compositor advertises no zwp_linux_dmabuf_v1\n");
		return 3;
	}
	printf("DMABUF_CLIENT global version=%u bound=3 format_events=%d "
	       "abgr8888_modifiers=%d\n",
	       app.dmabuf_version, app.n_format_events, app.n_modifiers);

	/* Map a toplevel first: the configure tells us the size to allocate, so
	 * the window covers the output and its centre is samplable. */
	app.surface = wl_compositor_create_surface(app.compositor);
	app.xdg_surface = xdg_wm_base_get_xdg_surface(app.wm_base, app.surface);
	xdg_surface_add_listener(app.xdg_surface, &xdg_surface_listener, &app);
	app.toplevel = xdg_surface_get_toplevel(app.xdg_surface);
	xdg_toplevel_add_listener(app.toplevel, &toplevel_listener, &app);
	xdg_toplevel_set_title(app.toplevel, "tawc-dmabuf-client-test");
	xdg_toplevel_set_app_id(app.toplevel, "tawc-dmabuf-client-test");
	wl_surface_commit(app.surface);

	while (!app.configured && wl_display_dispatch(app.display) != -1)
		;

	int w = want_w > 0 ? want_w : (app.win_w > 0 ? app.win_w : 256);
	int h = want_h > 0 ? want_h : (app.win_h > 0 ? app.win_h : 256);
	printf("DMABUF_CLIENT configure %dx%d\n", w, h);

	/* CPU usage flags force a linear layout, which is the one modifier we
	 * can be sure the driver both produces and imports. */
	hybris_gralloc_initialize(0);
	if (hybris_gralloc_allocate(w, h, HAL_PIXEL_FORMAT_RGBA_8888,
	                            GRALLOC_USAGE_HW_TEXTURE | GRALLOC_USAGE_HW_RENDER |
	                            GRALLOC_USAGE_SW_READ_OFTEN | GRALLOC_USAGE_SW_WRITE_OFTEN,
	                            &handle, &stride_px) != 0 || handle == NULL) {
		fprintf(stderr, "hybris_gralloc_allocate failed\n");
		return 4;
	}
	printf("DMABUF_CLIENT gralloc %dx%d stride_px=%u numFds=%d\n",
	       w, h, stride_px, handle->numFds);

	for (i = 0; i < handle->numFds; i++) {
		char l[256];
		int is_dmabuf = fd_is_dmabuf(handle->data[i], l, sizeof l);
		printf("DMABUF_CLIENT handle-fd index=%d dmabuf=%d link=%s\n", i, is_dmabuf, l);
		if (is_dmabuf && dmabuf_fd < 0) {
			dmabuf_fd = handle->data[i];
			snprintf(link, sizeof link, "%s", l);
		}
	}
	if (dmabuf_fd < 0) {
		fprintf(stderr, "no fd in the gralloc handle is a dmabuf\n");
		return 4;
	}
	printf("DMABUF_CLIENT dmabuf-fd link=%s\n", link);

	/* Known solid colour through the CPU mapping. Written byte-wise so the
	 * channel order is the format's, not the host's endianness. */
	{
		void *vaddr = NULL;
		if (hybris_gralloc_lock(handle, GRALLOC_USAGE_SW_WRITE_OFTEN, 0, 0, w, h,
		                        &vaddr) == 0 && vaddr != NULL) {
			uint8_t *px = vaddr;
			size_t n = (size_t)stride_px * (size_t)h;
			size_t p;
			for (p = 0; p < n; p++) {
				px[p * 4 + 0] = FILL_R;
				px[p * 4 + 1] = FILL_G;
				px[p * 4 + 2] = FILL_B;
				px[p * 4 + 3] = FILL_A;
			}
			hybris_gralloc_unlock(handle);
			printf("DMABUF_CLIENT fill rgba=%02x%02x%02x%02x\n",
			       FILL_R, FILL_G, FILL_B, FILL_A);
		} else {
			fprintf(stderr, "gralloc lock failed; buffer is not CPU-mappable\n");
			return 4;
		}
	}

	/* LINEAR first -- it is what the CPU usage flags asked for. Anything
	 * else the compositor advertised for this format is a fallback, tried in
	 * the order it advertised them. */
	uint64_t candidates[MAX_MODIFIERS + 1];
	int n_candidates = 0;
	candidates[n_candidates++] = DRM_FORMAT_MOD_LINEAR;
	for (i = 0; i < app.n_modifiers && n_candidates <= MAX_MODIFIERS; i++) {
		if (app.modifiers[i] != DRM_FORMAT_MOD_LINEAR)
			candidates[n_candidates++] = app.modifiers[i];
	}

	for (i = 0; i < n_candidates && app.buffer == NULL; i++) {
		uint64_t mod = candidates[i];
		struct zwp_linux_buffer_params_v1 *params;

		app.create_done = 0;
		app.create_failed = 0;

		params = zwp_linux_dmabuf_v1_create_params(app.dmabuf);
		zwp_linux_buffer_params_v1_add_listener(params, &params_listener, &app);
		zwp_linux_buffer_params_v1_add(params, dmabuf_fd, 0 /* plane */, 0 /* offset */,
		                               stride_px * 4,
		                               (uint32_t)(mod >> 32), (uint32_t)(mod & 0xffffffff));
		zwp_linux_buffer_params_v1_create(params, w, h, DRM_FORMAT_ABGR8888, 0);

		while (!app.create_done && wl_display_dispatch(app.display) != -1)
			;

		printf("DMABUF_CLIENT create modifier=0x%016llx result=%s\n",
		       (unsigned long long)mod, app.create_failed ? "failed" : "created");
		fflush(stdout);
		zwp_linux_buffer_params_v1_destroy(params);
	}

	if (!app.buffer) {
		fprintf(stderr, "every candidate modifier was rejected (%d tried)\n", n_candidates);
		return 5;
	}

	wl_surface_attach(app.surface, app.buffer, 0, 0);
	wl_surface_damage_buffer(app.surface, 0, 0, w, h);
	struct wl_callback *cb = wl_surface_frame(app.surface);
	wl_callback_add_listener(cb, &frame_listener, &app);
	wl_surface_commit(app.surface);
	wl_display_flush(app.display);

	/* Poll rather than wl_display_dispatch: if the compositor stops sending
	 * frame callbacks (the app going to background does exactly that) a
	 * blocking dispatch would hang past the deadline, and a hung test is
	 * worse than a failing one. */
	uint64_t deadline = now_ms() + (uint64_t)seconds * 1000;
	while (now_ms() < deadline) {
		struct pollfd pfd = { .fd = wl_display_get_fd(app.display), .events = POLLIN };

		if (wl_display_dispatch_pending(app.display) == -1)
			break;
		if (wl_display_flush(app.display) == -1 && errno != EAGAIN)
			break;
		if (poll(&pfd, 1, 200) > 0 && wl_display_dispatch(app.display) == -1)
			break;
	}

	printf("DMABUF_CLIENT frames %d\n", app.frames);
	wl_display_disconnect(app.display);
	return app.frames > 0 ? 0 : 6;
}
