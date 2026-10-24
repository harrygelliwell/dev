// Synthesizes a small kit plus some melodic "vibe" sounds, so the project runs
// without external samples.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <random>
#include <sndfile.h>
#include <string>
#include <vector>

constexpr int SR = 48000;
constexpr double PI = 3.14159265358979;
static std::mt19937 rng(42);
static double noise() { return std::uniform_real_distribution<>(-1, 1)(rng); }

// Mono, or stereo when R is given.
static void write(const std::string& path, const std::vector<float>& L, const std::vector<float>* R = nullptr) {
    SF_INFO info{};
    info.samplerate = SR;
    info.channels = R ? 2 : 1;
    info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_24;
    SNDFILE* f = sf_open(path.c_str(), SFM_WRITE, &info);
    if (!f) {
        fprintf(stderr, "cannot write %s\n", path.c_str());
        return;
    }
    std::vector<float> data = L;
    if (R) {
        data.resize(L.size() * 2);
        for (size_t i = 0; i < L.size(); i++) data[2 * i] = L[i], data[2 * i + 1] = (*R)[i];
    }
    sf_writef_float(f, data.data(), L.size());
    sf_close(f);
    printf("%s\n", path.c_str());
}

static std::vector<float> buf(double secs) { return std::vector<float>((size_t)(secs * SR)); }

static double mtof(int note) { return 440 * std::pow(2.0, (note - 69) / 12.0); }
static double saw(double ph) { return 2 * (ph - std::floor(ph)) - 1; }
static double tri(double ph) { return 1 - 4 * std::fabs(ph - std::floor(ph) - 0.5); }

// Linear attack and release around a sustained middle.
static double env(double t, double len, double attack, double release) {
    return std::clamp(std::min(t / attack, (len - t) / release), 0.0, 1.0);
}

// Chamberlin state variable filter; cutoff may change per sample.
struct SVF {
    double low = 0, band = 0;
    void run(double x, double fc, double damp) {
        double f = 2 * std::sin(PI * std::min(fc, SR / 6.0) / SR);
        low += f * band;
        double high = x - low - damp * band;
        band += f * high;
    }
};

// Small Schroeder reverb (4 combs + 2 allpasses per channel), mixed in place.
static void reverb(std::vector<float>& L, std::vector<float>& R, float mix) {
    const int combs[4] = {1557, 1617, 1491, 1422}, alls[2] = {556, 441};
    for (int ch = 0; ch < 2; ch++) {
        auto& x = ch ? R : L;
        std::vector<std::vector<float>> cb, ab;
        for (int c : combs) cb.emplace_back(c + ch * 23, 0.f);
        for (int a : alls) ab.emplace_back(a + ch * 23, 0.f);
        std::vector<float> damp(4, 0.f);
        std::vector<size_t> ci(4, 0), ai(2, 0);
        for (auto& v : x) {
            float in = v * 0.15f, out = 0;
            for (int k = 0; k < 4; k++) {
                float y = cb[k][ci[k]];
                damp[k] = y * 0.7f + damp[k] * 0.3f;
                cb[k][ci[k]] = in + damp[k] * 0.84f;
                ci[k] = (ci[k] + 1) % cb[k].size();
                out += y;
            }
            for (int k = 0; k < 2; k++) {
                float b = ab[k][ai[k]];
                ab[k][ai[k]] = out + b * 0.5f;
                ai[k] = (ai[k] + 1) % ab[k].size();
                out = b - out;
            }
            v = v * (1 - mix) + out * mix * 3;
        }
    }
}

static void normalize(std::vector<float>& L, std::vector<float>* R = nullptr, float peak = 0.89f) {
    float m = 1e-9f;
    for (float v : L) m = std::max(m, std::fabs(v));
    if (R)
        for (float v : *R) m = std::max(m, std::fabs(v));
    for (auto& v : L) v *= peak / m;
    if (R)
        for (auto& v : *R) v *= peak / m;
}

