// Project model: plain values, owned by the control thread.
// Every command edits a Model; Runtime::sync() turns it into a render snapshot.
#pragma once
#include <algorithm>
#include <cmath>
#include <map>
#include <string>
#include <vector>

struct FxModel {
    int id = 0;
    std::string plugin;
    std::map<std::string, float> params;        // param id -> value
    std::map<std::string, std::string> synced;  // param id -> note value (1/8), converted with the tempo
    bool bypass = false;
};

// Modulation target: a track, master or LFO parameter, or a plugin parameter.
struct ModTarget {
    int track = 0;  // track id; 0 = master (unless lfo is set)
    int lfo = 0;    // lfo id: a parameter of that LFO
    int fx = 0;     // fx id: a plugin parameter in the owner's chain
    std::string param;
    bool operator==(const ModTarget&) const = default;
};

// Parameter lock: while this step's hit sounds (until the track's next hit) the
// target - a param of the track or its effects - has this value.
struct Lock {
    int step = 0;  // pattern step, 0-based
    ModTarget target;
    float value = 0;
    std::string cond;  // "", "4" (every 4th time) or "25%"
};

// A track's steps in one pattern.
struct TrackSteps {
    std::string pattern;       // step string, see parse_pattern()
    std::vector<float> nudge;  // microtiming per step in % of a 16th (-50..50), repeats like the pattern
    std::vector<Lock> locks;
};

// Amplitude envelope of a sample hit, in ms (sustain: level 0..1). The defaults leave the sample as it is.
// The gate is the whole sample: the release is the last `release` ms of it.
// Each stage has a tension (-1..1): 0 is a straight line, positive starts slow and ends fast, negative the other way.
struct Envelope {
    float attack = 0, decay = 0, sustain = 1, release = 0;
    float attack_t = 0, decay_t = 0, release_t = 0;
    bool bypass = false;  // the values stay, the sample plays as it is
    bool neutral() const { return bypass || (attack <= 0 && decay <= 0 && sustain >= 1 && release <= 0); }
    // Progress 0..1 of a stage at x (0..1) along it.
    static double shape(double x, double tension) {
        if (std::fabs(tension) < 1e-3) return x;
        double k = tension * 5;
        return std::expm1(k * x) / std::expm1(k);
    }
    // Level `age` ms after the hit with `left` ms of the sample remaining.
    float level(double age, double left) const {
        double l = age < attack ? shape(age / attack, attack_t)
                 : age < attack + decay ? 1 - (1 - sustain) * shape((age - attack) / decay, decay_t) : sustain;
        if (release > 0 && left < release) l *= 1 - shape(1 - std::max(0.0, left) / release, release_t);
        return (float)l;
    }
};

// A filter on every voice of a sample track, with an envelope of its own: the cutoff goes up by `amount`
// octaves times the envelope's level (0..1) over the sample, like the amplitude envelope.
struct VoiceFilter {
    std::string type = "off";  // off | lp | hp | bp
    float cutoff = 2000, res = 0.1f, amount = 0;  // Hz, 0..1, octaves
    Envelope env;
};

inline int vcf_type_index(const std::string& type) { return type == "lp" ? 1 : type == "hp" ? 2 : type == "bp" ? 3 : 0; }

// What a ghost note (o) changes about the track while it sounds, relative to the current value.
struct GhostLock {
    ModTarget target;  // a param of the track or its effects
    float offset = 0;  // in the param's units
};

struct TrackModel {
    int id = 0;
    std::string name;
    std::string kind = "sample";  // sample | synth (fx[0] is the instrument) | midi
    int channel = 1;              // midi: 1..16
    int root = 60;                // note of an x without one (c4); samples play at this pitch
    std::string sample;   // path as given by the user
    std::vector<TrackSteps> steps;  // one per Model::patterns
    float ghost_vel = -35;          // a ghost note (o) is a hit of velocity 75% plus this, in percent points (-35: 40%)
    std::vector<GhostLock> ghost;
    float gain_db = 0, pan = 0, pitch = 0;
    int choke = 0;  // choke group, 0 = off; a hit cuts all voices of its group
    Envelope env;   // sample tracks
    VoiceFilter vcf;  // sample tracks
    bool free = false;  // runs on its own length, ignores the loop (reset only by stop/rewind)
    bool mute = false, solo = false;
    std::vector<FxModel> fx;
};

struct Route {
    ModTarget target;
    float amount = 0;  // in the target's units (octaves for an LFO's rate)
};

// A curve over the song: the target's value at bars (1-based, fractions allowed), held before the
// first and after the last point. Only the song view plays it.
struct AutoPoint {
    double bar = 1;
    float value = 0;
};

struct AutoModel {
    ModTarget target;
    bool step = false;  // jump at each point instead of a ramp to the next
    std::vector<AutoPoint> points;  // sorted by bar
};

struct LfoModel {
    int id = 0;
    std::string name, shape = "sine", rate = "1/4";  // see parse_shape(), parse_rate()
    float depth = 1, phase = 0;
    bool reset = false;    // restart at every loop start
    int trigger = 0;       // track id: restart on each of its hits, 0 = off
    bool oneshot = false;  // one cycle per restart, then hold the end value
    bool uni = false;      // output 0..1 instead of -1..1
    std::vector<Route> routes;
};

// A pattern is the steps of all tracks (TrackModel::steps[i]) plus a length.
struct PatternModel {
    std::string name;
    int bars = 1;
};

constexpr int MAX_SONG_BARS = 256;

struct Model {
    double bpm = 120;
    std::vector<PatternModel> patterns{{"p1", 1}};
    int cur = 0;  // the pattern being edited and, in the pattern view, played
    // Song: the pattern in each bar (-1 = none) and the loop markers (bars, inclusive).
    std::vector<int> song;
    int loop_from = 1, loop_to = 4;
    float master_db = 0;
    std::vector<TrackModel> tracks;
    std::vector<FxModel> master_fx;
    std::vector<LfoModel> lfos;
    std::vector<AutoModel> autos;
    int next_id = 1;

    // Transport: not part of undo history.
    bool playing = false;
    unsigned rewind = 0;  // bumped to jump back to the loop start
    bool song_view = false;  // plays the song instead of the current pattern
    unsigned jump_seq = 0;   // bumped to move the playhead to jump_step
    int jump_step = 0;

    int bars() const { return patterns[cur].bars; }
    // Markers on the same bar: the loop is off, the song plays through (the markers stay).
    bool loop_on() const { return loop_from != loop_to; }
    // Bars (0-based, end exclusive) the song view plays: the loop, or the whole arrangement.
    int song_lo() const { return loop_on() ? loop_from - 1 : 0; }
    int song_hi() const { return loop_on() ? loop_to : std::max(1, (int)song.size()); }
    // Bars of one pass: the pattern, or in the song view the loop (or the whole song).
    int loop_bars() const { return song_view ? song_hi() - song_lo() : bars(); }
};

constexpr int STEPS_PER_BAR = 16;

// How an effect slot is called in commands and listings: its plugin, or its position (1-based) if
// another slot has the same plugin.
std::string fx_name(const std::vector<FxModel>& chain, size_t i);

// "bass filter cutoff" style name of a target, "" if it no longer resolves.
std::string target_name(const Model& m, const ModTarget& t);
