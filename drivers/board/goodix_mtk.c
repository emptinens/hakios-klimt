/*
 * goodix_mtk: Goodix Berlin (GT9916) touch controller on MediaTek MT6991 (klimt).
 * Uses MediaTek pinctrl/GPIO (0x1002d000) bitbang SPI over the SPI6 pins (81..84)
 * with reset=GPIO3 and irq=GPIO7, feeding /dev/hakios-touch.
 *
 *   touchscreen=-1    a look: reads GPIO mode/dir/din for touch pins, writes nothing
 *   touchscreen=1     resets/probes Goodix GT9916 and posts touches to hakios_touch_post()
 *   touch_spi=1       with touchscreen=1: the chip is read over the hardware SPI6 controller
 *                     (see the SPI section) instead of the bit-bang; falls back to the bit-bang on errors
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/systm.h>

#include "board.h"
#include "log.h"
#include "mmio.h"
#include "thp_track.h"
#include "time.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);
extern void sched_set_kernel_thread_priority(thread_t thread, int new_priority);   /* osfmk/kern/priority.c */
#define GOODIX_MTK_PRIORITY     63              /* above UI (BASEPRI_FOREGROUND = 47) so swipe polling is never starved */

#define MTK_PIO_PHYS            0x1002d000ULL
#define MTK_PIO_SIZE            0x1000ULL

#define MTK_PMIF_PHYS           0x1c01a000ULL
#define MTK_PMIF_SIZE           0x1000ULL
#define PMIF_SWINF_0_ACC        0x0800U
#define PMIF_SWINF_0_WDATA      0x0804U
#define PMIF_SWINF_0_RDATA      0x0814U
#define PMIF_SWINF_0_VLD_CLR    0x0824U
#define PMIF_SWINF_0_STA        0x0828U
#define PMIF_CMD_EXT_REG_LONG   3U
#define SWINF_IDLE              0U
#define SWINF_WFVLDCLR          6U
#define GET_SWINF(x)            (((x) >> 1) & 0x7U)
#define GET_SWINFERR(x)         (((x) >> 18) & 0x1U)

#define MT6373_SPMI_SID         5U
#define MT6373_VAUD18_EN_ADDR   0x1b87U
#define MT6373_VCN33_3_EN_ADDR  0x1c23U

/* MT6991 GPIO register layout (32 pins per DIR/DOUT/DIN bank, 8 pins per MODE bank) */
#define GPIO_DIR(p)             (0x000U + ((p) / 32U) * 0x10U)
#define GPIO_DOUT(p)            (0x100U + ((p) / 32U) * 0x10U)
#define GPIO_DIN(p)             (0x200U + ((p) / 32U) * 0x10U)
#define GPIO_MODE(p)            (0x300U + ((p) / 8U) * 0x10U)
#define REG_SET                 0x4U
#define REG_CLR                 0x8U

#define PIN_RST                 3U
#define PIN_INT                 7U
#define PIN_CLK                 81U
#define PIN_CS                  82U
#define PIN_MOSI                83U
#define PIN_MISO                84U

#define GOODIX_REG_SPI_MODE     0xC900U
#define GOODIX_FW_VERSION       0x10014U
#define GOODIX_IC_INFO          0x10070U
#define GOODIX_MAX_READ         2048U
#define GOODIX_MAX_TOUCHES      10U
#define GOODIX_STATUS_TOUCH     0x80U
#define GOODIX_STATUS_REQUEST   0x40U
#define GOODIX_REQUEST_RESET    3U

#define THP_ROWS                THP_T_ROWS
#define THP_COLS                THP_T_COLS
#define THP_NODES               ((uint32_t)THP_T_NODES)
#define THP_HOT_FRAMES          5U
#define THP_HAND_FRAMES         1200U           /* ... if it looks like a hand on the panel: some 20 s */
#define THP_BASE_DISCARD        2U
#define THP_BASE_FRAMES         9U	/* a node's middle reading of these: one bad frame has no say */
#define THP_BASE_ATTEMPTS       40U
#define THP_BASE_RETRY_US       1000000ULL
#define THP_REBASE_US           500000ULL
#define THP_STORM               20U	/* more presses in a second than anyone makes: the baseline is wrong */
#define THP_LIFT_US             250000ULL	/* as fts.c FTS_LIFT_US */
#define THP_EVENT_LOG           40U	/* presses and lifts that are logged ... */
#define THP_EVENT_LOG_WEAK      40U	/* ... and more of presses that were weak */
#define THP_STAT_LINES          80U

static vm_offset_t pio;
static vm_offset_t pmif;

static uint32_t pin_out_data = PIN_MOSI;
static uint32_t pin_in_data = PIN_MISO;
static uint32_t touch_address;
static uint32_t command_address;
static uint32_t frame_address;
static uint32_t frame_seg0;
static uint32_t matrix_offset;
static uint32_t max_x = 127999U;
static uint32_t max_y = 277199U;
static bool leaving;

struct mtk_contact {
	bool down;
	bool seen;
	uint32_t x, y;
};
static struct mtk_contact contact[GOODIX_MAX_TOUCHES];

void hakios_goodix_mtk_init(void);
void hakios_goodix_mtk_quiesce(void);

static inline uint32_t
le16(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}

static inline uint32_t
le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void
mtk_gpio_mode(uint32_t pin, uint32_t mode)
{
	uint32_t shift = (pin % 8U) * 4U;
	uint32_t reg = GPIO_MODE(pin);

	wr(pio + reg + REG_CLR, 0xfU << shift);
	if (mode != 0) {
		wr(pio + reg + REG_SET, (mode & 0xfU) << shift);
	}
}

static uint32_t
mtk_gpio_get_mode(uint32_t pin)
{
	return (rd(pio + GPIO_MODE(pin)) >> ((pin % 8U) * 4U)) & 0xfU;
}

