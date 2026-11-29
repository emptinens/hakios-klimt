/*
 * HakiosMali: the phone's Mali GPU (G925, CSF) for programs to use.
 *
 * bsd/dev/board/mali.c boots the GPU and its firmware, runs its self tests and then starts this
 * service (HakiosMaliStart). A program that opens it speaks the requests of HakiosMaliUAPI.h:
 * panthor's DRM requests by number, as the user client's selectors. The GPU work itself is done by
 * mali.c's hakios_mali_* functions; this file keeps the client's buffers and serializes it all.
 *
 * A buffer is pageable memory wired here and mapped write-combined into the client (the GPU is not
 * coherent with this processor's caches: what the program writes goes to memory, where the GPU reads
 * it). Its pages enter the client's GPU address space with VM_BIND.
 *
 * v1: one client at a time, one VM, one group. A second client is refused while the first is open.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>

#include "HakiosMaliUAPI.h"

extern "C" {
int hakios_mali_ready(void);
void hakios_mali_clean(const void *va, size_t len);
void hakios_mali_info(uint32_t *gpu_id, uint32_t *shader_present, uint32_t *l2_features, uint32_t *mmu_features,
    uint32_t *tiler_present, uint32_t *as_present);
int hakios_mali_vm_create(void);
void hakios_mali_vm_destroy(void);
int hakios_mali_vm_map(uint64_t va, uint64_t pa, uint32_t flags);
int hakios_mali_vm_unmap(uint64_t va);
int hakios_mali_vm_flush(uint64_t va, uint64_t size);
int hakios_mali_group_create(unsigned nqueues);
void hakios_mali_group_destroy(void);
int hakios_mali_group_submit(unsigned queue, uint64_t stream_va, uint32_t stream_size, uint32_t *seq_out);
int hakios_mali_group_wait(unsigned queue, uint32_t seq, uint32_t timeout_ms, uint32_t *fatal_out);
void HakiosMaliStart(void);
}

#define MALI_BOS                256u
#define MALI_BO_MAX             (256ull << 20)
#define MALI_PAGE               4096ull

static IOLock * gMaliLock;
static bool gMaliOpen;                  /* a client has the GPU (under gMaliLock) */

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class HakiosMali : public IOService
{
	OSDeclareDefaultStructors(HakiosMali);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosMali, IOService);

bool
HakiosMali::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "HakiosMaliUserClient");
	setName(HAKIOS_MALI_SERVICE);
	registerService();
	return true;
}

void
HakiosMaliStart(void)
{
	IOService * provider = IOService::getPlatform();
	HakiosMali * gpu;

	if (gMaliLock == NULL) {
		gMaliLock = IOLockAlloc();
	}
	gpu = OSTypeAlloc(HakiosMali);
	if (gpu == NULL || provider == NULL || !gpu->init() || !gpu->attach(provider)) {
		OSSafeReleaseNULL(gpu);
		IOLog("HakiosMali: cannot create the service\n");
		return;
	}
	if (!gpu->start(provider)) {
		gpu->detach(provider);
		IOLog("HakiosMali: the service did not start\n");
	} else {
		IOLog("HakiosMali: service registered\n");
	}
	gpu->release();
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

struct mali_bo {
	IOBufferMemoryDescriptor * memory;
	uint64_t size;
};

class HakiosMaliUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(HakiosMaliUserClient);

	bool                    fOwner;         /* this client holds gMaliOpen */
	bool                    fVm;
	bool                    fGroup;
	struct mali_bo          fBos[MALI_BOS]; /* handle n is fBos[n - 1] */

	IOReturn boCreate(struct hakios_mali_bo_create * r);
	IOReturn vmBind(struct hakios_mali_vm_bind * r);
	void release_all(void);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosMaliUserClient, IOUserClient);

bool
HakiosMaliUserClient::start(IOService * provider)
{
	if (!IOUserClient::start(provider)) {
		return false;
	}
	bzero(fBos, sizeof(fBos));
	IOLockLock(gMaliLock);
	if (gMaliOpen) {
		IOLockUnlock(gMaliLock);
		IOLog("HakiosMali: refused a second client\n");
		return false;
	}
	gMaliOpen = true;
	fOwner = true;
	IOLockUnlock(gMaliLock);
	return true;
}

/* (under gMaliLock) the group, then the VM (and with it every GPU mapping), then the buffers */
void
HakiosMaliUserClient::release_all(void)
{
	if (fGroup) {
		hakios_mali_group_destroy();
		fGroup = false;
	}
	if (fVm) {
		hakios_mali_vm_destroy();
		fVm = false;
	}
	for (uint32_t i = 0; i < MALI_BOS; i++) {
		if (fBos[i].memory != NULL) {
			fBos[i].memory->complete();
			fBos[i].memory->release();
			fBos[i].memory = NULL;
		}
	}
}

