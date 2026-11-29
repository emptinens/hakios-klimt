/*
 * HakiosMali: the phone's Mali GPU (G925, CSF) for programs to use, as Linux's panthor driver.
 *
 * bsd/dev/board/mali.c boots the GPU and its firmware, runs its self tests and then starts this
 * service (HakiosMaliStart). A program that opens it speaks panthor's DRM interface (HakiosMaliUAPI.h
 * says how a request travels and what differs from Linux). The GPU work itself is mali.c's
 * hakios_mali_* functions; this file keeps the client's buffers and syncobjs and serializes it all.
 *
 * A buffer is pageable memory wired here and mapped write-combined into the client: the GPU is not
 * coherent with this processor's caches, so what the program writes goes to memory, where the GPU
 * reads it. Its pages enter the client's GPU address space with VM_BIND.
 *
 * A syncobj holds a fence (a queue and a sequence number of mali.c's, or "signaled") as its binary
 * payload, and timeline points (value, fence) in submission order. Waits sleep without the lock, on the
 * GPU's job interrupt.
 *
 * v2: one client at a time, one VM (AS1), one group of one to three queues, one tiler heap.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <kern/clock.h>
#include <sys/errno.h>
#include <sys/systm.h>

#include "HakiosMaliUAPI.h"
#include "MiniIOSurface.h"

extern "C" {
int hakios_mali_ready(void);
uint32_t hakios_mali_reg(uint32_t offset);
void hakios_mali_clean(const void *va, size_t len);
int hakios_mali_vm_create(void);
void hakios_mali_vm_destroy(void);
int hakios_mali_vm_map(uint64_t va, uint64_t pa, uint32_t flags);
int hakios_mali_vm_unmap(uint64_t va);
int hakios_mali_vm_flush(uint64_t va, uint64_t size);
int hakios_mali_group_create(unsigned nqueues);
void hakios_mali_group_destroy(void);
int hakios_mali_group_submit(unsigned queue, uint64_t stream_va, uint32_t stream_size, uint32_t *seq_out);
int hakios_mali_seq_done(unsigned queue, uint32_t seq);
uint32_t hakios_mali_queue_fatal(unsigned queue);
void hakios_mali_irq_sleep(uint32_t us);
int hakios_mali_heap_create(uint32_t chunk_size, uint32_t chunks, uint64_t *ctx_va, uint64_t *first_chunk_va);
void hakios_mali_heap_destroy(void);
void HakiosMaliStart(void);
}
extern "C" void flush_dcache64(addr64_t addr, unsigned count, int phys);

#define MALI_BOS                1024u
#define MALI_BO_MAX             (512ull << 20)
#define MALI_PAGE               4096ull
#define MALI_SYNCOBJS           512u
#define MALI_POINTS             16u
#define MALI_ARRAY_MAX          64u     /* elements of one obj_array / handle array taken at a time */
#define MALI_USER_VA_END        (1ull << 47)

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
		IOLog("HakiosMali: service registered (panthor 1.0)\n");
	}
	gpu->release();
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

struct mali_bo {
	IOMemoryDescriptor * memory;            /* an IOBufferMemoryDescriptor, or (surface != NULL) a sub-range of a surface's */
	uint64_t size;
	MiniIOSurface * surface;                /* the IOSurface this buffer is (held), or NULL */
	IOMemoryDescriptor * phys;              /* descriptor whose getPhysicalSegment the GPU mapping uses; NULL means memory */
	uint64_t physOffset;                    /* added to every offset passed to phys (0 for ordinary BOs) */
};

enum { FENCE_NONE = 0, FENCE_PENDING, FENCE_SIGNALED };

struct mali_fence {
	uint8_t state;
	uint8_t queue;
	uint32_t seq;
};

struct mali_syncobj {
	bool used;
	struct mali_fence payload;              /* the binary syncobj's fence (timeline point 0) */
	uint64_t done_value;                    /* timeline: every point up to this is signaled */
	uint32_t npoints;
	uint64_t value[MALI_POINTS];            /* timeline points not yet folded into done_value, in order */
	struct mali_fence fence[MALI_POINTS];
};

class HakiosMaliUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(HakiosMaliUserClient);

	bool                    fOwner;         /* this client holds gMaliOpen */
	bool                    fVm;
	bool                    fGroup;
	uint32_t                fGroupQueues;
	bool                    fHeap;
	struct mali_bo *        fBos;           /* handle n is fBos[n - 1] */
	struct mali_syncobj *   fSyncobjs;      /* handle n is fSyncobjs[n - 1] */
	IOBufferMemoryDescriptor * fFlushId;    /* a page of zeroes: LATEST_FLUSH_ID */

	void releaseAll(void);
	bool fenceDone(struct mali_fence * f);
	void flushSurfaces(void);
	struct mali_syncobj * syncobj(uint32_t handle);
	void timelineFold(struct mali_syncobj * s);
	bool pointFence(struct mali_syncobj * s, uint64_t point, struct mali_fence * out, bool * available);
	void attach(struct mali_syncobj * s, uint64_t point, struct mali_fence f);
	IOReturn waitFences(uint32_t n, const uint32_t * handles, const uint64_t * points, bool all, bool forSubmit,
	    bool available, int64_t timeout_ns, uint32_t * first);
	IOReturn syncOps(const struct drm_panthor_obj_array * a, bool wait, struct mali_fence signal);

	IOReturn devQuery(struct drm_panthor_dev_query * r);
	IOReturn boCreate(struct drm_panthor_bo_create * r);
	IOReturn surfaceBuffer(struct hakios_mali_surface * r);
	IOReturn vmBind(struct drm_panthor_vm_bind * r);
	IOReturn groupCreate(struct drm_panthor_group_create * r);
	IOReturn groupSubmit(struct drm_panthor_group_submit * r);
	IOReturn heapCreate(struct drm_panthor_tiler_heap_create * r);
	IOReturn syncobjRequest(uint32_t selector, void * r);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosMaliUserClient, IOUserClient);

