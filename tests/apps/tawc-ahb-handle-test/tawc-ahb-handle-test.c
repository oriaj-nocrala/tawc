/*
 * Where in an AHardwareBuffer's native_handle_t is the backing dmabuf?
 *
 * compositor/src/ahb_export.rs takes data[0] and comments that "other fds are
 * gralloc bookkeeping, not memory". tests/apps/tawc-dmabuf-test showed that is
 * false for buffers from hybris_gralloc_allocate on this device's MediaTek
 * gralloc -- data[0] is an anon_inode metadata fd and the pixels are in
 * data[1]. This checks the same thing for the API ahb_export.rs actually sees,
 * AHardwareBuffer_allocate/_getNativeHandle, across the formats gfxstream's
 * export_blob path can produce (BLOB for host-visible memory, RGBA for
 * graphics buffers).
 *
 * libnativewindow.so is bionic-only, so it is loaded through libhybris-common's
 * hybris_dlopen, the same way tawc-dri-test does.
 *
 * Built by tests/apps/Makefile.
 *
 * Exit codes:
 *   0  ran (read the report)
 *   1  could not load libnativewindow / resolve AHardwareBuffer_*
 *   2  every allocation failed
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <dlfcn.h>

#define AHB_FORMAT_R8G8B8A8_UNORM 1
#define AHB_FORMAT_BLOB           0x21

#define AHB_USAGE_CPU_READ_OFTEN    0x3ULL
#define AHB_USAGE_CPU_WRITE_OFTEN   0x30ULL
#define AHB_USAGE_GPU_SAMPLED_IMAGE 0x100ULL
#define AHB_USAGE_GPU_COLOR_OUTPUT  0x200ULL

struct ahb_desc {
	uint32_t width, height, layers, format;
	uint64_t usage;
	uint32_t stride, rfu0;
	uint64_t rfu1;
};

struct native_handle {
	int version;
	int numFds;
	int numInts;
	int data[];
};

struct AHardwareBuffer;

typedef int  (*pfn_alloc_t)(const struct ahb_desc *, struct AHardwareBuffer **);
typedef void (*pfn_release_t)(struct AHardwareBuffer *);
typedef const struct native_handle *
             (*pfn_get_handle_t)(const struct AHardwareBuffer *);

static pfn_alloc_t      p_alloc;
static pfn_release_t    p_release;
static pfn_get_handle_t p_get_handle;

extern void *hybris_dlopen(const char *filename, int flag);
extern void *hybris_dlsym(void *handle, const char *symbol);

static int load_libnativewindow(void)
{
	void *lib = hybris_dlopen("libnativewindow.so", RTLD_NOW);

	if (lib == NULL) {
		fprintf(stderr, "hybris_dlopen(libnativewindow.so) failed\n");
		return -1;
	}
	p_alloc      = (pfn_alloc_t)      hybris_dlsym(lib, "AHardwareBuffer_allocate");
	p_release    = (pfn_release_t)    hybris_dlsym(lib, "AHardwareBuffer_release");
	p_get_handle = (pfn_get_handle_t) hybris_dlsym(lib, "AHardwareBuffer_getNativeHandle");
	if (p_alloc == NULL || p_release == NULL || p_get_handle == NULL) {
		fprintf(stderr, "hybris_dlsym AHardwareBuffer_* failed\n");
		return -1;
	}
	return 0;
}

/* A dmabuf shows as anon_inode:dmabuf or /dmabuf:<name> and reports a size
 * through lseek; gralloc's metadata fds do neither. */
static int describe_fd(int fd, int index)
{
	char link[256], proc[64];
	ssize_t n;
	off_t size;
	int is_dmabuf;

	snprintf(proc, sizeof(proc), "/proc/self/fd/%d", fd);
	n = readlink(proc, link, sizeof(link) - 1);
	link[n > 0 ? n : 0] = '\0';
	size = lseek(fd, 0, SEEK_END);
	is_dmabuf = n > 0 && strstr(link, "dmabuf") != NULL;

	printf("      data[%d] fd=%-3d %-46s size=%-8lld %s\n", index, fd,
	       n > 0 ? link : "(unreadable)", (long long)size,
	       is_dmabuf ? "<= DMABUF" : "");
	return is_dmabuf;
}

