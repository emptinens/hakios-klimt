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
extern processor_t current_processor(void);
extern processor_t thread_bind(processor_t processor);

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
#define THP_DIFF_THRESH         500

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

static bool
bitbang_transfer(const uint8_t *tx, uint8_t *rx, uint32_t length)
{
	mtk_gpio_set(PIN_CS, false);
	spin_us(1);
	for (uint32_t i = 0; i < length; i++) {
		uint8_t out = tx ? tx[i] : 0;
		uint8_t in = 0;

		for (int bit = 7; bit >= 0; bit--) {
			mtk_gpio_set(pin_out_data, ((out >> bit) & 1U) != 0);
			spin_us(1);
			mtk_gpio_set(PIN_CLK, true);
			spin_us(1);
			in = (uint8_t)((in << 1) | (mtk_gpio_get(pin_in_data) ? 1U : 0U));
			mtk_gpio_set(PIN_CLK, false);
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
	for (int i = 0; i < 6; i++) {
		if (goodix_read(command_address, ack, sizeof(ack)) && ack[1] == 0x80) {
			break;
		}
		if (i == 5) {
			return false;
		}
		sleep_us(1000);
	}
	for (int i = 0; i < 21; i++) {
		if (goodix_read(frame_address, &state, 1) && (state & 0x80U) != 0) {
			return true;
		}
		sleep_us(2000);
	}
	return false;
}

static bool
thp_read_matrix(int16_t out[THP_NODES])
{
	static uint8_t frame_buf[GOODIX_MAX_READ];
	uint32_t read_len = matrix_offset + THP_NODES * 2U;
	uint8_t zero = 0;

	if (frame_seg0 < 2U || read_len > GOODIX_MAX_READ) {
		return false;
	}
	if (!thp_request_frame()) {
		return false;
	}
	if (!goodix_read(frame_address, frame_buf, read_len)) {
		return false;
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

static void
thp_poll(void)
{
	static int16_t cur[THP_NODES];
	static unsigned shown;
	int32_t best_d = 0;
	uint32_t best_r = 0, best_c = 0;

	if (!thp_read_matrix(cur)) {
		return;
	}
	if (!thp_base_ready) {
		memcpy(thp_base, cur, sizeof(thp_base));
		thp_base_ready = true;
		return;
	}
	for (uint32_t r = 0; r < THP_ROWS; r++) {
		for (uint32_t c = 0; c < THP_COLS; c++) {
			uint32_t n = r * THP_COLS + c;
			int32_t d = (int32_t)cur[n] - (int32_t)thp_base[n];
			if (d < 0) {
				d = -d;
			}
			if (d > best_d) {
				best_d = d;
				best_r = r;
				best_c = c;
			}
		}
	}
	if (best_d >= THP_DIFF_THRESH) {
		int64_t sum_w = 0, sum_r = 0, sum_c = 0;
		int32_t floor_d = THP_DIFF_THRESH / 2;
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
		if (sum_w > 0) {
			uint32_t x = (uint32_t)((sum_r * 65535LL) / ((int64_t)(THP_ROWS - 1U) * sum_w));
			uint32_t y = (uint32_t)((sum_c * 65535LL) / ((int64_t)(THP_COLS - 1U) * sum_w));
			if (x > 65535U) {
				x = 65535U;
			}
			if (y > 65535U) {
				y = 65535U;
			}
			if (shown++ < 20U) {
				hakios_say("goodix-mtk: thp touch r=%u c=%u d=%d x=%u y=%u\n",
				    best_r, best_c, best_d, x, y);
			}
			if (!contact[0].down) {
				hakios_touch_post(HAKIOS_TOUCH_DOWN, 0, x, y);
			} else if (contact[0].x != x || contact[0].y != y) {
				hakios_touch_post(HAKIOS_TOUCH_MOVE, 0, x, y);
			}
			contact[0].down = true;
			contact[0].x = x;
			contact[0].y = y;
		}
	} else {
		if (contact[0].down) {
			contact[0].down = false;
			hakios_touch_post(HAKIOS_TOUCH_UP, 0, contact[0].x, contact[0].y);
		}
		if (best_d < 200) {
			for (uint32_t n = 0; n < THP_NODES; n++) {
				thp_base[n] = (int16_t)(((int32_t)thp_base[n] * 7 + (int32_t)cur[n]) / 8);
			}
		}
	}
}

static void
goodix_mtk_thread(__unused void *parameter, __unused wait_result_t result)
{
	bool ok = false;

	thread_bind(current_processor());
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
		for (int w = 0; w < 5; w++) {
			thp_read_matrix(thp_base);
			sleep_ms(10);
		}
		thp_base_ready = true;
		hakios_say("goodix-mtk: thp baseline ready\n");
		while (!__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
			thp_poll();
			sleep_us(4000);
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
