// Bit depth and sample rate reduction.
#include "tb_plugin.h"
#include <cmath>

enum { BITS, DOWNSAMPLE, MIX, NP };
static const tb_param_info params[] = {
    {"bits", "Bits", "bits", 1, 24, 8, TB_PARAM_INT},
    {"downsample", "Downsample", "x", 1, 32, 4, TB_PARAM_INT},
    {"mix", "Mix", "%", 0, 100, 100},
};

struct Crush {
    float v[NP];
    float hold[2] = {0, 0};
    int count = 0;
};

static void* create(float, int) {
    auto* s = new Crush;
    for (int i = 0; i < NP; i++) s->v[i] = params[i].def;
    return s;
}
static void destroy(void* p) { delete static_cast<Crush*>(p); }
static void set_param(void* p, int i, float v) { static_cast<Crush*>(p)->v[i] = v; }

static void process(void* p, const float* const* in, float* const* out, int n) {
    auto* s = static_cast<Crush*>(p);
    float steps = std::pow(2.f, s->v[BITS] - 1), mix = s->v[MIX] / 100.f;
    int ds = (int)s->v[DOWNSAMPLE];
    for (int i = 0; i < n; i++) {
        if (++s->count >= ds) {
            s->count = 0;
            for (int c = 0; c < 2; c++) s->hold[c] = std::round(in[c][i] * steps) / steps;
        }
        for (int c = 0; c < 2; c++) out[c][i] = in[c][i] + (s->hold[c] - in[c][i]) * mix;
    }
}

static const tb_plugin plugin = {TB_PLUGIN_API, "bitcrush", "Bit depth and sample rate reduction", NP, params,
                                 create, destroy, set_param, process};
TB_EXPORT const tb_plugin* tb_plugin_entry() { return &plugin; }
