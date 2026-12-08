// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
//
// cluster_tb.cpp -- self-checking test bench for the SMC CPU cluster.
// Same convention as peripherals/plic/test/plic_tb.cpp: one binary, macro
// checks, prints "ALL TESTS PASSED" on success.

#include <systemc.h>
#include <tlm.h>
#include <tlm_utils/simple_initiator_socket.h>
#include <tlm_utils/simple_target_socket.h>

#ifdef SMC_HAVE_PLIC
#include "plic.h"
#endif

#include <cci_configuration>
#include <cci/utils/consuming_broker.h>

#include <cstdint>
#include <cstring>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>

#include "System.hpp"
#include "Hart.hpp"
#include "smc_test_utils.h"
#include "smc_cpu_cluster.h"
#include "iss_backend_whisper.h"
#include "smc_axi_extension.h"
#include "tlm_quantum_policy.h"

unsigned g_failures = 0;

#define EXPECT_EQ(expected, actual)                                            \
    do {                                                                       \
        const auto _e = (expected);                                            \
        const auto _a = (actual);                                              \
        if (!(_e == _a)) {                                                     \
            std::cerr << "FAIL " << __FILE__ << ":" << __LINE__                \
                      << "  expected=" << _e << " actual=" << _a               \
                      << "  (" #expected " == " #actual ")\n";                   \
            ++g_failures;                                                      \
        }                                                                      \
    } while (0)

#define EXPECT_NE(expected, actual)                                            \
    do {                                                                       \
        const auto _e = (expected);                                            \
        const auto _a = (actual);                                              \
        if (_e == _a) {                                                        \
            std::cerr << "FAIL " << __FILE__ << ":" << __LINE__                \
                      << "  expected !=" << _e << " actual=" << _a              \
                      << "  (" #expected " != " #actual ")\n";                   \
            ++g_failures;                                                      \
        }                                                                      \
    } while (0)

#define EXPECT_TRUE(cond)                                                      \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::cerr << "FAIL " << __FILE__ << ":" << __LINE__                \
                      << "  expected TRUE: " #cond "\n";                       \
            ++g_failures;                                                      \
        }                                                                      \
    } while (0)

#define EXPECT_FALSE(cond)                                                     \
    do {                                                                       \
        if (cond) {                                                            \
            std::cerr << "FAIL " << __FILE__ << ":" << __LINE__                \
                      << "  expected FALSE: " #cond "\n";                      \
            ++g_failures;                                                      \
        }                                                                      \
    } while (0)

#define ASSERT_TRUE(cond)                                                      \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::cerr << "FAIL " << __FILE__ << ":" << __LINE__                \
                      << "  assert TRUE: " #cond "\n";                         \
            ++g_failures;                                                      \
            return;                                                            \
        }                                                                      \
    } while (0)

#define ASSERT_FALSE(cond)                                                     \
    do {                                                                       \
        if (cond) {                                                            \
            std::cerr << "FAIL " << __FILE__ << ":" << __LINE__                \
                      << "  assert FALSE: " #cond "\n";                        \
            ++g_failures;                                                      \
            return;                                                            \
        }                                                                      \
    } while (0)

#define ASSERT_EQ(expected, actual)                                            \
    do {                                                                       \
        const auto _e = (expected);                                            \
        const auto _a = (actual);                                              \
        if (!(_e == _a)) {                                                     \
            std::cerr << "FAIL " << __FILE__ << ":" << __LINE__                \
                      << "  assert " << _e << " == " << _a << "\n";            \
            ++g_failures;                                                      \
            return;                                                            \
        }                                                                      \
    } while (0)

void pass(const char* name) { std::cout << "  [PASS] " << name << '\n'; }

// ---------------------------------------------------------------------------
// MMIO inspector for smc_axi_extension tests
// ---------------------------------------------------------------------------
class InspectingRamStub : public sc_core::sc_module
{
public:
    tlm_utils::simple_target_socket<InspectingRamStub, 64> socket{"socket"};

    bool         saw_extension = false;
    uint16_t     last_source_id = 0;
    uint16_t     last_axi_id    = 0;
    uint8_t      last_prot      = 0;
    bool         last_locked    = false;
    unsigned     write_calls    = 0;
    unsigned     read_calls     = 0;
    unsigned     writer_mask    = 0;   // bit per AXI ID that wrote
    bool         reject_misaligned = false;   // as the boot ROM does
    sc_core::sc_time added_delay = sc_core::SC_ZERO_TIME;
    std::function<void(uint64_t)> on_write;   // called with each write's address
    std::map<uint64_t, uint8_t> mem;

    SC_HAS_PROCESS(InspectingRamStub);
    explicit InspectingRamStub(sc_core::sc_module_name n) : sc_module(n)
    {
        socket.register_b_transport(this, &InspectingRamStub::b_transport);
    }

    void seed(uint64_t addr, uint64_t value, unsigned size)
    {
        for (unsigned i = 0; i < size; ++i) {
            mem[addr + i] = uint8_t((value >> (8 * i)) & 0xFF);
        }
    }

    uint64_t read_le(uint64_t addr, unsigned size) const
    {
        uint64_t v = 0;
        for (unsigned i = 0; i < size; ++i) {
            auto it = mem.find(addr + i);
            uint8_t b = (it != mem.end()) ? it->second : 0;
            v |= (uint64_t(b) << (8 * i));
        }
        return v;
    }

    void b_transport(tlm::tlm_generic_payload& trans, sc_core::sc_time& delay)
    {
        delay += added_delay;
        if (auto* ext = trans.get_extension<smc::smc_axi_extension>()) {
            if (trans.get_command() == tlm::TLM_WRITE_COMMAND) {
                writer_mask |= 1u << ext->axi_id;
            }
            saw_extension  = true;
            last_source_id = ext->source_id;
            last_axi_id    = ext->axi_id;
            last_prot      = ext->prot;
            last_locked    = ext->is_locked;
        }
        const uint64_t addr = trans.get_address();
        const unsigned len  = trans.get_data_length();
        uint8_t* ptr = trans.get_data_ptr();
        if (reject_misaligned && (addr % len) != 0) {
            trans.set_response_status(tlm::TLM_ADDRESS_ERROR_RESPONSE);
            return;
        }
        if (trans.get_command() == tlm::TLM_WRITE_COMMAND) {
            ++write_calls;
            for (unsigned i = 0; i < len; ++i) mem[addr + i] = ptr[i];
            if (on_write) on_write(addr);
        } else if (trans.get_command() == tlm::TLM_READ_COMMAND) {
            ++read_calls;
            for (unsigned i = 0; i < len; ++i) {
                auto it = mem.find(addr + i);
                ptr[i] = (it != mem.end()) ? it->second : 0;
            }
        }
        trans.set_response_status(tlm::TLM_OK_RESPONSE);
    }
};

#ifdef SMC_HAVE_PLIC
// PLIC lives high in the cluster MMIO carve-out so low MMIO addresses (used by
// other tests at 0x80000000+) stay on the InspectingRamStub.
static constexpr uint64_t PLIC_MMIO_BASE  = 0x88000000ULL;
static constexpr uint64_t PLIC_MMIO_SIZE  = smc::plic_cfg::WINDOW_SIZE;
static constexpr uint64_t PLIC_FLAG_DONE  = 0x0;
static constexpr uint64_t PLIC_FLAG_CLAIM = 0x38;

// ---------------------------------------------------------------------------
// MMIO demux: subtract PLIC base for the PLIC reg_socket (offset map).
// ---------------------------------------------------------------------------
class MmioPlicRouter : public sc_core::sc_module
{
public:
    tlm_utils::simple_target_socket<MmioPlicRouter, 64>       tgt{"tgt"};
    tlm_utils::simple_initiator_socket<MmioPlicRouter, 32>    plic_init{"plic_init"};
    tlm_utils::simple_initiator_socket<MmioPlicRouter, 64>    stub_init{"stub_init"};

    SC_HAS_PROCESS(MmioPlicRouter);
    explicit MmioPlicRouter(sc_core::sc_module_name n) : sc_module(n)
    {
        tgt.register_b_transport(this, &MmioPlicRouter::b_transport);
    }

    void b_transport(tlm::tlm_generic_payload& gp, sc_core::sc_time& delay)
    {
        const uint64_t addr = gp.get_address();
        if (addr >= PLIC_MMIO_BASE && addr < PLIC_MMIO_BASE + PLIC_MMIO_SIZE) {
            if (gp.get_data_length() != 4) {
                gp.set_response_status(tlm::TLM_BURST_ERROR_RESPONSE);
                return;
            }
            gp.set_address(addr - PLIC_MMIO_BASE);
            plic_init->b_transport(gp, delay);
            return;
        }
        stub_init->b_transport(gp, delay);
    }
};

// Hand-encoded RV64 firmware: CPU programs PLIC, WFI, ISR claim/complete.
static void load_plic_cpu_firmware(smc::iss_hart& h)
{
    constexpr uint64_t MAIN_PC  = 0x80;
    constexpr uint64_t TRAP_PC  = 0x200;
    constexpr uint64_t LIT_BASE = 0x400;

    const uint64_t reg_prio1 = PLIC_MMIO_BASE + 4u;               // source 1
    const uint64_t reg_en0   = PLIC_MMIO_BASE + 0x2000u;
    const uint64_t reg_thr0  = PLIC_MMIO_BASE + 0x200000u;
    const uint64_t reg_claim = PLIC_MMIO_BASE + 0x200004u;

    auto w64 = [&](uint64_t addr, uint64_t v) {
        ASSERT_TRUE(h.mem_write(addr, 8, v));
    };
    auto w32 = [&](uint64_t addr, uint32_t insn) {
        ASSERT_TRUE(h.mem_write(addr, 4, insn));
    };

    w64(LIT_BASE + 0, reg_prio1);
    w64(LIT_BASE + 8, reg_en0);
    w64(LIT_BASE + 16, reg_thr0);
    w64(LIT_BASE + 24, reg_claim);

    // x5=t0, x6=t1, x7=t2
    uint64_t pc = MAIN_PC;
    w32(pc, 0x40000293u);
    pc += 4; // addi t0, x0, 0x400
    w32(pc, 0x0002b303u);
    pc += 4; // ld   t1, 0(t0)   -> prio reg ptr
    w32(pc, 0x00700393u);
    pc += 4; // addi t2, x0, 7
    w32(pc, 0x00732023u);
    pc += 4; // sw   t2, 0(t1)
    w32(pc, 0x0082b303u);
    pc += 4; // ld   t1, 8(t0)   -> enable reg ptr
    w32(pc, 0x00200393u);
    pc += 4; // addi t2, x0, 2   (enable source 1)
    w32(pc, 0x00732023u);
    pc += 4; // sw   t2, 0(t1)
    w32(pc, 0x0102b303u);
    pc += 4; // ld   t1, 16(t0)  -> threshold reg ptr
    w32(pc, 0x00032023u);
    pc += 4; // sw   x0, 0(t1)
    w32(pc, 0x20000293u);
    pc += 4; // addi t0, x0, TRAP_PC (0x200)
    w32(pc, 0x30529073u);
    pc += 4; // csrrw x0, mtvec, t0
    w32(pc, 0x00100393u);
    pc += 4; // addi t2, x0, 1
    w32(pc, 0x00b39393u);
    pc += 4; // slli t2, t2, 11  -> MIE.MEIE
    w32(pc, 0x3043a073u);
    pc += 4; // csrrs x0, mie, t2
    w32(pc, 0x00800393u);
    pc += 4; // addi t2, x0, 8   -> MSTATUS.MIE
    w32(pc, 0x3003a073u);
    pc += 4; // csrrs x0, mstatus, t2
    w32(pc, 0x10500073u);
    pc += 4; // wfi

    // Trap @ TRAP_PC: claim, record ID @ 0x8, complete, set 0x0 done, mret.
    pc = TRAP_PC;
    w32(pc, 0x40000293u);
    pc += 4; // addi t0, x0, LIT_BASE
    w32(pc, 0x0182b303u);
    pc += 4; // ld   t1, 24(t0)
    w32(pc, 0x00032e03u);
    pc += 4; // lw   t3, 0(t1)   claim ID (32-bit; PLIC rejects ld)
    w32(pc, 0x03c02c23u);
    pc += 4; // sw   t3, PLIC_FLAG_CLAIM(x0)
    w32(pc, 0x01c32023u);
    pc += 4; // sw   t3, 0(t1)   complete
    w32(pc, 0x00100e13u);
    pc += 4; // addi t3, x0, 1
    w32(pc, 0x01c02023u);
    pc += 4; // sw   t3, 0(x0)
    w32(pc, 0x30200073u);
    pc += 4; // mret
}
#endif  // SMC_HAVE_PLIC

