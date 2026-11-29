// Der Mächtige Zerficker: 13 sound-destruction stages in series, each with its own route, mix and multifilter.
// route: 0 off, 1 on, 2 select. The rows on select take turns: main_select picks which of them plays (0 = none of them,
// 1 = the first select row, 2 = the next, ... wrapping around), so one automated value hops through the whole wreckage.
// filter: 0 = off, every other value (1..999) is another filter (type, cutoff, resonance) on the row's wet signal.
// gain: turns the wet signal of the row down or up (-60..+12 dB). The grid marks the rows that sound (group_active).
// All rows start off (the plugin is transparent). Everything is an ordinary param, so it can be locked, modulated and
// automated. The stages cross-fade when switched. A limiter at the very end keeps the output below 0 dBFS.
// Order: drive, fold, grit, clip, crush, ring, comb, tape, radio, chop, dropout, repeat, vinyl, then main gain.
#include "tb_plugin.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#define S(n) n##_ROUTE, n##_MIX, n##_FILTER, n##_GAIN  // the same in every group, behind the group's own params
enum {
    MAIN_SELECT, MAIN_GAIN, MAIN_MIX,
    DRIVE_AMOUNT, DRIVE_TONE, S(DRIVE),
    FOLD_AMOUNT, S(FOLD),
    GRIT_FUZZ, GRIT_DIRT, S(GRIT),
    CLIP_THRESH, S(CLIP),
    CRUSH_BITS, CRUSH_RATE, S(CRUSH),
    RING_FREQ, S(RING),
    COMB_FREQ, COMB_FEEDBACK, S(COMB),
    TAPE_WOBBLE, TAPE_RATE, TAPE_SAT, S(TAPE),
    RADIO_LOW, RADIO_HIGH, S(RADIO),
    CHOP_RATE, CHOP_DEPTH, CHOP_SHAPE, CHOP_PHASE, S(CHOP),
    DROP_CHANCE, DROP_LENGTH, S(DROP),
    REPEAT_SIZE, REPEAT_DECAY, S(REPEAT),
    VINYL_CRACKLE, VINYL_HISS, S(VINYL),
    NP
};
enum { ST_DRIVE, ST_FOLD, ST_GRIT, ST_CLIP, ST_CRUSH, ST_RING, ST_COMB, ST_TAPE, ST_RADIO, ST_CHOP, ST_DROP, ST_REPEAT, ST_VINYL, STAGES };
static const int ROUTE[STAGES] = {DRIVE_ROUTE, FOLD_ROUTE, GRIT_ROUTE, CLIP_ROUTE, CRUSH_ROUTE, RING_ROUTE, COMB_ROUTE,
                                  TAPE_ROUTE, RADIO_ROUTE, CHOP_ROUTE, DROP_ROUTE, REPEAT_ROUTE, VINYL_ROUTE};  // (mix, filter and gain follow it)

#define SW(g)                                                                                                            \
    {g "_route", "Route of " g ": off, on, or select (plays when main_select picks it)", "0=off 1=on 2=sel", 0, 2, 0, TB_PARAM_INT, g}, \
    {g "_mix", "Mix of " g " (wet amount)", "%", 0, 100, 100, 0, g},                                                         \
    {g "_filter", "Multifilter on the wet signal of " g ": 0 = off, each other value is another type, cutoff and resonance", "", 0, 999, 0, TB_PARAM_INT, g}, \
    {g "_gain", "Level of the wet signal of " g, "dB", -60, 12, 0, 0, g}
