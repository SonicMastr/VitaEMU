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

// 1 / w of a corner is a parabola for each 128th of the way from 1 to 2, worked out in whole
// numbers: the start, in quarters of the last of 24 bits, the slope and the square's.
constexpr std::int32_t kOver[128][3] = {
    {66847740, -260110, 1012}, {66331541, -256109, 988}, {65823253, -252199, 966}, {65322696, -248377, 944}, {64829695, -244642, 923},
    {64344079, -240991, 902}, {63865684, -237421, 882}, {63394351, -233929, 863}, {62929923, -230514, 844}, {62472251, -227174, 826},
    {62021188, -223905, 808}, {61576592, -220706, 791}, {61138324, -217576, 774}, {60706251, -214511, 757}, {60280242, -211511, 742},
    {59860171, -208573, 726}, {59445914, -205697, 711}, {59037351, -202879, 697}, {58634365, -200119, 682}, {58236844, -197414, 669},
    {57844677, -194764, 655}, {57457756, -192168, 642}, {57075977, -189622, 629}, {56699238, -187127, 617}, {56327439, -184681, 605},
    {55960485, -182283, 593}, {55598282, -179931, 582}, {55240736, -177624, 571}, {54887760, -175361, 560}, {54539267, -173141, 549},
    {54195170, -170963, 539}, {53855389, -168826, 529}, {53519841, -166729, 519}, {53188449, -164671, 509}, {52861135, -162650, 500},
    {52537826, -160667, 491}, {52218447, -158719, 482}, {51902928, -156807, 473}, {51591198, -154929, 465}, {51283191, -153085, 456},
    {50978840, -151273, 448}, {50678080, -149493, 440}, {50380848, -147745, 433}, {50087082, -146027, 425}, {49796722, -144339, 418},
    {49509709, -142680, 411}, {49225986, -141049, 404}, {48945496, -139446, 397}, {48668184, -137871, 390}, {48393997, -136321, 384},
    {48122882, -134798, 377}, {47854788, -133301, 371}, {47589665, -131828, 365}, {47327463, -130379, 359}, {47068134, -128954, 353},
    {46811632, -127552, 347}, {46557911, -126173, 341}, {46306925, -124817, 336}, {46058630, -123482, 331}, {45812984, -122168, 325},
    {45569944, -120875, 320}, {45329470, -119603, 315}, {45091520, -118351, 310}, {44856055, -117118, 305}, {44623036, -115904, 301},
    {44392426, -114709, 296}, {44164188, -113533, 291}, {43938284, -112374, 287}, {43714679, -111233, 283}, {43493339, -110110, 278},
    {43274229, -109003, 274}, {43057316, -107913, 270}, {42842566, -106839, 266}, {42629948, -105781, 262}, {42419430, -104739, 258},
    {42210980, -103712, 254}, {42004570, -102701, 251}, {41800168, -101704, 247}, {41597746, -100721, 243}, {41397275, -99752, 240},
    {41198727, -98798, 236}, {41002074, -97857, 233}, {40807290, -96929, 230}, {40614347, -96015, 226}, {40423221, -95113, 223},
    {40233885, -94224, 220}, {40046315, -93348, 217}, {39860485, -92484, 214}, {39676372, -91631, 211}, {39493952, -90791, 208},
    {39313201, -89961, 205}, {39134098, -89144, 203}, {38956619, -88337, 200}, {38780743, -87541, 197}, {38606447, -86756, 194},
    {38433711, -85981, 192}, {38262514, -85217, 189}, {38092836, -84463, 187}, {37924656, -83719, 184}, {37757954, -82984, 182},
    {37592711, -82260, 179}, {37428908, -81544, 177}, {37266527, -80838, 175}, {37105548, -80141, 173}, {36945955, -79453, 170},
    {36787728, -78774, 168}, {36630851, -78104, 166}, {36475306, -77442, 164}, {36321076, -76789, 162}, {36168145, -76143, 160},
    {36016497, -75506, 158}, {35866115, -74877, 156}, {35716983, -74255, 154}, {35569087, -73642, 152}, {35422410, -73036, 150},
    {35276938, -72437, 148}, {35132656, -71846, 146}, {34989550, -71262, 145}, {34847604, -70685, 143}, {34706806, -70114, 141},
    {34567141, -69551, 139}, {34428595, -68995, 138}, {34291156, -68445, 136}, {34154809, -67902, 134}, {34019542, -67365, 133},
    {33885343, -66835, 131}, {33752198, -66310, 130}, {33620096, -65792, 128},
};

// One line of a product: a digit of -2 to 2 times a number, in the digit's place, rounded to a
// multiple of 2^kColumn. Below 0 it has all bits turned round, and the one that is missing then
// is not added.
template <int kColumn>
std::int64_t line(int digit, std::int64_t of, int place) {
    const std::int64_t v = digit * of * (std::int64_t{1} << place) - (digit < 0);
    return (v + (1 << (kColumn - 1))) >> kColumn << kColumn;
}

// A number of an even count of bits times another, two of its bits a line
template <int kBits, int kColumn>
std::int64_t lines(std::int32_t digits, std::int64_t of) {
    std::int64_t all = 0;
    for (int place = 0, below = 0; place < kBits; place += 2) {
        const int three = (digits >> place & 3) << 1 | below;
        all += line<kColumn>((three + 1) / 2 - (three & 4), of, place);
        below = three >> 2;
    }
    return all;
}

// The nearest number of 24 bits, and of 16
double of_24(double v) { return static_cast<float>(v); }
double of_16(double v) {
    const auto bits = std::bit_cast<std::uint64_t>(v);
    return std::bit_cast<double>((bits + (1ull << 36) - 1 + (bits >> 37 & 1)) & ~((1ull << 37) - 1));
}
}  // namespace

float one_over_w(float w) {
    const auto bits = std::bit_cast<std::uint32_t>(w);
    const int exponent = bits >> 23 & 255;
    const std::uint32_t part = bits & 0x7F'FFFF;
    if (part == 0 || exponent == 0 || exponent > 252)
        return 1.0f / w;
    const auto& [start, slope, square] = kOver[part >> 16];
    const std::int32_t t = static_cast<std::int32_t>(part & 0xFFFF) - 0x8000;
    const std::int32_t squared = ((t >> 2) * (t >> 2) + 384) >> 14;
    const std::int64_t bent = lines<12, 9>(square >> 1, 4 * squared) + line<9>(square & 1, 2 * squared, 0);
    const std::int64_t of_24 = (4 * std::int64_t{start} + (lines<16, 13>(t, slope) >> 13) + (bent >> 11) + 8) >> 4;
    return std::bit_cast<float>((bits & 0x8000'0000) | (static_cast<std::uint32_t>(252 - exponent) << 23) + static_cast<std::uint32_t>(of_24));
}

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
