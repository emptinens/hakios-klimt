/*
 * The MediaTek I2C controller of the MT6991 (klimt), polled, for reads only. One function,
 * hakios_mtk_i2c_read_reg(), does what a fuel gauge's SBS read needs: one write-then-read transaction (the
 * register byte, a repeated start, n bytes back). The fuel gauge (battery.c, klimt_gauge_word()) is the only caller.
 *
 * The bus is the one "i2c@13190000" (mediatek,mt6991-i2c, 400 kHz) of phone.dts; its clock and pins are
 * left as the loader (LK) set them, nothing here turns them on or changes the speed. The block is mapped
 * once by hakios_mtk_i2c_init(), from battery.c, and the first thing it does is print the registers
 * so a phone's log shows whether the controller answers at all: if they all read 0xffffffff, or no
 * transfer finishes, every read returns an errno and nothing is written.
 *
 * Register offsets, MT6991 (the v2 table with slave_addr_ver 1; mainline fork, drivers/i2c/busses/i2c-mt65xx.c):
 *   DATA_PORT 0x00 (:237)    INTR_MASK 0x08 (:240)    INTR_STAT 0x0c (:241)   CONTROL 0x10 (:242)
 *   SLAVE_ADDR1 0x94 (:239; the address goes here for MT6991, slave_addr_ver 1: :1436-1439)
 *   TRANSFER_LEN 0x14 (:243) TRANSAC_LEN 0x18 (:244) TIMING 0x20 (:246) START 0x24 (:247)
 *   IO_CONFIG 0x34 (:251) FIFO_ADDR_CLR 0x38 (:252) TRANSFER_LEN_AUX 0x44 (:254) SOFTRESET 0x50 (:256)
 *   FIFO_STAT 0xf4 (:262). Not 0x30 (that is the v1 layout's FIFO_STAT, and 0x04 the v1 address).
 * The bits are the stock driver's: INTR_STAT/INTR_MASK TRANSAC_COMP 1<<0, ACKERR 1<<1, HS_NACKERR 1<<2,
 * ARB_LOST 1<<3 (:30-34); CONTROL RS 1<<1, DMA_EN 1<<2, DIR_CHANGE 1<<4, ACKERR_DET_EN 1<<5 (:97-102);
 * START TRANSAC_START 1<<0 (:35). Two messages to one address are one WRRD transaction with a repeated
 * start (:1700-1707 set auto_restart 0): CONTROL gets DIR_CHANGE|RS (:1422-1428), TRANSFER_LEN the write
 * length, TRANSFER_LEN_AUX the read length, TRANSAC_LEN 2 (:1449-1461). FIFO_ADDR_CLR is written 1 before
 * each transfer (:1445). The stock driver pushes a FIFO write through DATA_PORT only on its SCP channel
 * (:1478-1490); normal channels use the APDMA. This driver has no DMA, so it uses the FIFO (PIO) path, which
 * is this file's choice, not a copy of the stock one, and is unverified on this controller.
 * Every wait is bounded by MTK_I2C_TIMEOUT_US.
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
#define MTK_I2C_DATA            0x00U           /* DATA_PORT: a byte written is sent, a byte read is received */
#define MTK_I2C_INTR_MASK       0x08U
#define MTK_I2C_INTR_STAT       0x0cU           /* written 1s clear it */
#define MTK_I2C_CONTROL         0x10U
#define MTK_I2C_TRANSFER_LEN    0x14U           /* the write part's bytes (WRRD) */
#define MTK_I2C_TRANSAC_LEN     0x18U           /* messages in the transaction: 2 for WRRD */
#define MTK_I2C_START           0x24U           /* TRANSAC_START (bit 0) starts it */
#define MTK_I2C_FIFO_ADDR_CLR   0x38U           /* written 1 empties the FIFO before a transfer */
#define MTK_I2C_TRANSFER_LEN_AUX 0x44U          /* the read part's bytes (WRRD) */
#define MTK_I2C_SLAVE_ADDR1     0x94U           /* the 7-bit address << 1, | 1 for a read (MT6991) */
#define MTK_I2C_FIFO_STAT       0xf4U
#define MTK_I2C_DIR_CHANGE      (1U << 4)       /* CONTROL: the write-then-read direction change */
#define MTK_I2C_RS              (1U << 1)       /* CONTROL: repeated start */
#define MTK_I2C_DMA_EN          (1U << 2)       /* CONTROL: DMA, off: the bytes go through DATA_PORT */
#define MTK_I2C_INTR_DONE       (1U << 0)       /* TRANSAC_COMP */
#define MTK_I2C_INTR_ACKERR     (1U << 1)       /* ACKERR */
#define MTK_I2C_INTR_NACKERR    (1U << 2)       /* HS_NACKERR */
#define MTK_I2C_INTR_ARB_LOST   (1U << 3)
#define MTK_I2C_INTR_BITS       0x0fU           /* the four bits the transfer enables and clears */
#define MTK_I2C_FIFO_MAX        8U              /* bytes a transfer may carry, the FIFO's depth */
#define MTK_I2C_TIMEOUT_US      5000U           /* 400 kHz: a one-byte transfer takes ~0.1 ms */
#define MTK_I2C_POLLS_MAX       50000U