/* An obj_array's elements, each of its stride, into `out` (`size` bytes each, zero-padded) */
static IOReturn
copyArray(const struct drm_panthor_obj_array * a, void * out, size_t size, uint32_t max)
{
	if (a->count > max || (a->count != 0 && (a->stride == 0 || a->array == 0))) {
		return kIOReturnBadArgument;
	}
	bzero(out, size * a->count);
	for (uint32_t i = 0; i < a->count; i++) {
		size_t n = a->stride < size ? a->stride : size;
		if (copyin((user_addr_t) (a->array + (uint64_t) i * a->stride), (uint8_t *) out + i * size, n) != 0) {
			return kIOReturnBadArgument;
		}
	}
	return kIOReturnSuccess;
}

bool
HakiosMaliUserClient::start(IOService * provider)
{
	if (!IOUserClient::start(provider)) {
		return false;
	}
	fBos = IONewZero(struct mali_bo, MALI_BOS);
	fSyncobjs = IONewZero(struct mali_syncobj, MALI_SYNCOBJS);
	fFlushId = IOBufferMemoryDescriptor::inTaskWithOptions(NULL, kIODirectionInOut | kIOMemoryPageable, PAGE_SIZE, PAGE_SIZE);
	if (fBos == NULL || fSyncobjs == NULL || fFlushId == NULL || fFlushId->prepare() != kIOReturnSuccess) {
		return false;
	}
	IOLockLock(gMaliLock);
	if (gMaliOpen) {
		IOLockUnlock(gMaliLock);
		IOLog("HakiosMali: refused a second client\n");
		return false;
	}
	gMaliOpen = true;
	fOwner = true;
	IOLog("mali-bo: CLIENT START this=%p\n", this);
	IOLockUnlock(gMaliLock);
	return true;
}

/* (under gMaliLock) the heap and the group, then the VM (and with it every GPU mapping), then the buffers */
void
HakiosMaliUserClient::releaseAll(void)
{
	IOLog("mali-bo: RELEASEALL this=%p\n", this);
	if (fHeap) {
		hakios_mali_heap_destroy();
		fHeap = false;
	}
	if (fGroup) {
		hakios_mali_group_destroy();
		fGroup = false;
	}
	if (fVm) {
		hakios_mali_vm_destroy();
		fVm = false;
	}
	for (uint32_t i = 0; fBos != NULL && i < MALI_BOS; i++) {
		if (fBos[i].memory != NULL) {
			IOLog("mali-bo: FREEBO this=%p h=%u mem=%p\n", this, i + 1, fBos[i].memory);
			fBos[i].memory->complete();
			fBos[i].memory->release();
			fBos[i].memory = NULL;
			if (fBos[i].surface != NULL) {
				MiniIOSurfaceDrop(fBos[i].surface);
				fBos[i].surface = NULL;
			}
		}
	}
}

IOReturn
HakiosMaliUserClient::clientClose(void)
{
	IOLockLock(gMaliLock);
	if (fOwner) {
		releaseAll();
		gMaliOpen = false;
		fOwner = false;
	}
	IOLockUnlock(gMaliLock);
	terminate();
	return kIOReturnSuccess;
}

void
HakiosMaliUserClient::free(void)
{
	if (fBos != NULL) {
		IODelete(fBos, struct mali_bo, MALI_BOS);
	}
	if (fSyncobjs != NULL) {
		IODelete(fSyncobjs, struct mali_syncobj, MALI_SYNCOBJS);
	}
	if (fFlushId != NULL) {
		fFlushId->complete();
		fFlushId->release();
	}
	IOUserClient::free();
}

IOReturn
HakiosMaliUserClient::clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory)
{
	IOReturn ret = kIOReturnBadArgument;

	IOLockLock(gMaliLock);
	if (fOwner && type == HAKIOS_MALI_FLUSH_ID_TYPE) {
		fFlushId->retain();
		*memory = fFlushId;
		*options = kIOMapReadOnly;
		ret = kIOReturnSuccess;
	} else if (fOwner && type >= 1 && type <= MALI_BOS && fBos[type - 1].memory != NULL) {
		IOLog("mali-bo: MAP type=%u mem=%p len=%llu this=%p\n", type, fBos[type - 1].memory,
		    (unsigned long long) fBos[type - 1].memory->getLength(), this);
		fBos[type - 1].memory->retain();
		*memory = fBos[type - 1].memory;
		*options = 0;
		ret = kIOReturnSuccess;
	}
	IOLockUnlock(gMaliLock);
	return ret;
}

/* * * * * * * * * * * * * * * * fences and syncobjs (under gMaliLock) * * * * * * * * * * * * * * * */

bool
HakiosMaliUserClient::fenceDone(struct mali_fence * f)
{
	if (f->state == FENCE_PENDING && (!fGroup || f->queue >= fGroupQueues || hakios_mali_seq_done(f->queue, f->seq))) {
		f->state = FENCE_SIGNALED;              /* (a fence of a group that is gone is over too) */
	}
	return f->state == FENCE_SIGNALED;
}