static const tb_param_info params[] = {
    {"main_select", "Which of the rows on select plays: 0 = none of them, 1 = the first, 2 = the next ... (wraps around)", "", 0, 13, 0, TB_PARAM_INT, "main"},
    {"main_gain", "Level after all stages", "dB", -24, 12, 0, 0, "main"},
    {"main_mix", "Dry/wet of the whole chain (0 = only the input, 100 = all stages)", "%", 0, 100, 100, 0, "main"},
    {"drive_amount", "Drive: gain into the tanh", "dB", 0, 48, 14, 0, "drive"},
    {"drive_tone", "Drive: lowpass after the saturation", "Hz", 500, 20000, 9000, 0, "drive"},
    SW("drive"),
    {"fold_amount", "Fold: wavefolder gain (1 = almost clean, more folds the wave back)", "x", 1, 16, 4, 0, "fold"},
    SW("fold"),
    {"grit_fuzz", "Grit: asymmetric hard-clip fuzz", "%", 0, 100, 60, 0, "grit"},
    {"grit_dirt", "Grit: noise that follows the signal", "%", 0, 100, 30, 0, "grit"},
    SW("grit"),
    {"clip_thresh", "Clip: hard clip threshold (the rest is made up)", "dB", -40, 0, -12, 0, "clip"},
    SW("clip"),
    {"crush_bits", "Crush: bit depth", "bits", 1, 16, 6, TB_PARAM_INT, "crush"},
    {"crush_rate", "Crush: sample rate divider", "x", 1, 64, 6, TB_PARAM_INT, "crush"},
    SW("crush"),
    {"ring_freq", "Ring: modulator frequency", "Hz", 20, 5000, 330, 0, "ring"},
    SW("ring"),
    {"comb_freq", "Comb: pitch of the metallic resonance", "Hz", 50, 5000, 440, 0, "comb"},
    {"comb_fb", "Comb: feedback (ringing)", "%", 0, 95, 75, 0, "comb"},
    SW("comb"),
    {"tape_wobble", "Tape: wow and flutter depth", "%", 0, 100, 35, 0, "tape"},
    {"tape_rate", "Tape: wobble speed", "Hz", 0.1f, 12, 0.9f, 0, "tape"},
    {"tape_sat", "Tape: saturation", "%", 0, 100, 40, 0, "tape"},
    SW("tape"),
    {"radio_low", "Radio: lows below this are cut", "Hz", 20, 2000, 400, 0, "radio"},
    {"radio_high", "Radio: highs above this are cut", "Hz", 1000, 20000, 3200, 0, "radio"},
    SW("radio"),
    {"chop_rate", "Chop: gate cycle, in ms or as a note value or bars (1/16, 1/4d, 1/1, 2/1: follows the tempo)", "ms", 10, 16000, 125, TB_PARAM_SYNC, "chop"},
    {"chop_depth", "Chop: how far the gate closes", "%", 0, 100, 100, 0, "chop"},
    {"chop_shape", "Chop: gate shape, 0 = sine, 50 = saw (falling), 100 = pulse; in between they blend", "%", 0, 100, 100, 0, "chop"},
    {"chop_phase", "Chop: shifts the gate within its cycle (the gate sits in the song: the same place every time round)", "%", 0, 100, 0, 0, "chop"},
    SW("chop"),
    {"dropout_chance", "Dropout: chance that a slice is lost", "%", 0, 100, 35, 0, "dropout"},
    {"dropout_length", "Dropout: slice length", "ms", 1, 500, 40, TB_PARAM_SYNC, "dropout"},
    SW("dropout"),
    {"repeat_size", "Repeat: length of the loop (the last audio before it is switched on)", "ms", 5, 1000, 125, TB_PARAM_SYNC, "repeat"},
    {"repeat_decay", "Repeat: level kept on each round (100 = forever)", "%", 0, 100, 90, 0, "repeat"},
    SW("repeat"),
    {"vinyl_crackle", "Vinyl: crackle", "%", 0, 100, 40, 0, "vinyl"},
    {"vinyl_hiss", "Vinyl: hiss", "%", 0, 100, 20, 0, "vinyl"},
    SW("vinyl"),
};

constexpr float PI = 3.14159265f;

struct Z {
    float sr, v[NP], act[STAGES] = {};  // act: how far each stage is on (0..mix), smoothed
    unsigned seed = 2463534242u;
    float rnd() {  // -1..1
        seed ^= seed << 13, seed ^= seed >> 17, seed ^= seed << 5;
        return seed / 2147483648.f - 1;
    }
    float rnd01() { return rnd() * 0.5f + 0.5f; }

