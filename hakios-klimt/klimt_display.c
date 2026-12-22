// SPDX-License-Identifier: BSD-2-Clause
// HakiOS klimt bare-metal bootloader & display handoff for MT6991 (Dimensity 9400)
#include <stdint.h>

#define FB_BASE_ADDR      0xFC990000ULL
#define FB_WIDTH          1280U
#define FB_HEIGHT         2772U
#define FB_PITCH          (FB_WIDTH * 4U)
#define FB_TOTAL_SIZE     (FB_PITCH * FB_HEIGHT) // 14,192,640 bytes

#define RAMOOPS_RING_BASE 0xAEC0F000ULL
#define RAMOOPS_CAPACITY  (0x200000 - 12)
#define RAMOOPS_SIG       0x43474244U // "DBGC"

#define DSI0_BASE         0x32490000ULL
#define DSI0_START        (DSI0_BASE + 0x00)
#define DSI0_STATUS       (DSI0_BASE + 0x0C)

#define KERNEL_VIRT_BASE  0xFFFFFFF004000000ULL
#define XNU_PHYS_BASE     0x90000000ULL
#define XNU_MEM_SIZE      0x40000000ULL // conservative 1 GiB window for the diagnostic image
// The captured klimt iomem map has one contiguous System RAM interval at
// [0x200000000, 0x33fe00000). The first 32 MiB [0x200000000, 0x202000000) is
// reserved as a GPU carveout (for Mali CSF PT/FW within the EMI MPU window),
// leaving [0x202000000, 0x33fe00000) for XNU.
#define KLIMT_SYSTEM_PHYS_BASE 0x202000000ULL
#define KLIMT_SYSTEM_MEM_SIZE  0x13DE00000ULL // 0x33fe00000 - 0x202000000: the window to the top of System RAM (5 GB, above 4 GB)
#define PANIC_LOG_RESERVE 0x00100000ULL // 1 MiB
#define PANIC_LOG_SIZE    0x00080000ULL // 512 KiB
#define NVRAM_BANK_SIZE   0x00002000ULL // 8 KiB

#define MH_MAGIC_64       0xFEEDFACFu
#define LC_SEGMENT_64     0x19u
#define LC_UNIXTHREAD     0x05u

struct mach_header_64 {
    uint32_t magic;
    uint32_t cputype;
    uint32_t cpusubtype;
    uint32_t filetype;
    uint32_t ncmds;
    uint32_t sizeofcmds;
    uint32_t flags;
    uint32_t reserved;
};

struct load_command {
    uint32_t cmd;
    uint32_t cmdsize;
};

struct segment_command_64 {
    uint32_t cmd;
    uint32_t cmdsize;
    char segname[16];
    uint64_t vmaddr;
    uint64_t vmsize;
    uint64_t fileoff;
    uint64_t filesize;
    uint32_t maxprot;
    uint32_t initprot;
    uint32_t nsects;
    uint32_t flags;
};

struct boot_video {
    uint64_t v_baseAddr;
    uint64_t v_display;
    uint64_t v_rowBytes;
    uint64_t v_width;
    uint64_t v_height;
    uint64_t v_depth;
};

#define BOOT_LINE_LENGTH 608

struct boot_args {
    uint16_t revision;
    uint16_t version;
    uint32_t __pad0;
    uint64_t virtBase;
    uint64_t physBase;
    uint64_t memSize;
    uint64_t topOfKernelData;
    struct boot_video video;
    uint32_t machineType;
    uint32_t __pad1;
    uint64_t deviceTreeP;
    uint32_t deviceTreeLength;
    char commandLine[BOOT_LINE_LENGTH];
    uint32_t __pad2;
    uint64_t bootFlags;
    uint64_t memSizeActual;
};

struct dt_writer {
    uint8_t *base;
    uint8_t *cur;
    uint8_t *end;
    uint32_t *counts[16];
    int depth;
};

extern void jump_to_kernel(uint64_t entry_pa, uint64_t boot_args_pa);
extern void _secondary_entry(void);
extern void _xnu_return_stub(void);
extern int klimt_ufs_bringup(void);
extern int klimt_ufs_check_ios_flag(void);
extern uint64_t klimt_ufs_xnusys_lba, klimt_ufs_xnusys_blocks, klimt_ufs_xnusys_part_blocks;
extern int klimt_ufs_load_xnusys(uint64_t dst_pa, uint64_t max_bytes, uint64_t *out_bytes, uint64_t *out_lba);

extern void ramoops_print_hex(const char *prefix, uint64_t val);

void xnu_early_trap(uint64_t log_pa, uint64_t log_len, uint64_t reason, uint64_t esr, uint64_t elr, uint64_t far) {
    (void)log_pa; (void)log_len;
    ramoops_print_hex("[XNU-TRAP] reason=", reason);
    ramoops_print_hex("[XNU-TRAP] ESR_EL1=", esr);
    ramoops_print_hex("[XNU-TRAP] ELR_EL1=", elr);
    ramoops_print_hex("[XNU-TRAP] FAR_EL1=", far);
    for (;;) __asm__ volatile("wfe");
}

static inline uint32_t mmio_read32(uintptr_t addr) {
    return *(volatile uint32_t *)addr;
}

static inline void mmio_write32(uintptr_t addr, uint32_t val) {
    *(volatile uint32_t *)addr = val;
}

