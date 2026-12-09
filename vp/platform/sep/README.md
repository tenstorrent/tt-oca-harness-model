# SEP virtual platform (`sep-vp`)

Platform wiring for `vp/platform/sep/`. The top module is still named
`och_sep_ss`; the sources are `sep_platform.hpp` and `src/sep_platform.cpp`.

```
main.cpp                  sc_main
sep_platform.hpp          och_sep_ss platform module
src/sep_platform.cpp      construction and wiring
inc/                      helpers (Args, adapters, xbar policy, stubs)
config/                   CCI / VeeR ISS runtime files
docs/                     abstractions and AXI notes
```

Build from `vp/` (SystemC 3.0.2, CCI 1.0.2, C++20 default):

```bash
cd vp
./configure_vp.sh
cmake --build build --target sep-vp -j
# binary: vp/build/bin/sep-vp
```

Firmware tests: `sw/sep-vp-tests/run_sep_vp_tests.sh`.

## Test knobs

Two CCI settings stand in for events that a firmware test cannot cause itself. Both are
off when empty, and each fires once: the first time a status word with the named
firmware ID and value is posted to `COLD_SCRATCH[1]`. Numbers use C notation.

| Setting | Value | Effect | Stands in for |
|---|---|---|---|
| `och_sep_ss1.test.poke_on_status` | `"<fw_id>:<value>,<addr>,<data>"` | One 32-bit bus write of `data` to `addr`, issued with the CPU's access rights before the posting store completes | An agent that corrupts memory or a register at a precise step |
| `och_sep_ss1.test.warm_reset_on_status` | `"<fw_id>:<value>"` | A SEP warm reset through the reset generation unit. The CPU and the warm-reset domain restart; the cold scratch bank keeps its contents | The SMC watchdog's `rst_wdt_n` |

A malformed value stops construction. `sw/sep-vp-tests/sep-test-knobs-test` is the
worked example.
Subsystem book: `sep/doc/index.adoc`.
