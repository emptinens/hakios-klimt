/*
 * HakiosMali: the requests of the Mali GPU service (drivers/iokit/BoardMali.cpp), shared with the
 * programs that open it. A request is a call of the user client whose selector is the number of
 * the panthor DRM request it stands for (DRM_COMMAND_BASE 0x40 + DRM_PANTHOR_*), with its structure
 * passed in and back (IOConnectCallStructMethod). A buffer's memory is the client memory of the
 * type that is its handle (IOConnectMapMemory64), as BO_MMAP_OFFSET's offset says.
 *
 * v1: one client, one VM (AS1), one group of up to three queues. BO_CREATE, BO_MMAP_OFFSET and
 * VM_CREATE are panthor's structures; VM_BIND, GROUP_CREATE and GROUP_SUBMIT carry their arrays
 * inline instead of as user pointers, and completion is waited for with HAKIOS_MALI_WAIT on a
 * queue's sequence number instead of a syncobj. Both go when Mesa comes.
 */
#ifndef HAKIOS_MALI_UAPI_H
#define HAKIOS_MALI_UAPI_H

#include <stdint.h>

#define HAKIOS_MALI_SERVICE             "HakiosMali"

enum {
	kHakiosMaliGemClose      = 0x09,        /* DRM_IOCTL_GEM_CLOSE */
	kHakiosMaliDevQuery      = 0x40,        /* DRM_PANTHOR_DEV_QUERY (GPU info only) */
	kHakiosMaliVmCreate      = 0x41,
	kHakiosMaliVmDestroy     = 0x42,
	kHakiosMaliVmBind        = 0x43,
	kHakiosMaliBoCreate      = 0x45,
	kHakiosMaliBoMmapOffset  = 0x46,
	kHakiosMaliGroupCreate   = 0x47,
	kHakiosMaliGroupDestroy  = 0x48,
	kHakiosMaliGroupSubmit   = 0x49,
	kHakiosMaliWait          = 0x7f,        /* not panthor's: wait for a queue's sequence number */
};

struct hakios_mali_gpu_info {
	uint32_t gpu_id;
	uint32_t shader_present;
	uint32_t l2_features;
	uint32_t mmu_features;
	uint32_t tiler_present;
	uint32_t as_present;
	uint32_t queues_max;
	uint32_t pad;
};

struct hakios_mali_bo_create {                  /* drm_panthor_bo_create */
	uint64_t size;
	uint32_t flags;
	uint32_t exclusive_vm_id;
	uint32_t handle;
	uint32_t pad;
};

struct hakios_mali_bo_mmap_offset {             /* drm_panthor_bo_mmap_offset */
	uint32_t handle;
	uint32_t pad;
	uint64_t offset;                        /* the client memory type to map: the handle */
};

struct hakios_mali_vm_create {                  /* drm_panthor_vm_create */
	uint32_t flags;
	uint32_t id;
	uint64_t user_va_range;
};

#define HAKIOS_MALI_BIND_READONLY       (1u << 0)
#define HAKIOS_MALI_BIND_NOEXEC         (1u << 1)
#define HAKIOS_MALI_BIND_UNCACHED       (1u << 2)
#define HAKIOS_MALI_BIND_MAP            (0u << 28)
#define HAKIOS_MALI_BIND_UNMAP          (1u << 28)
#define HAKIOS_MALI_BIND_TYPE_MASK      (0xfu << 28)
#define HAKIOS_MALI_BIND_OPS_MAX        8

struct hakios_mali_vm_bind_op {                 /* drm_panthor_vm_bind_op without its syncs */
	uint32_t flags;
	uint32_t bo_handle;
	uint64_t bo_offset;
	uint64_t va;
	uint64_t size;
};

struct hakios_mali_vm_bind {
	uint32_t vm_id;
	uint32_t count;
	struct hakios_mali_vm_bind_op ops[HAKIOS_MALI_BIND_OPS_MAX];
};

struct hakios_mali_group_create {
	uint32_t queue_count;
	uint32_t vm_id;
	uint32_t group_handle;
	uint32_t pad;
};

struct hakios_mali_group_destroy {
	uint32_t group_handle;
	uint32_t pad;
};

struct hakios_mali_group_submit {               /* one drm_panthor_queue_submit */
	uint32_t group_handle;
	uint32_t queue_index;
	uint32_t stream_size;
	uint32_t seq;                           /* out: this submission's sequence number */
	uint64_t stream_addr;
};

struct hakios_mali_wait {
	uint32_t group_handle;
	uint32_t queue_index;
	uint32_t seq;
	uint32_t timeout_ms;
	uint32_t status;                        /* out: 0 done, 1 timed out, 2 fatal */
	uint32_t fatal;                         /* out: CS_FATAL when status is 2 */
};

struct hakios_mali_gem_close {
	uint32_t handle;
	uint32_t pad;
};

#endif
