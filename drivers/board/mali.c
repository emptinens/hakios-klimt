/*
 * mali: ARM Mali Valhall / Immortalis GPU bring-up behind MediaTek GPUEB (board: "gpu-mali").
 * Documentation/writing-a-driver.md has the rules and steps.
 *
 *   mali=1      a look: reads MFG0/GHPM/CLK_CFG_6/MBOX0 state (and GPU_ID if powered), writes nothing
 *   mali=2      wakes GPUEB via GHPM sequence and checks MFG0 power status
 *   mali=3      sends GPUFREQ POWER_ON IPI over MBOX0 and reads GPU_ID / SHADER_PRESENT
 */
#include <sys/sysctl.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <vm/memory_types.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>

#include "board.h"
#include "log.h"
#include "mmio.h"
#include "time.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern kern_return_t thread_terminate(thread_t thread);
extern addr64_t kvtophys(vm_offset_t addr);
extern vm_offset_t phystokv(addr64_t pa);
extern void flush_dcache64(addr64_t addr, unsigned count, int phys);
extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);
extern void hakios_lvts_read(uint32_t *cpu_raw, uint32_t *gpu_raw, uint32_t *soc_raw);

/* MT6991 (klimt) physical bases from phone.dts; to be moved into soc.dtsi mali { } once verified */
#define MALI_PHYS_BASE          0x48000000ULL
#define MALI_SIZE               0x480000ULL
#define MFG_SMMU_PHYS_BASE      0x48600000ULL
#define MFG_SMMU_SIZE           0x1000ULL
#define SMMU_IDR0               0x0000U
#define SMMU_CR0                0x0020U
#define SMMU_CR0ACK             0x0024U
#define SMMU_GBPA               0x0044U
#define MALI_GPU_ID             0x0000U
#define MALI_L2_FEATURES        0x0004U
#define MALI_MEM_FEATURES       0x0010U
#define MALI_MMU_FEATURES       0x0014U
#define MALI_GPU_IRQ_RAWSTAT    0x0020U
#define MALI_GPU_IRQ_CLEAR      0x0024U
#define MALI_GPU_COMMAND        0x0030U
#define MALI_GPU_STATUS         0x0034U
#define MALI_GPU_FAULTSTATUS    0x003cU
#define MALI_GPU_FAULTADDR_LO   0x0040U
#define MALI_GPU_FAULTADDR_HI   0x0044U
#define MALI_SHADER_PRESENT_LO  0x0100U
#define MALI_L2_PRESENT_LO      0x0120U
#define MALI_SHADER_READY_LO    0x0140U
#define MALI_TILER_READY_LO     0x0150U
#define MALI_L2_READY_LO        0x0160U
#define MALI_L2_PWRON_LO        0x01a0U
#define MALI_COHERENCY_ENABLE   0x0304U
#define MALI_L2_CONFIG          0x0048U
#define MALI_L2_CONFIG_ASN_HASH_EN (1U << 24)   /* panthor GPU_L2_CONFIG_ASN_HASH_ENABLE */
#define MALI_GPU_ASN_HASH       0x02c0U         /* 3 regs, GPU_ASN_HASH(n) = 0x2c0 + 4n */
#define MALI_MCU_CONTROL        0x0700U
#define MALI_MCU_STATUS         0x0704U
#define MALI_GPU_IRQ_MASK       0x0028U
#define MALI_GPU_IRQ_STATUS     0x002cU
#define MALI_JOB_IRQ_CLEAR      0x1004U
#define MALI_JOB_IRQ_MASK       0x1008U
#define MALI_JOB_IRQ_STATUS     0x100cU
#define MALI_MMU_IRQ_RAWSTAT    0x2000U
#define MALI_MMU_IRQ_CLEAR      0x2004U
#define MALI_MMU_IRQ_MASK       0x2008U
#define MALI_MMU_IRQ_STATUS     0x200cU
#define MALI_AS0_BASE           0x2400U
#define MALI_AS_TRANSTAB_LO     (MALI_AS0_BASE + 0x00U)
#define MALI_AS_TRANSTAB_HI     (MALI_AS0_BASE + 0x04U)
#define MALI_AS_MEMATTR_LO      (MALI_AS0_BASE + 0x08U)
#define MALI_AS_LOCKADDR_LO     (MALI_AS0_BASE + 0x10U)
#define MALI_AS_LOCKADDR_HI     (MALI_AS0_BASE + 0x14U)
#define MALI_AS_COMMAND         (MALI_AS0_BASE + 0x18U)
#define MALI_AS_FAULTSTATUS     (MALI_AS0_BASE + 0x1cU)
#define MALI_AS_FAULTADDR_LO    (MALI_AS0_BASE + 0x20U)
#define MALI_AS_FAULTADDR_HI    (MALI_AS0_BASE + 0x24U)
#define MALI_AS_STATUS          (MALI_AS0_BASE + 0x28U)
#define MALI_AS_TRANSCFG_LO     (MALI_AS0_BASE + 0x30U)
#define MALI_AS_TRANSCFG_HI     (MALI_AS0_BASE + 0x34U)
#define MALI_AS_REG(as, off)    (MALI_AS0_BASE + 0x40U * (uint32_t)(as) + (off))
#define MALI_CSF_KERNEL_DB0     0x80000U

#define MFG_RPC_PHYS_BASE       0x4b800000ULL
#define MFG_RPC_SIZE            0x1000ULL
#define MFG0_PWR_CON            0x0504U
#define MFG_RPC_DUMMY2          0x0658U
#define MFG_RPC_CTRL            0x0800U
#define MFG_RPC_STATUS          0x09a4U

#define CLK_CFG_6_PHYS_BASE     0x1c000000ULL
#define CLK_CFG_6_SIZE          0x1000ULL
#define CLK_CFG_6_VAL           0x0070U
#define CLK_CFG_6_SET           0x0074U
#define CLK_CFG_6_CLR           0x0078U

#define MBOX0_SRAM_PHYS_BASE    0x4b09f000ULL
#define MBOX0_SRAM_SIZE         0x1000ULL
#define MBOX0_GPR13_OFF         0x0d34U
#define MBOX0_LP_STATE_OFF      0x0d40U
#define MBOX0_SRAM_OFF          0x0d80U
#define MBOX0_GPUFREQ_SLOT_OFF  (MBOX0_SRAM_OFF + 16U)
#define MBOX0_SLEEP_SLOT_OFF    (MBOX0_SRAM_OFF + 0x30U)
#define MBOX0_GPUFREQ_RECV_OFF  (MBOX0_SRAM_OFF + 0xf0U)

#define MBOX0_REG_PHYS_BASE     0x4b170000ULL
#define MBOX0_REG_SIZE          0x1000ULL
#define MBOX0_SEND              0x0000U
#define MBOX0_SET               0x0004U
#define MBOX0_INIT              0x0008U
#define MBOX0_CLR               0x0074U
#define MBOX0_RECV              0x0078U

#define GPUFREQ_IPI_PIN         1U
#define SLEEP_IPI_PIN           2U
#define GPUFREQ_CMD_POWER_CTRL  6U
#define GPUFREQ_CMD_ACTIVE_CTRL 7U
#define SLEEP_IPI_MAGIC         0x55667788U

#define CSF_FW_FLAG_PROTECTED   (1U << 5)
/*
 * GLB_EVICTION_TIMER (GLB+0x90/0x94, req bit 16) is not used by panthor. 0 drops it from the request toggle set.
 * Set to 1 for a quick revert to the previous global init.
 */
#define MALI_GLB_EVICTION_TIMER 0
#if MALI_GLB_EVICTION_TIMER
#define CSF_GLB_REQ_CFG_MASK    0x0001000eU
#else
#define CSF_GLB_REQ_CFG_MASK    0x0000000eU
#endif
#define CSF_GLB_REQ_COUNTER_EN  (1U << 7)
#define CSF_GLB_REQ_IDLE_EN     (1U << 10)
/* panthor IDLE_HYSTERESIS_US (800) via panthor_fw_conv_timeout: arch timer source (13 MHz), ceil(us * Hz / 2^10 / 1e6) */
#define MALI_TIMER_HZ           13000000ULL
#define MALI_IDLE_TIMER_VAL     ((800ULL * MALI_TIMER_HZ + (1000000ULL << 10) - 1ULL) / (1000000ULL << 10))
#define CSF_GLB_ACK_IRQ_MASK    0x44810f1eU
#define CSF_GLB_VERSION_EXP     0x030a0000U

static vm_offset_t mali_base;
static vm_offset_t mfg_smmu;
static vm_offset_t mfg_rpc;
static vm_offset_t clk_cfg_6;
static vm_offset_t mbox0_sram;
static vm_offset_t mbox0_reg;
static vm_offset_t mali_pll;

static uint32_t level;
static bool mapped;

void hakios_mali_init(void);
void hakios_mali_quiesce(void);

static bool
mfg0_powered(uint32_t pwr_con)
{
	return (pwr_con >> 30) == 3U;
}

static void
look(void)
{
	uint32_t pwr_con = rd(mfg_rpc + MFG0_PWR_CON);
	uint32_t rpc_sta = rd(mfg_rpc + MFG_RPC_STATUS);
	uint32_t rpc_ctl = rd(mfg_rpc + MFG_RPC_CTRL);
	uint32_t clk6 = rd(clk_cfg_6 + CLK_CFG_6_VAL);
	uint32_t mb_init = rd(mbox0_reg + MBOX0_INIT);
	uint32_t mb_send = rd(mbox0_reg + MBOX0_SEND);
	uint32_t mb_recv = rd(mbox0_reg + MBOX0_RECV);

	hakios_say("mali: mfg0_pwr_con=%#x (on=%u) rpc_sta=%#x rpc_ctl=%#x clk6=%#x mbox(init=%#x send=%#x recv=%#x)\n",
	    pwr_con, mfg0_powered(pwr_con) ? 1U : 0U, rpc_sta, rpc_ctl, clk6, mb_init, mb_send, mb_recv);

	if (mfg0_powered(pwr_con)) {
		uint32_t gpu_id = rd(mali_base + MALI_GPU_ID);
		uint32_t shaders = rd(mali_base + MALI_SHADER_PRESENT_LO);
		hakios_say("mali: GPU_ID=%#x SHADER_PRESENT=%#x\n", gpu_id, shaders);
	}
}

static bool
wait_mask_clear(vm_offset_t reg, uint32_t mask, unsigned max_tries)
{
	for (unsigned i = 0; i < max_tries; i++) {
		if ((rd(reg) & mask) == 0) {
			return true;
		}
		sleep_us(10);
	}
	return false;
}

static void
dump_error_state(const char *stage)
{
	uint64_t as_faddr = ((uint64_t)rd(mali_base + MALI_AS_FAULTADDR_HI) << 32) |
	    rd(mali_base + MALI_AS_FAULTADDR_LO);
	uint64_t gpu_faddr = ((uint64_t)rd(mali_base + MALI_GPU_FAULTADDR_HI) << 32) |
	    rd(mali_base + MALI_GPU_FAULTADDR_LO);

	hakios_say("mali: [%s] err: rpc(504=%#x 9a4=%#x) mcu=%u gpu_fault=%#x(%#llx) as0_fault=%#x(%#llx) irq(gpu=%#x mmu=%#x)\n",
	    stage, rd(mfg_rpc + MFG0_PWR_CON), rd(mfg_rpc + MFG_RPC_STATUS),
	    rd(mali_base + MALI_MCU_STATUS), rd(mali_base + MALI_GPU_FAULTSTATUS), gpu_faddr,
	    rd(mali_base + MALI_AS_FAULTSTATUS), as_faddr,
	    rd(mali_base + MALI_GPU_IRQ_RAWSTAT), rd(mali_base + MALI_MMU_IRQ_RAWSTAT));
}

static bool
sleep_gpueb(bool require_lp0)
{
	uint32_t pwr_init = rd(mfg_rpc + MFG0_PWR_CON);
	uint32_t lp_init = rd(mbox0_sram + MBOX0_LP_STATE_OFF);

	if (!mfg0_powered(pwr_init)) {
		return true;
	}

	if (rd(mbox0_reg + MBOX0_RECV) & (1U << SLEEP_IPI_PIN)) {
		wr(mbox0_reg + MBOX0_CLR, 1U << SLEEP_IPI_PIN);
	}
	wr(mbox0_sram + MBOX0_SLEEP_SLOT_OFF + 0x00U, 0U);
	wr(mbox0_sram + MBOX0_SLEEP_SLOT_OFF + 0x04U, 0U);
	wr(mbox0_sram + MBOX0_SLEEP_SLOT_OFF + 0x08U, SLEEP_IPI_MAGIC);
	__asm__ volatile("dsb sy" ::: "memory");
	wr(mbox0_reg + MBOX0_SET, 1U << SLEEP_IPI_PIN);

	/* Measured ~110 us; 50 ms budget */
	for (unsigned i = 0; i < 5000; i++) {
		if (rd(mbox0_reg + MBOX0_RECV) & (1U << SLEEP_IPI_PIN)) {
			wr(mbox0_reg + MBOX0_CLR, 1U << SLEEP_IPI_PIN);
		}
		uint32_t p504 = rd(mfg_rpc + MFG0_PWR_CON);
		uint32_t lp = rd(mbox0_sram + MBOX0_LP_STATE_OFF);
		if ((p504 >> 30) == 0U && (!require_lp0 || lp == 0U)) {
			hakios_say("mali: sleep-ipi 0x504: %#x -> %#x (lp %#x -> %#x)\n",
			    pwr_init, p504, lp_init, lp);
			return true;
		}
		sleep_us(10);
	}

	hakios_say("mali: sleep-ipi timeout: 0x504=%#x rpc_sta=%#x lp=%#x mbox(send=%#x recv=%#x)\n",
	    rd(mfg_rpc + MFG0_PWR_CON), rd(mfg_rpc + MFG_RPC_STATUS),
	    rd(mbox0_sram + MBOX0_LP_STATE_OFF),
	    rd(mbox0_reg + MBOX0_SEND), rd(mbox0_reg + MBOX0_RECV));
	return false;
}

/* An eb_on timeout (GPUEB's LP state never reaches 1) redoes the sleep-ipi and the wake, this many times in all */
#define MALI_WAKE_ATTEMPTS      6U

static bool
wake_gpueb_once(bool require_lp, bool *eb_timeout)
{
	if (!sleep_gpueb(require_lp)) {
		return false;
	}

	uint32_t pwr_before = rd(mfg_rpc + MFG0_PWR_CON);
	if (mfg0_powered(pwr_before)) {
		return true;
	}

	sleep_us(100);
	if (!wait_mask_clear(mfg_rpc + MFG_RPC_STATUS, 0x100ffU, 5000)) {
		hakios_say("mali: ghpm timeout waiting rpc_sta==0 (0x9a4=%#x 0x504=%#x)\n",
		    rd(mfg_rpc + MFG_RPC_STATUS), rd(mfg_rpc + MFG0_PWR_CON));
		return false;
	}

	wr(clk_cfg_6 + CLK_CFG_6_CLR, 0x800000U);
	__asm__ volatile("dsb sy" ::: "memory");

	/* E2 GHPM ON pulse */
	wr(mfg_rpc + MFG_RPC_DUMMY2, rd(mfg_rpc + MFG_RPC_DUMMY2) | 1U);
	__asm__ volatile("dsb sy" ::: "memory");
	wr(mfg_rpc + MFG_RPC_CTRL, rd(mfg_rpc + MFG_RPC_CTRL) & ~4U);
	__asm__ volatile("dsb sy" ::: "memory");
	sleep_us(10);
	wr(mfg_rpc + MFG_RPC_CTRL, rd(mfg_rpc + MFG_RPC_CTRL) | 4U);
	__asm__ volatile("dsb sy" ::: "memory");
	sleep_us(10);
	wr(mfg_rpc + MFG_RPC_DUMMY2, rd(mfg_rpc + MFG_RPC_DUMMY2) & ~1U);
	__asm__ volatile("dsb sy" ::: "memory");

	/* Measured ~20 us; 100 ms budget */
	for (unsigned i = 0; i < 10000; i++) {
		uint32_t sta = rd(mfg_rpc + MFG_RPC_STATUS);
		uint32_t p504 = rd(mfg_rpc + MFG0_PWR_CON);
		uint32_t lp = rd(mbox0_sram + MBOX0_LP_STATE_OFF);
		bool ok = require_lp ? (mfg0_powered(p504) && lp == 1U) :
		    (mfg0_powered(p504) && (sta & 0xffU) == 0U);
		if (ok) {
			hakios_say("mali: eb_on 0x504: %#x -> %#x (rpc_sta=%#x lp=%#x)\n",
			    pwr_before, p504, sta, lp);
			return true;
		}
		sleep_us(10);
	}

	hakios_say("mali: eb_on timeout: 0x504=%#x rpc_sta=%#x lp=%#x ctrl=%#x dummy2=%#x\n",
	    rd(mfg_rpc + MFG0_PWR_CON), rd(mfg_rpc + MFG_RPC_STATUS),
	    rd(mbox0_sram + MBOX0_LP_STATE_OFF),
	    rd(mfg_rpc + MFG_RPC_CTRL), rd(mfg_rpc + MFG_RPC_DUMMY2));
	*eb_timeout = true;
	return false;
}

/* Bounded: a timed-out eb_on is retried from the sleep-ipi; any other failure is final */
static bool
wake_gpueb(bool require_lp)
{
	for (unsigned attempt = 1; attempt <= MALI_WAKE_ATTEMPTS; attempt++) {
		bool eb_timeout = false;
		if (wake_gpueb_once(require_lp, &eb_timeout)) {
			return true;
		}
		if (!eb_timeout || attempt == MALI_WAKE_ATTEMPTS) {
			return false;
		}
		hakios_say("mali: eb_on retry %u/%u\n", attempt + 1U, MALI_WAKE_ATTEMPTS);
	}
	return false;
}

static bool
send_gpufreq_ipi_words(uint32_t magic, uint32_t cmd, uint32_t w2, uint32_t w4, uint32_t w5, uint32_t w6, int32_t *ret_out)
{
	if (rd(mbox0_reg + MBOX0_RECV) & (1U << GPUFREQ_IPI_PIN)) {
		wr(mbox0_reg + MBOX0_CLR, 1U << GPUFREQ_IPI_PIN);
	}

	/* Match mtk_gpufreq_wrapper.ko gpufreq_ipi_to_gpueb: 8 words, magic at [0], cmd at [1], args at [2], [4], [5], [6] */
	wr(mbox0_sram + MBOX0_GPUFREQ_SLOT_OFF + 0x00U, magic);
	wr(mbox0_sram + MBOX0_GPUFREQ_SLOT_OFF + 0x04U, cmd);
	wr(mbox0_sram + MBOX0_GPUFREQ_SLOT_OFF + 0x08U, w2);
	wr(mbox0_sram + MBOX0_GPUFREQ_SLOT_OFF + 0x0cU, 0U);
	wr(mbox0_sram + MBOX0_GPUFREQ_SLOT_OFF + 0x10U, w4);
	wr(mbox0_sram + MBOX0_GPUFREQ_SLOT_OFF + 0x14U, w5);
	wr(mbox0_sram + MBOX0_GPUFREQ_SLOT_OFF + 0x18U, w6);
	wr(mbox0_sram + MBOX0_GPUFREQ_SLOT_OFF + 0x1cU, 0U);
	__asm__ volatile("dsb sy" ::: "memory");

	wr(mbox0_reg + MBOX0_SET, 1U << GPUFREQ_IPI_PIN);

	for (unsigned i = 0; i < 5000; i++) {
		uint32_t recv = rd(mbox0_reg + MBOX0_RECV);
		if (recv & (1U << GPUFREQ_IPI_PIN)) {
			int32_t ret = (int32_t)rd(mbox0_sram + MBOX0_GPUFREQ_RECV_OFF + 0x10U);
			wr(mbox0_reg + MBOX0_CLR, 1U << GPUFREQ_IPI_PIN);
			if (ret_out) {
				*ret_out = ret;
			}
			return true;
		}
		sleep_us(10);
	}
	hakios_say("mali: gpufreq cmd=%u arg=%u IPI timeout (send=%#x recv=%#x rpc_sta=%#x)\n",
	    cmd, w4, rd(mbox0_reg + MBOX0_SEND), rd(mbox0_reg + MBOX0_RECV),
	    rd(mfg_rpc + MFG_RPC_STATUS));
	return false;
}

static bool
send_gpufreq_ipi(uint32_t magic, uint32_t cmd, uint32_t arg, int32_t *ret_out)
{
	return send_gpufreq_ipi_words(magic, cmd, 0U, arg, 0U, 0U, ret_out);
}

/*
 * GPU frequency: the GPUEB commits an operating point (DUAL_COMMIT: the GPU's and the stacks' rows of its table, 1612 MHz
 * at row 0, 26 MHz less a row, 49 rows; default row 30 = 832 MHz, boot-arg mali_opp, 255: none). INIT_SHARED_MEM first, with
 * the GPUEB's shared block: 0xfc810000 (phone.dts "mblock-52-me_GPUEB_SHARED", no-map), which is outside the window XNU runs
 * in (hakios-klimt/klimt_display.c: 0x90000000 or 0x202000000), so no page of XNU's is given to the GPUEB.
 */
#define MALI_PLL_PHYS_BASE      0x4b810000ULL
#define MALI_PLL_SIZE           0x1000ULL
#define MALI_PLL_GPU_CON1       0x00cU          /* 0x4b81000c: the GPU's PLL; the stacks' at 0x4b81040c and 0x4b81080c */
#define MALI_PLL_STACK0_CON1    0x40cU
#define MALI_PLL_STACK1_CON1    0x80cU
#define GPUFREQ_CMD_INIT_SHARED_MEM 0U
#define GPUFREQ_CMD_DUAL_COMMIT 9U
#define GPUFREQ_SHARED_MEM_PA   0xfc810000ULL
#define GPUFREQ_SHARED_MEM_SIZE 0x4000U
#define MALI_OPP_DEFAULT        7U
#define MALI_OPP_OFF            255U
#define MALI_OPP_TOP_MHZ        1612U
#define MALI_OPP_STEP_MHZ       26U
#define MALI_OPP_ROWS           52U
#define MALI_CYCLE_COUNT_START  0x103U          /* GPU_COMMAND TIME (3), payload ENABLE (1): as stock mali_kbase writes it */
#define MALI_CYCLE_COUNT_LO     0x90U
#define MALI_CYCLE_COUNT_HI     0x94U
#define MALI_FREQ_IPI_NONE      (-9999)         /* a ret printed when the GPUEB did not answer */

static volatile uint8_t *gpufreq_shared_va;
static uint32_t mali_cur_gpu_opp = MALI_OPP_OFF;
static uint32_t mali_cur_stack_opp = MALI_OPP_OFF;
static uint32_t mali_gpueb_magic_cached;
static volatile uint32_t mali_dvfs_busy;
static bool mali_dvfs_disabled;
static unsigned mali_dvfs_idle_streak;
static unsigned mali_dvfs_slower;               /* looks in a row that asked for a lower clock */
#define MALI_DVFS_FLOOR         48U             /* the idle floor: 624 MHz, the stacks 364 */
#define MALI_FRAME_GOAL_US      6000U           /* of the 8333 us a frame has at 120 Hz: the rest is the CPU's and the display's */

void hakios_mali_gpufreq_status(uint32_t *fgpu_khz, uint32_t *fstack_khz, int32_t *temp_mc,
    uint32_t *opp_gpu, uint32_t *opp_stack);
int hakios_mali_set_opp(uint32_t gpu_opp, uint32_t stack_opp);
bool hakios_mali_dvfs_tick(uint32_t util_pct, uint32_t longest_us, bool woken);

static void
gpufreq_shared_map(void)
{
	if (gpufreq_shared_va == NULL) {
		vm_offset_t va = ml_io_map((vm_offset_t)GPUFREQ_SHARED_MEM_PA, GPUFREQ_SHARED_MEM_SIZE);
		if (va != 0) {
			gpufreq_shared_va = (volatile uint8_t *)va;
		}
	}
}

void
hakios_mali_gpufreq_status(uint32_t *fgpu_khz, uint32_t *fstack_khz, int32_t *temp_mc,
    uint32_t *opp_gpu, uint32_t *opp_stack)
{
	gpufreq_shared_map();
	if (gpufreq_shared_va == NULL) {
		if (fgpu_khz) *fgpu_khz = 0;
		if (fstack_khz) *fstack_khz = 0;
		if (temp_mc) *temp_mc = 0;
		if (opp_gpu) *opp_gpu = 0;
		if (opp_stack) *opp_stack = 0;
		return;
	}
	const volatile uint32_t *st = (const volatile uint32_t *)gpufreq_shared_va;
	if (opp_gpu) *opp_gpu = st[0x04U / 4U];
	if (opp_stack) *opp_stack = st[0x08U / 4U];
	if (temp_mc) *temp_mc = (int32_t)st[0x30U / 4U];
	if (fgpu_khz) *fgpu_khz = st[0x44U / 4U];
	if (fstack_khz) *fstack_khz = st[0x48U / 4U];
}

int
hakios_mali_set_opp(uint32_t gpu_opp, uint32_t stack_opp)
{
	if (mali_dvfs_disabled || mali_gpueb_magic_cached == 0U) {
		return -1;
	}
	if (gpu_opp >= MALI_OPP_ROWS) gpu_opp = MALI_OPP_ROWS - 1U;
	if (stack_opp >= MALI_OPP_ROWS) stack_opp = MALI_OPP_ROWS - 1U;
	if (gpu_opp == mali_cur_gpu_opp && stack_opp == mali_cur_stack_opp) {
		return 0;
	}
	if (__atomic_exchange_n(&mali_dvfs_busy, 1U, __ATOMIC_ACQUIRE) != 0U) {
		return 0;
	}
	int32_t ret = MALI_FREQ_IPI_NONE;
	bool sent = send_gpufreq_ipi_words(mali_gpueb_magic_cached, GPUFREQ_CMD_DUAL_COMMIT, 0U,
	    gpu_opp, stack_opp, 0U, &ret);
	if (sent && ret >= 0) {
		mali_cur_gpu_opp = gpu_opp;
		mali_cur_stack_opp = stack_opp;
		static unsigned dvfs_logs;
		if (dvfs_logs++ < 24U) {
			uint32_t fg = 0, fs = 0;
			int32_t tm = 0;
			hakios_mali_gpufreq_status(&fg, &fs, &tm, NULL, NULL);
			hakios_say("mali: dvfs opp=(%u,%u) shared=(%u,%u)kHz temp=%d\n",
			    gpu_opp, stack_opp, fg, fs, tm);
		}
	} else {
		static unsigned err_logs;
		if (err_logs++ < 4U) {
			hakios_say("mali: dvfs dual_commit(%u,%u) failed ret=%d\n",
			    gpu_opp, stack_opp, sent ? ret : MALI_FREQ_IPI_NONE);
		}
		if (!sent) {
			mali_dvfs_disabled = true;
		}
	}
	__atomic_store_n(&mali_dvfs_busy, 0U, __ATOMIC_RELEASE);
	return (sent && ret >= 0) ? 0 : -1;
}

void hakios_cputop_start(void);

/* Every 5 s of use, where the clock was: the share of the time at each speed asked for, and what held it back */
static void
mali_dvfs_account(uint32_t fstack_khz, int32_t temp, uint32_t longest_us, bool woken, bool hot)
{
	static uint64_t last, began;
	static uint64_t at[5], held;
	static uint32_t top_khz, longest, wakes, lines;
	uint64_t now = mach_absolute_time(), ns, all;
	unsigned k = mali_cur_stack_opp >= 43U ? 0U : mali_cur_stack_opp >= 30U ? 1U : mali_cur_stack_opp >= 14U ? 2U :
	    mali_cur_stack_opp >= 1U ? 3U : 4U;

	if (last != 0) {
		at[k] += now - last;
		held += hot ? now - last : 0;
	} else {
		began = now;
	}
	last = now;
	top_khz = fstack_khz > top_khz ? fstack_khz : top_khz;
	longest = longest_us > longest ? longest_us : longest;
	wakes += woken;
	all = now - began;
	absolutetime_to_nanoseconds(all, &ns);
	if (ns < 5ULL * NSEC_PER_SEC) {
		return;
	}
	if (lines < 48U && at[0] < all) {
		lines++;
		hakios_say("mali: clock of 5 s: idle %u%% 832 %u%% 1092 %u%% 1430 %u%% 1612 %u%%; stacks up to %u MHz, now %u; "
		    "woken %u; longest work %u us; held back by heat %u%%, temp %d\n", (uint32_t)(at[0] * 100U / all),
		    (uint32_t)(at[1] * 100U / all), (uint32_t)(at[2] * 100U / all), (uint32_t)(at[3] * 100U / all),
		    (uint32_t)(at[4] * 100U / all), top_khz / 1000U, fstack_khz / 1000U, wakes, longest,
		    (uint32_t)(held * 100U / all), temp);
	}
	/* asked for 1430 MHz or more and never given it: something in the GPUEB holds the stacks back; its status page says what */
	static bool said;
	if (!said && at[3] + at[4] > all / 4U && top_khz < 1400000U && gpufreq_shared_va != NULL) {
		const volatile uint32_t *st = (const volatile uint32_t *)gpufreq_shared_va;

		said = true;
		for (unsigned i = 0; i < 96U; i += 12U) {
			hakios_say("mali: gpueb status +%#x: %d %d %d %d %d %d %d %d %d %d %d %d\n", i * 4U, st[i], st[i + 1U], st[i + 2U],
			    st[i + 3U], st[i + 4U], st[i + 5U], st[i + 6U], st[i + 7U], st[i + 8U], st[i + 9U], st[i + 10U], st[i + 11U]);
		}
	}
	bzero(at, sizeof(at));
	held = 0;
	top_khz = longest = wakes = 0;
	began = now;
}

/* kern.hakios.gpu_opp_limit=ROW: no clock above that row of the GPUEB's table (0: none; 7 1430, 20 1092, 30 832, 43 494 MHz):
 * what a slower clock saves in heat and costs in frames is measured with it, over ssh */
static int mali_opp_limit;
SYSCTL_DECL(_kern_hakios);
SYSCTL_INT(_kern_hakios, OID_AUTO, gpu_opp_limit, CTLFLAG_RW | CTLFLAG_LOCKED, &mali_opp_limit, 0, "the fastest row of the GPU's clock table that may be asked for");

/*
 * A look at the clock, every 100 ms: util_pct of that time the GPU had work, the longest piece of which took longest_us.
 * woken: a frame came while the clock was at the idle floor, and does not wait for the next look (at 364 MHz it takes three
 * times as long, and so did the first dozen of every touch). True: the clock is at the idle floor.
 */
bool
hakios_mali_dvfs_tick(uint32_t util_pct, uint32_t longest_us, bool woken)
{
	static uint32_t ticked;

	/* (boot-arg cputop=S: BoardGPU.cpp starts it where the GPU is an Adreno) */
	if (__atomic_exchange_n(&ticked, 1U, __ATOMIC_RELAXED) == 0) {
		hakios_cputop_start();
	}
	uint32_t want_opp, min_opp = 0U, soc_raw = 0U;
	uint32_t fgpu = 0, fstack = 0;
	int32_t temp_raw = 0;

	if (mali_dvfs_disabled || mali_gpueb_magic_cached == 0U ||
	    mali_cur_gpu_opp == MALI_OPP_OFF) {
		return false;
	}
	hakios_mali_gpufreq_status(&fgpu, &fstack, &temp_raw, NULL, NULL);
	if (woken) {
		mali_dvfs_idle_streak = 5U;     /* (one frame alone: back at the floor after three quiet looks) */
		want_opp = mali_cur_gpu_opp < 20U ? mali_cur_gpu_opp : 20U;
	} else if (util_pct < 15U && longest_us <= MALI_FRAME_GOAL_US) {
		if (++mali_dvfs_idle_streak >= 8U) {
			want_opp = MALI_DVFS_FLOOR;
		} else {
			want_opp = mali_cur_gpu_opp < 20U ? mali_cur_gpu_opp : 20U;
		}
	} else {
		mali_dvfs_idle_streak = 0U;
		if (util_pct < 40U) {
			want_opp = 20U;         /* 1430 TOP / 1092 STACK */
		} else if (util_pct <= 75U) {
			want_opp = 7U;          /* 1430 TOP / 1430 STACK */
		} else {
			want_opp = 0U;          /* 1612 peak burst */
		}
		/* frames that would miss 120 Hz at this clock, however much of the time between them is free */
		if (longest_us > MALI_FRAME_GOAL_US) {
			uint32_t mhz = fstack != 0U ? fstack / 1000U : MALI_OPP_TOP_MHZ - MALI_OPP_STEP_MHZ * mali_cur_stack_opp;
			uint64_t need = (uint64_t)mhz * longest_us / MALI_FRAME_GOAL_US;

			if (need > 1430U) {
				want_opp = 0U;
			} else if (need > 1092U && want_opp > 7U) {
				want_opp = 7U;
			}
		}
	}
	/* faster at once; slower when three looks in a row ask for it (the idle floor counted its own) */
	if (want_opp > mali_cur_gpu_opp && want_opp != MALI_DVFS_FLOOR) {
		if (++mali_dvfs_slower < 3U) {
			want_opp = mali_cur_gpu_opp;
		} else {
			mali_dvfs_slower = 0U;
		}
	} else {
		mali_dvfs_slower = 0U;
	}

	if (temp_raw > 0) {
		int32_t temp_mc = (temp_raw < 200) ? temp_raw * 1000 : temp_raw;
		if (temp_mc >= 95000) min_opp = 43U;
		else if (temp_mc >= 91000) min_opp = 30U;
		else if (temp_mc >= 86000) min_opp = 20U;
		else if (temp_mc >= 80000) min_opp = 7U;
	} else {
		hakios_lvts_read(NULL, NULL, &soc_raw);
		if (soc_raw != 0U) {
			if (soc_raw < 0x37c0U) min_opp = 48U;
			else if (soc_raw < 0x3880U) min_opp = 43U;
			else if (soc_raw < 0x3940U) min_opp = 30U;
			else if (soc_raw < 0x3a20U) min_opp = 20U;
			else if (soc_raw < 0x3b00U) min_opp = 7U;
		}
	}

	if (mali_opp_limit > 0 && min_opp < (uint32_t)mali_opp_limit) {
		min_opp = (uint32_t)mali_opp_limit;
	}
	mali_dvfs_account(fstack, temp_raw, longest_us, woken, want_opp < min_opp);
	if (want_opp < min_opp) {
		want_opp = min_opp;
	}
	(void)hakios_mali_set_opp(want_opp, want_opp);
	return mali_cur_stack_opp >= MALI_DVFS_FLOOR;
}

/* a PLL's CON1 as its frequency in kHz: PCW * 26 MHz / 2^14, then 2^post */
static uint64_t
mali_pll_khz(uint32_t con1)
{
	uint64_t pcw = con1 & 0x3fffffULL;
	uint32_t post = (con1 >> 24) & 7U;

	return ((pcw * 26ULL * 1000ULL) >> 14) >> post;
}

static void
mali_pll_read(uint32_t khz[3])
{
	khz[0] = (uint32_t)mali_pll_khz(rd(mali_pll + MALI_PLL_GPU_CON1));
	khz[1] = (uint32_t)mali_pll_khz(rd(mali_pll + MALI_PLL_STACK0_CON1));
	khz[2] = (uint32_t)mali_pll_khz(rd(mali_pll + MALI_PLL_STACK1_CON1));
}

/* The GPU's cycle counter (64 bits: the high word read again, so the pair is whole; bounded) */
uint64_t hakios_mali_cycles(void);
uint64_t
hakios_mali_cycles(void)
{
	for (unsigned i = 0; i < 4U; i++) {
		uint32_t hi = rd(mali_base + MALI_CYCLE_COUNT_HI);
		uint32_t lo = rd(mali_base + MALI_CYCLE_COUNT_LO);

		if (rd(mali_base + MALI_CYCLE_COUNT_HI) == hi) {
			return ((uint64_t)hi << 32) | lo;
		}
	}
	return 0;
}

/* The GPU's clock in MHz over `us` microseconds (its cycle counter's rise per microsecond; 0 if it does not count) */
static uint32_t
mali_mhz_over(uint32_t us)
{
	uint64_t c0 = hakios_mali_cycles();
	uint64_t t0 = now_us();

	sleep_us(us);
	uint64_t c1 = hakios_mali_cycles();
	uint64_t t1 = now_us();
	return t1 > t0 ? (uint32_t)((c1 - c0) / (t1 - t0)) : 0U;
}

/* The cycle counter is started if it does not count (one command, then it runs on) */
static void
mali_cycles_start(void)
{
	uint64_t c0 = hakios_mali_cycles();

	sleep_us(100);
	if (hakios_mali_cycles() == c0) {
		wr(mali_base + MALI_GPU_COMMAND, MALI_CYCLE_COUNT_START);
	}
}

/* Boot: the GPU's operating point (see above). Never stops the GPU path: every answer is logged and the boot goes on. */
static void
mali_freq_setup(uint32_t magic)
{
	uint32_t opp = MALI_OPP_DEFAULT, khz[3], after[3], mhz_before, mhz_after = 0, target, sum = 0;
	int32_t ret = MALI_FREQ_IPI_NONE;
	bool sent;

	(void)PE_parse_boot_argn("mali_opp", &opp, sizeof(opp));
	mali_pll_read(khz);
	mali_cycles_start();
	mhz_before = mali_mhz_over(5000U);
	hakios_say("mali: freq before pll=(%u,%u,%u)kHz cyc=%uMHz\n", khz[0], khz[1], khz[2], mhz_before);
	if (opp >= MALI_OPP_ROWS) {
		hakios_say("mali: freq not changed (mali_opp=%u)\n", opp);
		return;
	}

	uint32_t fgpu = 0, fstack = 0, opp_gpu = 0, opp_stack = 0;
	int32_t temp = 0;

	mali_gpueb_magic_cached = magic;
	sent = send_gpufreq_ipi_words(magic, GPUFREQ_CMD_INIT_SHARED_MEM, 0U, (uint32_t)GPUFREQ_SHARED_MEM_PA,
	    (uint32_t)(GPUFREQ_SHARED_MEM_PA >> 32), GPUFREQ_SHARED_MEM_SIZE, &ret);
	hakios_say("mali: freq init ret=%d\n", sent ? ret : MALI_FREQ_IPI_NONE);

	ret = MALI_FREQ_IPI_NONE;
	sent = send_gpufreq_ipi_words(magic, GPUFREQ_CMD_DUAL_COMMIT, 0U, opp, opp, 0U, &ret);
	hakios_say("mali: freq commit idx=%u ret=%d\n", opp, sent ? ret : MALI_FREQ_IPI_NONE);
	if (sent && ret >= 0) {
		mali_cur_gpu_opp = opp;
		mali_cur_stack_opp = opp;
	}

	target = (opp >= 7U && opp <= 30U) ? 1430U : (MALI_OPP_TOP_MHZ - MALI_OPP_STEP_MHZ * opp);
	for (unsigned i = 0; i < 3U; i++) {
		sum += mali_mhz_over(5000U);
	}
	mhz_after = sum / 3U;
	mali_pll_read(after);
	hakios_mali_gpufreq_status(&fgpu, &fstack, &temp, &opp_gpu, &opp_stack);
	bool ok = (fgpu != 0U && fgpu >= target * 850U) ||
	    (mhz_after != 0U && mhz_after * 100U >= target * 85U && mhz_after * 100U <= target * 115U);
	hakios_say("mali: freq after shared=(%u,%u)kHz opp=(%u,%u) temp=%d cyc=%uMHz target=%uMHz ok=%u\n",
	    fgpu, fstack, opp_gpu, opp_stack, temp, mhz_after, target, ok ? 1U : 0U);
}

