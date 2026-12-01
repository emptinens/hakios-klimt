/*
 * The MediaTek I2C controller of the MT6991 (klimt), polled, for reads only. One function,
 * hakios_mtk_i2c_read_reg(), does what a fuel gauge's SBS read needs: one byte written (the register),
 * then a transfer of n bytes read back. The fuel gauge (battery.c, klimt_gauge_word()) is the only caller.
 *
 * The bus is the one "i2c@13190000" (mediatek,mt6991-i2c, 400 kHz) of phone.dts; its clock and pins are
 * left as the loader (LK) set them, nothing here turns them on or changes the speed. The block is mapped
 * once by hakios_mtk_i2c_init(), from battery.c, and the first thing it does is print the registers
 * so a phone's log shows whether the controller answers at all: if they all read 0xffffffff, or no
 * transfer finishes, every read returns an errno and nothing is written.
 *
 * Register offsets: the mt_i2c_regs_v2 table of the stock i2c-mt65xx.ko (vendor_boot ramdisk, used by
 * the mt6991 compatible) read as u16 entries, with the driver's own loads (ldrh [x, #2*index]) matching:
 * DATA 0x00, SLAVE_ADDR 0x04, INTR_STAT 0x0c, CONTROL 0x10, TRANSFER_LEN 0x14, TRANSAC_LEN 0x18,
 * TIMING 0x20, START 0x24, FIFO_STAT 0x30, SOFTRESET 0x50. The table's other entries (0x38 among them) are
 * not confirmed as FIFO_ADDR_CLR: writing 1 to 0x38 on the phone made every later transfer time out, so 0x38
 * is not touched. The bit meanings are from Linux's i2c-mt65xx.c, not checked.
 *
 * Each read is two transfers with a STOP between them (write the register, then read the bytes), not
 * one with a repeated start: the SBS gauges take either. Every wait is bounded by MTK_I2C_TIMEOUT_US.
 */
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/systm.h>

#include "kernel.h"
#include "board.h"
#include "log.h"
#include "mmio.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

#define MTK_I2C_PA              0x13190000U     /* "i2c@13190000" of phone.dts (klimt) */
#define MTK_I2C_SIZE            0x1000U
#define MTK_I2C_DATA            0x00U           /* the FIFO: a byte written is sent, a byte read is received */
#define MTK_I2C_SLAVE_ADDR      0x04U           /* the 7-bit address, shifted left, | 1 for a read */
#define MTK_I2C_INTR_STAT       0x0cU           /* written 1s clear it */
#define MTK_I2C_CONTROL         0x10U
#define MTK_I2C_TRANSFER_LEN    0x14U           /* bytes of the transfer */
#define MTK_I2C_TRANSAC_LEN     0x18U           /* messages in the transaction: 1 */
#define MTK_I2C_START           0x24U           /* 1 starts the transfer */
#define MTK_I2C_FIFO_STAT       0x30U
#define MTK_I2C_INTR_DONE       (1U << 0)       /* transfer complete (Linux's I2C_TRANSAC_COMP) */
#define MTK_I2C_INTR_ACKERR     (1U << 1)       /* no ACK from the slave (Linux's I2C_ACKERR) */
#define MTK_I2C_INTR_ALL        0x1fU
#define MTK_I2C_FIFO_MAX        8U              /* bytes a transfer may carry, the FIFO's depth */
#define MTK_I2C_TIMEOUT_US      5000U           /* 400 kHz: a one-byte transfer takes ~0.1 ms */
#define MTK_I2C_POLLS_MAX       50000U

static vm_offset_t mtk_i2c_base;                /* 0 until hakios_mtk_i2c_init() has mapped the block */

#define I2C_REG(off) (mtk_i2c_base + (off))

/* Waits until the transfer ends: 0, or ETIMEDOUT (the bus is not answering) or EIO (a NACK). */
static int
mtk_i2c_wait(void)
{
	uint64_t start = mach_absolute_time(), interval;
	uint32_t polls = 0, status;

	nanoseconds_to_absolutetime(MTK_I2C_TIMEOUT_US * (uint64_t)NSEC_PER_USEC, &interval);
	do {
		status = rd(I2C_REG(MTK_I2C_INTR_STAT));
		if ((status & MTK_I2C_INTR_ACKERR) != 0) {
			wr(I2C_REG(MTK_I2C_INTR_STAT), MTK_I2C_INTR_ALL);
			return EIO;
		}
		if ((status & MTK_I2C_INTR_DONE) != 0) {
			wr(I2C_REG(MTK_I2C_INTR_STAT), MTK_I2C_INTR_ALL);
			return 0;
		}
	} while (++polls < MTK_I2C_POLLS_MAX && mach_absolute_time() - start < interval);
	wr(I2C_REG(MTK_I2C_INTR_STAT), MTK_I2C_INTR_ALL);
	return ETIMEDOUT;
}

