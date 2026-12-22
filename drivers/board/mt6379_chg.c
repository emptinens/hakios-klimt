/*
 * The charger of the MT6379 PMIC (klimt): the state the battery reports (battery.c), read over the MT6991's PMIF
 * (mtk_pmif.c, slave 0xe, mt6379@e in phone.dts), and never written. Three registers, from the field table of the
 * stock mt6379-chg.ko (vendor_boot ramdisk; a 40-byte record per field: register, lsb, msb, ...):
 *  - IC_STAT 0x121 [3:0] (F_IC_STAT, field 61; the driver's mt6379_get_charge_ic_stat() reads it). Value 4 is
 *    "fast charging" in Android's driver; the other values are not decoded here.
 *  - 0x070 [0] (F_ST_PWR_RDY): power is there. The plug: the stock driver's mt6379_charger_check_pwr_rdy() reads it.
 *  - PORT_STAT 0x601 [3:0] (F_PORT_STAT, field 78): the kind of port last found. It keeps its value when the cable goes
 *    (taken for the plug before: iOS charged for ever), so it is only logged.
 * Boot-arg charger=0 keeps the reads off. Nothing here writes a register.
 */
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>

#include "kernel.h"
#include "board.h"
#include "log.h"

#define CHG_SLAVE               0x0eU           /* mt6379@e: reg <0x0e 0x00> */
#define CHG_IC_STAT_REG         0x121U          /* [3:0] */
#define CHG_PWR_RDY_REG         0x070U          /* [0] */
#define CHG_PORT_STAT_REG       0x601U          /* [3:0] */
#define CHG_IC_STAT_MASK        0x0fU

/* the PMIF's read (mtk_pmif.c): bytes 1..16 of slave sid's registers from addr; 0, or an errno */
extern int hakios_pmif_read(uint8_t sid, uint16_t addr, uint8_t *buf, unsigned len);

/*
 * Reads the charger's state: ic_stat (IC_STAT) and plug (1 when power is there). Returns 0, or the errno
 * of the failed read (the outputs are then not set). The battery (battery.c) calls it every second.
 */
int
hakios_mt6379_status(uint8_t *ic_stat, int *plug)
{
	static unsigned said = ~0U;
	uint8_t ic = 0, port = 0, power = 0;
	unsigned now;
	int err;

	err = hakios_pmif_read(CHG_SLAVE, CHG_IC_STAT_REG, &ic, 1U);
	if (err == 0) {
		err = hakios_pmif_read(CHG_SLAVE, CHG_PORT_STAT_REG, &port, 1U);
	}
	if (err == 0) {
		err = hakios_pmif_read(CHG_SLAVE, CHG_PWR_RDY_REG, &power, 1U);
	}
	if (err != 0) {
		return err;
	}
	now = (unsigned)power << 16 | (unsigned)port << 8 | ic;
	if (now != said) {
		said = now;
		hakios_say("charger: pwr_rdy %#x port_stat %#x ic_stat %#x\n", power, port, ic);
	}
	*ic_stat = ic & CHG_IC_STAT_MASK;
	*plug = (power & 1U) != 0;
	return 0;
}

/* Started from the driver list: klimt only; boot-arg charger=0 keeps the reads off. Says what the first read gave. */
void hakios_mt6379_chg_init(void);
void
hakios_mt6379_chg_init(void)
{
	uint32_t enabled = 1;
	uint8_t ic_stat = 0;
	int plug = 0, err;

	if (!hakios_board_has(HAKIOS_HAS_GPU_MALI)) {
		return;
	}
	if (PE_parse_boot_argn("charger", &enabled, sizeof(enabled)) && enabled == 0) {
		hakios_say("charger: off (charger=0)\n");
		return;
	}
	err = hakios_mt6379_status(&ic_stat, &plug);
	if (err != 0) {
		hakios_say("charger: slave %#x status not read (errno %d): the battery has no charger state\n", CHG_SLAVE, err);
		return;
	}
	hakios_say("charger: slave %#x ic_stat %#x plug %d\n", CHG_SLAVE, ic_stat, plug);
}
