cmake_minimum_required(VERSION 3.10)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  if(DEFINED ENV{VITASDK})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
  else()
    message(FATAL_ERROR "Please define VITASDK to point to your SDK path!")
  endif()
endif()

project(KaroshiVita C CXX)
include("${VITASDK}/share/vita.cmake" REQUIRED)

set(VITA_APP_NAME "Karoshi")
set(VITA_TITLEID  "KRSH00001")
set(VITA_VERSION  "01.00")

execute_process(COMMAND git describe --tags --abbrev=0 --match "v[0-9]*"
  WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
  OUTPUT_VARIABLE RELEASE_TAG
  OUTPUT_STRIP_TRAILING_WHITESPACE
  ERROR_QUIET
)
if(RELEASE_TAG MATCHES "^v([0-9])\\.([0-9])\\.([0-9])$")
  set(VITA_VERSION "0${CMAKE_MATCH_1}.${CMAKE_MATCH_2}${CMAKE_MATCH_3}")
elseif(RELEASE_TAG MATCHES "^v([0-9])\\.([0-9])$")
  set(VITA_VERSION "0${CMAKE_MATCH_1}.${CMAKE_MATCH_2}0")
endif()

# Omit NP_COMMUNICATION_ID from param.sfo (matches katana-vita so Vita3K and NoTrpDrm work cleanly)
set(VITA_MKSFOEX_FLAGS "-d ATTRIBUTE2=12")

set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -fno-optimize-sibling-calls -g -Wl,-q,--wrap,memcpy,--allow-multiple-definition,--wrap,memmove,--wrap,memset,--wrap,kuKernelCpuUnrestrictedMemcpy -Wno-format-overflow -D_GNU_SOURCE -DAPP_GAME_NAME=\\\"karoshi\\\" -Wall -O3 -mfloat-abi=softfp")
set(CMAKE_CXX_FLAGS "${CMAKE_C_FLAGS} -Wno-write-strings -std=c++11")

set(APP_SOURCES
  loader/audio_player.c
  loader/ctype_patch.c
  loader/dialog.c
  loader/gamepad.c
  loader/hooks.c
  loader/ioapi.c
  loader/karoshi_trophies.c
  loader/log_format.c
  loader/main.c
  loader/openal_patch.c
  loader/profiler.c
  loader/sbrk.c
  loader/screenshot.c
  loader/sha1.c
  loader/so_elf.c
  loader/so_util.c
  loader/stdio_mt.c
  loader/unzip.c
  loader/zip.c
)

# Strict warnings on our port-authored C files
set(PORT_SOURCES
  loader/audio_player.c
  loader/gamepad.c
  loader/hooks.c
  loader/karoshi_trophies.c
  loader/main.c
  loader/screenshot.c
  loader/so_elf.c
  loader/so_util.c
  loader/stdio_mt.c
)
set_property(SOURCE ${PORT_SOURCES} APPEND PROPERTY COMPILE_OPTIONS
  -Werror=implicit-function-declaration
  -Werror=return-type
  -Werror=incompatible-pointer-types
  -Werror=int-conversion
  -Werror=strict-aliasing
)

link_directories(
  ${CMAKE_CURRENT_SOURCE_DIR}/stubs
)

add_executable(Karoshi ${APP_SOURCES})

target_link_libraries(Karoshi
  -Wl,--whole-archive pthread -Wl,--no-whole-archive
  openal
  mpg123
  m
  z
  vitaGL
  stdc++
  vitashark
  SceShaccCgExt
  mathneon
  taihen_stub
  kubridge_stub
  SceAppMgr_stub
  SceAppUtil_stub
  SceAudio_stub
  SceAudioIn_stub
  SceCtrl_stub
  SceCommonDialog_stub
  SceDisplay_stub
  SceKernelDmacMgr_stub
  SceFios2_stub
  SceGxm_stub
  SceMotion_stub
  SceNet_stub
  SceRegistryMgr_stub
  SceShaccCg_stub
  SceSysmodule_stub
  ScePower_stub
  SceTouch_stub
  SceVshBridge_stub
  SceNpTrophy_stub_weak
  SceNpManager_stub_weak
)

# Generated build inputs (passed by build.py, with sensible defaults under build/)
set(LIVEAREA_DIR "${CMAKE_SOURCE_DIR}/../build/livearea" CACHE PATH "Generated LiveArea directory")
set(TROPHY_DIR "${CMAKE_SOURCE_DIR}/../build/trophies" CACHE PATH "Generated trophy directory")
set(GAME_APK_PATH "" CACHE FILEPATH "Optional game.apk to embed as app0:game.apk inside the VPK")

foreach(lfile icon0.png livearea/contents/bg0.png livearea/contents/startup.png livearea/contents/template.xml)
  if(NOT EXISTS "${LIVEAREA_DIR}/${lfile}")
    message(FATAL_ERROR "LiveArea file missing: ${LIVEAREA_DIR}/${lfile} (run scripts/make_livearea.py or build.py)")
  endif()
endforeach()

foreach(tfile TROPHY.TRP trophies.tsv)
  if(NOT EXISTS "${TROPHY_DIR}/${tfile}")
    message(FATAL_ERROR "Trophy file missing: ${TROPHY_DIR}/${tfile} (run scripts/make_trophies.py or build.py)")
  endif()
endforeach()

set(VPK_FILES
  ${LIVEAREA_DIR}/icon0.png sce_sys/icon0.png
  ${LIVEAREA_DIR}/livearea/contents/bg0.png sce_sys/livearea/contents/bg0.png
  ${LIVEAREA_DIR}/livearea/contents/startup.png sce_sys/livearea/contents/startup.png
  ${LIVEAREA_DIR}/livearea/contents/template.xml sce_sys/livearea/contents/template.xml
  ${TROPHY_DIR}/TROPHY.TRP sce_sys/trophy/KRSH00001_00/TROPHY.TRP
  ${TROPHY_DIR}/trophies.tsv trophies.tsv
)

if(GAME_APK_PATH AND EXISTS "${GAME_APK_PATH}")
  message(STATUS "Bundling game.apk into VPK from ${GAME_APK_PATH}")
  list(APPEND VPK_FILES "${GAME_APK_PATH}" "game.apk")
endif()

vita_create_self(eboot.bin Karoshi UNSAFE)
vita_create_vpk(Karoshi.vpk ${VITA_TITLEID} eboot.bin
  VERSION ${VITA_VERSION}
  NAME ${VITA_APP_NAME}
  FILE ${VPK_FILES}
)
