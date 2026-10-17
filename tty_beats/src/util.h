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

inline std::string db_str(float lin) { return lin < 1e-5f ? "-inf" : fmt(20 * std::log10(lin), 1); }

// Step position -> "bar.beat.sixteenth", 1-based.
inline std::string pos_str(double pos) {
    int step = (int)pos;
    return std::to_string(step / STEPS_PER_BAR + 1) + "." + std::to_string(step % STEPS_PER_BAR / 4 + 1) + "." +
           std::to_string(step % 4 + 1);
}
