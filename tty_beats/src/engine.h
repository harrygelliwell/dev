// Real-time engine and the model -> snapshot bridge.
//
// The control thread builds an immutable Snapshot for every change and
// publishes it with one atomic pointer swap, so a batch of edits is heard
// all at once. The audio thread pins the snapshot it uses with a hazard
// pointer; old snapshots are freed on the control thread in gc().
#pragma once
#include "model.h"
#include "../include/tb_plugin.h"

#include <atomic>
#include <map>
#include <memory>
#include <string>
#include <vector>

constexpr int MAX_BLOCK = 2048;
constexpr int MAX_VOICES = 4;
constexpr int CHOKE_FADE = 96;  // samples (2 ms at 48 kHz)
constexpr int MOD_BLOCK = 64;   // modulation is updated every 64 samples

struct Sample {
    std::string path;
    std::vector<float> L, R;
};

struct PluginLib {
    std::string name, so_path;
    void* handle = nullptr;
    const tb_plugin* desc = nullptr;
    long version = 0;
    ~PluginLib();
    int param_index(const std::string& id) const;
};

struct FxInstance {
    std::shared_ptr<PluginLib> lib;
    void* inst = nullptr;
    std::vector<float> applied;  // audio thread: last values sent to set_param
    FxInstance(std::shared_ptr<PluginLib> l, float sr);
    ~FxInstance();
};

struct Voice {
    const Sample* s = nullptr;
    double pos = 0;
    float gain = 0;
    int release = 0;  // > 0: fading out after a choke
};

// Per-track state that survives snapshot swaps (voices, buffers, meters).
struct TrackState {
    Voice voices[MAX_VOICES];
    float gl = 0, gr = 0;  // smoothed gains
    std::vector<float> buf[4];
    std::atomic<float> peak{0};
    long fired = -1;  // audio thread: step count of the last trigger
    TrackState();
};

struct FxRT {
    std::shared_ptr<FxInstance> fx;
    std::vector<float> params;
    std::vector<float> mod;  // audio thread: LFO offsets per param
    bool modulated = false;
    bool bypass = false;
};

struct TrackRT {
    std::shared_ptr<TrackState> st;
    std::shared_ptr<Sample> sample;
    std::vector<float> pattern;  // velocity per step, 0 = rest
    std::vector<float> nudge;    // offset per step, in steps
    float gain_db = 0, pan = 0, pitch = 0;
    bool audible = true;
    float mod_gain = 0, mod_pan = 0, mod_pitch = 0;  // audio thread: LFO offsets
    float gl = 0, gr = 0, rate = 1;                  // derived from the above per block
    int choke = 0;
    bool free = false;
    std::vector<FxRT> fx;
};

enum LfoShape { SINE, TRI, SAW, SAWDOWN, SQUARE, RANDOM };

// Per-LFO state that survives snapshot swaps.
struct LfoState {
    double phase = 0;  // 0..1, without the phase offset
    float value = 0;   // last output, -1..1 scaled by depth
    float held = 0;    // current random value
    unsigned seed = 0x9E3779B9;
    std::atomic<float> out{0};
};

struct LfoRT {
    std::shared_ptr<LfoState> st;
    int shape = SINE;
    bool sync = true, reset = false;
    double rate = 1;  // beats per cycle if sync, else Hz
    float depth = 1, phase = 0;
    float mod_rate = 0, mod_depth = 0, mod_phase = 0;  // audio thread
};

// One route: adds lfo value * amount to *acc (a mod_* field in this snapshot).
struct ModRT {
    int lfo;
    float amount;
    float* acc;
    bool to_lfo;
};

struct Snapshot {
    unsigned long seq = 0;
    double bpm = 120;
    int loop_steps = STEPS_PER_BAR;
    bool playing = false;
    unsigned rewind = 0;
    float master_db = 0, mod_master = 0;
    float master_gain = 1;  // derived per block
    std::vector<LfoRT> lfos;
    std::vector<ModRT> mods;
    std::vector<TrackRT> tracks;
    std::vector<FxRT> master_fx;
    std::shared_ptr<TrackState> master;
    std::shared_ptr<Sample> preview;  // one-shot audition, (re)started when preview_seq changes
    unsigned preview_seq = 0;
};

class Engine {
public:
    explicit Engine(float sr);
    ~Engine();
    void publish(Snapshot* s);
    void gc();
    void process(float* outL, float* outR, int frames);  // audio thread

    float sr;
    std::atomic<double> position{0};  // in steps, within the loop
    std::atomic<long> free_step{0};   // steps since play/rewind, drives free tracks
    std::atomic<unsigned long> blocks{0};

private:
    void process_block(Snapshot& s, float* outL, float* outR, int n);
    void fire(Snapshot& s, TrackRT& t, long step);
    void apply_new_snapshot(Snapshot& s);
    void update_mods(Snapshot& s, int n);

    std::atomic<Snapshot*> current_{nullptr};
    std::atomic<Snapshot*> hazard_{nullptr};
    std::vector<Snapshot*> retired_;
    unsigned long next_seq_ = 1;
    unsigned long last_seq_ = 0;  // audio thread
    unsigned rewind_seen_ = ~0u;
    int step_ = 0;     // step within the loop
    double frac_ = 0;  // progress through the step, 0..1
    long count_ = 0;   // monotonic step counter, never reset
    long free_ = 0;    // steps since the last rewind
    Voice preview_;
    unsigned preview_seen_ = 0;
    bool loop_restart_ = false, rewound_ = false;  // pending LFO resets
};

// Shared between runtimes (live + offline render).
struct Library {
    std::map<std::string, std::shared_ptr<PluginLib>> plugins;
    std::map<std::string, std::weak_ptr<Sample>> samples;
    std::string root;  // project root, for resolving relative paths
    std::shared_ptr<Sample> load_sample(const std::string& path, float sr, std::string& err);
    std::string resolve(const std::string& path) const;
};

// Owns an Engine plus the persistent per-id objects behind its snapshots.
class Runtime {
public:
    Runtime(Library& lib, float sr) : engine(sr), lib_(lib) {}
    // Returns "" on success, otherwise an error (nothing is published then).
    std::string sync(const Model& m);
    float track_peak(int track_id) const;
    float master_peak() const { return master_ ? master_->peak.load() : 0; }
    std::string preview(const std::string& path);  // takes effect with the next sync()
    float lfo_value(int lfo_id) const;
    Engine engine;

private:
    std::string build_fx(const std::vector<FxModel>& in, std::vector<FxRT>& out,
                         std::map<int, std::shared_ptr<FxInstance>>& keep);
    Library& lib_;
    std::map<int, std::shared_ptr<TrackState>> tracks_;
    std::map<int, std::shared_ptr<FxInstance>> fx_;
    std::map<std::string, std::shared_ptr<Sample>> samples_;
    std::shared_ptr<TrackState> master_;
    std::map<int, std::shared_ptr<LfoState>> lfos_;
    std::shared_ptr<Sample> preview_;
    unsigned preview_seq_ = 0;
};

std::vector<float> parse_pattern(const std::string& p, std::string& err);
int parse_shape(const std::string& s);  // LfoShape, -1 if unknown
// "1/8", "1/8t", "1/4d", "2" (bars) -> sync, beats per cycle; "0.5hz" -> free, Hz.
bool parse_rate(const std::string& s, bool& sync, double& value);