/* (under gMaliLock) every IOSurface buffer's cache lines cleaned and invalidated (DC CIVAC by physical address): the
 * GPU is not coherent, and the CPU reads and writes surfaces through cached mappings */
void
HakiosMaliUserClient::flushSurfaces(void)
{
	for (uint32_t i = 0; i < MALI_BOS; i++) {
		struct mali_bo * bo = &fBos[i];
		if (bo->memory == NULL || bo->surface == NULL) {
			continue;
		}
		IOMemoryDescriptor * pmem = bo->phys != NULL ? bo->phys : bo->memory;
		for (uint64_t off = 0; off < bo->size;) {
			IOByteCount len = 0;
			addr64_t pa = pmem->getPhysicalSegment(bo->physOffset + off, &len, kIOMemoryMapperNone);
			if (pa == 0 || len == 0) {
				break;
			}
			if (len > bo->size - off) {
				len = (IOByteCount) (bo->size - off);
			}
			flush_dcache64(pa, (unsigned) len, true);
			off += len;
		}
		{
			IOMemoryMap * m = bo->memory->map(kIOMapAnywhere | kIOMapDefaultCache);
			if (m != NULL) {
				const volatile uint32_t * p = (const volatile uint32_t *) m->getVirtualAddress();
				uint64_t mid = (bo->size / 2) / 4;
				IOLog("mali-bo: SURFACE h=%u words %08x %08x %08x %08x mid %08x len=%llu\n", i + 1, p[0], p[1], p[2], p[3],
				    p[mid], (unsigned long long) m->getLength());
				m->release();
			}
		}
	}
}

struct mali_syncobj *
HakiosMaliUserClient::syncobj(uint32_t handle)
{
	return handle >= 1 && handle <= MALI_SYNCOBJS && fSyncobjs[handle - 1].used ? &fSyncobjs[handle - 1] : NULL;
}

/* fold the leading signaled points into done_value */
void
HakiosMaliUserClient::timelineFold(struct mali_syncobj * s)
{
	uint32_t k = 0;
	while (k < s->npoints && fenceDone(&s->fence[k])) {
		s->done_value = s->value[k];
		k++;
	}
	if (k != 0) {
		memmove(&s->value[0], &s->value[k], (s->npoints - k) * sizeof(s->value[0]));
		memmove(&s->fence[0], &s->fence[k], (s->npoints - k) * sizeof(s->fence[0]));
		s->npoints -= k;
	}
}

/* point 0: the payload. Otherwise the first point at or past `point` (signaled when done_value has it) */
bool
HakiosMaliUserClient::pointFence(struct mali_syncobj * s, uint64_t point, struct mali_fence * out, bool * available)
{
	if (point == 0) {
		*out = s->payload;
		*available = s->payload.state != FENCE_NONE;
		return true;
	}
	timelineFold(s);
	if (s->done_value >= point) {
		out->state = FENCE_SIGNALED;
		*available = true;
		return true;
	}
	for (uint32_t k = 0; k < s->npoints; k++) {
		if (s->value[k] >= point) {
			*out = s->fence[k];
			*available = true;
			return true;
		}
	}
	out->state = FENCE_NONE;
	*available = false;
	return true;
}

void
HakiosMaliUserClient::attach(struct mali_syncobj * s, uint64_t point, struct mali_fence f)
{
	if (point == 0) {
		s->payload = f;
		return;
	}
	timelineFold(s);
	if (s->npoints == MALI_POINTS) {
		/* full: the oldest point's wait is folded in by force (its queue runs in order anyway) */
		s->done_value = s->value[0];
		memmove(&s->value[0], &s->value[1], (MALI_POINTS - 1) * sizeof(s->value[0]));
		memmove(&s->fence[0], &s->fence[1], (MALI_POINTS - 1) * sizeof(s->fence[0]));
		s->npoints--;
	}
	if (f.state == FENCE_SIGNALED && s->npoints == 0) {
		if (point > s->done_value) {
			s->done_value = point;
		}
		return;
	}
	s->value[s->npoints] = point;
	s->fence[s->npoints] = f;
	s->npoints++;
}

/*
 * (called with gMaliLock held; returns with it held) Wait until all (or one) of the fences are signaled,
 * sleeping without the lock. forSubmit: a point with no fence yet is waited for, not refused.
 */
IOReturn
HakiosMaliUserClient::waitFences(uint32_t n, const uint32_t * handles, const uint64_t * points, bool all, bool forSubmit,
    bool available, int64_t timeout_ns, uint32_t * first)
{
	uint64_t deadline;
	clock_interval_to_deadline((uint32_t) (timeout_ns > 0 ? (timeout_ns > 10000000000LL ? 10000000000LL : timeout_ns) / 1000 : 0),
	    NSEC_PER_USEC, &deadline);
	for (;;) {
		uint32_t done = 0;
		int32_t one = -1;
		for (uint32_t i = 0; i < n; i++) {
			struct mali_syncobj * s = syncobj(handles[i]);
			struct mali_fence f;
			bool have = false;
			if (s == NULL) {
				return kIOReturnBadArgument;
			}
			pointFence(s, points ? points[i] : 0, &f, &have);
			if (!have && !forSubmit && !available) {
				return kIOReturnBadArgument;    /* Linux: -EINVAL for a point with no fence */
			}
			if ((available && have) || (!available && have && fenceDone(&f))) {
				done++;
				if (one < 0) {
					one = (int32_t) i;
				}
			}
		}
		if ((all && done == n) || (!all && done > 0)) {
			if (first != NULL) {
				*first = one < 0 ? 0 : (uint32_t) one;
			}
			flushSurfaces();
			return kIOReturnSuccess;
		}
		if (timeout_ns <= 0 || mach_absolute_time() >= deadline) {
			return kIOReturnTimeout;
		}
		IOLockUnlock(gMaliLock);
		hakios_mali_irq_sleep(2000);
		IOLockLock(gMaliLock);
		if (!fOwner) {
			return kIOReturnNotOpen;
		}
	}
}

