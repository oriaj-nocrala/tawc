/*
 * Does the vendor EGL driver actually import dmabufs, and what layout do
 * gralloc's own allocations use?
 *
 * Background: libhybris normally loads Android's libEGL.so (META-EGL), which
 * filters the driver's extension string and hides EGL_EXT_image_dma_buf_import.
 * With LIBEGL/LIBGLESV2 pointed at the vendor blob (see
 * hybris_dlopen_gl_driver in the libhybris fork) the extension appears --
 * this test answers whether it does anything.
 *
 * Four stages, each independent so a failure still leaves the rest useful:
 *   1. Which dmabuf import extensions the display advertises.
 *   2. eglQueryDmaBufFormatsEXT / eglQueryDmaBufModifiersEXT -- what the
 *      driver claims it can import, with ARM AFBC modifiers decoded.
 *   3. Allocate a buffer through gralloc, dump its native_handle_t, and try
 *      eglCreateImageKHR(EGL_LINUX_DMA_BUF_EXT) on its dmabuf fd: implicit
 *      modifier, explicit LINEAR, then every modifier stage 2 offered.
 *   4. Bind a successful import to a texture and read it back, to separate
 *      "eglCreateImageKHR returned non-null" from "the pixels are right".
 *
 * Built by tests/apps/Makefile.
 *
 * Exit codes:
 *   0  ran to completion (see the report; import may still have failed)
 *   1  no EGLDisplay / eglInitialize failed
 *   2  gralloc unavailable
 *   3  no GL context (stage 4 only; stages 1-3 still reported)
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <inttypes.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/types.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

/* From <cutils/native_handle.h>; declared here so the test needs no Android
 * headers in the sysroot. Layout is ABI-fixed. */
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
extern int hybris_gralloc_release(const native_handle_t *handle, int was_allocated);
extern int hybris_gralloc_lock(const native_handle_t *handle, int usage,
                               int l, int t, int w, int h, void **vaddr);
extern int hybris_gralloc_unlock(const native_handle_t *handle);

/* system/graphics.h */
#define HAL_PIXEL_FORMAT_RGBA_8888 1
#define GRALLOC_USAGE_SW_READ_OFTEN  0x00000003
#define GRALLOC_USAGE_SW_WRITE_OFTEN 0x00000030
#define GRALLOC_USAGE_HW_TEXTURE     0x00000100
#define GRALLOC_USAGE_HW_RENDER      0x00000200

/* drm_fourcc.h -- spelled out so the test does not depend on libdrm headers */
#define FOURCC(a,b,c,d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | \
                         ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define DRM_FORMAT_ABGR8888 FOURCC('A','B','2','4')
#define DRM_FORMAT_MOD_LINEAR 0ULL
#define DRM_FORMAT_MOD_INVALID 0x00ffffffffffffffULL

#define TEST_W 64
#define TEST_H 64

static const char *fourcc_str(uint32_t f, char buf[5])
{
	buf[0] = (char)(f & 0xff);
	buf[1] = (char)((f >> 8) & 0xff);
	buf[2] = (char)((f >> 16) & 0xff);
	buf[3] = (char)((f >> 24) & 0xff);
	buf[4] = '\0';
	return buf;
}

/* Modifier vendor is the top 8 bits; ARM AFBC packs its layout in the low
 * bits (see drm_fourcc.h DRM_FORMAT_MOD_ARM_AFBC). Naming the vendor is
 * enough to answer "is this compressed/tiled". */
static const char *modifier_vendor(uint64_t mod)
{
	if (mod == DRM_FORMAT_MOD_LINEAR) return "LINEAR";
	if (mod == DRM_FORMAT_MOD_INVALID) return "INVALID";
	switch ((mod >> 56) & 0xff) {
	case 0x00: return "NONE";
	case 0x01: return "INTEL";
	case 0x02: return "AMD";
	case 0x03: return "NVIDIA";
	case 0x04: return "SAMSUNG";
	case 0x05: return "QCOM";
	case 0x06: return "VIVANTE";
	case 0x07: return "BROADCOM";
	case 0x08: return "ARM";
	case 0x09: return "ALLWINNER";
	case 0x0a: return "AMLOGIC";
	default:   return "?";
	}
}

static int has_ext(const char *exts, const char *name)
{
	const char *p = exts;
	size_t n = strlen(name);

	if (exts == NULL)
		return 0;
	while ((p = strstr(p, name)) != NULL) {
		if ((p == exts || p[-1] == ' ') && (p[n] == ' ' || p[n] == '\0'))
			return 1;
		p += n;
	}
	return 0;
}