// A chord of detuned oscillators through a lowpass, per channel; `osc` maps phase -> sample,
// `cutoff(t)` the filter, the result gets an envelope and reverb.
template <class Osc, class Cutoff>
static void chord_pad(const std::string& path, std::vector<int> notes, double len, double attack, double release,
                      std::vector<double> cents, Osc osc, Cutoff cutoff, double vibrato, float verb) {
    auto L = buf(len), R = buf(len);
    for (int ch = 0; ch < 2; ch++) {
        auto& out = ch ? R : L;
        SVF f;
        std::vector<double> ph(notes.size() * cents.size());
        for (auto& p : ph) p = std::uniform_real_distribution<>(0, 1)(rng);
        for (size_t i = 0; i < out.size(); i++) {
            double t = (double)i / SR, x = 0, vib = 1 + vibrato * std::sin(2 * PI * 5.5 * t + ch);
            for (size_t n = 0; n < notes.size(); n++)
                for (size_t d = 0; d < cents.size(); d++) {
                    double c = cents[d] * (ch ? -1 : 1);  // mirrored detune spreads the stereo image
                    auto& p = ph[n * cents.size() + d];
                    p += mtof(notes[n]) * std::pow(2.0, c / 1200) * vib / SR;
                    x += osc(p);
                }
            f.run(x, cutoff(t), 0.9);
            out[i] = (float)(f.low * env(t, len, attack, release));
        }
    }
    reverb(L, R, verb);
    normalize(L, &R);
    write(path, L, &R);
}

