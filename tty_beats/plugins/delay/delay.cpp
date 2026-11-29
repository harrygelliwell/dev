// Stereo feedback delay with optional ping-pong and a damping lowpass.
// Time in ms or as a note value (1/8, 1/4d) that follows the tempo.
#include "tb_plugin.h"
#include <cmath>
#include <vector>

enum { TIME, FEEDBACK, MIX, PINGPONG, DAMP, NP };
static const tb_param_info params[] = {
    {"time", "Time", "ms", 1, 4000, 375, TB_PARAM_SYNC},
    {"feedback", "Feedback", "%", 0, 95, 35},
    {"mix", "Mix", "%", 0, 100, 25},
    {"pingpong", "Ping-pong", "0=off 1=on", 0, 1, 0, TB_PARAM_INT},
    {"damp", "Damping", "Hz", 500, 20000, 6000},
};

struct Delay {
    float sr, v[NP];
    std::vector<float> buf[2];
    size_t w = 0;
    float time = 0;  // smoothed, in samples
    float lp[2] = {0, 0};
};

static void* create(float sr, int) {
    auto* s = new Delay;
    s->sr = sr;
    for (int i = 0; i < NP; i++) s->v[i] = params[i].def;
    for (auto& b : s->buf) b.assign((size_t)(sr * 4.1f), 0.f);
    s->time = s->v[TIME] * 0.001f * sr;
    return s;
}
static void destroy(void* p) { delete static_cast<Delay*>(p); }
static void set_param(void* p, int i, float v) { static_cast<Delay*>(p)->v[i] = v; }

static void process(void* p, const float* const* in, float* const* out, int n) {
    auto* s = static_cast<Delay*>(p);
    size_t len = s->buf[0].size();
    float target = s->v[TIME] * 0.001f * s->sr, fb = s->v[FEEDBACK] / 100.f, mix = s->v[MIX] / 100.f;
    float k = 1 - std::exp(-2 * 3.14159265f * s->v[DAMP] / s->sr);
    bool pp = s->v[PINGPONG] > 0.5f;
    for (int i = 0; i < n; i++) {
        s->time += (target - s->time) * 0.0005f;
        float rp = (float)s->w - s->time;
        while (rp < 0) rp += len;
        size_t a = (size_t)rp, b = (a + 1) % len;
        float fr = rp - a, d[2];
        for (int c = 0; c < 2; c++) {
            d[c] = s->buf[c][a] + (s->buf[c][b] - s->buf[c][a]) * fr;
            s->lp[c] += k * (d[c] - s->lp[c]);
        }
        for (int c = 0; c < 2; c++) {
            float fbk = pp ? s->lp[1 - c] : s->lp[c];
            float x = pp ? (c == 0 ? 0.5f * (in[0][i] + in[1][i]) : 0.f) : in[c][i];
            s->buf[c][s->w] = x + fbk * fb;
            out[c][i] = in[c][i] + d[c] * mix;
        }
        s->w = (s->w + 1) % len;
    }
}

static const tb_plugin plugin = {TB_PLUGIN_API, "delay", "Feedback delay (ms), ping-pong, damping", NP, params,
                                 create, destroy, set_param, process};
TB_EXPORT const tb_plugin* tb_plugin_entry() { return &plugin; }
