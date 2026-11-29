// State variable filter (TPT): lowpass, highpass or bandpass.
#include "tb_plugin.h"
#include <algorithm>
#include <cmath>

enum { MODE, CUTOFF, RESO, MIX };
static const tb_param_info params[] = {
    {"mode", "Mode", "0=lowpass 1=highpass 2=bandpass", 0, 2, 0, TB_PARAM_INT},
    {"cutoff", "Cutoff", "Hz", 20, 20000, 2000},
    {"reso", "Resonance", "%", 0, 100, 10},
    {"mix", "Mix", "%", 0, 100, 100},
};

struct Filter {
    float sr, v[4];
    float g = 0, k = 1, cut = 0;  // smoothed cutoff
    float ic1[2] = {0, 0}, ic2[2] = {0, 0};
};

static void* create(float sr, int) {
    auto* s = new Filter;
    s->sr = sr;
    for (int i = 0; i < 4; i++) s->v[i] = params[i].def;
    s->cut = s->v[CUTOFF];
    return s;
}
static void destroy(void* p) { delete static_cast<Filter*>(p); }
static void set_param(void* p, int i, float v) { static_cast<Filter*>(p)->v[i] = v; }

static void process(void* p, const float* const* in, float* const* out, int n) {
    auto* s = static_cast<Filter*>(p);
    int mode = (int)std::lround(s->v[MODE]);
    float k = 2.f - 1.95f * s->v[RESO] / 100.f, mix = s->v[MIX] / 100.f;
    float target = std::min(s->v[CUTOFF], s->sr * 0.45f);
    for (int i = 0; i < n; i++) {
        if ((i & 15) == 0) {  // smooth cutoff in the log domain, recompute coef every 16 samples
            s->cut *= std::pow(target / s->cut, 0.05f);
            s->g = std::tan(3.14159265f * s->cut / s->sr);
        }
        float g = s->g, a1 = 1 / (1 + g * (g + k)), a2 = g * a1, a3 = g * a2;
        for (int c = 0; c < 2; c++) {
            float x = in[c][i];
            float v3 = x - s->ic2[c];
            float v1 = a1 * s->ic1[c] + a2 * v3;
            float v2 = s->ic2[c] + a2 * s->ic1[c] + a3 * v3;
            s->ic1[c] = 2 * v1 - s->ic1[c];
            s->ic2[c] = 2 * v2 - s->ic2[c];
            float y = mode == 0 ? v2 : mode == 1 ? x - k * v1 - v2 : v1;
            out[c][i] = x + (y - x) * mix;
        }
    }
}

static const tb_plugin plugin = {TB_PLUGIN_API, "filter", "Resonant filter: lowpass / highpass / bandpass", 4,
                                 params, create, destroy, set_param, process};
TB_EXPORT const tb_plugin* tb_plugin_entry() { return &plugin; }
