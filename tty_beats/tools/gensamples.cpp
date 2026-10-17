// Synthesizes a small one-shot kit so the project runs without external samples.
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

static void write(const std::string& path, const std::vector<float>& s) {
    SF_INFO info{};
    info.samplerate = SR;
    info.channels = 1;
    info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_24;
    SNDFILE* f = sf_open(path.c_str(), SFM_WRITE, &info);
    if (!f) {
        fprintf(stderr, "cannot write %s\n", path.c_str());
        return;
    }
    sf_writef_float(f, s.data(), s.size());
    sf_close(f);
    printf("%s\n", path.c_str());
}

static std::vector<float> buf(double secs) { return std::vector<float>((size_t)(secs * SR)); }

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
    return 0;
}