// ---------------------------------------------------------------------------
// Scratchpad SRAM stub (TC-CPU-004 / TC-CPU-005)
// Models auto-zero on reset and drives cluster INIT_MEM_DONE via set_init_mem_done().
// ---------------------------------------------------------------------------
class ScratchpadSramStub : public sc_core::sc_module
{
public:
    static constexpr uint64_t BASE = 0xC0060000ULL;
    static constexpr size_t   SIZE = 4096;

    sc_core::sc_in<bool> rst_n_i{"rst_n_i"};

    SC_HAS_PROCESS(ScratchpadSramStub);
    explicit ScratchpadSramStub(sc_core::sc_module_name n, smc::smc_cpu_cluster& cluster)
        : sc_core::sc_module(n)
        , cluster_(cluster)
        , mem_(SIZE, 0xA5)
    {
        SC_METHOD(reset_method);
        sensitive << rst_n_i;
        dont_initialize();
        SC_THREAD(init_thread);
    }

    uint8_t peek(size_t off) const
    {
        return (off < mem_.size()) ? mem_[off] : 0;
    }

    void seed(uint8_t pattern)
    {
        std::fill(mem_.begin(), mem_.end(), pattern);
    }

private:
    smc::smc_cpu_cluster&   cluster_;
    std::vector<uint8_t>    mem_;
    sc_core::sc_event       release_ev_;
    bool                    arm_release_ = false;

    void reset_method()
    {
        if (!rst_n_i.read()) {
            cluster_.set_init_mem_done(false);
            arm_release_ = true;
        } else if (arm_release_) {
            arm_release_ = false;
            release_ev_.notify(sc_core::SC_ZERO_TIME);
        }
    }

    void init_thread()
    {
        while (true) {
            sc_core::wait(release_ev_);
            if (cluster_.disable_sram_autoinit() != 0u) {
                continue;
            }
            std::fill(mem_.begin(), mem_.end(), 0);
            sc_core::wait(sc_core::sc_time(10, sc_core::SC_NS));
            cluster_.set_init_mem_done(true);
        }
    }
};

// ---------------------------------------------------------------------------
// Test bench root (one elaboration, one sc_start — same pattern as plic_tb)
// ---------------------------------------------------------------------------
// knob_rig: a one-hart cluster built from `cfg`, with every port bound and
// hart 0 spinning on a jump-to-self, so a test can drive the test knobs
// through `ctrl` alone.
// ---------------------------------------------------------------------------
struct knob_rig : sc_core::sc_module
{
    static constexpr uint64_t RESET_PC = 0x80;

    smc::smc_cpu_cluster     cluster;
    smc_test::TlmRamStub     data{"data"};
    smc_test::TlmRamStub     mmio{"mmio"};
    smc_test::TlmRamStub     ifetch{"ifetch"};
    smc_test::ctrl_initiator ctrl{"ctrl"};
    sc_core::sc_signal<bool> irq_sw{"irq_sw"}, irq_timer{"irq_timer"}, irq_ext{"irq_ext"};
    sc_core::sc_signal<bool> beu_nmi{"beu_nmi"};
    sc_core::sc_signal<bool> wdt_sticky{"wdt_sticky"}, rst_primary_n{"rst_primary_n"};
    sc_core::sc_signal<bool> wdt_first{"wdt_first"}, wdt_second{"wdt_second"};

    knob_rig(sc_core::sc_module_name n, const smc::smc_cpu_cluster::config& cfg)
        : sc_module(n), cluster("cluster", cfg)
    {
        cluster.data.bind(data.socket);
        cluster.mmio.bind(mmio.socket);
        cluster.ifetch.bind(ifetch.socket);
        ctrl.socket.bind(cluster.ctrl);
        cluster.irq_sw[0](irq_sw);
        cluster.irq_timer[0](irq_timer);
        cluster.irq_ext[0](irq_ext);
        cluster.beu_nmi_in[0](beu_nmi);
        cluster.wdt_timeout_cluster_i[0].bind(wdt_sticky);
        cluster.rst_primary_n_i.bind(rst_primary_n);
        cluster.wdt_first_timeout_o.bind(wdt_first);
        cluster.wdt_second_timeout_o.bind(wdt_second);
        rst_primary_n.write(true);
        cluster.hart(0).mem_write(RESET_PC, 4, smc_test::OP_J_SELF);
    }

    static smc::smc_cpu_cluster::config cfg_with(
        const std::function<void(smc::smc_cpu_cluster::config&)>& set)
    {
        auto c = smc_test::make_default_cluster_cfg(1, RESET_PC);
        set(c);
        return c;
    }
};

// SMC scratch register offsets in the ctrl window and the values the knobs use.
static constexpr uint64_t kScratch3  = 0x080 + 3 * 8;
static constexpr uint64_t kScratch8  = 0x080 + 8 * 8;
static constexpr uint64_t kScratch9  = 0x080 + 9 * 8;
static constexpr uint64_t kScratch13 = 0x080 + 13 * 8;
static constexpr uint64_t kScratch14 = 0x080 + 14 * 8;
static constexpr uint32_t kParkRequest = 0x50524B31u;
static constexpr uint32_t kManifestOffset = 0x11000u;

// ---------------------------------------------------------------------------
struct cluster_tb_top : sc_core::sc_module
{
    static constexpr unsigned NHARTS   = 4;
    static constexpr uint64_t RESET_PC = 0x80;

    smc::smc_cpu_cluster::config cfg_;
    smc::smc_cpu_cluster::config strap_cfg_;
    smc::smc_cpu_cluster::config quantum_zero_cfg_;
    smc::smc_cpu_cluster::config offset_mem_cfg_;
    smc::smc_cpu_cluster           cluster;
    smc::smc_cpu_cluster           def_ctor_cluster;
    smc::smc_cpu_cluster           strap_cluster;
    smc::smc_cpu_cluster           quantum_zero_cluster;
    smc::smc_cpu_cluster           offset_mem_cluster;
    smc_test::TlmRamStub           bus_data;
    InspectingRamStub              bus_mmio;
    smc_test::TlmRamStub           bus_ifetch;
    smc_test::ctrl_initiator       ctrl;
    smc_test::TlmRamStub           def_data;
    smc_test::TlmRamStub           def_mmio;
    smc_test::TlmRamStub           def_ifetch;
    smc_test::ctrl_initiator       def_ctrl;
    InspectingRamStub              strap_data;
    smc_test::CapturingRamStub       strap_mmio;
    smc_test::TlmRamStub           strap_ifetch;
    smc_test::ctrl_initiator       strap_ctrl;
    smc_test::TlmRamStub           qzero_data;
    smc_test::TlmRamStub           qzero_mmio;
    smc_test::TlmRamStub           qzero_ifetch;
    smc_test::ctrl_initiator       qzero_ctrl;
    smc_test::TlmRamStub           offmem_data;
    smc_test::TlmRamStub           offmem_mmio;
    smc_test::TlmRamStub           offmem_ifetch;
    smc_test::ctrl_initiator       offmem_ctrl;
    sc_core::sc_signal<bool>       offmem_irq_sw;
    sc_core::sc_signal<bool>       offmem_irq_timer;
    sc_core::sc_signal<bool>       offmem_irq_ext;
    sc_core::sc_signal<bool>       offmem_beu_nmi;
    sc_core::sc_signal<bool>       qzero_irq_sw;
    sc_core::sc_signal<bool>       qzero_irq_timer;
    sc_core::sc_signal<bool>       qzero_irq_ext;
    sc_core::sc_signal<bool>       qzero_beu_nmi;
    sc_core::sc_signal<bool>       def_irq_sw;
    sc_core::sc_signal<bool>       def_irq_timer;
    sc_core::sc_signal<bool>       def_irq_ext;
    sc_core::sc_signal<bool>       def_beu_nmi;
    sc_core::sc_signal<bool>       strap_irq_sw;
    sc_core::sc_signal<bool>       strap_irq_timer;
    sc_core::sc_signal<bool>       strap_irq_ext;
    sc_core::sc_signal<bool>       strap_beu_nmi;

    // Stage-2 WDT sidebands (one sticky vector per cluster that has N harts).
    sc_core::sc_vector<sc_core::sc_signal<bool>> cluster_wdt_sticky;
    sc_core::sc_signal<bool> cluster_rst_primary_n;
    sc_core::sc_signal<bool> cluster_wdt_first;
    sc_core::sc_signal<bool> cluster_wdt_second;

    sc_core::sc_signal<bool> def_wdt_sticky;
    sc_core::sc_signal<bool> def_rst_primary_n;
    sc_core::sc_signal<bool> def_wdt_first;
    sc_core::sc_signal<bool> def_wdt_second;

    sc_core::sc_signal<bool> strap_wdt_sticky;
    sc_core::sc_signal<bool> strap_rst_primary_n;
    sc_core::sc_signal<bool> strap_wdt_first;
    sc_core::sc_signal<bool> strap_wdt_second;

    sc_core::sc_signal<bool> qzero_wdt_sticky;
    sc_core::sc_signal<bool> qzero_rst_primary_n;
    sc_core::sc_signal<bool> qzero_wdt_first;
    sc_core::sc_signal<bool> qzero_wdt_second;

    sc_core::sc_signal<bool> offmem_wdt_sticky;
    sc_core::sc_signal<bool> offmem_rst_primary_n;
    sc_core::sc_signal<bool> offmem_wdt_first;
    sc_core::sc_signal<bool> offmem_wdt_second;

    sc_core::sc_vector<sc_core::sc_signal<bool>> sig_sw;
    sc_core::sc_vector<sc_core::sc_signal<bool>> sig_timer;
    sc_core::sc_vector<sc_core::sc_signal<bool>> sig_ext;
    sc_core::sc_vector<sc_core::sc_signal<bool>> sig_nmi;

    smc_test::Watchdog wd;

    ScratchpadSramStub           scratchpad;

    knob_rig manifest_rig{"manifest_rig", knob_rig::cfg_with([](auto& c) {
        c.inject_manifest_offset = kManifestOffset;
    })};
    knob_rig park_manifest_rig{"park_manifest_rig", knob_rig::cfg_with([](auto& c) {
        c.inject_manifest_offset    = kManifestOffset;
        c.inject_park_with_manifest = true;
    })};
    knob_rig fault_rig{"fault_rig", knob_rig::cfg_with([](auto& c) {
        c.drop_park_request = true;
        c.inject_smc_zone   = "0x1000,0x20000";
    })};
    sc_core::sc_signal<bool>     sram_rst_n;

#ifdef SMC_HAVE_PLIC
    static constexpr unsigned PLIC_NSRC = 8;
    static constexpr unsigned PLIC_NCTX = 1;
    smc::plic                                    plic_dut;
    MmioPlicRouter                               mmio_router;
    sc_core::sc_signal<bool>                     rst_n;
    sc_core::sc_vector<sc_core::sc_signal<bool>> src_sigs;
    sc_core::sc_vector<sc_core::sc_signal<bool>> ctx_sig;
#endif