    // coefficients, set once per block
    float drive_g = 1, drive_k = 1, clip_t = 1, ring_inc = 0, tape_depth = 0, tape_inc = 0, tape_sat = 1, chop_inc = 0, radio_lo = 0, radio_hi = 1;
    int comb_d = 1, crush_n = 1;
    // state
    float drive_lp[2] = {}, hold[2] = {}, radio_a[2][2] = {}, radio_b[2][2] = {}, ring_ph = 0, tape_ph = 0, chop_ph = 0, chop_g = 1, drop_g = 1;
    float stage_gain[STAGES] = {};
    bool playing = false;  // the transport (see time()): the chop sits in the song
    double beat0 = 0, bpm = 120, beat_now = 0;
    int crush_c = 0, drop_c = 0;
    bool drop_mute = false;
    std::vector<float> comb[2], tape[2], loop[2];
    size_t comb_w = 0, tape_w = 0, loop_w = 0;
    bool frozen = false;  // the repeater plays its loop
    size_t loop_start = 0, loop_len = 1, loop_pos = 0;
    float loop_gain = 1, pop[2] = {};
    struct Filter {  // the multifilter of a stage: a TPT state variable filter
        int type = -1;  // -1 off, 0 lp, 1 hp, 2 bp, 3 notch, 4 peak
        float a1 = 0, a2 = 0, a3 = 0, k = 2, s1[2] = {}, s2[2] = {};
    } filter[STAGES];
};

static void* create(float sr, int) {
    auto* z = new Z;
    z->sr = sr;
    for (int i = 0; i < NP; i++) z->v[i] = params[i].def;
    for (auto& b : z->comb) b.assign((size_t)(sr / 50) + 2, 0.f);
    for (auto& b : z->tape) b.assign((size_t)(sr * 0.05f), 0.f);
    for (auto& b : z->loop) b.assign((size_t)(sr * 2), 0.f);
    return z;
}
static void destroy(void* p) { delete static_cast<Z*>(p); }
static void set_param(void* p, int i, float v) { static_cast<Z*>(p)->v[i] = v; }

static float lowpass_k(float hz, float sr) { return 1 - std::exp(-2 * PI * hz / sr); }

static unsigned mix_bits(unsigned h) {
    h ^= h >> 16, h *= 0x7feb352dU, h ^= h >> 15, h *= 0x846ca68bU, h ^= h >> 16;
    return h;
}

// The multifilter value n (1..): a fixed but arbitrary type, cutoff (70 Hz..14 kHz, logarithmic) and resonance, so that
// neighbouring values sound unrelated.
static void set_filter(Z::Filter& f, int n, float sr) {
    if (n <= 0) {
        f.type = -1;
        return;
    }
    unsigned a = mix_bits(n * 2654435761u), b = mix_bits(a + 0x9e3779b9u);
    float cutoff = 70 * std::pow(200.f, (a >> 8 & 0xFFFF) / 65535.f), reso = 0.1f + 0.87f * ((b & 0xFFFF) / 65535.f);
    f.type = a % 5;
    f.k = 2 - 2 * reso;
    float g = std::tan(PI * std::min(cutoff, sr * 0.45f) / sr);
    f.a1 = 1 / (1 + g * (g + f.k)), f.a2 = g * f.a1, f.a3 = g * f.a2;
}

static float run_filter(Z::Filter& f, int c, float x) {
    float v3 = x - f.s2[c], v1 = f.a1 * f.s1[c] + f.a2 * v3, v2 = f.s2[c] + f.a2 * f.s1[c] + f.a3 * v3;
    f.s1[c] = 2 * v1 - f.s1[c], f.s2[c] = 2 * v2 - f.s2[c];
    float hp = x - f.k * v1 - v2, comp = f.k * 0.5f + 0.35f;  // (the more it resonates, the more it is turned down)
    switch (f.type) {
    case 0: return v2 * comp;
    case 1: return hp * comp;
    case 2: return v1 * f.k * comp * 1.4f;
    case 3: return (x - f.k * v1) * comp;
    default: return (v2 - hp) * comp;  // peak
    }
}

// Transparent below 0.9, then squeezed towards 1.
static float limit(float x) {
    float a = std::fabs(x);
    return a <= 0.9f ? x : std::copysign(0.9f + 0.1f * std::tanh((a - 0.9f) / 0.1f), x);
}

