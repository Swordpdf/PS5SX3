# The PS5 title: RPCS3's core (rpcs3_emu) with the PS5 platform layer and frontend (see PORTING_NOTES.md).
#
# rpcs3_ps5_platform  the platform layer the core itself calls into (paths, logging, threads, and the libc
#                     functions a title cannot get from the console: iconv and a few more); linked into
#                     rpcs3_emu. The memory backend (memory/vm_ps5.cpp) implements util/vm.hpp and is compiled
#                     as part of rpcs3_emu, in place of util/vm_native.cpp; so is platform/ps5_emu_fixups.cpp.

add_library(rpcs3_ps5_platform STATIC
    filesystem/ps5_case_fallback.cpp
    filesystem/ps5_fsinfo.cpp
    filesystem/ps5_hdd0.cpp
    filesystem/ps5_paths.cpp
    filesystem/ps5_permissions.cpp
    filesystem/ps5_rootloc.cpp
    logging/ps5_log.cpp
    memory/ps5_direct_ledger.cpp
    memory/ps5_large_heap.cpp
    platform/ps5_fast_clock.cpp
    threading/ps5_thread.cpp
)
target_include_directories(rpcs3_ps5_platform PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_compile_features(rpcs3_ps5_platform PUBLIC cxx_std_23)

if(RPCS3_PS5_HOST)
    # The host harness (tools/ps5/host): glibc has iconv and the rest; the console's kernel calls are emulated
    # (tools/ps5/host/sce_host.cpp, and the memory ones of the memory backend's test). RPCS3's root is named in
    # rpcs3-root.txt in the harness's working folder.
    target_sources(rpcs3_ps5_platform PRIVATE
        ${CMAKE_SOURCE_DIR}/tools/ps5/host/sce_host.cpp
        ${CMAKE_SOURCE_DIR}/tools/ps5/tests/vm/sce_mock.cpp
        # The random bytes for wolfSSL's seed and for sys_ss (the CPU's RDSEED/RDRAND): the same code as the console's.
        platform/libc/ps5_entropy.cpp)
    target_compile_definitions(rpcs3_ps5_platform PRIVATE RPCS3_PS5_ROOT_OVERRIDE_FILE="rpcs3-root.txt")
else()
    # platform/libc: what the console's libc lacks (iconv, a few functions), and the title's own emulated TLS
    # (ps5_emutls.cpp: thread_locals must outlive the thread's other destructors); its headers (iconv.h) are found
    # as system headers by the core. m38 (RPCN): host name lookups through libSceNet's resolver (ps5_netdb.cpp) and the
    # CPU's random generator as wolfSSL's seed (ps5_entropy.cpp). m41: non-blocking sockets the way a title may make them
    # (ps5_socket.cpp: Sony's SO_NBIO socket option; fcntl and FIONBIO answer EACCES).
    target_sources(rpcs3_ps5_platform PRIVATE
        platform/libc/ps5_emutls.cpp
        platform/libc/ps5_entropy.cpp
        platform/libc/ps5_iconv.cpp
        platform/libc/ps5_libc_gaps.cpp
        platform/libc/ps5_netdb.cpp
        platform/libc/ps5_socket.cpp)
    target_include_directories(rpcs3_ps5_platform SYSTEM PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/platform/libc)
    # The title runtime (platform/runtime, MIT; the clean-licence build, 2026-12-04): what a title needs beside the console's libc and
    # libkernel, written for this port. heap/: malloc's memory, dlmalloc 2.8.6 (MIT-0, unchanged; ps5_dlmalloc.c is its build) in direct
    # memory (ps5_title_heap.cpp); the malloc family itself is memory/ps5_heap_front.cpp. threads/: every thread's stack in direct memory.
    # libc/: the libc functions a title cannot import, or that the console refuses in a title; the link binds the libc names to them
    # (platform/runtime/bindings.txt, read by tools/ps5/link-title.sh).
    target_sources(rpcs3_ps5_platform PRIVATE
        platform/runtime/heap/ps5_dlmalloc.c
        platform/runtime/heap/ps5_title_heap.cpp
        platform/runtime/threads/ps5_thread_stacks.cpp
        platform/runtime/libc/ps5rt_files.cpp
        platform/runtime/libc/ps5rt_locale.cpp
        platform/runtime/libc/ps5rt_memstream.cpp
        platform/runtime/libc/ps5rt_misc.cpp
        platform/runtime/libc/ps5rt_net.cpp)
    set_source_files_properties(platform/runtime/heap/ps5_dlmalloc.c PROPERTIES COMPILE_OPTIONS "-w")
endif()

# Also part of rpcs3_emu: the settings corrections Emu/System.cpp's fixup_settings() calls at every boot, the
# profiler's hooks (platform/ps5_sampler.cpp: lv2.cpp and sys_fs.cpp call them), and with the LLVM recompilers
# (RPCS3_PS5_LLVM) the functions LLVM's code may call by name, which Utilities/JITLLVM.cpp registers (no dlsym() on
# the console).
# The GPU profile's accounting (video/ps5_gpuprof.cpp) is part of the profiler's report in every build, and has no Vulkan in it; its
# Vulkan layer (video/ps5_gpuprof_vk.cpp) is added below with the renderer. The precise sleeps (platform/ps5_timing.cpp: lv2.cpp and
# cellAudio.cpp call them), the audio mixer's counters (audio/ps5_audio_mixer_stats.cpp: cellAudio.cpp calls them) and the SPU profile with the
# per-program float accuracy (platform/ps5_spu_prof.cpp: SPULLVMRecompiler.cpp calls it) are here too, the test modes' text for the
# performance overlay (platform/ps5_test_modes.cpp), and the decryption of a real PS3's protected save files (platform/ps5_savedata_pfd.cpp:
# cellSaveData.cpp calls it). m79: the session log (platform/ps5_sessionlog.cpp: RSXThread.cpp's flip and VKPresent.cpp call it).
# The patch database the title ships and the patches that are on by default, frame-rate patches and their settings included
# (platform/ps5_patch_defaults.cpp and ps5_patch_rows.cpp: Utilities/bin_patch.cpp calls them). m81: the cheats (platform/ps5_cheats.cpp,
# ps5_cheats_runtime.cpp: Emu/Cell/PPUModule.cpp calls them), the game's patches for the home menu (platform/ps5_patch_menu.cpp) and the
# home menu's Cheats and Game patches pages (video/ps5_cheats_page.cpp). PS5SX3 TB8: the in-game home menu as the PS3's XMB (video/ps5_xmb_menu.cpp,
# which Input/pad_thread.cpp opens; video/ps5_xmb_draw.cpp draws it with RPCS3's overlays), with the launcher's fonts (shelf/shelf_font_data.cpp: in
# every build now, Emu/RSX/Overlays/overlay_fonts.cpp takes them by name). The switches of a game's patches in patch_config.yml (platform/
# ps5_patch_switches.cpp: the home menu's Game patches page and the shelf's Patches page write them). PS5SX3 TB8: the PS3's system cache in
# memory (filesystem/ps5_memory_cache.cpp, a virtual device of Utilities/File.h's: Emu/Cell/Modules/cellSysCache.cpp keeps the games' caches in it).
# PS5SX3 TB9: the writer of a package install's files (filesystem/ps5_install_writer.cpp: Crypto/unpkg.cpp writes through it). PS5SX3 TB9: the
# checks of the PPU recompiler's object cache (platform/ps5_jit_cache.cpp: Utilities/JITLLVM.cpp reads and writes the cached objects through them,
# Emu/Cell/PPUThread.cpp removes the temporary files of unfinished writes; plain C++ and zlib, tested by tools/ps5/tests/test-jit-cache-ps5.sh).
# PS5SX3 TB12: the home menu's savestates that go on with the game, booted by the frontend (platform/ps5_savestate.cpp: video/ps5_xmb_menu.cpp
# asks, platform/ps5_main.cpp boots). PS5SX3 TB15: a PS3 disc played from the drive (filesystem/ps5_disc_play.cpp: the PS5SX3 Helper's disc read
# service as a disc image of a virtual device, which Loader/ISO.cpp reads; the launcher starts and ends it).
target_sources(rpcs3_emu PRIVATE memory/vm_ps5.cpp platform/ps5_emu_fixups.cpp platform/ps5_sampler.cpp platform/ps5_fsprobe.cpp video/ps5_gpuprof.cpp video/ps5_framedump.cpp
    platform/ps5_timing.cpp audio/ps5_audio_mixer_stats.cpp platform/ps5_spu_prof.cpp platform/ps5_test_modes.cpp platform/ps5_jitmap.cpp
    platform/ps5_savedata_pfd.cpp platform/ps5_frameprof.cpp video/ps5_rsx_fast.cpp platform/ps5_sessionlog.cpp video/ps5_watermark.cpp
    video/ps5_hud.cpp platform/ps5_patch_defaults.cpp platform/ps5_patch_rows.cpp platform/ps5_cheats.cpp platform/ps5_cheats_runtime.cpp
    platform/ps5_patch_menu.cpp platform/ps5_patch_switches.cpp video/ps5_cheats_page.cpp video/ps5_xmb_draw.cpp video/ps5_xmb_menu.cpp shelf/shelf_font_data.cpp
    filesystem/ps5_memory_cache.cpp filesystem/ps5_install_writer.cpp platform/ps5_jit_cache.cpp platform/ps5_savestate.cpp
    filesystem/ps5_disc_play.cpp)
# PS5SX3 friends (AI-assisted): what the launcher and a game share of the friends, the conversations' files and PS5SX3's own messages
# (platform/ps5_friends.cpp: Emu/NP/rpcn_client.cpp hands it every message that comes in, Emu/NP/np_handler.cpp asks it whether to say a game's title).
target_sources(rpcs3_emu PRIVATE platform/ps5_friends.cpp)
# PS5SX3: a savestate's capture that runs out of memory (platform/ps5_savestate.cpp, try_capture) is caught there: built with exceptions, and
# so without the precompiled header (made without them). The properties go where rpcs3_emu is made: TARGET_DIRECTORY.
set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/platform/ps5_savestate.cpp TARGET_DIRECTORY rpcs3_emu PROPERTIES
    COMPILE_FLAGS -fexceptions
    SKIP_PRECOMPILE_HEADERS ON)
