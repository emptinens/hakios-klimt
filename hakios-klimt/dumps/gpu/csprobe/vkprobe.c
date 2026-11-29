/*
 * vkprobe: submit Vulkan work (fill buffer + fence + timeline semaphore
 * signal) through the stock libmali, then scan this process's own
 * /dev/mali0 CPU mappings for CS SYNC_* instruction words.
 * Read-only diagnostics.
 */
#include <vulkan/vulkan.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static sigjmp_buf jb;
static void on_fault(int sig) { (void)sig; siglongjmp(jb, 1); }

#define CK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { printf("%s -> %d\n", #x, r_); return 1; } } while (0)

static int vk_work(void)
{
	VkApplicationInfo ai = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_2 };
	VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &ai };
	VkInstance inst; CK(vkCreateInstance(&ici, NULL, &inst));
	uint32_t n = 1; VkPhysicalDevice pd; vkEnumeratePhysicalDevices(inst, &n, &pd);
	VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(pd, &pp);
	printf("device=%s api=%#x\n", pp.deviceName, pp.apiVersion);
	float prio = 1.0f;
	VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &prio };
	VkPhysicalDeviceVulkan12Features f12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .timelineSemaphore = VK_TRUE };
	VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f12, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci };
	VkDevice dev; CK(vkCreateDevice(pd, &dci, NULL, &dev));
	VkQueue q; vkGetDeviceQueue(dev, 0, 0, &q);

	VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 4096, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT };
	VkBuffer buf; CK(vkCreateBuffer(dev, &bci, NULL, &buf));
	VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, buf, &mr);
	VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
	uint32_t mt = 0;
	for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
		if ((mr.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) { mt = i; break; }
	VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = mt };
	VkDeviceMemory mem; CK(vkAllocateMemory(dev, &mai, NULL, &mem));
	CK(vkBindBufferMemory(dev, buf, mem, 0));

	VkCommandPoolCreateInfo cpci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = 0 };
	VkCommandPool pool; CK(vkCreateCommandPool(dev, &cpci, NULL, &pool));
	VkCommandBufferAllocateInfo cbai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
	VkCommandBuffer cb; CK(vkAllocateCommandBuffers(dev, &cbai, &cb));
	VkCommandBufferBeginInfo cbbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
	CK(vkBeginCommandBuffer(cb, &cbbi));
	vkCmdFillBuffer(cb, buf, 0, 4096, 0x1337beefu);
	CK(vkEndCommandBuffer(cb));

	VkSemaphoreTypeCreateInfo stci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE, .initialValue = 0 };
	VkSemaphoreCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &stci };
	VkSemaphore tl; CK(vkCreateSemaphore(dev, &sci, NULL, &tl));
	VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
	VkFence fence; CK(vkCreateFence(dev, &fci, NULL, &fence));

	for (uint64_t v = 1; v <= 3; v++) {
		VkTimelineSemaphoreSubmitInfo tsi = { .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .signalSemaphoreValueCount = 1, .pSignalSemaphoreValues = &v };
		VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &tsi, .commandBufferCount = 1, .pCommandBuffers = &cb, .signalSemaphoreCount = 1, .pSignalSemaphores = &tl };
		CK(vkQueueSubmit(q, 1, &si, fence));
		CK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 1000000000ULL));
		CK(vkResetFences(dev, 1, &fence));
	}
	uint64_t cur = 0; PFN_vkGetSemaphoreCounterValue gscv = (PFN_vkGetSemaphoreCounterValue)vkGetDeviceProcAddr(dev, "vkGetSemaphoreCounterValue"); if (gscv) gscv(dev, tl, &cur);
	uint32_t *m = NULL; vkMapMemory(dev, mem, 0, 4096, 0, (void **)&m);
	printf("timeline=%llu buf[0]=%#x\n", (unsigned long long)cur, m ? m[0] : 0xdeadu);
	return 0; /* keep everything alive so mappings stay */
}

int main(void)
{
	if (vk_work() != 0) return 1;
	signal(SIGSEGV, on_fault);
	signal(SIGBUS, on_fault);
	FILE *mf = fopen("/proc/self/maps", "r");
	char line[512];
	unsigned long regions = 0, hits = 0;
	while (fgets(line, sizeof line, mf)) {
		if (!strstr(line, "/dev/mali0")) continue;
		unsigned long a, b; char perm[8];
		if (sscanf(line, "%lx-%lx %7s", &a, &b, perm) != 3) continue;
		regions++;
		if (perm[0] != 'r' || b - a > (64UL << 20)) continue;
		volatile uint64_t *p = (volatile uint64_t *)a;
		size_t nw = (b - a) / 8;
		volatile size_t i = 0;
		while (i < nw) {
			if (sigsetjmp(jb, 1)) { i = (i | 511) + 1; continue; }
			for (; i < nw; i++) {
				uint64_t w = p[i];
				unsigned op = (unsigned)(w >> 56);
				/* SYNC_ADD32/SET32/WAIT32 (0x25-0x27), SYNC_ADD64/SET64/WAIT64 (0x33-0x35) */
				if (!((op >= 0x25 && op <= 0x27) || (op >= 0x33 && op <= 0x35))) continue;
				if (((w >> 53) & 7) != 0 || (w & 0xfff8ULL) != 0) continue;
				if (((w >> 32) & 0xff) > 0x5f || ((w >> 40) & 0xff) > 0x5f) continue;
				if (hits < 200) {
					printf("  G@%lx op=%#x word=%016llx | ctx:", a + i * 8, op, (unsigned long long)w);
					for (size_t k = (i > 5 ? i - 5 : 0); k <= i + 1 && k < nw; k++)
						printf(" %016llx", (unsigned long long)p[k]);
					printf("\n");
				}
				hits++;
			}
		}
	}
	fclose(mf);
	printf("mali0 regions=%lu sync_hits=%lu\n", regions, hits);
	return 0;
}
