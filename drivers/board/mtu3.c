/*
 * USB to a computer (klimt, MT6991): the phone as a USB Ethernet adapter, so that a computer can open an SSH session to
 * the running iOS over the cable it was flashed with. The controller is MediaTek's MTU3 in device mode, at high speed;
 * the computer sees a CDC-ECM device (Linux: cdc_ether, no driver to install) and this side is en2 (net.c).
 *
 * What is where, and where it is known from:
 *  - the controller: MAC 0x16701000, IPPC 0x16703e00. The registers' and bits' names are Linux's (drivers/usb/mtu3); the
 *    order they are written in is that of the stock mtu3.ko (switch_port_to_on, mtu3_device_enable, mtu3_start).
 *  - the USB2 PHY 0x16730000 (stock phy-mtk-xsphy.ko: u2_phy_instance_init, _power_on, _set_mode).
 *  - this SoC's USB2 is "eUSB2" (1.2 V); a repeater inside the MT6379 PMIC (SPMI slave 0xe, 0xd00) turns it into D+/D-
 *    (stock phy-mtk-mt6379-eusb2-repeater.ko: eusb2_repeater_power_on, the branch for a chip whose low revision
 *    nibble is above 2, and _set_mode for a device).
 * The boot loader hands over with the controller's power and clocks on, but with the repeater off (0xd00 reads 0x04: its
 * enable, bit 0, is clear) and SOFT_CONN clear: nothing the controller does reaches the cable until both are done here.
 *
 * No interrupt and no DMA: a thread looks at the registers and moves the packets through the endpoints' FIFOs. That is
 * a few MB/s, which is what a shell and a copied file need, and it leaves the caches and the IOMMU out of it.
 *
 * The computer needs no setting up: this side answers its DHCP itself (USB_HOST_IP), even before iOS has done anything.
 * iOS's own address (USB_PHONE_IP on en2) is set by /hakios/bin/net_test usb.
 *
 * Boot-arg usbdev=N: 0 off; 1 (the default) on; usbdev_s=N: started N seconds after the drivers (30).
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/board/net.h>
#include <sys/kpi_mbuf.h>
#include <sys/systm.h>

#include "kernel.h"
#include "board.h"
#include "log.h"
#define HAKIOS_MMIO_SYNC
#include "mmio.h"
#include "mtu3_proto.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern int hakios_pmif_read(uint8_t sid, uint16_t addr, uint8_t *buf, unsigned len);    /* mtk_pmif.c */
extern int hakios_pmif_write8(uint8_t sid, uint16_t addr, uint8_t value);

/* ---- registers ------------------------------------------------------------------------------------ */

#define SSUSB_PA                0x16700000U     /* xHCI, the MAC (+0x1000) and the IPPC (+0x3e00): one 16 KB page */
#define SSUSB_SIZE              0x4000U
#define PHY_PA                  0x16730000U
#define PHY_SIZE                0x400U
#define AO_PA                   0x16790000U     /* usbcfg_ao: +0 resets */
#define SPM_PA                  0x1c004000U
#define SPM_USB_PWR             0xe1cU          /* ssusb-p0: on when bits 31, 30 and 0 are */
#define SPM_PHY_PWR             0xe18U          /* ssusb-dp-phy-p0 */
#define PWR_IS_ON               0xc0000001U
#define VLP_CK_PA               0x1c016000U
#define VLP_CK_USB              0x90U           /* bit 15: sys_ck is off; +8 clears */
#define CK_PA                   0x10000000U
#define CK_USB_FRMCNT           0xb0U           /* bit 31: frmcnt_ck is off; +8 clears */

#define MAC(off)                (ssusb + 0x1000U + (off))
#define IPPC(off)               (ssusb + 0x3e00U + (off))

#define LV1IECR                 0x000cU
#define LV1IESR                 0x0008U
#define EPISR                   0x0080U
#define EPIESR                  0x0088U
#define EPIECR                  0x008cU
#define   EP0ISR                0x00000001U
#define   SETUPENDISR           0x00010000U
#define EP0CSR                  0x0100U
#define   EP0_SENDSTALL         0x02000000U
#define   EP0_FIFOFULL          0x00800000U
#define   EP0_SENTSTALL         0x00400000U
#define   EP0_DPHTX             0x00100000U
#define   EP0_DATAEND           0x00080000U
#define   EP0_TXPKTRDY          0x00040000U
#define   EP0_SETUPPKTRDY       0x00020000U
#define   EP0_RXPKTRDY          0x00010000U
#define   EP0_KEEP              (~(EP0_RXPKTRDY | EP0_SETUPPKTRDY | EP0_SENTSTALL))   /* the others are write-1-to-clear */
#define RXCOUNT0                0x0108U
#define TXCSR0                  0x0110U         /* endpoint 1 */
#define TXCSR1                  0x0114U
#define TXCSR2                  0x0118U
#define   TX_FIFOFULL           0x02000000U
#define   TX_SENTSTALL          0x00400000U
#define   TX_SENDSTALL          0x00200000U
#define   TX_FLUSHFIFO          0x00100000U
#define   TX_TXPKTRDY           0x00010000U
#define RXCSR0                  0x0210U
#define RXCSR1                  0x0214U
#define RXCSR2                  0x0218U
#define RXCSR3                  0x021cU         /* [26:16]: the bytes of the packet that waits */
#define   RX_SENTSTALL          0x00400000U
#define   RX_SENDSTALL          0x00200000U
#define   RX_RXPKTRDY           0x00010000U
#define FIFO(ep)                (0x0300U + 0x10U * (ep))
#define QISAR0                  0x0700U
#define DEVICE_CONF             0x0800U         /* [30:24] the address, [2:0] the speed (1 full, 3 high) */
#define EP_RST                  0x0804U
#define   EP1_RST               0x00020002U
#define LINK_INTR_ENABLE        0x0850U
#define LINK_INTR               0x0854U         /* bit 0: the speed changed (a bus reset is over) */
#define CAP_TXFFSZ              0x0c08U
#define CAP_RXFFSZ              0x0c0cU
#define CAP_EPINFO              0x0c10U
#define MISC_CTRL               0x0c84U         /* bits 1:0: VBUS is there, by force */
#define USB3_CONFIG             0x141cU
#define POWER_MANAGEMENT        0x2404U
#define   LPM_STALLS            0x00006000U
#define   LPM_HRWE              0x00000400U
#define   SOFT_CONN             0x00000040U
#define   HS_ENABLE             0x00000020U
#define   SUSPENDM_ENABLE       0x00000001U
#define USB2_INTR_ENABLE        0x2418U
#define USB2_INTR               0x241cU
#define   RESET_INTR            0x00000004U
#define   RESUME_INTR           0x00000002U
#define   SUSPEND_INTR          0x00000001U
#define LINK_RESET_INFO         0x2424U
#define FRAME_NUM               0x243cU
#define LPM_PARAMETER           0x2444U
#define OPSTATE                 0x2460U

