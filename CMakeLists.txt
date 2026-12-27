# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(uac2_implicit_feedback)

include(${ZEPHYR_BASE}/samples/subsys/usb/common/common.cmake)
target_sources(app PRIVATE src/main.c)

if(CONFIG_SOC_COMPATIBLE_NRF5340_CPUAPP OR CONFIG_SOC_SERIES_NRF54H)
  target_sources(app PRIVATE src/feedback_nrf.c)
else()
  target_sources(app PRIVATE src/feedback_dummy.c)
endif()

set(DK_DRIVER "${ZEPHYR_BASE}/../nrf/applications/nrf_audio/src/drivers")
if(NOT EXISTS "${DK_DRIVER}/cs47l63_comm.c" OR NOT ZEPHYR_CIRRUS_LOGIC_MODULE_DIR)
  message(FATAL_ERROR "Use the complete Nordic NCS v3.4.3 installation with nrf_audio and cirrus-logic")
endif()
target_sources(app PRIVATE src/dk_codec.c "${DK_DRIVER}/cs47l63_comm.c")
target_include_directories(app PRIVATE "${DK_DRIVER}")
add_subdirectory("${ZEPHYR_CIRRUS_LOGIC_MODULE_DIR}" cirrus_logic_bin_dir)
target_sources(app PRIVATE src/dk_clock.c)
zephyr_link_libraries("-Wl,--wrap=nrfx_i2s_init")