# PS5SX3 TB16.4 (AI-assisted): toy portals. sys_usbd (Emu/Cell/lv2/sys_usbd.cpp) passes a real one through (input/ps5_usbd_portal.cpp; the console's
# USB access to it is input/ps5_usb_portal.cpp, in the title with the USB pad reader it shares libSceUsbd with), and the emulated Skylanders
# portal takes its figures from files (input/ps5_skylanders.cpp) through the in-game menu's Skylanders Portal page (video/ps5_skylanders_page.cpp).
target_sources(rpcs3_emu PRIVATE input/ps5_usbd_portal.cpp input/ps5_skylanders.cpp video/ps5_skylanders_page.cpp)
# PS5SX3 TB11: the picture path's input lag (video/ps5_latency.cpp: the swapchain's image count, the vblank on a 59.94 Hz display, the [GS]
# latency line; cellPad.cpp, RSXThread.cpp and the Vulkan renderer call it).
target_sources(rpcs3_emu PRIVATE video/ps5_latency.cpp)
# PS5SX3 TB18.1 (AI-assisted): the input guard (input/ps5_input_guard.cpp): cellPad.cpp holds the pad input of a game ps5.yml's "Input Guard Until
# DRM Check" lists back from its first pad read until its first DRM check, which sceNp.cpp reports (Tales of Xillia 1 and 2, upstream RPCS3 #12465).
target_sources(rpcs3_emu PRIVATE input/ps5_input_guard.cpp)
# PS5SX3 TB19.2 (AI-assisted): God of War: Ascension's PPU Trap debug log (platform/ps5_gowa_debug.cpp), on with flags/gowadebug only: PPUThread.cpp's
# ppu_trap, sys_fs.cpp, sys_tty.cpp, sys_rsx.cpp, cellGcmSys.cpp and the NV0039/NV3089 transfers call it.
target_sources(rpcs3_emu PRIVATE platform/ps5_gowa_debug.cpp)
# AI-assisted (God of War: Ascension's SPUs 4 and 5 idle while its job workload waits): the SPURS look and its "SPURS Fill" / "SPURS Ready Floor"
# switches (platform/ps5_spurs_tune.cpp; ps5_main.cpp polls it and reads the switches from a step's PS5 map).
target_sources(rpcs3_emu PRIVATE platform/ps5_spurs_tune.cpp)
if(RPCS3_PS5_HOST)
    # The host harness draws the in-game menu without a GPU, for run-tests.sh's pictures of it (video/ps5_xmb_shots.cpp).
    target_sources(rpcs3_emu PRIVATE video/ps5_xmb_shots.cpp)
