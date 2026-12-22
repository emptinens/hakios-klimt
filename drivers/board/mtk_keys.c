/*
 * The keys of the MT6991 phone (klimt) -- power, volume up, volume down -- as button records for /dev/hakios-touch
 * (sys/board/input.h), as buttons.c makes them of a Qualcomm phone's. Nothing is written, neither to the PMIC nor to the
 * pin's configuration.
 *
 *   power        PWRKEY of the MT6363 (slave 4 of the SPMI bus): its debounced level, TOPSTATUS 0x1e bit 1
 *   volume down  HOMEKEY of the same: bit 3
 *   volume up    GPIO 60 of the SoC (gpio-keys of phone.dts: its label says volume down, its code is KEY_VOLUMEUP)
 * All three read 0 while they are pressed. The register and the bits' places are those of mt6363_regs in the stock
 * mtk-pmic-keys.ko (0x1e with 1 and 3), the bits being the same two that Linux has for the MT6358 (0x2 and 0x8).
 *
 * A thread looks every 16 ms; two looks in a row that agree are a change. A key that has not been seen released is not
 * believed: an input that is not what it was taken for must not be a key held for the whole run. Boot-arg keys=0: off.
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

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern int hakios_pmif_read(uint8_t sid, uint16_t addr, uint8_t *buf, unsigned len);    /* mtk_pmif.c */

#define PMIC_SLAVE              4U
#define PMIC_TOPSTATUS          0x1eU
#define PMIC_PWRKEY             0x02U
#define PMIC_HOMEKEY            0x08U
#define PIO_PA                  0x1002d000U
#define PIO_SIZE                0x1000U
#define VOLUME_UP_PIN           60U
#define PIO_DIN(pin)            (0x200U + (pin) / 32U * 0x10U)

#define LOOK_MS                 16
#define UNREAD_LOOKS            (1000 / LOOK_MS)        /* a second without a read: held keys are let go */
#define CHANGES_SAID            60U

static struct key {
	const char *    name;
	uint32_t        record;
	bool            live;           /* it has been seen released */
	bool            last;           /* the look before this one */
	bool            down;           /* as posted */
} power = { .name = "power", .record = HAKIOS_BUTTON_LOCK, .last = true },
    volume_up = { .name = "volume up", .record = HAKIOS_BUTTON_VOLUME_UP, .last = true },
    volume_down = { .name = "volume down", .record = HAKIOS_BUTTON_VOLUME_DOWN, .last = true };

/* GPIO 40 low for half a second is phone.dts' mrdump_ext_rst: the watchdog block resets the phone for a crash dump. A run ended so
 * after 55 s with no key pressed (fetch98); the shim has that line masked, and what it does is said here. */
#define DUMP_PIN                40U

static vm_offset_t pio;
static uint32_t changes_said;

static void
key_post(struct key *k, bool down)
{
	k->down = down;
	if (changes_said < CHANGES_SAID) {
		changes_said++;
		hakios_say("keys: %s %s\n", k->name, down ? "pressed" : "released");
	}
	hakios_touch_post(down ? HAKIOS_BUTTON_DOWN : HAKIOS_BUTTON_UP, k->record, 0, 0);
}

static void
key_look(struct key *k, bool pressed)
{
	const bool steady = pressed == k->last;

	k->last = pressed;
	if (!steady || (!k->live && pressed)) {
		return;
	}
	if (!k->live) {
		k->live = true;
		hakios_say("keys: %s is released now: believed from here on\n", k->name);
	} else if (pressed != k->down) {
		key_post(k, pressed);
	}
}

static void
keys_thread(void *unused, wait_result_t result)
{
	unsigned unread = 0, dump_said = 0;
	bool dump_low = false;

	(void)unused;
	(void)result;
	for (;;) {
		uint8_t status = 0;

		if (hakios_pmif_read(PMIC_SLAVE, PMIC_TOPSTATUS, &status, 1U) == 0) {
			unread = 0;
			key_look(&power, (status & PMIC_PWRKEY) == 0);
			key_look(&volume_down, (status & PMIC_HOMEKEY) == 0);
		} else if (++unread == UNREAD_LOOKS) {
			hakios_say("keys: the PMIC has not been read for a second\n");
			if (power.down) {
				key_post(&power, false);
			}
			if (volume_down.down) {
				key_post(&volume_down, false);
			}
		}
		if (((rd(pio + PIO_DIN(DUMP_PIN)) & (1U << (DUMP_PIN % 32U))) == 0) != dump_low) {
			dump_low = !dump_low;
			if (dump_said++ < 20) {
				hakios_say("keys: the crash-dump line (GPIO 40) is %s\n", dump_low ? "LOW: the phone would reset in 0.5 s" : "high");
			}
		}
		key_look(&volume_up, (rd(pio + PIO_DIN(VOLUME_UP_PIN)) & (1U << (VOLUME_UP_PIN % 32U))) == 0);
		delay_for_interval(LOOK_MS, NSEC_PER_MSEC);
	}
}

/* Started from drivers.c, after hakios_pmif_init(). */
void hakios_mtk_keys_init(void);
void
hakios_mtk_keys_init(void)
{
	uint32_t enabled = 1;
	uint8_t status = 0;
	thread_t thread;
	int err;

	if (!hakios_board_has(HAKIOS_HAS_GPU_MALI)) {
		return;
	}
	if (PE_parse_boot_argn("keys", &enabled, sizeof(enabled)) && enabled == 0) {
		hakios_say("keys: off (keys=0)\n");
		return;
	}
	err = hakios_pmif_read(PMIC_SLAVE, PMIC_TOPSTATUS, &status, 1U);
	pio = ml_io_map((vm_offset_t)PIO_PA, PIO_SIZE);
	if (pio == 0) {
		hakios_say("keys: the pins are not mapped: no keys\n");
		return;
	}
	hakios_say("keys: PMIC status %#x (errno %d), pins %#x\n", status, err, rd(pio + PIO_DIN(VOLUME_UP_PIN)));
	if (kernel_thread_start(keys_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