static inline void dsb_sy(void) {
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline void isb(void) {
    __asm__ volatile("isb" ::: "memory");
}

static void dc_civac_range(uint64_t start, uint64_t len) {
    uint64_t p = start & ~63ULL;
    uint64_t end = (start + len + 63ULL) & ~63ULL;
    for (; p < end; p += 64) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    dsb_sy();
}

static void *k_memset(void *dst, int c, uint64_t n) {
    volatile uint8_t *d = (volatile uint8_t *)dst;
    uint64_t i = 0;
    if (((uintptr_t)dst & 7) == 0) { // words: tens of megabytes go through here
        uint64_t w = (uint8_t)c * 0x0101010101010101ULL;
        for (; i + 8 <= n; i += 8) *(volatile uint64_t *)(d + i) = w;
    }
    for (; i < n; i++) d[i] = (uint8_t)c;
    return dst;
}

static void *k_memcpy(void *dst, const void *src, uint64_t n) {
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const volatile uint8_t *s = (const volatile uint8_t *)src;
    uint64_t i = 0;
    if ((((uintptr_t)dst | (uintptr_t)src) & 7) == 0) {
        for (; i + 8 <= n; i += 8) *(volatile uint64_t *)(d + i) = *(const volatile uint64_t *)(s + i);
    }
    for (; i < n; i++) d[i] = s[i];
    return dst;
}

static uint64_t k_strlen(const char *s) {
    uint64_t len = 0;
    while (*s++) len++;
    return len;
}

static int k_strcmp(const char *a, const char *b) {
    while (*a && (*a == *b)) { a++; b++; }
    return *(const unsigned char *)a - *(const unsigned char *)b;
}

static int g_ramoops_enabled = 1;

void ramoops_write(const char *msg) {
    if (!g_ramoops_enabled) return;
    volatile uint32_t *hdr = (volatile uint32_t *)RAMOOPS_RING_BASE;
    uint32_t head = hdr[1];
    uint32_t size = hdr[2];

    if (hdr[0] != RAMOOPS_SIG || head >= RAMOOPS_CAPACITY || size > RAMOOPS_CAPACITY) {
        head = 0;
        size = 0;
        hdr[1] = 0;
        hdr[2] = 0;
        dsb_sy();
        hdr[0] = RAMOOPS_SIG;
    }

    volatile uint8_t *ring = (volatile uint8_t *)(RAMOOPS_RING_BASE + 12);
    while (*msg) {
        volatile uint8_t *p = &ring[head];
        *p = (uint8_t)*msg++;
        __asm__ volatile("dc civac, %0" :: "r"((uintptr_t)p & ~63ULL) : "memory");
        head++;
        if (head >= RAMOOPS_CAPACITY) head = 0;
        if (size < RAMOOPS_CAPACITY) size++;
    }

    hdr[1] = head;
    hdr[2] = size;
    dsb_sy();
    __asm__ volatile("dc civac, %0" :: "r"(hdr) : "memory");
    dsb_sy();
}

void ramoops_print_hex(const char *prefix, uint64_t val) {
    ramoops_write(prefix);
    char buf[19];
    buf[0] = '0';
    buf[1] = 'x';
    for (int i = 0; i < 16; i++) {
        uint8_t n = (val >> (60 - i * 4)) & 0xF;
        buf[2 + i] = (n < 10) ? ('0' + n) : ('a' + n - 10);
    }
    buf[18] = 0;
    ramoops_write(buf);
    ramoops_write("\n");
}

static uint64_t klimt_ms(void) {
    uint64_t t, f;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(t));
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return f ? t * 1000 / f : 0;
}

static int64_t psci_cpu_on(uint64_t target_cpu, uint64_t entry_point, uint64_t context_id) {
    register uint64_t r0 __asm__("x0") = 0xC4000003ULL; // PSCI_0_2_FN64_CPU_ON
    register uint64_t r1 __asm__("x1") = target_cpu;
    register uint64_t r2 __asm__("x2") = entry_point;
    register uint64_t r3 __asm__("x3") = context_id;
    __asm__ volatile("smc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3) : "memory");
    return (int64_t)r0;
}

// The refresh control word, shared with XNU (drivers/board/klimt_panel.c). It lies in this image's data, so
// its physical address is known; XNU maps it as device memory and writes it, published in /chosen as
// "hakios,refresh-ctl" (u64). While kernel_owns is set, XNU triggers the panel itself, between frames, and
// this loop only kicks the watchdog. XNU's heartbeat moves while it runs; without one for a second the
// loop triggers again (at 60 Hz) so that a panic or a stalled kernel still shows something.
#define KLIMT_REFRESH_CTL_MAGIC 0x48434c4bU     // "KLCH"
struct klimt_refresh_ctl {
    uint32_t magic;
    uint32_t kernel_owns;       // 1: XNU triggers the panel
    uint32_t heartbeat;         // XNU's counter, incremented by its timer thread
    uint32_t reserved;
};
static volatile struct klimt_refresh_ctl refresh_ctl = { KLIMT_REFRESH_CTL_MAGIC, 0, 0, 0 };
extern const char _start[];     // (klimt_shim.S: the image's first byte)

#define REFRESH_KICK_HZ     125U    // the watchdog kick: every 8 ms
#define REFRESH_HZ          120U    // triggers when XNU does not own them
#define REFRESH_STALL_HZ    60U     // triggers when XNU owns them but its heartbeat has stopped
#define REFRESH_STALL_TICKS 1U      // ... for this many seconds

// Background display refresh loop on Core 3 (A720), leaving all big/prime cores for XNU
void core1_refresh_loop(void) {
    // Paced by the generic timer: the old busy loop's period followed the core's clock.
    uint64_t freq, now, next, last_trig, beat_time;
    uint32_t beat_seen;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    if (!freq) freq = 13000000ULL;
    const uint64_t kick = freq / REFRESH_KICK_HZ;
    const uint64_t period = freq / REFRESH_HZ;
    const uint64_t stall_period = freq / REFRESH_STALL_HZ;
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(next));
    last_trig = next - period;
    beat_time = next;
    beat_seen = refresh_ctl.heartbeat;
    // Asleep between two looks at the time: the timer sends an event each time bit 12 of the counter goes up
    // (CNTKCTL_EL1: EVNTI 12, EVNTEN; 0.6 ms at 13 MHz). The loop used to spin, one core at 100 % for ever.
    {
        uint64_t ctl;
        __asm__ volatile("mrs %0, cntkctl_el1" : "=r"(ctl));
        ctl = (ctl & ~(0xfULL << 4 | 1ULL << 3)) | 12ULL << 4 | 1ULL << 2;
        __asm__ volatile("msr cntkctl_el1, %0; isb" :: "r"(ctl));
    }
    while (1) {
        while (1) {
            __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(now));
            if ((int64_t)(now - next) >= 0) break;
            __asm__ volatile("wfe");
        }
        next += kick;
        if ((int64_t)(now - next) >= 0) next = now + kick;
        mmio_write32(0x1c010008ULL, 0x1971U);

        // XNU's heartbeat: moved since last seen, or a second has passed without one
        if (refresh_ctl.heartbeat != beat_seen) {
            beat_seen = refresh_ctl.heartbeat;
            beat_time = now;
        }
        const int owned = refresh_ctl.magic == KLIMT_REFRESH_CTL_MAGIC && refresh_ctl.kernel_owns != 0;
        const int stalled = (int64_t)(now - (beat_time + REFRESH_STALL_TICKS * freq)) > 0;
        if (owned && !stalled) continue;
        const uint64_t due = owned ? stall_period : period;
        if ((int64_t)(now - (last_trig + due)) < 0) continue;
        last_trig = now;

        // A frame still on the wire is let finish (DSI_INTSTA bit 31: busy), for two periods at most.
        const uint64_t limit = now + 2ULL * period;
        while ((mmio_read32(DSI0_STATUS) & 0x80000000U) && (int64_t)(now - limit) < 0) {
            __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(now));
        }
        mmio_write32(0x32020020, 1);
        mmio_write32(0x32420020, 1);
        mmio_write32(0x32820020, 1);
        dsb_sy();
        mmio_write32(DSI0_START, 0);
        dsb_sy();
        mmio_write32(DSI0_START, 1);
        dsb_sy();
    }
}

