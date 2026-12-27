cmake_minimum_required(VERSION 3.25)
project(acvd LANGUAGES C CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

add_compile_definitions(_WIN32_WINNT=0x0A00 WINVER=0x0A00 NOMINMAX UNICODE _UNICODE)

# The port's version (VERSION; the release's changelog names it), logged by the game.
file(STRINGS ${CMAKE_SOURCE_DIR}/VERSION ACVD_VERSION LIMIT_COUNT 1)
set(AC4_VERSION "${ACVD_VERSION}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/VERSION)
file(CONFIGURE OUTPUT ${CMAKE_BINARY_DIR}/version/acvd_version.h
     CONTENT "// Generated from VERSION by CMakeLists.txt.\n#pragma once\n#define ACVD_VERSION \"@ACVD_VERSION@\"\n#define AC4_VERSION \"@ACVD_VERSION@\"\n" @ONLY)
file(CONFIGURE OUTPUT ${CMAKE_BINARY_DIR}/version/ac4_version.h
     CONTENT "// Generated from VERSION by CMakeLists.txt.\n#pragma once\n#define ACVD_VERSION \"@ACVD_VERSION@\"\n#define AC4_VERSION \"@ACVD_VERSION@\"\n" @ONLY)
include_directories(${CMAKE_BINARY_DIR}/version)

# Developer diagnostics (control-file commands, profiler, memory search and watchpoints, traces,
# frame reports, A/B switches, test autopilot).
option(AC4_DEV "Build with developer diagnostics" OFF)
if(AC4_DEV)
  add_compile_definitions(AC4_DEV=1)
else()
  add_compile_definitions(AC4_DEV=0)
endif()

if(MINGW)
  add_link_options(-static -Wl,--no-insert-timestamp)
endif()
add_compile_options(-ffile-prefix-map=${CMAKE_SOURCE_DIR}=.)
# UTF-8 process code page for every executable (paths with any characters).
set(AC4_UTF8_RC ${CMAKE_SOURCE_DIR}/src/common/utf8.rc)

# ---- third party ----
file(GLOB ZLIB_SRC ${CMAKE_SOURCE_DIR}/third_party/zlib/*.c)
add_library(ac4_zlib STATIC ${ZLIB_SRC})
target_include_directories(ac4_zlib PUBLIC ${CMAKE_SOURCE_DIR}/third_party/zlib)
target_compile_options(ac4_zlib PRIVATE -w)
add_library(acvd_zlib ALIAS ac4_zlib)

# ---- common ----
add_library(ac4_common STATIC
  src/common/bytes.cpp
  src/common/cpu_check.cpp
  src/common/crypto.cpp
  src/common/known_inputs.cpp
  src/common/file.cpp
  src/common/ini.cpp
  src/common/privacy.cpp
  src/common/settings_file.cpp
  src/common/sfo.cpp)
target_include_directories(ac4_common PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(ac4_common PUBLIC ac4_zlib bcrypt)
target_compile_options(ac4_common PRIVATE -Wall -Wextra)
add_library(acvd_common ALIAS ac4_common)

# ---- PPU decoding (shared by recompiler and runtime) ----
add_library(ac4_ppu STATIC src/ppu/ppu_decode.cpp)
target_link_libraries(ac4_ppu PUBLIC ac4_common)
target_compile_options(ac4_ppu PRIVATE -Wall -Wextra)
add_library(acvd_ppu ALIAS ac4_ppu)

# ---- SPU ISA, chunk discovery (shared by the SPU recompiler and the runtime) ----
add_library(ac4_spu STATIC src/spu/spu_isa.cpp)
target_link_libraries(ac4_spu PUBLIC ac4_common)
target_compile_options(ac4_spu PRIVATE -Wall -Wextra)
add_library(acvd_spu ALIAS ac4_spu)

add_executable(acvd-spurecomp src/spurecomp/main.cpp ${AC4_UTF8_RC})
target_link_libraries(acvd-spurecomp PRIVATE ac4_spu)
target_compile_options(acvd-spurecomp PRIVATE -Wall -Wextra)
add_executable(ac4-spurecomp ALIAS acvd-spurecomp)

# ---- recompiler ----
add_executable(acvd-recomp
  src/recomp/main.cpp
  src/recomp/image.cpp
  src/recomp/analysis.cpp
  src/recomp/emit.cpp
  ${AC4_UTF8_RC})
target_link_libraries(acvd-recomp PRIVATE ac4_ppu)
target_compile_options(acvd-recomp PRIVATE -Wall -Wextra)
add_executable(ac4-recomp ALIAS acvd-recomp)

# ---- generated PPU code (game-derived, from local/gen/ppu; never distributed) ----
set(ACVD_GEN_DIR "${CMAKE_SOURCE_DIR}/local/gen/ppu" CACHE PATH "Directory with acvd-recomp output")
file(GLOB ACVD_GEN_SRC CONFIGURE_DEPENDS "${ACVD_GEN_DIR}/*.cpp")
set(AC4_CPU_FLAGS -march=haswell)  # AVX2 + FMA + BMI2 (x86-64-v3)

if(ACVD_GEN_SRC)
  add_library(acvd_ppu_gen STATIC ${ACVD_GEN_SRC})
  target_include_directories(acvd_ppu_gen PRIVATE ${CMAKE_SOURCE_DIR}/src)
  target_compile_options(acvd_ppu_gen PRIVATE -O2 ${AC4_CPU_FLAGS} -fno-strict-aliasing -w)
  add_library(ac4_ppu_gen ALIAS acvd_ppu_gen)

  file(GLOB ACVD_RT_SRC CONFIGURE_DEPENDS
    ${CMAKE_SOURCE_DIR}/src/runtime/*.cpp
    ${CMAKE_SOURCE_DIR}/src/runtime/hle/*.cpp
    ${CMAKE_SOURCE_DIR}/src/runtime/lv2/*.cpp
    ${CMAKE_SOURCE_DIR}/src/runtime/rsx/*.cpp
    ${CMAKE_SOURCE_DIR}/src/runtime/gpu/*.cpp
    ${CMAKE_SOURCE_DIR}/src/runtime/game/*.cpp
    ${CMAKE_SOURCE_DIR}/src/runtime/audio/*.cpp
    ${CMAKE_SOURCE_DIR}/src/runtime/media/*.cpp
    ${CMAKE_SOURCE_DIR}/src/runtime/spu/*.cpp
    ${CMAKE_SOURCE_DIR}/src/runtime/ui/*.cpp)
  # Recompiled SPU code (game-derived, from local/gen/spu; never distributed).
  set(ACVD_SPU_GEN_DIR "${CMAKE_SOURCE_DIR}/local/gen/spu" CACHE PATH "Directory with acvd-spurecomp output")
  file(GLOB ACVD_SPU_GEN_SRC CONFIGURE_DEPENDS "${ACVD_SPU_GEN_DIR}/*.cpp")
  if(NOT ACVD_SPU_GEN_SRC)
    set(ACVD_SPU_GEN_SRC ${CMAKE_SOURCE_DIR}/src/spu/spu_gen_empty.cpp)
  endif()
  add_library(acvd_spu_gen STATIC ${ACVD_SPU_GEN_SRC})
  target_include_directories(acvd_spu_gen PRIVATE ${CMAKE_SOURCE_DIR}/src)
  # -frounding-math: no constant folding of FA/FM under round-to-nearest (the SPU threads run with
  # MXCSR round-to-zero). From the upstream PR (WhoseverPainter, publish-60fps).
  target_compile_options(acvd_spu_gen PRIVATE -O2 ${AC4_CPU_FLAGS} -fno-strict-aliasing -frounding-math -w)
  add_library(ac4_spu_gen ALIAS acvd_spu_gen)

  add_executable(acvd ${ACVD_RT_SRC} ${AC4_UTF8_RC})
  # The game's icon (icon 1: the file's and the game window's, gpu/window.cpp): made from the
  # player's own PS3_GAME/ICON0.PNG, by the launcher's Set up (<data>/icon/game.ico, passed here) or
  # for development builds by tools/make_icon.ps1 (local/acvd.ico). Never in git or a release.
  set(ACVD_ICON "" CACHE FILEPATH "The game's icon (.ico) for acvd.exe; empty: local/acvd.ico when it exists")
  set(acvd_icon "${ACVD_ICON}")
  if(NOT acvd_icon AND EXISTS ${CMAKE_SOURCE_DIR}/local/acvd.ico)
    set(acvd_icon ${CMAKE_SOURCE_DIR}/local/acvd.ico)
  endif()
  if(acvd_icon AND EXISTS "${acvd_icon}")
    file(TO_CMAKE_PATH "${acvd_icon}" acvd_icon)
    file(WRITE ${CMAKE_BINARY_DIR}/game_icon.rc.new "1 ICON \"${acvd_icon}\"\n")
  else()
    file(WRITE ${CMAKE_BINARY_DIR}/game_icon.rc.new "// no game icon: Windows' default\n")
    set(acvd_icon "")
  endif()
  configure_file(${CMAKE_BINARY_DIR}/game_icon.rc.new ${CMAKE_BINARY_DIR}/game_icon.rc COPYONLY)  # rewritten only when it changes
  target_sources(acvd PRIVATE ${CMAKE_BINARY_DIR}/game_icon.rc)
  if(acvd_icon)
    set_source_files_properties(${CMAKE_BINARY_DIR}/game_icon.rc PROPERTIES OBJECT_DEPENDS "${acvd_icon}")
  endif()
  if(NOT AC4_DEV)  # players' builds open no console window (the run log holds every message)
    set_target_properties(acvd PROPERTIES WIN32_EXECUTABLE ON)
  endif()
  target_include_directories(acvd PRIVATE ${CMAKE_SOURCE_DIR}/src)
  target_compile_options(acvd PRIVATE ${AC4_CPU_FLAGS} -fno-strict-aliasing -Wall -Wextra -Wno-unused-parameter -g)
  # The CPU check runs before the game's code and must itself run on any x86-64 CPU (after the
  # target's -march=haswell on the command line, so this one wins).
  set_source_files_properties(${CMAKE_SOURCE_DIR}/src/runtime/cpu_gate.cpp PROPERTIES COMPILE_OPTIONS "-march=x86-64;-mtune=generic")
  # Whole-archive: the function table references everything anyway; keeps HLE registrars alive.
  target_link_libraries(acvd PRIVATE acvd_ppu_gen acvd_spu_gen ac4_spu ac4_ppu ac4_common d3d11 dxgi d3dcompiler d2d1 dwrite ole32 psapi
                        synchronization hid setupapi)
endif()

# ---- preparation tool ----
add_executable(acvd-prep
  src/prep/main.cpp
  src/prep/import.cpp
  src/prep/prx.cpp
  src/prep/sfo.cpp
  src/prep/spu_records.cpp
  src/prep/spu_jobs.cpp
  ${AC4_UTF8_RC})
target_link_libraries(acvd-prep PRIVATE ac4_spu ac4_common)
target_compile_options(acvd-prep PRIVATE -Wall -Wextra)
add_executable(ac4-prep ALIAS acvd-prep)

# ---- launcher (players' setup and start; no game data or game-derived code) ----
add_executable(acvd-launcher WIN32
  src/launcher/main.cpp
  src/launcher/theme.cpp
  src/launcher/setup.cpp
  src/launcher/inputs.cpp
  src/launcher/process.cpp
  src/launcher/rpcs3.cpp
  src/launcher/finder.cpp
  src/launcher/download.cpp
  src/launcher/source.cpp
  src/launcher/install.cpp
  src/launcher/icon.cpp
  src/launcher/launcher.rc)
# The launcher's file version (its properties): the numbers of VERSION, for its resource file only.
string(REGEX MATCH "^([0-9]+)\\.([0-9]+)\\.([0-9]+)" ac4_version_numbers "${AC4_VERSION}")
set(acvd_launcher_rc_defs "AC4_VERSION_MAJOR=${CMAKE_MATCH_1};AC4_VERSION_MINOR=${CMAKE_MATCH_2};AC4_VERSION_PATCH=${CMAKE_MATCH_3}")
if(EXISTS ${CMAKE_SOURCE_DIR}/local/acvd.ico)
  list(APPEND acvd_launcher_rc_defs ACVD_HAVE_ICON)
endif()
set_source_files_properties(src/launcher/launcher.rc PROPERTIES COMPILE_DEFINITIONS "${acvd_launcher_rc_defs}")
# A release launcher carries the port's sources (a zip of the exported tree, made by
# tools/release/export.py) and unpacks them into its install folder (src/launcher/source.h).
set(AC4_SOURCE_ZIP "" CACHE FILEPATH "Zip of the port's sources to embed in the launcher (releases)")
if(AC4_SOURCE_ZIP)
  file(TO_CMAKE_PATH "${AC4_SOURCE_ZIP}" ac4_source_zip)
  file(WRITE ${CMAKE_BINARY_DIR}/launcher_source.rc "2 RCDATA \"${ac4_source_zip}\"\n")
  target_sources(acvd-launcher PRIVATE ${CMAKE_BINARY_DIR}/launcher_source.rc)
  set_source_files_properties(${CMAKE_BINARY_DIR}/launcher_source.rc PROPERTIES OBJECT_DEPENDS "${ac4_source_zip}")
endif()
target_include_directories(acvd-launcher PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(acvd-launcher PRIVATE ac4_common comctl32 winhttp shell32 ole32 uuid advapi32 dwmapi uxtheme windowscodecs)
target_link_options(acvd-launcher PRIVATE -municode)
target_compile_options(acvd-launcher PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
set_target_properties(acvd-launcher PROPERTIES OUTPUT_NAME ACVD-Launcher)
# Tests only: AC4_LAUNCHER_HOME stands in for the user's profile (install.h). Never in a release.
option(ACVD_LAUNCHER_TEST_HOME "Launcher honours AC4_LAUNCHER_HOME (tests)" OFF)
if(ACVD_LAUNCHER_TEST_HOME)
  target_compile_definitions(acvd-launcher PRIVATE ACVD_LAUNCHER_TEST_HOME)
endif()
add_executable(ac4-launcher ALIAS acvd-launcher)
