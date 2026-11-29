/*
 * mali_uapi_test: the HakiosMali service from user space, through panthor's own requests and structures
 * (drivers/iokit/panthor_drm.h), as Mesa's panthor backend calls them.
 *
 * DEV_QUERY (GPU and CSIF info), buffers, a VM and VM_BIND, a group of one queue, a tiler heap; then
 * compute jobs (one STORE.i64 shader per job, each with its own descriptor page, output word and magic):
 * three submitted one at a time, each signaling a binary syncobj waited for with SYNCOBJ_WAIT, then three
 * in a burst signaling points 1..3 of a timeline syncobj waited for with SYNCOBJ_TIMELINE_WAIT. Every
 * output word must hold its own magic and nothing else: the line "mali-uapi2: ok=1".
 *
 * Run from /hakios/etc/rc, before launchd: its output goes to the console (and ramoops).
 */
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "HakiosMaliUAPI.h"

#define STREAM_VA       0x10000000ULL           /* 16 KiB: one stream per job at + job * 0x200 */
#define DESC_VA         0x10010000ULL           /* 6 pages: job j's descriptors at + j * 0x1000 */
#define DATA_VA         0x10020000ULL           /* 1 page: job j's output at + j * 8 */
#define JOBS            6

static io_connect_t conn;

static kern_return_t
call(uint32_t selector, void *s, size_t size)
{
	size_t out = size;
	return IOConnectCallStructMethod(conn, selector, s, size, s, &out);
}
#define P(id) HAKIOS_MALI_SEL(DRM_PANTHOR_ ## id)

static uint32_t
bo_new(uint64_t size, volatile void **cpu)
{
	struct drm_panthor_bo_create c = { .size = size };
	struct drm_panthor_bo_mmap_offset m = { 0 };
	mach_vm_address_t addr = 0;
	mach_vm_size_t len = 0;

	if (call(P(BO_CREATE), &c, sizeof(c)) != KERN_SUCCESS) {
		return 0;
	}
	m.handle = c.handle;
	if (call(P(BO_MMAP_OFFSET), &m, sizeof(m)) != KERN_SUCCESS ||
	    IOConnectMapMemory64(conn, (uint32_t)(m.offset >> HAKIOS_MALI_MMAP_TYPE_SHIFT), mach_task_self(), &addr, &len,
	    kIOMapAnywhere) != KERN_SUCCESS) {
		return 0;
	}
	*cpu = (volatile void *)(uintptr_t)addr;
	return c.handle;
}

/* The C4 shader (STORE.i64 of u2:u3 at u0:u1) and its SPD/TSD/FAU, as bsd/dev/board/mali.c writes them */
static void
desc_page(volatile uint8_t *cpu, uint64_t gpu_va, uint64_t out_va, uint64_t magic)
{
	volatile uint64_t *bin = (volatile uint64_t *)cpu;
	bin[0] = 0x0091c00000000080ULL;
	bin[1] = 0x0091c10000000081ULL;
	bin[2] = 0x0091c20000000082ULL;
	bin[3] = 0x0091c30000000083ULL;
	bin[4] = 0x0061420428000000ULL;
	bin[5] = 0x0800c00000000000ULL;
	bin[6] = 0x7800c00000000000ULL;
	volatile uint32_t *spd = (volatile uint32_t *)(cpu + 0x100);
	spd[0] = (8u << 0) | (1u << 4) | (2u << 30);
	spd[1] = (1u << 16);
	spd[2] = (uint32_t)gpu_va;
	spd[3] = (uint32_t)(gpu_va >> 32);
	spd[4] = spd[5] = spd[6] = spd[7] = 0;
	volatile uint32_t *tsd = (volatile uint32_t *)(cpu + 0x140);
	tsd[0] = 0;
	tsd[1] = 0x1f;
	for (int i = 2; i < 8; i++) {
		tsd[i] = 0;
	}
	volatile uint64_t *fau = (volatile uint64_t *)(cpu + 0x180);
	fau[0] = out_va;
	fau[1] = magic;
}