int main(int argc, char** argv) {
    std::string dir = argc > 1 ? argv[1] : "samples";

    {  // kick: pitch sweep 160 -> 45 Hz with a click
        auto s = buf(0.5);
        double ph = 0;
        for (size_t i = 0; i < s.size(); i++) {
            double t = (double)i / SR;
            double f = 45 + 115 * std::exp(-t * 30);
            ph += 2 * PI * f / SR;
            s[i] = (float)(0.95 * std::sin(ph) * std::exp(-t * 7) + 0.3 * noise() * std::exp(-t * 400));
        }
        write(dir + "/kick.wav", s);
    }
    {  // snare: tone + bright noise
        auto s = buf(0.3);
        double lp = 0;
        for (size_t i = 0; i < s.size(); i++) {
            double t = (double)i / SR;
            double n = noise();
            double hp = n - lp;
            lp += 0.3 * (n - lp);
            s[i] = (float)(0.5 * std::sin(2 * PI * 185 * t) * std::exp(-t * 25) + 0.6 * hp * std::exp(-t * 18));
        }
        write(dir + "/snare.wav", s);
    }
    {  // closed and open hat: highpassed noise
        for (auto [name, decay, len] : {std::tuple{"hat", 60.0, 0.12}, std::tuple{"openhat", 9.0, 0.5}}) {
            auto s = buf(len);
            double y1 = 0, x1 = 0;
            for (size_t i = 0; i < s.size(); i++) {
                double t = (double)i / SR, x = noise();
                y1 = 0.6 * (y1 + x - x1);
                x1 = x;
                s[i] = (float)(0.5 * y1 * std::exp(-t * decay));
            }
            write(dir + "/" + name + ".wav", s);
        }
    }
    {  // clap: three short bursts and a tail
        auto s = buf(0.35);
        double lp = 0;
        for (size_t i = 0; i < s.size(); i++) {
            double t = (double)i / SR, env = 0;
            for (double o : {0.0, 0.011, 0.022})
                if (t >= o) env = std::max(env, std::exp(-(t - o) * 180));
            env = std::max(env, t >= 0.022 ? 0.6 * std::exp(-(t - 0.022) * 14) : 0.0);
            double n = noise();
            lp += 0.5 * (n - lp);
            s[i] = (float)(0.7 * (n - lp) * env);
        }
        write(dir + "/clap.wav", s);
    }
    {  // bass: C2 saw with decay, pitch it with `track <t> pitch`
        auto s = buf(0.6);
        double f = 65.406, lp = 0;
        for (size_t i = 0; i < s.size(); i++) {
            double t = (double)i / SR;
            double saw = 2 * std::fmod(f * t, 1.0) - 1;
            double k = 0.02 + 0.15 * std::exp(-t * 12);
            lp += k * (saw - lp);
            double env = std::min(1.0, t * 400) * std::exp(-t * 3.5);
            s[i] = (float)(0.8 * lp * env);
        }
        write(dir + "/bass_c2.wav", s);
    }
    {  // rim
        auto s = buf(0.08);
        for (size_t i = 0; i < s.size(); i++) {
            double t = (double)i / SR;
            s[i] = (float)((0.6 * std::sin(2 * PI * 820 * t) + 0.3 * noise()) * std::exp(-t * 90));
        }
        write(dir + "/rim.wav", s);
    }
    {  // 808 kick: long sine, short pitch drop, gentle saturation
        auto s = buf(1.8);
        double ph = 0;
        for (size_t i = 0; i < s.size(); i++) {
            double t = (double)i / SR;
            ph += (49 + 70 * std::exp(-t * 28)) / SR;
            double x = std::sin(2 * PI * ph) * std::exp(-t * 2.2) * std::min(1.0, t * 2000);
            s[i] = (float)std::tanh(1.6 * x);
        }
        normalize(s);
        write(dir + "/kick808.wav", s);
    }
    {  // 909 kick: fast sweep, punchy body, noise click, a bit of drive
        auto s = buf(0.55);
        double ph = 0, lp = 0;
        for (size_t i = 0; i < s.size(); i++) {
            double t = (double)i / SR;
            ph += (54 + 180 * std::exp(-t * 45)) / SR;
            double n = noise();
            lp += 0.4 * (n - lp);
            double body = std::sin(2 * PI * ph) * std::exp(-t * 6.5);
            double click = (n - lp) * std::exp(-t * 900) * 0.8;
            s[i] = (float)(std::tanh(2.2 * (body + click)) / std::tanh(2.2));
        }
        normalize(s);
        write(dir + "/kick909.wav", s);
    }
    // pads (stereo, with reverb)
    chord_pad(dir + "/pad_warm.wav", {48, 52, 55, 59, 62}, 6, 1.5, 2, {-7, 0, 6},
              saw, [](double t) { return 500 + 1100 * (0.5 - 0.5 * std::cos(2 * PI * t / 6)); }, 0, 0.3f);
    chord_pad(dir + "/pad_dark.wav", {45, 48, 52, 55, 59}, 8, 2, 3, {-5, 4},
              [](double p) { return 0.6 * saw(p) + 0.4 * tri(p); },
              [](double t) { return 380 + 260 * std::sin(2 * PI * 0.15 * t); }, 0, 0.35f);
    chord_pad(dir + "/strings.wav", {53, 57, 60, 64}, 5, 0.6, 1.2, {-12, -5, 0, 5, 12},
              saw, [](double) { return 2600.0; }, 0.003, 0.25f);
    {  // rhodes: FM tine per note of Dm9, stereo tremolo
        auto L = buf(4), R = buf(4);
        for (int n : {50, 53, 57, 60, 64}) {
            double f = mtof(n);
            for (size_t i = 0; i < L.size(); i++) {
                double t = (double)i / SR;
                double idx = 2.2 * std::exp(-t * 3) + 0.3;
                double x = std::sin(2 * PI * f * t + idx * std::sin(2 * PI * f * t)) * std::exp(-t * 1.1);
                x += 0.05 * std::sin(2 * PI * f * 7 * t) * std::exp(-t * 9);  // tine "ping"
                double trem = 0.25 * std::sin(2 * PI * 4.5 * t);
                L[i] += (float)(x * (1 + trem) * std::min(1.0, t * 500));
                R[i] += (float)(x * (1 - trem) * std::min(1.0, t * 500));
            }
        }
        reverb(L, R, 0.15f);
        normalize(L, &R);
        write(dir + "/rhodes.wav", L, &R);
    }
    {  // lofi keys: decaying partials of Ebmaj7, slow pitch wobble, dull top, crackle
        auto L = buf(4), R = buf(4);
        SVF fl, fr;
        std::vector<double> ph(4 * 6, 0.0);
        for (size_t i = 0; i < L.size(); i++) {
            double t = (double)i / SR, wow = 1 + 0.004 * std::sin(2 * PI * 0.6 * t), x = 0;
            int j = 0;
            for (int n : {51, 55, 58, 62})
                for (int k = 1; k <= 6; k++, j++) {
                    ph[j] += mtof(n) * k * wow / SR;
                    x += std::sin(2 * PI * ph[j]) / std::pow(k, 1.5) * std::exp(-t * (0.9 + 0.7 * k));
                }
            x *= std::min(1.0, t * 300);
            if (std::uniform_real_distribution<>(0, 1)(rng) < 0.0006) x += noise() * 0.3;
            fl.run(x, 3000, 0.8);
            fr.run(x, 2800, 0.8);
            L[i] = (float)fl.low;
            R[i] = (float)fr.low;
        }
        reverb(L, R, 0.2f);
        normalize(L, &R);
        write(dir + "/lofi_keys.wav", L, &R);
    }
    {  // pluck: Karplus-Strong string, C4
        auto s = buf(1.5);
        size_t N = (size_t)(SR / mtof(60));
        std::vector<double> d(N);
        for (auto& v : d) v = noise();
        for (size_t i = 0; i < s.size(); i++) {
            double y = d[i % N];
            d[i % N] = 0.5 * (y + d[(i + 1) % N]) * 0.996;
            s[i] = (float)y;
        }
        normalize(s);
        write(dir + "/pluck.wav", s);
    }
    {  // bell: FM, inharmonic ratio, C5
        auto L = buf(3), R = buf(3);
        double f = mtof(72);
        for (size_t i = 0; i < L.size(); i++) {
            double t = (double)i / SR;
            double x = std::sin(2 * PI * f * t + 4 * std::exp(-t * 2) * std::sin(2 * PI * f * 3.5 * t)) * std::exp(-t * 1.2);
            L[i] = R[i] = (float)(x * std::min(1.0, t * 1000));
        }
        reverb(L, R, 0.25f);
        normalize(L, &R);
        write(dir + "/bell.wav", L, &R);
    }
    {  // 808 bass note: C2 sine, small pitch drop, saturated; play lines with `pitch`
        auto s = buf(2);
        double ph = 0;
        for (size_t i = 0; i < s.size(); i++) {
            double t = (double)i / SR;
            ph += mtof(36) * std::pow(2.0, 7 * std::exp(-t * 40) / 12) / SR;
            double x = std::sin(2 * PI * ph) * std::exp(-t * 1.3) * std::min(1.0, t * 500);
            s[i] = (float)(std::tanh(2.2 * x) / std::tanh(2.2));
        }
        normalize(s);
        write(dir + "/bass808.wav", s);
    }
    {  // vinyl: hiss, rumble and crackles - a texture to loop under a beat
        auto L = buf(8), R = buf(8);
        for (int ch = 0; ch < 2; ch++) {
            auto& out = ch ? R : L;
            SVF hiss, rumble;
            double crack = 0;
            for (size_t i = 0; i < out.size(); i++) {
                double n = noise();
                hiss.run(n, 4000, 1.2);
                rumble.run(n, 40, 1.0);
                if (std::uniform_real_distribution<>(0, 1)(rng) < 0.0003) crack = noise();
                crack *= 0.9;
                out[i] = (float)(0.03 * hiss.low + 0.2 * rumble.low + crack);
            }
        }
        normalize(L, &R, 0.5f);
        write(dir + "/vinyl.wav", L, &R);
    }
    {  // riser: noise through a rising bandpass plus a rising sine, getting louder
        auto L = buf(4), R = buf(4);
        double len = 4, ph = 0;
        for (int ch = 0; ch < 2; ch++) {
            auto& out = ch ? R : L;
            SVF bp;
            for (size_t i = 0; i < out.size(); i++) {
                double t = (double)i / SR, k = t / len;
                bp.run(noise(), 300 * std::pow(8000 / 300.0, k), 0.4);
                ph += 100 * std::pow(10, k) / SR / 2;
                out[i] = (float)((bp.band * 0.5 + 0.3 * std::sin(2 * PI * ph)) * k * k);
            }
        }
        reverb(L, R, 0.3f);
        normalize(L, &R);
        write(dir + "/riser.wav", L, &R);
    }
    return 0;
}
