# Cross-compile the port on Linux with the pinned llvm-mingw (Linux build of the same release
# data/toolchain.txt pins for Windows). tools/bootstrap.sh unpacks it into local/tools.
#   cmake -S . -B local/build/release -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/llvm-mingw-linux.cmake
# Override the location with the LLVM_MINGW environment variable (tools/build.sh inherits it).
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)

if(DEFINED ENV{LLVM_MINGW} AND NOT "$ENV{LLVM_MINGW}" STREQUAL "")
  set(LLVM_MINGW "$ENV{LLVM_MINGW}")
endif()
if(NOT LLVM_MINGW)
  set(LLVM_MINGW "${CMAKE_CURRENT_LIST_DIR}/../local/tools/llvm-mingw-20260908-ucrt-ubuntu-22.04-x86_64")
endif()
get_filename_component(LLVM_MINGW "${LLVM_MINGW}" ABSOLUTE)
set(LLVM_MINGW "${LLVM_MINGW}" CACHE PATH "llvm-mingw root" FORCE)
if(NOT EXISTS "${LLVM_MINGW}/bin/x86_64-w64-mingw32-clang++")
  message(FATAL_ERROR "llvm-mingw not found in ${LLVM_MINGW} (run tools/bootstrap.sh)")
endif()

set(CMAKE_C_COMPILER ${LLVM_MINGW}/bin/x86_64-w64-mingw32-clang)
set(CMAKE_CXX_COMPILER ${LLVM_MINGW}/bin/x86_64-w64-mingw32-clang++)
set(CMAKE_RC_COMPILER ${LLVM_MINGW}/bin/x86_64-w64-mingw32-windres)
set(CMAKE_AR ${LLVM_MINGW}/bin/llvm-ar)
set(CMAKE_RANLIB ${LLVM_MINGW}/bin/llvm-ranlib)
set(CMAKE_FIND_ROOT_PATH ${LLVM_MINGW}/x86_64-w64-mingw32)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
