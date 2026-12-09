# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
SRCS   = ../../sep-vp-tests/common/start.S ../smu-prod-lifecycle-test/sep_main.c expect.c ../../sep-vp-tests/common/printf.c
OBJS   = $(SRCS:.c=.o)
OBJS  := $(OBJS:.S=.o)
TARGET = smu_test_dev_lifecycle_sep
LDFLAGS += -T ../../sep-vp-tests/common/link.ld

include ../../sep-vp-tests/Makefile.common
