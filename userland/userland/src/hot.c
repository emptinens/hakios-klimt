/*
 * hot: where a process spends its time, for one that is never still: hot NAME|PID [SECONDS [TIMES A SECOND]]
 *
 * Each look takes the threads that are running at that moment (or ran since the last look) and prints one line for each:
 * "@" and the time in ms, its number and name, then its frames, the innermost first, as in stackof.c ("cache:" with the shared cache's slide taken off).
 * Lines that are alike are counted by whoever reads it.
 */
#include <mach/mach.h>
#include <mach-o/dyld_images.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define FRAMES          48
#define THREADS         256

extern kern_return_t mach_vm_read_overwrite(vm_map_t, mach_vm_address_t, mach_vm_size_t, mach_vm_address_t,
    mach_vm_size_t *);
extern int proc_listallpids(void *buffer, int size);
extern int proc_name(int pid, void *buffer, uint32_t size);

static pid_t
find(const char *name)
{
	static pid_t pids[4096];
	int n = proc_listallpids(pids, sizeof(pids));

	if (atoi(name) > 0) {
		return atoi(name);
	}
	for (int i = 0; i < n; i++) {
		char got[64] = "";

		proc_name(pids[i], got, sizeof(got));
		if (strcmp(got, name) == 0) {
			return pids[i];
		}
	}
	return -1;
}

static void
say_address(uint64_t a, uint64_t slide)
{
	a &= 0x0000007fffffffffull;     /* (the PAC bits off a return address) */
	if (a - slide >= 0x180000000ull && a - slide < 0x300000000ull) {
		printf(" cache:%#llx", a - slide);
	} else {
		printf(" %#llx", a);
	}
}

int
main(int argc, char **argv)
{
	pid_t pid = argc > 1 ? find(argv[1]) : -1;
	unsigned seconds = argc > 2 ? (unsigned)atoi(argv[2]) : 5, rate = argc > 3 ? (unsigned)atoi(argv[3]) : 200;
	struct { uint64_t id, time; } was[THREADS] = { { 0, 0 } };
	struct task_dyld_info info;
	mach_msg_type_number_t count = TASK_DYLD_INFO_COUNT;
	struct dyld_all_image_infos all = { 0 };
	mach_vm_size_t got = 0;
	uint64_t slide = 0;
	task_t task;
	kern_return_t kr;

	if (pid < 0 || rate == 0) {
		fprintf(stderr, "usage: hot NAME|PID [SECONDS [TIMES A SECOND]]\n");
		return 1;
	}
	kr = task_for_pid(mach_task_self(), pid, &task);
	if (kr != KERN_SUCCESS) {
		fprintf(stderr, "hot: task_for_pid(%d): %s\n", pid, mach_error_string(kr));
		return 1;
	}
	if (task_info(task, TASK_DYLD_INFO, (task_info_t)&info, &count) == KERN_SUCCESS &&
	    mach_vm_read_overwrite(task, info.all_image_info_addr, sizeof(all), (mach_vm_address_t)&all, &got) == KERN_SUCCESS) {
		slide = all.sharedCacheSlide;
	}
	/* the programs and libraries that are not in the shared cache, to name the bare addresses */
	for (uint32_t i = 0; i < all.infoArrayCount && all.infoArray != NULL; i++) {
		struct dyld_image_info image;
		char path[256] = "";

		if (mach_vm_read_overwrite(task, (mach_vm_address_t)(all.infoArray + i), sizeof(image), (mach_vm_address_t)&image,
		    &got) != KERN_SUCCESS) {
			break;
		}
		if ((uint64_t)image.imageLoadAddress - slide >= 0x180000000ull && (uint64_t)image.imageLoadAddress - slide < 0x300000000ull) {
			continue;
		}
		for (unsigned k = 0; k < sizeof(path) - 1; k += 16) {
			if (mach_vm_read_overwrite(task, (mach_vm_address_t)image.imageFilePath + k, 15, (mach_vm_address_t)path + k, &got) !=
			    KERN_SUCCESS || memchr(path + k, 0, 15) != NULL) {
				break;
			}
			k--;
		}
		printf("image %#llx %s\n", (uint64_t)image.imageLoadAddress, path);
	}
	for (unsigned look = 0; look < seconds * rate; look++, usleep(1000000 / rate)) {
		thread_act_array_t threads;
		unsigned long long at = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000;
		mach_msg_type_number_t n;

		if (task_threads(task, &threads, &n) != KERN_SUCCESS) {
			break;
		}
		for (mach_msg_type_number_t t = 0; t < n; t++) {
			thread_extended_info_data_t x;
			thread_identifier_info_data_t id;
			arm_thread_state64_t s;
			mach_msg_type_number_t c = THREAD_EXTENDED_INFO_COUNT, ci = THREAD_IDENTIFIER_INFO_COUNT, cs = ARM_THREAD_STATE64_COUNT;

			if (t < THREADS && thread_info(threads[t], THREAD_EXTENDED_INFO, (thread_info_t)&x, &c) == KERN_SUCCESS &&
			    thread_info(threads[t], THREAD_IDENTIFIER_INFO, (thread_info_t)&id, &ci) == KERN_SUCCESS) {
				uint64_t time = x.pth_user_time + x.pth_system_time;
				bool ran = x.pth_run_state == TH_STATE_RUNNING || (was[t].id == id.thread_id && was[t].time != time);

				was[t].id = id.thread_id;
				was[t].time = time;
				if (ran && look != 0 && thread_get_state(threads[t], ARM_THREAD_STATE64, (thread_state_t)&s, &cs) == KERN_SUCCESS) {
					uint64_t fp = arm_thread_state64_get_fp(s) & 0x7fffffffffull, frame[2];

					printf("@%llu %llu %s%s:", at, id.thread_id, x.pth_run_state == TH_STATE_RUNNING ? "running " : "ran ",
					    x.pth_name[0] ? x.pth_name : "-");
					say_address(arm_thread_state64_get_pc(s), slide);
					say_address(arm_thread_state64_get_lr(s), slide);
					for (unsigned f = 0; f < FRAMES && fp != 0 && (fp & 7) == 0; f++) {
						if (mach_vm_read_overwrite(task, fp, sizeof(frame), (mach_vm_address_t)frame, &got) != KERN_SUCCESS) {
							break;
						}
						say_address(frame[1], slide);
						if ((frame[0] & 0x7fffffffffull) <= fp) {
							break;
						}
						fp = frame[0] & 0x7fffffffffull;
					}
					printf("\n");
				}
			}
			mach_port_deallocate(mach_task_self(), threads[t]);
		}
		vm_deallocate(mach_task_self(), (vm_address_t)threads, n * sizeof(*threads));
	}
	return 0;
}
