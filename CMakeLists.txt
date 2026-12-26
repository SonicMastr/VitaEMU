cmake_minimum_required(VERSION 3.24)
project(VitaEMU LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(FetchContent)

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
if(MSVC)
    set(CMAKE_C_FLAGS_DEBUG "${our_c_flags_debug}")
endif()

if(MSVC)
    add_compile_options(/W4 /permissive- /utf-8)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS NOMINMAX)
else()
    add_compile_options(-Wall -Wextra)
endif()

add_library(vitaemu_common STATIC
    src/common/crash_report.cpp
    src/common/held_file.cpp
    src/common/io.cpp
    src/common/png.cpp)
target_include_directories(vitaemu_common PUBLIC src)
target_link_libraries(vitaemu_common PRIVATE $<$<PLATFORM_ID:Windows>:dbghelp>)

add_library(vitaemu_crypto STATIC
    src/crypto/crypto.cpp)
target_link_libraries(vitaemu_crypto PUBLIC vitaemu_common PRIVATE mbedcrypto miniz)

add_library(vitaemu_firmware STATIC
    src/firmware/keys.cpp
    src/firmware/keys_page.cpp
    src/firmware/syscon_update.cpp
    src/firmware/pup.cpp
    src/firmware/sce.cpp
    src/firmware/card_seed.cpp
    src/firmware/slb2.cpp
    src/firmware/slsk.cpp
    src/firmware/installer.cpp src/firmware/motion_update.cpp
    src/firmware/vs0_patch.cpp)
target_link_libraries(vitaemu_firmware PUBLIC vitaemu_common vitaemu_crypto)

add_library(vitaemu_storage STATIC
    src/storage/block_device.cpp
    src/storage/emmc_layout.cpp
    src/storage/exfat_volume.cpp
    src/storage/fat16_volume.cpp
    src/storage/volume_format.cpp)
target_link_libraries(vitaemu_storage PUBLIC vitaemu_common)

add_library(vitaemu_console STATIC
    src/console/idstorage.cpp
    src/console/console.cpp
    src/console/console_data.cpp
    src/console/backup.cpp)
target_link_libraries(vitaemu_console PUBLIC vitaemu_common vitaemu_crypto)

add_library(vitaemu_boot STATIC
    src/boot/loader_image.cpp
    src/boot/image_constants.cpp
    src/boot/install.cpp)
target_link_libraries(vitaemu_boot PUBLIC vitaemu_firmware vitaemu_storage vitaemu_console PRIVATE vitaemu_motion_sensors)

add_library(vitaemu_core STATIC
    src/core/bus.cpp
    src/core/ram.cpp
    src/core/scheduler.cpp
    src/core/state.cpp
    src/core/diagnostics.cpp)
target_link_libraries(vitaemu_core PUBLIC vitaemu_common)

add_library(vitaemu_mep STATIC
    src/cpu/mep/ivc2.cpp
    src/cpu/mep/bit_reader.cpp
    src/cpu/mep/bin_writer.cpp
    src/cpu/mep/mep.cpp
    src/cpu/mep/mep_decode.cpp
    src/cpu/mep/mep_control_bus.cpp)
target_link_libraries(vitaemu_mep PUBLIC vitaemu_core)

add_library(vitaemu_allegrex STATIC
    src/cpu/allegrex/allegrex.cpp
    src/cpu/allegrex/allegrex_decode.cpp
    src/cpu/allegrex/vfpu.cpp)
target_link_libraries(vitaemu_allegrex PUBLIC vitaemu_core)

# The PSP inside the Vita, around that core.
add_library(vitaemu_psp STATIC
    src/hw/psp/psp_bus.cpp
    src/hw/psp/psp_system.cpp
    src/hw/psp/psp_dma.cpp
    src/hw/psp/psp_display.cpp
    src/hw/psp/kermit.cpp
    src/hw/psp/psp_bench.cpp
    src/hw/psp/psp_boot.cpp)
target_link_libraries(vitaemu_psp PUBLIC vitaemu_allegrex vitaemu_ge vitaemu_kirk vitaemu_hw)

add_library(vitaemu_k0r STATIC
    src/cpu/rl78/k0r.cpp
    src/cpu/rl78/k0r_table.cpp)
target_link_libraries(vitaemu_k0r PUBLIC vitaemu_core)

add_library(vitaemu_ernie STATIC
    src/hw/syscon/nvs_journal.cpp
    src/hw/syscon/k0r_registers.cpp
    src/hw/syscon/k0r_interrupt_unit.cpp
    src/hw/syscon/k0r_timers.cpp
    src/hw/syscon/k0r_i2c.cpp
    src/hw/syscon/power_chips.cpp
    src/hw/syscon/k0r_host_link.cpp
    src/hw/syscon/k0r_adc.cpp
    src/hw/syscon/k0r_multiplier.cpp
    src/hw/syscon/k0r_serial.cpp
    src/hw/board/battery.cpp
    src/hw/board/touch_panel.cpp
    src/hw/board/audio_codec.cpp
    src/hw/board/microphone.cpp
    src/hw/venezia/venezia.cpp
    src/hw/vip/vip.cpp
    src/hw/vip/vip_control.cpp
    src/hw/venezia/video_unit.cpp
    src/hw/venezia/avc_slice.cpp
    src/hw/venezia/m4v_unit.cpp
    src/hw/venezia/cabac_unit.cpp
    src/hw/venezia/avc_writer.cpp
    src/hw/venezia/video_unit_encode.cpp
    src/hw/venezia/cabac_tables.cpp
    src/hw/vip/vip_bits.cpp
    src/hw/vip/vip_scanner.cpp
    src/hw/vip/vip_units.cpp
    src/hw/gpu/gpu_memory.cpp
    src/hw/gpu/gpu_parts.cpp
    src/hw/gpu/gpu_time.cpp
    src/hw/gpu/gpu_queues.cpp
    src/hw/gpu/kept_tiles.cpp
    src/hw/gpu/pds.cpp
    src/hw/gpu/event_core.cpp
    src/hw/gpu/gpu_units.cpp
    src/hw/gpu/programs.cpp
    src/hw/gpu/renderer.cpp
    src/hw/gpu/colours.cpp
    src/hw/gpu/surface.cpp
    src/hw/gpu/texture.cpp
    src/hw/gpu/transfer.cpp
    src/hw/gpu/texture_blocks.cpp
    src/hw/gpu/texture_eights.cpp
    src/hw/gpu/usse.cpp
    src/hw/gpu/usse_decode.cpp
    src/hw/gpu/usse_eights.cpp
    src/hw/gpu/lanes.cpp
    src/hw/gpu/planes.cpp
    src/hw/gpu/chip_floats.cpp
    src/hw/gpu/workers.cpp
    src/hw/gpu/sgx.cpp
    src/hw/syscon/flash_library.cpp
    src/hw/syscon/ernie_board.cpp)