endif()
# The HUD of every game (video/ps5_hud.cpp): the FPS and RES box forced on in the performance overlay. Always built, also with the watermark OFF.
# The testing build's watermark (video/ps5_watermark.cpp): "PS5SX3 TEST BUILD n" and the Discord link in the middle of every game.
# OFF builds without it (no overlay, no text in the binary). A release (ps5_testbuild.h: PS5SX3_RELEASE_NAMING 1) never has it, whatever this says.
option(RPCS3_PS5_TEST_WATERMARK "Show the testing build's watermark in every game (RPCS3-PS5)" ON)
if(NOT RPCS3_PS5_TEST_WATERMARK)
    target_compile_definitions(rpcs3_emu PUBLIC PS5SX3_NO_WATERMARK=1)
endif()
if(WITH_LLVM)
    # With them, the frontend's LLVM self-test (ps5_llvm_selftest.cpp). Both use LLVM's headers, so they are
    # compiled without RTTI, like Utilities/JITLLVM.cpp (LLVM is built without it).
    target_sources(rpcs3_emu PRIVATE platform/ps5_llvm_symbols.cpp platform/ps5_llvm_selftest.cpp)
    set_source_files_properties(platform/ps5_llvm_symbols.cpp platform/ps5_llvm_selftest.cpp PROPERTIES
        COMPILE_FLAGS -fno-rtti
        SKIP_PRECOMPILE_HEADERS ON)
endif()
target_link_libraries(rpcs3_emu PUBLIC rpcs3_ps5_platform)