IOReturn
HakiosMaliUserClient::clientClose(void)
{
	IOLockLock(gMaliLock);
	if (fOwner) {
		release_all();
		gMaliOpen = false;
		fOwner = false;
	}
	IOLockUnlock(gMaliLock);
	terminate();
	return kIOReturnSuccess;
}

IOReturn
HakiosMaliUserClient::clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory)
{
	IOReturn ret = kIOReturnBadArgument;

	IOLockLock(gMaliLock);
	if (fOwner && type >= 1 && type <= MALI_BOS && fBos[type - 1].memory != NULL) {
		fBos[type - 1].memory->retain();
		*memory = fBos[type - 1].memory;
		*options = 0;
		ret = kIOReturnSuccess;
	}
	IOLockUnlock(gMaliLock);
	return ret;
}

/* (under gMaliLock) */
IOReturn
HakiosMaliUserClient::boCreate(struct hakios_mali_bo_create * r)
{
	uint64_t size = (r->size + MALI_PAGE - 1) & ~(MALI_PAGE - 1);
	uint32_t h;

	if (size == 0 || size > MALI_BO_MAX) {
		return kIOReturnBadArgument;
	}
	for (h = 0; h < MALI_BOS && fBos[h].memory != NULL; h++) {
	}
	if (h == MALI_BOS) {
		return kIOReturnNoResources;
	}
	IOBufferMemoryDescriptor * memory = IOBufferMemoryDescriptor::inTaskWithOptions(NULL,
	    kIODirectionInOut | kIOMemoryPageable | kIOMapWriteCombineCache, (vm_size_t) round_page_64(size), PAGE_SIZE);
	if (memory == NULL) {
		return kIOReturnNoMemory;
	}
	if (memory->prepare() != kIOReturnSuccess) {
		memory->release();
		return kIOReturnNoMemory;
	}
	/* zeroes, pushed to memory through a passing cached mapping */
	IOMemoryMap * passing = memory->map(kIOMapAnywhere | kIOMapDefaultCache);
	if (passing == NULL) {
		memory->complete();
		memory->release();
		return kIOReturnNoMemory;
	}
	bzero((void *) passing->getVirtualAddress(), (size_t) round_page_64(size));
	hakios_mali_clean((const void *) passing->getVirtualAddress(), (size_t) round_page_64(size));
	passing->release();
	fBos[h].memory = memory;
	fBos[h].size = size;
	r->handle = h + 1;
	return kIOReturnSuccess;
}

/* (under gMaliLock) map or unmap whole 4 KiB pages of buffers in the client's VM */
IOReturn
HakiosMaliUserClient::vmBind(struct hakios_mali_vm_bind * r)
{
	if (!fVm || r->count > HAKIOS_MALI_BIND_OPS_MAX) {
		return kIOReturnBadArgument;
	}
	for (uint32_t i = 0; i < r->count; i++) {
		struct hakios_mali_vm_bind_op * op = &r->ops[i];
		uint32_t type = op->flags & HAKIOS_MALI_BIND_TYPE_MASK;

		if ((op->va | op->size | op->bo_offset) & (MALI_PAGE - 1) || op->size == 0) {
			return kIOReturnBadArgument;
		}
		if (type == HAKIOS_MALI_BIND_UNMAP) {
			for (uint64_t off = 0; off < op->size; off += MALI_PAGE) {
				(void) hakios_mali_vm_unmap(op->va + off);
			}
		} else if (type == HAKIOS_MALI_BIND_MAP) {
			if (op->bo_handle < 1 || op->bo_handle > MALI_BOS || fBos[op->bo_handle - 1].memory == NULL) {
				return kIOReturnBadArgument;
			}
			struct mali_bo * bo = &fBos[op->bo_handle - 1];
			if (op->bo_offset + op->size > bo->size) {
				return kIOReturnBadArgument;
			}
			for (uint64_t off = 0; off < op->size; off += MALI_PAGE) {
				IOByteCount len = 0;
				addr64_t pa = bo->memory->getPhysicalSegment(op->bo_offset + off, &len, kIOMemoryMapperNone);
				if (pa == 0 || hakios_mali_vm_map(op->va + off, pa & ~(MALI_PAGE - 1), op->flags & 7u) != 0) {
					return kIOReturnNoMemory;
				}
			}
		} else {
			return kIOReturnUnsupported;
		}
		(void) hakios_mali_vm_flush(op->va, op->size);
	}
	return kIOReturnSuccess;
}

