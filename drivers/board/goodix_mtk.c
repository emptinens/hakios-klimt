/*
 * goodix_mtk: Goodix Berlin (GT9916) touch controller on MediaTek MT6991 (klimt).
 * Uses MediaTek pinctrl/GPIO (0x1002d000) bitbang SPI over the SPI6 pins (81..84)
 * with reset=GPIO3 and irq=GPIO7, feeding /dev/hakios-touch.
 *
 *   touchscreen=-1    a look: reads GPIO mode/dir/din for touch pins, writes nothing
 *   touchscreen=1     resets/probes Goodix GT9916 and posts touches to hakios_touch_post()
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
#include "time.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);
extern void sched_set_kernel_thread_priority(thread_t thread, int new_priority);   /* osfmk/kern/priority.c */
#define GOODIX_MTK_PRIORITY     40              /* test: below the UI (was 46, just under the window server's 47), to see whether this thread takes CPU from it */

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

#define THP_ROWS                18U
#define THP_COLS                39U
#define THP_NODES               (THP_ROWS * THP_COLS)
#define THP_PRESS_THRESH        350	/* a node this far from its baseline is a press (noise seen to 260) */
#define THP_RELEASE_THRESH      220	/* the release level: a press holds until the peak is under it ... */
#define THP_RELEASE_FRAMES      2U	/* ... in this many frames in a row */
#define THP_FAST_DOWN           450	/* a peak this strong is a press on the first frame (noise near the edges reached 373) ... */
#define THP_FAST_HOT            60U	/* ... if no more nodes than this are hot */
#define THP_CENTROID_FLOOR      250	/* the centroid counts the nodes above this */
#define THP_HOT_LIMIT           (THP_NODES / 8U)	/* a real touch covers few nodes */
#define THP_HOT_FRAMES          5U
#define THP_BASE_DISCARD        2U
#define THP_BASE_FRAMES         8U
#define THP_BASE_ATTEMPTS       40U
#define THP_BASE_RETRY_US       1000000ULL
#define THP_REBASE_US           2000000ULL
#define THP_LIFT_US             250000ULL	/* as fts.c FTS_LIFT_US */
#define THP_CONFIRM_SPAN        2U
#define THP_JUMP_SPAN           6U
#define THP_JUMP_FRAMES         3U
#define THP_EVENT_LOG           12U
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
	if (!bitbang_transfer(spi_tx, spi_rx, 8 + length)) {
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
	return bitbang_transfer(spi_tx, NULL, 5 + length);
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
		return false;
	}
	for (uint32_t n = 0; n < THP_NODES; n++) {
		uint32_t i = matrix_offset + n * 2U;
		out[n] = (int16_t)(frame_buf[i] | ((uint16_t)frame_buf[i + 1] << 8));
	}
	return true;
}

static int16_t thp_base[THP_NODES];
static bool thp_base_ready;
static uint64_t thp_base_at_us;		/* when a baseline was last attempted */
static uint64_t thp_valid_us;		/* when a frame was last read */
static unsigned thp_hot_streak;
static uint32_t thp_jump_frames;
static uint32_t thp_release_frames;
static bool thp_pend, thp_prev_valid;
static uint32_t thp_pend_r, thp_pend_c, thp_prev_r, thp_prev_c;
static unsigned thp_down_logged, thp_up_logged;
static struct {
	uint64_t at_us;
	uint32_t lines, frames, fails, hot, r, c;
	int32_t best_d, cur, base, curmin, curmax;
} thp_st;

static uint32_t
thp_span(uint32_t a, uint32_t b)
{
	return a > b ? a - b : b - a;
}

static void
thp_contact_down(uint32_t x, uint32_t y)
{
	if (thp_down_logged++ < THP_EVENT_LOG) {
		hakios_say("goodix-mtk: thp DOWN r=%u c=%u x=%u y=%u d=%d\n",
		    thp_st.r, thp_st.c, x, y, thp_st.best_d);
	}
	hakios_touch_post(HAKIOS_TOUCH_DOWN, 0, x, y);
	contact[0].down = true;
	contact[0].x = x;
	contact[0].y = y;
}

static void
thp_contact_lift(void)
{
	if (!contact[0].down) {
		return;
	}
	contact[0].down = false;
	if (thp_up_logged++ < THP_EVENT_LOG) {
		hakios_say("goodix-mtk: thp UP r=%u c=%u x=%u y=%u d=%d\n",
		    thp_st.r, thp_st.c, contact[0].x, contact[0].y, thp_st.best_d);
	}
	hakios_touch_post(HAKIOS_TOUCH_UP, 0, contact[0].x, contact[0].y);
}

/*
 * Averages THP_BASE_FRAMES frames after discarding THP_BASE_DISCARD, at most THP_BASE_ATTEMPTS reads.
 * thp_base_ready is set only on success.
 */
