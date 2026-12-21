// SPDX-License-Identifier: BSD-2-Clause
// Standalone bare-metal hardware probe for Xiaomi 15T Pro (klimt / MT6991).
// Tests SPMI/MT6373, GPIO/Goodix GT9916, and GPUEB/Mali-G925, prints results
// directly on the framebuffer (0xFC990000) and into ramoops (0xAEC0F000).
#include <stdint.h>

#define FB_BASE_ADDR      0xFC990000ULL
#define FB_WIDTH          1280U
#define FB_HEIGHT         2772U
#define FB_PITCH          (FB_WIDTH * 4U)

#define DSI0_BASE         0x32490000ULL
#define DSI0_START        (DSI0_BASE + 0x00)

#define RAMOOPS_RING_BASE 0xAEC0F000ULL
#define RAMOOPS_CAPACITY  (0x200000 - 12)
#define RAMOOPS_SIG       0x43474244U

// SPMI PMIF (0x1c01a000)
#define PMIF_BASE         0x1C01A000ULL
#define PMIF_SWINF_0_ACC  (PMIF_BASE + 0x0800U)
#define PMIF_SWINF_0_WDAT (PMIF_BASE + 0x0804U)
#define PMIF_SWINF_0_RDAT (PMIF_BASE + 0x0814U)
#define PMIF_SWINF_0_VCLR (PMIF_BASE + 0x0824U)
#define PMIF_SWINF_0_STA  (PMIF_BASE + 0x0828U)

// PIO (0x1002d000)
#define PIO_BASE          0x1002D000ULL
#define GPIO_DIR(p)       (PIO_BASE + 0x000U + ((p) / 32U) * 0x10U)
#define GPIO_DOUT(p)      (PIO_BASE + 0x100U + ((p) / 32U) * 0x10U)
#define GPIO_DIN(p)       (PIO_BASE + 0x200U + ((p) / 32U) * 0x10U)
#define GPIO_MODE(p)      (PIO_BASE + 0x300U + ((p) / 8U)  * 0x10U)

// GPU / GPUEB
#define MALI_BASE         0x48000000ULL
#define MFG_RPC_BASE      0x4B800000ULL
#define CLK_CFG_6_BASE    0x1C000000ULL
#define MBOX0_SRAM        0x4B09FD80ULL
#define MBOX0_REG         0x4B170000ULL
#define MFG_SMMU_BASE     0x48600000ULL
#define GPU_PAGE_SIZE     0x1000U
#define GPU_POOL_PAGES    336U
#ifdef GPU_HIGH_MEM
/* shortcut: fixed scratch pool in the captured MT6991 RAM window; re-check on another memory map. */
#define GPU_HIGH_MEM_BASE 0x200000000ULL
#endif

#ifdef GPU_CSF
extern const uint8_t _gpu_fw_start[];
extern const uint8_t _gpu_fw_end[];
#ifndef GPU_HIGH_MEM
static uint8_t gpu_page_pool[GPU_POOL_PAGES][GPU_PAGE_SIZE] __attribute__((aligned(GPU_PAGE_SIZE)));
#endif
static uint32_t gpu_page_count;
static uint32_t gpu_pt_count;
static uint8_t *gpu_shared_iface;
#endif

extern void _secondary_entry(void);
void core1_refresh_loop(void);

static inline uint32_t mmio_r32(uintptr_t a) { return *(volatile uint32_t *)a; }
static inline void mmio_w32(uintptr_t a, uint32_t v) { *(volatile uint32_t *)a = v; }
static inline void dsb_sy(void) { __asm__ volatile("dsb sy" ::: "memory"); }

static void delay_us(uint64_t us) {
    uint64_t frq = 0, t0 = 0, t1 = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
    if (!frq) frq = 13000000ULL;
    uint64_t ticks = (frq * us) / 1000000ULL;
    if (!ticks) ticks = 1;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(t0));
    do { __asm__ volatile("mrs %0, cntpct_el0" : "=r"(t1)); } while ((t1 - t0) < ticks);
}

static void delay_ms(uint64_t ms) { delay_us(ms * 1000ULL); }

static void fb_line(const char *s, uint32_t color);
static void fb_kv(const char *label, uint64_t val, int nibs, uint32_t color);

#ifndef SPRINGBOARD_PROBE_CALL
void xnu_early_trap(uint64_t a, uint64_t b, uint64_t reason, uint64_t esr, uint64_t elr, uint64_t far) {
    (void)a; (void)b;
    fb_line("!!! HARDWARE EXCEPTION !!!", 0xFFF87171U);
    fb_kv("REASON: ", reason, 8, 0xFFF87171U);
    fb_kv("ESR:    ", esr, 16, 0xFFF87171U);
    fb_kv("ELR:    ", elr, 16, 0xFFF87171U);
    fb_kv("FAR:    ", far, 16, 0xFFF87171U);
    while (1) __asm__ volatile("wfe");
}

#if defined(PMIF_READ_ONLY) || defined(USB_PROBE)
// Read-only build: core 1 parks. The stock loop writes DSI/display registers.
// (USB_DEV_PROBE keeps the stock refresh loop so its report shows on the panel.)
void core1_refresh_loop(void) {
    while (1) __asm__ volatile("wfe");
}
#else
void core1_refresh_loop(void) {
    while (1) {
        mmio_w32(0x1C010008ULL, 0x1971U);
        mmio_w32(0x32020020ULL, 1);
        mmio_w32(0x32420020ULL, 1);
        mmio_w32(0x32820020ULL, 1);
        dsb_sy();
        mmio_w32(DSI0_START, 0);
        dsb_sy();
        mmio_w32(DSI0_START, 1);
        dsb_sy();
        for (volatile int d = 0; d < 400000; d++) __asm__ volatile("" ::: "memory");
    }
}
#endif
#endif

