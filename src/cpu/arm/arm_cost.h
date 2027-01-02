// How long an instruction of a Cortex-A9 takes.
#pragma once

#include <cstdint>

#include "cpu/arm/arm_core.h"
#include "cpu/arm/arm_step.h"

namespace vitaemu {

// In parts of a clock (ArmCore::kParts); an ArmCost. It is what the next few instructions take with this
// one, less what they take without it, as far as the core would work on them together; and a share for
// what the caches miss, which is not looked at. docs/hardware/cortex-a9.md, "How long things take".
unsigned arm_cost(const ArmInstruction& at);

// The same without that share.
unsigned arm_work(const ArmInstruction& at);
// That with arm_hint, for a core that has caches.
unsigned arm_work_hinted(const ArmInstruction& at);

// What ArmCaches goes by besides.
struct ArmHint {
    unsigned slack = 0;   // for how many parts of a clock after a load's result could be there nobody waits for it
    bool blocks = false;  // who waits for it then wants to know where to load from or store to
    ArmBranch branch = ArmBranch::None;
};
ArmHint arm_hint(const ArmInstruction& at);

}  // namespace vitaemu