#define IP_PW_CTRL0             0x00U
#define IP_PW_CTRL2             0x08U
#define IP_PW_STS1              0x10U
#define   IP_CLOCKS_OK          0x00000501U
#define IP_PW_STS2              0x14U
#define IP_DEV_CAP              0x28U
#define U3_CTRL                 0x30U
#define U2_CTRL                 0x50U
#define SYS_CK_CTRL             0x9cU           /* bit 3: the UTMI bus is 16 bits wide */
#define IP_TRUNK_VERS           0xa4U

#define REPEATER_SLAVE          0x0eU
#define REPEATER                0xd00U

#define EP_MAX                  512U            /* a bulk packet at high speed */
#define EP0_MAX                 64U

/* ---- state ---------------------------------------------------------------------------------------- */

static vm_offset_t ssusb, phy, ao, spm, vlp, ck;
static lck_grp_t usb_grp;
static lck_mtx_t tx_lock;                       /* the IN endpoint's FIFO: frames of the stack, and DHCP's answers */
static bool configured, attached;               /* the computer has chosen the Ethernet interface; en2 exists */
static uint8_t configuration, alternate;
static uint32_t lines;                          /* said about single events: LINES_MAX at most */
static struct {
	uint32_t resets, setups, stalls, suspends, tx_timeouts, dhcp;
	uint64_t in, out, in_bytes, out_bytes;
} count;

#define LINES_MAX               120U
#define event(...)              do { if (lines < LINES_MAX) { lines++; hakios_say("usb: " __VA_ARGS__); } } while (0)

static uint8_t tx_frame[HAKIOS_NET_FRAME_MAX + 2] __attribute__((aligned(4)));
static uint8_t rx_frame[2048] __attribute__((aligned(4)));
static size_t rx_length;                        /* of the frame that is arriving */

static inline void
set_bits(vm_offset_t reg, uint32_t clear, uint32_t set)
{
	wr(reg, (rd(reg) & ~clear) | set);
}

static bool
wait_bits(vm_offset_t reg, uint32_t mask, uint32_t want, unsigned us)
{
	for (unsigned i = 0; i <= us; i += 2) {
		if ((rd(reg) & mask) == want) {
			return true;
		}
		delay(2);
	}
	return false;
}

/* ---- the way out of the phone: the repeater and the PHY --------------------------------------------- */

static unsigned repeater_errors;

static uint8_t
pmic(uint16_t reg)
{
	uint8_t value = 0;

	if (hakios_pmif_read(REPEATER_SLAVE, reg, &value, 1U) != 0) {
		repeater_errors++;
	}
	return value;
}

static void
rpt(uint16_t reg, uint8_t mask, uint8_t value)
{
	const uint8_t was = pmic(REPEATER + reg), now = (uint8_t)((was & ~mask) | (value & mask));

	if (hakios_pmif_write8(REPEATER_SLAVE, REPEATER + reg, now) != 0) {
		repeater_errors++;
	}
}

static void
say_repeater(const char *when)
{
	uint8_t a[16] = { 0 }, b[16] = { 0 }, c[16] = { 0 };

	for (uint16_t i = 0; i < 16; i++) {     /* (one by one: sixteen at once all read 0) */
		a[i] = i < 4 ? pmic(REPEATER + i) : 0;
		b[i] = i < 12 ? pmic(REPEATER + 0x10U + i) : 0;
		c[i] = i < 5 ? pmic(REPEATER + 0x20U + i) : 0;
	}
	hakios_say("usb: repeater %s: d00 %02x %02x %02x %02x | d10 %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x | "
	    "d20 %02x %02x %02x %02x %02x | 88 %02x %02x %02x %02x, 92 %02x, 94 %02x, errors %u\n", when, a[0], a[1], a[2], a[3],
	    b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], c[0], c[1], c[2], c[3], c[4],
	    pmic(REPEATER + 0x88U), pmic(REPEATER + 0x89U), pmic(REPEATER + 0x8aU), pmic(REPEATER + 0x8bU), pmic(REPEATER + 0x92U),
	    pmic(REPEATER + 0x94U), repeater_errors);
}

