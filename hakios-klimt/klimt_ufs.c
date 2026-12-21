// SPDX-License-Identifier: BSD-2-Clause
// Fast MediaTek MT6991 (Dimensity 9400) UFSHCI reader for HakiOS klimt bootloader.
// Reads the iOS System APFS container from LUN 2 GPT partition "xnusys" directly into DRAM.
#include <stdint.h>

#define UFS_HC_BASE     0x16810000ULL
#define UFS_AO_BASE     0x168A0000ULL
#define UFS_SIP         0xC2000276U
#define UFS_DMA_BASE    0xA0000000ULL
#define UFS_UCD_OFF     0x1000U
#define UFS_RSP_OFF     0x0200U
#define UFS_PRDT_OFF    0x0400U
#define UFS_DATA_OFF    0x2000U
#define UFS_PRD_BYTES   (256U * 1024U) // JESD223 UFSHCI max per PRD entry (18-bit byte count)
#define UFS_MAX_PRDS    16U            // 16 * 256 KiB = 4 MiB per READ(10)
#define UFS_BOUNCE_BLKS 64U            // 256 KiB bounce limit if CAP.64AS == 0
#define UFS_TARGET_LUN  2U
// xnusys on LUN 2 (4 KiB LBAs), set by klimt_ufs_load_xnusys; klimt_display.c publishes it in /chosen.
// klimt_ufs_xnusys_part_blocks: the GPT partition's blocks; klimt_ufs_xnusys_blocks: the Darwin image's blocks (NXSB).
// The kernel's read fence is the partition; its write fence starts past the image (board/ufs.c, ufs_klimt_init).
uint64_t klimt_ufs_xnusys_lba, klimt_ufs_xnusys_blocks, klimt_ufs_xnusys_part_blocks;

extern void ramoops_write(const char *msg);
extern void ramoops_print_hex(const char *prefix, uint64_t val);

static inline uint32_t ufs_r32(uint32_t off) {
    return *(volatile uint32_t *)(UFS_HC_BASE + off);
}