static void update(Z& z) {
    auto& v = z.v;
    z.drive_g = std::pow(10.f, v[DRIVE_AMOUNT] / 20);
    z.drive_k = lowpass_k(v[DRIVE_TONE], z.sr);
    z.clip_t = std::pow(10.f, v[CLIP_THRESH] / 20);
    z.ring_inc = v[RING_FREQ] / z.sr;
    z.comb_d = std::clamp((int)(z.sr / v[COMB_FREQ]), 1, (int)z.comb[0].size() - 1);
    z.tape_depth = v[TAPE_WOBBLE] / 100 * 0.004f * z.sr;
    z.tape_inc = v[TAPE_RATE] / z.sr;
    z.tape_sat = 1 + 3 * v[TAPE_SAT] / 100;
    z.radio_lo = lowpass_k(v[RADIO_LOW], z.sr);
    z.radio_hi = lowpass_k(v[RADIO_HIGH], z.sr);
    z.chop_inc = 1000 / (v[CHOP_RATE] * z.sr);
    z.crush_n = (int)v[CRUSH_RATE];
    for (int s = 0; s < STAGES; s++) {
        set_filter(z.filter[s], (int)v[ROUTE[s] + 2], z.sr);
        z.stage_gain[s] = std::pow(10.f, v[ROUTE[s] + 3] / 20);
    }
}

