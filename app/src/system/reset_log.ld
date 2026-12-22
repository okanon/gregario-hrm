/*
 * Crash mark of reset_log.c, first in the no-init RAM section
 * (CONFIG_NOINIT_SNIPPET_FIRST), so that it lies below the RAM of the UF2
 * bootloader. The Adafruit and Meshtastic UF2 bootloaders use RAM from
 * 0x20007F7C (double reset magic, then their own no-init, data, bss and
 * stack from 0x20008000); RAM below it is kept on a soft reset.
 * Sources: linker/nrf52840.ld of adafruit/Adafruit_nRF52_Bootloader and
 * meshtastic/nRF52_Bootloader.
 *
 * SPDX-FileCopyrightText: Copyright (c) 2026 okanon
 * SPDX-License-Identifier: Apache-2.0
 */

KEEP(*(.reset_log_noinit))
ASSERT(. <= 0x20007F7C, "reset_log crash mark overlaps the UF2 bootloader RAM");
