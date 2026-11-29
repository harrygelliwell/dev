// Small formatting helpers shared by daemon and TUI.
#pragma once
#include "model.h"

#include <cmath>
#include <cstdio>
#include <string>

// Number without trailing zeros: 2.50 -> "2.5", -0 -> "0".
inline std::string fmt(double v, int prec = 2) {
    char b[64];
    snprintf(b, sizeof b, "%.*f", prec, v);
    std::string s = b;
    if (s.find('.') != std::string::npos) {
        while (s.back() == '0') s.pop_back();
        if (s.back() == '.') s.pop_back();
    }
    return s == "-0" ? "0" : s;
}

// Value changes by key: Shift is coarse (round values), Ctrl+Alt fine, else the normal step.
enum Grain { FINE = -1, NORMAL = 0, COARSE = 1 };

// The next multiple of `grid` in direction dir: a coarse step lands on round values (3.5 up by 5 gives 5, not 8.5).
// Floats stored in the model are a little off (0.3f is 0.30000001), so a value this close to a multiple counts as on it.
inline double snap_step(double v, double grid, int dir) {
    double q = v / grid;
    return (dir > 0 ? std::floor(q + 1e-4) + 1 : std::ceil(q - 1e-4) - 1) * grid;
}

// The next round value (1 1.5 2 3 5 7 times a power of ten) in direction dir, for params that move by ratio.
inline double snap_ratio(double v, int dir) {
    static const double series[] = {1, 1.5, 2, 3, 5, 7, 10};
    double e = std::pow(10, std::floor(std::log10(v))), m = v / e, to = dir > 0 ? 10 : 0.7;
    if (m > 10 * (1 - 1e-5)) e *= 10, m = 1;  // 999.9999 is 1000
    for (double s : series) {
        if (dir > 0 && s > m * (1 + 1e-5)) {
            to = s;
            break;
        }
        if (dir < 0 && s < m * (1 - 1e-5)) to = s;
    }
    return to * e;
}

// A value with its unit behind it: 50%, 12ms, -6dB, 4 ratio.
inline std::string with_unit(const std::string& v, const std::string& unit) {
    return unit.empty() ? v : v + (unit.size() > 2 ? " " : "") + unit;
}

inline std::string db_str(float lin) { return lin < 1e-5f ? "-inf" : fmt(20 * std::log10(lin), 1); }

// Step position -> "bar.beat.sixteenth", 1-based.
inline std::string pos_str(double pos) {
    int step = (int)pos;
    return std::to_string(step / STEPS_PER_BAR + 1) + "." + std::to_string(step % STEPS_PER_BAR / 4 + 1) + "." +
           std::to_string(step % 4 + 1);
}
