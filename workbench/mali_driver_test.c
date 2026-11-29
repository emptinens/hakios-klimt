/*
 * Host test for drivers/board/mali.c (Stage 1: look, GHPM wake-up, and GPU_ID read).
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "fakekernel.h"

extern char log_text[];

static uint32_t fake_pwr_con;
static uint32_t fake_rpc_sta;
static uint32_t fake_rpc_ctl;
static uint32_t fake_clk6;
static uint32_t fake_lp_state;
static uint32_t fake_gpu_irq;
static uint32_t fake_mbox_send;
static uint32_t fake_mbox_recv;
static uint32_t fake_gpu_id;
static uint32_t fake_shaders;
static uint32_t fake_sram[8];
static unsigned writes_count;

uint32_t hakios_test_rd(vm_offset_t address);
void hakios_test_wr(vm_offset_t address, uint32_t value);
vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }

#pragma GCC diagnostic ignored "-Wformat"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#include "board/board.c"
#include "board/mali.c"

uint32_t
hakios_test_rd(vm_offset_t address)
{
	if (address == MFG_RPC_PHYS_BASE + MFG0_PWR_CON) return fake_pwr_con;
	if (address == MFG_RPC_PHYS_BASE + MFG_RPC_STATUS) return fake_rpc_sta;
	if (address == MFG_RPC_PHYS_BASE + MFG_RPC_CTRL) return fake_rpc_ctl;
	if (address == CLK_CFG_6_PHYS_BASE + CLK_CFG_6_VAL) return fake_clk6;
	if (address == MBOX0_SRAM_PHYS_BASE + MBOX0_LP_STATE_OFF) return fake_lp_state;
	if (address == MBOX0_REG_PHYS_BASE + MBOX0_SEND) return fake_mbox_send;
	if (address == MBOX0_REG_PHYS_BASE + MBOX0_RECV) return fake_mbox_recv;
	if (address == MALI_PHYS_BASE + MALI_GPU_ID) return fake_gpu_id;
	if (address == MALI_PHYS_BASE + MALI_SHADER_PRESENT_LO) return fake_shaders;
	if (address == MALI_PHYS_BASE + MALI_GPU_IRQ_RAWSTAT) return fake_gpu_irq;
	if (address >= MBOX0_SRAM_PHYS_BASE + MBOX0_GPUFREQ_SLOT_OFF &&
	    address < MBOX0_SRAM_PHYS_BASE + MBOX0_GPUFREQ_SLOT_OFF + 32) {
		return fake_sram[(address - (MBOX0_SRAM_PHYS_BASE + MBOX0_GPUFREQ_SLOT_OFF)) / 4];
	}
	return 0;
}

void
hakios_test_wr(vm_offset_t address, uint32_t value)
{
	writes_count++;
	if (address == CLK_CFG_6_PHYS_BASE + CLK_CFG_6_SET) {
		fake_clk6 |= value;
		fake_rpc_sta = 0;
	} else if (address == CLK_CFG_6_PHYS_BASE + CLK_CFG_6_CLR) {
		fake_clk6 &= ~value;
		fake_rpc_sta = 0;
		fake_pwr_con = 0xc0000003U;
		fake_lp_state = 1U;
	} else if (address == MFG_RPC_PHYS_BASE + MFG_RPC_CTRL) {
		fake_rpc_ctl = value;
	} else if (address >= MBOX0_SRAM_PHYS_BASE + MBOX0_GPUFREQ_SLOT_OFF &&
	           address < MBOX0_SRAM_PHYS_BASE + MBOX0_GPUFREQ_SLOT_OFF + 32) {
		fake_sram[(address - (MBOX0_SRAM_PHYS_BASE + MBOX0_GPUFREQ_SLOT_OFF)) / 4] = value;
	} else if (address == MBOX0_REG_PHYS_BASE + MBOX0_SET) {
		fake_mbox_send |= value;
		if (value & (1U << SLEEP_IPI_PIN)) {
			fake_mbox_recv |= (1U << SLEEP_IPI_PIN);
			fake_pwr_con = 0x10400012U;
			fake_lp_state = 0U;
		}
		if (value & (1U << GPUFREQ_IPI_PIN)) {
			fake_mbox_recv |= (1U << GPUFREQ_IPI_PIN);
			fake_pwr_con = 0xc0000003U;
		}
	} else if (address == MBOX0_REG_PHYS_BASE + MBOX0_CLR) {
		fake_mbox_recv &= ~value;
	} else if (address == MALI_PHYS_BASE + MALI_GPU_COMMAND) {
		if (value == 0x101U) {
			fake_gpu_irq |= (1U << 8);
		}
	} else if (address == MALI_PHYS_BASE + MALI_GPU_IRQ_CLEAR) {
		fake_gpu_irq &= ~value;
	}
}

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
#define WAIT_FOR(cond, ms) do { for (int waited = 0; !(cond) && waited < (ms); waited += 5) usleep(5000); } while (0)

static void
setup_klimt(void)
{
	board = "klimt";
	fake_delay_divisor = 20;
	fake_pwr_con = 0;
	fake_rpc_sta = 0x10001;
	fake_rpc_ctl = 0;
	fake_clk6 = 0;
	fake_lp_state = 0;
	fake_gpu_irq = 0;
	fake_mbox_send = 0;
	fake_mbox_recv = 0;
	fake_gpu_id = 0x0D080300U;
	fake_shaders = 0x00ee0077U;
	writes_count = 0;
}

static void
off_by_default(void)
{
	setup_klimt();
	boot_args = "";
	hakios_mali_init();
	usleep(30000);
	CHECK(writes_count == 0 && !logged("mali:"), "expected nothing, got: %s", log_text);
}

static void
refused_on_other_board(void)
{
	setup_klimt();
	board = "phone-cmd";
	boot_args = "mali=1";
	hakios_mali_init();
	usleep(30000);
	CHECK(writes_count == 0 && logged("does not list \"gpu-mali\""), "expected refusal, got: %s", log_text);
}

static void
look_only(void)
{
	setup_klimt();
	boot_args = "mali=1";
	hakios_mali_init();
	WAIT_FOR(logged("mali: done"), 3000);
	CHECK(writes_count == 0 && logged("mfg0_pwr_con=0 (on=0)"), "look wrote %u times: %s", writes_count, log_text);
}

static void
power_on_reads_gpu_id(void)
{
	setup_klimt();
	boot_args = "mali=3";
	hakios_mali_init();
	WAIT_FOR(logged("mali: done"), 3000);
	CHECK(logged("GPU_ID=0xd080300") && logged("SHADER_PRESENT=0xee0077"), "missing GPU_ID: %s", log_text);
}

static void
run_scenario(const char *name, void (*fn)(void))
{
	fn();
	printf("mali_driver_test: %-24s %s\n", name, failures ? "FAIL" : "ok");
}

int
main(int argc, char **argv)
{
	const char *scenario = argc > 1 ? argv[1] : "";
	struct {
		const char *name;
		void (*fn)(void);
	} cases[] = {
		{ "off_by_default", off_by_default },
		{ "refused_on_other_board", refused_on_other_board },
		{ "look_only", look_only },
		{ "power_on_reads_gpu_id", power_on_reads_gpu_id },
	};

	if (argc > 1) {
		for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
			if (strcmp(scenario, cases[i].name) == 0) {
				run_scenario(cases[i].name, cases[i].fn);
				return failures ? 1 : 0;
			}
		}
		fprintf(stderr, "unknown scenario: %s\n", scenario);
		return 2;
	}

	int any_fail = 0;
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		pid_t pid = fork();
		if (pid == 0) {
			run_scenario(cases[i].name, cases[i].fn);
			_exit(failures ? 1 : 0);
		}
		int status = 0;
		waitpid(pid, &status, 0);
		if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
			any_fail = 1;
		}
	}
	return any_fail;
}