/* A request's sync ops: its WAITs waited for (the CPU waits: no GPU-side dependency yet), or its SIGNALs given `signal` */
IOReturn
HakiosMaliUserClient::syncOps(const struct drm_panthor_obj_array * a, bool wait, struct mali_fence signal)
{
	struct drm_panthor_sync_op ops[MALI_ARRAY_MAX];
	IOReturn ret = copyArray(a, ops, sizeof(ops[0]), MALI_ARRAY_MAX);
	if (ret != kIOReturnSuccess) {
		return ret;
	}
	for (uint32_t i = 0; i < a->count; i++) {
		bool isSignal = (ops[i].flags & DRM_PANTHOR_SYNC_OP_SIGNAL) != 0;
		bool timeline = (ops[i].flags & DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_MASK) == DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ;
		uint64_t point = timeline ? ops[i].timeline_value : 0;
		if (syncobj(ops[i].handle) == NULL) {
			return kIOReturnBadArgument;
		}
		if (wait && !isSignal) {
			ret = waitFences(1, &ops[i].handle, &point, true, true, false, 10000000000LL, NULL);
			if (ret != kIOReturnSuccess) {
				return ret;
			}
		} else if (!wait && isSignal) {
			attach(syncobj(ops[i].handle), point, signal);
		}
	}
	return kIOReturnSuccess;
}

IOReturn
HakiosMaliUserClient::syncobjRequest(uint32_t selector, void * request)
{
	uint32_t handles[MALI_ARRAY_MAX];
	uint64_t points[MALI_ARRAY_MAX];
	struct mali_fence signaled = { FENCE_SIGNALED, 0, 0 };

	switch (selector) {
	case kDrmSyncobjCreate: {
		struct drm_syncobj_create * r = (struct drm_syncobj_create *) request;
		for (uint32_t i = 0; i < MALI_SYNCOBJS; i++) {
			if (!fSyncobjs[i].used) {
				bzero(&fSyncobjs[i], sizeof(fSyncobjs[i]));
				fSyncobjs[i].used = true;
				if (r->flags & DRM_SYNCOBJ_CREATE_SIGNALED) {
					fSyncobjs[i].payload = signaled;
				}
				r->handle = i + 1;
				return kIOReturnSuccess;
			}
		}
		return kIOReturnNoResources;
	}
	case kDrmSyncobjDestroy: {
		struct mali_syncobj * s = syncobj(((struct drm_syncobj_destroy *) request)->handle);
		if (s == NULL) {
			return kIOReturnBadArgument;
		}
		s->used = false;
		return kIOReturnSuccess;
	}
	case kDrmSyncobjReset:
	case kDrmSyncobjSignal: {
		struct drm_syncobj_array * r = (struct drm_syncobj_array *) request;
		if (r->count_handles > MALI_ARRAY_MAX ||
		    copyin((user_addr_t) r->handles, handles, r->count_handles * sizeof(uint32_t)) != 0) {
			return kIOReturnBadArgument;
		}
		for (uint32_t i = 0; i < r->count_handles; i++) {
			struct mali_syncobj * s = syncobj(handles[i]);
			if (s == NULL) {
				return kIOReturnBadArgument;
			}
			s->payload.state = selector == kDrmSyncobjSignal ? FENCE_SIGNALED : FENCE_NONE;
		}
		return kIOReturnSuccess;
	}
	case kDrmSyncobjTimelineSignal:
	case kDrmSyncobjQuery: {
		struct drm_syncobj_timeline_array * r = (struct drm_syncobj_timeline_array *) request;
		if (r->count_handles > MALI_ARRAY_MAX ||
		    copyin((user_addr_t) r->handles, handles, r->count_handles * sizeof(uint32_t)) != 0 ||
		    copyin((user_addr_t) r->points, points, r->count_handles * sizeof(uint64_t)) != 0) {
			return kIOReturnBadArgument;
		}
		for (uint32_t i = 0; i < r->count_handles; i++) {
			struct mali_syncobj * s = syncobj(handles[i]);
			if (s == NULL) {
				return kIOReturnBadArgument;
			}
			if (selector == kDrmSyncobjTimelineSignal) {
				attach(s, points[i], signaled);
			} else {
				timelineFold(s);
				points[i] = (r->flags & DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED) && s->npoints != 0 ?
				    s->value[s->npoints - 1] : s->done_value;
			}
		}
		if (selector == kDrmSyncobjQuery &&
		    copyout(points, (user_addr_t) r->points, r->count_handles * sizeof(uint64_t)) != 0) {
			return kIOReturnBadArgument;
		}
		return kIOReturnSuccess;
	}
	case kDrmSyncobjTransfer: {
		struct drm_syncobj_transfer * r = (struct drm_syncobj_transfer *) request;
		struct mali_syncobj * src = syncobj(r->src_handle), * dst = syncobj(r->dst_handle);
		struct mali_fence f;
		bool have;
		if (src == NULL || dst == NULL) {
			return kIOReturnBadArgument;
		}
		pointFence(src, r->src_point, &f, &have);
		attach(dst, r->dst_point, have ? f : signaled);
		return kIOReturnSuccess;
	}
	case kDrmSyncobjWait:
	case kDrmSyncobjTimelineWait: {
		bool timeline = selector == kDrmSyncobjTimelineWait;
		struct drm_syncobj_timeline_wait * t = (struct drm_syncobj_timeline_wait *) request;
		struct drm_syncobj_wait * w = (struct drm_syncobj_wait *) request;
		uint64_t handlesPtr = timeline ? t->handles : w->handles;
		uint32_t count = timeline ? t->count_handles : w->count_handles;
		uint32_t flags = timeline ? t->flags : w->flags;
		int64_t timeout = timeline ? t->timeout_nsec : w->timeout_nsec;
		if (count == 0 || count > MALI_ARRAY_MAX ||
		    copyin((user_addr_t) handlesPtr, handles, count * sizeof(uint32_t)) != 0 ||
		    (timeline && copyin((user_addr_t) t->points, points, count * sizeof(uint64_t)) != 0)) {
			return kIOReturnBadArgument;
		}
		uint32_t first = 0;
		IOReturn ret = waitFences(count, handles, timeline ? points : NULL, (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) != 0,
		    (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT) != 0, (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE) != 0,
		    timeout, &first);
		if (timeline) {
			t->first_signaled = first;
		} else {
			w->first_signaled = first;
		}
		return ret;
	}
	default:
		return kIOReturnUnsupported;    /* HANDLE_TO_FD / FD_TO_HANDLE: no file descriptors here */
	}
}