target_link_libraries(vitaemu_ernie PUBLIC vitaemu_k0r PRIVATE vitaemu_h264)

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
    src/cpu/arm/arm_core.cpp
    src/cpu/arm/arm_monitor.cpp)
target_link_libraries(vitaemu_arm PUBLIC vitaemu_core PRIVATE unicorn)

add_library(vitaemu_hw STATIC
    src/hw/cmep/keyring.cpp
    src/hw/cmep/bigmac.cpp
    src/hw/cmep/cmep_io.cpp
    src/hw/soc/pervasive.cpp
    src/hw/soc/gpio.cpp
    src/hw/soc/uart.cpp
    src/hw/soc/sdif.cpp
    src/hw/soc/msif.cpp
    src/hw/soc/msif_lines.cpp
    src/hw/soc/spi.cpp
    src/hw/soc/cmep_control.cpp
    src/hw/soc/soc_timer.cpp
    src/hw/soc/i2c.cpp
    src/hw/display/picture.cpp
    src/hw/display/iftu.cpp
    src/hw/display/dsi.cpp
    src/hw/display/pixel_clock.cpp
    src/hw/soc/spi_master.cpp
    src/hw/board/oled_panel.cpp
    src/hw/board/sound_track.cpp
    src/hw/board/clock_generator.cpp
    src/hw/board/card_auth.cpp
    src/hw/board/memory_stick.cpp
    src/hw/board/sd_card.cpp
    src/hw/board/slot_adapter.cpp
    src/hw/board/hdmi_monitor.cpp
    src/hw/board/hdmi_transmitter.cpp
    src/hw/board/camera_sensor.cpp
    src/hw/board/scene.cpp
    src/hw/soc/camera_port.cpp
    src/hw/soc/dma_keyring.cpp
    src/hw/soc/dmac.cpp
    src/hw/soc/audio_mixer.cpp
    src/hw/soc/sound_line.cpp
    src/hw/cmep/bignum.cpp
    src/hw/soc/ddrc.cpp
    src/hw/emmc/card.cpp
    src/hw/syscon/syscon_model.cpp
    src/hw/arm/scu.cpp
    src/hw/arm/pl310.cpp
    src/hw/arm/gic.cpp
    src/hw/devkit/debug_sdio.cpp
    src/hw/usb/host_ports.cpp src/hw/usb/ehci_lists.cpp src/hw/usb/ohci_lists.cpp src/hw/usb/usb_hub.cpp
    src/hw/usb/net_adapter.cpp src/hw/usb/lan9500.cpp src/hw/usb/rtl8152.cpp
    src/hw/usb/udc.cpp
    src/hw/devkit/deci4p.cpp src/hw/devkit/cp.cpp src/hw/soc/perf_monitor.cpp src/hw/arm/global_timer.cpp
    src/hw/register_list.cpp)
target_link_libraries(vitaemu_hw PUBLIC vitaemu_core vitaemu_crypto vitaemu_storage vitaemu_firmware)

# The motion sensor chip: its processor, its peripherals and the sensors.
add_library(vitaemu_cortexm STATIC
    src/cpu/cortexm/cortex_m3.cpp src/cpu/cortexm/cortex_m3_decode.cpp src/cpu/cortexm/cortex_m3_system.cpp)
target_link_libraries(vitaemu_cortexm PUBLIC vitaemu_core)

add_library(vitaemu_motion_sensors STATIC
    src/hw/motion/motion_pose.cpp src/hw/motion/motion_sensors.cpp src/hw/motion/ak8975.cpp
    src/hw/motion/motion_calibration.cpp)
target_link_libraries(vitaemu_motion_sensors PUBLIC vitaemu_core)

add_library(vitaemu_motion STATIC
    src/hw/motion/stm32_block.cpp src/hw/motion/stm32_rcc.cpp src/hw/motion/stm32_gpio.cpp
    src/hw/motion/stm32_dma.cpp src/hw/motion/stm32_adc.cpp src/hw/motion/stm32_spi.cpp
    src/hw/motion/stm32_i2c.cpp src/hw/motion/stm32_misc.cpp src/hw/motion/motion_board.cpp)
target_link_libraries(vitaemu_motion PUBLIC vitaemu_cortexm vitaemu_motion_sensors vitaemu_hw)

add_library(vitaemu_ge STATIC
    src/hw/psp/ge.cpp
    src/hw/psp/ge_vertex.cpp
    src/hw/psp/ge_draw.cpp
    src/hw/psp/ge_texture.cpp)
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
    src/machine/cmep_machine.cpp
    src/machine/vita_machine.cpp
    src/machine/audio_path.cpp
    src/machine/adapter_driver.cpp
    src/machine/card_check.cpp
    src/machine/stage0.cpp
    src/machine/run_command.cpp src/machine/sleeping_console.cpp src/machine/input_script.cpp src/machine/pace.cpp src/machine/plugs.cpp)
target_link_libraries(vitaemu_machine PUBLIC vitaemu_hw vitaemu_mep vitaemu_arm vitaemu_boot vitaemu_ernie vitaemu_psp vitaemu_motion vitaemu_usb_host)

# The PC's end of the emulated USB cable.
add_library(vitaemu_usb_host STATIC
    src/host/usb/usb_host.cpp
    src/host/usb/mtp_pipe.cpp)
target_link_libraries(vitaemu_usb_host PUBLIC vitaemu_core)

# This PC's loopback sockets.
add_library(vitaemu_net STATIC
    src/host/net/net_socket.cpp)
target_link_libraries(vitaemu_net PUBLIC vitaemu_core $<$<PLATFORM_ID:Windows>:ws2_32>)

# The network behind the console's adapter. No sockets in it.
add_library(vitaemu_router STATIC
    src/host/net/packets.cpp src/host/net/router.cpp src/host/net/router_tcp.cpp src/host/net/router_udp.cpp
    src/host/net/name_filter.cpp src/host/net/test_host.cpp src/host/net/net_record.cpp)
