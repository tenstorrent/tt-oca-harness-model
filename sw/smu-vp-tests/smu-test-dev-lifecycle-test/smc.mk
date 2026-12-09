# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
SRCS   = ../../smc-vp-tests/common/start.S ../smu-prod-lifecycle-test/smc_main.c ../../smc-vp-tests/common/printf.c
OBJS   = $(SRCS:.c=.o)
OBJS  := $(OBJS:.S=.o)
TARGET = smu_test_dev_lifecycle_smc
LDFLAGS += -T ../../smc-vp-tests/common/link.ld

include ../../smc-vp-tests/Makefile.common