static vm_offset_t mtk_i2c_base;                /* 0 until hakios_mtk_i2c_init() has mapped the block */

#define I2C_REG(off) (mtk_i2c_base + (off))

/*
 * Waits until the transaction ends (TRANSAC_COMP), or a NACK or arbitration loss: 0, EIO for a NACK or lost
 * arbitration, or ETIMEDOUT. The status bits are polled raw; the interrupt is not used.
 */
static int
mtk_i2c_wait(void)
{
	uint64_t start = mach_absolute_time(), interval;
	uint32_t polls = 0, status;
	int err = ETIMEDOUT;

	nanoseconds_to_absolutetime(MTK_I2C_TIMEOUT_US * (uint64_t)NSEC_PER_USEC, &interval);
	do {
		status = rd(I2C_REG(MTK_I2C_INTR_STAT));
		if ((status & MTK_I2C_INTR_DONE) != 0) {
			err = 0;
			break;
		}
		if ((status & (MTK_I2C_INTR_ACKERR | MTK_I2C_INTR_NACKERR | MTK_I2C_INTR_ARB_LOST)) != 0) {
			err = EIO;
			break;
		}
	} while (++polls < MTK_I2C_POLLS_MAX && mach_absolute_time() - start < interval);
	wr(I2C_REG(MTK_I2C_INTR_STAT), MTK_I2C_INTR_BITS);
	return err;
}

/*
 * One write-then-read transaction (WRRD): the 1-byte register address goes out, a repeated start follows,
 * then count bytes are read into in. The sequence is the stock mtk_i2c_do_transfer() for a WRRD on MT6991
 * (see the header for the file:line of each step); the order is kept.
 */
static int
mtk_i2c_wrrd(uint8_t addr7, uint8_t reg, uint8_t *in, uint32_t count)
{
	uint32_t control;
	int err;

	/* CONTROL: no DMA, DIR_CHANGE and RS set for the WRRD (RMW: the other bits are LK's) */
	control = rd(I2C_REG(MTK_I2C_CONTROL));
	control &= ~(MTK_I2C_DIR_CHANGE | MTK_I2C_RS | MTK_I2C_DMA_EN);
	control |= MTK_I2C_DIR_CHANGE | MTK_I2C_RS;
	wr(I2C_REG(MTK_I2C_CONTROL), control);

	/* interrupts: clear the old status, then enable the four bits this transaction completes with */
	wr(I2C_REG(MTK_I2C_INTR_STAT), MTK_I2C_INTR_BITS);
	wr(I2C_REG(MTK_I2C_FIFO_ADDR_CLR), 1);
	wr(I2C_REG(MTK_I2C_INTR_MASK), MTK_I2C_INTR_BITS);

	/* lengths: the write part is 1 byte, the read part count, the transaction two messages */
	wr(I2C_REG(MTK_I2C_TRANSFER_LEN), 1);
	wr(I2C_REG(MTK_I2C_TRANSFER_LEN_AUX), count);
	wr(I2C_REG(MTK_I2C_TRANSAC_LEN), 2);
	wr(I2C_REG(MTK_I2C_SLAVE_ADDR1), (uint32_t)addr7 << 1);	/* the write address (bit 0 clear) */

	/* the write payload goes into the FIFO before START */
	wr(I2C_REG(MTK_I2C_DATA), reg);

	wr(I2C_REG(MTK_I2C_START), 1);	/* TRANSAC_START */
	err = mtk_i2c_wait();
	/* the mask is cleared after the wait, as the stock driver does (its ~mask write) */
	wr(I2C_REG(MTK_I2C_INTR_MASK), 0xfff0U);
	if (err == 0) {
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
	err = mtk_i2c_wrrd(addr7, reg, buf, len);
	if (err != 0) {
		/* the registers as the failed transaction left them: what the next log line needs */
		hakios_say("i2c: read of %#x reg %#x failed (errno %d): intr %#x fifo %#x control %#x len %#x aux %#x transac %#x\n",
		    addr7, reg, err, rd(I2C_REG(MTK_I2C_INTR_STAT)), rd(I2C_REG(MTK_I2C_FIFO_STAT)),
		    rd(I2C_REG(MTK_I2C_CONTROL)), rd(I2C_REG(MTK_I2C_TRANSFER_LEN)),
		    rd(I2C_REG(MTK_I2C_TRANSFER_LEN_AUX)), rd(I2C_REG(MTK_I2C_TRANSAC_LEN)));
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
	    rd(I2C_REG(MTK_I2C_SLAVE_ADDR1)));
	if (rd(I2C_REG(MTK_I2C_CONTROL)) == 0xffffffffU) {
		hakios_say("i2c: registers read 0xffffffff: the controller is off, no read will be made\n");
		mtk_i2c_base = 0;
	}
}
