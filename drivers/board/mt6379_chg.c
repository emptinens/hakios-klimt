/*
 * The charger of the MT6379 PMIC (klimt): its registers, read every 10 s over the SPMI bus (slave 0xe,
 * mt6379@e in phone.dts), and never written. Its status is not decoded yet: the register map of the
 * MT6379 charger is not known here, so what is logged is the raw bytes of the first 32 registers of the
 * charger's peripheral, to be matched by hand against Android's power_supply readings (plug, unplug,
 * charge) before any field is named.
 *
 * At start one line says which peripherals of slave 0xe the arbiter's channel table has. Then one line
 * every 10 s, "charger: periph 0x.. regs 0x00..0x1f: ..." (19 at most, so 20 lines with the first).
 * Boot-arg charger=0 keeps it off. The bus is taken through hakios_spmi_lock() like the RTC's.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/systm.h>

#include "kernel.h"
#include "board.h"
#include "log.h"
#include "mmio.h"
#include "spmi.h"
#include "time.h"

#define CHG_SLAVE               0x0eU           /* mt6379@e: reg <0x0e 0x00> */
#define CHG_DUMP_BYTES          32U             /* registers 0x00..0x1f of the peripheral */
#define CHG_PERIOD_MS           10000U
#define CHG_TICKS               19U             /* with the first line: 20 lines in all */

static struct hakios_spmi arb;
static uint32_t first_channel;
static uint32_t first_periph;

/* one read of the peripheral's registers 0x00..0x1f into bytes; NULL, or what went wrong */
static const char *
dump_registers(uint8_t bytes[CHG_DUMP_BYTES])
{
	const char *problem = NULL;

	for (uint32_t off = 0; off < CHG_DUMP_BYTES && problem == NULL; off += 8U) {
		hakios_spmi_lock();
		problem = hakios_spmi_read(hakios_spmi_observer(&arb, first_channel), (uint8_t)off, bytes + off, 8U);
		hakios_spmi_unlock();
	}
	return problem;
}

static void
charger_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint8_t bytes[CHG_DUMP_BYTES];
	char line[CHG_DUMP_BYTES * 3U + 1U];

	for (unsigned tick = 0; tick < CHG_TICKS; tick++) {
		const char *problem;
		unsigned len = 0;

		sleep_ms(CHG_PERIOD_MS);
		problem = dump_registers(bytes);
		if (problem != NULL) {
			hakios_say("charger: periph %#x: %s\n", first_periph, problem);
			continue;
		}
		for (unsigned i = 0; i < CHG_DUMP_BYTES; i++) {
			len += (unsigned)snprintf(line + len, sizeof(line) - len, "%02x%s", bytes[i], i + 1U < CHG_DUMP_BYTES ? " " : "");
		}
		hakios_say("charger: periph %#x regs 0x00..0x1f: %s\n", first_periph, line);
	}
	thread_terminate(current_thread());
}

/* Started from the driver list: klimt only (the MediaTek GPU's board); boot-arg charger=0 keeps it off */
void hakios_mt6379_chg_init(void);
void
hakios_mt6379_chg_init(void)
{
	thread_t thread;
	uint32_t enabled = 1, found = 0;

	if (!hakios_board_has(HAKIOS_HAS_GPU_MALI)) {
		return;
	}
	if (PE_parse_boot_argn("charger", &enabled, sizeof(enabled)) && enabled == 0) {
		hakios_say("charger: off (charger=0)\n");
		return;
	}
	if (!hakios_spmi_map(&arb)) {
		hakios_say("charger: no PMIC arbiter this driver knows (spmi { } of the SoC file): MT6379 not read\n");
		return;
	}
	for (uint32_t n = 0; n < arb.channels; n++) {
		uint32_t id = SPMI_ID_OF(hakios_spmi_channel_map(&arb, n));

		if ((id >> 8) != CHG_SLAVE) {
			continue;
		}
		if (found == 0) {
			first_channel = n;
			first_periph = id & 0xffU;
		}
		found++;
	}
	if (found == 0) {
		hakios_say("charger: no channel of the arbiter is on slave %#x: MT6379 not read\n", CHG_SLAVE);
		return;
	}
	hakios_say("charger: %u channel(s) on slave %#x; first peripheral %#x (channel %u), dumped every %u s\n", found,
	    CHG_SLAVE, first_periph, first_channel, CHG_PERIOD_MS / 1000U);
	if (kernel_thread_start(charger_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