static void
mtk_gpio_dir_out(uint32_t pin, bool high)
{
	uint32_t bit = 1U << (pin % 32U);
	wr(pio + GPIO_DOUT(pin) + (high ? REG_SET : REG_CLR), bit);
	wr(pio + GPIO_DIR(pin) + REG_SET, bit);
}

static void
mtk_gpio_dir_in(uint32_t pin)
{
	wr(pio + GPIO_DIR(pin) + REG_CLR, 1U << (pin % 32U));
}

static void
mtk_gpio_set(uint32_t pin, bool high)
{
	wr(pio + GPIO_DOUT(pin) + (high ? REG_SET : REG_CLR), 1U << (pin % 32U));
}

static bool
mtk_gpio_get(uint32_t pin)
{
	return (rd(pio + GPIO_DIN(pin)) & (1U << (pin % 32U))) != 0;
}

static void
bitbang_init(void)
{
	mtk_gpio_mode(PIN_CLK, 0);
	mtk_gpio_mode(PIN_CS, 0);
	mtk_gpio_mode(pin_out_data, 0);
	mtk_gpio_mode(pin_in_data, 0);

	mtk_gpio_dir_out(PIN_CS, true);
	mtk_gpio_dir_out(PIN_CLK, false);
	mtk_gpio_dir_out(pin_out_data, false);
	mtk_gpio_dir_in(pin_in_data);
}

/*
 * One bit is a SET or CLR write of the data pin, a SET of the clock, one read of the input register and a CLR of the clock:
 * the registers' addresses are worked out once per transfer, and no delay is added (the MMIO accesses are the delay; the
 * chip takes the clock at megahertz rates). Mode 0: the data changes while the clock is low.
 */
static bool
bitbang_transfer(const uint8_t *tx, uint8_t *rx, uint32_t length)
{
	const vm_offset_t out_set = pio + GPIO_DOUT(pin_out_data) + REG_SET;
	const vm_offset_t out_clr = pio + GPIO_DOUT(pin_out_data) + REG_CLR;
	const uint32_t out_bit = 1U << (pin_out_data % 32U);
	const vm_offset_t clk_set = pio + GPIO_DOUT(PIN_CLK) + REG_SET;
	const vm_offset_t clk_clr = pio + GPIO_DOUT(PIN_CLK) + REG_CLR;
	const uint32_t clk_bit = 1U << (PIN_CLK % 32U);
	const vm_offset_t din = pio + GPIO_DIN(pin_in_data);
	const uint32_t in_bit = 1U << (pin_in_data % 32U);

	mtk_gpio_set(PIN_CS, false);
	spin_us(1);
	for (uint32_t i = 0; i < length; i++) {
		uint8_t out = tx ? tx[i] : 0;
		uint8_t in = 0;

		for (int bit = 7; bit >= 0; bit--) {
			wr(((out >> bit) & 1U) != 0 ? out_set : out_clr, out_bit);
			wr(clk_set, clk_bit);
			in = (uint8_t)((in << 1) | ((rd(din) & in_bit) != 0 ? 1U : 0U));
			wr(clk_clr, clk_bit);
		}
		if (rx) {
			rx[i] = in;
		}
	}
	spin_us(1);
	mtk_gpio_set(PIN_CS, true);
	return true;
}

/*
 * Hardware SPI (boot-arg touch_spi=1): the SPI6 controller (0x161d0000) in polled FIFO PIO mode,
 * using the exact MT6991 register layout verified from stock spi-mt65xx.ko (mt6991_compat).
 * CS (GPIO 82) is driven as a GPIO across 32-byte FIFO bursts so transfers of any length run without pause/resume.
 */
#define MTK_SPI_PHYS            0x161d0000ULL
#define MTK_SPI_SIZE            0x100ULL
#define MTK_SPI_PERI_PHYS       0x16640000ULL	/* pericfg_ao: read for the log only, never written here */
#define MTK_SPI_PERI_SIZE       0x10ULL

#define SPI_CFG0                0x00U		/* MT6991 enhance_timing: CS_HOLD [15:0], CS_SETUP [31:16] */
#define SPI_CFG1                0x04U		/* bits 0..7 CS idle, 16..31 packet length - 1 (lo16) */
#define SPI_TX_DATA             0x10U		/* 32-bit LE FIFO write port */
#define SPI_RX_DATA             0x14U		/* 32-bit LE FIFO read port */
#define SPI_CMD                 0x18U
#define SPI_STATUS0             0x1cU		/* read to clear completion flags */
#define SPI_STATUS1             0x20U		/* polled non-zero for burst completion */
#define SPI_PAD_SEL             0x24U		/* mediatek,pad-select = <1> */
#define SPI_CFG2                0x28U		/* MT6991 ip_mode: SCK_HIGH [15:0], SCK_LOW [31:16] */
#define SPI_PAD_SEL_EX          0x5cU		/* MT6991 multi-pad mux */
#define SPI_CFG3                0x68U		/* MT6991 ip_mode: packet length - 1 (hi16) */

#define SPI_CMD_ACT             (1U << 0)	/* start FIFO burst */
#define SPI_CMD_RST             (1U << 2)	/* soft reset */
#define SPI_CMD_TXMSBF          (1U << 12)
#define SPI_CMD_RXMSBF          (1U << 13)
#define SPI_CMD_NONIDLE         ((1U << 18) | (1U << 19))	/* mt6991_compat[7]=1 */
#define SPI_CMD_TICKDLY_SHIFT   22U
#define SPI_CMD_TICKDLY         0x17U		/* DTS mediatek,tickdly = <0x17 0x17> */
#define SPI_CMD_BASE            ((SPI_CMD_TICKDLY << SPI_CMD_TICKDLY_SHIFT) | SPI_CMD_NONIDLE | SPI_CMD_TXMSBF | SPI_CMD_RXMSBF)