target_link_libraries(vitaemu_router PUBLIC vitaemu_core)

# The way out of that network, with sockets.
add_library(vitaemu_outside STATIC
    src/host/net/outside.cpp)
target_link_libraries(vitaemu_outside PUBLIC vitaemu_core $<$<PLATFORM_ID:Windows>:ws2_32> $<$<PLATFORM_ID:Windows>:iphlpapi>)

# The console's MTP carried to QCMA over them.
add_library(vitaemu_usb_bridge STATIC
    src/host/usb/qcma_bridge.cpp)
target_link_libraries(vitaemu_usb_bridge PUBLIC vitaemu_net)

# A development kit's network plug, and what the program at its other end needs.
add_library(vitaemu_kit STATIC
    src/host/kit/kit_files.cpp
    src/host/kit/kit_loader.cpp
    src/host/kit/kit_port.cpp
    src/host/kit/kit_run.cpp
    src/host/kit/kit_text.cpp)
target_link_libraries(vitaemu_kit PUBLIC vitaemu_net vitaemu_hw)

add_executable(vitaemu tools/vitaemu/main.cpp tools/vitaemu/speaker.cpp tools/vitaemu/window.cpp)
target_link_libraries(vitaemu PRIVATE vitaemu_machine vitaemu_kit vitaemu_router vitaemu_outside vitaemu_usb_bridge vitaemu_usb_folder $<$<PLATFORM_ID:Windows>:winmm>)

# A faster vitaemu, which tools/fast-build.ps1 makes: built to record, run once, and built again with the record.
# Only the parts that every run spends its time in take part, as the linker makes small and slow what the
# record does not reach: a film or a game may need it.
set(VITAEMU_PROFILE "" CACHE STRING "record, use, or nothing: see tools/fast-build.ps1")
if(VITAEMU_PROFILE)
    if(NOT MSVC OR NOT VITAEMU_PROFILE MATCHES "^(record|use)$")
        message(FATAL_ERROR "VITAEMU_PROFILE is \"record\" or \"use\", with Visual Studio")
    endif()
    foreach(library unicorn unicorn-common arm-softmmu vitaemu_core vitaemu_arm vitaemu_k0r)
        target_compile_options(${library} PRIVATE $<$<AND:$<CONFIG:Release>,$<COMPILE_LANGUAGE:C,CXX>>:/GL>)
    endforeach()
    set_source_files_properties(
        src/cpu/mep/mep.cpp src/cpu/mep/mep_decode.cpp src/cpu/mep/mep_control_bus.cpp
        src/hw/syscon/ernie_board.cpp src/hw/syscon/k0r_registers.cpp src/hw/syscon/k0r_interrupt_unit.cpp
        src/hw/syscon/k0r_timers.cpp src/hw/syscon/k0r_i2c.cpp src/hw/syscon/k0r_host_link.cpp src/hw/syscon/k0r_adc.cpp
        src/hw/syscon/k0r_serial.cpp src/hw/arm/gic.cpp src/hw/arm/scu.cpp src/hw/arm/pl310.cpp src/hw/arm/global_timer.cpp
        src/hw/soc/soc_timer.cpp src/hw/register_list.cpp src/machine/vita_machine.cpp src/machine/cmep_machine.cpp
        PROPERTIES COMPILE_OPTIONS "$<$<CONFIG:Release>:/GL>")
    set(profile "PGD=${CMAKE_BINARY_DIR}/vitaemu.pgd")
    target_link_options(vitaemu PRIVATE /LTCG /INCREMENTAL:NO /OPT:REF /OPT:ICF
                        $<IF:$<STREQUAL:${VITAEMU_PROFILE},record>,/GENPROFILE:${profile},/USEPROFILE:${profile}>)
    get_filename_component(compiler_directory "${CMAKE_CXX_COMPILER}" DIRECTORY)
    add_custom_command(TARGET vitaemu POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
                       "${compiler_directory}/pgort140.dll" $<TARGET_FILE_DIR:vitaemu>)
endif()

# The bench for the PSP hardware: our own programs only; the window is vitaemu's.
add_executable(vitaemu-psp tools/vitaemu-psp/main.cpp tools/vitaemu/window.cpp)
target_include_directories(vitaemu-psp PRIVATE tools/vitaemu)
target_link_libraries(vitaemu-psp PRIVATE vitaemu_psp $<$<PLATFORM_ID:Windows>:winmm>)

add_executable(vitaemu-kit tools/vitaemu-kit/main.cpp)
target_link_libraries(vitaemu-kit PRIVATE vitaemu_kit)

add_executable(vitaemu-fw tools/vitaemu-fw/main.cpp)
target_link_libraries(vitaemu-fw PRIVATE vitaemu_boot)

enable_testing()
add_executable(vitaemu_tests tests/tests.cpp tests/tests_m2.cpp tests/tests_m3.cpp tests/tests_mep.cpp
    tests/tests_hw.cpp tests/tests_gic.cpp tests/tests_machine.cpp tests/tests_storage_hw.cpp tests/tests_syscon.cpp tests/tests_secure.cpp
    tests/tests_arm.cpp tests/tests_skbl.cpp tests/tests_syscon_update.cpp tests/tests_k0r.cpp tests/k0r_cases.cpp tests/tests_ernie.cpp
    tests/tests_gpu.cpp tests/tests_gpu_events.cpp tests/tests_gpu_units.cpp tests/tests_gpu_time.cpp
    tests/tests_gpu_transfer.cpp tests/tests_gpu_textures.cpp tests/tests_usse.cpp tests/tests_gpu_draw.cpp
    tests/tests_board.cpp
    tests/tests_sound.cpp
    tests/tests_display.cpp
    tests/tests_hdmi.cpp
    tests/tests_msif.cpp
    tests/tests_sd_adapter.cpp
    tests/tests_venezia.cpp tests/tests_mep_runs.cpp tests/tests_ivc2.cpp tests/tests_video.cpp tests/tests_m4v.cpp tests/tests_avcenc.cpp tests/tests_vip.cpp tests/tests_vip_bits.cpp tests/tests_vip_firmware.cpp tests/tests_dmac_driver.cpp tests/tests_devkit.cpp tests/tests_kit.cpp
    tests/tests_venezia_sound.cpp tests/tests_venezia_jpeg.cpp tests/tests_venezia_video.cpp tests/tests_venezia_voice.cpp tests/tests_venezia_synthesis.cpp
    tests/tests_allegrex.cpp
    tests/tests_vfpu.cpp
    tests/tests_psp.cpp
    tests/tests_ge.cpp tests/tests_kirk.cpp
    tests/tests_psp_bench.cpp tests/tests_psp_kernel.cpp tests/tests_h264.cpp
    tests/tests_cortexm.cpp tests/tests_motion_chip.cpp tests/tests_motion_sensors.cpp tests/tests_motion_update.cpp
    tests/tests_motion.cpp
    tests/tests_ehci.cpp tests/tests_ohci.cpp tests/tests_lan9500.cpp tests/tests_rtl8152.cpp tests/tests_router.cpp tests/tests_network.cpp
    tests/tests_router_udp.cpp tests/tests_router_tcp.cpp tests/tests_net_record.cpp
    tests/tests_usb_udc.cpp tests/tests_usb_ports.cpp tests/tests_usb_host.cpp tests/tests_usb_bridge.cpp tests/tests_usb_folder.cpp
    tests/tests_vs0patch.cpp tests/tests_console_backup.cpp)