static bool
thp_take_baseline(const char *why)
{
	static int32_t acc[THP_NODES];
	static int16_t frame[THP_NODES];
	unsigned reads = 0, attempts = 0;
	int32_t lo = 0, hi = 0, avg = 0;
	bool ok;

	thp_base_at_us = now_us();
	thp_base_ready = false;
	memset(acc, 0, sizeof(acc));
	while (attempts < THP_BASE_ATTEMPTS && reads < THP_BASE_DISCARD + THP_BASE_FRAMES &&
	    !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		if (attempts++ > 0) {
			sleep_ms(5);
		}
		if (thp_read_matrix(frame)) {
			if (reads >= THP_BASE_DISCARD) {
				for (uint32_t n = 0; n < THP_NODES; n++) {
					acc[n] += frame[n];
				}
			}
			reads++;
		}
	}
	ok = reads == THP_BASE_DISCARD + THP_BASE_FRAMES;
	if (ok) {
		int64_t sum = 0;

		for (uint32_t n = 0; n < THP_NODES; n++) {
			thp_base[n] = (int16_t)(acc[n] / (int32_t)THP_BASE_FRAMES);
		}
		lo = hi = thp_base[0];
		for (uint32_t n = 0; n < THP_NODES; n++) {
			int32_t v = thp_base[n];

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
		thp_hot_streak = 0;
	}
	hakios_say("goodix-mtk: thp baseline %s ok=%d reads=%d/%d min=%d max=%d avg=%d\n",
	    why, ok ? 1 : 0, (int)reads, (int)attempts, lo, hi, avg);
	return ok;
}

static void
thp_stat_tick(uint64_t now)
{
	if (thp_st.lines >= THP_STAT_LINES || now - thp_st.at_us < 1000000ULL) {
		return;
	}
	thp_st.at_us = now;
	thp_st.lines++;
	uint32_t n = thp_time.polls != 0 ? thp_time.polls : 1U;
	hakios_say("goodix-mtk: thp stat frames=%u fail=%u hot=%u best_d=%d r=%u c=%u cur=%d base=%d curmin=%d curmax=%d down=%d "
	    "poll_us=%u req_us=%u read_us=%u\n",
	    thp_st.frames, thp_st.fails, thp_st.hot, thp_st.best_d, thp_st.r, thp_st.c,
	    thp_st.cur, thp_st.base, thp_st.curmin, thp_st.curmax, contact[0].down ? 1 : 0,
	    (uint32_t)(thp_time.poll / n), (uint32_t)(thp_time.req / n), (uint32_t)(thp_time.read / n));
	thp_time.poll = thp_time.req = thp_time.read = 0;
	thp_time.polls = 0;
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
	uint32_t best_r = 0, best_c = 0, hot = 0, peak;
	int32_t best_d = 0, cur_lo, cur_hi;
	int64_t sum_w = 0, sum_r = 0, sum_c = 0;
	uint32_t x, y;

	thp_stat_tick(now);
	if (!thp_base_ready) {
		if (now - thp_base_at_us >= THP_BASE_RETRY_US) {
			thp_take_baseline("retry");
		}
		return;
	}
	if (!thp_read_matrix(cur)) {
		thp_st.fails++;
		if (contact[0].down && now - thp_valid_us >= THP_LIFT_US) {
			thp_contact_lift();
		}
		thp_pend = false;
		thp_prev_valid = false;
		thp_jump_frames = 0;
		return;
	}
	thp_valid_us = now;
	thp_st.frames++;

	cur_lo = cur_hi = cur[0];
	for (uint32_t n = 0; n < THP_NODES; n++) {
		int32_t d = (int32_t)cur[n] - (int32_t)thp_base[n];

		if (cur[n] < cur_lo) {
			cur_lo = cur[n];
		}
		if (cur[n] > cur_hi) {
			cur_hi = cur[n];
		}
		if (d < 0) {
			d = -d;
		}
		if (d >= THP_PRESS_THRESH) {
			hot++;
		}
		if (d > best_d) {
			best_d = d;
			best_r = n / THP_COLS;
			best_c = n % THP_COLS;
		}
	}
	peak = best_r * THP_COLS + best_c;
	thp_st.hot = hot;
	thp_st.best_d = best_d;
	thp_st.r = best_r;
	thp_st.c = best_c;
	thp_st.cur = cur[peak];
	thp_st.base = thp_base[peak];
	thp_st.curmin = cur_lo;
	thp_st.curmax = cur_hi;

	if (hot > THP_HOT_LIMIT) {
		/* a bad baseline: nothing here is a touch */
		thp_pend = false;
		thp_prev_valid = false;
		thp_jump_frames = 0;
		if (++thp_hot_streak >= THP_HOT_FRAMES) {
			thp_contact_lift();
			if (now - thp_base_at_us >= THP_REBASE_US) {
				thp_take_baseline("rebase");
			}
		}
		return;
	}
	thp_hot_streak = 0;

	if (contact[0].down && best_d < THP_RELEASE_THRESH) {
		/* a press lets go only when its peak is under the release level in THP_RELEASE_FRAMES frames in a row */
		if (++thp_release_frames >= THP_RELEASE_FRAMES) {
			thp_release_frames = 0;
			thp_contact_lift();
			thp_pend = false;
			thp_prev_valid = false;
			thp_jump_frames = 0;
		}
		return;
	}
	thp_release_frames = 0;
	if (!contact[0].down && best_d < THP_PRESS_THRESH) {
		/* no touch: the baseline follows the panel (frozen while a press is held) */
		thp_pend = false;
		thp_prev_valid = false;
		thp_jump_frames = 0;
		if (best_d < 200) {
			for (uint32_t n = 0; n < THP_NODES; n++) {
				thp_base[n] = (int16_t)(((int32_t)thp_base[n] * 7 + (int32_t)cur[n]) / 8);
			}
		}
		return;
	}

	{
		int32_t floor_d = THP_CENTROID_FLOOR;

		for (int dr = -1; dr <= 1; dr++) {
			int rr = (int)best_r + dr;
			if (rr < 0 || rr >= (int)THP_ROWS) {
				continue;
			}
			for (int dc = -1; dc <= 1; dc++) {
				int cc = (int)best_c + dc;
				if (cc < 0 || cc >= (int)THP_COLS) {
					continue;
				}
				uint32_t n = (uint32_t)rr * THP_COLS + (uint32_t)cc;
				int32_t d = (int32_t)cur[n] - (int32_t)thp_base[n];
				if (d < 0) {
					d = -d;
				}
				if (d > floor_d) {
					int64_t w = d - floor_d;
					sum_w += w;
					sum_r += w * rr;
					sum_c += w * cc;
				}
			}
		}
	}
	if (sum_w <= 0) {
		return;
	}
	x = (uint32_t)((sum_r * 65535LL) / ((int64_t)(THP_ROWS - 1U) * sum_w));
	y = (uint32_t)((sum_c * 65535LL) / ((int64_t)(THP_COLS - 1U) * sum_w));
	if (x > 65535U) {
		x = 65535U;
	}
	if (y > 65535U) {
		y = 65535U;
	}

	/* a MOVE that jumps far from the previous frame's peak is dropped; a jump that persists ends the touch */
	if (contact[0].down && thp_prev_valid &&
	    (thp_span(best_r, thp_prev_r) > THP_JUMP_SPAN || thp_span(best_c, thp_prev_c) > THP_JUMP_SPAN)) {
		thp_prev_r = best_r;
		thp_prev_c = best_c;
		if (++thp_jump_frames < THP_JUMP_FRAMES) {
			return;
		}
		thp_contact_lift();
	}
	thp_jump_frames = 0;
	thp_prev_r = best_r;
	thp_prev_c = best_c;
	thp_prev_valid = true;

	if (contact[0].down) {
		if (contact[0].x != x || contact[0].y != y) {
			hakios_touch_post(HAKIOS_TOUCH_MOVE, 0, x, y);
		}
		contact[0].x = x;
		contact[0].y = y;
	} else if (best_d >= THP_FAST_DOWN && hot <= THP_FAST_HOT) {
		/* a strong, compact press is one frame's worth of evidence */
		thp_pend = false;
		thp_contact_down(x, y);
	} else if (thp_pend && thp_span(best_r, thp_pend_r) <= THP_CONFIRM_SPAN &&
	    thp_span(best_c, thp_pend_c) <= THP_CONFIRM_SPAN) {
		thp_pend = false;
		thp_contact_down(x, y);
	} else {
		thp_pend = true;
		thp_pend_r = best_r;
		thp_pend_c = best_c;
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

	for (int attempt = 0; attempt < 2 && !ok; attempt++) {
		uint8_t spi_mode = 1;
		uint8_t read_back = 0;
		pin_out_data = (attempt == 0) ? PIN_MOSI : PIN_MISO;
		pin_in_data = (attempt == 0) ? PIN_MISO : PIN_MOSI;
		bitbang_init();
		/* BerlinD / GT9916 requires selecting SPI mode via 0xC900 <- 0x01 */
		goodix_write(GOODIX_REG_SPI_MODE, &spi_mode, 1);
		goodix_read(GOODIX_REG_SPI_MODE, &read_back, 1);
		if (read_back != 1) {
			goodix_write(GOODIX_REG_SPI_MODE, &spi_mode, 1);
			goodix_read(GOODIX_REG_SPI_MODE, &read_back, 1);
		}
		hakios_say("goodix-mtk: attempt %d 0xC900=%#x\n", attempt, read_back);
		ok = probe_chip();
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
			/* a touch down or pending: poll faster */
			sleep_us(contact[0].down || thp_pend ? 1000 : 2000);   /* a read is 21 ms: idle naps no longer lose taps */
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