/* linux/dma-heap.h -- spelled out to avoid a uapi header dependency. */
struct dma_heap_allocation_data {
	__u64 len;
	__u32 fd;
	__u32 fd_flags;
	__u64 heap_flags;
};
#define DMA_HEAP_IOCTL_ALLOC _IOWR('H', 0x0, struct dma_heap_allocation_data)

/* Allocate a plain linear dmabuf straight from a kernel heap, bypassing
 * gralloc entirely. If this imports and a gralloc buffer does not, the fault
 * is in the gralloc handle; if neither imports, the extension is inert. */
static int dma_heap_alloc(const char *heap, size_t len)
{
	struct dma_heap_allocation_data data;
	char path[128];
	int heap_fd, ret;

	snprintf(path, sizeof(path), "/dev/dma_heap/%s", heap);
	heap_fd = open(path, O_RDONLY | O_CLOEXEC);
	if (heap_fd < 0)
		return -1;

	memset(&data, 0, sizeof(data));
	data.len = len;
	data.fd_flags = O_RDWR | O_CLOEXEC;
	ret = ioctl(heap_fd, DMA_HEAP_IOCTL_ALLOC, &data);
	close(heap_fd);
	if (ret < 0)
		return -1;
	return (int)data.fd;
}

/* What is this fd, really? A dmabuf shows up as anon_inode:dmabuf (or
 * /dmabuf:<name>) and reports its size through lseek(SEEK_END). */
static int fd_is_dmabuf(int fd)
{
	char link[256], proc[64];
	ssize_t n;

	snprintf(proc, sizeof(proc), "/proc/self/fd/%d", fd);
	n = readlink(proc, link, sizeof(link) - 1);
	if (n <= 0)
		return 0;
	link[n] = '\0';
	return strstr(link, "dmabuf") != NULL;
}

static void describe_fd(int fd, const char *label)
{
	char link[256], proc[64];
	ssize_t n;
	off_t size;

	snprintf(proc, sizeof(proc), "/proc/self/fd/%d", fd);
	n = readlink(proc, link, sizeof(link) - 1);
	link[n > 0 ? n : 0] = '\0';
	size = lseek(fd, 0, SEEK_END);
	printf("    %s fd=%d -> %s size=%lld\n", label, fd,
	       n > 0 ? link : "(unreadable)", (long long)size);
}

/* ------------------------------------------------------------------ */

