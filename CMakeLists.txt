cmake_minimum_required(VERSION 3.24)
project(VitaEMU LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(FetchContent)

# A build of its own for processors with AVX-512 (x86-64-v4), other people's code included. Its programs end with a
# message on any other; a normal build has nothing of it.
option(VITAEMU_AVX512 "Build programs that need a processor with AVX-512" OFF)
if(VITAEMU_AVX512)
    add_compile_definitions(VITAEMU_AVX512)
    if(MSVC)
        add_compile_options(/arch:AVX512)
    else()
        add_compile_options(-march=x86-64-v4 -ffp-contract=off)
    endif()
endif()

# The bundled miniz still declares a pre-3.5 policy version.
if(CMAKE_VERSION VERSION_GREATER_EQUAL 4.0 AND NOT DEFINED CMAKE_POLICY_VERSION_MINIMUM)
    set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
endif()

# mbedTLS: AES now; SHA, HMAC and bignum for the Cmep devices later.
set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
FetchContent_Declare(mbedtls
    GIT_REPOSITORY https://github.com/Mbed-TLS/mbedtls.git
    GIT_TAG v3.6.2
    GIT_SHALLOW TRUE)

# miniz: zlib streams inside SCE segments.
set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(BUILD_FUZZERS OFF CACHE BOOL "" FORCE)
set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(INSTALL_PROJECT OFF CACHE BOOL "" FORCE)
FetchContent_Declare(miniz
    GIT_REPOSITORY https://github.com/richgel999/miniz.git
    GIT_TAG 3.0.2
    GIT_SHALLOW TRUE)

# Unicorn (QEMU 5.0.1's translator): the ARM cores. ARM only, static, at a pinned commit,
# with the patches in third_party/unicorn applied. It is declared here, before /W4, so
# its sources build with its own warning settings. Linking it makes the programs GPL-2.0.
set(UNICORN_ARCH "arm" CACHE STRING "" FORCE)
set(UNICORN_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(UNICORN_INSTALL OFF CACHE BOOL "" FORCE)
set(UNICORN_LEGACY_STATIC_ARCHIVE OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
# The patch step runs again only when its command changes, so the command carries a
# hash of the patch files: editing or adding a patch re-applies them all.
file(GLOB unicorn_patches CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/third_party/unicorn/*.patch)
list(SORT unicorn_patches)
set(unicorn_patches_hash "")
foreach(patch IN LISTS unicorn_patches)
    file(SHA256 ${patch} patch_hash)
    string(SHA256 unicorn_patches_hash "${unicorn_patches_hash}${patch_hash}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${patch})
endforeach()
FetchContent_Declare(unicorn
    GIT_REPOSITORY https://github.com/unicorn-engine/unicorn.git
    GIT_TAG 7c5db94
    PATCH_COMMAND ${CMAKE_COMMAND} -DPATCHES=${unicorn_patches_hash}
                  -P ${CMAKE_SOURCE_DIR}/third_party/unicorn/apply.cmake)

# The Release build keeps its functions' names and lines too, in a .pdb file beside each program: a crash report
# names them (src/common/crash_report.h). The code stays the same.
if(MSVC)
    add_compile_options($<$<AND:$<CONFIG:Release>,$<COMPILE_LANGUAGE:C,CXX>>:/Z7>)
    add_link_options($<$<CONFIG:Release>:/DEBUG> $<$<CONFIG:Release>:/OPT:REF> $<$<CONFIG:Release>:/OPT:ICF>)
endif()

# Other people's code is optimised in the Debug build too: the tests that boot the real
# firmware spend much of their time in it. Ours is not, and keeps its run-time checks.
if(MSVC)
    set(our_c_flags_debug "${CMAKE_C_FLAGS_DEBUG}")
    string(REPLACE "/Od" "/O2" CMAKE_C_FLAGS_DEBUG "${CMAKE_C_FLAGS_DEBUG}")
    string(REPLACE "/Ob0" "/Ob2" CMAKE_C_FLAGS_DEBUG "${CMAKE_C_FLAGS_DEBUG}")
    string(REPLACE "/RTC1" "" CMAKE_C_FLAGS_DEBUG "${CMAKE_C_FLAGS_DEBUG}")
endif()
FetchContent_MakeAvailable(mbedtls miniz unicorn)
# The processor's own instructions for SHA-256 where it has them. For AES that is mbedTLS's default.
if(CMAKE_OSX_ARCHITECTURES STREQUAL "arm64" OR
   (NOT CMAKE_OSX_ARCHITECTURES AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$"))
    target_compile_definitions(mbedcrypto PRIVATE MBEDTLS_SHA256_USE_ARMV8_A_CRYPTO_IF_PRESENT)
endif()
if(MSVC)
    set(CMAKE_C_FLAGS_DEBUG "${our_c_flags_debug}")
endif()

if(MSVC)
    add_compile_options(/W4 /permissive- /utf-8)
    add_compile_options(/wd4324)  # "structure was padded due to alignment specifier", which is what alignas is for
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
else()
    add_compile_options(-Wall -Wextra)
    # A product and a sum stay two steps, each rounded, as on x86-64: ARM's compilers else make one of them.
    add_compile_options(-ffp-contract=off)
endif()

# The x86-64 instructions of the fast paths for 64-bit ARM (src/common/simd.h). Headers only.
if(CMAKE_OSX_ARCHITECTURES STREQUAL "arm64" OR
   (NOT CMAKE_OSX_ARCHITECTURES AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$"))
    FetchContent_Declare(simde
        GIT_REPOSITORY https://github.com/simd-everywhere/simde.git
        GIT_TAG v0.8.4
        GIT_SHALLOW TRUE
        GIT_SUBMODULES ""
        SOURCE_SUBDIR none)  # nothing in it is built
    FetchContent_MakeAvailable(simde)
endif()

add_library(vitaemu_common STATIC
    src/common/crash_report.cpp
    src/common/held_file.cpp
    src/common/io.cpp
    src/common/numbers.cpp
    src/common/processor.cpp
    src/common/lane.cpp
    src/common/png.cpp
    src/common/workers.cpp)
target_include_directories(vitaemu_common PUBLIC src)
if(simde_SOURCE_DIR)
    target_include_directories(vitaemu_common SYSTEM PUBLIC ${simde_SOURCE_DIR})
endif()
target_link_libraries(vitaemu_common PRIVATE $<$<PLATFORM_ID:Windows>:dbghelp>)

add_library(vitaemu_crypto STATIC
    src/crypto/crypto.cpp)
target_link_libraries(vitaemu_crypto PUBLIC vitaemu_common PRIVATE mbedcrypto miniz)

add_library(vitaemu_firmware STATIC
    src/firmware/card_seed.cpp
    src/firmware/installer.cpp
    src/firmware/keys.cpp
    src/firmware/keys_page.cpp
    src/firmware/motion_update.cpp
    src/firmware/pup.cpp
    src/firmware/sce.cpp
    src/firmware/slb2.cpp
    src/firmware/slsk.cpp
    src/firmware/syscon_update.cpp
    src/firmware/vs0_patch.cpp)
target_link_libraries(vitaemu_firmware PUBLIC vitaemu_common vitaemu_crypto)

add_library(vitaemu_storage STATIC
    src/storage/block_device.cpp
    src/storage/emmc_layout.cpp
    src/storage/exfat_volume.cpp
    src/storage/fat16_volume.cpp
    src/storage/folder_card.cpp
    src/storage/volume_format.cpp)
target_link_libraries(vitaemu_storage PUBLIC vitaemu_common)

add_library(vitaemu_console STATIC
    src/console/backup.cpp
    src/console/console.cpp
    src/console/console_data.cpp
    src/console/idstorage.cpp
    src/console/registry.cpp)
target_link_libraries(vitaemu_console PUBLIC vitaemu_common vitaemu_crypto)

add_library(vitaemu_boot STATIC
    src/boot/image_constants.cpp
    src/boot/install.cpp
    src/boot/loader_image.cpp)
target_link_libraries(vitaemu_boot
    PUBLIC
        vitaemu_firmware
        vitaemu_storage
        vitaemu_console
    PRIVATE
        vitaemu_motion_sensors)

add_library(vitaemu_core STATIC
    src/core/bus.cpp
    src/core/diagnostics.cpp
    src/core/ram.cpp
    src/core/scheduler.cpp
    src/core/state.cpp)
target_link_libraries(vitaemu_core PUBLIC vitaemu_common)

# Writing machine code for the PC: what the translators of the processors share.
add_library(vitaemu_jit STATIC
    src/cpu/jit/code_memory.cpp)
target_link_libraries(vitaemu_jit PUBLIC vitaemu_common)

add_library(vitaemu_mep STATIC
    src/cpu/mep/bin_writer.cpp
    src/cpu/mep/bit_reader.cpp
    src/cpu/mep/ivc2.cpp
    src/cpu/mep/mep.cpp
    src/cpu/mep/mep_clock.cpp
    src/cpu/mep/mep_control_bus.cpp
    src/cpu/mep/mep_decode.cpp
    src/cpu/mep/mep_native.cpp
    src/cpu/mep/mep_translator.cpp
    src/cpu/mep/mep_vector.cpp)
target_link_libraries(vitaemu_mep PUBLIC vitaemu_core PRIVATE vitaemu_jit)

add_library(vitaemu_allegrex STATIC
    src/cpu/allegrex/allegrex.cpp
    src/cpu/allegrex/allegrex_caches.cpp
    src/cpu/allegrex/allegrex_clock.cpp
    src/cpu/allegrex/allegrex_decode.cpp
    src/cpu/allegrex/allegrex_translator.cpp
    src/cpu/allegrex/allegrex_vectors.cpp
    src/cpu/allegrex/vfpu.cpp
    src/cpu/allegrex/vfpu_exact.cpp)
target_link_libraries(vitaemu_allegrex PUBLIC vitaemu_core PRIVATE vitaemu_jit)

# The PSP inside the Vita, around that core.
add_library(vitaemu_psp STATIC
    src/hw/psp/kermit.cpp
    src/hw/psp/psp_bench.cpp
    src/hw/psp/psp_boot.cpp
    src/hw/psp/psp_bus.cpp
    src/hw/psp/psp_display.cpp
    src/hw/psp/psp_dma.cpp
    src/hw/psp/psp_system.cpp)
target_link_libraries(vitaemu_psp PUBLIC vitaemu_allegrex vitaemu_ge vitaemu_kirk vitaemu_hw)

add_library(vitaemu_k0r STATIC
    src/cpu/rl78/k0r.cpp
    src/cpu/rl78/k0r_table.cpp
    src/cpu/rl78/k0r_translator.cpp)
target_link_libraries(vitaemu_k0r PUBLIC vitaemu_core PRIVATE vitaemu_jit)

add_library(vitaemu_ernie STATIC
    src/hw/board/audio_codec.cpp
    src/hw/board/battery.cpp
    src/hw/board/microphone.cpp
    src/hw/board/touch_panel.cpp
    src/hw/gpu/chip_floats.cpp
    src/hw/gpu/colours.cpp
    src/hw/gpu/eight_code.cpp
    src/hw/gpu/event_core.cpp
    src/hw/gpu/event_translator.cpp
    src/hw/gpu/fence.cpp
    src/hw/gpu/gpu_memory.cpp
    src/hw/gpu/gpu_parts.cpp
    src/hw/gpu/gpu_queues.cpp
    src/hw/gpu/gpu_time.cpp
    src/hw/gpu/gpu_units.cpp
    src/hw/gpu/kept_tiles.cpp
    src/hw/gpu/lanes.cpp
    src/hw/gpu/page_lists.cpp
    src/hw/gpu/pds.cpp
    src/hw/gpu/planes.cpp
    src/hw/gpu/programs.cpp
    src/hw/gpu/renderer.cpp
    src/hw/gpu/sgx.cpp
    src/hw/gpu/surface.cpp
    src/hw/gpu/texture.cpp
    src/hw/gpu/texture_blocks.cpp
    src/hw/gpu/texture_eights.cpp
    src/hw/gpu/transfer.cpp
    src/hw/gpu/usse.cpp
    src/hw/gpu/usse_decode.cpp
    src/hw/gpu/usse_eights.cpp
    src/hw/gpu/usse_recorder.cpp
    src/hw/gpu/usse_translator.cpp
    src/hw/syscon/ernie_board.cpp
    src/hw/syscon/flash_library.cpp
    src/hw/syscon/k0r_adc.cpp
    src/hw/syscon/k0r_host_link.cpp
    src/hw/syscon/k0r_i2c.cpp
    src/hw/syscon/k0r_interrupt_unit.cpp
    src/hw/syscon/k0r_multiplier.cpp
    src/hw/syscon/k0r_registers.cpp
    src/hw/syscon/k0r_serial.cpp
    src/hw/syscon/k0r_timers.cpp
    src/hw/syscon/k0r_watchdog.cpp
    src/hw/syscon/nvs_journal.cpp
    src/hw/syscon/power_chips.cpp
    src/hw/venezia/avc_slice.cpp
    src/hw/venezia/avc_writer.cpp
    src/hw/venezia/cabac_tables.cpp
    src/hw/venezia/cabac_unit.cpp
    src/hw/venezia/m4v_unit.cpp
    src/hw/venezia/venezia.cpp
    src/hw/venezia/video_unit.cpp
    src/hw/venezia/video_unit_encode.cpp
    src/hw/vip/vip.cpp
    src/hw/vip/vip_bits.cpp
    src/hw/vip/vip_control.cpp
    src/hw/vip/vip_scanner.cpp
    src/hw/vip/vip_units.cpp)
target_link_libraries(vitaemu_ernie PUBLIC vitaemu_k0r PRIVATE vitaemu_h264 vitaemu_jit)

# The software H.264 decoder behind the VIP's units. It knows nothing of them.
add_library(vitaemu_h264 STATIC
    src/video/h264/cabac.cpp
    src/video/h264/cabac_tables.cpp
    src/video/h264/cavlc.cpp
    src/video/h264/deblock.cpp
    src/video/h264/decoder.cpp
    src/video/h264/inter.cpp
    src/video/h264/intra.cpp
    src/video/h264/motion.cpp
    src/video/h264/parse.cpp
    src/video/h264/tables.cpp
    src/video/h264/transform.cpp)
# The CAVLC codes it shares with Venezia's macroblock unit are there.
target_link_libraries(vitaemu_h264 PUBLIC vitaemu_common PRIVATE vitaemu_ernie)

# The only code that includes <unicorn/unicorn.h>.
add_library(vitaemu_arm STATIC
    src/cpu/arm/arm_cache_check.cpp
    src/cpu/arm/arm_caches.cpp
    src/cpu/arm/arm_core.cpp
    src/cpu/arm/arm_cost.cpp
    src/cpu/arm/arm_group.cpp
    src/cpu/arm/arm_monitor.cpp
    src/cpu/arm/arm_preload.cpp
    src/cpu/arm/arm_step.cpp
    src/cpu/arm/arm_waits.cpp)
target_link_libraries(vitaemu_arm PUBLIC vitaemu_core PRIVATE unicorn)

add_library(vitaemu_hw STATIC
    src/hw/arm/core_watch.cpp
    src/hw/arm/gic.cpp
    src/hw/arm/global_timer.cpp
    src/hw/arm/pl310.cpp
    src/hw/arm/private_timers.cpp
    src/hw/arm/scu.cpp
    src/hw/board/camera_sensor.cpp
    src/hw/board/card_auth.cpp
    src/hw/board/clock_generator.cpp
    src/hw/board/hdmi_monitor.cpp
    src/hw/board/hdmi_transmitter.cpp
    src/hw/board/memory_stick.cpp
    src/hw/board/oled_panel.cpp
    src/hw/board/scene.cpp
    src/hw/board/sd_card.cpp
    src/hw/board/slot_adapter.cpp
    src/hw/board/sound_track.cpp
    src/hw/cmep/bigmac.cpp
    src/hw/cmep/bignum.cpp
    src/hw/cmep/cmep_io.cpp
    src/hw/cmep/keyring.cpp
    src/hw/devkit/cp.cpp
    src/hw/devkit/debug_sdio.cpp
    src/hw/devkit/deci4p.cpp
    src/hw/devkit/pc_controller.cpp
    src/hw/display/dsi.cpp
    src/hw/display/iftu.cpp
    src/hw/display/picture.cpp
    src/hw/display/pixel_clock.cpp
    src/hw/display/pixel_rows.cpp
    src/hw/board/bluetooth_half.cpp
    src/hw/board/bluetooth_keyboard.cpp
    src/hw/board/radio_card.cpp
    src/hw/board/wifi_chip.cpp
    src/hw/board/wifi_network.cpp
    src/hw/emmc/card.cpp
    src/hw/register_list.cpp
    src/hw/soc/audio_mixer.cpp
    src/hw/soc/bus_errors.cpp
    src/hw/soc/camera_port.cpp
    src/hw/soc/cmep_control.cpp
    src/hw/soc/ddrc.cpp
    src/hw/soc/dma_keyring.cpp
    src/hw/soc/dmac.cpp
    src/hw/soc/gpio.cpp
    src/hw/soc/i2c.cpp
    src/hw/soc/mixer_core.cpp
    src/hw/soc/mixer_translator.cpp
    src/hw/soc/msif.cpp
    src/hw/soc/msif_lines.cpp
    src/hw/soc/perf_monitor.cpp
    src/hw/soc/pervasive.cpp
    src/hw/soc/sdif.cpp
    src/hw/soc/soc_timer.cpp
    src/hw/soc/sound_line.cpp
    src/hw/soc/spi.cpp
    src/hw/soc/spi_master.cpp
    src/hw/soc/uart.cpp
    src/hw/syscon/syscon_model.cpp
    src/hw/usb/ehci_lists.cpp
    src/hw/usb/host_ports.cpp
    src/hw/usb/lan9500.cpp
    src/hw/usb/net_adapter.cpp
    src/hw/usb/ohci_lists.cpp
    src/hw/usb/rtl8152.cpp
    src/hw/usb/udc.cpp
    src/hw/usb/usb_hub.cpp
    src/hw/usb/dualshock3.cpp)
target_link_libraries(vitaemu_hw PUBLIC vitaemu_core vitaemu_crypto vitaemu_storage vitaemu_firmware)

# The motion sensor chip: its processor, its peripherals and the sensors.
add_library(vitaemu_cortexm STATIC
    src/cpu/cortexm/cortex_m3.cpp
    src/cpu/cortexm/cortex_m3_decode.cpp
    src/cpu/cortexm/cortex_m3_system.cpp
    src/cpu/cortexm/cortex_m3_translator.cpp)
target_link_libraries(vitaemu_cortexm PUBLIC vitaemu_core PRIVATE vitaemu_jit)

add_library(vitaemu_motion_sensors STATIC
    src/hw/motion/ak8975.cpp
    src/hw/motion/motion_calibration.cpp
    src/hw/motion/motion_pose.cpp
    src/hw/motion/motion_sensors.cpp)
target_link_libraries(vitaemu_motion_sensors PUBLIC vitaemu_core)

add_library(vitaemu_motion STATIC
    src/hw/motion/motion_board.cpp
    src/hw/motion/stm32_adc.cpp
    src/hw/motion/stm32_block.cpp
    src/hw/motion/stm32_dma.cpp
    src/hw/motion/stm32_gpio.cpp
    src/hw/motion/stm32_i2c.cpp
    src/hw/motion/stm32_misc.cpp
    src/hw/motion/stm32_rcc.cpp
    src/hw/motion/stm32_spi.cpp)
target_link_libraries(vitaemu_motion PUBLIC vitaemu_cortexm vitaemu_motion_sensors vitaemu_hw)

# The radio chip that runs its own program.
add_library(vitaemu_armv5 STATIC
    src/cpu/armv5/arm_v5.cpp
    src/cpu/armv5/arm_v5_thumb.cpp)
target_link_libraries(vitaemu_armv5 PUBLIC vitaemu_core)

add_library(vitaemu_mcs51 STATIC
    src/cpu/mcs51/mcs51.cpp
    src/cpu/mcs51/mcs51_timers.cpp)
target_link_libraries(vitaemu_mcs51 PUBLIC vitaemu_core)

add_library(vitaemu_radio STATIC
    src/hw/radio/access_point.cpp
    src/hw/radio/air_frame.cpp
    src/hw/radio/bluetooth_front_end.cpp
    src/hw/radio/bluetooth_link.cpp
    src/hw/radio/bluetooth_radio.cpp
    src/hw/radio/ccmp.cpp
    src/hw/radio/copy_engines.cpp
    src/hw/radio/frame_cipher.cpp
    src/hw/radio/radio_baseband.cpp
    src/hw/radio/radio_chip.cpp
    src/hw/radio/radio_clocks.cpp
    src/hw/radio/radio_controller.cpp
    src/hw/radio/radio_front_end.cpp
    src/hw/radio/radio_interrupts.cpp
    src/hw/radio/radio_mac.cpp
    src/hw/radio/radio_pins.cpp
    src/hw/radio/radio_serial.cpp
    src/hw/radio/radio_timers.cpp
    src/hw/radio/radio_units.cpp
    src/hw/radio/rom_patches.cpp
    src/hw/radio/sdio_functions.cpp
    src/hw/radio/slow_clock.cpp
    src/hw/radio/wifi_front_end.cpp
    src/hw/radio/wifi_radio.cpp
    src/hw/radio/wpa2.cpp)
target_link_libraries(vitaemu_radio PUBLIC vitaemu_armv5 vitaemu_mcs51 vitaemu_hw)

add_library(vitaemu_ge STATIC
    src/hw/psp/ge.cpp
    src/hw/psp/ge_draw.cpp
    src/hw/psp/ge_exact.cpp
    src/hw/psp/ge_exact_draw.cpp
    src/hw/psp/ge_exact_vertex.cpp
    src/hw/psp/ge_texture.cpp
    src/hw/psp/ge_texture_clock.cpp
    src/hw/psp/ge_vertex.cpp)
# Workers is built with the SGX, RegisterList with the other devices.
target_link_libraries(vitaemu_ge PUBLIC vitaemu_core vitaemu_ernie vitaemu_hw)

# The PSP side's crypto engine.
add_library(vitaemu_kirk STATIC
    src/hw/psp/kirk.cpp)
target_link_libraries(vitaemu_kirk PUBLIC vitaemu_core vitaemu_crypto vitaemu_firmware)

# The PC at the other end of the USB cable that offers one folder.
add_library(vitaemu_usb_folder STATIC
    src/host/usb/folder_host.cpp)
target_link_libraries(vitaemu_usb_folder PUBLIC vitaemu_core)

add_library(vitaemu_machine STATIC
    src/machine/adapter_driver.cpp
    src/machine/network_drivers.cpp
    src/machine/audio_path.cpp
    src/machine/card_check.cpp
    src/machine/cmep_machine.cpp
    src/machine/input_script.cpp
    src/machine/pace.cpp
    src/machine/plugs.cpp
    src/machine/run_command.cpp
    src/machine/sleeping_console.cpp
    src/machine/stage0.cpp
    src/machine/two_threads.cpp
    src/machine/vita_machine.cpp)
target_link_libraries(vitaemu_machine PUBLIC
    vitaemu_hw
    vitaemu_mep
    vitaemu_arm
    vitaemu_boot
    vitaemu_ernie
    vitaemu_psp
    vitaemu_motion
    vitaemu_radio
    vitaemu_usb_host)

# The PC's end of the emulated USB cable.
add_library(vitaemu_usb_host STATIC
    src/host/usb/mtp_driver.cpp
    src/host/usb/mtp_pipe.cpp
    src/host/usb/usb_control.cpp
    src/host/usb/usb_host.cpp)
target_link_libraries(vitaemu_usb_host PUBLIC vitaemu_core)

# This PC's loopback sockets.
add_library(vitaemu_net STATIC
    src/host/net/net_socket.cpp)
target_link_libraries(vitaemu_net PUBLIC vitaemu_core $<$<PLATFORM_ID:Windows>:ws2_32>)

# The network behind the console's adapter. No sockets in it.
add_library(vitaemu_router STATIC
    src/host/net/name_filter.cpp
    src/host/net/net_record.cpp
    src/host/net/packets.cpp
    src/host/net/router.cpp
    src/host/net/router_tcp.cpp
    src/host/net/router_udp.cpp
    src/host/net/test_host.cpp)
target_link_libraries(vitaemu_router PUBLIC vitaemu_core)

# The way out of that network, with sockets.
add_library(vitaemu_outside STATIC
    src/host/net/outside.cpp)
target_link_libraries(vitaemu_outside PUBLIC
    vitaemu_core
    $<$<PLATFORM_ID:Windows>:ws2_32>
    $<$<PLATFORM_ID:Windows>:iphlpapi>)

# The console's MTP carried to QCMA over them.
add_library(vitaemu_usb_bridge STATIC
    src/host/usb/qcma_bridge.cpp)
target_link_libraries(vitaemu_usb_bridge PUBLIC vitaemu_net)

# USB/IP over them: the console given to the PC, and a device of the PC's to the console.
add_library(vitaemu_usbip STATIC
    src/host/usb/usbip.cpp
    src/host/usb/usbip_device.cpp
    src/host/usb/usbip_server.cpp)
target_link_libraries(vitaemu_usbip PUBLIC vitaemu_net vitaemu_router vitaemu_usb_host)

# A development kit's network plug, and what the program at its other end needs.
add_library(vitaemu_kit STATIC
    src/host/kit/kit_files.cpp
    src/host/kit/kit_loader.cpp
    src/host/kit/kit_port.cpp
    src/host/kit/kit_run.cpp
    src/host/kit/kit_text.cpp)
target_link_libraries(vitaemu_kit PUBLIC vitaemu_net vitaemu_hw)

# GDB's end of the machine: vitaemu run --gdb.
add_library(vitaemu_debug STATIC
    src/host/debug/gdb_port.cpp
    src/host/debug/gdb_server.cpp
    src/host/debug/programs.cpp)
target_link_libraries(vitaemu_debug PUBLIC vitaemu_net vitaemu_machine)

# The window with the screen and the buttons, which two programs show.
if(APPLE)
    enable_language(OBJCXX)
    set(CMAKE_OBJCXX_STANDARD 20)
    add_library(vitaemu_window STATIC
        tools/vitaemu/window_mac.mm)
    target_compile_options(vitaemu_window PRIVATE -fobjc-arc)
else()
    add_library(vitaemu_window STATIC
        tools/vitaemu/window.cpp)
endif()
target_include_directories(vitaemu_window PUBLIC tools/vitaemu)
target_link_libraries(vitaemu_window
    PUBLIC
        vitaemu_hw
    PRIVATE
        $<$<PLATFORM_ID:Windows>:winmm>
        "$<$<PLATFORM_ID:Darwin>:-framework Cocoa;-framework QuartzCore;-framework IOSurface;-framework GameController>")

add_executable(vitaemu
    tools/vitaemu/main.cpp
    tools/vitaemu/speaker.cpp)
target_link_libraries(vitaemu PRIVATE
    vitaemu_machine
    vitaemu_debug
    vitaemu_kit
    vitaemu_router
    vitaemu_outside
    vitaemu_usb_bridge
    vitaemu_usb_folder
    vitaemu_usbip
    vitaemu_window
    $<$<PLATFORM_ID:Windows>:winmm>
    "$<$<PLATFORM_ID:Darwin>:-framework AudioToolbox>")

# A faster vitaemu, which tools/fast-build.ps1 or, on a Mac, tools/mac-fast-build.sh makes: built to record, run once, and built again with the record.
# Only the parts that every run spends its time in take part, as the linker makes small and slow what the
# record does not reach: a film or a game may need it.
set(VITAEMU_PROFILE "" CACHE STRING "record, use, or nothing: see tools/fast-build.ps1 and tools/mac-fast-build.sh")
if(VITAEMU_PROFILE AND (NOT (MSVC OR APPLE) OR NOT VITAEMU_PROFILE MATCHES "^(record|use)$"))
    message(FATAL_ERROR "VITAEMU_PROFILE is \"record\" or \"use\", with Visual Studio or on a Mac")
endif()
if(VITAEMU_PROFILE AND APPLE)
    if(VITAEMU_PROFILE STREQUAL "record")
        set(profile "-fprofile-generate=${CMAKE_BINARY_DIR}/record" "SHELL:-mllvm -vp-counters-per-site=8")
        target_link_options(vitaemu PRIVATE "-fprofile-generate=${CMAKE_BINARY_DIR}/record")
    else()
        set(profile "-fprofile-use=${CMAKE_BINARY_DIR}/vitaemu.profdata" -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date -Wno-backend-plugin)
    endif()
    # Not what only a film needs: vitaemu_h264
    foreach(library unicorn unicorn-common arm-softmmu vitaemu_core vitaemu_jit vitaemu_arm vitaemu_k0r vitaemu_mep vitaemu_cortexm vitaemu_ernie vitaemu_hw vitaemu_machine)
        target_compile_options(${library} PRIVATE $<$<COMPILE_LANGUAGE:C,CXX>:${profile}>)
    endforeach()
elseif(VITAEMU_PROFILE)
    foreach(library unicorn unicorn-common arm-softmmu vitaemu_core vitaemu_arm vitaemu_k0r)
        target_compile_options(${library} PRIVATE $<$<AND:$<CONFIG:Release>,$<COMPILE_LANGUAGE:C,CXX>>:/GL>)
    endforeach()
    set_source_files_properties(
        src/cpu/mep/mep.cpp
        src/cpu/mep/mep_control_bus.cpp
        src/cpu/mep/mep_decode.cpp
        src/hw/arm/core_watch.cpp
        src/hw/arm/gic.cpp
        src/hw/arm/global_timer.cpp
        src/hw/arm/pl310.cpp
        src/hw/arm/private_timers.cpp
        src/hw/arm/scu.cpp
        src/hw/register_list.cpp
        src/hw/soc/soc_timer.cpp
        src/hw/syscon/ernie_board.cpp
        src/hw/syscon/k0r_adc.cpp
        src/hw/syscon/k0r_host_link.cpp
        src/hw/syscon/k0r_i2c.cpp
        src/hw/syscon/k0r_interrupt_unit.cpp
        src/hw/syscon/k0r_registers.cpp
        src/hw/syscon/k0r_serial.cpp
        src/hw/syscon/k0r_timers.cpp
        src/hw/syscon/k0r_watchdog.cpp
        src/machine/cmep_machine.cpp
        src/machine/vita_machine.cpp
        PROPERTIES COMPILE_OPTIONS "$<$<CONFIG:Release>:/GL>")
    set(profile "PGD=${CMAKE_BINARY_DIR}/vitaemu.pgd")
    target_link_options(vitaemu PRIVATE /LTCG /INCREMENTAL:NO /OPT:REF /OPT:ICF
                        $<IF:$<STREQUAL:${VITAEMU_PROFILE},record>,/GENPROFILE:${profile},/USEPROFILE:${profile}>)
    get_filename_component(compiler_directory "${CMAKE_CXX_COMPILER}" DIRECTORY)
    add_custom_command(TARGET vitaemu POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
                       "${compiler_directory}/pgort140.dll" $<TARGET_FILE_DIR:vitaemu>)
endif()

# The bench for the PSP hardware: our own programs only.
add_executable(vitaemu-psp
    tools/vitaemu-psp/main.cpp)
target_link_libraries(vitaemu-psp PRIVATE vitaemu_psp vitaemu_window)

add_executable(vitaemu-kit
    tools/vitaemu-kit/main.cpp)
target_link_libraries(vitaemu-kit PRIVATE vitaemu_kit)

add_executable(vitaemu-fw
    tools/vitaemu-fw/main.cpp)
target_link_libraries(vitaemu-fw PRIVATE vitaemu_boot)

enable_testing()

add_executable(vitaemu_tests
    tests/k0r_cases.cpp
    tests/tests.cpp
    tests/tests_allegrex.cpp
    tests/tests_allegrex_caches.cpp
    tests/tests_allegrex_clock.cpp
    tests/tests_allegrex_runs.cpp
    tests/tests_arm.cpp
    tests/tests_arm_cache_check.cpp
    tests/tests_arm_caches.cpp
    tests/tests_avcenc.cpp
    tests/tests_board.cpp
    tests/tests_console_backup.cpp
    tests/tests_cortexm.cpp
    tests/tests_cortexm_runs.cpp
    tests/tests_devkit.cpp
    tests/tests_display.cpp
    tests/tests_dmac_driver.cpp
    tests/tests_dualshock3.cpp
    tests/tests_ehci.cpp
    tests/tests_ernie.cpp
    tests/tests_ge.cpp
    tests/tests_ge_exact.cpp
    tests/tests_ge_exact_draw.cpp
    tests/tests_gic.cpp
    tests/tests_gpu.cpp
    tests/tests_gpu_draw.cpp
    tests/tests_gpu_event_runs.cpp
    tests/tests_gpu_events.cpp
    tests/tests_gpu_textures.cpp
    tests/tests_gpu_time.cpp
    tests/tests_gpu_transfer.cpp
    tests/tests_gpu_units.cpp
    tests/tests_h264.cpp
    tests/tests_hdmi.cpp
    tests/tests_wifi.cpp
    tests/tests_armv5.cpp
    tests/tests_mcs51.cpp
    tests/tests_air.cpp
    tests/tests_radio.cpp
    tests/tests_hw.cpp
    tests/tests_ivc2.cpp
    tests/tests_jit.cpp
    tests/tests_k0r.cpp
    tests/tests_k0r_runs.cpp
    tests/tests_kirk.cpp
    tests/tests_kit.cpp
    tests/tests_lan9500.cpp
    tests/tests_lane.cpp
    tests/tests_m2.cpp
    tests/tests_m3.cpp
    tests/tests_m4v.cpp
    tests/tests_machine.cpp
    tests/tests_mep.cpp
    tests/tests_mep_clock.cpp
    tests/tests_mep_runs.cpp
    tests/tests_mixer_core.cpp
    tests/tests_mixer_runs.cpp
    tests/tests_motion.cpp
    tests/tests_motion_chip.cpp
    tests/tests_motion_sensors.cpp
    tests/tests_motion_update.cpp
    tests/tests_msif.cpp
    tests/tests_net_record.cpp
    tests/tests_network.cpp
    tests/tests_ohci.cpp
    tests/tests_psp.cpp
    tests/tests_psp_bench.cpp
    tests/tests_psp_kernel.cpp
    tests/tests_router.cpp
    tests/tests_router_tcp.cpp
    tests/tests_router_udp.cpp
    tests/tests_rtl8152.cpp
    tests/tests_sd_adapter.cpp
    tests/tests_network_drivers.cpp
    tests/tests_registry.cpp
    tests/tests_secure.cpp
    tests/tests_skbl.cpp
    tests/tests_sound.cpp
    tests/tests_folder_card.cpp
    tests/tests_gdb.cpp
    tests/tests_storage_hw.cpp
    tests/tests_syscon.cpp
    tests/tests_syscon_update.cpp
    tests/tests_usb_bridge.cpp
    tests/tests_usb_folder.cpp
    tests/tests_usb_host.cpp
    tests/tests_usb_ports.cpp
    tests/tests_usb_udc.cpp
    tests/tests_usbip.cpp
    tests/tests_usse.cpp
    tests/tests_usse_translated.cpp
    tests/tests_venezia.cpp
    tests/tests_venezia_jpeg.cpp
    tests/tests_venezia_sound.cpp
    tests/tests_venezia_synthesis.cpp
    tests/tests_venezia_video.cpp
    tests/tests_venezia_voice.cpp
    tests/tests_vfpu.cpp
    tests/tests_vfpu_exact.cpp
    tests/tests_video.cpp
    tests/tests_vip.cpp
    tests/tests_vip_bits.cpp
    tests/tests_vip_firmware.cpp
    tests/tests_vs0patch.cpp)
target_link_libraries(vitaemu_tests PRIVATE
    vitaemu_boot
    vitaemu_core
    vitaemu_jit
    vitaemu_mep
    vitaemu_hw
    vitaemu_machine
    vitaemu_arm
    vitaemu_k0r
    vitaemu_ernie
    vitaemu_allegrex
    vitaemu_psp
    vitaemu_ge
    vitaemu_kirk
    vitaemu_h264
    vitaemu_usb_host
    vitaemu_usb_bridge
    vitaemu_usb_folder
    vitaemu_usbip
    vitaemu_kit
    vitaemu_debug
    vitaemu_motion
    vitaemu_radio
    vitaemu_router
    vitaemu_outside)

# ctest asks the program which tests it has, for the configuration it runs.
set(discovered "${CMAKE_BINARY_DIR}/discovered_tests")
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/digests")
file(GENERATE OUTPUT "${discovered}-$<CONFIG>.cmake" CONTENT
"set(TESTS \"$<TARGET_FILE:vitaemu_tests>\")
set(DIGESTS \"${CMAKE_BINARY_DIR}/digests\")
include(\"${CMAKE_CURRENT_SOURCE_DIR}/tests/discover.cmake\")
")
get_property(many_configurations GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(many_configurations)
    file(WRITE "${discovered}.cmake" "include(\"${discovered}-\${CTEST_CONFIGURATION_TYPE}.cmake\")\n")
else()
    file(WRITE "${discovered}.cmake" "include(\"${discovered}-${CMAKE_BUILD_TYPE}.cmake\")\n")
endif()
set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES "${discovered}.cmake")

# The tool itself: what it refuses before it opens anything.
add_test(NAME vitaemu_rejects_unknown_options
         COMMAND ${CMAKE_COMMAND} -DVITAEMU=$<TARGET_FILE:vitaemu> -DTWO_THREADS=$<NOT:$<BOOL:${MSVC}>>
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/vitaemu_options.cmake)
set_tests_properties(vitaemu_rejects_unknown_options PROPERTIES TIMEOUT 300)
