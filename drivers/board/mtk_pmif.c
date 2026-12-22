/*
 * The PMIF of the MediaTek MT6991 (klimt): the SPMI master the PMICs sit on. hakios_pmif_read() reads a
 * slave's registers through one of the PMIF's software interfaces (SWINF); the drivers of the PMICs
 * (mt6379_chg.c, mtk_keys.c) call it. hakios_pmif_write8() writes one, for the USB repeater (mtu3.c). Klimt only (HAKIOS_HAS_GPU_MALI, as the charger's);
 * the block is mapped once at start by hakios_pmif_init(), from the driver list.
 *
 * Where the registers are, from the stock module spmi-mtk-pmif.ko (kernel 6.6, Linux's
 * spmi-mtk-pmif.c) and phone.dts spmi { } ("pmif" at 0x1c01a000, size 0x8ff):
 *  - The match data of mediatek,mt6991-spmi is the arbiter struct at .data 0xaa0 (the .rela.rodata
 *    entry at .rodata 0xbd0 points there). The register table mt6xxx_regs (.rodata 0xdb8, 53 words)
 *    gives the offsets, indexed by the driver's enum (the struct's field +0x18 points at it; verified
 *    by its relocation). Entries 28..32 hold channel 0's values and 5n+28..5n+32 channel n's: values
 *    0x828, 0x804, 0x814, 0x800, 0x824 for channel 0, and channel 1 is 0x40 further (ACC 0x840). The
 *    names are assumed in enum order STA, WDATA, RDATA, ACC, VLD_CLR; the values are the table's.
 *    Relative to a channel's base: ACC +0x00, WDATA +0x04, RDATA +0x14, VLD_CLR +0x24, STA +0x28.
 *  - The AP's channel is NOT verified. The mt6991 arbiter struct has 0x54 = 2 and 0x58 = 1; the field
 *    names are not in the module's strings. PMIF_AP_SWINF below is 2 on that guess. The init line
 *    prints the status of channels 0..3 (reads only) so the next boot shows which one is idle.
 *  - Status: the probe tests STA bits [3:1] == 0 for idle (tst #0xe, read path). The state 6 (read
 *    data valid) is from memory of Linux's WFVLDCLR, not checked here.
 *  - ACC top bits: the read path ORs 0xc0000000 into the command word (bits [31:30] = 0b11), the
 *    write bit 29 stays clear. The byte count and the opcode bits are not verified.
 *
 * One read: wait for idle, write ACC = PMIF_CMD_READ | sid << 24 | (bytes - 1) << 16 | addr, wait for
 * state 6, take the 32-bit RDATA word, write 1 to VLD_CLR, wait for idle. At most 4 bytes come per
 * transfer (one RDATA word); longer reads are split. A write is the same with WDATA filled first and
 * bit 29 of ACC set (the form the touch driver has used since the first boots, goodix_mtk.c), and is over
 * when the channel is idle again.
 *
 * The bus is one master: hakios_spmi_lock() (the lock every SPMI driver takes) is held for each read.
 * Each wait is bounded by a poll count and by PMIF_TIMEOUT_US; a timed-out read returns ETIMEDOUT.
 */
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>            /* hakios_spmi_lock(): one transfer at a time with the other drivers of PMICs */
#include <sys/errno.h>
#include <sys/systm.h>

#include "kernel.h"
#include "board.h"
#include "log.h"
#include "mmio.h"
#include "spmi.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

#define PMIF_PA                0x1c01a000U     /* reg "pmif" of phone.dts spmi { } (klimt) */
#define PMIF_SIZE               0x900U          /* 0x8ff, rounded up */
#define PMIF_AP_SWINF           2U              /* the AP's channel: a guess, see the header */
#define PMIF_SWINF_BASE         0x800U          /* channel 0 */
#define PMIF_SWINF_STRIDE       0x40U           /* the next channel */
#define PMIF_ACC                0x00U           /* offsets within a channel */
#define PMIF_WDATA              0x04U
#define PMIF_RDATA              0x14U
#define PMIF_VLD_CLR            0x24U
#define PMIF_STA                0x28U
#define PMIF_STA_STATE          0xeU            /* STA [3:1]: the channel's state */
#define PMIF_STATE_IDLE         0x0U
#define PMIF_STATE_VALID        0xcU            /* state 6: read data valid (from memory) */
#define PMIF_CMD_READ           0xc0000000U     /* ACC [31:30] = 0b11 as the read path ORs; bit 29 (write) clear */
#define PMIF_CMD_WRITE          0xe0000000U     /* ... and with the write bit */
#define PMIF_CHUNK              4U              /* bytes per transfer: one 32-bit RDATA word */
#define PMIF_BYTES_MAX          16U
#define PMIF_SLAVES             16U             /* slave IDs 0..15 */
#define PMIF_TIMEOUT_US         2000U           /* a transfer takes some tens of microseconds */
#define PMIF_POLLS_MAX          20000U          /* and no more polls than this, whatever the clock says */
#define PMIF_CHANNELS_SHOWN     4U              /* the init line prints these channels' status */