#define SPI_FIFO_BYTES          32U
#define SPI_TARGET_HZ           10000000U
#define SPI_SRC_HZ              104000000U	/* DTS univpll / spi6 sel-clk */
#define SPI_XFER_US             8000ULL		/* a 1412-byte frame is ~1.2 ms at 10 MHz */
#define SPI_FAIL_LIMIT          10U

static vm_offset_t spi_base;
static bool spi_active;
static unsigned spi_fail_streak;
static uint64_t spi_us_sum;			/* the transfer time since the last thp stat line */

static void
spi_log_regs(const char *when)
{
	for (uint32_t off = 0; off < 0x70U; off += 0x10U) {
		hakios_say("goodix-spi: regs %s +%#04x: %#010x %#010x %#010x %#010x\n", when, off,
		    rd(spi_base + off), rd(spi_base + off + 4U), rd(spi_base + off + 8U), rd(spi_base + off + 12U));
	}
}

/* All-zero or all-one registers are a gated clock or a dead block: the bit-bang stays */
static bool
spi_regs_dead(void)
{
	uint32_t cfg0 = rd(spi_base + SPI_CFG0), cfg1 = rd(spi_base + SPI_CFG1);
	uint32_t cmd = rd(spi_base + SPI_CMD), st0 = rd(spi_base + SPI_STATUS0), st1 = rd(spi_base + SPI_STATUS1);

	return (cfg0 == 0 && cfg1 == 0 && cmd == 0 && st0 == 0 && st1 == 0) ||
	    (cfg0 == 0xffffffffU && cfg1 == 0xffffffffU && cmd == 0xffffffffU && st0 == 0xffffffffU && st1 == 0xffffffffU);
}

static bool
spi_enable(void)
{
	const uint32_t div = (SPI_SRC_HZ + SPI_TARGET_HZ - 1U) / SPI_TARGET_HZ;
	const uint32_t half = (div + 1U) / 2U;
	const uint32_t sck = half > 1U ? half - 1U : 0U;
	const uint32_t cs = 2U * half - 1U;
	vm_offset_t peri;
	uint32_t v5c;

	spi_base = ml_io_map(MTK_SPI_PHYS, MTK_SPI_SIZE);
	if (spi_base == 0) {
		hakios_say("goodix-spi: failed to map spi6, bit-bang\n");
		return false;
	}
	peri = ml_io_map(MTK_SPI_PERI_PHYS, MTK_SPI_PERI_SIZE);
	if (peri != 0) {
		hakios_say("goodix-spi: pericfg_ao %#010x %#010x %#010x %#010x\n",
		    rd(peri), rd(peri + 4U), rd(peri + 8U), rd(peri + 12U));
	}
	spi_log_regs("probe");
	if (spi_regs_dead()) {
		hakios_say("goodix-spi: registers dead (no clock?), bit-bang\n");
		return false;
	}
	wr(spi_base + SPI_CMD, SPI_CMD_RST);
	spin_us(5);
	wr(spi_base + SPI_CMD, 0U);
	wr(spi_base + SPI_CFG2, (sck & 0xffffU) | ((sck & 0xffffU) << 16));
	wr(spi_base + SPI_CFG0, (cs & 0xffffU) | ((cs & 0xffffU) << 16));
	wr(spi_base + SPI_PAD_SEL, 1U);
	v5c = rd(spi_base + SPI_PAD_SEL_EX);
	v5c = (v5c & ~0x3fU) | ((1U << 1U) & ~0x38U) | (8U << 1U);
	wr(spi_base + SPI_PAD_SEL_EX, v5c);
	wr(spi_base + SPI_CMD, SPI_CMD_BASE);
	(void)rd(spi_base + SPI_STATUS0);

	/* Keep CS in GPIO mode 0 so multi-burst transfers stay under one CS assertion (pmx_gt_cs_gpio_mode) */
	mtk_gpio_mode(PIN_CS, 0);
	mtk_gpio_dir_out(PIN_CS, true);
	mtk_gpio_mode(PIN_CLK, 2);
	mtk_gpio_mode(PIN_MOSI, 2);
	mtk_gpio_mode(PIN_MISO, 2);
	spi_fail_streak = 0;
	spi_active = true;
	spi_log_regs("enabled");
	hakios_say("goodix-mtk: spi6 enabled (cmd=%#x cfg0=%#x cfg2=%#x pad=%#x)\n",
	    rd(spi_base + SPI_CMD), rd(spi_base + SPI_CFG0), rd(spi_base + SPI_CFG2), v5c);
	return true;
}

/* Back to the bit-bang: the four pins to GPIO mode 0 first (the bit-bang may swap MOSI and MISO), then its directions */
static void
spi_fallback(const char *why)
{
	if (!spi_active) {
		return;
	}
	spi_active = false;
	mtk_gpio_mode(PIN_CLK, 0);
	mtk_gpio_mode(PIN_CS, 0);
	mtk_gpio_mode(PIN_MOSI, 0);
	mtk_gpio_mode(PIN_MISO, 0);
	bitbang_init();
	hakios_say("goodix-spi: fallback (%s)\n", why);
}

/* A transfer that failed, or a frame that failed its checksum (good = false): SPI_FAIL_LIMIT in a row fall back */
static void
spi_note(bool good)
{
	if (!spi_active) {
		return;
	}
	if (good) {
		spi_fail_streak = 0;
		return;
	}
	if (++spi_fail_streak >= SPI_FAIL_LIMIT) {
		spi_fallback("10 failures in a row");
	}
}

