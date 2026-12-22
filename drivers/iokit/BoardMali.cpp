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
#include <kern/thread_call.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/systm.h>

#include "HakiosMaliUAPI.h"
#include "MiniIOSurface.h"

extern "C" {
int hakios_mali_ready(void);
uint32_t hakios_mali_reg(uint32_t offset);
void hakios_mali_clean(const void *va, size_t len);
int hakios_mali_client_open(int server);
void hakios_mali_client_close(unsigned c);
int hakios_mali_vm_create(unsigned c);
void hakios_mali_vm_destroy(unsigned c);
int hakios_mali_vm_map(unsigned c, uint64_t va, uint64_t pa, uint32_t flags);
int hakios_mali_vm_map_range(unsigned c, uint64_t va, uint64_t pa, uint64_t size, uint32_t flags);
int hakios_mali_vm_unmap(unsigned c, uint64_t va);
void hakios_mali_vm_unmap_range(unsigned c, uint64_t va, uint64_t size);
int hakios_mali_vm_flush(unsigned c, uint64_t va, uint64_t size);
int hakios_mali_group_create(unsigned c, unsigned nqueues, uint64_t compute_mask, uint64_t fragment_mask,
    uint32_t max_compute, uint32_t max_fragment);
void hakios_mali_group_destroy(unsigned c);
int hakios_mali_group_submit(unsigned c, unsigned queue, uint64_t stream_va, uint32_t stream_size, uint32_t *seq_out);
int hakios_mali_seq_done(unsigned c, unsigned queue, uint32_t seq);
uint32_t hakios_mali_queue_fatal(unsigned c, unsigned queue);
int hakios_mali_irq_sleep(uint32_t us);
int hakios_mali_heap_create(unsigned c, uint32_t chunk_size, uint32_t chunks, uint32_t max_chunks, uint64_t *ctx_va,
    uint64_t *first_chunk_va);
void hakios_mali_heap_destroy(unsigned c);
uint32_t hakios_mali_seq_value(unsigned c, unsigned queue);
void hakios_mali_poll(void);
void hakios_mali_dump(unsigned c, unsigned queue, const char *why);
void hakios_mali_hang(unsigned c);
int hakios_mali_hung(unsigned c);
int hakios_mali_waits_turn(unsigned c);
void hakios_mali_sched_say(void);
uint64_t hakios_mali_cycles(void);
bool hakios_mali_dvfs_tick(uint32_t util_pct, uint32_t longest_us, bool woken);
void loader_log_line(const char * line);
void HakiosMaliStart(void);
}

#define MALI_BOS                4096u
#define MALI_BO_MAX             (512ull << 20)
#define MALI_PAGE               4096ull
#define MALI_SYNCOBJS           1024u
#define MALI_POINTS             256u            /* more than the jobs in flight (groupSubmit: 200) */
#define MALI_ARRAY_MAX          64u     /* elements of one obj_array / handle array taken at a time */
#define MALI_USER_VA_END        (1ull << 47)
#define MALI_CLIENT_SLOTS       24u     /* = MALI_CLIENTS in mali.c, whose scheduler gives their groups the hardware's seven slots by turns */
#define MALI_SHOWN_WAIT_MS      16u     /* longest a submission waits if the display is copying its surface */
#define MALI_DVFS_PERIOD_MS     100u
#define MALI_DVFS_WOKEN_MS      30u     /* ... and the look after the one a frame asked for */

static IOLock * gMaliLock;              /* every client's state and every call into mali.c (one lock: the calls never overlap) */
static uint32_t gMaliGen[MALI_CLIENT_SLOTS];
static thread_call_t gDvfsCall;
static uint64_t gDvfsLastWall;
static uint64_t gDvfsLastGpuTicks;
static bool gDvfsFloor;                 /* the clock is at its idle floor: the next submission asks for a look at once */
static bool gDvfsWoken;                 /* ... and did */

/*
 * HakiosMali: stat (under gMaliLock): what the GPU's side did since the last line. Every MALI_STAT_PERIOD while there are
 * submissions, at most MALI_STAT_LINES lines. gpu_us: from a submission to a queue that was idle, to the completion of the
 * last one submitted to it, as seen by a wait (best-effort: a completion nobody waited for is seen late, or not).
 */
#define MALI_STAT_LINES         24u
#define MALI_STAT_PERIOD        (5ull * NSEC_PER_SEC)
#define MALI_STAT_QUEUES        3u
#define MALI_STAT_SHADER_READY  0x140u          /* SHADER_READY_LO */
static struct {
	uint32_t submits, cleans, waits;
	uint64_t submitTicks, cleanTicks, cleanBytes, waitTicks, gpuTicks;
	uint32_t shaders;                       /* SHADER_READY, ORed while jobs were pending */
	uint64_t since;                         /* when the period's first submission was made (0: none yet) */
	uint32_t lines;
	bool busy[MALI_CLIENT_SLOTS][MALI_STAT_QUEUES];         /* per client's queue */
	uint64_t busySince[MALI_CLIENT_SLOTS][MALI_STAT_QUEUES];
	uint32_t busyLast[MALI_CLIENT_SLOTS][MALI_STAT_QUEUES]; /* the last sequence number submitted while busy */
	uint64_t cycles, cyclesUs;              /* the GPU's cycle counter and the time, at the last line */
	uint32_t subwaits, irqwakes;            /* submit waits that slept; sleeps ended by a job interrupt */
	uint64_t subwaitTicks;
	uint64_t whoseTicks[2][MALI_STAT_QUEUES];       /* gpuTicks by queue: of client 0 (backboardd, the screen), of the rest */
	uint64_t totalGpuTicks;                 /* monotonic sum for 100 ms DVFS sampling */
	uint64_t longest;                       /* the longest stretch a queue was busy that ended since the last look */
} gStat;