// --- Apple Device Tree Writer ---
static void dt_prop(struct dt_writer *w, const char *name, const void *data, uint32_t len) {
    k_memset(w->cur, 0, 32);
    uint64_t nlen = k_strlen(name);
    if (nlen > 31) nlen = 31;
    k_memcpy(w->cur, name, nlen);
    *(uint32_t *)(w->cur + 32) = len;

    uint32_t padded_len = (len + 3) & ~3u;
    k_memset(w->cur + 36, 0, padded_len);
    if (len > 0 && data) {
        k_memcpy(w->cur + 36, data, len);
    }
    w->cur += 36 + padded_len;
    w->counts[w->depth - 1][0]++;
}

static void dt_prop_str(struct dt_writer *w, const char *name, const char *val) {
    dt_prop(w, name, val, (uint32_t)k_strlen(val) + 1);
}

static void dt_prop_u32(struct dt_writer *w, const char *name, uint32_t val) {
    dt_prop(w, name, &val, sizeof(val));
}

static void dt_prop_u64(struct dt_writer *w, const char *name, uint64_t val) {
    dt_prop(w, name, &val, sizeof(val));
}

struct identity_section {
    const uint8_t *props;
    uint32_t count;
};

struct identity_view {
    const char *platform;
    uint32_t width, height, scale;
    struct identity_section sections[4];
};

static uint32_t read_le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

// Validate the compact IDNT format emitted by arch/arm64/boot/mkidentity.py.
static int identity_parse(const uint8_t *blob, uint32_t size, struct identity_view *v) {
    if (!blob || size < 72 || read_le32(blob) != 0x544E4449U || read_le32(blob + 4) != 1 ||
        read_le32(blob + 8) != size || !blob[12] || blob[12 + 31] != 0) return 0;
    v->platform = (const char *)(blob + 12);
    v->width = read_le32(blob + 44);
    v->height = read_le32(blob + 48);
    v->scale = read_le32(blob + 52);
    if (!v->width || !v->height || !v->scale || v->scale > 4) return 0;
    uint32_t at = 72;
    for (uint32_t s = 0; s < 4; s++) {
        uint32_t count = read_le32(blob + 56 + s * 4);
        if (!count || count > 128) return 0;
        v->sections[s].props = blob + at;
        v->sections[s].count = count;
        for (uint32_t i = 0; i < count; i++) {
            if (size - at < 36 || !blob[at] || blob[at + 31] != 0) return 0;
            uint32_t len = read_le32(blob + at + 32);
            if (len > size - at - 36) return 0;
            uint64_t next = (uint64_t)at + 36 + (((uint64_t)len + 3) & ~3ULL);
            if (next > size) return 0;
            at = (uint32_t)next;
        }
    }
    return at == size;
}

static void identity_emit(struct dt_writer *w, const struct identity_section *section) {
    const uint8_t *p = section->props;
    for (uint32_t i = 0; i < section->count; i++) {
        uint32_t len = read_le32(p + 32);
        dt_prop(w, (const char *)p, p + 36, len);
        p += 36 + ((len + 3) & ~3U);
    }
}

static void identity_emit_one(struct dt_writer *w, const struct identity_section *section, const char *name) {
    const uint8_t *p = section->props;
    for (uint32_t i = 0; i < section->count; i++) {
        uint32_t len = read_le32(p + 32);
        uint32_t at = 0;
        while (at < 32 && p[at] == (uint8_t)name[at] && name[at] != 0) at++;
        if (at < 32 && p[at] == 0 && name[at] == 0) {
            dt_prop(w, name, p + 36, len);
            return;
        }
        p += 36 + ((len + 3) & ~3U);
    }
}

static void dt_begin(struct dt_writer *w, const char *name) {
    if (w->depth > 0) {
        w->counts[w->depth - 1][1]++;
    }
    w->counts[w->depth++] = (uint32_t *)w->cur;
    k_memset(w->cur, 0, 8);
    w->cur += 8;
    dt_prop_str(w, "name", name);
}