/* One chip-select assertion of length bytes over MT6991 SPI6 FIFO in 32-byte bursts */
static bool
spi_xfer(const uint8_t *tx, uint8_t *rx, uint32_t length)
{
	const uint64_t began = now_us();
	const uint64_t deadline = began + SPI_XFER_US;
	static bool timeout_logged;
	bool ok = true;

	if (length == 0) {
		return false;
	}
	mtk_gpio_set(PIN_CS, false);
	spin_us(1);
	for (uint32_t off = 0; off < length && ok;) {
		uint32_t chunk = (length - off > SPI_FIFO_BYTES) ? SPI_FIFO_BYTES : (length - off);

		wr(spi_base + SPI_CFG1, (rd(spi_base + SPI_CFG1) & 0xffU) | ((chunk - 1U) << 16));
		wr(spi_base + SPI_CFG3, (chunk - 1U) >> 16);
		for (uint32_t i = 0; i < chunk; i += 4U) {
			uint32_t word = 0;

			for (uint32_t k = 0; k < 4U && i + k < chunk; k++) {
				word |= (uint32_t)(tx ? tx[off + i + k] : 0U) << (8U * k);
			}
			wr(spi_base + SPI_TX_DATA, word);
		}
		wr(spi_base + SPI_CMD, SPI_CMD_BASE | SPI_CMD_ACT);
		while (rd(spi_base + SPI_STATUS1) == 0U) {
			if (now_us() > deadline) {
				ok = false;
				if (!timeout_logged) {
					timeout_logged = true;
					spi_log_regs("timeout");
				}
				break;
			}
		}
		(void)rd(spi_base + SPI_STATUS0);
		for (uint32_t i = 0; i < chunk; i += 4U) {
			uint32_t word = rd(spi_base + SPI_RX_DATA);

			if (rx != NULL) {
				for (uint32_t k = 0; k < 4U && i + k < chunk; k++) {
					rx[off + i + k] = (uint8_t)(word >> (8U * k));
				}
			}
		}
		off += chunk;
	}
	spin_us(1);
	mtk_gpio_set(PIN_CS, true);
	if (!ok) {
		return false;
	}
	spi_us_sum += now_us() - began;
	return true;
}

/* The transfer in use: the hardware when it is on, else the bit-bang */
static bool
touch_xfer(const uint8_t *tx, uint8_t *rx, uint32_t length)
{
	bool ok;

	if (!spi_active) {
		return bitbang_transfer(tx, rx, length);
	}
	ok = spi_xfer(tx, rx, length);
	if (!ok) {
		spi_note(false);
	}
	return ok;
}

static uint8_t spi_tx[8 + GOODIX_MAX_READ];
static uint8_t spi_rx[8 + GOODIX_MAX_READ];

static bool
goodix_read(uint32_t address, uint8_t *data, uint32_t length)
{
	if (length > GOODIX_MAX_READ) {
		return false;
	}
	spi_tx[0] = 0xf1;
	spi_tx[1] = (uint8_t)(address >> 24);
	spi_tx[2] = (uint8_t)(address >> 16);
	spi_tx[3] = (uint8_t)(address >> 8);
	spi_tx[4] = (uint8_t)address;
	spi_tx[5] = 0xff;
	spi_tx[6] = 0xff;
	spi_tx[7] = 0xff;
	memset(spi_tx + 8, 0, length);
	if (!touch_xfer(spi_tx, spi_rx, 8 + length)) {
		return false;
	}
	memcpy(data, spi_rx + 8, length);
	return true;
}

static bool
goodix_write(uint32_t address, const uint8_t *data, uint32_t length)
{
	if (length > GOODIX_MAX_READ) {
		return false;
	}
	spi_tx[0] = 0xf0;
	spi_tx[1] = (uint8_t)(address >> 24);
	spi_tx[2] = (uint8_t)(address >> 16);
	spi_tx[3] = (uint8_t)(address >> 8);
	spi_tx[4] = (uint8_t)address;
	memcpy(spi_tx + 5, data, length);
	return touch_xfer(spi_tx, NULL, 5 + length);
}

static bool
checksum_ok(const uint8_t *data, uint32_t length)
{
	uint32_t sum = 0;
	bool blank = true;

	if (length < 2) {
		return false;
	}
	for (uint32_t i = 0; i < length - 2; i++) {
		sum += data[i];
		blank &= data[i] == 0 || data[i] == 0xff;
	}
	return !blank && (uint16_t)sum == le16(data + length - 2);
}

static bool
probe_chip(void)
{
	static uint8_t info[GOODIX_MAX_READ];
	uint8_t version[28];
	uint32_t length, offset;

	if (!goodix_read(GOODIX_FW_VERSION, version, sizeof(version))) {
		return false;
	}
	if (!checksum_ok(version, sizeof(version))) {
		hakios_say("goodix-mtk: bad fw version: %02x %02x %02x %02x ... %02x %02x\n",
		    version[0], version[1], version[2], version[3], version[26], version[27]);
		return false;
	}
	hakios_say("goodix-mtk: chip \"%.6s\", fw \"%.8s\" %02x.%02x.%02x.%02x\n",
	    (const char *)version, (const char *)version + 10, version[18], version[19], version[20], version[21]);

	if (!goodix_read(GOODIX_IC_INFO, info, 2)) {
		return false;
	}
	length = le16(info);
	if (length < 40 || length >= GOODIX_MAX_READ || !goodix_read(GOODIX_IC_INFO, info, length) ||
	    !checksum_ok(info, length)) {
		hakios_say("goodix-mtk: bad ic_info length=%u\n", length);
		return false;
	}
	offset = 2 + 16 + 10 + 4;
	for (int i = 0; i < 5; i++) {
		if (offset >= length) {
			return false;
		}
		offset += 1 + 2U * info[offset];
	}
	if (offset + 48 + 2 > length) {
		return false;
	}
	command_address = le32(info + offset + 0);
	frame_address = le32(info + offset + 24);
	frame_seg0 = le16(info + offset + 28);
	{
		uint32_t seg1 = le16(info + offset + 30);
		uint32_t seg2 = le16(info + offset + 32);
		matrix_offset = 8U + frame_seg0 + seg1 + seg2;
	}
	touch_address = le32(info + offset + 44);
	if (offset + 122 + 20 + 2 <= length) {
		uint16_t x = le16(info + offset + 122 + 16);
		uint16_t y = le16(info + offset + 122 + 18);
		if (x && y) {
			max_x = x;
			max_y = y;
		}
	}
	hakios_say("goodix-mtk: cmd=%#x frame=%#x off=%u touch=%#x max=%u x %u\n",
	    command_address, frame_address, matrix_offset, touch_address, max_x, max_y);
	return touch_address != 0;
}