# The Vulkan renderer (RPCS3_PS5_VULKAN). The console has no Vulkan loader, so the commands the core calls are defined
# here (video/vk_loader.cpp, and video/vk_entry_points.cpp, which tools/ps5/gen-vk-trampolines.py generates), and its
# window system is VideoOut, shown by RADV-PS5 as a VK_KHR_display display (video/ps5_display.cpp). The driver's own
# archive is added to the title's link below; the frame the renderer draws into is part of the title.
if(TARGET 3rdparty_vulkan)
    target_sources(rpcs3_emu PRIVATE video/vk_loader.cpp video/vk_entry_points.cpp video/ps5_display.cpp video/ps5_gpuprof_vk.cpp video/ps5_vkq.cpp
        video/ps5_framegen.cpp) # m73: frame generation (FSR3 frame interpolation, video/ps5_framegen.h)

    # (PS5SX3 clean-licence build, 2026-12-03: frame generation's MihawkGen (3rdparty/MihawkGen) and Lossless Scaling (video/lsfg) methods,
    # GPL-3.0-or-later, are not part of the title: FSR3 is the only method.)

    # The generated file must list the commands the sources name (ninja check-vk-entry-points).
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_FOUND)
        add_custom_target(check-vk-entry-points
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/ps5/gen-vk-trampolines.py
                --registry ${PS5_VULKAN_HEADERS_DIR}/registry/vk.xml --check
            COMMENT "Checking rpcs3/ps5/video/vk_entry_points.cpp against the sources"
            VERBATIM)
    endif()
endif()

# Optional native FSR4 SDK. This remains opt-in because the SDK is experimental,
# adds a sizeable static archive, and is GPL-3.0-or-later while RPCS3 is
# GPL-2.0-only. Builds that enable it are private test builds and must not be
# redistributed without resolving the combined-work licensing question.
set(PS5_FSR4_SDK "" CACHE PATH "Path to the staged ps5-fsr4 SDK")
set(_ps5_fsr4 OFF)
if(TARGET 3rdparty_vulkan AND NOT RPCS3_PS5_HOST AND PS5_FSR4_SDK)
    if(NOT EXISTS "${PS5_FSR4_SDK}/include/ps5fsr4/ps5_fsr4.h" OR
       NOT EXISTS "${PS5_FSR4_SDK}/lib/libps5_fsr4.a")
        message(FATAL_ERROR "PS5_FSR4_SDK does not contain the ps5-fsr4 header and static library: ${PS5_FSR4_SDK}")
    endif()
    set(_ps5_fsr4 ON)
    target_sources(rpcs3_emu PRIVATE ../Emu/RSX/VK/upscalers/fsr4_pass.cpp)
    target_include_directories(rpcs3_emu SYSTEM PRIVATE "${PS5_FSR4_SDK}/include")
    target_compile_definitions(rpcs3_emu PRIVATE RPCS3_PS5_FSR4=1)
endif()

# The title: RPCS3's core with the PS5 frontend (platform/ps5_main.cpp), linked into build-ps5/rpcs3_ps5.elf by
# tools/ps5/link-title.sh (the clean-licence link; see there) and packaged into build-ps5/title/<title ID>/ by
# tools/ps5/package-title.sh. The Input sources are the ones the core calls into (pad_thread, product_info,
# the PS Move configuration and tracker); the desktop builds compile them into rpcs3_ui.
set(_ps5_title_sources
    platform/ps5_main.cpp
    platform/ps5_yml_defaults.cpp
    platform/ps5_yml_retire.cpp
    platform/ps5_firmware.cpp
    platform/ps5_pkg.cpp
    platform/ps5_pkg_disc_data.cpp
    platform/ps5_updates.cpp
    platform/ps5_selfupdate.cpp
    platform/ps5_social.cpp
    platform/ps5_covers.cpp
    platform/ps5_rpcs3_db.cpp
    platform/ps5_platform.cpp
    platform/ps5_callbacks.cpp
    platform/ps5_toast.cpp
    platform/ps5_elf_loader.cpp
    platform/ps5_trophies.cpp
    platform/ps5_localized_strings.cpp
    platform/ps5_frontend_globals.cpp
    platform/ps5_sleep_probe.cpp
    platform/ps5_console_fw.cpp
    platform/ps5_env_probe.cpp
    platform/ps5_hostprof.cpp
    platform/ps5_hangwatch.cpp
    platform/ps5_spu_compile.cpp
    platform/ps5_memtools.cpp
    memory/ps5_memlatency.cpp
    logging/ps5_log_bridge.cpp
    logging/ps5_crash.cpp
    audio/ps5_audio_backend.cpp
    audio/ps5_openal_stub.cpp
    audio/ps5_mic_probe.cpp
    input/ps5_pad_handler.cpp
    input/ps5_pad_probe.cpp
    input/ps5_pad_service.cpp
    input/ps5_usb_pad.cpp
    input/ps5_usb_keyboard.cpp
    input/ps5_usb_pad_handler.cpp
    input/ps5_usb_portal.cpp
    input/ps5_eye_probe.cpp # PS5SX3 TB18.5: the PS3 Eye probe (flag eyeprobe; input/ps5_eye_probe.h)
    launcher/ps5_launcher_library.cpp
    launcher/ps5_launcher_framegen.cpp
    launcher/ps5_launcher_patches.cpp
    launcher/ps5_launcher_packages.cpp
    launcher/ps5_launcher_defaults.cpp
    launcher/ps5_launcher_trophies.cpp
    launcher/ps5_launcher_updates.cpp
    launcher/ps5_launcher_uninstall.cpp
    launcher/ps5_launcher_cache.cpp
    launcher/ps5_launcher_disc.cpp
    launcher/ps5_launcher_gamedata.cpp
    launcher/ps5_launcher_versions.cpp
    launcher/ps5_launcher_hometile.cpp
    shelf/shelf_library.cpp
    shelf/shelf_disc.cpp
    shelf/shelf_hometile.cpp
    shelf/shelf_scan.cpp
    shelf/shelf_state.cpp
    shelf/shelf_defaults.cpp
    shelf/shelf_lang.cpp
    shelf/shelf_merge.cpp
    shelf/shelf_folders.cpp
    shelf/shelf_uninstall.cpp
    shelf/shelf_cache.cpp
    shelf/shelf_versions.cpp
    ../Input/mouse_gyro_handler.cpp
    ../Input/pad_thread.cpp
    ../Input/product_info.cpp
    ../Input/ps_move_config.cpp
    ../Input/ps_move_tracker.cpp
    ../rpcs3_version.cpp
)
# Mozilla's CA list, compiled into the title with .incbin (session_logger/make-cacert.sh makes it): the session reports' relay and (PS5SX3
# TB10) the self-update check's latest.json (platform/ps5_selfupdate.h) are checked against it.
set(_lg_dir ${CMAKE_CURRENT_SOURCE_DIR}/session_logger)
list(APPEND _ps5_title_sources session_logger/lg_cacert.c)
set_source_files_properties(session_logger/lg_cacert.c PROPERTIES COMPILE_DEFINITIONS "LG_CACERT_PEM=\"${_lg_dir}/lg_cacert.pem\""
    OBJECT_DEPENDS ${_lg_dir}/lg_cacert.pem)
