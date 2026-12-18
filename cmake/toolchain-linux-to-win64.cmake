# Cross-compile the Windows build on Linux: clang/lld targeting x86_64-pc-windows-msvc, with the
# MSVC CRT/STL and Windows SDK unpacked by xwin (`xwin --accept-license splat --output <dir>`).
# Build-time Windows tools (the rexglue recompiler) run through Wine via binfmt_misc.
#
#   cmake -S . -B out/build/xwin-release -G Ninja \
#     -DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-linux-to-win64.cmake -DCMAKE_BUILD_TYPE=Release \
#     -DXWIN_DIR=/mnt/alpha/Dev/third-party/xwin/sdk

set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_VERSION 10.0)
set(CMAKE_SYSTEM_PROCESSOR AMD64)

if(NOT XWIN_DIR)
  set(XWIN_DIR "$ENV{XWIN_DIR}")
endif()
if(NOT XWIN_DIR)
  set(XWIN_DIR "/mnt/alpha/Dev/third-party/xwin/sdk")
endif()
set(XWIN_DIR "${XWIN_DIR}" CACHE PATH "xwin splat output (crt/ and sdk/)")
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES XWIN_DIR)

set(_triple x86_64-pc-windows-msvc)
set(CMAKE_C_COMPILER clang)
set(CMAKE_CXX_COMPILER clang++)
set(CMAKE_C_COMPILER_TARGET ${_triple})
set(CMAKE_CXX_COMPILER_TARGET ${_triple})
set(CMAKE_RC_COMPILER llvm-rc)
set(CMAKE_MT llvm-mt)
set(CMAKE_LINKER lld-link)
# GNU-style clang: CMake drives the archiver with ar arguments (qc), so llvm-ar, not llvm-lib.
set(CMAKE_AR llvm-ar)
set(CMAKE_RANLIB llvm-ranlib)

set(_inc
  "${XWIN_DIR}/crt/include"
  "${XWIN_DIR}/sdk/include/ucrt"
  "${XWIN_DIR}/sdk/include/um"
  "${XWIN_DIR}/sdk/include/shared"
  "${XWIN_DIR}/sdk/include/winrt")
set(_libs
  "${XWIN_DIR}/crt/lib/x86_64"
  "${XWIN_DIR}/sdk/lib/um/x86_64"
  "${XWIN_DIR}/sdk/lib/ucrt/x86_64")

set(_cflags " -march=x86-64-v2")
foreach(d IN LISTS _inc)
  # Same as clang-cl's /imsvc: searched after clang's own builtin headers (intrin.h etc.).
  string(APPEND _cflags " -Xclang -internal-isystem -Xclang \"${d}\"")
endforeach()
set(_rcflags "")
foreach(d IN LISTS _inc)
  string(APPEND _rcflags " -I \"${d}\"")
endforeach()
set(_ldflags " -fuse-ld=lld")
foreach(d IN LISTS _libs)
  string(APPEND _ldflags " -Wl,/libpath:\"${d}\"")
endforeach()

set(CMAKE_C_FLAGS_INIT "${_cflags}")
set(CMAKE_CXX_FLAGS_INIT "${_cflags}")
set(CMAKE_RC_FLAGS_INIT "${_rcflags}")
set(CMAKE_EXE_LINKER_FLAGS_INIT "${_ldflags}")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "${_ldflags}")
set(CMAKE_MODULE_LINKER_FLAGS_INIT "${_ldflags}")

# xwin ships only the release CRT (msvcrt.lib); try_compile defaults to Debug (msvcrtd.lib).
set(CMAKE_TRY_COMPILE_CONFIGURATION Release)

set(CMAKE_FIND_ROOT_PATH "${XWIN_DIR}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
