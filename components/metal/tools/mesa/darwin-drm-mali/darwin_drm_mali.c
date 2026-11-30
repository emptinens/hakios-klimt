/*
 * libdrm for Mesa's panfrost on Darwin: Linux's DRM requests as calls of the HakiosMali service's user
 * client (drivers/iokit/BoardMali.cpp; HakiosMaliUAPI.h says what differs from Linux).
 *
 * A request's selector is the low byte of its ioctl number and its structure goes in and comes back as
 * it is. A buffer's mmap offset is its handle << 12, the client memory type to map; offsets from
 * DRM_PANTHOR_USER_MMIO_OFFSET up are the LATEST_FLUSH_ID page. The device is a file descriptor that
 * means nothing (/dev/null): there is one GPU and one connection to it in a process.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioccom.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include <IOKit/IOKitLib.h>
#include <mach/mach.h>

#include "xf86drm.h"
#include "drm-uapi/drm.h"
#include "drm-uapi/panthor_drm.h"

#define HAKIOS_MALI_SERVICE             "HakiosMali"
#define HAKIOS_MALI_MMAP_TYPE_SHIFT     12
#define HAKIOS_MALI_FLUSH_ID_TYPE       0x7fffffffu

static io_connect_t connection;
static int connection_fd = -1;
static pthread_mutex_t open_lock = PTHREAD_MUTEX_INITIALIZER;

int
hakios_drm_open(void)
{
	pthread_mutex_lock(&open_lock);
	if (connection_fd < 0) {
		io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(HAKIOS_MALI_SERVICE));
		if (service != IO_OBJECT_NULL) {
			kern_return_t kr = IOServiceOpen(service, mach_task_self(), 0, &connection);
			IOObjectRelease(service);
			if (kr == KERN_SUCCESS) {
				connection_fd = open("/dev/null", O_RDWR);
			} else {
				fprintf(stderr, "darwin-drm-mali: IOServiceOpen: %#x\n", kr);
			}
		} else {
			fprintf(stderr, "darwin-drm-mali: no %s service\n", HAKIOS_MALI_SERVICE);
		}
	}
	int fd = connection_fd >= 0 ? dup(connection_fd) : -1;
	pthread_mutex_unlock(&open_lock);
	return fd;
}

/* Any descriptor dup()ed from ours is the device (Mesa dups the one it was given) */
int
hakios_drm_is_device(int fd)
{
	struct stat a, b;
	return connection_fd >= 0 && fd >= 0 && fstat(fd, &a) == 0 && fstat(connection_fd, &b) == 0 &&
	    a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

static int
call(unsigned selector, void *data, size_t size)
{
	size_t out = size;
	kern_return_t kr = IOConnectCallStructMethod(connection, selector, data, size, data, &out);
	switch (kr) {
	case KERN_SUCCESS:
		return 0;
	case kIOReturnTimeout:
		errno = ETIME;
		break;
	case kIOReturnNoMemory:
	case kIOReturnNoResources:
		errno = ENOMEM;
		break;
	case kIOReturnBusy:
		errno = EBUSY;
		break;
	case kIOReturnUnsupported:
		errno = ENOTSUP;
		break;
	case kIOReturnNotOpen:
	case kIOReturnNotReady:
		errno = ENODEV;
		break;
	default:
		errno = EINVAL;
		break;
	}
	return -1;
}

static int64_t
now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* Linux's syncobj timeouts are absolute CLOCK_MONOTONIC times; the service takes relative ones */
static int64_t
relative(int64_t absolute)
{
	if (absolute <= 0) {
		return 0;
	}
	int64_t left = absolute - now_ns();
	return left < 0 ? 0 : left;
}

int
drmIoctl(int fd, unsigned long request, void *arg)
{
	(void)fd;
	unsigned selector = request & 0xff;
	size_t size = IOCPARM_LEN(request);
	if (selector == 0xc3 && size == sizeof(struct drm_syncobj_wait)) {
		struct drm_syncobj_wait w = *(struct drm_syncobj_wait *)arg;
		w.timeout_nsec = relative(w.timeout_nsec);
		int ret = call(selector, &w, sizeof(w));
		((struct drm_syncobj_wait *)arg)->first_signaled = w.first_signaled;
		return ret;
	}
	if (selector == 0xca && size == sizeof(struct drm_syncobj_timeline_wait)) {
		struct drm_syncobj_timeline_wait w = *(struct drm_syncobj_timeline_wait *)arg;
		w.timeout_nsec = relative(w.timeout_nsec);
		int ret = call(selector, &w, sizeof(w));
		((struct drm_syncobj_timeline_wait *)arg)->first_signaled = w.first_signaled;
		return ret;
	}
	if (selector == (DRM_COMMAND_BASE + DRM_PANTHOR_SET_USER_MMIO_OFFSET)) {
		return 0;                       /* (the offset is fixed: DRM_PANTHOR_USER_MMIO_OFFSET) */
	}
	return call(selector, arg, size);
}

drmVersionPtr
drmGetVersion(int fd)
{
	(void)fd;
	drmVersionPtr v = calloc(1, sizeof(*v));
	if (v == NULL) {
		return NULL;
	}
	v->version_major = 1;           /* panthor 1.0: what the service answers (HakiosMaliUAPI.h) */
	v->version_minor = 0;
	v->name = strdup("panthor");
	v->name_len = 7;
	v->date = strdup("20261129");
	v->date_len = 8;
	v->desc = strdup("HakiosMali");
	v->desc_len = 10;
	return v;
}

void
drmFreeVersion(drmVersionPtr v)
{
	if (v != NULL) {
		free(v->name);
		free(v->date);
		free(v->desc);
		free(v);
	}
}

int
drmGetCap(int fd, uint64_t capability, uint64_t *value)
{
	(void)fd;
	/* the service has binary and timeline syncobjs; no PRIME (no file descriptors) */
	*value = capability == DRM_CAP_SYNCOBJ || capability == DRM_CAP_SYNCOBJ_TIMELINE ? 1 : 0;
	return 0;
}

void hakios_drm_forget_map(uint32_t handle);

int
drmCloseBufferHandle(int fd, uint32_t handle)
{
	hakios_drm_forget_map(handle);
	struct drm_gem_close c = { .handle = handle };
	return drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &c);
}

