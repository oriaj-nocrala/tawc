/*
 * Can the tawc *app* process import a dmabuf?
 *
 * The dmabuf capability recorded in notes/gpu-strategy.md was measured from
 * inside the rootfs, where libhybris can be pointed at the vendor blob. tawc
 * itself is an ordinary Android app running on Android's libEGL.so (META-EGL),
 * the wrapper that filters EGL_EXT_image_dma_buf_import out of the extension
 * string. This probe answers whether that filtering actually blocks anything.
 *
 * Built with the NDK, run through the exec broker so it inherits the app's uid
 * and untrusted_app domain. Note the one thing it does *not* reproduce: a
 * fork-exec'd binary under /data gets linkerconfig's [system] section and its
 * permissive default namespace, while the compositor's own .so lives in the
 * app's classloader namespace, which only links the public.libraries.txt set.
 * Stages 1-5 are namespace-independent (libEGL is public either way); stage 6
 * is not, and says so in its output.
 *
 * Stages, each independent so a failure still leaves the rest useful:
 *   1. Process context, and what Android's libEGL advertises.
 *   2. Whether eglGetProcAddress hands back the dmabuf entry points anyway.
 *   3. AHardwareBuffer_allocate + native_handle_t dump: which fd is the
 *      pixel dmabuf (re-checks compositor/src/ahb_export.rs:106 from the NDK
 *      side rather than through libhybris gralloc).
 *   4. eglCreateImageKHR(EGL_LINUX_DMA_BUF_EXT) on that fd -- the decisive
 *      question for plans/dmabuf-v1-and-nested-kwin.md step 0.
 *   5. Bind the image to a texture and read it back, to separate "returned
 *      non-null" from "the pixels are right".
 *   6. The sphal route: libdl_android.so -> android_get_exported_namespace
 *      -> android_dlopen_ext of the vendor blob.
 *
 * Exit codes:
 *   0  ran to completion (see the report; import may still have failed)
 *   1  no EGLDisplay / eglInitialize failed
 *   2  AHardwareBuffer allocation unavailable
 */

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <limits.h>

#include <android/dlext.h>
#include <android/hardware_buffer.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

/* From <cutils/native_handle.h>, which is not in the NDK. ABI-fixed layout. */
typedef struct native_handle {
	int version;
	int numFds;
	int numInts;
	int data[0];
} native_handle_t;

/* drm_fourcc.h, spelled out so the probe needs no libdrm. */
#define FOURCC(a, b, c, d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | \
                            ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define DRM_FORMAT_ABGR8888 FOURCC('A', 'B', '2', '4')
#define DRM_FORMAT_MOD_INVALID 0x00ffffffffffffffULL
#define DRM_FORMAT_MOD_LINEAR 0ULL

#define W 64
#define H 64

static int step = 0;
#define SAY(...) do { printf("  " __VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)
#define STAGE(n, title) do { printf("\n=== stage %d: %s ===\n", (n), (title)); fflush(stdout); } while (0)
/* Announce before anything that could take the process down with it. */
#define RISKY(what) do { step++; printf("  [try] %s\n", (what)); fflush(stdout); } while (0)

static const char *fd_target(int fd, char *buf, size_t len)
{
	char link[64];
	snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
	ssize_t n = readlink(link, buf, len - 1);
	if (n < 0) {
		snprintf(buf, len, "<readlink failed: %s>", strerror(errno));
		return buf;
	}
	buf[n] = '\0';
	return buf;
}

static void read_file(const char *path, char *buf, size_t len)
{
	buf[0] = '\0';
	int fd = open(path, O_RDONLY);
	if (fd < 0) {
		snprintf(buf, len, "<%s>", strerror(errno));
		return;
	}
	ssize_t n = read(fd, buf, len - 1);
	close(fd);
	if (n < 0) n = 0;
	buf[n] = '\0';
	for (ssize_t i = 0; i < n; i++)
		if (buf[i] == '\n') buf[i] = ' ';
}

static int has_ext(const char *exts, const char *name)
{
	if (!exts) return 0;
	size_t n = strlen(name);
	for (const char *p = exts; (p = strstr(p, name)); p += n) {
		if ((p == exts || p[-1] == ' ') && (p[n] == ' ' || p[n] == '\0'))
			return 1;
	}
	return 0;
}

#define SENDER_FD 3
#define SENDER_PATTERN 0xff2266ccu

