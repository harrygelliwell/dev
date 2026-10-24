// Polyphonic subtractive synth: 2 oscillators, resonant lowpass, one ADSR that `env`
// sends to the amp (0), the filter (100) or both. Osc 1 plays the note, osc 2 is tuned
// relative to it.
#include "tb_plugin.h"
#include <algorithm>
#include <cmath>

enum { PITCH, WAVE1, WAVE2, OSC2, DETUNE, MIX, CUTOFF, RESO, ENV, ATTACK, DECAY, SUSTAIN, RELEASE, GAIN, NP };
static const tb_param_info params[] = {
    {"pitch", "Pitch of both oscillators", "st", -24, 24, 0},
    {"wave1", "Osc 1 wave", "0=saw 1=square 2=tri 3=sine", 0, 3, 0},
    {"wave2", "Osc 2 wave", "0=saw 1=square 2=tri 3=sine", 0, 3, 0},
    {"osc2", "Osc 2 pitch", "st", -24, 24, 0},
    {"detune", "Osc 2 detune", "cents", 0, 50, 8},
    {"mix", "Osc mix (0 = osc 1, 100 = osc 2)", "%", 0, 100, 50},
    {"cutoff", "Cutoff", "Hz", 20, 20000, 1200},
    {"reso", "Resonance", "%", 0, 100, 20},
    {"env", "Envelope to (0 = amp, 100 = filter)", "%", 0, 100, 30},
    {"attack", "Attack", "ms", 0.5f, 5000, 5},
    {"decay", "Decay", "ms", 1, 5000, 300},
    {"sustain", "Sustain", "%", 0, 100, 60},
    {"release", "Release", "ms", 1, 8000, 250},
    {"gain", "Gain", "dB", -24, 12, -6},
};

constexpr int VOICES = 8;
constexpr float PI = 3.14159265f;
constexpr float FILTER_RANGE = 4;  // octaves the envelope opens the filter at env = 100

struct Voice {
    int note = -1;
    int stage = 0;  // 0 off, 1 attack, 2 decay/sustain, 3 release
    float env = 0, gate = 0, vel = 0, freq = 0;  // gate: the amp without the envelope
    double ph1 = 0, ph2 = 0;
    float ic1 = 0, ic2 = 0;  // filter state
    unsigned age = 0;
};

struct Poly {
    float sr, v[NP];
    Voice voice[VOICES];
    unsigned clock = 0;
};

// Band-limited step correction (polyBLEP) at phase t with increment dt.
static float blep(double t, double dt) {
    if (t < dt) return (float)(t / dt * 2 - t * t / (dt * dt) - 1);
    if (t > 1 - dt) {
        double x = (t - 1) / dt;
        return (float)(x * x + 2 * x + 1);
    }
    return 0;
}

static float osc(int wave, double ph, double dt) {
    switch (wave) {
    case 0: return (float)(2 * ph - 1) - blep(ph, dt);
    case 1: return (ph < 0.5 ? 1.f : -1.f) + blep(ph, dt) - blep(std::fmod(ph + 0.5, 1.0), dt);
    case 2: return (float)(1 - 4 * std::fabs(ph - 0.5));
    default: return std::sin(2 * PI * (float)ph);
    }
}

static void* create(float sr, int) {
    auto* s = new Poly;
    s->sr = sr;
    for (int i = 0; i < NP; i++) s->v[i] = params[i].def;
    return s;
}
static void destroy(void* p) { delete static_cast<Poly*>(p); }
static void set_param(void* p, int i, float v) { static_cast<Poly*>(p)->v[i] = v; }