target_link_libraries(vitaemu_tests PRIVATE vitaemu_boot vitaemu_core vitaemu_mep vitaemu_hw vitaemu_machine vitaemu_arm vitaemu_k0r vitaemu_ernie vitaemu_allegrex vitaemu_psp vitaemu_ge vitaemu_kirk vitaemu_h264
        vitaemu_usb_host vitaemu_usb_bridge vitaemu_usb_folder vitaemu_kit vitaemu_motion vitaemu_router vitaemu_outside)

# The motion chip's, a list for each part of it.
set(cortexm_tests
     cortexm_moves_and_arithmetic cortexm_logic_and_shifts cortexm_modified_immediates
     cortexm_bit_fields_and_extends cortexm_multiply_and_divide cortexm_loads_and_stores
     cortexm_literals_and_addresses cortexm_wide_loads_and_stores cortexm_load_and_store_several
     cortexm_push_pop_and_sp cortexm_load_and_store_double cortexm_conditions
     cortexm_branches_and_calls cortexm_if_then cortexm_unknown_encodings cortexm_faults
     cortexm_code_in_ram_and_flash cortexm_bit_band cortexm_ends_a_run cortexm_cycles cortexm_slices
     cortexm_entry_and_return cortexm_interrupted_if_then cortexm_priorities_and_nesting
     cortexm_pending_together cortexm_lines_and_masks cortexm_primask_in_a_handler
     cortexm_bad_returns cortexm_systick cortexm_wait_for_interrupt cortexm_wait_for_event
     cortexm_deep_sleep cortexm_system_control cortexm_unknown_registers cortexm_walk_images)

# Its peripherals.
set(motion_chip_tests
    motion_chip_clocks motion_chip_gates motion_chip_loader motion_chip_unknown motion_chip_gpio motion_chip_exti motion_chip_sampling
    motion_chip_spi_frame motion_chip_spi_lengths motion_chip_i2c_write motion_chip_i2c_read motion_chip_i2c_nobody
    motion_chip_flash motion_chip_watchdog motion_chip_stop motion_chip_reset motion_chip_serial)

# Pose, sensors, calibration.
set(motion_sensors_tests
    motion_counts_at_rest motion_counts_turning motion_turns_there motion_yaw_short_way motion_axes_in_the_room motion_same_in_any_slices
    motion_shakes motion_rounding_and_ends motion_compass_sequence motion_compass_without_power
    motion_compass_unknown_register motion_calibration_blocks
    )

# Package, console folder, controls.
set(motion_update_tests
    motion_update_parses motion_update_refuses motion_flash_layout motion_console_folder motion_script motion_drag
    motion_update_real
    )

# The network, a list for each part of it.
set(ohci_tests
    ohci_port ohci_handover ohci_control ohci_bulk ohci_errors ohci_done_queue ohci_frames ohci_periodic ohci_unknown
    usb_hub_ports usb_hub_speeds usb_hub_unknown
    )
set(ehci_tests
    ehci_port ehci_async ehci_enumerate ehci_budget ehci_unknown ehci_unplug ehci_idle
    )

set(lan9500_tests
    lan9500_descriptors lan9500_start lan9500_eeprom lan9500_phy lan9500_send
    lan9500_receive lan9500_filter lan9500_queue lan9500_full_speed lan9500_unknown lan9500_power)

set(rtl8152_tests
    rtl8152_descriptors rtl8152_registers rtl8152_start rtl8152_phy rtl8152_send rtl8152_receive
    rtl8152_filter rtl8152_queue rtl8152_gate rtl8152_full_speed rtl8152_unknown rtl8152_power)

set(router_tests
    router_arp router_dhcp router_dhcp_broken router_icmp router_udp router_fragments router_dns router_timing router_drops router_garbage
    )

set(router_udp_tests
    name_filter router_udp_refused router_udp_forward router_udp_expiry router_udp_limits router_udp_garbage
    router_udp_through router_names_refused router_names_forwarded router_names_strangers router_names_timeouts
    outside_refusal outside_connect outside_streams outside_resets outside_closing
    outside_datagrams)

set(router_tcp_tests
    router_tcp_open router_tcp_data router_tcp_receive router_tcp_zero_window router_tcp_close_console
    router_tcp_close_outside router_tcp_reset router_tcp_limits router_tcp_soak router_tcp_garbage router_tcp_test_host router_tcp_page)

set(network_tests
    network_plug network_hub network_refused)

set(net_record_tests
    net_record_file net_record_end net_replay net_replay_alarms net_replay_differences net_replay_missing
    net_replay_sessions net_replay_order net_replay_killed net_record_cut net_replay_trace net_replay_unasked net_record_broken net_record_garbage net_record_paths
    )

# What an update adds to vs0.
set(vs0patch_tests
    vs0_tar vs0_chmod_list vs0_unpack fat16_write fat16_read fat16_modes fat16_refuses fat16_interrupted vs0_apply vs0_real_365)