static void
goodix_hw_reset(void)
{
	uint8_t spi_mode = 1;

	mtk_gpio_set(PIN_RST, false);
	sleep_ms(15);
	mtk_gpio_set(PIN_RST, true);
	sleep_ms(150);
	goodix_write(GOODIX_REG_SPI_MODE, &spi_mode, 1);
}

static void
read_report(void)
{
	static uint8_t report[8 + 8 * GOODIX_MAX_TOUCHES + 2];
	static unsigned bad_hdr, bad_body, shown;
	uint8_t zero = 0;
	uint32_t count;

	if (!goodix_read(touch_address, report, 8 + 8 + 2)) {
		return;
	}
	if (report[0] == 0) {
		return;
	}
	count = report[2] & 0xfU;
	if ((report[0] & GOODIX_STATUS_TOUCH) && count > 1 && count <= GOODIX_MAX_TOUCHES) {
		if (!goodix_read(touch_address + 8, report + 8, 8 * count + 2)) {
			return;
		}
	}
	goodix_write(touch_address, &zero, 1);
	if (!checksum_ok(report, 8)) {
		if (bad_hdr++ < 8) {
			hakios_say("goodix-mtk: bad hdr %02x %02x %02x %02x %02x %02x %02x %02x\n",
			    report[0], report[1], report[2], report[3], report[4], report[5], report[6], report[7]);
		}
		return;
	}
	if (report[0] & GOODIX_STATUS_REQUEST) {
		if ((report[2] & 0xfU) == GOODIX_REQUEST_RESET || report[2] == GOODIX_REQUEST_RESET) {
			hakios_say("goodix-mtk: chip requested reset\n");
			for (uint32_t id = 0; id < GOODIX_MAX_TOUCHES; id++) {
				if (contact[id].down) {
					contact[id].down = false;
					hakios_touch_post(HAKIOS_TOUCH_UP, id, contact[id].x, contact[id].y);
				}
			}
			goodix_hw_reset();
		}
		return;
	}
	if ((report[0] & GOODIX_STATUS_TOUCH) == 0) {
		return;
	}

	if (count > GOODIX_MAX_TOUCHES || (count && !checksum_ok(report + 8, count * 8 + 2))) {
		if (bad_body++ < 8) {
			hakios_say("goodix-mtk: bad body count=%u\n", count);
		}
		return;
	}

	for (uint32_t i = 0; i < GOODIX_MAX_TOUCHES; i++) {
		contact[i].seen = false;
	}
	for (uint32_t i = 0; i < count; i++) {
		const uint8_t *t = report + 8 + 8 * i;
		uint32_t id = t[0] >> 4;
		uint32_t kind = t[0] & 0xfU;
		uint32_t x = le16(t + 2);
		uint32_t y = le16(t + 4);

		if (id >= GOODIX_MAX_TOUCHES || kind == 1 || kind == 3) {
			continue;
		}
		if (shown++ < 20) {
			hakios_say("goodix-mtk: touch id=%u x=%u y=%u\n", id, x, y);
		}
		x = x >= max_x ? 65535U : x * 65535U / max_x;
		y = y >= max_y ? 65535U : y * 65535U / max_y;
		contact[id].seen = true;
		if (!contact[id].down) {
			hakios_touch_post(HAKIOS_TOUCH_DOWN, id, x, y);
		} else if (contact[id].x != x || contact[id].y != y) {
			hakios_touch_post(HAKIOS_TOUCH_MOVE, id, x, y);
		}
		contact[id].down = true;
		contact[id].x = x;
		contact[id].y = y;
	}
	for (uint32_t id = 0; id < GOODIX_MAX_TOUCHES; id++) {
		if (contact[id].down && !contact[id].seen) {
			contact[id].down = false;
			hakios_touch_post(HAKIOS_TOUCH_UP, id, contact[id].x, contact[id].y);
		}
	}
}

static void
look(void)
{
	hakios_say("goodix-mtk: pins mode rst=%u int=%u clk=%u cs=%u mosi=%u miso=%u (int_in=%u)\n",
	    mtk_gpio_get_mode(PIN_RST), mtk_gpio_get_mode(PIN_INT),
	    mtk_gpio_get_mode(PIN_CLK), mtk_gpio_get_mode(PIN_CS),
	    mtk_gpio_get_mode(PIN_MOSI), mtk_gpio_get_mode(PIN_MISO),
	    mtk_gpio_get(PIN_INT) ? 1U : 0U);
}

static bool
pmif_wait_idle(void)
{
	for (unsigned i = 0; i < 5000; i++) {
		uint32_t sta = rd(pmif + PMIF_SWINF_0_STA);
		if (GET_SWINF(sta) == SWINF_IDLE) {
			return true;
		}
		spin_us(2);
	}
	if (GET_SWINF(rd(pmif + PMIF_SWINF_0_STA)) == SWINF_WFVLDCLR) {
		wr(pmif + PMIF_SWINF_0_VLD_CLR, 1U);
	}
	return false;
}