/* The C4 compute job (REQ_RESOURCE ... RUN_COMPUTE, WAIT) over descriptor page desc_va: 17 instructions */
static unsigned
compute_job(volatile uint64_t *s, uint64_t desc_va)
{
	unsigned n = 0;
	s[n++] = (34ULL << 56) | 1ULL;
	s[n++] = (28ULL << 56) | (0ULL << 32) | 3ULL;
	s[n++] = (1ULL << 56) | (0ULL << 48) | 0ULL;
	s[n++] = (2ULL << 56) | (8ULL << 48) | (uint32_t)(desc_va + 0x180);
	s[n++] = (2ULL << 56) | (9ULL << 48) | (2u << 24);
	s[n++] = (1ULL << 56) | (16ULL << 48) | (desc_va + 0x100);
	s[n++] = (1ULL << 56) | (24ULL << 48) | (desc_va + 0x140);
	s[n++] = (2ULL << 56) | (32ULL << 48) | 0ULL;
	s[n++] = (2ULL << 56) | (33ULL << 48) | 0ULL;
	s[n++] = (2ULL << 56) | (34ULL << 48) | 0ULL;
	s[n++] = (2ULL << 56) | (35ULL << 48) | 0ULL;
	s[n++] = (2ULL << 56) | (36ULL << 48) | 0ULL;
	s[n++] = (2ULL << 56) | (37ULL << 48) | 1ULL;
	s[n++] = (2ULL << 56) | (38ULL << 48) | 1ULL;
	s[n++] = (2ULL << 56) | (39ULL << 48) | 1ULL;
	s[n++] = (4ULL << 56) | (4ULL << 16) | 1ULL;
	s[n++] = (3ULL << 56) | (0x8ULL << 16);
	return n;
}

static uint64_t
magic_of(int j)
{
	return 0x4d414c4932000000ULL | ((uint64_t)(j + 1) << 8) | 0xa5ULL;   /* "MALI2", job, 0xa5 */
}

static kern_return_t
submit(uint32_t group, uint64_t stream, uint32_t len, uint32_t flags, uint32_t syncobj, uint64_t point)
{
	struct drm_panthor_sync_op op = { .flags = flags | DRM_PANTHOR_SYNC_OP_SIGNAL, .handle = syncobj,
	    .timeline_value = point };
	struct drm_panthor_queue_submit qs = { .queue_index = 0, .stream_size = len, .stream_addr = stream,
	    .syncs = DRM_PANTHOR_OBJ_ARRAY(1, &op) };
	struct drm_panthor_group_submit gs = { .group_handle = group, .queue_submits = DRM_PANTHOR_OBJ_ARRAY(1, &qs) };
	return call(P(GROUP_SUBMIT), &gs, sizeof(gs));
}