/* * * * * * * * * * * * * * * * * * * panthor's requests (under gMaliLock) * * * * * * * * * * * * * * * * */

IOReturn
HakiosMaliUserClient::devQuery(struct drm_panthor_dev_query * r)
{
	union {
		struct drm_panthor_gpu_info gpu;
		struct drm_panthor_csif_info csif;
	} q;
	size_t size;

	bzero(&q, sizeof(q));
	switch (r->type) {
	case DRM_PANTHOR_DEV_QUERY_GPU_INFO:
		size = sizeof(q.gpu);
		q.gpu.gpu_id = hakios_mali_reg(0x000);
		q.gpu.gpu_rev = q.gpu.gpu_id & 0xffff;
		q.gpu.csf_id = hakios_mali_reg(0x01c);
		q.gpu.l2_features = hakios_mali_reg(0x004);
		q.gpu.tiler_features = hakios_mali_reg(0x00c);
		q.gpu.mem_features = hakios_mali_reg(0x010);
		q.gpu.mmu_features = hakios_mali_reg(0x014);
		q.gpu.thread_features = hakios_mali_reg(0x0ac);
		q.gpu.max_threads = hakios_mali_reg(0x0a0);
		q.gpu.thread_max_workgroup_size = hakios_mali_reg(0x0a4);
		q.gpu.thread_max_barrier_size = hakios_mali_reg(0x0a8);
		q.gpu.coherency_features = hakios_mali_reg(0x300);
		for (uint32_t i = 0; i < 4; i++) {
			q.gpu.texture_features[i] = hakios_mali_reg(0x0b0 + 4 * i);
		}
		q.gpu.as_present = hakios_mali_reg(0x018);
		q.gpu.selected_coherency = DRM_PANTHOR_GPU_COHERENCY_NONE;
		q.gpu.shader_present = hakios_mali_reg(0x100) | ((uint64_t) hakios_mali_reg(0x104) << 32);
		q.gpu.l2_present = hakios_mali_reg(0x120) | ((uint64_t) hakios_mali_reg(0x124) << 32);
		q.gpu.tiler_present = hakios_mali_reg(0x110) | ((uint64_t) hakios_mali_reg(0x114) << 32);
		q.gpu.core_features = hakios_mali_reg(0x008);
		q.gpu.gpu_features = hakios_mali_reg(0x060) | ((uint64_t) hakios_mali_reg(0x064) << 32);
		break;
	case DRM_PANTHOR_DEV_QUERY_CSIF_INFO:
		size = sizeof(q.csif);
		q.csif.csg_slot_count = 1;              /* (v2: one group at a time, in slot 0) */
		q.csif.cs_slot_count = 3;
		q.csif.cs_reg_count = 128;              /* CS_FEATURES 0x7107f: work registers 0x7f + 1 */
		q.csif.scoreboard_slot_count = 16;      /* ... scoreboards 0x10 */
		q.csif.unpreserved_cs_reg_count = 4;    /* r124..r127: the kernel's ring uses them */
		break;
	default:
		return kIOReturnUnsupported;
	}
	if (r->pointer == 0) {
		r->size = (uint32_t) size;
		return kIOReturnSuccess;
	}
	if (copyout(&q, (user_addr_t) r->pointer, r->size < size ? r->size : size) != 0) {
		return kIOReturnBadArgument;
	}
	return kIOReturnSuccess;
}

IOReturn
HakiosMaliUserClient::boCreate(struct drm_panthor_bo_create * r)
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
	fBos[h].surface = NULL;
	fBos[h].phys = NULL;
	fBos[h].physOffset = 0;
	IOLog("mali-bo: CREATE this=%p h=%u mem=%p len=%llu\n", this, h + 1, memory,
	    (unsigned long long) memory->getLength());
	r->size = size;
	r->handle = h + 1;
	return kIOReturnSuccess;
}

/*
 * An IOSurface as a buffer of this client: its pixels, from the page after its shared state on (MiniIOSurface.h), the
 * way BoardGPU.cpp's surfaceBuffer makes them. The surface is held for as long as the buffer is there. A surface that
 * is a buffer of this client already is that buffer again. Asked only to describe (HAKIOS_MALI_DESCRIBE), no buffer is made.
 */
