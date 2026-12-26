// The 2D engine (the PTLA), which does libgxm's copies, fills and halvings: the words of
// one such command, done. docs/hardware/gpu.md, STANDINS row 103.
#pragma once

#include <cstdint>
#include <vector>

#include "hw/gpu/gpu_memory.h"
#include "hw/gpu/texture.h"

namespace vitaemu {

// The words end with the one that the driver puts there. Throws GpuUnknown for whatever the
// library's three calls do not make, GpuFault for memory that is not there. How many clocks
// it takes the engine.
std::uint64_t transfer(GpuView& memory, std::vector<std::uint32_t> words);

}  // namespace vitaemu