static bool
pmif_spmi_read8(uint8_t sid, uint16_t addr, uint8_t *out)
{
	uint32_t cmd = (PMIF_CMD_EXT_REG_LONG << 30) | ((uint32_t)sid << 24) | addr;

	if (!pmif_wait_idle()) {
		return false;
	}
	wr(pmif + PMIF_SWINF_0_ACC, cmd);
	for (unsigned i = 0; i < 5000; i++) {
		uint32_t sta = rd(pmif + PMIF_SWINF_0_STA);
		if (GET_SWINFERR(sta)) {
			return false;
		}
		if (GET_SWINF(sta) == SWINF_WFVLDCLR) {
			*out = (uint8_t)(rd(pmif + PMIF_SWINF_0_RDATA) & 0xffU);
			wr(pmif + PMIF_SWINF_0_VLD_CLR, 1U);
			return true;
		}
		spin_us(2);
	}
	return false;
}

static bool
pmif_spmi_write8(uint8_t sid, uint16_t addr, uint8_t val)
{
	uint32_t cmd = (PMIF_CMD_EXT_REG_LONG << 30) | (1U << 29) | ((uint32_t)sid << 24) | addr;

	if (!pmif_wait_idle()) {
		return false;
	}
	wr(pmif + PMIF_SWINF_0_WDATA, val);
	wr(pmif + PMIF_SWINF_0_ACC, cmd);
	return pmif_wait_idle();
}

static void
touch_power_on(void)
{
	uint8_t vaud = 0, vcn = 0;
	bool vaud_ok = false, vcn_ok = false;

	if (pmif == 0) {
		return;
	}
	if (pmif_spmi_read8(MT6373_SPMI_SID, MT6373_VAUD18_EN_ADDR, &vaud)) {
		vaud_ok = true;
		if ((vaud & 1U) == 0) {
			pmif_spmi_write8(MT6373_SPMI_SID, MT6373_VAUD18_EN_ADDR, vaud | 1U);
			pmif_spmi_read8(MT6373_SPMI_SID, MT6373_VAUD18_EN_ADDR, &vaud);
		}
	}
	if (pmif_spmi_read8(MT6373_SPMI_SID, MT6373_VCN33_3_EN_ADDR, &vcn)) {
		vcn_ok = true;
		if ((vcn & 1U) == 0) {
			pmif_spmi_write8(MT6373_SPMI_SID, MT6373_VCN33_3_EN_ADDR, vcn | 1U);
			pmif_spmi_read8(MT6373_SPMI_SID, MT6373_VCN33_3_EN_ADDR, &vcn);
		}
	}
	hakios_say("goodix-mtk: mt6373 vaud18=%#x(%d) vcn33_3=%#x(%d)\n", vaud, vaud_ok, vcn, vcn_ok);
	sleep_ms(10);
}

/* Timing of the touch polls, for the thp stat line: the sums (us) and the reads, since the last line */
static struct {
	uint64_t poll, req, read;
	uint32_t polls;
} thp_time;

/*
 * Ack and frame-ready waits: the same deadlines as before (6 ms for the ack, 42 ms for the frame), polled every 200 us.
 */
static bool
thp_request_frame(void)
{
	static const uint8_t req[16] = { 0x00, 0x00, 0x05, 0x90, 0x81, 0x16, 0x01 };
	uint8_t ack[16];
	uint8_t state = 0;

	if (command_address == 0 || frame_address == 0) {
		return false;
	}
	if (!goodix_write(command_address, req, sizeof(req))) {
		return false;
	}
	for (int i = 0; i < 30; i++) {
		if (goodix_read(command_address, ack, sizeof(ack)) && ack[1] == 0x80) {
			break;
		}
		if (i == 29) {
			return false;
		}
		sleep_us(200);
	}
	for (int i = 0; i < 210; i++) {
		if (goodix_read(frame_address, &state, 1) && (state & 0x80U) != 0) {
			return true;
		}
		sleep_us(200);
	}
	return false;
}

static bool
thp_read_matrix(int16_t out[THP_NODES])
{
	static uint8_t frame_buf[GOODIX_MAX_READ];
	uint32_t read_len = matrix_offset + THP_NODES * 2U;
	uint8_t zero = 0;
	uint64_t t0, t1;

	if (frame_seg0 < 2U || read_len > GOODIX_MAX_READ) {
		return false;
	}
	t0 = now_us();
	if (!thp_request_frame()) {
		thp_time.req += now_us() - t0;
		return false;
	}
	t1 = now_us();
	thp_time.req += t1 - t0;
	{
		bool read = goodix_read(frame_address, frame_buf, read_len);

		thp_time.read += now_us() - t1;
		if (!read) {
			return false;
		}
	}
	goodix_write(frame_address, &zero, 1);
	if (!checksum_ok(frame_buf, frame_seg0)) {
		spi_note(false);
		return false;
	}
	spi_note(true);
	for (uint32_t n = 0; n < THP_NODES; n++) {
		uint32_t i = matrix_offset + n * 2U;
		out[n] = (int16_t)(frame_buf[i] | ((uint16_t)frame_buf[i + 1] << 8));
	}
	return true;
}

static struct thp_track thp;		/* the baseline and the fingers (thp_track.h) */
static bool thp_base_ready;
static uint64_t thp_base_at_us;		/* when a baseline was last attempted */
static uint64_t thp_valid_us;		/* when a frame was last read */
static unsigned thp_downs, thp_ups, thp_most;
static struct {
	uint64_t at_us;
	uint32_t lines, frames, fails, spoilt, spoilt_said, storms, storm_downs;
	uint64_t storm_us;
	int32_t noise;			/* the loudest since the last line, and the strongest peak that was no press */
	int32_t weak;
} thp_st;

static unsigned
thp_fingers(void)
{
	unsigned count = 0;

	for (unsigned f = 0; f < THP_FINGERS; f++) {
		count += thp.finger[f].down;
	}
	return count;
}

static bool
thp_waiting(void)
{
	for (unsigned f = 0; f < THP_FINGERS; f++) {
		if (thp.finger[f].pending) {
			return true;
		}
	}
	return false;
}

