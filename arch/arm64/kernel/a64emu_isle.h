/*
 * What stands in for an instruction of FEAT_CSSC (SMAX, UMAX, SMIN, UMIN, ABS, CTZ, CNT) on a processor without it: a few of
 * its own, made here, and whether the flags are needed behind it. Plain C, without the kernel: a64emu.c places what this
 * makes, and arch/arm64/tests/a64emu_isle_test.sh runs it on an arm64 machine against C written from the Arm ARM.
 */
#ifndef _ARM64_A64EMU_ISLE_H_
#define _ARM64_A64EMU_ISLE_H_

#include <stdint.h>
#include <stdbool.h>

#define A64EMU_ISLE_WORDS       12      /* the most isle_build() makes, the branch back not counted */
#define A64EMU_ISLE_LOOK        48      /* instructions isle_flags_dead() reads at most */

/* reads the instruction at pc: false when it cannot */
typedef bool (*isle_read_t)(void *context, uint64_t pc, uint32_t *instr);

static inline int64_t
isle_signed(uint32_t value, unsigned bits)
{
	return (int64_t)((uint64_t)value << (64 - bits)) >> (64 - bits);
}

/*
 * Whether nothing behind the instruction at pc reads the flags as it leaves them: every way on from there sets all four
 * of them, calls or returns (no call takes or gives flags) or stops, before it reads them. False when in doubt, also for
 * a jump through a register that is not a return or a call (a switch's targets may still read them).
 */
static bool
isle_flags_dead(isle_read_t read, void *context, uint64_t pc, unsigned forks, unsigned *left)
{
	uint32_t w;

	for (pc += 4;; pc += 4) {
		if (*left == 0 || !read(context, pc, &w)) {
			return false;
		}
		--*left;
		if ((w & 0x1fe00000U) == 0x1a800000U ||         /* CSEL, CSINC, CSINV, CSNEG */
		    (w & 0x1fe00000U) == 0x1a400000U ||         /* CCMP, CCMN */
		    (w & 0x1fe00000U) == 0x1a000000U ||         /* ADC, SBC and theirs, RMIF, SETF8, SETF16 */
		    (w & 0xff200c00U) == 0x1e200c00U ||         /* FCSEL */
		    (w & 0xff200c00U) == 0x1e200400U ||         /* FCCMP, FCCMPE */
		    (w & 0xff000000U) == 0x54000000U ||         /* B.cond, BC.cond */
		    (w & 0x3b200c00U) == 0x19000400U ||         /* CPY*, SET*: the later ones of the three read them */
		    (w & 0xff000000U) == 0x04000000U || (w & 0xff000000U) == 0x25000000U ||     /* SVE */
		    ((w & 0xff000000U) == 0xd5000000U &&        /* MRS, MSR, CFINV ... but the hints and the barriers */
		    (w & 0xfffff01fU) != 0xd503201fU && (w & 0xfffff01fU) != 0xd503301fU)) {
			return false;
		}
		if ((w & 0x3f800000U) == 0x31000000U ||         /* ADDS, SUBS: immediate */
		    (w & 0x3f200000U) == 0x2b000000U ||         /* ... shifted register */
		    (w & 0x3fe00000U) == 0x2b200000U ||         /* ... extended register */
		    (w & 0x7f800000U) == 0x72000000U ||         /* ANDS: immediate */
		    (w & 0x7f000000U) == 0x6a000000U ||         /* ANDS, BICS: shifted register */
		    (w & 0xff20fc07U) == 0x1e202000U) {         /* FCMP, FCMPE */
			return true;
		}
		if ((w & 0xfc000000U) == 0x94000000U ||         /* BL */
		    (w & 0xfffff000U) == 0xd63f0000U || (w & 0xfffff000U) == 0xd73f0000U ||     /* BLR and its signed forms */
		    (w & 0xfffff000U) == 0xd65f0000U ||         /* RET, RETAA, RETAB */
		    (w & 0xffe0001fU) == 0xd4200000U) {         /* BRK */
			return true;
		}
		if ((w & 0xfe000000U) == 0xd6000000U || (w & 0xff000000U) == 0xd4000000U ||     /* BR; SVC and theirs */
		    (w >> 16) == 0) {                           /* UDF */
			return false;
		}
		if ((w & 0xfc000000U) == 0x14000000U) {         /* B */
			pc += (uint64_t)(isle_signed(w & 0x3ffffffU, 26) * 4) - 4;
			continue;
		}
		if ((w & 0x7e000000U) == 0x34000000U || (w & 0x7e000000U) == 0x36000000U) {     /* CBZ, CBNZ; TBZ, TBNZ */
			int64_t by = (w & 0x02000000U) ? isle_signed((w >> 5) & 0x3fffU, 14) : isle_signed((w >> 5) & 0x7ffffU, 19);

			if (forks == 0 || !isle_flags_dead(read, context, pc + (uint64_t)(by * 4) - 4, forks - 1, left)) {
				return false;
			}
		}
	}
}

/* the general registers the instruction names, as a set */
static inline uint32_t
isle_regs(uint32_t instr)
{
	uint32_t set = 1U << (instr & 31) | 1U << ((instr >> 5) & 31);

	return (instr & 0x7fe0f000U) == 0x1ac06000U ? set | 1U << ((instr >> 16) & 31) : set;
}

/*
 * The words that do what instr does, into out; how many, or 0 for an instruction this does not do. With dead they may
 * leave other flags; without, the flags are as they were. They need no register but the instruction's own, except to keep
 * the flags: then one goes below the 128 bytes under the stack pointer that a function may use without moving it.
 */