// The stages: x holds the dry sample of both channels on entry and the wet one on exit.
static void drive(Z& z, float* x) {
    for (int c = 0; c < 2; c++) {
        z.drive_lp[c] += z.drive_k * (std::tanh(x[c] * z.drive_g) - z.drive_lp[c]);
        x[c] = z.drive_lp[c];
    }
}
static void fold(Z& z, float* x) {
    for (int c = 0; c < 2; c++) x[c] = std::sin(x[c] * z.v[FOLD_AMOUNT] * PI / 2);
}
static void grit(Z& z, float* x) {
    float fuzz = z.v[GRIT_FUZZ] / 100, dirt = z.v[GRIT_DIRT] / 100, g = 1 + fuzz * 40, bias = 0.3f * fuzz;
    for (int c = 0; c < 2; c++) {
        float y = std::clamp(x[c] * g + bias, -1.f, 1.f) - std::clamp(bias, -1.f, 1.f);
        x[c] = y + z.rnd() * dirt * 0.5f * std::min(1.f, std::fabs(x[c]) * 4);
    }
}
static void clip(Z& z, float* x) {
    for (int c = 0; c < 2; c++) x[c] = std::clamp(x[c], -z.clip_t, z.clip_t) / z.clip_t;
}
static void crush(Z& z, float* x) {
    if (++z.crush_c >= z.crush_n) {
        z.crush_c = 0;
        float steps = std::pow(2.f, z.v[CRUSH_BITS] - 1);
        for (int c = 0; c < 2; c++) z.hold[c] = std::round(x[c] * steps) / steps;
    }
    x[0] = z.hold[0], x[1] = z.hold[1];
}
static void ring(Z& z, float* x) {
    z.ring_ph += z.ring_inc;
    z.ring_ph -= std::floor(z.ring_ph);
    float m = std::sin(2 * PI * z.ring_ph);
    x[0] *= m, x[1] *= m;
}
static void comb(Z& z, float* x) {
    float fb = z.v[COMB_FEEDBACK] / 100;
    size_t len = z.comb[0].size();
    for (int c = 0; c < 2; c++) {
        float y = x[c] + fb * z.comb[c][(z.comb_w + len - z.comb_d) % len];
        z.comb[c][z.comb_w] = y;
        x[c] = y * (1 - fb);
    }
    z.comb_w = (z.comb_w + 1) % len;
}
static void tape(Z& z, float* x) {
    size_t len = z.tape[0].size();
    z.tape_ph += z.tape_inc;
    z.tape_ph -= std::floor(z.tape_ph);
    float a = 2 * PI * z.tape_ph;
    float d = 0.006f * z.sr + z.tape_depth * (std::sin(a) + 0.35f * std::sin(a * 2.7f + 1));
    float rp = (float)z.tape_w + len - d;
    size_t i0 = (size_t)rp % len, i1 = (i0 + 1) % len;
    float fr = rp - std::floor(rp), norm = 1 / std::tanh(z.tape_sat);
    for (int c = 0; c < 2; c++) {
        z.tape[c][z.tape_w] = x[c];
        x[c] = std::tanh((z.tape[c][i0] + (z.tape[c][i1] - z.tape[c][i0]) * fr) * z.tape_sat) * norm;
    }
    z.tape_w = (z.tape_w + 1) % len;
}
static void radio(Z& z, float* x) {
    for (int c = 0; c < 2; c++) {
        float y = x[c];
        for (int k = 0; k < 2; k++) z.radio_a[c][k] += z.radio_hi * (y - z.radio_a[c][k]), y = z.radio_a[c][k];  // lowpass twice
        for (int k = 0; k < 2; k++) z.radio_b[c][k] += z.radio_lo * (y - z.radio_b[c][k]), y -= z.radio_b[c][k];  // highpass twice
        x[c] = y * 1.5f;
    }
}
static void chop(Z& z, float* x) {
    if (z.playing) {  // the same place in the cycle at the same place in the song
        double cycle = std::max(1e-3, z.v[CHOP_RATE] * 0.001 * z.bpm / 60);  // in beats
        z.chop_ph = (float)(z.beat_now / cycle - std::floor(z.beat_now / cycle));
    } else {
        z.chop_ph += z.chop_inc;
        z.chop_ph -= std::floor(z.chop_ph);
    }
    float ph = z.chop_ph + z.v[CHOP_PHASE] / 100, shape = z.v[CHOP_SHAPE] / 50;  // 0 sine, 1 saw, 2 pulse
    ph -= std::floor(ph);
    float sine = 0.5f + 0.5f * std::cos(2 * PI * ph), saw = 1 - ph, pulse = ph < 0.5f ? 1.f : 0.f;
    float open = shape < 1 ? sine + (saw - sine) * shape : saw + (pulse - saw) * (shape - 1);  // 1 = the gate is open
    z.chop_g += ((1 - z.v[CHOP_DEPTH] / 100 * (1 - open)) - z.chop_g) * 0.01f;
    x[0] *= z.chop_g, x[1] *= z.chop_g;
}
static void dropout(Z& z, float* x) {
    if (--z.drop_c <= 0) {
        z.drop_c = std::max(1, (int)(z.v[DROP_LENGTH] * 0.001f * z.sr));
        z.drop_mute = z.rnd01() < z.v[DROP_CHANCE] / 100;
    }
    z.drop_g += ((z.drop_mute ? 0.f : 1.f) - z.drop_g) * 0.005f;
    x[0] *= z.drop_g, x[1] *= z.drop_g;
}
static void repeat(Z& z, float* x) {
    if (!z.frozen) return;
    size_t len = z.loop[0].size();
    float fade = std::min(1.f, std::min(z.loop_pos, z.loop_len - z.loop_pos) / 48.f);
    for (int c = 0; c < 2; c++) x[c] = z.loop[c][(z.loop_start + z.loop_pos) % len] * z.loop_gain * fade;
    if (++z.loop_pos >= z.loop_len) z.loop_pos = 0, z.loop_gain *= z.v[REPEAT_DECAY] / 100;
}
static void vinyl(Z& z, float* x) {
    float crackle = z.v[VINYL_CRACKLE] / 100, hiss = z.v[VINYL_HISS] / 100;
    for (int c = 0; c < 2; c++) {
        if (z.rnd01() < crackle * crackle * 0.0004f) z.pop[c] = z.rnd() * 0.8f;
        z.pop[c] *= 0.9f;
        x[c] += z.pop[c] + z.rnd() * hiss * 0.03f;
    }
}
static void (*const run[STAGES])(Z&, float*) = {drive, fold, grit, clip, crush, ring, comb, tape, radio, chop, dropout, repeat, vinyl};

