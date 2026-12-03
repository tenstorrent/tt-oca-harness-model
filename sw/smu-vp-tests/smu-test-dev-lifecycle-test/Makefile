# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
# SMU configuration test on sep_smu_test_dev_config.ini (see ../smu-prod-lifecycle-test/sep_main.c). sep.ini links to that
# configuration; run_smu_vp_tests.sh resolves the link so the configuration's relative
# paths stay relative to its own directory.

VP        ?= ../../../vp/build_smc/bin/smu-vp
SMC_INI   ?= ../../../vp/platform/smu/config/smc_smu_vp.ini
SEP_INI   ?= $(shell readlink -f sep.ini)
SIM_TIME_MS ?= 50

.PHONY: all smc sep sim clean

all: smc sep

smc:
	$(MAKE) -f smc.mk

sep:
	$(MAKE) -f sep.mk

sim: all
	$(VP) $(SMC_INI) smu_test_dev_lifecycle_smc $(SEP_INI) smu_test_dev_lifecycle_sep $(SIM_TIME_MS)

clean:
	$(MAKE) -f smc.mk clean
	$(MAKE) -f sep.mk clean