IOReturn
HakiosMaliUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	union {
		struct hakios_mali_gpu_info info;
		struct hakios_mali_bo_create boCreate;
		struct hakios_mali_bo_mmap_offset mmapOffset;
		struct hakios_mali_vm_create vmCreate;
		struct hakios_mali_vm_bind vmBind;
		struct hakios_mali_group_create groupCreate;
		struct hakios_mali_group_destroy groupDestroy;
		struct hakios_mali_group_submit submit;
		struct hakios_mali_wait wait;
		struct hakios_mali_gem_close close;
	} r;
	size_t size = args->structureInputSize;
	IOReturn ret = kIOReturnSuccess;

	if (args->structureInput == NULL || size > sizeof(r)) {
		return kIOReturnBadArgument;
	}
	if (!hakios_mali_ready()) {
		return kIOReturnNotReady;
	}
	bzero(&r, sizeof(r));
	memcpy(&r, args->structureInput, size);

	IOLockLock(gMaliLock);
	if (!fOwner) {
		IOLockUnlock(gMaliLock);
		return kIOReturnNotOpen;
	}
	switch (selector) {
	case kHakiosMaliDevQuery:
		hakios_mali_info(&r.info.gpu_id, &r.info.shader_present, &r.info.l2_features, &r.info.mmu_features,
		    &r.info.tiler_present, &r.info.as_present);
		r.info.queues_max = 3;
		break;
	case kHakiosMaliBoCreate:
		ret = boCreate(&r.boCreate);
		break;
	case kHakiosMaliBoMmapOffset:
		if (r.mmapOffset.handle < 1 || r.mmapOffset.handle > MALI_BOS || fBos[r.mmapOffset.handle - 1].memory == NULL) {
			ret = kIOReturnBadArgument;
		} else {
			r.mmapOffset.offset = r.mmapOffset.handle;
		}
		break;
	case kHakiosMaliGemClose:
		if (r.close.handle < 1 || r.close.handle > MALI_BOS || fBos[r.close.handle - 1].memory == NULL) {
			ret = kIOReturnBadArgument;
		} else {
			/* (the caller unbinds it first; a page still mapped in the GPU's VM would be the client's own bug) */
			fBos[r.close.handle - 1].memory->complete();
			fBos[r.close.handle - 1].memory->release();
			fBos[r.close.handle - 1].memory = NULL;
		}
		break;
	case kHakiosMaliVmCreate:
		if (fVm || hakios_mali_vm_create() != 0) {
			ret = kIOReturnBusy;
		} else {
			fVm = true;
			r.vmCreate.id = 1;
		}
		break;
	case kHakiosMaliVmDestroy:
		if (fGroup) {
			ret = kIOReturnBusy;
		} else if (fVm) {
			hakios_mali_vm_destroy();
			fVm = false;
		}
		break;
	case kHakiosMaliVmBind:
		ret = vmBind(&r.vmBind);
		break;
	case kHakiosMaliGroupCreate:
		if (!fVm || fGroup || hakios_mali_group_create(r.groupCreate.queue_count) != 0) {
			ret = kIOReturnError;
		} else {
			fGroup = true;
			r.groupCreate.group_handle = 1;
		}
		break;
	case kHakiosMaliGroupDestroy:
		if (fGroup) {
			hakios_mali_group_destroy();
			fGroup = false;
		}
		break;
	case kHakiosMaliGroupSubmit:
		if (!fGroup || hakios_mali_group_submit(r.submit.queue_index, r.submit.stream_addr, r.submit.stream_size,
		    &r.submit.seq) != 0) {
			ret = kIOReturnBadArgument;
		}
		break;
	case kHakiosMaliWait:
		if (!fGroup) {
			ret = kIOReturnNotOpen;
		} else {
			r.wait.status = (uint32_t) hakios_mali_group_wait(r.wait.queue_index, r.wait.seq,
			    r.wait.timeout_ms > 10000 ? 10000 : r.wait.timeout_ms, &r.wait.fatal);
		}
		break;
	default:
		ret = kIOReturnUnsupported;
		break;
	}
	IOLockUnlock(gMaliLock);

	if (ret == kIOReturnSuccess && args->structureOutput != NULL) {
		size_t out = args->structureOutputSize < sizeof(r) ? (size_t) args->structureOutputSize : sizeof(r);
		memcpy(args->structureOutput, &r, out);
	}
	return ret;
}
