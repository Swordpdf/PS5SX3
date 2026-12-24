# RPCS3 for the PS5 (RPCS3_PLATFORM_PS5): the options the port fixes, and its build-wide definitions.
#
# Included from the top-level CMakeLists.txt when RPCS3_PLATFORM_PS5 is on, which buildfiles/ps5/PS5Toolchain.cmake
# does. Everything PS5-specific in the code sits behind the RPCS3_PLATFORM_PS5 definition; see PORTING_NOTES.md.

# RPCS3_PS5_HOST builds the same code for Linux x86-64 instead: the host harness (tools/ps5/host/README.md), which
# runs the PS5 frontend and core on a Linux machine with the console's few kernel calls emulated. It checks what
# does not depend on the console (booting programs, the frontend's flow) without one; it is not a PS5 title.
option(RPCS3_PS5_HOST "PS5 code built for Linux x86-64: the host harness (tools/ps5/host), not a title" OFF)

if(RPCS3_PS5_HOST)
	message(STATUS "RPCS3: building the PS5 code for Linux x86-64 (the host harness)")
	if(CMAKE_CROSSCOMPILING OR NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
		message(FATAL_ERROR "RPCS3_PS5_HOST is a Linux x86-64 build: no PS5 toolchain file")
	endif()
else()
	message(STATUS "RPCS3: building for the PS5 (x86_64-sie-ps5)")
	if(NOT CMAKE_CROSSCOMPILING)
		message(FATAL_ERROR "RPCS3_PLATFORM_PS5 needs the PS5 toolchain: -DCMAKE_TOOLCHAIN_FILE=buildfiles/ps5/PS5Toolchain.cmake")
	endif()
endif()

# What the PS5 build turns off: no host CPU tuning (the target's default CPU is the PS5's Zen 2), no LTO, no
# desktop audio, input, presence or tests, and every dependency from the source tree rather than the (absent)
# system.
foreach(option
		USE_NATIVE_INSTRUCTIONS USE_LTO USE_PRECOMPILED_HEADERS USE_SDL USE_FAUDIO USE_LIBEVDEV
		USE_DISCORD_RPC USE_GAMEMODE BUILD_RPCS3_TESTS RUN_RPCS3_TESTS HAS_MEMORY_BREAKPOINTS
		USE_SYSTEM_CUBEB USE_SYSTEM_CURL USE_SYSTEM_FAUDIO USE_SYSTEM_FFMPEG USE_SYSTEM_PROTOBUF
		USE_SYSTEM_GLSLANG USE_SYSTEM_HIDAPI USE_SYSTEM_LIBPNG USE_SYSTEM_LIBUSB USE_SYSTEM_MINIUPNPC
		USE_SYSTEM_MVK USE_SYSTEM_OPENAL USE_SYSTEM_OPENCV USE_SYSTEM_PUGIXML USE_SYSTEM_RTMIDI
		USE_SYSTEM_SDL USE_SYSTEM_VULKAN_MEMORY_ALLOCATOR USE_SYSTEM_WOLFSSL USE_SYSTEM_ZLIB USE_SYSTEM_ZSTD)
	set(${option} OFF CACHE BOOL "Off for the PS5 (buildfiles/cmake/PS5.cmake)" FORCE)
endforeach()

# Milestones (PORTING_STATUS.md): the Vulkan renderer and the LLVM recompilers come later.
option(RPCS3_PS5_VULKAN "PS5: build the Vulkan renderer (links RADV-PS5)" OFF)
# The host harness with the launcher's interface in it (tools/ps5/host/test-launcher.sh): the interface and its loop draw with the system's
# Vulkan loader (a software driver such as SwiftShader when the machine has no GPU) into offscreen images. The games it starts still run on
# the Null renderer: this is not RPCS3's Vulkan renderer, which the host harness does not have.
option(RPCS3_PS5_HOST_LAUNCHER "PS5 host harness: the launcher's interface on the system's Vulkan" OFF)
option(RPCS3_PS5_LLVM "PS5: build the LLVM PPU/SPU recompilers (needs LLVM cross-built for the PS5)" OFF)
set(USE_VULKAN ${RPCS3_PS5_VULKAN} CACHE BOOL "Vulkan renderer (RPCS3_PS5_VULKAN)" FORCE)
set(WITH_LLVM ${RPCS3_PS5_LLVM} CACHE BOOL "LLVM recompilers (RPCS3_PS5_LLVM)" FORCE)
if(RPCS3_PS5_LLVM)
	# LLVM 22.1.8 built by tools/ps5/build-llvm.sh, linked statically; never the submodule, never a system one. For
	# the PS5 it is cross-built; the host harness uses the same configuration built for Linux (build-llvm.sh --host):
	# both without dlopen(), so the JIT finds only the symbols the title registers (ps5_llvm_symbols.cpp).
	set(PS5_LLVM_PREFIX "$ENV{PS5_LLVM_PREFIX}" CACHE PATH "LLVM built by tools/ps5/build-llvm.sh")
	if(NOT EXISTS "${PS5_LLVM_PREFIX}/lib/cmake/llvm/LLVMConfig.cmake")
		message(FATAL_ERROR "PS5_LLVM_PREFIX ('${PS5_LLVM_PREFIX}') has no LLVM build: run tools/ps5/build-llvm.sh")
	endif()
	set(_ps5_llvm_version "no .ps5-llvm-version")
	if(EXISTS "${PS5_LLVM_PREFIX}/.ps5-llvm-version")
		file(STRINGS "${PS5_LLVM_PREFIX}/.ps5-llvm-version" _ps5_llvm_version LIMIT_COUNT 1)
	endif()
	if(RPCS3_PS5_HOST)
		set(_ps5_llvm_want "22.1.8 host")
	else()
		set(_ps5_llvm_want "22.1.8 ps5")
	endif()
	if(NOT _ps5_llvm_version STREQUAL _ps5_llvm_want)
		message(FATAL_ERROR "PS5_LLVM_PREFIX ('${PS5_LLVM_PREFIX}') holds '${_ps5_llvm_version}', not '${_ps5_llvm_want}' "
			"(tools/ps5/build-llvm.sh builds for the PS5, --host for the host harness)")
	endif()
	set(LLVM_DIR "${PS5_LLVM_PREFIX}/lib/cmake/llvm" CACHE PATH "LLVM's CMake package (PS5_LLVM_PREFIX)" FORCE)
	set(BUILD_LLVM OFF CACHE BOOL "LLVM from PS5_LLVM_PREFIX" FORCE)
	set(STATIC_LINK_LLVM ON CACHE BOOL "LLVM from PS5_LLVM_PREFIX, static" FORCE)
	set(LLVM_TARGETS_TO_BUILD "X86" CACHE STRING "LLVM from PS5_LLVM_PREFIX has X86 only" FORCE)
endif()

# The Vulkan renderer (RPCS3_PS5_VULKAN): there is no loader on the console, so the build needs two things and
# nothing of a Vulkan SDK. The headers are Khronos' Vulkan-Headers at the version RPCS3's BUILDING.md pins
# (tools/ps5/setup-toolchain.sh --only vulkan-headers; not Mesa's copy, which is newer than the code expects). The
# driver is RADV-PS5's archive from PS5_Vulkan (tools/build-radv.sh release there), linked into the title whole;
# the commands RPCS3 calls are defined by rpcs3/ps5/video (vk_loader.cpp and the generated vk_entry_points.cpp).
if(RPCS3_PS5_HOST_LAUNCHER AND NOT RPCS3_PS5_HOST)
	message(FATAL_ERROR "RPCS3_PS5_HOST_LAUNCHER is for the host harness (RPCS3_PS5_HOST)")
endif()

if(RPCS3_PS5_VULKAN OR RPCS3_PS5_HOST_LAUNCHER)
	set(PS5_VULKAN_HEADERS_DIR "$ENV{PS5_VULKAN_HEADERS_DIR}" CACHE PATH "Khronos Vulkan-Headers (tools/ps5/setup-toolchain.sh --only vulkan-headers)")
	if(NOT PS5_VULKAN_HEADERS_DIR)
		get_filename_component(PS5_VULKAN_HEADERS_DIR "${CMAKE_SOURCE_DIR}/../toolchain/vulkan-headers-1.4.341" ABSOLUTE)
		set(PS5_VULKAN_HEADERS_DIR "${PS5_VULKAN_HEADERS_DIR}" CACHE PATH "Khronos Vulkan-Headers" FORCE)
	endif()
	if(NOT EXISTS "${PS5_VULKAN_HEADERS_DIR}/include/vulkan/vulkan.h" OR NOT EXISTS "${PS5_VULKAN_HEADERS_DIR}/registry/vk.xml")
		message(FATAL_ERROR "PS5_VULKAN_HEADERS_DIR ('${PS5_VULKAN_HEADERS_DIR}') is not a Vulkan-Headers checkout: run tools/ps5/setup-toolchain.sh --only vulkan-headers")
	endif()
endif()

if(RPCS3_PS5_HOST_LAUNCHER)
	set(PS5_HOST_VULKAN_LOADER "/lib/x86_64-linux-gnu/libvulkan.so.1" CACHE FILEPATH "The system's Vulkan loader (the host harness's launcher)")
	if(NOT EXISTS "${PS5_HOST_VULKAN_LOADER}")
		message(FATAL_ERROR "PS5_HOST_VULKAN_LOADER ('${PS5_HOST_VULKAN_LOADER}') does not exist: install the system's Vulkan loader (libvulkan1)")
	endif()
endif()

if(RPCS3_PS5_VULKAN)
	set(PS5_RADV_ARCHIVE "$ENV{PS5_RADV_ARCHIVE}" CACHE FILEPATH "RADV-PS5's archive (libvulkan_radeon.ps5.a, from PS5_Vulkan's tools/build-radv.sh release)")
	if(NOT PS5_RADV_ARCHIVE AND NOT RPCS3_PS5_HOST)
		set(PS5_RADV_ARCHIVE "${PS5_VULKAN_DIR}/.deps/native/radv-release/lib/libvulkan_radeon.ps5.a" CACHE FILEPATH "RADV-PS5's archive" FORCE)
	endif()
	if(NOT RPCS3_PS5_HOST AND NOT EXISTS "${PS5_RADV_ARCHIVE}")
		# Compiling the renderer does not need the driver; the title link does.
		message(WARNING "PS5_RADV_ARCHIVE ('${PS5_RADV_ARCHIVE}') does not exist yet: the title cannot be linked until tools/build-radv.sh release has built it")
	endif()
endif()

# Networking (the NP code and its libraries are part of the core). Until m38 the PS5 frontend forced every network setting
# off while this was off (RPCS3_PS5_NETWORK_DISABLED). Since m38 (2026-10-02: RPCN works through libSceNet's resolver and
# the CPU's random generator) nothing reads that definition: RPCS3's own settings decide ("Net: Internet enabled:
# Connected", "PSN status: RPCN"; its defaults are disconnected). The option and the definition stay until a full
# rebuild can drop them (removing a definition from every compile line rebuilds the whole tree).
option(RPCS3_PS5_NETWORK "PS5: allow RPCS3's network features (RPCN, UPnP, Clans, internet)" OFF)

# FFmpeg: RPCS3's ffmpeg-core submodule has no PS5 libraries; tools/ps5/build-ffmpeg.sh builds them (--host: the
# harness's Linux ones).
set(PS5_FFMPEG_DIR "$ENV{PS5_FFMPEG_DIR}" CACHE PATH "FFmpeg built for the PS5 (tools/ps5/build-ffmpeg.sh)")
if(NOT EXISTS "${PS5_FFMPEG_DIR}/lib/libavcodec.a" OR NOT EXISTS "${PS5_FFMPEG_DIR}/include/libavcodec/avcodec.h")
	message(FATAL_ERROR "PS5_FFMPEG_DIR ('${PS5_FFMPEG_DIR}') has no FFmpeg build: run tools/ps5/build-ffmpeg.sh")
endif()

# PS5_Vulkan (Mihawk-99): the title link recipe (tools/radv-link.sh), the title layout (tooling/psbc, tooling/native)
# and the host tools that convert, sign and package a title (tooling/native) are used from its checkout as they
# are; nothing of it is copied into this tree. Later, RADV-PS5's archive for the Vulkan renderer comes from it too.
if(NOT RPCS3_PS5_HOST)
	set(PS5_VULKAN_DIR "$ENV{PS5_VULKAN_DIR}" CACHE PATH "Mihawk-99's PS5_Vulkan checkout")
	if(NOT PS5_VULKAN_DIR)
		get_filename_component(PS5_VULKAN_DIR "${CMAKE_SOURCE_DIR}/../PS5_Vulkan" ABSOLUTE)
		set(PS5_VULKAN_DIR "${PS5_VULKAN_DIR}" CACHE PATH "Mihawk-99's PS5_Vulkan checkout" FORCE)
	endif()
	if(NOT EXISTS "${PS5_VULKAN_DIR}/tools/radv-link.sh" OR NOT EXISTS "${PS5_VULKAN_DIR}/tooling/native/native_app_builder.cpp")
		message(FATAL_ERROR "PS5_VULKAN_DIR ('${PS5_VULKAN_DIR}') is not a PS5_Vulkan checkout: set PS5_VULKAN_DIR")
	endif()
endif()

add_compile_definitions(RPCS3_PLATFORM_PS5=1)
if(RPCS3_PS5_HOST)
	add_compile_definitions(RPCS3_PS5_HOST=1)
endif()
if(NOT RPCS3_PS5_NETWORK)
	add_compile_definitions(RPCS3_PS5_NETWORK_DISABLED=1)
endif()

# PS5SX3 TB19: code generation for the one CPU the title runs on. The x86_64-sie-ps5 target already compiles for it (clang's default CPU
# for the PS5 is znver2: AVX2, FMA, BMI2; no AVX-512), at -O3 (Release). It also keeps a frame pointer in every non-leaf function
# (-mframe-pointer=non-leaf), which costs RBP as a register and a push/pop in every call. Nothing walks frame pointers: the crash report
# and the hang watch use the unwind tables (still emitted: the target's default -funwind-tables) and scan the raw stack. Everything in the
# title, the third-party libraries too; C and C++ only (the assembler sources take no such option).
if(NOT RPCS3_PS5_HOST)
	add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:-fomit-frame-pointer>")
endif()