# The session report uploader (platform/ps5_session_report.h): after a run, its log goes to the testers' relay, a Cloudflare Worker
# that puts it in a Discord channel. OFF compiles it out entirely (no sources; the CA list stays for the update check).
option(RPCS3_PS5_LOG_UPLOAD "Send each run's report to the testers' relay (RPCS3-PS5)" ON)
if(RPCS3_PS5_LOG_UPLOAD)
    list(APPEND _ps5_title_sources
        platform/ps5_session_report.cpp
        session_logger/lg_title.cpp
        session_logger/lg_util.c
        session_logger/lg_https.c
        session_logger/lg_report.c
        session_logger/lg_logger.c
    )
else()
    list(APPEND _ps5_title_sources platform/ps5_session_report_off.cpp)
endif()
if(NOT RPCS3_PS5_HOST)
    # The title's entry point: the console's loader calls _start (see there).
    list(PREPEND _ps5_title_sources platform/ps5_start.cpp)
    # TB16.2: the malloc family's wraps (--wrap=malloc and the rest) are this port's own, per-thread caches and arenas in front of the title
    # heap (memory/ps5_heap_front.cpp, over platform/runtime/heap since the clean-licence build of 2026-12-04). The host harness has glibc's
    # malloc.
    list(APPEND _ps5_title_sources memory/ps5_heap_front.cpp)
endif()
if(TARGET 3rdparty_vulkan)
    list(APPEND _ps5_title_sources video/ps5_gs_frame.cpp video/ps5_vulkan_selftest.cpp)
endif()
# The launcher's interface and its loop draw with Vulkan (the shelf's own renderer): on the console over the swapchain that the
# launcher opens the way the vulkan-test does, so they are in the builds that have the Vulkan renderer; in the host harness they are
# there when RPCS3_PS5_HOST_LAUNCHER asks for them, on offscreen images. So is the GPU probe (video/ps5_gpu_probe.cpp: plain Vulkan
# compute tests; the vulkan-test runs it on the console, the host harness's gpu-probe on its software device). The folders, the
# settings and the library scan above are in every build, and the host harness tests them (tools/ps5/host/test-shelf.sh).
set(_ps5_launcher OFF)
if(TARGET 3rdparty_vulkan OR RPCS3_PS5_HOST_LAUNCHER)
    set(_ps5_launcher ON)
endif()
# The host harness has no Vulkan driver, so the GPU profile's Vulkan layer (video/ps5_gpuprof_vk.cpp) is tested there against a fake one
# (video/ps5_gpuprof_vk_test.cpp, boot.txt "gpuprof-vk-test"); the Vulkan headers are all it needs.
set(_ps5_gpuprof_vk_test OFF)
if(RPCS3_PS5_HOST AND NOT TARGET 3rdparty_vulkan AND PS5_VULKAN_HEADERS_DIR AND EXISTS "${PS5_VULKAN_HEADERS_DIR}/include/vulkan/vulkan_core.h")
    set(_ps5_gpuprof_vk_test ON)
    list(APPEND _ps5_title_sources video/ps5_gpuprof_vk.cpp video/ps5_gpuprof_vk_test.cpp)