static void dt_end(struct dt_writer *w) {
    w->depth--;
}

static void build_nvram(uint8_t *buf) {
    uint32_t lo = 1, hi = 0, generation = 1;
    k_memset(buf, 0, NVRAM_BANK_SIZE);

    // Apple NVRAM header: 32 bytes
    buf[0] = 0x5a;
    buf[2] = 2; // 32 bytes / 16
    k_memcpy(buf + 4, "nvram", 5);
    uint16_t sum = buf[0];
    for (int i = 2; i < 16; i++) sum += buf[i];
    while (sum > 0xff) sum = (sum & 0xff) + (sum >> 8);
    buf[1] = (uint8_t)sum;

    // Common partition: remainder of bank
    uint8_t *common = buf + 0x20;
    uint32_t cbytes = NVRAM_BANK_SIZE - 0x20;
    uint16_t cblocks = (uint16_t)(cbytes / 16);
    common[0] = 0x70;
    common[2] = (uint8_t)cblocks;
    common[3] = (uint8_t)(cblocks >> 8);
    k_memcpy(common + 4, "common", 6);
    sum = common[0];
    for (int i = 2; i < 16; i++) sum += common[i];
    while (sum > 0xff) sum = (sum & 0xff) + (sum >> 8);
    common[1] = (uint8_t)sum;

    k_memcpy(buf + 20, &generation, 4);

    // Adler-32 over everything after checksum field itself (from offset 20 to NVRAM_BANK_SIZE)
    for (uint32_t i = 20; i < NVRAM_BANK_SIZE; i++) {
        lo = (lo + buf[i]) % 65521;
        hi = (hi + lo) % 65521;
    }
    uint32_t adler = (hi << 16) | lo;
    k_memcpy(buf + 16, &adler, 4);
}

