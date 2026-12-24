// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
//
// GPIO bank interrupt reduce for smc_peripherals.sv. Each wrap's input is that
// pin's INTERRUPT_STATUS.pending ANDed with its DATA_CTRL.interrupt_pending_enable
// mask. Every wrap, bonded or not, contributes. Bank 0, wraps [31:0], drives
// peripheral interrupt bit 28; banks 1 and 2, wraps [NumGpioWraps-1:32], drive bit 29.

#pragma once

#include <systemc>

#include <cstddef>
#include <cstdint>

namespace smc {

/// `smc_pkg::NumGpioWraps`. One total count; there is no bonded/unbonded split.
inline constexpr unsigned kNumGpioWraps = 67;

/// Pins per GPIO interrupt bank; bank 0 alone drives peripheral bit 28.
inline constexpr unsigned kGpioPinsPerBank = 32;

/// `smc_pkg::NumGpioBanks`.
inline constexpr unsigned kNumGpioBanks = (kNumGpioWraps + kGpioPinsPerBank - 1) / kGpioPinsPerBank;

/// OR-reduce `wrap_irq[0 .. kNumGpioWraps)` by bank. `lower` is bank 0,
/// peripheral bit 28; `upper` is banks 1 and up, bit 29.
inline void gpio_irq_bank_lines(const bool* wrap_irq, bool& lower, bool& upper)
{
    lower = false;
    upper = false;
    for (unsigned i = 0; i < kGpioPinsPerBank; ++i)
        lower = lower || wrap_irq[i];
    for (unsigned i = kGpioPinsPerBank; i < kNumGpioWraps; ++i)
        upper = upper || wrap_irq[i];
}

/// Clockless reduce of the per-pin masked pending levels onto peripheral bits 28 and 29.
class gpio_irq_reduce : public sc_core::sc_module {
public:
    sc_core::sc_vector<sc_core::sc_in<bool>> wrap_irq;
    sc_core::sc_out<bool> lower_o{"lower_o"};
    sc_core::sc_out<bool> upper_o{"upper_o"};

    SC_HAS_PROCESS(gpio_irq_reduce);

    explicit gpio_irq_reduce(sc_core::sc_module_name name)
        : sc_core::sc_module(name)
        , wrap_irq("wrap_irq", kNumGpioWraps)
    {
        SC_METHOD(recompute);
        for (unsigned i = 0; i < kNumGpioWraps; ++i)
            sensitive << wrap_irq[i];
    }

private:
    void recompute()
    {
        bool wraps[kNumGpioWraps] = {};
        for (unsigned i = 0; i < kNumGpioWraps; ++i)
            wraps[i] = wrap_irq[i].read();
        bool lower = false;
        bool upper = false;
        gpio_irq_bank_lines(wraps, lower, upper);
        lower_o.write(lower);
        upper_o.write(upper);
    }
};

}  // namespace smc
