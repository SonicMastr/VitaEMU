#include "hw/gpu/planes.h"

#include <cmath>
#include <cstdint>
#include <limits>

#include "hw/gpu/usse.h"

namespace vitaemu {

namespace {
// The reciprocal of a number from 1 to 2, times 2^21 and cut to a whole one, is a parabola for each
// 64th of the way: one through three of its places, and beside that, in hundredths, what was fitted
// to 42,000 areas on a dev kit. It has one in 25 of those a step off.
constexpr std::int8_t kBeside[64][3] = {
    {55, 86, -94}, {33, 14, -9}, {30, 36, -53}, {46, 6, -17}, {32, 12, -16}, {39, 21, -17}, {39, 13, 2}, {42, 3, -2},
    {44, 13, -2}, {41, 4, 3}, {21, 7, -15}, {39, 8, -13}, {31, 0, -14}, {27, 5, -3}, {23, 16, -13}, {34, 11, 1},
    {24, 20, -7}, {43, 8, -40}, {42, 17, -7}, {27, 12, -11}, {23, 14, -13}, {19, 8, -16}, {38, 6, -4}, {34, 26, -18},
    {21, 24, -17}, {30, 4, -6}, {37, 18, 2}, {29, 6, 0}, {29, 16, -18}, {25, 7, -3}, {30, 18, 0}, {25, 12, 0},
    {46, 16, -10}, {41, 8, -21}, {45, 21, -10}, {36, 11, -8}, {43, 17, 0}, {33, 10, -9}, {22, 16, -13}, {34, 4, -1},
    {33, 22, -20}, {31, -1, -13}, {37, 6, -2}, {49, 23, 0}, {49, 19, -1}, {34, 4, -11}, {42, 18, -12}, {29, 4, -18},
    {29, 2, -10}, {43, 23, -20}, {27, 13, -10}, {53, 14, -3}, {46, 14, -20}, {46, 7, -18}, {46, 13, -18}, {34, 21, -17},
    {44, 4, -18}, {34, 4, -17}, {32, 11, 0}, {30, 21, -5}, {45, 9, -11}, {29, 10, -22}, {32, -2, -13}, {42, 24, -18},
};
constexpr auto kReciprocal = [] {
    std::array<std::array<double, 3>, 64> all{};
    constexpr double kEdge = 0.8660254037844386;  // the root of 3/4
    for (int n = 0; n < 64; n++) {
        const auto at = [&](double t) { return 2097152.0 / (1 + (n + (t + 1) / 2) / 64); };
        const double middle = at(0), left = at(-kEdge), right = at(kEdge);
        all[n] = {middle + kBeside[n][0] / 100.0, (right - left) / (2 * kEdge) + kBeside[n][1] / 100.0, ((right + left) / 2 - middle) / 0.75 + kBeside[n][2] / 100.0};
    }
    return all;
}();

double one_over(double area) {
    if (area == 0)
        return std::numeric_limits<double>::quiet_NaN();
    int up = 0;
    const double part = (std::frexp(std::abs(area), &up) * 2 - 1) * 64;
    const int piece = static_cast<int>(part);
    const double t = (part - piece) * 2 - 1;
    const auto& c = kReciprocal[piece];
    const double whole = part == 0 ? 2097152 : std::floor(c[0] + c[1] * t + c[2] * t * t);
    return std::copysign(std::ldexp(whole, -20 - up), area);
}

// The nearest number of 24 bits, and of 16
double of_24(double v) { return static_cast<float>(v); }
double of_16(double v) {
    const auto bits = std::bit_cast<std::uint64_t>(v);
    return std::bit_cast<double>((bits + (1ull << 36) - 1 + (bits >> 37 & 1)) & ~((1ull << 37) - 1));
}
}  // namespace

Between::Between(const std::array<int, 3>& x, const std::array<int, 3>& y)
    : x0_(x[0] / 16.0), y0_(y[0] / 16.0), x1_((x[1] - x[0]) / 16.0), y1_((y[1] - y[0]) / 16.0), x2_((x[2] - x[0]) / 16.0), y2_((y[2] - y[0]) / 16.0), area_(x1_ * y2_ - x2_ * y1_),
      over_area_(one_over(area_)) {}

TilePlane Between::value(const float v[3], double left, double top) const {
    const double first = v[0], second = v[1] - first, third = v[2] - first;
    const double across = second * y2_ - third * y1_, down = third * x1_ - second * x2_;
    TilePlane out{of_24(of_24(first * area_ + across * (left - x0_) + down * (top - y0_)) * over_area_), of_16(across * over_area_), of_16(down * over_area_)};
    // Of the slopes no bits lie more than 25 below the first one of where they start
    const double least = std::bit_cast<double>(std::bit_cast<std::uint64_t>(out.start) & 0x7FF0'0000'0000'0000) * 0x1p-25;
    if (least > 0 && least < 0x1p900)
        for (double* const slope : {&out.across, &out.down})
            if (const double steps = *slope / least; std::abs(steps) < 65536)  // else it has none there
                *slope = static_cast<int>(steps) * least;
    return out;
}

DepthPlane::DepthPlane(const Between& at, const double z[3]) {
    const double second = z[1] - z[0], third = z[2] - z[0], none = std::numeric_limits<double>::quiet_NaN();
    across = at.area_ != 0 ? (second * at.y2_ - third * at.y1_) / at.area_ : none;
    down = at.area_ != 0 ? (third * at.x1_ - second * at.x2_) / at.area_ : none;
    start = z[0] - across * at.x0_ - down * at.y0_;
}

TilePlane DepthPlane::in_tile(double left, double top) const { return {of_24(start + across * left + down * top), of_24(across), of_24(down)}; }

}  // namespace vitaemu