// How much each row is on (its mix): the rows on (1), and the picked one of those on select (2).
static void targets(const float* v, float* target) {
    int selects = 0;
    for (int s = 0; s < STAGES; s++) selects += (int)v[ROUTE[s]] == 2;
    int pick = (int)v[MAIN_SELECT] - 1, rank = 0;  // (0: none of them)
    if (selects) pick = pick < 0 ? -1 : pick % selects;
    for (int s = 0; s < STAGES; s++) {
        int route = (int)v[ROUTE[s]];
        bool on = route == 1 || (route == 2 && rank++ == pick);
        target[s] = on ? v[ROUTE[s] + 1] / 100 : 0.f;
    }
}

static int group_active(const float* values, const char* group) {
    static const char* const names[STAGES] = {"drive", "fold", "grit", "clip", "crush", "ring", "comb", "tape", "radio", "chop", "dropout", "repeat", "vinyl"};
    float target[STAGES];
    targets(values, target);
    for (int s = 0; s < STAGES; s++)
        if (std::strcmp(group, names[s]) == 0) return target[s] > 0;
    return 0;
}

static void time(void* p, const tb_time* t) {
    auto* z = static_cast<Z*>(p);
    z->playing = t->playing, z->beat0 = t->beat, z->bpm = t->bpm;
}

static void process(void* p, const float* const* in, float* const* out, int n) {
    auto* z = static_cast<Z*>(p);
    update(*z);
    float target[STAGES];
    targets(z->v, target);
    size_t len = z->loop[0].size();
    if (target[ST_REPEAT] == 0 && z->act[ST_REPEAT] < 1e-4f) z->frozen = false;
    else if (target[ST_REPEAT] > 0 && !z->frozen) {  // just switched on: loop what came in last
        z->frozen = true;
        z->loop_len = std::clamp((size_t)(z->v[REPEAT_SIZE] * 0.001f * z->sr), (size_t)16, len - 1);
        z->loop_start = (z->loop_w + len - z->loop_len) % len;
        z->loop_pos = 0;
        z->loop_gain = 1;
    }
    float gain = std::pow(10.f, z->v[MAIN_GAIN] / 20), mix = z->v[MAIN_MIX] / 100;
    double beat_inc = z->bpm / 60 / z->sr;
    for (int i = 0; i < n; i++) {
        z->beat_now = z->beat0 + i * beat_inc;
        float dry[2] = {in[0][i], in[1][i]}, x[2] = {dry[0], dry[1]};
        if (!z->frozen) {  // the repeater keeps the last two seconds
            z->loop[0][z->loop_w] = x[0], z->loop[1][z->loop_w] = x[1];
            z->loop_w = (z->loop_w + 1) % len;
        }
        for (int s = 0; s < STAGES; s++) {
            z->act[s] += (target[s] - z->act[s]) * 0.003f;
            if (target[s] == 0 && z->act[s] < 1e-4f) continue;
            float wet[2] = {x[0], x[1]};
            run[s](*z, wet);
            if (z->filter[s].type >= 0) wet[0] = run_filter(z->filter[s], 0, wet[0]), wet[1] = run_filter(z->filter[s], 1, wet[1]);
            wet[0] *= z->stage_gain[s], wet[1] *= z->stage_gain[s];
            x[0] += (wet[0] - x[0]) * z->act[s], x[1] += (wet[1] - x[1]) * z->act[s];
        }
        out[0][i] = limit((dry[0] + (x[0] - dry[0]) * mix) * gain), out[1][i] = limit((dry[1] + (x[1] - dry[1]) * mix) * gain);
    }
}

static const tb_plugin plugin = {TB_PLUGIN_API, "zerficker", "Der Maechtige Zerficker: 13 destruction stages (drive, fold, grit, clip, crush, ring, comb, tape, radio, chop, dropout, repeat, vinyl), each with route (off/on/select), mix, multifilter and gain; one selector hops through the select rows",
                                 NP, params, create, destroy, set_param, process, nullptr, nullptr, nullptr,
                                 "DER MÄCHTIGE ZERFICKER · 13 ways to ruin a perfectly good sound", group_active, time};
TB_EXPORT const tb_plugin* tb_plugin_entry() { return &plugin; }