static uint64_t
statUs(uint64_t ticks)
{
	uint64_t ns = 0;

	absolutetime_to_nanoseconds(ticks, &ns);
	return ns / 1000;
}

static void
statPrint(void)
{
	/* the GPU's clock since the last line: two counter reads (MHz = cycles per microsecond) */
	uint64_t cycles = hakios_mali_cycles(), us = statUs(mach_absolute_time());
	uint32_t mhz = gStat.cyclesUs != 0 && us > gStat.cyclesUs && cycles >= gStat.cycles ?
	    (uint32_t) ((cycles - gStat.cycles) / (us - gStat.cyclesUs)) : 0;

	gStat.cycles = cycles;
	gStat.cyclesUs = us;
	if (gStat.lines < MALI_STAT_LINES) {
		gStat.lines++;
		IOLog("HakiosMali: stat submits=%u submit_us=%u cleans=%u clean_kb=%u clean_us=%u waits=%u wait_us=%u gpu_us=%u "
		    "shaders=%#x cyc=%uMHz subwait=%u subwait_us=%u irqwakes=%u ui_q_us=%u/%u/%u other_q_us=%u/%u/%u\n", gStat.submits,
		    gStat.submits ? (uint32_t) (statUs(gStat.submitTicks) / gStat.submits) : 0,
		    gStat.cleans, (uint32_t) (gStat.cleanBytes / 1024), (uint32_t) statUs(gStat.cleanTicks), gStat.waits,
		    (uint32_t) statUs(gStat.waitTicks), (uint32_t) statUs(gStat.gpuTicks), gStat.shaders, mhz, gStat.subwaits,
		    (uint32_t) statUs(gStat.subwaitTicks), gStat.irqwakes,
		    (uint32_t) statUs(gStat.whoseTicks[0][0]), (uint32_t) statUs(gStat.whoseTicks[0][1]),
		    (uint32_t) statUs(gStat.whoseTicks[0][2]), (uint32_t) statUs(gStat.whoseTicks[1][0]),
		    (uint32_t) statUs(gStat.whoseTicks[1][1]), (uint32_t) statUs(gStat.whoseTicks[1][2]));
	}
	/* (said whatever the lines above come to: how many programs share the GPU, and what sharing costs) */
	hakios_mali_sched_say();
	gStat.subwaits = gStat.irqwakes = 0;
	gStat.subwaitTicks = 0;
	gStat.submits = gStat.cleans = gStat.waits = 0;
	gStat.submitTicks = gStat.cleanTicks = gStat.cleanBytes = gStat.waitTicks = gStat.gpuTicks = 0;
	bzero(gStat.whoseTicks, sizeof(gStat.whoseTicks));
	gStat.shaders = 0;
	gStat.since = 0;
}

/* a submission (its request began at `began`) is done; prints the period's line when it is due */
static void
statSubmitted(uint64_t began)
{
	uint64_t now = mach_absolute_time();

	if (gStat.since == 0) {
		gStat.since = began;
	}
	gStat.submits++;
	gStat.submitTicks += now - began;
	if (statUs(now - gStat.since) >= MALI_STAT_PERIOD / 1000) {
		statPrint();
	}
}

/* a stream was submitted to client c's queue q as sequence number seq: that queue is busy until seq is seen done */
static void
statQueued(unsigned c, unsigned q, uint32_t seq)
{
	if (c < MALI_CLIENT_SLOTS && q < MALI_STAT_QUEUES) {
		if (!gStat.busy[c][q]) {
			gStat.busy[c][q] = true;
			gStat.busySince[c][q] = mach_absolute_time();
		}
		gStat.busyLast[c][q] = seq;
		if (gDvfsFloor && gDvfsCall != NULL) {
			gDvfsFloor = false;
			gDvfsWoken = true;
			(void) thread_call_enter(gDvfsCall);
		}
	}
}

/* client c's queue q's sequence number seq was seen done */
static void
statDone(unsigned c, unsigned q, uint32_t seq)
{
	if (c < MALI_CLIENT_SLOTS && q < MALI_STAT_QUEUES && gStat.busy[c][q] &&
	    (int32_t) (seq - gStat.busyLast[c][q]) >= 0) {
		uint64_t delta = mach_absolute_time() - gStat.busySince[c][q];

		gStat.gpuTicks += delta;
		gStat.whoseTicks[c != 0][q] += delta;
		gStat.totalGpuTicks += delta;
		if (delta > gStat.longest) {
			gStat.longest = delta;
		}
		gStat.busy[c][q] = false;
	}
}

/* a wait that slept, from `began` */
static void
statWaited(uint64_t began)
{
	gStat.waits++;
	gStat.waitTicks += mach_absolute_time() - began;
}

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