    SC_HAS_PROCESS(cluster_tb_top);

    explicit cluster_tb_top(sc_core::sc_module_name n)
        : sc_module(n)
        , cfg_([] {
              auto c = smc_test::make_default_cluster_cfg(NHARTS, RESET_PC);
              // Non-zero period so wdt_stage2_tick_method is scheduled; tests
              // still drive countdown via dbg_wdt_stage2_tick for determinism.
              c.wdt_stage2_tick_ns = 10.0;
              return c;
          }())
        , strap_cfg_([] {
              auto c = smc_test::make_default_cluster_cfg(1, RESET_PC);
              c.mmio_lo         = c.mmio_hi = 0x80000000ULL;
              c.fast_mem_lo     = c.fast_mem_hi = 0;
              c.amo_lock_detect = false;
              return c;
          }())
        , quantum_zero_cfg_([] {
              auto c = smc_test::make_default_cluster_cfg(1, RESET_PC);
              c.quantum_insts = 0;
              return c;
          }())
        , offset_mem_cfg_([] {
              auto c = smc_test::make_default_cluster_cfg(1, RESET_PC);
              c.fast_mem_lo = 0x1000;
              c.fast_mem_hi = 0x2000;
              return c;
          }())
        , cluster("cluster", cfg_)
        , def_ctor_cluster("def_ctor_cluster")
        , strap_cluster("strap_cluster", strap_cfg_)
        , quantum_zero_cluster("quantum_zero_cluster", quantum_zero_cfg_)
        , offset_mem_cluster("offset_mem_cluster", offset_mem_cfg_)
        , bus_data("bus_data")
        , bus_mmio("bus_mmio")
        , bus_ifetch("bus_ifetch")
        , ctrl("ctrl")
        , def_data("def_data")
        , def_mmio("def_mmio")
        , def_ifetch("def_ifetch")
        , def_ctrl("def_ctrl")
        , strap_data("strap_data")
        , strap_mmio("strap_mmio")
        , strap_ifetch("strap_ifetch")
        , strap_ctrl("strap_ctrl")
        , qzero_data("qzero_data")
        , qzero_mmio("qzero_mmio")
        , qzero_ifetch("qzero_ifetch")
        , qzero_ctrl("qzero_ctrl")
        , offmem_data("offmem_data")
        , offmem_mmio("offmem_mmio")
        , offmem_ifetch("offmem_ifetch")
        , offmem_ctrl("offmem_ctrl")
        , offmem_irq_sw("offmem_irq_sw")
        , offmem_irq_timer("offmem_irq_timer")
        , offmem_irq_ext("offmem_irq_ext")
        , offmem_beu_nmi("offmem_beu_nmi")
        , qzero_irq_sw("qzero_irq_sw")
        , qzero_irq_timer("qzero_irq_timer")
        , qzero_irq_ext("qzero_irq_ext")
        , qzero_beu_nmi("qzero_beu_nmi")
        , def_irq_sw("def_irq_sw")
        , def_irq_timer("def_irq_timer")
        , def_irq_ext("def_irq_ext")
        , def_beu_nmi("def_beu_nmi")
        , strap_irq_sw("strap_irq_sw")
        , strap_irq_timer("strap_irq_timer")
        , strap_irq_ext("strap_irq_ext")
        , cluster_wdt_sticky("cluster_wdt_sticky", NHARTS)
        , cluster_rst_primary_n("cluster_rst_primary_n")
        , cluster_wdt_first("cluster_wdt_first")
        , cluster_wdt_second("cluster_wdt_second")
        , def_wdt_sticky("def_wdt_sticky")
        , def_rst_primary_n("def_rst_primary_n")
        , def_wdt_first("def_wdt_first")
        , def_wdt_second("def_wdt_second")
        , strap_wdt_sticky("strap_wdt_sticky")
        , strap_rst_primary_n("strap_rst_primary_n")
        , strap_wdt_first("strap_wdt_first")
        , strap_wdt_second("strap_wdt_second")
        , qzero_wdt_sticky("qzero_wdt_sticky")
        , qzero_rst_primary_n("qzero_rst_primary_n")
        , qzero_wdt_first("qzero_wdt_first")
        , qzero_wdt_second("qzero_wdt_second")
        , offmem_wdt_sticky("offmem_wdt_sticky")
        , offmem_rst_primary_n("offmem_rst_primary_n")
        , offmem_wdt_first("offmem_wdt_first")
        , offmem_wdt_second("offmem_wdt_second")
        , strap_beu_nmi("strap_beu_nmi")
        , sig_sw("sig_sw", NHARTS)
        , sig_timer("sig_timer", NHARTS)
        , sig_ext("sig_ext", NHARTS)
        , sig_nmi("sig_nmi", NHARTS)
        , wd("wd", sc_core::sc_time(120, sc_core::SC_MS), "cluster_tb")
        , scratchpad("scratchpad", cluster)
        , sram_rst_n("sram_rst_n")
#ifdef SMC_HAVE_PLIC
        , plic_dut("plic", [] {
              smc::plic_cfg c;
              c.num_sources  = PLIC_NSRC;
              c.num_contexts = PLIC_NCTX;
              return c;
          }())
        , mmio_router("mmio_router")
        , rst_n("rst_n")
        , src_sigs("src_sigs", PLIC_NSRC)
        , ctx_sig("ctx_sig", PLIC_NCTX)
#endif
    {
        cluster.data.bind(bus_data.socket);
#ifdef SMC_HAVE_PLIC
        cluster.mmio.bind(mmio_router.tgt);
        mmio_router.plic_init.bind(plic_dut.reg_socket);
        mmio_router.stub_init.bind(bus_mmio.socket);
#else
        cluster.mmio.bind(bus_mmio.socket);
#endif
        cluster.ifetch.bind(bus_ifetch.socket);
        ctrl.socket.bind(cluster.ctrl);

        cluster_rst_primary_n.write(true);
        for (unsigned i = 0; i < NHARTS; ++i) {
            cluster_wdt_sticky[i].write(false);
            cluster.wdt_timeout_cluster_i[i].bind(cluster_wdt_sticky[i]);
        }
        cluster.rst_primary_n_i.bind(cluster_rst_primary_n);
        cluster.wdt_first_timeout_o.bind(cluster_wdt_first);
        cluster.wdt_second_timeout_o.bind(cluster_wdt_second);

        def_ctor_cluster.data.bind(def_data.socket);
        def_ctor_cluster.mmio.bind(def_mmio.socket);
        def_ctor_cluster.ifetch.bind(def_ifetch.socket);
        def_ctrl.socket.bind(def_ctor_cluster.ctrl);
        def_irq_sw.write(false);
        def_irq_timer.write(false);
        def_irq_ext.write(false);
        def_ctor_cluster.irq_sw[0](def_irq_sw);
        def_ctor_cluster.irq_timer[0](def_irq_timer);
        def_ctor_cluster.irq_ext[0](def_irq_ext);
        def_beu_nmi.write(false);
        def_ctor_cluster.beu_nmi_in[0](def_beu_nmi);
        def_wdt_sticky.write(false);
        def_rst_primary_n.write(true);
        def_ctor_cluster.wdt_timeout_cluster_i[0].bind(def_wdt_sticky);
        def_ctor_cluster.rst_primary_n_i.bind(def_rst_primary_n);
        def_ctor_cluster.wdt_first_timeout_o.bind(def_wdt_first);
        def_ctor_cluster.wdt_second_timeout_o.bind(def_wdt_second);
        def_ctor_cluster.hart(0).mem_write(RESET_PC, 4, smc_test::OP_J_SELF);
        def_ctrl.write32(0x020, 0u);

        strap_cluster.data.bind(strap_data.socket);
        strap_cluster.mmio.bind(strap_mmio.socket);
        strap_cluster.ifetch.bind(strap_ifetch.socket);
        strap_ctrl.socket.bind(strap_cluster.ctrl);
        strap_irq_sw.write(false);
        strap_irq_timer.write(false);
        strap_irq_ext.write(false);
        strap_cluster.irq_sw[0](strap_irq_sw);
        strap_cluster.irq_timer[0](strap_irq_timer);
        strap_cluster.irq_ext[0](strap_irq_ext);
        strap_beu_nmi.write(false);
        strap_cluster.beu_nmi_in[0](strap_beu_nmi);
        strap_wdt_sticky.write(false);
        strap_rst_primary_n.write(true);
        strap_cluster.wdt_timeout_cluster_i[0].bind(strap_wdt_sticky);
        strap_cluster.rst_primary_n_i.bind(strap_rst_primary_n);
        strap_cluster.wdt_first_timeout_o.bind(strap_wdt_first);
        strap_cluster.wdt_second_timeout_o.bind(strap_wdt_second);
        strap_cluster.hart(0).mem_write(RESET_PC, 4, smc_test::OP_J_SELF);
        strap_ctrl.write32(0x020, 0u);

        quantum_zero_cluster.data.bind(qzero_data.socket);
        quantum_zero_cluster.mmio.bind(qzero_mmio.socket);
        quantum_zero_cluster.ifetch.bind(qzero_ifetch.socket);
        qzero_ctrl.socket.bind(quantum_zero_cluster.ctrl);
        qzero_irq_sw.write(false);
        qzero_irq_timer.write(false);
        qzero_irq_ext.write(false);
        quantum_zero_cluster.irq_sw[0](qzero_irq_sw);
        quantum_zero_cluster.irq_timer[0](qzero_irq_timer);
        quantum_zero_cluster.irq_ext[0](qzero_irq_ext);
        qzero_beu_nmi.write(false);
        quantum_zero_cluster.beu_nmi_in[0](qzero_beu_nmi);
        qzero_wdt_sticky.write(false);
        qzero_rst_primary_n.write(true);
        quantum_zero_cluster.wdt_timeout_cluster_i[0].bind(qzero_wdt_sticky);
        quantum_zero_cluster.rst_primary_n_i.bind(qzero_rst_primary_n);
        quantum_zero_cluster.wdt_first_timeout_o.bind(qzero_wdt_first);
        quantum_zero_cluster.wdt_second_timeout_o.bind(qzero_wdt_second);
        quantum_zero_cluster.hart(0).mem_write(RESET_PC, 4, smc_test::OP_J_SELF);
        qzero_ctrl.write32(0x020, 0u);

        offset_mem_cluster.data.bind(offmem_data.socket);
        offset_mem_cluster.mmio.bind(offmem_mmio.socket);
        offset_mem_cluster.ifetch.bind(offmem_ifetch.socket);
        offmem_ctrl.socket.bind(offset_mem_cluster.ctrl);
        offmem_irq_sw.write(false);
        offmem_irq_timer.write(false);
        offmem_irq_ext.write(false);
        offset_mem_cluster.irq_sw[0](offmem_irq_sw);
        offset_mem_cluster.irq_timer[0](offmem_irq_timer);
        offset_mem_cluster.irq_ext[0](offmem_irq_ext);
        offmem_beu_nmi.write(false);
        offset_mem_cluster.beu_nmi_in[0](offmem_beu_nmi);
        offmem_wdt_sticky.write(false);
        offmem_rst_primary_n.write(true);
        offset_mem_cluster.wdt_timeout_cluster_i[0].bind(offmem_wdt_sticky);
        offset_mem_cluster.rst_primary_n_i.bind(offmem_rst_primary_n);
        offset_mem_cluster.wdt_first_timeout_o.bind(offmem_wdt_first);
        offset_mem_cluster.wdt_second_timeout_o.bind(offmem_wdt_second);
        offset_mem_cluster.hart(0).mem_write(RESET_PC, 4, smc_test::OP_J_SELF);
        offmem_ctrl.write32(0x020, 0u);

        scratchpad.rst_n_i.bind(sram_rst_n);
        sram_rst_n.write(true);

        for (unsigned i = 0; i < NHARTS; ++i) {
            sig_sw[i].write(false);
            sig_timer[i].write(false);
            sig_ext[i].write(false);
            sig_nmi[i].write(false);
            cluster.irq_sw[i].bind(sig_sw[i]);
            cluster.irq_timer[i].bind(sig_timer[i]);
            cluster.beu_nmi_in[i].bind(sig_nmi[i]);
        }
        // irq_ext[0] reserved for PLIC ctx_out when integration is enabled.
        for (unsigned i = 1; i < NHARTS; ++i) {
            cluster.irq_ext[i].bind(sig_ext[i]);
        }
#ifndef SMC_HAVE_PLIC
        cluster.irq_ext[0].bind(sig_ext[0]);
#endif

#ifdef SMC_HAVE_PLIC
        rst_n.write(true);
        plic_dut.rst_n_i.bind(rst_n);
        for (unsigned i = 0; i < PLIC_NSRC; ++i) {
            src_sigs[i].write(false);
            plic_dut.src_in[i].bind(src_sigs[i]);
        }
        for (unsigned c = 0; c < PLIC_NCTX; ++c) {
            plic_dut.ctx_out[c].bind(ctx_sig[c]);
        }
        cluster.irq_ext[0].bind(ctx_sig[0]);
#endif

        // Harts start stepping at elaboration; seed benign code before sc_start.
        for (unsigned i = 0; i < NHARTS; ++i) {
            cluster.hart(i).mem_write(0x0, 4, smc_test::OP_J_SELF);
            cluster.hart(i).mem_write(RESET_PC, 4, smc_test::OP_J_SELF);
        }

        SC_THREAD(run);
    }

