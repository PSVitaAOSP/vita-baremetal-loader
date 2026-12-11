cmake_minimum_required(VERSION 3.16)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  if(NOT DEFINED ENV{VITASDK})
    set(ENV{VITASDK} /usr/local/vitasdk)
  endif()
  set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
endif()

project(bmboot C)
include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)

set(LOADER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/..")
set(BAREMETAL_PAYLOAD "" CACHE FILEPATH "Bare-metal payload started by the loader")
if(NOT EXISTS "${BAREMETAL_PAYLOAD}")
  message(FATAL_ERROR "Set BAREMETAL_PAYLOAD to the bare-metal payload binary")
endif()
# Android mode: the loader hands the payload the extents of <dir>/emmc.img
# and <dir>/sdcard (android.c). Empty: plain payload.
set(BAREMETAL_ANDROID_DIR "" CACHE STRING "ux0 directory for the Android handoff, e.g. ux0:data/android")
# Optional results file: <dir>/results.bin of this many bytes, created before takeover. 0: none.
set(BAREMETAL_RESULTS_SIZE 0 CACHE STRING "bytes of <dir>/results.bin for a probe's results, 0 for none")
# Launched by path from host0: (no install): the loader and payload are copied from this host0
# directory into ux0:data/<title ID>/ first. Empty: they ship in the VPK under ux0:app.
set(BAREMETAL_HOST0_DIR "" CACHE STRING "host0 directory with the loader and payload.bin, e.g. host0:")
set(BAREMETAL_TITLE_ID "BMLD00001" CACHE STRING "title ID of the VPK")
set(BAREMETAL_APP_DIR "" CACHE STRING "loader and payload.bin directory, default ux0:app/<title ID>/; ur0:data/ for an eboot spawned before ux0: is mounted")
set(BAREMETAL_APP_NAME "Bare-metal Boot" CACHE STRING "name of the VPK")
if(BAREMETAL_RESULTS_SIZE AND NOT BAREMETAL_ANDROID_DIR)
  message(FATAL_ERROR "BAREMETAL_RESULTS_SIZE needs BAREMETAL_ANDROID_DIR")
endif()
# Ensure the kernel loader modules are built first.
if(NOT EXISTS "${LOADER_DIR}/baremetal-loader.skprx" OR NOT EXISTS "${LOADER_DIR}/baremetal-loader_363.skprx")
  message(FATAL_ERROR "Build the loader first: make -C ${LOADER_DIR} all")
endif()

file(SHA256 "${BAREMETAL_PAYLOAD}" PAYLOAD_SHA256)
file(SHA256 "${LOADER_DIR}/baremetal-loader.skprx" LOADER_SHA256)
file(SHA256 "${LOADER_DIR}/baremetal-loader_363.skprx" LOADER_363_SHA256)
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/build-provenance.txt"
  "payload=${BAREMETAL_PAYLOAD}\npayload_sha256=${PAYLOAD_SHA256}\n"
  "loader_sha256=${LOADER_SHA256}\nloader_363_sha256=${LOADER_363_SHA256}\n"
  "android_dir=${BAREMETAL_ANDROID_DIR}\nresults_size=${BAREMETAL_RESULTS_SIZE}\n"
  "title_id=${BAREMETAL_TITLE_ID}\nhost0_dir=${BAREMETAL_HOST0_DIR}\napp_dir=${BAREMETAL_APP_DIR}\n")

set(VITA_APP_NAME "${BAREMETAL_APP_NAME}")
set(VITA_TITLEID "${BAREMETAL_TITLE_ID}")
set(VITA_VERSION "01.00")

add_executable(bmboot src/main.c)
target_compile_definitions(bmboot PRIVATE TITLE_ID="${VITA_TITLEID}")
if(BAREMETAL_ANDROID_DIR)
  target_compile_definitions(bmboot PRIVATE ANDROID_DIR="${BAREMETAL_ANDROID_DIR}")
endif()
if(BAREMETAL_HOST0_DIR)
  target_compile_definitions(bmboot PRIVATE HOST0_DIR="${BAREMETAL_HOST0_DIR}")
endif()
if(BAREMETAL_APP_DIR)
  target_compile_definitions(bmboot PRIVATE APP_DIR="${BAREMETAL_APP_DIR}")
endif()
if(BAREMETAL_RESULTS_SIZE)
  target_compile_definitions(bmboot PRIVATE RESULTS_SIZE=${BAREMETAL_RESULTS_SIZE})
endif()
target_compile_options(bmboot PRIVATE -Wall -Wextra -Werror -O2 -std=gnu11)
target_link_libraries(bmboot SceLibKernel_stub SceKernelModulemgr_stub SceProcessmgr_stub
  SceIofilemgr_stub SceVshBridge_stub taihen_stub)

set(VITA_MAKE_FSELF_FLAGS "${VITA_MAKE_FSELF_FLAGS} -a 0x2808000000000000")
vita_create_self(eboot.bin bmboot UNSAFE)
vita_create_vpk(bmboot.vpk ${VITA_TITLEID} eboot.bin
  VERSION ${VITA_VERSION}
  NAME ${VITA_APP_NAME}
  FILE ${LOADER_DIR}/baremetal-loader.skprx baremetal-loader.skprx
  FILE ${LOADER_DIR}/baremetal-loader_363.skprx baremetal-loader_363.skprx
  FILE ${BAREMETAL_PAYLOAD} payload.bin
  FILE ${CMAKE_CURRENT_BINARY_DIR}/build-provenance.txt build-provenance.txt
  FILE ${CMAKE_CURRENT_SOURCE_DIR}/sce_sys/icon0.png sce_sys/icon0.png
  FILE ${CMAKE_CURRENT_SOURCE_DIR}/sce_sys/livearea/contents/template.xml sce_sys/livearea/contents/template.xml
  FILE ${CMAKE_CURRENT_SOURCE_DIR}/sce_sys/livearea/contents/bg.png sce_sys/livearea/contents/bg.png
  FILE ${CMAKE_CURRENT_SOURCE_DIR}/sce_sys/livearea/contents/startup.png sce_sys/livearea/contents/startup.png
)
