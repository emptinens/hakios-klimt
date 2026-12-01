/*
 * mali: ARM Mali Valhall / Immortalis GPU bring-up behind MediaTek GPUEB (board: "gpu-mali").
 * Documentation/writing-a-driver.md has the rules and steps.
 *
 *   mali=1      a look: reads MFG0/GHPM/CLK_CFG_6/MBOX0 state (and GPU_ID if powered), writes nothing
 *   mali=2      wakes GPUEB via GHPM sequence and checks MFG0 power status
 *   mali=3      sends GPUFREQ POWER_ON IPI over MBOX0 and reads GPU_ID / SHADER_PRESENT
 */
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

/* MT6991 (klimt) physical bases from phone.dts; to be moved into soc.dtsi mali { } once verified */
#define MALI_PHYS_BASE          0x48000000ULL
#define MALI_SIZE               0x100000ULL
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
#define CSF_GLB_REQ_CFG_MASK    0x0001000eU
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
#define MALI_WAKE_ATTEMPTS      3U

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

	if (!wait_mask_clear(mfg_rpc + MFG_RPC_STATUS, 0x100ffU, 5000)) {
		hakios_say("mali: ghpm timeout waiting rpc_sta==0 (0x9a4=%#x 0x504=%#x)\n",
		    rd(mfg_rpc + MFG_RPC_STATUS), rd(mfg_rpc + MFG0_PWR_CON));
		return false;
	}

	wr(clk_cfg_6 + CLK_CFG_6_CLR, 0x800000U);
	__asm__ volatile("dsb sy" ::: "memory");

	/* E2 GHPM ON pulse */
	wr(mfg_rpc + MFG_RPC_DUMMY2, rd(mfg_rpc + MFG_RPC_DUMMY2) | 1U);
	wr(mfg_rpc + MFG_RPC_CTRL, rd(mfg_rpc + MFG_RPC_CTRL) & ~4U);
	wr(mfg_rpc + MFG_RPC_CTRL, rd(mfg_rpc + MFG_RPC_CTRL) | 4U);
	wr(mfg_rpc + MFG_RPC_DUMMY2, rd(mfg_rpc + MFG_RPC_DUMMY2) & ~1U);

	/* Measured ~20 us; 50 ms budget */
	for (unsigned i = 0; i < 5000; i++) {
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
#define MALI_OPP_DEFAULT        30U
#define MALI_OPP_OFF            255U
#define MALI_OPP_TOP_MHZ        1612U
#define MALI_OPP_STEP_MHZ       26U
#define MALI_OPP_ROWS           50U
#define MALI_CYCLE_COUNT_START  0x103U          /* GPU_COMMAND TIME (3), payload ENABLE (1): as stock mali_kbase writes it */
#define MALI_CYCLE_COUNT_LO     0x90U
#define MALI_CYCLE_COUNT_HI     0x94U
#define MALI_FREQ_IPI_NONE      (-9999)         /* a ret printed when the GPUEB did not answer */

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

	sent = send_gpufreq_ipi_words(magic, GPUFREQ_CMD_INIT_SHARED_MEM, 0U, (uint32_t)GPUFREQ_SHARED_MEM_PA,
	    (uint32_t)(GPUFREQ_SHARED_MEM_PA >> 32), GPUFREQ_SHARED_MEM_SIZE, &ret);
	hakios_say("mali: freq init ret=%d\n", sent ? ret : MALI_FREQ_IPI_NONE);

	ret = MALI_FREQ_IPI_NONE;
	sent = send_gpufreq_ipi_words(magic, GPUFREQ_CMD_DUAL_COMMIT, 0U, opp, opp, 0U, &ret);
	hakios_say("mali: freq commit idx=%u ret=%d\n", opp, sent ? ret : MALI_FREQ_IPI_NONE);

	target = MALI_OPP_TOP_MHZ - MALI_OPP_STEP_MHZ * opp;
	for (unsigned i = 0; i < 3U; i++) {
		sum += mali_mhz_over(5000U);
	}
	mhz_after = sum / 3U;
	mali_pll_read(after);
	bool ok = mhz_after != 0U && mhz_after * 100U >= target * 85U && mhz_after * 100U <= target * 115U;
	hakios_say("mali: freq after pll=(%u,%u,%u)kHz cyc=%uMHz target=%uMHz ok=%u\n", after[0], after[1], after[2],
	    mhz_after, target, ok ? 1U : 0U);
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
#define MALI_POOL_PAGES         336U
#define MALI_PT_PAGES_LIMIT     16U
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
#define MALI_AS_REG(as, off)    (MALI_AS0_BASE + 0x40U * (uint32_t)(as) + (off))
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

	glb_in[0x18U / 4U] = core_mask;                               /* GLB_ALLOC_EN_LO */
	glb_in[0x1cU / 4U] = 0U;                                      /* GLB_ALLOC_EN_HI */
	glb_in[0x14U / 4U] = 0x0013d620U;                             /* GLB_PWROFF_TIMER: 100ms @ 13MHz */
	glb_in[0x88U / 4U] = (glb_in[0x88U / 4U] & ~1U) | 1U;         /* GLB_PWROFF_TIMER_CONFIG no_modifier=1 */
	glb_in[0x10U / 4U] = 0x00002710U;                             /* GLB_PROGRESS_TIMER: 10000 */
	glb_in[0x84U / 4U] = glb_in[0x84U / 4U] & ~(1U << 9);         /* GLB_IDLE_TIMER_CONFIG SLEEP_ON_IDLE=0 */
	glb_in[0x90U / 4U] = 0x03197500U;                             /* GLB_EVICTION_TIMER: 4000ms @ 13MHz */
	glb_in[0x94U / 4U] = (glb_in[0x94U / 4U] & ~1U) | 1U;         /* GLB_EVICTION_TIMER_CONFIG no_modifier=1 */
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
#define CSF_FWLOG_POOL_BASE  290U
#define CSF_FWLOG_PAGES      17U
#define CSF_FWLOG_SIZE_BYTES (CSF_FWLOG_PAGES * 0x1000U)

#define CSF_TL_DATA_VA       0x9020000ULL
#define CSF_TL_PTRS_VA       0x9030000ULL
#define CSF_TL_POOL_BASE     308U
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
	uint32_t susp_req = (p2_csg_in0 & ~0x7U) | 2U;
	csf_write_gpu_u32(pgd, csg_in_va + 0x00U, susp_req);
	glb_in[0x08U / 4U] = glb_out[0x08U / 4U] ^ 1U;
	__asm__ volatile("dsb sy; isb" ::: "memory");
	wr(mali_base + MALI_CSF_KERNEL_DB0, 1U);
	hakios_say("mali: v11 p2 susp_req=%#x ack_start=%#x\n", susp_req, p2_csg_ack_prev);

	bool susp_ack_ok = false;
	uint32_t susp_ack_final = p2_csg_ack_prev;
	uint64_t deadline = now_us() + 1000000ULL;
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

	/* STATUS_UPDATE after suspend ACK/timeout (<= 500 iters, 50 ms deadline) */
	uint32_t su2_req = csf_read_gpu_u32(pgd, csg_in_va + 0x00U, &ok) ^ 0x20U;
	csf_write_gpu_u32(pgd, csg_in_va + 0x00U, su2_req);
	glb_in[0x08U / 4U] = glb_out[0x08U / 4U] ^ 1U;
	__asm__ volatile("dsb sy; isb" ::: "memory");
	wr(mali_base + MALI_CSF_KERNEL_DB0, 1U);
	bool su2_ok = false;
	uint32_t su2_ack = 0;
	deadline = now_us() + 50000ULL;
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

#define MALI_IRQ_STORM          20000U  /* a block raising more than this is masked off */

static void
mali_irq_handler(__unused void *context, uint32_t intid)
{
	uint32_t st;
	uint32_t total = mali_irq_job_count + mali_irq_mmu_count + mali_irq_gpu_count;
	if (total > MALI_IRQ_STORM) {
		/* fail-safe: never let a stuck line keep a processor in interrupts */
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
		__atomic_fetch_or(&mali_irq_mmu_faultstatus, rd(mali_base + MALI_AS_FAULTSTATUS), __ATOMIC_RELAXED);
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

/* Kernel doorbell for CS csi of group 0: CSG_DB_REQ bit toggle, GLB_DB_REQ slot 0, DB0 */
static void
csf_g0_ring_cs(uint64_t *pgd, uint64_t csg_in_va, uint64_t csg_out_va,
    volatile uint32_t *glb_in, const volatile uint32_t *glb_out, unsigned csi)
{
	bool ok = true;
	uint32_t dback = csf_read_gpu_u32(pgd, csg_out_va + 0x08U, &ok);
	csf_write_gpu_u32(pgd, csg_in_va + 0x08U, dback ^ (1U << csi));
	glb_in[0x08U / 4U] = glb_out[0x08U / 4U] ^ 1U;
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
	csf_g0_ring_cs(pgd, csg_in_va, csg_out_va, glb_in, glb_out, csi);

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
	csf_g0_ring_cs(pgd, csg_in_va, csg_out_va, glb_in, glb_out, 0U);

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
 * One client, one user address space (AS1), one group in CSG slot 0 with up to three queues (CS0..2,
 * user I/O at csg_reg[0]). The shape is panthor's: a queue's ring is the kernel's, mapped in the user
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

struct mali_api_queue {
	volatile uint64_t *ring;
	uint64_t insert;                /* monotonic; the ring offset is insert % MALI_API_RING_SIZE */
	uint32_t seq;
};

static struct {
	bool ready;
	uint64_t *pgd;                  /* AS0 (MCU) tables, for the interface pages */
	volatile uint32_t *glb_in;
	const volatile uint32_t *glb_out;
	uint64_t uin_va[MALI_API_QUEUES], uout_va[MALI_API_QUEUES];
	volatile uint8_t *uin_cpu[MALI_API_QUEUES], *uout_cpu[MALI_API_QUEUES];
	uint64_t susp_va, protm_va;
	bool vm_live;
	bool vm_as1_on;                 /* AS1 is programmed in the MMU; false after a recovery reset until re-enabled */
	struct mali_vm vm;
	bool group_live;
	unsigned nqueues;
	struct mali_api_queue q[MALI_API_QUEUES];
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
	uint32_t ep_req;                /* the CSG_EP_REQ written at group create */
} mali_api;

int hakios_mali_ready(void);
void hakios_mali_info(uint32_t *gpu_id, uint32_t *shader_present, uint32_t *l2_features, uint32_t *mmu_features,
    uint32_t *tiler_present, uint32_t *as_present);
int hakios_mali_vm_create(void);
void hakios_mali_vm_destroy(void);
int hakios_mali_vm_map(uint64_t va, uint64_t pa, uint32_t flags);
int hakios_mali_vm_unmap(uint64_t va);
int hakios_mali_vm_flush(uint64_t va, uint64_t size);
int hakios_mali_group_create(unsigned nqueues, uint64_t compute_mask, uint64_t fragment_mask, uint32_t max_compute,
    uint32_t max_fragment);
void hakios_mali_group_destroy(void);
int hakios_mali_group_submit(unsigned queue, uint64_t stream_va, uint32_t stream_size, uint32_t *seq_out);
int hakios_mali_group_wait(unsigned queue, uint32_t seq, uint32_t timeout_ms, uint32_t *fatal_out);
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
hakios_mali_vm_create(void)
{
	if (!mali_api.ready || mali_api.vm_live) {
		return -1;
	}
	if (!mali_vm_init(&mali_api.vm, 1U) || !mali_vm_enable(&mali_api.vm)) {
		return -1;
	}
	mali_api.vm_live = true;
	mali_api.vm_as1_on = true;
	return 0;
}

void
hakios_mali_vm_destroy(void)
{
	if (!mali_api.vm_live || mali_api.group_live) {
		return;
	}
	for (unsigned i = 0; i < mali_api.vm.ntables; i++) {
		kmem_free(kernel_map, mali_api.vm.tables[i], round_page(MALI_PAGE_SIZE));
	}
	mali_api.vm.ntables = 0;
	mali_api.vm_live = false;
}

/* flags: bit 0 read-only, bit 1 no-exec, bit 2 uncached (panthor's VM_BIND map flags) */
int
hakios_mali_vm_map(uint64_t va, uint64_t pa, uint32_t flags)
{
	if (!mali_api.vm_live || (va & 0xfffULL) != 0 || va >= MALI_USER_VA_END) {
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
	return mali_vm_map_page(&mali_api.vm, va, pa, leaf) ? 0 : -1;
}

int
hakios_mali_vm_unmap(uint64_t va)
{
	if (!mali_api.vm_live) {
		return -1;
	}
	uint64_t *tbl = mali_api.vm.pgd;
	for (int lvl = 0; lvl < 3; lvl++) {
		uint64_t pte = tbl[(va >> (39 - lvl * 9)) & 0x1ffU];
		if ((pte & 3ULL) == 0ULL) {
			return 0;
		}
		tbl = (uint64_t *)phystokv((addr64_t)(pte & 0x0000fffffffff000ULL));
	}
	tbl[(va >> 12) & 0x1ffU] = 0ULL;
	mali_flush_range(&tbl[(va >> 12) & 0x1ffU], sizeof(uint64_t));
	return 0;
}

/* AS1 LOCK / FLUSH_MEM / UNLOCK over a power-of-two region covering [va, va + size) */
int
hakios_mali_vm_flush(uint64_t va, uint64_t size)
{
	if (!mali_api.vm_live || size == 0) {
		return -1;
	}
	unsigned w = 15U;
	while (w < 47U && (va >> (w + 1U)) != ((va + size - 1U) >> (w + 1U))) {
		w++;
	}
	uint64_t lock = (va & ~((1ULL << (w + 1U)) - 1ULL)) | (uint64_t)w;
	const uint32_t as = 1U;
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

#define MALI_AS1_FAULT_IRQ      ((1U << 1) | (1U << 17))  /* MMU_IRQ bits for AS1: page fault, bus fault */
#define MALI_HEAP_TAIL_BIAS     0x50000000ULL            /* the offset seen on faulting chunk addresses */

/* Uptime in ms for the fault and recovery log lines */
static uint64_t
mali_uptime_ms(void)
{
	return now_us() / 1000ULL;
}

/* Chunk index and offset of va in the heap window; -1 when va is outside the chunks in use */
static int
mali_heap_chunk_of(uint64_t va, uint64_t *off_out)
{
	*off_out = 0;
	if (!mali_api.heap_live || mali_api.heap_chunk_size == 0 || va < MALI_KVA_HEAP_CHUNKS) {
		return -1;
	}
	const uint64_t rel = va - MALI_KVA_HEAP_CHUNKS;
	const uint64_t span = (uint64_t)mali_api.heap_nchunks * mali_api.heap_chunk_size;
	if (rel >= span) {
		return -1;
	}
	*off_out = rel % mali_api.heap_chunk_size;
	return (int)(rel / mali_api.heap_chunk_size);
}

/* AS1 fault decoder: reads the faulting VA both as a heap address and as one biased by 0x50000000 */
static void
mali_as1_fault_decode(uint64_t addr)
{
	uint64_t off_a = 0, off_b = 0;
	int ca = mali_heap_chunk_of(addr, &off_a);
	int cb = addr >= MALI_HEAP_TAIL_BIAS ? mali_heap_chunk_of(addr - MALI_HEAP_TAIL_BIAS, &off_b) : -1;
	hakios_say("mali: as1 fault addr=%#llx; minus chunk base: chunk=%d off=%#llx; minus 0x50000000: chunk=%d off=%#llx\n",
	    (unsigned long long)addr, ca, (unsigned long long)off_a, cb, (unsigned long long)off_b);
}

/*
 * AS1 fault recovery before a slot is terminated, as panthor clears a fault: clear the AS1 MMU_IRQ bits, then
 * UNLOCK and FLUSH_MEM on AS1. The VM is left as it is: nothing is unmapped or re-enabled. Each wait is bounded.
 * Returns false when AS1 stays busy and the recovery could not finish.
 */
static bool
mali_as1_fault_recover(bool *fault_out)
{
	const uint32_t as = 1U;
	uint32_t fs = rd(mali_base + MALI_AS_REG(as, 0x1cU));
	uint32_t raw = rd(mali_base + MALI_MMU_IRQ_RAWSTAT) & MALI_AS1_FAULT_IRQ;
	*fault_out = fs != 0U || raw != 0U;
	if (!*fault_out) {
		return true;
	}
	uint64_t addr = ((uint64_t)rd(mali_base + MALI_AS_REG(as, 0x24U)) << 32) | rd(mali_base + MALI_AS_REG(as, 0x20U));
	hakios_say("mali: as1 fault pending fs=%#x raw=%#x addr=%#llx uptime=%llu ms\n", fs, raw,
	    (unsigned long long)addr, (unsigned long long)mali_uptime_ms());
	mali_as1_fault_decode(addr);
	wr(mali_base + MALI_MMU_IRQ_CLEAR, MALI_AS1_FAULT_IRQ);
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
	    rd(mali_base + MALI_AS_REG(as, 0x1cU)), rd(mali_base + MALI_MMU_IRQ_RAWSTAT) & MALI_AS1_FAULT_IRQ,
	    (unsigned long long)mali_uptime_ms());
	return true;
}

static int mali_recover_locked(void);

/*
 * One CSG_STATE_TERMINATE request for CSG slot 0 and its doorbell. Bounded: 1000 polls and 100 ms.
 * Returns the slot's final state. Used by mali_api_slot_terminate and by the recovery (no recursion into either).
 */
static uint32_t
mali_slot0_terminate_once(void)
{
	uint64_t *pgd = mali_api.pgd;
	bool ok = true;
	const uint64_t csg_in_va = 0x4003000ULL, csg_out_va = 0x4007000ULL;
	uint32_t req = csf_read_gpu_u32(pgd, csg_in_va + 0x00U, &ok);
	csf_write_gpu_u32(pgd, csg_in_va + 0x00U, req & ~0x7U);           /* STATE = TERMINATE (0) */
	mali_api.glb_in[0x08U / 4U] = mali_api.glb_out[0x08U / 4U] ^ 1U;  /* GLB_DB_REQ slot 0 */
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
mali_api_slot_terminate(void)
{
	bool ok = true;
	uint32_t ack = csf_read_gpu_u32(mali_api.pgd, 0x4007000ULL + 0x00U, &ok);
	if ((ack & 0x7U) == 0U) {
		return 0U;
	}
	bool as1_fault = false;
	bool as1_ok = mali_as1_fault_recover(&as1_fault);
	hakios_say("mali: api slot terminate start as1_fault=%d as1_ok=%d uptime=%llu ms\n", as1_fault ? 1 : 0,
	    as1_ok ? 1 : 0, (unsigned long long)mali_uptime_ms());
	uint32_t state = mali_slot0_terminate_once();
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

int
hakios_mali_group_create(unsigned nqueues, uint64_t compute_mask, uint64_t fragment_mask, uint32_t max_compute,
    uint32_t max_fragment)
{
	uint64_t *pgd = mali_api.pgd;
	bool ok = true;
	if (!mali_api.ready || !mali_api.vm_live || mali_api.group_live || nqueues == 0 || nqueues > MALI_API_QUEUES) {
		return -1;
	}
	const uint64_t csg_in_va = 0x4003000ULL, csg_out_va = 0x4007000ULL;
	const uint64_t leaf_rw = 0x65bULL | (1ULL << 54);
	mali_api.hung = false;

	/*
	 * Slot 0 must not be running when a new group is started in it: a START on a running slot is not
	 * answered (seen: the third client in a boot timed out). Whatever the last client left, suspend it.
	 */
	{
		uint32_t state = csf_read_gpu_u32(pgd, csg_out_va + 0x00U, &ok) & 0x7U;
		if (state == 1U || state == 3U) {
			uint32_t now = mali_api_slot_terminate();
			hakios_say("mali: api group create: slot was running (state %u), now state %u\n", state, now);
		}
	}

	/* a recovery in the slot check marked the previous group hung; no group is live here, so the new one starts clean */
	mali_api.hung = false;

	/* After a recovery reset AS1 is off in the MMU: re-enable it with the client's existing tables */
	if (!mali_api.vm_as1_on) {
		if (!mali_vm_enable(&mali_api.vm)) {
			hakios_say("mali: api AS1 re-enable timed out uptime=%llu ms\n", (unsigned long long)mali_uptime_ms());
			return -1;
		}
		mali_api.vm_as1_on = true;
		hakios_say("mali: api AS1 re-enabled with the existing tables uptime=%llu ms\n",
		    (unsigned long long)mali_uptime_ms());
	}

	if (mali_api.sync == NULL) {
		mali_api.sync = (volatile uint32_t *)mali_kmem_alloc(MALI_PAGE_SIZE);
		for (unsigned q = 0; q < MALI_API_QUEUES; q++) {
			mali_api.q[q].ring = (volatile uint64_t *)mali_kmem_alloc(MALI_API_RING_SIZE);
			if (mali_api.q[q].ring == NULL) {
				return -1;
			}
		}
		if (mali_api.sync == NULL) {
			return -1;
		}
	}
	if (!mali_vm_map_kmem(&mali_api.vm, MALI_KVA_SYNC, (const void *)mali_api.sync, MALI_PAGE_SIZE, leaf_rw)) {
		return -1;
	}
	for (unsigned q = 0; q < nqueues; q++) {
		if (!mali_vm_map_kmem(&mali_api.vm, MALI_KVA_RING + (uint64_t)q * MALI_API_RING_SIZE,
		    (const void *)mali_api.q[q].ring, MALI_API_RING_SIZE, leaf_rw)) {
			return -1;
		}
	}
	(void)hakios_mali_vm_flush(MALI_KVA_RING, 0x200000ULL);
	memset((void *)mali_api.sync, 0, MALI_PAGE_SIZE);
	mali_flush_range((const void *)mali_api.sync, MALI_PAGE_SIZE);

	for (unsigned q = 0; q < MALI_API_QUEUES; q++) {
		const uint64_t in = CSF_G0_CS_IN(q), out = CSF_G0_CS_OUT(q);
		uint32_t ack0 = csf_read_gpu_u32(pgd, out + 0x00U, &ok);
		if (q >= nqueues) {
			csf_write_gpu_u32(pgd, in + 0x00U, ack0 & 0x80000000U);             /* STOP */
			continue;
		}
		const uint64_t ring_va = MALI_KVA_RING + (uint64_t)q * MALI_API_RING_SIZE;
		memset((void *)mali_api.q[q].ring, 0, MALI_API_RING_SIZE);
		mali_flush_range((const void *)mali_api.q[q].ring, MALI_API_RING_SIZE);
		mali_api.q[q].insert = 0;
		mali_api.q[q].seq = 0;
		mali_io_zero((void *)mali_api.uin_cpu[q], MALI_PAGE_SIZE);
		mali_io_zero((void *)mali_api.uout_cpu[q], MALI_PAGE_SIZE);
		csf_write_gpu_u32(pgd, in + 0x10U, (uint32_t)ring_va);
		csf_write_gpu_u32(pgd, in + 0x14U, (uint32_t)(ring_va >> 32));
		csf_write_gpu_u32(pgd, in + 0x18U, MALI_API_RING_SIZE);
		for (uint32_t off = CS_IN_HEAP_START; off < CS_IN_HEAP_END + 8U; off += 4U) {
			csf_write_gpu_u32(pgd, in + off, 0U);   /* only the answer to a TILER_OOM sets them */
		}
		csf_write_gpu_u32(pgd, in + 0x30U, (uint32_t)mali_api.uin_va[q]);
		csf_write_gpu_u32(pgd, in + 0x34U, (uint32_t)(mali_api.uin_va[q] >> 32));
		csf_write_gpu_u32(pgd, in + 0x38U, (uint32_t)mali_api.uout_va[q]);
		csf_write_gpu_u32(pgd, in + 0x3cU, (uint32_t)(mali_api.uout_va[q] >> 32));
		csf_write_gpu_u32(pgd, in + 0x04U, ((q + 1U) << 8) | 0U);              /* user doorbell q + 1 */
		for (uint32_t off = 0x40U; off <= 0x54U; off += 4U) {
			csf_write_gpu_u32(pgd, in + off, 0U);
		}
		csf_write_gpu_u32(pgd, in + 0x0cU, 0xffffffffU);
		csf_write_gpu_u32(pgd, in + 0x00U, (ack0 & (0x80000000U | CS_REQ_TILER_OOM)) | 0x1500U | 1U); /* START + IDLE_ENABLE */
	}

	uint32_t present = rd(mali_base + MALI_SHADER_PRESENT_LO);
	uint32_t n_compute = 0, n_fragment = 0;
	uint32_t allow_c = mali_api_cores(compute_mask, present, max_compute, &n_compute);
	uint32_t allow_f = mali_api_cores(fragment_mask, present, max_fragment, &n_fragment);
	/* CSG_EP_REQ: compute endpoints [7:0], fragment [15:8], tiler [19:16] (one), priority [31:28] (0) */
	uint32_t ep_req = (n_compute & 0xffU) | ((n_fragment & 0xffU) << 8) | (1U << 16);
	mali_api.ep_req = ep_req;
	csf_write_gpu_u32(pgd, csg_in_va + 0x20U, allow_c);
	csf_write_gpu_u32(pgd, csg_in_va + 0x24U, 0U);
	csf_write_gpu_u32(pgd, csg_in_va + 0x28U, allow_f);
	csf_write_gpu_u32(pgd, csg_in_va + 0x2cU, 0U);
	csf_write_gpu_u32(pgd, csg_in_va + 0x30U, 1U);
	csf_write_gpu_u32(pgd, csg_in_va + 0x34U, ep_req);
	csf_write_gpu_u32(pgd, csg_in_va + 0x54U, 3U);                         /* CSG_UID */
	csf_write_gpu_u32(pgd, csg_in_va + 0x50U, 1U);                         /* AS1 */
	csf_write_gpu_u32(pgd, csg_in_va + 0x40U, (uint32_t)mali_api.susp_va);
	csf_write_gpu_u32(pgd, csg_in_va + 0x44U, (uint32_t)(mali_api.susp_va >> 32));
	csf_write_gpu_u32(pgd, csg_in_va + 0x48U, (uint32_t)mali_api.protm_va);
	csf_write_gpu_u32(pgd, csg_in_va + 0x4cU, (uint32_t)(mali_api.protm_va >> 32));
	csf_write_gpu_u32(pgd, csg_in_va + 0x04U, 0xffffffffU);
	uint32_t csg_ack0 = csf_read_gpu_u32(pgd, csg_out_va + 0x00U, &ok);
	uint32_t csg_req = (csg_ack0 & ~0x17U) | ((csg_ack0 & 0x10U) ^ 0x10U) | 1U;
	csf_write_gpu_u32(pgd, csg_in_va + 0x00U, csg_req);
	csf_g0_ring_cs(pgd, csg_in_va, csg_out_va, mali_api.glb_in, mali_api.glb_out, 0U);

	uint64_t deadline = now_us() + 100000ULL;
	for (unsigned i = 0; i < 1000U && now_us() < deadline; i++) {
		uint32_t csg_ack = csf_read_gpu_u32(pgd, csg_out_va + 0x00U, &ok);
		uint32_t cs_ack = csf_read_gpu_u32(pgd, CSF_G0_CS_OUT(0) + 0x00U, &ok);
		if ((csg_ack & 0x17U) == (csg_req & 0x17U) && (cs_ack & 0x7U) == 1U) {
			mali_api.group_live = true;
			mali_api.nqueues = nqueues;
			/* CSG_OUT's EP_REQ (0x14) is what the firmware took of the request; a difference is logged, not a failure */
			uint32_t ep_fw = csf_read_gpu_u32(pgd, csg_out_va + 0x14U, &ok);
			if (ep_fw != ep_req) {
				hakios_say("mali: api group ep_req not taken (wrote %#x, fw %#x)\n", ep_req, ep_fw);
			}
			hakios_say("mali: api group up queues=%u ep_req=%#x allow_c=%#x allow_f=%#x\n", nqueues, ep_req, allow_c,
			    allow_f);
			return 0;
		}
		sleep_us(100);
	}
	hakios_say("mali: api group start timed out\n");
	/* The firmware did not take the start: reset and reboot it, so the next create can run (bounded by the recovery limit) */
	(void)mali_recover_locked();
	return -1;
}

void
hakios_mali_group_destroy(void)
{
	if (!mali_api.group_live) {
		return;
	}
	uint32_t ended = mali_api_slot_terminate();
	if (ended != 0U) {
		/* not terminated: try a suspend, so at least it is not running */
		(void)v11_phase2_suspend(mali_api.pgd, 0x4003000ULL, 0x4007000ULL, CSF_G0_CS_OUT(0), mali_api.glb_in, mali_api.glb_out);
	}
	{
		bool ok2 = true;
		hakios_say("mali: api group destroy terminated=%d CSG_ACK=%#x\n", ended == 0U ? 1 : 0,
		    csf_read_gpu_u32(mali_api.pgd, 0x4007000ULL, &ok2));
	}
	for (unsigned q = 0; q < mali_api.nqueues; q++) {
		for (uint64_t off = 0; off < MALI_API_RING_SIZE; off += MALI_PAGE_SIZE) {
			(void)hakios_mali_vm_unmap(MALI_KVA_RING + (uint64_t)q * MALI_API_RING_SIZE + off);
		}
	}
	(void)hakios_mali_vm_unmap(MALI_KVA_SYNC);
	(void)hakios_mali_vm_flush(MALI_KVA_RING, 0x200000ULL);
	mali_api.group_live = false;
}

int
hakios_mali_group_submit(unsigned queue, uint64_t stream_va, uint32_t stream_size, uint32_t *seq_out)
{
	if (!mali_api.group_live || queue >= mali_api.nqueues || (stream_va & 7ULL) != 0 || (stream_size & 7U) != 0) {
		return -1;
	}
	struct mali_api_queue *q = &mali_api.q[queue];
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
	if (mali_api.first_submit_us == 0) {
		mali_api.first_submit_us = now_us();   /* (the EP_CURRENT line of hakios_mali_poll, 100 ms on) */
	}
	csf_write_gpu_u32(mali_api.pgd, mali_api.uin_va[queue] + 0x00U, (uint32_t)q->insert);
	csf_write_gpu_u32(mali_api.pgd, mali_api.uin_va[queue] + 0x04U, (uint32_t)(q->insert >> 32));
	__asm__ volatile("dsb sy; isb" ::: "memory");
	csf_g0_ring_cs(mali_api.pgd, 0x4003000ULL, 0x4007000ULL, mali_api.glb_in, mali_api.glb_out, queue);
	wr(mali_base + CSF_USER_DB(queue + 1U), 1U);
	*seq_out = q->seq;
	return 0;
}

/* Has queue `queue` passed sequence number `seq`? Acknowledges group 0's CSG_IRQ_REQ on the way. */
int hakios_mali_seq_done(unsigned queue, uint32_t seq);
uint32_t hakios_mali_queue_fatal(unsigned queue);
int hakios_mali_irq_sleep(uint32_t us);
int hakios_mali_heap_create(uint32_t chunk_size, uint32_t chunks, uint32_t max_chunks, uint64_t *ctx_va,
    uint64_t *first_chunk_va);
void hakios_mali_heap_destroy(void);
uint32_t hakios_mali_seq_value(unsigned queue);
void hakios_mali_poll(void);
void hakios_mali_dump(unsigned queue, const char *why);
void hakios_mali_hang(void);
int hakios_mali_hung(void);

int
hakios_mali_seq_done(unsigned queue, uint32_t seq)
{
	bool ok = true;
	if (!mali_api.group_live || queue >= mali_api.nqueues || mali_api.hung) {
		return 1;                               /* nothing more will come: what waited on it is over */
	}
	uint32_t irq_req = csf_read_gpu_u32(mali_api.pgd, 0x4007000ULL + 0x0cU, &ok);
	if (ok) {
		csf_write_gpu_u32(mali_api.pgd, 0x4003000ULL + 0x0cU, irq_req);
	}
	mali_inval_range((const void *)&mali_api.sync[queue * 2U], 4U);
	return (int32_t)(mali_api.sync[queue * 2U] - seq) >= 0 ? 1 : 0;
}

uint32_t
hakios_mali_queue_fatal(unsigned queue)
{
	bool ok = true;
	if (!mali_api.group_live || queue >= mali_api.nqueues) {
		return 0;
	}
	return csf_read_gpu_u32(mali_api.pgd, CSF_G0_CS_OUT(queue) + 0x84U, &ok);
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
static struct mali_heap_rec mali_heap_recs[MALI_HEAP_CHUNKS_MAX];
static unsigned mali_heap_grows;        /* grows since the heap was created */
static unsigned mali_grow_logged;       /* grow lines logged, at most 64 */
static unsigned mali_fault_probes;      /* fault dumps, at most 4 per boot */

/*
 * The tiler heap (panthor_heap.c's shape): a zeroed context page and `chunks` chunks in the user VM's
 * kernel half, each chunk's first 8 bytes pointing at the chunk made before it (its VA | size >> 12), as
 * panthor_alloc_heap_chunk prepends: the last made is the head the firmware gets. Later chunks come from
 * hakios_mali_poll (TILER_OOM), up to max_chunks and 128 MB in all, each the new head.
 * (A forward chain, tried in mesa51, faulted on the last chunk at the first frames.)
 */
int hakios_mali_heap_create(uint32_t chunk_size, uint32_t chunks, uint32_t max_chunks, uint64_t *ctx_va,
    uint64_t *first_chunk_va);

/*
 * The tiler heap's GPU mapping: write-back cacheable (0x65b) by default; boot-arg mali_heap_uncached=1 maps it
 * non-cacheable (0x457, as the kernel's shared pages), to test whether the late DATA_INVALID faults inside the heap
 * come from the GPU's caches between the tiler and the fragment passes.
 */
static uint64_t
mali_heap_leaf(void)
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
hakios_mali_heap_create(uint32_t chunk_size, uint32_t chunks, uint32_t max_chunks, uint64_t *ctx_va,
    uint64_t *first_chunk_va)
{
	const uint64_t leaf_rw = mali_heap_leaf();
	uint32_t cap = max_chunks < MALI_HEAP_CHUNKS_MAX ? max_chunks : MALI_HEAP_CHUNKS_MAX;
	/* chunk size in [128k, 8M] (panthor's UAPI); the header keeps size >> 12 in 12 bits */
	if (!mali_api.vm_live || mali_api.heap_live || chunks == 0 || chunks > cap ||
	    chunk_size < 0x20000U || chunk_size > 0x800000U || (chunk_size & 0xfffU) != 0 ||
	    (uint64_t)chunk_size * chunks > MALI_HEAP_BYTES_MAX) {
		return -1;
	}
	mali_api.heap_max_chunks = cap;
	mali_api.heap_ctx = mali_kmem_alloc(MALI_PAGE_SIZE);
	if (mali_api.heap_ctx == NULL ||
	    !mali_vm_map_kmem(&mali_api.vm, MALI_KVA_HEAP_CTX, mali_api.heap_ctx, MALI_PAGE_SIZE, leaf_rw)) {
		return -1;
	}
	uint64_t prev = 0;
	mali_api.heap_nchunks = 0;
	mali_api.heap_chunk_size = chunk_size;
	mali_heap_grows = 0;
	for (uint32_t i = 0; i < chunks; i++) {
		uint64_t va = MALI_KVA_HEAP_CHUNKS + (uint64_t)i * chunk_size;
		void *c = mali_kmem_alloc(chunk_size);
		if (c == NULL || !mali_vm_map_kmem(&mali_api.vm, va, c, chunk_size, leaf_rw)) {
			return -1;
		}
		mali_api.heap_chunk[mali_api.heap_nchunks++] = c;
		const uint64_t hdr = prev == 0 ? 0ULL : ((prev & ~0xfffULL) | (chunk_size >> 12));
		*(volatile uint64_t *)c = hdr;
		mali_flush_range(c, 64U);
		mali_heap_recs[i] = (struct mali_heap_rec){ .idx = i, .va = va, .pa = (uint64_t)kvtophys((vm_offset_t)c),
		    .hdr = hdr, .t_ms = now_us() / 1000ULL };
		prev = va;
	}
	(void)hakios_mali_vm_flush(MALI_KVA_HEAP_CTX, MALI_KVA_HEAP_CHUNKS + (uint64_t)chunks * chunk_size - MALI_KVA_HEAP_CTX);
	const uint64_t first = prev;
	*ctx_va = MALI_KVA_HEAP_CTX;
	*first_chunk_va = first;
	mali_api.heap_ptr = (first & ~0xfffULL) | (chunk_size >> 12);
	mali_api.heap_live = true;
	hakios_say("mali: api heap chunks=%u size=%#x first=%#llx\n", chunks, chunk_size, first);
	return 0;
}

void
hakios_mali_heap_destroy(void)
{
	if (!mali_api.heap_live) {
		return;
	}
	for (uint64_t off = 0; off < MALI_PAGE_SIZE; off += MALI_PAGE_SIZE) {
		(void)hakios_mali_vm_unmap(MALI_KVA_HEAP_CTX + off);
	}
	for (unsigned i = 0; i < mali_api.heap_nchunks; i++) {
		for (uint64_t off = 0; off < mali_api.heap_chunk_size; off += MALI_PAGE_SIZE) {
			(void)hakios_mali_vm_unmap(MALI_KVA_HEAP_CHUNKS + (uint64_t)i * mali_api.heap_chunk_size + off);
		}
		kmem_free(kernel_map, (vm_offset_t)mali_api.heap_chunk[i], round_page(mali_api.heap_chunk_size));
	}
	(void)hakios_mali_vm_flush(MALI_KVA_HEAP_CTX, MALI_KVA_HEAP_CHUNKS + (uint64_t)mali_api.heap_nchunks *
	    mali_api.heap_chunk_size - MALI_KVA_HEAP_CTX);
	kmem_free(kernel_map, (vm_offset_t)mali_api.heap_ctx, round_page(MALI_PAGE_SIZE));
	mali_api.heap_nchunks = 0;
	mali_api.heap_ptr = 0;
	mali_api.heap_live = false;
}

/*
 * One more chunk for the heap (panthor_heap_grow's shape: the chunk's header holds size >> 12 and no next, and its
 * address goes to the firmware with the size in the low bits). Returns 0 when the limit is reached or the memory is
 * not there; *idx_out is the chunk's index. Thread context only (it allocates and maps).
 */
static uint64_t
mali_heap_grow(int *idx_out)
{
	*idx_out = -1;
	if (!mali_api.heap_live || mali_api.heap_nchunks >= mali_api.heap_max_chunks ||
	    (uint64_t)(mali_api.heap_nchunks + 1U) * mali_api.heap_chunk_size > MALI_HEAP_BYTES_MAX) {
		return 0;
	}
	const uint32_t i = mali_api.heap_nchunks;
	const uint32_t size = mali_api.heap_chunk_size;
	const uint64_t va = MALI_KVA_HEAP_CHUNKS + (uint64_t)i * size;
	const uint64_t leaf_rw = mali_heap_leaf();
	void *c = mali_kmem_alloc(size);
	if (c == NULL) {
		return 0;
	}
	if (!mali_vm_map_kmem(&mali_api.vm, va, c, size, leaf_rw)) {
		kmem_free(kernel_map, (vm_offset_t)c, round_page(size));
		return 0;
	}
	/* the new head points at the old one (the chunk made before it), as panthor_alloc_heap_chunk does */
	const uint64_t hdr = ((va - size) & ~0xfffULL) | (size >> 12);
	*(volatile uint64_t *)c = hdr;
	mali_flush_range(c, 64U);
	(void)hakios_mali_vm_flush(va, size);
	mali_api.heap_chunk[i] = c;
	mali_api.heap_nchunks++;
	*idx_out = (int)i;
	const uint64_t t_ms = now_us() / 1000ULL;
	mali_heap_recs[i] = (struct mali_heap_rec){ .idx = i, .va = va, .pa = (uint64_t)kvtophys((vm_offset_t)c),
	    .hdr = hdr, .t_ms = t_ms };
	mali_heap_grows++;
	if (mali_grow_logged < 64U) {
		mali_grow_logged++;
		hakios_say("mali: heap grow chunk=%u va=%#llx t=%llu ms total=%u\n", i, (unsigned long long)va,
		    (unsigned long long)t_ms, mali_api.heap_nchunks);
	}
	mali_api.heap_ptr = (va & ~0xfffULL) | (size >> 12);
	return mali_api.heap_ptr;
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
mali_fault_probe(unsigned q, uint64_t info)
{
	if (mali_fault_probes >= 4U) {
		return;
	}
	mali_fault_probes++;
	bool ok = true;
	const uint64_t uo = mali_api.uout_va[q];
	const uint64_t extract = ((uint64_t)csf_read_gpu_u32(mali_api.pgd, uo + 0x04U, &ok) << 32) |
	    csf_read_gpu_u32(mali_api.pgd, uo + 0x00U, &ok);
	const uint64_t insert = mali_api.q[q].insert;
	hakios_say("mali: fault probe %u q=%u info=%#llx ring depth=%lld insert=%#llx extract=%#llx grows=%u total=%u t=%llu ms\n",
	    mali_fault_probes, q, (unsigned long long)info, (long long)(insert - extract), (unsigned long long)insert,
	    (unsigned long long)extract, mali_heap_grows, mali_api.heap_nchunks,
	    (unsigned long long)(now_us() / 1000ULL));
	uint64_t w[8];
	const uint64_t span = (uint64_t)mali_api.heap_nchunks * mali_api.heap_chunk_size;
	if (mali_api.heap_live && info >= MALI_KVA_HEAP_CHUNKS && info - MALI_KVA_HEAP_CHUNKS < span) {
		const uint64_t rel = info - MALI_KVA_HEAP_CHUNKS;
		const uint32_t idx = (uint32_t)(rel / mali_api.heap_chunk_size);
		const uint32_t off = (uint32_t)(rel % mali_api.heap_chunk_size);
		uint8_t *head = (uint8_t *)mali_api.heap_chunk[idx];
		hakios_say("mali: fault in heap chunk=%u offset=%#x (chunk va=%#llx)\n", idx, off,
		    (unsigned long long)(MALI_KVA_HEAP_CHUNKS + (uint64_t)idx * mali_api.heap_chunk_size));
		mali_probe64("chunk head", head, w);
		const uint64_t hdr_w = mali_heap_recs[idx].hdr;
		hakios_say("mali: hdr written=%#llx read=%#llx match=%d\n", (unsigned long long)hdr_w, (unsigned long long)w[0],
		    hdr_w == w[0] ? 1 : 0);
		mali_probe64("info line", head + (off & ~63U), w);
	} else {
		hakios_say("mali: fault info outside heap chunks (heap chunks=%u, live=%u)\n", mali_api.heap_nchunks,
		    mali_api.heap_live ? 1U : 0U);
		if (mali_api.heap_live) {
			mali_probe64("heap ctx", mali_api.heap_ctx, w);
		}
		hakios_mali_dump(q, "cs fault");
	}
}

/*
 * TILER_OOM (panthor's group_process_tiler_oom): a queue whose CS_REQ TILER_OOM differs from CS_ACK has run out of heap.
 * It gets a chunk (or 0 at the limit) as heap_start = heap_end, then its request is acknowledged (CS_REQ takes CS_ACK's
 * bit) and its doorbell rung. Called under gMaliLock in thread context (it may allocate); no interrupt context.
 */
void
hakios_mali_poll(void)
{
	bool ok = true;
	if (!mali_api.group_live || mali_api.hung) {
		return;
	}
	if (!mali_api.ep_cur_logged && mali_api.first_submit_us != 0 && now_us() - mali_api.first_submit_us >= 100000ULL) {
		/* CSG_OUT STATUS_EP_CURRENT (0x10) once, 100 ms after the first submit: what the firmware runs the group with */
		mali_api.ep_cur_logged = true;
		hakios_say("mali: api group ep current=%#x (ep_req written %#x, fw ep_req %#x)\n",
		    csf_read_gpu_u32(mali_api.pgd, 0x4007000ULL + 0x10U, &ok), mali_api.ep_req,
		    csf_read_gpu_u32(mali_api.pgd, 0x4007000ULL + 0x14U, &ok));
	}
	for (unsigned q = 0; q < mali_api.nqueues; q++) {
		const uint64_t in = CSF_G0_CS_IN(q), out = CSF_G0_CS_OUT(q);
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
				    csf_read_gpu_u32(mali_api.pgd, out + 0x88U, &ok), mali_api.q[q].seq,
				    mali_api.sync[q * 2U], (unsigned long long)mali_api.q[q].insert,
				    csf_read_gpu_u32(mali_api.pgd, mali_api.uout_va[q], &ok));
			}
			mali_fault_probe(q, ((uint64_t)csf_read_gpu_u32(mali_api.pgd, out + 0x8cU, &ok) << 32) |
			    csf_read_gpu_u32(mali_api.pgd, out + 0x88U, &ok));
			req = (req & ~CS_REQ_FAULT) | (ack & CS_REQ_FAULT);
			csf_write_gpu_u32(mali_api.pgd, in + 0x00U, req);
			csf_g0_ring_cs(mali_api.pgd, 0x4003000ULL, 0x4007000ULL, mali_api.glb_in, mali_api.glb_out, q);
		}
		if (!ok || ((req ^ ack) & CS_REQ_TILER_OOM) == 0U) {
			continue;
		}
		int idx = -1;
		uint64_t ptr = mali_heap_grow(&idx);
		csf_write_gpu_u32(mali_api.pgd, in + CS_IN_HEAP_START, (uint32_t)ptr);
		csf_write_gpu_u32(mali_api.pgd, in + CS_IN_HEAP_START + 4U, (uint32_t)(ptr >> 32));
		csf_write_gpu_u32(mali_api.pgd, in + CS_IN_HEAP_END, (uint32_t)ptr);
		csf_write_gpu_u32(mali_api.pgd, in + CS_IN_HEAP_END + 4U, (uint32_t)(ptr >> 32));
		csf_write_gpu_u32(mali_api.pgd, in + 0x00U, (req & ~CS_REQ_TILER_OOM) | (ack & CS_REQ_TILER_OOM));
		csf_g0_ring_cs(mali_api.pgd, 0x4003000ULL, 0x4007000ULL, mali_api.glb_in, mali_api.glb_out, q);
		if (mali_api.oom_logged < 32U) {
			mali_api.oom_logged++;
			uint32_t vt_start = csf_read_gpu_u32(mali_api.pgd, out + CS_OUT_HEAP_VT_START, &ok);
			uint32_t vt_end = csf_read_gpu_u32(mali_api.pgd, out + CS_OUT_HEAP_VT_END, &ok);
			uint32_t frag_end = csf_read_gpu_u32(mali_api.pgd, out + CS_OUT_HEAP_FRAG_END, &ok);
			hakios_say("mali: tiler oom q=%u chunk=%d total=%u ptr=%#llx vt=%u..%u frag_end=%u t=%llu ms\n", q, idx,
			    mali_api.heap_nchunks, (unsigned long long)ptr, vt_start, vt_end, frag_end,
			    (unsigned long long)(now_us() / 1000ULL));
		}
	}
}

static unsigned mali_dumps;

/* The queue's done sequence number (its CPU-side copy, as the waits read it) */
uint32_t
hakios_mali_seq_value(unsigned queue)
{
	if (!mali_api.group_live || queue >= mali_api.nqueues) {
		return 0;
	}
	mali_inval_range((const void *)&mali_api.sync[queue * 2U], 4U);
	return mali_api.sync[queue * 2U];
}

/*
 * A stall's state: the group's and every queue's interface words, the GPU's fault and shader state, the heap. At most
 * four per boot (each is a few dozen lines of the serial log).
 */
void
hakios_mali_dump(unsigned queue, const char *why)
{
	if (mali_dumps >= 4U || !mali_api.group_live || queue >= mali_api.nqueues) {
		return;
	}
	mali_dumps++;
	uint64_t *pgd = mali_api.pgd;
	bool ok = true;
	const uint64_t csg_in = 0x4003000ULL, csg_out = 0x4007000ULL;
	hakios_say("mali: DUMP %u (%s) stalled queue=%u seq last=%u done=%u hung=%u\n", mali_dumps, why, queue,
	    mali_api.q[queue].seq, hakios_mali_seq_value(queue), mali_api.hung ? 1U : 0U);
	for (unsigned q = 0; q < mali_api.nqueues; q++) {
		const uint64_t in = CSF_G0_CS_IN(q), out = CSF_G0_CS_OUT(q), uo = mali_api.uout_va[q];
		uint64_t extract = ((uint64_t)csf_read_gpu_u32(pgd, uo + 0x04U, &ok) << 32) |
		    csf_read_gpu_u32(pgd, uo + 0x00U, &ok);
		hakios_say("mali: DUMP cs%u insert=%#llx extract=%#llx seq=%u req=%#x ack=%#x status_wait=%#x\n", q,
		    (unsigned long long)mali_api.q[q].insert, (unsigned long long)extract, mali_api.q[q].seq,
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
	for (unsigned as = 0; as <= 1U; as++) {
		hakios_say("mali: DUMP as%u fault=%#x(%#llx)\n", as, rd(mali_base + MALI_AS_REG(as, 0x1cU)),
		    (unsigned long long)(((uint64_t)rd(mali_base + MALI_AS_REG(as, 0x24U)) << 32) |
		    rd(mali_base + MALI_AS_REG(as, 0x20U))));
	}
	if (mali_api.heap_live) {
		mali_inval_range(mali_api.heap_ctx, 64U);
		const volatile uint64_t *ctx = (const volatile uint64_t *)mali_api.heap_ctx;
		hakios_say("mali: DUMP heap ctx[64B]=%#llx %#llx %#llx %#llx %#llx %#llx %#llx %#llx chunks=%u size=%#x ptr=%#llx\n",
		    (unsigned long long)ctx[0], (unsigned long long)ctx[1], (unsigned long long)ctx[2],
		    (unsigned long long)ctx[3], (unsigned long long)ctx[4], (unsigned long long)ctx[5],
		    (unsigned long long)ctx[6], (unsigned long long)ctx[7], mali_api.heap_nchunks, mali_api.heap_chunk_size,
		    (unsigned long long)mali_api.heap_ptr);
	}
}

/*
 * The hang watchdog's action: the group's CSG is terminated, and from now on its fences are over (seq_done) and its
 * submissions refused, until the group is destroyed and created again.
 */
void
hakios_mali_hang(void)
{
	if (!mali_api.group_live || mali_api.hung) {
		return;
	}
	uint32_t ended = mali_api_slot_terminate();
	mali_api.hung = true;
	hakios_say("mali: group hung, terminated (slot state %u)\n", ended);
}

int
hakios_mali_hung(void)
{
	return mali_api.hung ? 1 : 0;
}

/* 0: seq reached; 1: timed out; 2: the queue took a fatal error (fatal_out) */
int
hakios_mali_group_wait(unsigned queue, uint32_t seq, uint32_t timeout_ms, uint32_t *fatal_out)
{
	bool ok = true;
	*fatal_out = 0;
	if (!mali_api.group_live || queue >= mali_api.nqueues) {
		return 1;
	}
	uint64_t deadline = now_us() + (uint64_t)timeout_ms * 1000ULL;
	for (unsigned i = 0; i < 100000U; i++) {
		mali_inval_range((const void *)&mali_api.sync[queue * 2U], 4U);
		if ((int32_t)(mali_api.sync[queue * 2U] - seq) >= 0) {
			return 0;
		}
		uint32_t fatal = csf_read_gpu_u32(mali_api.pgd, CSF_G0_CS_OUT(queue) + 0x84U, &ok);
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

	uint32_t pool_idx = 256U;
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
	csf_g0_ring_cs(pgd, csg_in_va, csg_out_va, glb_in, glb_out, 2U);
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
	mali_api.susp_va = susp_gpu_va;
	mali_api.protm_va = protm_gpu_va;
	mali_api.uin_va[0] = uin_gpu_va;
	mali_api.uout_va[0] = uout_gpu_va;
	mali_api.uin_cpu[0] = (volatile uint8_t *)(mali_pool_va + (uin_pa - mali_pool_pa));
	mali_api.uout_cpu[0] = (volatile uint8_t *)(mali_pool_va + (uout_pa - mali_pool_pa));
	mali_api.uin_va[1] = uin1_gpu_va;
	mali_api.uout_va[1] = uout1_gpu_va;
	mali_api.uin_va[2] = uin2_gpu_va;
	mali_api.uout_va[2] = uout2_gpu_va;
	for (unsigned i = 0; i < 4U; i++) {
		volatile uint8_t *p = (volatile uint8_t *)(mali_pool_va + (uint64_t)(uio2_pool_idx + i) * MALI_PAGE_SIZE);
		if (i & 1U) {
			mali_api.uout_cpu[1U + i / 2U] = p;
		} else {
			mali_api.uin_cpu[1U + i / 2U] = p;
		}
	}
	mali_api.ready = true;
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
static vm_offset_t mali_fw_shared_va, mali_fw_glb_in_va, mali_fw_glb_out_va;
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
	mali_api.group_live = false;
	mali_api.hung = true;

	/* 1. stop CSG slot 0 (the only slot the service drives: its CSG_IN is fixed); the reset below stops the rest */
	uint32_t st = mali_slot0_terminate_once();
	mali_recover_step("terminate", st == 0U);

	/* 2. free the heap while AS1 can still be flushed (Mesa re-creates it with the next group) */
	hakios_mali_heap_destroy();
	mali_recover_step("heap_free", true);

	/* 3. unmap AS1 (the client's VM); the reset clears it anyway, so a failure here is logged and not fatal */
	bool ok = mali_api.vm_as1_on ? mali_as_disable(1U) : true;
	mali_api.vm_as1_on = false;
	mali_recover_step("as1_disable", ok);

	/* 4. GPU soft reset: RESET_COMPLETED irq, bounded in soft_reset_gpu */
	ok = soft_reset_gpu();
	mali_recover_step("soft_reset", ok);

	/* 5. still powered (no GPUEB power cycle here: a live service keeps the GPU on) */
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

	if (!ok) {
		mali_api.ready = false;
		hakios_say("mali: recover failed; GPU left off for this boot uptime=%llu ms\n",
		    (unsigned long long)mali_uptime_ms());
		return -1;
	}
	hakios_say("mali: recover done n=%u uptime=%llu ms\n", mali_recoveries, (unsigned long long)mali_uptime_ms());
	return 0;
}

static void
mali_thread(__unused void *parameter, __unused wait_result_t result)
{
	look();
	if (level >= 2 && wake_gpueb(false)) {
		if (level >= 3 && ensure_gpu_powered_for_reset()) {
			uint32_t magic = rd(mbox0_sram + MBOX0_GPR13_OFF);
			int32_t ret7 = -1;
			if (send_gpufreq_ipi(magic, GPUFREQ_CMD_ACTIVE_CTRL, 1U, &ret7) && ret7 >= 0) {
				if (wake_gpueb(true) && soft_reset_gpu() && send_gpufreq_power_cycle()) {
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
			} else {
				hakios_say("mali: pre-sleep cmd7 failed ret=%d\n", ret7);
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