endif()
if(_ps5_launcher)
    list(APPEND _ps5_title_sources
        video/ps5_gpu_probe.cpp
        launcher/ps5_launcher.cpp
        launcher/ps5_launcher_audio.cpp
        launcher/ps5_launcher_gameboot.cpp
        launcher/ps5_gameboot_sound.cpp
        shelf/shelf_ambience.cpp
        shelf/shelf_art.cpp
        shelf/shelf_fonts.cpp
        shelf/shelf_paint.cpp
        shelf/shelf_render.cpp
        shelf/shelf_sound.cpp
        shelf/shelf_text.cpp
        shelf/shelf_ui.cpp
        shelf/shelf_ps3_art.cpp
        shelf/third_party/qrcodegen/qrcodegen.c) # (2026-11-22) the RPCN card's QR code (MIT, Project Nayuki; as PS5SX2)
    if(RPCS3_PS5_HOST_LAUNCHER)
        list(APPEND _ps5_title_sources launcher/ps5_launcher_display_host.cpp)
    else()
        list(APPEND _ps5_title_sources launcher/ps5_launcher_display_console.cpp)
    endif()
endif()
add_executable(rpcs3_ps5 ${_ps5_title_sources})
# The toast relay (platform/toast_relay/ps5_toast_relay.c): a payload the title sends to the console's ELF loader, which runs it as
# a system process to post a PS5 notification with a picture and a system sound in the title's place (platform/ps5_toast.h). It is
# built with the payload SDK's own compiler and libSceNotification stub, and embedded in the title (.incbin in ps5_toast.cpp). The
# host harness has no loader: its notifications go to the log.
if(NOT RPCS3_PS5_HOST)
    # (2026-12-24) The payload ELFs (this relay and the helper below) link the payload SDK's start-up code, whose kernel table must have an
    # entry for the console's firmware: on an unknown one __kernel_init fails and the payload exits at once. The title's SDK (v0.42 with the
    # platform layer) stops at 13.60, so they are built with PS5SX3's payload-ELF SDK: the ps5-payload-dev v0.50 release with crt1.o rebuilt
    # from master dfcd88c, firmware up to 14.42, and tools/ps5/payload-sdk/crt-iommu-on-demand.patch (setup-toolchain.sh --only payload-sdk). The title itself does not link that
    # start-up code (platform/ps5_start.cpp) and keeps v0.42's import stubs. check-loader-elf.py --fw fails a payload linked with an older SDK.
    if(DEFINED ENV{PS5_PAYLOAD_ELF_SDK})
        set(_ps5_elf_sdk_default "$ENV{PS5_PAYLOAD_ELF_SDK}")
    else()
        get_filename_component(_ps5_elf_sdk_default "${PS5_PAYLOAD_SDK_CACHED}/../ps5-payload-sdk-1442" ABSOLUTE)
    endif()
    set(PS5_PAYLOAD_ELF_SDK "${_ps5_elf_sdk_default}" CACHE PATH "the payload SDK the payload ELFs (toast relay, helper) are linked with")
    # (a newer one: platform/ps5_console_fw.cpp's newest_known too)
    set(PS5_PAYLOAD_ELF_FW "14.42" CACHE STRING "the newest firmware the payload ELFs' start-up code must know (check-loader-elf.py --fw)")
    if(NOT EXISTS "${PS5_PAYLOAD_ELF_SDK}/bin/prospero-clang" OR NOT EXISTS "${PS5_PAYLOAD_ELF_SDK}/target/lib/crt1.o")
        message(FATAL_ERROR "No payload-ELF SDK in PS5_PAYLOAD_ELF_SDK (${PS5_PAYLOAD_ELF_SDK}): run tools/ps5/setup-toolchain.sh --only payload-sdk")
    endif()
    find_package(Python3 COMPONENTS Interpreter)
    set(_ps5_python "${Python3_EXECUTABLE}")
    if(NOT _ps5_python)
        set(_ps5_python python3) # (package-title.sh runs it too)
    endif()

    set(_ps5_toast_relay "${CMAKE_BINARY_DIR}/ps5-toast-relay.elf")
    add_custom_command(OUTPUT "${_ps5_toast_relay}"
        COMMAND "${PS5_PAYLOAD_ELF_SDK}/bin/prospero-clang" -Wall -Wextra -Werror -O2 -o "${_ps5_toast_relay}"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/toast_relay/ps5_toast_relay.c" -lSceNotification
        COMMAND "${PS5_PAYLOAD_ELF_SDK}/bin/prospero-strip" "${_ps5_toast_relay}"
        COMMAND "${_ps5_python}" "${CMAKE_SOURCE_DIR}/tools/ps5/check-loader-elf.py" --fw "${PS5_PAYLOAD_ELF_FW}" "${_ps5_toast_relay}"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/platform/toast_relay/ps5_toast_relay.c" "${CMAKE_SOURCE_DIR}/tools/ps5/check-loader-elf.py"
            "${PS5_PAYLOAD_ELF_SDK}/target/lib/crt1.o"
        COMMENT "Building the toast relay (a payload for the console's ELF loader)"
        VERBATIM)
    add_custom_target(ps5_toast_relay DEPENDS "${_ps5_toast_relay}")
    add_dependencies(rpcs3_ps5 ps5_toast_relay)
    set_source_files_properties(platform/ps5_toast.cpp PROPERTIES
        COMPILE_DEFINITIONS "RPCS3_PS5_TOAST_RELAY=\"${_ps5_toast_relay}\""
        OBJECT_DEPENDS "${_ps5_toast_relay}")

    # PS5SX3 TB10: the PS5SX3 Helper (helper/, see its README.md): a program of its own (GPL-3.0-or-later, never linked into the title) that
    # the title sends to the console's ELF loader when it starts (launcher/ps5_launcher_disc.cpp); TB10's service in it copies, decrypts
    # and starts PS3 discs. Built with the payload SDK's compiler, stripped, checked the way the loader takes it (tools/ps5/check-loader-elf.py:
    # it ends at its section table, its launch block is in it once), and put into the title folder as PS5SX3Helper.elf by package-title.sh.
    set(_ps5_helper "${CMAKE_BINARY_DIR}/PS5SX3Helper.elf")
    set(_ps5_helper_sources helper_main.c helper_ps5.c helper_log.c helper_paths.c disc_service.c disc_copy.c disc_state.c write_service.c disc_play.c drive_speed.c
        disc_tile.c disc_tile_art.c ps5sx2_stop.c game_tile.c sys_quiet.c appdb_watch.c)
    # Helper 19 (the disc tile): SQLite built for the payload SDK (the library PS5SX2's disc helper links: libsqlite3.a and sqlite3.h) and
    # stb_image.h; its imports are checked against helper/imports-allowed.txt.
    set(PS5_SQLITE_DIR "$ENV{HOME}/sqlite-ps5" CACHE PATH "libsqlite3.a and sqlite3.h built for the PS5 payload SDK (the PS5SX3 Helper)")
    if(NOT EXISTS "${PS5_SQLITE_DIR}/libsqlite3.a" OR NOT EXISTS "${PS5_SQLITE_DIR}/sqlite3.h")
        message(FATAL_ERROR "The PS5SX3 Helper needs SQLite built for the payload SDK: no libsqlite3.a and sqlite3.h in PS5_SQLITE_DIR (${PS5_SQLITE_DIR})")
    endif()
    list(APPEND _ps5_helper_sources keep_front.c) # (a PS3 disc put in does not take the player out of PS5SX3: helper/keep_front.h)
    list(APPEND _ps5_helper_sources tile_data.c) # (version 27: /data in the sandbox of a tile's PS5SX3: helper/tile_data.h)
    list(TRANSFORM _ps5_helper_sources PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/helper/")
    file(GLOB _ps5_helper_headers "${CMAKE_CURRENT_SOURCE_DIR}/helper/*.h")
    add_custom_command(OUTPUT "${_ps5_helper}"
        COMMAND "${PS5_PAYLOAD_ELF_SDK}/bin/prospero-clang" -std=gnu11 -Wall -Wextra -Werror -O2 "-I${PS5_SQLITE_DIR}"
            "-I${CMAKE_SOURCE_DIR}/3rdparty/stblib/stb" -o "${_ps5_helper}" ${_ps5_helper_sources} "-L${PS5_SQLITE_DIR}" -lsqlite3 -lpthread
        COMMAND "${PS5_PAYLOAD_ELF_SDK}/bin/prospero-strip" "${_ps5_helper}"
        COMMAND "${_ps5_python}" "${CMAKE_SOURCE_DIR}/tools/ps5/check-loader-elf.py" --marker PS5SX3-HELPER-LAUNCH
            --imports "${CMAKE_CURRENT_SOURCE_DIR}/helper/imports-allowed.txt" --fw "${PS5_PAYLOAD_ELF_FW}" "${_ps5_helper}"
        DEPENDS ${_ps5_helper_sources} ${_ps5_helper_headers} "${CMAKE_SOURCE_DIR}/tools/ps5/check-loader-elf.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/helper/imports-allowed.txt" "${PS5_SQLITE_DIR}/libsqlite3.a" "${PS5_PAYLOAD_ELF_SDK}/target/lib/crt1.o"
        COMMENT "Building the PS5SX3 Helper (a payload for the console's ELF loader)"
        VERBATIM)
    add_custom_target(ps5_helper DEPENDS "${_ps5_helper}")
    add_dependencies(rpcs3_ps5 ps5_helper)
endif()
if(_ps5_gpuprof_vk_test)
    target_compile_definitions(rpcs3_ps5 PRIVATE PS5_GPUPROF_VK_TEST=1)
    target_include_directories(rpcs3_ps5 SYSTEM PRIVATE "${PS5_VULKAN_HEADERS_DIR}/include")
endif()
# The crash reporter reads an exception's what(), which needs try and catch; the rest of RPCS3 is built with -fno-exceptions.
set_source_files_properties(logging/ps5_crash.cpp PROPERTIES COMPILE_FLAGS -fexceptions)
target_link_libraries(rpcs3_ps5 PRIVATE rpcs3_emu 3rdparty::yaml-cpp 3rdparty::fusion 3rdparty::openal 3rdparty::zlib 3rdparty::zstd)
if(_ps5_fsr4)
    # The title's own sources see it too: the launcher's per-game "Upscaling" offers FSR 4 only in these builds.
    target_compile_definitions(rpcs3_ps5 PRIVATE RPCS3_PS5_FSR4=1)
    target_link_libraries(rpcs3_ps5 PRIVATE "${PS5_FSR4_SDK}/lib/libps5_fsr4.a")
    set_property(TARGET rpcs3_ps5 APPEND PROPERTY LINK_DEPENDS "${PS5_FSR4_SDK}/lib/libps5_fsr4.a")
endif()
if(_ps5_launcher)
    # The launcher decodes pictures and draws text with stb (both as static functions of its own files).
    target_link_libraries(rpcs3_ps5 PRIVATE 3rdparty::stblib)
    target_compile_definitions(rpcs3_ps5 PRIVATE PS5_LAUNCHER=1)
endif()
if(RPCS3_PS5_HOST_LAUNCHER)
    target_include_directories(rpcs3_ps5 SYSTEM PRIVATE "${PS5_VULKAN_HEADERS_DIR}/include")
    target_link_libraries(rpcs3_ps5 PRIVATE "${PS5_HOST_VULKAN_LOADER}")
endif()

if(RPCS3_PS5_HOST)
    # A Linux program: the system's entry point and linker; <build>/rpcs3_ps5_host.
    set_target_properties(rpcs3_ps5 PROPERTIES
        OUTPUT_NAME rpcs3_ps5_host
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
        RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}"
        RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_BINARY_DIR}"
        RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${CMAKE_BINARY_DIR}")
    target_link_libraries(rpcs3_ps5 PRIVATE pthread dl m)
    # The ledger of direct-memory allocations (memory/ps5_direct_ledger.cpp), likewise.
    target_link_options(rpcs3_ps5 PRIVATE -Wl,--wrap=sceKernelAllocateDirectMemory -Wl,--wrap=sceKernelReleaseDirectMemory)
    return()