static void
dvfsTick(thread_call_param_t param __unused, thread_call_param_t unused __unused)
{
	uint64_t now, next;
	uint32_t util = 0, longest = 0;
	bool woken;

	IOLockLock(gMaliLock);
	woken = gDvfsWoken;
	gDvfsWoken = false;
	now = mach_absolute_time();
	if (hakios_mali_ready()) {
		bool anyBusy = false;

		for (unsigned c = 0; c < MALI_CLIENT_SLOTS && !anyBusy; c++) {
			for (unsigned q = 0; q < MALI_STAT_QUEUES; q++) {
				if (gStat.busy[c][q]) {
					anyBusy = true;
					break;
				}
			}
		}
		if (anyBusy) {
			hakios_mali_poll();
			for (unsigned c = 0; c < MALI_CLIENT_SLOTS; c++) {
				for (unsigned q = 0; q < MALI_STAT_QUEUES; q++) {
					if (gStat.busy[c][q] && hakios_mali_seq_done(c, q, gStat.busyLast[c][q])) {
						statDone(c, q, gStat.busyLast[c][q]);
					}
				}
			}
		}
		if (gDvfsLastWall != 0 && now > gDvfsLastWall) {
			uint64_t periodTicks = now - gDvfsLastWall;
			uint64_t gpuTicks = gStat.totalGpuTicks - gDvfsLastGpuTicks;
			uint64_t maxInFlight = 0;

			for (unsigned c = 0; c < MALI_CLIENT_SLOTS; c++) {
				for (unsigned q = 0; q < MALI_STAT_QUEUES; q++) {
					if (gStat.busy[c][q] && now > gStat.busySince[c][q]) {
						uint64_t el = now - gStat.busySince[c][q];

						if (el > periodTicks) {
							el = periodTicks;
						}
						if (el > maxInFlight) {
							maxInFlight = el;
						}
					}
				}
			}
			if (gpuTicks > periodTicks) {
				gpuTicks = periodTicks;
			}
			uint64_t comb = gpuTicks > maxInFlight ? gpuTicks : maxInFlight;
			uint64_t wallUs = statUs(periodTicks);
			uint64_t busyUs = statUs(comb);

			if (wallUs > 0) {
				util = (uint32_t) ((busyUs * 100ull) / wallUs);
				if (util > 100U) {
					util = 100U;
				}
			}
		}
		gDvfsLastWall = now;
		gDvfsLastGpuTicks = gStat.totalGpuTicks;
		longest = (uint32_t) statUs(gStat.longest);
		gStat.longest = 0;
	}
	IOLockUnlock(gMaliLock);

	if (hakios_mali_ready()) {
		gDvfsFloor = hakios_mali_dvfs_tick(util, longest, woken);
	}
	if (gDvfsCall != NULL) {
		clock_interval_to_deadline(woken ? MALI_DVFS_WOKEN_MS : MALI_DVFS_PERIOD_MS, NSEC_PER_MSEC, &next);
		thread_call_enter_delayed(gDvfsCall, next);
	}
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
	if (gDvfsCall == NULL) {
		gDvfsCall = thread_call_allocate(&dvfsTick, NULL);
		if (gDvfsCall != NULL) {
			uint64_t next;

			clock_interval_to_deadline(MALI_DVFS_PERIOD_MS, NSEC_PER_MSEC, &next);
			thread_call_enter_delayed(gDvfsCall, next);
		}
	}
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

struct mali_bo {
	IOMemoryDescriptor * memory;            /* an IOBufferMemoryDescriptor, or (surface != NULL) a sub-range of a surface's */
	uint64_t size;
	MiniIOSurface * surface;                /* the IOSurface this buffer is (held), or NULL */
	IOMemoryDescriptor * phys;              /* descriptor whose getPhysicalSegment the GPU mapping uses; NULL means memory */
	uint64_t physOffset;                    /* added to every offset passed to phys (0 for ordinary BOs) */
	bool cleaned;                           /* a surface: its pixels were cleaned at least once since it was made as a buffer */
	uint32_t cleanSeed;                     /* ... at the surface's CPU-write seed read then */
	bool inSurfList;
	uint32_t surfIdx;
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

	bool                    fOwner;         /* this client holds one of the GPU's clients (fClient) */
	unsigned                fClient;        /* its number in mali.c: its page tables, its group (0: the window server) */
	bool                    fVm;
	bool                    fGroup;
	uint32_t                fGroupQueues;
	bool                    fHeap;
	struct mali_bo *        fBos;           /* handle n is fBos[n - 1] */
	uint32_t *              fSurfBos;       /* compact indices into fBos[] for active surface BOs */
	uint32_t                fSurfCount;
	struct mali_syncobj *   fSyncobjs;      /* handle n is fSyncobjs[n - 1] */
	IOBufferMemoryDescriptor * fFlushId;    /* a page of zeroes: LATEST_FLUSH_ID */

	void addSurfBo(uint32_t h);
	void removeSurfBo(uint32_t h);
	void releaseAll(void);
	bool fenceDone(struct mali_fence * f);
	void flushSurfaces(void);
	struct mali_syncobj * syncobj(uint32_t handle);
	void timelineFold(struct mali_syncobj * s);
	bool pointFence(struct mali_syncobj * s, uint64_t point, struct mali_fence * out, bool * available);
	void attach(struct mali_syncobj * s, uint64_t point, struct mali_fence f);
	IOReturn waitFences(uint32_t n, const uint32_t * handles, const uint64_t * points, bool all, bool forSubmit,
	    bool available, int64_t timeout_ns, uint32_t * first, bool * sleptOut = NULL);
	IOReturn syncOps(const struct drm_panthor_obj_array * a, bool wait, struct mali_fence signal, int queue);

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
	fSurfBos = IONewZero(uint32_t, MALI_BOS);
	fSyncobjs = IONewZero(struct mali_syncobj, MALI_SYNCOBJS);
	fFlushId = IOBufferMemoryDescriptor::inTaskWithOptions(NULL, kIODirectionInOut | kIOMemoryPageable, PAGE_SIZE, PAGE_SIZE);
	if (fBos == NULL || fSurfBos == NULL || fSyncobjs == NULL || fFlushId == NULL || fFlushId->prepare() != kIOReturnSuccess) {
		return false;
	}
	char name[64];
	int slot;

	proc_selfname(name, sizeof(name));
	IOLockLock(gMaliLock);
	slot = hakios_mali_client_open(strcmp(name, "backboardd") == 0);
	if (slot < 0) {
		IOLockUnlock(gMaliLock);
		IOLog("HakiosMali: refused a client, all %u clients in use, proc=%s\n", MALI_CLIENT_SLOTS, name);
		return false;
	}
	fClient = (unsigned) slot;
	fOwner = true;
	IOLog("HakiosMali: client open, client %u, proc=%s\n", fClient, name);
	IOLockUnlock(gMaliLock);
	return true;
}

void
HakiosMaliUserClient::addSurfBo(uint32_t h)
{
	if (!fBos[h].inSurfList && fSurfCount < MALI_BOS) {
		fBos[h].inSurfList = true;
		fBos[h].surfIdx = fSurfCount;
		fSurfBos[fSurfCount++] = h;
	}
}

void
HakiosMaliUserClient::removeSurfBo(uint32_t h)
{
	if (fBos[h].inSurfList && fSurfCount != 0) {
		uint32_t idx = fBos[h].surfIdx;
		uint32_t last = fSurfBos[--fSurfCount];

		if (idx != fSurfCount) {
			fSurfBos[idx] = last;
			fBos[last].surfIdx = idx;
		}
		fBos[h].inSurfList = false;
	}
}

/* (under gMaliLock) the heap and the group, then the VM (and with it every GPU mapping), then the buffers */
void
HakiosMaliUserClient::releaseAll(void)
{
	if (fHeap) {
		hakios_mali_heap_destroy(fClient);
		fHeap = false;
	}
	if (fGroup) {
		hakios_mali_group_destroy(fClient);
		fGroup = false;
		gMaliGen[fClient]++;
	}
	if (fVm) {
		hakios_mali_vm_destroy(fClient);
		fVm = false;
	}
	fSurfCount = 0;
	for (uint32_t i = 0; fBos != NULL && i < MALI_BOS; i++) {
		fBos[i].inSurfList = false;
		if (fBos[i].memory != NULL) {
			if (fBos[i].surface != NULL) {
				MiniIOSurfaceGPUDrop(fBos[i].surface);
			}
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
	char name[64];

	proc_selfname(name, sizeof(name));
	IOLog("HakiosMali: client close, proc=%s\n", name);
	IOLockLock(gMaliLock);
	if (fOwner) {
		releaseAll();
		hakios_mali_client_close(fClient);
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
	if (fSurfBos != NULL) {
		IODelete(fSurfBos, uint32_t, MALI_BOS);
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
	if (f->state == FENCE_PENDING && (!fGroup || f->queue >= fGroupQueues || hakios_mali_seq_done(fClient, f->queue, f->seq))) {
		f->state = FENCE_SIGNALED;              /* (a fence of a group that is gone is over too) */
		statDone(fClient, f->queue, f->seq);
	}
	return f->state == FENCE_SIGNALED;
}

/*
 * (under gMaliLock) before a submission: the cache lines of each surface the CPU may have written since its last clean
 * are cleaned (DC CIVAC by physical address; the GPU is not coherent with this processor's caches). A surface is cleaned
 * when it was never cleaned, or when its CPU-write seed has moved since (MiniIOSurface.h: at every write lock and every
 * write unlock). The seed is read before the clean, so a write during it is seen by the next one. Writes that are not
 * under a lock are not seen.
 */
void
HakiosMaliUserClient::flushSurfaces(void)
{
	for (uint32_t i = 0; fSurfBos != NULL && i < fSurfCount; i++) {
		struct mali_bo * bo = &fBos[fSurfBos[i]];
		if (bo->memory == NULL || bo->surface == NULL) {
			continue;
		}
		uint32_t seed = bo->surface->shared()->seed;
		if (bo->surface->client != NULL && bo->surface->snapshot != NULL &&
		    bo->surface->kpixels != NULL && seed != bo->surface->snapshotSeed) {
			memcpy(bo->surface->snapshot->getBytesNoCopy(), bo->surface->kpixels,
			    bo->surface->info.allocSize);
			bo->surface->snapshotSeed = seed;
		}
		if (bo->cleaned && bo->cleanSeed == seed) {
			continue;
		}
		IOMemoryDescriptor * pmem = bo->phys != NULL ? bo->phys : bo->memory;
		uint64_t began = mach_absolute_time();
		uint64_t done = MiniIOSurfaceFlushPhys(pmem, bo->physOffset, bo->size);

		gStat.cleans++;
		gStat.cleanBytes += done;
		gStat.cleanTicks += mach_absolute_time() - began;
		bo->cleaned = true;
		bo->cleanSeed = seed;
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
			/* a point is done when those before it are too: the last pending one up to it is waited for */
			uint32_t j = k;
			while (j > 0 && fenceDone(&s->fence[j])) {
				j--;
			}
			*out = s->fence[j];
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
		/* full: the oldest point is waited for with the one after it (later, never early) */
		if (s->fence[1].state != FENCE_PENDING) {
			s->fence[1] = s->fence[0];
		}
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
 * The stall watch (under gMaliLock): the queue whose fence a wait is on, its done seqno and since when it has been
 * that. Restarts whenever the seqno moves.
 */
/* one stall watch per client: the queue whose fence a wait is on, that queue's done seqno, since when it has been that */
static struct {
	bool armed;
	unsigned queue;
	uint32_t done;
	uint64_t since;
	bool dumped;
} gWatch[MALI_CLIENT_SLOTS];

/*
 * (under gMaliLock) client c waits on a fence of `queue` that has not moved: after 1 s the GPU's state is dumped once,
 * after 3 s the client's group is hung (terminated; its fences are signaled and its submissions refused until it is
 * destroyed). The other clients' groups are not touched.
 */
static void
watchStall(unsigned c, unsigned queue, uint64_t slept)
{
	uint64_t now = mach_absolute_time();
	uint32_t done = hakios_mali_seq_value(c, queue);
	/* (slept: when this wait began to sleep; time before it, the queue idle, is no stall) */
	if (gWatch[c].armed && gWatch[c].queue == queue && gWatch[c].done == done && gWatch[c].since < slept) {
		gWatch[c].since = slept;
		gWatch[c].dumped = false;
	}
	if (!gWatch[c].armed || gWatch[c].queue != queue || gWatch[c].done != done) {
		gWatch[c].armed = true;
		gWatch[c].queue = queue;
		gWatch[c].done = done;
		gWatch[c].since = now;
		gWatch[c].dumped = false;
		return;
	}
	uint64_t us = statUs(now - gWatch[c].since);
	/* (a group that waits for its turn among many is not stuck; for ever is another matter) */
	const bool turn = hakios_mali_waits_turn(c) != 0;
	if (turn && us < 10000000ull) {
		return;
	}
	if (us > 1000000ull && !gWatch[c].dumped) {
		gWatch[c].dumped = true;
		hakios_mali_dump(c, queue, "fence waited 1 s");
	}
	if (us > 3000000ull && !hakios_mali_hung(c)) {
		IOLog("HakiosMali: client %u queue %u seqno %u stalled for 3 s\n", c, queue, done);
		hakios_mali_hang(c);
		IOLog("HakiosMali: client %u group hung, terminated\n", c);
	}
}

/*
 * (called with gMaliLock held; returns with it held) Wait until all (or one) of the fences are signaled,
 * sleeping without the lock. forSubmit: a point with no fence yet is waited for, not refused.
 */
IOReturn
HakiosMaliUserClient::waitFences(uint32_t n, const uint32_t * handles, const uint64_t * points, bool all, bool forSubmit,
    bool available, int64_t timeout_ns, uint32_t * first, bool * sleptOut)
{
	uint64_t deadline, slept = 0;
	if (sleptOut != NULL) {
		*sleptOut = false;
	}
	clock_interval_to_deadline((uint32_t) (timeout_ns > 0 ? (timeout_ns > 10000000000LL ? 10000000000LL : timeout_ns) / 1000 : 0),
	    NSEC_PER_USEC, &deadline);
	for (;;) {
		uint32_t done = 0;
		int32_t one = -1;
		int32_t pendQ = -1;                     /* a pending fence's queue (for the stall watch) */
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
			if (have && f.state == FENCE_PENDING && fGroup && f.queue < fGroupQueues && pendQ < 0) {
				pendQ = (int32_t) f.queue;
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
			if (slept != 0) {
				statWaited(slept);
			}
			return kIOReturnSuccess;
		}
		if (timeout_ns <= 0 || mach_absolute_time() >= deadline) {
			if (slept != 0) {
				statWaited(slept);
			}
			return kIOReturnTimeout;
		}
		uint64_t now = mach_absolute_time();
		if (slept == 0) {
			slept = now;
		}
		/* a short nap while the job is likely to be near, a longer one once it is not: never past the deadline */
		uint64_t since = statUs(now - slept), left = deadline > now ? statUs(deadline - now) : 0;
		uint32_t nap = since < 2000U ? 50U : (since < 5000U ? 200U : 2000U);
		nap = left == 0 ? 1U : (nap > left ? (uint32_t)left : nap);
		if (pendQ >= 0) {
			watchStall(fClient, (unsigned) pendQ, slept);
		}
		hakios_mali_poll();                     /* TILER_OOM: a queue waiting for heap is given a chunk */
		gStat.shaders |= hakios_mali_reg(MALI_STAT_SHADER_READY);
		if (sleptOut != NULL) {
			*sleptOut = true;
		}
		IOLockUnlock(gMaliLock);
		bool woke = hakios_mali_irq_sleep(nap);
		IOLockLock(gMaliLock);
		if (woke) {
			gStat.irqwakes++;
		}
		if (!fOwner) {
			if (slept != 0) {
				statWaited(slept);
			}
			return kIOReturnNotOpen;
		}
	}
}

/*
 * A request's sync ops: its WAITs waited for (the CPU waits: no GPU-side dependency yet), or its SIGNALs given `signal`.
 * queue: the submission's queue (-1: not a submission). A WAIT on a fence still pending on that same queue is not waited
 * for: the queue runs its streams in order, so the stream being submitted runs after it.
 */
IOReturn
HakiosMaliUserClient::syncOps(const struct drm_panthor_obj_array * a, bool wait, struct mali_fence signal, int queue)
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
			struct mali_fence pending;
			bool have = false;
			uint64_t began = mach_absolute_time();

			if (queue >= 0) {
				pointFence(syncobj(ops[i].handle), point, &pending, &have);
				if (have && pending.state == FENCE_PENDING && pending.queue == (uint8_t) queue) {
					continue;
				}
			}
			bool slept = false;
			ret = waitFences(1, &ops[i].handle, &point, true, true, false, 10000000000LL, NULL, &slept);
			if (queue >= 0 && slept) {
				gStat.subwaits++;
				gStat.subwaitTicks += mach_absolute_time() - began;
			}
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
	bool isClient = s->client != NULL;
	if (isClient) {
		if (s->snapshot == NULL) {
			MiniIOSurfaceDrop(s);
			return kIOReturnUnsupported;
		}
		if (s->shared()->seed != s->snapshotSeed && s->kpixels != NULL) {
			memcpy(s->snapshot->getBytesNoCopy(), s->kpixels, s->info.allocSize);
			s->snapshotSeed = s->shared()->seed;
		}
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
	for (uint32_t i = 0; fSurfBos != NULL && i < fSurfCount; i++) {
		h = fSurfBos[i];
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
	IOMemoryDescriptor * parent = isClient ? (IOMemoryDescriptor *) s->snapshot : (IOMemoryDescriptor *) s->memory;
	uint64_t baseOffset = isClient ? 0 : PAGE_SIZE;
	memory = IOSubMemoryDescriptor::withSubRange(parent, baseOffset, size, kIODirectionInOut);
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
	fBos[h].phys = parent;                  /* the GPU maps from the parent, at the sub-range's offset */
	fBos[h].physOffset = baseOffset;
	fBos[h].cleaned = false;
	fBos[h].cleanSeed = 0;
	addSurfBo(h);
	MiniIOSurfaceGPUHold(s);
	r->handle = h + 1;
	return kIOReturnSuccess;
}

IOReturn
HakiosMaliUserClient::vmBind(struct drm_panthor_vm_bind * r)
{
	struct drm_panthor_vm_bind_op ops[16];   /* (kernel stack: one bind takes 16 operations at most) */
	struct mali_fence signaled = { FENCE_SIGNALED, 0, 0 };
	/* boot-arg mali_uncached=1: every user BO is mapped uncached (leaf 0x457), whatever the client asks; default 0 */
	uint32_t userUncached = 0;

	(void) PE_parse_boot_argn("mali_uncached", &userUncached, sizeof(userUncached));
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

		ret = syncOps(&op->syncs, true, signaled, -1);
		if (ret != kIOReturnSuccess) {
			return ret;
		}
		if (type == DRM_PANTHOR_VM_BIND_OP_TYPE_SYNC_ONLY) {
			/* nothing to map */
		} else if ((op->va | op->size | op->bo_offset) & (MALI_PAGE - 1) || op->size == 0 ||
		    op->va + op->size > MALI_USER_VA_END) {
			return kIOReturnBadArgument;
		} else if (type == DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP) {
			hakios_mali_vm_unmap_range(fClient, op->va, op->size);
			(void) hakios_mali_vm_flush(fClient, op->va, op->size);
		} else if (type == DRM_PANTHOR_VM_BIND_OP_TYPE_MAP) {
			if (op->bo_handle < 1 || op->bo_handle > MALI_BOS || fBos[op->bo_handle - 1].memory == NULL) {
				return kIOReturnBadArgument;
			}
			struct mali_bo * bo = &fBos[op->bo_handle - 1];
			if (op->bo_offset + op->size > bo->size) {
				return kIOReturnBadArgument;
			}
			IOMemoryDescriptor * pmem = bo->phys != NULL ? bo->phys : bo->memory;
			for (uint64_t off = 0, run = 0; off < op->size; off += run) {
				IOByteCount len = 0;
				addr64_t pa = pmem->getPhysicalSegment(bo->physOffset + op->bo_offset + off, &len, kIOMemoryMapperNone);
				uint32_t f = (op->flags & DRM_PANTHOR_VM_BIND_OP_MAP_READONLY ? 1u : 0u) |
				    (op->flags & DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC ? 2u : 0u) |
				    (op->flags & DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED ? 4u : 0u) |
					    (userUncached != 0 ? 4u : 0u);
				/* (as much as lies in one piece; what does not end on a page goes page by page, as all of it did) */
				run = (pa & (MALI_PAGE - 1)) == 0 ? (uint64_t) len & ~((uint64_t) MALI_PAGE - 1) : 0;
				if (run == 0) {
					run = MALI_PAGE;
				}
				if (run > op->size - off) {
					run = op->size - off;
				}
				if (pa == 0 || hakios_mali_vm_map_range(fClient, op->va + off, pa & ~((addr64_t) MALI_PAGE - 1), run, f) != 0) {
					return kIOReturnNoMemory;
				}
			}
			(void) hakios_mali_vm_flush(fClient, op->va, op->size);
		} else {
			return kIOReturnUnsupported;
		}
		ret = syncOps(&op->syncs, false, signaled, -1); /* done synchronously: its signals are signaled */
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
		if (fGroup) {
			IOLog("HakiosMali: second group refused\n");
		}
		return kIOReturnBadArgument;
	}
	IOReturn ret = copyArray(&r->queues, qc, sizeof(qc[0]), 3);
	if (ret != kIOReturnSuccess) {
		return ret;
	}
	if (hakios_mali_group_create(fClient, r->queues.count, r->compute_core_mask, r->fragment_core_mask,
	    r->max_compute_cores, r->max_fragment_cores) != 0) {
		return kIOReturnError;
	}
	bzero(gStat.busy[fClient], sizeof(gStat.busy[fClient]));   /* (the new group's sequence numbers start again) */
	gWatch[fClient].armed = false;
	fGroup = true;
	gMaliGen[fClient]++;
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
	if (hakios_mali_hung(fClient)) {
		return kIOReturnError;                  /* terminated by the hang watchdog: GET_STATE says TIMEDOUT */
	}
	IOReturn ret = copyArray(&r->queue_submits, qs, sizeof(qs[0]), 8);
	if (ret != kIOReturnSuccess) {
		return ret;
	}
	uint64_t began = mach_absolute_time();
	for (uint32_t waited = 0; waited < MALI_SHOWN_WAIT_MS * 10; waited++) {
		bool reading = false;

		for (uint32_t j = 0; fSurfBos != NULL && j < fSurfCount && !reading; j++) {
			MiniIOSurface * s = fBos[fSurfBos[j]].surface;
			if (s != NULL && s->shownReading != 0) {
				reading = true;
			}
		}
		if (!reading) {
			break;
		}
		IOLockUnlock(gMaliLock);
		delay_for_interval(100, NSEC_PER_USEC);
		IOLockLock(gMaliLock);
		if (!fOwner || !fGroup) {
			return kIOReturnNotOpen;
		}
	}
	flushSurfaces();
	for (uint32_t i = 0; i < r->queue_submits.count; i++) {
		struct mali_fence none = { FENCE_NONE, 0, 0 };
		if (qs[i].queue_index >= fGroupQueues) {
			return kIOReturnBadArgument;
		}
		ret = syncOps(&qs[i].syncs, true, none, (int) qs[i].queue_index);
		if (ret != kIOReturnSuccess) {
			return ret;
		}
		if (!fGroup) {
			return kIOReturnNotOpen;        /* (the group went while the waits slept) */
		}
		uint32_t seq = 0;
		if (hakios_mali_group_submit(fClient, qs[i].queue_index, qs[i].stream_addr, qs[i].stream_size, &seq) != 0) {
			return kIOReturnBadArgument;
		}
		statQueued(fClient, qs[i].queue_index, seq);
		for (uint32_t j = 0; fSurfBos != NULL && j < fSurfCount; j++) {
			MiniIOSurface * s = fBos[fSurfBos[j]].surface;

			if (s != NULL) {
				if (s->maliClient != fClient || s->maliGen != gMaliGen[fClient]) {
					s->maliClient = fClient;
					s->maliGen = gMaliGen[fClient];
					s->maliQueues = 0;
				}
				s->maliSeq[qs[i].queue_index] = seq;
				s->maliQueues |= (uint8_t) (1u << qs[i].queue_index);
			}
		}
		gStat.shaders |= hakios_mali_reg(MALI_STAT_SHADER_READY);
		struct mali_fence f = { FENCE_PENDING, (uint8_t) qs[i].queue_index, seq };
		ret = syncOps(&qs[i].syncs, false, f, -1);
		if (ret != kIOReturnSuccess) {
			return ret;
		}
		/*
		 * At most `depth` jobs in flight (boot-arg mali_depth, default 32, 1..200; the ring has 256 windows). The late
		 * DATA_INVALID faults inside the tiler heap came with 12..37 jobs queued: this finds the depth they need.
		 * Bounded: 2 s, then the job is let go on.
		 */
		static uint32_t depth;
		if (depth == 0) {
			uint32_t want = 32;
			(void) PE_parse_boot_argn("mali_depth", &want, sizeof(want));
			depth = want < 1 ? 1 : (want > 200 ? 200 : want);
			IOLog("HakiosMali: at most %u jobs in flight (mali_depth)\n", depth);
		}
		for (uint32_t n = 0; n < 20000 && fGroup && !hakios_mali_seq_done(fClient, qs[i].queue_index, seq - depth); n++) {
			hakios_mali_poll();
			IOLockUnlock(gMaliLock);
			hakios_mali_irq_sleep(100);
			IOLockLock(gMaliLock);
			if (!fOwner) {
				return kIOReturnNotOpen;
			}
		}
	}
	statSubmitted(began);
	return kIOReturnSuccess;
}

IOReturn
HakiosMaliUserClient::heapCreate(struct drm_panthor_tiler_heap_create * r)
{
	if (!fVm || fHeap || r->vm_id != 1) {
		if (fHeap) {
			IOLog("HakiosMali: second tiler heap refused\n");
		}
		return kIOReturnBadArgument;
	}
	/*
	 * Boot-arg mali_heap_chunks=N: at least N chunks from the start. The late DATA_INVALID faults in the heap came with
	 * 5 chunks and no TILER_OOM ever seen (grows=0): whether the heap runs out unnoticed is not known. The window server
	 * has 32 (64 MB of wired memory), the others, of which there are many, 12.
	 */
	uint32_t initial = fClient == 0 ? 32 : 12;
	(void) PE_parse_boot_argn("mali_heap_chunks", &initial, sizeof(initial));
	if (initial < r->initial_chunk_count) {
		initial = r->initial_chunk_count;
	}
	if (r->max_chunks != 0 && initial > r->max_chunks) {
		initial = r->max_chunks;
	}
	IOLog("HakiosMali: tiler heap %u chunks of %#x at start (Mesa asked %u, max %u)\n", initial, r->chunk_size,
	    r->initial_chunk_count, r->max_chunks);
	if (hakios_mali_heap_create(fClient, r->chunk_size, initial, r->max_chunks, &r->tiler_heap_ctx_gpu_va,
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
		if (fVm || hakios_mali_vm_create(fClient) != 0) {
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
			hakios_mali_vm_destroy(fClient);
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
			hakios_mali_group_destroy(fClient);
			fGroup = false;
			gMaliGen[fClient]++;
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
				if (hakios_mali_queue_fatal(fClient, q) != 0) {
					r.groupState.state |= DRM_PANTHOR_GROUP_STATE_FATAL_FAULT;
					r.groupState.fatal_queues |= 1u << q;
				}
			}
			if (hakios_mali_hung(fClient)) {
				r.groupState.state |= DRM_PANTHOR_GROUP_STATE_TIMEDOUT;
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
			hakios_mali_heap_destroy(fClient);
			fHeap = false;
		}
		break;
	case kDrmGemClose:
		if (r.close.handle < 1 || r.close.handle > MALI_BOS || fBos[r.close.handle - 1].memory == NULL) {
			ret = kIOReturnBadArgument;
		} else {
			/* (the caller unbinds it first; a page still in the GPU's VM would be the caller's own bug) */
			uint32_t h = r.close.handle - 1;
			removeSurfBo(h);
			if (fBos[h].surface != NULL) {
				MiniIOSurfaceGPUDrop(fBos[h].surface);
			}
			fBos[h].memory->complete();
			fBos[h].memory->release();
			fBos[h].memory = NULL;
			if (fBos[h].surface != NULL) {
				MiniIOSurfaceDrop(fBos[h].surface);
				fBos[h].surface = NULL;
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

extern "C" void
hakios_mali_surface_snapshot(MiniIOSurface * s, uint32_t * client, uint32_t * gen, uint8_t * queues, uint32_t seq[4])
{
	if (s == NULL || gMaliLock == NULL) {
		*queues = 0;
		return;
	}
	IOLockLock(gMaliLock);
	*client = s->maliClient;
	*gen = s->maliGen;
	*queues = s->maliQueues;
	memcpy(seq, s->maliSeq, sizeof(s->maliSeq));
	IOLockUnlock(gMaliLock);
}

extern "C" bool
hakios_mali_surface_wait_snap(uint32_t c, uint32_t gen, uint8_t queues, const uint32_t seq[4], uint32_t us_max)
{
	uint64_t began = mach_absolute_time();

	for (;;) {
		bool pending = false;
		uint64_t ns;

		if (queues == 0 || gMaliLock == NULL) {
			return true;
		}
		IOLockLock(gMaliLock);
		if (c < MALI_CLIENT_SLOTS && gen == gMaliGen[c]) {
			if (hakios_mali_hung(c)) {
				IOLockUnlock(gMaliLock);
				return false;
			}
			for (unsigned q = 0; q < 4; q++) {
				if ((queues & (1u << q)) != 0) {
					if (!hakios_mali_seq_done(c, q, seq[q])) {
						pending = true;
					} else {
						statDone(c, q, seq[q]);
					}
				}
			}
			if (pending) {
				hakios_mali_poll();
			}
		}
		IOLockUnlock(gMaliLock);
		if (!pending) {
			return true;
		}
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
		if (ns / 1000 >= us_max) {
			return false;
		}
		hakios_mali_irq_sleep(100);
	}
}

extern "C" bool
hakios_mali_surface_wait(MiniIOSurface * s, uint32_t us_max)
{
	uint32_t c = 0, gen = 0, seq[4] = { 0 };
	uint8_t queues = 0;

	hakios_mali_surface_snapshot(s, &c, &gen, &queues, seq);
	return hakios_mali_surface_wait_snap(c, gen, queues, seq, us_max);
}
