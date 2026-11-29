// Tanh saturation with drive, tone and output trim.
#include "tb_plugin.h"
#include <cmath>

enum { DRIVE, TONE, OUTPUT, MIX, NP };
static const tb_param_info params[] = {
    {"drive", "Drive", "dB", 0, 36, 6},
    {"tone", "Tone (lowpass after)", "Hz", 500, 20000, 12000},
    {"output", "Output", "dB", -24, 12, 0},
    {"mix", "Mix", "%", 0, 100, 100},
};

struct Drive {
    float sr, v[NP];
    float lp[2] = {0, 0};
};

static void* create(float sr, int) {
    auto* s = new Drive;
    s->sr = sr;
    for (int i = 0; i < NP; i++) s->v[i] = params[i].def;
    return s;
}
static void destroy(void* p) { delete static_cast<Drive*>(p); }
static void set_param(void* p, int i, float v) { static_cast<Drive*>(p)->v[i] = v; }

static void process(void* p, const float* const* in, float* const* out, int n) {
    auto* s = static_cast<Drive*>(p);
    float drive = std::pow(10.f, s->v[DRIVE] / 20.f);
    // compensate roughly so more drive is not just louder
    float outg = std::pow(10.f, s->v[OUTPUT] / 20.f) / std::tanh(drive);
    float k = 1 - std::exp(-2 * 3.14159265f * s->v[TONE] / s->sr), mix = s->v[MIX] / 100.f;
    for (int c = 0; c < 2; c++)
        for (int i = 0; i < n; i++) {
            float y = std::tanh(in[c][i] * drive) * outg;
            s->lp[c] += k * (y - s->lp[c]);
            out[c][i] = in[c][i] + (s->lp[c] - in[c][i]) * mix;
        }
}

static const tb_plugin plugin = {TB_PLUGIN_API, "drive", "Tanh saturation / distortion", NP, params,
                                 create, destroy, set_param, process};
TB_EXPORT const tb_plugin* tb_plugin_entry() { return &plugin; }