IOReturn
HakiosMaliUserClient::surfaceBuffer(struct hakios_mali_surface * r)
{
	MiniIOSurface * s = MiniIOSurfaceCopy(r->surface);
	IOMemoryDescriptor * memory;
	uint64_t size;
	uint32_t h;

	if (s == NULL) {
		return kIOReturnNotFound;
	}
	if (s->client != NULL) {
		MiniIOSurfaceDrop(s);
		return kIOReturnUnsupported;
	}
	size = round_page_64(s->info.allocSize);
	if (size == 0 || size > MALI_BO_MAX) {
		MiniIOSurfaceDrop(s);
		return kIOReturnNoMemory;
	}
	r->size = size;
	r->offset = s->info.offset;
	r->rowBytes = s->info.bytesPerRow;
	r->width = s->info.width;
	r->height = s->info.height;
	r->pixelFormat = s->info.pixelFormat;
	r->planes = s->info.planeCount;
	if (r->handle == HAKIOS_MALI_DESCRIBE) {
		r->handle = 0;
		MiniIOSurfaceDrop(s);
		return kIOReturnSuccess;
	}
	for (h = 0; h < MALI_BOS; h++) {
		if (fBos[h].memory != NULL && fBos[h].surface == s) {
			r->handle = h + 1;
			MiniIOSurfaceDrop(s);
			return kIOReturnSuccess;
		}
	}
	for (h = 0; h < MALI_BOS && fBos[h].memory != NULL; h++) {
	}
	if (h == MALI_BOS) {
		MiniIOSurfaceDrop(s);
		return kIOReturnNoResources;
	}
	memory = IOSubMemoryDescriptor::withSubRange(s->memory, PAGE_SIZE, size, kIODirectionInOut);
	if (memory == NULL) {
		MiniIOSurfaceDrop(s);
		return kIOReturnNoMemory;
	}
	if (memory->prepare() != kIOReturnSuccess) {
		memory->release();
		MiniIOSurfaceDrop(s);
		return kIOReturnNoMemory;
	}
	fBos[h].memory = memory;
	fBos[h].size = size;
	fBos[h].surface = s;                    /* (the hold is kept until the buffer goes) */
	fBos[h].phys = s->memory;               /* the GPU maps from the parent, at the sub-range's offset */
	fBos[h].physOffset = PAGE_SIZE;
	IOLog("mali-bo: SURFACE this=%p h=%u sid=%u mem=%p len=%llu\n", this, h + 1, r->surface, memory,
	    (unsigned long long) memory->getLength());
	{
		IOByteCount l1 = 0, l2 = 0;
		addr64_t viaSub = memory->getPhysicalSegment(0, &l1, kIOMemoryMapperNone);
		addr64_t viaParent = s->memory->getPhysicalSegment(PAGE_SIZE, &l2, kIOMemoryMapperNone);
		IOLog("mali-bo: SURFACE pa sub=%#llx parent+PAGE=%#llx parent0=%#llx\n", (unsigned long long) viaSub,
		    (unsigned long long) viaParent, (unsigned long long) s->memory->getPhysicalSegment(0, &l2, kIOMemoryMapperNone));
	}
	r->handle = h + 1;
	return kIOReturnSuccess;
}

IOReturn
HakiosMaliUserClient::vmBind(struct drm_panthor_vm_bind * r)
{
	struct drm_panthor_vm_bind_op ops[16];   /* (kernel stack: one bind takes 16 operations at most) */
	struct mali_fence signaled = { FENCE_SIGNALED, 0, 0 };

	if (!fVm || r->vm_id != 1) {
		return kIOReturnBadArgument;
	}
	IOReturn ret = copyArray(&r->ops, ops, sizeof(ops[0]), 16);
	if (ret != kIOReturnSuccess) {
		return ret;
	}
	for (uint32_t i = 0; i < r->ops.count; i++) {
		struct drm_panthor_vm_bind_op * op = &ops[i];
		uint32_t type = op->flags & DRM_PANTHOR_VM_BIND_OP_TYPE_MASK;

		ret = syncOps(&op->syncs, true, signaled);
		if (ret != kIOReturnSuccess) {
			return ret;
		}
		if (type == DRM_PANTHOR_VM_BIND_OP_TYPE_SYNC_ONLY) {
			/* nothing to map */
		} else if ((op->va | op->size | op->bo_offset) & (MALI_PAGE - 1) || op->size == 0 ||
		    op->va + op->size > MALI_USER_VA_END) {
			return kIOReturnBadArgument;
		} else if (type == DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP) {
			for (uint64_t off = 0; off < op->size; off += MALI_PAGE) {
				(void) hakios_mali_vm_unmap(op->va + off);
			}
			(void) hakios_mali_vm_flush(op->va, op->size);
		} else if (type == DRM_PANTHOR_VM_BIND_OP_TYPE_MAP) {
			if (op->bo_handle < 1 || op->bo_handle > MALI_BOS || fBos[op->bo_handle - 1].memory == NULL) {
				return kIOReturnBadArgument;
			}
			struct mali_bo * bo = &fBos[op->bo_handle - 1];
			if (op->bo_offset + op->size > bo->size) {
				return kIOReturnBadArgument;
			}
			IOMemoryDescriptor * pmem = bo->phys != NULL ? bo->phys : bo->memory;
			if (bo->surface != NULL) {
				IOByteCount l0 = 0;
				addr64_t first_pa = pmem->getPhysicalSegment(bo->physOffset + op->bo_offset, &l0, kIOMemoryMapperNone);
				IOLog("mali-bo: BIND surface h=%u va=%#llx size=%#llx first_pa=%#llx\n", op->bo_handle,
				    (unsigned long long) op->va, (unsigned long long) op->size, (unsigned long long) first_pa);
			}
			for (uint64_t off = 0; off < op->size; off += MALI_PAGE) {
				IOByteCount len = 0;
				addr64_t pa = pmem->getPhysicalSegment(bo->physOffset + op->bo_offset + off, &len, kIOMemoryMapperNone);
				uint32_t f = (op->flags & DRM_PANTHOR_VM_BIND_OP_MAP_READONLY ? 1u : 0u) |
				    (op->flags & DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC ? 2u : 0u) |
				    (op->flags & DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED ? 4u : 0u);
				if (pa == 0 || hakios_mali_vm_map(op->va + off, pa & ~(MALI_PAGE - 1), f) != 0) {
					return kIOReturnNoMemory;
				}
			}
			(void) hakios_mali_vm_flush(op->va, op->size);
		} else {
			return kIOReturnUnsupported;
		}
		ret = syncOps(&op->syncs, false, signaled);     /* done synchronously: its signals are signaled */
		if (ret != kIOReturnSuccess) {
			return ret;
		}
	}
	return kIOReturnSuccess;
}

