# Copyright 2026 The ChromiumOS Authors
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(bypass_test)

# Emulate Maui v1.2 or v2.0 board Kconfig flags on native_sim.
if(TEST_V2P0)
	target_compile_definitions(app PRIVATE CONFIG_BOARD_MAUI_V2P0_IT82002=1)
else()
	target_compile_definitions(app PRIVATE CONFIG_BOARD_MAUI_V1P2_IT82002=1)
endif()

target_compile_definitions(app PRIVATE
	CONFIG_MAUI_H2H_FLASH=1
	CONFIG_MAUI_H2H_SPI_FREQUENCY=8000000
)
target_sources(app PRIVATE
	src/main.c
	../../../src/bypass.c
	../../../src/h2h.c
	../../../src/h2h_flash.c
)
target_include_directories(app PRIVATE ../../../src)