static vm_offset_t pmif_base;                   /* 0 until hakios_pmif_init() has mapped the block */

#define CHANNEL(n, off) (pmif_base + PMIF_SWINF_BASE + PMIF_SWINF_STRIDE * (n) + (off))

/* wait until channel's state is want: 0, or ETIMEDOUT; the bus lock is held by the caller */
static int
pmif_wait_state(uint32_t channel, uint32_t want)
{
	uint64_t start = mach_absolute_time(), interval;
	uint32_t polls = 0;

	nanoseconds_to_absolutetime(PMIF_TIMEOUT_US * (uint64_t)NSEC_PER_USEC, &interval);
	do {
		if (((rd(CHANNEL(channel, PMIF_STA)) & PMIF_STA_STATE)) == want) {
			return 0;
		}
	} while (++polls < PMIF_POLLS_MAX && mach_absolute_time() - start < interval);
	return ETIMEDOUT;
}

/* one transfer of count (1..4) bytes from register addr of slave sid; the bus lock is held by the caller */
static int
pmif_read_chunk(uint8_t sid, uint16_t addr, uint8_t *bytes, uint32_t count)
{
	uint32_t data;
	int err;

	err = pmif_wait_state(PMIF_AP_SWINF, PMIF_STATE_IDLE);
	if (err != 0) {
		return err;
	}
	wr(CHANNEL(PMIF_AP_SWINF, PMIF_ACC), PMIF_CMD_READ | (uint32_t)sid << 24 | (count - 1) << 16 | addr);
	err = pmif_wait_state(PMIF_AP_SWINF, PMIF_STATE_VALID);
	if (err != 0) {
		return err;
	}
	data = rd(CHANNEL(PMIF_AP_SWINF, PMIF_RDATA));
	wr(CHANNEL(PMIF_AP_SWINF, PMIF_VLD_CLR), 1);
	for (uint32_t i = 0; i < count; i++) {
		bytes[i] = (uint8_t)(data >> (8 * i));  /* the first byte in the lowest bits */
	}
	return pmif_wait_state(PMIF_AP_SWINF, PMIF_STATE_IDLE);
}

/*
 * Reads len bytes (1..16) of slave sid's registers, from register addr on, into buf. Returns 0, or
 * EINVAL for a bad slave or length, ENXIO if the block was not mapped, or ETIMEDOUT.
 */
int
hakios_pmif_read(uint8_t sid, uint16_t addr, uint8_t *buf, unsigned len)
{
	int err = 0;

	if (sid >= PMIF_SLAVES || len == 0 || len > PMIF_BYTES_MAX) {
		return EINVAL;
	}
	hakios_spmi_lock();
	if (pmif_base == 0) {
		err = ENXIO;
	}
	for (unsigned done = 0; done < len && err == 0; done += PMIF_CHUNK) {
		uint32_t count = len - done < PMIF_CHUNK ? len - done : PMIF_CHUNK;

		err = pmif_read_chunk(sid, (uint16_t)(addr + done), buf + done, count);
	}
	hakios_spmi_unlock();
	return err;
}

/* Writes one byte to register addr of slave sid. Returns 0, or EINVAL, ENXIO or ETIMEDOUT as above. */
int hakios_pmif_write8(uint8_t sid, uint16_t addr, uint8_t value);
int
hakios_pmif_write8(uint8_t sid, uint16_t addr, uint8_t value)
{
	int err;

	if (sid >= PMIF_SLAVES) {
		return EINVAL;
	}
	hakios_spmi_lock();
	err = pmif_base == 0 ? ENXIO : pmif_wait_state(PMIF_AP_SWINF, PMIF_STATE_IDLE);
	if (err == 0) {
		wr(CHANNEL(PMIF_AP_SWINF, PMIF_WDATA), value);
		wr(CHANNEL(PMIF_AP_SWINF, PMIF_ACC), PMIF_CMD_WRITE | (uint32_t)sid << 24 | addr);
		err = pmif_wait_state(PMIF_AP_SWINF, PMIF_STATE_IDLE);
	}
	hakios_spmi_unlock();
	return err;
}

/* Started from drivers.c, before the PMIC drivers: klimt only; maps the block and prints the channels' status */
void hakios_pmif_init(void);
void
hakios_pmif_init(void)
{
	vm_offset_t base;

	if (!hakios_board_has(HAKIOS_HAS_GPU_MALI)) {
		return;
	}
	base = ml_io_map((vm_offset_t)PMIF_PA, PMIF_SIZE);
	if (base == 0) {
		hakios_say("pmif: %#x not mapped: no PMIC bus\n", PMIF_PA);
		return;
	}
	hakios_spmi_lock();
	pmif_base = base;
	for (uint32_t n = 0; n < PMIF_CHANNELS_SHOWN; n++) {
		hakios_say("pmif: channel %u: acc %#x sta %#x (idle is state 0)\n", n,
		    rd(CHANNEL(n, PMIF_ACC)), rd(CHANNEL(n, PMIF_STA)));
	}
	hakios_spmi_unlock();
	hakios_say("pmif: %#x mapped; reads use channel %u\n", PMIF_PA, PMIF_AP_SWINF);
}