/* What the tracker says, to the window server */
static void
thp_tell(enum thp_event event, unsigned finger, int32_t row, int32_t col, int32_t strength)
{
	uint32_t x = (uint32_t)(((int64_t)row * 65535LL) / (int64_t)(THP_T_ROWS * THP_UNIT));
	uint32_t y = (uint32_t)(((int64_t)col * 65535LL) / (int64_t)(THP_T_COLS * THP_UNIT));

	if (event != THP_MOVE) {
		unsigned *count = event == THP_DOWN ? &thp_downs : &thp_ups;

		if (++*count <= THP_EVENT_LOG || (strength < THP_FAR && *count <= THP_EVENT_LOG + THP_EVENT_LOG_WEAK)) {
			hakios_say("goodix-mtk: thp %s finger=%u x=%u y=%u d=%d noise=%d\n",
			    event == THP_DOWN ? "DOWN" : "UP", finger, x, y, strength, thp.noise);
		}
	}
	hakios_touch_post(event == THP_DOWN ? HAKIOS_TOUCH_DOWN : event == THP_UP ? HAKIOS_TOUCH_UP : HAKIOS_TOUCH_MOVE,
	    finger, x, y);
}

/*
 * Averages THP_BASE_FRAMES frames after discarding THP_BASE_DISCARD, at most THP_BASE_ATTEMPTS reads.
 * thp_base_ready is set only on success.
 */
static bool
thp_take_baseline(const char *why)
{
	static int16_t frames[THP_BASE_FRAMES][THP_NODES];
	static int16_t frame[THP_NODES];
	unsigned reads = 0, attempts = 0;
	int32_t lo = 0, hi = 0, avg = 0;
	bool ok;

	thp_base_at_us = now_us();
	thp_base_ready = false;
	while (attempts < THP_BASE_ATTEMPTS && reads < THP_BASE_DISCARD + THP_BASE_FRAMES &&
	    !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		if (attempts++ > 0) {
			sleep_ms(5);
		}
		if (thp_read_matrix(frame)) {
			if (reads >= THP_BASE_DISCARD) {
				memcpy(frames[reads - THP_BASE_DISCARD], frame, sizeof(frame));
			}
			reads++;
		}
	}
	ok = reads == THP_BASE_DISCARD + THP_BASE_FRAMES;
	if (ok) {
		int64_t sum = 0;

		for (uint32_t n = 0; n < THP_NODES; n++) {
			int16_t node[THP_BASE_FRAMES];

			for (uint32_t k = 0; k < THP_BASE_FRAMES; k++) {
				node[k] = frames[k][n];
			}
			thp.base[n] = (int16_t)thp_rank(node, (int)THP_BASE_FRAMES, (int)THP_BASE_FRAMES / 2);
		}
		lo = hi = thp.base[0];
		for (uint32_t n = 0; n < THP_NODES; n++) {
			int32_t v = thp.base[n];

			if (v < lo) {
				lo = v;
			}
			if (v > hi) {
				hi = v;
			}
			sum += v;
		}
		avg = (int32_t)(sum / (int64_t)THP_NODES);
		thp_base_ready = true;
		thp.spoilt = 0;
	}
	hakios_say("goodix-mtk: thp baseline %s ok=%d reads=%d/%d min=%d max=%d avg=%d\n",
	    why, ok ? 1 : 0, (int)reads, (int)attempts, lo, hi, avg);
	return ok;
}

static void
thp_stat_tick(uint64_t now)
{
	if (thp_fingers() != 0 || thp_st.lines >= THP_STAT_LINES || now - thp_st.at_us < 1000000ULL) {
		return;
	}
	thp_st.at_us = now;
	thp_st.lines++;
	uint32_t n = thp_time.polls != 0 ? thp_time.polls : 1U;
	hakios_say("goodix-mtk: thp stat frames=%u fail=%u spoilt=%u absorbed=%u storms=%u noise=%d weak=%d downs=%u ups=%u most=%u polls=%u "
	    "poll_us=%u req_us=%u read_us=%u spi_us=%u\n",
	    thp_st.frames, thp_st.fails, thp_st.spoilt, thp.absorbed, thp_st.storms, thp_st.noise, thp_st.weak, thp_downs, thp_ups, thp_most,
	    thp_time.polls, (uint32_t)(thp_time.poll / n), (uint32_t)(thp_time.req / n), (uint32_t)(thp_time.read / n),
	    (uint32_t)(spi_us_sum / n));
	thp_st.noise = thp_st.weak = 0;
	thp_time.poll = thp_time.req = thp_time.read = 0;
	thp_time.polls = 0;
	spi_us_sum = 0;
}

/* One touch poll, timed (the averages go to the stat line) */
static void thp_poll_once(void);
static void
thp_poll(void)
{
	uint64_t began = now_us();

	thp_poll_once();
	thp_time.poll += now_us() - began;
	thp_time.polls++;
}