/* One transfer of count bytes (1..8) to or from the slave at addr7: the bytes written go in from out, the bytes read come to in. */
static int
mtk_i2c_transfer(uint8_t addr7, int reading, const uint8_t *out, uint8_t *in, uint32_t count)
{
	int err;

	wr(I2C_REG(MTK_I2C_TRANSFER_LEN), count);
	wr(I2C_REG(MTK_I2C_TRANSAC_LEN), 1);
	wr(I2C_REG(MTK_I2C_SLAVE_ADDR), ((uint32_t)addr7 << 1) | (reading ? 1U : 0U));
	if (!reading) {
		for (uint32_t i = 0; i < count; i++) {
			wr(I2C_REG(MTK_I2C_DATA), out[i]);
		}
	}
	wr(I2C_REG(MTK_I2C_START), 1);
	err = mtk_i2c_wait();
	if (err == 0 && reading) {
		for (uint32_t i = 0; i < count; i++) {
			in[i] = (uint8_t)rd(I2C_REG(MTK_I2C_DATA));
		}
	}
	return err;
}

/*
 * Reads len bytes (1..8) of register reg of the slave at addr7 into buf. Returns 0, EINVAL for a bad
 * length, ENXIO if the block was not mapped (or does not answer at init), EIO on a NACK, or ETIMEDOUT.
 */
int
hakios_mtk_i2c_read_reg(uint8_t addr7, uint8_t reg, uint8_t *buf, unsigned len)
{
	int err;

	if (len == 0 || len > MTK_I2C_FIFO_MAX || addr7 > 0x7f) {
		return EINVAL;
	}
	if (mtk_i2c_base == 0) {
		return ENXIO;
	}
	err = mtk_i2c_transfer(addr7, 0, &reg, NULL, 1U);
	if (err == 0) {
		err = mtk_i2c_transfer(addr7, 1, NULL, buf, len);
	}
	if (err != 0) {
		hakios_say("i2c: read of %#x reg %#x failed (errno %d): intr %#x fifo %#x control %#x transfer %#x transac %#x\n",
		    addr7, reg, err, rd(I2C_REG(MTK_I2C_INTR_STAT)), rd(I2C_REG(MTK_I2C_FIFO_STAT)),
		    rd(I2C_REG(MTK_I2C_CONTROL)), rd(I2C_REG(MTK_I2C_TRANSFER_LEN)), rd(I2C_REG(MTK_I2C_TRANSAC_LEN)));
	}
	return err;
}

/* Started from battery.c (klimt, boot-arg battery_klimt=1): maps the block and prints its registers, read only. */
void hakios_mtk_i2c_init(void);
void
hakios_mtk_i2c_init(void)
{
	vm_offset_t base;

	if (!hakios_board_has(HAKIOS_HAS_GPU_MALI)) {
		return;
	}
	base = ml_io_map((vm_offset_t)MTK_I2C_PA, MTK_I2C_SIZE);
	if (base == 0) {
		hakios_say("i2c: %#x not mapped\n", MTK_I2C_PA);
		return;
	}
	mtk_i2c_base = base;
	hakios_say("i2c: %#x mapped: control %#x intr %#x fifo %#x slave %#x\n", MTK_I2C_PA,
	    rd(I2C_REG(MTK_I2C_CONTROL)), rd(I2C_REG(MTK_I2C_INTR_STAT)), rd(I2C_REG(MTK_I2C_FIFO_STAT)),
	    rd(I2C_REG(MTK_I2C_SLAVE_ADDR)));
	if (rd(I2C_REG(MTK_I2C_CONTROL)) == 0xffffffffU) {
		hakios_say("i2c: registers read 0xffffffff: the controller is off, no read will be made\n");
		mtk_i2c_base = 0;
	}
}