static bool
soft_reset_gpu(void)
{
	wr(mali_base + MALI_GPU_IRQ_CLEAR, 0xffffffffU);
	wr(mali_base + MALI_GPU_COMMAND, 0x101U); /* SOFT_RESET */
	for (unsigned i = 0; i < 10000; i++) {
		if (rd(mali_base + MALI_GPU_IRQ_RAWSTAT) & (1U << 8)) {
			wr(mali_base + MALI_GPU_IRQ_CLEAR, 0xffffffffU);
			return true;
		}
		sleep_us(10);
	}
	dump_error_state("soft_reset_timeout");
	return false;
}

static bool
send_gpufreq_power_cycle(void)
{
	uint32_t magic = rd(mbox0_sram + MBOX0_GPR13_OFF);
	int32_t ret0 = -1, ret1 = -1;

	hakios_say("mali: gpueb magic=%#x\n", magic);
	if (!send_gpufreq_ipi(magic, GPUFREQ_CMD_POWER_CTRL, 0U, &ret0)) {
		return false;
	}
	if (!send_gpufreq_ipi(magic, GPUFREQ_CMD_POWER_CTRL, 1U, &ret1)) {
		return false;
	}
	hakios_say("mali: gpufreq power_ctrl(0->1) ret=(%d, %d) 0x504=%#x\n",
	    ret0, ret1, rd(mfg_rpc + MFG0_PWR_CON));
	if (ret0 < 0 || ret1 < 0) {
		hakios_say("mali: gpufreq power_ctrl failed rpc_sta=%#x 0x504=%#x\n",
		    rd(mfg_rpc + MFG_RPC_STATUS), rd(mfg_rpc + MFG0_PWR_CON));
		return false;
	}
	return true;
}

static void
wr64(vm_offset_t reg, uint64_t val)
{
	wr(reg, (uint32_t)val);
	wr(reg + 4U, (uint32_t)(val >> 32));
}

static uint32_t
mali_page_hash32(const uint8_t *p)
{
	uint32_t h = 2166136261U;
	for (unsigned i = 0; i < 0x1000U; i += 4U) {
		uint32_t w = *(const uint32_t *)(p + i);
		h = (h ^ w) * 16777619U;
	}
	return h;
}

static void
mali_flush_range(const void *va, size_t len)
{
	uintptr_t p = (uintptr_t)va & ~(uintptr_t)63U;
	uintptr_t end = (uintptr_t)va + len;
	for (; p < end; p += 64U) {
		__asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
	}
	__asm__ volatile("dsb sy; isb" ::: "memory");
}