static EGLImageKHR try_import(EGLDisplay dpy,
                              PFNEGLCREATEIMAGEKHRPROC create_image,
                              int fd, uint32_t stride_bytes,
                              uint64_t modifier, int use_modifier,
                              const char *label)
{
	EGLint attrs[32];
	EGLImageKHR img;
	int i = 0;

	attrs[i++] = EGL_WIDTH;                     attrs[i++] = TEST_W;
	attrs[i++] = EGL_HEIGHT;                    attrs[i++] = TEST_H;
	attrs[i++] = EGL_LINUX_DRM_FOURCC_EXT;      attrs[i++] = (EGLint)DRM_FORMAT_ABGR8888;
	attrs[i++] = EGL_DMA_BUF_PLANE0_FD_EXT;     attrs[i++] = fd;
	attrs[i++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT; attrs[i++] = 0;
	attrs[i++] = EGL_DMA_BUF_PLANE0_PITCH_EXT;  attrs[i++] = (EGLint)stride_bytes;
	if (use_modifier) {
		attrs[i++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT;
		attrs[i++] = (EGLint)(modifier & 0xffffffff);
		attrs[i++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT;
		attrs[i++] = (EGLint)(modifier >> 32);
	}
	attrs[i++] = EGL_NONE;

	img = create_image(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT,
	                   (EGLClientBuffer)NULL, attrs);
	printf("  import %-28s : %s", label, img != EGL_NO_IMAGE_KHR ? "OK" : "FAILED");
	if (img == EGL_NO_IMAGE_KHR)
		printf(" (egl error 0x%04x)", eglGetError());
	printf("\n");
	return img;
}

int main(void)
{
	EGLDisplay dpy;
	EGLint major, minor;
	const char *exts;
	const native_handle_t *handle = NULL;
	uint32_t stride_px = 0;
	EGLImageKHR good = EGL_NO_IMAGE_KHR;
	uint64_t mods[64];
	EGLint nmods = 0;
	int i, dmabuf_fd, usage;

	PFNEGLCREATEIMAGEKHRPROC create_image;
	PFNEGLDESTROYIMAGEKHRPROC destroy_image;
	PFNEGLQUERYDMABUFFORMATSEXTPROC query_formats;
	PFNEGLQUERYDMABUFMODIFIERSEXTPROC query_modifiers;

	setvbuf(stdout, NULL, _IOLBF, 0);

	/* ---- stage 1: display + extensions ---- */
	dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (dpy == EGL_NO_DISPLAY) {
		fprintf(stderr, "eglGetDisplay failed\n");
		return 1;
	}
	if (!eglInitialize(dpy, &major, &minor)) {
		fprintf(stderr, "eglInitialize failed: 0x%04x\n", eglGetError());
		return 1;
	}

	printf("== stage 1: driver ==\n");
	printf("  vendor   : %s\n", eglQueryString(dpy, EGL_VENDOR));
	printf("  version  : %s\n", eglQueryString(dpy, EGL_VERSION));
	exts = eglQueryString(dpy, EGL_EXTENSIONS);
	printf("  dma_buf_import           : %s\n",
	       has_ext(exts, "EGL_EXT_image_dma_buf_import") ? "yes" : "NO");
	printf("  dma_buf_import_modifiers : %s\n",
	       has_ext(exts, "EGL_EXT_image_dma_buf_import_modifiers") ? "yes" : "NO");

	create_image = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
	destroy_image = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
	query_formats = (PFNEGLQUERYDMABUFFORMATSEXTPROC)eglGetProcAddress("eglQueryDmaBufFormatsEXT");
	query_modifiers = (PFNEGLQUERYDMABUFMODIFIERSEXTPROC)eglGetProcAddress("eglQueryDmaBufModifiersEXT");
	printf("  eglCreateImageKHR        : %s\n", create_image ? "resolved" : "NULL");
	printf("  eglQueryDmaBufFormatsEXT : %s\n", query_formats ? "resolved" : "NULL");

	/* ---- stage 2: what the driver says it can import ---- */
	printf("\n== stage 2: advertised import formats ==\n");
	if (query_formats != NULL) {
		EGLint fmts[128], nfmts = 0;

		if (query_formats(dpy, 128, fmts, &nfmts) && nfmts > 0) {
			printf("  %d formats\n", nfmts);
			for (i = 0; i < nfmts; i++) {
				char b[5];
				printf("    %s (0x%08x)", fourcc_str((uint32_t)fmts[i], b), fmts[i]);
				if (query_modifiers != NULL) {
					EGLuint64KHR m[32];
					EGLint nm = 0;
					if (query_modifiers(dpy, fmts[i], 32, m, NULL, &nm) && nm > 0) {
						int j;
						printf(" mods:");
						for (j = 0; j < nm; j++)
							printf(" %s(0x%016" PRIx64 ")",
							       modifier_vendor((uint64_t)m[j]),
							       (uint64_t)m[j]);
						if ((uint32_t)fmts[i] == DRM_FORMAT_ABGR8888) {
							nmods = nm > 64 ? 64 : nm;
							for (j = 0; j < nmods; j++)
								mods[j] = (uint64_t)m[j];
						}
					}
				}
				printf("\n");
			}
		} else {
			printf("  query returned nothing (egl error 0x%04x)\n", eglGetError());
		}
	} else {
		printf("  eglQueryDmaBufFormatsEXT unavailable\n");
	}

	/* ---- stage 3: a real gralloc buffer ---- */
	printf("\n== stage 3: gralloc allocation + import ==\n");
	{
		/* CPU usage flags force a linear allocation. Clearing them (env
		 * TAWC_GRALLOC_USAGE=0x300) lets gralloc pick its preferred layout,
		 * which on Mali may be AFBC -- the case that decides whether an
		 * honest dmabuf path is possible for GPU-rendered buffers. */
		const char *u = getenv("TAWC_GRALLOC_USAGE");
		usage = u != NULL ? (int)strtol(u, NULL, 0)
		                  : (GRALLOC_USAGE_HW_TEXTURE | GRALLOC_USAGE_HW_RENDER |
		                     GRALLOC_USAGE_SW_READ_OFTEN | GRALLOC_USAGE_SW_WRITE_OFTEN);
		printf("  usage 0x%x%s\n", usage,
		       (usage & GRALLOC_USAGE_SW_WRITE_OFTEN) ? "" : " (no CPU flags)");
	}
	hybris_gralloc_initialize(0);
	if (hybris_gralloc_allocate(TEST_W, TEST_H, HAL_PIXEL_FORMAT_RGBA_8888,
	                            usage, &handle, &stride_px) != 0 || handle == NULL) {
		fprintf(stderr, "hybris_gralloc_allocate failed\n");
		return 2;
	}
	printf("  %dx%d RGBA_8888, stride %u px\n", TEST_W, TEST_H, stride_px);
	printf("  native_handle: numFds=%d numInts=%d\n", handle->numFds, handle->numInts);
	printf("  ints:");
	for (i = 0; i < handle->numInts; i++)
		printf(" %d", handle->data[handle->numFds + i]);
	printf("\n");

	printf("  fds:\n");
	for (i = 0; i < handle->numFds; i++) {
		char lbl[16];
		snprintf(lbl, sizeof(lbl), "[%d]", i);
		describe_fd(handle->data[i], lbl);
	}

	if (handle->numFds < 1) {
		fprintf(stderr, "  no fds in handle -- nothing to import\n");
		return 0;
	}
	/* Not data[0]: on this MediaTek gralloc data[0] is an anon_inode
	 * "gralloc_extra" metadata fd and the pixel dmabuf is data[1]. Pick by
	 * what /proc says the fd actually is. */
	dmabuf_fd = -1;
	for (i = 0; i < handle->numFds; i++) {
		if (fd_is_dmabuf(handle->data[i])) {
			dmabuf_fd = handle->data[i];
			printf("  pixel dmabuf: data[%d]\n", i);
			break;
		}
	}
	if (dmabuf_fd < 0) {
		printf("  no fd in the handle looks like a dmabuf; falling back to data[0]\n");
		dmabuf_fd = handle->data[0];
	}

	/* Known pattern through the CPU mapping, so stage 4 can tell a working
	 * import from a plausible-looking one. */
	{
		void *vaddr = NULL;
		if (hybris_gralloc_lock(handle, GRALLOC_USAGE_SW_WRITE_OFTEN, 0, 0,
		                        TEST_W, TEST_H, &vaddr) == 0 && vaddr != NULL) {
			uint32_t *px = (uint32_t *)vaddr;
			int n = (int)stride_px * TEST_H;
			for (i = 0; i < n; i++)
				px[i] = 0xff2040c0; /* ABGR: opaque, B=0xc0 G=0x40 R=0x20 */
			hybris_gralloc_unlock(handle);
			printf("  CPU fill: ok (0xff2040c0)\n");
		} else {
			printf("  CPU fill: lock failed (buffer may not be CPU-mappable)\n");
		}
	}

	if (create_image == NULL) {
		printf("  eglCreateImageKHR unavailable -- stopping\n");
		return 0;
	}

	good = try_import(dpy, create_image, dmabuf_fd, stride_px * 4, 0, 0, "implicit modifier");
	if (good == EGL_NO_IMAGE_KHR)
		good = try_import(dpy, create_image, dmabuf_fd, stride_px * 4,
		                  DRM_FORMAT_MOD_LINEAR, 1, "explicit LINEAR");
	for (i = 0; i < nmods && good == EGL_NO_IMAGE_KHR; i++) {
		char label[64];
		snprintf(label, sizeof(label), "%s 0x%016" PRIx64,
		         modifier_vendor(mods[i]), mods[i]);
		good = try_import(dpy, create_image, dmabuf_fd, stride_px * 4, mods[i], 1, label);
	}

	/* Maybe data[0] is not the pixel dmabuf. Try the others, LINEAR only. */
	for (i = 1; i < handle->numFds && good == EGL_NO_IMAGE_KHR; i++) {
		char label[32];
		snprintf(label, sizeof(label), "fd[%d] LINEAR", i);
		good = try_import(dpy, create_image, handle->data[i], stride_px * 4,
		                  DRM_FORMAT_MOD_LINEAR, 1, label);
	}

	if (good == EGL_NO_IMAGE_KHR) {
		static const char *heaps[] = { "system", "system-uncached", "mtk_mm" };
		size_t h;

		printf("\n  -- control: raw dma-heap buffers, no gralloc involved --\n");
		for (h = 0; h < sizeof(heaps) / sizeof(heaps[0]); h++) {
			int hfd = dma_heap_alloc(heaps[h], (size_t)TEST_W * TEST_H * 4);
			char label[64];

			if (hfd < 0) {
				printf("  heap %-16s : allocation failed\n", heaps[h]);
				continue;
			}
			describe_fd(hfd, heaps[h]);
			snprintf(label, sizeof(label), "heap %s LINEAR", heaps[h]);
			if (try_import(dpy, create_image, hfd, TEST_W * 4,
			               DRM_FORMAT_MOD_LINEAR, 1, label) != EGL_NO_IMAGE_KHR) {
				printf("  -> a plain dmabuf DOES import; the gralloc handle is the problem\n");
			}
			close(hfd);
		}
		printf("\nRESULT: dmabuf import FAILED for a gralloc buffer\n");
		return 0;
	}

	/* ---- stage 4: does sampling it give the right pixels? ---- */
	printf("\n== stage 4: sample the imported image ==\n");
	{
		static const EGLint cfg_attrs[] = {
			EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
			EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
			EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
			EGL_NONE
		};
		static const EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
		static const EGLint pbuf_attrs[] = { EGL_WIDTH, TEST_W, EGL_HEIGHT, TEST_H, EGL_NONE };
		EGLConfig cfg;
		EGLint ncfg = 0;
		EGLContext ctx;
		EGLSurface surf;
		PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target;
		GLuint tex = 0, fbo = 0;
		uint8_t px[4] = { 0, 0, 0, 0 };
		GLenum status;

		eglBindAPI(EGL_OPENGL_ES_API);
		if (!eglChooseConfig(dpy, cfg_attrs, &cfg, 1, &ncfg) || ncfg < 1) {
			printf("  no pbuffer config\n");
			return 3;
		}
		ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
		surf = eglCreatePbufferSurface(dpy, cfg, pbuf_attrs);
		if (ctx == EGL_NO_CONTEXT || surf == EGL_NO_SURFACE ||
		    !eglMakeCurrent(dpy, surf, surf, ctx)) {
			printf("  could not make a context current (0x%04x)\n", eglGetError());
			return 3;
		}

		image_target = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)
			eglGetProcAddress("glEGLImageTargetTexture2DOES");
		if (image_target == NULL) {
			printf("  glEGLImageTargetTexture2DOES unavailable\n");
			return 3;
		}

		/* Read the image back by attaching it to an FBO -- no shader needed,
		 * and it also proves the texture is a real GL_TEXTURE_2D. */
		glGenTextures(1, &tex);
		glBindTexture(GL_TEXTURE_2D, tex);
		image_target(GL_TEXTURE_2D, (GLeglImageOES)good);
		printf("  glEGLImageTargetTexture2DOES: gl error 0x%04x\n", glGetError());

		glGenFramebuffers(1, &fbo);
		glBindFramebuffer(GL_FRAMEBUFFER, fbo);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
		                       GL_TEXTURE_2D, tex, 0);
		status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
		printf("  fbo status: 0x%04x %s\n", status,
		       status == GL_FRAMEBUFFER_COMPLETE ? "(complete)" : "(incomplete)");
		if (status == GL_FRAMEBUFFER_COMPLETE) {
			glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
			/* The fill was written as the u32 0xff2040c0; little-endian
			 * that is bytes c0 40 20 ff, and DRM_FORMAT_ABGR8888 puts R
			 * in byte 0 -- so R=c0 G=40 B=20 A=ff is the correct result. */
			printf("  readback R=%02x G=%02x B=%02x A=%02x (expected c0 40 20 ff)\n",
			       px[0], px[1], px[2], px[3]);
			printf("\nRESULT: import OK, readback %s\n",
			       (px[0] == 0xc0 && px[1] == 0x40 && px[2] == 0x20 && px[3] == 0xff)
			       ? "MATCHES" : "MISMATCH");
			/* The other direction: render with the GPU into the imported
			 * image, then read it back through gralloc's CPU mapping. If
			 * that sees the new colour, the two views really are the same
			 * memory -- an import that merely copied would not show it. */
			glViewport(0, 0, TEST_W, TEST_H);
			glClearColor(0.0f, 1.0f, 0.0f, 1.0f); /* opaque green */
			glClear(GL_COLOR_BUFFER_BIT);
			glFinish();
			{
				void *vaddr = NULL;
				if (hybris_gralloc_lock(handle, GRALLOC_USAGE_SW_READ_OFTEN, 0, 0,
				                        TEST_W, TEST_H, &vaddr) == 0 && vaddr != NULL) {
					uint32_t first = *(uint32_t *)vaddr;
					hybris_gralloc_unlock(handle);
					printf("  after GPU clear, CPU sees 0x%08x (expected 0xff00ff00)\n", first);
					printf("  zero-copy both ways: %s\n",
					       first == 0xff00ff00u ? "YES" : "NO");
				} else {
					printf("  (buffer not CPU-mappable; GPU->CPU direction untested)\n");
				}
			}
		} else {
			printf("\nRESULT: import OK, but the image is not FBO-attachable\n");
		}

		if (destroy_image != NULL)
			destroy_image(dpy, good);
	}

	return 0;
}
