// 3-band EQ: low shelf, peaking mid, high shelf (RBJ biquads).
#include "tb_plugin.h"
#include <cmath>

enum { LOW_GAIN, LOW_FREQ, MID_GAIN, MID_FREQ, MID_Q, HIGH_GAIN, HIGH_FREQ, NP };
static const tb_param_info params[] = {
    {"low_gain", "Low gain", "dB", -24, 24, 0},
    {"low_freq", "Low freq", "Hz", 20, 1000, 120},
    {"mid_gain", "Mid gain", "dB", -24, 24, 0},
    {"mid_freq", "Mid freq", "Hz", 100, 10000, 1000},
    {"mid_q", "Mid Q", "", 0.1f, 10, 0.8f},
    {"high_gain", "High gain", "dB", -24, 24, 0},
    {"high_freq", "High freq", "Hz", 1000, 18000, 6000},
};

struct Biquad {
    float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    float z1[2] = {0, 0}, z2[2] = {0, 0};
    float run(int c, float x) {
        float y = b0 * x + z1[c];
        z1[c] = b1 * x - a1 * y + z2[c];
        z2[c] = b2 * x - a2 * y;
        return y;
    }
};

struct Eq {
    float sr, v[NP];
    bool dirty = true;
    Biquad band[3];
};

// type: 0 low shelf, 1 peak, 2 high shelf
static void design(Biquad& b, int type, float sr, float f, float db, float q) {
    float A = std::pow(10.f, db / 40.f), w = 2 * 3.14159265f * f / sr;
    float cs = std::cos(w), sn = std::sin(w);
    float b0, b1, b2, a0, a1, a2;
    if (type == 1) {
        float al = sn / (2 * q);
        b0 = 1 + al * A, b1 = -2 * cs, b2 = 1 - al * A;
        a0 = 1 + al / A, a1 = -2 * cs, a2 = 1 - al / A;
    } else {
        float al = sn / 2 * std::sqrt(2.f), sq = 2 * std::sqrt(A) * al, s = type == 0 ? 1.f : -1.f;
        b0 = A * ((A + 1) - s * (A - 1) * cs + sq);
        b1 = s * 2 * A * ((A - 1) - s * (A + 1) * cs);
        b2 = A * ((A + 1) - s * (A - 1) * cs - sq);
        a0 = (A + 1) + s * (A - 1) * cs + sq;
        a1 = -s * 2 * ((A - 1) + s * (A + 1) * cs);
        a2 = (A + 1) + s * (A - 1) * cs - sq;
    }
    b.b0 = b0 / a0, b.b1 = b1 / a0, b.b2 = b2 / a0, b.a1 = a1 / a0, b.a2 = a2 / a0;
}

static void* create(float sr, int) {
    auto* s = new Eq;
    s->sr = sr;
    for (int i = 0; i < NP; i++) s->v[i] = params[i].def;
    return s;
}
static void destroy(void* p) { delete static_cast<Eq*>(p); }
static void set_param(void* p, int i, float v) {
    auto* s = static_cast<Eq*>(p);
    s->v[i] = v;
    s->dirty = true;
}

static void process(void* p, const float* const* in, float* const* out, int n) {
    auto* s = static_cast<Eq*>(p);
    if (s->dirty) {
        design(s->band[0], 0, s->sr, s->v[LOW_FREQ], s->v[LOW_GAIN], 0.707f);
        design(s->band[1], 1, s->sr, s->v[MID_FREQ], s->v[MID_GAIN], s->v[MID_Q]);
        design(s->band[2], 2, s->sr, std::fmin(s->v[HIGH_FREQ], s->sr * 0.45f), s->v[HIGH_GAIN], 0.707f);
        s->dirty = false;
    }
    for (int c = 0; c < 2; c++)
        for (int i = 0; i < n; i++) {
            float x = in[c][i];
            for (auto& b : s->band) x = b.run(c, x);
            out[c][i] = x;
        }
}

static const tb_plugin plugin = {TB_PLUGIN_API, "eq", "3-band EQ: low shelf, mid peak, high shelf", NP, params,
                                 create, destroy, set_param, process};
TB_EXPORT const tb_plugin* tb_plugin_entry() { return &plugin; }
