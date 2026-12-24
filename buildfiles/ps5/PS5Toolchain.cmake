# CMake toolchain for the RPCS3 PS5 build (x86_64-sie-ps5, a jailbroken PS5 running homebrew).
#
# Used by tools/build-ps5.sh and tools/ps5/build-libcxx.sh; the environment variables below must be set, and
# are recorded in the cache so that re-runs of CMake see the same values.
#
#   PS5_PAYLOAD_SDK  the payload SDK (ps5-payload-dev v0.42 with Mihawk's PS5 platform layer)
#   PS5_LLVM_DIR     host clang/lld >= 19 (RPCS3 needs C++23; the build uses LLVM 22.1.8)
#   PS5_LIBCXX_DIR   libc++/libc++abi/libunwind built for the PS5 ("none" while building them)
#
# The PS5 kernel is FreeBSD-derived and the compiler target defines __FreeBSD__ 9, so the system name is FreeBSD,
# as in the SDK's own toolchain file: CMake's UNIX and BSD branches are the right ones, and RPCS3's
# RPCS3_PLATFORM_PS5 option selects the PS5 platform layer on top of them.

foreach(var PS5_PAYLOAD_SDK PS5_LLVM_DIR PS5_LIBCXX_DIR)
	if(NOT DEFINED ENV{${var}} OR "$ENV{${var}}" STREQUAL "")
		if(DEFINED ${var}_CACHED)
			set(ENV{${var}} "${${var}_CACHED}")
		else()
			message(FATAL_ERROR "PS5 toolchain: ${var} is not set")
		endif()
	endif()
	set(${var}_CACHED "$ENV{${var}}" CACHE INTERNAL "")
endforeach()

set(PS5 TRUE)
set(PROSPERO TRUE)
set(RPCS3_PLATFORM_PS5 ON CACHE BOOL "Build RPCS3 for the PS5" FORCE)

set(CMAKE_SYSTEM_NAME FreeBSD)
set(CMAKE_SYSTEM_VERSION 9)
set(CMAKE_SYSTEM_PROCESSOR x86_64)
set(CMAKE_CROSSCOMPILING TRUE)

set(_ps5_bin "${CMAKE_CURRENT_LIST_DIR}/bin")
set(CMAKE_C_COMPILER "${_ps5_bin}/ps5-clang")
set(CMAKE_CXX_COMPILER "${_ps5_bin}/ps5-clang++")
set(CMAKE_ASM_COMPILER "${_ps5_bin}/ps5-clang")
set(CMAKE_AR "$ENV{PS5_LLVM_DIR}/bin/llvm-ar" CACHE FILEPATH "" FORCE)
set(CMAKE_RANLIB "$ENV{PS5_LLVM_DIR}/bin/llvm-ranlib" CACHE FILEPATH "" FORCE)
set(CMAKE_NM "$ENV{PS5_LLVM_DIR}/bin/llvm-nm" CACHE FILEPATH "" FORCE)
set(CMAKE_OBJCOPY "$ENV{PS5_LLVM_DIR}/bin/llvm-objcopy" CACHE FILEPATH "" FORCE)
set(CMAKE_STRIP "$ENV{PS5_LLVM_DIR}/bin/llvm-strip" CACHE FILEPATH "" FORCE)
set(CMAKE_LINKER "$ENV{PS5_LLVM_DIR}/bin/ld.lld" CACHE FILEPATH "" FORCE)

# Never find host libraries or tools' target files: only the SDK's sysroot.
set(CMAKE_FIND_ROOT_PATH "$ENV{PS5_PAYLOAD_SDK}/target")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
set(PKG_CONFIG_EXECUTABLE "/bin/false" CACHE FILEPATH "No pkg-config for the PS5" FORCE)

# RPCS3 uses no C++20 modules; without this CMake runs clang-scan-deps on every C++20 source.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

# Titles are position-independent executables linked statically.
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Compiler checks link against the SDK's stub libraries through the driver (buildfiles/ps5/bin/prospero-lld),
# so a check for a function answers whether the console exports it.
set(CMAKE_TRY_COMPILE_PLATFORM_VARIABLES PS5_PAYLOAD_SDK_CACHED PS5_LLVM_DIR_CACHED PS5_LIBCXX_DIR_CACHED)