/* The chip's own calibration, moved to where the repeater wants it (eusb2_efuse_prop_set) */
static void
repeater_calibration(void)
{
	const uint8_t e381 = pmic(0x381U), e382 = pmic(0x382U), e323 = pmic(0x323U), e324 = pmic(0x324U), e325 = pmic(0x325U),
	    e326 = pmic(0x326U), e327 = pmic(0x327U);
	uint8_t bits;

	/* (these only ever set bits, as there) */
	bits = (uint8_t)((e381 >> 6 & 1U) | (e381 >> 2 & 0xcU));
	rpt(0x22U, bits, bits);
	bits = (uint8_t)(e381 << 3 & 0x78U);
	rpt(0x13U, bits, bits);
	bits = (uint8_t)(e382 << 3 & 0x80U);
	rpt(0x21U, bits, bits);
	bits = (uint8_t)(e382 << 4 & 0xf0U);
	rpt(0x22U, bits, bits);
	rpt(0x89U, 0x40U, 0x40U);
	if (e323 & 0x3fU) {
		rpt(0x11U, 0x3fU, e323);
	}
	if (e324 & 0xfU) {
		rpt(0x1aU, 0xfU, e324);
	}
	if (e325 & 0xf8U) {
		rpt(0x29U, 0x1fU, e325 >> 3);
	}
	if (e326 & 0xf8U) {
		rpt(0x2aU, 0x1fU, e326 >> 3);
	}
	if (e324 & 0xf0U) {
		rpt(0x28U, 0xf0U, e324);
	}
	/* (checked against the phone as Android drives it: 0x325 to 0x327 read 74 79 3d there, d24 14, d29 0e, d2a 0f, d30 3d) */
	if (e327 & 0x7fU) {
		rpt(0x30U, 0x7fU, e327);
		rpt(0x24U, 0x07U, e325);
		rpt(0x24U, 0x70U, (uint8_t)((e326 & 7U) << 4));
	}
	/* a device's eye: intr-ofs 2 and term-ofs 4 on top of the calibration, where the sum still fits */
	if (e323 & 0x3fU) {
		rpt(0x11U, 0x3fU, (e323 & 0x3fU) + 2U < 0x40U ? (uint8_t)((e323 & 0x3fU) + 2U) : e323);
	}
	if (e324 & 0xfU) {
		rpt(0x1aU, 0xfU, (e324 & 0xfU) + 4U < 0x10U ? (uint8_t)((e324 & 0xfU) + 4U) : e324);
	}
}

static void
repeater_on(void)
{
	rpt(0x17U, 0x03U, 0);
	rpt(0x92U, 0x07U, 0x07U);
	rpt(0x94U, 0x02U, 0x02U);
	rpt(0x8bU, 0x20U, 0x20U);
	rpt(0x03U, 0x01U, 0x01U);
	rpt(0x00U, 0x01U, 0);
	rpt(0x03U, 0x02U, 0);
	rpt(0x12U, 0x20U, 0);
	delay(300);
	repeater_calibration();
	rpt(0x18U, 0xf0U, 0x60U);
	rpt(0x14U, 0x07U, 0x07U);       /* usb20-fs-sr */
	rpt(0x27U, 0xc0U, 0);           /* eusb20-fsrx-hys-sel */
	rpt(0x20U, 0x04U, 0x04U);
	rpt(0x8aU, 0x01U, 0x01U);
	rpt(0x8aU, 0x02U, 0x02U);
	rpt(0x8aU, 0x04U, 0);
	rpt(0x35U, 0x06U, 0x06U);
	rpt(0x24U, 0x10U, 0x10U);
	rpt(0x31U, 0xffU, 0x52U);
	rpt(0x12U, 0x20U, 0x20U);
	rpt(0x89U, 0x80U, 0x80U);
	rpt(0x8bU, 0x20U, 0);
	rpt(0x00U, 0x01U, 0x01U);       /* on */
	delay(100);
	rpt(0x03U, 0x01U, 0);
	delay(50);
	rpt(0x34U, 0x01U, 0x01U);
	rpt(0x03U, 0x02U, 0x02U);
	delay(10);
	rpt(0x03U, 0x02U, 0);
	delay(30);
	rpt(0x34U, 0x01U, 0);
	rpt(0x03U, 0x02U, 0x02U);
	delay(100);
	rpt(0x89U, 0x80U, 0);
	/* a device's eye (_set_mode; phone.dts: vrt-sel 2, rx-sqth 1, discth 15, equalization 4, pre-emphasis 5) */
	rpt(0x10U, 0x70U, 0x20U);
	rpt(0x18U, 0x0fU, 0x01U);
	rpt(0x18U, 0xf0U, 0xf0U);
	rpt(0x1bU, 0x0fU, 0x04U);
	rpt(0x1bU, 0x70U, 0x50U);       /* (0x54 on the phone as Android drives it) */
}

static void
say_phy(const char *when)
{
	hakios_say("usb: phy %s: 000 %08x %08x | 300 %08x %08x | 310 %08x %08x %08x %08x %08x | 330 %08x %08x %08x | 340 %08x %08x | "
	    "364 %08x %08x %08x\n", when, rd(phy), rd(phy + 4), rd(phy + 0x300), rd(phy + 0x304), rd(phy + 0x310), rd(phy + 0x314),
	    rd(phy + 0x318), rd(phy + 0x31c), rd(phy + 0x320), rd(phy + 0x330), rd(phy + 0x334), rd(phy + 0x338), rd(phy + 0x340),
	    rd(phy + 0x344), rd(phy + 0x364), rd(phy + 0x368), rd(phy + 0x36c));
}

