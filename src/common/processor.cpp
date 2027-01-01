#include "common/processor.h"

#ifdef VITAEMU_AVX512
#include <array>
#include <cstdio>
#include <cstdlib>
#ifdef _MSC_VER
#include <intrin.h>
#endif
#endif

namespace vitaemu {

#ifdef VITAEMU_AVX512
namespace {
bool has_avx512() {
#ifdef _MSC_VER
    std::array<int, 4> info{};
    __cpuid(info.data(), 1);
    constexpr int kOsSaves = 1 << 27;
    constexpr unsigned long long kRegisters = 0xE6;  // of 128, 256 and 512 bits, the 16 more, and the masks
    if (!(info[2] & kOsSaves) || (_xgetbv(0) & kRegisters) != kRegisters)
        return false;
    __cpuidex(info.data(), 7, 0);
    constexpr unsigned kNeeded = 1u << 16 | 1u << 17 | 1u << 28 | 1u << 30 | 1u << 31;  // F, DQ, CD, BW and VL
    return (static_cast<unsigned>(info[1]) & kNeeded) == kNeeded;
#else
    __builtin_cpu_init();
    return __builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512dq") &&
           __builtin_cpu_supports("avx512cd") && __builtin_cpu_supports("avx512bw") &&
           __builtin_cpu_supports("avx512vl");
#endif
}
struct Check {
    Check() {
        if (has_avx512())
            return;
        std::fputs("error: this build of VitaEMU needs a processor with AVX-512; the normal one does not\n", stderr);
        std::_Exit(1);
    }
};
// Before what other files set up, which has AVX-512's instructions already
#ifdef _MSC_VER
#pragma warning(disable : 4073)  // that this is what the pragma is for
#pragma init_seg(lib)
const Check check;
#else
const Check check __attribute__((init_priority(101)));
#endif
}  // namespace
#endif

void check_processor() {}

}  // namespace vitaemu