/* Send one fd plus the buffer's stride over a unix socket. */
static int send_dmabuf(int sock, int fd, uint32_t stride_px)
{
	struct iovec iov = { .iov_base = &stride_px, .iov_len = sizeof stride_px };
	char cbuf[CMSG_SPACE(sizeof(int))] = { 0 };
	struct msghdr msg = {
		.msg_iov = &iov, .msg_iovlen = 1,
		.msg_control = cbuf, .msg_controllen = sizeof cbuf,
	};
	struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
	cm->cmsg_level = SOL_SOCKET;
	cm->cmsg_type = SCM_RIGHTS;
	cm->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(cm), &fd, sizeof(int));
	return sendmsg(sock, &msg, 0) > 0 ? 0 : -1;
}

static int recv_dmabuf(int sock, uint32_t *stride_px)
{
	*stride_px = 0;
	char cbuf[CMSG_SPACE(sizeof(int))] = { 0 };
	struct iovec iov = { .iov_base = stride_px, .iov_len = sizeof *stride_px };
	struct msghdr msg = {
		.msg_iov = &iov, .msg_iovlen = 1,
		.msg_control = cbuf, .msg_controllen = sizeof cbuf,
	};
	if (recvmsg(sock, &msg, 0) <= 0) return -1;
	for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
		if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
			int fd = -1;
			memcpy(&fd, CMSG_DATA(cm), sizeof(int));
			return fd;
		}
	}
	return -1;
}

/* --sender: stand in for a rootfs Wayland client. Allocate through
 * gralloc, fill it with a known pattern, hand the pixel dmabuf to the
 * parent on SENDER_FD, and exit. A separate exec, not a fork, so this
 * process has its own binder connection to the allocator HAL. */
