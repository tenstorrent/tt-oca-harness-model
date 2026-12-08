/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc. */
/*
 * SEP side of the SMU configuration tests. The test directory's sep.ini selects a
 * configuration, and its expect.c the lifecycle that configuration must produce. The SEP
 * checks that the SMC reports fuse sensing complete, which the SEP Boot ROM waits for
 * before it reads any fuse, then checks its sensed lifecycle, puts a pattern in its SRAM, and has the SMC read it over the
 * crossbar. With sep_debug off, the inbound filter decides: PROD leaves it blocking, so the
 * SMC must not see the pattern; TEST_DEV with no disables sets feat_ctrl sep_debug, so it
 * must. Shared by smu-prod-lifecycle-test and smu-test-dev-lifecycle-test.
 *
 * The SMC reads rather than writes: a store the filter refuses aborts the SMC ISS.
 */
#include <stdint.h>

extern int printf(const char *format, ...);
extern const uint32_t expected_lc;

#define SEP_EFUSE_LC_STATE  0x1093080Cu  /* eFuse map (0x1093_0800) + LC_STATE 0x0C */
#define SMC_FUSE_SENSE_STATUS 0x10A30140u /* SEP_CPU_CTRL; bit 0 smc_fuse_sense_done */
#define SEP_SRAM_SHARED     0x10009000u
#define SMC_SCRATCH_GO      0x40062000u   /* SMC scratchpad 0xC0062000 */
#define SMC_SCRATCH_SEEN    0x40062004u
#define SMC_SCRATCH_DONE    0x40062008u
#define LC_PROD             0xE1u
#define SMC_GO              0x60606060u
#define SMC_DONE            0xD0D0D0D0u
#define SEP_PATTERN         0xBADC0DE5u
#define SPIN_LIMIT          50000000u
#define REG32(addr)         (*(volatile uint32_t *)(uintptr_t)(addr))

int main(void)
{
    printf("\n=== SMU configuration test (SEP side) ===\n");

    if ((REG32(SMC_FUSE_SENSE_STATUS) & 1u) == 0u) {
        printf("FAIL: SMC fuse sensing is not reported complete\n");
        return 1;
    }

    const uint32_t lc = REG32(SEP_EFUSE_LC_STATE) & 0xFFu;
    if (lc != expected_lc) {
        printf("FAIL: sensed LC_STATE 0x%02x, configuration should give 0x%02x\n", lc,
               (unsigned)expected_lc);
        return 1;
    }
    printf("sensed LC_STATE 0x%02x\n", lc);

    REG32(SEP_SRAM_SHARED) = SEP_PATTERN;
    REG32(SMC_SCRATCH_DONE) = 0u;
    REG32(SMC_SCRATCH_GO) = SMC_GO;
    for (uint32_t spins = 0; REG32(SMC_SCRATCH_DONE) != SMC_DONE; ++spins) {
        if (spins > SPIN_LIMIT) {
            printf("FAIL: timeout waiting for the SMC read\n");
            return 1;
        }
    }

    const uint32_t seen = REG32(SMC_SCRATCH_SEEN);
    if (lc == LC_PROD) {
        if (seen == SEP_PATTERN) {
            printf("FAIL: PROD: the SMC read SEP SRAM; the inbound filter must block it\n");
            return 1;
        }
        printf("PASS: PROD configuration: lifecycle sensed, inbound filter blocked the SMC (SEP side)\n");
    } else {
        if (seen != SEP_PATTERN) {
            printf("FAIL: TEST_DEV: the SMC read 0x%08x, expected 0x%08x\n", seen, SEP_PATTERN);
            return 1;
        }
        printf("PASS: TEST_DEV configuration: lifecycle sensed, SMC access admitted (SEP side)\n");
    }
    return 0;
}