IOReturn
HakiosMaliUserClient::groupCreate(struct drm_panthor_group_create * r)
{
	struct drm_panthor_queue_create qc[3];

	if (!fVm || fGroup || r->vm_id != 1 || r->queues.count == 0 || r->queues.count > 3) {
		return kIOReturnBadArgument;
	}
	IOReturn ret = copyArray(&r->queues, qc, sizeof(qc[0]), 3);
	if (ret != kIOReturnSuccess) {
		return ret;
	}
	if (hakios_mali_group_create(r->queues.count) != 0) {
		return kIOReturnError;
	}
	fGroup = true;
	fGroupQueues = r->queues.count;
	r->group_handle = 1;
	return kIOReturnSuccess;
}

IOReturn
HakiosMaliUserClient::groupSubmit(struct drm_panthor_group_submit * r)
{
	struct drm_panthor_queue_submit qs[8];

	if (!fGroup || r->group_handle != 1) {
		return kIOReturnBadArgument;
	}
	IOReturn ret = copyArray(&r->queue_submits, qs, sizeof(qs[0]), 8);
	if (ret != kIOReturnSuccess) {
		return ret;
	}
	flushSurfaces();
	for (uint32_t i = 0; i < r->queue_submits.count; i++) {
		struct mali_fence none = { FENCE_NONE, 0, 0 };
		if (qs[i].queue_index >= fGroupQueues) {
			return kIOReturnBadArgument;
		}
		ret = syncOps(&qs[i].syncs, true, none);
		if (ret != kIOReturnSuccess) {
			return ret;
		}
		if (!fGroup) {
			return kIOReturnNotOpen;        /* (the group went while the waits slept) */
		}
		uint32_t seq = 0;
		if (hakios_mali_group_submit(qs[i].queue_index, qs[i].stream_addr, qs[i].stream_size, &seq) != 0) {
			return kIOReturnBadArgument;
		}
		struct mali_fence f = { FENCE_PENDING, (uint8_t) qs[i].queue_index, seq };
		ret = syncOps(&qs[i].syncs, false, f);
		if (ret != kIOReturnSuccess) {
			return ret;
		}
	}
	return kIOReturnSuccess;
}

IOReturn
HakiosMaliUserClient::heapCreate(struct drm_panthor_tiler_heap_create * r)
{
	if (!fVm || fHeap || r->vm_id != 1) {
		return kIOReturnBadArgument;
	}
	if (hakios_mali_heap_create(r->chunk_size, r->initial_chunk_count, &r->tiler_heap_ctx_gpu_va,
	    &r->first_heap_chunk_gpu_va) != 0) {
		return kIOReturnNoMemory;
	}
	fHeap = true;
	r->handle = 1;
	return kIOReturnSuccess;
}