static void
phy_on(void)
{
	/* init */
	set_bits(phy + 0x318, 0x00800000U, 0);          /* the charger detection's switch: off */
	set_bits(phy + 0x300, 0, 0x20U);                /* INTR_EN */
	/* power on */
	set_bits(phy + 0x344, 0, 0x20U);                /* refclk-sel */
	delay(250);
	set_bits(phy + 0x368, 0, 0x00040000U);          /* SUSPENDM by force: 0, 1, and given back */
	set_bits(phy + 0x368, 0x8U, 0);
	set_bits(phy + 0x368, 0, 0x8U);
	delay(30);
	set_bits(phy + 0x368, 0x00040000U, 0);
	set_bits(phy + 0x368, 0x8U, 0);
	set_bits(phy + 0x368, 0x04000000U, 0);
	set_bits(phy + 0x36c, 0x00010000U, 0);
	set_bits(phy + 0x320, 0x300U, 0);
	set_bits(phy + 0x368, 0x00be3cf4U, 0);          /* nothing else by force */
	set_bits(phy + 0x318, 0x00800000U, 0);
	set_bits(phy + 0x318, 0, 0x00100000U);          /* the VBUS comparators */
	set_bits(phy + 0x36c, 0x30U, 0x24U);            /* VBUSVALID and AVALID, not SESSEND */
	set_bits(phy + 0x300, 0x07000000U, 0);
	set_bits(phy + 0x318, 0xc2000000U, 0);
	set_bits(phy + 0x318, 0, 0x40000000U);
	delay(800);
	set_bits(phy + 0x364, 0x000c0000U, 0x00040000U);        /* lpm-parameter */
	set_bits(phy + 0x004, 0, 0x00010000U);
	set_bits(phy + 0x000, 0xffffff00U, 0x1e1e1900U);
	set_bits(phy + 0x300, 0x2U, 0);                 /* chp-en-disable */
	/* a device, whatever the ID pin says; hsrx-vref-sel 7, fs-cr 7 */
	set_bits(phy + 0x340, 0x70U, 0x70U);
	set_bits(phy + 0x310, 0x700U, 0x700U);
	set_bits(phy + 0x36c, 0, 0x202U);
}

/* ---- the controller -------------------------------------------------------------------------------- */

static void
say_controller(const char *when)
{
	hakios_say("usb: controller %s: sts %08x %08x, u3 %08x, u2 %08x, sys_ck %08x, version %08x, dev cap %08x | conf %08x, misc %08x, "
	    "power %08x, opstate %08x, frame %08x, ep0csr %08x, lv1 %08x\n", when, rd(IPPC(IP_PW_STS1)), rd(IPPC(IP_PW_STS2)),
	    rd(IPPC(U3_CTRL)), rd(IPPC(U2_CTRL)), rd(IPPC(SYS_CK_CTRL)), rd(IPPC(IP_TRUNK_VERS)), rd(IPPC(IP_DEV_CAP)),
	    rd(MAC(DEVICE_CONF)), rd(MAC(MISC_CTRL)), rd(MAC(POWER_MANAGEMENT)), rd(MAC(OPSTATE)), rd(MAC(FRAME_NUM)),
	    rd(MAC(EP0CSR)), rd(MAC(0)));
}

static void
disconnect(void)
{
	set_bits(MAC(USB3_CONFIG), 1U, 0);
	set_bits(MAC(POWER_MANAGEMENT), SOFT_CONN | SUSPENDM_ENABLE, 0);
}

/* `wide`: the UTMI bus between the controller and the PHY is 16 bits wide, as phone.dts has it */
static void
controller_on(bool reset, bool wide)
{
	if (reset) {
		set_bits(ao, 0, 0x13U);
		delay(1000);
		set_bits(ao, 0x13U, 0);
	}
	repeater_on();
	phy_on();
	if (reset) {
		set_bits(IPPC(IP_PW_CTRL0), 0, 1U);
		delay(1);
		set_bits(IPPC(IP_PW_CTRL0), 1U, 0);
	}
	/* mtu3_device_enable, a device by force (U2_CTRL: 0x1800), VBUS by force (MISC_CTRL) */
	set_bits(IPPC(IP_PW_CTRL2), 1U, 0);
	set_bits(IPPC(U2_CTRL), 0x287U, 0x1800U);
	set_bits(IPPC(SYS_CK_CTRL), 0x8U, wide ? 0x8U : 0);
	if (!wait_bits(IPPC(IP_PW_STS1), IP_CLOCKS_OK, IP_CLOCKS_OK, 20000)) {
		hakios_say("usb: the controller's clocks are not stable: %#x\n", rd(IPPC(IP_PW_STS1)));
	}
	/* mtu3_regs_init */
	wr(MAC(LV1IECR), ~0U);
	wr(MAC(EPIECR), ~0U);
	wr(MAC(EPISR), ~0U);
	wr(MAC(USB2_INTR), ~0U);
	wr(MAC(LINK_INTR), ~0U);
	wr(MAC(QISAR0), ~0U);
	set_bits(MAC(LINK_RESET_INFO), 0x000f0000U, 0);
	set_bits(MAC(POWER_MANAGEMENT), 0, LPM_HRWE);
	wr(MAC(DEVICE_CONF), 0);
	set_bits(MAC(MISC_CTRL), 0, 3U);
	/* high speed, no more */
	set_bits(MAC(USB3_CONFIG), 1U, 0);
	set_bits(MAC(POWER_MANAGEMENT), 0, HS_ENABLE);
	/* the "interrupts": the line is not used, the status registers are */
	wr(MAC(USB2_INTR_ENABLE), 0x207U);
	wr(MAC(LINK_INTR_ENABLE), 1U);
	wr(MAC(LV1IESR), 0x37U);
	set_bits(MAC(EP0CSR), 0x3ffU | ~EP0_KEEP, EP0_MAX);
	wr(MAC(EPIESR), EP0ISR | SETUPENDISR);
	/* (without SUSPENDM: a computer that puts the phone to sleep must not stop the clock these registers are read with) */
	set_bits(MAC(POWER_MANAGEMENT), SUSPENDM_ENABLE, SOFT_CONN);
}