int
drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd)
{
	(void)fd;
	(void)handle;
	(void)flags;
	*prime_fd = -1;
	errno = ENOTSUP;
	return -1;
}

int
hakios_drm_surface(int fd, struct hakios_drm_surface *surface)
{
	(void)fd;
	surface->handle = 0xffffffffu;
	return call(0x7e, surface, sizeof(*surface));
}

int
drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *handle)
{
	/* On Darwin the "dma-buf fd" Mesa imports is an IOSurface's ID: the kernel makes a BO of that surface */
	(void)fd;
	struct hakios_drm_surface r = { .surface = (uint32_t)prime_fd, .handle = 0 };
	int ret = call(0x7e, &r, sizeof(r));
	if (ret == 0)
		*handle = r.handle;
	else
		*handle = 0;
	return ret;
}

int
drmGetDevice2(int fd, uint32_t flags, drmDevicePtr *device)
{
	(void)fd;
	(void)flags;
	*device = NULL;
	errno = ENOTSUP;
	return -1;
}

void
drmFreeDevice(drmDevicePtr *device)
{
	if (device != NULL) {
		*device = NULL;
	}
}

/* * * * * * * * * * * * * * * * * * * * * * * syncobjs * * * * * * * * * * * * * * * * * * * * * * */

int
drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle)
{
	struct drm_syncobj_create c = { .flags = flags };
	int ret = drmIoctl(fd, DRM_IOCTL_SYNCOBJ_CREATE, &c);
	if (ret == 0) {
		*handle = c.handle;
	}
	return ret;
}

int
drmSyncobjDestroy(int fd, uint32_t handle)
{
	struct drm_syncobj_destroy d = { .handle = handle };
	return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &d);
}

int
drmSyncobjHandleToFD(int fd, uint32_t handle, int *obj_fd)
{
	(void)fd;
	(void)handle;
	*obj_fd = -1;
	errno = ENOTSUP;
	return -1;
}

int
drmSyncobjFDToHandle(int fd, int obj_fd, uint32_t *handle)
{
	(void)fd;
	(void)obj_fd;
	*handle = 0;
	errno = ENOTSUP;
	return -1;
}

/*
 * Sync files, which panfrost makes its fences of: a real descriptor (/dev/null) standing for a snapshot
 * syncobj of the exported one. Nobody tells us when the caller close()s it, so a snapshot is destroyed
 * when its descriptor number is given out again: there are never more of them than descriptors.
 */
#define SYNC_FILES      1024

static uint32_t sync_files[SYNC_FILES];         /* descriptor -> snapshot syncobj handle */
static pthread_mutex_t sync_files_lock = PTHREAD_MUTEX_INITIALIZER;

