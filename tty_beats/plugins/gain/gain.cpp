// Minimal example plugin: smoothed gain.
#include "tb_plugin.h"
#include <cmath>

static const tb_param_info params[] = {
    {"gain", "Gain", "dB", -60, 24, 0},
};

struct Gain {
    float target = 1, g = 1, coef = 0;
};

static void* create(float sr, int) {
    auto* s = new Gain;
    s->coef = std::exp(-1.f / (0.005f * sr));  // 5 ms smoothing
    return s;
}
static void destroy(void* p) { delete static_cast<Gain*>(p); }
static void set_param(void* p, int, float v) { static_cast<Gain*>(p)->target = std::pow(10.f, v / 20.f); }

static void process(void* p, const float* const* in, float* const* out, int n) {
    auto* s = static_cast<Gain*>(p);
    for (int i = 0; i < n; i++) {
        s->g = s->target + (s->g - s->target) * s->coef;
        out[0][i] = in[0][i] * s->g;
        out[1][i] = in[1][i] * s->g;
    }
}

static const tb_plugin plugin = {TB_PLUGIN_API, "gain", "Volume change in dB", 1, params,
                                 create, destroy, set_param, process};
TB_EXPORT const tb_plugin* tb_plugin_entry() { return &plugin; }