static inline void ufs_w32(uint32_t off, uint32_t val) {
    __asm__ volatile("dsb sy" ::: "memory");
    *(volatile uint32_t *)(UFS_HC_BASE + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline uint32_t ufs_ao_r32(uint32_t off) {
    return *(volatile uint32_t *)(UFS_AO_BASE + off);
}

static inline void ufs_ao_w32(uint32_t off, uint32_t val) {
    __asm__ volatile("dsb sy" ::: "memory");
    *(volatile uint32_t *)(UFS_AO_BASE + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

static uint64_t ufs_sip(uint32_t sel, uint32_t a, uint32_t b) {
    register uint64_t r0 __asm__("x0") = UFS_SIP;
    register uint64_t r1 __asm__("x1") = sel;
    register uint64_t r2 __asm__("x2") = a;
    register uint64_t r3 __asm__("x3") = b;
    __asm__ volatile("smc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3) : "memory");
    return r0;
}

static void ufs_rmw(uint32_t off, uint32_t mask, uint32_t val) {
    ufs_w32(off, (ufs_r32(off) & ~mask) | val);
}

static void ufs_ao_set(uint32_t off, uint32_t bits) {
    ufs_ao_w32(off, ufs_ao_r32(off) | bits);
}

static void ufs_udelay(uint32_t us) {
    uint64_t frq, start, now;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
    if (!frq) frq = 13000000ULL;
    uint64_t ticks = (frq * (uint64_t)us) / 1000000ULL;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(start));
    do {
        __asm__ volatile("mrs %0, cntpct_el0" : "=r"(now));
    } while ((now - start) < ticks);
}

static void ufs_delay(uint32_t iters) {
    for (volatile uint32_t i = 0; i < iters; i++) {
        __asm__ volatile("yield");
    }
}

static void ufs_civac(const void *addr, uint64_t len) {
    uintptr_t p = (uintptr_t)addr & ~63ULL;
    uintptr_t end = ((uintptr_t)addr + len + 63ULL) & ~63ULL;
    for (; p < end; p += 64) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static void ufs_zero(void *dst, uint64_t n) {
    volatile uint64_t *d8 = (volatile uint64_t *)dst;
    for (uint64_t i = 0; i < n / 8; i++) d8[i] = 0;
}

static void ufs_copy64(void *dst, const void *src, uint64_t n) {
    volatile uint64_t *d = (volatile uint64_t *)dst;
    const volatile uint64_t *s = (const volatile uint64_t *)src;
    for (uint64_t i = 0; i < n / 8; i++) d[i] = s[i];
}

static uint32_t ufs_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t ufs_le64(const uint8_t *p) {
    return (uint64_t)ufs_le32(p) | ((uint64_t)ufs_le32(p + 4) << 32);
}

static void ufs_put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static uint32_t ufs_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static int ufs_wait_reg(uint32_t off, uint32_t mask, uint32_t val, uint32_t loops) {
    for (uint32_t i = 0; i < loops; i++) {
        if ((ufs_r32(off) & mask) == val) return 1;
        ufs_delay(10000);
    }
    return 0;
}

static int ufs_uic_cmd(uint32_t cmd, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t *out_a3) {
    for (uint32_t i = 0; i < 50000; i++) {
        if (ufs_r32(0x30) & 8) break;
        ufs_udelay(10);
    }
    if (!(ufs_r32(0x30) & 8)) return 0;
    ufs_w32(0x20, 0x400);
    ufs_w32(0x94, a1);
    ufs_w32(0x98, a2);
    ufs_w32(0x9C, a3);
    ufs_w32(0x90, cmd);
    for (uint32_t i = 0; i < 50000; i++) {
        uint32_t is = ufs_r32(0x20);
        if (is & 0x400) {
            uint32_t res = ufs_r32(0x98) & 0xff;
            if (out_a3) *out_a3 = ufs_r32(0x9C);
            ufs_w32(0x20, 0x404);
            return res == 0;
        }
        ufs_udelay(10);
    }
    return 0;
}

static int ufs_dme_get(uint32_t attr, uint32_t *val) {
    return ufs_uic_cmd(0x01, attr << 16, 0, 0, val);
}

static int ufs_dme_set(uint32_t attr, uint32_t val) {
    return ufs_uic_cmd(0x02, attr << 16, 0, val, 0);
}

static void ufs_set_hs_mode(void) {
    uint32_t max_gear = 0, tx_lanes = 1, rx_lanes = 1;
    if (!ufs_dme_get(0x1587, &max_gear) || max_gear == 0) max_gear = 3;
    if (!ufs_dme_get(0x1520, &tx_lanes) || tx_lanes == 0) tx_lanes = 1;
    if (!ufs_dme_get(0x1540, &rx_lanes) || rx_lanes == 0) rx_lanes = 1;
    uint32_t gear = max_gear > 3 ? 3 : max_gear; // HS-G3 (Rate B, 2 lanes ~ 1.2 GB/s, safe without HS-G4/5 PHY adapt)
    if (tx_lanes > 2) tx_lanes = 2;
    if (rx_lanes > 2) rx_lanes = 2;

    ufs_dme_set(0x1568, gear);     // PA_TxGear
    ufs_dme_set(0x1583, gear);     // PA_RxGear
    ufs_dme_set(0x1569, 1);        // PA_TxTermination
    ufs_dme_set(0x1584, 1);        // PA_RxTermination
    ufs_dme_set(0x156A, 2);        // PA_HSSeries = Rate B
    ufs_dme_set(0x1560, tx_lanes); // PA_ActiveTxDataLanes
    ufs_dme_set(0x1580, rx_lanes); // PA_ActiveRxDataLanes

    ufs_w32(0x20, 0x10); // clear IS.UPMS
    if (ufs_dme_set(0x1571, 0x11)) { // PA_PWRMODE = Fast/Fast
        for (uint32_t i = 0; i < 50000; i++) {
            if (ufs_r32(0x20) & 0x10) break;
            ufs_udelay(10);
        }
        ufs_w32(0x20, 0x10);
    }
    ramoops_print_hex("[UFS] HS gear=", gear);
    ramoops_print_hex("[UFS] HS HCS=", ufs_r32(0x30));
}

static int ufs_dme_rmw(uint32_t attr, uint32_t mask, uint32_t bits) {
    uint32_t val = 0;
    if (!ufs_uic_cmd(0x01, attr << 16, 0, 0, &val)) return 0;
    return ufs_dme_set(attr, (val & ~mask) | bits);
}

static int ufs_submit_pa(uint32_t dir, uint64_t data_pa, uint32_t data_bytes, uint32_t timeout_ms) {
    uint8_t *dma = (uint8_t *)UFS_DMA_BASE;
    volatile uint32_t *utrd = (volatile uint32_t *)dma;
    for (uint32_t i = 0; i < 8; i++) utrd[i] = 0;

    uint32_t prd_cnt = 0;
    if (data_bytes) {
        uint32_t *prd = (uint32_t *)(dma + UFS_UCD_OFF + UFS_PRDT_OFF);
        uint32_t rem = data_bytes;
        uint64_t addr = data_pa;
        while (rem > 0) {
            uint32_t seg = rem > UFS_PRD_BYTES ? UFS_PRD_BYTES : rem;
            prd[0] = (uint32_t)addr;
            prd[1] = (uint32_t)(addr >> 32);
            prd[2] = 0;
            prd[3] = seg - 1U;
            prd += 4;
            addr += seg;
            rem -= seg;
            prd_cnt++;
        }
        ufs_civac((const void *)(uintptr_t)data_pa, data_bytes);
    }

    uint64_t ucd_pa = UFS_DMA_BASE + UFS_UCD_OFF;
    utrd[0] = 0x10000000U | (dir << 25);
    utrd[2] = 0x0fU;
    utrd[4] = (uint32_t)ucd_pa;
    utrd[5] = (uint32_t)(ucd_pa >> 32);
    utrd[6] = (512U >> 2) | ((UFS_RSP_OFF >> 2) << 16);
    utrd[7] = prd_cnt | ((UFS_PRDT_OFF >> 2) << 16);

    ufs_civac(dma, UFS_UCD_OFF + UFS_PRDT_OFF + prd_cnt * 16U);
    ufs_w32(0x20, 1);
    ufs_w32(0x58, 1);

    uint64_t frq, start, now;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
    if (!frq) frq = 13000000ULL;
    uint64_t deadline = (frq * (uint64_t)timeout_ms) / 1000ULL;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(start));

    for (;;) {
        uint32_t dbr = ufs_r32(0x58);
        uint32_t is = ufs_r32(0x20);
        if ((dbr & 1U) == 0) {
            ufs_civac(dma, UFS_UCD_OFF + UFS_PRDT_OFF);
            if (data_bytes) ufs_civac((const void *)(uintptr_t)data_pa, data_bytes);
            if ((utrd[2] & 0xffU) != 0) {
                ramoops_print_hex("[UFS] submit bad OCS: ", utrd[2]);
                ramoops_print_hex("[UFS] submit IS: ", ufs_r32(0x20));
                return 0;
            }
            return 1;
        }
        uint32_t is2 = is;
        if (is2 & 0x70080U) {
            ramoops_print_hex("[UFS] submit fatal IS: ", is);
            return 0;
        }
        __asm__ volatile("mrs %0, cntpct_el0" : "=r"(now));
        if ((now - start) >= deadline) {
            ufs_civac(dma, 64);
            ramoops_print_hex("[UFS] submit timeout IS: ", is);
            ramoops_print_hex("[UFS] submit timeout DBR: ", ufs_r32(0x58));
            ramoops_print_hex("[UFS] submit timeout HCS: ", ufs_r32(0x30));
            ramoops_print_hex("[UFS] submit timeout OCS: ", utrd[2]);
            ramoops_print_hex("[UFS] submit timeout UTRLBA: ", ufs_r32(0x50));
            return 0;
        }
        __asm__ volatile("yield");
    }
}

static int ufs_nop(void) {
    uint8_t *ucd = (uint8_t *)(UFS_DMA_BASE + UFS_UCD_OFF);
    ufs_zero(ucd, UFS_PRDT_OFF + 16);
    ucd[3] = 1;
    if (!ufs_submit_pa(0, 0, 0, 500)) return 0;
    const uint8_t *rsp = ucd + UFS_RSP_OFF;
    return rsp[0] == 0x20 && rsp[3] == 1 && rsp[6] == 0 && rsp[7] == 0;
}

static int ufs_query_read(uint8_t opcode, uint8_t idn, uint32_t *val) {
    uint8_t *ucd = (uint8_t *)(UFS_DMA_BASE + UFS_UCD_OFF);
    ufs_zero(ucd, UFS_PRDT_OFF + 16);
    ucd[0] = 0x16;
    ucd[3] = 1;
    ucd[5] = 0x01;
    ucd[12] = opcode;
    ucd[13] = idn;
    if (!ufs_submit_pa(0, 0, 0, 500)) return 0;
    const uint8_t *rsp = ucd + UFS_RSP_OFF;
    if (rsp[0] != 0x36 || rsp[3] != 1 || rsp[6] != 0) return 0;
    *val = ufs_be32(rsp + 20);
    return 1;
}

static int ufs_query_flag(uint8_t opcode, uint8_t idn, uint32_t *val) {
    uint8_t *ucd = (uint8_t *)(UFS_DMA_BASE + UFS_UCD_OFF);
    ufs_zero(ucd, UFS_PRDT_OFF + 16);
    ucd[0] = 0x16;
    ucd[3] = 1;
    ucd[5] = (opcode == 0x06) ? 0x81 : 0x01; // 0x81 = standard write, 0x01 = standard read
    ucd[12] = opcode;
    ucd[13] = idn;
    if (!ufs_submit_pa(0, 0, 0, 500)) return 0;
    const uint8_t *rsp = ucd + UFS_RSP_OFF;
    if (rsp[0] != 0x36 || rsp[3] != 1 || rsp[6] != 0) return 0;
    if (val) *val = rsp[23];
    return 1;
}

static int ufs_scsi_pa_dir(uint8_t lun, const uint8_t *cdb, uint32_t cdb_len, uint64_t data_pa, uint32_t data_bytes, int is_write) {
    for (int attempt = 0; attempt < 20; attempt++) {
        uint8_t *ucd = (uint8_t *)(UFS_DMA_BASE + UFS_UCD_OFF);
        ufs_zero(ucd, UFS_PRDT_OFF + UFS_MAX_PRDS * 16U);
        ucd[0] = 0x01;
        ucd[1] = data_bytes ? (is_write ? 0x20 : 0x40) : 0x00;
        ucd[2] = lun;
        ufs_put_be32(ucd + 12, data_bytes);
        for (uint32_t i = 0; i < cdb_len; i++) ucd[16 + i] = cdb[i];
        if (!ufs_submit_pa(data_bytes ? (is_write ? 1U : 2U) : 0U, data_pa, data_bytes, 2000)) return 0;
        const uint8_t *rsp = ucd + UFS_RSP_OFF;
        if (rsp[0] == 0x21 && rsp[2] == lun && rsp[6] == 0 && rsp[7] == 0) return 1;
        uint8_t sk = rsp[36] & 0x0f; // Fixed sense key
        if (attempt < 19 && rsp[0] == 0x21 && rsp[7] == 0x02 && (sk == 0x06 || sk == 0x02)) {
            if (attempt == 0) {
                ramoops_print_hex("[UFS] retry sense[0..7]=", ufs_le64(rsp + 32));
                ramoops_print_hex("[UFS] retry sense[8..15]=", ufs_le64(rsp + 40));
            }
            ufs_udelay(5000);
            continue;
        }
        ramoops_print_hex("[UFS] scsi bad rsp[0..7]=", ufs_le64(rsp));
        ramoops_print_hex("[UFS] scsi rsp[8..15]=", ufs_le64(rsp + 8));
        ramoops_print_hex("[UFS] scsi sense[0..7]=", ufs_le64(rsp + 32));
        ramoops_print_hex("[UFS] scsi sense[8..15]=", ufs_le64(rsp + 40));
        return 0;
    }
    return 0;
}

static int ufs_scsi_pa(uint8_t lun, const uint8_t *cdb, uint32_t cdb_len, uint64_t data_pa, uint32_t data_bytes) {
    return ufs_scsi_pa_dir(lun, cdb, cdb_len, data_pa, data_bytes, 0);
}

static int ufs_write4k_one(uint8_t lun, uint64_t lba, uint64_t src_pa) {
    uint8_t cdb[10] = {
        0x2A, 0,
        (uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba,
        0, 0, 1, 0
    };
    return ufs_scsi_pa_dir(lun, cdb, 10, src_pa, 4096U, 1);
}

static int ufs_read4k(uint8_t lun, uint64_t lba, uint32_t blocks, uint64_t dst_pa, int use_bounce) {
    uint32_t max_blks = use_bounce ? UFS_BOUNCE_BLKS : 256U; // 1 MiB (4 PRDs) direct, 256 KiB bounce
    uint32_t done_blks = 0, next_mark = 131072U; // log every 512 MiB
    while (blocks > 0) {
        uint32_t chunk = blocks > max_blks ? max_blks : blocks;
        uint8_t cdb[10] = {
            0x28, 0,
            (uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba,
            0, (uint8_t)(chunk >> 8), (uint8_t)chunk, 0
        };
        if (!use_bounce) {
            if (!ufs_scsi_pa(lun, cdb, 10, dst_pa, chunk * 4096U)) return 0;
        } else {
            if (!ufs_scsi_pa(lun, cdb, 10, UFS_DMA_BASE + UFS_DATA_OFF, chunk * 4096U)) return 0;
            ufs_copy64((void *)(uintptr_t)dst_pa, (const void *)(UFS_DMA_BASE + UFS_DATA_OFF), (uint64_t)chunk * 4096U);
        }
        dst_pa += (uint64_t)chunk * 4096ULL;
        lba += chunk;
        blocks -= chunk;
        done_blks += chunk;
        if (done_blks >= next_mark) {
            ramoops_print_hex("[UFS] read blocks=", done_blks);
            next_mark += 131072U;
        }
    }
    return 1;
}

int klimt_ufs_bringup(void) {
    ramoops_print_hex("[UFS] CAP: ", ufs_r32(0x00));
    ramoops_print_hex("[UFS] HCS: ", ufs_r32(0x30));
    ramoops_print_hex("[UFS] HCE: ", ufs_r32(0x34));
    ramoops_print_hex("[UFS] IS : ", ufs_r32(0x20));
    ramoops_print_hex("[UFS] DBR: ", ufs_r32(0x58));

    ramoops_print_hex("[UFS] REFCLK(0x144): ", ufs_r32(0x144));
    if (!(ufs_r32(0x34) & 1)) {
        ramoops_write("[UFS] HCE=0, enabling...\n");
        if (!(ufs_r32(0x144) & 2)) {
            ufs_w32(0x144, 1);
            for (uint32_t i = 0; i < 500; i++) {
                if (ufs_r32(0x144) & 2) break;
                ufs_udelay(100);
            }
            ramoops_print_hex("[UFS] REFCLK after: ", ufs_r32(0x144));
        }
        ufs_w32(0x18, 0);
        ufs_w32(0x34, 1);
        ufs_udelay(600);
        if (!ufs_wait_reg(0x34, 1, 1, 500)) { ramoops_write("[UFS] HCE timeout\n"); return 0; }
        ramoops_print_hex("[UFS] HCE=1 HCS: ", ufs_r32(0x30));
    }

    if (!(ufs_r32(0x30) & 1)) {
        ramoops_write("[UFS] MT6991 power/reset/linkup...\n");
        ufs_sip(1U << 9, 0, 0);
        ufs_sip(1U << 9, 1, 0);
        if ((ufs_r32(0x144) & 3) != 3) {
            ufs_sip(1U << 3, 1, 0);
            ufs_w32(0x144, 1);
            for (uint32_t i = 0; i < 300; i++) {
                if ((ufs_r32(0x144) & 3) == 3) break;
                ufs_udelay(10);
            }
            ufs_udelay(32);
            ufs_sip(1U << 3, 1, 1);
        }
        // DeviceReset
        ufs_sip(2, 0, 0);
        ufs_w32(0x34, 0);
        ufs_wait_reg(0x34, 1, 0, 500);
        ufs_udelay(10);
        ufs_sip(2, 1, 0);
        ufs_udelay(15000);
        // HostReset (DALI_UFS_AO 0x168A0000)
        ufs_ao_set(0x148, 7);
        ufs_udelay(100);
        ufs_ao_set(0x14C, 7);
        ufs_w32(0x18, 0);
        ufs_w32(0x24, 0);
        ufs_rmw(0x140, 0, 0x80);
        ufs_rmw(0x160, (0x7FFFU << 8) | (1U << 28), 0x453000U | (1U << 25));
        // HCE=1
        ufs_w32(0x34, 1);
        ufs_udelay(600);
        if (!ufs_wait_reg(0x34, 1, 1, 500)) { ramoops_write("[UFS] HCE timeout\n"); return 0; }
        // PreLink
        ufs_dme_set(0xD0A8, 0);
        ufs_dme_set(0x155E, 0);
        ufs_dme_rmw(0xD0A6, 1U << 6, 0);
        // LinkStartup: wait for IS.UCCS (0x400), ignoring IS.UE (0x04) during line reset
        ufs_w32(0x20, 0x404);
        ufs_w32(0x94, 0);
        ufs_w32(0x98, 0);
        ufs_w32(0x9C, 0);
        ufs_w32(0x90, 0x16);
        int uccs = 0;
        for (uint32_t s = 0; s < 50000; s++) {
            if (ufs_r32(0x20) & 0x400) { uccs = 1; break; }
            ufs_udelay(10);
        }
        ramoops_print_hex("[UFS] link uccs=", (uint64_t)uccs);
        ramoops_print_hex("[UFS] link IS: ", ufs_r32(0x20));
        ramoops_print_hex("[UFS] link HCS: ", ufs_r32(0x30));
        ramoops_print_hex("[UFS] link UICRES: ", ufs_r32(0x98));
        ufs_w32(0x20, 0x404);
        int dp = 0;
        for (uint32_t p = 0; p < 50000; p++) {
            if (ufs_r32(0x30) & 1) { dp = 1; break; }
            ufs_udelay(10);
        }
        if (!dp) { ramoops_write("[UFS] Link startup failed (DP=0)\n"); return 0; }
        // PostLink
        ufs_dme_rmw(0xD09E, 0, 0x100);
        ufs_dme_rmw(0xD0A6, 0, 0xD);
        ufs_dme_rmw(0xD0A1, 1U << 5, 0);
        ramoops_print_hex("[UFS] PostLink HCS: ", ufs_r32(0x30));
    }

    for (uint32_t i = 0; i < 500; i++) {
        if (!ufs_r32(0x58) && !ufs_r32(0x78)) break;
        ufs_delay(1000);
    }
    if (ufs_r32(0x58) || ufs_r32(0x78)) { ramoops_write("[UFS] DBR busy\n"); return 0; }
    if (ufs_r32(0x20) & 0x70080U) { ramoops_print_hex("[UFS] Fatal IS: ", ufs_r32(0x20)); return 0; }

    ramoops_write("[UFS] Stopping queues...\n");
    ufs_w32(0x24, 0);
    if (ufs_r32(0x60) & 1) {
        ufs_w32(0x60, 0);
        if (!ufs_wait_reg(0x60, 1, 0, 500)) { ramoops_write("[UFS] UTRLRSR stop timeout\n"); return 0; }
    }
    if (ufs_r32(0x70) & 1) {
        ufs_w32(0x70, 0);
        if (!ufs_wait_reg(0x70, 1, 0, 500)) { ramoops_write("[UFS] UTMRLRSR stop timeout\n"); return 0; }
    }

    ramoops_print_hex("[UFS] Starting queue at ", UFS_DMA_BASE);
    ufs_zero((void *)UFS_DMA_BASE, 4096);
    ufs_civac((void *)UFS_DMA_BASE, 4096);
    ufs_w32(0x50, (uint32_t)UFS_DMA_BASE);
    ufs_w32(0x54, (uint32_t)(UFS_DMA_BASE >> 32));
    ufs_w32(0x20, 0xffffffffU);
    ufs_w32(0x60, 1);
    if (!ufs_wait_reg(0x60, 1, 1, 500) || !ufs_wait_reg(0x30, 2, 2, 1000)) {
        ramoops_print_hex("[UFS] startQueue timeout HCS: ", ufs_r32(0x30));
        return 0;
    }

    ramoops_write("[UFS] Sending NOP OUT...\n");
    if (!ufs_nop()) { ramoops_write("[UFS] NOP OUT failed\n"); return 0; }
    ramoops_write("[UFS] NOP OUT OK, fDeviceInit + SSU...\n");
    (void)ufs_query_flag(0x06, 0x01, 0); // SET_FLAG fDeviceInit
    for (int i = 0; i < 100; i++) {
        uint32_t flag = 1;
        if (ufs_query_flag(0x05, 0x01, &flag) && flag == 0) break;
        ufs_udelay(5000);
    }
    uint32_t power = 0;
    if (!ufs_query_read(0x03, 0x02, &power)) { ramoops_write("[UFS] power query failed\n"); return 0; }
    ramoops_print_hex("[UFS] power=", power);
    uint8_t ssu_dev[6] = { 0x1b, 0, 0, 0, 0x10, 0 };
    (void)ufs_scsi_pa(0xd0, ssu_dev, 6, 0, 0);
    uint8_t ssu_lu[6] = { 0x1b, 0, 0, 0, 0x01, 0 };
    (void)ufs_scsi_pa(UFS_TARGET_LUN, ssu_lu, 6, 0, 0);
    ufs_udelay(5000);
    uint8_t tur[6] = { 0, 0, 0, 0, 0, 0 };
    for (int i = 0; i < 20; i++) {
        if (ufs_scsi_pa(UFS_TARGET_LUN, tur, 6, 0, 0)) {
            ramoops_write("[UFS] LUN 2 TUR OK!\n");
            ufs_set_hs_mode();
            return 1;
        }
        ufs_delay(200000);
    }
    ramoops_write("[UFS] LUN 2 TUR failed\n");
    return 0;
}

// Find GPT partition "xnusys" on LUN 2, validate NXSB APFS header, and load all blocks directly to dst_pa.
int klimt_ufs_load_xnusys(uint64_t dst_pa, uint64_t max_bytes, uint64_t *out_bytes, uint64_t *out_lba) {
    uint8_t *blk = (uint8_t *)(UFS_DMA_BASE + 0x80000ULL);
    uint64_t blk_pa = UFS_DMA_BASE + 0x80000ULL;
    if (!ufs_read4k(UFS_TARGET_LUN, 1, 1, blk_pa, 0)) return -1;
    if (ufs_le64(blk) != 0x5452415020494645ULL) return -2; // "EFI PART"
    uint64_t entries_lba = ufs_le64(blk + 72);
    uint32_t count = ufs_le32(blk + 80);
    uint32_t entry_sz = ufs_le32(blk + 84);
    if (entry_sz != 128 || count == 0 || count > 256) return -3;

    uint32_t ent_blocks = (count * 128U + 4095U) / 4096U;
    uint64_t xnusys_lba = 0, xnusys_last = 0;
    const char wanted[] = "xnusys";
    for (uint32_t b = 0; b < ent_blocks; b++) {
        if (!ufs_read4k(UFS_TARGET_LUN, entries_lba + b, 1, blk_pa, 0)) return -4;
        for (uint32_t i = 0; i < 32; i++) {
            const uint8_t *e = blk + i * 128U;
            if (ufs_le64(e) == 0 && ufs_le64(e + 8) == 0) continue;
            int match = 1;
            for (int c = 0; c < (int)sizeof(wanted); c++) {
                if (e[56 + c * 2] != (uint8_t)wanted[c] || e[57 + c * 2] != 0) {
                    match = 0;
                    break;
                }
            }
            if (match) {
                xnusys_lba = ufs_le64(e + 32);
                xnusys_last = ufs_le64(e + 40);
                break;
            }
        }
        if (xnusys_lba) break;
    }
    if (!xnusys_lba || xnusys_last < xnusys_lba) return -5;
    *out_lba = xnusys_lba;

    if (!ufs_read4k(UFS_TARGET_LUN, xnusys_lba, 1, blk_pa, 0)) return -6;
    if (ufs_le32(blk + 32) != 0x4253584eU) return -7; // "NXSB"
    uint32_t bsize = ufs_le32(blk + 36);
    uint64_t bcount = ufs_le64(blk + 40);
    if (bsize != 4096 || bcount == 0) return -8;
    uint64_t total_bytes = bcount * 4096ULL;
    uint64_t part_bytes = (xnusys_last - xnusys_lba + 1ULL) * 4096ULL;
    if (total_bytes > part_bytes) return -9;
    if (dst_pa == 0) {
        *out_bytes = total_bytes;
        klimt_ufs_xnusys_lba = xnusys_lba;
        klimt_ufs_xnusys_part_blocks = xnusys_last - xnusys_lba + 1ULL;
        klimt_ufs_xnusys_blocks = bcount;
        return 0;
    }
    if (total_bytes > max_bytes) return -9;

    // Probe 1 block direct DMA to dst_pa; if >4GiB DMA is unsupported by current UFS/bus config, use 0xA0002000 bounce.
    int use_bounce = 0;
    if (dst_pa >= 0x100000000ULL) {
        uint8_t cdb[10] = { 0x28, 0, (uint8_t)(xnusys_lba >> 24), (uint8_t)(xnusys_lba >> 16), (uint8_t)(xnusys_lba >> 8), (uint8_t)xnusys_lba, 0, 0, 1, 0 };
        uint8_t *ucd = (uint8_t *)(UFS_DMA_BASE + UFS_UCD_OFF);
        ufs_zero(ucd, UFS_PRDT_OFF + 32);
        ucd[0] = 0x01; ucd[1] = 0x40; ucd[2] = UFS_TARGET_LUN;
        ufs_put_be32(ucd + 12, 4096);
        for (int i = 0; i < 10; i++) ucd[16 + i] = cdb[i];
        if (!ufs_submit_pa(2U, dst_pa, 4096, 200)) {
            ramoops_write("[UFS] >4GiB direct DMA failed, resetting queue & using bounce...\n");
            use_bounce = 1;
            ufs_w32(0x60, 0);
            ufs_wait_reg(0x60, 1, 0, 500);
            ufs_w32(0x20, 0xffffffffU);
            ufs_w32(0x60, 1);
            ufs_wait_reg(0x60, 1, 1, 500);
        }
    }
    ramoops_write(use_bounce ? "[UFS] xnusys read mode: bounce\n" : "[UFS] xnusys read mode: direct\n");
    if (!ufs_read4k(UFS_TARGET_LUN, xnusys_lba, (uint32_t)bcount, dst_pa, use_bounce)) return -10;
    *out_bytes = total_bytes;
    // The extent the kernel's own UFS driver reads through (klimt_display.c puts it in /chosen, "hakios,ufs-klimt")
    klimt_ufs_xnusys_lba = xnusys_lba;
    klimt_ufs_xnusys_part_blocks = xnusys_last - xnusys_lba + 1ULL;
    klimt_ufs_xnusys_blocks = bcount;
    return 0;
}