int
drmSyncobjImportSyncFile(int fd, uint32_t handle, int sync_file_fd)
{
	pthread_mutex_lock(&sync_files_lock);
	uint32_t snapshot = sync_file_fd >= 0 && sync_file_fd < SYNC_FILES ? sync_files[sync_file_fd] : 0;
	int ret = -1;
	if (snapshot != 0) {
		ret = drmSyncobjTransfer(fd, handle, 0, snapshot, 0, 0);
	} else {
		errno = EINVAL;
	}
	pthread_mutex_unlock(&sync_files_lock);
	return ret;
}

int
drmSyncobjExportSyncFile(int fd, uint32_t handle, int *sync_file_fd)
{
	*sync_file_fd = -1;
	int file = open("/dev/null", O_RDONLY);
	if (file < 0 || file >= SYNC_FILES) {
		if (file >= 0) {
			close(file);
		}
		errno = EMFILE;
		return -1;
	}
	pthread_mutex_lock(&sync_files_lock);
	if (sync_files[file] != 0) {
		(void)drmSyncobjDestroy(fd, sync_files[file]);
		sync_files[file] = 0;
	}
	uint32_t snapshot = 0;
	int ret = drmSyncobjCreate(fd, 0, &snapshot);
	if (ret == 0) {
		ret = drmSyncobjTransfer(fd, snapshot, 0, handle, 0, 0);
		if (ret != 0) {
			(void)drmSyncobjDestroy(fd, snapshot);
		}
	}
	if (ret == 0) {
		sync_files[file] = snapshot;
		*sync_file_fd = file;
	} else {
		close(file);
	}
	pthread_mutex_unlock(&sync_files_lock);
	return ret;
}

int
drmSyncobjWait(int fd, uint32_t *handles, unsigned num_handles, int64_t timeout_nsec, unsigned flags,
    uint32_t *first_signaled)
{
	struct drm_syncobj_wait w = { .handles = (uintptr_t)handles, .timeout_nsec = timeout_nsec,
	    .count_handles = num_handles, .flags = flags };
	int ret = drmIoctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &w);
	if (ret == 0 && first_signaled != NULL) {
		*first_signaled = w.first_signaled;
	}
	return ret;
}

int
drmSyncobjReset(int fd, const uint32_t *handles, uint32_t handle_count)
{
	struct drm_syncobj_array a = { .handles = (uintptr_t)handles, .count_handles = handle_count };
	return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_RESET, &a);
}

int
drmSyncobjSignal(int fd, const uint32_t *handles, uint32_t handle_count)
{
	struct drm_syncobj_array a = { .handles = (uintptr_t)handles, .count_handles = handle_count };
	return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_SIGNAL, &a);
}

int
drmSyncobjTimelineSignal(int fd, const uint32_t *handles, uint64_t *points, uint32_t handle_count)
{
	struct drm_syncobj_timeline_array a = { .handles = (uintptr_t)handles, .points = (uintptr_t)points,
	    .count_handles = handle_count };
	return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, &a);
}

int
drmSyncobjTimelineWait(int fd, uint32_t *handles, uint64_t *points, unsigned num_handles, int64_t timeout_nsec,
    unsigned flags, uint32_t *first_signaled)
{
	struct drm_syncobj_timeline_wait w = { .handles = (uintptr_t)handles, .points = (uintptr_t)points,
	    .timeout_nsec = timeout_nsec, .count_handles = num_handles, .flags = flags };
	int ret = drmIoctl(fd, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &w);
	if (ret == 0 && first_signaled != NULL) {
		*first_signaled = w.first_signaled;
	}
	return ret;
}

int
drmSyncobjQuery2(int fd, uint32_t *handles, uint64_t *points, uint32_t handle_count, uint32_t flags)
{
	struct drm_syncobj_timeline_array a = { .handles = (uintptr_t)handles, .points = (uintptr_t)points,
	    .count_handles = handle_count, .flags = flags };
	return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_QUERY, &a);
}

int
drmSyncobjQuery(int fd, uint32_t *handles, uint64_t *points, uint32_t handle_count)
{
	return drmSyncobjQuery2(fd, handles, points, handle_count, 0);
}

int
drmSyncobjTransfer(int fd, uint32_t dst_handle, uint64_t dst_point, uint32_t src_handle, uint64_t src_point,
    uint32_t flags)
{
	struct drm_syncobj_transfer t = { .src_handle = src_handle, .dst_handle = dst_handle, .src_point = src_point,
	    .dst_point = dst_point, .flags = flags };
	return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_TRANSFER, &t);
}

