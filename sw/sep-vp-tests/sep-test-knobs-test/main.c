// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
//
// The platform's test knobs on status posts, with the knob settings from Makefile:
//   - och_sep_ss1.test.poke_on_status=0x7E:0x0011,<COLD_SCRATCH[5]>,0xC0FFEE05
//   - och_sep_ss1.test.warm_reset_on_status=0x7E:0x0022
// The first run posts both statuses. The warm reset restarts this image from its entry
// point, and the second run checks the reset kept the cold scratch bank and cleared the
// warm one. COLD_SCRATCH[3] tells the runs apart; COLD_SCRATCH[6] carries the failures.

#include <stdint.h>

extern int printf(const char *format, ...);

#define COLD_SCRATCH(i) (0x10802000u + 8u * (i))
#define WARM_SCRATCH(i) (0x10802080u + 8u * (i))

#define STATUS_WORD(value) ((0x01u << 24) | (0x7Eu << 16) | (value))
#define STATUS_POKE        STATUS_WORD(0x0011u)
#define STATUS_OTHER       STATUS_WORD(0x0033u)
#define STATUS_WARM_RESET  STATUS_WORD(0x0022u)
#define POKE_DATA          0xC0FFEE05u
#define SECOND_RUN_MARKER  0x4B4E4F42u /* "KNOB" */
#define WARM_WITNESS       0x5A5A5A5Au

static inline uint32_t rd(uint32_t addr) { return *(volatile uint32_t *)addr; }
static inline void wr(uint32_t addr, uint32_t v) { *(volatile uint32_t *)addr = v; }

static uint32_t check(int ok, const char *what)
{
    printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
    return ok ? 0u : 1u;
}

static void finish(uint32_t failures)
{
    if (failures == 0)
        printf("\nAll tests PASSED!\n\n");
    else
        printf("\nSome tests FAILED! (%u)\n\n", (unsigned)failures);
    for (;;)
        __asm__ volatile("wfi");
}

int main(void)
{
    if (rd(COLD_SCRATCH(3)) != SECOND_RUN_MARKER) {
        printf("sep-test-knobs-test: first run\n");
        uint32_t failures = 0;
        failures += check(rd(COLD_SCRATCH(5)) == 0, "poke target starts clear");
        wr(COLD_SCRATCH(1), STATUS_OTHER);
        failures += check(rd(COLD_SCRATCH(5)) == 0, "a different status does not poke");
        wr(COLD_SCRATCH(1), STATUS_POKE);
        failures += check(rd(COLD_SCRATCH(5)) == POKE_DATA,
                          "poke_on_status wrote before the status store returned");
        wr(COLD_SCRATCH(5), 0);
        wr(COLD_SCRATCH(1), STATUS_POKE);
        failures += check(rd(COLD_SCRATCH(5)) == 0, "poke_on_status fires once");

        wr(WARM_SCRATCH(0), WARM_WITNESS);
        wr(COLD_SCRATCH(6), failures);
        wr(COLD_SCRATCH(3), SECOND_RUN_MARKER);
        wr(COLD_SCRATCH(1), STATUS_WARM_RESET);
        for (volatile uint32_t spin = 0; spin < 1000000u; ++spin) {
        }
        failures += check(0, "warm_reset_on_status restarted the SEP");
        finish(failures);
    }

    printf("sep-test-knobs-test: second run, after the warm reset\n");
    uint32_t failures = rd(COLD_SCRATCH(6));
    failures += check(1, "warm_reset_on_status restarted the SEP");
    failures += check(rd(WARM_SCRATCH(0)) == 0, "warm reset cleared the warm scratch bank");
    failures += check(rd(COLD_SCRATCH(5)) == 0 && rd(COLD_SCRATCH(3)) == SECOND_RUN_MARKER,
                      "warm reset kept the cold scratch bank");
    finish(failures);
    return 0;
}