    void run()
    {
        std::cout << "==== SMC CPU Cluster TB ====\n";

        // Unit tests drive hart 0 only; park the others to avoid stray TLM traffic.
        ctrl.write32(0x020, 0x1u);

        // --- default ctor, const hart, config straps (N6/N7) ------------------
        {
            EXPECT_EQ(def_ctor_cluster.num_harts(), 1u);
            const smc::iss_hart& ch = def_ctor_cluster.hart(0);
            EXPECT_EQ(ch.read_csr(smc_test::CSR_MHARTID), 0u);
            def_ctrl.write64(0x008, 0x999ULL);
            EXPECT_EQ(def_ctor_cluster.reset_vector_n(1), 0x999ULL);
            const uint64_t rv0 = def_ctor_cluster.reset_vector_n(0);
            def_ctor_cluster.hart(0).reset();
            EXPECT_EQ(def_ctor_cluster.hart(0).get_pc(), rv0);

            auto& sh = strap_cluster.hart(0);
            sh.reset();
            smc_test::smc_master sm(sh);
            constexpr uint64_t MMIO = 0x80000100ULL;

            ASSERT_TRUE(sm.write32(0x200, 0x11112222u));
            EXPECT_EQ(strap_data.read_le(0x200, 4), 0x11112222u);

            strap_data.saw_extension = false;
            strap_data.last_locked   = false;
            ASSERT_TRUE(sm.write32(MMIO, 0x33334444u));
            EXPECT_EQ(strap_data.read_le(MMIO, 4), 0x33334444u);
            EXPECT_EQ(strap_mmio.mem.count(MMIO), 0u);
            EXPECT_TRUE(strap_data.saw_extension);
            EXPECT_FALSE(strap_data.last_locked);

            constexpr uint32_t OP_AMOSWAP_W = 0x0811202Fu;
            sh.mem_write(RESET_PC + 0, 4, smc_test::OP_ADDI_X1_X0_5);
            sh.mem_write(RESET_PC + 4, 4, smc_test::OP_ADDI_X2_X0_10);
            sh.mem_write(RESET_PC + 8, 4, OP_AMOSWAP_W);
            sh.mem_write(RESET_PC + 12, 4, smc_test::OP_J_SELF);
            sh.set_reset_pc(RESET_PC);
            sh.reset();
            strap_ctrl.write32(0x020, 0x1u);
            strap_data.saw_extension = false;
            strap_data.last_locked   = false;
            sh.step();
            sh.step();
            sh.step();
            ASSERT_TRUE(sm.write32(MMIO + 0x400, 0xBEEFu));
            EXPECT_TRUE(strap_data.saw_extension);
            EXPECT_FALSE(strap_data.last_locked);

            pass("default ctor, const hart, and config straps");
        }

        // --- 4-hart construction ------------------------------------------------
        EXPECT_EQ(cluster.num_harts(), NHARTS);
        EXPECT_EQ(cluster.whisper_system().hartCount(), NHARTS);
        for (unsigned i = 0; i < NHARTS; ++i) {
            EXPECT_EQ(cluster.hart(i).read_csr(smc_test::CSR_MHARTID), i);
            EXPECT_FALSE(cluster.hart(i).is_wfi());
        }
        pass("4-hart construction and binding");

        // First cluster installed the process-wide quantum; later clusters
        // and a late install_if_unset must not steal it.
        {
            const auto q = tlm::tlm_global_quantum::instance().get();
            EXPECT_TRUE(q == sc_core::sc_time(
                static_cast<double>(simtlm::DEFAULT_GLOBAL_QUANTUM_NS),
                sc_core::SC_NS));
            EXPECT_FALSE(simtlm::global_quantum_is_unset());
            EXPECT_FALSE(simtlm::install_global_quantum_ns_if_unset(1));
            EXPECT_TRUE(tlm::tlm_global_quantum::instance().get() == q);
            pass("process-wide quantum installed once");
        }

        // --- reset-state matrix -------------------------------------------------
        for (unsigned i = 0; i < NHARTS; ++i) cluster.hart(i).reset();
        for (unsigned i = 0; i < NHARTS; ++i) {
            const auto& h = cluster.hart(i);
            EXPECT_EQ(h.get_pc(), RESET_PC);
            EXPECT_EQ(h.read_csr(smc_test::CSR_MHARTID), i);
            EXPECT_NE(h.read_csr(smc_test::CSR_MISA), 0u);
            EXPECT_FALSE(h.is_wfi());
        }
        pass("reset-state matrix (4 harts)");

        // --- memory routing (hart 0) ------------------------------------------
        {
            constexpr uint64_t MMIO = 0x80000000ULL;
            cluster.hart(0).reset();
            smc_test::smc_master m(cluster.hart(0));

            ASSERT_TRUE(m.write8(0x100, 0xA5));
            EXPECT_EQ(m.read8(0x100), 0xA5u);
            ASSERT_TRUE(m.write16(0x110, 0xBEEF));
            EXPECT_EQ(m.read16(0x110), 0xBEEFu);
            ASSERT_TRUE(m.write32(0x120, 0xDEADBEEFu));
            EXPECT_EQ(m.read32(0x120), 0xDEADBEEFu);
            ASSERT_TRUE(m.write64(0x130, 0x0123456789ABCDEFULL));
            EXPECT_EQ(m.read64(0x130), 0x0123456789ABCDEFULL);

            ASSERT_TRUE(m.write8(MMIO + 0x40, 0x5A));
            EXPECT_EQ(bus_mmio.read_le(MMIO + 0x40, 1), 0x5Au);
            ASSERT_TRUE(m.write16(MMIO + 0x50, 0xFEED));
            EXPECT_EQ(bus_mmio.read_le(MMIO + 0x50, 2), 0xFEEDu);
            ASSERT_TRUE(m.write32(MMIO + 0x60, 0xCAFEBABEu));
            EXPECT_EQ(bus_mmio.read_le(MMIO + 0x60, 4), 0xCAFEBABEu);
            ASSERT_TRUE(m.write64(MMIO + 0x70, 0x0011223344556677ULL));
            EXPECT_EQ(bus_mmio.read_le(MMIO + 0x70, 8), 0x0011223344556677ULL);

            bus_mmio.seed(MMIO + 0x140, 0xC3, 1);
            bus_mmio.seed(MMIO + 0x150, 0xABCD, 2);
            bus_mmio.seed(MMIO + 0x160, 0xDEADBEEFULL, 4);
            bus_mmio.seed(MMIO + 0x170, 0x1122334455667788ULL, 8);
            EXPECT_EQ(m.read8(MMIO + 0x140), 0xC3u);
            EXPECT_EQ(m.read16(MMIO + 0x150), 0xABCDu);
            EXPECT_EQ(m.read32(MMIO + 0x160), 0xDEADBEEFu);
            EXPECT_EQ(m.read64(MMIO + 0x170), 0x1122334455667788ULL);
            pass("memory routing (fast-mem + MMIO)");
        }

        // --- smc_axi_extension (hart 0) ---------------------------------------
        {
            constexpr uint64_t MMIO = 0x80000000ULL;
            // A debug access carries the AXI ID of the hart that ran last, so
            // let hart 0, the only one released, run a few quanta first.
            wait(sc_core::sc_time(5, sc_core::SC_US));
            auto& h = cluster.hart(0);
            h.reset();
            smc_test::smc_master m(h);
            bus_mmio.saw_extension = false;
            bus_mmio.last_locked   = false;

            ASSERT_TRUE(m.write32(MMIO + 0x100, 0xCAFEBABEu));
            EXPECT_TRUE(bus_mmio.saw_extension);
            EXPECT_EQ(bus_mmio.last_source_id, cfg_.source_id);
            EXPECT_EQ(bus_mmio.last_axi_id, 0u);
            EXPECT_FALSE(bus_mmio.last_locked);

            constexpr uint32_t OP_ADDI_X1_55 = 0x05500093u;
            constexpr uint32_t OP_ADDI_X2_40 = 0x04000113u;
            constexpr uint32_t OP_AMOSWAP_W  = 0x0811202Fu;
            h.mem_write(0x80, 4, OP_ADDI_X1_55);
            h.mem_write(0x84, 4, OP_ADDI_X2_40);
            h.mem_write(0x88, 4, OP_AMOSWAP_W);
            h.mem_write(0x8C, 4, smc_test::OP_J_SELF);
            h.set_reset_pc(0x80);
            h.reset();
            bus_mmio.saw_extension = false;
            bus_mmio.last_locked   = false;
            h.step();
            h.step();
            h.step();
            ASSERT_FALSE(h.last_commit().trapped);
            ASSERT_EQ(h.last_commit().opcode, OP_AMOSWAP_W);
            ASSERT_TRUE(m.write32(MMIO + 0x200, 0xFEEDF00Du));
            EXPECT_TRUE(bus_mmio.last_locked);

            h.mem_write(0x80, 4, smc_test::OP_LR_D);
            h.mem_write(0x84, 4, smc_test::OP_J_SELF);
            h.set_reset_pc(0x80);
            h.reset();
            bus_mmio.saw_extension = false;
            bus_mmio.last_locked   = false;
            h.step();
            ASSERT_TRUE(m.write32(MMIO + 0x300, 0x12345678u));
            EXPECT_TRUE(bus_mmio.last_locked);

            h.mem_write(0x80, 4, smc_test::OP_SC_D);
            h.mem_write(0x84, 4, smc_test::OP_J_SELF);
            h.set_reset_pc(0x80);
            h.reset();
            bus_mmio.last_locked = false;
            h.step();
            ASSERT_TRUE(m.write32(MMIO + 0x400, 0xBEEFu));
            EXPECT_TRUE(bus_mmio.last_locked);
            pass("smc_axi_extension on MMIO transactions");
        }

        // --- step / WFI (hart 0) ------------------------------------------------
        {
            auto& h = cluster.hart(0);
            const uint32_t program[] = {
                smc_test::OP_NOP, smc_test::OP_ADDI_X1_X0_5, smc_test::OP_ADDI_X2_X0_10,
                smc_test::OP_WFI,
            };
            for (unsigned k = 0; k < sizeof(program) / sizeof(program[0]); ++k) {
                ASSERT_TRUE(h.mem_write(RESET_PC + 4 * k, 4, program[k]));
            }
            h.reset();
            EXPECT_EQ(h.get_pc(), RESET_PC);
            h.step();
            EXPECT_EQ(h.get_pc(), RESET_PC + 0x04);
            h.step();
            EXPECT_EQ(h.get_pc(), RESET_PC + 0x08);
            h.step();
            EXPECT_EQ(h.get_pc(), RESET_PC + 0x0C);
            h.step();
            const uint64_t pc_after_wfi = h.get_pc();
            EXPECT_TRUE(h.is_wfi());
            EXPECT_EQ(h.step(10), 0u);
            h.step();
            EXPECT_EQ(h.get_pc(), pc_after_wfi);
            h.poke_mip(smc_test::MIP_MTIP);
            EXPECT_FALSE(h.is_wfi());
            pass("step() and WFI flag");
        }

        // --- CFLUSH.D.L1 retires without effect (hart 0) ----------------------
        {
            auto& h = cluster.hart(0);
            constexpr uint32_t OP_CFLUSH_D_L1_X0 = 0xFC000073u; // cflush.d.l1 x0
            constexpr uint32_t OP_CFLUSH_D_L1_A0 = 0xFC050073u; // cflush.d.l1 a0
            const uint32_t program[] = {
                OP_CFLUSH_D_L1_X0, OP_CFLUSH_D_L1_A0, smc_test::OP_ADDI_X1_X0_5,
                smc_test::OP_J_SELF,
            };
            for (unsigned k = 0; k < sizeof(program) / sizeof(program[0]); ++k) {
                ASSERT_TRUE(h.mem_write(RESET_PC + 4 * k, 4, program[k]));
            }
            h.poke_mip(0);
            h.set_reset_pc(RESET_PC);
            h.reset();
            constexpr uint32_t TRAP_CSRS[] = {0x300, 0x341, 0x342, 0x343}; // mstatus..mtval
            uint64_t trap_state[std::size(TRAP_CSRS)];
            for (unsigned k = 0; k < std::size(TRAP_CSRS); ++k) {
                trap_state[k] = h.read_csr(TRAP_CSRS[k]);
            }
            h.step();
            EXPECT_EQ(h.get_pc(), RESET_PC + 0x04);
            EXPECT_FALSE(h.last_commit().trapped);
            EXPECT_EQ(h.last_commit().opcode, OP_CFLUSH_D_L1_X0);
            EXPECT_EQ(h.last_commit().pc, RESET_PC);
            for (unsigned k = 0; k < std::size(TRAP_CSRS); ++k) {
                EXPECT_EQ(h.read_csr(TRAP_CSRS[k]), trap_state[k]);
            }
            h.step();
            EXPECT_EQ(h.get_pc(), RESET_PC + 0x08);
            EXPECT_FALSE(h.last_commit().trapped);
            EXPECT_EQ(h.last_commit().opcode, OP_CFLUSH_D_L1_A0);
            h.step();
            EXPECT_EQ(h.get_pc(), RESET_PC + 0x0C);
            EXPECT_EQ(h.last_commit().opcode, smc_test::OP_ADDI_X1_X0_5);

            // At a 2-byte boundary, on a target that rejects unaligned reads.
            constexpr uint64_t ROM_PC = 0x80000800ULL;
            constexpr uint16_t OP_C_NOP = 0x0001u;
            bus_mmio.seed(ROM_PC, OP_C_NOP, 2);
            bus_mmio.seed(ROM_PC + 2, OP_CFLUSH_D_L1_X0, 4);
            bus_mmio.seed(ROM_PC + 6, smc_test::OP_J_SELF, 4);
            bus_mmio.reject_misaligned = true;
            h.set_reset_pc(ROM_PC);
            h.reset();
            h.step();
            h.step();
            bus_mmio.reject_misaligned = false;
            EXPECT_FALSE(h.last_commit().trapped);
            EXPECT_EQ(h.last_commit().opcode, OP_CFLUSH_D_L1_X0);
            EXPECT_EQ(h.get_pc(), ROM_PC + 6);

            // Other M-mode instructions fetched over the bus cost one read each.
            constexpr uint64_t BUS_PC = 0x80000900ULL;
            bus_mmio.seed(BUS_PC, smc_test::OP_ADDI_X1_X0_5, 4);
            bus_mmio.seed(BUS_PC + 4, smc_test::OP_J_SELF, 4);
            h.set_reset_pc(BUS_PC);
            h.reset();
            bus_mmio.read_calls = 0;
            h.step();
            h.step();
            EXPECT_EQ(bus_mmio.read_calls, 2u);
            EXPECT_EQ(h.get_pc(), BUS_PC + 4);

            h.set_reset_pc(RESET_PC);
            h.reset();
            pass("CFLUSH.D.L1 retires without a trap");
        }

        // --- IRQ aggregator (needs sc_start) ----------------------------------
        {
            ctrl.write32(0x020, 0xFu);
            auto& h0 = cluster.hart(0);
            h0.mem_write(RESET_PC + 0, 4, smc_test::OP_CSRW_MSTATUS_0);
            h0.mem_write(RESET_PC + 4, 4, smc_test::OP_CSRW_MIE_0);
            h0.mem_write(RESET_PC + 8, 4, smc_test::OP_NOP);
            h0.mem_write(RESET_PC + 12, 4, smc_test::OP_WFI);
            for (unsigned k = 0; k < 32; ++k) {
                h0.mem_write(RESET_PC + 16 + 4 * k, 4, smc_test::OP_NOP);
            }
            for (unsigned i = 0; i < NHARTS; ++i) cluster.hart(i).reset();

            wait(sc_core::sc_time(20, sc_core::SC_MS));
            for (unsigned i = 0; i < NHARTS; ++i) EXPECT_TRUE(cluster.hart(i).is_wfi());

            const uint64_t pc0_at_park = cluster.hart(0).get_pc();
            sig_timer[0].write(true);
            wait(sc_core::sc_time(2000, sc_core::SC_NS));
            EXPECT_NE(cluster.hart(0).read_csr(smc_test::CSR_MIP) & smc_test::MIP_MTIP, 0u);
            EXPECT_FALSE(cluster.hart(0).is_wfi());
            sig_timer[0].write(false);
            wait(sc_core::sc_time(100, sc_core::SC_NS));

            const uint64_t pc1_at_park = cluster.hart(1).get_pc();
            sig_sw[1].write(true);
            wait(sc_core::sc_time(2000, sc_core::SC_NS));
            EXPECT_NE(cluster.hart(1).read_csr(smc_test::CSR_MIP) & smc_test::MIP_MSIP, 0u);
            EXPECT_FALSE(cluster.hart(1).is_wfi());
            sig_sw[1].write(false);
            wait(sc_core::sc_time(100, sc_core::SC_NS));

            const uint64_t pc2_at_park = cluster.hart(2).get_pc();
            sig_ext[2].write(true);
            wait(sc_core::sc_time(2000, sc_core::SC_NS));
            EXPECT_NE(cluster.hart(2).read_csr(smc_test::CSR_MIP) & smc_test::MIP_MEIP, 0u);
            EXPECT_FALSE(cluster.hart(2).is_wfi());
            EXPECT_NE(cluster.hart(2).get_pc(), pc2_at_park);
            sig_ext[2].write(false);
            wait(sc_core::sc_time(100, sc_core::SC_NS));
            EXPECT_TRUE(cluster.hart(3).is_wfi());
            sig_sw[3].write(true);
            wait(sc_core::sc_time(2000, sc_core::SC_NS));
            EXPECT_NE(cluster.hart(3).read_csr(smc_test::CSR_MIP) & smc_test::MIP_MSIP, 0u);
            EXPECT_FALSE(cluster.hart(3).is_wfi());
            sig_sw[3].write(false);
            wait(sc_core::sc_time(100, sc_core::SC_NS));
            (void)pc0_at_park;
            (void)pc1_at_park;
            pass("IRQ aggregator and WFI wake");
        }

#ifdef SMC_HAVE_PLIC
        // --- CPU -> PLIC -> CPU (MMIO configure, irq_ext, ISR claim/complete) ---
        {
            ctrl.write32(0x020, 0x1u);
            auto& h0 = cluster.hart(0);
            h0.mem_write(PLIC_FLAG_DONE, 4, 0u);
            h0.mem_write(PLIC_FLAG_CLAIM, 4, 0u);
            load_plic_cpu_firmware(h0);
            h0.reset();
            EXPECT_EQ(h0.get_pc(), RESET_PC);

            bool parked = false;
            for (unsigned k = 0; k < 3000u && !parked; ++k) {
                wait(sc_core::sc_time(10, sc_core::SC_US));
                parked = h0.is_wfi();
            }
            EXPECT_TRUE(parked);
            EXPECT_EQ(plic_dut.dbg_priority(1), 7u);
            EXPECT_TRUE(plic_dut.dbg_enable(0, 1));

            src_sigs[0].write(true);

            bool done = false;
            for (unsigned k = 0; k < 2000u && !done; ++k) {
                wait(sc_core::sc_time(50, sc_core::SC_US));
                uint64_t flag = 0;
                if (!h0.mem_read(0x0, 4, flag)) continue;
                done = (flag == 1u);
            }
            EXPECT_TRUE(done);

            src_sigs[0].write(false);
            wait(sc_core::sc_time(2, sc_core::SC_MS));
            EXPECT_FALSE(plic_dut.dbg_pending(1));
            EXPECT_FALSE(ctx_sig[0].read());
            pass("CPU configures PLIC, handles MEIP (CPU->PLIC->CPU)");
        }
#else
        std::cout << "  [SKIP] PLIC integration (SMC_BUILD_PLIC_INTEGRATION=OFF)\n";
#endif

        // --- Scratchpad SRAM init handshake (TC-CPU-004 / TC-CPU-005) -----------
        {
            auto pulse_sram_reset = [&]() {
                sram_rst_n.write(false);
                wait(sc_core::sc_time(1, sc_core::SC_NS));
                sram_rst_n.write(true);
            };

            EXPECT_FALSE(cluster.init_mem_done());

            // TC-CPU-004: auto-init enabled -> INIT_MEM_DONE asserts after reset.
            cluster.set_disable_sram_autoinit(false);
            pulse_sram_reset();
            bool done = false;
            for (unsigned k = 0; k < 500u && !done; ++k) {
                wait(sc_core::sc_time(10, sc_core::SC_US));
                done = cluster.init_mem_done();
            }
            EXPECT_TRUE(done);
            EXPECT_EQ(scratchpad.peek(0), 0u);
            EXPECT_EQ(scratchpad.peek(128), 0u);

            // TC-CPU-005: auto-init disabled -> INIT_MEM_DONE never asserts.
            scratchpad.seed(0xA5u);
            cluster.set_disable_sram_autoinit(true);
            pulse_sram_reset();
            wait(sc_core::sc_time(200, sc_core::SC_US));
            EXPECT_FALSE(cluster.init_mem_done());
            EXPECT_EQ(scratchpad.peek(0), 0xA5u);
            EXPECT_EQ(scratchpad.peek(256), 0xA5u);

            pass("scratchpad SRAM INIT_MEM_DONE handshake");
        }

        // --- CPU-Control register file ------------------------------------------
        {
            ctrl.write32(0x020, 0xFu);
            constexpr uint64_t ALT_VECTOR = 0x200ULL;
            cluster.hart(0).mem_write(RESET_PC, 4, smc_test::OP_J_SELF);
            cluster.hart(0).mem_write(ALT_VECTOR, 4, smc_test::OP_J_SELF);

            ctrl.write64(0x000, ALT_VECTOR);
            EXPECT_EQ(cluster.reset_vector_n(0), ALT_VECTOR);
            ctrl.write64(0x008, 0x280ULL);
            EXPECT_EQ(cluster.reset_vector_n(1), 0x280ULL);
            cluster.hart(1).reset();
            EXPECT_EQ(cluster.hart(1).get_pc(), 0x280ULL);
            ctrl.write64(0x010, 0x300ULL);
            EXPECT_EQ(cluster.reset_vector_n(2), 0x300ULL);
            cluster.hart(2).reset();
            EXPECT_EQ(cluster.hart(2).get_pc(), 0x300ULL);
            ctrl.write64(0x018, 0x380ULL);
            EXPECT_EQ(cluster.reset_vector_n(3), 0x380ULL);
            cluster.hart(3).reset();
            EXPECT_EQ(cluster.hart(3).get_pc(), 0x380ULL);
            EXPECT_EQ(ctrl.read32(0x200), 0u);
            EXPECT_EQ(ctrl.read32(0x204), uint32_t(NHARTS) << 1);

            cluster.set_init_mem_done(true);
            EXPECT_TRUE(cluster.init_mem_done());
            cluster.set_init_mem_done(false);
            EXPECT_FALSE(cluster.init_mem_done());

            EXPECT_EQ(ctrl.read32(0x020), 0xFu);
            wait(sc_core::sc_time(2, sc_core::SC_US));
            const uint64_t pc1_a = cluster.hart(1).get_pc();
            ctrl.write32(0x020, 0xDu);
            wait(sc_core::sc_time(5, sc_core::SC_US));
            EXPECT_EQ(cluster.hart(1).get_pc(), pc1_a);
            ctrl.write32(0x020, 0xFu);
            wait(sc_core::sc_time(5, sc_core::SC_US));
            pass("CPU-Control register file");
        }

        // --- ctrl negative paths + CSR edge cases (coverage) ------------------
        {
            ctrl.write32(0x020, 0xFu);

            EXPECT_EQ(ctrl.read32(0x050), 0x4000u);
            ctrl.write32(0x050, 0xDEADBEEFu);
            EXPECT_EQ(ctrl.read32(0x050), 0xDEADBEEFu);

            (void)ctrl.read64(0x020);
            EXPECT_EQ(ctrl.last_response(), tlm::TLM_OK_RESPONSE);

            EXPECT_EQ(ctrl.read64(0x000), cluster.reset_vector_n(0));
            EXPECT_EQ(cluster.reset_vector_n(99), 0u);

            ctrl.write32(0x080, 0x12345678u);
            EXPECT_EQ(ctrl.read32(0x080), 0x12345678u);

            cluster.set_mem_repair_status(0x42u);
            EXPECT_EQ(cluster.init_mem_done(), false);

            cluster.inject_nmi(99);
            cluster.inject_nmi(0, 0x42u);

            auto& h0 = cluster.hart(0);
            {
                smc_test::stderr_guard quiet_whisper;
                EXPECT_FALSE(cluster.load_elf({"/nonexistent/smc_cluster_test.elf"}));
                EXPECT_FALSE(h0.load_elf({"/nonexistent/smc_cluster_test.elf"}));
            }
            h0.inject_nmi(0x11u);
            uint64_t junk = 0;
            EXPECT_FALSE(h0.mem_read(0, 3, junk));
            EXPECT_FALSE(h0.mem_write(0, 3, 0));

            ctrl.write32(0x020, 0x0u);
            wait(sc_core::sc_time(50, sc_core::SC_US));
            ctrl.write32(0x020, 0xFu);
            wait(sc_core::sc_time(50, sc_core::SC_US));

            pass("CPU-Control negative paths and CSR edge cases");
        }

        // --- batch step + data-path error (coverage) --------------------------
        {
            ctrl.write32(0x020, 0x1u);
            auto& h = cluster.hart(0);
            h.reset();
            smc_test::smc_master m(h);

            EXPECT_TRUE(h.step(10) >= 1u);

            bus_data.fail_next = true;
            EXPECT_FALSE(m.read32(0x90000000ULL));
            bus_data.fail_next = false;

            pass("batch step and data-path TLM error handling");
        }

        // --- RESET_CTRL per-core reset pulse and hold (RTL smc_cpu_ctrl_wrap) ---
        {
            constexpr uint32_t OP_ADDI_X1_X1_1 = 0x00108093u; // addi x1, x1, 1
            constexpr uint32_t OP_J_BACK_4     = 0xFFDFF06Fu; // j .-4
            constexpr uint64_t ALT_PC          = 0x200;
            constexpr uint64_t RESET_VECTOR_0  = 0x000;
            constexpr uint64_t RESET_CTRL      = 0x020;
            constexpr uint64_t PULSE_COUNT     = 0x028;
            constexpr uint64_t DONE_CORE0      = 1ULL << 32;
            constexpr uint64_t DONE_ALL        = 0xFULL << 32;
            constexpr uint32_t CSR_MINSTRET    = 0xB02;
            auto& h0 = cluster.hart(0);
            for (const uint64_t base : {RESET_PC, ALT_PC}) {
                ASSERT_TRUE(h0.mem_write(base, 4, OP_ADDI_X1_X1_1));
                ASSERT_TRUE(h0.mem_write(base + 4, 4, OP_J_BACK_4));
            }
            const auto in_loop = [](uint64_t pc, uint64_t base) {
                return pc == base || pc == base + 4;
            };

            // Hold every core, then release them all: each restarts at its vector.
            for (unsigned i = 0; i < NHARTS; ++i) {
                ctrl.write64(RESET_VECTOR_0 + 8 * i, RESET_PC);
            }
            ctrl.write32(RESET_CTRL, 0x100u);
            wait(sc_core::sc_time(1, sc_core::SC_US));
            ctrl.write32(RESET_CTRL, 0x10Fu);
            wait(sc_core::sc_time(1, sc_core::SC_MS));
            for (unsigned i = 0; i < NHARTS; ++i) {
                EXPECT_TRUE(in_loop(cluster.hart(i).get_pc(), RESET_PC));
            }
            EXPECT_EQ(ctrl.read64(PULSE_COUNT) & DONE_ALL, DONE_ALL);

            // A pulse on core 0 restarts hart 0 alone, at the new RESET_VECTOR[0].
            ctrl.write64(RESET_VECTOR_0, ALT_PC);
            const uint64_t h1_instret = cluster.hart(1).read_csr(CSR_MINSTRET);
            ctrl.write32(RESET_CTRL, 0x11Fu);
            EXPECT_EQ(ctrl.read64(PULSE_COUNT) & DONE_ALL, DONE_ALL & ~DONE_CORE0);
            EXPECT_EQ(ctrl.read64(RESET_CTRL), 0x10Fu);
            wait(sc_core::sc_time(1, sc_core::SC_MS));
            EXPECT_EQ(ctrl.read64(PULSE_COUNT) & DONE_ALL, DONE_ALL);
            EXPECT_TRUE(in_loop(h0.get_pc(), ALT_PC));
            for (unsigned i = 1; i < NHARTS; ++i) {
                EXPECT_TRUE(in_loop(cluster.hart(i).get_pc(), RESET_PC));
            }
            EXPECT_TRUE(cluster.hart(1).read_csr(CSR_MINSTRET) > h1_instret);

            // The counts are read-write; the done bits ignore writes.
            ctrl.write64(PULSE_COUNT, 0x0000'0000'0020'0004ULL);
            EXPECT_EQ(ctrl.read64(PULSE_COUNT), 0x0000'000F'0020'0004ULL);
            ctrl.write64(PULSE_COUNT, 0x0000'000F'0010'0008ULL);

            // An RV32 agent reaches these registers in 32-bit halves.
            EXPECT_EQ(ctrl.read32(PULSE_COUNT + 4), 0xFu);
            EXPECT_EQ(ctrl.read32(RESET_CTRL + 4), 0u);
            ctrl.write32(RESET_VECTOR_0 + 4, 0x1u);
            ctrl.write32(RESET_VECTOR_0, 0x200u);
            EXPECT_EQ(ctrl.read64(RESET_VECTOR_0), 0x0000'0001'0000'0200ULL);
            ctrl.write64(RESET_VECTOR_0, ALT_PC);

            // A level 0 holds hart 0, through a pulse too; release restarts it.
            ctrl.write32(RESET_CTRL, 0x10Eu);
            wait(sc_core::sc_time(1, sc_core::SC_US));
            const uint64_t held_pc      = h0.get_pc();
            const uint64_t held_instret = h0.read_csr(CSR_MINSTRET);
            ctrl.write32(RESET_CTRL, 0x11Eu);
            wait(sc_core::sc_time(1, sc_core::SC_MS));
            EXPECT_EQ(h0.get_pc(), held_pc);
            EXPECT_EQ(h0.read_csr(CSR_MINSTRET), held_instret);
            EXPECT_EQ(ctrl.read64(PULSE_COUNT) & DONE_ALL, DONE_ALL);
            ctrl.write64(RESET_VECTOR_0, RESET_PC);
            ctrl.write32(RESET_CTRL, 0x10Fu);
            wait(sc_core::sc_time(1, sc_core::SC_MS));
            EXPECT_TRUE(in_loop(h0.get_pc(), RESET_PC));

            // A start during the held phase restarts its count. At 1.25 ns per
            // clock the defaults give 11.25 ns before the hold and 21.25 ns of it.
            ctrl.write32(RESET_CTRL, 0x11Fu);
            wait(sc_core::sc_time(15, sc_core::SC_NS));
            ctrl.write32(RESET_CTRL, 0x11Fu);
            wait(sc_core::sc_time(20, sc_core::SC_NS));
            EXPECT_EQ(ctrl.read64(PULSE_COUNT) & DONE_CORE0, 0u);
            wait(sc_core::sc_time(25, sc_core::SC_NS));
            EXPECT_EQ(ctrl.read64(PULSE_COUNT) & DONE_CORE0, DONE_CORE0);

            pass("RESET_CTRL per-core reset pulse, hold and release");
        }

        // --- concurrent stores to a target slower than the quantum -----------
        // Each store's delay reaches the quantum inside Whisper's store, which
        // holds a mutex every hart shares; the harts must not yield there.
        {
            constexpr uint64_t STORE_PC    = 0x300;
            constexpr uint64_t RESET_CTRL  = 0x020;
            constexpr uint32_t program[] = {
                0x00100113u, // addi x2, x0, 1
                0x01F11113u, // slli x2, x2, 31        (MMIO base 0x80000000)
                0x10013023u, // sd   x0, 0x100(x2)
                0xFFDFF06Fu, // j    .-4
            };
            for (unsigned k = 0; k < std::size(program); ++k) {
                ASSERT_TRUE(cluster.hart(0).mem_write(STORE_PC + 4 * k, 4, program[k]));
            }
            ctrl.write32(RESET_CTRL, 0x100u);
            for (unsigned i = 0; i < NHARTS; ++i) {
                ctrl.write64(8 * i, STORE_PC);
            }
            bus_mmio.writer_mask = 0;
            bus_mmio.added_delay = tlm::tlm_global_quantum::instance().get();
            ctrl.write32(RESET_CTRL, 0x10Fu);
            wait(sc_core::sc_time(1, sc_core::SC_MS));
            EXPECT_EQ(bus_mmio.writer_mask, (1u << NHARTS) - 1);

            ctrl.write32(RESET_CTRL, 0x100u);
            bus_mmio.added_delay = sc_core::SC_ZERO_TIME;
            for (unsigned i = 0; i < NHARTS; ++i) {
                ctrl.write64(8 * i, RESET_PC);
            }
            ctrl.write32(RESET_CTRL, 0x10Fu);
            wait(sc_core::sc_time(1, sc_core::SC_MS));

            pass("concurrent stores to a target slower than the quantum");
        }

        // --- interrupt during a parking hart's quantum sync -------------------
        // A slow load leaves hart 0 with local time when it reaches wfi, so it
        // syncs before it parks; an interrupt inside that sync must wake it.
        {
            constexpr uint64_t WFI_PC     = 0x340;
            constexpr uint64_t RESET_CTRL = 0x020;
            constexpr uint32_t program[] = {
                0x00100113u, // addi x2, x0, 1
                0x01F11113u, // slli x2, x2, 31        (MMIO base 0x80000000)
                0x10500073u, // wfi
                0x20013183u, // ld   x3, 0x200(x2)
                0x10500073u, // wfi
                0x20013423u, // sd   x0, 0x208(x2)
                0x0000006Fu, // j    .
            };
            for (unsigned k = 0; k < std::size(program); ++k) {
                ASSERT_TRUE(cluster.hart(0).mem_write(WFI_PC + 4 * k, 4, program[k]));
            }
            const auto q = tlm::tlm_global_quantum::instance().get();
            ctrl.write32(RESET_CTRL, 0x100u);
            ctrl.write64(0, WFI_PC);
            bus_mmio.writer_mask = 0;
            bus_mmio.added_delay = q / 4;
            wait(q - sc_core::sc_time_stamp() % q);
            ctrl.write32(RESET_CTRL, 0x101u);
            wait(q / 8);
            EXPECT_TRUE(cluster.hart(0).is_wfi());

            sig_sw[0].write(true);
            wait(q / 8);
            EXPECT_TRUE(cluster.hart(0).is_wfi());
            sig_sw[0].write(false);
            wait(sc_core::sc_time(1, sc_core::SC_NS));
            sig_sw[0].write(true);
            wait(sc_core::sc_time(1, sc_core::SC_MS));
            EXPECT_EQ(bus_mmio.writer_mask, 1u);

            sig_sw[0].write(false);
            ctrl.write32(RESET_CTRL, 0x100u);
            bus_mmio.added_delay = sc_core::SC_ZERO_TIME;
            for (unsigned i = 0; i < NHARTS; ++i) {
                ctrl.write64(8 * i, RESET_PC);
            }
            ctrl.write32(RESET_CTRL, 0x10Fu);
            wait(sc_core::sc_time(1, sc_core::SC_MS));

            pass("interrupt during a parking hart's quantum sync");
        }

        // --- core reset that changes during the hart's quantum sync -----------
        // Hart 0 resets itself with a slow store, so it reaches the reset with
        // local time, and the reset changes inside the sync that follows: a
        // level hold is released, or a whole pulse runs while the hart parks.
        {
            constexpr uint64_t RESET_PC_A = 0x380;
            constexpr uint64_t RESTART_PC = 0x3C0;
            constexpr uint64_t RESET_CTRL = 0x020;
            constexpr uint64_t TRIGGER    = 0x80000210ULL;
            constexpr uint64_t TOKEN      = 0x80000208ULL;
            constexpr uint32_t reset_program[] = {
                0x00100113u, // addi x2, x0, 1
                0x01F11113u, // slli x2, x2, 31        (MMIO base 0x80000000)
                0x20013823u, // sd   x0, 0x210(x2)     (resets core 0)
                0x10500073u, // wfi
                0xFFDFF06Fu, // j    .-4
            };
            constexpr uint32_t restart_program[] = {
                0x00100113u, // addi x2, x0, 1
                0x01F11113u, // slli x2, x2, 31
                0x20213423u, // sd   x2, 0x208(x2)
                0x0000006Fu, // j    .
            };
            for (unsigned k = 0; k < std::size(reset_program); ++k) {
                ASSERT_TRUE(cluster.hart(0).mem_write(RESET_PC_A + 4 * k, 4, reset_program[k]));
            }
            for (unsigned k = 0; k < std::size(restart_program); ++k) {
                ASSERT_TRUE(cluster.hart(0).mem_write(RESTART_PC + 4 * k, 4,
                                                      restart_program[k]));
            }
            const auto q = tlm::tlm_global_quantum::instance().get();
            sc_core::sc_event triggered;
            const auto run = [&](uint32_t reset_ctrl_on_trigger, bool release) {
                ctrl.write32(RESET_CTRL, 0x100u);
                ctrl.write64(0, RESET_PC_A);
                bus_mmio.seed(TOKEN, 0, 8);
                bus_mmio.added_delay = q / 4;
                bus_mmio.on_write = [&, reset_ctrl_on_trigger](uint64_t addr) {
                    if (addr == TRIGGER) {
                        ctrl.write64(0, RESTART_PC);
                        ctrl.write32(RESET_CTRL, reset_ctrl_on_trigger);
                        triggered.notify();
                    }
                };
                wait(q - sc_core::sc_time_stamp() % q);
                ctrl.write32(RESET_CTRL, 0x101u);
                wait(sc_core::sc_time(1, sc_core::SC_MS), triggered);
                if (release) {
                    wait(q / 8);
                    ctrl.write32(RESET_CTRL, 0x101u);
                }
                wait(sc_core::sc_time(1, sc_core::SC_MS));
                EXPECT_EQ(bus_mmio.read_le(TOKEN, 8), 0x80000000ULL);
                EXPECT_EQ(cluster.hart(0).get_pc(), RESTART_PC + 12);
                bus_mmio.on_write = nullptr;
            };
            run(0x100u, /*release*/ true);   // level hold, released by the testbench
            run(0x111u, /*release*/ false);  // pulse on core 0

            ctrl.write32(RESET_CTRL, 0x100u);
            bus_mmio.added_delay = sc_core::SC_ZERO_TIME;
            for (unsigned i = 0; i < NHARTS; ++i) {
                ctrl.write64(8 * i, RESET_PC);
            }
            ctrl.write32(RESET_CTRL, 0x10Fu);
            wait(sc_core::sc_time(1, sc_core::SC_MS));

            pass("core reset that changes during the hart's quantum sync");
        }

        // --- NMI wake (coverage) -------------------------------------------------
        {
            cluster.inject_nmi(0, 0x5u);
            wait(sc_core::sc_time(2, sc_core::SC_MS));
            EXPECT_FALSE(cluster.hart(0).is_wfi());

            pass("NMI wake");
        }

        // --- branch coverage: ctrl lengths, fast-mem edge, batch step ---------
        {
            ctrl.write32(0x020, 0x0u);
            wait(sc_core::sc_time(10, sc_core::SC_MS));

            uint8_t byte_buf[2] = {0xAB, 0xCD};
            ctrl.write_bytes(0x080, 1, byte_buf);
            EXPECT_EQ(ctrl.read32(0x080), 0xABu);
            ctrl.write_bytes(0x080, 2, byte_buf);
            EXPECT_EQ(ctrl.read32(0x080), 0xCDABu);
            ctrl.write32(0x080, 0x12345678u);

            uint8_t rv_buf[8] = {};
            ctrl.read_bytes(0x000, 8, rv_buf);
            EXPECT_EQ(ctrl.read64(0x000), cluster.reset_vector_n(0));

            uint8_t wide32[5] = {1, 2, 3, 4, 5};
            uint8_t wide32_read[5] = {};
            ctrl.read_bytes(0x080, 5, wide32_read);
            uint8_t wide64[9] = {};
            ctrl.read_bytes(0x000, 9, wide64);
            ctrl.write_bytes(0x080, 5, wide32);
            EXPECT_EQ(ctrl.read32(0x080), 0x04030201u);
            const uint8_t rv_patch[9] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99};
            ctrl.write_bytes(0x000, 9, rv_patch);
            EXPECT_EQ(cluster.reset_vector_n(0), 0x8877665544332211ULL);

            auto& off_h = offset_mem_cluster.hart(0);
            off_h.reset();
            smc_test::smc_master off_m(off_h);
            EXPECT_EQ(off_m.read32(0x500), 0u);
            ASSERT_TRUE(off_m.write32(0x1000, 0xCAFEBABEu));
            EXPECT_EQ(off_m.read32(0x1000), 0xCAFEBABEu);

            auto& h = cluster.hart(0);
            h.reset();
            smc_test::smc_master m(h);
            ASSERT_TRUE(m.write64(0xFFF8, 0x0123456789ABCDEFULL));
            EXPECT_EQ(m.read64(0xFFF8), 0x0123456789ABCDEFULL);
            EXPECT_EQ(m.read64(0xFFF9), 0ULL);
            ASSERT_TRUE(m.write64(0xFFF9, 0xAABBCCDDEEFF0011ULL));
            EXPECT_EQ(m.read64(0xFFF9), 0ULL);

            qzero_ctrl.write32(0x020, 0x1u);
            wait(sc_core::sc_time(5, sc_core::SC_MS));

            ctrl.write32(0x020, 0x1u);
            pass("ctrl access widths, fast-mem edge, and batch step branches");
        }

        // --- memory-safety: size cap, wrap-safe window, null data_ptr ----------
        {
            uint64_t d = 0;
            EXPECT_FALSE(cluster.debug_mem_read(0, 0, d));
            EXPECT_FALSE(cluster.debug_mem_read(0, 16, d));
            EXPECT_FALSE(cluster.debug_mem_write(0, 16, 0));
            EXPECT_TRUE(cluster.debug_mem_write(0x100, 4, 0xAABBCCDDu));
            EXPECT_TRUE(cluster.debug_mem_read(0x100, 4, d));
            EXPECT_EQ(d, 0xAABBCCDDu);

            // Near UINT64_MAX: old `addr + size` wrap would treat this as
            // in-window and index mem_buf_ out of range.
            (void)cluster.debug_mem_read(0xFFFFFFFFFFFFFFF8ULL, 8, d);
            (void)cluster.debug_mem_write(0xFFFFFFFFFFFFFFF8ULL, 8, 0);

            tlm::tlm_generic_payload gp;
            sc_core::sc_time delay = sc_core::SC_ZERO_TIME;
            gp.set_command(tlm::TLM_READ_COMMAND);
            gp.set_address(0x080);
            gp.set_data_ptr(nullptr);
            gp.set_data_length(4);
            gp.set_streaming_width(4);
            gp.set_byte_enable_ptr(nullptr);
            gp.set_response_status(tlm::TLM_INCOMPLETE_RESPONSE);
            ctrl.socket->b_transport(gp, delay);
            EXPECT_EQ(gp.get_response_status(), tlm::TLM_GENERIC_ERROR_RESPONSE);

            pass("MEM_CALLBACKS size/wrap guards and null ctrl data_ptr");
        }

        // --- stage-2 WDT + BEU NMI + remaining ctrl offsets -----------------
        {
            ctrl.write32(0x028, 0x11u);
            EXPECT_EQ(ctrl.read32(0x028), 0x11u);
            ctrl.write64(0x030, 0x22u);
            EXPECT_EQ(ctrl.read64(0x030), 0x22u);
            ctrl.write64(0x040, 0x33u);
            EXPECT_EQ(ctrl.read64(0x040), 0x33u);
            EXPECT_EQ(ctrl.read32(0x060), 0u);  // TEST_CTRL is RO

            ctrl.write32(0x050, 4u);
            EXPECT_EQ(ctrl.read32(0x050), 4u);
            EXPECT_EQ(ctrl.read32(0x058), 0u);
            ctrl.write32(0x058, 0x1u);  // pulse reload on hart 0
            EXPECT_EQ(ctrl.read32(0x058), 0u);

            cluster_wdt_sticky[0].write(true);
            wait(sc_core::sc_time(1, sc_core::SC_NS));
            EXPECT_TRUE(cluster.dbg_wdt_first_timeout());

            cluster.dbg_wdt_stage2_tick(0);
            cluster.dbg_wdt_stage2_tick(8);
            EXPECT_TRUE(cluster.dbg_wdt_second_timeout());
            EXPECT_EQ(cluster.dbg_wdt_stage2_count(0), 0u);
            EXPECT_EQ(cluster.dbg_wdt_stage2_count(99), 0u);

            wait(sc_core::sc_time(50, sc_core::SC_NS));  // auto-tick reset path
            cluster_wdt_sticky[0].write(false);
            wait(sc_core::sc_time(1, sc_core::SC_NS));

            sig_nmi[0].write(true);
            wait(sc_core::sc_time(1, sc_core::SC_NS));
            sig_nmi[0].write(false);
            wait(sc_core::sc_time(1, sc_core::SC_NS));

            const smc::smc_cpu_cluster& cref = cluster;
            EXPECT_EQ(cref.hart(0).get_pc(), cluster.hart(0).get_pc());

            // Remaining ctrl windows: WB_PC, mutex, sema, dummy ROM, RAZ/WI.
            (void)ctrl.read64(0x100);
            EXPECT_EQ(ctrl.last_response(), tlm::TLM_OK_RESPONSE);
            EXPECT_EQ(ctrl.read64(0x240), 1u);  // mutex available at reset
            EXPECT_EQ(ctrl.read64(0x240), 0u);  // consumed
            ctrl.write64(0x240, 1u);            // return the mutex
            EXPECT_EQ(ctrl.read64(0x240), 1u);
            EXPECT_EQ(ctrl.read32(0x260), 0u);
            ctrl.write32(0x260, 3u);
            EXPECT_EQ(ctrl.read32(0x260), 3u);
            ctrl.write64(0x280, 0xA5A5A5A5u);
            EXPECT_EQ(ctrl.read64(0x280), 0xA5A5A5A5u);
            ctrl.write64(0x2A0, 0x5A5A5A5Au);
            EXPECT_EQ(ctrl.read64(0x2A0), 0x5A5A5A5Au);
            EXPECT_EQ(ctrl.read32(0x300), 0u);  // unmapped RAZ
            ctrl.write32(0x300, 0xFFu);         // unmapped WI

            cluster_rst_primary_n.write(false);
            wait(sc_core::sc_time(20, sc_core::SC_NS));
            cluster_rst_primary_n.write(true);
            wait(sc_core::sc_time(10, sc_core::SC_NS));

            pass("stage-2 WDT, BEU NMI, and remaining ctrl offsets");
        }

        // --- virt console on ctrl SCRATCH[2] --------------------------------
        {
            constexpr uint64_t kScratch2 = 0x090;
            auto pack_ascii = [](char a, char b = '\0', char c = '\0') -> uint32_t {
                return (uint32_t(uint8_t(c)) << 24) | (uint32_t(uint8_t(b)) << 16) |
                       (uint32_t(uint8_t(a)) << 8);
            };
            auto pack_hex16 = [](uint16_t v) -> uint32_t { return (uint32_t(v) << 8) | 0x2u; };
            auto pack_dec24 = [](uint32_t v) -> uint32_t { return ((v & 0xFFFFFFu) << 8) | 0x4u; };

            auto broker = cci::cci_get_broker();
            auto vcon = broker.get_param_handle("tb.cluster.vconsole_enable");
            EXPECT_TRUE(vcon.is_valid());

            {
                std::ostringstream cap;
                auto* old = std::cout.rdbuf(cap.rdbuf());
                ctrl.write32(kScratch2, pack_ascii('H', 'i', '\n'));
                EXPECT_EQ(ctrl.read32(kScratch2), pack_ascii('H', 'i', '\n'));
                std::cout.rdbuf(old);
                EXPECT_TRUE(cap.str().find("[SMC_VCONSOLE] Hi") != std::string::npos);
            }

            {
                std::ostringstream cap;
                auto* old = std::cout.rdbuf(cap.rdbuf());
                (void)ctrl.read32(kScratch2);
                std::cout.rdbuf(old);
                EXPECT_TRUE(cap.str().find("[SMC_VCONSOLE]") == std::string::npos);
            }

            {
                std::ostringstream cap;
                auto* old = std::cout.rdbuf(cap.rdbuf());
                ctrl.write32(kScratch2, pack_hex16(0xABCD));
                ctrl.write32(kScratch2, pack_ascii('\n'));
                ctrl.write32(kScratch2, pack_dec24(123));
                ctrl.write32(kScratch2, pack_ascii('\n'));
                std::cout.rdbuf(old);
                EXPECT_TRUE(cap.str().find("[SMC_VCONSOLE] abcd") != std::string::npos);
                EXPECT_TRUE(cap.str().find("[SMC_VCONSOLE] 123") != std::string::npos);
            }

            {
                vcon.set_cci_value(cci::cci_value(false));
                std::ostringstream cap;
                auto* old = std::cout.rdbuf(cap.rdbuf());
                ctrl.write32(kScratch2, pack_ascii('X', 'Y', '\n'));
                std::cout.rdbuf(old);
                vcon.set_cci_value(cci::cci_value(true));
                EXPECT_TRUE(cap.str().find("[SMC_VCONSOLE]") == std::string::npos);
            }

            // Unterminated line so end_of_simulation()/dtor flush() is covered.
            ctrl.write32(kScratch2, pack_ascii('Z'));

            pass("virt console on ctrl SCRATCH[2]");
        }

        // --- test knobs on the SMC scratch registers -------------------------
        {
            // Off by default: the plain cluster stores what it is given.
            ctrl.write32(kScratch9, 0x5u);
            EXPECT_EQ(ctrl.read32(kScratch9), 0x5u);
            EXPECT_EQ(ctrl.read32(kScratch8), 0u);
            ctrl.write32(kScratch3, kParkRequest);
            EXPECT_EQ(ctrl.read32(kScratch3), kParkRequest);
            ctrl.write32(kScratch3, 0u);
            ctrl.write32(kScratch9, 0u);

            // A scratch register is 32 bits in an 8-byte slot: its upper word reads 0 and
            // a write there leaves the register alone.
            ctrl.write32(kScratch13, 0x6400u);
            EXPECT_EQ(ctrl.read32(kScratch13 + 4), 0u);
            ctrl.write32(kScratch13 + 4, 0xFFFFFFFFu);
            EXPECT_EQ(ctrl.read32(kScratch13), 0x6400u);
            EXPECT_EQ(ctrl.read32(kScratch13 + 4), 0u);
            ctrl.write32(kScratch13, 0u);
            pass("scratch upper words read 0 and ignore writes");

            // inject_manifest_offset: nothing until SRAM_INIT and BUFFER_READY
            // are both set, then scratch 8 and MANIFEST_READY once.
            auto& m = manifest_rig.ctrl;
            m.write32(kScratch9, 0x1u);
            EXPECT_EQ(m.read32(kScratch8), 0u);
            EXPECT_EQ(m.read32(kScratch9), 0x1u);
            m.write32(kScratch9, 0x5u);
            EXPECT_EQ(m.read32(kScratch8), kManifestOffset);
            EXPECT_EQ(m.read32(kScratch9), 0x7u);
            EXPECT_EQ(m.read32(kScratch3), 0u);
            m.write32(kScratch8, 0xAAAAu);
            m.write32(kScratch9, 0x5u);
            EXPECT_EQ(m.read32(kScratch8), 0xAAAAu);
            EXPECT_EQ(m.read32(kScratch9), 0x5u);
            pass("inject_manifest_offset fires once, after both bits are set");

            // BUFFER_READY before SRAM_INIT, and the park request with it.
            auto& p = park_manifest_rig.ctrl;
            p.write32(kScratch9, 0x4u);
            EXPECT_EQ(p.read32(kScratch8), 0u);
            EXPECT_EQ(p.read32(kScratch3), 0u);
            p.write32(kScratch9, 0x5u);
            EXPECT_EQ(p.read32(kScratch8), kManifestOffset);
            EXPECT_EQ(p.read32(kScratch9), 0x7u);
            EXPECT_EQ(p.read32(kScratch3), kParkRequest);
            pass("inject_park_with_manifest writes the park request with the manifest");

            // drop_park_request discards writes to scratch 3 only;
            // inject_smc_zone replaces what is written to scratch 13 and 14.
            auto& f = fault_rig.ctrl;
            f.write32(kScratch3, kParkRequest);
            EXPECT_EQ(f.read32(kScratch3), 0u);
            f.write32(kScratch8, 0x1234u);
            EXPECT_EQ(f.read32(kScratch8), 0x1234u);
            f.write32(kScratch13, 0x66400u);
            f.write32(kScratch14, 0xF4C00u);
            EXPECT_EQ(f.read32(kScratch13), 0x1000u);
            EXPECT_EQ(f.read32(kScratch14), 0x20000u);
            f.write32(kScratch9, 0x5u);
            EXPECT_EQ(f.read32(kScratch8), 0x1234u);
            pass("drop_park_request and inject_smc_zone");

            uint32_t start = 0, size = 0;
            EXPECT_TRUE(smc::smc_cpu_cluster::parse_smc_zone("0x1000,0x20000", start, size));
            EXPECT_EQ(start, 0x1000u);
            EXPECT_EQ(size, 0x20000u);
            EXPECT_TRUE(smc::smc_cpu_cluster::parse_smc_zone("4096, 8192", start, size));
            EXPECT_EQ(start, 4096u);
            EXPECT_EQ(size, 8192u);
            for (const char* bad : {"", "0x1000", "0x1000,", ",0x10", "a,b", "1,2,3",
                                    "0x1000,0x100000000"}) {
                EXPECT_TRUE(!smc::smc_cpu_cluster::parse_smc_zone(bad, start, size));
            }
            pass("inject_smc_zone value parsing");
        }

        wd.cancel();
        if (g_failures == 0) {
            std::cout << "\nALL TESTS PASSED\n";
        } else {
            std::cout << '\n' << g_failures << " FAILURE(S)\n";
        }
        sc_core::sc_stop();
    }
};

int sc_main(int, char**)
{
    {
        WdRiscv::System<uint64_t> sys(1u, 1u, 1u, 1ull << 20, size_t(4096));
        if (sys.hartCount() != 1u) {
            std::cerr << "FAIL smoke: hartCount\n";
            return 1;
        }
        if (!sys.ithHart(0)) {
            std::cerr << "FAIL smoke: ithHart\n";
            return 1;
        }
        std::cout << "  [PASS] smoke: Whisper System constructs\n";
    }

    static cci_utils::consuming_broker cci_global_broker("GlobalBroker");

    cci::cci_register_broker(cci_global_broker);

    cluster_tb_top top("tb");
    sc_core::sc_start();
    return g_failures == 0 ? 0 : 1;
}