IOReturn
HakiosMaliUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	union {
		struct drm_panthor_dev_query devQuery;
		struct drm_panthor_vm_create vmCreate;
		struct drm_panthor_vm_destroy vmDestroy;
		struct drm_panthor_vm_bind vmBind;
		struct drm_panthor_vm_get_state vmState;
		struct drm_panthor_bo_create boCreate;
		struct drm_panthor_bo_mmap_offset mmapOffset;
		struct drm_panthor_group_create groupCreate;
		struct drm_panthor_group_destroy groupDestroy;
		struct drm_panthor_group_submit groupSubmit;
		struct drm_panthor_group_get_state groupState;
		struct drm_panthor_tiler_heap_create heapCreate;
		struct drm_panthor_tiler_heap_destroy heapDestroy;
		struct drm_panthor_bo_set_label label;
		struct drm_gem_close close;
		struct drm_syncobj_create syncCreate;
		struct drm_syncobj_destroy syncDestroy;
		struct drm_syncobj_wait syncWait;
		struct drm_syncobj_timeline_wait syncTimelineWait;
		struct drm_syncobj_array syncArray;
		struct drm_syncobj_timeline_array syncTimelineArray;
		struct drm_syncobj_transfer syncTransfer;
		struct drm_syncobj_handle syncHandle;
		struct hakios_mali_surface surface;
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
	case HAKIOS_MALI_SEL(DRM_PANTHOR_DEV_QUERY):
		ret = devQuery(&r.devQuery);
		break;
	case HAKIOS_MALI_SEL(DRM_PANTHOR_VM_CREATE):
		if (fVm || hakios_mali_vm_create() != 0) {
			ret = kIOReturnBusy;
		} else {
			fVm = true;
			r.vmCreate.id = 1;
		}
		break;
	case HAKIOS_MALI_SEL(DRM_PANTHOR_VM_DESTROY):
		if (r.vmDestroy.id != 1 || !fVm) {
			ret = kIOReturnBadArgument;
		} else if (fGroup || fHeap) {
			ret = kIOReturnBusy;
		} else {
			hakios_mali_vm_destroy();
			fVm = false;
		}
		break;
	case HAKIOS_MALI_SEL(DRM_PANTHOR_VM_BIND):
		ret = vmBind(&r.vmBind);
		break;
	case HAKIOS_MALI_SEL(DRM_PANTHOR_VM_GET_STATE):
		r.vmState.state = DRM_PANTHOR_VM_STATE_USABLE;
		break;
	case HAKIOS_MALI_SEL(DRM_PANTHOR_BO_CREATE):
		ret = boCreate(&r.boCreate);
		break;
	case HAKIOS_MALI_SEL(DRM_PANTHOR_BO_MMAP_OFFSET):
		if (r.mmapOffset.handle < 1 || r.mmapOffset.handle > MALI_BOS || fBos[r.mmapOffset.handle - 1].memory == NULL) {
			ret = kIOReturnBadArgument;
		} else {
			r.mmapOffset.offset = (uint64_t) r.mmapOffset.handle << HAKIOS_MALI_MMAP_TYPE_SHIFT;
		}
		break;
	case HAKIOS_MALI_SEL(DRM_PANTHOR_BO_SET_LABEL):
		break;
	case HAKIOS_MALI_SEL(DRM_PANTHOR_GROUP_CREATE):
		ret = groupCreate(&r.groupCreate);
		break;
	case HAKIOS_MALI_SEL(DRM_PANTHOR_GROUP_DESTROY):
		if (r.groupDestroy.group_handle != 1 || !fGroup) {
			ret = kIOReturnBadArgument;
		} else {
			hakios_mali_group_destroy();
			fGroup = false;
		}
		break;
	case HAKIOS_MALI_SEL(DRM_PANTHOR_GROUP_SUBMIT):
		ret = groupSubmit(&r.groupSubmit);
		break;
	case HAKIOS_MALI_SEL(DRM_PANTHOR_GROUP_GET_STATE):
		if (r.groupState.group_handle != 1 || !fGroup) {
			ret = kIOReturnBadArgument;
		} else {
			r.groupState.state = 0;
			r.groupState.fatal_queues = 0;
			for (uint32_t q = 0; q < fGroupQueues; q++) {
				if (hakios_mali_queue_fatal(q) != 0) {
					r.groupState.state |= DRM_PANTHOR_GROUP_STATE_FATAL_FAULT;
					r.groupState.fatal_queues |= 1u << q;
				}
			}
		}
		break;
	case HAKIOS_MALI_SEL(DRM_PANTHOR_TILER_HEAP_CREATE):
		ret = heapCreate(&r.heapCreate);
		break;
	case HAKIOS_MALI_SEL(DRM_PANTHOR_TILER_HEAP_DESTROY):
		if (r.heapDestroy.handle != 1 || !fHeap) {
			ret = kIOReturnBadArgument;
		} else {
			hakios_mali_heap_destroy();
			fHeap = false;
		}
		break;
	case kDrmGemClose:
		if (r.close.handle < 1 || r.close.handle > MALI_BOS || fBos[r.close.handle - 1].memory == NULL) {
			ret = kIOReturnBadArgument;
		} else {
			/* (the caller unbinds it first; a page still in the GPU's VM would be the caller's own bug) */
			IOLog("mali-bo: CLOSE this=%p h=%u mem=%p len=%llu\n", this, r.close.handle,
			    fBos[r.close.handle - 1].memory,
			    (unsigned long long) fBos[r.close.handle - 1].memory->getLength());
			fBos[r.close.handle - 1].memory->complete();
			fBos[r.close.handle - 1].memory->release();
			fBos[r.close.handle - 1].memory = NULL;
			if (fBos[r.close.handle - 1].surface != NULL) {
				MiniIOSurfaceDrop(fBos[r.close.handle - 1].surface);
				fBos[r.close.handle - 1].surface = NULL;
			}
		}
		break;
	case HAKIOS_MALI_SURFACE:
		ret = surfaceBuffer(&r.surface);
		break;
	case kDrmSyncobjCreate:
	case kDrmSyncobjDestroy:
	case kDrmSyncobjHandleToFd:
	case kDrmSyncobjFdToHandle:
	case kDrmSyncobjWait:
	case kDrmSyncobjReset:
	case kDrmSyncobjSignal:
	case kDrmSyncobjTimelineWait:
	case kDrmSyncobjQuery:
	case kDrmSyncobjTransfer:
	case kDrmSyncobjTimelineSignal:
		ret = syncobjRequest(selector, &r);
		break;
	default:
		ret = kIOReturnUnsupported;
		break;
	}
	IOLockUnlock(gMaliLock);

	if ((ret == kIOReturnSuccess || ret == kIOReturnTimeout) && args->structureOutput != NULL) {
		size_t out = args->structureOutputSize < sizeof(r) ? (size_t) args->structureOutputSize : sizeof(r);
		memcpy(args->structureOutput, &r, out);
	}
	return ret;
}
