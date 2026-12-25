// How the chip works out what changes evenly over a shape, measured on a dev kit
// (docs/hardware/gpu.md, "What a pixel is given").
#pragma once

#include <array>

#include "hw/gpu/lanes.h"

namespace vitaemu {

// 1 / w of a corner, which everything of it is multiplied by: not always the nearest float.
float one_over_w(float w);

// Three places on the screen between which values change, in sixteenths of a pixel. On one line
// they have none between them: every value is no number then.
class Between {
public:
    Between() = default;
    Between(const std::array<int, 3>& x, const std::array<int, 3>& y);

    // The value that is v[n] at each of them, in the tile whose upper left pixel this is.
    TilePlane value(const float v[3], double left, double top) const;

private:
    friend struct DepthPlane;
    double x0_ = 0, y0_ = 0, x1_ = 0, y1_ = 0, x2_ = 0, y2_ = 0;  // the first; the others from there
    double area_ = 0, over_area_ = 0;                             // twice the triangle's; and the reciprocal as the chip has it
};

// The depth has its own way: a tile's first value and both slopes are the exact ones, rounded.
struct DepthPlane {
    double start, across, down;  // at the screen's upper left corner

    DepthPlane() = default;
    DepthPlane(const Between& at, const double z[3]);
    TilePlane in_tile(double left, double top) const;
};

}  // namespace vitaemu