endif()

set_target_properties(rpcs3_ps5 PROPERTIES
    SUFFIX ".elf"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_BINARY_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${CMAKE_BINARY_DIR}"
    LINK_DEPENDS "${CMAKE_SOURCE_DIR}/tools/ps5/link-title.sh;${CMAKE_SOURCE_DIR}/tools/ps5/check-title-inputs.sh;${CMAKE_SOURCE_DIR}/tools/ps5/agc-stubs.txt;${CMAKE_SOURCE_DIR}/buildfiles/ps5/rpcs3-ps5.ld;${CMAKE_CURRENT_SOURCE_DIR}/platform/runtime/bindings.txt")

# The link rule of the targets in this directory (the title only): CMake's objects and static libraries, handed to
# the title link. The SDK's clang driver would run Sony-style linker arguments instead.
set(_ps5_link_work "${CMAKE_BINARY_DIR}/ps5-link")
set(_ps5_link_radv "")
if(RPCS3_PS5_VULKAN)
    # RADV-PS5, linked whole (its dispatch tables name every entry point through a weak reference).
    set(_ps5_link_radv "--radv ${PS5_RADV_ARCHIVE}")  # one string: a list here would become "&&" in the link command
    set_property(TARGET rpcs3_ps5 APPEND PROPERTY LINK_DEPENDS "${PS5_RADV_ARCHIVE}")
