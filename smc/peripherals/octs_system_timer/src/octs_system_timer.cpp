// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
/**
 * @file octs_system_timer.cpp
 * @brief Implementation of the OCTS System Timer model.
 *
 * `tick_method()` is a direct transcription of `system_timer_octs_core.sv`
 * (plus the CREDIT_EXPIRED peak tracker from the top-level wrapper): every
 * next-state value is computed from the current cycle's state, and only then
 * are they committed together — the same semantics as the RTL's
 * `always_ff` blocks all sampling the same pre-edge values.
 */

#include "octs_system_timer.h"

#include "reg_access.h"
#include "sim_log.h"

#include <cstring>

namespace smc {

using cfg_t = octs_system_timer_cfg;

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

octs_system_timer::octs_system_timer(sc_core::sc_module_name name,
                                     octs_system_timer_cfg cfg)
    : sc_core::sc_module(name)
    , access_delay_ns_p_("access_delay_ns", cfg.access_delay_ns,
                         "TLM register-access annotated delay (ns). "
                         "Mutable at run time.")
    , reg_socket("reg_socket")
    , clk_i("clk_i")
    , rst_n_i("rst_n_i")
    , is_primary_i("is_primary_i")
    , timer_sync_load_i("timer_sync_load_i")
    , timer_cnt_credit_i("timer_cnt_credit_i")
    , timer_sync_load_o("timer_sync_load_o")
    , timer_cnt_credit_o("timer_cnt_credit_o")
    , timer_count_o("timer_count_o")
    , timer_gpio_enable_o("timer_gpio_enable_o")
    , cur_credits_debug_o("cur_credits_debug_o")
    , credits_left_debug_o("credits_left_debug_o")
{
    access_delay_ns_p_.add_metadata("unit",
                                    cci::cci_value(std::string("nanoseconds")));

    reg_socket.register_b_transport(this, &octs_system_timer::b_transport);

    SC_METHOD(tick_method);
    sensitive << clk_i.pos();
    dont_initialize();

    SC_METHOD(reset_method);
    sensitive << rst_n_i;
    dont_initialize();

    // Sole driver of every output signal.  Also re-evaluated when the mode
    // input changes, since the pulse outputs and STATUS.MODE are gated by it.
    SC_METHOD(output_method);
    sensitive << recompute_event_ << is_primary_i;
    dont_initialize();

    reset_state();

    SIM_LOG_INFO(this, "octs_system_timer instantiated: window=0x"
                           << std::hex << cfg_t::WINDOW_SIZE << " CTRL reset=0x"
                           << cfg_t::CTRL_RESET << std::dec
                           << " sync_latency=" << SYNC_LATENCY_CYCLES
                           << " cycles");
}

void octs_system_timer::reset_state()
{
    ctrl_               = cfg_t::CTRL_RESET;
    preset_lo_          = 0;
    preset_hi_          = 0;
    gpio_enable_        = false;
    start_req_          = false;
    resync_req_         = false;
    preset_commit_req_  = false;
    credit_expired_max_ = 0;

    enable_           = false;
    timer_count_      = 0;
    match_preset_     = 0;
    match_armed_      = false;
    in_sync_          = false;
    load_guard_cnt_   = 0;
    credit_counter_   = 0;
    expected_count_   = 0;
    cur_credits_      = 0;
    credit_expired_   = 0;
    sync_pulse_       = false;
    sync_pulse_cnt_   = 0;
    credit_pulse_     = false;
    credit_pulse_cnt_ = 0;

    sl_flop_ = sl_sync0_ = sl_sync1_ = sl_last_ = false;
    cc_flop_ = cc_sync0_ = cc_sync1_ = cc_last_ = false;
}

// ---------------------------------------------------------------------------
// Reset (asynchronous assertion, mirroring `negedge rst_ni`)
// ---------------------------------------------------------------------------

void octs_system_timer::reset_method()
{
    if (rst_n_i.read()) return;  // active low
    reset_state();
    schedule_recompute();
}

// ---------------------------------------------------------------------------
// One RTL clock cycle
// ---------------------------------------------------------------------------

void octs_system_timer::tick_method()
{
    if (!rst_n_i.read()) {          // synchronous hold while reset asserted
        reset_state();
        schedule_recompute();
        return;
    }

    // ---- Current-cycle (pre-edge) values --------------------------------
    const bool    primary   = is_primary_i.read();
    const uint8_t cv        = credit_val();
    const uint8_t st        = step();
    const uint8_t pw        = eff_pulse_width();
    const uint8_t lg        = load_guard();
    const uint64_t preset   = (static_cast<uint64_t>(preset_hi_) << 32) | preset_lo_;

    // START is a singlepulse: a PRIMARY takes only its first START after reset
    // (tt-oca-harness #4116); a SECONDARY ignores START.
    const bool start         = start_req_;
    const bool resync        = resync_req_;
    const bool preset_commit = preset_commit_req_;
    const bool primary_start = primary && start && !enable_;

    // Edge-detect pulses are combinational (`q_sync_d & ~q_sync_q`) and are
    // gated off in PRIMARY mode, which ignores its sync inputs.
    const bool sl_pulse = !primary && (sl_sync1_ && !sl_last_);
    const bool cc_pulse = !primary && (cc_sync1_ && !cc_last_);

    // SECONDARY inbound pulse qualification (#4116):
    // - sync_load accepted only while not already in sync
    // - credit accepted only outside the load cycle and LOAD_GUARD window
    const bool sync_load_accept = sl_pulse && !in_sync_;
    const bool credit_accept    = cc_pulse && !sync_load_accept && (load_guard_cnt_ == 0u);

    const bool in_sync_d = !primary && ((in_sync_ && !resync) || sync_load_accept);
    uint8_t load_guard_cnt_d = load_guard_cnt_;
    if (sync_load_accept) {
        load_guard_cnt_d = lg;
    } else if (load_guard_cnt_ != 0u) {
        load_guard_cnt_d = static_cast<uint8_t>(load_guard_cnt_ - 1u);
    }

    // SECONDARY credit budget and clamped step (#4293):
    // Limit the last step in a credit window to the credits remaining so
    // count never overshoots and moves backward on the next credit pulse.
    const bool    credits_left  = (cur_credits_ < cv);
    const uint8_t credits_avail = static_cast<uint8_t>(cv - static_cast<uint8_t>(cur_credits_ & 0xFFu));
    const uint8_t credit_step   = (st < credits_avail) ? st : credits_avail;

    // PRIMARY emits a credit pulse when the generator reaches CREDIT_VAL-1.
    const bool credit_gen_pulse =
        primary && enable_ &&
        (credit_counter_ == static_cast<uint8_t>(cv - 1));

    // PRIMARY preset match (#4116): compare count + 1 against the committed
    // preset copy captured on TIMER_PRESET_HI write, once per commit.
    const uint64_t match_preset_d = preset_commit ? preset : match_preset_;
    const bool preset_match =
        primary && enable_ && match_armed_ && ((timer_count_ + 1u) == match_preset_);
    const bool match_armed_d =
        preset_commit || (match_armed_ && !preset_match && !primary_start);
    const bool sync_load_trigger = primary_start || preset_match;

    // ---- Next state ------------------------------------------------------

    // `enable` is sticky: only reset clears it. A secondary START does not
    // set it; an accepted sync_load does.
    const bool enable_d = enable_ || primary_start || sync_load_accept;

    // Main counter.
    uint64_t count_d = timer_count_;
    if (!enable_ && !primary_start && !sync_load_accept) {
        count_d = 0;
    } else if (primary) {
        count_d = primary_start ? preset : (timer_count_ + 1u);
    } else {
        if (sync_load_accept) {
            count_d = preset;
        } else if (credit_accept) {
            // Re-anchor to the PRIMARY's timeline.
            count_d = expected_count_ + cv;
        } else if (credits_left) {
            count_d = timer_count_ + credit_step;
        }
        // else: budget exhausted -> hold.
    }

    // PRIMARY credit generator (held at 0 in SECONDARY mode).
    uint8_t credit_counter_d = 0;
    if (primary) {
        if (!enable_) {
            credit_counter_d = 0;
        } else if (credit_counter_ >= static_cast<uint8_t>(cv - 1)) {
            credit_counter_d = 0;
        } else {
            credit_counter_d = static_cast<uint8_t>(credit_counter_ + 1);
        }
    }

    // SECONDARY expected timeline (held at 0 in PRIMARY mode).
    uint64_t expected_d = 0;
    uint32_t cur_credits_d = 0;
    uint32_t credit_expired_d = 0;
    if (!primary) {
        expected_d = expected_count_;
        // Before the first load there is no count for a credit to advance.
        if (sync_load_accept) {
            expected_d = preset;
        } else if (credit_accept && enable_) {
            expected_d = expected_count_ + cv;
        }

        cur_credits_d    = cur_credits_;
        credit_expired_d = credit_expired_;
        if (credit_accept || sync_load_accept) {
            // Credits replenished.
            cur_credits_d    = 0;
            credit_expired_d = 0;
        } else if (credits_left) {
            // 9-bit accumulator; clamped step keeps cur_credits <= CREDIT_VAL.
            cur_credits_d = ((cur_credits_ & 0xFFu) + credit_step) & 0x1FFu;
        } else {
            // Budget exhausted: count the cycles we are starved for.
            credit_expired_d = credit_expired_ + 1;
        }
    }

    // Independent pulse generators for sync-load and credit (#4116).
    bool    sync_pulse_d     = sync_pulse_;
    uint8_t sync_pulse_cnt_d = sync_pulse_cnt_;
    if (!sync_pulse_) {
        sync_pulse_d     = sync_load_trigger;
        sync_pulse_cnt_d = 0;
    } else if (sync_pulse_cnt_ < static_cast<uint8_t>(pw - 1)) {
        sync_pulse_cnt_d = static_cast<uint8_t>(sync_pulse_cnt_ + 1);
    } else {
        sync_pulse_d     = false;
        sync_pulse_cnt_d = 0;
    }

    bool    credit_pulse_d     = credit_pulse_;
    uint8_t credit_pulse_cnt_d = credit_pulse_cnt_;
    if (!credit_pulse_) {
        credit_pulse_d     = credit_gen_pulse;
        credit_pulse_cnt_d = 0;
    } else if (credit_pulse_cnt_ < static_cast<uint8_t>(pw - 1)) {
        credit_pulse_cnt_d = static_cast<uint8_t>(credit_pulse_cnt_ + 1);
    } else {
        credit_pulse_d     = false;
        credit_pulse_cnt_d = 0;
    }

    // Input synchronizer chain (input flop -> 2FF sync -> edge-detect flop).
    const bool sl_flop_d  = timer_sync_load_i.read();
    const bool sl_sync0_d = sl_flop_;
    const bool sl_sync1_d = sl_sync0_;
    const bool sl_last_d  = sl_sync1_;
    const bool cc_flop_d  = timer_cnt_credit_i.read();
    const bool cc_sync0_d = cc_flop_;
    const bool cc_sync1_d = cc_sync0_;
    const bool cc_last_d  = cc_sync1_;

    // CREDIT_EXPIRED peak tracker (top-level wrapper logic).
    const uint32_t credit_expired_max_d =
        (credit_expired_max_ < credit_expired_) ? credit_expired_
                                               : credit_expired_max_;

    // ---- Commit ----------------------------------------------------------
    enable_             = enable_d;
    timer_count_        = count_d;
    match_preset_       = match_preset_d;
    match_armed_        = match_armed_d;
    in_sync_            = in_sync_d;
    load_guard_cnt_     = load_guard_cnt_d;
    credit_counter_     = credit_counter_d;
    expected_count_     = expected_d;
    cur_credits_        = cur_credits_d;
    credit_expired_     = credit_expired_d;
    sync_pulse_         = sync_pulse_d;
    sync_pulse_cnt_     = sync_pulse_cnt_d;
    credit_pulse_       = credit_pulse_d;
    credit_pulse_cnt_   = credit_pulse_cnt_d;
    sl_flop_            = sl_flop_d;
    sl_sync0_           = sl_sync0_d;
    sl_sync1_           = sl_sync1_d;
    sl_last_            = sl_last_d;
    cc_flop_            = cc_flop_d;
    cc_sync0_           = cc_sync0_d;
    cc_sync1_           = cc_sync1_d;
    cc_last_            = cc_last_d;
    credit_expired_max_ = credit_expired_max_d;

    start_req_         = false;  // consume singlepulses
    resync_req_        = false;
    preset_commit_req_ = false;

    schedule_recompute();
}

// ---------------------------------------------------------------------------
// Output driver (sole writer of the output signals)
// ---------------------------------------------------------------------------

void octs_system_timer::output_method()
{
    const bool primary = is_primary_i.read();

    timer_sync_load_o .write(primary && sync_pulse_);
    timer_cnt_credit_o.write(primary && credit_pulse_);
    timer_count_o     .write(timer_count_);
    timer_gpio_enable_o.write(gpio_enable_);
    cur_credits_debug_o .write(cur_credits_);
    credits_left_debug_o.write(cur_credits_ < credit_val());
}

// ---------------------------------------------------------------------------
// Register decode
// ---------------------------------------------------------------------------

bool octs_system_timer::reg_read(uint64_t off, uint32_t& data) const
{
    switch (off) {
        case cfg_t::OFF_TIMER_START:
            // singlepulse: never observable as set by software.
            data = 0;
            return true;

        case cfg_t::OFF_CTRL:
            data = ctrl_ & cfg_t::CTRL_WMASK;
            return true;

        case cfg_t::OFF_STATUS: {
            uint32_t v = 0;
            // MODE: 0 = PRIMARY, 1 = SECONDARY.
            if (!is_primary_i.read()) v |= cfg_t::STATUS_MODE;
            if (enable_ && timer_count_ > 0) v |= cfg_t::STATUS_RUNNING;
            if (in_sync_) v |= cfg_t::STATUS_SYNCED;
            data = v;
            return true;
        }

        case cfg_t::OFF_TIMER_PRESET_LO: data = preset_lo_; return true;
        case cfg_t::OFF_TIMER_PRESET_HI: data = preset_hi_; return true;

        case cfg_t::OFF_TIMER_COUNT_LO:
            data = static_cast<uint32_t>(timer_count_ & 0xFFFFFFFFu);
            return true;
        case cfg_t::OFF_TIMER_COUNT_HI:
            data = static_cast<uint32_t>(timer_count_ >> 32);
            return true;

        case cfg_t::OFF_CREDIT_EXPIRED: data = credit_expired_max_; return true;

        case cfg_t::OFF_TIMER_GPIO_ENABLE:
            data = gpio_enable_ ? 1u : 0u;
            return true;

        default:
            // Reserved holes inside the window read as zero.
            data = 0;
            return true;
    }
}

bool octs_system_timer::reg_write(uint64_t off, uint32_t data)
{
    switch (off) {
        case cfg_t::OFF_TIMER_START:
            if ((data & cfg_t::START_MASK) != 0) {
                start_req_ = true;
                SIM_LOG_DEBUG(this, "START written: arming sync_load pulse");
            }
            if ((data & cfg_t::RESYNC_MASK) != 0) {
                resync_req_ = true;
                SIM_LOG_DEBUG(this, "RESYNC written: clearing STATUS.SYNCED");
            }
            return true;

        case cfg_t::OFF_CTRL:
            ctrl_ = regmodel::apply_write_mask(ctrl_, data, cfg_t::CTRL_WMASK);
            check_ctrl_constraints();
            schedule_recompute();  // credits_left_o depends on CREDIT_VAL
            return true;

        case cfg_t::OFF_TIMER_PRESET_LO: preset_lo_ = data; return true;
        case cfg_t::OFF_TIMER_PRESET_HI:
            preset_hi_ = data;
            preset_commit_req_ = true;
            return true;

        case cfg_t::OFF_CREDIT_EXPIRED:
            // "To reset the value of this register, write anything to it."
            credit_expired_max_ = 0;
            return true;

        case cfg_t::OFF_TIMER_GPIO_ENABLE:
            gpio_enable_ = (data & cfg_t::GPIO_ENABLE_MASK) != 0;
            schedule_recompute();
            return true;

        // Read-only: STATUS and the live count. Writes are ignored (WI).
        case cfg_t::OFF_STATUS:
        case cfg_t::OFF_TIMER_COUNT_LO:
        case cfg_t::OFF_TIMER_COUNT_HI:
            return true;

        default:
            return true;  // reserved hole: write-ignored
    }
}

void octs_system_timer::check_ctrl_constraints()
{
    if (ctrl_warned_) return;
    const uint8_t cv = credit_val();
    const uint8_t pw = eff_pulse_width();
    if (cv == 0 || cv <= pw) {
        SIM_LOG_WARN(this, "CTRL violates the IP constraint CREDIT_VAL > "
                           "PULSE_WIDTH (CREDIT_VAL="
                               << unsigned(cv) << ", PULSE_WIDTH="
                               << unsigned(pw)
                               << "); credit pulses may be missed");
        ctrl_warned_ = true;
    }
}

// ---------------------------------------------------------------------------
// TLM
// ---------------------------------------------------------------------------

void octs_system_timer::b_transport(tlm::tlm_generic_payload& gp,
                                    sc_core::sc_time& delay)
{
    const tlm::tlm_command cmd = gp.get_command();
    const uint64_t         adr = gp.get_address();
    const unsigned         len = gp.get_data_length();
    unsigned char* const   ptr = gp.get_data_ptr();

    if (ptr == nullptr || len == 0) {
        gp.set_response_status(tlm::TLM_GENERIC_ERROR_RESPONSE);
        return;
    }

    // memmap.adoc: "Only 32-bit accesses are supported; byte or halfword
    // accesses are not allowed and may cause errors."
    if (len != 4 || (adr & 0x3u) != 0) {
        gp.set_response_status(tlm::TLM_BURST_ERROR_RESPONSE);
        return;
    }

    if (adr + len > cfg_t::WINDOW_SIZE) {
        gp.set_response_status(tlm::TLM_ADDRESS_ERROR_RESPONSE);
        SIM_LOG_DEBUG(this, "decode miss at off=0x" << std::hex << adr);
        return;
    }

    if (gp.get_byte_enable_ptr() != nullptr) {
        gp.set_response_status(tlm::TLM_BYTE_ENABLE_ERROR_RESPONSE);
        return;
    }

    if (gp.get_streaming_width() < len) {
        gp.set_response_status(tlm::TLM_BURST_ERROR_RESPONSE);
        return;
    }

    if (cmd == tlm::TLM_READ_COMMAND) {
        uint32_t data = 0;
        reg_read(adr, data);
        std::memcpy(ptr, &data, sizeof(data));
        SIM_LOG_TRACE(this, "read off=0x" << std::hex << adr << " data=0x"
                                          << data << std::dec);
    } else if (cmd == tlm::TLM_WRITE_COMMAND) {
        uint32_t data = 0;
        std::memcpy(&data, ptr, sizeof(data));
        reg_write(adr, data);
        SIM_LOG_TRACE(this, "write off=0x" << std::hex << adr << " data=0x"
                                           << data << std::dec);
    } else {
        gp.set_response_status(tlm::TLM_COMMAND_ERROR_RESPONSE);
        return;
    }

    delay += sc_core::sc_time(access_delay_ns_p_.get_value(), sc_core::SC_NS);
    gp.set_response_status(tlm::TLM_OK_RESPONSE);
}

// ---------------------------------------------------------------------------
// Debug
// ---------------------------------------------------------------------------

void octs_system_timer::dump_state(std::ostream& os) const
{
    const bool primary = is_primary_i.read();
    os << "[" << name() << "] octs_system_timer state:\n"
       << "  mode           : " << (primary ? "PRIMARY" : "SECONDARY") << "\n"
       << "  enable         : " << enable_ << "\n"
       << "  CTRL           : 0x" << std::hex << ctrl_ << std::dec
       << "  (CREDIT_VAL=" << unsigned(credit_val())
       << " PULSE_WIDTH=" << unsigned(pulse_width())
       << " STEP=" << unsigned(step()) << ")\n"
       << "  preset         : 0x" << std::hex
       << ((static_cast<uint64_t>(preset_hi_) << 32) | preset_lo_) << "\n"
       << "  timer_count    : 0x" << timer_count_ << std::dec
       << " (" << timer_count_ << ")\n"
       << "  expected_count : " << expected_count_ << "\n"
       << "  cur_credits    : " << cur_credits_ << "\n"
       << "  credit_counter : " << unsigned(credit_counter_) << "\n"
       << "  credit_expired : " << credit_expired_
       << " (peak " << credit_expired_max_ << ")\n"
       << "  sync_pulse     : " << sync_pulse_
       << " (cnt=" << unsigned(sync_pulse_cnt_) << ")\n"
       << "  credit_pulse   : " << credit_pulse_
       << " (cnt=" << unsigned(credit_pulse_cnt_) << ")\n"
       << "  in_sync        : " << in_sync_
       << " load_guard=" << unsigned(load_guard_cnt_) << "\n"
       << "  gpio_enable    : " << gpio_enable_ << "\n";
}

}  // namespace smc
