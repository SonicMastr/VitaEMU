// Shared by the test files.
#pragma once

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <stdexcept>
#include <string>

#include "common/bytes.h"

using vitaemu::Bytes;
using vitaemu::ByteSpan;

struct TestFailure : std::runtime_error {
    using std::runtime_error::runtime_error;
};
struct TestSkip : std::runtime_error {
    using std::runtime_error::runtime_error;
};

#define CHECK(cond)                                                                                  \
    do {                                                                                             \
        if (!(cond))                                                                                 \
            throw TestFailure(std::string(__FILE__) + ":" + std::to_string(__LINE__) + ": " #cond); \
    } while (0)

template <typename E, typename F>
bool throws(F&& f) {
    try {
        f();
    } catch (const E&) {
        return true;
    }
    return false;
}

inline Bytes hex(const char* s) {
    Bytes out;
    for (std::size_t i = 0; s[i] && s[i + 1]; i += 2)
        out.push_back(static_cast<std::uint8_t>(std::stoul(std::string(s + i, 2), nullptr, 16)));
    return out;
}

inline void put(Bytes& out, std::size_t off, ByteSpan data) {
    if (out.size() < off + data.size())
        out.resize(off + data.size());
    std::memcpy(out.data() + off, data.data(), data.size());
}


inline std::filesystem::path scratch_dir(const std::string& name) {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / ("vitaemu_test_" + name);
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

inline std::string env_or_skip(const char* name) {
    const char* value = std::getenv(name);
    if (!value || !*value)
        throw TestSkip(std::string(name) + " is not set");
    return value;
}

void register_console_backup_tests(std::map<std::string, std::function<void()>>& tests);
void register_vs0patch_tests(std::map<std::string, std::function<void()>>& tests);
void register_psp_bench_tests(std::map<std::string, std::function<void()>>& tests);
void register_psp_kernel_tests(std::map<std::string, std::function<void()>>& tests);
void register_m2_tests(std::map<std::string, std::function<void()>>& tests);
void register_m3_tests(std::map<std::string, std::function<void()>>& tests);
void register_mep_tests(std::map<std::string, std::function<void()>>& tests);
void register_mep_run_tests(std::map<std::string, std::function<void()>>& tests);
void register_hw_tests(std::map<std::string, std::function<void()>>& tests);
void register_gic_tests(std::map<std::string, std::function<void()>>& tests);
void register_machine_tests(std::map<std::string, std::function<void()>>& tests);
void register_storage_hw_tests(std::map<std::string, std::function<void()>>& tests);
void register_syscon_tests(std::map<std::string, std::function<void()>>& tests);
void register_secure_tests(std::map<std::string, std::function<void()>>& tests);
void register_arm_tests(std::map<std::string, std::function<void()>>& tests);
void register_skbl_tests(std::map<std::string, std::function<void()>>& tests);
void register_syscon_update_tests(std::map<std::string, std::function<void()>>& tests);
void register_k0r_tests(std::map<std::string, std::function<void()>>& tests);
void register_ernie_tests(std::map<std::string, std::function<void()>>& tests);
void register_cortexm_tests(std::map<std::string, std::function<void()>>& tests);
void register_motion_chip_tests(std::map<std::string, std::function<void()>>& tests);
void register_motion_sensors_tests(std::map<std::string, std::function<void()>>& tests);
void register_motion_update_tests(std::map<std::string, std::function<void()>>& tests);
void register_motion_tests(std::map<std::string, std::function<void()>>& tests);
void register_gpu_tests(std::map<std::string, std::function<void()>>& tests);
void register_gpu_event_tests(std::map<std::string, std::function<void()>>& tests);
void register_gpu_unit_tests(std::map<std::string, std::function<void()>>& tests);
void register_gpu_time_tests(std::map<std::string, std::function<void()>>& tests);
void register_gpu_transfer_tests(std::map<std::string, std::function<void()>>& tests);
void register_gpu_texture_tests(std::map<std::string, std::function<void()>>& tests);
void register_usse_tests(std::map<std::string, std::function<void()>>& tests);
void register_gpu_draw_tests(std::map<std::string, std::function<void()>>& tests);
void register_board_tests(std::map<std::string, std::function<void()>>& tests);
void register_display_tests(std::map<std::string, std::function<void()>>& tests);
void register_hdmi_tests(std::map<std::string, std::function<void()>>& tests);
void register_msif_tests(std::map<std::string, std::function<void()>>& tests);
void register_sd_adapter_tests(std::map<std::string, std::function<void()>>& tests);
void register_vip_tests(std::map<std::string, std::function<void()>>& tests);
void register_vip_firmware_tests(std::map<std::string, std::function<void()>>& tests);
void register_dmac_driver_tests(std::map<std::string, std::function<void()>>& tests);
void register_avcenc_tests(std::map<std::string, std::function<void()>>& tests);
void register_venezia_jpeg_tests(std::map<std::string, std::function<void()>>& tests);
void register_venezia_video_tests(std::map<std::string, std::function<void()>>& tests);
void register_venezia_voice_tests(std::map<std::string, std::function<void()>>& tests);
void register_venezia_synthesis_tests(std::map<std::string, std::function<void()>>& tests);
void register_venezia_sound_tests(std::map<std::string, std::function<void()>>& tests);
void register_venezia_tests(std::map<std::string, std::function<void()>>& tests);
void register_video_tests(std::map<std::string, std::function<void()>>& tests);
void register_vip_bits_tests(std::map<std::string, std::function<void()>>& tests);
void register_h264_tests(std::map<std::string, std::function<void()>>& tests);
void register_usb_udc_tests(std::map<std::string, std::function<void()>>& tests);
void register_usb_ports_tests(std::map<std::string, std::function<void()>>& tests);
void register_usb_host_tests(std::map<std::string, std::function<void()>>& tests);
void register_usb_folder_tests(std::map<std::string, std::function<void()>>& tests);
void register_ehci_tests(std::map<std::string, std::function<void()>>& tests);
void register_ohci_tests(std::map<std::string, std::function<void()>>& tests);
void register_lan9500_tests(std::map<std::string, std::function<void()>>& tests);
void register_rtl8152_tests(std::map<std::string, std::function<void()>>& tests);
void register_router_tests(std::map<std::string, std::function<void()>>& tests);
void register_network_tests(std::map<std::string, std::function<void()>>& tests);
void register_router_udp_tests(std::map<std::string, std::function<void()>>& tests);
void register_router_tcp_tests(std::map<std::string, std::function<void()>>& tests);
void register_net_record_tests(std::map<std::string, std::function<void()>>& tests);
void register_usb_bridge_tests(std::map<std::string, std::function<void()>>& tests);
void register_ivc2_tests(std::map<std::string, std::function<void()>>& tests);
void register_devkit_tests(std::map<std::string, std::function<void()>>& tests);
void register_kit_tests(std::map<std::string, std::function<void()>>& tests);
void register_m4v_tests(std::map<std::string, std::function<void()>>& tests);
void register_allegrex_tests(std::map<std::string, std::function<void()>>& tests);
void register_vfpu_tests(std::map<std::string, std::function<void()>>& tests);
void register_psp_tests(std::map<std::string, std::function<void()>>& tests);
void register_ge_tests(std::map<std::string, std::function<void()>>& tests);
void register_kirk_tests(std::map<std::string, std::function<void()>>& tests);
void register_sound_tests(std::map<std::string, std::function<void()>>& tests);
