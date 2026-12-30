# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})

project(audiodk_uac2)

# ----------------------------------------------------------
# USB common sample initialization
# ----------------------------------------------------------

include(
  ${ZEPHYR_BASE}/samples/subsys/usb/common/common.cmake
)

# ----------------------------------------------------------
# Application sources
# ----------------------------------------------------------

target_sources(app PRIVATE
  src/main.c
  src/power_manager.c
  src/adaptive_playback.c
  src/dk_codec.c
  src/dk_clock.c
  src/usb_volume.c
  src/headset_hid.c
  src/headset_controls.c
)

target_include_directories(app PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)

# ----------------------------------------------------------
# Audio feedback
# ----------------------------------------------------------

if(CONFIG_SOC_COMPATIBLE_NRF5340_CPUAPP OR
   CONFIG_SOC_SERIES_NRF54H)

  target_sources(app PRIVATE
    src/feedback_nrf.c
  )

else()

  target_sources(app PRIVATE
    src/feedback_dummy.c
  )

endif()

# ----------------------------------------------------------
# CS47L63 codec driver
# ----------------------------------------------------------

set(DK_DRIVER
  "${ZEPHYR_BASE}/../nrf/applications/nrf_audio/src/drivers"
)

if(NOT EXISTS "${DK_DRIVER}/cs47l63_comm.c"
   OR NOT ZEPHYR_CIRRUS_LOGIC_MODULE_DIR)

  message(FATAL_ERROR
    "Use the complete Nordic NCS v3.4.3 installation "
    "with nrf_audio and cirrus-logic"
  )

endif()

target_sources(app PRIVATE
  "${DK_DRIVER}/cs47l63_comm.c"
)

target_include_directories(app PRIVATE
  "${DK_DRIVER}"
)

add_subdirectory(
  "${ZEPHYR_CIRRUS_LOGIC_MODULE_DIR}"
  cirrus_logic_bin_dir
)

# ----------------------------------------------------------
# Local UAC2 driver replacement
# ----------------------------------------------------------

if(CONFIG_USBD_AUDIO2_CLASS)

  set(UAC2_TARGET
    subsys__usb__device_next
  )

  set(LOCAL_UAC2_DRIVER
    "${CMAKE_CURRENT_SOURCE_DIR}/drivers/usb/usbd_uac2.c"
  )

  set(LOCAL_UAC2_MACROS
    "${CMAKE_CURRENT_SOURCE_DIR}/drivers/usb/usbd_uac2_macros.h"
  )

  if(NOT TARGET ${UAC2_TARGET})

    message(FATAL_ERROR
      "Cannot find Zephyr USB Device Next target"
    )

  endif()

  if(NOT EXISTS "${LOCAL_UAC2_DRIVER}")

    message(FATAL_ERROR
      "Missing local UAC2 driver: ${LOCAL_UAC2_DRIVER}"
    )

  endif()

  if(NOT EXISTS "${LOCAL_UAC2_MACROS}")

    message(FATAL_ERROR
      "Missing local UAC2 macros: ${LOCAL_UAC2_MACROS}"
    )

  endif()

  # Read original USB library source list.

  get_target_property(
    USB_DEVICE_SOURCES
    ${UAC2_TARGET}
    SOURCES
  )

  set(USB_DEVICE_FILTERED_SOURCES "")

  set(UAC2_REMOVED_COUNT 0)

  # Remove only the original SDK UAC2 source.

  foreach(USB_SRC IN LISTS USB_DEVICE_SOURCES)

    if(USB_SRC MATCHES "(^|/)class/usbd_uac2\\.c$")

      math(EXPR UAC2_REMOVED_COUNT
        "${UAC2_REMOVED_COUNT} + 1"
      )

      message(STATUS
        "Removing SDK UAC2 source: ${USB_SRC}"
      )

    else()

      list(APPEND
        USB_DEVICE_FILTERED_SOURCES
        "${USB_SRC}"
      )

    endif()

  endforeach()

  if(NOT UAC2_REMOVED_COUNT EQUAL 1)

    message(FATAL_ERROR
      "Expected exactly one SDK UAC2 source, "
      "found ${UAC2_REMOVED_COUNT}"
    )

  endif()

  # Keep all other original USB sources.

  set_property(
    TARGET ${UAC2_TARGET}
    PROPERTY SOURCES
    "${USB_DEVICE_FILTERED_SOURCES}"
  )

  # Compile local UAC2 implementation in the original target.

  target_sources(${UAC2_TARGET} PRIVATE
    "${LOCAL_UAC2_DRIVER}"
  )

  target_include_directories(${UAC2_TARGET} PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/drivers/usb"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
  )

  message(STATUS
    "AudioDK local UAC2 driver enabled"
  )

endif()

# ----------------------------------------------------------
# I2S clock wrapper
# ----------------------------------------------------------

zephyr_link_libraries(
  "-Wl,--wrap=nrfx_i2s_init"
)
