/*
 * mali_uapi_test: the HakiosMali service from user space, as a driver would use it.
 *
 * Buffers made and mapped, a VM, a group of one queue; then compute jobs (one STORE.i64 shader per
 * job, each with its own descriptor page, output word and magic) submitted on that one queue:
 * three one at a time (submit, wait), then three in a burst (three submits, one wait). Every output
 * word must hold its own magic and nothing else; that is the line "mali-uapi: ok=1".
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

static uint32_t
bo_new(uint64_t size, volatile void **cpu)
{
	struct hakios_mali_bo_create c = { .size = size };
	struct hakios_mali_bo_mmap_offset m = { 0 };
	mach_vm_address_t addr = 0;
	mach_vm_size_t len = 0;

	if (call(kHakiosMaliBoCreate, &c, sizeof(c)) != KERN_SUCCESS) {
		return 0;
	}
	m.handle = c.handle;
	if (call(kHakiosMaliBoMmapOffset, &m, sizeof(m)) != KERN_SUCCESS ||
	    IOConnectMapMemory64(conn, (uint32_t)m.offset, mach_task_self(), &addr, &len, kIOMapAnywhere) != KERN_SUCCESS) {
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
	return 0x4d414c4955000000ULL | ((uint64_t)(j + 1) << 8) | 0xa5ULL;   /* "MALIU", job, 0xa5 */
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
		printf("mali-uapi: ok=0 no %s service after 30 s\n", HAKIOS_MALI_SERVICE);
		return 1;
	}
	kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
	IOObjectRelease(svc);
	if (kr != KERN_SUCCESS) {
		printf("mali-uapi: ok=0 open failed %#x\n", kr);
		return 1;
	}

	struct hakios_mali_gpu_info info = { 0 };
	kr = call(kHakiosMaliDevQuery, &info, sizeof(info));
	printf("mali-uapi: dev_query kr=%#x gpu_id=%#x shader_present=%#x as_present=%#x queues_max=%u\n",
	    kr, info.gpu_id, info.shader_present, info.as_present, info.queues_max);

	uint32_t h_stream = bo_new(0x4000, &stream_p);
	uint32_t h_desc = bo_new(JOBS * 0x1000, &desc_p);
	uint32_t h_data = bo_new(0x1000, &data_p);
	if (!h_stream || !h_desc || !h_data) {
		printf("mali-uapi: ok=0 buffers %u %u %u\n", h_stream, h_desc, h_data);
		return 1;
	}
	volatile uint64_t *stream = (volatile uint64_t *)stream_p;
	volatile uint8_t *desc = (volatile uint8_t *)desc_p;
	volatile uint64_t *data = (volatile uint64_t *)data_p;

	struct hakios_mali_vm_create vc = { 0 };
	kr = call(kHakiosMaliVmCreate, &vc, sizeof(vc));
	struct hakios_mali_vm_bind vb = { .vm_id = vc.id, .count = 3 };
	vb.ops[0] = (struct hakios_mali_vm_bind_op){ HAKIOS_MALI_BIND_MAP | HAKIOS_MALI_BIND_NOEXEC, h_stream, 0, STREAM_VA, 0x4000 };
	vb.ops[1] = (struct hakios_mali_vm_bind_op){ HAKIOS_MALI_BIND_MAP, h_desc, 0, DESC_VA, JOBS * 0x1000 };
	vb.ops[2] = (struct hakios_mali_vm_bind_op){ HAKIOS_MALI_BIND_MAP | HAKIOS_MALI_BIND_NOEXEC, h_data, 0, DATA_VA, 0x1000 };
	kern_return_t kb = call(kHakiosMaliVmBind, &vb, sizeof(vb));
	struct hakios_mali_group_create gc = { .queue_count = 1, .vm_id = vc.id };
	kern_return_t kg = call(kHakiosMaliGroupCreate, &gc, sizeof(gc));
	printf("mali-uapi: vm_create kr=%#x id=%u bind kr=%#x group kr=%#x handle=%u\n", kr, vc.id, kb, kg, gc.group_handle);
	if (kr || kb || kg) {
		printf("mali-uapi: ok=0 setup failed\n");
		return 1;
	}

	/* every job's descriptors and stream, written before the first submit */
	unsigned len[JOBS];
	for (int j = 0; j < JOBS; j++) {
		desc_page(desc + j * 0x1000, DESC_VA + j * 0x1000, DATA_VA + j * 8, magic_of(j));
		len[j] = compute_job(stream + j * (0x200 / 8), DESC_VA + j * 0x1000) * 8;
		data[j] = 0;
	}
	__sync_synchronize();

	int ok = 1;
	/* A: one at a time */
	for (int j = 0; j < 3; j++) {
		struct hakios_mali_group_submit s = { gc.group_handle, 0, len[j], 0, STREAM_VA + j * 0x200 };
		kern_return_t ks = call(kHakiosMaliGroupSubmit, &s, sizeof(s));
		struct hakios_mali_wait w = { gc.group_handle, 0, s.seq, 2000, 0, 0 };
		kern_return_t kw = call(kHakiosMaliWait, &w, sizeof(w));
		__sync_synchronize();
		int good = ks == KERN_SUCCESS && kw == KERN_SUCCESS && w.status == 0 && data[j] == magic_of(j);
		printf("mali-uapi: A job %d submit kr=%#x seq=%u wait kr=%#x status=%u fatal=%#x out=%#llx %s\n",
		    j, ks, s.seq, kw, w.status, w.fatal, (unsigned long long)data[j], good ? "good" : "BAD");
		ok &= good;
	}
	/* B: three in a burst, one wait for the last */
	uint32_t last = 0;
	for (int j = 3; j < JOBS; j++) {
		struct hakios_mali_group_submit s = { gc.group_handle, 0, len[j], 0, STREAM_VA + j * 0x200 };
		if (call(kHakiosMaliGroupSubmit, &s, sizeof(s)) != KERN_SUCCESS) {
			ok = 0;
		}
		last = s.seq;
	}
	struct hakios_mali_wait w = { gc.group_handle, 0, last, 2000, 0, 0 };
	kern_return_t kw = call(kHakiosMaliWait, &w, sizeof(w));
	__sync_synchronize();
	for (int j = 3; j < JOBS; j++) {
		int good = data[j] == magic_of(j);
		printf("mali-uapi: B job %d out=%#llx %s\n", j, (unsigned long long)data[j], good ? "good" : "BAD");
		ok &= good;
	}
	ok &= kw == KERN_SUCCESS && w.status == 0;
	/* nothing else was written in the data page (a replay of a job would rewrite its own word only) */
	int stray = 0;
	for (int k = JOBS; k < 512; k++) {
		stray += data[k] != 0;
	}
	ok &= stray == 0;

	printf("mali-uapi: ok=%d jobs=%d last_seq=%u wait_status=%u fatal=%#x stray=%d\n", ok, JOBS, last, w.status, w.fatal, stray);
	IOServiceClose(conn);
	return ok ? 0 : 1;
}
