# SPDX-FileCopyrightText: Copyright (c) 2026 okanon
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(gregario_hrm)

target_sources(app PRIVATE
	src/main.c
	src/safety.c
	src/power.c
	src/buzzer.c
	src/relay.c
	src/downstream.c
	src/upstream.c
	src/log_format.c
	src/ui.c
	src/button.c
)