int
main(void)
{
	io_service_t svc = IO_OBJECT_NULL;
	volatile void *stream_p = NULL, *desc_p = NULL, *data_p = NULL;

	setvbuf(stdout, NULL, _IONBF, 0);
	for (int i = 0; i < 300 && svc == IO_OBJECT_NULL; i++) {
		svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(HAKIOS_MALI_SERVICE));
		if (svc == IO_OBJECT_NULL) {
			usleep(100000);
		}
	}
	if (svc == IO_OBJECT_NULL) {
		printf("mali-uapi2: ok=0 no %s service after 30 s\n", HAKIOS_MALI_SERVICE);
		return 1;
	}
	kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
	IOObjectRelease(svc);
	if (kr != KERN_SUCCESS) {
		printf("mali-uapi2: ok=0 open failed %#x\n", kr);
		return 1;
	}

	struct drm_panthor_gpu_info gpu = { 0 };
	struct drm_panthor_csif_info csif = { 0 };
	struct drm_panthor_dev_query q = { .type = DRM_PANTHOR_DEV_QUERY_GPU_INFO, .size = sizeof(gpu), .pointer = (uintptr_t)&gpu };
	kern_return_t kq1 = call(P(DEV_QUERY), &q, sizeof(q));
	q = (struct drm_panthor_dev_query){ .type = DRM_PANTHOR_DEV_QUERY_CSIF_INFO, .size = sizeof(csif), .pointer = (uintptr_t)&csif };
	kern_return_t kq2 = call(P(DEV_QUERY), &q, sizeof(q));
	printf("mali-uapi2: gpu kr=%#x id=%#x csf_id=%#x mmu=%#x shaders=%#llx l2=%#llx tiler=%#llx tex0=%#x threads=%u | csif kr=%#x csg=%u cs=%u regs=%u sb=%u\n",
	    kq1, gpu.gpu_id, gpu.csf_id, gpu.mmu_features, (unsigned long long)gpu.shader_present,
	    (unsigned long long)gpu.l2_present, (unsigned long long)gpu.tiler_present, gpu.texture_features[0], gpu.max_threads,
	    kq2, csif.csg_slot_count, csif.cs_slot_count, csif.cs_reg_count, csif.scoreboard_slot_count);

	uint32_t h_stream = bo_new(0x4000, &stream_p);
	uint32_t h_desc = bo_new(JOBS * 0x1000, &desc_p);
	uint32_t h_data = bo_new(0x1000, &data_p);
	if (!h_stream || !h_desc || !h_data) {
		printf("mali-uapi2: ok=0 buffers %u %u %u\n", h_stream, h_desc, h_data);
		return 1;
	}
	volatile uint64_t *stream = (volatile uint64_t *)stream_p;
	volatile uint8_t *desc = (volatile uint8_t *)desc_p;
	volatile uint64_t *data = (volatile uint64_t *)data_p;

	struct drm_panthor_vm_create vc = { .user_va_range = 1ULL << 47 };
	kern_return_t kv = call(P(VM_CREATE), &vc, sizeof(vc));
	struct drm_panthor_vm_bind_op ops[3] = {
		{ .flags = DRM_PANTHOR_VM_BIND_OP_TYPE_MAP | DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC, .bo_handle = h_stream,
		  .va = STREAM_VA, .size = 0x4000 },
		{ .flags = DRM_PANTHOR_VM_BIND_OP_TYPE_MAP, .bo_handle = h_desc, .va = DESC_VA, .size = JOBS * 0x1000 },
		{ .flags = DRM_PANTHOR_VM_BIND_OP_TYPE_MAP | DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC, .bo_handle = h_data,
		  .va = DATA_VA, .size = 0x1000 },
	};
	struct drm_panthor_vm_bind vb = { .vm_id = vc.id, .ops = DRM_PANTHOR_OBJ_ARRAY(3, ops) };
	kern_return_t kb = call(P(VM_BIND), &vb, sizeof(vb));
	struct drm_panthor_queue_create qc = { .priority = 1, .ringbuf_size = 64 * 1024 };
	struct drm_panthor_group_create gc = { .queues = DRM_PANTHOR_OBJ_ARRAY(1, &qc), .max_compute_cores = 8,
	    .max_fragment_cores = 8, .max_tiler_cores = 1, .compute_core_mask = gpu.shader_present,
	    .fragment_core_mask = gpu.shader_present, .tiler_core_mask = 1, .vm_id = vc.id };
	kern_return_t kg = call(P(GROUP_CREATE), &gc, sizeof(gc));
	struct drm_panthor_tiler_heap_create th = { .vm_id = vc.id, .initial_chunk_count = 2, .chunk_size = 2 << 20,
	    .max_chunks = 64, .target_in_flight = 65535 };
	kern_return_t kh = call(P(TILER_HEAP_CREATE), &th, sizeof(th));
	struct drm_syncobj_create sb = { 0 }, st = { 0 };
	kern_return_t ks1 = call(kDrmSyncobjCreate, &sb, sizeof(sb));
	kern_return_t ks2 = call(kDrmSyncobjCreate, &st, sizeof(st));
	printf("mali-uapi2: vm kr=%#x id=%u bind kr=%#x group kr=%#x handle=%u heap kr=%#x ctx=%#llx chunk=%#llx syncobjs %#x/%#x %u %u\n",
	    kv, vc.id, kb, kg, gc.group_handle, kh, (unsigned long long)th.tiler_heap_ctx_gpu_va,
	    (unsigned long long)th.first_heap_chunk_gpu_va, ks1, ks2, sb.handle, st.handle);
	if (kq1 || kq2 || kv || kb || kg || kh || ks1 || ks2) {
		printf("mali-uapi2: ok=0 setup failed\n");
		return 1;
	}

	unsigned len[JOBS];
	for (int j = 0; j < JOBS; j++) {
		desc_page(desc + j * 0x1000, DESC_VA + j * 0x1000, DATA_VA + j * 8, magic_of(j));
		len[j] = compute_job(stream + j * (0x200 / 8), DESC_VA + j * 0x1000) * 8;
		data[j] = 0;
	}
	__sync_synchronize();

	int ok = 1;
	/* A: one at a time, each signaling the binary syncobj (reset before), waited for with SYNCOBJ_WAIT */
	for (int j = 0; j < 3; j++) {
		struct drm_syncobj_array ra = { .handles = (uintptr_t)&sb.handle, .count_handles = 1 };
		(void)call(kDrmSyncobjReset, &ra, sizeof(ra));
		kern_return_t ksub = submit(gc.group_handle, STREAM_VA + j * 0x200, len[j],
		    DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_SYNCOBJ, sb.handle, 0);
		struct drm_syncobj_wait w = { .handles = (uintptr_t)&sb.handle, .count_handles = 1,
		    .timeout_nsec = 2000000000LL, .flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL };
		kern_return_t kw = call(kDrmSyncobjWait, &w, sizeof(w));
		__sync_synchronize();
		int good = ksub == KERN_SUCCESS && kw == KERN_SUCCESS && data[j] == magic_of(j);
		printf("mali-uapi2: A job %d submit kr=%#x wait kr=%#x out=%#llx %s\n", j, ksub, kw,
		    (unsigned long long)data[j], good ? "good" : "BAD");
		ok &= good;
	}
	/* B: three in a burst, points 1..3 of the timeline syncobj; one SYNCOBJ_TIMELINE_WAIT for point 3 */
	for (int j = 3; j < JOBS; j++) {
		if (submit(gc.group_handle, STREAM_VA + j * 0x200, len[j], DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ,
		    st.handle, (uint64_t)(j - 2)) != KERN_SUCCESS) {
			ok = 0;
		}
	}
	uint64_t point = 3;
	struct drm_syncobj_timeline_wait tw = { .handles = (uintptr_t)&st.handle, .points = (uintptr_t)&point,
	    .count_handles = 1, .timeout_nsec = 2000000000LL, .flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL };
	kern_return_t ktw = call(kDrmSyncobjTimelineWait, &tw, sizeof(tw));
	uint64_t value = 0;
	struct drm_syncobj_timeline_array qa = { .handles = (uintptr_t)&st.handle, .points = (uintptr_t)&value, .count_handles = 1 };
	kern_return_t kqv = call(kDrmSyncobjQuery, &qa, sizeof(qa));
	__sync_synchronize();
	for (int j = 3; j < JOBS; j++) {
		int good = data[j] == magic_of(j);
		printf("mali-uapi2: B job %d out=%#llx %s\n", j, (unsigned long long)data[j], good ? "good" : "BAD");
		ok &= good;
	}
	ok &= ktw == KERN_SUCCESS && kqv == KERN_SUCCESS && value == 3;
	int stray = 0;
	for (int k = JOBS; k < 512; k++) {
		stray += data[k] != 0;
	}
	ok &= stray == 0;
	struct drm_panthor_group_get_state gst = { .group_handle = gc.group_handle };
	kern_return_t kst = call(P(GROUP_GET_STATE), &gst, sizeof(gst));
	ok &= kst == KERN_SUCCESS && gst.state == 0;

	printf("mali-uapi2: ok=%d jobs=%d timeline_wait kr=%#x value=%llu group_state=%#x fatal_queues=%#x stray=%d\n", ok, JOBS,
	    ktw, (unsigned long long)value, gst.state, gst.fatal_queues, stray);
	IOServiceClose(conn);
	return ok ? 0 : 1;
}