/* ---- FIFOs ----------------------------------------------------------------------------------------- */

static void
fifo_write(unsigned ep, const uint8_t *from, size_t length)
{
	const vm_offset_t fifo = MAC(FIFO(ep));
	size_t at = 0;
	uint32_t word;
	uint16_t half;

	for (; at + 4 <= length; at += 4) {
		memcpy(&word, from + at, 4);
		*(volatile uint32_t *)fifo = word;
	}
	if (length & 2U) {
		memcpy(&half, from + at, 2);
		*(volatile uint16_t *)fifo = half;
		at += 2;
	}
	if (length & 1U) {
		*(volatile uint8_t *)fifo = from[at];
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
fifo_read(unsigned ep, uint8_t *to, size_t length)
{
	const vm_offset_t fifo = MAC(FIFO(ep));
	uint32_t word;

	for (size_t at = 0; at < length; at += 4) {
		word = *(volatile uint32_t *)fifo;
		memcpy(to + at, &word, length - at < 4 ? length - at : 4);
	}
}

/* ---- Ethernet over endpoint 1 ------------------------------------------------------------------------ */

static void
endpoints_on(void)
{
	/* (a controller with SuperSpeed keeps the two directions' FIFOs apart, each from 0; one without shares one,
	 * the first 64 bytes of it endpoint 0's) */
	const bool apart = (rd(IPPC(IP_DEV_CAP)) & 0xffU) != 0;
	const uint32_t tx_at = apart ? 0 : 64U, rx_at = apart ? 0 : 64U + 2U * EP_MAX;

	/* bulk, room for two packets, no DMA */
	wr(MAC(TXCSR0), EP_MAX);
	wr(MAC(TXCSR1), 1U << 8);
	wr(MAC(TXCSR2), 9U << 16 | tx_at >> 4);
	wr(MAC(RXCSR0), EP_MAX);
	wr(MAC(RXCSR1), 1U << 8);
	wr(MAC(RXCSR2), 9U << 16 | rx_at >> 4);
	set_bits(MAC(EP_RST), 0, EP1_RST);              /* the data toggles */
	set_bits(MAC(EP_RST), EP1_RST, 0);
	rx_length = 0;
}

static void
endpoints_off(void)
{
	lck_mtx_lock(&tx_lock);
	configured = false;
	wr(MAC(TXCSR0), 0);
	wr(MAC(RXCSR0), 0);
	set_bits(MAC(EP_RST), 0, EP1_RST);
	set_bits(MAC(EP_RST), EP1_RST, 0);
	lck_mtx_unlock(&tx_lock);
	if (attached) {
		hakios_net_link_state_unit(USB_UNIT, false);
	}
}

/* tx_frame's `length` bytes to the computer; tx_lock is held */
static bool
send_frame(size_t length)
{
	size_t at = 0, part;

	if (!configured) {
		return false;
	}
	do {            /* (a frame that fills its last packet is followed by an empty one: that is its end) */
		part = length - at < EP_MAX ? length - at : EP_MAX;
		if (!wait_bits(MAC(TXCSR0), TX_FIFOFULL, 0, 4000)) {
			if (count.tx_timeouts++ < 8) {
				hakios_say("usb: the computer does not take packets: csr %#x\n", rd(MAC(TXCSR0)));
			}
			set_bits(MAC(TXCSR0), TX_SENTSTALL, TX_FLUSHFIFO);
			return false;
		}
		fifo_write(1, tx_frame + at, part);
		set_bits(MAC(TXCSR0), TX_SENTSTALL, TX_TXPKTRDY);
		(void)rd(MAC(TXCSR0));
		delay(1);                       /* (the bit takes its time to be seen, as endpoint 0's does) */
		at += part;
	} while (part == EP_MAX);
	count.in++;
	count.in_bytes += length;
	return true;
}

static bool
usb_transmit(mbuf_t packet, size_t length)
{
	bool sent = false;

	if (length > HAKIOS_NET_FRAME_MAX) {
		return false;
	}
	lck_mtx_lock(&tx_lock);
	if (mbuf_copydata(packet, 0, length, tx_frame) == 0) {
		sent = send_frame(length);
	}
	lck_mtx_unlock(&tx_lock);
	return sent;
}

static const struct hakios_net_link usb_link = {
	.name = "USB",
	.unit = USB_UNIT,
	.address = USB_PHONE_MAC,
	.transmit = usb_transmit,
};

static void
frame_arrived(void)
{
	size_t answer;

	count.out++;
	count.out_bytes += rx_length;
	if (count.out <= 4) {
		event("a frame of %zu bytes from the computer: type %02x%02x\n", rx_length, rx_frame[12], rx_frame[13]);
	}
	if (usb_is_dhcp(rx_frame, rx_length)) {
		lck_mtx_lock(&tx_lock);
		answer = usb_dhcp_answer(rx_frame, rx_length, tx_frame, sizeof(tx_frame));
		if (answer != 0 && send_frame(answer) && count.dhcp++ < 4) {
			hakios_say("usb: the computer asked for an address: it is given " USB_HOST_IP_TEXT " (the phone: " USB_PHONE_IP_TEXT ")\n");
		}
		lck_mtx_unlock(&tx_lock);
	} else if (attached && rx_length >= 14) {
		hakios_net_input_unit(USB_UNIT, rx_frame, rx_length);
	}
}

/* The packets that wait in the OUT endpoint; how many there were */
static unsigned
receive(void)
{
	unsigned packets = 0;
	uint32_t csr, length;

	while (configured && packets < 64 && ((csr = rd(MAC(RXCSR0))) & RX_RXPKTRDY)) {
		length = rd(MAC(RXCSR3)) >> 16 & 0x7ffU;
		if (packets == 0 && count.out < 3) {
			event("a packet: csr %#x, count %#x\n", csr, rd(MAC(RXCSR3)));
		}
		if (length > EP_MAX) {
			length = EP_MAX;
		}
		if (rx_length + length > sizeof(rx_frame)) {
			rx_length = 0;                  /* (no frame is that long: whatever it was, it goes) */
		}
		fifo_read(1, rx_frame + rx_length, length);
		rx_length += length;
		wr(MAC(RXCSR0), (csr & ~RX_SENTSTALL) | RX_RXPKTRDY);
		(void)rd(MAC(RXCSR0));
		delay(1);
		packets++;
		if (length < EP_MAX) {
			if (rx_length != 0) {
				frame_arrived();
			}
			rx_length = 0;
		}
	}
	return packets;
}

/* ---- endpoint 0 -------------------------------------------------------------------------------------- */

static bool
new_setup(void)
{
	return (rd(MAC(EPISR)) & SETUPENDISR) != 0;
}

/* The status stage: with it a request without data is answered, and one with data is over */
static void
ep0_done(uint32_t also)
{
	wr(MAC(EP0CSR), (rd(MAC(EP0CSR)) & EP0_KEEP) | also | EP0_DATAEND);
}

static void
ep0_stall(bool no_data)
{
	count.stalls++;
	wr(MAC(EP0CSR), (rd(MAC(EP0CSR)) & EP0_KEEP) | EP0_SENDSTALL | (no_data ? EP0_SETUPPKTRDY : 0));
}

/* `length` bytes to the computer, which asked for `asked` */
static void
ep0_send(const uint8_t *data, size_t length, size_t asked)
{
	size_t at = 0, part;

	if (length > asked) {
		length = asked;
	}
	for (;;) {
		part = length - at < EP0_MAX ? length - at : EP0_MAX;
		if (part != 0) {
			fifo_write(0, data + at, part);
		}
		wr(MAC(EPISR), EP0ISR);
		wr(MAC(EP0CSR), (rd(MAC(EP0CSR)) & EP0_KEEP) | EP0_TXPKTRDY);
		at += part;
		/* Its event says that the packet has gone. TXPKTRDY alone does not: read right after it was set it is still 0, the
		 * next packet's bytes went into the FIFO beside this one's, and the computer had 64 bytes of 73 (fetch98) */
		if (!wait_bits(MAC(EPISR), EP0ISR, EP0ISR, 20000) || !wait_bits(MAC(EP0CSR), EP0_TXPKTRDY, 0, 20000)) {
			event("the computer did not take an answer: ep0csr %#x\n", rd(MAC(EP0CSR)));
			return;
		}
		if (new_setup()) {
			return;                         /* (it asks something else already) */
		}
		if (part < EP0_MAX || at == asked) {
			break;
		}
	}
	ep0_done(0);
}

static void
interface_on(uint8_t setting)
{
	alternate = setting;
	if (setting == 0) {
		endpoints_off();
		return;
	}
	lck_mtx_lock(&tx_lock);
	endpoints_on();
	configured = true;
	lck_mtx_unlock(&tx_lock);
	if (!attached) {
		attached = hakios_net_attach(&usb_link);
	}
	if (attached) {
		hakios_net_link_state_unit(USB_UNIT, true);
	}
	hakios_say("usb: THE COMPUTER USES THE PHONE AS AN ETHERNET ADAPTER (en2 %s)\n", attached ? "is there" : "was not made");
}

static void
setup(void)
{
	uint8_t r[8], answer[256];
	uint16_t value, index, asked;
	size_t length;
	uint32_t csr;

	csr = rd(MAC(EP0CSR)) & EP0_KEEP;
	if (rd(MAC(RXCOUNT0)) != sizeof(r)) {
		event("a setup packet of %u bytes\n", rd(MAC(RXCOUNT0)));
		wr(MAC(EP0CSR), csr | EP0_SENDSTALL | EP0_SETUPPKTRDY);
		return;
	}
	fifo_read(0, r, sizeof(r));
	value = (uint16_t)(r[2] | r[3] << 8);
	index = (uint16_t)(r[4] | r[5] << 8);
	asked = (uint16_t)(r[6] | r[7] << 8);
	count.setups++;
	event("setup %02x %02x value %04x index %04x length %u\n", r[0], r[1], value, index, asked);
	if (asked != 0 && (r[0] & 0x80U)) {
		wr(MAC(EP0CSR), csr | EP0_SETUPPKTRDY | EP0_DPHTX);
		length = usb_answer(r, configuration, alternate, answer, sizeof(answer));
		if (length != 0) {
			ep0_send(answer, length, asked);
		} else {
			ep0_stall(false);
		}
		return;
	}
	if (asked != 0) {               /* data from the computer: nothing that is asked of us has any */
		wr(MAC(EP0CSR), (csr | EP0_SETUPPKTRDY) & ~EP0_DPHTX);
		ep0_stall(false);
		return;
	}
	switch (r[0] << 8 | r[1]) {
	case 0x0005:                    /* SET_ADDRESS: the controller uses it once this request is over */
		set_bits(MAC(DEVICE_CONF), 0x7f000000U, (uint32_t)(value & 0x7fU) << 24);
		ep0_done(EP0_SETUPPKTRDY);
		break;
	case 0x0009:                    /* SET_CONFIGURATION */
		if (value > 1) {
			ep0_stall(true);
			break;
		}
		configuration = (uint8_t)value;
		ep0_done(EP0_SETUPPKTRDY);
		interface_on(0);
		break;
	case 0x010b:                    /* SET_INTERFACE: the data interface's setting 1 has the endpoints */
		if (index > 1 || value > index || configuration == 0) {
			ep0_stall(true);
			break;
		}
		if (index == 1) {
			interface_on((uint8_t)value);
		}
		ep0_done(EP0_SETUPPKTRDY);
		break;
	case 0x0201:                    /* CLEAR_FEATURE: an endpoint is no longer halted */
		if (configured) {
			set_bits(MAC(EP_RST), 0, (index & 0x80U) ? 0x20000U : 0x2U);
			set_bits(MAC(EP_RST), (index & 0x80U) ? 0x20000U : 0x2U, 0);
		}
		ep0_done(EP0_SETUPPKTRDY);
		break;
	case 0x0001: case 0x0003: case 0x0101:
	case 0x2143:                    /* SET_ETHERNET_PACKET_FILTER: everything is passed on */
		ep0_done(EP0_SETUPPKTRDY);
		break;
	default:
		ep0_stall(true);
		break;
	}
}

/* ---- the thread ---------------------------------------------------------------------------------------- */

static uint32_t speed;

/* One look at the controller; whether anything was there */
static bool
look(void)
{
	bool any = false;
	uint32_t link = rd(MAC(LINK_INTR)), usb2 = rd(MAC(USB2_INTR)), episr, csr;

	if (usb2 != 0) {
		wr(MAC(USB2_INTR), usb2);
		if (usb2 & RESET_INTR) {
			count.resets++;
			any = true;
			event("bus reset %u\n", count.resets);
			set_bits(MAC(DEVICE_CONF), 0x7f000000U, 0);
			configuration = alternate = 0;
			if (configured) {
				endpoints_off();
			}
		}
		if (usb2 & SUSPEND_INTR) {
			count.suspends++;
			event("the bus is quiet (suspended, or the cable is out)\n");
			if (attached && configured) {
				hakios_net_link_state_unit(USB_UNIT, false);
			}
		}
		if ((usb2 & RESUME_INTR) && attached && configured) {
			hakios_net_link_state_unit(USB_UNIT, true);
		}
	}
	if (link != 0) {
		wr(MAC(LINK_INTR), link);
		speed = rd(MAC(DEVICE_CONF)) & 7U;
		any = true;
		event("speed %u (%s)\n", speed, speed == 3 ? "high" : speed == 1 ? "full" : "?");
		if (speed == 1 || speed == 3) {
			wr(MAC(LPM_PARAMETER), 0xa4f0U);
			set_bits(MAC(POWER_MANAGEMENT), 0, LPM_STALLS);
		}
		set_bits(MAC(EP0CSR), 0x3ffU | ~EP0_KEEP, EP0_MAX);
		wr(MAC(EPIESR), EP0ISR | SETUPENDISR);
	}
	episr = rd(MAC(EPISR));
	if (episr != 0) {
		wr(MAC(EPISR), episr);
	}
	csr = rd(MAC(EP0CSR));
	if (csr & EP0_SENTSTALL) {      /* our refusal has been heard: taken back */
		wr(MAC(EP0CSR), (csr & EP0_KEEP & ~EP0_SENDSTALL) | EP0_SENTSTALL);
		csr = rd(MAC(EP0CSR));
	}
	if (csr & EP0_SETUPPKTRDY) {
		setup();
		any = true;
	}
	return receive() != 0 || any;
}

/* Look for `ms`, or until the computer has asked something */
static bool
listen(unsigned ms)
{
	const uint32_t before = count.setups;
	uint64_t end;

	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &end);
	while (mach_absolute_time() < end) {
		if (!look()) {
			delay_for_interval(200, NSEC_PER_USEC);
		}
		if (count.setups >= before + 2) {
			return true;
		}
	}
	return false;
}

static bool
map_and_check(void)
{
	uint32_t usb_power, phy_power;

	spm = ml_io_map((vm_offset_t)SPM_PA, 0x1000);
	vlp = ml_io_map((vm_offset_t)VLP_CK_PA, 0x1000);
	ck = ml_io_map((vm_offset_t)CK_PA, 0x1000);
	ssusb = ml_io_map((vm_offset_t)SSUSB_PA, SSUSB_SIZE);
	phy = ml_io_map((vm_offset_t)PHY_PA, PHY_SIZE);
	ao = ml_io_map((vm_offset_t)AO_PA, 0x1000);
	if (spm == 0 || vlp == 0 || ck == 0 || ssusb == 0 || phy == 0 || ao == 0) {
		hakios_say("usb: the registers are not mapped\n");
		return false;
	}
	usb_power = rd(spm + SPM_USB_PWR);
	phy_power = rd(spm + SPM_PHY_PWR);
	hakios_say("usb: power %08x (phy %08x), clocks vlp %08x, frmcnt %08x\n", usb_power, phy_power, rd(vlp + VLP_CK_USB),
	    rd(ck + CK_USB_FRMCNT));
	/* (a register of a block without power never answers, and the processor waits for ever: not touched then) */
	if ((usb_power & PWR_IS_ON) != PWR_IS_ON || (phy_power & PWR_IS_ON) != PWR_IS_ON) {
		hakios_say("usb: the controller has no power: nothing is touched\n");
		return false;
	}
	if (rd(vlp + VLP_CK_USB) & 0x8000U) {
		wr(vlp + VLP_CK_USB + 8, 0x8000U);
	}
	if (rd(ck + CK_USB_FRMCNT) & 0x80000000U) {
		wr(ck + CK_USB_FRMCNT + 8, 0x80000000U);
	}
	return true;
}

static void
usb_thread(void *parameter, __unused wait_result_t result)
{
	/* what is tried, in this order, until the computer asks something */
	static const struct { const char *name; bool reset, wide; } ways[] = {
		{ "an 8-bit UTMI bus", true, false },           /* (the one that worked in fetch98) */
		{ "the stock driver's way", true, true },
		{ "without the resets", false, true },
	};
	const uint32_t after = (uint32_t)(uintptr_t)parameter;
	unsigned way = 0, quiet = 0;
	uint64_t next = 0, second = 0, minute;
	uint32_t last_frame = 0, still = 0, alive = 0, unused = 0, restarts = 0;
	bool heard = false;

	for (uint32_t i = 0; i < after; i++) {
		delay_for_interval(1000, NSEC_PER_MSEC);
	}
	if (!map_and_check()) {
		return;
	}
	say_repeater("as found");
	hakios_say("usb: reading the PHY\n");
	say_phy("as found");
	say_controller("as found");
	hakios_say("usb: type-C cc %02x, charger port %02x, endpoints %08x, fifos %08x %08x\n", pmic(0x41dU), pmic(0x601U),
	    rd(MAC(CAP_EPINFO)), rd(MAC(CAP_TXFFSZ)), rd(MAC(CAP_RXFFSZ)));
	for (way = 0; way < sizeof(ways) / sizeof(ways[0]) && !heard; way++) {
		hakios_say("usb: try %u: %s\n", way + 1, ways[way].name);
		disconnect();
		delay_for_interval(300, NSEC_PER_MSEC);
		controller_on(ways[way].reset, ways[way].wide);
		delay_for_interval(20, NSEC_PER_MSEC);
		say_repeater("on");
		say_phy("on");
		say_controller("connected");
		heard = listen(5000);
		say_controller(heard ? "WORKS" : "not asked anything");
		hakios_say("usb: try %u: %s: resets %u, setups %u, suspends %u, stalls %u\n", way + 1,
		    heard ? "THE COMPUTER TALKS TO THE PHONE" : "nothing", count.resets, count.setups, count.suspends, count.stalls);
	}
	if (!heard) {           /* the first way stays: the cable may come later */
		disconnect();
		delay_for_interval(300, NSEC_PER_MSEC);
		controller_on(true, false);
	}
	clock_interval_to_deadline(20, NSEC_PER_SEC, &next);
	clock_interval_to_deadline(1, NSEC_PER_SEC, &second);
	for (;;) {
		quiet = look() ? 0 : quiet + 1;
		minute = mach_absolute_time();
		/*
		 * A bus in use counts 8000 frames a second. One that has stood still for four seconds has no computer on it, or the link
		 * is lost. A cable pulled out and put back gave a reset at full speed, frames, and not one request (perf28): frames for
		 * six seconds without a configuration count as lost too. What the registers hold is said then, and everything is set up
		 * again, the first times soon and later once a minute.
		 */
		if (minute >= second) {
			const uint32_t frame = rd(MAC(FRAME_NUM));

			clock_interval_to_deadline(1, NSEC_PER_SEC, &second);
			still = frame == last_frame ? still + 1 : 0;
			last_frame = frame;
			unused = configuration == 0 ? unused + 1 : 0;
			if (still == 0) {
				alive++;
				if (alive >= 30 && configuration != 0) {
					restarts = 0;
				}
			}
			if (still >= (restarts < 5 ? 4U : 60U) || (still == 0 && unused >= (restarts < 5 ? 6U : 60U))) {
				if (restarts++ < 8) {
					hakios_say("usb: no frame for %u s, no configuration for %u s, speed %u, after %u s of frames: set up again (%u)\n",
					    still, unused, speed, alive, restarts);
					say_controller("lost");
					say_phy("lost");
					say_repeater("lost");
				}
				alive = still = unused = 0;
				if (configured) {
					endpoints_off();
				}
				configuration = alternate = 0;
				disconnect();
				delay_for_interval(300, NSEC_PER_MSEC);
				controller_on(true, false);
			}
		}
		if (minute >= next) {
			clock_interval_to_deadline(30, NSEC_PER_SEC, &next);
			hakios_say("usb: speed %u, configuration %u, %s; resets %u, setups %u, stalls %u, suspends %u; to the computer %llu frames "
			    "(%llu bytes, %u timeouts), from it %llu (%llu bytes)\n", speed, configuration, configured ? "in use" : "not in use",
			    count.resets, count.setups, count.stalls, count.suspends, count.in, count.in_bytes, count.tx_timeouts,
			    count.out, count.out_bytes);
		}
		/* while packets come: at once; then every 0.1 ms, every 1 ms; and with nobody there every 5 ms */
		if (quiet > 1000) {
			delay_for_interval(configured ? 2000 : 5000, NSEC_PER_USEC);
		} else if (quiet > 0) {
			delay_for_interval(quiet > 200 ? 1000 : 100, NSEC_PER_USEC);
		}
	}
}

/* Started from drivers.c, after hakios_pmif_init(). */
void hakios_mtu3_init(void);
void
hakios_mtu3_init(void)
{
	uint32_t enabled = 1, after = 12;
	thread_t thread;

	if (!hakios_board_has(HAKIOS_HAS_GPU_MALI)) {
		return;
	}
	PE_parse_boot_argn("usbdev", &enabled, sizeof(enabled));
	PE_parse_boot_argn("usbdev_s", &after, sizeof(after));
	if (enabled == 0) {
		hakios_say("usb: off (usbdev=0)\n");
		return;
	}
	lck_grp_init(&usb_grp, "hakios_usb", LCK_GRP_ATTR_NULL);
	lck_mtx_init(&tx_lock, &usb_grp, LCK_ATTR_NULL);
	hakios_say("usb: the phone as a computer's Ethernet adapter, in %u s\n", after);
	if (kernel_thread_start(usb_thread, (void *)(uintptr_t)after, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
