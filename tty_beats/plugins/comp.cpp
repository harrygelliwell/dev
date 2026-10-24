// Stereo-linked feed-forward compressor, soft knee.
#include "tb_plugin.h"
#include <algorithm>
#include <cmath>

enum { THRESHOLD, RATIO, ATTACK, RELEASE, KNEE, MAKEUP, MIX };
static const tb_param_info params[] = {
    {"threshold", "Threshold", "dB", -60, 0, -18},
    {"ratio", "Ratio", "ratio", 1, 20, 4},
    {"attack", "Attack", "ms", 0.1f, 200, 10},
    {"release", "Release", "ms", 5, 2000, 120, TB_PARAM_SYNC},
    {"knee", "Knee", "dB", 0, 24, 6},
    {"makeup", "Makeup", "dB", -12, 24, 0},
    {"mix", "Mix (parallel)", "%", 0, 100, 100},
};

struct Comp {
    float sr, v[7];
    float env = 0;  // gain reduction in dB (>= 0)
};

static void* create(float sr, int) {
    auto* s = new Comp;
    s->sr = sr;
    for (int i = 0; i < 7; i++) s->v[i] = params[i].def;
    return s;
}
static void destroy(void* p) { delete static_cast<Comp*>(p); }
static void set_param(void* p, int i, float v) { static_cast<Comp*>(p)->v[i] = v; }

static void process(void* p, const float* const* in, float* const* out, int n) {
    auto* s = static_cast<Comp*>(p);
    float th = s->v[THRESHOLD], ratio = s->v[RATIO], knee = s->v[KNEE];
    float att = std::exp(-1.f / (s->v[ATTACK] * 0.001f * s->sr));
    float rel = std::exp(-1.f / (s->v[RELEASE] * 0.001f * s->sr));
    float makeup = s->v[MAKEUP], mix = s->v[MIX] / 100.f;
    for (int i = 0; i < n; i++) {
        float x = std::max(std::fabs(in[0][i]), std::fabs(in[1][i]));
        float db = 20.f * std::log10(x + 1e-9f);
        float over = db - th, gr = 0;
        if (2 * over > knee) gr = over * (1 - 1 / ratio);
        else if (2 * std::fabs(over) <= knee && knee > 0)
            gr = (1 - 1 / ratio) * (over + knee / 2) * (over + knee / 2) / (2 * knee);
        float c = gr > s->env ? att : rel;
        s->env = gr + (s->env - gr) * c;
        float g = std::pow(10.f, (makeup - s->env) / 20.f);
        float wet = g * mix + (1 - mix);
        out[0][i] = in[0][i] * wet;
        out[1][i] = in[1][i] * wet;
    }
}

static const tb_plugin plugin = {TB_PLUGIN_API, "comp", "Compressor (stereo linked, soft knee, parallel mix)",
                                 7, params, create, destroy, set_param, process};
TB_EXPORT const tb_plugin* tb_plugin_entry() { return &plugin; }