foreach(t
        ${ehci_tests} ${ohci_tests} ${lan9500_tests} ${rtl8152_tests} ${router_tests} ${router_udp_tests} ${router_tcp_tests} ${net_record_tests} ${network_tests}
        ${cortexm_tests} ${motion_chip_tests} ${motion_sensors_tests} ${motion_update_tests} ${vs0patch_tests}
        motion_device_info motion_samples motion_sleep motion_blocks motion_slices
        bytes_bounds aes_cbc aes_ctr inflate_roundtrip
        keys_parse
        pup_names pup_truncated
        sce_roundtrip sce_no_matching_key sce_empty_section
        slb2_parse slsk_roundtrip slsk_wrong_key
        unpack_failures unpack_join
        golden_365 golden_400
        aes_ecb hmac_sha256 random_seeded rsa_roundtrip
        sha1_vectors keys_page_parse keys_page_syscon_update keys_page_errors keys_page_real
        syscon_update_decrypts syscon_update_wrong_key syscon_update_bad_layout syscon_flash_image_built syscon_update_real unpack_syscon_updates
        blockdev_memory blockdev_file held_file crash_report_names_the_place blockdev_overlay
        mbr_roundtrip mbr_rejects layout_basic
        idstorage_table smi_roundtrip idstorage_defaults
        console_create console_save_load console_dip_switches console_cp_words console_memory_card console_install_version
        personalise_roundtrip loader_checks_pass loader_checks_fail slsk_limits loader_real_365
        slb2_replace unpack_memory_matches_disk volume_fat16 volume_exfat volume_files install_synthetic install_errors install_is_safe
        stage0_synthetic stage0_365
        image_constants_lookup image_constants_unknown image_constants_real_365 image_constants_real_cex
        aes_cmac_vectors aes_xts_vectors
        console_keys_derive leaf_section_roundtrip snvs_seal_open console_format2 console_format1_refused
        install_unknown_loader console_data_real_365
        console_backup_reads console_backup_refuses console_from_backup console_from_backup_online_if_told memory_card_needs_contents
        second_loader_refuses_made_up_token second_loader_takes_own_token
        ram_costs_what_it_uses bus_ram_alias bus_device bus_unmapped bus_overlap_throws bus_blocks scheduler_order
        diag_mask diag_stuck_wait diag_stop_report diag_stale_read diag_accesses_name_processor diag_stuck_wait_bounded diag_busy_between_looks diag_mask_straddle
        bus_last_mapping scheduler_first_due diag_busy_without_reads
        install_refuses_unknown_loader
        keyring_initial_flags keyring_commit keyring_command keyring_readout keyring_resets
        bigmac_memset_copy bigmac_copy_to_dma_keyring bigmac_aes_vectors bigmac_cmac_vectors bigmac_sha_hmac_vectors bigmac_slot_rules bigmac_unknown_stops bigmac_rng_masked bigmac_review_fixes bigmac_aes_ctr gpio_output_edge_on_direction
        emmc_card_identification emmc_card_ext_csd emmc_card_not_an_sd_card emmc_card_switch_and_status emmc_card_reads emmc_card_unknown_stops
        sdif_reset_and_clock sdif_command_status_bits sdif_pio_read sdif_adma_read sdif_adma_bad_table sdif_unknown_register_stops
        syscon_packet_format syscon_version_and_info syscon_two_phase syscon_nvs_and_scratchpad_reads syscon_bad_requests
        syscon_unknown_command syscon_power_off_ends_run syscon_traces_lengths_only spi_fifo_registers spi_transfer_on_request_line
        crypto_mod_exp bignum_modexp_sequence bignum_bad_use bignum_takes_time
        syscon_handshake_0b syscon_handshake_0f_and_snvs syscon_handshake_traces
        machine_syscon_over_spi ddrc_table_readback ddrc_channel_states ddrc_mode_registers ddrc_unknown_register_stops
        pervasive_bus_idle_handshake emmc_engine_status_reads_zero
        stage0_boot_parameters_normal_boot timer_compare_not_above_count stuck_wait_sees_poll_with_delay stuck_wait_ignores_changing_value stuck_wait_allows_long_delay
        pervasive_readback pervasive_live gpio_pins uart_text cmep_io_words
        key_policy_commands_order swap_smi_modulus_cases machine_memory_map machine_guest_sequence
        machine_stage0_synthetic machine_trace_masked machine_stage0_smi_swap second_loader_reaches_success run_command_synthetic run_command_exit_status run_command_until run_command_arm_trace
        mailbox_arm_words mailbox_arm_side mailbox_second_word mailbox_unused_words cmep_control_registers soc_timer_counts soc_timer_interrupts soc_timer_unknown_settings soc_timer_repeats_without_limit vita_machine_alarm bigmac_channel_word machine_int8_wakes_sleeper machine_idle_vs_waiting machine_cmep_reset machine_stage0_reload_synthetic
        machine_stage0_reload_refusals secure_kernel_handover_state
        run_command_arm_fresh input_script_reads input_script_fingers input_script_headphones mouse_is_fingers gamepad_joins_keys gamepad_xbox gamepad_sony pace_follows_the_clock run_command_tells_its_time connector_takes_one_plug run_command_ends_in_time sleeping_console_file run_command_counts_core_0 secure_kernel_refuses_wrong_state secure_kernel_refuses_wrong_flags
        second_loader_fails_on_other_console second_loader_rejects_unsealed_console second_loader_sd_mode_is_one_bit syscon_keyset_matches_image stage3_traces_masked
        mep_moves_arith mep_load_store mep_branches mep_optional_groups mep_ctrl_regs mep_unknown_stops mep_fetch_fault mep_code_at_hand mep_runs_core mep_runs_bundles mep_runs_swapped_lanes mep_runs_from_zero mep_decode_total
        mep_stuck_wait mep_trace_masked mep_exception_ri mep_exception_zdiv mep_swi mep_irq_basic mep_irq_priority mep_irq_active_number
        k0r_table_counts k0r_table_rows k0r_reset k0r_transfers k0r_arithmetic k0r_bits k0r_flow k0r_skips k0r_every_opcode_has_a_case k0r_interrupt_entry k0r_interrupt_levels k0r_interrupt_holds k0r_halt k0r_brk_and_ff k0r_same_in_slices k0r_real_start k0r_register_devices k0r_addresses k0r_stops k0r_rom_call
        nvs_journal_layout nvs_journal_reads_back kept_ram_layout k0r_register_table k0r_interrupt_registers k0r_pin_edges
        k0r_timer_repeats k0r_timer_counts_once k0r_timer_stop_and_restart k0r_timer_refusals k0r_timer_channels_1_and_4 ernie_plain_registers k0r_rtc k0r_i2c_nobody k0r_i2c_transfer power_chips
        flash_library_commands flash_library_refusals flash_mode_sequence
        k0r_link_byte k0r_link_dma k0r_link_refusals ernie_link_lines ernie_ports ernie_clock_start ernie_tick_wakes_halt ernie_event_at_the_edge_of_halt ernie_button ernie_stops ernie_bad_input ernie_kept_ram
        ernie_real_button_up ernie_real_button_held ernie_real_same_twice ernie_real_journal ernie_real_commands ernie_real_no_lcd_board ernie_real_battery ernie_real_connector ernie_real_controls ernie_real_touch ernie_real_headphones ernie_real_sticks ernie_real_start_buttons ernie_real_sleep ernie_real_state state_both_ways ernie_machine_sleep ernie_real_restart ernie_real_kept_clock ernie_real_too_early ernie_real_sealed ernie_machine_power ernie_machine_restart ernie_machine_frame
        battery_cell ernie_real_charge
        mep_repeat_basic mep_repeat_tail_branch mep_repeat_context_switch mep_sleep_wake mep_timer mep_cfg_vector_base
        arm_runs_counted arm_clocks arm_thumb_it_block_counts arm_counts_at_any_length arm_long_chains arm_shorter_forms_apart arm_ram_then_device arm_code_on_two_pages arm_turns_end_at_branches arm_address_spaces_kept arm_it_block_return_to_arm arm_shares_ram arm_bus_device_access arm_end_run arm_unmapped_stops
        arm_reset_state arm_exceptions_to_guest arm_trustzone arm_lines_and_sleep arm_thumb2_vfp_neon
        arm_mmu_short_descriptors arm_ldrex_strex arm_strex_same_register arm_impdef_registers arm_domain_register_aliases arm_cache_ops_accepted arm_exception_storm_ends
        arm_unmodelled_sysreg_stops arm_kernel_registers_are_there arm_performance_monitor arm_performance_monitor_alone arm_performance_events arm_performance_refusals arm_debug_events arm_debug_refusals arm_shared_code arm_shared_cold_start arm_shared_breakpoint arm_code_memory_is_full
        arm_wfe_event_register arm_sev_reported arm_wfe_encodings arm_events_in_it_block arm_wfe_interrupts
        arm_code_dropped_on_invalidate arm_code_dropped_across_pages arm_code_of_each_memory arm_code_dropped_through_alias arm_code_dropped_in_own_block arm_code_dropped_when_mixed arm_code_of_remapped_page arm_stores_to_code
        arm_shared_maintenance_reported arm_fresh_mode
        arm_core_number arm_sctlr_fixed_bits arm_mmu_on_unmapped arm_section_outlives_its_table arm_mmu_large_page arm_preload_engine_idle
        gpu_events_numbers gpu_events_tests_and_calls gpu_events_memory gpu_events_registers gpu_events_programs gpu_events_tasks gpu_events_ends
        gpu_units_start gpu_units_answers gpu_units_unknown gpu_units_timer gpu_units_page_lists gpu_units_copy gpu_units_pages gpu_units_device_pages gpu_units_scene
        gpu_view gpu_half_floats gpu_workers gpu_programs_known gpu_kept_tiles gpu_pds gpu_usse_arithmetic gpu_usse_slopes gpu_usse_pack_and_bits gpu_usse_blend
        gpu_usse_functions gpu_usse_repeats gpu_usse_pairs gpu_usse_branches gpu_usse_memory gpu_usse_textures gpu_usse_texture_forms gpu_usse_fixed_point gpu_usse_fixed_sums gpu_usse_four_bytes gpu_usse_packs_as_measured gpu_usse_shorts gpu_usse_local_memory gpu_usse_byte_tests gpu_usse_unknown
        gpu_texture_layouts gpu_texture_formats gpu_texture_planes gpu_texture_sampling gpu_texture_levels gpu_texture_eight_agree gpu_texture_changes gpu_usse_lanes_agree gpu_usse_eights_agree gpu_usse_special_values gpu_usse_moved_halves gpu_usse_which_core gpu_usse_settled gpu_usse_powers gpu_shader_floats gpu_corner_reciprocal gpu_lanes gpu_picture gpu_picture_same_every_way gpu_picture_again gpu_kept_tiles_limit gpu_picture_over_itself gpu_picture_only_places gpu_picture_copies gpu_picture_samples gpu_samples_mean gpu_picture_interpolates gpu_picture_coordinates gpu_picture_formats gpu_picture_depth_and_clip gpu_picture_cut gpu_picture_behind_the_eye gpu_picture_unknown gpu_microkernel gpu_queue_order gpu_picture_apart gpu_picture_apart_textures gpu_picture_apart_small gpu_picture_many_vertices gpu_picture_vertex_texture gpu_picture_vertex_registers gpu_picture_one_colour gpu_picture_unseen_texture gpu_picture_apart_fails ram_gate_waits
        gpu_texture_failed_later gpu_texture_forgotten_meanwhile
        gpu_transfer_copy gpu_transfer_formats gpu_transfer_yuv gpu_transfer_layouts gpu_transfer_key gpu_transfer_fill gpu_transfer_halve
        gpu_transfer_unknown gpu_transfer_order gpu_transfer_kick
        gpu_time_as_measured gpu_time_vertices_fetched gpu_parts_together gpu_time_of_pictures gpu_time_kick
        gpu_texture_numbers gpu_texture_as_they_are gpu_texture_mixing gpu_texture_levels_of_floats gpu_texture_gamma gpu_texture_queries gpu_texture_blocks gpu_texture_pvrt gpu_texture_pvrt_second gpu_yuv_lines gpu_texture_yuv gpu_texture_copies gpu_texture_cubes gpu_texture_borders
        gpu_usse_whole_numbers gpu_usse_selects gpu_usse_kill gpu_usse_whole_mads
        gpu_picture_unknown_words gpu_picture_discard_and_depth_replace gpu_picture_depth_in_memory
        gpu_picture_mask_and_visibility gpu_picture_two_sides_and_bias gpu_picture_lines gpu_picture_lines_values gpu_picture_lines_unknown gpu_picture_outlines gpu_picture_points gpu_picture_centroids gpu_picture_sprites gpu_picture_depth_kept gpu_picture_texture_fetch gpu_picture_surfaces gpu_surface_packs gpu_picture_packed gpu_picture_two_samples gpu_picture_samples_depth gpu_picture_no_viewport gpu_picture_memory_set_and_link
        i2c_talks spi_master_transfers oled_panel_commands touch_panel_registers audio_codec_registers audio_codec_records audio_codec_hears_headset microphone_plays_file dmac_copies_and_fills dmac_ciphers_and_hashes dmac_counter_mode dmac_des dmac_cmac dmac_chains_ciphers dma_keyring_words dmac_paces_sound sound_track_places_and_mixes sound_file_is_wav sound_line_is_a_fifo sound_line_changes_the_rate audio_mixer_gains audio_mixer_unknown audio_codec_volumes sound_goes_its_way sound_records sound_rates vita_machine_sound clock_generator_registers camera_sensor_registers camera_port_fills_buffers register_list_starts register_list_refreshes
        png_layout picture_formats picture_from_the_vip picture_rearranged picture_by_macroblocks iftu_planes iftu_glance iftu_quick_planes iftu_inverted iftu_converts iftu_matrices iftu_kinds iftu_fields iftu_places iftu_colours iftu_as_on_a_kit iftu_fields_as_on_a_kit iftu_values dsi_timing venezia_cores venezia_locks venezia_stops
        venezia_counters venezia_long_turns venezia_mp3 venezia_aac venezia_atrac9 venezia_atrac9_books venezia_jpeg venezia_jpeg_progressive venezia_jpeg_in_pieces venezia_jpeg_colours venezia_jpeg_encoder venezia_h264 venezia_mpeg4 venezia_encoder venezia_encoder_as_measured venezia_encoder_overflows venezia_celp venezia_silk venezia_echo venezia_firmware_counters venezia_ngs_generator venezia_ngs_player venezia_ngs_effects venezia_ngs_pitch venezia_ngs_reverb venezia_ngs_patches
        sound_over_hdmi hdmi_registers hdmi_hot_plug hdmi_interrupt_enables hdmi_without_hdcp hdmi_shows hdmi_range hdmi_monitor hdmi_in_the_machine hdmi_script memory_stick_sizes memory_stick_answers memory_stick_not_modelled memory_stick_power_class memory_stick_sleeps memory_stick_formats msif_registers msif_packets msif_programs msif_reads_sectors memory_stick_writes msif_writes_sectors msif_driver_writes
        pervasive_memory_card memory_stick_in_the_machine memory_stick_script sd_card_begins sd_card_reads sd_card_writes adapter_wiring adapter_packets adapter_straight adapter_driver adapter_in_the_machine adapter_driver_source adapter_driver_put adapter_driver_code sd_card_in_the_slot sd_card_script card_check_found card_media_key_derivation card_media_mac_reference card_auth_mac_challenge card_authenticates card_presents_certificate card_is_the_extended_kind card_challenges_repeat card_from_file card_out_of_turn card_seed_from_module card_seed_matches_firmware pixel_clocks dsi_clock_of_the_mode
        scene_directions camera_sees_the_scene camera_exposes
        video_intra video_between video_bits video_stops video_hardly_there avcenc_bins avcenc_cabac avcenc_cavlc
        mep_swapped_lanes mep_own_vectors mep_control_registers
        allegrex_decode_table allegrex_arithmetic allegrex_shifts_and_fields allegrex_multiply_divide allegrex_branches allegrex_load_store
        allegrex_unknown_stops allegrex_fpu_arithmetic allegrex_fpu_rounding allegrex_fpu_convert allegrex_fpu_compare allegrex_fpu_exceptions
        allegrex_cop0 allegrex_exceptions allegrex_exception_delay_slot allegrex_privileges allegrex_interrupts allegrex_timer allegrex_reset_nmi
        allegrex_code_cache allegrex_same_run
        vfpu_register_names vfpu_loads_and_moves vfpu_arithmetic vfpu_prefixes vfpu_compare_and_move
        vfpu_conversions vfpu_matrices vfpu_functions vfpu_control_and_stops
        psp_memories psp_refusals psp_system psp_power psp_lines psp_timers psp_timer_poll psp_system_time psp_line_timer psp_dma psp_display psp_sleep_counts psp_in_step
        psp_picture_to_arm psp_ports psp_regbus_reset psp_serial
        psp_bench_elf psp_bench_bars psp_bench_cube psp_bench_cube_vfpu psp_bench_call_arm psp_ge_joined psp_ge_stops
        psp_kernel_without_keys psp_kernel_starts psp_kernel_drivers psp_kernel_clocks
        ge_lists ge_branches ge_commands ge_shapes ge_depth_and_formats ge_vertex_formats ge_transform ge_lights
        ge_textures ge_sampling ge_pixels ge_transfer ge_render_to_texture ge_curves ge_workers ge_workers_when_needed
        kirk_phases_and_interrupt kirk_hash_and_random kirk_key_commands kirk_command1 kirk_command1_signed
        kirk_command2 kirk_command3 kirk_command10 kirk_command16 kirk_command18 kirk_own_keys
        kirk_elliptic kirk_missing_keys kirk_stops
        debug_sdio_short_out debug_sdio_long_out debug_sdio_in debug_sdio_both_ways debug_sdio_interrupts debug_sdio_unknown_stops
        debug_sdio_packets cp_says_down cp_echoes cp_answers_cpup cp_clock_set cp_unknown_cpup_stops cp_takes_notices cp_says_up cp_kit_sleeps cp_passes_packets
        kit_packets_split kit_port_local_only kit_port_connects kit_port_bad_packet kit_tool_text kit_tool_starts_text kit_tool_runs drfp_reads drfp_pieces drfp_stays_inside drfp_writes drfp_read_only drfp_directories drfp_unknown_code loadp_spawn_packet
        dmac_from_debug_sdio dmac_to_debug_sdio perf_monitor_timebase perf_monitor_marks global_timer_counts global_timer_comparators
        vip_cores vip_long_turns vip_timer_clocks vip_mailbox vip_dma_plain vip_dma_columns vip_dma_fill vip_turned_view vip_timer_and_kept vip_interrupt_levels vip_timer_interrupt vip_unit_slots vip_rests
        vip_second_firmware vip_second_firmware_broken vip_second_firmware_fields vip_second_firmware_pairs dmac_driver_ciphers dmac_driver_hashes
        vip_scanner vip_bits_reads vip_bits_parameters vip_bits_slice_header vip_bits_slice_data vip_bits_stops
        ivc2_elements ivc2_flags ivc2_shuffles ivc2_accumulators ivc2_products ivc2_slots ivc2_bundles ivc2_mode_changes
        ivc2_memory ivc2_rings ivc2_pitch_shifter ivc2_stops bit_reader_moves_bits bit_reader_watches_zeros bit_reader_instruction
        m4v_intra m4v_predicts m4v_dc_as_tcoef m4v_inter m4v_short_header m4v_stops m4v_reset
        sdif_writes sdif_takes_time scratch_block_device soc_timer_modes soc_timer_clocks gpio_interrupts gpio_level_interrupts gic_edges gic_private_edge gic_clear_pending k0r_adc k0r_multiplier k0r_serial snvs_package_versions
        gic_registers gic_unaligned gic_views gic_delivery gic_preemption gic_sgi gic_pending gic_special_ids gic_bad_end gic_end_after_reset
        scu_registers pl310_registers register_list_kinds pervasive_bus_operations pervasive_usb_ports pervasive_kept_words pervasive_told pervasive_skbl_registers
        ddrc_second_controller gpio_arm_side uart_idle_status pervasive_arm_side pervasive_storage_controllers
        vita_machine_four_cores_start vita_machine_sev_wakes vita_machine_barrier vita_machine_meeting vita_machine_close_turns vita_machine_looked vita_machine_event_for_nobody vita_machine_woken_together vita_machine_arm_clock vita_machine_deadlock_reported
        vita_machine_code_rewritten vita_machine_tlb_broadcast vita_machine_repeating_event_ends
        vita_machine_soc_map vita_machine_debug_sdio vita_machine_set_up_blocks vita_machine_memory_map vita_machine_video_ram vita_machine_vip vita_machine_venezia_clock vita_machine_usb vita_machine_usb_hosts vita_machine_arm_reads_emmc vita_machine_whole_dram vita_machine_arm_held_until_release vita_machine_progress_from_arm
        vita_machine_interleave_repeatable vita_machine_slice_with_cmep_awake vita_machine_clock vita_machine_cmep_handshake vita_machine_cmep_image_refused
        vita_machine_sgi_wakes vita_machine_mailbox_interrupt vita_machine_second_mailbox vita_machine_gic_worlds vita_machine_timer vita_machine_dmac_keyring_masked vita_machine_records vita_machine_unmodelled_register_stops
        vita_machine_cmep_line_in_time
        vita_machine_arm_stuck_wait vita_machine_all_asleep vita_machine_psp vita_machine_psp_words vita_machine_psp_driver
        skbl_reaches_83 skbl_silent_console skbl_starts_secure_kernel kernel_starts kernel_starts_silent kernel_shows_logo kernel_second_boot kernel_finds_adapter kernel_finds_hub kernel_finds_realtek kernel_finds_realtek_hub kernel_refuses_memory_stick kernel_memory_card_authenticates kernel_takes_sd_card kernel_passes_over_adapter kernel_uses_adapter card_seed_from_emmc skbl_repeatable
        vita_machine_psp_again
        skbl_slice_1 skbl_slice_16 skbl_slice_4096 skbl_fresh skbl_syscon_model skbl_same_run run_command_real_to_a9 kit_text_real_365 console_sleeps_between_runs
        h264_transforms h264_cavlc_round_trip h264_cabac_engine h264_cabac_tables h264_field_pictures h264_macroblock_pairs h264_field_deblocking h264_entropy_macroblocks h264_intra_modes
        h264_sub_pixels h264_p_and_b h264_deblocking h264_broken_slices
        usb_ports_ehci usb_ports_ohci usb_ports_unknown udc_unknown_stops udc_commands udc_enumerates udc_bulk_in udc_bulk_out udc_stall_and_reset udc_unplug
        usb_host_enumerates usb_host_nak usb_host_stranger usb_host_unplug usb_host_frames mtp_pipe_split mtp_pipe_event mtp_pipe_stall mtp_pipe_malformed mtp_pipe_repeatable
        net_socket_loopback qcma_bridge_session qcma_bridge_refused qcma_bridge_large qcma_bridge_malformed
        folder_host_connects folder_host_lists folder_host_sends_object folder_host_receives_object folder_host_mixed_lists folder_host_flat folder_host_cannot_write folder_host_unknown_event folder_host_paths folder_host_repeatable folder_host_parsers)
    add_test(NAME ${t} COMMAND vitaemu_tests ${t})
    set_tests_properties(${t} PROPERTIES TIMEOUT 300)
    set_tests_properties(${t} PROPERTIES SKIP_RETURN_CODE 77)