/*
 * panfrost's older (job manager) backend is not built here (it needs eventfd and timerfd, and this GPU
 * is panthor's): the one function the JM job code names, refused.
 */
struct pan_kmod_dev;
struct drm_panfrost_submit;
int panfrost_kmod_submit(struct pan_kmod_dev *dev, struct drm_panfrost_submit *submit);
int
panfrost_kmod_submit(struct pan_kmod_dev *dev, struct drm_panfrost_submit *submit)
{
	(void)dev;
	(void)submit;
	errno = ENOTSUP;
	return -1;
}

/* * * * * * * * * * * * * * * * * * * * * * * mappings * * * * * * * * * * * * * * * * * * * * * * */

/*
 * os_mmap on the device (util/os_mman.h, patched): a buffer's client memory, or the flush-id page.
 * A buffer is mapped once and the mapping is kept for the life of the process: on this IOKit a second
 * IOConnectMapMemory64 of the same type hands back the same address with no pages under it, so repeat
 * maps are served from this cache and unmaps of buffer memory are dropped. The cache is shared by
 * the threads that map and unmap, so it is only touched under map_lock.
 */
#define HAKIOS_MALI_MAP_CACHE 1025
static pthread_mutex_t map_lock = PTHREAD_MUTEX_INITIALIZER;
static mach_vm_address_t mali_map_addr[HAKIOS_MALI_MAP_CACHE];
static mach_vm_size_t mali_map_len[HAKIOS_MALI_MAP_CACHE];
static mach_vm_address_t mali_flush_addr;
static mach_vm_size_t mali_flush_len;

void *
hakios_drm_mmap(int fd, uint64_t offset, size_t size)
{
	(void)fd;
	(void)size;
	uint32_t type = offset >= DRM_PANTHOR_USER_MMIO_OFFSET_32BIT ? HAKIOS_MALI_FLUSH_ID_TYPE :
	    (uint32_t)(offset >> HAKIOS_MALI_MMAP_TYPE_SHIFT);
	int is_flush = type == HAKIOS_MALI_FLUSH_ID_TYPE;
	mach_vm_address_t *cache_addr = NULL;
	mach_vm_size_t *cache_len = NULL;
	if (is_flush) {
		cache_addr = &mali_flush_addr;
		cache_len = &mali_flush_len;
	} else if (type < HAKIOS_MALI_MAP_CACHE) {
		cache_addr = &mali_map_addr[type];
		cache_len = &mali_map_len[type];
	}
	mach_vm_address_t addr = 0;
	pthread_mutex_lock(&map_lock);
	if (cache_addr != NULL && *cache_addr != 0) {
		addr = *cache_addr;
	} else {
		mach_vm_size_t len = 0;
		kern_return_t kr = IOConnectMapMemory64(connection, type, mach_task_self(), &addr, &len, kIOMapAnywhere);
		if (kr != KERN_SUCCESS) {
			pthread_mutex_unlock(&map_lock);
			errno = ENOMEM;
			return MAP_FAILED;
		}
		if (cache_addr != NULL) {
			*cache_addr = addr;
			*cache_len = len;
		}
	}
	pthread_mutex_unlock(&map_lock);
	return (void *)(uintptr_t)addr;
}

int
hakios_drm_munmap(void *addr, size_t size)
{
	mach_vm_address_t a = (mach_vm_address_t)(uintptr_t)addr;
	int cached = 0;
	pthread_mutex_lock(&map_lock);
	if (a != 0 && a == mali_flush_addr) {
		cached = 1;
	}
	for (uint32_t t = 1; t < HAKIOS_MALI_MAP_CACHE && !cached; t++) {
		if (mali_map_addr[t] != 0 && mali_map_addr[t] == a) {
			cached = 1;
		}
	}
	pthread_mutex_unlock(&map_lock);
	if (cached) {
		return 0;
	}
	return munmap(addr, size);
}

void
hakios_drm_forget_map(uint32_t handle)
{
	if (handle == 0 || handle >= HAKIOS_MALI_MAP_CACHE)
		return;
	pthread_mutex_lock(&map_lock);
	if (mali_map_addr[handle] != 0) {
		(void)IOConnectUnmapMemory64(connection, handle, mach_task_self(), mali_map_addr[handle]);
		mali_map_addr[handle] = 0;
		mali_map_len[handle] = 0;
	}
	pthread_mutex_unlock(&map_lock);
}
