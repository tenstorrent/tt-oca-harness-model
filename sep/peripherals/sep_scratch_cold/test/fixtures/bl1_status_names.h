// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
// Firmware ID 0x02 name table for the testbench. 0x01 also names a ROM status, and the ROM's
// 0x03 is absent, so a lookup that falls through to the ROM table is visible.
#define FIXTURE_BL1_OVERRIDES_ROM 0x0001
#define FIXTURE_BL1_STARTED 0x0100