endforeach()
# The tool itself: what it refuses before it opens anything.
add_test(NAME vitaemu_rejects_unknown_options
         COMMAND ${CMAKE_COMMAND} -DVITAEMU=$<TARGET_FILE:vitaemu> -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/vitaemu_options.cmake)
set_tests_properties(vitaemu_rejects_unknown_options PROPERTIES TIMEOUT 300)
# These run the real firmware slowly, or more than once.
set_tests_properties(kernel_starts kernel_starts_silent kernel_shows_logo kernel_second_boot kernel_finds_adapter kernel_finds_hub kernel_finds_realtek kernel_finds_realtek_hub kernel_refuses_memory_stick kernel_memory_card_authenticates kernel_takes_sd_card kernel_passes_over_adapter kernel_uses_adapter skbl_repeatable skbl_slice_1 skbl_slice_16 skbl_slice_4096 skbl_fresh skbl_syscon_model run_command_real_to_a9 kit_text_real_365 console_sleeps_between_runs
                     PROPERTIES TIMEOUT 1800)
# Each of these boots once and leaves a digest of its run; skbl_same_run compares them.
set(digest_tests kernel_starts skbl_repeatable skbl_slice_1 skbl_slice_16 skbl_slice_4096 skbl_fresh)
file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/digests)
set_tests_properties(${digest_tests} PROPERTIES FIXTURES_SETUP skbl_digests)
set_tests_properties(skbl_same_run PROPERTIES FIXTURES_REQUIRED skbl_digests)
set_tests_properties(${digest_tests} skbl_same_run
                     PROPERTIES ENVIRONMENT VITAEMU_DIGEST_DIR=${CMAKE_BINARY_DIR}/digests)