static unsigned
isle_build(uint32_t instr, bool dead, uint32_t out[A64EMU_ISLE_WORDS])
{
	const uint32_t sf = instr & 0x80000000U, rd = instr & 31, rn = (instr >> 5) & 31;
	uint32_t *at = out, keep = 0;
	unsigned op;
	bool immediate = false;

	if (rd == 31) {
		return 0;
	}
	if ((instr & 0x7ffffc00U) == 0x5ac01800U) {             /* CTZ: RBIT, CLZ */
		*at++ = sf | 0x5ac00000U | rn << 5 | rd;
		*at++ = sf | 0x5ac01000U | rd << 5 | rd;
		return (unsigned)(at - out);
	}
	if ((instr & 0x7ffffc00U) == 0x5ac01c00U) {             /* CNT: the vector unit's, in a register of its that is kept whole */
		*at++ = 0x3c800c00U | ((uint32_t)-160 & 0x1ffU) << 12 | 31U << 5 | 31U; /* STR Q31, [SP, #-160]! */
		*at++ = (sf ? 0x9e670000U : 0x1e270000U) | rn << 5 | 31U;               /* FMOV D31, Xn; FMOV S31, Wn */
		*at++ = 0x0e205800U | 31U << 5 | 31U;                                   /* CNT V31.8B, V31.8B */
		*at++ = 0x0e31b800U | 31U << 5 | 31U;                                   /* ADDV B31, V31.8B */
		*at++ = 0x1e260000U | 31U << 5 | rd;                                    /* FMOV Wd, S31 */
		*at++ = 0x3cc00400U | 160U << 12 | 31U << 5 | 31U;                      /* LDR Q31, [SP], #160 */
		return (unsigned)(at - out);
	}
	if ((instr & 0x7ffffc00U) == 0x5ac02000U && rd != rn) { /* ABS: (x ^ sign) - sign */
		const uint32_t sign = 2U << 22 | rn << 16 | (sf ? 63U : 31U) << 10;

		*at++ = sf | 0x4a000000U | sign | rn << 5 | rd;
		*at++ = sf | 0x4b000000U | sign | rd << 5 | rd;
		return (unsigned)(at - out);
	}
	if ((instr & 0x7ffffc00U) == 0x5ac02000U) {
		op = 4;
	} else if ((instr & 0x7fe0f000U) == 0x1ac06000U) {
		op = (instr >> 10) & 3;
	} else if ((instr & 0x7ff00000U) == 0x11c00000U) {
		op = (instr >> 18) & 3;
		immediate = true;
	} else {
		return 0;
	}
	if (rn == 31 && (immediate || op == 4)) {
		return 0;                                       /* (in an immediate comparison 31 is the stack pointer) */
	}
	if (!dead) {
		for (keep = 9; isle_regs(instr) >> keep & 1; keep++) {
		}
		*at++ = 0xf8000c00U | ((uint32_t)-144 & 0x1ffU) << 12 | 31U << 5 | keep;        /* STR keep, [SP, #-144]! */
		*at++ = 0xd53b4200U | keep;                     /* MRS keep, NZCV */
	}
	if (op == 4) {
		*at++ = sf | 0x7100001fU | rn << 5;             /* CMP Rn, #0 */
		*at++ = sf | 0x5a800400U | rn << 16 | 10U << 12 | rn << 5 | rd;                 /* CNEG Rd, Rn, LT */
	} else {
		static const uint8_t first[4] = { 12 /* GT */, 8 /* HI */, 11 /* LT */, 3 /* LO */ };   /* when Rn is the one */
		const uint32_t cond = first[op];
		uint32_t rm = (instr >> 16) & 31;

		if (!immediate) {
			*at++ = sf | 0x6b00001fU | rm << 16 | rn << 5;                          /* CMP Rn, Rm */
			*at++ = sf | 0x1a800000U | rm << 16 | cond << 12 | rn << 5 | rd;        /* CSEL Rd, Rn, Rm, cond */
		} else {
			const uint32_t byte = (instr >> 10) & 0xffU;
			const bool minus = (op & 1) == 0 && byte >= 0x80U;
			const uint32_t size = minus ? 0x100U - byte : byte;                     /* the value's distance to 0 */

			*at++ = sf | (minus ? 0x3100001fU : 0x7100001fU) | size << 10 | rn << 5; /* CMP Rn, #n; CMN Rn, #-n */
			if (byte == 0) {
				*at++ = sf | 0x1a800000U | 31U << 16 | cond << 12 | rn << 5 | rd;
			} else {
				const uint32_t load = sf | (minus ? 0x12800000U | (size - 1) << 5 : 0x52800000U | size << 5) | rd;

				if (rd != rn) {
					*at++ = load;                   /* MOV Rd, #n: the flags stay */
					*at++ = sf | 0x1a800000U | rd << 16 | cond << 12 | rn << 5 | rd;
				} else {
					*at++ = 0x54000040U | cond;     /* B.cond over the next one */
					*at++ = load;
					if (sf == 0) {
						*at++ = 0x2a0003e0U | rd << 16 | rd;    /* MOV Wd, Wd: the upper half is 0 */
					}
				}
			}
		}
	}
	if (!dead) {
		*at++ = 0xd51b4200U | keep;                     /* MSR NZCV, keep */
		*at++ = 0xf8400400U | 144U << 12 | 31U << 5 | keep;                             /* LDR keep, [SP], #144 */
	}
	return (unsigned)(at - out);
}

#endif /* _ARM64_A64EMU_ISLE_H_ */