static void note_on(void* p, int note, float vel) {
    auto* s = static_cast<Poly*>(p);
    Voice* best = nullptr;
    for (auto& v : s->voice)  // the same note retriggers, else a free voice, else the oldest
        if (v.note == note && v.stage) best = &v;
    if (!best)
        for (auto& v : s->voice)
            if (!v.stage) { best = &v; break; }
    if (!best)
        for (auto& v : s->voice)
            if (!best || v.age < best->age) best = &v;
    best->note = note;
    best->freq = 440 * std::pow(2.f, (note - 69) / 12.f);
    best->vel = vel;
    best->stage = 1;
    best->age = ++s->clock;
}

static void note_off(void* p, int note) {
    for (auto& v : static_cast<Poly*>(p)->voice)
        if (v.note == note && (v.stage == 1 || v.stage == 2)) v.stage = 3;
}

static void process(void* p, const float* const*, float* const* out, int n) {
    auto* s = static_cast<Poly*>(p);
    int w1 = (int)std::lround(s->v[WAVE1]), w2 = (int)std::lround(s->v[WAVE2]);
    float to_filter = s->v[ENV] / 100, click = 1 / (0.002f * s->sr);  // 2 ms gate attack
    float att = 1 / std::max(1.f, s->v[ATTACK] * 0.001f * s->sr);
    float dec = std::exp(-1 / (s->v[DECAY] * 0.001f * s->sr));
    float rel = std::exp(-1 / (s->v[RELEASE] * 0.001f * s->sr));
    float sus = s->v[SUSTAIN] / 100, mix = s->v[MIX] / 100, k = 2 - 1.95f * s->v[RESO] / 100;
    float ratio2 = std::pow(2.f, s->v[OSC2] / 12 + s->v[DETUNE] / 1200), pitch = std::pow(2.f, s->v[PITCH] / 12);
    float gain = std::pow(10.f, s->v[GAIN] / 20) * 0.3f;
    for (int i = 0; i < n; i++) out[0][i] = out[1][i] = 0;
    for (auto& v : s->voice) {
        if (!v.stage) continue;
        double dt1 = v.freq * pitch / s->sr, dt2 = dt1 * ratio2;
        for (int i = 0; i < n && v.stage; i++) {
            if (v.stage == 1 && (v.env += att) >= 1) v.env = 1, v.stage = 2;
            else if (v.stage == 2) v.env = sus + (v.env - sus) * dec;
            else if (v.stage == 3) v.env *= rel;
            v.gate = v.stage == 3 ? v.gate * rel : std::min(1.f, v.gate + click);
            if (v.stage == 3 && std::max(v.env, v.gate) < 1e-4f) v.stage = 0, v.env = v.gate = 0;
            float x = osc(w1, v.ph1, dt1) * (1 - mix) + osc(w2, v.ph2, dt2) * mix;
            v.ph1 += dt1, v.ph2 += dt2;
            v.ph1 -= std::floor(v.ph1), v.ph2 -= std::floor(v.ph2);
            // TPT state variable lowpass, cutoff opened by the envelope
            float fc = std::min(s->v[CUTOFF] * std::exp2(FILTER_RANGE * to_filter * v.env), s->sr * 0.45f);
            float g = std::tan(PI * fc / s->sr), a1 = 1 / (1 + g * (g + k)), a2 = g * a1, a3 = g * a2;
            float v3 = x - v.ic2, v1 = a1 * v.ic1 + a2 * v3, v2 = v.ic2 + a2 * v.ic1 + a3 * v3;
            v.ic1 = 2 * v1 - v.ic1;
            v.ic2 = 2 * v2 - v.ic2;
            float amp = v.env + (v.gate - v.env) * to_filter;  // env = 100: the envelope only moves the filter
            float y = v2 * amp * v.vel * gain;
            out[0][i] += y;
            out[1][i] += y;
        }
    }
}

static const tb_plugin plugin = {TB_PLUGIN_API, "poly", "Polyphonic synth: 2 oscillators, filter, ADSR to amp and/or filter",
                                 NP, params, create, destroy, set_param, process, note_on, note_off};
TB_EXPORT const tb_plugin* tb_plugin_entry() { return &plugin; }
