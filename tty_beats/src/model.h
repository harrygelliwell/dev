// Project model: plain values, owned by the control thread.
// Every command edits a Model; Runtime::sync() turns it into a render snapshot.
#pragma once
#include <map>
#include <string>
#include <vector>

struct FxModel {
    int id = 0;
    std::string plugin;
    std::map<std::string, float> params;  // param id -> value
    bool bypass = false;
};

struct TrackModel {
    int id = 0;
    std::string name;
    std::string sample;   // path as given by the user
    std::string pattern;       // step string, see parse_pattern()
    std::vector<float> nudge;  // microtiming per step in % of a 16th (-50..50), repeats like the pattern
    float gain_db = 0, pan = 0, pitch = 0;
    int choke = 0;  // choke group, 0 = off; a hit cuts all voices of its group
    bool free = false;  // runs on its own length, ignores the loop (reset only by stop/rewind)
    bool mute = false, solo = false;
    std::vector<FxModel> fx;
};

// Modulation target: a track, master or LFO parameter, or a plugin parameter.
struct ModTarget {
    int track = 0;  // track id; 0 = master (unless lfo is set)
    int lfo = 0;    // lfo id: a parameter of that LFO
    int fx = 0;     // fx id: a plugin parameter in the owner's chain
    std::string param;
    bool operator==(const ModTarget&) const = default;
};

struct Route {
    ModTarget target;
    float amount = 0;  // in the target's units (octaves for an LFO's rate)
};

struct LfoModel {
    int id = 0;
    std::string name, shape = "sine", rate = "1/4";  // see parse_shape(), parse_rate()
    float depth = 1, phase = 0;
    bool reset = false;  // restart at every loop start
    std::vector<Route> routes;
};

struct Model {
    double bpm = 120;
    int loop_bars = 1;
    float master_db = 0;
    std::vector<TrackModel> tracks;
    std::vector<FxModel> master_fx;
    std::vector<LfoModel> lfos;
    int next_id = 1;

    // Transport: not part of undo history.
    bool playing = false;
    unsigned rewind = 0;  // bumped to jump back to the loop start
};

constexpr int STEPS_PER_BAR = 16;

// "bass.filter.cutoff" style name of a target, "" if it no longer resolves.
std::string target_name(const Model& m, const ModTarget& t);