static int run_sender(void)
{
	AHardwareBuffer_Desc d = {
		.width = W, .height = H, .layers = 1,
		.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM,
		.usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
		         AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN |
		         AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE,
	};
	AHardwareBuffer *b = NULL;
	if (AHardwareBuffer_allocate(&d, &b) != 0 || !b) return 1;
	AHardwareBuffer_Desc gd = { 0 };
	AHardwareBuffer_describe(b, &gd);

	void *vaddr = NULL;
	if (AHardwareBuffer_lock(b, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN,
	                         -1, NULL, &vaddr) == 0 && vaddr) {
		for (uint32_t y = 0; y < H; y++) {
			uint32_t *row = (uint32_t *)((char *)vaddr + (size_t)y * gd.stride * 4);
			for (uint32_t x = 0; x < W; x++) row[x] = SENDER_PATTERN;
		}
		AHardwareBuffer_unlock(b, NULL);
	}

	const native_handle_t *(*gnh)(const AHardwareBuffer *) =
		(const native_handle_t *(*)(const AHardwareBuffer *))
		dlsym(RTLD_DEFAULT, "AHardwareBuffer_getNativeHandle");
	if (!gnh) return 2;
	const native_handle_t *nh = gnh(b);
	if (!nh) return 3;

	int fd = -1;
	char t[256];
	for (int i = 0; i < nh->numFds; i++)
		if (strstr(fd_target(nh->data[i], t, sizeof t), "dmabuf")) { fd = nh->data[i]; break; }
	if (fd < 0) return 4;
	if (send_dmabuf(SENDER_FD, fd, gd.stride) != 0) return 5;
	AHardwareBuffer_release(b);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc > 1 && strcmp(argv[1], "--sender") == 0) return run_sender();

	char buf[512];

	STAGE(1, "process context and what Android's libEGL advertises");
	SAY("uid=%d pid=%d", (int)getuid(), (int)getpid());
	read_file("/proc/self/attr/current", buf, sizeof buf);
	SAY("selinux context: %s", buf);
	ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
	if (n > 0) { buf[n] = '\0'; SAY("exe: %s", buf); }

	EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (dpy == EGL_NO_DISPLAY) { SAY("eglGetDisplay failed"); return 1; }
	EGLint major = 0, minor = 0;
	if (!eglInitialize(dpy, &major, &minor)) {
		SAY("eglInitialize failed: 0x%x", eglGetError());
		return 1;
	}
	SAY("EGL %d.%d  vendor=%s", major, minor, eglQueryString(dpy, EGL_VENDOR));
	SAY("version: %s", eglQueryString(dpy, EGL_VERSION));
	const char *exts = eglQueryString(dpy, EGL_EXTENSIONS);
	SAY("EGL_EXT_image_dma_buf_import           : %s",
	    has_ext(exts, "EGL_EXT_image_dma_buf_import") ? "ADVERTISED" : "filtered out");
	SAY("EGL_EXT_image_dma_buf_import_modifiers : %s",
	    has_ext(exts, "EGL_EXT_image_dma_buf_import_modifiers") ? "ADVERTISED" : "filtered out");
	SAY("EGL_ANDROID_get_native_client_buffer   : %s",
	    has_ext(exts, "EGL_ANDROID_get_native_client_buffer") ? "advertised" : "MISSING");
	SAY("EGL_KHR_image_base                     : %s",
	    has_ext(exts, "EGL_KHR_image_base") ? "advertised" : "MISSING");

	STAGE(2, "does eglGetProcAddress hand the entry points back anyway?");
	struct { const char *name; void *fn; } eps[] = {
		{ "eglCreateImageKHR", NULL },
		{ "eglDestroyImageKHR", NULL },
		{ "glEGLImageTargetTexture2DOES", NULL },
		{ "eglQueryDmaBufFormatsEXT", NULL },
		{ "eglQueryDmaBufModifiersEXT", NULL },
		{ "eglGetNativeClientBufferANDROID", NULL },
	};
	for (size_t i = 0; i < sizeof eps / sizeof eps[0]; i++) {
		eps[i].fn = (void *)eglGetProcAddress(eps[i].name);
		SAY("%-32s : %s", eps[i].name, eps[i].fn ? "resolved" : "NULL");
	}
	PFNEGLCREATEIMAGEKHRPROC create_image = (PFNEGLCREATEIMAGEKHRPROC)eps[0].fn;
	PFNEGLDESTROYIMAGEKHRPROC destroy_image = (PFNEGLDESTROYIMAGEKHRPROC)eps[1].fn;
	PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target_texture =
		(PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eps[2].fn;
	PFNEGLQUERYDMABUFFORMATSEXTPROC query_formats =
		(PFNEGLQUERYDMABUFFORMATSEXTPROC)eps[3].fn;

	if (query_formats) {
		RISKY("eglQueryDmaBufFormatsEXT(dpy, 0, NULL, &count)");
		EGLint count = 0;
		if (query_formats(dpy, 0, NULL, &count)) {
			SAY("driver reports %d importable formats", count);
			if (count > 0 && count < 256) {
				EGLint *fmts = calloc((size_t)count, sizeof *fmts);
				if (query_formats(dpy, count, fmts, &count)) {
					printf("  formats:");
					for (EGLint i = 0; i < count; i++) {
						uint32_t f = (uint32_t)fmts[i];
						printf(" %c%c%c%c", f & 0xff, (f >> 8) & 0xff,
						       (f >> 16) & 0xff, (f >> 24) & 0xff);
					}
					printf("\n"); fflush(stdout);
				}
				free(fmts);
			}
		} else {
			SAY("eglQueryDmaBufFormatsEXT failed: 0x%x", eglGetError());
		}
	}

	/* Step 1 of the plan wants this table taken from the driver, not
	 * hardcoded. Print it for the format tawc would actually advertise. */
	PFNEGLQUERYDMABUFMODIFIERSEXTPROC query_mods =
		(PFNEGLQUERYDMABUFMODIFIERSEXTPROC)eps[4].fn;
	if (query_mods) {
		RISKY("eglQueryDmaBufModifiersEXT(ABGR8888)");
		EGLint nmods = 0;
		if (query_mods(dpy, (EGLint)DRM_FORMAT_ABGR8888, 0, NULL, NULL, &nmods)) {
			SAY("ABGR8888: %d modifiers", nmods);
			if (nmods > 0 && nmods < 128) {
				EGLuint64KHR *mods = calloc((size_t)nmods, sizeof *mods);
				EGLBoolean *ext_only = calloc((size_t)nmods, sizeof *ext_only);
				if (query_mods(dpy, (EGLint)DRM_FORMAT_ABGR8888, nmods, mods,
				               ext_only, &nmods)) {
					for (EGLint i = 0; i < nmods; i++)
						SAY("  0x%016" PRIx64 "%s", (uint64_t)mods[i],
						    ext_only[i] ? "  (external_only)" : "");
				}
				free(mods); free(ext_only);
			}
		} else {
			SAY("eglQueryDmaBufModifiersEXT failed: 0x%x", eglGetError());
		}
	}

	STAGE(3, "AHardwareBuffer_allocate and its native_handle_t");
	AHardwareBuffer_Desc desc = {
		.width = W, .height = H, .layers = 1,
		.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM,
		.usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
		         AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN |
		         AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE,
	};
	AHardwareBuffer *ahb = NULL;
	if (AHardwareBuffer_allocate(&desc, &ahb) != 0 || !ahb) {
		SAY("AHardwareBuffer_allocate failed");
		return 2;
	}
	AHardwareBuffer_Desc got = { 0 };
	AHardwareBuffer_describe(ahb, &got);
	SAY("allocated %ux%u fmt=0x%x stride=%u px", got.width, got.height,
	    got.format, got.stride);

	/* Not NDK-public; the compositor dlsyms it the same way. */
	const native_handle_t *(*get_native_handle)(const AHardwareBuffer *) =
		(const native_handle_t *(*)(const AHardwareBuffer *))
		dlsym(RTLD_DEFAULT, "AHardwareBuffer_getNativeHandle");
	if (!get_native_handle) {
		void *nw = dlopen("libnativewindow.so", RTLD_NOW);
		SAY("dlopen(libnativewindow.so) = %p%s%s", nw,
		    nw ? "" : " -- ", nw ? "" : dlerror());
		if (nw)
			get_native_handle = (const native_handle_t *(*)(const AHardwareBuffer *))
				dlsym(nw, "AHardwareBuffer_getNativeHandle");
	}

	int dmabuf_fd = -1;
	if (!get_native_handle) {
		SAY("AHardwareBuffer_getNativeHandle unavailable: %s", dlerror());
	} else {
		const native_handle_t *nh = get_native_handle(ahb);
		if (!nh) {
			SAY("getNativeHandle returned NULL");
		} else {
			SAY("native_handle_t: numFds=%d numInts=%d", nh->numFds, nh->numInts);
			for (int i = 0; i < nh->numFds; i++) {
				int fd = nh->data[i];
				off_t size = lseek(fd, 0, SEEK_END);
				char target[256];
				SAY("  data[%d] = fd %-3d %-28s size=%s", i, fd,
				    fd_target(fd, target, sizeof target),
				    size < 0 ? "lseek failed" : "");
				if (size >= 0)
					SAY("           %*s%" PRId64 " bytes", 38, "", (int64_t)size);
				/* The pixel buffer is the one gralloc names, not a fixed index. */
				if (dmabuf_fd < 0 && strstr(target, "dmabuf"))
					dmabuf_fd = fd;
			}
			SAY("picked dmabuf fd = %d  (ahb_export.rs would take data[0] = %d)",
			    dmabuf_fd, nh->numFds > 0 ? nh->data[0] : -1);
		}
	}

	STAGE(4, "eglCreateImageKHR(EGL_LINUX_DMA_BUF_EXT) -- the step 0 question");
	EGLImageKHR img = EGL_NO_IMAGE_KHR;
	if (!create_image) {
		SAY("no eglCreateImageKHR; cannot try");
	} else if (dmabuf_fd < 0) {
		SAY("no dmabuf fd; cannot try");
	} else {
		EGLint attrs[] = {
			EGL_WIDTH, W,
			EGL_HEIGHT, H,
			EGL_LINUX_DRM_FOURCC_EXT, (EGLint)DRM_FORMAT_ABGR8888,
			EGL_DMA_BUF_PLANE0_FD_EXT, dmabuf_fd,
			EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
			EGL_DMA_BUF_PLANE0_PITCH_EXT, (EGLint)(got.stride * 4),
			EGL_NONE
		};
		RISKY("eglCreateImageKHR(EGL_LINUX_DMA_BUF_EXT), implicit modifier");
		img = create_image(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT,
		                   (EGLClientBuffer)NULL, attrs);
		if (img == EGL_NO_IMAGE_KHR)
			SAY("IMPORT FAILED: eglGetError = 0x%x", eglGetError());
		else
			SAY("IMPORT SUCCEEDED: EGLImage = %p", img);
	}

	STAGE(5, "bind the image to a texture and read it back");
	if (img == EGL_NO_IMAGE_KHR || !image_target_texture) {
		SAY("skipped (no image or no glEGLImageTargetTexture2DOES)");
	} else {
		EGLint cfg_attrs[] = {
			EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
			EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
			EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
			EGL_NONE
		};
		EGLConfig cfg; EGLint ncfg = 0;
		EGLContext ctx = EGL_NO_CONTEXT;
		EGLSurface surf = EGL_NO_SURFACE;
		if (eglChooseConfig(dpy, cfg_attrs, &cfg, 1, &ncfg) && ncfg > 0) {
			EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
			ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
			EGLint pb_attrs[] = { EGL_WIDTH, W, EGL_HEIGHT, H, EGL_NONE };
			surf = eglCreatePbufferSurface(dpy, cfg, pb_attrs);
		}
		if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, surf, surf, ctx)) {
			SAY("no GL context (0x%x); cannot read back", eglGetError());
		} else {
			/* Write a known pattern through the CPU mapping first. */
			void *vaddr = NULL;
			uint32_t expect = 0xff2266cc; /* ABGR in memory order */
			if (AHardwareBuffer_lock(ahb, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN,
			                         -1, NULL, &vaddr) == 0 && vaddr) {
				for (uint32_t y = 0; y < H; y++) {
					uint32_t *row = (uint32_t *)((char *)vaddr + (size_t)y * got.stride * 4);
					for (uint32_t x = 0; x < W; x++) row[x] = expect;
				}
				AHardwareBuffer_unlock(ahb, NULL);
			} else {
				SAY("AHardwareBuffer_lock failed; pattern not written");
			}

			GLuint tex = 0;
			glGenTextures(1, &tex);
			glBindTexture(GL_TEXTURE_2D, tex);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
			RISKY("glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, img)");
			image_target_texture(GL_TEXTURE_2D, (GLeglImageOES)img);
			GLenum gerr = glGetError();
			SAY("glEGLImageTargetTexture2DOES -> glGetError 0x%x", gerr);

			GLuint fbo = 0;
			glGenFramebuffers(1, &fbo);
			glBindFramebuffer(GL_FRAMEBUFFER, fbo);
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
			                       GL_TEXTURE_2D, tex, 0);
			GLenum fbs = glCheckFramebufferStatus(GL_FRAMEBUFFER);
			SAY("framebuffer status: 0x%x (%s)", fbs,
			    fbs == GL_FRAMEBUFFER_COMPLETE ? "COMPLETE" : "incomplete");
			if (fbs == GL_FRAMEBUFFER_COMPLETE) {
				uint32_t px = 0;
				glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &px);
				SAY("readback = 0x%08x, wrote 0x%08x -> %s", px, expect,
				    px == expect ? "ZERO-COPY MATCH" : "mismatch");
			}
		}
	}
	if (img != EGL_NO_IMAGE_KHR && destroy_image) destroy_image(dpy, img);

	STAGE(6, "the sphal route (NOT faithful here -- see file header)");
	void *dl_android = dlopen("libdl_android.so", RTLD_NOW);
	if (!dl_android) {
		SAY("dlopen(libdl_android.so) failed: %s", dlerror());
	} else {
		SAY("dlopen(libdl_android.so) = %p", dl_android);
		struct android_namespace_t *(*get_ns)(const char *) =
			(struct android_namespace_t *(*)(const char *))
			dlsym(dl_android, "android_get_exported_namespace");
		if (!get_ns) {
			SAY("dlsym(android_get_exported_namespace) failed: %s", dlerror());
		} else {
			struct android_namespace_t *sphal = get_ns("sphal");
			SAY("android_get_exported_namespace(\"sphal\") = %p", (void *)sphal);
			if (sphal) {
				android_dlextinfo info = {
					.flags = ANDROID_DLEXT_USE_NAMESPACE,
					.library_namespace = sphal,
				};
				RISKY("android_dlopen_ext(libGLES_mali.so, sphal)");
				void *blob = android_dlopen_ext("libGLES_mali.so", RTLD_NOW, &info);
				if (!blob) {
					SAY("android_dlopen_ext failed: %s", dlerror());
				} else {
					SAY("blob loaded at %p", blob);
					const char *(*blob_query)(void *, int) =
						(const char *(*)(void *, int))dlsym(blob, "eglQueryString");
					void *(*blob_getdpy)(void *) =
						(void *(*)(void *))dlsym(blob, "eglGetDisplay");
					unsigned (*blob_init)(void *, int *, int *) =
						(unsigned (*)(void *, int *, int *))dlsym(blob, "eglInitialize");
					SAY("blob eglQueryString=%p eglGetDisplay=%p eglInitialize=%p",
					    (void *)blob_query, (void *)blob_getdpy, (void *)blob_init);
					if (blob_query && blob_getdpy && blob_init) {
						RISKY("second EGL stack: blob eglGetDisplay + eglInitialize");
						void *bdpy = blob_getdpy((void *)0);
						int bmaj = 0, bmin = 0;
						if (bdpy && blob_init(bdpy, &bmaj, &bmin)) {
							SAY("blob EGL %d.%d -- coexists with Android's", bmaj, bmin);
							const char *bexts = blob_query(bdpy, EGL_EXTENSIONS);
							SAY("blob EGL_EXT_image_dma_buf_import: %s",
							    has_ext(bexts, "EGL_EXT_image_dma_buf_import")
							        ? "ADVERTISED" : "missing");
						} else {
							SAY("blob eglInitialize failed (dpy=%p)", bdpy);
						}
					}
				}
			}
		}
	}

	STAGE(7, "cross-process import: dmabuf over SCM_RIGHTS, as dmabuf-v1 does");
	{
		/* The sender must be a *fresh* process, not a fork of this one:
		 * gralloc allocates over binder, and binder does not survive fork
		 * once this process has already talked to it. Re-exec instead. */
		int sv[2];
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
			SAY("socketpair failed: %s", strerror(errno));
		} else {
			pid_t pid = fork();
			if (pid == 0) {
				close(sv[0]);
				if (sv[1] != SENDER_FD) {
					dup2(sv[1], SENDER_FD);
					close(sv[1]);
				}
				char self[PATH_MAX];
				ssize_t sn = readlink("/proc/self/exe", self, sizeof self - 1);
				if (sn > 0) {
					self[sn] = '\0';
					execl(self, self, "--sender", (char *)NULL);
				}
				_exit(127);
			}
			close(sv[1]);
			uint32_t stride_px = 0;
			int recv_fd = recv_dmabuf(sv[0], &stride_px);
			close(sv[0]);
			int wstatus = 0;
			waitpid(pid, &wstatus, 0);
			if (recv_fd < 0) {
				if (WIFSIGNALED(wstatus))
					SAY("no fd received; sender died on signal %d", WTERMSIG(wstatus));
				else
					SAY("no fd received; sender exited %d", WEXITSTATUS(wstatus));
			} else {
				char t[256];
				SAY("received fd %d -> %s  (sender stride %u px)", recv_fd,
				    fd_target(recv_fd, t, sizeof t), stride_px);
				if (!create_image) {
					SAY("no eglCreateImageKHR; cannot import");
				} else {
					EGLint attrs[] = {
						EGL_WIDTH, W,
						EGL_HEIGHT, H,
						EGL_LINUX_DRM_FOURCC_EXT, (EGLint)DRM_FORMAT_ABGR8888,
						EGL_DMA_BUF_PLANE0_FD_EXT, recv_fd,
						EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
						EGL_DMA_BUF_PLANE0_PITCH_EXT, (EGLint)(stride_px * 4),
						EGL_NONE
					};
					RISKY("eglCreateImageKHR on a foreign process's dmabuf");
					EGLImageKHR ximg = create_image(dpy, EGL_NO_CONTEXT,
					                                EGL_LINUX_DMA_BUF_EXT,
					                                (EGLClientBuffer)NULL, attrs);
					if (ximg == EGL_NO_IMAGE_KHR) {
						SAY("CROSS-PROCESS IMPORT FAILED: 0x%x", eglGetError());
					} else {
						SAY("CROSS-PROCESS IMPORT SUCCEEDED: %p", ximg);
						if (image_target_texture) {
							GLuint xt = 0;
							glGenTextures(1, &xt);
							glBindTexture(GL_TEXTURE_2D, xt);
							glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
							glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
							RISKY("bind the foreign dmabuf to a texture");
							image_target_texture(GL_TEXTURE_2D, (GLeglImageOES)ximg);
							SAY("glEGLImageTargetTexture2DOES -> glGetError 0x%x",
							    glGetError());
							GLuint xf = 0;
							glGenFramebuffers(1, &xf);
							glBindFramebuffer(GL_FRAMEBUFFER, xf);
							glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
							                       GL_TEXTURE_2D, xt, 0);
							GLenum xs = glCheckFramebufferStatus(GL_FRAMEBUFFER);
							if (xs == GL_FRAMEBUFFER_COMPLETE) {
								uint32_t px = 0;
								glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &px);
								SAY("readback = 0x%08x, sender wrote 0x%08x -> %s",
								    px, SENDER_PATTERN,
								    px == SENDER_PATTERN ? "ZERO-COPY MATCH" : "mismatch");
							} else {
								SAY("framebuffer incomplete: 0x%x", xs);
							}
						}
						if (destroy_image) destroy_image(dpy, ximg);
					}
				}
				close(recv_fd);
			}
		}
	}

	AHardwareBuffer_release(ahb);
	printf("\nprobe finished (%d risky calls survived)\n", step);
	return 0;
}