static void
mali_io_zero(void *dst, size_t len)
{
	volatile uint64_t *d64 = (volatile uint64_t *)dst;
	size_t n64 = len >> 3;
	for (size_t i = 0; i < n64; i++) {
		d64[i] = 0ULL;
	}
	volatile uint8_t *d8 = (volatile uint8_t *)(d64 + n64);
	for (size_t i = 0; i < (len & 7U); i++) {
		d8[i] = 0U;
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

static void
mali_io_copy(void *dst, const void *src, size_t len)
{
	volatile uint64_t *d64 = (volatile uint64_t *)dst;
	const uint8_t *s8 = (const uint8_t *)src;
	size_t n64 = len >> 3;
	for (size_t i = 0; i < n64; i++) {
		uint64_t v = 0;
		for (size_t b = 0; b < 8U; b++) {
			v |= (uint64_t)s8[i * 8U + b] << (b * 8U);
		}
		d64[i] = v;
	}
	volatile uint8_t *d8 = (volatile uint8_t *)(d64 + n64);
	for (size_t i = n64 * 8U; i < len; i++) {
		d8[i - n64 * 8U] = s8[i];
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

#define MALI_PAGE_SIZE          0x1000ULL
#define MALI_POOL_PHYS_BASE     0x200000000ULL
#define MALI_POOL_PAGES         512U
#define MALI_PT_PAGES_LIMIT     64U
#define MALI_FW_BLOCK_PAGES     240U
#define MALI_POOL_BYTES         (MALI_POOL_PAGES * MALI_PAGE_SIZE)

static vm_offset_t mali_pool_va;
static uint64_t mali_pool_pa;
static unsigned mali_pt_used;

static bool
mali_pool_init(void)
{
	if (mali_pool_va != 0) {
		mali_pt_used = 0;
		mali_io_zero((void *)mali_pool_va, MALI_POOL_BYTES);
		mali_flush_range((const void *)mali_pool_va, MALI_POOL_BYTES);
		return true;
	}
	mali_pool_pa = MALI_POOL_PHYS_BASE;
	mali_pool_va = ml_io_map_unmappable((vm_offset_t)mali_pool_pa, MALI_POOL_BYTES, VM_WIMG_IO);
	if (!mali_pool_va) {
		hakios_say("mali: ml_io_map_unmappable(%#llx) failed\n", mali_pool_pa);
		return false;
	}
	mali_io_zero((void *)mali_pool_va, MALI_POOL_BYTES);
	mali_flush_range((const void *)mali_pool_va, MALI_POOL_BYTES);
	mali_pt_used = 0;
	return true;
}

static uint64_t *
mali_alloc_pt_page(uint64_t *phys_out)
{
	if (!mali_pool_va || mali_pt_used >= MALI_PT_PAGES_LIMIT) {
		return NULL;
	}
	uint64_t off = (uint64_t)mali_pt_used * MALI_PAGE_SIZE;
	mali_pt_used++;
	if (phys_out) {
		*phys_out = mali_pool_pa + off;
	}
	return (uint64_t *)(mali_pool_va + off);
}

static bool
mali_mmu_map_page(uint64_t *pgd, uint64_t va, uint64_t pa, uint64_t leaf_flags)
{
	uint64_t *tbl = pgd;

	for (int lvl = 0; lvl < 3; lvl++) {
		unsigned idx = (unsigned)((va >> (39 - lvl * 9)) & 0x1ffU);
		uint64_t pte = tbl[idx];
		if ((pte & 3ULL) == 0ULL) {
			uint64_t next_pa = 0;
			uint64_t *next = mali_alloc_pt_page(&next_pa);
			if (!next) {
				return false;
			}
			tbl[idx] = (next_pa & ~0xfffULL) | 0x403ULL;
			mali_flush_range(&tbl[idx], sizeof(uint64_t));
			tbl = next;
		} else {
			uint64_t next_pa = pte & 0x0000fffffffff000ULL;
			tbl = (uint64_t *)(mali_pool_va + (next_pa - mali_pool_pa));
		}
	}
	unsigned idx3 = (unsigned)((va >> 12) & 0x1ffU);
	tbl[idx3] = (pa & 0x0000fffffffff000ULL) | leaf_flags;
	mali_flush_range(&tbl[idx3], sizeof(uint64_t));
	return true;
}

/* Clean + invalidate: for cacheable memory the GPU writes and the CPU then reads */
static void
mali_inval_range(const void *va, size_t len)
{
	uintptr_t p = (uintptr_t)va & ~(uintptr_t)63U;
	uintptr_t end = (uintptr_t)va + len;
	for (; p < end; p += 64U) {
		__asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
	}
	__asm__ volatile("dsb sy; isb" ::: "memory");
}

/*
 * A user address space (AS n >= 1): its own page tables in wired kernel memory (not the pool),
 * one kernel page per table. The GPU is not coherent here (COHERENCY_ENABLE = 0), so every
 * table write is cleaned to memory.
 */
/* AS(as) register `off` (moved near header) */
#define MALI_VM_TABLES_MAX      4096U   /* a table is 2 MB of address space: Mesa maps many buffers across it */

struct mali_vm {
	unsigned as;
	uint64_t *pgd;
	uint64_t pgd_pa;
	vm_offset_t tables[MALI_VM_TABLES_MAX];
	unsigned ntables;
};

/* Wired, zeroed, page-aligned kernel memory; size rounded to the kernel's page */
static void *
mali_kmem_alloc(size_t size)
{
	vm_offset_t va = 0;
	if (kmem_alloc(kernel_map, &va, round_page(size), KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return NULL;
	}
	mali_flush_range((const void *)va, round_page(size));
	return (void *)va;
}

static uint64_t *
mali_vm_table_new(struct mali_vm *vm, uint64_t *pa_out)
{
	if (vm->ntables >= MALI_VM_TABLES_MAX) {
		hakios_say("mali: vm out of tables (%u)\n", vm->ntables);
		return NULL;
	}
	uint64_t *t = (uint64_t *)mali_kmem_alloc(MALI_PAGE_SIZE);
	if (t == NULL) {
		return NULL;
	}
	vm->tables[vm->ntables++] = (vm_offset_t)t;
	*pa_out = (uint64_t)kvtophys((vm_offset_t)t);
	return t;
}

static bool
mali_vm_init(struct mali_vm *vm, unsigned as)
{
	memset(vm, 0, sizeof(*vm));
	vm->as = as;
	vm->pgd = mali_vm_table_new(vm, &vm->pgd_pa);
	return vm->pgd != NULL;
}

static bool
mali_vm_map_page(struct mali_vm *vm, uint64_t va, uint64_t pa, uint64_t leaf_flags)
{
	uint64_t *tbl = vm->pgd;
	for (int lvl = 0; lvl < 3; lvl++) {
		unsigned idx = (unsigned)((va >> (39 - lvl * 9)) & 0x1ffU);
		uint64_t pte = tbl[idx];
		if ((pte & 3ULL) == 0ULL) {
			uint64_t next_pa = 0;
			uint64_t *next = mali_vm_table_new(vm, &next_pa);
			if (next == NULL) {
				return false;
			}
			tbl[idx] = (next_pa & ~0xfffULL) | 0x403ULL;
			mali_flush_range(&tbl[idx], sizeof(uint64_t));
			tbl = next;
		} else {
			tbl = (uint64_t *)phystokv((addr64_t)(pte & 0x0000fffffffff000ULL));
		}
	}
	unsigned idx3 = (unsigned)((va >> 12) & 0x1ffU);
	tbl[idx3] = (pa & 0x0000fffffffff000ULL) | leaf_flags;
	mali_flush_range(&tbl[idx3], sizeof(uint64_t));
	return true;
}

/*
 * Map the physical run [pa, pa + size) at GPU va. The first page of each table goes the long way (it makes the tables
 * that are missing); the rest of that table is filled at once and its lines are cleaned together, with one barrier:
 * page by page, a surface of the whole screen was 3500 walks and 3500 barriers (fetch93: about an eighth of the window
 * server's CPU time went into mapping and unmapping).
 */
static bool
mali_vm_map_run(struct mali_vm *vm, uint64_t va, uint64_t pa, uint64_t size, uint64_t leaf_flags)
{
	while (size != 0) {
		const uint64_t first = (va >> 12) & 0x1ffU;
		const uint64_t room = 512U - first, want = size >> 12;
		const uint64_t n = want < room ? want : room;
		uint64_t *tbl = vm->pgd;

		if (!mali_vm_map_page(vm, va, pa, leaf_flags)) {
			return false;
		}
		for (int lvl = 0; lvl < 3; lvl++) {
			tbl = (uint64_t *)phystokv((addr64_t)(tbl[(va >> (39 - lvl * 9)) & 0x1ffU] & 0x0000fffffffff000ULL));
		}
		for (uint64_t i = 1; i < n; i++) {
			tbl[first + i] = ((pa + (i << 12)) & 0x0000fffffffff000ULL) | leaf_flags;
		}
		if (n > 1) {
			mali_flush_range(&tbl[first + 1], (n - 1) * sizeof(uint64_t));
		}
		va += n << 12;
		pa += n << 12;
		size -= n << 12;
	}
	return true;
}

/* Map wired kernel memory [kva, kva + size) at GPU va, 4 KiB at a time */
static bool
mali_vm_map_kmem(struct mali_vm *vm, uint64_t va, const void *kva, size_t size, uint64_t leaf_flags)
{
	for (size_t off = 0; off < size; off += MALI_PAGE_SIZE) {
		uint64_t pa = (uint64_t)kvtophys((vm_offset_t)kva + off);
		if (pa == 0 || !mali_vm_map_page(vm, va + off, pa, leaf_flags)) {
			return false;
		}
	}
	return true;
}

/* Point AS vm->as at the tables (as AS0 is: TRANSCFG, TRANSTAB, MEMATTR, UPDATE) */
static bool
mali_vm_enable(struct mali_vm *vm)
{
	if (!wait_mask_clear(mali_base + MALI_AS_REG(vm->as, 0x28U), 1U, 1000)) {
		return false;
	}
	wr64(mali_base + MALI_AS_REG(vm->as, 0x30U), 0x62000006ULL);          /* TRANSCFG */
	wr64(mali_base + MALI_AS_REG(vm->as, 0x00U), vm->pgd_pa);             /* TRANSTAB */
	wr64(mali_base + MALI_AS_REG(vm->as, 0x08U), 0x00084c8d888d8f88ULL);  /* MEMATTR */
	__asm__ volatile("dsb sy; isb" ::: "memory");
	wr(mali_base + MALI_AS_REG(vm->as, 0x18U), 1U);                       /* UPDATE */
	return wait_mask_clear(mali_base + MALI_AS_REG(vm->as, 0x28U), 1U, 10000);
}

/* Unmap AS vm->as (TRANSCFG unmapped, TRANSTAB 0, UPDATE). Each wait is bounded by polls and by 50 ms. */
static bool
mali_as_disable(unsigned as)
{
	uint64_t deadline = now_us() + 50000ULL;
	for (unsigned i = 0; i < 5000U && now_us() < deadline; i++) {
		if ((rd(mali_base + MALI_AS_REG(as, 0x28U)) & 1U) == 0U) {
			break;
		}
		sleep_us(10);
	}
	if ((rd(mali_base + MALI_AS_REG(as, 0x28U)) & 1U) != 0U) {
		return false;
	}
	wr64(mali_base + MALI_AS_REG(as, 0x30U), 0ULL);                       /* TRANSCFG: unmapped */
	wr64(mali_base + MALI_AS_REG(as, 0x00U), 0ULL);                       /* TRANSTAB */
	wr(mali_base + MALI_AS_REG(as, 0x18U), 1U);                           /* UPDATE */
	for (unsigned i = 0; i < 5000U && now_us() < deadline; i++) {
		if ((rd(mali_base + MALI_AS_REG(as, 0x28U)) & 1U) == 0U) {
			return true;
		}
		sleep_us(10);
	}
	return false;
}

static bool
csf_seg_layout(uint32_t va_start, uint64_t *sec_off_out, uint64_t *flags_out)
{
	switch (va_start) {
	case 0x000000U:
		*sec_off_out = 0x00000ULL;
		*flags_out = 0x4d7ULL | (1ULL << 54); /* RO + NC + SH + NX */
		return true;
	case 0x400000U:
		*sec_off_out = 0x10000ULL;
		*flags_out = 0x4c3ULL | (1ULL << 54); /* RO + WB + NX */
		return true;
	case 0x410000U:
		*sec_off_out = 0x20000ULL;
		*flags_out = 0x4c3ULL | (1ULL << 54); /* RO + WB + NX */
		return true;
	case 0x800000U:
		*sec_off_out = 0x30000ULL;
		*flags_out = 0x4d7ULL; /* RO + NC + SH + EXEC */
		return true;
	case 0xc00000U:
		*sec_off_out = 0x50000ULL;
		*flags_out = 0x4d7ULL | (1ULL << 54); /* RO + NC + SH + NX */
		return true;
	case 0x1000000U:
		*sec_off_out = 0x60000ULL;
		*flags_out = 0x4c3ULL | (1ULL << 54); /* RO + WB + NX */
		return true;
	case 0x2000000U:
		*sec_off_out = 0xa0000ULL;
		*flags_out = 0x443ULL | (1ULL << 54); /* RW + WB + NX */
		return true;
	case 0x4000000U:
		*sec_off_out = 0xe0000ULL;
		*flags_out = 0x65bULL | (1ULL << 54); /* shared RW + WB + SH + NX */
		return true;
	default:
		return false;
	}
}

static uint32_t
csf_read_gpu_u32(uint64_t *pgd, uint64_t gpu_va, bool *ok_out)
{
	uint64_t pa = pgd[0] & 0x0000fffffffff000ULL;
	unsigned idx[3] = {
		(unsigned)((gpu_va >> 30) & 0x1ffU),
		(unsigned)((gpu_va >> 21) & 0x1ffU),
		(unsigned)((gpu_va >> 12) & 0x1ffU),
	};
	for (int lvl = 0; lvl < 3; lvl++) {
		if (pa < mali_pool_pa || pa >= mali_pool_pa + MALI_POOL_BYTES) {
			if (ok_out) {
				*ok_out = false;
			}
			return 0U;
		}
		const volatile uint64_t *tbl = (const volatile uint64_t *)(mali_pool_va + (pa - mali_pool_pa));
		uint64_t pte = tbl[idx[lvl]];
		if ((pte & 3ULL) != 3ULL) {
			if (ok_out) {
				*ok_out = false;
			}
			return 0U;
		}
		pa = pte & 0x0000fffffffff000ULL;
	}
	if (pa < mali_pool_pa || pa >= mali_pool_pa + MALI_POOL_BYTES) {
		if (ok_out) {
			*ok_out = false;
		}
		return 0U;
	}
	if (ok_out) {
		*ok_out = true;
	}
	return *(const volatile uint32_t *)(mali_pool_va + (pa - mali_pool_pa) + (gpu_va & 0xfffU));
}

static void
csf_write_gpu_u32(uint64_t *pgd, uint64_t gpu_va, uint32_t val)
{
	uint64_t pa = pgd[0] & 0x0000fffffffff000ULL;
	unsigned idx[3] = {
		(unsigned)((gpu_va >> 30) & 0x1ffU),
		(unsigned)((gpu_va >> 21) & 0x1ffU),
		(unsigned)((gpu_va >> 12) & 0x1ffU),
	};
	for (int lvl = 0; lvl < 3; lvl++) {
		if (pa < mali_pool_pa || pa >= mali_pool_pa + MALI_POOL_BYTES) {
			return;
		}
		const volatile uint64_t *tbl = (const volatile uint64_t *)(mali_pool_va + (pa - mali_pool_pa));
		uint64_t pte = tbl[idx[lvl]];
		if ((pte & 3ULL) != 3ULL) {
			return;
		}
		pa = pte & 0x0000fffffffff000ULL;
	}
	if (pa < mali_pool_pa || pa >= mali_pool_pa + MALI_POOL_BYTES) {
		return;
	}
	*(volatile uint32_t *)(mali_pool_va + (pa - mali_pool_pa) + (gpu_va & 0xfffU)) = val;
}

static bool
global_init_on_boot(vm_offset_t glb_in_va, vm_offset_t glb_out_va)
{
	volatile uint32_t *glb_in = (volatile uint32_t *)glb_in_va;
	volatile uint32_t *glb_out = (volatile uint32_t *)glb_out_va;
	uint32_t core_mask = rd(mali_base + MALI_SHADER_PRESENT_LO);

	mali_flush_range((const void *)glb_out_va, PAGE_SIZE);
	uint32_t ack0 = glb_out[0];
	uint32_t req = (glb_in[0] & ~CSF_GLB_REQ_CFG_MASK) |
	    ((ack0 & CSF_GLB_REQ_CFG_MASK) ^ CSF_GLB_REQ_CFG_MASK);
	/* panthor: IDLE_EN and COUNTER_EN are set (level bits, not toggled) */
	req |= CSF_GLB_REQ_IDLE_EN | CSF_GLB_REQ_COUNTER_EN;
#if !MALI_GLB_EVICTION_TIMER
	req &= ~(1U << 16);                                           /* no eviction timer request */
#endif

	glb_in[0x18U / 4U] = core_mask;                               /* GLB_ALLOC_EN_LO */
	glb_in[0x1cU / 4U] = 0U;                                      /* GLB_ALLOC_EN_HI */
	glb_in[0x14U / 4U] = 0x0013d620U;                             /* GLB_PWROFF_TIMER: 100ms @ 13MHz */
	glb_in[0x88U / 4U] = (glb_in[0x88U / 4U] & ~1U) | 1U;         /* GLB_PWROFF_TIMER_CONFIG no_modifier=1 */
	glb_in[0x10U / 4U] = 0x00271000U;                             /* GLB_PROGRESS_TIMER: panthor 2560000 (5 s, >> 10) */
	glb_in[0x80U / 4U] = (uint32_t)MALI_IDLE_TIMER_VAL;           /* GLB_IDLE_TIMER: panthor 800 us, arch timer source */
	glb_in[0x84U / 4U] = glb_in[0x84U / 4U] & ~(1U << 9);         /* GLB_IDLE_TIMER_CONFIG SLEEP_ON_IDLE=0 */
#if MALI_GLB_EVICTION_TIMER
	glb_in[0x90U / 4U] = 0x03197500U;                             /* GLB_EVICTION_TIMER: 4000ms @ 13MHz */
	glb_in[0x94U / 4U] = (glb_in[0x94U / 4U] & ~1U) | 1U;         /* GLB_EVICTION_TIMER_CONFIG no_modifier=1 */
#endif
	glb_in[0x04U / 4U] = CSF_GLB_ACK_IRQ_MASK;                    /* GLB_ACK_IRQ_MASK */
	glb_in[0x00U / 4U] = req;                                     /* GLB_REQ */
	mali_flush_range((const void *)glb_in_va, PAGE_SIZE);
	__asm__ volatile("dsb sy; isb" ::: "memory");

	wr(mali_base + MALI_CSF_KERNEL_DB0, 1U);

	/* Measured ~62 us; 10 ms budget */
	uint32_t ack = 0;
	bool ack_ok = false;
	for (unsigned i = 0; i < 1000; i++) {
		mali_flush_range((const void *)glb_out_va, 64U);
		ack = glb_out[0];
		if ((ack & CSF_GLB_REQ_CFG_MASK) == (req & CSF_GLB_REQ_CFG_MASK)) {
			ack_ok = true;
			break;
		}
		sleep_us(10);
	}

	if (!ack_ok) {
		hakios_say("mali: global_init timeout req=%#x ack=%#x\n", req, ack);
		dump_error_state("global_init");
		return false;
	}

	hakios_say("mali: global_init ACK=%#x MCU_STATUS=%u TILER_READY=%#x SHADER_READY=%#x\n",
	    ack, rd(mali_base + MALI_MCU_STATUS),
	    rd(mali_base + MALI_TILER_READY_LO), rd(mali_base + MALI_SHADER_READY_LO));
	hakios_say("mali: glb GLB_REQ=%#x GLB_ACK=%#x idle_timer=%#x progress_timer=%#x\n", glb_in[0], glb_out[0],
	    glb_in[0x80U / 4U], glb_in[0x10U / 4U]);
	hakios_say("mali: asn_hash=%#x %#x %#x L2_CONFIG=%#x\n", rd(mali_base + MALI_GPU_ASN_HASH),
	    rd(mali_base + MALI_GPU_ASN_HASH + 4U), rd(mali_base + MALI_GPU_ASN_HASH + 8U), rd(mali_base + MALI_L2_CONFIG));
	return true;
}

static void
csf_c1_discovery(uint64_t *pgd, vm_offset_t shared_iface_va, vm_offset_t glb_out_va)
{
	const volatile uint32_t *sh = (const volatile uint32_t *)shared_iface_va;
	const volatile uint32_t *glb_out = (const volatile uint32_t *)glb_out_va;

	uint32_t mcu_sta = rd(mali_base + MALI_MCU_STATUS);
	uint32_t glb_ver = sh[0x00U / 4U];
	uint32_t glb_ack = glb_out[0x00U / 4U];
	uint32_t glb_fatal = glb_out[0x10U / 4U];
	hakios_say("mali: c1 entry MCU_STATUS=%u GLB_VERSION=%#x GLB_ACK=%#x GLB_FATAL_STATUS=%#x\n",
	    mcu_sta, glb_ver, glb_ack, glb_fatal);
	if (mcu_sta != 1U || glb_ack != 0x0001000eU || glb_fatal != 0U) {
		hakios_say("mali: c1 aborted: entry criteria not met\n");
		return;
	}

	uint32_t glb_feat = sh[0x04U / 4U];
	uint32_t glb_in_va32 = sh[0x08U / 4U];
	uint32_t glb_out_va32 = sh[0x0cU / 4U];
	uint32_t grp_num = sh[0x10U / 4U];
	uint32_t grp_stride = sh[0x14U / 4U];
	uint32_t prfcnt_sz = sh[0x18U / 4U];
	uint32_t instr_feat = sh[0x1cU / 4U];
	hakios_say("mali: c1 glb ver=%#x feat=%#x in_va=%#x out_va=%#x grp_num=%u grp_stride=%#x prfcnt=%#x instr=%#x\n",
	    glb_ver, glb_feat, glb_in_va32, glb_out_va32, grp_num, grp_stride, prfcnt_sz, instr_feat);

	if (grp_num == 0U || grp_num > 31U) {
		hakios_say("mali: c1 invalid grp_num=%u\n", grp_num);
		return;
	}

	for (uint32_t i = 0; i < grp_num; i++) {
		uint64_t gva = 0x4000000ULL + 0x1000ULL + (uint64_t)i * grp_stride;
		bool ok = true;
		uint32_t g_feat = csf_read_gpu_u32(pgd, gva + 0x00U, &ok);
		uint32_t g_in = csf_read_gpu_u32(pgd, gva + 0x04U, &ok);
		uint32_t g_out = csf_read_gpu_u32(pgd, gva + 0x08U, &ok);
		uint32_t g_susp = csf_read_gpu_u32(pgd, gva + 0x0cU, &ok);
		uint32_t g_protm = csf_read_gpu_u32(pgd, gva + 0x10U, &ok);
		uint32_t s_num = csf_read_gpu_u32(pgd, gva + 0x14U, &ok);
		uint32_t s_stride = csf_read_gpu_u32(pgd, gva + 0x18U, &ok);
		hakios_say("mali: c1 grp[%u] ok=%u feat=%#x in=%#x out=%#x susp=%#x protm=%#x s_num=%u s_stride=%#x\n",
		    i, ok ? 1U : 0U, g_feat, g_in, g_out, g_susp, g_protm, s_num, s_stride);
		if (!ok) {
			break;
		}
		uint32_t s_lim = s_num <= 32U ? s_num : 32U;
		for (uint32_t j = 0; j < s_lim; j++) {
			uint64_t sva = gva + 0x40ULL + (uint64_t)j * s_stride;
			bool sok = true;
			uint32_t s_feat = csf_read_gpu_u32(pgd, sva + 0x00U, &sok);
			uint32_t s_in = csf_read_gpu_u32(pgd, sva + 0x04U, &sok);
			uint32_t s_out = csf_read_gpu_u32(pgd, sva + 0x08U, &sok);
			hakios_say("mali: c1 grp[%u].cs[%u] ok=%u feat=%#x in=%#x out=%#x\n",
			    i, j, sok ? 1U : 0U, s_feat, s_in, s_out);
			if (!sok) {
				break;
			}
		}
	}

	hakios_say("mali: c1 exit MCU_STATUS=%u GLB_FATAL_STATUS=%#x gpu_fault=%#x as0_fault=%#x\n",
	    rd(mali_base + MALI_MCU_STATUS), glb_out[0x10U / 4U],
	    rd(mali_base + MALI_GPU_FAULTSTATUS), rd(mali_base + MALI_AS_FAULTSTATUS));
}

#define CSF_FWLOG_DATA_VA    0x9000000ULL
#define CSF_FWLOG_PTRS_VA    0x9011000ULL
#define CSF_FWLOG_POOL_BASE  (MALI_PT_PAGES_LIMIT + MALI_FW_BLOCK_PAGES + 48U)
#define CSF_FWLOG_PAGES      17U
#define CSF_FWLOG_SIZE_BYTES (CSF_FWLOG_PAGES * 0x1000U)

#define CSF_TL_DATA_VA       0x9020000ULL
#define CSF_TL_PTRS_VA       0x9030000ULL
#define CSF_TL_POOL_BASE     (CSF_FWLOG_POOL_BASE + CSF_FWLOG_PAGES + 1U)
#define CSF_TL_PAGES         16U
#define CSF_TL_SIZE_BYTES    (CSF_TL_PAGES * 0x1000U)

static uint32_t
csf_dump_fwlog(uint64_t *pgd, const char *tag, uint32_t from_off)
{
	bool ok = true;
	uint32_t ins = csf_read_gpu_u32(pgd, CSF_FWLOG_PTRS_VA, &ok);
	uint32_t ext = csf_read_gpu_u32(pgd, CSF_FWLOG_PTRS_VA + 0x40ULL, &ok);
	hakios_say("mali: fwlog[%s] ins=%#x ext=%#x from=%#x desc=(%#x %#x %#x %#x verb=%#x en=%#x)\n",
	    tag, ins, ext, from_off,
	    csf_read_gpu_u32(pgd, 0x410034ULL, &ok),
	    csf_read_gpu_u32(pgd, 0x410038ULL, &ok),
	    csf_read_gpu_u32(pgd, 0x41003cULL, &ok),
	    csf_read_gpu_u32(pgd, 0x410040ULL, &ok),
	    csf_read_gpu_u32(pgd, 0x411604ULL, &ok),
	    csf_read_gpu_u32(pgd, 0x411608ULL, &ok));

	if (ins >= CSF_FWLOG_SIZE_BYTES || from_off >= CSF_FWLOG_SIZE_BYTES) {
		return ins;
	}
	uint32_t len = (ins >= from_off) ? (ins - from_off) : (CSF_FWLOG_SIZE_BYTES - from_off + ins);
	if (len == 0U) {
		return ins;
	}

	char line[161];
	uint32_t lpos = 0;
	uint32_t cur_word_off = ~0U;
	uint32_t cur_word = 0U;
	for (uint32_t i = 0; i < len; i++) {
		uint32_t pos = (from_off + i) % CSF_FWLOG_SIZE_BYTES;
		uint32_t woff = pos & ~3U;
		if (woff != cur_word_off) {
			cur_word = csf_read_gpu_u32(pgd, CSF_FWLOG_DATA_VA + woff, &ok);
			cur_word_off = woff;
		}
		uint8_t ch = (uint8_t)((cur_word >> ((pos & 3U) * 8U)) & 0xffU);
		if (ch == '\n' || ch == '\0') {
			if (lpos > 0U) {
				line[lpos] = '\0';
				hakios_say("mali: fwlog[%s] | %s\n", tag, line);
				lpos = 0U;
			}
		} else {
			if (lpos >= sizeof(line) - 1U) {
				line[lpos] = '\0';
				hakios_say("mali: fwlog[%s] | %s\n", tag, line);
				lpos = 0U;
			}
			line[lpos++] = (ch >= 0x20U && ch <= 0x7eU) ? (char)ch : '.';
		}
	}
	if (lpos > 0U) {
		line[lpos] = '\0';
		hakios_say("mali: fwlog[%s] | %s\n", tag, line);
	}
	return ins;
}

#if 1 /* v14 stall diagnostic: suspend-buffer dump */
static void
v12_dump_susp_buf(const char *tag, const volatile uint32_t *susp_cpu, uint32_t total_words, bool full_dump)
{
	mali_flush_range((const void *)susp_cpu, 7U * MALI_PAGE_SIZE);
	__asm__ volatile("dsb sy; isb" ::: "memory");
	uint32_t nz = 0;
	for (uint32_t i = 0; i < total_words; i++) {
		if (susp_cpu[i] != 0U) {
			nz++;
		}
	}
	hakios_say("mali: %s nz=%u/%u\n", tag, nz, total_words);
	if (!full_dump) {
		__asm__ volatile("dsb sy" ::: "memory");
		return;
	}
	for (uint32_t i = 0; i < total_words; i++) {
		if (susp_cpu[i] != 0U) {
			hakios_say("mali: v12 susp off=%#x val=%#x\n", i * 4U, susp_cpu[i]);
		}
	}
	/* Hex dump +-64 bytes around each cluster of non-zero words */
	uint32_t total_bytes = total_words * 4U;
	uint32_t i = 0;
	while (i < total_words) {
		if (susp_cpu[i] == 0U) {
			i++;
			continue;
		}
		uint32_t first_off = i * 4U;
		uint32_t last_off = first_off;
		uint32_t j = i + 1U;
		while (j < total_words && (j * 4U) <= last_off + 128U) {
			if (susp_cpu[j] != 0U) {
				last_off = j * 4U;
			}
			j++;
		}
		uint32_t c_start = (first_off >= 64U) ? ((first_off - 64U) & ~15U) : 0U;
		uint32_t c_end = (last_off + 68U + 15U) & ~15U;
		if (c_end > total_bytes) {
			c_end = total_bytes;
		}
		hakios_say("mali: v12 cluster [%#x..%#x)\n", c_start, c_end);
		for (uint32_t off = c_start; off < c_end; off += 16U) {
			uint32_t w = off / 4U;
			hakios_say("mali: v12 cl +%04x: %08x %08x %08x %08x\n",
			    off, susp_cpu[w], susp_cpu[w + 1U], susp_cpu[w + 2U], susp_cpu[w + 3U]);
		}
		i = j;
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

static bool
v11_phase2_suspend(uint64_t *pgd, uint64_t csg_in_va, uint64_t csg_out_va, uint64_t cs_out_va,
    volatile uint32_t *glb_in, const volatile uint32_t *glb_out)
{
	bool ok = true;
	hakios_say("mali: v11b phase2 SUSPEND start\n");
	uint32_t p2_csg_in0 = csf_read_gpu_u32(pgd, csg_in_va + 0x00U, &ok);
	uint32_t p2_csg_ack_prev = csf_read_gpu_u32(pgd, csg_out_va + 0x00U, &ok);

	/* STATUS_UPDATE before suspend while slot is active, toggling bit 5 relative to csg_ack */
	uint32_t su2_req = (p2_csg_in0 & ~0x20U) | ((~p2_csg_ack_prev) & 0x20U);
	csf_write_gpu_u32(pgd, csg_in_va + 0x00U, su2_req);
	glb_in[0x08U / 4U] = glb_out[0x08U / 4U] ^ 1U;
	__asm__ volatile("dsb sy; isb" ::: "memory");
	wr(mali_base + MALI_CSF_KERNEL_DB0, 1U);
	bool su2_ok = false;
	uint32_t su2_ack = p2_csg_ack_prev;
	uint64_t deadline = now_us() + 50000ULL;
	for (unsigned i = 0; i < 500U && now_us() < deadline; i++) {
		su2_ack = csf_read_gpu_u32(pgd, csg_out_va + 0x00U, &ok);
		if ((su2_ack & 0x20U) == (su2_req & 0x20U)) {
			su2_ok = true;
			break;
		}
		sleep_us(100);
	}
	if (!su2_ok) {
		hakios_say("mali: TIMEOUT phase2_status_update last_ack=%#x\n", su2_ack);
	}

	uint32_t susp_req = (su2_req & ~0x7U) | 2U;
	p2_csg_ack_prev = su2_ack;
	csf_write_gpu_u32(pgd, csg_in_va + 0x00U, susp_req);
	glb_in[0x08U / 4U] = glb_out[0x08U / 4U] ^ 1U;
	__asm__ volatile("dsb sy; isb" ::: "memory");
	wr(mali_base + MALI_CSF_KERNEL_DB0, 1U);
	hakios_say("mali: v11 p2 susp_req=%#x ack_start=%#x\n", susp_req, p2_csg_ack_prev);

	bool susp_ack_ok = false;
	uint32_t susp_ack_final = p2_csg_ack_prev;
	deadline = now_us() + 1000000ULL;
	for (unsigned i = 0; i < 100U && now_us() < deadline; i++) {
		sleep_us(10000);
		uint32_t ack = csf_read_gpu_u32(pgd, csg_out_va + 0x00U, &ok);
		if (ack != p2_csg_ack_prev) {
			hakios_say("mali: v11 p2 t=%ums CSG_ACK %#x -> %#x\n",
			    (i + 1U) * 10U, p2_csg_ack_prev, ack);
			p2_csg_ack_prev = ack;
		}
		susp_ack_final = ack;
		if ((ack & 0x7U) == 2U) {
			susp_ack_ok = true;
			break;
		}
	}
	if (!susp_ack_ok) {
		hakios_say("mali: TIMEOUT phase2_suspend last_ack=%#x\n", susp_ack_final);
	}
	hakios_say("mali: v11 p2 susp_ok=%u ack=%#x csg_out 00=%#x 04=%#x 08=%#x 0c=%#x 10=%#x 14=%#x 18=%#x 1c=%#x 20=%#x 24=%#x\n",
	    susp_ack_ok ? 1U : 0U, susp_ack_final,
	    csf_read_gpu_u32(pgd, csg_out_va + 0x00U, &ok),
	    csf_read_gpu_u32(pgd, csg_out_va + 0x04U, &ok),
	    csf_read_gpu_u32(pgd, csg_out_va + 0x08U, &ok),
	    csf_read_gpu_u32(pgd, csg_out_va + 0x0cU, &ok),
	    csf_read_gpu_u32(pgd, csg_out_va + 0x10U, &ok),
	    csf_read_gpu_u32(pgd, csg_out_va + 0x14U, &ok),
	    csf_read_gpu_u32(pgd, csg_out_va + 0x18U, &ok),
	    csf_read_gpu_u32(pgd, csg_out_va + 0x1cU, &ok),
	    csf_read_gpu_u32(pgd, csg_out_va + 0x20U, &ok),
	    csf_read_gpu_u32(pgd, csg_out_va + 0x24U, &ok));
	hakios_say("mali: v11 p2 cs_out 00=%#x cmd=%#llx wait=%#x req_res=%#x sb=%#x blocked=%u fault=%#x fatal=%#x\n",
	    csf_read_gpu_u32(pgd, cs_out_va + 0x00U, &ok),
	    ((uint64_t)csf_read_gpu_u32(pgd, cs_out_va + 0x44U, &ok) << 32) |
	        csf_read_gpu_u32(pgd, cs_out_va + 0x40U, &ok),
	    csf_read_gpu_u32(pgd, cs_out_va + 0x48U, &ok),
	    csf_read_gpu_u32(pgd, cs_out_va + 0x4cU, &ok),
	    csf_read_gpu_u32(pgd, cs_out_va + 0x58U, &ok),
	    csf_read_gpu_u32(pgd, cs_out_va + 0x5cU, &ok),
	    csf_read_gpu_u32(pgd, cs_out_va + 0x80U, &ok),
	    csf_read_gpu_u32(pgd, cs_out_va + 0x84U, &ok));
	__asm__ volatile("dsb sy" ::: "memory");
	return susp_ack_ok;
}
#endif

#if 1 /* suspend/resume harness: H1e active */
static void
v11_phase4_resume(uint64_t *pgd, uint64_t csg_in_va, uint64_t csg_out_va, uint64_t uout_gpu_va,
    volatile uint32_t *glb_in, const volatile uint32_t *glb_out, uint32_t c4_insert)
{
	bool ok = true;
	hakios_say("mali: v11b phase4 RESUME start\n");
	/* C5 H1n: CSG_REQ_STATE_RESUME (3), not START (1): kbase program_csg_slot picks RESUME for suspended groups */
	uint32_t res_req = (csf_read_gpu_u32(pgd, csg_in_va + 0x00U, &ok) & ~0x7U) | 3U;
	csf_write_gpu_u32(pgd, csg_in_va + 0x00U, res_req);
	glb_in[0x08U / 4U] = glb_out[0x08U / 4U] ^ 1U;
	__asm__ volatile("dsb sy; isb" ::: "memory");
	wr(mali_base + MALI_CSF_KERNEL_DB0, 1U);

	bool res_ok = false;
	uint32_t res_ack = 0;
	uint64_t deadline = now_us() + 100000ULL;
	for (unsigned i = 0; i < 500U && now_us() < deadline; i++) {
		res_ack = csf_read_gpu_u32(pgd, csg_out_va + 0x00U, &ok);
		if ((res_ack & 0x7U) == 3U) {
			res_ok = true;
			break;
		}
		sleep_us(200);
	}
	hakios_say("mali: c5 h1n resume req=%#x ack=%#x ok=%d\n", res_req, res_ack, (int)res_ok);
	if (!res_ok) {
		hakios_say("mali: TIMEOUT phase4_resume last_ack=%#x\n", res_ack);
		return;
	}

	uint32_t p4_csg_dback = csf_read_gpu_u32(pgd, csg_out_va + 0x08U, &ok);
	csf_write_gpu_u32(pgd, csg_in_va + 0x08U, p4_csg_dback ^ 1U);
	__asm__ volatile("dsb sy; isb" ::: "memory");
	wr(mali_base + 0x90000U, 1U);

	uint64_t p4_extract = 0;
	uint32_t p4_sh_seen = 0;
	deadline = now_us() + 500000ULL;
	for (unsigned i = 0; i < 50U && now_us() < deadline; i++) {
		sleep_us(10000);
		p4_sh_seen |= rd(mali_base + MALI_SHADER_READY_LO);
		p4_extract = ((uint64_t)csf_read_gpu_u32(pgd, uout_gpu_va + 0x04U, &ok) << 32) |
		    csf_read_gpu_u32(pgd, uout_gpu_va + 0x00U, &ok);
		if (p4_extract == (uint64_t)c4_insert) {
			break;
		}
	}
	if (p4_extract != (uint64_t)c4_insert) {
		hakios_say("mali: TIMEOUT phase4_kick last_extract=%#llx\n", p4_extract);
	}
	uint32_t p4_ep_cur = csf_read_gpu_u32(pgd, csg_out_va + 0x10U, &ok);
	hakios_say("mali: v11 p4 res_req=%#x res_ack=%#x extract=%#llx ep_cur=%#x sh_seen=%#x sh_now=%#x\n",
	    res_req, res_ack, p4_extract, p4_ep_cur, p4_sh_seen, rd(mali_base + MALI_SHADER_READY_LO));
	__asm__ volatile("dsb sy" ::: "memory");
}
#endif

static void
csf_setup_shader_page(volatile uint8_t *cpu, uint64_t gpu_va, uint64_t out_va, uint64_t magic)
{
	volatile uint64_t *bin = (volatile uint64_t *)(cpu + 0x000U);
	bin[0] = 0x0091c00000000080ULL; /* MOV.i32 r0, u0 (out_va lo) */
	bin[1] = 0x0091c10000000081ULL; /* MOV.i32 r1, u1 (out_va hi) */
	bin[2] = 0x0091c20000000082ULL; /* MOV.i32 r2, u2 (magic lo) */
	bin[3] = 0x0091c30000000083ULL; /* MOV.i32 r3, u3 (magic hi) */
	bin[4] = 0x0061420428000000ULL; /* STORE.i64.slot0 @r0:r1, r2:r3, offset:0 */
	bin[5] = 0x0800c00000000000ULL; /* NOP.wait0 */
	bin[6] = 0x7800c00000000000ULL; /* NOP.end */

	/* Shader Program Descriptor (32B @ +0x100) */
	volatile uint32_t *spd = (volatile uint32_t *)(cpu + 0x100U);
	spd[0] = (8U << 0) | (1U << 4) | (2U << 30); /* Type=Shader(8), Stage=Compute(1), RegAlloc=32(2) */
	spd[1] = (1U << 16);                         /* Preload=0, Max Warps=1 */
	spd[2] = (uint32_t)(gpu_va + 0x000U);
	spd[3] = (uint32_t)((gpu_va + 0x000U) >> 32);
	spd[4] = spd[5] = spd[6] = spd[7] = 0U;

	/* Local Storage / TSD (32B @ +0x140) */
	volatile uint32_t *tsd = (volatile uint32_t *)(cpu + 0x140U);
	tsd[0] = 0U;    /* TLS Size = 0 */
	tsd[1] = 0x1fU; /* WLS Instances = No Workgroup Mem (log2(0x80000000) = 31) */
	for (unsigned i = 2; i < 8U; i++) {
		tsd[i] = 0U;
	}

	/* FAU / Push Uniforms (16B @ +0x180): u0:u1 = out_va, u2:u3 = magic */
	volatile uint64_t *fau = (volatile uint64_t *)(cpu + 0x180U);
	fau[0] = out_va;
	fau[1] = magic;
	mali_flush_range((const void *)cpu, MALI_PAGE_SIZE);
}

static unsigned
csf_emit_compute_job(volatile uint64_t *ring_cpu, unsigned idx, uint64_t c4_gpu_va, uint32_t fau_off)
{
	ring_cpu[idx++] = (34ULL << 56) | 1ULL;                                              /* REQ_RESOURCE Compute=1 */
	ring_cpu[idx++] = (28ULL << 56) | (0ULL << 32) | 3ULL;                               /* SET_STATE_IMM32 SB_SEL_EP=3 */
	ring_cpu[idx++] = (1ULL << 56)  | (0ULL << 48) | 0ULL;                               /* MOVE48 r0:r1, SRT=0 */
	ring_cpu[idx++] = (2ULL << 56)  | (8ULL << 48) | (uint32_t)(c4_gpu_va + fau_off);    /* MOVE32 r8, FAU_LO */
	ring_cpu[idx++] = (2ULL << 56)  | (9ULL << 48) | (2U << 24);                         /* MOVE32 r9, FAU_HI (2 slots) */
	ring_cpu[idx++] = (1ULL << 56)  | (16ULL << 48) | (c4_gpu_va + 0x100U);              /* MOVE48 r16:r17, SPD */
	ring_cpu[idx++] = (1ULL << 56)  | (24ULL << 48) | (c4_gpu_va + 0x140U);              /* MOVE48 r24:r25, TSD */
	ring_cpu[idx++] = (2ULL << 56)  | (32ULL << 48) | 0ULL;                              /* MOVE32 r32, GLOBAL_ATTR_OFF=0 */
	ring_cpu[idx++] = (2ULL << 56)  | (33ULL << 48) | 0ULL;                              /* MOVE32 r33, WG_SIZE=(1,1,1) */
	ring_cpu[idx++] = (2ULL << 56)  | (34ULL << 48) | 0ULL;                              /* MOVE32 r34, JOB_OFFSET_X=0 */
	ring_cpu[idx++] = (2ULL << 56)  | (35ULL << 48) | 0ULL;                              /* MOVE32 r35, JOB_OFFSET_Y=0 */
	ring_cpu[idx++] = (2ULL << 56)  | (36ULL << 48) | 0ULL;                              /* MOVE32 r36, JOB_OFFSET_Z=0 */
	ring_cpu[idx++] = (2ULL << 56)  | (37ULL << 48) | 1ULL;                              /* MOVE32 r37, JOB_SIZE_X=1 */
	ring_cpu[idx++] = (2ULL << 56)  | (38ULL << 48) | 1ULL;                              /* MOVE32 r38, JOB_SIZE_Y=1 */
	ring_cpu[idx++] = (2ULL << 56)  | (39ULL << 48) | 1ULL;                              /* MOVE32 r39, JOB_SIZE_Z=1 */
	ring_cpu[idx++] = (4ULL << 56)  | (4ULL << 16) | 1ULL;                               /* RUN_COMPUTE inc=1, axis=X, ep_limit=4 */
	ring_cpu[idx++] = (3ULL << 56)  | (0x8ULL << 16);                                    /* WAIT sb_mask=bit3 */
	return idx;
}

/* C5 H2c: Mesa-style completion signal after the job's WAIT */
static unsigned
csf_emit_h2c_tail(volatile uint64_t *ring_cpu, unsigned idx, uint64_t sync_gpu_va)
{
	ring_cpu[idx++] = (28ULL << 56) | (2ULL << 32) | 3ULL;                               /* SET_STATE_IMM32 SB_SEL_DEFERRED=3 */
	ring_cpu[idx++] = (1ULL << 56)  | (0ULL << 48) | sync_gpu_va;                        /* MOVE48 r0:r1, sync object */
	ring_cpu[idx++] = (1ULL << 56)  | (2ULL << 48) | 1ULL;                               /* MOVE48 r2:r3, 1 */
	ring_cpu[idx++] = 0x2500000200000000ULL;                                             /* C5 H2f: SYNC_ADD32 [r0:r1] += r2, scope System, defer-immediate; SYNC_ADD64 gave fatal 0x3349 in every form, libmali emits only SYNC_ADD32 */
	return idx;
}

/*
 * Interrupts. GIC INTIDs from the stock device tree (mali@48000000: JOB, MMU, GPU = SPI 606, 605,
 * 604, level-high). A handler only reads its block's STATUS, clears what it read, records it and
 * wakes the waiter; everything else (CSG_IRQ_ACK, fault handling) is done in thread context.
 * GPU_IRQ is unmasked for GPU_FAULT only: RESET_COMPLETED and the other GPU bits stay polled.
 */
#define MALI_INTID_JOB          638U
#define MALI_INTID_MMU          637U
#define MALI_INTID_GPU          636U
#define MALI_GPU_IRQ_FAULT      (1U << 0)

extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_mask(uint32_t intid);

static bool mali_irq_attached;
static unsigned mali_bind_count;     /* completed csf_c2_bind_queue runs (the first one starts the service) */
static uint32_t mali_irq_job_count, mali_irq_mmu_count, mali_irq_gpu_count;
static uint32_t mali_irq_job_bits, mali_irq_mmu_bits, mali_irq_gpu_bits;
static uint32_t mali_irq_mmu_faultstatus;   /* AS0 FAULTSTATUS seen at MMU interrupts, OR-ed */
static int mali_irq_event;

#define MALI_IRQ_STORM          20000U  /* max IRQs per 100 ms window before masking */
static uint64_t mali_irq_win_start_us;
static uint32_t mali_irq_win_count;

static void
mali_irq_handler(__unused void *context, uint32_t intid)
{
	uint32_t st;
	uint64_t now = now_us();
	uint64_t w0 = __atomic_load_n(&mali_irq_win_start_us, __ATOMIC_RELAXED);
	if (w0 == 0ULL || now - w0 >= 100000ULL) {
		__atomic_store_n(&mali_irq_win_start_us, now, __ATOMIC_RELAXED);
		__atomic_store_n(&mali_irq_win_count, 1U, __ATOMIC_RELAXED);
	} else if (__atomic_add_fetch(&mali_irq_win_count, 1U, __ATOMIC_RELAXED) > MALI_IRQ_STORM) {
		/* fail-safe: genuine 100ms interrupt storm */
		wr(mali_base + MALI_JOB_IRQ_MASK, 0U);
		wr(mali_base + MALI_MMU_IRQ_MASK, 0U);
		wr(mali_base + MALI_GPU_IRQ_MASK, 0U);
	}
	if (intid == MALI_INTID_JOB) {
		st = rd(mali_base + MALI_JOB_IRQ_STATUS);
		wr(mali_base + MALI_JOB_IRQ_CLEAR, st);
		__atomic_fetch_or(&mali_irq_job_bits, st, __ATOMIC_RELAXED);
		__atomic_fetch_add(&mali_irq_job_count, 1U, __ATOMIC_RELEASE);
	} else if (intid == MALI_INTID_MMU) {
		st = rd(mali_base + MALI_MMU_IRQ_STATUS);
		uint32_t as_mask = st & 0xffffU;
		for (unsigned as = 0; as < 16U && as_mask != 0U; as++) {
			if (as_mask & (1U << as)) {
				__atomic_fetch_or(&mali_irq_mmu_faultstatus,
				    rd(mali_base + MALI_AS_REG(as, 0x1cU)), __ATOMIC_RELAXED);
			}
		}
		wr(mali_base + MALI_MMU_IRQ_CLEAR, st);
		__atomic_fetch_or(&mali_irq_mmu_bits, st, __ATOMIC_RELAXED);
		__atomic_fetch_add(&mali_irq_mmu_count, 1U, __ATOMIC_RELEASE);
	} else {
		st = rd(mali_base + MALI_GPU_IRQ_STATUS) & MALI_GPU_IRQ_FAULT;
		wr(mali_base + MALI_GPU_IRQ_CLEAR, st);
		__atomic_fetch_or(&mali_irq_gpu_bits, st, __ATOMIC_RELAXED);
		__atomic_fetch_add(&mali_irq_gpu_count, 1U, __ATOMIC_RELEASE);
	}
	thread_wakeup((event_t)&mali_irq_event);
}

static bool
mali_irq_attach(void)
{
	static const uint32_t intids[3] = { MALI_INTID_JOB, MALI_INTID_MMU, MALI_INTID_GPU };
	wr(mali_base + MALI_JOB_IRQ_MASK, 0U);
	wr(mali_base + MALI_MMU_IRQ_MASK, 0U);
	wr(mali_base + MALI_GPU_IRQ_MASK, 0U);
	/* Attach the lines once; a re-run after a recovery only rewrites the masks below */
	for (unsigned i = 0; i < 3U && !mali_irq_attached; i++) {
		kern_return_t kr = gic_v3_spi_attach(intids[i], false, mali_irq_handler, NULL);
		if (kr != KERN_SUCCESS) {
			hakios_say("mali: irq attach %u failed kr=%d\n", intids[i], kr);
			return false;
		}
	}
	mali_irq_attached = true;
	wr(mali_base + MALI_JOB_IRQ_CLEAR, 0xffffffffU);
	wr(mali_base + MALI_MMU_IRQ_CLEAR, 0xffffffffU);
	wr(mali_base + MALI_GPU_IRQ_CLEAR, MALI_GPU_IRQ_FAULT);
	wr(mali_base + MALI_JOB_IRQ_MASK, 0xffffffffU);
	wr(mali_base + MALI_MMU_IRQ_MASK, 0xffffffffU);
	wr(mali_base + MALI_GPU_IRQ_MASK, MALI_GPU_IRQ_FAULT);
	hakios_say("mali: irq attached job=%u mmu=%u gpu=%u\n", MALI_INTID_JOB, MALI_INTID_MMU, MALI_INTID_GPU);
	return true;
}

/*
 * Sleep until the next JOB interrupt or timeout_us, whichever first. Without the interrupts
 * attached it is a plain sleep. Acknowledges group 0's CSG_IRQ_REQ afterwards (thread context).
 */
static void
mali_irq_wait(uint64_t *pgd, uint64_t timeout_us)
{
	if (!mali_irq_attached) {
		sleep_us(timeout_us);
		return;
	}
	uint32_t seen = __atomic_load_n(&mali_irq_job_count, __ATOMIC_ACQUIRE);
	assert_wait_timeout((event_t)&mali_irq_event, THREAD_UNINT, (uint32_t)timeout_us, NSEC_PER_USEC);
	if (__atomic_load_n(&mali_irq_job_count, __ATOMIC_ACQUIRE) != seen) {
		clear_wait(current_thread(), THREAD_AWAKENED);
	} else {
		(void)thread_block(THREAD_CONTINUE_NULL);
	}
	bool ok = true;
	uint32_t irq_req = csf_read_gpu_u32(pgd, 0x4007000ULL + 0x0cU, &ok);   /* group 0 CSG_IRQ_REQ */
	if (ok) {
		csf_write_gpu_u32(pgd, 0x4003000ULL + 0x0cU, irq_req);             /* CSG_IRQ_ACK */
	}
}

/* Group 0's CS interface windows (C1 discovery: in stride 0x80, out stride 0x100) */
#define CSF_G0_CS_IN(csi)   (0x4003400ULL + (uint64_t)(csi) * 0x80ULL)
#define CSF_G0_CS_OUT(csi)  (0x4007200ULL + (uint64_t)(csi) * 0x100ULL)
#define CSF_USER_DB(n)      (MALI_CSF_KERNEL_DB0 + (uint32_t)(n) * 0x10000U)

/*
 * CS interface words not used before: TILER_OOM in CS_REQ/CS_ACK, heap_start/heap_end in CS input, the heap's
 * stats and address in CS output (panthor_fw.h's layout; the ring, user I/O and fault words match it)
 */
#define CS_REQ_TILER_OOM        (1U << 26)
#define CS_REQ_FAULT            (1U << 31)
#define CS_IN_HEAP_START        0x20U
#define CS_IN_HEAP_END          0x28U
#define CS_OUT_STATUS_WAIT      0x18U
#define CS_OUT_HEAP_VT_START    0xc0U
#define CS_OUT_HEAP_VT_END      0xc4U
#define CS_OUT_HEAP_FRAG_END    0xccU
#define CS_OUT_HEAP_ADDRESS     0xd0U

/*
 * GLB_DB_REQ bit `slot` toggled against its ack (GLB_DB_ACK): the request means "CSG slot `slot` has work".
 * Only that bit is written: a request still pending for another slot stays pending (writing the whole
 * register as ack ^ bit cleared it, so a kick for one client could cancel another client's kick).
 */
static void
csf_glb_db_toggle(volatile uint32_t *glb_in, const volatile uint32_t *glb_out, unsigned slot)
{
	const uint32_t bit = 1U << slot;
	const uint32_t req = glb_in[0x08U / 4U];
	const uint32_t ack = glb_out[0x08U / 4U];
	glb_in[0x08U / 4U] = (req & ~bit) | ((ack ^ bit) & bit);
}

/*
 * Kernel doorbell for CS csi of CSG slot `slot`: CSG_DB_REQ bit csi toggled against CSG_DB_ACK (only that bit),
 * GLB_DB_REQ bit slot toggled against its ack (only that bit), then the kernel doorbell page (panthor's
 * panthor_fw_ring_csg_doorbells). Group 0's kick and every other slot's kick take this one path.
 */
static void
csf_g0_ring_cs(uint64_t *pgd, unsigned slot, uint64_t csg_in_va, uint64_t csg_out_va,
    volatile uint32_t *glb_in, const volatile uint32_t *glb_out, unsigned csi)
{
	bool ok = true;
	const uint32_t cbit = 1U << csi;
	const uint32_t dback = csf_read_gpu_u32(pgd, csg_out_va + 0x08U, &ok);
	const uint32_t dreq = csf_read_gpu_u32(pgd, csg_in_va + 0x08U, &ok);
	csf_write_gpu_u32(pgd, csg_in_va + 0x08U, (dreq & ~cbit) | ((dback ^ cbit) & cbit));
	csf_glb_db_toggle(glb_in, glb_out, slot);
	__asm__ volatile("dsb sy; isb" ::: "memory");
	wr(mali_base + MALI_CSF_KERNEL_DB0, 1U);
}

/*
 * Bind and start CS csi of the running group 0 (r49 program_cs + kernel doorbell): ring, user I/O,
 * user doorbell db_nr, CS_REQ START + IDLE_ENABLE. Waits (bounded) for CS_ACK state START.
 */
static bool
csf_g0_start_cs(uint64_t *pgd, uint64_t csg_in_va, uint64_t csg_out_va,
    volatile uint32_t *glb_in, const volatile uint32_t *glb_out, unsigned csi,
    uint64_t ring_va, uint32_t ring_size, uint64_t uin_va, uint64_t uout_va, uint32_t db_nr)
{
	bool ok = true;
	const uint64_t in = CSF_G0_CS_IN(csi), out = CSF_G0_CS_OUT(csi);
	csf_write_gpu_u32(pgd, in + 0x10U, (uint32_t)ring_va);
	csf_write_gpu_u32(pgd, in + 0x14U, (uint32_t)(ring_va >> 32));
	csf_write_gpu_u32(pgd, in + 0x18U, ring_size);
	csf_write_gpu_u32(pgd, in + 0x30U, (uint32_t)uin_va);
	csf_write_gpu_u32(pgd, in + 0x34U, (uint32_t)(uin_va >> 32));
	csf_write_gpu_u32(pgd, in + 0x38U, (uint32_t)uout_va);
	csf_write_gpu_u32(pgd, in + 0x3cU, (uint32_t)(uout_va >> 32));
	csf_write_gpu_u32(pgd, in + 0x04U, (db_nr << 8) | 0U);                   /* CS_CONFIG: user db, prio 0 */
	for (uint32_t off = 0x40U; off <= 0x54U; off += 4U) {
		csf_write_gpu_u32(pgd, in + off, 0U);                             /* no heap context */
	}
	csf_write_gpu_u32(pgd, in + 0x0cU, 0xffffffffU);                         /* CS_ACK_IRQ_MASK */
	uint32_t ack0 = csf_read_gpu_u32(pgd, out + 0x00U, &ok);
	csf_write_gpu_u32(pgd, in + 0x00U, (ack0 & 0x80000000U) | 0x1500U | 1U); /* START + IDLE_ENABLE */
	csf_g0_ring_cs(pgd, 0U, csg_in_va, csg_out_va, glb_in, glb_out, csi);

	uint32_t ack = 0;
	uint64_t deadline = now_us() + 100000ULL;
	for (unsigned i = 0; i < 1000U && now_us() < deadline; i++) {
		ack = csf_read_gpu_u32(pgd, out + 0x00U, &ok);
		if ((ack & 0x7U) == 1U) {
			return true;
		}
		sleep_us(100);
	}
	hakios_say("mali: TIMEOUT cs%u start CS_ACK=%#x\n", csi, ack);
	return false;
}

/* Poll a CS's extract until it reaches insert (bounded by iterations and deadline) */
static uint64_t
csf_poll_extract(uint64_t *pgd, uint64_t uout_va, uint32_t insert, uint64_t budget_us)
{
	bool ok = true;
	uint64_t ext = 0;
	uint64_t deadline = now_us() + budget_us;
	for (unsigned i = 0; i < 1000U && now_us() < deadline; i++) {
		ext = ((uint64_t)csf_read_gpu_u32(pgd, uout_va + 0x04U, &ok) << 32) |
		    csf_read_gpu_u32(pgd, uout_va + 0x00U, &ok);
		if (ext == (uint64_t)insert) {
			break;
		}
		mali_irq_wait(pgd, 2000ULL);
	}
	return ext;
}

/*
 * C6: a group whose memory is a user address space. After C5 has left slot 0 suspended, slot 0
 * is programmed afresh (START) with CSG_CONFIG = AS1; ring, descriptors and outputs are wired
 * kernel memory mapped only in AS1 (user VAs at 0x10000000). User I/O stays at csg_reg[0] in the
 * MCU's AS0, as kbase keeps it. One compute job + SYNC_ADD32.
 */
static void
csf_c6_user_vm(uint64_t *pgd, volatile uint32_t *glb_in, const volatile uint32_t *glb_out,
    uint64_t uin_gpu_va, uint64_t uout_gpu_va, volatile uint8_t *uin_cpu, volatile uint8_t *uout_cpu,
    uint64_t susp_gpu_va, uint64_t protm_gpu_va)
{
	const uint64_t csg_in_va = 0x4003000ULL, csg_out_va = 0x4007000ULL;
	const uint64_t cs_in_va = CSF_G0_CS_IN(0), cs_out_va = CSF_G0_CS_OUT(0);
	const uint64_t ring_va = 0x10000000ULL, desc_va = 0x10010000ULL, data_va = 0x10020000ULL;
	const uint64_t leaf_rw = 0x65bULL | (1ULL << 54), leaf_rwx = 0x65bULL;
	const uint64_t magic = 0xc6c6c6c6a51a51a1ULL;
	bool ok = true;

	static struct mali_vm vm;
	volatile uint64_t *ring = (volatile uint64_t *)mali_kmem_alloc(0x4000U);
	volatile uint8_t *desc = (volatile uint8_t *)mali_kmem_alloc(MALI_PAGE_SIZE);
	volatile uint64_t *data = (volatile uint64_t *)mali_kmem_alloc(MALI_PAGE_SIZE);
	if (ring == NULL || desc == NULL || data == NULL || !mali_vm_init(&vm, 1U) ||
	    !mali_vm_map_kmem(&vm, ring_va, (const void *)ring, 0x4000U, leaf_rw) ||
	    !mali_vm_map_kmem(&vm, desc_va, (const void *)desc, MALI_PAGE_SIZE, leaf_rwx) ||
	    !mali_vm_map_kmem(&vm, data_va, (const void *)data, MALI_PAGE_SIZE, leaf_rw) ||
	    !mali_vm_enable(&vm)) {
		hakios_say("mali: c6 ok=0 setup failed (tables=%u)\n", vm.ntables);
		return;
	}

	csf_setup_shader_page(desc, desc_va, data_va + 0x00ULL, magic);
	mali_flush_range((const void *)desc, MALI_PAGE_SIZE);
	unsigned n = csf_emit_compute_job(ring, 0U, desc_va, 0x180U);
	n = csf_emit_h2c_tail(ring, n, data_va + 0x08ULL);
	const uint32_t insert = n * 8U;
	mali_flush_range((const void *)ring, 0x4000U);

	/* fresh user I/O for the new queue */
	mali_io_zero((void *)uin_cpu, MALI_PAGE_SIZE);
	mali_io_zero((void *)uout_cpu, MALI_PAGE_SIZE);
	csf_write_gpu_u32(pgd, uin_gpu_va + 0x00U, insert);
	__asm__ volatile("dsb sy; isb" ::: "memory");

	/* CS0 (r49 program_cs) */
	csf_write_gpu_u32(pgd, cs_in_va + 0x10U, (uint32_t)ring_va);
	csf_write_gpu_u32(pgd, cs_in_va + 0x14U, (uint32_t)(ring_va >> 32));
	csf_write_gpu_u32(pgd, cs_in_va + 0x18U, 0x4000U);
	csf_write_gpu_u32(pgd, cs_in_va + 0x30U, (uint32_t)uin_gpu_va);
	csf_write_gpu_u32(pgd, cs_in_va + 0x34U, (uint32_t)(uin_gpu_va >> 32));
	csf_write_gpu_u32(pgd, cs_in_va + 0x38U, (uint32_t)uout_gpu_va);
	csf_write_gpu_u32(pgd, cs_in_va + 0x3cU, (uint32_t)(uout_gpu_va >> 32));
	csf_write_gpu_u32(pgd, cs_in_va + 0x04U, (1U << 8) | 0U);
	for (uint32_t off = 0x40U; off <= 0x54U; off += 4U) {
		csf_write_gpu_u32(pgd, cs_in_va + off, 0U);
	}
	csf_write_gpu_u32(pgd, cs_in_va + 0x0cU, 0xffffffffU);
	uint32_t cs_ack0 = csf_read_gpu_u32(pgd, cs_out_va + 0x00U, &ok);
	csf_write_gpu_u32(pgd, cs_in_va + 0x00U, (cs_ack0 & 0x80000000U) | 0x1500U | 1U);

	/* CS1/CS2 belonged to C5's group: STOP, so the new group starts CS0 only */
	for (unsigned csi = 1U; csi <= 2U; csi++) {
		uint32_t a = csf_read_gpu_u32(pgd, CSF_G0_CS_OUT(csi) + 0x00U, &ok);
		csf_write_gpu_u32(pgd, CSF_G0_CS_IN(csi) + 0x00U, a & 0x80000000U);
	}

	/* CSG slot 0 (r49 program_csg_slot) with AS1 */
	uint32_t core_mask = rd(mali_base + MALI_SHADER_PRESENT_LO);
	csf_write_gpu_u32(pgd, csg_in_va + 0x20U, core_mask);
	csf_write_gpu_u32(pgd, csg_in_va + 0x24U, 0U);
	csf_write_gpu_u32(pgd, csg_in_va + 0x28U, core_mask);
	csf_write_gpu_u32(pgd, csg_in_va + 0x2cU, 0U);
	csf_write_gpu_u32(pgd, csg_in_va + 0x30U, 1U);
	csf_write_gpu_u32(pgd, csg_in_va + 0x34U, 0x00010101U);
	csf_write_gpu_u32(pgd, csg_in_va + 0x54U, 2U);                         /* CSG_UID: a new group */
	csf_write_gpu_u32(pgd, csg_in_va + 0x50U, 1U);                         /* CSG_CONFIG: AS1 */
	csf_write_gpu_u32(pgd, csg_in_va + 0x40U, (uint32_t)susp_gpu_va);
	csf_write_gpu_u32(pgd, csg_in_va + 0x44U, (uint32_t)(susp_gpu_va >> 32));
	csf_write_gpu_u32(pgd, csg_in_va + 0x48U, (uint32_t)protm_gpu_va);
	csf_write_gpu_u32(pgd, csg_in_va + 0x4cU, (uint32_t)(protm_gpu_va >> 32));
	csf_write_gpu_u32(pgd, csg_in_va + 0x04U, 0xffffffffU);
	uint32_t csg_ack0 = csf_read_gpu_u32(pgd, csg_out_va + 0x00U, &ok);
	uint32_t csg_req = (csg_ack0 & ~0x17U) | ((csg_ack0 & 0x10U) ^ 0x10U) | 1U; /* EP_CFG toggle + START */
	csf_write_gpu_u32(pgd, csg_in_va + 0x00U, csg_req);
	csf_g0_ring_cs(pgd, 0U, csg_in_va, csg_out_va, glb_in, glb_out, 0U);

	uint32_t csg_ack = 0, cs_ack = 0;
	bool started = false;
	uint64_t deadline = now_us() + 100000ULL;
	for (unsigned i = 0; i < 1000U && now_us() < deadline; i++) {
		csg_ack = csf_read_gpu_u32(pgd, csg_out_va + 0x00U, &ok);
		cs_ack = csf_read_gpu_u32(pgd, cs_out_va + 0x00U, &ok);
		if ((csg_ack & 0x17U) == (csg_req & 0x17U) && (cs_ack & 0x7U) == 1U) {
			started = true;
			break;
		}
		sleep_us(100);
	}
	uint64_t extract = started ? csf_poll_extract(pgd, uout_gpu_va, insert, 2000000ULL) : 0ULL;
	uint64_t out = 0, sync = 0;
	deadline = now_us() + 20000ULL;
	for (unsigned i = 0; i < 100U && now_us() < deadline; i++) {
		mali_inval_range((const void *)data, 64U);
		out = data[0];
		sync = data[1];
		if (sync != 0ULL) {
			break;
		}
		sleep_us(200);
	}
	uint32_t fault = csf_read_gpu_u32(pgd, cs_out_va + 0x80U, &ok);
	uint32_t fatal = csf_read_gpu_u32(pgd, cs_out_va + 0x84U, &ok);
	uint32_t as1_fault = rd(mali_base + MALI_AS_REG(1, 0x1cU));
	uint64_t as1_faddr = ((uint64_t)rd(mali_base + MALI_AS_REG(1, 0x24U)) << 32) | rd(mali_base + MALI_AS_REG(1, 0x20U));
	hakios_say("mali: c6 ok=%u started=%u CSG_ACK=%#x CS_ACK=%#x insert=%#x extract=%#llx out=%#llx sync=%#llx fault=%#x fatal=%#x as1_fault=%#x faddr=%#llx mmu_bits=%#x tables=%u\n",
	    (started && extract == (uint64_t)insert && out == magic && sync == 1ULL && fault == 0U && fatal == 0U &&
	    as1_fault == 0U && (mali_irq_mmu_bits & 0xffffU) == 0U) ? 1U : 0U,
	    started ? 1U : 0U, csg_ack, cs_ack, insert, extract, out, sync, fault, fatal, as1_fault, as1_faddr,
	    mali_irq_mmu_bits, vm.ntables);
}

/*
 * ---- The kernel side of HakiosMali (drivers/iokit/BoardMali.cpp) ----------------------------------
 *
 * Up to MALI_CLIENTS clients, each with its own page tables, one group of up to three queues (CS0..2), its own suspend
 * buffers and user I/O pages. The hardware has fewer places: MALI_SLOTS of them, a place being CSG slot s together with
 * address space s + 1. A client's group sits in a slot while it has one (mali_client.slot); when a client without a slot
 * has work, the least recently run group that is not running is suspended and gives its slot up, and the newcomer is
 * started or resumed there ("Slots" below). The window server (client 0) keeps slot 0. Each queue of a group in a slot has
 * a user doorbell page (MALI_DB_USER_MAX pages in all). The shape is panthor's: a queue's ring is the kernel's, mapped in the user
 * VM at MALI_KVA_*, and a submission is a CALL of a stream in the user's own memory followed by a
 * SYNC_ADD32 of the queue's sequence number. The caller (BoardMali.cpp) serializes every call.
 *
 * The CP prefetches a 256-byte window of the ring (C5 H1d) and executes what it fetched, even past
 * the insert point it had then. So every submission starts on a new 256-byte window, written into a
 * window zeroed first: whatever stale bytes the CP still holds are NOPs.
 */
#define MALI_API_QUEUES         3U
#define MALI_API_RING_SIZE      0x10000U
#define MALI_API_WINDOW         256U
/*
 * The kernel's objects in the user VM live in its upper half, as panthor keeps them: Mesa's own VA
 * allocator takes [0, 2^47) (panthor_kmod_dev_query_user_va_range: half of the 48-bit space).
 */
#define MALI_USER_VA_END        (1ULL << 47)
#define MALI_KVA_RING           0xffff00000000ULL       /* + queue * MALI_API_RING_SIZE */
#define MALI_KVA_SYNC           0xffff00100000ULL       /* one page: queue q's seqno at +q * 8 */
#define MALI_KVA_HEAP_CTX       0xffff00200000ULL       /* the tiler heap's context (one page) */
/* its chunks, one after the other; moved from 0xffff01000000 to tell a real heap fault from a +0x50000000 offset */
#define MALI_KVA_HEAP_CHUNKS    0xffff10000000ULL
#define MALI_HEAP_CHUNKS_MAX    64U
#define MALI_HEAP_BYTES_MAX     (128ULL << 20)  /* the heap's chunks, initial and grown */
#define MALI_CLIENTS            24U             /* the most clients the service takes (MALI_CLIENT_SLOTS in BoardMali.cpp) */
#define MALI_SLOTS              7U              /* the groups that sit in the hardware at once (AS 1..7, CSG slots 0..6) */
#define MALI_CSG_MAX            8U              /* the firmware's CSG slots the service reads (GLB group count, capped) */
#define MALI_DB_USER_MAX        15U             /* user doorbells: MALI_CSF_KERNEL_DB0 + n * 0x10000, n = 1..15 (in MALI_SIZE 0x480000) */
#define MALI_FW_IF_BASE         0x4100000ULL    /* client c's firmware-side buffers in AS0: base + c * MALI_FW_IF_STRIDE */
#define MALI_FW_IF_STRIDE       0x20000ULL
#define MALI_FW_SUSP_OFF        0x0000ULL       /* suspend buffer, 7 pages */
#define MALI_FW_PROTM_OFF       0x7000ULL       /* protected-mode suspend buffer, 7 pages */
#define MALI_FW_UIO_OFF         0xe000ULL       /* queue q's user input at +q * 0x2000, its user output at +0x1000 */
#define MALI_FW_SUSP_PAGES      7U

/* A CSG slot's interface VAs, as the firmware's group control block gives them (no hardcoded addresses) */
struct mali_csg_if {
	uint64_t in, out;
	uint64_t cs_in[MALI_API_QUEUES], cs_out[MALI_API_QUEUES];
	uint32_t features;              /* group control block: features (0x00) */
	uint32_t susp_size, protm_size; /* group control block: SUSPEND_SIZE (0x0c), PROTM_SUSPEND_SIZE (0x10), bytes */
	uint32_t stream_num;            /* group control block: STREAM_NUM (0x14) */
};

struct mali_api_queue {
	volatile uint64_t *ring;
	uint64_t insert;                /* monotonic; the ring offset is insert % MALI_API_RING_SIZE */
	uint32_t seq;
};

struct mali_client {
	bool open;                      /* a program holds client c (the caller serializes, see BoardMali.cpp) */
	int slot;                       /* the slot its group sits in, -1 none (then a live group is suspended in its own buffers) */
	uint64_t ran_us;                /* when the group last got the GPU: the one longest without it gives its slot up first */
	uint32_t wake_fails;            /* resumes that failed one after the other */
	bool vm_live;
	bool vm_as_on;                  /* AS slot + 1 is programmed with this client's tables */
	uint64_t susp_va, protm_va;     /* the group's suspend buffers (AS0) */
	void *susp_kva, *protm_kva;     /* their memory (client 0's is the boot's own) */
	struct mali_vm vm;
	bool group_live;
	unsigned nqueues;
	struct mali_api_queue q[MALI_API_QUEUES];
	uint16_t db[MALI_API_QUEUES];   /* each queue's user doorbell page (1..MALI_DB_USER_MAX) */
	uint64_t uin_va[MALI_API_QUEUES], uout_va[MALI_API_QUEUES];   /* each queue's user I/O pages, in AS0 */
	volatile uint8_t *uin_cpu[MALI_API_QUEUES], *uout_cpu[MALI_API_QUEUES];
	volatile uint32_t *sync;
	bool heap_live;
	void *heap_ctx;
	void *heap_chunk[MALI_HEAP_CHUNKS_MAX];
	unsigned heap_nchunks;
	uint32_t heap_chunk_size;
	uint32_t heap_max_chunks;
	uint64_t heap_ptr;              /* heap_start/heap_end the firmware gets: the newest chunk, encoded */
	bool hung;                      /* the group was terminated by the hang watchdog */
	uint32_t oom_logged;
	uint64_t first_submit_us;       /* now_us() at the group's first submit; EP_CURRENT is logged 100 ms after (hakios_mali_poll) */
	bool ep_cur_logged;
	uint32_t ep_req;                /* the CSG_EP_REQ, without its priority (that is the slot's) */
	uint32_t allow_c, allow_f;      /* the shader cores its compute and fragment work may use */
	bool sched_susp;                /* the group is SUSPENDED in the firmware by the host scheduler (mali_sched_run resumes it) */
};

static struct {
	bool ready;
	uint64_t *pgd;                  /* AS0 (MCU) tables, for the interface pages */
	volatile uint32_t *glb_in;
	const volatile uint32_t *glb_out;
	unsigned ncsg;                  /* usable CSG slots (contiguous from 0) */
	unsigned nslots;                /* those with an address space of their own: min(ncsg, MALI_SLOTS, AS present) */
	unsigned nclients;              /* clients with firmware-side buffers */
	int slot_client[MALI_SLOTS];    /* the client whose group sits in slot s, -1 none */
	struct mali_csg_if csg[MALI_CSG_MAX];
	bool db_used[MALI_DB_USER_MAX + 1U];
	struct mali_client c[MALI_CLIENTS];
} mali_api;

/* The firmware's interface of the slot client c's group sits in (only while it sits in one) */
static inline const struct mali_csg_if *
mali_if(unsigned c)
{
	return &mali_api.csg[mali_api.c[c].slot];
}

/* Write 64-bit CS_INSERT to client c's queue q user input page (pool I/O for c==0, cached kmem + clean for c>0). */
static void
mali_uin_write64(unsigned c, unsigned q, uint64_t val)
{
	volatile uint32_t *p = (volatile uint32_t *)mali_api.c[c].uin_cpu[q];
	p[0] = (uint32_t)val;
	p[1] = (uint32_t)(val >> 32);
	if (c > 0U) {
		mali_flush_range((const void *)p, 64U);
	}
}

/*
 * Where the CS goes on in its ring when its group is resumed (the user input page's second word, CS_EXTRACT_INIT):
 * what it had read when it was suspended (panthor: cs_slot_prog_locked).
 */
static void
mali_uin_extract_init(unsigned c, unsigned q, uint64_t val)
{
	volatile uint32_t *p = (volatile uint32_t *)mali_api.c[c].uin_cpu[q];
	p[2] = (uint32_t)val;
	p[3] = (uint32_t)(val >> 32);
	if (c > 0U) {
		mali_flush_range((const void *)p, 64U);
	}
}

/* Read 64-bit CS_EXTRACT from client c's queue q user output page (invalidate for cached kmem on c>0). */
static uint64_t
mali_uout_read64(unsigned c, unsigned q)
{
	const volatile uint32_t *p = (const volatile uint32_t *)mali_api.c[c].uout_cpu[q];
	if (c > 0U) {
		mali_inval_range((const void *)p, 64U);
	}
	uint32_t lo = p[0];
	uint32_t hi = p[1];
	return ((uint64_t)hi << 32) | lo;
}

int hakios_mali_ready(void);
void hakios_mali_info(uint32_t *gpu_id, uint32_t *shader_present, uint32_t *l2_features, uint32_t *mmu_features,
    uint32_t *tiler_present, uint32_t *as_present);
int hakios_mali_client_open(int server);
void hakios_mali_client_close(unsigned c);
void hakios_mali_heap_destroy(unsigned c);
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
int hakios_mali_group_wait(unsigned c, unsigned queue, uint32_t seq, uint32_t timeout_ms, uint32_t *fatal_out);
extern void HakiosMaliStart(void);

void hakios_mali_clean(const void *va, size_t len);

int
hakios_mali_ready(void)
{
	return mali_api.ready ? 1 : 0;
}

/* A GPU control register, for DEV_QUERY (offsets below 0x1000 only) */
uint32_t hakios_mali_reg(uint32_t offset);
uint32_t
hakios_mali_reg(uint32_t offset)
{
	return offset < 0x1000U ? rd(mali_base + (offset & ~3U)) : 0U;
}

/* Push a CPU mapping's lines to memory, where the (non-coherent) GPU reads them */
void
hakios_mali_clean(const void *va, size_t len)
{
	mali_flush_range(va, len);
}

void
hakios_mali_info(uint32_t *gpu_id, uint32_t *shader_present, uint32_t *l2_features, uint32_t *mmu_features,
    uint32_t *tiler_present, uint32_t *as_present)
{
	*gpu_id = rd(mali_base + MALI_GPU_ID);
	*shader_present = rd(mali_base + MALI_SHADER_PRESENT_LO);
	*l2_features = rd(mali_base + MALI_L2_FEATURES);
	*mmu_features = rd(mali_base + MALI_MMU_FEATURES);
	*tiler_present = rd(mali_base + 0x0110U);
	*as_present = rd(mali_base + 0x0018U);
}

int
hakios_mali_vm_create(unsigned c)
{
	if (!mali_api.ready || mali_api.c[c].vm_live) {
		return -1;
	}
	if (!mali_vm_init(&mali_api.c[c].vm, 0U)) {
		return -1;
	}
	mali_api.c[c].vm_live = true;           /* (the MMU gets the tables with the group's slot: mali_slot_take) */
	mali_api.c[c].vm_as_on = false;
	return 0;
}

void
hakios_mali_vm_destroy(unsigned c)
{
	if (!mali_api.c[c].vm_live || mali_api.c[c].group_live) {
		return;
	}
	for (unsigned i = 0; i < mali_api.c[c].vm.ntables; i++) {
		kmem_free(kernel_map, mali_api.c[c].vm.tables[i], round_page(MALI_PAGE_SIZE));
	}
	mali_api.c[c].vm.ntables = 0;
	mali_api.c[c].vm_live = false;
}

/* flags: bit 0 read-only, bit 1 no-exec, bit 2 uncached (panthor's VM_BIND map flags) */
int
hakios_mali_vm_map_range(unsigned c, uint64_t va, uint64_t pa, uint64_t size, uint32_t flags)
{
	if (!mali_api.c[c].vm_live || ((va | pa | size) & 0xfffULL) != 0 || size == 0 ||
	    va >= MALI_USER_VA_END || size > MALI_USER_VA_END - va) {
		return -1;
	}
	uint64_t leaf = 0x65bULL;                                       /* RW, WB, shareable, exec */
	if (flags & 4U) {
		leaf = 0x457ULL;                                        /* RW, non-cacheable (attr 5), exec */
	}
	if (flags & 1U) {
		leaf |= 0x80ULL;                                        /* AP: read-only */
	}
	if (flags & 2U) {
		leaf |= 1ULL << 54;                                     /* XN */
	}
	return mali_vm_map_run(&mali_api.c[c].vm, va, pa, size, leaf) ? 0 : -1;
}

int
hakios_mali_vm_map(unsigned c, uint64_t va, uint64_t pa, uint32_t flags)
{
	return hakios_mali_vm_map_range(c, va, pa & ~0xfffULL, 0x1000ULL, flags);
}

/* The ranges last taken out of each client's VM, for the fault lines: an address in one of them was used after its end */
#define MALI_UNMAPS             64U
static struct mali_unmap { uint64_t va, end, at_us; } mali_unmaps[MALI_CLIENTS][MALI_UNMAPS];
static uint32_t mali_unmap_n[MALI_CLIENTS];

static void
mali_unmap_note(unsigned c, uint64_t va, uint64_t size)
{
	struct mali_unmap *u = &mali_unmaps[c][(mali_unmap_n[c] - 1U) % MALI_UNMAPS];

	if (mali_unmap_n[c] == 0 || u->end != va) {
		u = &mali_unmaps[c][mali_unmap_n[c]++ % MALI_UNMAPS];
		u->va = va;
	}
	u->end = va + size;
	u->at_us = now_us();
}

/* Take [va, va + size) out of client c's address space: a table at a time, what is not there left out (the caller flushes) */
void
hakios_mali_vm_unmap_range(unsigned c, uint64_t va, uint64_t size)
{
	if (!mali_api.c[c].vm_live || size == 0) {
		return;
	}
	mali_unmap_note(c, va, size);
	while (size != 0) {
		const uint64_t first = (va >> 12) & 0x1ffU;
		const uint64_t room = 512U - first, want = size >> 12;
		const uint64_t n = want < room ? want : room;
		uint64_t *tbl = mali_api.c[c].vm.pgd;

		for (int lvl = 0; lvl < 3 && tbl != NULL; lvl++) {
			const uint64_t pte = tbl[(va >> (39 - lvl * 9)) & 0x1ffU];

			tbl = (pte & 3ULL) == 0ULL ? NULL : (uint64_t *)phystokv((addr64_t)(pte & 0x0000fffffffff000ULL));
		}
		if (tbl != NULL) {
			for (uint64_t i = 0; i < n; i++) {
				tbl[first + i] = 0ULL;
			}
			mali_flush_range(&tbl[first], n * sizeof(uint64_t));
		}
		va += n << 12;
		size -= n << 12;
	}
}

int
hakios_mali_vm_unmap(unsigned c, uint64_t va)
{
	if (!mali_api.c[c].vm_live) {
		return -1;
	}
	hakios_mali_vm_unmap_range(c, va, 0x1000ULL);
	return 0;
}

/* AS `as` LOCK / FLUSH_MEM / UNLOCK over a power-of-two region covering [va, va + size) */
static int
mali_as_flush(uint32_t as, uint64_t va, uint64_t size)
{
	if (size == 0) {
		return -1;
	}
	unsigned w = 15U;
	while (w < 47U && (va >> (w + 1U)) != ((va + size - 1U) >> (w + 1U))) {
		w++;
	}
	uint64_t lock = (va & ~((1ULL << (w + 1U)) - 1ULL)) | (uint64_t)w;
	static const uint32_t cmds[3] = { 2U, 5U, 3U };             /* LOCK, FLUSH_MEM, UNLOCK */
	if (!wait_mask_clear(mali_base + MALI_AS_REG(as, 0x28U), 1U, 10000)) {
		return -1;
	}
	wr64(mali_base + MALI_AS_REG(as, 0x10U), lock);
	__asm__ volatile("dsb sy; isb" ::: "memory");
	for (unsigned i = 0; i < 3U; i++) {
		wr(mali_base + MALI_AS_REG(as, 0x18U), cmds[i]);
		if (!wait_mask_clear(mali_base + MALI_AS_REG(as, 0x28U), 1U, 10000)) {
			return -1;
		}
	}
	return 0;
}

/* Client c's address space: LOCK / FLUSH_MEM / UNLOCK over [va, va + size). Without a slot the GPU holds nothing of it */
int
hakios_mali_vm_flush(unsigned c, uint64_t va, uint64_t size)
{
	if (c >= MALI_CLIENTS || !mali_api.c[c].vm_live) {
		return -1;
	}
	if (!mali_api.c[c].vm_as_on) {
		return 0;
	}
	return mali_as_flush((uint32_t)mali_api.c[c].slot + 1U, va, size);
}

#define MALI_AS_FAULT_IRQ(as)   ((1U << (as)) | (1U << ((as) + 16U)))  /* MMU_IRQ bits for AS n: page fault, bus fault */
#define MALI_HEAP_TAIL_BIAS     0x50000000ULL            /* the offset seen on faulting chunk addresses */

/* Uptime in ms for the fault and recovery log lines */
static uint64_t
mali_uptime_ms(void)
{
	return now_us() / 1000ULL;
}

/* Chunk index and offset of va in the heap window; -1 when va is outside the chunks in use */
static int
mali_heap_chunk_of(unsigned c, uint64_t va, uint64_t *off_out)
{
	*off_out = 0;
	if (!mali_api.c[c].heap_live || mali_api.c[c].heap_chunk_size == 0 || va < MALI_KVA_HEAP_CHUNKS) {
		return -1;
	}
	const uint64_t rel = va - MALI_KVA_HEAP_CHUNKS;
	const uint64_t span = (uint64_t)mali_api.c[c].heap_nchunks * mali_api.c[c].heap_chunk_size;
	if (rel >= span) {
		return -1;
	}
	*off_out = rel % mali_api.c[c].heap_chunk_size;
	return (int)(rel / mali_api.c[c].heap_chunk_size);
}

/* The leaf entry of va in client c's VM, 0 when a level of it is not there */
static uint64_t
mali_vm_leaf(unsigned c, uint64_t va)
{
	uint64_t *tbl = mali_api.c[c].vm.pgd;

	for (int lvl = 0; lvl < 3; lvl++) {
		uint64_t pte = tbl[(va >> (39 - lvl * 9)) & 0x1ffU];
		if ((pte & 3ULL) == 0ULL) {
			return 0;
		}
		tbl = (uint64_t *)phystokv((addr64_t)(pte & 0x0000fffffffff000ULL));
	}
	return tbl[(va >> 12) & 0x1ffU];
}

/*
 * Where a faulting address may have come from: a range unmapped lately (used after its end), or a mapped address with
 * the same low 32 bits (a pointer whose upper half was lost, as 0x17502400, 0x601a800 and 0x1ed92ca0 look). Read only.
 */
static void
mali_fault_neighbours(unsigned c, uint64_t addr)
{
	const uint64_t low = addr & 0xffffffffULL;
	unsigned said = 0;

	if (c >= MALI_CLIENTS || !mali_api.c[c].vm_live) {
		return;
	}
	hakios_say("mali: as1 fault: its own leaf %#llx, %u ranges unmapped so far\n",
	    (unsigned long long)mali_vm_leaf(c, addr), mali_unmap_n[c]);
	for (unsigned i = 0; i < MALI_UNMAPS && i < mali_unmap_n[c] && said < 4U; i++) {
		const struct mali_unmap *u = &mali_unmaps[c][(mali_unmap_n[c] - 1U - i) % MALI_UNMAPS];
		if ((addr >= u->va && addr < u->end) || (low >= (u->va & 0xffffffffULL) && low - (u->va & 0xffffffffULL) < u->end - u->va)) {
			said++;
			hakios_say("mali: as1 fault: in %#llx..%#llx, unmapped %llu ms ago\n", (unsigned long long)u->va,
			    (unsigned long long)u->end, (unsigned long long)((now_us() - u->at_us) / 1000ULL));
		}
	}
	said = 0;
	for (uint64_t l0 = 0; l0 < 512U && said < 4U; l0++) {
		if ((mali_api.c[c].vm.pgd[l0] & 3ULL) == 0ULL) {
			continue;
		}
		for (uint64_t hi = l0 << 39; hi < (l0 + 1U) << 39 && said < 4U; hi += 1ULL << 32) {
			uint64_t leaf = mali_vm_leaf(c, hi | low);
			if ((leaf & 3ULL) != 0ULL && (hi | low) != addr) {
				said++;
				hakios_say("mali: as1 fault: %#llx is mapped (leaf %#llx)\n", (unsigned long long)(hi | low),
				    (unsigned long long)leaf);
			}
		}
	}
	if (said == 0) {
		hakios_say("mali: as1 fault: no mapped address has these low 32 bits\n");
	}
}

/* AS1 fault decoder: reads the faulting VA both as a heap address and as one biased by 0x50000000 */
static void
mali_as1_fault_decode(unsigned c, uint64_t addr)
{
	uint64_t off_a = 0, off_b = 0;
	int ca = mali_heap_chunk_of(c, addr, &off_a);
	int cb = addr >= MALI_HEAP_TAIL_BIAS ? mali_heap_chunk_of(c, addr - MALI_HEAP_TAIL_BIAS, &off_b) : -1;
	hakios_say("mali: as1 fault addr=%#llx; minus chunk base: chunk=%d off=%#llx; minus 0x50000000: chunk=%d off=%#llx\n",
	    (unsigned long long)addr, ca, (unsigned long long)off_a, cb, (unsigned long long)off_b);
	mali_fault_neighbours(c, addr);
}

/*
 * AS1 fault recovery before a slot is terminated, as panthor clears a fault: clear the AS1 MMU_IRQ bits, then
 * UNLOCK and FLUSH_MEM on AS1. The VM is left as it is: nothing is unmapped or re-enabled. Each wait is bounded.
 * Returns false when AS1 stays busy and the recovery could not finish.
 */
static bool
mali_as1_fault_recover(unsigned c, bool *fault_out)
{
	const uint32_t as = (uint32_t)mali_api.c[c].slot + 1U;
	uint32_t fs = rd(mali_base + MALI_AS_REG(as, 0x1cU));
	uint32_t raw = rd(mali_base + MALI_MMU_IRQ_RAWSTAT) & MALI_AS_FAULT_IRQ(as);
	*fault_out = fs != 0U || raw != 0U;
	if (!*fault_out) {
		return true;
	}
	uint64_t addr = ((uint64_t)rd(mali_base + MALI_AS_REG(as, 0x24U)) << 32) | rd(mali_base + MALI_AS_REG(as, 0x20U));
	hakios_say("mali: as1 fault pending fs=%#x raw=%#x addr=%#llx uptime=%llu ms\n", fs, raw,
	    (unsigned long long)addr, (unsigned long long)mali_uptime_ms());
	mali_as1_fault_decode(c, addr);
	wr(mali_base + MALI_MMU_IRQ_CLEAR, MALI_AS_FAULT_IRQ(as));
	hakios_say("mali: as1 fault irq cleared uptime=%llu ms\n", (unsigned long long)mali_uptime_ms());
	static const uint32_t cmds[2] = { 3U, 5U };                  /* UNLOCK, FLUSH_MEM */
	static const char *const names[2] = { "UNLOCK", "FLUSH_MEM" };
	for (unsigned i = 0; i < 2U; i++) {
		if (!wait_mask_clear(mali_base + MALI_AS_REG(as, 0x28U), 1U, 10000)) {
			hakios_say("mali: as1 %s: AS1 busy before command uptime=%llu ms\n", names[i],
			    (unsigned long long)mali_uptime_ms());
			return false;
		}
		wr(mali_base + MALI_AS_REG(as, 0x18U), cmds[i]);
		if (!wait_mask_clear(mali_base + MALI_AS_REG(as, 0x28U), 1U, 10000)) {
			hakios_say("mali: as1 %s: AS1 busy after command uptime=%llu ms\n", names[i],
			    (unsigned long long)mali_uptime_ms());
			return false;
		}
		hakios_say("mali: as1 %s done uptime=%llu ms\n", names[i], (unsigned long long)mali_uptime_ms());
	}
	hakios_say("mali: as1 fault after recover fs=%#x raw=%#x uptime=%llu ms\n",
	    rd(mali_base + MALI_AS_REG(as, 0x1cU)), rd(mali_base + MALI_MMU_IRQ_RAWSTAT) & MALI_AS_FAULT_IRQ(as),
	    (unsigned long long)mali_uptime_ms());
	return true;
}

static int mali_recover_locked(void);

/*
 * One CSG_STATE_TERMINATE request for CSG slot 0 and its doorbell. Bounded: 1000 polls and 100 ms.
 * Returns the slot's final state. Used by mali_api_slot_terminate and by the recovery (no recursion into either).
 */
static uint32_t
mali_slot0_terminate_once(unsigned c)
{
	uint64_t *pgd = mali_api.pgd;
	bool ok = true;
	const uint64_t csg_in_va = mali_if(c)->in, csg_out_va = mali_if(c)->out;
	uint32_t req = csf_read_gpu_u32(pgd, csg_in_va + 0x00U, &ok);
	csf_write_gpu_u32(pgd, csg_in_va + 0x00U, req & ~0x7U);           /* STATE = TERMINATE (0) */
	csf_glb_db_toggle(mali_api.glb_in, mali_api.glb_out, (unsigned)mali_api.c[c].slot);                  /* GLB_DB_REQ bit c, only that bit */
	__asm__ volatile("dsb sy; isb" ::: "memory");
	wr(mali_base + MALI_CSF_KERNEL_DB0, 1U);
	uint32_t ack = 0U;
	uint64_t deadline = now_us() + 100000ULL;
	for (unsigned i = 0; i < 1000U && now_us() < deadline; i++) {
		ack = csf_read_gpu_u32(pgd, csg_out_va + 0x00U, &ok);
		if ((ack & 0x7U) == 0U) {
			break;
		}
		sleep_us(100);
	}
	hakios_say("mali: api slot terminate: req=%#x ack=%#x state=%u uptime=%llu ms\n", req & ~0x7U, ack, ack & 0x7U,
	    (unsigned long long)mali_uptime_ms());
	return ack & 0x7U;
}

/*
 * Terminate whatever group is in CSG slot 0 (panthor's way to end a group: CSG_STATE_TERMINATE, then a
 * new group starts in the slot as in a fresh one). A pending AS1 fault is cleared first. Bounded: 100 ms.
 * If the slot is still not idle after that, the GPU is reset and the firmware rebooted (mali_recover_locked).
 * Returns the slot's final state (0 after a successful recovery).
 */
static uint32_t
mali_api_slot_terminate(unsigned c)
{
	bool ok = true;
	if (mali_api.c[c].slot < 0) {
		return 0U;                      /* suspended in its own buffers: nothing of it is in the hardware */
	}
	uint32_t ack = csf_read_gpu_u32(mali_api.pgd, mali_if(c)->out + 0x00U, &ok);
	uint32_t st = ack & 0x7U;
	if (st == 0U || st == 2U) {
		return 0U;
	}
	bool as1_fault = false;
	bool as1_ok = mali_as1_fault_recover(c, &as1_fault);
	hakios_say("mali: api slot terminate c=%u start as1_fault=%d as1_ok=%d uptime=%llu ms\n", c, as1_fault ? 1 : 0,
	    as1_ok ? 1 : 0, (unsigned long long)mali_uptime_ms());
	uint32_t state = mali_slot0_terminate_once(c);
	if (state == 2U) {
		return 0U;
	}
	if (state != 0U) {
		hakios_say("mali: slot stuck after fault clear state=%u; recovering uptime=%llu ms\n", state,
		    (unsigned long long)mali_uptime_ms());
		if (mali_recover_locked() == 0) {
			return 0U;
		}
	}
	return state;
}

/*
 * The cores a group may use, as a mask within SHADER_PRESENT (the request's mask, or all of them if it has none of them):
 * *count is how many of them it may use at once, the request's max (0: no limit) if fewer.
 */
static uint32_t
mali_api_cores(uint64_t want, uint32_t present, uint32_t max, uint32_t *count)
{
	uint32_t mask = (uint32_t)want & present;

	if (mask == 0) {
		mask = present;
	}
	*count = (uint32_t)__builtin_popcount(mask);
	if (max != 0 && max < *count) {
		*count = max;
	}
	return mask;
}

/* User doorbells: one per queue of a live group, from 1..MALI_DB_USER_MAX for all clients together. 0: none free */
static unsigned
mali_db_alloc(void)
{
	for (unsigned d = 1U; d <= MALI_DB_USER_MAX; d++) {
		if (!mali_api.db_used[d]) {
			mali_api.db_used[d] = true;
			return d;
		}
	}
	return 0U;
}

static void
mali_db_free(unsigned d)
{
	if (d >= 1U && d <= MALI_DB_USER_MAX) {
		mali_api.db_used[d] = false;
	}
}

/* The first free client; client 0 is the window server's (it alone keeps its slot). -1 when there is none */
int
hakios_mali_client_open(int server)
{
	if (!mali_api.ready) {
		return -1;
	}
	for (unsigned c = server ? 0 : 1; c < mali_api.nclients; c++) {
		if (!mali_api.c[c].open) {
			mali_api.c[c].open = true;
			return (int)c;
		}
	}
	return -1;
}

/* The client's group, heap and VM are gone (the caller has ended them): its number is free for the next client */
void
hakios_mali_client_close(unsigned c)
{
	if (c >= MALI_CLIENTS || !mali_api.c[c].open) {
		return;
	}
	hakios_mali_group_destroy(c);
	hakios_mali_heap_destroy(c);
	hakios_mali_vm_destroy(c);
	mali_api.c[c].open = false;
}

/*
 * State of CSG slot c for a refused start: its group interface, its CS interfaces, the GLB doorbell bit, the doorbells
 * and the slot's AS (c + 1). Read only. At most 4 per boot (each is a few dozen lines of the serial log).
 */
static unsigned mali_slot_dumps;

static void
mali_slot_dump(unsigned c, unsigned nqueues)
{
	if (mali_slot_dumps >= 4U) {
		return;
	}
	mali_slot_dumps++;
	uint64_t *pgd = mali_api.pgd;
	bool ok = true;
	if (mali_api.c[c].slot < 0) {
		return;
	}
	const uint64_t in = mali_if(c)->in, out = mali_if(c)->out;
	const unsigned as = (unsigned)mali_api.c[c].slot + 1U;
	hakios_say("mali: slot %u dump CSG_REQ=%#x CSG_ACK=%#x state=%u IRQ_REQ=%#x IRQ_ACK=%#x DB_REQ=%#x DB_ACK=%#x\n", c,
	    csf_read_gpu_u32(pgd, in + 0x00U, &ok), csf_read_gpu_u32(pgd, out + 0x00U, &ok),
	    csf_read_gpu_u32(pgd, out + 0x00U, &ok) & 0x7U, csf_read_gpu_u32(pgd, out + 0x0cU, &ok),
	    csf_read_gpu_u32(pgd, in + 0x0cU, &ok), csf_read_gpu_u32(pgd, in + 0x08U, &ok),
	    csf_read_gpu_u32(pgd, out + 0x08U, &ok));
	hakios_say("mali: slot %u dump EP_REQ=%#x EP_CUR=%#x FW_EP_REQ=%#x ALLOW_C=%#x ALLOW_F=%#x CONFIG=%#x CFG54=%#x\n", c,
	    csf_read_gpu_u32(pgd, in + 0x34U, &ok), csf_read_gpu_u32(pgd, out + 0x10U, &ok),
	    csf_read_gpu_u32(pgd, out + 0x14U, &ok), csf_read_gpu_u32(pgd, in + 0x20U, &ok),
	    csf_read_gpu_u32(pgd, in + 0x28U, &ok), csf_read_gpu_u32(pgd, in + 0x50U, &ok),
	    csf_read_gpu_u32(pgd, in + 0x54U, &ok));
	hakios_say("mali: slot %u dump susp va=%#llx (fw %#llx) protm va=%#llx (fw %#llx)\n", c,
	    (unsigned long long)mali_api.c[c].susp_va,
	    (unsigned long long)(((uint64_t)csf_read_gpu_u32(pgd, in + 0x44U, &ok) << 32) | csf_read_gpu_u32(pgd, in + 0x40U, &ok)),
	    (unsigned long long)mali_api.c[c].protm_va,
	    (unsigned long long)(((uint64_t)csf_read_gpu_u32(pgd, in + 0x4cU, &ok) << 32) | csf_read_gpu_u32(pgd, in + 0x48U, &ok)));
	for (unsigned q = 0; q < nqueues && q < MALI_API_QUEUES; q++) {
		const uint64_t cin = mali_if(c)->cs_in[q], cout = mali_if(c)->cs_out[q];
		hakios_say("mali: slot %u cs%u REQ=%#x ACK=%#x CONFIG=%#x ring=%#x%08x size=%#x uin=%#x uout=%#x db=%u extract=%#x\n",
		    c, q, csf_read_gpu_u32(pgd, cin + 0x00U, &ok), csf_read_gpu_u32(pgd, cout + 0x00U, &ok),
		    csf_read_gpu_u32(pgd, cin + 0x04U, &ok), csf_read_gpu_u32(pgd, cin + 0x14U, &ok),
		    csf_read_gpu_u32(pgd, cin + 0x10U, &ok), csf_read_gpu_u32(pgd, cin + 0x18U, &ok),
		    csf_read_gpu_u32(pgd, cin + 0x30U, &ok), csf_read_gpu_u32(pgd, cin + 0x38U, &ok),
		    mali_api.c[c].db[q], (uint32_t)mali_uout_read64(c, q));
	}
	hakios_say("mali: slot %u glb REQ=%#x ACK=%#x DB_REQ=%#x DB_ACK=%#x bit%u req^ack=%u\n", c, mali_api.glb_in[0],
	    mali_api.glb_out[0], mali_api.glb_in[2], mali_api.glb_out[2], as - 1U,
	    ((mali_api.glb_in[2] ^ mali_api.glb_out[2]) >> (as - 1U)) & 1U);
	hakios_say("mali: slot %u as%u TRANSTAB=%#llx MEMATTR=%#llx TRANSCFG=%#llx STATUS=%#x FAULTSTATUS=%#x FAULTADDR=%#llx\n",
	    c, as,
	    (unsigned long long)(((uint64_t)rd(mali_base + MALI_AS_REG(as, 0x04U)) << 32) | rd(mali_base + MALI_AS_REG(as, 0x00U))),
	    (unsigned long long)(((uint64_t)rd(mali_base + MALI_AS_REG(as, 0x0cU)) << 32) | rd(mali_base + MALI_AS_REG(as, 0x08U))),
	    (unsigned long long)(((uint64_t)rd(mali_base + MALI_AS_REG(as, 0x34U)) << 32) | rd(mali_base + MALI_AS_REG(as, 0x30U))),
	    rd(mali_base + MALI_AS_REG(as, 0x28U)), rd(mali_base + MALI_AS_REG(as, 0x1cU)),
	    (unsigned long long)(((uint64_t)rd(mali_base + MALI_AS_REG(as, 0x24U)) << 32) | rd(mali_base + MALI_AS_REG(as, 0x20U))));
}

/*
 * ---- Host scheduler (time slices between the clients' groups) ----------------------------------------------------
 * The GPU has one tiler, so the firmware gives the endpoints to one group at a time: a second resident group stays
 * at 0 endpoints (EP_REQ echo 0) until the first leaves them. One group is "active" (it holds the endpoints). It keeps
 * them while it has work and its slice lasts; when it is idle, or its slice ran out while another group has work, it is
 * SUSPENDED (CSG_REQ state 2) and the next group with work gets them (RESUME, state 3, if it was suspended). The window
 * server comes after every slice of another program, then whoever has been without the GPU longest: however many programs
 * draw, a frame of the screen waits for one short slice. Work = a queue whose submitted seqno is not done. Runs only with
 * two or more live groups; under gMaliLock.
 */
#define MALI_SCHED_TICK_US      2000ULL         /* the tick acts at most this often (polls and submits call it) */
#define MALI_SCHED_SLICE_US     20000ULL        /* an active group with work keeps the endpoints this long ... */
#define MALI_SCHED_UI_US        12000ULL        /* ... the window server this long when another group has work ... */
#define MALI_SCHED_APP_US       8000ULL         /* ... and any other this long when the window server has work */
#define MALI_SCHED_LOG_MAX      20U             /* scheduling actions logged */

static int mali_sched_active = -1;              /* the client that holds the endpoints, -1 none */
static uint64_t mali_sched_since_us;            /* when `mali_sched_active` got them */
static uint64_t mali_sched_tick_last_us;
static unsigned mali_sched_logged;
static unsigned mali_sched_fails_logged;
static struct { uint32_t switches, parks, us, longest_us; } mali_sched_stat;     /* since the last hakios_mali_sched_stat */

void hakios_mali_hang(unsigned c);
void hakios_mali_sched_stat(uint32_t out[4]);
void hakios_mali_sched_say(void);
int hakios_mali_waits_turn(unsigned c);

static bool
mali_sched_live(unsigned c)
{
	return mali_api.c[c].group_live && !mali_api.c[c].hung;
}

/* Does client c have a queue whose submitted seqno is not done yet? */
static bool
mali_sched_has_work(unsigned c)
{
	for (unsigned q = 0; q < mali_api.c[c].nqueues; q++) {
		mali_inval_range((const void *)&mali_api.c[c].sync[q * 2U], 4U);
		if ((int32_t)(mali_api.c[c].sync[q * 2U] - mali_api.c[c].q[q].seq) < 0) {
			return true;
		}
	}
	return false;
}

/* Tell the firmware that queue q of client c (in a slot) has work: its kernel doorbell, then its user doorbell */
static void
mali_ring(unsigned c, unsigned q)
{
	csf_g0_ring_cs(mali_api.pgd, (unsigned)mali_api.c[c].slot, mali_if(c)->in, mali_if(c)->out, mali_api.glb_in,
	    mali_api.glb_out, q);
	wr(mali_base + CSF_USER_DB(mali_api.c[c].db[q]), 1U);
}

/* A short wait for the firmware: it answers within tens of microseconds, less than a sleep and its wakeup take */
static void
mali_fw_pause(uint64_t since)
{
	if (now_us() - since > 40ULL) {
		sleep_us(50);
	}
}

/* CSG_REQ state `state` (2 SUSPEND, 3 RESUME) for client c's slot, through its GLB doorbell; bounded wait (100 ms) for the ack */
static bool
mali_sched_set_state(unsigned c, uint32_t state)
{
	bool ok = true;
	uint64_t *pgd = mali_api.pgd;
	const uint64_t in = mali_if(c)->in, out = mali_if(c)->out;
	uint32_t req = csf_read_gpu_u32(pgd, in + 0x00U, &ok);
	csf_write_gpu_u32(pgd, in + 0x00U, (req & ~0x7U) | state);
	csf_glb_db_toggle(mali_api.glb_in, mali_api.glb_out, (unsigned)mali_api.c[c].slot);
	__asm__ volatile("dsb sy; isb" ::: "memory");
	wr(mali_base + MALI_CSF_KERNEL_DB0, 1U);
	const uint64_t began = now_us();
	while (now_us() - began < 100000ULL) {
		if ((csf_read_gpu_u32(pgd, out + 0x00U, &ok) & 0x7U) == state) {
			return true;
		}
		mali_fw_pause(began);
	}
	return false;
}

static void
mali_sched_log(const char *reason, int from, int to)
{
	if (mali_sched_logged >= MALI_SCHED_LOG_MAX) {
		return;
	}
	mali_sched_logged++;
	hakios_say("mali: sched t=%llu suspend c=%d / resume c=%d reason=%s\n", (unsigned long long)mali_uptime_ms(), from, to,
	    reason);
}

static void
mali_sched_fail(const char *what, unsigned c)
{
	if (mali_sched_fails_logged < 12U) {
		mali_sched_fails_logged++;
		hakios_say("mali: sched %s failed c=%u slot=%d uptime=%llu ms\n", what, c, mali_api.c[c].slot,
		    (unsigned long long)mali_uptime_ms());
	}
}

/*
 * ---- Slots: which groups sit in the hardware ---------------------------------------------------------------------
 * As panthor does it (tick_ctx_apply, group_unbind_locked, group_bind_locked, csg_slot_prog_locked): a group that leaves
 * its slot has been SUSPENDED, so the firmware has written its state to the group's own suspend buffer; its caches and TLB
 * entries are flushed and its address space is taken out of the MMU. A group that comes back gets a slot, that slot's
 * address space with its own tables, its rings and buffers written into the slot's interface, and RESUME.
 */

/* Client c's group leaves its slot. It must not run: it is suspended, terminated, or was never started */
static void
mali_slot_drop(unsigned c)
{
	struct mali_client *cl = &mali_api.c[c];
	bool ok = true;

	if (cl->slot < 0) {
		return;
	}
	const uint32_t as = (uint32_t)cl->slot + 1U;
	uint32_t irq = csf_read_gpu_u32(mali_api.pgd, mali_if(c)->out + 0x0cU, &ok);
	csf_write_gpu_u32(mali_api.pgd, mali_if(c)->in + 0x0cU, irq);           /* nothing left to answer for this group */
	for (unsigned q = 0; q < cl->nqueues; q++) {
		uint32_t req = csf_read_gpu_u32(mali_api.pgd, mali_if(c)->cs_in[q] + 0x00U, &ok);
		csf_write_gpu_u32(mali_api.pgd, mali_if(c)->cs_in[q] + 0x00U, req & ~0x7U);      /* STOP: the slot's next group starts clean */
		mali_db_free(cl->db[q]);
		cl->db[q] = 0U;
	}
	if (cl->vm_as_on) {
		if (mali_as_flush(as, 0ULL, 1ULL << 48) != 0 || !mali_as_disable(as)) {
			hakios_say("mali: AS%u of client %u did not answer as it left uptime=%llu ms\n", as, c,
			    (unsigned long long)mali_uptime_ms());
		}
		cl->vm_as_on = false;
	}
	mali_api.slot_client[cl->slot] = -1;
	cl->slot = -1;
}

/* The group of another client gives its slot up: suspended if it is not yet, its state then in its own buffer */
static bool
mali_slot_park(unsigned c)
{
	static unsigned logged;

	if (mali_sched_live(c) && !mali_api.c[c].sched_susp) {
		if (!mali_sched_set_state(c, 2U)) {
			mali_sched_fail("suspend to park", c);
			mali_api.c[c].ran_us = now_us();        /* (the next one that needs a slot asks another) */
			return false;
		}
		mali_api.c[c].sched_susp = true;
		if (mali_sched_active == (int)c) {
			mali_sched_active = -1;
		}
	}
	if (logged < 16U) {
		logged++;
		hakios_say("mali: slot %d: client %u leaves it, work %d uptime=%llu ms\n", mali_api.c[c].slot, c,
		    mali_sched_live(c) && mali_sched_has_work(c) ? 1 : 0, (unsigned long long)mali_uptime_ms());
	}
	mali_slot_drop(c);
	mali_sched_stat.parks++;
	return true;
}

/*
 * A slot for client c's group, with its address space and doorbells: a free one, or that of the group longest without the
 * GPU (one without work before one with, never the one that runs). Slot 0 is the window server's. The group is not in it
 * yet: mali_group_program.
 */
static bool
mali_slot_take(unsigned c)
{
	struct mali_client *cl = &mali_api.c[c];
	int s = -1;

	if (cl->slot >= 0) {
		return true;
	}
	if (c == 0U) {
		s = 0;
	} else {
		for (unsigned i = 1; i < mali_api.nslots && s < 0; i++) {
			if (mali_api.slot_client[i] < 0) {
				s = (int)i;
			}
		}
		if (s < 0) {
			int out = -1;
			bool out_work = true;
			for (unsigned i = 1; i < mali_api.nslots; i++) {
				const unsigned o = (unsigned)mali_api.slot_client[i];
				const bool work = mali_sched_live(o) && mali_sched_has_work(o);
				if (work && mali_sched_active == (int)o) {
					continue;
				}
				if (out < 0 || (out_work && !work) ||
				    (work == out_work && mali_api.c[o].ran_us < mali_api.c[out].ran_us)) {
					out = (int)o;
					out_work = work;
				}
			}
			if (out < 0) {
				return false;
			}
			s = mali_api.c[out].slot;
			if (!mali_slot_park((unsigned)out)) {
				return false;
			}
		}
	}
	for (unsigned q = 0; q < cl->nqueues; q++) {
		cl->db[q] = (uint16_t)mali_db_alloc();
		if (cl->db[q] == 0U) {
			while (q-- > 0U) {
				mali_db_free(cl->db[q]);
				cl->db[q] = 0U;
			}
			hakios_say("mali: no free user doorbell (client %u)\n", c);
			return false;
		}
	}
	cl->slot = s;
	mali_api.slot_client[s] = (int)c;
	cl->vm.as = (unsigned)s + 1U;
	wr(mali_base + MALI_MMU_IRQ_CLEAR, MALI_AS_FAULT_IRQ(cl->vm.as));       /* (a fault of the slot's last group) */
	if (!mali_vm_enable(&cl->vm)) {
		hakios_say("mali: AS%u of client %u not enabled uptime=%llu ms\n", cl->vm.as, c,
		    (unsigned long long)mali_uptime_ms());
		mali_slot_drop(c);
		return false;
	}
	cl->vm_as_on = true;
	return true;
}

/*
 * Write client c's group into its slot's interface and START (state 1) or RESUME (state 3) it: each queue's ring, user I/O
 * and doorbell, the cores, the address space, the suspend buffers. Bounded wait (100 ms) for the firmware's answer.
 */
static bool
mali_group_program(unsigned c, uint32_t state)
{
	struct mali_client *cl = &mali_api.c[c];
	const struct mali_csg_if *g = mali_if(c);
	const unsigned slot = (unsigned)cl->slot;
	uint64_t *pgd = mali_api.pgd;
	bool ok = true;

	for (unsigned q = 0; q < MALI_API_QUEUES; q++) {
		const uint64_t in = g->cs_in[q], out = g->cs_out[q];
		uint32_t ack0 = csf_read_gpu_u32(pgd, out + 0x00U, &ok);
		if (q >= cl->nqueues) {
			csf_write_gpu_u32(pgd, in + 0x00U, ack0 & 0x80000000U);             /* STOP */
			continue;
		}
		const uint64_t ring_va = MALI_KVA_RING + (uint64_t)q * MALI_API_RING_SIZE;
		mali_uin_extract_init(c, q, state == 3U ? mali_uout_read64(c, q) : 0ULL);
		csf_write_gpu_u32(pgd, in + 0x10U, (uint32_t)ring_va);
		csf_write_gpu_u32(pgd, in + 0x14U, (uint32_t)(ring_va >> 32));
		csf_write_gpu_u32(pgd, in + 0x18U, MALI_API_RING_SIZE);
		for (uint32_t off = CS_IN_HEAP_START; off < CS_IN_HEAP_END + 8U; off += 4U) {
			csf_write_gpu_u32(pgd, in + off, 0U);   /* only the answer to a TILER_OOM sets them */
		}
		csf_write_gpu_u32(pgd, in + 0x30U, (uint32_t)cl->uin_va[q]);
		csf_write_gpu_u32(pgd, in + 0x34U, (uint32_t)(cl->uin_va[q] >> 32));
		csf_write_gpu_u32(pgd, in + 0x38U, (uint32_t)cl->uout_va[q]);
		csf_write_gpu_u32(pgd, in + 0x3cU, (uint32_t)(cl->uout_va[q] >> 32));
		csf_write_gpu_u32(pgd, in + 0x04U, ((uint32_t)cl->db[q] << 8) | 0U);    /* the queue's user doorbell */
		for (uint32_t off = 0x40U; off <= 0x54U; off += 4U) {
			csf_write_gpu_u32(pgd, in + off, 0U);
		}
		csf_write_gpu_u32(pgd, in + 0x0cU, 0xffffffffU);
		csf_write_gpu_u32(pgd, in + 0x00U, (ack0 & (0x80000000U | CS_REQ_TILER_OOM)) | 0x1500U | 1U); /* START + SYNC_WAIT + BIT12 + EMPTY (r49) */
	}
	/*
	 * CSG_EP_REQ: compute endpoints [7:0], fragment [15:8], tiler [19:16] (one), priority [31:28].
	 * Higher value = higher priority (panthor: PANTHOR_GROUP_PRIORITY_REALTIME = 3 is the top enum value).
	 * Slot 0 (backboardd) gets 15, slot s gets 15 - s, so every slot has a distinct priority.
	 */
	const uint32_t ep_req = cl->ep_req | ((15U - slot) << 28);
	csf_write_gpu_u32(pgd, g->in + 0x20U, cl->allow_c);
	csf_write_gpu_u32(pgd, g->in + 0x24U, 0U);
	csf_write_gpu_u32(pgd, g->in + 0x28U, cl->allow_f);
	csf_write_gpu_u32(pgd, g->in + 0x2cU, 0U);
	csf_write_gpu_u32(pgd, g->in + 0x30U, 1U);
	csf_write_gpu_u32(pgd, g->in + 0x34U, ep_req);
	csf_write_gpu_u32(pgd, g->in + 0x54U, 0U);                         /* ITER_TRACE_CONFIG (panthor csg input +0x54) */
	csf_write_gpu_u32(pgd, g->in + 0x50U, slot + 1U);                  /* the slot's address space */
	csf_write_gpu_u32(pgd, g->in + 0x40U, (uint32_t)cl->susp_va);
	csf_write_gpu_u32(pgd, g->in + 0x44U, (uint32_t)(cl->susp_va >> 32));
	csf_write_gpu_u32(pgd, g->in + 0x48U, (uint32_t)cl->protm_va);
	csf_write_gpu_u32(pgd, g->in + 0x4cU, (uint32_t)(cl->protm_va >> 32));
	csf_write_gpu_u32(pgd, g->in + 0x04U, 0xffffffffU);
	/* EP_REQ must be visible in the slot's own input page before the EP_CFG toggle below */
	if (csf_read_gpu_u32(pgd, g->in + 0x34U, &ok) != ep_req) {
		hakios_say("mali: slot %u EP_REQ readback %#x != written %#x (write not visible)\n", slot,
		    csf_read_gpu_u32(pgd, g->in + 0x34U, &ok), ep_req);
	}
	uint32_t csg_ack0 = csf_read_gpu_u32(pgd, g->out + 0x00U, &ok);
	uint32_t csg_req = (csg_ack0 & ~0x17U) | ((csg_ack0 & 0x10U) ^ 0x10U) | state;
	csf_write_gpu_u32(pgd, g->in + 0x00U, csg_req);
	/* the start is a GLB doorbell for this slot (GLB_DB_REQ bit s), not slot 0's: slot 0's bit woke nothing in slot s */
	for (unsigned q = 0; q < cl->nqueues; q++) {
		csf_g0_ring_cs(pgd, slot, g->in, g->out, mali_api.glb_in, mali_api.glb_out, q);
	}
	const uint64_t began = now_us();
	while (now_us() - began < 100000ULL) {
		uint32_t csg_ack = csf_read_gpu_u32(pgd, g->out + 0x00U, &ok);
		uint32_t cs_ack = csf_read_gpu_u32(pgd, g->cs_out[0] + 0x00U, &ok);
		if ((csg_ack & 0x17U) == (csg_req & 0x17U) && (state == 3U || (cs_ack & 0x7U) == 1U)) {
			return true;
		}
		mali_fw_pause(began);
	}
	return false;
}

/* Client c's suspended group gets the endpoints: resumed where it is, or put into a slot first. Its queues are rung */
static bool
mali_sched_wake(unsigned c)
{
	struct mali_client *cl = &mali_api.c[c];
	const bool up = cl->slot >= 0 ? mali_sched_set_state(c, 3U) : (mali_slot_take(c) && mali_group_program(c, 3U));

	if (up) {
		for (unsigned q = 0; q < cl->nqueues; q++) {
			mali_ring(c, q);
		}
		cl->sched_susp = false;
		cl->wake_fails = 0;
		return true;
	}
	mali_sched_fail("resume", c);
	if (++cl->wake_fails >= 3U) {
		hakios_mali_hang(c);            /* its fences end, and the program makes a new group */
	}
	return false;
}

/* One scheduling decision (see the block comment). `force` skips the MALI_SCHED_TICK_US gate (a submit to a suspended group) */
static void
mali_sched_run(bool force)
{
	unsigned live = 0;
	for (unsigned c = 0; c < mali_api.nclients; c++) {
		live += mali_sched_live(c) ? 1U : 0U;
	}
	if (live < 2U) {
		return;                         /* a single client: no scheduling, as before */
	}
	uint64_t now = now_us();
	if (!force && now - mali_sched_tick_last_us < MALI_SCHED_TICK_US) {
		return;
	}
	mali_sched_tick_last_us = now;

	int a = mali_sched_active;
	if (a >= 0 && !mali_sched_live((unsigned)a)) {
		a = -1;
		mali_sched_active = -1;
	}
	const bool a_busy = a >= 0 && mali_sched_has_work((unsigned)a);
	const bool ui_work = mali_sched_live(0) && mali_sched_has_work(0);
	const uint64_t slice = a == 0 ? MALI_SCHED_UI_US : (ui_work ? MALI_SCHED_APP_US : MALI_SCHED_SLICE_US);
	if (a_busy && now - mali_sched_since_us < slice) {
		return;                         /* its slice has not run out */
	}
	/* the window server, unless it has just had its turn; then the live client with work longest without the GPU */
	int w = a != 0 && ui_work ? 0 : -1;
	for (unsigned c = 1; w != 0 && c < mali_api.nclients; c++) {
		if ((int)c != a && mali_sched_live(c) && mali_sched_has_work(c) &&
		    (w < 0 || mali_api.c[c].ran_us < mali_api.c[w].ran_us)) {
			w = (int)c;
		}
	}
	if (w < 0) {
		return;                         /* nobody else wants the endpoints */
	}
	const char *reason = a < 0 ? "start" : (a_busy ? "slice" : "idle");
	for (unsigned s = 0; s < mali_api.nslots; s++) {
		const int o = mali_api.slot_client[s];
		if (o >= 0 && o != w && mali_sched_live((unsigned)o) && !mali_api.c[o].sched_susp) {
			if (!mali_sched_set_state((unsigned)o, 2U)) {
				mali_sched_fail("suspend", (unsigned)o);
				return;
			}
			mali_api.c[o].sched_susp = true;
		}
	}
	mali_api.c[w].ran_us = now;
	if (mali_api.c[w].sched_susp) {
		if (!mali_sched_wake((unsigned)w)) {
			mali_sched_active = -1;
			return;
		}
	} else {
		bool ok = true;
		uint64_t *pgd = mali_api.pgd;
		const uint64_t csg_in = mali_if((unsigned)w)->in, csg_out = mali_if((unsigned)w)->out;
		uint32_t fw_ep = csf_read_gpu_u32(pgd, csg_out + 0x14U, &ok);
		if (fw_ep == 0U) {
			uint32_t ack0 = csf_read_gpu_u32(pgd, csg_out + 0x00U, &ok);
			uint32_t req = (ack0 & ~0x17U) | ((ack0 & 0x10U) ^ 0x10U) | (ack0 & 0x7U);
			csf_write_gpu_u32(pgd, csg_in + 0x00U, req);
			csf_glb_db_toggle(mali_api.glb_in, mali_api.glb_out, (unsigned)mali_api.c[w].slot);
			__asm__ volatile("dsb sy; isb" ::: "memory");
			wr(mali_base + MALI_CSF_KERNEL_DB0, 1U);
			uint64_t deadline = now_us() + 50000ULL;
			while (now_us() < deadline) {
				if ((csf_read_gpu_u32(pgd, csg_out + 0x00U, &ok) & 0x10U) == (req & 0x10U)) {
					break;
				}
				sleep_us(100);
			}
			fw_ep = csf_read_gpu_u32(pgd, csg_out + 0x14U, &ok);
			if (fw_ep == 0U && mali_sched_set_state((unsigned)w, 2U)) {
				mali_api.c[w].sched_susp = true;
				if (!mali_sched_wake((unsigned)w)) {
					mali_sched_active = -1;
					return;
				}
			}
		}
		for (unsigned q = 0; q < mali_api.c[w].nqueues; q++) {
			mali_ring((unsigned)w, q);
		}
	}
	mali_sched_log(reason, a, w);
	mali_sched_active = w;
	mali_sched_since_us = now_us();
	const uint32_t us = (uint32_t)(mali_sched_since_us - now);
	mali_sched_stat.switches++;
	mali_sched_stat.us += us;
	if (us > mali_sched_stat.longest_us) {
		mali_sched_stat.longest_us = us;
	}
}

/* A group went away: if one live group is left and it is suspended, resume it (it is the only one that needs the endpoints) */
static void
mali_sched_alone(void)
{
	int only = -1;
	unsigned live = 0;
	for (unsigned c = 0; c < mali_api.nclients; c++) {
		if (mali_sched_live(c)) {
			live++;
			only = (int)c;
		}
	}
	if (live != 1U) {
		if (live == 0U) {
			mali_sched_active = -1;
		}
		return;
	}
	if (mali_api.c[only].sched_susp) {
		if (!mali_sched_wake((unsigned)only)) {
			return;
		}
		mali_sched_log("alone", -1, only);
	}
	mali_sched_active = only;
	mali_sched_since_us = now_us();
}

/* Since the last call: changes of the running group, groups put out of their slot, the time that took, the longest (us) */
void
hakios_mali_sched_stat(uint32_t out[4])
{
	out[0] = mali_sched_stat.switches;
	out[1] = mali_sched_stat.parks;
	out[2] = mali_sched_stat.us;
	out[3] = mali_sched_stat.longest_us;
	memset(&mali_sched_stat, 0, sizeof(mali_sched_stat));
}

void
hakios_mali_sched_say(void)
{
	static unsigned lines;
	uint32_t s[4];

	hakios_mali_sched_stat(s);
	if (s[0] != 0U && lines < 60U) {
		lines++;
		hakios_say("mali: turns in 5 s: %u, %u with a change of slot, %u us in all, the longest %u us\n", s[0], s[1], s[2], s[3]);
	}
}

/* Is client c's group waiting for its turn (suspended by the scheduler)? Its fences then stand still without a fault of its own */
int
hakios_mali_waits_turn(unsigned c)
{
	return mali_sched_live(c) && mali_api.c[c].sched_susp ? 1 : 0;
}

int
hakios_mali_group_create(unsigned c, unsigned nqueues, uint64_t compute_mask, uint64_t fragment_mask, uint32_t max_compute,
    uint32_t max_fragment)
{
	uint64_t *pgd = mali_api.pgd;
	bool ok = true;
	if (!mali_api.ready || !mali_api.c[c].vm_live || mali_api.c[c].group_live || nqueues == 0 || nqueues > MALI_API_QUEUES) {
		return -1;
	}
	const uint64_t leaf_rw = 0x65bULL | (1ULL << 54);
	mali_api.c[c].hung = false;
	mali_api.c[c].sched_susp = false;
	mali_api.c[c].wake_fails = 0;

	if (mali_api.c[c].sync == NULL) {
		mali_api.c[c].sync = (volatile uint32_t *)mali_kmem_alloc(MALI_PAGE_SIZE);
		for (unsigned q = 0; q < MALI_API_QUEUES; q++) {
			mali_api.c[c].q[q].ring = (volatile uint64_t *)mali_kmem_alloc(MALI_API_RING_SIZE);
			if (mali_api.c[c].q[q].ring == NULL) {
				return -1;
			}
		}
		if (mali_api.c[c].sync == NULL) {
			return -1;
		}
	}
	if (!mali_vm_map_kmem(&mali_api.c[c].vm, MALI_KVA_SYNC, (const void *)mali_api.c[c].sync, MALI_PAGE_SIZE, leaf_rw)) {
		return -1;
	}
	for (unsigned q = 0; q < nqueues; q++) {
		if (!mali_vm_map_kmem(&mali_api.c[c].vm, MALI_KVA_RING + (uint64_t)q * MALI_API_RING_SIZE,
		    (const void *)mali_api.c[c].q[q].ring, MALI_API_RING_SIZE, leaf_rw)) {
			return -1;
		}
	}
	memset((void *)mali_api.c[c].sync, 0, MALI_PAGE_SIZE);
	mali_flush_range((const void *)mali_api.c[c].sync, MALI_PAGE_SIZE);
	for (unsigned q = 0; q < nqueues; q++) {
		memset((void *)mali_api.c[c].q[q].ring, 0, MALI_API_RING_SIZE);
		mali_flush_range((const void *)mali_api.c[c].q[q].ring, MALI_API_RING_SIZE);
		mali_api.c[c].q[q].insert = 0;
		mali_api.c[c].q[q].seq = 0;
		mali_io_zero((void *)mali_api.c[c].uin_cpu[q], MALI_PAGE_SIZE);
		mali_io_zero((void *)mali_api.c[c].uout_cpu[q], MALI_PAGE_SIZE);
		if (c > 0U) {
			mali_flush_range((const void *)mali_api.c[c].uin_cpu[q], MALI_PAGE_SIZE);
			mali_flush_range((const void *)mali_api.c[c].uout_cpu[q], MALI_PAGE_SIZE);
		}
	}

	uint32_t present = rd(mali_base + MALI_SHADER_PRESENT_LO);
	uint32_t n_compute = 0, n_fragment = 0;
	mali_api.c[c].allow_c = mali_api_cores(compute_mask, present, max_compute, &n_compute);
	mali_api.c[c].allow_f = mali_api_cores(fragment_mask, present, max_fragment, &n_fragment);
	mali_api.c[c].ep_req = (n_compute & 0xffU) | ((n_fragment & 0xffU) << 8) | (1U << 16);

	mali_api.c[c].nqueues = nqueues;
	if (!mali_slot_take(c)) {
		mali_api.c[c].nqueues = 0;
		hakios_say("mali: api group create: no slot for client %u\n", c);
		return -1;
	}
	/*
	 * The slot must not be running when a new group is started in it: a START on a running slot is not
	 * answered (seen: the third client in a boot timed out). Whatever the last client left, terminate it.
	 * No recovery here: a group that is not live blocking its slot refuses this start only.
	 */
	{
		uint32_t state = csf_read_gpu_u32(pgd, mali_if(c)->out + 0x00U, &ok) & 0x7U;
		if (state == 1U || state == 3U) {
			uint32_t now = mali_slot0_terminate_once(c);
			hakios_say("mali: api group create: slot %d was running (state %u), now state %u\n", mali_api.c[c].slot, state,
			    now);
			if (now != 0U && now != 2U) {
				hakios_say("mali: slot %d stuck; group refused (no reset)\n", mali_api.c[c].slot);
				mali_slot_drop(c);
				mali_api.c[c].nqueues = 0;
				return -1;
			}
		}
	}
	if (mali_group_program(c, 1U)) {
		mali_api.c[c].group_live = true;
		mali_api.c[c].ran_us = now_us();
		if (mali_sched_active < 0) {
			mali_sched_active = (int)c;
			mali_sched_since_us = now_us();
		}
		/* CSG_OUT's EP_REQ (0x14) is what the firmware took of the request; a difference is logged, not a failure */
		uint32_t ep_fw = csf_read_gpu_u32(pgd, mali_if(c)->out + 0x14U, &ok);
		hakios_say("mali: api group up client %u slot %d queues=%u ep_req=%#x (fw %#x) allow_c=%#x allow_f=%#x\n", c,
		    mali_api.c[c].slot, nqueues, mali_api.c[c].ep_req, ep_fw, mali_api.c[c].allow_c, mali_api.c[c].allow_f);
		return 0;
	}
	/*
	 * The firmware did not take this client's start. Refuse this group only: dump the slot, stop it cleanly (no reset,
	 * no recovery: the other clients' groups and the GPU are not touched) and give the slot back.
	 */
	mali_slot_dump(c, nqueues);
	(void)mali_slot0_terminate_once(c);
	hakios_say("mali: slot %d start timed out; client %u refused (no reset)\n", mali_api.c[c].slot, c);
	mali_slot_drop(c);
	mali_api.c[c].group_live = false;
	mali_api.c[c].nqueues = 0;
	return -1;
}

void
hakios_mali_group_destroy(unsigned c)
{
	if (!mali_api.c[c].group_live) {
		return;
	}
	if (mali_sched_active == (int)c) {
		mali_sched_active = -1;
	}
	uint32_t ended = mali_api_slot_terminate(c);
	if (ended != 0U && mali_api.c[c].slot >= 0) {
		/* not terminated: try a suspend, so at least it is not running */
		(void)v11_phase2_suspend(mali_api.pgd, mali_if(c)->in, mali_if(c)->out, mali_if(c)->cs_out[0], mali_api.glb_in, mali_api.glb_out);
	}
	{
		bool ok2 = true;
		hakios_say("mali: api group destroy client %u slot %d terminated=%d CSG_ACK=%#x\n", c, mali_api.c[c].slot,
		    ended == 0U ? 1 : 0, mali_api.c[c].slot < 0 ? 0U : csf_read_gpu_u32(mali_api.pgd, mali_if(c)->out, &ok2));
	}
	mali_slot_drop(c);                      /* (the GPU forgets this address space: the unmaps below need no flush of their own) */
	for (unsigned q = 0; q < mali_api.c[c].nqueues; q++) {
		for (uint64_t off = 0; off < MALI_API_RING_SIZE; off += MALI_PAGE_SIZE) {
			(void)hakios_mali_vm_unmap(c, MALI_KVA_RING + (uint64_t)q * MALI_API_RING_SIZE + off);
		}
	}
	(void)hakios_mali_vm_unmap(c, MALI_KVA_SYNC);
	(void)hakios_mali_vm_flush(c, MALI_KVA_RING, 0x200000ULL);
	mali_api.c[c].group_live = false;
	mali_api.c[c].sched_susp = false;
	mali_sched_alone();
}

int
hakios_mali_group_submit(unsigned c, unsigned queue, uint64_t stream_va, uint32_t stream_size, uint32_t *seq_out)
{
	if (!mali_api.c[c].group_live || queue >= mali_api.c[c].nqueues || (stream_va & 7ULL) != 0 || (stream_size & 7U) != 0) {
		return -1;
	}
	struct mali_api_queue *q = &mali_api.c[c].q[queue];
	uint64_t start = (q->insert + MALI_API_WINDOW - 1U) & ~(uint64_t)(MALI_API_WINDOW - 1U);
	volatile uint64_t *w = q->ring + ((start % MALI_API_RING_SIZE) / 8U);
	for (unsigned i = 0; i < MALI_API_WINDOW / 8U; i++) {
		w[i] = 0ULL;                                                    /* NOPs */
	}
	const uint64_t sync_va = MALI_KVA_SYNC + (uint64_t)queue * 8ULL;
	unsigned n = 0;
	/*
	 * Only the last four CS registers are the kernel's (panthor: cs_reg_count - unpreserved_cs_reg_count,
	 * r124..r127 of 128); a user stream may use every other one.
	 */
	if (stream_size != 0) {
		w[n++] = (1ULL << 56) | (124ULL << 48) | (stream_va & 0xffffffffffffULL); /* MOVE48 r124:r125, stream */
		w[n++] = (2ULL << 56) | (126ULL << 48) | stream_size;          /* MOVE32 r126, size */
		w[n++] = (32ULL << 56) | (124ULL << 40) | (126ULL << 32);      /* CALL r124:r125, r126 */
	}
	/* panthor's job tail: every cache cleaned and invalidated (the GPU is not coherent), then the seqno */
	w[n++] = (2ULL << 56) | (126ULL << 48) | 0ULL;                         /* MOVE32 r126, latest flush 0: all */
	w[n++] = (36ULL << 56) | (126ULL << 40) | (0ULL << 48) | 0x233ULL;     /* FLUSH_CACHE2 L2/LSC clean+inv, other inv, signal sb0 */
	w[n++] = (3ULL << 56) | (1ULL << 16);                                  /* WAIT sb0 */
	w[n++] = (1ULL << 56) | (124ULL << 48) | sync_va;                      /* MOVE48 r124:r125, seqno */
	w[n++] = (2ULL << 56) | (126ULL << 48) | 1ULL;                         /* MOVE32 r126, 1 */
	w[n++] = (0x25ULL << 56) | (124ULL << 40) | (126ULL << 32);            /* SYNC_ADD32 [r124] += r126 */
	mali_flush_range((const void *)w, MALI_API_WINDOW);
	q->insert = start + (uint64_t)n * 8U;
	q->seq++;
	if (mali_api.c[c].first_submit_us == 0) {
		mali_api.c[c].first_submit_us = now_us();   /* (the EP_CURRENT line of hakios_mali_poll, 100 ms on) */
	}
	mali_uin_write64(c, queue, q->insert);
	__asm__ volatile("dsb sy; isb" ::: "memory");
	if (mali_api.c[c].slot >= 0) {
		mali_ring(c, queue);
	}
	*seq_out = q->seq;
	if (mali_api.c[c].sched_susp || (mali_sched_active >= 0 && mali_sched_active != (int)c)) {
		mali_sched_run(true);           /* this group needs the endpoints now, not at the next tick */
	}
	return 0;
}

/* Has queue `queue` passed sequence number `seq`? Acknowledges group 0's CSG_IRQ_REQ on the way. */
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

int
hakios_mali_seq_done(unsigned c, unsigned queue, uint32_t seq)
{
	bool ok = true;
	if (!mali_api.c[c].group_live || queue >= mali_api.c[c].nqueues || mali_api.c[c].hung) {
		return 1;                               /* nothing more will come: what waited on it is over */
	}
	if (mali_api.c[c].slot >= 0) {
		uint32_t irq_req = csf_read_gpu_u32(mali_api.pgd, mali_if(c)->out + 0x0cU, &ok);
		if (ok) {
			csf_write_gpu_u32(mali_api.pgd, mali_if(c)->in + 0x0cU, irq_req);
		}
	}
	mali_inval_range((const void *)&mali_api.c[c].sync[queue * 2U], 4U);
	return (int32_t)(mali_api.c[c].sync[queue * 2U] - seq) >= 0 ? 1 : 0;
}

uint32_t
hakios_mali_queue_fatal(unsigned c, unsigned queue)
{
	bool ok = true;
	if (!mali_api.c[c].group_live || queue >= mali_api.c[c].nqueues || mali_api.c[c].slot < 0) {
		return 0;
	}
	return csf_read_gpu_u32(mali_api.pgd, mali_if(c)->cs_out[queue] + 0x84U, &ok);
}

/*
 * Sleep until the next JOB interrupt or `us`, whichever first (without touching the GPU: no lock needed). Returns 1 when an
 * interrupt ended it, 0 when the time ran out (or there is no interrupt).
 */
int
hakios_mali_irq_sleep(uint32_t us)
{
	if (!mali_irq_attached) {
		sleep_us(us);
		return 0;
	}
	uint32_t seen = __atomic_load_n(&mali_irq_job_count, __ATOMIC_ACQUIRE);
	assert_wait_timeout((event_t)&mali_irq_event, THREAD_UNINT, us, NSEC_PER_USEC);
	if (__atomic_load_n(&mali_irq_job_count, __ATOMIC_ACQUIRE) != seen) {
		clear_wait(current_thread(), THREAD_AWAKENED);
	} else {
		(void)thread_block(THREAD_CONTINUE_NULL);
	}
	return __atomic_load_n(&mali_irq_job_count, __ATOMIC_ACQUIRE) != seen ? 1 : 0;
}

/* Per-chunk record for the fault diagnostics: where chunk i is, its first page's PA, the header written, and when (uptime, ms) */
struct mali_heap_rec {
	uint32_t idx;
	uint64_t va;
	uint64_t pa;
	uint64_t hdr;
	uint64_t t_ms;
};
static struct mali_heap_rec mali_heap_recs[MALI_CLIENTS][MALI_HEAP_CHUNKS_MAX];
static unsigned mali_heap_grows[MALI_CLIENTS];   /* grows since the heap was created, per client */
static unsigned mali_grow_logged;       /* grow lines logged, at most 64 */
static unsigned mali_fault_probes;      /* fault dumps, at most 4 per boot */

/*
 * The tiler heap (panthor_heap.c's shape): a zeroed context page and `chunks` chunks in the user VM's
 * kernel half, each chunk's first 8 bytes pointing at the chunk made before it (its VA | size >> 12), as
 * panthor_alloc_heap_chunk prepends: the last made is the head the firmware gets. Later chunks come from
 * hakios_mali_poll (TILER_OOM), up to max_chunks and 128 MB in all, each the new head.
 * (A forward chain, tried in mesa51, faulted on the last chunk at the first frames.)
 */
int hakios_mali_heap_create(unsigned c, uint32_t chunk_size, uint32_t chunks, uint32_t max_chunks, uint64_t *ctx_va,
    uint64_t *first_chunk_va);

/*
 * The tiler heap's GPU mapping: write-back cacheable (0x65b) by default; boot-arg mali_heap_uncached=1 maps it
 * non-cacheable (0x457, as the kernel's shared pages), to test whether the late DATA_INVALID faults inside the heap
 * come from the GPU's caches between the tiler and the fragment passes.
 */
static uint64_t
mali_heap_leaf(unsigned c)
{
	static int uncached = -1;
	if (uncached < 0) {
		uint32_t v = 0;
		(void)PE_parse_boot_argn("mali_heap_uncached", &v, sizeof(v));
		uncached = v != 0;
		hakios_say("mali: tiler heap mapped %s\n", uncached ? "non-cacheable (mali_heap_uncached=1)" : "cacheable");
	}
	return (uncached ? 0x457ULL : 0x65bULL) | (1ULL << 54);
}

int
hakios_mali_heap_create(unsigned c, uint32_t chunk_size, uint32_t chunks, uint32_t max_chunks, uint64_t *ctx_va,
    uint64_t *first_chunk_va)
{
	const uint64_t leaf_rw = mali_heap_leaf(c);
	uint32_t cap = max_chunks < MALI_HEAP_CHUNKS_MAX ? max_chunks : MALI_HEAP_CHUNKS_MAX;
	/* chunk size in [128k, 8M] (panthor's UAPI); the header keeps size >> 12 in 12 bits */
	if (!mali_api.c[c].vm_live || mali_api.c[c].heap_live || chunks == 0 || chunks > cap ||
	    chunk_size < 0x20000U || chunk_size > 0x800000U || (chunk_size & 0xfffU) != 0 ||
	    (uint64_t)chunk_size * chunks > MALI_HEAP_BYTES_MAX) {
		return -1;
	}
	mali_api.c[c].heap_max_chunks = cap;
	mali_api.c[c].heap_ctx = mali_kmem_alloc(MALI_PAGE_SIZE);
	if (mali_api.c[c].heap_ctx == NULL ||
	    !mali_vm_map_kmem(&mali_api.c[c].vm, MALI_KVA_HEAP_CTX, mali_api.c[c].heap_ctx, MALI_PAGE_SIZE, leaf_rw)) {
		return -1;
	}
	uint64_t prev = 0;
	mali_api.c[c].heap_nchunks = 0;
	mali_api.c[c].heap_chunk_size = chunk_size;
	mali_heap_grows[c] = 0;
	for (uint32_t i = 0; i < chunks; i++) {
		uint64_t va = MALI_KVA_HEAP_CHUNKS + (uint64_t)i * chunk_size;
		void *ch = mali_kmem_alloc(chunk_size);
		if (ch == NULL || !mali_vm_map_kmem(&mali_api.c[c].vm, va, ch, chunk_size, leaf_rw)) {
			return -1;
		}
		mali_api.c[c].heap_chunk[mali_api.c[c].heap_nchunks++] = ch;
		const uint64_t hdr = prev == 0 ? 0ULL : ((prev & ~0xfffULL) | (chunk_size >> 12));
		*(volatile uint64_t *)ch = hdr;
		mali_flush_range(ch, 64U);
		mali_heap_recs[c][i] = (struct mali_heap_rec){ .idx = i, .va = va, .pa = (uint64_t)kvtophys((vm_offset_t)ch),
		    .hdr = hdr, .t_ms = now_us() / 1000ULL };
		prev = va;
	}
	(void)hakios_mali_vm_flush(c, MALI_KVA_HEAP_CTX, MALI_KVA_HEAP_CHUNKS + (uint64_t)chunks * chunk_size - MALI_KVA_HEAP_CTX);
	const uint64_t first = prev;
	*ctx_va = MALI_KVA_HEAP_CTX;
	*first_chunk_va = first;
	mali_api.c[c].heap_ptr = (first & ~0xfffULL) | (chunk_size >> 12);
	mali_api.c[c].heap_live = true;
	hakios_say("mali: api heap chunks=%u size=%#x first=%#llx\n", chunks, chunk_size, first);
	return 0;
}

void
hakios_mali_heap_destroy(unsigned c)
{
	if (!mali_api.c[c].heap_live) {
		return;
	}
	for (uint64_t off = 0; off < MALI_PAGE_SIZE; off += MALI_PAGE_SIZE) {
		(void)hakios_mali_vm_unmap(c, MALI_KVA_HEAP_CTX + off);
	}
	for (unsigned i = 0; i < mali_api.c[c].heap_nchunks; i++) {
		for (uint64_t off = 0; off < mali_api.c[c].heap_chunk_size; off += MALI_PAGE_SIZE) {
			(void)hakios_mali_vm_unmap(c, MALI_KVA_HEAP_CHUNKS + (uint64_t)i * mali_api.c[c].heap_chunk_size + off);
		}
		kmem_free(kernel_map, (vm_offset_t)mali_api.c[c].heap_chunk[i], round_page(mali_api.c[c].heap_chunk_size));
	}
	(void)hakios_mali_vm_flush(c, MALI_KVA_HEAP_CTX, MALI_KVA_HEAP_CHUNKS + (uint64_t)mali_api.c[c].heap_nchunks *
	    mali_api.c[c].heap_chunk_size - MALI_KVA_HEAP_CTX);
	kmem_free(kernel_map, (vm_offset_t)mali_api.c[c].heap_ctx, round_page(MALI_PAGE_SIZE));
	mali_api.c[c].heap_nchunks = 0;
	mali_api.c[c].heap_ptr = 0;
	mali_api.c[c].heap_live = false;
}

/*
 * One more chunk for the heap (panthor_heap_grow's shape: the chunk's header holds size >> 12 and no next, and its
 * address goes to the firmware with the size in the low bits). Returns 0 when the limit is reached or the memory is
 * not there; *idx_out is the chunk's index. Thread context only (it allocates and maps).
 */
static uint64_t
mali_heap_grow(unsigned c, int *idx_out)
{
	*idx_out = -1;
	if (!mali_api.c[c].heap_live || mali_api.c[c].heap_nchunks >= mali_api.c[c].heap_max_chunks ||
	    (uint64_t)(mali_api.c[c].heap_nchunks + 1U) * mali_api.c[c].heap_chunk_size > MALI_HEAP_BYTES_MAX) {
		return 0;
	}
	const uint32_t i = mali_api.c[c].heap_nchunks;
	const uint32_t size = mali_api.c[c].heap_chunk_size;
	const uint64_t va = MALI_KVA_HEAP_CHUNKS + (uint64_t)i * size;
	const uint64_t leaf_rw = mali_heap_leaf(c);
	void *ch = mali_kmem_alloc(size);
	if (ch == NULL) {
		return 0;
	}
	if (!mali_vm_map_kmem(&mali_api.c[c].vm, va, ch, size, leaf_rw)) {
		kmem_free(kernel_map, (vm_offset_t)ch, round_page(size));
		return 0;
	}
	/* the new head points at the old one (the chunk made before it), as panthor_alloc_heap_chunk does */
	const uint64_t hdr = ((va - size) & ~0xfffULL) | (size >> 12);
	*(volatile uint64_t *)ch = hdr;
	mali_flush_range(ch, 64U);
	(void)hakios_mali_vm_flush(c, va, size);
	mali_api.c[c].heap_chunk[i] = ch;
	mali_api.c[c].heap_nchunks++;
	*idx_out = (int)i;
	const uint64_t t_ms = now_us() / 1000ULL;
	mali_heap_recs[c][i] = (struct mali_heap_rec){ .idx = i, .va = va, .pa = (uint64_t)kvtophys((vm_offset_t)ch),
	    .hdr = hdr, .t_ms = t_ms };
	mali_heap_grows[c]++;
	if (mali_grow_logged < 64U) {
		mali_grow_logged++;
		hakios_say("mali: heap grow chunk=%u va=%#llx t=%llu ms total=%u\n", i, (unsigned long long)va,
		    (unsigned long long)t_ms, mali_api.c[c].heap_nchunks);
	}
	mali_api.c[c].heap_ptr = (va & ~0xfffULL) | (size >> 12);
	return mali_api.c[c].heap_ptr;
}

/*
 * Reads 64 bytes at p twice: first as they are (the CPU cache may hold them), then after a clean+invalidate
 * of the same lines (memory as the GPU left it). Logs both when they differ (a coherency signal). The
 * invalidated words go to w.
 */
static void
mali_probe64(const char *tag, const void *p, uint64_t w[8])
{
	const volatile uint64_t *v = (const volatile uint64_t *)p;
	uint64_t raw[8];
	for (unsigned k = 0; k < 8U; k++) {
		raw[k] = v[k];
	}
	mali_inval_range(p, 64U);
	bool differ = false;
	for (unsigned k = 0; k < 8U; k++) {
		w[k] = v[k];
		differ = differ || w[k] != raw[k];
	}
	hakios_say("mali: %s words=%#llx %#llx %#llx %#llx %#llx %#llx %#llx %#llx\n", tag, (unsigned long long)w[0],
	    (unsigned long long)w[1], (unsigned long long)w[2], (unsigned long long)w[3], (unsigned long long)w[4],
	    (unsigned long long)w[5], (unsigned long long)w[6], (unsigned long long)w[7]);
	if (differ) {
		hakios_say("mali: %s COHERENCY cached read differs: %#llx %#llx %#llx %#llx %#llx %#llx %#llx %#llx\n", tag,
		    (unsigned long long)raw[0], (unsigned long long)raw[1], (unsigned long long)raw[2],
		    (unsigned long long)raw[3], (unsigned long long)raw[4], (unsigned long long)raw[5],
		    (unsigned long long)raw[6], (unsigned long long)raw[7]);
	}
}

/*
 * A CS fault, before it is acknowledged (at most 4 per boot): the ring depth, then where the fault address is. Inside
 * the heap's chunks: the chunk and offset, its head (the header) and the line at info, with the header written against
 * the header read. Elsewhere: the heap context, and hakios_mali_dump for the CS words. Under gMaliLock, thread context.
 */
static void
mali_fault_probe(unsigned c, unsigned q, uint64_t info)
{
	if (mali_fault_probes >= 4U) {
		return;
	}
	mali_fault_probes++;
	bool ok = true;
	const uint64_t extract = mali_uout_read64(c, q);
	const uint64_t insert = mali_api.c[c].q[q].insert;
	hakios_say("mali: fault probe %u q=%u info=%#llx ring depth=%lld insert=%#llx extract=%#llx grows=%u total=%u t=%llu ms\n",
	    mali_fault_probes, q, (unsigned long long)info, (long long)(insert - extract), (unsigned long long)insert,
	    (unsigned long long)extract, mali_heap_grows[c], mali_api.c[c].heap_nchunks,
	    (unsigned long long)(now_us() / 1000ULL));
	uint64_t w[8];
	const uint64_t span = (uint64_t)mali_api.c[c].heap_nchunks * mali_api.c[c].heap_chunk_size;
	if (mali_api.c[c].heap_live && info >= MALI_KVA_HEAP_CHUNKS && info - MALI_KVA_HEAP_CHUNKS < span) {
		const uint64_t rel = info - MALI_KVA_HEAP_CHUNKS;
		const uint32_t idx = (uint32_t)(rel / mali_api.c[c].heap_chunk_size);
		const uint32_t off = (uint32_t)(rel % mali_api.c[c].heap_chunk_size);
		uint8_t *head = (uint8_t *)mali_api.c[c].heap_chunk[idx];
		hakios_say("mali: fault in heap chunk=%u offset=%#x (chunk va=%#llx)\n", idx, off,
		    (unsigned long long)(MALI_KVA_HEAP_CHUNKS + (uint64_t)idx * mali_api.c[c].heap_chunk_size));
		mali_probe64("chunk head", head, w);
		const uint64_t hdr_w = mali_heap_recs[c][idx].hdr;
		hakios_say("mali: hdr written=%#llx read=%#llx match=%d\n", (unsigned long long)hdr_w, (unsigned long long)w[0],
		    hdr_w == w[0] ? 1 : 0);
		mali_probe64("info line", head + (off & ~63U), w);
	} else {
		hakios_say("mali: fault info outside heap chunks (heap chunks=%u, live=%u)\n", mali_api.c[c].heap_nchunks,
		    mali_api.c[c].heap_live ? 1U : 0U);
		if (mali_api.c[c].heap_live) {
			mali_probe64("heap ctx", mali_api.c[c].heap_ctx, w);
		}
		hakios_mali_dump(c, q, "cs fault");
	}
}

/*
 * TILER_OOM (panthor's group_process_tiler_oom): a queue whose CS_REQ TILER_OOM differs from CS_ACK has run out of heap.
 * It gets a chunk (or 0 at the limit) as heap_start = heap_end, then its request is acknowledged (CS_REQ takes CS_ACK's
 * bit) and its doorbell rung. Called under gMaliLock in thread context (it may allocate); no interrupt context.
 */
void
mali_poll_client(unsigned c)
{
	bool ok = true;
	if (!mali_api.c[c].group_live || mali_api.c[c].hung || mali_api.c[c].slot < 0) {
		return;
	}
	if (!mali_api.c[c].ep_cur_logged && mali_api.c[c].first_submit_us != 0 && now_us() - mali_api.c[c].first_submit_us >= 100000ULL) {
		/* CSG_OUT STATUS_EP_CURRENT (0x10) once, 100 ms after the first submit: what the firmware runs the group with */
		mali_api.c[c].ep_cur_logged = true;
		hakios_say("mali: api group ep current=%#x (ep_req written %#x, fw ep_req %#x)\n",
		    csf_read_gpu_u32(mali_api.pgd, mali_if(c)->out + 0x10U, &ok), mali_api.c[c].ep_req,
		    csf_read_gpu_u32(mali_api.pgd, mali_if(c)->out + 0x14U, &ok));
	}
	for (unsigned q = 0; q < mali_api.c[c].nqueues; q++) {
		const uint64_t in = mali_if(c)->cs_in[q], out = mali_if(c)->cs_out[q];
		uint32_t req = csf_read_gpu_u32(mali_api.pgd, in + 0x00U, &ok);
		uint32_t ack = csf_read_gpu_u32(mali_api.pgd, out + 0x00U, &ok);
		if (ok && ((req ^ ack) & CS_REQ_FAULT) != 0U) {
			/* a fault (not fatal): the queue stops until it is acknowledged, then goes on (panthor: CS_REQ takes CS_ACK's bit) */
			static unsigned faults_logged;
			if (faults_logged < 24U) {
				faults_logged++;
				hakios_say("mali: cs fault q=%u fault=%#x info=%#x%08x seq last=%u done=%u insert=%#llx extract=%#x\n", q,
				    csf_read_gpu_u32(mali_api.pgd, out + 0x80U, &ok),
				    csf_read_gpu_u32(mali_api.pgd, out + 0x8cU, &ok),
				    csf_read_gpu_u32(mali_api.pgd, out + 0x88U, &ok), mali_api.c[c].q[q].seq,
				    mali_api.c[c].sync[q * 2U], (unsigned long long)mali_api.c[c].q[q].insert,
				    (uint32_t)mali_uout_read64(c, q));
			}
			mali_fault_probe(c, q, ((uint64_t)csf_read_gpu_u32(mali_api.pgd, out + 0x8cU, &ok) << 32) |
			    csf_read_gpu_u32(mali_api.pgd, out + 0x88U, &ok));
			req = (req & ~CS_REQ_FAULT) | (ack & CS_REQ_FAULT);
			csf_write_gpu_u32(mali_api.pgd, in + 0x00U, req);
			csf_g0_ring_cs(mali_api.pgd, (unsigned)mali_api.c[c].slot, mali_if(c)->in, mali_if(c)->out, mali_api.glb_in,
		    mali_api.glb_out, q);
		}
		if (!ok || ((req ^ ack) & CS_REQ_TILER_OOM) == 0U) {
			continue;
		}
		int idx = -1;
		uint64_t ptr = mali_heap_grow(c, &idx);
		csf_write_gpu_u32(mali_api.pgd, in + CS_IN_HEAP_START, (uint32_t)ptr);
		csf_write_gpu_u32(mali_api.pgd, in + CS_IN_HEAP_START + 4U, (uint32_t)(ptr >> 32));
		csf_write_gpu_u32(mali_api.pgd, in + CS_IN_HEAP_END, (uint32_t)ptr);
		csf_write_gpu_u32(mali_api.pgd, in + CS_IN_HEAP_END + 4U, (uint32_t)(ptr >> 32));
		csf_write_gpu_u32(mali_api.pgd, in + 0x00U, (req & ~CS_REQ_TILER_OOM) | (ack & CS_REQ_TILER_OOM));
		csf_g0_ring_cs(mali_api.pgd, (unsigned)mali_api.c[c].slot, mali_if(c)->in, mali_if(c)->out, mali_api.glb_in,
		    mali_api.glb_out, q);
		if (mali_api.c[c].oom_logged < 32U) {
			mali_api.c[c].oom_logged++;
			uint32_t vt_start = csf_read_gpu_u32(mali_api.pgd, out + CS_OUT_HEAP_VT_START, &ok);
			uint32_t vt_end = csf_read_gpu_u32(mali_api.pgd, out + CS_OUT_HEAP_VT_END, &ok);
			uint32_t frag_end = csf_read_gpu_u32(mali_api.pgd, out + CS_OUT_HEAP_FRAG_END, &ok);
			hakios_say("mali: tiler oom q=%u chunk=%d total=%u ptr=%#llx vt=%u..%u frag_end=%u t=%llu ms\n", q, idx,
			    mali_api.c[c].heap_nchunks, (unsigned long long)ptr, vt_start, vt_end, frag_end,
			    (unsigned long long)(now_us() / 1000ULL));
		}
	}
}

void
hakios_mali_poll(void)
{
	for (unsigned c = 0; c < mali_api.nclients; c++) {
		if (mali_api.c[c].group_live) {
			mali_poll_client(c);
		}
	}
	mali_sched_run(false);                  /* time slices between live groups (returns at once with one live group) */
}

static unsigned mali_dumps;

/* The queue's done sequence number (its CPU-side copy, as the waits read it) */
uint32_t
hakios_mali_seq_value(unsigned c, unsigned queue)
{
	if (!mali_api.c[c].group_live || queue >= mali_api.c[c].nqueues) {
		return 0;
	}
	mali_inval_range((const void *)&mali_api.c[c].sync[queue * 2U], 4U);
	return mali_api.c[c].sync[queue * 2U];
}

/* bit c set: client c (c != 0) had its first stall logged by mali_slot_stall_dump */
static uint32_t mali_stall_logged;

/*
 * The first stall of client c != 0 (once per boot per client): the CS's request/ack, config (user doorbell id),
 * ring base/size, user I/O VAs, insert/extract, the CS status words, and the CSG's and GLB's doorbell words. Read only.
 */
static void
mali_slot_stall_dump(unsigned c, unsigned queue)
{
	if (c == 0U || c >= MALI_CLIENTS || mali_api.c[c].slot < 0 || (mali_stall_logged & (1U << c)) != 0U) {
		return;
	}
	mali_stall_logged |= 1U << c;
	bool ok = true;
	uint64_t *pgd = mali_api.pgd;
	const uint64_t in = mali_if(c)->cs_in[queue], out = mali_if(c)->cs_out[queue];
	const uint64_t csg_in = mali_if(c)->in, csg_out = mali_if(c)->out;
	const uint64_t uo = mali_api.c[c].uout_va[queue];
	uint64_t extract = mali_uout_read64(c, queue);
	uint64_t ring = ((uint64_t)csf_read_gpu_u32(pgd, in + 0x14U, &ok) << 32) | csf_read_gpu_u32(pgd, in + 0x10U, &ok);
	hakios_say("mali: stall c=%u q=%u CS REQ=%#x ACK=%#x CONFIG=%#x db=%u ring=%#llx size=%#x insert=%#llx extract=%#llx\n",
	    c, queue, csf_read_gpu_u32(pgd, in + 0x00U, &ok), csf_read_gpu_u32(pgd, out + 0x00U, &ok),
	    csf_read_gpu_u32(pgd, in + 0x04U, &ok), mali_api.c[c].db[queue], (unsigned long long)ring,
	    csf_read_gpu_u32(pgd, in + 0x18U, &ok), (unsigned long long)mali_api.c[c].q[queue].insert,
	    (unsigned long long)extract);
	hakios_say("mali: stall c=%u q=%u STATUS wait=%#x req_res=%#x sb=%#x blocked=%#x cmd=%#llx fault=%#x fatal=%#x uin=%#llx uout=%#llx\n",
	    c, queue, csf_read_gpu_u32(pgd, out + 0x48U, &ok), csf_read_gpu_u32(pgd, out + 0x4cU, &ok),
	    csf_read_gpu_u32(pgd, out + 0x58U, &ok), csf_read_gpu_u32(pgd, out + 0x5cU, &ok),
	    (unsigned long long)(((uint64_t)csf_read_gpu_u32(pgd, out + 0x44U, &ok) << 32) |
	    csf_read_gpu_u32(pgd, out + 0x40U, &ok)), csf_read_gpu_u32(pgd, out + 0x80U, &ok),
	    csf_read_gpu_u32(pgd, out + 0x84U, &ok), (unsigned long long)mali_api.c[c].uin_va[queue],
	    (unsigned long long)uo);
	hakios_say("mali: stall c=%u CSG REQ=%#x ACK=%#x DB_REQ=%#x DB_ACK=%#x IRQ_REQ=%#x IRQ_ACK=%#x\n", c,
	    csf_read_gpu_u32(pgd, csg_in + 0x00U, &ok), csf_read_gpu_u32(pgd, csg_out + 0x00U, &ok),
	    csf_read_gpu_u32(pgd, csg_in + 0x08U, &ok), csf_read_gpu_u32(pgd, csg_out + 0x08U, &ok),
	    csf_read_gpu_u32(pgd, csg_in + 0x0cU, &ok), csf_read_gpu_u32(pgd, csg_out + 0x0cU, &ok));
	hakios_say("mali: stall c=%u GLB REQ=%#x ACK=%#x DB_REQ=%#x DB_ACK=%#x bit%u req^ack=%u\n", c,
	    mali_api.glb_in[0], mali_api.glb_out[0], mali_api.glb_in[2], mali_api.glb_out[2],
	    (unsigned)mali_api.c[c].slot, ((mali_api.glb_in[2] ^ mali_api.glb_out[2]) >> mali_api.c[c].slot) & 1U);
}

/*
 * A stall's state: the group's and every queue's interface words, the GPU's fault and shader state, the heap. At most
 * four per boot (each is a few dozen lines of the serial log).
 */
void
hakios_mali_dump(unsigned c, unsigned queue, const char *why)
{
	if (!mali_api.c[c].group_live || queue >= mali_api.c[c].nqueues) {
		return;
	}
	mali_slot_stall_dump(c, queue);
	if (mali_dumps >= 4U) {
		return;
	}
	if (mali_api.c[c].slot < 0) {
		mali_dumps++;
		hakios_say("mali: DUMP %u (%s) client %u has no slot: seq last=%u done=%u active=%d\n", mali_dumps, why, c,
		    mali_api.c[c].q[queue].seq, hakios_mali_seq_value(c, queue), mali_sched_active);
		return;
	}
	mali_dumps++;
	uint64_t *pgd = mali_api.pgd;
	bool ok = true;
	const uint64_t csg_in = mali_if(c)->in, csg_out = mali_if(c)->out;
	hakios_say("mali: DUMP %u (%s) stalled queue=%u seq last=%u done=%u hung=%u\n", mali_dumps, why, queue,
	    mali_api.c[c].q[queue].seq, hakios_mali_seq_value(c, queue), mali_api.c[c].hung ? 1U : 0U);
	for (unsigned q = 0; q < mali_api.c[c].nqueues; q++) {
		const uint64_t in = mali_if(c)->cs_in[q], out = mali_if(c)->cs_out[q];
		uint64_t extract = mali_uout_read64(c, q);
		hakios_say("mali: DUMP cs%u insert=%#llx extract=%#llx seq=%u req=%#x ack=%#x status_wait=%#x\n", q,
		    (unsigned long long)mali_api.c[c].q[q].insert, (unsigned long long)extract, mali_api.c[c].q[q].seq,
		    csf_read_gpu_u32(pgd, in + 0x00U, &ok), csf_read_gpu_u32(pgd, out + 0x00U, &ok),
		    csf_read_gpu_u32(pgd, out + CS_OUT_STATUS_WAIT, &ok));
		hakios_say("mali: DUMP cs%u fault=%#x fatal=%#x fault_info=%#llx fatal_info=%#llx heap start=%#llx end=%#llx\n",
		    q, csf_read_gpu_u32(pgd, out + 0x80U, &ok), csf_read_gpu_u32(pgd, out + 0x84U, &ok),
		    (unsigned long long)(((uint64_t)csf_read_gpu_u32(pgd, out + 0x8cU, &ok) << 32) |
		    csf_read_gpu_u32(pgd, out + 0x88U, &ok)),
		    (unsigned long long)(((uint64_t)csf_read_gpu_u32(pgd, out + 0x94U, &ok) << 32) |
		    csf_read_gpu_u32(pgd, out + 0x90U, &ok)),
		    (unsigned long long)(((uint64_t)csf_read_gpu_u32(pgd, in + CS_IN_HEAP_START + 4U, &ok) << 32) |
		    csf_read_gpu_u32(pgd, in + CS_IN_HEAP_START, &ok)),
		    (unsigned long long)(((uint64_t)csf_read_gpu_u32(pgd, in + CS_IN_HEAP_END + 4U, &ok) << 32) |
		    csf_read_gpu_u32(pgd, in + CS_IN_HEAP_END, &ok)));
		hakios_say("mali: DUMP cs%u heap vt=%u..%u frag_end=%u addr=%#x\n", q,
		    csf_read_gpu_u32(pgd, out + CS_OUT_HEAP_VT_START, &ok), csf_read_gpu_u32(pgd, out + CS_OUT_HEAP_VT_END, &ok),
		    csf_read_gpu_u32(pgd, out + CS_OUT_HEAP_FRAG_END, &ok), csf_read_gpu_u32(pgd, out + CS_OUT_HEAP_ADDRESS, &ok));
	}
	hakios_say("mali: DUMP csg req=%#x ack=%#x state=%u ep cur=%#x req=%#x irq req=%#x ack=%#x db req=%#x ack=%#x\n",
	    csf_read_gpu_u32(pgd, csg_in + 0x00U, &ok), csf_read_gpu_u32(pgd, csg_out + 0x00U, &ok),
	    csf_read_gpu_u32(pgd, csg_out + 0x18U, &ok) & 0x7U, csf_read_gpu_u32(pgd, csg_out + 0x10U, &ok),
	    csf_read_gpu_u32(pgd, csg_out + 0x14U, &ok), csf_read_gpu_u32(pgd, csg_out + 0x0cU, &ok),
	    csf_read_gpu_u32(pgd, csg_in + 0x0cU, &ok), csf_read_gpu_u32(pgd, csg_in + 0x08U, &ok),
	    csf_read_gpu_u32(pgd, csg_out + 0x08U, &ok));
	hakios_say("mali: DUMP glb req=%#x ack=%#x db req=%#x ack=%#x\n", mali_api.glb_in[0], mali_api.glb_out[0],
	    mali_api.glb_in[2], mali_api.glb_out[2]);
	hakios_say("mali: DUMP gpu mcu=%#x fault=%#x(%#llx) shader_ready=%#x tiler_ready=%#x\n",
	    rd(mali_base + MALI_MCU_STATUS), rd(mali_base + MALI_GPU_FAULTSTATUS),
	    (unsigned long long)(((uint64_t)rd(mali_base + MALI_GPU_FAULTADDR_HI) << 32) | rd(mali_base + MALI_GPU_FAULTADDR_LO)),
	    rd(mali_base + MALI_SHADER_READY_LO), rd(mali_base + MALI_TILER_READY_LO));
	for (unsigned i = 0; i <= 1U; i++) {
		const unsigned as = i == 0 ? 0U : (unsigned)mali_api.c[c].slot + 1U;
		hakios_say("mali: DUMP as%u fault=%#x(%#llx)\n", as, rd(mali_base + MALI_AS_REG(as, 0x1cU)),
		    (unsigned long long)(((uint64_t)rd(mali_base + MALI_AS_REG(as, 0x24U)) << 32) |
		    rd(mali_base + MALI_AS_REG(as, 0x20U))));
	}
	if (mali_api.c[c].heap_live) {
		mali_inval_range(mali_api.c[c].heap_ctx, 64U);
		const volatile uint64_t *ctx = (const volatile uint64_t *)mali_api.c[c].heap_ctx;
		hakios_say("mali: DUMP heap ctx[64B]=%#llx %#llx %#llx %#llx %#llx %#llx %#llx %#llx chunks=%u size=%#x ptr=%#llx\n",
		    (unsigned long long)ctx[0], (unsigned long long)ctx[1], (unsigned long long)ctx[2],
		    (unsigned long long)ctx[3], (unsigned long long)ctx[4], (unsigned long long)ctx[5],
		    (unsigned long long)ctx[6], (unsigned long long)ctx[7], mali_api.c[c].heap_nchunks, mali_api.c[c].heap_chunk_size,
		    (unsigned long long)mali_api.c[c].heap_ptr);
	}
}

/*
 * The hang watchdog's action: the group's CSG is terminated, and from now on its fences are over (seq_done) and its
 * submissions refused, until the group is destroyed and created again.
 */
void
hakios_mali_hang(unsigned c)
{
	if (!mali_api.c[c].group_live || mali_api.c[c].hung) {
		return;
	}
	uint32_t ended = mali_api_slot_terminate(c);
	mali_api.c[c].hung = true;
	if (ended == 0U) {
		mali_slot_drop(c);
	}
	if (mali_sched_active == (int)c) {
		mali_sched_active = -1;
	}
	mali_sched_alone();                     /* (one left, suspended for this one's sake, would wait for ever) */
	hakios_say("mali: group hung, terminated (slot state %u)\n", ended);
}

int
hakios_mali_hung(unsigned c)
{
	return mali_api.c[c].hung ? 1 : 0;
}

/* 0: seq reached; 1: timed out; 2: the queue took a fatal error (fatal_out) */
int
hakios_mali_group_wait(unsigned c, unsigned queue, uint32_t seq, uint32_t timeout_ms, uint32_t *fatal_out)
{
	bool ok = true;
	*fatal_out = 0;
	if (!mali_api.c[c].group_live || queue >= mali_api.c[c].nqueues) {
		return 1;
	}
	uint64_t deadline = now_us() + (uint64_t)timeout_ms * 1000ULL;
	for (unsigned i = 0; i < 100000U; i++) {
		mali_inval_range((const void *)&mali_api.c[c].sync[queue * 2U], 4U);
		if ((int32_t)(mali_api.c[c].sync[queue * 2U] - seq) >= 0) {
			return 0;
		}
		uint32_t fatal = mali_api.c[c].slot < 0 ? 0U :
		    csf_read_gpu_u32(mali_api.pgd, mali_if(c)->cs_out[queue] + 0x84U, &ok);
		if (fatal != 0U) {
			*fatal_out = fatal;
			return 2;
		}
		if (now_us() >= deadline) {
			return 1;
		}
		mali_irq_wait(mali_api.pgd, 2000ULL);
	}
	return 1;
}

static vm_offset_t mali_fw_shared_va;   /* the firmware's shared interface page, set once it has booted */
/* Map kernel memory kva (pages) into AS0 at va: the firmware's side of a slot's buffers */
static bool
mali_api_fw_map(uint64_t *pgd, uint64_t va, void *kva, unsigned pages, uint64_t leaf)
{
	for (unsigned i = 0; i < pages; i++) {
		uint64_t pa = (uint64_t)kvtophys((vm_offset_t)kva + (vm_offset_t)i * MALI_PAGE_SIZE);
		if (pa == 0 || !mali_mmu_map_page(pgd, va + (uint64_t)i * MALI_PAGE_SIZE, pa, leaf)) {
			return false;
		}
	}
	return true;
}

/*
 * The service's firmware side, after the boot self tests. Every CSG slot the firmware reports is read from its group
 * control block (CSG and CS interface VAs, the stream count), and kept while all its interfaces are there, from slot
 * 0 up. Client 0 keeps the boot's own buffers (the arguments: its suspend buffers and queue 0..2 user I/O). Clients c >= 1
 * get wired kernel memory mapped into AS0 at MALI_FW_IF_BASE + c * MALI_FW_IF_STRIDE: suspend buffers and user I/O.
 * Each client's ring and sequence page are wired too, mapped into the client's own AS by group create.
 */
static void
mali_api_setup(uint64_t *pgd, uint64_t susp0, uint64_t protm0, const uint64_t uin0[MALI_API_QUEUES],
    const uint64_t uout0[MALI_API_QUEUES], volatile uint8_t *uin0_cpu[MALI_API_QUEUES],
    volatile uint8_t *uout0_cpu[MALI_API_QUEUES])
{
	const volatile uint32_t *sh = (const volatile uint32_t *)mali_fw_shared_va;
	const uint64_t leaf_rw_sh = 0x65bULL | (1ULL << 54);
	const uint64_t leaf_nc_sh = 0x457ULL | (1ULL << 54);

	mali_api.ncsg = 0;
	if (sh == NULL) {
		hakios_say("mali: api setup: no shared interface\n");
		return;
	}
	uint32_t grp_num = sh[0x10U / 4U];
	uint32_t grp_stride = sh[0x14U / 4U];
	for (unsigned i = 0; i < grp_num && i < MALI_CSG_MAX; i++) {
		const uint64_t gva = 0x4001000ULL + (uint64_t)i * grp_stride;
		struct mali_csg_if *g = &mali_api.csg[i];
		bool ok = true;
		g->in = csf_read_gpu_u32(pgd, gva + 0x04U, &ok);
		g->out = csf_read_gpu_u32(pgd, gva + 0x08U, &ok);
		uint32_t s_num = csf_read_gpu_u32(pgd, gva + 0x14U, &ok);
		uint32_t s_stride = csf_read_gpu_u32(pgd, gva + 0x18U, &ok);
		/* group control block (panthor layout): features, input_va, output_va, suspend_size, protm_suspend_size,
		 * stream_num, stream_stride. The sizes are what the firmware writes into our buffers. */
		g->features = csf_read_gpu_u32(pgd, gva + 0x00U, &ok);
		g->susp_size = csf_read_gpu_u32(pgd, gva + 0x0cU, &ok);
		g->protm_size = csf_read_gpu_u32(pgd, gva + 0x10U, &ok);
		g->stream_num = s_num;
		hakios_say("mali: api slot %u GCB features=%#x suspend_size=%#x protm_suspend_size=%#x stream_num=%u "
		    "stream_stride=%#x (mapped %#x each)\n", i, g->features, g->susp_size, g->protm_size, s_num, s_stride,
		    (unsigned)(MALI_FW_SUSP_PAGES * MALI_PAGE_SIZE));
		ok = ok && g->in != 0U && g->out != 0U && s_num >= MALI_API_QUEUES;
		for (unsigned j = 0; ok && j < MALI_API_QUEUES; j++) {
			const uint64_t sva = gva + 0x40ULL + (uint64_t)j * s_stride;
			g->cs_in[j] = csf_read_gpu_u32(pgd, sva + 0x04U, &ok);
			g->cs_out[j] = csf_read_gpu_u32(pgd, sva + 0x08U, &ok);
			ok = ok && g->cs_in[j] != 0U && g->cs_out[j] != 0U;
		}
		hakios_say("mali: api slot %u in=%#llx out=%#llx streams=%u stride=%#x ok=%u\n", i, (unsigned long long)g->in,
		    (unsigned long long)g->out, s_num, s_stride, ok ? 1U : 0U);
		if (!ok) {
			break;                                  /* slots are used from 0 up: stop at the first that is not there */
		}
		mali_api.ncsg = i + 1U;
	}

	/* a slot is a CSG slot with an address space of its own */
	const uint32_t as_present = rd(mali_base + 0x0018U);
	mali_api.nslots = 0;
	while (mali_api.nslots < mali_api.ncsg && mali_api.nslots < MALI_SLOTS &&
	    (as_present & (1U << (mali_api.nslots + 1U))) != 0U) {
		mali_api.slot_client[mali_api.nslots++] = -1;
	}
	/* the firmware writes SUSPEND_SIZE / PROTM_SUSPEND_SIZE bytes into a client's buffers, whatever slot it sits in */
	uint32_t susp_most = 0;
	for (unsigned i = 0; i < mali_api.nslots; i++) {
		susp_most = mali_api.csg[i].susp_size > susp_most ? mali_api.csg[i].susp_size : susp_most;
		susp_most = mali_api.csg[i].protm_size > susp_most ? mali_api.csg[i].protm_size : susp_most;
	}
	for (unsigned c = 0; c < MALI_CLIENTS; c++) {
		mali_api.c[c].slot = -1;
	}
	mali_api.nclients = 0;
	for (unsigned c = 0; c < MALI_CLIENTS; c++) {
		struct mali_client *cl = &mali_api.c[c];
		if (c == 0) {
			cl->susp_va = susp0;
			cl->protm_va = protm0;
			for (unsigned q = 0; q < MALI_API_QUEUES; q++) {
				cl->uin_va[q] = uin0[q];
				cl->uout_va[q] = uout0[q];
				cl->uin_cpu[q] = uin0_cpu[q];
				cl->uout_cpu[q] = uout0_cpu[q];
			}
			mali_api.nclients = 1U;
			continue;
		}
		if (susp_most > MALI_FW_SUSP_PAGES * MALI_PAGE_SIZE) {
			hakios_say("mali: api: firmware needs suspend buffers of %#x, mapped %#x: one client\n", susp_most,
			    (unsigned)(MALI_FW_SUSP_PAGES * MALI_PAGE_SIZE));
			break;
		}
		/* (the memory is kept over a recovery, which begins the firmware's tables anew) */
		const uint64_t base = MALI_FW_IF_BASE + (uint64_t)c * MALI_FW_IF_STRIDE;
		if (cl->susp_kva == NULL) {
			cl->susp_kva = mali_kmem_alloc(MALI_FW_SUSP_PAGES * MALI_PAGE_SIZE);
		}
		if (cl->protm_kva == NULL) {
			cl->protm_kva = mali_kmem_alloc(MALI_FW_SUSP_PAGES * MALI_PAGE_SIZE);
		}
		bool all = cl->susp_kva != NULL && cl->protm_kva != NULL &&
		    mali_api_fw_map(pgd, base + MALI_FW_SUSP_OFF, cl->susp_kva, MALI_FW_SUSP_PAGES, leaf_rw_sh) &&
		    mali_api_fw_map(pgd, base + MALI_FW_PROTM_OFF, cl->protm_kva, MALI_FW_SUSP_PAGES, leaf_rw_sh);
		cl->susp_va = base + MALI_FW_SUSP_OFF;
		cl->protm_va = base + MALI_FW_PROTM_OFF;
		for (unsigned q = 0; q < MALI_API_QUEUES && all; q++) {
			const uint64_t uin_va = base + MALI_FW_UIO_OFF + (uint64_t)q * 0x2000ULL;
			if (cl->uin_cpu[q] == NULL) {
				cl->uin_cpu[q] = (volatile uint8_t *)mali_kmem_alloc(MALI_PAGE_SIZE);
			}
			if (cl->uout_cpu[q] == NULL) {
				cl->uout_cpu[q] = (volatile uint8_t *)mali_kmem_alloc(MALI_PAGE_SIZE);
			}
			all = cl->uin_cpu[q] != NULL && cl->uout_cpu[q] != NULL &&
			    mali_api_fw_map(pgd, uin_va, (void *)(uintptr_t)cl->uin_cpu[q], 1U, leaf_nc_sh) &&
			    mali_api_fw_map(pgd, uin_va + MALI_PAGE_SIZE, (void *)(uintptr_t)cl->uout_cpu[q], 1U, leaf_nc_sh);
			cl->uin_va[q] = uin_va;
			cl->uout_va[q] = uin_va + MALI_PAGE_SIZE;
		}
		if (!all) {
			hakios_say("mali: api client %u: its firmware buffers are not mapped, %u clients kept\n", c, c);
			break;
		}
		mali_api.nclients = c + 1U;
	}
	if (mali_api.nclients > 1U) {
		(void)mali_as_flush(0U, MALI_FW_IF_BASE, (uint64_t)mali_api.nclients * MALI_FW_IF_STRIDE);
	}
	mali_api.ready = mali_api.nslots != 0U;
	hakios_say("mali: api ready: %u CSG slots, %u used, %u clients (%u of %u firmware tables)\n", mali_api.ncsg, mali_api.nslots,
	    mali_api.nclients, mali_pt_used, MALI_PT_PAGES_LIMIT);
}

static void
csf_c2_bind_queue(uint64_t *pgd, uint64_t pgd_pa, vm_offset_t glb_in_va, vm_offset_t glb_out_va)
{
	uint32_t fwlog_pre_ins = csf_dump_fwlog(pgd, "pre", 0U);
	/* csg_reg[0] inside MCU_SHARED (immediately after section [8] 0x4000000..0x4010000) */
	const uint64_t csg_reg_base = 0x4010000ULL;
	const uint64_t susp_gpu_va  = csg_reg_base + 0x0000ULL; /* 7 pages: 0x4010000..0x4016fff */
	const uint64_t protm_gpu_va = csg_reg_base + 0x7000ULL; /* 7 pages: 0x4017000..0x401dfff */
	const uint64_t uin_gpu_va   = csg_reg_base + 0xe000ULL; /* 1 page:  0x401e000 (CS_USER_INPUT) */
	const uint64_t uout_gpu_va  = csg_reg_base + 0xf000ULL; /* 1 page:  0x401f000 (CS_USER_OUTPUT) */
	const uint64_t ring_gpu_va  = 0x8010000ULL;             /* 16 pages (64 KiB) */
	const uint64_t scratch_gpu_va = 0x8020000ULL;           /* 1 page (C3/C4 scratch) */
	const uint64_t c4_gpu_va    = 0x8021000ULL;             /* 1 page (C4 job 1 shader + descs, EXEC) */
	const uint64_t c4_2_gpu_va  = 0x8022000ULL;             /* 1 page (C5 H1c job 2 shader + descs, EXEC) */
	const uint64_t leaf_rw_sh   = 0x65bULL | (1ULL << 54); /* RW + WB + SH + NX */
	const uint64_t leaf_rwx_sh  = 0x65bULL;                 /* RW + WB + SH + EXEC */
	const uint64_t leaf_ring_nc = 0x4d7ULL | (1ULL << 54); /* RO + NC + SH + NX */

	uint32_t pool_idx = MALI_PT_PAGES_LIMIT + MALI_FW_BLOCK_PAGES;
	for (uint32_t i = 0; i < 7U; i++, pool_idx++) {
		uint64_t pa = mali_pool_pa + (uint64_t)pool_idx * MALI_PAGE_SIZE;
		if (!mali_mmu_map_page(pgd, susp_gpu_va + (uint64_t)i * MALI_PAGE_SIZE, pa, leaf_rw_sh)) {
			hakios_say("mali: c2 map susp failed\n");
			return;
		}
	}
	uint32_t ring_pool_idx = pool_idx;
	for (uint32_t i = 0; i < 16U; i++, pool_idx++) {
		uint64_t pa = mali_pool_pa + (uint64_t)pool_idx * MALI_PAGE_SIZE;
		if (!mali_mmu_map_page(pgd, ring_gpu_va + (uint64_t)i * MALI_PAGE_SIZE, pa, leaf_ring_nc)) {
			hakios_say("mali: c2 map ring failed\n");
			return;
		}
	}
	uint64_t uin_pa = mali_pool_pa + (uint64_t)pool_idx++ * MALI_PAGE_SIZE;
	uint64_t uout_pa = mali_pool_pa + (uint64_t)pool_idx++ * MALI_PAGE_SIZE;
	uint64_t protm_zero_pa = mali_pool_pa + (uint64_t)pool_idx++ * MALI_PAGE_SIZE;
	uint32_t scratch_pool_idx = pool_idx++;
	uint64_t scratch_pa = mali_pool_pa + (uint64_t)scratch_pool_idx * MALI_PAGE_SIZE;
	uint32_t c4_pool_idx = pool_idx++;
	uint64_t c4_pa = mali_pool_pa + (uint64_t)c4_pool_idx * MALI_PAGE_SIZE;
	uint32_t c4_2_pool_idx = pool_idx++;
	uint64_t c4_2_pa = mali_pool_pa + (uint64_t)c4_2_pool_idx * MALI_PAGE_SIZE;
	for (uint32_t i = 0; i < 7U; i++) {
		if (!mali_mmu_map_page(pgd, protm_gpu_va + (uint64_t)i * MALI_PAGE_SIZE, protm_zero_pa, leaf_rw_sh)) {
			hakios_say("mali: c2 map protm failed\n");
			return;
		}
	}
	if (!mali_mmu_map_page(pgd, uin_gpu_va, uin_pa, leaf_rw_sh) ||
	    !mali_mmu_map_page(pgd, uout_gpu_va, uout_pa, leaf_rw_sh) ||
	    !mali_mmu_map_page(pgd, scratch_gpu_va, scratch_pa, leaf_rw_sh) ||
	    !mali_mmu_map_page(pgd, c4_gpu_va, c4_pa, leaf_rwx_sh) ||
	    !mali_mmu_map_page(pgd, c4_2_gpu_va, c4_2_pa, leaf_rwx_sh)) {
		hakios_say("mali: c2 map user io/scratch/c4 failed\n");
		return;
	}

	/*
	 * C5 H3/H4: CS1 and CS2 of group 0. Each has its own 16 KiB ring, its user I/O pages at the
	 * csg_reg slot kbase uses (CSG_REG_USERIO_VPFN: start + 2 * (nr_susp_pages + csi)), and its
	 * own descriptor page.
	 */
	const uint64_t ring1_gpu_va = 0x8030000ULL;            /* 4 pages, CS1 */
	const uint64_t ring2_gpu_va = 0x8038000ULL;            /* 4 pages, CS2 */
	const uint64_t uin1_gpu_va  = csg_reg_base + 0x10000ULL; /* 0x4020000 */
	const uint64_t uout1_gpu_va = csg_reg_base + 0x11000ULL; /* 0x4021000 */
	const uint64_t uin2_gpu_va  = csg_reg_base + 0x12000ULL; /* 0x4022000 */
	const uint64_t uout2_gpu_va = csg_reg_base + 0x13000ULL; /* 0x4023000 */
	const uint64_t c4_3_gpu_va  = 0x8023000ULL;            /* H3 job descriptors */
	const uint64_t c4_4_gpu_va  = 0x8024000ULL;            /* H4 job descriptors */
	uint32_t ring1_pool_idx = pool_idx; pool_idx += 4U;
	uint32_t ring2_pool_idx = pool_idx; pool_idx += 4U;
	uint32_t uio2_pool_idx = pool_idx; pool_idx += 4U;      /* uin1, uout1, uin2, uout2 */
	uint32_t c4_3_pool_idx = pool_idx++;
	uint32_t c4_4_pool_idx = pool_idx++;
	if (pool_idx > MALI_POOL_PAGES) {
		hakios_say("mali: c5 h3 pool exhausted idx=%u\n", pool_idx);
		return;
	}
	for (uint32_t i = 0; i < 4U; i++) {
		if (!mali_mmu_map_page(pgd, ring1_gpu_va + (uint64_t)i * MALI_PAGE_SIZE,
		        mali_pool_pa + (uint64_t)(ring1_pool_idx + i) * MALI_PAGE_SIZE, leaf_ring_nc) ||
		    !mali_mmu_map_page(pgd, ring2_gpu_va + (uint64_t)i * MALI_PAGE_SIZE,
		        mali_pool_pa + (uint64_t)(ring2_pool_idx + i) * MALI_PAGE_SIZE, leaf_ring_nc) ||
		    !mali_mmu_map_page(pgd, uin1_gpu_va + (uint64_t)i * MALI_PAGE_SIZE,
		        mali_pool_pa + (uint64_t)(uio2_pool_idx + i) * MALI_PAGE_SIZE, leaf_rw_sh)) {
			hakios_say("mali: c2 map h3/h4 rings/userio failed\n");
			return;
		}
	}
	if (!mali_mmu_map_page(pgd, c4_3_gpu_va, mali_pool_pa + (uint64_t)c4_3_pool_idx * MALI_PAGE_SIZE, leaf_rwx_sh) ||
	    !mali_mmu_map_page(pgd, c4_4_gpu_va, mali_pool_pa + (uint64_t)c4_4_pool_idx * MALI_PAGE_SIZE, leaf_rwx_sh)) {
		hakios_say("mali: c2 map h3/h4 descriptors failed\n");
		return;
	}

	/* Flush live AS0 per r49 for [0x4010000,+64KiB), [0x8000000,+256KiB) and the H3/H4 user I/O */
	const uint64_t lock_ranges[3] = { 0x4010000ULL | 16ULL, 0x8000000ULL | 18ULL, 0x4020000ULL | 14ULL };
	/* C5 IRQb: MMU interrupt count after each AS command (is MMU_IRQ bit 16 "AS0 command done"?) */
	uint32_t irqb_counts[9];
	unsigned irqb_n = 0;
	uint32_t irqb_before = __atomic_load_n(&mali_irq_mmu_count, __ATOMIC_ACQUIRE);
	for (unsigned r = 0; r < 3U; r++) {
		if (!wait_mask_clear(mali_base + MALI_AS_STATUS, 1U, 1000)) {
			dump_error_state("c2_as_pre");
			return;
		}
		wr64(mali_base + MALI_AS_LOCKADDR_LO, lock_ranges[r]);
		__asm__ volatile("dsb sy; isb" ::: "memory");
		wr(mali_base + MALI_AS_COMMAND, 2U); /* LOCK */
		if (!wait_mask_clear(mali_base + MALI_AS_STATUS, 1U, 10000)) {
			dump_error_state("c2_as_lock");
			return;
		}
		sleep_us(100);
		irqb_counts[irqb_n++] = __atomic_load_n(&mali_irq_mmu_count, __ATOMIC_ACQUIRE);
		wr(mali_base + MALI_AS_COMMAND, 5U); /* FLUSH_MEM */
		if (!wait_mask_clear(mali_base + MALI_AS_STATUS, 1U, 10000)) {
			dump_error_state("c2_as_flush_mem");
			return;
		}
		sleep_us(100);
		irqb_counts[irqb_n++] = __atomic_load_n(&mali_irq_mmu_count, __ATOMIC_ACQUIRE);
		wr(mali_base + MALI_AS_COMMAND, 3U); /* UNLOCK */
		if (!wait_mask_clear(mali_base + MALI_AS_STATUS, 1U, 10000)) {
			dump_error_state("c2_as_unlock");
			return;
		}
		sleep_us(100);
		irqb_counts[irqb_n++] = __atomic_load_n(&mali_irq_mmu_count, __ATOMIC_ACQUIRE);
	}
	hakios_say("mali: c5 irqb as-cmds before=%u after LOCK/FLUSH/UNLOCK x3: %u %u %u | %u %u %u | %u %u %u bits=%#x as0_faultstatus(at irq)=%#x\n",
	    irqb_before, irqb_counts[0], irqb_counts[1], irqb_counts[2], irqb_counts[3], irqb_counts[4],
	    irqb_counts[5], irqb_counts[6], irqb_counts[7], irqb_counts[8], mali_irq_mmu_bits, mali_irq_mmu_faultstatus);
	wr(mali_base + MALI_MMU_IRQ_CLEAR, 0xffffffffU);
	__asm__ volatile("dsb sy; isb" ::: "memory");

	/* Group 0 / CS 0 VAs from Stage C1 discovery */
	const uint64_t csg_in_va  = 0x4003000ULL;
	const uint64_t csg_out_va = 0x4007000ULL;
	const uint64_t cs_in_va   = 0x4003400ULL;
	const uint64_t cs_out_va  = 0x4007200ULL;
	uint32_t core_mask = rd(mali_base + MALI_SHADER_PRESENT_LO);

	/* 1. Program CS[0] input (per r49 program_cs) */
	csf_write_gpu_u32(pgd, cs_in_va + 0x10U, (uint32_t)ring_gpu_va);         /* CS_BASE_LO */
	csf_write_gpu_u32(pgd, cs_in_va + 0x14U, (uint32_t)(ring_gpu_va >> 32)); /* CS_BASE_HI */
	csf_write_gpu_u32(pgd, cs_in_va + 0x18U, 0x10000U);                      /* CS_SIZE (64 KiB) */
	csf_write_gpu_u32(pgd, cs_in_va + 0x30U, (uint32_t)uin_gpu_va);          /* CS_USER_INPUT_LO */
	csf_write_gpu_u32(pgd, cs_in_va + 0x34U, (uint32_t)(uin_gpu_va >> 32));  /* CS_USER_INPUT_HI */
	csf_write_gpu_u32(pgd, cs_in_va + 0x38U, (uint32_t)uout_gpu_va);         /* CS_USER_OUTPUT_LO */
	csf_write_gpu_u32(pgd, cs_in_va + 0x3cU, (uint32_t)(uout_gpu_va >> 32)); /* CS_USER_OUTPUT_HI */
	csf_write_gpu_u32(pgd, cs_in_va + 0x04U, (1U << 8) | 0U);                /* CS_CONFIG: user_db=1, prio=0 */
	csf_write_gpu_u32(pgd, cs_in_va + 0x40U, 0U);
	csf_write_gpu_u32(pgd, cs_in_va + 0x44U, 0U);
	csf_write_gpu_u32(pgd, cs_in_va + 0x48U, 0U);
	csf_write_gpu_u32(pgd, cs_in_va + 0x4cU, 0U);
	csf_write_gpu_u32(pgd, cs_in_va + 0x50U, 0U);
	csf_write_gpu_u32(pgd, cs_in_va + 0x54U, 0U);
	csf_write_gpu_u32(pgd, cs_in_va + 0x0cU, 0xffffffffU);                   /* CS_ACK_IRQ_MASK */

	bool ok = true;
	uint32_t cs_ack0 = csf_read_gpu_u32(pgd, cs_out_va + 0x00U, &ok);
	uint32_t cs_req = (cs_ack0 & 0x80000000U) | 0x1500U | 1U;                /* START + IDLE_ENABLE */
	csf_write_gpu_u32(pgd, cs_in_va + 0x00U, cs_req);                        /* CS_REQ */

	/* Ring CS[0] kernel doorbell via CSG_DB_REQ (toggle bit 0 vs CSG_DB_ACK) */
	uint32_t csg_db_ack0 = csf_read_gpu_u32(pgd, csg_out_va + 0x08U, &ok);
	csf_write_gpu_u32(pgd, csg_in_va + 0x08U, csg_db_ack0 ^ 1U);           /* CSG_DB_REQ */

	/* 2. Program CSG[0] input (per r49 program_csg_slot) */
	csf_write_gpu_u32(pgd, csg_in_va + 0x20U, core_mask);                    /* CSG_ALLOW_COMPUTE_LO */
	csf_write_gpu_u32(pgd, csg_in_va + 0x24U, 0U);                           /* CSG_ALLOW_COMPUTE_HI */
	csf_write_gpu_u32(pgd, csg_in_va + 0x28U, core_mask);                    /* CSG_ALLOW_FRAGMENT_LO */
	csf_write_gpu_u32(pgd, csg_in_va + 0x2cU, 0U);                           /* CSG_ALLOW_FRAGMENT_HI */
	csf_write_gpu_u32(pgd, csg_in_va + 0x30U, 1U);                           /* CSG_ALLOW_OTHER (tiler) */
	csf_write_gpu_u32(pgd, csg_in_va + 0x34U, 0x00010101U);                  /* CSG_EP_REQ: comp=1, frag=1, tiler=1 */
	csf_write_gpu_u32(pgd, csg_in_va + 0x54U, 1U);                           /* CSG_UID (non-zero per r49) */
	csf_write_gpu_u32(pgd, csg_in_va + 0x50U, 0U);                           /* CSG_CONFIG: AS0 */
	csf_write_gpu_u32(pgd, csg_in_va + 0x40U, (uint32_t)susp_gpu_va);        /* CSG_SUSPEND_BUF_LO */
	csf_write_gpu_u32(pgd, csg_in_va + 0x44U, (uint32_t)(susp_gpu_va >> 32));
	csf_write_gpu_u32(pgd, csg_in_va + 0x48U, (uint32_t)protm_gpu_va);       /* CSG_PROTM_SUSPEND_BUF_LO */
	csf_write_gpu_u32(pgd, csg_in_va + 0x4cU, (uint32_t)(protm_gpu_va >> 32));
	csf_write_gpu_u32(pgd, csg_in_va + 0x04U, 0xffffffffU);                  /* CSG_ACK_IRQ_MASK */

	uint32_t csg_ack0 = csf_read_gpu_u32(pgd, csg_out_va + 0x00U, &ok);
	uint32_t csg_req = ((csg_ack0 & 0x10U) ^ 0x10U) | 1U;                    /* toggle EP_CFG (bit 4) + STATE=START (1) */
	csf_write_gpu_u32(pgd, csg_in_va + 0x00U, csg_req);                      /* CSG_REQ */

	/* 3. Ring CSG slot 0 doorbell via GLB_DB_REQ (GLB input + 0x08) + DB0 */
	volatile uint32_t *glb_in = (volatile uint32_t *)glb_in_va;
	const volatile uint32_t *glb_out = (const volatile uint32_t *)glb_out_va;
	uint32_t glb_db_ack0 = glb_out[0x08U / 4U];
	hakios_say("mali: c2 pre-db GLB_DB_ACK=%#x CSG_IN:", glb_db_ack0);
	for (uint32_t off = 0; off <= 0x64U; off += 4U) {
		if (off == 0x00U || off == 0x04U || off == 0x08U || (off >= 0x20U && off <= 0x64U)) {
			hakios_say(" %02x=%#x", off, csf_read_gpu_u32(pgd, csg_in_va + off, &ok));
		}
	}
	hakios_say("\n");
	hakios_say("mali: c2 pre-db CS_IN:");
	for (uint32_t off = 0; off <= 0x50U; off += 4U) {
		hakios_say(" %02x=%#x", off, csf_read_gpu_u32(pgd, cs_in_va + off, &ok));
	}
	hakios_say("\n");

	glb_in[0x08U / 4U] = glb_db_ack0 ^ 1U;                                   /* GLB_DB_REQ slot 0 */
	__asm__ volatile("dsb sy; isb" ::: "memory");
	wr(mali_base + MALI_CSF_KERNEL_DB0, 1U);

	/* 4. Wait for CSG_ACK & CS_ACK (100ms budget) */
	uint32_t csg_ack = 0, cs_ack = 0;
	bool c2_ok = false;
	for (unsigned i = 0; i < 10000; i++) {
		csg_ack = csf_read_gpu_u32(pgd, csg_out_va + 0x00U, &ok);
		cs_ack = csf_read_gpu_u32(pgd, cs_out_va + 0x00U, &ok);
		if ((csg_ack & 0x17U) == (csg_req & 0x17U) && (cs_ack & 0x7U) == 1U) {
			c2_ok = true;
			break;
		}
		sleep_us(10);
	}
	uint32_t glb_db_ack1 = glb_out[0x08U / 4U];
	hakios_say("mali: c2 post-db GLB_DB_ACK=%#x CSG_OUT(00=%#x 08=%#x 0c=%#x 10=%#x 14=%#x 1c=%#x) CS_OUT(00=%#x 40=%#x 44=%#x 48=%#x)\n",
	    glb_db_ack1,
	    csf_read_gpu_u32(pgd, csg_out_va + 0x00U, &ok),
	    csf_read_gpu_u32(pgd, csg_out_va + 0x08U, &ok),
	    csf_read_gpu_u32(pgd, csg_out_va + 0x0cU, &ok),
	    csf_read_gpu_u32(pgd, csg_out_va + 0x10U, &ok),
	    csf_read_gpu_u32(pgd, csg_out_va + 0x14U, &ok),
	    csf_read_gpu_u32(pgd, csg_out_va + 0x1cU, &ok),
	    csf_read_gpu_u32(pgd, cs_out_va + 0x00U, &ok),
	    csf_read_gpu_u32(pgd, cs_out_va + 0x40U, &ok),
	    csf_read_gpu_u32(pgd, cs_out_va + 0x44U, &ok),
	    csf_read_gpu_u32(pgd, cs_out_va + 0x48U, &ok));

	uint32_t cs_fault = csf_read_gpu_u32(pgd, cs_out_va + 0x80U, &ok);
	uint32_t cs_fatal = csf_read_gpu_u32(pgd, cs_out_va + 0x84U, &ok);
	uint32_t ep_cur = csf_read_gpu_u32(pgd, csg_out_va + 0x10U, &ok);
	uint32_t ep_req = csf_read_gpu_u32(pgd, csg_out_va + 0x14U, &ok);
	uint32_t as0_fault = rd(mali_base + MALI_AS_FAULTSTATUS);
	uint64_t as0_faddr = ((uint64_t)rd(mali_base + MALI_AS_FAULTADDR_HI) << 32) |
	    rd(mali_base + MALI_AS_FAULTADDR_LO);
	sleep_us(2000);
	uint32_t as0_fault2 = rd(mali_base + MALI_AS_FAULTSTATUS);
	uint64_t as0_faddr2 = ((uint64_t)rd(mali_base + MALI_AS_FAULTADDR_HI) << 32) |
	    rd(mali_base + MALI_AS_FAULTADDR_LO);
	const char *region = "none";
	if (as0_fault != 0U) {
		if (as0_faddr >= susp_gpu_va && as0_faddr < susp_gpu_va + 7ULL * MALI_PAGE_SIZE) {
			region = "suspend";
		} else if (as0_faddr >= protm_gpu_va && as0_faddr < protm_gpu_va + 7ULL * MALI_PAGE_SIZE) {
			region = "protm-susp";
		} else if (as0_faddr >= ring_gpu_va && as0_faddr < ring_gpu_va + 16ULL * MALI_PAGE_SIZE) {
			region = "ring";
		} else if (as0_faddr >= uin_gpu_va && as0_faddr < uin_gpu_va + MALI_PAGE_SIZE) {
			region = "user-in";
		} else if (as0_faddr >= uout_gpu_va && as0_faddr < uout_gpu_va + MALI_PAGE_SIZE) {
			region = "user-out";
		} else {
			region = "other";
		}
	}
	hakios_say("mali: c2 bind ok=%u CSG_REQ=%#x CSG_ACK=%#x CS_REQ=%#x CS_ACK=%#x ep=(%#x/%#x) fault=%#x fatal=%#x\n",
	    c2_ok ? 1U : 0U, csg_req, csg_ack, cs_req, cs_ack, ep_cur, ep_req, cs_fault, cs_fatal);
	hakios_say("mali: c2 status MCU_STATUS=%u GLB_FATAL_STATUS=%#x SHADER_READY=%#x TILER_READY=%#x gpu_fault=%#x as0_fault=(%#x->%#x) faddr=(%#llx->%#llx)(%s)\n",
	    rd(mali_base + MALI_MCU_STATUS), glb_out[0x10U / 4U],
	    rd(mali_base + MALI_SHADER_READY_LO), rd(mali_base + MALI_TILER_READY_LO),
	    rd(mali_base + MALI_GPU_FAULTSTATUS), as0_fault, as0_fault2, as0_faddr, as0_faddr2, region);

	if (!c2_ok) {
		return;
	}

	/* Stage C4 v14: skip C3, run C4 as FIRST submit at offset 0x00 on fresh NC ring page */
	volatile uint64_t *ring_cpu = (volatile uint64_t *)(mali_pool_va + (uint64_t)ring_pool_idx * MALI_PAGE_SIZE);
	volatile uint64_t *scratch_cpu = (volatile uint64_t *)(mali_pool_va + (uint64_t)scratch_pool_idx * MALI_PAGE_SIZE);
	scratch_cpu[0] = 0ULL;

	/* Stage C4 v8: readback CSG_IN + CS_IN after bind, then C4 compute + fwlog */
	hakios_say("mali: c4 rb CSG_IN:");
	for (uint32_t off = 0; off <= 0x64U; off += 4U) {
		if (off == 0x00U || off == 0x04U || off == 0x08U || (off >= 0x20U && off <= 0x64U)) {
			hakios_say(" %02x=%#x", off, csf_read_gpu_u32(pgd, csg_in_va + off, &ok));
		}
	}
	hakios_say("\n");
	hakios_say("mali: c4 rb CS_IN:");
	for (uint32_t off = 0; off <= 0x54U; off += 4U) {
		hakios_say(" %02x=%#x", off, csf_read_gpu_u32(pgd, cs_in_va + off, &ok));
	}
	hakios_say("\n");

	/* Stage C4: minimal Valhall compute shader (STORE.i64 @r0:r1 <- r2:r3) */
	volatile uint8_t *c4_cpu = (volatile uint8_t *)(mali_pool_va + (uint64_t)c4_pool_idx * MALI_PAGE_SIZE);
	const uint64_t c4_out_gpu_va = scratch_gpu_va + 0x100ULL;
	const uint64_t c4_sync_gpu_va = scratch_gpu_va + 0x108ULL;
	const uint64_t c4_magic = 0x1337beefdeadc0deULL;
	csf_setup_shader_page(c4_cpu, c4_gpu_va, c4_out_gpu_va, c4_magic);
	scratch_cpu[0x100U / 8U] = 0ULL;
	scratch_cpu[0x108U / 8U] = 0ULL;
	scratch_cpu[0x110U / 8U] = 0ULL;
	mali_flush_range((const void *)scratch_cpu, MALI_PAGE_SIZE);

	/* Write 17 CS instructions at ring_cpu[0..16] (offset 0x00..0x88; v16 base) */
	unsigned idx = csf_emit_compute_job(ring_cpu, 0U, c4_gpu_va, 0x180U);
	idx = csf_emit_h2c_tail(ring_cpu, idx, c4_sync_gpu_va);
	const uint32_t c4_insert = idx * 8U; /* (17 + 4) * 8 = 0xA8 */
	for (unsigned ri = 17U; ri < idx; ri++) {
		hakios_say("mali: c5 h2c ring +%02x: %016llx\n", ri * 8U, ring_cpu[ri]);
	}
	mali_flush_range((const void *)ring_cpu, MALI_PAGE_SIZE);
	__asm__ volatile("dsb sy; isb" ::: "memory");

	csf_write_gpu_u32(pgd, uin_gpu_va + 0x00U, c4_insert);
	csf_write_gpu_u32(pgd, uin_gpu_va + 0x04U, 0U);
	__asm__ volatile("dsb sy; isb" ::: "memory");
	uint32_t csg_dback0 = csf_read_gpu_u32(pgd, csg_out_va + 0x08U, &ok);
	csf_write_gpu_u32(pgd, csg_in_va + 0x08U, csg_dback0 ^ 1U);
	glb_in[0x08U / 4U] = glb_out[0x08U / 4U] ^ 1U;
	__asm__ volatile("dsb sy; isb" ::: "memory");
	wr(mali_base + MALI_CSF_KERNEL_DB0, 1U);

	uint64_t c4_extract = 0;
	uint32_t c4_shader_seen = 0;
	uint64_t c4_deadline = now_us() + 2000000ULL;
	for (unsigned i = 0; i < 1000U && now_us() < c4_deadline; i++) {
		uint32_t sr = rd(mali_base + MALI_SHADER_READY_LO);
		if (sr != 0U) {
			c4_shader_seen |= sr;
		}
		c4_extract = ((uint64_t)csf_read_gpu_u32(pgd, uout_gpu_va + 0x04U, &ok) << 32) |
		    csf_read_gpu_u32(pgd, uout_gpu_va + 0x00U, &ok);
		if (c4_extract == (uint64_t)c4_insert) {
			break;
		}
		sleep_us(2000);
	}

	if (c4_extract != (uint64_t)c4_insert) {
		/* Trigger CSG_STATUS_UPDATE (bit 5 = 0x20) so FW populates cs_out.status_* and csg_out */
		uint32_t su_req = csf_read_gpu_u32(pgd, csg_in_va + 0x00U, &ok) ^ 0x20U;
		csf_write_gpu_u32(pgd, csg_in_va + 0x00U, su_req);
		glb_in[0x08U / 4U] = glb_out[0x08U / 4U] ^ 1U;
		__asm__ volatile("dsb sy; isb" ::: "memory");
		wr(mali_base + MALI_CSF_KERNEL_DB0, 1U);
		for (unsigned i = 0; i < 5000; i++) {
			uint32_t su_ack = csf_read_gpu_u32(pgd, csg_out_va + 0x00U, &ok);
			if ((su_ack & 0x20U) == (su_req & 0x20U)) {
				break;
			}
			sleep_us(10);
		}
	}

	/* C5 H2c: deferred SYNC_ADD64 may land after extract advances; bounded poll */
	uint64_t c4_sync_val = 0;
	unsigned h2c_iters = 0;
	{
		uint64_t h2c_deadline = now_us() + 20000ULL;
		for (; h2c_iters < 100U && now_us() < h2c_deadline; h2c_iters++) {
			mali_flush_range((const void *)scratch_cpu, MALI_PAGE_SIZE);
			__asm__ volatile("dsb sy; isb" ::: "memory");
			c4_sync_val = scratch_cpu[0x108U / 8U];
			if (c4_sync_val != 0ULL) {
				break;
			}
			sleep_us(200);
		}
	}
	mali_flush_range((const void *)scratch_cpu, MALI_PAGE_SIZE);
	__asm__ volatile("dsb sy; isb" ::: "memory");
	uint64_t c4_out_val = scratch_cpu[0x100U / 8U];
	uint32_t c4_cs_fault = csf_read_gpu_u32(pgd, cs_out_va + 0x80U, &ok);
	uint32_t c4_cs_fatal = csf_read_gpu_u32(pgd, cs_out_va + 0x84U, &ok);
	uint64_t c4_cmd_ptr = ((uint64_t)csf_read_gpu_u32(pgd, cs_out_va + 0x44U, &ok) << 32) |
	    csf_read_gpu_u32(pgd, cs_out_va + 0x40U, &ok);
	uint32_t c4_st_wait = csf_read_gpu_u32(pgd, cs_out_va + 0x48U, &ok);
	uint32_t c4_st_res  = csf_read_gpu_u32(pgd, cs_out_va + 0x4cU, &ok);
	uint32_t c4_st_sb   = csf_read_gpu_u32(pgd, cs_out_va + 0x58U, &ok);
	uint32_t c4_st_blk  = csf_read_gpu_u32(pgd, cs_out_va + 0x5cU, &ok);
	uint32_t c4_as0_fault = rd(mali_base + MALI_AS_FAULTSTATUS);
	uint64_t c4_as0_faddr = ((uint64_t)rd(mali_base + MALI_AS_FAULTADDR_HI) << 32) |
	    rd(mali_base + MALI_AS_FAULTADDR_LO);
	hakios_say("mali: c4 csg_out 00=%#x 04=%#x 08=%#x 0c=%#x 10=%#x 14=%#x 18=%#x 1c=%#x 20=%#x 24=%#x\n",
	    csf_read_gpu_u32(pgd, csg_out_va + 0x00U, &ok),
	    csf_read_gpu_u32(pgd, csg_out_va + 0x04U, &ok),
	    csf_read_gpu_u32(pgd, csg_out_va + 0x08U, &ok),
	    csf_read_gpu_u32(pgd, csg_out_va + 0x0cU, &ok),
	    csf_read_gpu_u32(pgd, csg_out_va + 0x10U, &ok),
	    csf_read_gpu_u32(pgd, csg_out_va + 0x14U, &ok),
	    csf_read_gpu_u32(pgd, csg_out_va + 0x18U, &ok),
	    csf_read_gpu_u32(pgd, csg_out_va + 0x1cU, &ok),
	    csf_read_gpu_u32(pgd, csg_out_va + 0x20U, &ok),
	    csf_read_gpu_u32(pgd, csg_out_va + 0x24U, &ok));
	hakios_say("mali: c4 glb_out 00=%#x 04=%#x 08=%#x 0c=%#x 10=%#x 14=%#x 18=%#x 1c=%#x 20=%#x 24=%#x 28=%#x 2c=%#x\n",
	    glb_out[0x00U / 4U], glb_out[0x04U / 4U], glb_out[0x08U / 4U], glb_out[0x0cU / 4U],
	    glb_out[0x10U / 4U], glb_out[0x14U / 4U], glb_out[0x18U / 4U], glb_out[0x1cU / 4U],
	    glb_out[0x20U / 4U], glb_out[0x24U / 4U], glb_out[0x28U / 4U], glb_out[0x2cU / 4U]);
	hakios_say("mali: c4 pwr L2_RDY=%#x TILER_RDY=%#x SH_RDY=%#x SH_TRANS=%#x SH_ACTIVE=%#x\n",
	    rd(mali_base + 0x0160U), rd(mali_base + MALI_TILER_READY_LO),
	    rd(mali_base + MALI_SHADER_READY_LO), rd(mali_base + 0x01c0U), rd(mali_base + 0x0200U));
	hakios_say("mali: c4 cs_out cmd=%#llx wait=%#x req_res=%#x sb=%#x blocked=%u\n",
	    c4_cmd_ptr, c4_st_wait, c4_st_res, c4_st_sb, c4_st_blk);
	hakios_say("mali: c4 ok=%u insert=%#x extract=%#llx out=%#llx sync=%#llx SHADER_READY=(seen=%#x now=%#x) fault=%#x fatal=%#x MCU_STATUS=%u as0_fault=%#x faddr=%#llx\n",
	    (c4_extract == (uint64_t)c4_insert && c4_out_val == c4_magic && c4_shader_seen != 0U) ? 1U : 0U,
	    c4_insert, c4_extract, c4_out_val, c4_sync_val,
	    c4_shader_seen, rd(mali_base + MALI_SHADER_READY_LO),
	    c4_cs_fault, c4_cs_fatal, rd(mali_base + MALI_MCU_STATUS),
	    c4_as0_fault, c4_as0_faddr);
	hakios_say("mali: c5 h2c fatal_info=%#x:%#x fault_info=%#x:%#x\n",
	    csf_read_gpu_u32(pgd, cs_out_va + 0x94U, &ok), csf_read_gpu_u32(pgd, cs_out_va + 0x90U, &ok),   /* CS_FATAL_INFO */
	    csf_read_gpu_u32(pgd, cs_out_va + 0x8cU, &ok), csf_read_gpu_u32(pgd, cs_out_va + 0x88U, &ok));  /* CS_FAULT_INFO */
	hakios_say("mali: c5 h2c ok=%u sync=%#llx iters=%u insert=%#x extract=%#llx out=%#llx fault=%#x fatal=%#x\n",
	    (c4_sync_val == 1ULL && c4_extract == (uint64_t)c4_insert && c4_out_val == c4_magic &&
	    c4_cs_fault == 0U && c4_cs_fatal == 0U) ? 1U : 0U,
	    c4_sync_val, h2c_iters, c4_insert, c4_extract, c4_out_val, c4_cs_fault, c4_cs_fatal);
	(void)csf_dump_fwlog(pgd, "post", fwlog_pre_ins);

	uint32_t tl_ins = csf_read_gpu_u32(pgd, CSF_TL_PTRS_VA, &ok);
	uint32_t tl_ext = csf_read_gpu_u32(pgd, CSF_TL_PTRS_VA + 0x40ULL, &ok);
	hakios_say("mali: timeline ins=%#x ext=%#x desc=(%#x %#x %#x %#x en=%#x)\n",
	    tl_ins, tl_ext,
	    csf_read_gpu_u32(pgd, 0x41006cULL, &ok),
	    csf_read_gpu_u32(pgd, 0x410070ULL, &ok),
	    csf_read_gpu_u32(pgd, 0x410074ULL, &ok),
	    csf_read_gpu_u32(pgd, 0x410078ULL, &ok),
	    csf_read_gpu_u32(pgd, 0x411610ULL, &ok));
	uint32_t tl_dump = tl_ins;
	if (tl_dump > 256U) {
		tl_dump = 256U;
	}
	for (uint32_t off = 0; off < tl_dump; off += 16U) {
		uint32_t w0 = csf_read_gpu_u32(pgd, CSF_TL_DATA_VA + off + 0U, &ok);
		uint32_t w1 = csf_read_gpu_u32(pgd, CSF_TL_DATA_VA + off + 4U, &ok);
		uint32_t w2 = csf_read_gpu_u32(pgd, CSF_TL_DATA_VA + off + 8U, &ok);
		uint32_t w3 = csf_read_gpu_u32(pgd, CSF_TL_DATA_VA + off + 12U, &ok);
		char ascii[17];
		uint32_t ws[4] = { w0, w1, w2, w3 };
		for (unsigned wi = 0; wi < 4U; wi++) {
			for (unsigned bi = 0; bi < 4U; bi++) {
				uint8_t ch = (uint8_t)((ws[wi] >> (bi * 8U)) & 0xffU);
				ascii[wi * 4U + bi] = (ch >= 0x20U && ch <= 0x7eU) ? (char)ch : '.';
			}
		}
		ascii[16] = '\0';
		hakios_say("mali: timeline +%03x: %08x %08x %08x %08x | %s\n",
		    off, w0, w1, w2, w3, ascii);
	}

	if (c4_extract != (uint64_t)c4_insert) {
		const volatile uint32_t *susp_cpu = (const volatile uint32_t *)(mali_pool_va + 256U * MALI_PAGE_SIZE);
		const uint32_t susp_total_words = 7U * (MALI_PAGE_SIZE / 4U);
		hakios_say("mali: c4 stall -> phase1 susp_pre\n");
		v12_dump_susp_buf("h1c p1", susp_cpu, susp_total_words, false);
		(void)v11_phase2_suspend(pgd, csg_in_va, csg_out_va, cs_out_va, glb_in, glb_out);
		hakios_say("mali: c4 stall -> phase3 susp_post\n");
		v12_dump_susp_buf("h1c p3", susp_cpu, susp_total_words, true);
		return;
	}

	/* C5 H1c: Job 2 on same CS0/ring using fresh descriptor page c4_2_gpu_va (0x8022000) */
	volatile uint8_t *c4_2_cpu = (volatile uint8_t *)(mali_pool_va + (uint64_t)c4_2_pool_idx * MALI_PAGE_SIZE);
	const uint64_t c4_2_out_gpu_va = scratch_gpu_va + 0x110ULL;
	const uint64_t c4_2_magic = 0xcafebabe12345678ULL;
	csf_setup_shader_page(c4_2_cpu, c4_2_gpu_va, c4_2_out_gpu_va, c4_2_magic);

	/* Zero both outputs; job 1's FAU magic is rewritten so a replay of job 1 shows in out */
	scratch_cpu[0x100U / 8U] = 0ULL;
	scratch_cpu[0x110U / 8U] = 0ULL;
	mali_flush_range((const void *)scratch_cpu, MALI_PAGE_SIZE);
	__asm__ volatile("dsb sy; isb" ::: "memory");
	csf_setup_shader_page(c4_cpu, c4_gpu_va, c4_out_gpu_va, 0x1111111122222222ULL);

	/* Suspend/resume between jobs: flushes the CP prefetch window (H1d); resume uses RESUME (H1n) */
	(void)v11_phase2_suspend(pgd, csg_in_va, csg_out_va, cs_out_va, glb_in, glb_out);
	v11_phase4_resume(pgd, csg_in_va, csg_out_va, uout_gpu_va, glb_in, glb_out, c4_insert);
	/* Job 2 appended after job 1 on the same ring */
	unsigned h1_idx = csf_emit_compute_job(ring_cpu, idx, c4_2_gpu_va, 0x180U);
	const uint32_t h1_insert = h1_idx * 8U;
	mali_flush_range((const void *)ring_cpu, MALI_PAGE_SIZE);
	__asm__ volatile("dsb sy; isb" ::: "memory");

	/* Kick CS0: CS_USER_INPUT insert, CSG_DB + GLB_DB toggles, KERNEL_DB0, USER_DB1 */
	csf_write_gpu_u32(pgd, uin_gpu_va + 0x00U, h1_insert);
	csf_write_gpu_u32(pgd, uin_gpu_va + 0x04U, 0U);
	__asm__ volatile("dsb sy; isb" ::: "memory");
	csg_dback0 = csf_read_gpu_u32(pgd, csg_out_va + 0x08U, &ok);
	csf_write_gpu_u32(pgd, csg_in_va + 0x08U, csg_dback0 ^ 1U);
	glb_in[0x08U / 4U] = glb_out[0x08U / 4U] ^ 1U;
	__asm__ volatile("dsb sy; isb" ::: "memory");
	wr(mali_base + MALI_CSF_KERNEL_DB0, 1U);
	wr(mali_base + 0x90000U, 1U); /* USER_DB1 */

	uint64_t h1_extract = 0;
	uint64_t h1_deadline = now_us() + 2000000ULL;
	for (unsigned i = 0; i < 1000U && now_us() < h1_deadline; i++) {
		h1_extract = ((uint64_t)csf_read_gpu_u32(pgd, uout_gpu_va + 0x04U, &ok) << 32) |
		    csf_read_gpu_u32(pgd, uout_gpu_va + 0x00U, &ok);
		if (h1_extract == (uint64_t)h1_insert) {
			break;
		}
		sleep_us(2000);
	}

	/* Poll out, out2, SH_ACTIVE, SH_TRANS up to 100ms in 10ms steps */
	uint64_t h1_out1 = 0ULL;
	uint64_t h1_out2 = 0ULL;
	for (unsigned s = 0; s < 10U; s++) {
		sleep_us(10000);
		mali_flush_range((const void *)scratch_cpu, MALI_PAGE_SIZE);
		__asm__ volatile("dsb sy; isb" ::: "memory");
		h1_out1 = scratch_cpu[0x100U / 8U];
		h1_out2 = scratch_cpu[0x110U / 8U];
		if (h1_out1 != 0ULL || h1_out2 != 0ULL) {
			break;
		}
	}

	uint32_t h1_su_req = csf_read_gpu_u32(pgd, csg_in_va + 0x00U, &ok) ^ 0x20U;
	csf_write_gpu_u32(pgd, csg_in_va + 0x00U, h1_su_req);
	glb_in[0x08U / 4U] = glb_out[0x08U / 4U] ^ 1U;
	__asm__ volatile("dsb sy; isb" ::: "memory");
	wr(mali_base + MALI_CSF_KERNEL_DB0, 1U);
	uint64_t h1_su_deadline = now_us() + 50000ULL;
	for (unsigned i = 0; i < 500U && now_us() < h1_su_deadline; i++) {
		uint32_t su_ack = csf_read_gpu_u32(pgd, csg_out_va + 0x00U, &ok);
		if ((su_ack & 0x20U) == (h1_su_req & 0x20U)) {
			break;
		}
		sleep_us(100);
	}

	uint64_t h1_cmd_ptr = ((uint64_t)csf_read_gpu_u32(pgd, cs_out_va + 0x44U, &ok) << 32) |
	    csf_read_gpu_u32(pgd, cs_out_va + 0x40U, &ok);
	uint32_t h1_st_wait = csf_read_gpu_u32(pgd, cs_out_va + 0x48U, &ok);
	uint32_t h1_st_res  = csf_read_gpu_u32(pgd, cs_out_va + 0x4cU, &ok);
	uint32_t h1_st_sb   = csf_read_gpu_u32(pgd, cs_out_va + 0x58U, &ok);
	uint32_t h1_st_blk  = csf_read_gpu_u32(pgd, cs_out_va + 0x5cU, &ok);
	uint32_t h1_cs_fault = csf_read_gpu_u32(pgd, cs_out_va + 0x80U, &ok);
	uint32_t h1_cs_fatal = csf_read_gpu_u32(pgd, cs_out_va + 0x84U, &ok);
	uint32_t h1_as0_fault = rd(mali_base + MALI_AS_FAULTSTATUS);
	uint64_t h1_as0_faddr = ((uint64_t)rd(mali_base + MALI_AS_FAULTADDR_HI) << 32) |
	    rd(mali_base + MALI_AS_FAULTADDR_LO);
	hakios_say("mali: c5 h1d cs_out cmd=%#llx wait=%#x req_res=%#x sb=%#x blocked=%u\n",
	    h1_cmd_ptr, h1_st_wait, h1_st_res, h1_st_sb, h1_st_blk);
	hakios_say("mali: c5 h1d ok=%u insert=%#x extract=%#llx out=%#llx out2=%#llx fault=%#x fatal=%#x as0_fault=%#x faddr=%#llx\n",
	    (h1_extract == (uint64_t)h1_insert && h1_out1 == 0ULL && h1_out2 == c4_2_magic && h1_cs_fatal == 0U) ? 1U : 0U,
	    h1_insert, h1_extract, h1_out1, h1_out2, h1_cs_fault, h1_cs_fatal, h1_as0_fault, h1_as0_faddr);
	hakios_say("mali: c5 h2c post-c5 sync=%#llx (1 = no job-1 replay)\n", scratch_cpu[0x108U / 8U]);

	/*
	 * C5 H3: a second CS (CS1) in the running group 0, on its own fresh ring with the submit
	 * pending at CS start: compute job 3 (out3 @+0x118) + SYNC_ADD32 tail (sync3 @+0x120).
	 */
	const uint64_t c4_3_magic = 0xd00dfeed5eed0003ULL;
	volatile uint64_t *ring1_cpu = (volatile uint64_t *)(mali_pool_va + (uint64_t)ring1_pool_idx * MALI_PAGE_SIZE);
	volatile uint8_t *c4_3_cpu = (volatile uint8_t *)(mali_pool_va + (uint64_t)c4_3_pool_idx * MALI_PAGE_SIZE);
	csf_setup_shader_page(c4_3_cpu, c4_3_gpu_va, scratch_gpu_va + 0x118ULL, c4_3_magic);
	scratch_cpu[0x118U / 8U] = 0ULL;
	scratch_cpu[0x120U / 8U] = 0ULL;
	mali_flush_range((const void *)scratch_cpu, MALI_PAGE_SIZE);
	unsigned n3 = csf_emit_compute_job(ring1_cpu, 0U, c4_3_gpu_va, 0x180U);
	n3 = csf_emit_h2c_tail(ring1_cpu, n3, scratch_gpu_va + 0x120ULL);
	const uint32_t h3_insert = n3 * 8U;
	mali_flush_range((const void *)ring1_cpu, MALI_PAGE_SIZE);
	csf_write_gpu_u32(pgd, uin1_gpu_va + 0x00U, h3_insert);
	csf_write_gpu_u32(pgd, uin1_gpu_va + 0x04U, 0U);
	__asm__ volatile("dsb sy; isb" ::: "memory");
	bool h3_started = csf_g0_start_cs(pgd, csg_in_va, csg_out_va, glb_in, glb_out, 1U,
	    ring1_gpu_va, 0x4000U, uin1_gpu_va, uout1_gpu_va, 2U);
	uint64_t h3_extract = h3_started ? csf_poll_extract(pgd, uout1_gpu_va, h3_insert, 2000000ULL) : 0ULL;
	uint64_t h3_out = 0, h3_sync = 0;
	{
		uint64_t d = now_us() + 20000ULL;
		for (unsigned i = 0; i < 100U && now_us() < d; i++) {
			mali_flush_range((const void *)scratch_cpu, MALI_PAGE_SIZE);
			__asm__ volatile("dsb sy; isb" ::: "memory");
			h3_out = scratch_cpu[0x118U / 8U];
			h3_sync = scratch_cpu[0x120U / 8U];
			if (h3_sync != 0ULL) {
				break;
			}
			sleep_us(200);
		}
	}
	uint32_t h3_fault = csf_read_gpu_u32(pgd, CSF_G0_CS_OUT(1) + 0x80U, &ok);
	uint32_t h3_fatal = csf_read_gpu_u32(pgd, CSF_G0_CS_OUT(1) + 0x84U, &ok);
	uint32_t h3_cs0_fatal = csf_read_gpu_u32(pgd, cs_out_va + 0x84U, &ok);
	hakios_say("mali: c5 h3 ok=%u started=%u insert=%#x extract=%#llx out3=%#llx sync3=%#llx fault=%#x fatal=%#x cs0_fatal=%#x\n",
	    (h3_started && h3_extract == (uint64_t)h3_insert && h3_out == c4_3_magic && h3_sync == 1ULL &&
	    h3_fault == 0U && h3_fatal == 0U && h3_cs0_fatal == 0U) ? 1U : 0U,
	    h3_started ? 1U : 0U, h3_insert, h3_extract, h3_out, h3_sync, h3_fault, h3_fatal, h3_cs0_fatal);

	/*
	 * C5 H4: suspend/resume with a live queue mid-stream. CS2 blocks on SYNC_WAIT32 (wait obj
	 * @+0x130 > 0) ahead of compute job 4 (out4 @+0x128). The group is suspended and resumed
	 * while CS2 waits, then the CPU releases the wait and rings CS2.
	 */
	const uint64_t c4_4_magic = 0xd00dfeed5eed0004ULL;
	const uint64_t h4_wait_va = scratch_gpu_va + 0x130ULL;
	volatile uint64_t *ring2_cpu = (volatile uint64_t *)(mali_pool_va + (uint64_t)ring2_pool_idx * MALI_PAGE_SIZE);
	volatile uint8_t *c4_4_cpu = (volatile uint8_t *)(mali_pool_va + (uint64_t)c4_4_pool_idx * MALI_PAGE_SIZE);
	csf_setup_shader_page(c4_4_cpu, c4_4_gpu_va, scratch_gpu_va + 0x128ULL, c4_4_magic);
	scratch_cpu[0x128U / 8U] = 0ULL;
	scratch_cpu[0x130U / 8U] = 0ULL;
	mali_flush_range((const void *)scratch_cpu, MALI_PAGE_SIZE);
	unsigned n4 = 0;
	ring2_cpu[n4++] = (1ULL << 56) | (0ULL << 48) | h4_wait_va;            /* MOVE48 r0:r1, wait obj */
	ring2_cpu[n4++] = (2ULL << 56) | (2ULL << 48) | 0ULL;                  /* MOVE32 r2, 0 */
	ring2_cpu[n4++] = (39ULL << 56) | (0ULL << 40) | (2ULL << 32) | (1ULL << 28); /* SYNC_WAIT32 [r0:r1] > r2 */
	n4 = csf_emit_compute_job(ring2_cpu, n4, c4_4_gpu_va, 0x180U);
	const uint32_t h4_insert = n4 * 8U;
	mali_flush_range((const void *)ring2_cpu, MALI_PAGE_SIZE);
	csf_write_gpu_u32(pgd, uin2_gpu_va + 0x00U, h4_insert);
	csf_write_gpu_u32(pgd, uin2_gpu_va + 0x04U, 0U);
	__asm__ volatile("dsb sy; isb" ::: "memory");
	bool h4_started = csf_g0_start_cs(pgd, csg_in_va, csg_out_va, glb_in, glb_out, 2U,
	    ring2_gpu_va, 0x4000U, uin2_gpu_va, uout2_gpu_va, 3U);
	sleep_us(50000);
	mali_flush_range((const void *)scratch_cpu, MALI_PAGE_SIZE);
	__asm__ volatile("dsb sy; isb" ::: "memory");
	uint64_t h4_ext_pre = ((uint64_t)csf_read_gpu_u32(pgd, uout2_gpu_va + 0x04U, &ok) << 32) |
	    csf_read_gpu_u32(pgd, uout2_gpu_va + 0x00U, &ok);
	uint64_t h4_out_pre = scratch_cpu[0x128U / 8U];
	bool h4_blocked = h4_started && h4_ext_pre != (uint64_t)h4_insert && h4_out_pre == 0ULL;
	hakios_say("mali: c5 h4 pre started=%u blocked=%u ext=%#llx out4=%#llx\n",
	    h4_started ? 1U : 0U, h4_blocked ? 1U : 0U, h4_ext_pre, h4_out_pre);

	(void)v11_phase2_suspend(pgd, csg_in_va, csg_out_va, cs_out_va, glb_in, glb_out);
	mali_flush_range((const void *)scratch_cpu, MALI_PAGE_SIZE);
	__asm__ volatile("dsb sy; isb" ::: "memory");
	uint64_t h4_out_susp = scratch_cpu[0x128U / 8U];
	v11_phase4_resume(pgd, csg_in_va, csg_out_va, uout_gpu_va, glb_in, glb_out, h1_insert);

	scratch_cpu[0x130U / 8U] = 1ULL;                                       /* release the wait */
	mali_flush_range((const void *)scratch_cpu, MALI_PAGE_SIZE);
	__asm__ volatile("dsb sy; isb" ::: "memory");
	csf_g0_ring_cs(pgd, 0U, csg_in_va, csg_out_va, glb_in, glb_out, 2U);
	wr(mali_base + CSF_USER_DB(3), 1U);
	uint64_t h4_extract = h4_started ? csf_poll_extract(pgd, uout2_gpu_va, h4_insert, 2000000ULL) : 0ULL;
	uint64_t h4_out = 0;
	{
		uint64_t d = now_us() + 20000ULL;
		for (unsigned i = 0; i < 100U && now_us() < d; i++) {
			mali_flush_range((const void *)scratch_cpu, MALI_PAGE_SIZE);
			__asm__ volatile("dsb sy; isb" ::: "memory");
			h4_out = scratch_cpu[0x128U / 8U];
			if (h4_out != 0ULL) {
				break;
			}
			sleep_us(200);
		}
	}
	uint32_t h4_fault = csf_read_gpu_u32(pgd, CSF_G0_CS_OUT(2) + 0x80U, &ok);
	uint32_t h4_fatal = csf_read_gpu_u32(pgd, CSF_G0_CS_OUT(2) + 0x84U, &ok);
	/* nothing earlier may run again across this resume */
	uint64_t h4_sync1 = scratch_cpu[0x108U / 8U];
	uint64_t h4_sync3 = scratch_cpu[0x120U / 8U];
	uint64_t h4_out1 = scratch_cpu[0x100U / 8U];
	bool h4_no_replay = h4_sync1 == 1ULL && h4_sync3 == 1ULL && h4_out1 == 0ULL;
	hakios_say("mali: c5 h4 ok=%u blocked=%u out4_susp=%#llx insert=%#x extract=%#llx out4=%#llx fault=%#x fatal=%#x no_replay=%u (sync1=%#llx sync3=%#llx out=%#llx)\n",
	    (h4_blocked && h4_out_susp == 0ULL && h4_extract == (uint64_t)h4_insert && h4_out == c4_4_magic &&
	    h4_fault == 0U && h4_fatal == 0U && h4_no_replay) ? 1U : 0U,
	    h4_blocked ? 1U : 0U, h4_out_susp, h4_insert, h4_extract, h4_out, h4_fault, h4_fatal,
	    h4_no_replay ? 1U : 0U, h4_sync1, h4_sync3, h4_out1);

	/*
	 * C5 IRQ: the FW's JOB interrupts arrive and are taken; no MMU page fault and no GPU fault.
	 * MMU_IRQ bit 16 + n is AS n's command completion on this GPU (IRQb: one per LOCK/FLUSH/UNLOCK,
	 * FAULTSTATUS 0), so only bits 0..15 (page faults) count against it.
	 */
	hakios_say("mali: c5 irq ok=%u attached=%u job=%u (bits %#x) mmu=%u (bits %#x) gpu=%u (bits %#x)\n",
	    (mali_irq_attached && mali_irq_job_count > 0U && mali_irq_job_count <= MALI_IRQ_STORM &&
	    (mali_irq_mmu_bits & 0xffffU) == 0U && mali_irq_mmu_faultstatus == 0U &&
	    mali_irq_gpu_count == 0U) ? 1U : 0U,
	    mali_irq_attached ? 1U : 0U, mali_irq_job_count, mali_irq_job_bits,
	    mali_irq_mmu_count, mali_irq_mmu_bits, mali_irq_gpu_count, mali_irq_gpu_bits);

	(void)v11_phase2_suspend(pgd, csg_in_va, csg_out_va, cs_out_va, glb_in, glb_out);

	csf_c6_user_vm(pgd, glb_in, glb_out, uin_gpu_va, uout_gpu_va,
	    (volatile uint8_t *)(mali_pool_va + (uin_pa - mali_pool_pa)),
	    (volatile uint8_t *)(mali_pool_va + (uout_pa - mali_pool_pa)), susp_gpu_va, protm_gpu_va);

	/* Hand slot 0, CS0..2's user I/O and AS1 to the HakiosMali service */
	(void)v11_phase2_suspend(pgd, csg_in_va, csg_out_va, cs_out_va, glb_in, glb_out);
	/* the GPU's frequency, with the group suspended and before the service takes it (never stops the path: see above) */
	mali_freq_setup(rd(mbox0_sram + MBOX0_GPR13_OFF));
	mali_api.pgd = pgd;
	mali_api.glb_in = glb_in;
	mali_api.glb_out = glb_out;
	{
		const uint64_t uin0[MALI_API_QUEUES] = { uin_gpu_va, uin1_gpu_va, uin2_gpu_va };
		const uint64_t uout0[MALI_API_QUEUES] = { uout_gpu_va, uout1_gpu_va, uout2_gpu_va };
		volatile uint8_t *uin0_cpu[MALI_API_QUEUES] = {
			(volatile uint8_t *)(mali_pool_va + (uin_pa - mali_pool_pa)),
			(volatile uint8_t *)(mali_pool_va + (uint64_t)uio2_pool_idx * MALI_PAGE_SIZE),
			(volatile uint8_t *)(mali_pool_va + (uint64_t)(uio2_pool_idx + 2U) * MALI_PAGE_SIZE),
		};
		volatile uint8_t *uout0_cpu[MALI_API_QUEUES] = {
			(volatile uint8_t *)(mali_pool_va + (uout_pa - mali_pool_pa)),
			(volatile uint8_t *)(mali_pool_va + (uint64_t)(uio2_pool_idx + 1U) * MALI_PAGE_SIZE),
			(volatile uint8_t *)(mali_pool_va + (uint64_t)(uio2_pool_idx + 3U) * MALI_PAGE_SIZE),
		};
		mali_api_setup(pgd, susp_gpu_va, protm_gpu_va, uin0, uout0, uin0_cpu, uout0_cpu);
	}
	if (!mali_api.ready) {
		hakios_say("mali: api setup left no CSG slot: HakiosMali not started\n");
		return;
	}
	if (mali_bind_count == 0U) {
		hakios_say("mali: api ready, starting HakiosMali\n");
		mali_bind_count++;
		HakiosMaliStart();
	} else {
		/* a recovery rebound the queue on the rebooted firmware: the service is already running */
		mali_bind_count++;
		hakios_say("mali: api rebound after recovery (bind %u)\n", mali_bind_count);
	}
}

/* What mali_fw_boot leaves for mali_global_init: the AS0 tables and the firmware's interface pages */
static uint64_t *mali_fw_pgd;
static uint64_t mali_fw_pgd_pa;
static vm_offset_t mali_fw_glb_in_va, mali_fw_glb_out_va;
static bool mali_fw_booted;

/* Load the firmware into the static pool, map AS0 and boot the MCU. Sets mali_fw_booted on success. */
static void
mali_fw_boot(void)
{
	mali_fw_booted = false;
	uint64_t fw_size = 0;
	const uint8_t *fw = hakios_image_file("fw", "mali_csffw.bin", &fw_size, NULL);

	if (!fw || fw_size < 20) {
		hakios_say("mali: no fw/mali_csffw.bin in ramdisk (fw=%p size=%llu)\n", fw, fw_size);
		return;
	}

	uint32_t magic = *(const uint32_t *)(fw + 0);
	uint32_t hdr_end = *(const uint32_t *)(fw + 16);
	if (magic != 0xc3f13a6eU || hdr_end > fw_size) {
		hakios_say("mali: bad csffw header magic=%#x hdr_end=%#x size=%llu\n",
		    magic, hdr_end, fw_size);
		return;
	}

	/* Put MFG_SMMU (0x48600000, ARM SMMUv3) into bypass with ABORT=0 */
	uint32_t smmu_cr0 = rd(mfg_smmu + SMMU_CR0);
	uint32_t smmu_gbpa = rd(mfg_smmu + SMMU_GBPA);
	if (smmu_cr0 & 1U) {
		wr(mfg_smmu + SMMU_CR0, smmu_cr0 & ~1U);
		if (!wait_mask_clear(mfg_smmu + SMMU_CR0ACK, 1U, 10000)) {
			hakios_say("mali: smmu cr0 disable timeout (%#x)\n", rd(mfg_smmu + SMMU_CR0ACK));
			return;
		}
	}
	if (smmu_gbpa & (1U << 20)) {
		wr(mfg_smmu + SMMU_GBPA, (1U << 31) | (smmu_gbpa & ~(1U << 20)));
		if (!wait_mask_clear(mfg_smmu + SMMU_GBPA, 1U << 31, 10000)) {
			hakios_say("mali: smmu gbpa update timeout (%#x)\n", rd(mfg_smmu + SMMU_GBPA));
			return;
		}
	}

	/* Coherency = ACE_LITE (0); preserve reset L2_CONFIG */
	wr(mali_base + MALI_COHERENCY_ENABLE, 0U);

	/* ASN hash before L2 power-up, as panthor's MT6991 data (panthor_gpu_l2_config_set): regs {0xb, 0xe, 0x0} */
	static const uint32_t asn_hash[3] = { 0xbU, 0xeU, 0x0U };
	for (unsigned i = 0; i < 3U; i++) {
		wr(mali_base + MALI_GPU_ASN_HASH + 4U * i, asn_hash[i]);
	}
	wr(mali_base + MALI_L2_CONFIG, rd(mali_base + MALI_L2_CONFIG) | MALI_L2_CONFIG_ASN_HASH_EN);

	/* Power on L2 cache */
	wr64(mali_base + MALI_L2_PWRON_LO, 1ULL);
	bool l2_ok = false;
	for (unsigned i = 0; i < 10000; i++) {
		if (rd(mali_base + MALI_L2_READY_LO) & 1U) {
			l2_ok = true;
			break;
		}
		sleep_us(10);
	}
	if (!l2_ok) {
		hakios_say("mali: L2_READY timeout (%#x)\n", rd(mali_base + MALI_L2_READY_LO));
		dump_error_state("l2_pwron");
		return;
	}

	if (!mali_pool_init()) {
		hakios_say("mali: failed to alloc contiguous WCOMB pool\n");
		return;
	}

	uint64_t pgd_pa = 0;
	uint64_t *pgd = mali_alloc_pt_page(&pgd_pa);
	if (!pgd) {
		hakios_say("mali: failed to alloc MMU PGD\n");
		return;
	}
	uint8_t *fw_block = (uint8_t *)(mali_pool_va + MALI_PT_PAGES_LIMIT * MALI_PAGE_SIZE);
	uint64_t fw_block_pa = mali_pool_pa + MALI_PT_PAGES_LIMIT * MALI_PAGE_SIZE;
	hakios_say("mali: pool base=%#llx size=%#llx pgd_pa=%#llx fw_pa=%#llx\n",
	    mali_pool_pa, (unsigned long long)MALI_POOL_BYTES, pgd_pa, fw_block_pa);

	vm_offset_t shared_iface_va = 0, glb_in_va = 0, glb_out_va = 0, fw_log_va = 0;
	uint32_t off = 20;
	unsigned mapped_segs = 0, mapped_pages = 0;
	while (off + 4 <= hdr_end) {
		uint32_t ehdr = *(const uint32_t *)(fw + off);
		if (ehdr == 0) {
			break;
		}
		uint32_t etype = ehdr & 0xffU;
		uint32_t esize = (ehdr >> 8) & 0xfffffU;
		if (esize < 4 || off + esize > hdr_end) {
			break;
		}
		if (etype == 0 && esize >= 32) {
			const uint32_t *w = (const uint32_t *)(fw + off + 4);
			uint32_t flags = w[0];
			uint32_t va_start = w[1];
			uint32_t va_end = w[2];
			uint32_t data_start = w[3];
			uint32_t data_end = w[4];
			if (flags & CSF_FW_FLAG_PROTECTED) {
				off += esize;
				continue;
			}
			uint64_t sec_off_pa = 0, leaf_flags = 0;
			if (!csf_seg_layout(va_start, &sec_off_pa, &leaf_flags)) {
				hakios_say("mali: unexpected csffw segment va=%#x\n", va_start);
				return;
			}
			for (uint64_t va = va_start & ~0xfffULL; va < va_end; va += MALI_PAGE_SIZE) {
				uint64_t page_off = va - (va_start & ~0xfffULL);
				uint64_t fw_off = sec_off_pa + page_off;
				if (fw_off >= MALI_FW_BLOCK_PAGES * MALI_PAGE_SIZE) {
					hakios_say("mali: fw_off %#llx exceeds 240-page block\n", fw_off);
					return;
				}
				uint8_t *page = fw_block + fw_off;
				uint64_t pa = fw_block_pa + fw_off;
				if (data_end > data_start && data_end <= fw_size) {
					uint64_t seg_off = va - va_start;
					uint64_t total_data = (uint64_t)(data_end - data_start);
					if (seg_off < total_data) {
						uint64_t n = total_data - seg_off;
						if (n > MALI_PAGE_SIZE) {
							n = MALI_PAGE_SIZE;
						}
						mali_io_copy(page, fw + data_start + seg_off, n);
					}
				}
				if (!mali_mmu_map_page(pgd, va, pa, leaf_flags)) {
					hakios_say("mali: MMU map failed va=%#llx\n", va);
					return;
				}
				if (va == 0x4000000ULL) {
					shared_iface_va = (vm_offset_t)page;
				} else if (va == 0x4002000ULL) {
					glb_in_va = (vm_offset_t)page;
				} else if (va == 0x4006000ULL) {
					glb_out_va = (vm_offset_t)page;
				} else if (va == 0x411000ULL) {
					fw_log_va = (vm_offset_t)page;
				}
				mapped_pages++;
			}
			mapped_segs++;
		}
		off += esize;
	}
	if (mapped_segs == 0 || !shared_iface_va || !glb_in_va || !glb_out_va) {
		hakios_say("mali: incomplete csffw map segs=%u shared=(%#lx,%#lx,%#lx)\n",
		    mapped_segs, (unsigned long)shared_iface_va,
		    (unsigned long)glb_in_va, (unsigned long)glb_out_va);
		return;
	}

	/* Map 17 fwlog data pages + 1 ptrs page into AS0 (GPU RW) and patch descriptor + verbosity before AUTO */
	const uint64_t fwlog_leaf_rw = 0x65bULL | (1ULL << 54); /* RW + WB + SH + NX */
	for (uint32_t i = 0; i < CSF_FWLOG_PAGES; i++) {
		uint64_t pa = mali_pool_pa + (uint64_t)(CSF_FWLOG_POOL_BASE + i) * MALI_PAGE_SIZE;
		if (!mali_mmu_map_page(pgd, CSF_FWLOG_DATA_VA + (uint64_t)i * MALI_PAGE_SIZE, pa, fwlog_leaf_rw)) {
			hakios_say("mali: fwlog data map failed\n");
			return;
		}
	}
	if (!mali_mmu_map_page(pgd, CSF_FWLOG_PTRS_VA,
	    mali_pool_pa + (uint64_t)(CSF_FWLOG_POOL_BASE + CSF_FWLOG_PAGES) * MALI_PAGE_SIZE, fwlog_leaf_rw)) {
		hakios_say("mali: fwlog ptrs map failed\n");
		return;
	}
	csf_write_gpu_u32(pgd, CSF_FWLOG_PTRS_VA, 0U);
	csf_write_gpu_u32(pgd, CSF_FWLOG_PTRS_VA + 0x40ULL, 0U);
	csf_write_gpu_u32(pgd, 0x410034ULL, CSF_FWLOG_SIZE_BYTES);
	csf_write_gpu_u32(pgd, 0x410038ULL, (uint32_t)CSF_FWLOG_PTRS_VA);
	csf_write_gpu_u32(pgd, 0x41003cULL, (uint32_t)(CSF_FWLOG_PTRS_VA + 0x40ULL));
	csf_write_gpu_u32(pgd, 0x410040ULL, (uint32_t)CSF_FWLOG_DATA_VA);
	csf_write_gpu_u32(pgd, 0x411604ULL, 3U); /* Log verbosity = 3 */
	csf_write_gpu_u32(pgd, 0x411608ULL, 0x1ffffU);

	/* Map 16 timeline data pages (0x9020000) + 1 ptrs page (0x9030000) and patch 0x41006c..0x410078, 0x411610 */
	for (uint32_t i = 0; i < CSF_TL_PAGES; i++) {
		uint64_t pa = mali_pool_pa + (uint64_t)(CSF_TL_POOL_BASE + i) * MALI_PAGE_SIZE;
		if (!mali_mmu_map_page(pgd, CSF_TL_DATA_VA + (uint64_t)i * MALI_PAGE_SIZE, pa, fwlog_leaf_rw)) {
			hakios_say("mali: timeline data map failed\n");
			return;
		}
	}
	if (!mali_mmu_map_page(pgd, CSF_TL_PTRS_VA,
	    mali_pool_pa + (uint64_t)(CSF_TL_POOL_BASE + CSF_TL_PAGES) * MALI_PAGE_SIZE, fwlog_leaf_rw)) {
		hakios_say("mali: timeline ptrs map failed\n");
		return;
	}
	csf_write_gpu_u32(pgd, CSF_TL_PTRS_VA, 0U);
	csf_write_gpu_u32(pgd, CSF_TL_PTRS_VA + 0x40ULL, 0U);
	csf_write_gpu_u32(pgd, 0x41006cULL, CSF_TL_SIZE_BYTES);
	csf_write_gpu_u32(pgd, 0x410070ULL, (uint32_t)CSF_TL_PTRS_VA);
	csf_write_gpu_u32(pgd, 0x410074ULL, (uint32_t)(CSF_TL_PTRS_VA + 0x40ULL));
	csf_write_gpu_u32(pgd, 0x410078ULL, (uint32_t)CSF_TL_DATA_VA);
	csf_write_gpu_u32(pgd, 0x411610ULL, 0xffffffffU);

	/* First dc civac pass over the pool (PT + FW + trace pages) */
	*(volatile uint32_t *)glb_in_va = 0U;
	mali_flush_range((const void *)mali_pool_va, (size_t)MALI_POOL_BYTES);
	__asm__ volatile("dsb sy; isb" ::: "memory");

	/* Program AS0 simply as in probe: registers -> UPDATE */
	if (!wait_mask_clear(mali_base + MALI_AS_STATUS, 1U, 1000)) {
		dump_error_state("as0_pre_update");
		return;
	}
	wr64(mali_base + MALI_AS_TRANSCFG_LO, 0x62000006ULL);
	wr64(mali_base + MALI_AS_TRANSTAB_LO, pgd_pa);
	wr64(mali_base + MALI_AS_MEMATTR_LO, 0x00084c8d888d8f88ULL);
	__asm__ volatile("dsb sy; isb" ::: "memory");
	wr(mali_base + MALI_AS_COMMAND, 1U); /* UPDATE */
	if (!wait_mask_clear(mali_base + MALI_AS_STATUS, 1U, 10000)) {
		dump_error_state("as0_update");
		return;
	}

	/* Flush GPU caches, clear IRQs, and start MCU (AUTO) */
	wr(mali_base + MALI_GPU_IRQ_CLEAR, 1U << 17);
	wr(mali_base + MALI_GPU_COMMAND, 0x3304U);
	for (unsigned i = 0; i < 1000; i++) {
		if (rd(mali_base + MALI_GPU_IRQ_RAWSTAT) & (1U << 17)) {
			break;
		}
		sleep_us(10);
	}

	wr(mali_base + MALI_GPU_IRQ_CLEAR, 0xffffffffU);
	wr(mali_base + MALI_MMU_IRQ_CLEAR, 0xffffffffU);
	__asm__ volatile("dsb sy; isb" ::: "memory");

	wr(mali_base + MALI_MCU_CONTROL, 2U); /* AUTO */

	uint32_t glb_ver = 0, mcu_sta = 0;
	for (unsigned i = 0; i < 1000; i++) {
		mali_flush_range((const void *)shared_iface_va, 64U);
		glb_ver = *(volatile uint32_t *)(shared_iface_va + 0x00U);
		mcu_sta = rd(mali_base + MALI_MCU_STATUS);
		if (glb_ver == CSF_GLB_VERSION_EXP || mcu_sta == 3U) {
			break;
		}
		sleep_us(100);
	}

	if (glb_ver != CSF_GLB_VERSION_EXP || mcu_sta != 1U) {
		hakios_say("mali: mcu boot failed segs=%u pages=%u glb_ver=%#x\n",
		    mapped_segs, mapped_pages, glb_ver);
		dump_error_state("mcu_boot");
		return;
	}

	hakios_say("mali: mcu booted segs=%u pages=%u GLB_VERSION=%#x MCU_STATUS=%u\n",
	    mapped_segs, mapped_pages, glb_ver, mcu_sta);
	mali_fw_pgd = pgd;
	mali_fw_pgd_pa = pgd_pa;
	mali_fw_shared_va = shared_iface_va;
	mali_fw_glb_in_va = glb_in_va;
	mali_fw_glb_out_va = glb_out_va;
	mali_fw_booted = true;
}

/*
 * Global init on the booted MCU: GLB requests, the CSF discovery, the IRQ lines (masks re-written) and the
 * queue bind (c2). Returns true when the bind ran to its end.
 */
static bool
mali_global_init(void)
{
	unsigned before = mali_bind_count;
	if (!global_init_on_boot(mali_fw_glb_in_va, mali_fw_glb_out_va)) {
		return false;
	}
	csf_c1_discovery(mali_fw_pgd, mali_fw_shared_va, mali_fw_glb_out_va);
	(void)mali_irq_attach();
	csf_c2_bind_queue(mali_fw_pgd, mali_fw_pgd_pa, mali_fw_glb_in_va, mali_fw_glb_out_va);
	return mali_bind_count != before;
}

static void
boot_csf_mcu(void)
{
	mali_fw_boot();
	if (mali_fw_booted) {
		(void)mali_global_init();
	}
}

static bool
ensure_gpu_powered_for_reset(void)
{
	if (rd(mali_base + MALI_GPU_ID) != 0U) {
		return true;
	}
	uint32_t magic = rd(mbox0_sram + MBOX0_GPR13_OFF);
	int32_t ret = -1;
	if (!send_gpufreq_ipi(magic, GPUFREQ_CMD_POWER_CTRL, 1U, &ret) || ret < 0) {
		hakios_say("mali: pre-reset power_ctrl(1) failed ret=%d 0x504=%#x 0x9a4=%#x\n",
		    ret, rd(mfg_rpc + MFG0_PWR_CON), rd(mfg_rpc + MFG_RPC_STATUS));
		return false;
	}
	hakios_say("mali: pre-reset power_ctrl(1) ret=%d GPU_ID=%#x\n",
	    ret, rd(mali_base + MALI_GPU_ID));
	return rd(mali_base + MALI_GPU_ID) != 0U;
}

/* GPU resets per boot; after the last one the service stops using the GPU */
#define MALI_RECOVER_MAX        3U
static unsigned mali_recoveries;

static void
mali_recover_step(const char *step, bool ok)
{
	hakios_say("mali: recover step=%s ok=%u uptime=%llu ms\n", step, ok ? 1U : 0U,
	    (unsigned long long)mali_uptime_ms());
}

/*
 * Reset the GPU with the service live and bring the firmware back with the boot's own functions: stop CSG slot 0,
 * free the heap, unmap AS1, soft reset, MCU boot and global init (GLB requests, IRQ lines, queue bind). The static
 * pool and the firmware image are reused; the client's AS1 tables are kept and AS1 is re-enabled by the next group
 * create. The group is dead: hung stays set so its pending fences signal. Called under gMaliLock.
 * Returns 0 when the GPU is back, -1 when it is not (the GPU is then left off for this boot).
 */
static int
mali_recover_locked(void)
{
	if (!mali_api.ready) {
		return -1;
	}
	if (mali_recoveries >= MALI_RECOVER_MAX) {
		hakios_say("mali: recover limit reached (%u per boot), giving up uptime=%llu ms\n", MALI_RECOVER_MAX,
		    (unsigned long long)mali_uptime_ms());
		mali_api.ready = false;
		return -1;
	}
	mali_recoveries++;
	hakios_say("mali: recover start n=%u uptime=%llu ms\n", mali_recoveries, (unsigned long long)mali_uptime_ms());
	/* every live group is lost with the reset: each client's next group create re-creates its own */
	bool in_slot[MALI_CLIENTS];
	for (unsigned c = 0; c < MALI_CLIENTS; c++) {
		in_slot[c] = mali_api.c[c].group_live && mali_api.c[c].slot >= 0;
		mali_api.c[c].group_live = false;
		mali_api.c[c].hung = true;
	}
	mali_sched_active = -1;                 /* the reset ends every group: none holds the endpoints */
	for (unsigned c = 0; c < MALI_CLIENTS; c++) {
		mali_api.c[c].sched_susp = false;
	}

	/* 1. stop every CSG slot a client had a group in (the reset below stops the rest) */
	bool ok = true;
	for (unsigned c = 0; c < MALI_CLIENTS; c++) {
		if (in_slot[c]) {
			uint32_t st = mali_slot0_terminate_once(c);
			mali_recover_step("terminate", st == 0U);
		}
	}

	/* 2. free the heaps while the ASes can still be flushed (Mesa re-creates them with the next group) */
	for (unsigned c = 0; c < MALI_CLIENTS; c++) {
		if (mali_api.c[c].heap_live) {
			hakios_mali_heap_destroy(c);
		}
	}
	mali_recover_step("heap_free", true);

	/* 3. every slot is given up: address space, doorbells; the reset clears the MMU anyway */
	for (unsigned c = 0; c < MALI_CLIENTS; c++) {
		mali_slot_drop(c);
	}
	mali_recover_step("as_disable", ok);

	/* 4. GPU soft reset: RESET_COMPLETED irq, bounded in soft_reset_gpu */
	ok = soft_reset_gpu();
	mali_recover_step("soft_reset", ok);

	/*
	 * 5. the boot's power order (mali_thread): soft reset, then the GPUEB power cycle (power_ctrl 0 -> 1) that
	 * powers the MFG0 domain and its shader cores afresh. Without it SHADER_READY stays 0 after the reset (seen in the
	 * ramoops of the recovery: the re-created group hung at its first job). Then the GPU ID check.
	 */
	if (ok) {
		ok = send_gpufreq_power_cycle() && mfg0_powered(rd(mfg_rpc + MFG0_PWR_CON));
		mali_recover_step("power_cycle", ok);
	}
	if (ok) {
		ok = ensure_gpu_powered_for_reset();
		mali_recover_step("power", ok);
	}

	/* 6. MCU firmware load, AS0 tables and MCU boot (the static pool is reused) */
	if (ok) {
		mali_fw_boot();
		ok = mali_fw_booted;
		mali_recover_step("mcu_boot", ok);
	}

	/* 7. global init: GLB requests, CSF discovery, IRQ lines (re-enabled), queue bind */
	if (ok) {
		ok = mali_global_init();
		mali_recover_step("global_init", ok);
	}
	if (ok) {
		mali_recover_step("irq", mali_irq_attached);
	}

	/* (each client makes a new group, as its GET_STATE says, and gets a slot and its address space back with it) */
	if (!ok) {
		mali_api.ready = false;
		hakios_say("mali: recover failed; GPU left off for this boot uptime=%llu ms\n",
		    (unsigned long long)mali_uptime_ms());
		return -1;
	}
	/* the shader cores after the recovery: SHADER_READY should be as at boot (non-zero once a group runs on them) */
	hakios_say("mali: recover SHADER_READY=%#x TILER_READY=%#x L2_READY=%#x MCU_STATUS=%u\n",
	    rd(mali_base + MALI_SHADER_READY_LO), rd(mali_base + MALI_TILER_READY_LO), rd(mali_base + MALI_L2_READY_LO),
	    rd(mali_base + MALI_MCU_STATUS));
	hakios_say("mali: recover done n=%u uptime=%llu ms\n", mali_recoveries, (unsigned long long)mali_uptime_ms());
	return 0;
}

static void
mali_thread(__unused void *parameter, __unused wait_result_t result)
{
	look();
	if (level >= 2 && wake_gpueb(false)) {
		if (level >= 3) {
			bool armed_woke = false;
			for (unsigned attempt = 1; attempt <= MALI_WAKE_ATTEMPTS; attempt++) {
				if (!mfg0_powered(rd(mfg_rpc + MFG0_PWR_CON)) && !wake_gpueb(false)) {
					break;
				}
				if (!ensure_gpu_powered_for_reset()) {
					break;
				}
				uint32_t magic = rd(mbox0_sram + MBOX0_GPR13_OFF);
				int32_t ret7 = -1;
				if (!send_gpufreq_ipi(magic, GPUFREQ_CMD_ACTIVE_CTRL, 1U, &ret7) || ret7 < 0) {
					hakios_say("mali: pre-sleep cmd7 failed ret=%d\n", ret7);
					break;
				}
				sleep_us(200);
				bool eb_timeout = false;
				if (wake_gpueb_once(true, &eb_timeout)) {
					armed_woke = true;
					break;
				}
				if (!eb_timeout || attempt == MALI_WAKE_ATTEMPTS) {
					break;
				}
				hakios_say("mali: eb_on retry %u/%u (re-arming ACTIVE_CTRL)\n",
				    attempt + 1U, MALI_WAKE_ATTEMPTS);
			}
			/* the LP state may never read 1 with the GPU up all the same: powered and answering is enough for the reset */
			if (!armed_woke && mfg0_powered(rd(mfg_rpc + MFG0_PWR_CON)) && rd(mali_base + MALI_GPU_ID) != 0U) {
				hakios_say("mali: armed wake timed out but GPUEB alive (0x504=%#x GPU_ID=%#x); proceeding to reset\n",
				    rd(mfg_rpc + MFG0_PWR_CON), rd(mali_base + MALI_GPU_ID));
				armed_woke = true;
			}
			if (armed_woke && soft_reset_gpu() && send_gpufreq_power_cycle()) {
				uint32_t pwr_con = rd(mfg_rpc + MFG0_PWR_CON);
				if (mfg0_powered(pwr_con)) {
					uint32_t gpu_id = rd(mali_base + MALI_GPU_ID);
					uint32_t shaders = rd(mali_base + MALI_SHADER_PRESENT_LO);
					uint32_t l2 = rd(mali_base + MALI_L2_PRESENT_LO);
					hakios_say("mali: powered GPU_ID=%#x SHADER_PRESENT=%#x L2_PRESENT=%#x\n",
					    gpu_id, shaders, l2);
					if (gpu_id != 0U) {
						boot_csf_mcu();
					}
				} else {
					hakios_say("mali: mfg0 off after power_ctrl: 0x504=%#x 0x9a4=%#x\n",
					    pwr_con, rd(mfg_rpc + MFG_RPC_STATUS));
				}
			}
		}
	}
	hakios_say("mali: done\n");
	thread_terminate(current_thread());
}

void
hakios_mali_init(void)
{
	thread_t thread;

	if (!PE_parse_boot_argn("mali", &level, sizeof(level)) || level == 0) {
		return;
	}
	if (!hakios_board_has(HAKIOS_HAS_GPU_MALI)) {
		hakios_say("mali: disabled: this board's board.dts does not list \"gpu-mali\"\n");
		level = 0;
		return;
	}

	mali_base = ml_io_map(MALI_PHYS_BASE, MALI_SIZE);
	mfg_smmu = ml_io_map(MFG_SMMU_PHYS_BASE, MFG_SMMU_SIZE);
	mfg_rpc = ml_io_map(MFG_RPC_PHYS_BASE, MFG_RPC_SIZE);
	clk_cfg_6 = ml_io_map(CLK_CFG_6_PHYS_BASE, CLK_CFG_6_SIZE);
	mbox0_sram = ml_io_map(MBOX0_SRAM_PHYS_BASE, MBOX0_SRAM_SIZE);
	mbox0_reg = ml_io_map(MBOX0_REG_PHYS_BASE, MBOX0_REG_SIZE);
	mali_pll = ml_io_map(MALI_PLL_PHYS_BASE, MALI_PLL_SIZE);
	mapped = true;

	if (kernel_thread_start(mali_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

void
hakios_mali_quiesce(void)
{
	(void)mapped;
	if (mali_irq_attached) {
		wr(mali_base + MALI_JOB_IRQ_MASK, 0U);
		wr(mali_base + MALI_MMU_IRQ_MASK, 0U);
		wr(mali_base + MALI_GPU_IRQ_MASK, 0U);
		gic_v3_spi_mask(MALI_INTID_JOB);
		gic_v3_spi_mask(MALI_INTID_MMU);
		gic_v3_spi_mask(MALI_INTID_GPU);
	}
}
