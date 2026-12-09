# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
# Platform test knobs: poke_on_status and warm_reset_on_status.

SRCS = ../common/start.S main.c ../common/printf.c
OBJS = $(SRCS:.c=.o)
OBJS := $(OBJS:.S=.o)
TARGET = sep-test-knobs-test
LDFLAGS += -T ../common/link.ld

include ../Makefile.common

# The knobs are platform settings, so this test runs from its own config derived from the
# shared one. COLD_SCRATCH[5] is 0x10802028.
TEST_INI := $(dir $(BASE_INI))accellera_config_test_knobs.ini
VP_FLAGS := $(TEST_INI)

$(TEST_INI): $(BASE_INI)
	cp $< $@
	echo 'och_sep_ss1.test.poke_on_status : "0x7E:0x0011,0x10802028,0xC0FFEE05"' >> $@
	echo 'och_sep_ss1.test.warm_reset_on_status : "0x7E:0x0022"' >> $@

sim: $(TEST_INI)

clean: rm-test-ini

.PHONY: rm-test-ini
rm-test-ini:
	rm -f $(TEST_INI)