static int probe(const char *label, uint32_t w, uint32_t h,
                 uint32_t format, uint64_t usage)
{
	struct AHardwareBuffer *ahb = NULL;
	const struct native_handle *nh;
	struct ahb_desc desc;
	int i, first_dmabuf = -1;

	memset(&desc, 0, sizeof(desc));
	desc.width = w;
	desc.height = h;
	desc.layers = 1;
	desc.format = format;
	desc.usage = usage;

	printf("  %s (format 0x%x usage 0x%llx)\n", label, format,
	       (unsigned long long)usage);
	if (p_alloc(&desc, &ahb) != 0 || ahb == NULL) {
		printf("      allocation FAILED\n");
		return -2;
	}
	nh = p_get_handle(ahb);
	if (nh == NULL) {
		printf("      getNativeHandle returned NULL\n");
		p_release(ahb);
		return -2;
	}

	printf("      numFds=%d numInts=%d\n", nh->numFds, nh->numInts);
	for (i = 0; i < nh->numFds; i++) {
		if (describe_fd(nh->data[i], i) && first_dmabuf < 0)
			first_dmabuf = i;
	}
	if (first_dmabuf < 0)
		printf("      -> no fd looks like a dmabuf\n");
	else
		printf("      -> backing dmabuf is data[%d]%s\n", first_dmabuf,
		       first_dmabuf == 0 ? "" : "   *** ahb_export.rs takes data[0] ***");

	p_release(ahb);
	return first_dmabuf;
}

int main(void)
{
	int blob, rgba, rgba_cpu, ok = 0;

	setvbuf(stdout, NULL, _IOLBF, 0);

	if (load_libnativewindow() != 0)
		return 1;

	printf("== AHardwareBuffer native_handle layout ==\n");

	/* The shape gfxstream's export_blob produces for host-visible memory --
	 * the only caller of ahb_export.rs. */
	blob = probe("BLOB, host-visible", 1 << 20, 1, AHB_FORMAT_BLOB,
	             AHB_USAGE_CPU_READ_OFTEN | AHB_USAGE_CPU_WRITE_OFTEN);
	/* And an ordinary graphics buffer, for comparison with tawc-dmabuf-test. */
	rgba = probe("RGBA8888, GPU only", 64, 64, AHB_FORMAT_R8G8B8A8_UNORM,
	             AHB_USAGE_GPU_SAMPLED_IMAGE | AHB_USAGE_GPU_COLOR_OUTPUT);
	rgba_cpu = probe("RGBA8888, GPU + CPU", 64, 64, AHB_FORMAT_R8G8B8A8_UNORM,
	                 AHB_USAGE_GPU_SAMPLED_IMAGE | AHB_USAGE_GPU_COLOR_OUTPUT |
	                 AHB_USAGE_CPU_READ_OFTEN | AHB_USAGE_CPU_WRITE_OFTEN);

	if (blob == -2 && rgba == -2 && rgba_cpu == -2)
		return 2;

	printf("\nRESULT:\n");
	if (blob >= 0) {
		printf("  ahb_export.rs (BLOB path) is %s: dmabuf at data[%d]\n",
		       blob == 0 ? "CORRECT" : "WRONG on this device", blob);
		ok = blob == 0;
	} else {
		printf("  BLOB allocation unavailable -- ahb_export.rs unverified\n");
	}
	if (rgba >= 0 && rgba != 0)
		printf("  note: graphics buffers put the dmabuf at data[%d], not data[0]\n", rgba);

	return ok ? 0 : 0;
}