endif()
set(CMAKE_CXX_LINK_EXECUTABLE
    "bash ${CMAKE_SOURCE_DIR}/tools/ps5/link-title.sh --out <TARGET> --work ${_ps5_link_work} --sdk ${PS5_PAYLOAD_SDK_CACHED} --llvm ${PS5_LLVM_DIR_CACHED} --libcxx ${PS5_LIBCXX_DIR_CACHED} ${_ps5_link_radv} --script ${CMAKE_SOURCE_DIR}/buildfiles/ps5/rpcs3-ps5.ld -- <OBJECTS> <LINK_LIBRARIES>")

add_custom_command(TARGET rpcs3_ps5 POST_BUILD
    COMMAND bash "${CMAKE_SOURCE_DIR}/tools/ps5/package-title.sh"
        --elf "$<TARGET_FILE:rpcs3_ps5>"
        --out "${CMAKE_BINARY_DIR}/title"
        --work "${_ps5_link_work}"
        --sdk "${PS5_PAYLOAD_SDK_CACHED}"
        --vulkan "${PS5_VULKAN_DIR}"
        --sce-sys "${CMAKE_CURRENT_SOURCE_DIR}/title/sce_sys"
        --helper "${_ps5_helper}"
    COMMENT "Packaging the PS5 title folder"
    VERBATIM)
