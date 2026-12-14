/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc. */
/*
 * SMC side of the SMU configuration tests (see sep_main.c). On the SEP's go, read the
 * SEP SRAM word over the crossbar and hand what was seen back; the SEP grades it.
 */
#include <stdint.h>

extern int printf(const char *fmt, ...);

#define SMC_SPM_BASE        0xC0060000ULL
#define SEP_GO_OFF          0x2000u
#define SEP_SEEN_OFF        0x2004u
#define SEP_DONE_OFF        0x2008u
#define SEP_SRAM_SHARED     0x50009000ULL /* sep_global 0x50000000 + (local 0x10009000 - 0x10000000) */
#define SMC_GO              0x60606060u
#define SMC_DONE            0xD0D0D0D0u
#define SPIN_LIMIT          50000000u
#define REG32(addr)         (*(volatile uint32_t *)(uintptr_t)(addr))

int main(void)
{
    printf("\n=== SMU configuration test (SMC side) ===\n");

    for (uint32_t spins = 0; REG32(SMC_SPM_BASE + SEP_GO_OFF) != SMC_GO; ++spins) {
        if (spins > SPIN_LIMIT) {
            printf("FAIL: timeout waiting for the SEP\n");
            return 1;
        }
    }
    const uint32_t seen = REG32(SEP_SRAM_SHARED);
    printf("SEP SRAM read returned 0x%08x\n", seen);
    REG32(SMC_SPM_BASE + SEP_SEEN_OFF) = seen;
    REG32(SMC_SPM_BASE + SEP_DONE_OFF) = SMC_DONE;

    printf("PASS: SMC read issued (SMC side)\n");
    return 0;
}