static int64_t psci_cpu_on(uint64_t target_cpu, uint64_t entry_point) {
    register uint64_t r0 __asm__("x0") = 0xC4000003ULL;
    register uint64_t r1 __asm__("x1") = target_cpu;
    register uint64_t r2 __asm__("x2") = entry_point;
    register uint64_t r3 __asm__("x3") = 0;
    __asm__ volatile("smc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3) : "memory");
    return (int64_t)r0;
}

static void ramoops_write(const char *msg) {
    volatile uint32_t *hdr = (volatile uint32_t *)RAMOOPS_RING_BASE;
    uint32_t head = hdr[1], size = hdr[2];
    if (hdr[0] != RAMOOPS_SIG || head >= RAMOOPS_CAPACITY || size > RAMOOPS_CAPACITY) {
        head = 0; size = 0; hdr[1] = 0; hdr[2] = 0; dsb_sy(); hdr[0] = RAMOOPS_SIG;
    }
    volatile uint8_t *ring = (volatile uint8_t *)(RAMOOPS_RING_BASE + 12);
    while (*msg) {
        volatile uint8_t *p = &ring[head];
        *p = (uint8_t)*msg++;
        __asm__ volatile("dc civac, %0" :: "r"((uintptr_t)p & ~63ULL) : "memory");
        if (++head >= RAMOOPS_CAPACITY) head = 0;
        if (size < RAMOOPS_CAPACITY) size++;
    }
    hdr[1] = head; hdr[2] = size; dsb_sy();
    __asm__ volatile("dc civac, %0" :: "r"(hdr) : "memory");
    dsb_sy();
}

// Minimal 5x7 font for ASCII 32..95 (uppercase + digits + punctuation)
static const uint8_t font5x7[][5] = {
    {0x00,0x00,0x00,0x00,0x00}, // ' ' 32
    {0x00,0x00,0x5F,0x00,0x00}, // '!'
    {0x00,0x07,0x00,0x07,0x00}, // '"'
    {0x14,0x7F,0x14,0x7F,0x14}, // '#'
    {0x24,0x2A,0x7F,0x2A,0x12}, // '$'
    {0x23,0x13,0x08,0x64,0x62}, // '%'
    {0x36,0x49,0x55,0x22,0x50}, // '&'
    {0x00,0x05,0x03,0x00,0x00}, // '''
    {0x00,0x1C,0x22,0x41,0x00}, // '('
    {0x00,0x41,0x22,0x1C,0x00}, // ')'
    {0x14,0x08,0x3E,0x08,0x14}, // '*'
    {0x08,0x08,0x3E,0x08,0x08}, // '+'
    {0x00,0x50,0x30,0x00,0x00}, // ','
    {0x08,0x08,0x08,0x08,0x08}, // '-'
    {0x00,0x60,0x60,0x00,0x00}, // '.'
    {0x20,0x10,0x08,0x04,0x02}, // '/'
    {0x3E,0x51,0x49,0x45,0x3E}, // '0' 48
    {0x00,0x42,0x7F,0x40,0x00}, // '1'
    {0x42,0x61,0x51,0x49,0x46}, // '2'
    {0x21,0x41,0x45,0x4B,0x31}, // '3'
    {0x18,0x14,0x12,0x7F,0x10}, // '4'
    {0x27,0x45,0x45,0x45,0x39}, // '5'
    {0x3C,0x4A,0x49,0x49,0x30}, // '6'
    {0x01,0x71,0x09,0x05,0x03}, // '7'
    {0x36,0x49,0x49,0x49,0x36}, // '8'
    {0x06,0x49,0x49,0x29,0x1E}, // '9'
    {0x00,0x36,0x36,0x00,0x00}, // ':'
    {0x00,0x56,0x36,0x00,0x00}, // ';'
    {0x08,0x14,0x22,0x41,0x00}, // '<'
    {0x14,0x14,0x14,0x14,0x14}, // '='
    {0x00,0x41,0x22,0x14,0x08}, // '>'
    {0x02,0x01,0x51,0x09,0x06}, // '?'
    {0x32,0x49,0x79,0x41,0x3E}, // '@'
    {0x7E,0x11,0x11,0x11,0x7E}, // 'A' 65
    {0x7F,0x49,0x49,0x49,0x36}, // 'B'
    {0x3E,0x41,0x41,0x41,0x22}, // 'C'
    {0x7F,0x41,0x41,0x22,0x1C}, // 'D'
    {0x7F,0x49,0x49,0x49,0x41}, // 'E'
    {0x7F,0x09,0x09,0x09,0x01}, // 'F'
    {0x3E,0x41,0x49,0x49,0x7A}, // 'G'
    {0x7F,0x08,0x08,0x08,0x7F}, // 'H'
    {0x00,0x41,0x7F,0x41,0x00}, // 'I'
    {0x20,0x40,0x41,0x3F,0x01}, // 'J'
    {0x7F,0x08,0x14,0x22,0x41}, // 'K'
    {0x7F,0x40,0x40,0x40,0x40}, // 'L'
    {0x7F,0x02,0x0C,0x02,0x7F}, // 'M'
    {0x7F,0x04,0x08,0x10,0x7F}, // 'N'
    {0x3E,0x41,0x41,0x41,0x3E}, // 'O'
    {0x7F,0x09,0x09,0x09,0x06}, // 'P'
    {0x3E,0x41,0x51,0x21,0x5E}, // 'Q'
    {0x7F,0x09,0x19,0x29,0x46}, // 'R'
    {0x46,0x49,0x49,0x49,0x31}, // 'S'
    {0x01,0x01,0x7F,0x01,0x01}, // 'T'
    {0x3F,0x40,0x40,0x40,0x3F}, // 'U'
    {0x1F,0x20,0x40,0x20,0x1F}, // 'V'
    {0x3F,0x40,0x38,0x40,0x3F}, // 'W'
    {0x63,0x14,0x08,0x14,0x63}, // 'X'
    {0x07,0x08,0x70,0x08,0x07}, // 'Y'
    {0x61,0x51,0x49,0x45,0x43}, // 'Z'
    {0x00,0x7F,0x41,0x41,0x00}, // '['
    {0x02,0x04,0x08,0x10,0x20}, // '\'
    {0x00,0x41,0x41,0x7F,0x00}, // ']'
    {0x04,0x02,0x01,0x02,0x04}, // '^'
    {0x40,0x40,0x40,0x40,0x40}, // '_'
};

static uint32_t con_row = 0;

static void fb_clear(void) {
    volatile uint32_t *fb = (volatile uint32_t *)FB_BASE_ADDR;
    for (uint32_t i = 0; i < FB_WIDTH * FB_HEIGHT; i++) fb[i] = 0xFF0A0E14U;
    dsb_sy();
    con_row = 0;
}

static void fb_line(const char *s, uint32_t color) {
    ramoops_write(s);
    ramoops_write("\n");
    volatile uint32_t *fb = (volatile uint32_t *)FB_BASE_ADDR;
    uint32_t scale = 3;
    uint32_t y0 = 60U + con_row * (8U * scale + 6U);
    if (y0 + 30U >= FB_HEIGHT) return;
    uint32_t x0 = 36U;
    while (*s && x0 + 6U * scale < FB_WIDTH) {
        char ch = *s++;
        if (ch >= 'a' && ch <= 'z') ch -= 32;
        if (ch < 32 || ch > 95) ch = '?';
        const uint8_t *g = font5x7[ch - 32];
        for (uint32_t c = 0; c < 5; c++) {
            uint8_t col = g[c];
            for (uint32_t r = 0; r < 7; r++) {
                if (col & (1U << r)) {
                    for (uint32_t sy = 0; sy < scale; sy++) {
                        for (uint32_t sx = 0; sx < scale; sx++) {
                            fb[(y0 + r * scale + sy) * FB_WIDTH + (x0 + c * scale + sx)] = color;
                        }
                    }
                }
            }
        }
        x0 += 6U * scale;
    }
    dsb_sy();
    con_row++;
}

static void fmt_hex(char *dst, uint64_t val, int nibbles) {
    dst[0] = '0'; dst[1] = 'X';
    for (int i = 0; i < nibbles; i++) {
        uint8_t n = (val >> ((nibbles - 1 - i) * 4)) & 0xF;
        dst[2 + i] = (n < 10) ? ('0' + n) : ('A' + n - 10);
    }
    dst[2 + nibbles] = 0;
}

static void fb_kv(const char *label, uint64_t val, int nibs, uint32_t color) {
    char buf[96];
    int p = 0;
    while (*label && p < 64) buf[p++] = *label++;
    fmt_hex(buf + p, val, nibs);
    fb_line(buf, color);
}

// --- SPMI PMIF ---
static uint64_t pmif_cur_base = PMIF_BASE;
static uint32_t pmif_cur_chan_off = 0; // 0, 0x40, 0x80, 0xC0

static int pmif_wait_idle(void) {
    uint64_t sta_reg = pmif_cur_base + 0x0828U + pmif_cur_chan_off;
    uint64_t vclr_reg = pmif_cur_base + 0x0824U + pmif_cur_chan_off;
    for (int i = 0; i < 5000; i++) {
        uint32_t sta = mmio_r32(sta_reg);
        if (((sta >> 1) & 7U) == 0) return 1;
        delay_us(2);
    }
    if (((mmio_r32(sta_reg) >> 1) & 7U) == 6) mmio_w32(vclr_reg, 1);
    return 0;
}

static int pmif_read8(uint8_t sid, uint16_t addr, uint8_t *out) {
    uint64_t acc_reg = pmif_cur_base + 0x0800U + pmif_cur_chan_off;
    uint64_t rdat_reg = pmif_cur_base + 0x0814U + pmif_cur_chan_off;
    uint64_t vclr_reg = pmif_cur_base + 0x0824U + pmif_cur_chan_off;
    uint64_t sta_reg = pmif_cur_base + 0x0828U + pmif_cur_chan_off;
    if (!pmif_wait_idle()) return 0;
    mmio_w32(acc_reg, (3U << 30) | ((uint32_t)sid << 24) | addr);
    for (int i = 0; i < 5000; i++) {
        uint32_t sta = mmio_r32(sta_reg);
        if ((sta >> 18) & 1U) return 0;
        if (((sta >> 1) & 7U) == 6) {
            *out = (uint8_t)(mmio_r32(rdat_reg) & 0xFFU);
            mmio_w32(vclr_reg, 1);
            return 1;
        }
        delay_us(2);
    }
    return 0;
}

#ifndef PMIF_READ_ONLY
// Stock PMIC write path. Compiled out in PMIF_READ_ONLY builds.
static int pmif_write8(uint8_t sid, uint16_t addr, uint8_t val, uint32_t *out_sta) {
    uint64_t acc_reg = pmif_cur_base + 0x0800U + pmif_cur_chan_off;
    uint64_t wdat_reg = pmif_cur_base + 0x0804U + pmif_cur_chan_off;
    uint64_t sta_reg = pmif_cur_base + 0x0828U + pmif_cur_chan_off;
    if (!pmif_wait_idle()) return 0;
    mmio_w32(wdat_reg, val);
    dsb_sy();
    mmio_w32(acc_reg, (3U << 30) | (1U << 29) | ((uint32_t)sid << 24) | addr);
    delay_us(50);
    if (out_sta) *out_sta = mmio_r32(sta_reg);
    return pmif_wait_idle();
}
#endif

#ifdef PMIF_READ_ONLY
// --- Read-only PMIF report (PMIF_READ_ONLY builds) ---
// Only PMIF ACC/RDAT/VLD_CLR/STA accesses (inside pmif_read8) and framebuffer/ramoops output.
// Minimal lowercase hex/text formatter; keeps this file free of printf.
static void pmif_ro_str(char **p, const char *s) {
    while (*s) *(*p)++ = *s++;
}

static void pmif_ro_hex(char **p, uint64_t v, int width) {
    char tmp[16];
    int n = 0;
    do {
        uint8_t d = (uint8_t)(v & 0xFU);
        tmp[n++] = (char)((d < 10) ? ('0' + d) : ('a' + d - 10));
        v >>= 4;
    } while (v && n < 16);
    while (n < width && n < 16) tmp[n++] = '0';
    while (n) *(*p)++ = tmp[--n];
}

// Prints: pmif ch=%x sid=%x reg=%03x ok=%d val=%02x sta=%08x
static void pmif_ro_report(uint32_t ch_off, uint8_t sid, uint16_t reg, int ok, uint8_t val, uint32_t sta) {
    char buf[96];
    char *p = buf;
    pmif_ro_str(&p, "pmif ch=");  pmif_ro_hex(&p, ch_off, 1);
    pmif_ro_str(&p, " sid=");     pmif_ro_hex(&p, sid, 1);
    pmif_ro_str(&p, " reg=");     pmif_ro_hex(&p, reg, 3);
    pmif_ro_str(&p, " ok=");      pmif_ro_hex(&p, ok ? 1U : 0U, 1);
    pmif_ro_str(&p, " val=");     pmif_ro_hex(&p, val, 2);
    pmif_ro_str(&p, " sta=");     pmif_ro_hex(&p, sta, 8);
    *p = 0;
    fb_line(buf, ok ? 0xFFE2E8F0U : 0xFFF87171U);
}

// Prints: pmif sta ch=%x sta=%08x (raw STA of a SWINF channel, read only)
static void pmif_ro_sta_line(uint32_t ch_off, uint32_t sta) {
    char buf[64];
    char *p = buf;
    pmif_ro_str(&p, "pmif sta ch=");  pmif_ro_hex(&p, ch_off, 1);
    pmif_ro_str(&p, " sta=");         pmif_ro_hex(&p, sta, 8);
    *p = 0;
    fb_line(buf, 0xFFE2E8F0U);
}

static const uint32_t pmif_ro_chan_offs[2] = { 0x00U, 0x80U }; // SWINF_0 and SWINF channel 2
static const uint16_t pmif_ro_e_regs[8] = {
    0x114, 0x121, 0x10E, 0x10B, 0x3E1, 0x155, 0x156, 0x070
};

// Watchdog kick (TOPRGU WDT_RESTART key). Called before every bounded read.
static void pmif_ro_kick(void) {
    mmio_w32(0x1C010008ULL, 0x1971U);
}

static void pmif_read_only_probe(void) {
    fb_line("=== HAKIOS KLIMT PMIF READ-ONLY PROBE ===", 0xFF38BDF8U);
    fb_line("READ-ONLY BUILD: NO PMIC/GPIO/GPU WRITES", 0xFFFACC15U);

    // STA of SWINF channels 0..3 before any access (channel stride 0x40).
    for (uint32_t c = 0; c < 4; c++) {
        pmif_ro_sta_line(c * 0x40U, mmio_r32(PMIF_BASE + 0x0828U + c * 0x40U));
    }

    for (uint32_t k = 0; k < 2; k++) {
        pmif_cur_base = PMIF_BASE;
        pmif_cur_chan_off = pmif_ro_chan_offs[k];

        uint8_t val = 0;
        pmif_ro_kick();
        int ok = pmif_read8(5, 0x0008, &val); // MT6373 CID (sanity)
        pmif_ro_report(pmif_cur_chan_off, 5, 0x0008, ok, val,
                       mmio_r32(PMIF_BASE + 0x0828U + pmif_cur_chan_off));

        for (uint32_t i = 0; i < 8; i++) {
            val = 0;
            pmif_ro_kick();
            ok = pmif_read8(0x0E, pmif_ro_e_regs[i], &val);
            pmif_ro_report(pmif_cur_chan_off, 0x0E, pmif_ro_e_regs[i], ok, val,
                           mmio_r32(PMIF_BASE + 0x0828U + pmif_cur_chan_off));
        }
    }

    fb_line("=== PMIF READ DONE ===", 0xFF38BDF8U);
    fb_line("WARM REBOOT IN 4S (HOLD VOL- FOR FASTBOOT)", 0xFFFACC15U);

    // Keep the watchdog kicked while waiting.
    for (uint32_t t = 0; t < 8; t++) {
        delay_ms(500);
        mmio_w32(0x1C010008ULL, 0x1971U);
    }

    dsb_sy();
    for (uint64_t p = RAMOOPS_RING_BASE; p < RAMOOPS_RING_BASE + 0x10000ULL; p += 64) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    dsb_sy();

    // MediaTek TOPRGU WDT_SWRST warm reset (preserves DRAM ramoops)
    mmio_w32(0x1C010014ULL, 0x1209U);
    dsb_sy();
    delay_ms(500);

    // Fallback PSCI SYSTEM_RESET
    register uint64_t r0 __asm__("x0") = 0x84000009ULL;
    __asm__ volatile("smc #0" : "+r"(r0) :: "memory");
    while (1) __asm__ volatile("wfe");
}
#endif

#ifdef USB_PROBE
// --- Read-only USB (SSUSB / MTU3) bring-up sanity probe (reports/usb/06, step 1) ---
// Reads only; writes nothing to the controller. The MT6379 (Type-C / VBUS / eUSB2
// repeater) over SPMI and the SPM power-domain status are always safe to read. The
// IPPC (0x16703e00) and the MTU3 MAC (0x16701000) live in the ssusb power domain, so
// they are read only when SPM reports that domain on; otherwise the read would fault
// and xnu_early_trap would park with ESR/FAR on the framebuffer.
static int usb_spmi(uint16_t reg, uint8_t *out) {
    *out = 0;
    mmio_w32(0x1C010008ULL, 0x1971U);       // kick WDT
    pmif_cur_base = PMIF_BASE;
    pmif_cur_chan_off = 0;                   // SWINF_0
    return pmif_read8(0x0E, reg, out);       // MT6379 is SPMI slave 0x0e
}

static void usb_probe(void) {
    uint8_t v = 0;
    int ok;

    fb_line("=== HAKIOS KLIMT USB READ-ONLY PROBE ===", 0xFF38BDF8U);
    fb_line("READ-ONLY: SSUSB/MTU3 INHERITED STATE", 0xFFFACC15U);

    // MT6379 (SPMI slave 0x0e): Type-C CC, VBUS ADC, charger status, eUSB2 repeater.
    fb_line("--- MT6379 SPMI 0X0E ---", 0xFFFACC15U);
    ok = usb_spmi(0x041D, &v); fb_kv("CC_STATUS 0X41D:  ", v, 2, ok ? 0xFFE2E8F0U : 0xFFF87171U);
    ok = usb_spmi(0x0470, &v); fb_kv("VBUS_L    0X470:  ", v, 2, ok ? 0xFFE2E8F0U : 0xFFF87171U);
    ok = usb_spmi(0x0471, &v); fb_kv("VBUS_H    0X471:  ", v, 2, ok ? 0xFFE2E8F0U : 0xFFF87171U);
    ok = usb_spmi(0x0121, &v); fb_kv("CHG_IC_ST 0X121:  ", v, 2, ok ? 0xFFE2E8F0U : 0xFFF87171U);
    ok = usb_spmi(0x0601, &v); fb_kv("CHG_PORT  0X601:  ", v, 2, ok ? 0xFFE2E8F0U : 0xFFF87171U);
    ok = usb_spmi(0x0D00, &v); fb_kv("EUSB2_REP 0XD00:  ", v, 2, ok ? 0xFFE2E8F0U : 0xFFF87171U);

    // SPM power domains (always-on block, safe to read).
    fb_line("--- SPM POWER DOMAINS ---", 0xFFFACC15U);
    uint32_t spm_u2 = mmio_r32(0x1C004E1CULL);
    fb_kv("SSUSB-P0 1C004E1C:", spm_u2, 8, 0xFFE2E8F0U);
    int ssusb_on = ((spm_u2 & 0xC0000001U) == 0xC0000001U);
    fb_kv("  SSUSB-P0 ON:    ", (uint64_t)ssusb_on, 1, ssusb_on ? 0xFF4ADE80U : 0xFFF87171U);
    fb_kv("DPPHY-P0 1C004E18:", mmio_r32(0x1C004E18ULL), 8, 0xFFE2E8F0U);

    // IPPC + MAC: only when the ssusb domain is powered (else the read faults).
    if (ssusb_on) {
        mmio_w32(0x1C010008ULL, 0x1971U);
        fb_line("--- IPPC 0X16703E00 ---", 0xFFFACC15U);
        fb_kv("IP_PW_STS1 +0X10: ", mmio_r32(0x16703E10ULL), 8, 0xFFE2E8F0U);
        fb_kv("IP_PW_STS2 +0X14: ", mmio_r32(0x16703E14ULL), 8, 0xFFE2E8F0U);
        fb_kv("IP_CAP     +0X24: ", mmio_r32(0x16703E24ULL), 8, 0xFFE2E8F0U);
        fb_kv("U2_CTRL0   +0X50: ", mmio_r32(0x16703E50ULL), 8, 0xFFE2E8F0U);
        fb_line("--- MTU3 MAC 0X16701000 ---", 0xFFFACC15U);
        fb_kv("IPVER    +0X0A4:  ", mmio_r32(0x167010A4ULL), 8, 0xFFE2E8F0U);
        fb_kv("MISC_CTRL+0XC84:  ", mmio_r32(0x16701C84ULL), 8, 0xFFE2E8F0U);
        fb_kv("DEVCONN  +0X2404: ", mmio_r32(0x16703404ULL), 8, 0xFFE2E8F0U);
    } else {
        fb_line("SSUSB-P0 OFF: SKIP IPPC/MAC (WOULD FAULT)", 0xFFF87171U);
    }

    fb_line("=== USB READ DONE ===", 0xFF38BDF8U);
    fb_line("WARM REBOOT IN 4S (HOLD VOL- FOR FASTBOOT)", 0xFFFACC15U);

    // Keep the watchdog kicked while the report stays on screen.
    for (uint32_t t = 0; t < 8; t++) {
        delay_ms(500);
        mmio_w32(0x1C010008ULL, 0x1971U);
    }

    dsb_sy();
    for (uint64_t p = RAMOOPS_RING_BASE; p < RAMOOPS_RING_BASE + 0x10000ULL; p += 64) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    dsb_sy();

    // MediaTek TOPRGU WDT_SWRST warm reset (preserves DRAM ramoops), PSCI reset fallback.
    mmio_w32(0x1C010014ULL, 0x1209U);
    dsb_sy();
    delay_ms(500);
    register uint64_t r0 __asm__("x0") = 0x84000009ULL;
    __asm__ volatile("smc #0" : "+r"(r0) :: "memory");
    while (1) __asm__ volatile("wfe");
}
#endif /* USB_PROBE */

#ifdef USB_DEV_PROBE
// --- Device-mode re-enumeration probe (reports/usb/02 + 06) ---
// LK hands off with the fastboot gadget soft-connected (SOFT_CONN up, HS). This probe
// drops that D+ pull-up so the host sees a disconnect, re-raises it so the host starts a
// fresh enumeration, then polls EP0 and logs every SETUP packet the host sends. It does
// NOT answer descriptors yet: the milestone is proving we own the controller and receive
// the host's standard requests (the first should decode to 80 06 00 01 .. .. 40 00 =
// GET_DESCRIPTOR DEVICE). Host side: watch `dmesg -w` / `lsusb` for the fastboot device
// (0e8d:201c) dropping and a new device failing to enumerate (-71), then pull ramoops.
#define MTU3_MAC       0x16701000ULL
#define MTU3_IPPC      0x16703E00ULL         // IP power/clock/port control (device reset, power-down, U2_CTRL0)
#define MTU3_EP0CSR    (MTU3_MAC + 0x100)    // b16 TXPKTRDY, b17 SETUP/RXPKTRDY, b20 DATAEND, b22 SETUPEND
#define MTU3_EP0COUNT  (MTU3_MAC + 0x108)    // bytes in the EP0 FIFO (8 for a SETUP packet)
#define MTU3_FIFO0     (MTU3_MAC + 0x300)    // EP0 FIFO (read SETUP as two 32-bit words)
#define MTU3_SPEED     (MTU3_MAC + 0x800)    // [2:0] link speed: 1=FS 2=LS 3=HS 4=SS
#define MTU3_COMMON    (MTU3_MAC + 0x850)    // common USB intr status (reset/suspend/resume)
#define MTU3_POWER     (MTU3_MAC + 0x2404)   // b0 SOFT_CONN, b6 HS_ENABLE, [14:13] HS/FS
#define MTU3_LINKMISC  (MTU3_MAC + 0x2444)   // stock writes 0xa4f0 at HS

static void usb_dev_probe(void) {
    fb_line("=== HAKIOS USB DEVICE PROBE ===", 0xFF38BDF8U);

    // LK hands off a fully HS-trained device-mode link (fetch67: POWER=0x60A1, [14:13]=HS). fetch70
    // proved that resetting the core + rewriting POWER tore that down (POWER=0x4E1, no HS, device just
    // suspended: COMMON=0x1). So DON'T reset/re-PHY -- the only thing LK's *fastboot* gadget leaves
    // unset for us is the EP0/interrupt path. Arm that, then re-enumerate by toggling ONLY SOFT_CONN
    // (bit0), preserving every other POWER bit. Silent; read the result block off the panel/ramoops.

    // Correct MTU3 status/enable offsets, read straight from mtu3_irq + mtu3_ep0_isr disasm:
    //   LV1   : status MAC+0x00, mask +0x04, set-enable +0x08, clear-enable +0x0c
    //           active group bits: bit5 = common-USB, bit4 = USB2
    //   COMMON: status MAC+0x854 (W1C), enable MAC+0x850; bit0 = speed-change / bus reset
    //   USB2  : status MAC+0x241c (W1C), enable MAC+0x2418
    //   EPISR : status MAC+0x80  (W1C), enable MAC+0x84; EP0 TX=bit0, EP0 RX=bit16
    //   EP0CSR: MAC+0x100; SETUPPKTRDY=bit17, SETUPEND=bit22; speed at MAC+0x800 [2:0]

    // 1. Arm the device status/interrupt path without touching the link: clear pending status, then
    //    enable the LV1 groups + common-USB + USB2 + EP0 interrupts. (force_vbus already set by LK.)
    mmio_w32(MTU3_MAC + 0x000U, 0xFFFFFFFFU);   // LV1 status clear (W1C)
    mmio_w32(MTU3_MAC + 0x080U, 0xFFFFFFFFU);   // EPISR status clear
    mmio_w32(MTU3_MAC + 0x700U, 0xFFFFFFFFU);   // QMU status clear
    mmio_w32(MTU3_MAC + 0x241CU, 0xFFFFFFFFU);  // USB2 status clear
    mmio_w32(MTU3_MAC + 0x854U, 0xFFFFFFFFU);   // COMMON status clear (W1C)
    mmio_w32(MTU3_MAC + 0x850U, 0xFFFFFFFFU);   // COMMON_USB_INTR_ENABLE: enable all (incl bit0)
    mmio_w32(MTU3_MAC + 0x008U, 0x37U);         // LV1IESR: enable device-intr groups (b5 common, b4 usb2)
    mmio_w32(MTU3_MAC + 0x088U, 0x10001U);      // EPIESR: enable EP0 TX(b0)+RX(b16)
    mmio_w32(MTU3_MAC + 0x2418U, 0x207U);       // USB2 MAC2 intr enable (reset/suspend/resume)
    dsb_sy();

    // 2. Re-enumerate exactly like stock mtu3_dev_on_off: SOFT_CONN = POWER bits 0 AND 6 together
    //    (0x41), plus the SS-link connect bit at MAC+0x141c b0. Disconnect (clear both), hold ~1 s so
    //    the host tears the device down, then reconnect. All other POWER bits stay as LK left them.
    mmio_w32(MTU3_MAC + 0x141CU, mmio_r32(MTU3_MAC + 0x141CU) & ~0x1U);   // drop SS connect
    mmio_w32(MTU3_POWER, mmio_r32(MTU3_POWER) & ~0x41U);                  // drop SOFT_CONN (b0+b6)
    dsb_sy();
    for (uint32_t t = 0; t < 20; t++) { delay_ms(50); mmio_w32(0x1C010008ULL, 0x1971U); }
    mmio_w32(MTU3_MAC + 0x141CU, mmio_r32(MTU3_MAC + 0x141CU) & ~0x1U);   // keep SS off (HS device)
    mmio_w32(MTU3_POWER, mmio_r32(MTU3_POWER) | 0x41U);                   // raise SOFT_CONN (b0+b6)
    dsb_sy();
    fb_line("POLLING EP0 ~30S...", 0xFFFACC15U);

    uint32_t setups = 0, ep0_or = 0, common_or = 0, usb2_or = 0, lv1_or = 0, epis_or = 0, power_or = 0;
    uint32_t first_w0 = 0, first_w1 = 0, speed_code = 0;
    for (uint32_t i = 0; i < 150000U; i++) {              // ~30 s at 200 us/iter (plus bus latency)
        if ((i & 0x3FFU) == 0) mmio_w32(0x1C010008ULL, 0x1971U);

        power_or |= mmio_r32(MTU3_POWER);
        lv1_or   |= mmio_r32(MTU3_MAC + 0x000U);                 // LV1 status (diag)

        // Common-USB status: bit0 = speed-change / bus reset -> service exactly like the stock ISR.
        uint32_t cu = mmio_r32(MTU3_MAC + 0x854U);
        common_or |= cu;
        if (cu) {
            mmio_w32(MTU3_MAC + 0x854U, cu);                     // W1C
            if (cu & 0x1U) {
                uint32_t s = mmio_r32(MTU3_MAC + 0x800U) & 7U;   // link speed code
                if (s) speed_code = s;
                if (s == 3U || s == 2U) {                        // HS -> LPM stall bits + link housekeeping
                    mmio_w32(MTU3_LINKMISC, 0xA4F0U);
                    mmio_w32(MTU3_POWER, mmio_r32(MTU3_POWER) | 0x6000U);
                }
                mmio_w32(MTU3_MAC + 0x088U, 0x10001U);           // (re)enable EP0 after reset
            }
        }

        uint32_t u2 = mmio_r32(MTU3_MAC + 0x241CU);              // USB2 status
        usb2_or |= u2;
        if (u2) mmio_w32(MTU3_MAC + 0x241CU, u2);                // W1C

        uint32_t es = mmio_r32(MTU3_MAC + 0x080U);               // EPISR status
        epis_or |= es;

        uint32_t csr = mmio_r32(MTU3_EP0CSR);
        ep0_or |= csr;
        if (csr & 0x20000U) {                                    // SETUPPKTRDY (bit 17)
            uint32_t cnt = mmio_r32(MTU3_EP0COUNT);
            uint32_t w0 = mmio_r32(MTU3_FIFO0);                  // bmRequestType, bRequest, wValue
            uint32_t w1 = (cnt > 4U) ? mmio_r32(MTU3_FIFO0) : 0U; // wIndex, wLength
            if (setups == 0U) { first_w0 = w0; first_w1 = w1; }
            setups++;
            // Service the SETUP (stock EP0 ISR's serviced-rxpktrdy write).
            mmio_w32(MTU3_EP0CSR, (csr & 0xFFB4FFFFU) | 0xA0000U);
        }
        if (es) mmio_w32(MTU3_MAC + 0x080U, es);                 // W1C EPISR after reading EP0CSR
        delay_us(200);
    }

    // Compact result -- the only thing that needs reading off the panel.
    fb_kv("SETUPS SEEN:  ", setups, 4, setups ? 0xFF4ADE80U : 0xFFF87171U);
    if (setups) {
        fb_kv("1ST SETUP W0: ", first_w0, 8, 0xFFFDE68AU);          // expect 0X01000680 = GET_DESCRIPTOR DEVICE
        fb_kv("1ST SETUP W1: ", first_w1, 8, 0xFFFDE68AU);
    }
    fb_kv("EP0CSR SEEN:  ", ep0_or, 8, 0xFFE2E8F0U);
    fb_kv("EPISR SEEN:   ", epis_or, 8, 0xFFE2E8F0U);   // bit16 => EP0 RX event reached us
    fb_kv("COMMON SEEN:  ", common_or, 8, 0xFFE2E8F0U); // bit0 => speed-change / bus reset serviced
    fb_kv("USB2 SEEN:    ", usb2_or, 8, 0xFFE2E8F0U);
    fb_kv("LV1 SEEN:     ", lv1_or, 8, 0xFFE2E8F0U);    // bit5 common, bit4 usb2 group fired
    fb_kv("SPEED CODE:   ", speed_code, 1, 0xFFE2E8F0U);// 3 => HS
    fb_kv("POWER NOW:    ", mmio_r32(MTU3_POWER), 8, 0xFFE2E8F0U);

    // Packed, tagged, ramoops-only one-liner: survives and greps out even if Android's boot
    // console wraps most of the ring -- `grep -a HAKUSB fetchNN_ramoops.log`.
    {
        char b[160]; int p = 0;
        for (const char *t = "HAKUSB S="; *t; )  b[p++] = *t++;
        fmt_hex(b + p, setups, 4);               p += 6;
        for (const char *t = " W0="; *t; )       b[p++] = *t++;
        fmt_hex(b + p, first_w0, 8);             p += 10;
        for (const char *t = " W1="; *t; )       b[p++] = *t++;
        fmt_hex(b + p, first_w1, 8);             p += 10;
        for (const char *t = " EP="; *t; )       b[p++] = *t++;
        fmt_hex(b + p, ep0_or, 8);               p += 10;
        for (const char *t = " ES="; *t; )       b[p++] = *t++;
        fmt_hex(b + p, epis_or, 8);              p += 10;
        for (const char *t = " CU="; *t; )       b[p++] = *t++;
        fmt_hex(b + p, common_or, 8);            p += 10;
        for (const char *t = " U2="; *t; )       b[p++] = *t++;
        fmt_hex(b + p, usb2_or, 8);              p += 10;
        for (const char *t = " LV="; *t; )       b[p++] = *t++;
        fmt_hex(b + p, lv1_or, 8);               p += 10;
        for (const char *t = " SP="; *t; )       b[p++] = *t++;
        fmt_hex(b + p, speed_code, 1);           p += 3;
        for (const char *t = " PW="; *t; )       b[p++] = *t++;
        fmt_hex(b + p, mmio_r32(MTU3_POWER), 8); p += 10;
        b[p++] = '\n'; b[p] = 0;
        ramoops_write(b);
    }

    fb_line("WARM REBOOT IN 4S (HOLD VOL-)", 0xFFFACC15U);
    for (uint32_t t = 0; t < 8; t++) { delay_ms(500); mmio_w32(0x1C010008ULL, 0x1971U); }
    dsb_sy();
    for (uint64_t p = RAMOOPS_RING_BASE; p < RAMOOPS_RING_BASE + 0x10000ULL; p += 64)
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    dsb_sy();
    mmio_w32(0x1C010014ULL, 0x1209U);        // TOPRGU WDT_SWRST warm reset (keeps DRAM ramoops)
    dsb_sy();
    delay_ms(500);
    register uint64_t r0 __asm__("x0") = 0x84000009ULL;
    __asm__ volatile("smc #0" : "+r"(r0) :: "memory");
    while (1) __asm__ volatile("wfe");
}
#endif /* USB_DEV_PROBE */

#ifndef PMIF_READ_ONLY
// --- GPIO --- (stock builds only; PMIF_READ_ONLY compiles out all GPIO access)
static uint32_t gpio_get_mode(uint32_t pin) {
    return (mmio_r32(GPIO_MODE(pin)) >> ((pin % 8U) * 4U)) & 0xFU;
}
static void gpio_mode(uint32_t pin, uint32_t m) {
    uint32_t s = (pin % 8U) * 4U;
    mmio_w32(GPIO_MODE(pin) + 8, 0xFU << s);
    if (m) mmio_w32(GPIO_MODE(pin) + 4, (m & 0xFU) << s);
}
static void gpio_dir_out(uint32_t pin, int hi) {
    uint32_t b = 1U << (pin % 32U);
    mmio_w32(GPIO_DOUT(pin) + (hi ? 4 : 8), b);
    mmio_w32(GPIO_DIR(pin) + 4, b);
}
static void gpio_dir_in(uint32_t pin) { mmio_w32(GPIO_DIR(pin) + 8, 1U << (pin % 32U)); }
static void gpio_set(uint32_t pin, int hi) { mmio_w32(GPIO_DOUT(pin) + (hi ? 4 : 8), 1U << (pin % 32U)); }
static int gpio_get(uint32_t pin) { return (mmio_r32(GPIO_DIN(pin)) & (1U << (pin % 32U))) != 0; }

static void bb_xfer(const uint8_t *tx, uint8_t *rx, uint32_t len, uint32_t out_pin, uint32_t in_pin) {
    gpio_set(82, 0);
    delay_us(2);
    for (uint32_t i = 0; i < len; i++) {
        uint8_t o = tx ? tx[i] : 0, in = 0;
        for (int b = 7; b >= 0; b--) {
            gpio_set(out_pin, (o >> b) & 1);
            delay_us(2);
            gpio_set(81, 1);
            delay_us(2);
            in = (uint8_t)((in << 1) | gpio_get(in_pin));
            gpio_set(81, 0);
        }
        if (rx) rx[i] = in;
    }
    delay_us(2);
    gpio_set(82, 1);
}
#endif /* !PMIF_READ_ONLY */

static uint16_t probe_le16(const uint8_t *p) {
    return (uint16_t)p[0] | (uint16_t)p[1] << 8;
}

static int thp_header_checksum_ok(const uint8_t *frame, uint32_t length) {
    if (length < 2) return 0;
    uint32_t sum = 0;
    for (uint32_t i = 0; i < length - 2; i++) sum += frame[i];
    return (uint16_t)sum == probe_le16(frame + length - 2);
}

#ifndef PMIF_READ_ONLY
// Touch (GT9916) bit-bang path over GPIO: stock builds only.
static int goodix_request_frame(uint32_t command_addr, uint32_t frame_addr, uint8_t ack[16],
    uint8_t *frame_state, uint32_t *frame_polls) {
    // Android brl_get_frame_data sends command 0x9005 with arg 0x81; checksum follows the payload.
    uint8_t request[5 + 16] = {
        0xF0, (uint8_t)(command_addr >> 24), (uint8_t)(command_addr >> 16),
        (uint8_t)(command_addr >> 8), (uint8_t)command_addr,
        0x00, 0x00, 0x05, 0x90, 0x81, 0x16, 0x01
    };
    static uint8_t ack_tx[16], state_tx[9], state_rx[9];
    ack_tx[0] = 0xF1; ack_tx[1] = (uint8_t)(command_addr >> 24);
    ack_tx[2] = (uint8_t)(command_addr >> 16); ack_tx[3] = (uint8_t)(command_addr >> 8);
    ack_tx[4] = (uint8_t)command_addr; ack_tx[5] = ack_tx[6] = ack_tx[7] = 0xFF;
    state_tx[0] = 0xF1; state_tx[1] = (uint8_t)(frame_addr >> 24);
    state_tx[2] = (uint8_t)(frame_addr >> 16); state_tx[3] = (uint8_t)(frame_addr >> 8);
    state_tx[4] = (uint8_t)frame_addr; state_tx[5] = state_tx[6] = state_tx[7] = 0xFF; state_tx[8] = 0;
    *frame_state = 0;
    *frame_polls = 0;
    bb_xfer(request, 0, sizeof(request), 83, 84);
    // brl_send_cmd waits for response status 0x80 at byte 1 of cmd_addr.
    int command_acked = 0;
    for (int poll = 0; poll < 6; poll++) {
        bb_xfer(ack_tx, ack, 16, 83, 84);
        if (ack[9] == 0x80) { command_acked = 1; break; }
        delay_us(1000);
    }
    if (!command_acked) return 0;
    // brl_get_frame_data polls one byte at frame_addr; a sign-bit status means a ready frame.
    for (uint32_t poll = 1; poll <= 21; poll++) {
        bb_xfer(state_tx, state_rx, sizeof(state_rx), 83, 84);
        *frame_state = state_rx[8];
        *frame_polls = poll;
        if (*frame_state & 0x80U) return 1;
        delay_us(2000);
    }
    return 0;
}
#endif /* !PMIF_READ_ONLY */

static void gpu_dump_mbox_words(const char *prefix, uint64_t base) {
    for (uint32_t i = 0; i < 8; i++) {
        char label[24];
        for (uint32_t j = 0; j < sizeof(label); j++) label[j] = 0;
        uint32_t j = 0;
        while (prefix[j] && j < 8) { label[j] = prefix[j]; j++; }
        label[j++] = (char)('0' + i);
        label[j++] = ':';
        label[j++] = ' ';
        fb_kv(label, mmio_r32(base + i * 4U), 8, 0xFFE2E8F0U);
    }
}

static void gpu_snapshot(const char *phase) {
    fb_line(phase, 0xFFFACC15U);

    fb_kv("MFG0_PWR:       ", mmio_r32(MFG_RPC_BASE + 0x504), 8, 0xFFE2E8F0U);
    fb_kv("GHPM_RPC_CTRL:  ", mmio_r32(MFG_RPC_BASE + 0x800), 8, 0xFFE2E8F0U);
    fb_kv("GHPM_RPC_STA:   ", mmio_r32(MFG_RPC_BASE + 0x9A4), 8, 0xFFE2E8F0U);
    fb_kv("CLK_CFG6:       ", mmio_r32(CLK_CFG_6_BASE + 0x70), 8, 0xFFE2E8F0U);
    fb_kv("MBOX SEND/INIT: ", ((uint64_t)mmio_r32(MBOX0_REG) << 32) | mmio_r32(MBOX0_REG + 8), 16, 0xFFE2E8F0U);
    fb_kv("MBOX SET/RECV:  ", ((uint64_t)mmio_r32(MBOX0_REG + 4) << 32) | mmio_r32(MBOX0_REG + 0x78), 16, 0xFFE2E8F0U);
    fb_kv("GPUEB MAGIC:    ", mmio_r32(0x4B09FD34ULL), 8, 0xFFE2E8F0U);
    gpu_dump_mbox_words("MBOX TX", MBOX0_SRAM + 16);
    gpu_dump_mbox_words("MBOX RX", MBOX0_SRAM + 0xF0);

    fb_kv("MALI GPU_ID:    ", mmio_r32(MALI_BASE + 0x000), 8, 0xFFE2E8F0U);
    fb_kv("MALI L2_FEAT:   ", mmio_r32(MALI_BASE + 0x004), 8, 0xFFE2E8F0U);
    fb_kv("MALI MEM_FEAT:  ", mmio_r32(MALI_BASE + 0x010), 8, 0xFFE2E8F0U);
    fb_kv("MALI MMU_FEAT:  ", mmio_r32(MALI_BASE + 0x014), 8, 0xFFE2E8F0U);
    fb_kv("MALI AS_PRESENT:", mmio_r32(MALI_BASE + 0x018), 8, 0xFFE2E8F0U);
    fb_kv("MALI JS_PRESENT:", mmio_r32(MALI_BASE + 0x01C), 8, 0xFFE2E8F0U);
    fb_kv("MALI GPU_IRQ:   ", mmio_r32(MALI_BASE + 0x020), 8, 0xFFE2E8F0U);
    fb_kv("MALI GPU_MASK:  ", mmio_r32(MALI_BASE + 0x028), 8, 0xFFE2E8F0U);
    fb_kv("MALI GPU_STATUS:", mmio_r32(MALI_BASE + 0x034), 8, 0xFFE2E8F0U);
    fb_kv("MALI GPU_FAULT: ", mmio_r32(MALI_BASE + 0x03C), 8, 0xFFE2E8F0U);
    fb_kv("MALI GPU_FADDR: ", ((uint64_t)mmio_r32(MALI_BASE + 0x044) << 32) | mmio_r32(MALI_BASE + 0x040), 16, 0xFFE2E8F0U);
    fb_kv("MALI SHADERS:   ", mmio_r32(MALI_BASE + 0x100), 8, 0xFFE2E8F0U);
    fb_kv("MALI TILER:     ", mmio_r32(MALI_BASE + 0x110), 8, 0xFFE2E8F0U);
    fb_kv("MALI L2_PRESENT:", mmio_r32(MALI_BASE + 0x120), 8, 0xFFE2E8F0U);
    fb_kv("MALI STACK:     ", mmio_r32(MALI_BASE + 0x130), 8, 0xFFE2E8F0U);
    fb_kv("MALI L2_READY:  ", mmio_r32(MALI_BASE + 0x160), 8, 0xFFE2E8F0U);
    fb_kv("MALI L2_PWRON:  ", mmio_r32(MALI_BASE + 0x1A0), 8, 0xFFE2E8F0U);
    fb_kv("MALI L2_CFG:    ", mmio_r32(MALI_BASE + 0x048), 8, 0xFFE2E8F0U);
    fb_kv("MALI COHERENCY: ", mmio_r32(MALI_BASE + 0x304), 8, 0xFFE2E8F0U);
    fb_kv("MALI MCU CTRL:  ", mmio_r32(MALI_BASE + 0x700), 8, 0xFFE2E8F0U);
    fb_kv("MALI MCU STATUS:", mmio_r32(MALI_BASE + 0x704), 8, 0xFFE2E8F0U);
    fb_kv("MALI MMU RAW:   ", mmio_r32(MALI_BASE + 0x2000), 8, 0xFFE2E8F0U);
    fb_kv("MALI MMU MASK:  ", mmio_r32(MALI_BASE + 0x2008), 8, 0xFFE2E8F0U);
    fb_kv("MALI MMU STATUS:", mmio_r32(MALI_BASE + 0x200C), 8, 0xFFE2E8F0U);
    fb_kv("MALI AS0 TTBR:  ", ((uint64_t)mmio_r32(MALI_BASE + 0x2404) << 32) | mmio_r32(MALI_BASE + 0x2400), 16, 0xFFE2E8F0U);
    fb_kv("MALI AS0 ATTR:  ", ((uint64_t)mmio_r32(MALI_BASE + 0x240C) << 32) | mmio_r32(MALI_BASE + 0x2408), 16, 0xFFE2E8F0U);
    fb_kv("MALI AS0 CMD:   ", mmio_r32(MALI_BASE + 0x2418), 8, 0xFFE2E8F0U);
    fb_kv("MALI AS0 FAULT: ", mmio_r32(MALI_BASE + 0x241C), 8, 0xFFE2E8F0U);
    fb_kv("MALI AS0 FADDR: ", ((uint64_t)mmio_r32(MALI_BASE + 0x2424) << 32) | mmio_r32(MALI_BASE + 0x2420), 16, 0xFFE2E8F0U);
    fb_kv("MALI AS0 STATUS:", mmio_r32(MALI_BASE + 0x2428), 8, 0xFFE2E8F0U);
    fb_kv("MALI AS0 CFG:   ", ((uint64_t)mmio_r32(MALI_BASE + 0x2434) << 32) | mmio_r32(MALI_BASE + 0x2430), 16, 0xFFE2E8F0U);

    fb_kv("SMMU IDR0/1:    ", ((uint64_t)mmio_r32(MFG_SMMU_BASE) << 32) | mmio_r32(MFG_SMMU_BASE + 4), 16, 0xFFE2E8F0U);
    fb_kv("SMMU IDR2/3:    ", ((uint64_t)mmio_r32(MFG_SMMU_BASE + 8) << 32) | mmio_r32(MFG_SMMU_BASE + 12), 16, 0xFFE2E8F0U);
    fb_kv("SMMU CR0/ACK:   ", ((uint64_t)mmio_r32(MFG_SMMU_BASE + 0x20) << 32) | mmio_r32(MFG_SMMU_BASE + 0x24), 16, 0xFFE2E8F0U);
    fb_kv("SMMU GBPA:      ", mmio_r32(MFG_SMMU_BASE + 0x44), 8, 0xFFE2E8F0U);
    fb_kv("SMMU GERR/N:    ", ((uint64_t)mmio_r32(MFG_SMMU_BASE + 0x60) << 32) | mmio_r32(MFG_SMMU_BASE + 0x64), 16, 0xFFE2E8F0U);
}

#ifdef GPU_CSF
static void gpu_cache_clean(const void *ptr, uint32_t len) {
    uintptr_t p = (uintptr_t)ptr & ~63ULL;
    uintptr_t end = ((uintptr_t)ptr + len + 63ULL) & ~63ULL;
    __asm__ volatile("dsb sy" ::: "memory");
    for (; p < end; p += 64U) __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

static void gpu_cache_invalidate(const void *ptr, uint32_t len) {
    uintptr_t p = (uintptr_t)ptr & ~63ULL;
    uintptr_t end = ((uintptr_t)ptr + len + 63ULL) & ~63ULL;
    __asm__ volatile("dsb sy" ::: "memory");
    for (; p < end; p += 64U) __asm__ volatile("dc ivac, %0" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

static uint64_t gpu_mtk_smc_cache_req(uint64_t arg1, uint64_t arg2, uint64_t *out1, uint64_t *out2, uint64_t *out3) {
    register uint64_t x0 __asm__("x0") = 0xC2000530ULL;
    register uint64_t x1 __asm__("x1") = arg1;
    register uint64_t x2 __asm__("x2") = arg2;
    register uint64_t x3 __asm__("x3") = 0;
    register uint64_t x4 __asm__("x4") = 0;
    register uint64_t x5 __asm__("x5") = 0;
    register uint64_t x6 __asm__("x6") = 0;
    register uint64_t x7 __asm__("x7") = 0;
    __asm__ volatile(
        "smc #0"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
        :
        : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory"
    );
    if (out1) *out1 = x1;
    if (out2) *out2 = x2;
    if (out3) *out3 = x3;
    return x0;
}

static uint32_t gpu_page_hash32(const uint8_t *p) {
    uint32_t h = 2166136261U;
    for (uint32_t i = 0; i < GPU_PAGE_SIZE; i += 4U) {
        uint32_t w = *(const volatile uint32_t *)(p + i);
        h ^= (w & 0xffU); h *= 16777619U;
        h ^= ((w >> 8) & 0xffU); h *= 16777619U;
        h ^= ((w >> 16) & 0xffU); h *= 16777619U;
        h ^= ((w >> 24) & 0xffU); h *= 16777619U;
    }
    return h;
}

static uint32_t gpu_block_idx_to_va(uint32_t idx) {
    if (idx < 16U)  return 0x0000000U + idx * 0x1000U;
    if (idx < 32U)  return 0x0400000U + (idx - 16U) * 0x1000U;
    if (idx < 48U)  return 0x0410000U + (idx - 32U) * 0x1000U;
    if (idx < 80U)  return 0x0800000U + (idx - 48U) * 0x1000U;
    if (idx < 96U)  return 0x0C00000U + (idx - 80U) * 0x1000U;
    if (idx < 160U) return 0x1000000U + (idx - 96U) * 0x1000U;
    if (idx < 224U) return 0x2000000U + (idx - 160U) * 0x1000U;
    return 0x4000000U + (idx - 224U) * 0x1000U;
}

static uint64_t *gpu_alloc_pt_page(void) {
    if (gpu_pt_count >= 16U) return 0;
#ifdef GPU_HIGH_MEM
    uint8_t *page = (uint8_t *)(uintptr_t)(GPU_HIGH_MEM_BASE + (uint64_t)gpu_pt_count * GPU_PAGE_SIZE);
#else
    uint8_t *page = gpu_page_pool[gpu_pt_count];
#endif
    gpu_pt_count++;
    for (uint32_t i = 0; i < GPU_PAGE_SIZE; i++) page[i] = 0;
    gpu_cache_clean(page, GPU_PAGE_SIZE);
    return (uint64_t *)page;
}

static uint64_t *gpu_alloc_page(void) {
    if (gpu_page_count >= GPU_POOL_PAGES) return 0;
#ifdef GPU_HIGH_MEM
    uint8_t *page = (uint8_t *)(uintptr_t)(GPU_HIGH_MEM_BASE + (uint64_t)gpu_page_count * GPU_PAGE_SIZE);
#else
    uint8_t *page = gpu_page_pool[gpu_page_count];
#endif
    gpu_page_count++;
    for (uint32_t i = 0; i < GPU_PAGE_SIZE; i++) page[i] = 0;
    gpu_cache_clean(page, GPU_PAGE_SIZE);
    return (uint64_t *)page;
}

static int gpu_map_page(uint64_t *pgd, uint64_t va, uint64_t pa, uint64_t attr_idx, uint64_t leaf_flags) {
    uint64_t *tbl = pgd;
    for (int lvl = 0; lvl < 3; lvl++) {
        uint32_t idx = (uint32_t)((va >> (39 - lvl * 9)) & 0x1ffU);
        uint64_t desc = tbl[idx];
        if ((desc & 3U) == 0) {
            uint64_t *next = gpu_alloc_pt_page();
            if (!next) return 0;
#ifdef GPU_KBASE_TABLE
            /* Kbase's update_parent_pgds also installs table PAs through entry_set_pte(). */
            tbl[idx] = ((uintptr_t)next & ~0xfffULL) | 0x403ULL;
#else
            tbl[idx] = ((uintptr_t)next & ~0xfffULL) | 3U;
#endif
#if defined(GPU_KBASE_MGM) && 0
            /* Native MGM tags group 0 with bit 63 on each GPU PTE (disabled for no-PBHA test). */
            tbl[idx] |= 1ULL << 63;
#endif
            gpu_cache_clean(&tbl[idx], sizeof(tbl[idx]));
            tbl = next;
        } else {
            tbl = (uint64_t *)(uintptr_t)(desc & 0x0000fffffffff000ULL);
        }
    }
    uint32_t idx = (uint32_t)((va >> 12) & 0x1ffU);
#ifdef GPU_KBASE_ATE
    (void)attr_idx;
    tbl[idx] = (pa & 0x0000fffffffff000ULL) | leaf_flags;
#elif defined(GPU_KBASE_LEAF_RW)
    (void)attr_idx;
    tbl[idx] = (pa & 0x0000fffffffff000ULL) | 0x4c3ULL;
#elif defined(GPU_KBASE_PTE)
    (void)attr_idx;
    tbl[idx] = (pa & 0x0000fffffffff000ULL) | 0x403ULL;
#else
    tbl[idx] = (pa & 0x0000fffffffff000ULL) | (1ULL << 10) | (3ULL << 8) |
        (1ULL << 6) | ((attr_idx & 7ULL) << 2) | 3ULL;
#endif
#if defined(GPU_KBASE_MGM) && 0
    tbl[idx] |= 1ULL << 63;
#endif
    gpu_cache_clean(&tbl[idx], sizeof(tbl[idx]));
    return 1;
}

#ifdef GPU_KBASE_ATE
#define CSF_FW_FLAG_READ       (1U << 0)
#define CSF_FW_FLAG_WRITE      (1U << 1)
#define CSF_FW_FLAG_EXECUTE    (1U << 2)
#define CSF_FW_FLAG_PROTECTED  (1U << 5)
#define CSF_FW_FLAG_CACHE_MASK (3U << 3)
#define CSF_FW_FLAG_CACHED     (1U << 3)
#define CSF_FW_FLAGS_SUPPORTED 0xC000003FU

#define KBASE_REG_GPU_WR       (1U << 2)
#define KBASE_REG_GPU_NX       (1U << 3)
#define KBASE_REG_GPU_RD       (1U << 14)
#define KBASE_REG_PROTECTED    (1U << 19)
#define KBASE_MEMATTR_INDEX_NON_CACHEABLE 5U

static int gpu_kbase_fw_mem_flags(uint32_t fw_flags, uint32_t *mem_flags) {
    if (fw_flags & ~CSF_FW_FLAGS_SUPPORTED) return 0;

    uint32_t flags = 0;
    if (fw_flags & CSF_FW_FLAG_READ) flags |= KBASE_REG_GPU_RD;
    if (fw_flags & CSF_FW_FLAG_WRITE) flags |= KBASE_REG_GPU_WR;
    if (!(fw_flags & CSF_FW_FLAG_EXECUTE)) flags |= KBASE_REG_GPU_NX;
    if (fw_flags & CSF_FW_FLAG_PROTECTED) flags |= KBASE_REG_PROTECTED;

    /* DTS system-coherency=0: coherent firmware cache modes fall back to NONE. */
    uint32_t cache_mode = fw_flags & CSF_FW_FLAG_CACHE_MASK;
    if (cache_mode == CSF_FW_FLAG_CACHED) {
        /* KBASE_MEMATTR_INDEX_IMPL_DEF_CACHE_POLICY is 0. */
    } else {
        flags |= KBASE_MEMATTR_INDEX_NON_CACHEABLE << 16;
    }

    *mem_flags = flags;
    return 1;
}

static uint64_t gpu_kbase_entry_set_ate_l3(uint32_t flags) {
    uint64_t ate = (((uint64_t)(flags >> 16) & 7ULL) << 2) | 0x403ULL;
    if (flags & KBASE_REG_GPU_WR) ate |= 1ULL << 6;
    else if (flags & KBASE_REG_GPU_RD) ate |= 3ULL << 6;
    if (flags & KBASE_REG_GPU_NX) ate |= 1ULL << 54;
    return ate;
}

static int gpu_kbase_ate_selftest(void) {
    static const struct {
        uint32_t fw_flags;
        uint32_t mem_flags;
        uint64_t ate;
    } cases[] = {
        { 0x00000009U, 0x00004008U, 0x00400000000004c3ULL },
        { 0x0000000dU, 0x00004000U, 0x00000000000004c3ULL },
        { 0x8000000bU, 0x0000400cU, 0x0040000000000443ULL },
        { 0x80000009U, 0x00004008U, 0x00400000000004c3ULL },
        { 0x0000002bU, 0x0008400cU, 0x0040000000000443ULL },
        { 0x00000001U, 0x00054008U, 0x00400000000004d7ULL },
        { 0xc000001bU, 0x0005400cU, 0x0040000000000457ULL },
    };

    for (uint32_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        uint32_t mem_flags = 0;
        if (!gpu_kbase_fw_mem_flags(cases[i].fw_flags, &mem_flags) ||
            mem_flags != cases[i].mem_flags ||
            gpu_kbase_entry_set_ate_l3(mem_flags) != cases[i].ate)
            return 0;
    }
    return 1;
}
#endif

static uint32_t gpu_read_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void gpu_dump_walk(uint64_t *pgd, uint64_t va) {
    uint64_t *tbl = pgd;
    for (uint32_t lvl = 0; lvl < 4; lvl++) {
        uint32_t shift = 39U - lvl * 9U;
        uint32_t idx = (uint32_t)((va >> shift) & 0x1ffU);
        uint64_t desc = tbl[idx];
        char label[24] = "PT L0 ENTRY: ";
        label[4] = (char)('0' + lvl);
        fb_kv(label, desc, 16, (desc & 3U) == 3U ? 0xFF4ADE80U : 0xFFF87171U);
        if (lvl == 3 || (desc & 3U) != 3U) return;
        tbl = (uint64_t *)(uintptr_t)(desc & 0x0000fffffffff000ULL);
    }
}

static int gpu_boot_csf(void) {
    const uint8_t *fw = _gpu_fw_start;
    uint64_t fw_size = (uint64_t)(_gpu_fw_end - _gpu_fw_start);
    uint32_t mapped_segs = 0, mapped_pages = 0;
    if (fw_size < 20 || gpu_read_le32(fw) != 0xc3f13a6eU) {
        fb_line("CSF FW BAD MAGIC/SIZE", 0xFFF87171U);
        return 0;
    }
    uint32_t hdr_end = gpu_read_le32(fw + 16);
    if (hdr_end < 20 || hdr_end > fw_size) {
        fb_line("CSF FW BAD HDR END", 0xFFF87171U);
        return 0;
    }
#ifdef GPU_KBASE_ATE
    uint32_t test_flags = 0;
    if (!gpu_kbase_fw_mem_flags(0x0dU, &test_flags) || !gpu_kbase_ate_selftest()) {
        fb_line("KBASE CSF ATE SELFTEST FAIL", 0xFFF87171U);
        return 0;
    }
    fb_kv("KBASE FW MEMFLAGS:", test_flags, 8, 0xFF4ADE80U);
    fb_kv("KBASE FW ATE:", gpu_kbase_entry_set_ate_l3(test_flags), 16, 0xFF4ADE80U);
    uint32_t glb_flags = 0;
    gpu_kbase_fw_mem_flags(0xc000001bU, &glb_flags);
    fb_kv("KBASE GLB MEMFLAGS:", glb_flags, 8, 0xFF4ADE80U);
    fb_kv("KBASE GLB ATE:", gpu_kbase_entry_set_ate_l3(glb_flags), 16, 0xFF4ADE80U);
#endif
    fb_kv("CSF FW SIZE/HDR: ", (fw_size << 32) | hdr_end, 16, 0xFFE2E8F0U);

    /* boot16: canonical upstream mtk_mfg_eb_off (SLEEP-IPI ch2) -> mtk_mfg_eb_on (E2 pulse) */
    {
        uint32_t pwr_init = mmio_r32(MFG_RPC_BASE + 0x504U);
        uint32_t lp_init = mmio_r32(0x4B09FD40ULL);
        fb_kv("B16 INIT 504/LP:", ((uint64_t)pwr_init << 32) | lp_init, 16, 0xFFE2E8F0U);

        if ((pwr_init >> 30) == 3U) {
            if (mmio_r32(MBOX0_REG + 0x78U) & (1U << 2))
                mmio_w32(MBOX0_REG + 0x74U, 1U << 2);
            mmio_w32(MBOX0_SRAM + 0x30U + 0x00U, 0U);          /* event = 0 */
            mmio_w32(MBOX0_SRAM + 0x30U + 0x04U, 0U);          /* state = 0 */
            mmio_w32(MBOX0_SRAM + 0x30U + 0x08U, 0x55667788U); /* magic */
            dsb_sy();
            mmio_w32(MBOX0_REG + 0x04U, 1U << 2);

            uint32_t prev_504 = 0xffffffffU, prev_lp = 0xffffffffU;
            uint32_t tr_us[12], tr_504[12], tr_lp[12], tr_n = 0;
            int off_ok = 0;
            for (uint32_t us = 0; us <= 50000U; us += 10U) {
                uint32_t p504 = mmio_r32(MFG_RPC_BASE + 0x504U);
                uint32_t lp = mmio_r32(0x4B09FD40ULL);
                if (mmio_r32(MBOX0_REG + 0x78U) & (1U << 2))
                    mmio_w32(MBOX0_REG + 0x74U, 1U << 2);
                if ((p504 != prev_504 || lp != prev_lp) && tr_n < 12U) {
                    tr_us[tr_n] = us;
                    tr_504[tr_n] = p504;
                    tr_lp[tr_n] = lp;
                    tr_n++;
                    prev_504 = p504;
                    prev_lp = lp;
                }
                if ((p504 >> 30) == 0U && lp == 0U) { off_ok = 1; break; }
                delay_us(10);
            }
            for (uint32_t i = 0; i < tr_n; i++) {
                fb_kv("B16 OFF US/504: ", ((uint64_t)tr_us[i] << 32) | tr_504[i], 16, 0xFFFACC15U);
                fb_kv("B16 OFF LP/9A4: ", ((uint64_t)tr_lp[i] << 32) | mmio_r32(MFG_RPC_BASE + 0x9A4U), 16, 0xFFE2E8F0U);
            }
            fb_kv("B16 SLEEP OK/504:", ((uint64_t)off_ok << 32) | mmio_r32(MFG_RPC_BASE + 0x504U), 16,
                off_ok ? 0xFF4ADE80U : 0xFFF87171U);
        }

        if ((mmio_r32(MFG_RPC_BASE + 0x504U) >> 30) == 0U) {
            for (uint32_t i = 0; i < 1000U && (mmio_r32(MFG_RPC_BASE + 0x9A4U) & 0x100FFU); i++) delay_us(10);
            mmio_w32(CLK_CFG_6_BASE + 0x78U, 0x800000U);
            dsb_sy();
            mmio_w32(MFG_RPC_BASE + 0x658U, mmio_r32(MFG_RPC_BASE + 0x658U) | 1U);
            mmio_w32(MFG_RPC_BASE + 0x800U, mmio_r32(MFG_RPC_BASE + 0x800U) & ~4U);
            mmio_w32(MFG_RPC_BASE + 0x800U, mmio_r32(MFG_RPC_BASE + 0x800U) | 4U);
            mmio_w32(MFG_RPC_BASE + 0x658U, mmio_r32(MFG_RPC_BASE + 0x658U) & ~1U);

            uint32_t tr_us[16], tr_9a4[16], tr_504[16], tr_n = 0;
            uint32_t prev_9a4 = 0xffffffffU, prev_504 = 0xffffffffU;
            int on_ok = 0;
            for (uint32_t us = 0; us <= 10000U; us += (us < 200U ? 1U : 10U)) {
                uint32_t s = mmio_r32(MFG_RPC_BASE + 0x9A4U);
                uint32_t p504 = mmio_r32(MFG_RPC_BASE + 0x504U);
                uint32_t lp = mmio_r32(0x4B09FD40ULL);
                if ((s != prev_9a4 || p504 != prev_504) && tr_n < 16U) {
                    tr_us[tr_n] = us;
                    tr_9a4[tr_n] = s;
                    tr_504[tr_n] = p504;
                    tr_n++;
                    prev_9a4 = s;
                    prev_504 = p504;
                }
                if ((p504 >> 30) == 3U && lp == 1U) { on_ok = 1; break; }
                delay_us(us < 200U ? 1U : 10U);
            }
            for (uint32_t i = 0; i < tr_n; i++) {
                fb_kv("B16 ON US/9A4:  ", ((uint64_t)tr_us[i] << 32) | tr_9a4[i], 16, 0xFFFACC15U);
                fb_kv("B16 ON 504/LP:  ", ((uint64_t)tr_504[i] << 32) | mmio_r32(0x4B09FD40ULL), 16, 0xFFE2E8F0U);
            }
            fb_kv("B16 EB_ON OK/504:", ((uint64_t)on_ok << 32) | mmio_r32(MFG_RPC_BASE + 0x504U), 16,
                on_ok ? 0xFF4ADE80U : 0xFFF87171U);
        }

        if ((mmio_r32(MFG_RPC_BASE + 0x504U) >> 30) != 3U) {
            fb_line("B16 SKIP GPU (MFG0 OFF)", 0xFFF87171U);
            return 0;
        }
    }

    /* boot18 Step 2: GPU soft reset 0x101 + wait */
    mmio_w32(MALI_BASE + 0x024, 0xffffffffU);
    mmio_w32(MALI_BASE + 0x030, 0x101U);
    int reset_ok = 0;
    for (uint32_t i = 0; i < 10000; i++) {
        if (mmio_r32(MALI_BASE + 0x020) & (1U << 8)) { reset_ok = 1; break; }
        delay_us(10);
    }
    fb_kv("GPU RESET IRQ/OK:", ((uint64_t)mmio_r32(MALI_BASE + 0x020) << 32) | reset_ok,
        16, reset_ok ? 0xFF4ADE80U : 0xFFF87171U);
    mmio_w32(MALI_BASE + 0x024, 0xffffffffU);

    /* boot18 Step 3: CMD_POWER_CONTROL(0) -> wait -> CMD_POWER_CONTROL(1) -> wait */
    {
        uint32_t eb_magic = mmio_r32(0x4B09FD34ULL);
        for (uint32_t pstate = 0; pstate <= 1U; pstate++) {
            if (mmio_r32(MBOX0_REG + 0x78U) & (1U << 1))
                mmio_w32(MBOX0_REG + 0x74U, 1U << 1);
            mmio_w32(MBOX0_SRAM + 16U + 0x00U, eb_magic);
            mmio_w32(MBOX0_SRAM + 16U + 0x04U, 6U);
            mmio_w32(MBOX0_SRAM + 16U + 0x08U, 0U);
            mmio_w32(MBOX0_SRAM + 16U + 0x0CU, 0U);
            mmio_w32(MBOX0_SRAM + 16U + 0x10U, pstate);
            mmio_w32(MBOX0_SRAM + 16U + 0x14U, 0U);
            mmio_w32(MBOX0_SRAM + 16U + 0x18U, 0U);
            mmio_w32(MBOX0_SRAM + 16U + 0x1CU, 0U);
            dsb_sy();
            mmio_w32(MBOX0_REG + 0x04U, 1U << 1);
            int ok = 0;
            uint32_t ret = 0;
            for (uint32_t i = 0; i < 5000U; i++) {
                if (mmio_r32(MBOX0_REG + 0x78U) & (1U << 1)) {
                    ret = mmio_r32(MBOX0_SRAM + 0xF0U + 0x10U);
                    mmio_w32(MBOX0_REG + 0x74U, 1U << 1);
                    ok = 1;
                    break;
                }
                delay_us(10);
            }
            fb_kv(pstate ? "B18 PWR1 OK/RET:" : "B18 PWR0 OK/RET:", ((uint64_t)ok << 32) | ret, 16,
                ok ? 0xFF4ADE80U : 0xFFF87171U);
        }
        uint64_t rpc_on_mask = 0;
        for (uint32_t idx = 0; idx <= 37U; idx++) {
            if ((mmio_r32(MFG_RPC_BASE + 0x500U + idx * 4U) >> 30) == 3U)
                rpc_on_mask |= (1ULL << idx);
        }
        fb_kv("B18 RPC ON MASK:", rpc_on_mask, 16, 0xFFFACC15U);
    }

    uint32_t smmu_cr0 = mmio_r32(MFG_SMMU_BASE + 0x20);
    uint32_t smmu_gbpa = mmio_r32(MFG_SMMU_BASE + 0x44);
    if (smmu_cr0 & 1U) {
        mmio_w32(MFG_SMMU_BASE + 0x20, smmu_cr0 & ~1U);
        for (uint32_t i = 0; i < 10000 && (mmio_r32(MFG_SMMU_BASE + 0x24) & 1U); i++) delay_us(10);
    }
    if (smmu_gbpa & (1U << 20)) {
        mmio_w32(MFG_SMMU_BASE + 0x44, (1U << 31) | (smmu_gbpa & ~(1U << 20)));
        for (uint32_t i = 0; i < 10000 && (mmio_r32(MFG_SMMU_BASE + 0x44) & (1U << 31)); i++) delay_us(10);
    }
    fb_kv("SMMU BYPASS CR0:", mmio_r32(MFG_SMMU_BASE + 0x20), 8, 0xFFE2E8F0U);
    fb_kv("SMMU BYPASS GBPA:", mmio_r32(MFG_SMMU_BASE + 0x44), 8, 0xFFE2E8F0U);

    mmio_w32(MALI_BASE + 0x304, 0U); /* COHERENCY_ENABLE = NONE */
    /* Do not clobber L2_CONFIG (0x048); 0x340..0x348 are SYSC_ALLOC, not ASN_HASH */
    fb_kv("L2_CFG RESET:   ", mmio_r32(MALI_BASE + 0x048), 8, 0xFFE2E8F0U);
    mmio_w32(MALI_BASE + 0x1a0, 1U);
    int l2_ok = 0;
    for (uint32_t i = 0; i < 10000; i++) {
        if (mmio_r32(MALI_BASE + 0x160) & 1U) { l2_ok = 1; break; }
        delay_us(10);
    }
    fb_kv("L2 READY/OK:    ", ((uint64_t)mmio_r32(MALI_BASE + 0x160) << 32) | l2_ok,
        16, l2_ok ? 0xFF4ADE80U : 0xFFF87171U);
    if (!l2_ok) return 0;

    gpu_pt_count = 0;
    gpu_page_count = 16U; /* reserve 0..15 (64 KiB) for page tables */
    gpu_shared_iface = 0;
    uint8_t *gpu_fw_410 = 0, *gpu_fw_log = 0, *gpu_fw_202f = 0, *gpu_fw_2030 = 0, *gpu_fw_2033 = 0;
#ifdef GPU_HIGH_MEM
    uint8_t *fw_block = (uint8_t *)(uintptr_t)(GPU_HIGH_MEM_BASE + 16ULL * GPU_PAGE_SIZE);
#else
    uint8_t *fw_block = gpu_page_pool[16];
#endif
    uint32_t fw_block_pages = 240U;
    for (uint32_t i = 0; i < fw_block_pages * GPU_PAGE_SIZE; i++) fw_block[i] = 0U;
    uint64_t *pgd = gpu_alloc_pt_page();
    if (!pgd) { fb_line("CSF PAGE POOL EMPTY (PGD)", 0xFFF87171U); return 0; }
    uint32_t off = 20;
    while (off + 4U <= hdr_end) {
        uint32_t ehdr = gpu_read_le32(fw + off);
        if (ehdr == 0) break;
        uint32_t etype = ehdr & 0xffU;
        uint32_t esize = (ehdr >> 8) & 0xfffffU;
        if (esize < 4U || (uint64_t)off + esize > hdr_end) {
            fb_kv("BAD FW ENTRY OFF:", off, 8, 0xFFF87171U); return 0;
        }
        if (etype == 0 && esize >= 32U) {
            uint32_t flags = gpu_read_le32(fw + off + 4U);
            uint32_t va_start = gpu_read_le32(fw + off + 8U);
            uint32_t va_end = gpu_read_le32(fw + off + 12U);
            uint32_t data_start = gpu_read_le32(fw + off + 16U);
            uint32_t data_end = gpu_read_le32(fw + off + 20U);
            if (va_end <= va_start || (data_end > data_start && data_end > fw_size)) {
                fb_kv("BAD FW SEGMENT:", off, 8, 0xFFF87171U); return 0;
            }
            if (flags & CSF_FW_FLAG_PROTECTED) {
                fb_kv("SKIP PROT SEG:  ", va_start, 8, 0xFFFACC15U);
                off += esize;
                continue;
            }
            uint64_t sec_off_pa = 0;
            uint64_t leaf_flags = 0;
            if (va_start == 0x000000U)      { sec_off_pa = 0x00000ULL; leaf_flags = 0x4D7ULL | (1ULL << 54); }
            else if (va_start == 0x400000U) { sec_off_pa = 0x10000ULL; leaf_flags = 0x4C3ULL | (1ULL << 54); }
            else if (va_start == 0x410000U) { sec_off_pa = 0x20000ULL; leaf_flags = 0x4C3ULL | (1ULL << 54); }
            else if (va_start == 0x800000U) { sec_off_pa = 0x30000ULL; leaf_flags = 0x4D7ULL; }
            else if (va_start == 0xC00000U) { sec_off_pa = 0x50000ULL; leaf_flags = 0x4D7ULL | (1ULL << 54); }
            else if (va_start == 0x1000000U){ sec_off_pa = 0x60000ULL; leaf_flags = 0x4C3ULL | (1ULL << 54); }
            else if (va_start == 0x2000000U){ sec_off_pa = 0xA0000ULL; leaf_flags = 0x443ULL | (1ULL << 54); }
            else if (va_start == 0x4000000U){ sec_off_pa = 0xE0000ULL; leaf_flags = 0x65BULL | (1ULL << 54); }
            else { fb_kv("UNEXPECTED SEG: ", va_start, 8, 0xFFF87171U); return 0; }
            fb_kv("FW SEG VA/ATE:  ", ((uint64_t)va_start << 32) | (leaf_flags & 0xffffffffULL) | ((leaf_flags >> 54) << 16), 16, 0xFF4ADE80U);
            uint64_t data_len = data_end > data_start ? data_end - data_start : 0;
            for (uint64_t va = va_start & ~0xfffULL; va < va_end; va += GPU_PAGE_SIZE) {
                uint64_t page_off = va - (va_start & ~0xfffULL);
                uint8_t *page = fw_block + sec_off_pa + page_off;
                uint64_t seg_off = va - va_start;
                if (seg_off < data_len) {
                    uint64_t n = data_len - seg_off;
                    if (n > GPU_PAGE_SIZE) n = GPU_PAGE_SIZE;
                    const uint8_t *src = fw + data_start + seg_off;
                    for (uint32_t i = 0; i < n; i++) page[i] = src[i];
                }
                if (!gpu_map_page(pgd, va, (uintptr_t)page, 0ULL, leaf_flags)) {
                    fb_kv("CSF MAP PAGE FAIL:", va, 16, 0xFFF87171U); return 0;
                }
                if (va == 0x4000000ULL) gpu_shared_iface = page;
                if (va == 0x410000ULL) gpu_fw_410 = page;
                if (va == 0x411000ULL) gpu_fw_log = page;
                if (va == 0x202f000ULL) gpu_fw_202f = page;
                if (va == 0x2030000ULL) gpu_fw_2030 = page;
                if (va == 0x2033000ULL) gpu_fw_2033 = page;
                mapped_pages++;
            }
            gpu_page_count = 16U + fw_block_pages;
            mapped_segs++;
        }
        off += esize;
    }
    if (mapped_segs == 0 || !gpu_shared_iface) {
        fb_kv("CSF SEGS/SHARED BAD:", ((uint64_t)mapped_segs << 32) | (gpu_shared_iface != 0), 16, 0xFFF87171U);
        return 0;
    }
    {
        uint64_t *l1 = (uint64_t *)(uintptr_t)(pgd[0] & 0x0000fffffffff000ULL);
        uint64_t *l2 = (uint64_t *)(uintptr_t)(l1[0] & 0x0000fffffffff000ULL);
        uint64_t *l3 = (uint64_t *)(uintptr_t)(l2[0] & 0x0000fffffffff000ULL);
        fb_kv("L3 VA0 ENTRY:   ", l3[0], 16, l3[0] ? 0xFF4ADE80U : 0xFFF87171U);
    }
    for (uint32_t i = 0; i < gpu_page_count; i++) {
#ifdef GPU_HIGH_MEM
        gpu_cache_clean((const void *)(uintptr_t)(GPU_HIGH_MEM_BASE + (uint64_t)i * GPU_PAGE_SIZE), GPU_PAGE_SIZE);
#else
        gpu_cache_clean(gpu_page_pool[i], GPU_PAGE_SIZE);
#endif
    }
    fb_kv("CSF SEGS/PAGES: ", ((uint64_t)mapped_segs << 32) | mapped_pages, 16, 0xFF4ADE80U);
    fb_kv("CSF POOL/SHARED:", ((uint64_t)gpu_page_count << 32) | ((uintptr_t)gpu_shared_iface >> 12), 16, 0xFFE2E8F0U);
#ifdef GPU_HIGH_MEM
    fb_kv("HIGH POOL BASE: ", GPU_HIGH_MEM_BASE, 16, 0xFFE2E8F0U);
    fb_kv("HIGH POOL END:  ", GPU_HIGH_MEM_BASE + (uint64_t)GPU_POOL_PAGES * GPU_PAGE_SIZE, 16, 0xFFE2E8F0U);
#endif

    mmio_w32(MALI_BASE + 0x2430, 0x62000006U);
    mmio_w32(MALI_BASE + 0x2434, 0U);
    mmio_w32(MALI_BASE + 0x2400, (uint32_t)(uintptr_t)pgd);
    mmio_w32(MALI_BASE + 0x2404, (uint32_t)((uintptr_t)pgd >> 32));
    mmio_w32(MALI_BASE + 0x2408, 0x888d8f88U);
    mmio_w32(MALI_BASE + 0x240c, 0x00084c8dU);
    __asm__ volatile("dsb sy; isb" ::: "memory");
    mmio_w32(MALI_BASE + 0x2418, 1U);
    int as_update_ok = 0;
    for (uint32_t i = 0; i < 10000; i++) {
        if ((mmio_r32(MALI_BASE + 0x2428) & 1U) == 0U) { as_update_ok = 1; break; }
        delay_us(10);
    }
    fb_kv("AS0 UPDATE/OK:  ", ((uint64_t)mmio_r32(MALI_BASE + 0x2428) << 32) | as_update_ok,
        16, as_update_ok ? 0xFF4ADE80U : 0xFFF87171U);
    gpu_dump_walk(pgd, 0ULL);          /* fault VA reported by Kbase: verify zero-page path */
    fb_line("WALK FAULT PAGE VA 0x801000", 0xFFFACC15U);
    gpu_dump_walk(pgd, 0x801000ULL);    /* fault 0x801FC0 belongs to this mapped page */
    gpu_dump_walk(pgd, 0x4000000ULL);   /* CSF global interface */
    gpu_dump_walk(pgd, 0x400000ULL);    /* firmware code/data */
    gpu_snapshot("CSF AFTER MMU UPDATE, BEFORE MCU");

    mmio_w32(MALI_BASE + 0x024, 0xffffffffU);
    mmio_w32(MALI_BASE + 0x2004, 0xffffffffU);
    __asm__ volatile("dsb sy; isb" ::: "memory");
    {
        uint64_t *l1 = (uint64_t *)(uintptr_t)(pgd[0] & 0x0000fffffffff000ULL);
        uint64_t *l2 = (uint64_t *)(uintptr_t)(l1[0] & 0x0000fffffffff000ULL);
        volatile uint64_t *l3_800 = (volatile uint64_t *)(uintptr_t)(l2[4] & 0x0000fffffffff000ULL);
        uint64_t cur_el = 0, sctlr = 0, mair = 0, par_pgd = 0, par_l3 = 0;
        __asm__ volatile("mrs %0, CurrentEL" : "=r"(cur_el));
        __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
        __asm__ volatile("mrs %0, mair_el1" : "=r"(mair));
        __asm__ volatile("at s1e1r, %1; isb; mrs %0, par_el1" : "=r"(par_pgd) : "r"((uintptr_t)pgd));
        __asm__ volatile("at s1e1r, %1; isb; mrs %0, par_el1" : "=r"(par_l3) : "r"((uintptr_t)l3_800));
        fb_kv("CPU EL/SCTLR:   ", ((cur_el & 0xffULL) << 32) | (sctlr & 0xffffffffULL), 16, 0xFFFACC15U);
        fb_kv("CPU MAIR_EL1:   ", mair, 16, 0xFFFACC15U);
        fb_kv("PAR PGD / L3:   ", (par_pgd & 0xffffffffULL) | ((par_l3 & 0xffffffffULL) << 32), 16, 0xFFFACC15U);
        fb_kv("DIAG L3_800[0]: ", l3_800[0], 16, 0xFFFACC15U);
        fb_kv("DIAG L3_800[1]: ", l3_800[1], 16, 0xFFFACC15U);
        fb_kv("DIAG MMU RAWCLR:", mmio_r32(MALI_BASE + 0x2000), 8, 0xFFFACC15U);

        /* Variant 2B: clean/invalidate L3 page, then bypass D-cache (SCTLR_EL1.C=0) to write L3_800[1] directly to DRAM */
        uint64_t l3_val = l3_800[1];
        volatile uint64_t *l3_slot = &l3_800[1];
        gpu_cache_clean((const void *)(uintptr_t)l3_800, GPU_PAGE_SIZE);
        __asm__ volatile(
            "mrs x10, sctlr_el1\n"
            "bic x11, x10, #4\n"
            "msr sctlr_el1, x11\n"
            "isb\n"
            "str %1, [%0]\n"
            "dsb sy\n"
            "msr sctlr_el1, x10\n"
            "isb\n"
            :: "r"(l3_slot), "r"(l3_val) : "x10", "x11", "memory");
    }
    /* Re-clean all pool pages right before MCU start after all CPU diagnostic reads */
    for (uint32_t i = 0; i < gpu_page_count; i++) {
#ifdef GPU_HIGH_MEM
        gpu_cache_clean((const void *)(uintptr_t)(GPU_HIGH_MEM_BASE + (uint64_t)i * GPU_PAGE_SIZE), GPU_PAGE_SIZE);
#else
        gpu_cache_clean(gpu_page_pool[i], GPU_PAGE_SIZE);
#endif
    }
    __asm__ volatile("dsb sy; isb" ::: "memory");
    /* boot5 v1: readback vectors DW0..3 and code DW0..1 before cache clean */
    fb_kv("VEC DW0/1:      ", ((uint64_t)gpu_read_le32(fw_block) << 32) | gpu_read_le32(fw_block + 4U), 16, 0xFFE2E8F0U);
    fb_kv("VEC DW2/3:      ", ((uint64_t)gpu_read_le32(fw_block + 8U) << 32) | gpu_read_le32(fw_block + 12U), 16, 0xFFE2E8F0U);
    fb_kv("CODE DW0/1:     ", ((uint64_t)gpu_read_le32(fw_block + 0x30000U) << 32) | gpu_read_le32(fw_block + 0x30004U), 16, 0xFFE2E8F0U);
    /* Clear GLB_REQ at shared_PA + 0x2000 BEFORE hashing & cache clean */
    *(volatile uint32_t *)(gpu_shared_iface + 0x2000U) = 0U;
    uint32_t pre_hash[240];
    for (uint32_t p = 0; p < fw_block_pages; p++) {
        pre_hash[p] = gpu_page_hash32(fw_block + p * GPU_PAGE_SIZE);
    }

    /* Step 4: dc civac on all 240 data pages and all PT pages, dsb sy, GPU_COMMAND=0x3304 */
    for (uint32_t i = 0; i < gpu_pt_count; i++) {
#ifdef GPU_HIGH_MEM
        gpu_cache_clean((const void *)(uintptr_t)(GPU_HIGH_MEM_BASE + (uint64_t)i * GPU_PAGE_SIZE), GPU_PAGE_SIZE);
#else
        gpu_cache_clean(gpu_page_pool[i], GPU_PAGE_SIZE);
#endif
    }
    gpu_cache_clean(fw_block, fw_block_pages * GPU_PAGE_SIZE);
    __asm__ volatile("dsb sy; isb" ::: "memory");
    mmio_w32(MALI_BASE + 0x024, (1U << 17));
    mmio_w32(MALI_BASE + 0x030, 0x3304U);
    for (uint32_t i = 0; i < 1000; i++) {
        if (mmio_r32(MALI_BASE + 0x020) & (1U << 17)) break;
        delay_us(10);
    }
    fb_kv("PRE-MCU FLUSH:  ", ((uint64_t)mmio_r32(MALI_BASE + 0x020) << 32) | mmio_r32(MALI_BASE + 0x034), 16, 0xFFE2E8F0U);

    /* boot6: dump GPU_CONTROL 0x000..0x0FC and MCU 0x700..0x73C right before AUTO */
    for (uint32_t off = 0x000U; off < 0x100U; off += 4U) {
        fb_kv("REG 000 OFF/VAL:", ((uint64_t)off << 32) | mmio_r32(MALI_BASE + off), 16, 0xFFE2E8F0U);
    }
    for (uint32_t off = 0x700U; off < 0x740U; off += 4U) {
        fb_kv("REG 700 OFF/VAL:", ((uint64_t)off << 32) | mmio_r32(MALI_BASE + off), 16, 0xFFE2E8F0U);
    }
    for (uint32_t off = 0xF00U; off <= 0xF0CU; off += 4U) {
        fb_kv("REG F00 OFF/VAL:", ((uint64_t)off << 32) | mmio_r32(MALI_BASE + off), 16, 0xFFE2E8F0U);
    }
    fb_kv("RPC 658/800:    ", ((uint64_t)mmio_r32(MFG_RPC_BASE + 0x658U) << 32) | mmio_r32(MFG_RPC_BASE + 0x800U), 16, 0xFFE2E8F0U);
    for (uint32_t off = 0x00U; off < 0x80U; off += 4U) {
        fb_kv("PROBE GPR O/V:  ", ((uint64_t)(0x0d00U + off) << 32) | mmio_r32(0x4B09FD00ULL + off), 16, 0xFFE2E8F0U);
    }
    fb_kv("ASN L2CFG/H0:   ", ((uint64_t)mmio_r32(MALI_BASE + 0x048U) << 32) | mmio_r32(MALI_BASE + 0x2C0U), 16, 0xFFE2E8F0U);
    fb_kv("ASN H1/H2:      ", ((uint64_t)mmio_r32(MALI_BASE + 0x2C4U) << 32) | mmio_r32(MALI_BASE + 0x2C8U), 16, 0xFFE2E8F0U);
    /* Step 5/6: Record timestamp and start MCU with MCU_CONTROL = 2 (AUTO) */
    uint32_t pre_mcu_sta = mmio_r32(MALI_BASE + 0x0704);
    uint64_t cntfrq = 0, t0 = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(cntfrq));
    if (!cntfrq) cntfrq = 13000000ULL;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(t0));
    mmio_w32(MALI_BASE + 0x0700, 2U);
    uint32_t post_mcu_ctrl = mmio_r32(MALI_BASE + 0x0700);

    /* Step 7a: Tight us-resolution loop for first 5ms to catch exact 1->3 transition */
    struct {
        uint32_t t_us;
        uint32_t sta;
        uint32_t glb_ver;
        uint32_t asfault;
        uint64_t faddr;
        uint32_t irq;
    } poll_log[32];
    uint32_t log_n = 0;
    uint32_t prev_sta = 0xffffffffU, prev_ver = 0xffffffffU, prev_asf = 0xffffffffU, prev_irq = 0xffffffffU;
    uint32_t halt_us = 0xffffffffU;
    uint32_t final_ver = 0, final_sta = 0;
    uint64_t t5ms = (cntfrq * 5000ULL) / 1000000ULL;
    for (;;) {
        uint64_t now = 0;
        __asm__ volatile("mrs %0, cntpct_el0" : "=r"(now));
        uint64_t dt = now - t0;
        uint32_t t_us = (uint32_t)((dt * 1000000ULL) / cntfrq);
        uint32_t sta = mmio_r32(MALI_BASE + 0x0704);
        uint32_t irq = mmio_r32(MALI_BASE + 0x020);
        uint32_t asf = mmio_r32(MALI_BASE + 0x241C);
        final_sta = sta;
        if (sta == 3U && halt_us == 0xffffffffU) halt_us = t_us;
        if (sta != prev_sta || irq != prev_irq || asf != prev_asf) {
            if (log_n < 16U) {
                poll_log[log_n].t_us = t_us;
                poll_log[log_n].sta = sta;
                poll_log[log_n].glb_ver = 0U;
                poll_log[log_n].asfault = asf;
                poll_log[log_n].faddr = ((uint64_t)mmio_r32(MALI_BASE + 0x2424) << 32) | mmio_r32(MALI_BASE + 0x2420);
                poll_log[log_n].irq = irq;
                log_n++;
            }
            prev_sta = sta; prev_irq = irq; prev_asf = asf;
        }
        if (dt >= t5ms) break;
    }
    /* Step 7b: Regular ~1ms polling up to 1s if still ENABLED */
    if (final_sta != 3U) {
        for (uint32_t ms = 5U; ms <= 1000U; ms++) {
            uint64_t now = 0;
            __asm__ volatile("mrs %0, cntpct_el0" : "=r"(now));
            uint32_t t_us = (uint32_t)(((now - t0) * 1000000ULL) / cntfrq);
            gpu_cache_invalidate(gpu_shared_iface, 64U);
            uint32_t glb_ver = gpu_read_le32(gpu_shared_iface);
            uint32_t sta = mmio_r32(MALI_BASE + 0x0704);
            uint32_t asf = mmio_r32(MALI_BASE + 0x241C);
            uint64_t faddr = ((uint64_t)mmio_r32(MALI_BASE + 0x2424) << 32) | mmio_r32(MALI_BASE + 0x2420);
            uint32_t irq = mmio_r32(MALI_BASE + 0x020);
            final_ver = glb_ver;
            final_sta = sta;
            if (sta == 3U && halt_us == 0xffffffffU) halt_us = t_us;
            int changed = (sta != prev_sta || glb_ver != prev_ver || asf != prev_asf || irq != prev_irq);
            int periodic = ((ms % 100U) == 0U || ms == 1000U);
            if ((changed || periodic) && log_n < 32U) {
                poll_log[log_n].t_us = t_us;
                poll_log[log_n].sta = sta;
                poll_log[log_n].glb_ver = glb_ver;
                poll_log[log_n].asfault = asf;
                poll_log[log_n].faddr = faddr;
                poll_log[log_n].irq = irq;
                log_n++;
            }
            prev_sta = sta; prev_ver = glb_ver; prev_asf = asf; prev_irq = irq;
            if (glb_ver != 0U) break;
            if (sta == 3U && ms >= 15U) break;
            delay_us(1000U);
        }
    }
    fb_kv("PRE/POST MCU SC:", ((uint64_t)pre_mcu_sta << 32) | post_mcu_ctrl, 16, 0xFFE2E8F0U);
    fb_kv("MCU HALT_US:    ", halt_us, 8, halt_us == 0xffffffffU ? 0xFF4ADE80U : 0xFFFACC15U);
    for (uint32_t i = 0; i < log_n; i++) {
        fb_kv("POLL T_US/STA:  ", ((uint64_t)poll_log[i].t_us << 32) | poll_log[i].sta, 16,
            poll_log[i].glb_ver ? 0xFF4ADE80U : (poll_log[i].sta == 3U ? 0xFFF87171U : 0xFFFACC15U));
        fb_kv("POLL VER/IRQ:   ", ((uint64_t)poll_log[i].glb_ver << 32) | poll_log[i].irq, 16, 0xFFE2E8F0U);
        if (poll_log[i].asfault || poll_log[i].faddr) {
            fb_kv("POLL ASF/FADDR: ", ((uint64_t)poll_log[i].asfault << 32) | (poll_log[i].faddr & 0xffffffffULL), 16, 0xFFF87171U);
        }
    }

    /* Post-poll GPU L2+LSC flush (0x3304) + dc ivac across all 240 pages */
    mmio_w32(MALI_BASE + 0x024, (1U << 17));
    mmio_w32(MALI_BASE + 0x030, 0x3304U);
    for (uint32_t i = 0; i < 1000; i++) {
        if (mmio_r32(MALI_BASE + 0x020) & (1U << 17)) break;
        delay_us(10);
    }
    fb_kv("POST-MCU FLUSH: ", ((uint64_t)mmio_r32(MALI_BASE + 0x020) << 32) | mmio_r32(MALI_BASE + 0x034), 16, 0xFFE2E8F0U);
    gpu_cache_invalidate(fw_block, fw_block_pages * GPU_PAGE_SIZE);
    __asm__ volatile("dsb sy; isb" ::: "memory");

    final_ver = gpu_read_le32(gpu_shared_iface);
    fb_kv("MCU FINAL ST/VR:", ((uint64_t)final_sta << 32) | final_ver, 16,
        (final_sta == 1U && final_ver != 0U) ? 0xFF4ADE80U : 0xFFF87171U);
    gpu_snapshot("CSF AFTER MCU BOOT POLL");

    /* Page-diff across all 240 pages */
    uint32_t diff_cnt = 0;
    for (uint32_t p = 0; p < fw_block_pages; p++) {
        uint32_t h1 = gpu_page_hash32(fw_block + p * GPU_PAGE_SIZE);
        if (h1 != pre_hash[p]) {
            uint32_t pva = gpu_block_idx_to_va(p);
            if (diff_cnt < 24U) {
                fb_kv("DIFF VA/PRE:    ", ((uint64_t)pva << 32) | pre_hash[p], 16, 0xFF4ADE80U);
                fb_kv("DIFF VA/POST:   ", ((uint64_t)pva << 32) | h1, 16, 0xFF4ADE80U);
            }
            diff_cnt++;
        }
    }
    fb_kv("DIFF PAGE COUNT:", diff_cnt, 8, diff_cnt ? 0xFF4ADE80U : 0xFFF87171U);

    for (uint32_t off = 0; off < 0x20; off += 4) {
        fb_kv("SHARED DW:      ", ((uint64_t)off << 32) | gpu_read_le32(gpu_shared_iface + off), 16, 0xFFE2E8F0U);
    }
    for (uint32_t off = 0; off < 0x20; off += 4) {
        fb_kv("SHARED IN DW:   ", ((uint64_t)off << 32) | gpu_read_le32(gpu_shared_iface + 0x2000U + off), 16, 0xFFE2E8F0U);
    }
    for (uint32_t off = 0; off < 0x20; off += 4) {
        fb_kv("SHARED OUT DW:  ", ((uint64_t)off << 32) | gpu_read_le32(gpu_shared_iface + 0x6000U + off), 16, 0xFFE2E8F0U);
    }
    {
        /* Stack VA 0x2035F00..0x2036100 -> fw_block + 0xA0000 + 0x35F00..0x36100 */
        uint32_t stk_nz = 0;
        const uint8_t *stk = fw_block + 0xD5F00U;
        for (uint32_t off = 0; off < 0x200U; off += 4U) {
            uint32_t w = gpu_read_le32(stk + off);
            if (w != 0U) {
                if (stk_nz < 16U) fb_kv("STACK NZ VA/W:  ", ((uint64_t)(0x02035F00U + off) << 32) | w, 16, 0xFF4ADE80U);
                stk_nz++;
            }
        }
        fb_kv("STACK NZ COUNT: ", stk_nz, 8, stk_nz ? 0xFF4ADE80U : 0xFFE2E8F0U);
    }
    fb_kv("FW COREDUMP/SP: ",
        ((uint64_t)(gpu_fw_410 ? gpu_read_le32(gpu_fw_410 + 0x418) : 0) << 32) |
        (gpu_fw_202f ? gpu_read_le32(gpu_fw_202f + 0xd18) : 0), 16, 0xFFE2E8F0U);
    if (gpu_fw_2030) {
        fb_kv("FW BSS 03B0/4BC:",
            ((uint64_t)gpu_read_le32(gpu_fw_2030 + 0x3b0) << 32) | gpu_read_le32(gpu_fw_2030 + 0x4bc),
            16, 0xFFE2E8F0U);
    }
    if (gpu_fw_2033) {
        fb_kv("FW BSS 3C30/C5C:",
            ((uint64_t)gpu_read_le32(gpu_fw_2033 + 0xc30) << 32) | gpu_read_le32(gpu_fw_2033 + 0xc5c),
            16, 0xFFE2E8F0U);
        fb_kv("FW BSS 3C34/C64:",
            ((uint64_t)gpu_read_le32(gpu_fw_2033 + 0xc34) << 32) | gpu_read_le32(gpu_fw_2033 + 0xc64),
            16, 0xFFE2E8F0U);
    }
    if (gpu_fw_log) {
        fb_kv("FW LOG HDR:     ", ((uint64_t)gpu_read_le32(gpu_fw_log) << 32) | gpu_read_le32(gpu_fw_log + 4), 16, 0xFFE2E8F0U);
    }

    /* boot19: global_init_on_boot (verbatim from r49 src_mali_kbase_csf_firmware.c & global_init) */
    if (final_sta == 1U && final_ver != 0U) {
        volatile uint32_t *glb_in  = (volatile uint32_t *)(gpu_shared_iface + 0x2000U);
        uint8_t *glb_out = gpu_shared_iface + 0x6000U;
        uint32_t core_mask = mmio_r32(MALI_BASE + 0x100U); /* SHADERS_PRESENT */
        uint32_t cfg_mask = 0x0001000EU; /* ALLOC_EN(4) | PWROFF(8) | PROGRESS(2) | EVICTION(0x10000) */
        fb_kv("B19 PRE SH/84:  ", ((uint64_t)core_mask << 32) | glb_in[0x84U / 4U], 16, 0xFFE2E8F0U);
        fb_kv("B19 PRE 88/94:  ", ((uint64_t)glb_in[0x88U / 4U] << 32) | glb_in[0x94U / 4U], 16, 0xFFE2E8F0U);

        gpu_cache_invalidate(glb_out, 64U);
        uint32_t ack0 = gpu_read_le32(glb_out);
        uint32_t req = (glb_in[0] & ~cfg_mask) | ((ack0 & cfg_mask) ^ cfg_mask);

        glb_in[0x18U / 4U] = core_mask;    /* GLB_ALLOC_EN_LO */
        glb_in[0x1CU / 4U] = 0U;           /* GLB_ALLOC_EN_HI */
        glb_in[0x14U / 4U] = 0x0013D620U;  /* GLB_PWROFF_TIMER: 100ms @ 13MHz, SYSTEM_TIMESTAMP */
        glb_in[0x88U / 4U] = (glb_in[0x88U / 4U] & ~1U) | 1U; /* GLB_PWROFF_TIMER_CONFIG no_modifier=1 */
        glb_in[0x10U / 4U] = 0x00002710U;  /* GLB_PROGRESS_TIMER: 10000 */
        glb_in[0x84U / 4U] = glb_in[0x84U / 4U] & ~(1U << 9); /* GLB_IDLE_TIMER_CONFIG SLEEP_ON_IDLE=0 */
        glb_in[0x90U / 4U] = 0x03197500U;  /* GLB_EVICTION_TIMER: 4000ms @ 13MHz, SYSTEM_TIMESTAMP */
        glb_in[0x94U / 4U] = (glb_in[0x94U / 4U] & ~1U) | 1U; /* GLB_EVICTION_TIMER_CONFIG no_modifier=1 */
        glb_in[0x04U / 4U] = 0x44810F1EU;  /* GLB_ACK_IRQ_MASK from r49 global_init */
        glb_in[0x00U / 4U] = req;          /* GLB_REQ */
        gpu_cache_clean((const void *)glb_in, 0x1000U);
        __asm__ volatile("dsb sy; isb" ::: "memory");

        fb_kv("B19 REQ/ACK0:   ", ((uint64_t)req << 32) | ack0, 16, 0xFFFACC15U);
        uint64_t tb0 = 0;
        __asm__ volatile("mrs %0, cntpct_el0" : "=r"(tb0));
        mmio_w32(MALI_BASE + 0x80000U, 1U); /* kbase_csf_ring_doorbell(0) */

        struct {
            uint32_t t_us;
            uint32_t ack;
            uint32_t sh_rdy;
        } b19_tr[16];
        uint32_t b19_n = 0, prev_ack = 0xffffffffU, prev_sh = 0xffffffffU;
        uint32_t ack_cur = 0, sh_cur = 0;
        int glb_ok = 0;
        for (uint32_t us = 0; us <= 500000U; us += (us < 2000U ? 20U : 1000U)) {
            uint64_t now = 0;
            __asm__ volatile("mrs %0, cntpct_el0" : "=r"(now));
            uint32_t t_us = (uint32_t)(((now - tb0) * 1000000ULL) / cntfrq);
            gpu_cache_invalidate(glb_out, 64U);
            ack_cur = gpu_read_le32(glb_out);
            sh_cur = mmio_r32(MALI_BASE + 0x140U); /* SHADER_READY */
            if ((ack_cur != prev_ack || sh_cur != prev_sh) && b19_n < 16U) {
                b19_tr[b19_n].t_us = t_us;
                b19_tr[b19_n].ack = ack_cur;
                b19_tr[b19_n].sh_rdy = sh_cur;
                b19_n++;
                prev_ack = ack_cur;
                prev_sh = sh_cur;
            }
            if ((ack_cur & cfg_mask) == (req & cfg_mask)) { glb_ok = 1; break; }
            delay_us(us < 2000U ? 20U : 1000U);
        }
        for (uint32_t i = 0; i < b19_n; i++) {
            fb_kv("B19 TR US/ACK:  ", ((uint64_t)b19_tr[i].t_us << 32) | b19_tr[i].ack, 16, 0xFFFACC15U);
            fb_kv("B19 TR SH_RDY:  ", b19_tr[i].sh_rdy, 8, 0xFF4ADE80U);
        }
        fb_kv("B19 OK/MCU_STA: ", ((uint64_t)glb_ok << 32) | mmio_r32(MALI_BASE + 0x0704U), 16,
            glb_ok ? 0xFF4ADE80U : 0xFFF87171U);
        fb_kv("B19 SH/TIL RDY: ", ((uint64_t)mmio_r32(MALI_BASE + 0x140U) << 32) | mmio_r32(MALI_BASE + 0x150U), 16,
            mmio_r32(MALI_BASE + 0x140U) ? 0xFF4ADE80U : 0xFFF87171U);
        gpu_cache_invalidate(glb_out, 0x1000U);
        for (uint32_t off = 0; off < 0x20U; off += 4U) {
            fb_kv("B19 OUT DW:     ", ((uint64_t)off << 32) | gpu_read_le32(glb_out + off), 16, 0xFFE2E8F0U);
        }

        /* Extended page-diff after global_init_on_boot */
        mmio_w32(MALI_BASE + 0x024, (1U << 17));
        mmio_w32(MALI_BASE + 0x030, 0x3304U);
        for (uint32_t i = 0; i < 1000U; i++) {
            if (mmio_r32(MALI_BASE + 0x020) & (1U << 17)) break;
            delay_us(10);
        }
        gpu_cache_invalidate(fw_block, fw_block_pages * GPU_PAGE_SIZE);
        __asm__ volatile("dsb sy; isb" ::: "memory");
        uint32_t diff2 = 0;
        for (uint32_t p = 0; p < fw_block_pages; p++) {
            uint32_t h1 = gpu_page_hash32(fw_block + p * GPU_PAGE_SIZE);
            if (h1 != pre_hash[p]) {
                if (diff2 < 24U) fb_kv("B19 DIFF VA/H1: ", ((uint64_t)gpu_block_idx_to_va(p) << 32) | h1, 16, 0xFF4ADE80U);
                diff2++;
            }
        }
        fb_kv("B19 DIFF COUNT: ", diff2, 8, 0xFF4ADE80U);

        /* Second sample after 10ms to check shader poweroff timer stability */
        delay_ms(10);
        gpu_cache_invalidate(glb_out, 64U);
        fb_kv("B19 +10MS ST/SH:", ((uint64_t)mmio_r32(MALI_BASE + 0x0704U) << 32) | mmio_r32(MALI_BASE + 0x140U), 16, 0xFFE2E8F0U);
        fb_kv("B19 +10MS ACK:  ", gpu_read_le32(glb_out), 8, 0xFFE2E8F0U);
    }
    return final_sta == 1U || final_sta == 3U;
}
#endif

#ifndef SPRINGBOARD_PROBE_CALL
void klimt_boot_entry(uint64_t fdt_ptr, uint64_t load_pa) {
    (void)fdt_ptr; (void)load_pa;
    uint32_t wdt = mmio_r32(0x1C010000ULL);
    mmio_w32(0x1C010008ULL, 0x1971U); // WDT kick
#if defined(PMIF_READ_ONLY) || defined(USB_PROBE)
    (void)wdt;
#else
    // Disable WDT first (stock builds only; read-only builds leave WDT config alone)
    mmio_w32(0x1C010000ULL, (wdt & ~1U) | 0x22000000U);
#endif

    fb_clear();
    psci_cpu_on(0x300, (uint64_t)(uintptr_t)&_secondary_entry);

#ifdef USB_PROBE
    // Read-only USB/SSUSB sanity probe; ends with a warm reboot and never returns.
    usb_probe();
#elif defined(USB_DEV_PROBE)
    // Device-mode re-enumeration probe; logs the EP0 SETUP stream, then warm reboots.
    usb_dev_probe();
#elif defined(PMIF_READ_ONLY)
    // Read-only PMIF report; ends with a warm reboot and never returns.
    pmif_read_only_probe();
#else
#ifdef GPU_ONLY
    fb_line("=== KLIMT GPU-ONLY PROBE ===", 0xFF38BDF8U);
#else
    fb_line("=== HAKIOS KLIMT HARDWARE PROBE ===", 0xFF38BDF8U);

    // 1. SPMI + MT6373: test write & print full 32-bit STA after write on ch 0..3
    fb_line("--- 1. SPMI PMIF & MT6373 ---", 0xFFFACC15U);
    uint8_t vaud0 = 0, vaud1 = 0, vcn0 = 0, vcn1 = 0, cid = 0;
    uint32_t sta_w = 0;
    pmif_cur_base = 0x1C01A000ULL;
    pmif_cur_chan_off = 0; // SWINF_0
    pmif_read8(5, 0x0008, &cid);
    fb_kv("MT6373 CID:       ", cid, 2, cid ? 0xFF4ADE80U : 0xFFF87171U);

    pmif_read8(5, 0x1B87, &vaud0);
    pmif_read8(5, 0x1C23, &vcn0);
    fb_kv("VAUD18 BEFORE:    ", vaud0, 2, 0xFFE2E8F0U);
    fb_kv("VCN33_3 BEFORE:   ", vcn0, 2, 0xFFE2E8F0U);

    pmif_write8(5, 0x1B87, vaud0 | 1U, &sta_w);
    fb_kv("VAUD18 WR STA:    ", sta_w, 8, (sta_w & (1U << 18)) ? 0xFFF87171U : 0xFFE2E8F0U);
    pmif_write8(5, 0x1C23, vcn0 | 1U, &sta_w);
    fb_kv("VCN33_3 WR STA:   ", sta_w, 8, (sta_w & (1U << 18)) ? 0xFFF87171U : 0xFFE2E8F0U);

    pmif_read8(5, 0x1B87, &vaud1);
    pmif_read8(5, 0x1C23, &vcn1);
    fb_kv("VAUD18 AFTER:     ", vaud1, 2, (vaud1 & 1) ? 0xFF4ADE80U : 0xFFF87171U);
    fb_kv("VCN33_3 AFTER:    ", vcn1, 2, (vcn1 & 1) ? 0xFF4ADE80U : 0xFFF87171U);

    // 2. TOUCH GPIO & GOODIX GT9916
    fb_line("--- 2. TOUCH GPIO & GT9916 ---", 0xFFFACC15U);
    fb_kv("MODE RST(3):  ", gpio_get_mode(3), 1, 0xFFE2E8F0U);
    fb_kv("MODE INT(7):  ", gpio_get_mode(7), 1, 0xFFE2E8F0U);
    fb_kv("MODE CLK(81): ", gpio_get_mode(81), 1, 0xFFE2E8F0U);
    fb_kv("MODE CS(82):  ", gpio_get_mode(82), 1, 0xFFE2E8F0U);
    fb_kv("MODE MOSI(83):", gpio_get_mode(83), 1, 0xFFE2E8F0U);
    fb_kv("MODE MISO(84):", gpio_get_mode(84), 1, 0xFFE2E8F0U);

    gpio_mode(7, 0); gpio_dir_in(7);
    gpio_mode(3, 0); gpio_dir_out(3, 0);
    delay_ms(15);
    gpio_set(3, 1);
    delay_ms(150);

    gpio_mode(81, 0); gpio_mode(82, 0); gpio_mode(83, 0); gpio_mode(84, 0);
    gpio_dir_out(82, 1); gpio_dir_out(81, 0); gpio_dir_out(83, 0); gpio_dir_in(84);

    uint8_t wr_cmd[6] = { 0xF0, 0x00, 0x00, 0xC9, 0x00, 0x01 };
    bb_xfer(wr_cmd, 0, 6, 83, 84);
    uint8_t rd_cmd[9] = { 0xF1, 0x00, 0x00, 0xC9, 0x00, 0xFF, 0xFF, 0xFF, 0x00 };
    uint8_t rd_buf[9] = { 0 };
    bb_xfer(rd_cmd, rd_buf, 9, 83, 84);
    fb_kv("C900 ATT0: ", rd_buf[8], 2, (rd_buf[8] == 1) ? 0xFF4ADE80U : 0xFFF87171U);

    uint8_t fw_cmd[16] = { 0xF1, 0x00, 0x01, 0x00, 0x14, 0xFF, 0xFF, 0xFF };
    uint8_t fw_buf[16] = { 0 };
    bb_xfer(fw_cmd, fw_buf, 16, 83, 84);
    uint64_t fw_pack = 0;
    for (int i = 0; i < 8; i++) fw_pack = (fw_pack << 8) | fw_buf[8 + i];
    fb_kv("FW ATT0:   ", fw_pack, 16, 0xFFE2E8F0U);

    // Read IC_INFO (0x10070) to get command_address and touch_address
    uint8_t ic_len_cmd[10] = { 0xF1, 0x00, 0x01, 0x00, 0x70, 0xFF, 0xFF, 0xFF, 0, 0 };
    uint8_t ic_len_buf[10] = { 0 };
    bb_xfer(ic_len_cmd, ic_len_buf, 10, 83, 84);
    uint32_t ic_len = (uint32_t)ic_len_buf[8] | ((uint32_t)ic_len_buf[9] << 8);
    uint32_t cmd_addr = 0, frame_addr = 0, touch_addr = 0x10308U, info_off = 0;
    uint32_t frame_seg0 = 0, frame_seg1 = 0, frame_seg2 = 0;
    int have_frame_layout = 0;
    if (ic_len >= 64 && ic_len <= 512) {
        static uint8_t ic_tx[8 + 512], ic_rx[8 + 512];
        for (uint32_t i = 0; i < 8 + ic_len; i++) ic_tx[i] = 0;
        ic_tx[0] = 0xF1; ic_tx[1] = 0x00; ic_tx[2] = 0x01; ic_tx[3] = 0x00; ic_tx[4] = 0x70;
        ic_tx[5] = 0xFF; ic_tx[6] = 0xFF; ic_tx[7] = 0xFF;
        bb_xfer(ic_tx, ic_rx, 8 + ic_len, 83, 84);
        const uint8_t *info = ic_rx + 8;
        uint32_t off = 2 + 16 + 10 + 4;
        for (int i = 0; i < 5 && off < ic_len; i++) off += 1 + 2U * info[off];
        if (off + 48 <= ic_len) {
            info_off = off;
            cmd_addr = (uint32_t)info[off] | ((uint32_t)info[off+1]<<8) | ((uint32_t)info[off+2]<<16) | ((uint32_t)info[off+3]<<24);
            frame_addr = (uint32_t)info[off+24] | ((uint32_t)info[off+25]<<8) | ((uint32_t)info[off+26]<<16) | ((uint32_t)info[off+27]<<24);
            touch_addr = (uint32_t)info[off+44] | ((uint32_t)info[off+45]<<8) | ((uint32_t)info[off+46]<<16) | ((uint32_t)info[off+47]<<24);
            // Android's brl_get_ic_info copies the IC_INFO tail as one fixed block: its
            // frame lengths at struct offsets c3/c5/c7 are +0x1c/+0x1e/+0x20 from cmd_addr.
            frame_seg0 = (uint32_t)info[off+28] | ((uint32_t)info[off+29] << 8);
            frame_seg1 = (uint32_t)info[off+30] | ((uint32_t)info[off+31] << 8);
            frame_seg2 = (uint32_t)info[off+32] | ((uint32_t)info[off+33] << 8);
            have_frame_layout = 1;
        }
    }
    fb_kv("CMD/TOUCH ADDR: ", ((uint64_t)cmd_addr << 32) | touch_addr, 16, 0xFFE2E8F0U);
    fb_kv("FRAME ADDR:     ", frame_addr, 8, 0xFFE2E8F0U);
    fb_kv("IC OFF/LEN:     ", ((uint64_t)info_off << 32) | ic_len, 16, 0xFFE2E8F0U);
    fb_kv("FRAME SEGS:     ", ((uint64_t)frame_seg0 << 32) | ((uint64_t)frame_seg1 << 16) | frame_seg2,
        16, 0xFFE2E8F0U);

    if (cmd_addr) {
        // Mirror goodix_htc_enable(true): len/cmd/args followed by the Android module's trailing checksum.
        uint8_t c1[5 + 16] = { 0xF0, (uint8_t)(cmd_addr>>24), (uint8_t)(cmd_addr>>16), (uint8_t)(cmd_addr>>8), (uint8_t)cmd_addr,
                               0x00, 0x00, 0x06, 0x90, 0x01, 0x01, 0x98, 0x00 };
        bb_xfer(c1, 0, 21, 83, 84);
        delay_ms(50);
        uint8_t ack_tx[8 + 8] = { 0xF1, (uint8_t)(cmd_addr>>24), (uint8_t)(cmd_addr>>16), (uint8_t)(cmd_addr>>8), (uint8_t)cmd_addr, 0xFF, 0xFF, 0xFF };
        uint8_t ack_rx[8 + 8] = { 0 };
        bb_xfer(ack_tx, ack_rx, 16, 83, 84);
        uint64_t ack1 = 0;
        for (int i = 0; i < 8; i++) ack1 = (ack1 << 8) | ack_rx[8 + i];
        fb_kv("C1 ACK[0..7]:   ", ack1, 16, 0xFFE2E8F0U);

        uint8_t c2[5 + 16] = { 0xF0, (uint8_t)(cmd_addr>>24), (uint8_t)(cmd_addr>>16), (uint8_t)(cmd_addr>>8), (uint8_t)cmd_addr,
                               0x00, 0x00, 0x05, 0x91, 0x00, 0x96, 0x00 };
        bb_xfer(c2, 0, 21, 83, 84);
        delay_ms(50);
        bb_xfer(ack_tx, ack_rx, 16, 83, 84);
        uint64_t ack2 = 0;
        for (int i = 0; i < 8; i++) ack2 = (ack2 << 8) | ack_rx[8 + i];
        fb_kv("C2 ACK[0..7]:   ", ack2, 16, 0xFFE2E8F0U);
    }

    enum { FRAME_ROWS = 18, FRAME_COLS = 39, FRAME_NODES = FRAME_ROWS * FRAME_COLS, FRAME_PACKET_BYTES = 2500 };
    const uint32_t matrix_offset = 8U + frame_seg0 + frame_seg1 + frame_seg2;
    int matrix_layout_ok = have_frame_layout && matrix_offset <= FRAME_PACKET_BYTES - FRAME_NODES * 2U;
    static uint8_t f_base_tx[8 + FRAME_PACKET_BYTES], f_base_rx[8 + FRAME_PACKET_BYTES];
    static uint8_t f_cur_tx[8 + FRAME_PACKET_BYTES], f_cur_rx[8 + FRAME_PACKET_BYTES];
    for (uint32_t i = 0; i < sizeof(f_base_tx); i++) { f_base_tx[i] = 0; f_cur_tx[i] = 0; }
    f_base_tx[0] = 0xF1; f_base_tx[1] = (uint8_t)(frame_addr>>24); f_base_tx[2] = (uint8_t)(frame_addr>>16);
    f_base_tx[3] = (uint8_t)(frame_addr>>8); f_base_tx[4] = (uint8_t)frame_addr;
    f_base_tx[5] = 0xFF; f_base_tx[6] = 0xFF; f_base_tx[7] = 0xFF;
    for (int i = 0; i < 8; i++) f_cur_tx[i] = f_base_tx[i];

    // Request a fresh idle frame before capturing the baseline, as Android does for every THP sample.
    static uint8_t base_request_ack[16];
    uint8_t base_frame_state = 0;
    uint32_t base_frame_polls = 0;
    int base_request_ok = cmd_addr && goodix_request_frame(cmd_addr, frame_addr, base_request_ack,
        &base_frame_state, &base_frame_polls);
    uint64_t base_ack_word = 0;
    for (int i = 0; i < 8; i++) base_ack_word = (base_ack_word << 8) | base_request_ack[8 + i];
    fb_kv("BASE REQ ACK:   ", base_ack_word, 16, base_request_ack[9] == 0x80 ? 0xFF4ADE80U : 0xFFF87171U);
    fb_kv("BASE FRAME:     ", ((uint64_t)base_frame_state << 32) | base_frame_polls, 16,
        base_request_ok ? 0xFF4ADE80U : 0xFFF87171U);
    bb_xfer(f_base_tx, f_base_rx, sizeof(f_base_rx), 83, 84);
    uint8_t f_clr[6] = { 0xF0, (uint8_t)(frame_addr>>24), (uint8_t)(frame_addr>>16), (uint8_t)(frame_addr>>8), (uint8_t)frame_addr, 0x00 };
    bb_xfer(f_clr, 0, 6, 83, 84);
    uint64_t fh0 = 0, fh1 = 0;
    for (int i = 0; i < 8; i++) { fh0 = (fh0 << 8) | f_base_rx[8 + i]; fh1 = (fh1 << 8) | f_base_rx[16 + i]; }
    fb_kv("FBASE[0..7]:    ", fh0, 16, 0xFFE2E8F0U);
    fb_kv("FBASE[8..15]:   ", fh1, 16, 0xFFE2E8F0U);
    uint32_t frame_len = probe_le16(f_base_rx + 11);
    uint32_t header_sum = 0, header_ck = 0;
    int base_header_ok = base_request_ok && have_frame_layout && frame_seg0 >= 2 && frame_seg0 <= FRAME_PACKET_BYTES;
    if (base_header_ok) {
        for (uint32_t i = 0; i < frame_seg0 - 2U; i++) header_sum += f_base_rx[8 + i];
        header_ck = probe_le16(f_base_rx + 8 + frame_seg0 - 2U);
        base_header_ok = thp_header_checksum_ok(f_base_rx + 8, frame_seg0);
    }
    if (frame_len && matrix_offset + FRAME_NODES * 2U > frame_len) matrix_layout_ok = 0;
    if (!base_header_ok) matrix_layout_ok = 0;
    fb_kv("FRAME LEN/OFF:  ", ((uint64_t)frame_len << 32) | matrix_offset, 16, 0xFFE2E8F0U);
    fb_kv("HDR SUM/CK:     ", ((uint64_t)(header_sum & 0xffffU) << 16) | header_ck, 8,
        base_header_ok && ((header_sum & 0xffffU) == header_ck) ? 0xFF4ADE80U : 0xFFF87171U);
    fb_kv("MATRIX LAYOUT:  ", matrix_layout_ok, 1, matrix_layout_ok ? 0xFF4ADE80U : 0xFFF87171U);
    uint32_t base_nonzero = 0;
    uint16_t base_max = 0;
    if (matrix_layout_ok) {
        for (uint32_t n = 0; n < FRAME_NODES; n++) {
            uint32_t i = matrix_offset + n * 2U;
            uint16_t v = (uint16_t)f_base_rx[8 + i] | (uint16_t)f_base_rx[8 + i + 1] << 8;
            if (v) base_nonzero++;
            if (v > base_max) base_max = v;
        }
    }
    fb_kv("BASE NZ/MAX:    ", ((uint64_t)base_nonzero << 32) | base_max, 16, 0xFFE2E8F0U);

    static uint8_t coord_tx[8 + 18], coord_rx[8 + 18];
    coord_tx[0] = 0xF1; coord_tx[1] = (uint8_t)(touch_addr>>24); coord_tx[2] = (uint8_t)(touch_addr>>16);
    coord_tx[3] = (uint8_t)(touch_addr>>8); coord_tx[4] = (uint8_t)touch_addr;
    coord_tx[5] = 0xFF; coord_tx[6] = 0xFF; coord_tx[7] = 0xFF;
    uint8_t coord_clear[6] = { 0xF0, (uint8_t)(touch_addr>>24), (uint8_t)(touch_addr>>16),
        (uint8_t)(touch_addr>>8), (uint8_t)touch_addr, 0 };
    fb_line("TOUCH SCREEN NOW (~15S)...", 0xFFFACC15U);
    uint32_t coord_reports = 0, seen_fnz = 0, bad_frame_headers = 0, seen_int1 = 0, best_idx = 0;
    int32_t best_diff = 0;
    int16_t best_cur = 0, best_base = 0;
    static uint16_t peak_diff[FRAME_NODES], row_peak[FRAME_ROWS], col_peak[FRAME_COLS];
    static int16_t peak_base[FRAME_NODES], peak_value[FRAME_NODES];
    // This bare-metal image has no C runtime to clear .bss; initialize diagnostic state explicitly.
    for (uint32_t n = 0; n < FRAME_NODES; n++) {
        peak_diff[n] = 0;
        peak_base[n] = peak_value[n] = 0;
    }
    for (uint32_t i = 0; i < FRAME_ROWS; i++) row_peak[i] = 0;
    for (uint32_t i = 0; i < FRAME_COLS; i++) col_peak[i] = 0;
    uint64_t frame_request_ack = 0;
    uint32_t frame_request_ok = 0;
    uint8_t last_frame_state = 0;
    uint32_t last_frame_polls = 0;
    for (int p = 0; p < 2; p++) {
        if (gpio_get(7)) seen_int1++;
        int request_ready = 0;
        if (cmd_addr) {
            static uint8_t request_ack[16];
            request_ready = goodix_request_frame(cmd_addr, frame_addr, request_ack,
                &last_frame_state, &last_frame_polls);
            if (request_ready) frame_request_ok++;
            if (p == 0) {
                for (int i = 0; i < 8; i++) frame_request_ack = (frame_request_ack << 8) | request_ack[8 + i];
                fb_kv("FRAME REQ ACK:  ", frame_request_ack, 16, request_ack[9] == 0x80 ? 0xFF4ADE80U : 0xFFF87171U);
            }
        }
        if (!request_ready) { delay_ms(50); continue; }
        bb_xfer(coord_tx, coord_rx, sizeof(coord_rx), 83, 84);
        if (coord_rx[8] != 0) {
            coord_reports++;
            if (coord_reports <= 3) {
                uint64_t hdr = 0, point = 0;
                for (int i = 0; i < 8; i++) { hdr = (hdr << 8) | coord_rx[8 + i]; point = (point << 8) | coord_rx[16 + i]; }
                fb_kv("COORD HDR:      ", hdr, 16, 0xFF4ADE80U);
                fb_kv("COORD P0:       ", point, 16, 0xFF4ADE80U);
            }
            bb_xfer(coord_clear, 0, sizeof(coord_clear), 83, 84);
        }
        bb_xfer(f_cur_tx, f_cur_rx, sizeof(f_cur_rx), 83, 84);
        if (f_cur_rx[8] != 0) {
            seen_fnz++;
            int current_header_ok = have_frame_layout && frame_seg0 >= 2 && frame_seg0 <= FRAME_PACKET_BYTES &&
                thp_header_checksum_ok(f_cur_rx + 8, frame_seg0);
            bb_xfer(f_clr, 0, 6, 83, 84);
            if (!current_header_ok) bad_frame_headers++;
            if (!matrix_layout_ok || !current_header_ok) { delay_ms(50); continue; }
            for (uint32_t node = 0; node < FRAME_NODES; node++) {
                uint32_t i = matrix_offset + node * 2U;
                int16_t bv = (int16_t)((uint16_t)f_base_rx[8 + i] | ((uint16_t)f_base_rx[8 + i + 1] << 8));
                int16_t cv = (int16_t)((uint16_t)f_cur_rx[8 + i] | ((uint16_t)f_cur_rx[8 + i + 1] << 8));
                int32_t d = (int32_t)cv - (int32_t)bv;
                int32_t ad = d < 0 ? -d : d;
                if (ad > peak_diff[node]) {
                    peak_diff[node] = ad > 65535 ? 65535 : (uint16_t)ad;
                    peak_base[node] = bv;
                    peak_value[node] = cv;
                }
                uint32_t row = node / FRAME_COLS, col = node % FRAME_COLS;
                if (ad > row_peak[row]) row_peak[row] = ad > 65535 ? 65535 : (uint16_t)ad;
                if (ad > col_peak[col]) col_peak[col] = ad > 65535 ? 65535 : (uint16_t)ad;
                if (ad > best_diff) {
                    best_diff = ad;
                    best_idx = i;
                    best_cur = cv;
                    best_base = bv;
                }
            }
        }
        delay_ms(50);
    }
    fb_kv("REQ OK / COORD: ", ((uint64_t)frame_request_ok << 32) | coord_reports, 16, frame_request_ok ? 0xFF4ADE80U : 0xFFF87171U);
    fb_kv("FRAME STATE:    ", ((uint64_t)last_frame_state << 32) | last_frame_polls, 16, 0xFFE2E8F0U);
    fb_kv("FNZ / BAD HDR:  ", ((uint64_t)seen_fnz << 32) | bad_frame_headers, 16, bad_frame_headers ? 0xFFF87171U : 0xFFE2E8F0U);
    fb_kv("INT1:           ", seen_int1, 8, 0xFFE2E8F0U);
    fb_kv("BEST IDX/DIFF:  ", ((uint64_t)best_idx << 32) | (uint32_t)best_diff, 16, best_diff > 50 ? 0xFF4ADE80U : 0xFFE2E8F0U);
    fb_kv("BEST BASE/CUR:  ", ((uint64_t)(uint16_t)best_base << 16) | (uint16_t)best_cur, 8, 0xFFE2E8F0U);
    for (uint32_t i = 0; i < FRAME_ROWS; i++) {
        char label[16] = "ROW00 MAX: ";
        label[3] = (char)('0' + i / 10U); label[4] = (char)('0' + i % 10U);
        fb_kv(label, row_peak[i], 4, 0xFFE2E8F0U);
    }
    for (uint32_t i = 0; i < FRAME_COLS; i++) {
        char label[16] = "COL00 MAX: ";
        label[3] = (char)('0' + i / 10U); label[4] = (char)('0' + i % 10U);
        fb_kv(label, col_peak[i], 4, 0xFFE2E8F0U);
    }
    if (!matrix_layout_ok) fb_line("IC_INFO FRAME LAYOUT INVALID; matrix skipped", 0xFFF87171U);
    fb_line("TOP MATRIX NODES (R/C/DELTA/INDEX; coords not calibrated)", 0xFFFACC15U);
    uint32_t selected[8] = { 0 };
    for (uint32_t rank = 0; rank < 8; rank++) {
        uint32_t node = FRAME_NODES;
        for (uint32_t n = 0; n < FRAME_NODES; n++) {
            int already = 0;
            for (uint32_t k = 0; k < rank; k++) already |= selected[k] == n;
            if (!already && (node == FRAME_NODES || peak_diff[n] > peak_diff[node])) node = n;
        }
        if (node == FRAME_NODES || peak_diff[node] == 0) break;
        selected[rank] = node;
        uint32_t row = node / FRAME_COLS, col = node % FRAME_COLS;
        uint64_t packed = ((uint64_t)row << 56) | ((uint64_t)col << 48) |
            ((uint64_t)peak_diff[node] << 16) | node;
        char label[24] = "NODE0 R/C/D/I: ";
        label[4] = (char)('0' + rank);
        fb_kv(label, packed, 16, 0xFFE2E8F0U);
        char values_label[24] = "VAL0 BASE/CUR:  ";
        values_label[3] = (char)('0' + rank);
        uint64_t values = ((uint64_t)(uint16_t)peak_base[node] << 16) | (uint16_t)peak_value[node];
        fb_kv(values_label, values, 8, 0xFFE2E8F0U);
    }
#endif

    // GPU: GPUEB & MALI-G925
    fb_line("--- GPUEB & MALI-G925 ---", 0xFFFACC15U);
    uint32_t pwr0 = mmio_r32(MFG_RPC_BASE + 0x504);
    uint32_t magic0 = mmio_r32(0x4B09FD34ULL);
    fb_kv("MFG0_PWR BEFORE: ", pwr0, 8, 0xFFE2E8F0U);
    fb_kv("GPUEB MAGIC0:    ", magic0, 8, magic0 ? 0xFF4ADE80U : 0xFFF87171U);

    // __trigger_ghpm_on + __wait_gpueb(1)
    mmio_w32(CLK_CFG_6_BASE + 0x78, 0x800000U);
    for (int i = 0; i < 1000 && (mmio_r32(MFG_RPC_BASE + 0x9A4) & 0xFFU); i++) delay_us(10);
    for (int i = 0; i < 1000 && (mmio_r32(MFG_RPC_BASE + 0x9A4) & (1U << 16)); i++) delay_us(10);
    mmio_w32(MFG_RPC_BASE + 0x800, mmio_r32(MFG_RPC_BASE + 0x800) | 1U);
    mmio_w32(MFG_RPC_BASE + 0x800, mmio_r32(MFG_RPC_BASE + 0x800) & ~4U);
    mmio_w32(MFG_RPC_BASE + 0x800, mmio_r32(MFG_RPC_BASE + 0x800) | 4U);
    mmio_w32(MFG_RPC_BASE + 0x800, mmio_r32(MFG_RPC_BASE + 0x800) & ~1U);
    int wait_ok = 0;
    for (int i = 0; i < 10000; i++) {
        uint32_t sta = mmio_r32(MFG_RPC_BASE + 0x9A4);
        uint32_t pwr = mmio_r32(MFG_RPC_BASE + 0x504);
        if ((sta & 0x100FFU) == 0x10000U && (pwr >> 30) == 3U) {
            wait_ok = 1;
            break;
        }
        delay_us(10);
    }
    uint32_t magic1 = mmio_r32(0x4B09FD34ULL);
    if (magic1) mmio_w32(0x4B09FD34ULL, magic1);
    fb_kv("RPC_STA AFTER:   ", mmio_r32(MFG_RPC_BASE + 0x9A4), 8, wait_ok ? 0xFF4ADE80U : 0xFFF87171U);
    fb_kv("GPUEB MAGIC1:    ", magic1, 8, magic1 ? 0xFF4ADE80U : 0xFFF87171U);

    // Clear stale recv irq bit 1 before sending IPI_ID_GPUFREQ (send pin=1, recv pin=1, recv_off=0xF0)
    if (mmio_r32(MBOX0_REG + 0x78) & (1U << 1))
        mmio_w32(MBOX0_REG + 0x74, 1U << 1);

    // Send IPI_ID_GPUFREQ POWER_ON (cmd=6, arg=1)
    mmio_w32(MBOX0_SRAM + 16 + 0x00, magic1);
    mmio_w32(MBOX0_SRAM + 16 + 0x04, 6);
    mmio_w32(MBOX0_SRAM + 16 + 0x08, 0);
    mmio_w32(MBOX0_SRAM + 16 + 0x0C, 0);
    mmio_w32(MBOX0_SRAM + 16 + 0x10, 1);
    mmio_w32(MBOX0_SRAM + 16 + 0x14, 0);
    mmio_w32(MBOX0_SRAM + 16 + 0x18, 0);
    mmio_w32(MBOX0_SRAM + 16 + 0x1C, 0);
    dsb_sy();
    mmio_w32(MBOX0_REG + 0x04, 1U << 1);

    int ipi6_ok = 0;
    uint32_t ack6_w0 = 0, ack6_ret = 0;
    for (int i = 0; i < 5000; i++) {
        if (mmio_r32(MBOX0_REG + 0x78) & (1U << 1)) {
            ack6_w0 = mmio_r32(MBOX0_SRAM + 0xF0 + 0x00);
            ack6_ret = mmio_r32(MBOX0_SRAM + 0xF0 + 0x10);
            mmio_w32(MBOX0_REG + 0x74, 1U << 1);
            ipi6_ok = 1;
            break;
        }
        delay_us(10);
    }
    fb_kv("IPI6 OK/RET:     ", ((uint64_t)ipi6_ok << 32) | ack6_ret, 16, ipi6_ok ? 0xFF4ADE80U : 0xFFF87171U);
    fb_kv("IPI6 ACK W0:     ", ack6_w0, 8, 0xFFE2E8F0U);

    // Send IPI_ID_GPUFREQ ACTIVE_SLEEP_CONTROL (cmd=7, arg=1)
    mmio_w32(MBOX0_SRAM + 16 + 0x00, magic1);
    mmio_w32(MBOX0_SRAM + 16 + 0x04, 7);
    mmio_w32(MBOX0_SRAM + 16 + 0x08, 0);
    mmio_w32(MBOX0_SRAM + 16 + 0x0C, 0);
    mmio_w32(MBOX0_SRAM + 16 + 0x10, 1);
    mmio_w32(MBOX0_SRAM + 16 + 0x14, 0);
    mmio_w32(MBOX0_SRAM + 16 + 0x18, 0);
    mmio_w32(MBOX0_SRAM + 16 + 0x1C, 0);
    dsb_sy();
    mmio_w32(MBOX0_REG + 0x04, 1U << 1);

    int ipi7_ok = 0;
    uint32_t ack7_ret = 0;
    for (int i = 0; i < 5000; i++) {
        if (mmio_r32(MBOX0_REG + 0x78) & (1U << 1)) {
            ack7_ret = mmio_r32(MBOX0_SRAM + 0xF0 + 0x10);
            mmio_w32(MBOX0_REG + 0x74, 1U << 1);
            ipi7_ok = 1;
            break;
        }
        delay_us(10);
    }
    fb_kv("IPI7 OK/RET:     ", ((uint64_t)ipi7_ok << 32) | ack7_ret, 16, ipi7_ok ? 0xFF4ADE80U : 0xFFF87171U);

    uint32_t pwr1 = mmio_r32(MFG_RPC_BASE + 0x504);
    fb_kv("MFG0_PWR AFTER:  ", pwr1, 8, (pwr1 >> 30) == 3 ? 0xFF4ADE80U : 0xFFF87171U);
    if ((pwr1 >> 30) == 3) {
#ifdef GPU_CSF
#if defined(GPU_KBASE_PTE) && !defined(GPU_KBASE_LEAF_RW)
        fb_line("LEAF A/B: low bits = 0x403", 0xFFFACC15U);
#endif
#ifdef GPU_KBASE_TABLE
        fb_line("KBASE TABLE A/B: table low bits = 0x403", 0xFFFACC15U);
#endif
#ifdef GPU_KBASE_MGM
        fb_line("KBASE MGM A/B: group=0, PTE bit63 set", 0xFFFACC15U);
#endif
#ifdef GPU_KBASE_ATE
        fb_line("KBASE ATE A/B: flags-derived leaf entries", 0xFFFACC15U);
#endif
#ifdef GPU_KBASE_LEAF_RW
        fb_line("KBASE LEAF A/B: force low bits 0x4c3", 0xFFFACC15U);
#endif
        fb_line("STARTING XNU-EQUIVALENT CSF SETUP", 0xFFFACC15U);
        int csf_ok = gpu_boot_csf();
        fb_kv("CSF MCU STARTED: ", csf_ok, 1, csf_ok ? 0xFF4ADE80U : 0xFFF87171U);
#else
        fb_line("MALI REGISTERS (READ-ONLY SNAPSHOT)", 0xFFFACC15U);
        gpu_snapshot("GPU + MMU + SMMU + GPUEB");
        fb_line("CSF FIRMWARE NOT STARTED; baseline only", 0xFFFACC15U);
#endif
    } else {
        fb_line("GPU OFF: no MALI MMIO reads attempted", 0xFFF87171U);
    }

    fb_line("=== PROBE DONE ===", 0xFF38BDF8U);
    fb_line("WARM REBOOT IN 4S (HOLD VOL- FOR FASTBOOT)", 0xFFFACC15U);
    delay_ms(4000);

    dsb_sy();
    for (uint64_t p = RAMOOPS_RING_BASE; p < RAMOOPS_RING_BASE + 0x10000ULL; p += 64) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    dsb_sy();

    // MediaTek TOPRGU WDT_SWRST warm reset (preserves DRAM ramoops)
    mmio_w32(0x1C010014ULL, 0x1209U);
    dsb_sy();
    delay_ms(500);

    // Fallback PSCI SYSTEM_RESET
    register uint64_t r0 __asm__("x0") = 0x84000009ULL;
    __asm__ volatile("smc #0" : "+r"(r0) :: "memory");
    while (1) __asm__ volatile("wfe");
#endif /* !PMIF_READ_ONLY */
}
#endif

#ifdef SPRINGBOARD_PROBE_CALL
static void probe_run_gpu_csf(void);
void
springboard_run_probe_csf(void)
{
    probe_run_gpu_csf();
}

static void
probe_run_gpu_csf(void)
{
    // GPU: GPUEB & MALI-G925
    fb_line("--- GPUEB & MALI-G925 ---", 0xFFFACC15U);
    uint32_t pwr0 = mmio_r32(MFG_RPC_BASE + 0x504);
    uint32_t magic0 = mmio_r32(0x4B09FD34ULL);
    fb_kv("MFG0_PWR BEFORE: ", pwr0, 8, 0xFFE2E8F0U);
    fb_kv("GPUEB MAGIC0:    ", magic0, 8, magic0 ? 0xFF4ADE80U : 0xFFF87171U);

    mmio_w32(CLK_CFG_6_BASE + 0x78, 0x800000U);
    for (int i = 0; i < 1000 && (mmio_r32(MFG_RPC_BASE + 0x9A4) & 0xFFU); i++) delay_us(10);
    for (int i = 0; i < 1000 && (mmio_r32(MFG_RPC_BASE + 0x9A4) & (1U << 16)); i++) delay_us(10);
    mmio_w32(MFG_RPC_BASE + 0x800, mmio_r32(MFG_RPC_BASE + 0x800) | 1U);
    mmio_w32(MFG_RPC_BASE + 0x800, mmio_r32(MFG_RPC_BASE + 0x800) & ~4U);
    mmio_w32(MFG_RPC_BASE + 0x800, mmio_r32(MFG_RPC_BASE + 0x800) | 4U);
    mmio_w32(MFG_RPC_BASE + 0x800, mmio_r32(MFG_RPC_BASE + 0x800) & ~1U);
    int wait_ok = 0;
    for (int i = 0; i < 10000; i++) {
        uint32_t sta = mmio_r32(MFG_RPC_BASE + 0x9A4);
        uint32_t pwr = mmio_r32(MFG_RPC_BASE + 0x504);
        if ((sta & 0x100FFU) == 0x10000U && (pwr >> 30) == 3U) {
            wait_ok = 1;
            break;
        }
        delay_us(10);
    }
    uint32_t magic1 = mmio_r32(0x4B09FD34ULL);
    if (magic1) mmio_w32(0x4B09FD34ULL, magic1);
    fb_kv("RPC_STA AFTER:   ", mmio_r32(MFG_RPC_BASE + 0x9A4), 8, wait_ok ? 0xFF4ADE80U : 0xFFF87171U);
    fb_kv("GPUEB MAGIC1:    ", magic1, 8, magic1 ? 0xFF4ADE80U : 0xFFF87171U);

    if (mmio_r32(MBOX0_REG + 0x78) & (1U << 1))
        mmio_w32(MBOX0_REG + 0x74, 1U << 1);

    mmio_w32(MBOX0_SRAM + 16 + 0x00, magic1);
    mmio_w32(MBOX0_SRAM + 16 + 0x04, 6);
    mmio_w32(MBOX0_SRAM + 16 + 0x08, 0);
    mmio_w32(MBOX0_SRAM + 16 + 0x0C, 0);
    mmio_w32(MBOX0_SRAM + 16 + 0x10, 1);
    mmio_w32(MBOX0_SRAM + 16 + 0x14, 0);
    mmio_w32(MBOX0_SRAM + 16 + 0x18, 0);
    mmio_w32(MBOX0_SRAM + 16 + 0x1C, 0);
    dsb_sy();
    mmio_w32(MBOX0_REG + 0x04, 1U << 1);

    int ipi6_ok = 0;
    uint32_t ack6_w0 = 0, ack6_ret = 0;
    for (int i = 0; i < 5000; i++) {
        if (mmio_r32(MBOX0_REG + 0x78) & (1U << 1)) {
            ack6_w0 = mmio_r32(MBOX0_SRAM + 0xF0 + 0x00);
            ack6_ret = mmio_r32(MBOX0_SRAM + 0xF0 + 0x10);
            mmio_w32(MBOX0_REG + 0x74, 1U << 1);
            ipi6_ok = 1;
            break;
        }
        delay_us(10);
    }
    fb_kv("IPI6 OK/RET:     ", ((uint64_t)ipi6_ok << 32) | ack6_ret, 16, ipi6_ok ? 0xFF4ADE80U : 0xFFF87171U);
    fb_kv("IPI6 ACK W0:     ", ack6_w0, 8, 0xFFE2E8F0U);

    mmio_w32(MBOX0_SRAM + 16 + 0x00, magic1);
    mmio_w32(MBOX0_SRAM + 16 + 0x04, 7);
    mmio_w32(MBOX0_SRAM + 16 + 0x08, 0);
    mmio_w32(MBOX0_SRAM + 16 + 0x0C, 0);
    mmio_w32(MBOX0_SRAM + 16 + 0x10, 1);
    mmio_w32(MBOX0_SRAM + 16 + 0x14, 0);
    mmio_w32(MBOX0_SRAM + 16 + 0x18, 0);
    mmio_w32(MBOX0_SRAM + 16 + 0x1C, 0);
    dsb_sy();
    mmio_w32(MBOX0_REG + 0x04, 1U << 1);

    int ipi7_ok = 0;
    uint32_t ack7_ret = 0;
    for (int i = 0; i < 5000; i++) {
        if (mmio_r32(MBOX0_REG + 0x78) & (1U << 1)) {
            ack7_ret = mmio_r32(MBOX0_SRAM + 0xF0 + 0x10);
            mmio_w32(MBOX0_REG + 0x74, 1U << 1);
            ipi7_ok = 1;
            break;
        }
        delay_us(10);
    }
    fb_kv("IPI7 OK/RET:     ", ((uint64_t)ipi7_ok << 32) | ack7_ret, 16, ipi7_ok ? 0xFF4ADE80U : 0xFFF87171U);

    uint32_t pwr1 = mmio_r32(MFG_RPC_BASE + 0x504);
    fb_kv("MFG0_PWR AFTER:  ", pwr1, 8, (pwr1 >> 30) == 3 ? 0xFF4ADE80U : 0xFFF87171U);
    if ((pwr1 >> 30) == 3) {
        int csf_ok = gpu_boot_csf();
        fb_kv("CSF MCU STARTED: ", csf_ok, 1, csf_ok ? 0xFF4ADE80U : 0xFFF87171U);
    }
}
#endif