void klimt_boot_entry(uint64_t fdt_ptr, uint64_t load_pa) {
    ramoops_write("\n[HAKIOS-KLIMT] === HakiOS Klimt XNU Bootloader Initializing ===\n");
    ramoops_print_hex("[HAKIOS-KLIMT] ms since power on, shim start: ", klimt_ms());
    ramoops_print_hex("[HAKIOS-KLIMT] LK FDT pointer: ", fdt_ptr);
    ramoops_print_hex("[HAKIOS-KLIMT] Kernel load PA: ", load_pa);
    {
        uint32_t wdt_mode = mmio_read32(0x1c010000ULL);
        ramoops_print_hex("[WDT] mode before: ", wdt_mode);
        /* why the last run ended, as the watchdog keeps it over the reset: status, NONRST_REG, NONRST_REG2 (0x20: the MCUPM) */
        ramoops_print_hex("[WDT] status: ", mmio_read32(0x1c01000cULL));
        ramoops_print_hex("[WDT] kept over the reset: ", (uint64_t)mmio_read32(0x1c010020ULL) << 32 | mmio_read32(0x1c010024ULL));
        mmio_write32(0x1c010008ULL, 0x1971U);
        mmio_write32(0x1c010000ULL, (wdt_mode & ~1U) | 0x22000000U);
        dsb_sy();
        ramoops_print_hex("[WDT] mode after: ", mmio_read32(0x1c010000ULL));
        /* the crash-dump line, GPIO 40 (mrdump_ext_rst): masked, it ended a run by itself (drivers/board/mtk_keys.c) */
        ramoops_print_hex("[WDT] ext req, req mode before: ", (uint64_t)mmio_read32(0x1c010038ULL) << 32 | mmio_read32(0x1c010030ULL));
        mmio_write32(0x1c010038ULL, mmio_read32(0x1c010038ULL) & ~1U);
        mmio_write32(0x1c010030ULL, (mmio_read32(0x1c010030ULL) & 0x00fffffbU) | 0x33000000U);
        dsb_sy();
        ramoops_print_hex("[WDT] ext req, req mode after: ", (uint64_t)mmio_read32(0x1c010038ULL) << 32 | mmio_read32(0x1c010030ULL));
    }

    // 1. Locate payload via header offset (offset 32 in ARM64 Image header)
    uint64_t payload_offset = *(const volatile uint64_t *)(load_pa + 32);
    ramoops_print_hex("[HAKIOS-KLIMT] Stored payload offset: ", payload_offset);

    const uint8_t *payload = (const uint8_t *)(load_pa + payload_offset);
    ramoops_print_hex("[HAKIOS-KLIMT] Target payload PA: ", (uint64_t)(uintptr_t)payload);

    uint32_t magic = *(const volatile uint32_t *)payload;
    ramoops_print_hex("[HAKIOS-KLIMT] Read payload magic: ", magic);

    if (magic != 0x50554E58U) {
        ramoops_write("[HAKIOS-KLIMT] Fatal Error: Payload magic mismatch!\n");
        return;
    }

    uint32_t payload_size = *(const uint32_t *)(payload + 4);
    ramoops_print_hex("[HAKIOS-KLIMT] Payload size: ", payload_size);

    // Parse the kernel, the optional Darwin system image, the small /hakios image, and IDNT identity.
    const uint8_t *pos = payload + 8;
    const uint8_t *end_p = payload + 8 + payload_size;
    const uint8_t *kernel_data = 0, *system_data = 0, *ramdisk_data = 0, *identity_data = 0;
    uint32_t kernel_size = 0, system_size = 0, ramdisk_size = 0, identity_size = 0;

    while (pos + 24 <= end_p) {
        char name[17];
        k_memcpy(name, pos, 16);
        name[16] = 0;
        uint32_t esize = read_le32(pos + 16);
        pos += 24;
        if (name[0] == 0) break;
        if ((uint64_t)esize > (uint64_t)(end_p - pos)) {
            ramoops_write("[HAKIOS-KLIMT] Fatal Error: truncated payload entry!\n");
            return;
        }

        if (k_strcmp(name, "kernel") == 0) {
            kernel_data = pos;
            kernel_size = esize;
        } else if (k_strcmp(name, "system") == 0) {
            system_data = pos;
            system_size = esize;
        } else if (k_strcmp(name, "ramdisk") == 0) {
            ramdisk_data = pos;
            ramdisk_size = esize;
        } else if (k_strcmp(name, "identity") == 0) {
            identity_data = pos;
            identity_size = esize;
        }
        uint64_t step = ((uint64_t)esize + 15) & ~15ULL;
        if (step > (uint64_t)(end_p - pos)) break;
        pos += step;
    }

    if (!kernel_data) {
        ramoops_write("[HAKIOS-KLIMT] Fatal Error: 'kernel' entry missing in payload!\n");
        return;
    }
    int springboard_mode = (system_data != 0 || identity_data != 0);
    if (springboard_mode && (!ramdisk_data || !ramdisk_size || !identity_data)) {
        ramoops_write("[HAKIOS-KLIMT] Fatal Error: SpringBoard payload needs ramdisk and identity!\n");
        return;
    }
    struct identity_view identity;
    int have_identity = identity_parse(identity_data, identity_size, &identity);
    if (springboard_mode && !have_identity) {
        ramoops_write("[HAKIOS-KLIMT] Fatal Error: invalid/missing iPhone IDNT identity!\n");
        return;
    }
    ramoops_print_hex("[HAKIOS-KLIMT] Found Mach-O kernel, size: ", kernel_size);

    // 2. Parse Mach-O and copy segments
    const struct mach_header_64 *mh = (const struct mach_header_64 *)kernel_data;
    if (mh->magic != MH_MAGIC_64) {
        ramoops_write("[HAKIOS-KLIMT] Fatal Error: Invalid Mach-O magic!\n");
        return;
    }

    uint64_t phys_base = springboard_mode ? KLIMT_SYSTEM_PHYS_BASE : XNU_PHYS_BASE;
    uint64_t mem_size = springboard_mode ? KLIMT_SYSTEM_MEM_SIZE : XNU_MEM_SIZE;
    uint64_t slide = phys_base - KERNEL_VIRT_BASE;
    uint64_t entry_va = 0;
    uint64_t max_pa = phys_base;

    ramoops_write("[HAKIOS-KLIMT] Copying Mach-O segments to DRAM...\n");
    const uint8_t *cmd_ptr = kernel_data + sizeof(struct mach_header_64);

    uint64_t kernel_end_pa = phys_base;
    for (uint32_t i = 0; i < mh->ncmds; i++) {
        const struct load_command *lc = (const struct load_command *)cmd_ptr;
        if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *sg = (const struct segment_command_64 *)lc;
            if (sg->vmsize > 0) {
                uint64_t dst_pa = sg->vmaddr + slide;
                if (sg->filesize > 0) {
                    k_memcpy((void *)dst_pa, kernel_data + sg->fileoff, sg->filesize);
                }
                if (sg->vmsize > sg->filesize) {
                    k_memset((void *)(dst_pa + sg->filesize), 0, sg->vmsize - sg->filesize);
                }
                uint64_t seg_end = dst_pa + sg->vmsize;
                if (seg_end > max_pa) max_pa = seg_end;
                if (seg_end > kernel_end_pa) kernel_end_pa = seg_end;
            }
        } else if (lc->cmd == LC_UNIXTHREAD) {
            const uint64_t *regs = (const uint64_t *)(cmd_ptr + 16);
            entry_va = regs[32]; // pc
        }
        cmd_ptr += lc->cmdsize;
    }

    ramoops_print_hex("[HAKIOS-KLIMT] Kernel segments mapped up to: ", max_pa);
    ramoops_print_hex("[HAKIOS-KLIMT] Kernel entry VA: ", entry_va);
    uint64_t entry_pa = entry_va + slide;
    ramoops_print_hex("[HAKIOS-KLIMT] Kernel entry PA: ", entry_pa);

    uint64_t system_pa = 0, system_bytes = 0, rd_pa = 0;
    if (system_data && system_size > 0) {
        ramoops_print_hex("[HAKIOS-KLIMT] Found Darwin system APFS in payload, size: ", system_size);
        system_pa = (max_pa + 0x3FFFULL) & ~0x3FFFULL;
        system_bytes = (uint64_t)system_size;
        rd_pa = (system_pa + system_bytes + 0x3FFFULL) & ~0x3FFFULL;
        uint64_t ramdisk_end = rd_pa + (uint64_t)ramdisk_size;
        if (system_pa < phys_base || ramdisk_end < rd_pa || ramdisk_end >= phys_base + mem_size - PANIC_LOG_RESERVE) {
            ramoops_write("[HAKIOS-KLIMT] Fatal Error: system/root images exceed the verified RAM window!\n");
            return;
        }
        k_memcpy((void *)system_pa, system_data, system_size);
        k_memcpy((void *)rd_pa, ramdisk_data, ramdisk_size);
        max_pa = ramdisk_end;
        ramoops_print_hex("[HAKIOS-KLIMT] System root (md0) loaded at PA: ", system_pa);
        ramoops_print_hex("[HAKIOS-KLIMT] Small /hakios image (md1) loaded at PA: ", rd_pa);
        ramoops_write("[HAKIOS-KLIMT] Bringing up UFS 0x16810000 to probe xnusys for root_apfs...\n");
        if (!klimt_ufs_bringup()) {
            ramoops_write("[HAKIOS-KLIMT] Fatal Error: UFS bringup failed!\n");
            return;
        }
        uint64_t ufs_bytes = 0, xnusys_lba = 0;
        int rc = klimt_ufs_load_xnusys(0, 0, &ufs_bytes, &xnusys_lba);
        if (rc != 0) {
            ramoops_print_hex("[HAKIOS-KLIMT] Fatal Error: xnusys probe failed rc=", (uint64_t)(int64_t)rc);
            return;
        }
        ramoops_print_hex("[HAKIOS-KLIMT] Probed xnusys LBA: ", xnusys_lba);
        ramoops_print_hex("[HAKIOS-KLIMT] Probed xnusys size: ", ufs_bytes);
    } else if (springboard_mode) {
        system_pa = (max_pa + 0x3FFFULL) & ~0x3FFFULL;
        uint64_t limit = phys_base + mem_size - PANIC_LOG_RESERVE - (uint64_t)ramdisk_size - 0x100000ULL;
        if (system_pa >= limit) {
            ramoops_write("[HAKIOS-KLIMT] Fatal Error: no room in RAM window for xnusys!\n");
            return;
        }
        ramoops_write("[HAKIOS-KLIMT] Bringing up UFS 0x16810000 to read xnusys...\n");
        if (!klimt_ufs_bringup()) {
            ramoops_write("[HAKIOS-KLIMT] Fatal Error: UFS bringup failed!\n");
            return;
        }
        uint64_t xnusys_lba = 0;
        int rc = klimt_ufs_load_xnusys(system_pa, limit - system_pa, &system_bytes, &xnusys_lba);
        if (rc != 0) {
            ramoops_print_hex("[HAKIOS-KLIMT] Fatal Error: xnusys load failed rc=", (uint64_t)(int64_t)rc);
            return;
        }
        ramoops_print_hex("[HAKIOS-KLIMT] Loaded xnusys from LBA: ", xnusys_lba);
        ramoops_print_hex("[HAKIOS-KLIMT] System root (md0) size: ", system_bytes);
        ramoops_print_hex("[HAKIOS-KLIMT] System root (md0) PA: ", system_pa);
        rd_pa = (system_pa + system_bytes + 0x3FFFULL) & ~0x3FFFULL;
        k_memcpy((void *)rd_pa, ramdisk_data, ramdisk_size);
        max_pa = rd_pa + (uint64_t)ramdisk_size;
        ramoops_print_hex("[HAKIOS-KLIMT] Small /hakios image (md1) PA: ", rd_pa);
    } else if (ramdisk_data && ramdisk_size > 0) {
        ramoops_print_hex("[HAKIOS-KLIMT] Found APFS ramdisk, size: ", ramdisk_size);
        rd_pa = (max_pa + 0x3FFFULL) & ~0x3FFFULL; // align to 16KB
        k_memcpy((void *)rd_pa, ramdisk_data, ramdisk_size);
        max_pa = rd_pa + ramdisk_size;
        ramoops_print_hex("[HAKIOS-KLIMT] Ramdisk loaded at PA: ", rd_pa);
    }

    // 3. Build Apple Device Tree (ADT)
    uint64_t dt_pa = (max_pa + 0x3FFFFULL) & ~0x3FFFFULL; // align to 256KB
    struct dt_writer w;
    w.base = (uint8_t *)dt_pa;
    w.cur = (uint8_t *)dt_pa;
    w.end = (uint8_t *)dt_pa + 0x40000;
    w.depth = 0;

    dt_begin(&w, "device-tree");
    if (have_identity) {
        identity_emit(&w, &identity.sections[0]);
        dt_prop_str(&w, "platform-name", identity.platform);
    } else {
        dt_prop_str(&w, "model", "Xiaomi 15T Pro");
        dt_prop_str(&w, "target-type", "klimt");
        dt_prop_str(&w, "platform-name", "mt6991");
    }
    dt_prop_u32(&w, "#address-cells", 2);
    dt_prop_u32(&w, "#size-cells", 2);

    dt_begin(&w, "chosen");
    uint8_t seed[64];
    k_memset(seed, 0x5a, sizeof(seed));
    dt_prop(&w, "random-seed", seed, sizeof(seed));
    dt_prop_u64(&w, "dram-base", phys_base);
    dt_prop_u64(&w, "dram-size", mem_size);
    dt_prop_u32(&w, "debug-enabled", 1);
    dt_prop_u32(&w, "display-scale", have_identity ? identity.scale : 3);
    // Not the identity's 1125x2436: the system image lacks that screen's BoundingPathBitmap asset, SpringBoard aborts
    uint32_t dsize[2] = { FB_WIDTH, FB_HEIGHT };
    dt_prop(&w, "display-size", dsize, sizeof(dsize));
    dt_prop_u32(&w, "display-rotation", 0);
    dt_prop_str(&w, "psci-method", "smc");
    dt_prop_str(&w, "darwin-board", "klimt");
    if (springboard_mode && klimt_ufs_xnusys_blocks != 0) {
        // The kernel's own UFS driver (board/ufshc.c, ufs_klimt=1) reads xnusys through the controller the shim
        // brought up: {controller PA, DMA window PA (1 MiB below 4 GiB, free in phone.dts reserved-memory, the
        // shim's own buffers lie below it), LUN, LBA size, partition first LBA, partition blocks (GPT), Darwin
        // image blocks (NXSB)}, u64 each; board/ufs.c ufs_klimt_init reads these seven in this order
        uint64_t ufs_klimt[7] = { 0x16810000ULL, 0xA0100000ULL, 2ULL, 4096ULL,
                                  klimt_ufs_xnusys_lba, klimt_ufs_xnusys_part_blocks, klimt_ufs_xnusys_blocks };
        dt_prop(&w, "hakios,ufs-klimt", ufs_klimt, sizeof(ufs_klimt));
    }
    // The refresh control word's physical address (core1_refresh_loop): the image is at load_pa, _start is its first byte
    dt_prop_u64(&w, "hakios,refresh-ctl", load_pa + ((uint64_t)(uintptr_t)&refresh_ctl - (uint64_t)(uintptr_t)_start));
    dt_prop_str(&w, "firmware-version", "iBoot-8422.100.650");
    static const uint8_t no_behavior[16] = { 0 };
    static const uint8_t wifi_mac[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
    static const uint8_t bt_mac[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x56 };
    static uint8_t manifest_hash[48];
    for (int i = 0; i < 48; i++) manifest_hash[i] = (uint8_t)(0xA5 ^ i);
    dt_prop_u64(&w, "unique-chip-id", 0x0000112233445566ULL);
    dt_prop_u32(&w, "chip-id", 0x8015);
    dt_prop_u32(&w, "board-id", 0x06);
    dt_prop(&w, "mac-address-wifi0", wifi_mac, sizeof(wifi_mac));
    dt_prop(&w, "mac-address-bluetooth0", bt_mac, sizeof(bt_mac));
    dt_prop(&w, "boot-manifest-hash", manifest_hash, sizeof(manifest_hash));
    dt_prop(&w, "software-behavior", no_behavior, sizeof(no_behavior));
    dt_prop_u32(&w, "certificate-production-status", 1);
    dt_prop_u32(&w, "certificate-security-mode", 1);
    dt_prop_u32(&w, "effective-production-status-ap", 1);
    dt_prop_u32(&w, "effective-security-mode-ap", 1);
    dt_prop_u32(&w, "secure-boot", 1);
    dt_prop_u32(&w, "production-cert", 1);
    dt_prop_u32(&w, "development-cert", 0);
    dt_prop_u32(&w, "embedded-panic-log-size", (uint32_t)PANIC_LOG_SIZE);

    static uint8_t nvram_buf[NVRAM_BANK_SIZE];
    build_nvram(nvram_buf);
    dt_prop_u32(&w, "nvram-bank-size", (uint32_t)NVRAM_BANK_SIZE);
    dt_prop_u32(&w, "nvram-bank-count", 1);
    dt_prop_u32(&w, "nvram-current-bank", 0);
    dt_prop(&w, "nvram-proxy-data", nvram_buf, sizeof(nvram_buf));

    dt_begin(&w, "memory-map");
    if (springboard_mode) {
        uint64_t root_param[2] = { system_pa, system_bytes };
        uint64_t small_param[2] = { rd_pa, (uint64_t)ramdisk_size };
        dt_prop(&w, "RAMDisk", root_param, sizeof(root_param));
        dt_prop(&w, "RAMDisk1", small_param, sizeof(small_param));
    } else if (ramdisk_size > 0) {
        uint64_t rd_param[2] = { rd_pa, (uint64_t)ramdisk_size };
        dt_prop(&w, "RAMDisk", rd_param, sizeof(rd_param));
    }
    dt_end(&w);
    dt_end(&w); // chosen

    // MobileGestalt reads IODeviceTree:/product (this was under /chosen, where nobody looks: no Dynamic Island). Only what
    // the island takes: with all of it iOS also expects the iPhone's exclaves, haptics and cameras, which are not here
    if (have_identity) {
        static const char *const wanted[] = { "island-notch-location", "artwork-device-subtype", "artwork-scale-factor" };
        dt_begin(&w, "product");
        for (uint32_t i = 0; i < sizeof(wanted) / sizeof(wanted[0]); i++) {
            identity_emit_one(&w, &identity.sections[1], wanted[i]);
        }
        dt_end(&w);
    }

    dt_begin(&w, "defaults");
    dt_prop_u32(&w, "kern.vm_compressor", 2);
    dt_end(&w);

    dt_begin(&w, "options");
    dt_end(&w);

    /* MobileGestalt's HomeButtonType: the gesture, no home button (as run.c's buttons node) */
    dt_begin(&w, "buttons");
    dt_prop_u32(&w, "home-button-type", 2);
    dt_prop_u32(&w, "opposed-power-vol-buttons", 1);
    dt_end(&w);

    dt_begin(&w, "pram");
    uint64_t pram_reg[2] = { phys_base + mem_size - PANIC_LOG_RESERVE, PANIC_LOG_SIZE };
    dt_prop(&w, "reg", pram_reg, sizeof(pram_reg));
    dt_end(&w);

    dt_begin(&w, "cpus");
    dt_prop_u32(&w, "#address-cells", 1);
    dt_prop_u32(&w, "#size-cells", 0);
    // Give XNU 7 cores: 3x A720 (0x000..0x200), 3x X4 (0x400..0x600), 1x X925 (0x700).
    // Core 3 (0x300, A720) runs the 60 Hz DSI0 refresh & WDT kicker loop.
    uint32_t cpu_mpidrs[7] = { 0x000, 0x100, 0x200, 0x400, 0x500, 0x600, 0x700 };
    uint64_t cntfrq;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(cntfrq));
    for (int i = 0; i < 7; i++) {
        char cpuname[8];
        cpuname[0] = 'c';
        cpuname[1] = 'p';
        cpuname[2] = 'u';
        cpuname[3] = '0' + i;
        cpuname[4] = 0;

        dt_begin(&w, cpuname);
        dt_prop_str(&w, "device_type", "cpu");
        dt_prop_u32(&w, "reg", cpu_mpidrs[i]);
        dt_prop_u32(&w, "cpu-id", (uint32_t)i);
        dt_prop_str(&w, "state", (i == 0) ? "running" : "waiting");
        dt_prop_u64(&w, "timebase-frequency", cntfrq ? cntfrq : 19200000ULL);
        dt_prop_u64(&w, "fixed-frequency", cntfrq ? cntfrq : 19200000ULL);
        dt_prop_u64(&w, "clock-frequency", 2000000000ULL);
        dt_prop_u64(&w, "bus-frequency", 100000000ULL);
        dt_prop_u64(&w, "memory-frequency", 100000000ULL);
        dt_prop_u64(&w, "peripheral-frequency", 24000000ULL);
        dt_end(&w);
    }
    dt_end(&w); // cpus

    dt_begin(&w, "arm-io");
    dt_prop_str(&w, "device_type", "klimt");
    uint64_t ranges[3] = { 0, 0x0c000000ULL, 0x34000000ULL };
    dt_prop(&w, "ranges", ranges, sizeof(ranges));
    dt_prop_u32(&w, "#address-cells", 2);
    dt_prop_u32(&w, "#size-cells", 2);

    dt_begin(&w, "gic");
    dt_prop_str(&w, "device_type", "interrupt-controller");
    dt_prop_str(&w, "compatible", "arm,gic-v3");
    uint64_t gic_reg[4] = { 0x0c400000ULL - 0x0c000000ULL, 0x10000ULL,
                            0x0c440000ULL - 0x0c000000ULL, 0x200000ULL };
    dt_prop(&w, "reg", gic_reg, sizeof(gic_reg));
    dt_end(&w); // gic

    dt_end(&w); // arm-io
    dt_end(&w); // device-tree

    uint32_t dt_len = (uint32_t)(w.cur - w.base);
    ramoops_print_hex("[HAKIOS-KLIMT] Apple DeviceTree built at: ", dt_pa);
    ramoops_print_hex("[HAKIOS-KLIMT] Apple DeviceTree size: ", dt_len);

    // 4. Construct boot_args
    uint64_t ba_pa = (dt_pa + dt_len + 0xFFFULL) & ~0xFFFULL;
    struct boot_args *ba = (struct boot_args *)ba_pa;
    k_memset(ba, 0, sizeof(struct boot_args));

    ba->revision = 2;
    ba->version = 2;
    ba->virtBase = KERNEL_VIRT_BASE;
    ba->physBase = phys_base;
    ba->memSize = mem_size - PANIC_LOG_RESERVE;
    ba->memSizeActual = ba->memSize;
    ba->topOfKernelData = (ba_pa + sizeof(struct boot_args) + 0x3FFFULL) & ~0x3FFFULL;

    ba->video.v_baseAddr = FB_BASE_ADDR;
    ba->video.v_display = 0; // Text console enabled for -v
    ba->video.v_rowBytes = FB_PITCH;
    ba->video.v_width = FB_WIDTH;
    ba->video.v_height = FB_HEIGHT;
    ba->video.v_depth = 32;

    ba->machineType = 0;
    ba->deviceTreeP = dt_pa - slide; // Virtual address in kernel space
    ba->deviceTreeLength = dt_len;

    static const char args[] = "-v debug=0x14e keepsyms=1 cpus=7 mali=3 touchscreen=1 serial=0 rd=md0 root_apfs=ufs_xnusys cs_enforcement_disable=1 amfi_get_out_of_my_way=1 launchd_unsecure_cache=1 gl=0 camtl=1 fb_hz=120 mali_heap_uncached=1 metal=1 loader_return_after=600 ufs_klimt=1 ufs_write=1 var_store=1 var_store_only=mobile/Library/Caches/hakios-metal-cache touch_spi=1 battery_klimt=1 dram_level=8 dram_after=5 gpu_pass=1 fast_cpus=0x78 cputop=10 fb_direct=1 fb_queue=2 pictures=12 cpuprof=backboardd,SpringBoard,GLTest cpuprof_s=40 cpuprof_n=3";
    _Static_assert(sizeof(args) <= sizeof(ba->commandLine), "the boot arguments do not fit in boot_args");
    k_memcpy(ba->commandLine, args, k_strlen(args) + 1);

    ramoops_print_hex("[HAKIOS-KLIMT] boot_args built at: ", ba_pa);
    ramoops_print_hex("[HAKIOS-KLIMT] topOfKernelData: ", ba->topOfKernelData);

    // 5. Start background 60 Hz display refresh & WDT kicker on Core 3 (0x300, A720) via PSCI
    int64_t psci_res = psci_cpu_on(0x300, (uint64_t)(uintptr_t)&_secondary_entry, 0);
    ramoops_print_hex("[HAKIOS-KLIMT] PSCI CPU_ON Core 3 worker status: ", (uint64_t)psci_res);

    // Patch XNULDRST slot in kernel image so any early exception in start.s logs ESR/ELR/FAR to ramoops
    for (uint64_t p = phys_base; p + 32 <= kernel_end_pa; p += 8) {
        volatile uint64_t *slot = (volatile uint64_t *)p;
        if (slot[0] == 0x545352444C554E58ULL) { // "XNULDRST"
            slot[1] = (uint64_t)(uintptr_t)&_xnu_return_stub;
            slot[2] = 0;
            slot[3] = slide;
            ramoops_print_hex("[HAKIOS-KLIMT] Patched XNULDRST at ", p);
            break;
        }
    }
    ramoops_print_hex("[HAKIOS-KLIMT] entry_pa[0..7]=", *(volatile uint64_t *)entry_pa);
    uint64_t cur_el = 0;
    __asm__ volatile("mrs %0, CurrentEL" : "=r"(cur_el));
    ramoops_print_hex("[HAKIOS-KLIMT] CurrentEL: ", cur_el >> 2);

    ramoops_write("[HAKIOS-KLIMT] Flushing D-cache for XNU...\n");
    dc_civac_range(phys_base, kernel_end_pa - phys_base);
    if (system_data && system_size > 0 && system_pa) dc_civac_range(system_pa, system_bytes);
    if (rd_pa) dc_civac_range(rd_pa, ba->topOfKernelData - rd_pa);
    else dc_civac_range(dt_pa, ba->topOfKernelData - dt_pa);

    ramoops_print_hex("[HAKIOS-KLIMT] ms since power on, shim end: ", klimt_ms());
    ramoops_write("[HAKIOS-KLIMT] Calling jump_to_kernel into Apple XNU...\n");
    dsb_sy();
    isb();

    // 6. Jump into XNU
    jump_to_kernel(entry_pa, ba_pa);
}
