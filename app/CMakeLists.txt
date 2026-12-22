# SPDX-FileCopyrightText: Copyright (c) 2026 okanon
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(gregario_hrm)

target_sources(app PRIVATE
	src/main.c
	src/system/safety.c
	src/system/power.c
	src/ui/buzzer.c
	src/relay/relay.c
	src/relay/relay_fwd.c
	src/relay/relay_up.c
	src/relay/downstream.c
	src/relay/upstream.c
	src/system/log_format.c
	src/ui/ui.c
	src/ui/button.c
	src/system/diag.c
	src/system/battery.c
	src/system/storage.c
	src/system/reset_log.c
)

# Reset history (src/system/reset_log.c): a crash mark is written in front of
# Zephyr's fatal error path, which stays unchanged. z_fatal_error() is
# wrapped rather than k_sys_fatal_error_handler(), because the call to the
# latter stays inside kernel/fatal.c, where --wrap does not apply.
zephyr_ld_options(-Wl,--wrap=z_fatal_error)
# The crash mark goes first in no-init RAM, below the bootloader's RAM.
zephyr_linker_sources(NOINIT src/system/reset_log.ld)

# Power on and power off melodies (CONFIG_APP_MELODY_FILE): relative to
# this directory or absolute. Melody files include "notes.h" from
# src/ui/melodies wherever they are.
cmake_path(ABSOLUTE_PATH CONFIG_APP_MELODY_FILE
	BASE_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} OUTPUT_VARIABLE app_melody_file)
if(NOT EXISTS ${app_melody_file})
	message(FATAL_ERROR "CONFIG_APP_MELODY_FILE not found: ${app_melody_file}")
endif()
target_compile_definitions(app PRIVATE APP_MELODY_FILE="${app_melody_file}")
# Headers are included by their path under src, for example
# "relay/relay.h".
target_include_directories(app PRIVATE src)
target_include_directories(app PRIVATE src/ui/melodies)