static void
thp_poll_once(void)
{
	static int16_t cur[THP_NODES];
	uint64_t now = now_us();
	unsigned down = thp_fingers();
	bool good;

	thp_stat_tick(now);
	if (!thp_base_ready) {
		if (now - thp_base_at_us >= THP_BASE_RETRY_US) {
			thp_take_baseline("retry");
		}
		return;
	}
	if (!thp_read_matrix(cur)) {
		thp_st.fails++;
		if (now - thp_valid_us >= THP_LIFT_US) {
			thp_lift_all(&thp, thp_tell);
		}
		return;
	}
	thp_valid_us = now;
	thp_st.frames++;
	good = thp_track_frame(&thp, cur, now, thp_tell);
	if (!good) {
		thp_st.spoilt++;
		if (thp_st.spoilt_said < 24U) {
			int32_t lo = cur[0], hi = cur[0], sum = 0;

			thp_st.spoilt_said++;
			for (uint32_t n = 0; n < THP_NODES; n++) {
				lo = cur[n] < lo ? cur[n] : lo;
				hi = cur[n] > hi ? cur[n] : hi;
				sum += cur[n];
			}
			hakios_say("goodix-mtk: thp not a frame: %u nodes above, %u below, min %d max %d avg %d, first %d %d %d %d\n",
			    thp.above, thp.below, lo, hi, sum / (int32_t)THP_NODES, cur[0], cur[1], cur[THP_COLS], cur[THP_COLS + 1]);
		}
		/* (a hand is given longer: a baseline of it leaves the place dead or pressed once it is gone) */
		if (thp.spoilt >= (thp.hand ? THP_HAND_FRAMES : THP_HOT_FRAMES) && now - thp_base_at_us >= THP_REBASE_US) {
			thp_take_baseline("rebase");
		}
		return;
	}
	if (thp.noise > thp_st.noise) {
		thp_st.noise = thp.noise;
	}
	if (now - thp_st.storm_us >= 1000000ULL) {
		thp_st.storm_us = now;
		thp_st.storm_downs = thp_downs;
	} else if (thp_downs - thp_st.storm_downs > THP_STORM) {
		thp_st.storms++;
		thp_st.storm_downs = thp_downs;
		thp_lift_all(&thp, thp_tell);
		thp_take_baseline("storm");
		return;
	}
	if (down == 0 && thp_fingers() == 0 && thp.best > thp_st.weak) {
		thp_st.weak = thp.best;
	}
	if (thp_fingers() > thp_most) {
		thp_most = thp_fingers();
	}
}

static void
goodix_mtk_thread(__unused void *parameter, __unused wait_result_t result)
{
	bool ok = false;

	/*
	 * Not bound to a processor: the bit-bang is paced by the register accesses and by nothing timed, so a move between
	 * processors costs a few microseconds and no frame. At BASEPRI_DEFAULT (31): well below the user interface's
	 * foreground (BASEPRI_FOREGROUND, 47), so it runs in the cycles the interface leaves.
	 */
	sched_set_kernel_thread_priority(current_thread(), GOODIX_MTK_PRIORITY);
	look();
	if (leaving) {
		thread_terminate(current_thread());
		return;
	}

	touch_power_on();

	mtk_gpio_mode(PIN_INT, 0);
	mtk_gpio_dir_in(PIN_INT);
	mtk_gpio_mode(PIN_RST, 0);
	mtk_gpio_dir_out(PIN_RST, false);
	sleep_ms(15);
	mtk_gpio_set(PIN_RST, true);
	sleep_ms(150);

	{
		int32_t spi_on = 0;

		if (PE_parse_boot_argn("touch_spi", &spi_on, sizeof(spi_on)) && spi_on == 1) {
			(void)spi_enable();
		}
	}

	for (int attempt = 0; attempt < 2 && !ok; attempt++) {
		uint8_t spi_mode = 1;
		uint8_t read_back = 0;
		pin_out_data = (attempt == 0) ? PIN_MOSI : PIN_MISO;
		pin_in_data = (attempt == 0) ? PIN_MISO : PIN_MOSI;
		if (!spi_active) {
			bitbang_init();
		}
		/* BerlinD / GT9916 requires selecting SPI mode via 0xC900 <- 0x01 */
		goodix_write(GOODIX_REG_SPI_MODE, &spi_mode, 1);
		goodix_read(GOODIX_REG_SPI_MODE, &read_back, 1);
		if (read_back != 1) {
			goodix_write(GOODIX_REG_SPI_MODE, &spi_mode, 1);
			goodix_read(GOODIX_REG_SPI_MODE, &read_back, 1);
		}
		hakios_say("goodix-mtk: attempt %d 0xC900=%#x\n", attempt, read_back);
		ok = probe_chip();
		if (!ok && spi_active) {
			spi_fallback("probe failed");
			/* the SPI try used up attempt 0: the chip is reset and attempt 0's wiring retried on the bit-bang (mesa62) */
			goodix_hw_reset();
			attempt--;
		}
	}

	if (!ok) {
		hakios_say("goodix-mtk: chip did not answer\n");
		thread_terminate(current_thread());
		return;
	}

	hakios_say("goodix-mtk: ready, polling\n");
	if (frame_address != 0 && matrix_offset != 0 && matrix_offset + THP_NODES * 2U <= GOODIX_MAX_READ) {
		thp_take_baseline("init");
		while (!__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
			thp_poll();
			/* a touch down: poll immediately without 2.5ms beat-frequency sleep */
			if (spi_active) {
				/* (idle, 2 ms: with 5 a short tap was seen in one frame only) */
				sleep_us(thp_fingers() != 0 || thp_waiting() ? 200 : 2000);
			} else {
				sleep_us(thp_fingers() != 0 || thp_waiting() ? 1000 : 2000);   /* a read is 21 ms: idle naps no longer lose taps */
			}
		}
	} else {
		while (!__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
			read_report();
			sleep_us(8000);
		}
	}
	thread_terminate(current_thread());
}

void
hakios_goodix_mtk_init(void)
{
	int32_t enabled = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("touchscreen", &enabled, sizeof(enabled)) || !enabled) {
		return;
	}
	pio = ml_io_map(MTK_PIO_PHYS, MTK_PIO_SIZE);
	pmif = ml_io_map(MTK_PMIF_PHYS, MTK_PMIF_SIZE);
	if (pio == 0) {
		hakios_say("goodix-mtk: failed to map pio\n");
		return;
	}
	if (enabled == -1) {
		look();
		return;
	}
	if (kernel_thread_start(goodix_mtk_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

void
hakios_goodix_mtk_quiesce(void)
{
	__atomic_store_n(&leaving, true, __ATOMIC_SEQ_CST);
}
