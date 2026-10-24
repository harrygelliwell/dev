// Real-time engine and the model -> snapshot bridge.
//
// The control thread builds an immutable Snapshot for every change and
// publishes it with one atomic pointer swap, so a batch of edits is heard
// all at once. The audio thread pins the snapshot it uses with a hazard
// pointer; old snapshots are freed on the control thread in gc().
#pragma once
#include "model.h"
#include "../include/tb_plugin.h"

#include <array>
#include <atomic>
#include <map>
#include <memory>
#include <string>
#include <vector>

constexpr int MAX_BLOCK = 2048;
constexpr int MAX_VOICES = 4;
constexpr int CHOKE_FADE = 96;  // samples (2 ms at 48 kHz)
constexpr int MOD_BLOCK = 64;   // modulation is updated every 64 samples
constexpr int MAX_NOTES = 16;   // notes of a step (a chord): a track holds that many at once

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
    double rate = 1;  // the note's pitch relative to the track's root
};

// Per-track state that survives snapshot swaps (voices, buffers, meters).
struct TrackState {
    Voice voices[MAX_VOICES];
    float gl = 0, gr = 0;  // smoothed gains
    std::array<float, MAX_BLOCK> buf[4];
    std::atomic<float> peak{0};
    long fired = -1;  // audio thread: step count of the last hit
    int repeats_left = 0;  // audio thread: pending repeat hits of the last step (x[4])
    double repeat_at = 0, repeat_dt = 0;  // next repeat and spacing, in absolute steps
    long repeat_idx = 0;  // the step that repeats ...
    size_t repeat_pat = 0;  // ... in this pattern
    int held[16];         // notes sounding on a synth/midi track
    int nheld = 0, held_channel = 1;
    double off_at = -1;  // when they stop, in absolute steps; -1 = at the next note
    TrackState();
};

struct FxRT {
    std::shared_ptr<FxInstance> fx;
    std::vector<float> params;
    std::vector<float> mod;  // audio thread: LFO offsets per param
    bool modulated = false;
    bool bypass = false;
};

// Plays when count % every == 0 (every N-th time) and with probability prob.
struct Cond {
    int every = 1;
    float prob = 1;
};

// One step of a pattern: x{25%}[8]{12%} = hit with a condition, repeat with its own.
struct Step {
    float vel = 0;    // 0 = rest
    int repeats = 1;  // hits within the step
    float nudge = 0;  // x~30: offset in steps, added to the track's nudge list
    std::vector<int> notes;      // x:c3,e3 (MIDI numbers); empty = the track's root
    float len = 0, len_ms = 0;   // x(2) steps or x(120ms); 0 = until the next note
    Cond cond, repeat_cond;
};

// A lock in a snapshot: sets *base (a value in this snapshot) while active.
struct LockRT {
    int step;
    float* base;
    float value, orig;
    Cond cond;
    bool on = false;  // audio thread
};

enum TrackKind { SAMPLE, SYNTH, MIDI };

// A track's steps in one pattern.
struct PatRT {
    std::vector<Step> steps;
    std::vector<float> nudge;  // offset per step, in steps
    std::vector<LockRT> locks;
};

struct TrackRT {
    int kind = SAMPLE, channel = 1, root = 60;
    std::shared_ptr<TrackState> st;
    std::shared_ptr<Sample> sample;
    std::vector<PatRT> pats;  // one per pattern
    float gain_db = 0, pan = 0, pitch = 0;
    bool audible = true;
    float mod_gain = 0, mod_pan = 0, mod_pitch = 0;  // audio thread: LFO offsets
    float gl = 0, gr = 0, rate = 1;                  // derived from the above per block
    int choke = 0;
    bool free = false;
    std::vector<int> triggers;  // LFOs (indices) restarted by each hit
    std::vector<FxRT> fx;
};

enum LfoShape { SINE, TRI, SAW, SAWDOWN, SQUARE, RANDOM };

// Per-LFO state that survives snapshot swaps.
struct LfoState {
    double phase = 0;  // 0..1, without the phase offset
    float value = 0;   // last output, -1..1 scaled by depth
    float held = 0;    // current random value
    unsigned seed = 0x9E3779B9;
    bool done = true;  // oneshot finished (or not started yet)
    std::atomic<float> out{0};
};

struct LfoRT {
    std::shared_ptr<LfoState> st;
    int shape = SINE;
    bool sync = true, reset = false, oneshot = false, uni = false;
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
    int lo = 0, hi = STEPS_PER_BAR;  // the playhead cycles through the steps [lo, hi)
    bool song = false;               // plays the arrangement, else the pattern `cur`
    int cur = 0;
    std::vector<int> pat_len;           // steps per pattern
    std::vector<int> bar_pat, bar_run;  // song: the pattern in each bar and the first bar of its run
    bool playing = false;
    unsigned rewind = 0;
    unsigned jump_seq = 0;  // the playhead moves to jump_step when this changes
    int jump_step = 0;
    float master_db = 0, mod_master = 0;
    float master_gain = 1;  // derived per block
    std::vector<LfoRT> lfos;
    std::vector<ModRT> mods;
    std::vector<TrackRT> tracks;
    std::vector<FxRT> master_fx;
    std::shared_ptr<TrackState> master;
    std::shared_ptr<Sample> preview;  // one-shot audition, (re)started when preview_seq changes
    unsigned preview_seq = 0;
    bool preview_on = false;  // false: fade out (the sample stays referenced while it fades)
};

// MIDI events of one process() call, for the backend to send.
struct MidiOut {
    struct Event {
        int frame;
        unsigned char data[3];
    } events[1024];
    int count = 0;
};

class Engine {
public:
    explicit Engine(float sr);
    ~Engine();
    void publish(Snapshot* s);
    void gc();
    void process(float* outL, float* outR, int frames, MidiOut* midi = nullptr);  // audio thread

    float sr;
    std::atomic<double> position{0};  // in steps, within the loop
    std::atomic<long> free_step{0};   // steps since play/rewind, drives free tracks
    std::atomic<unsigned long> blocks{0};

private:
    void process_block(Snapshot& s, float* outL, float* outR, int n);
    PatRT* locate(const Snapshot& s, TrackRT& t, int g, bool next, long& local) const;
    void fire(Snapshot& s, TrackRT& t, bool next);
    bool passes(const Cond& c, long count);
    void hit(Snapshot& s, TrackRT& t, const Step& step);
    void note(TrackRT& t, int note, float vel);  // vel 0 = off
    void notes_off(TrackRT& t);
    double fire_due(Snapshot& s);
    void apply_new_snapshot(Snapshot& s);
    void update_mods(Snapshot& s, int n);

    std::atomic<Snapshot*> current_{nullptr};
    std::atomic<Snapshot*> hazard_{nullptr};
    std::vector<Snapshot*> retired_;
    unsigned long next_seq_ = 1;
    unsigned long last_seq_ = 0;  // audio thread
    unsigned rewind_seen_ = ~0u, jump_seen_ = 0;
    int step_ = 0;     // step within the loop
    double frac_ = 0;  // progress through the step, 0..1
    long count_ = 0;   // monotonic step counter, never reset
    long free_ = 0;    // steps since the last rewind
    Voice preview_;
    unsigned preview_seen_ = 0;
    bool loop_restart_ = false, rewound_ = false;  // pending LFO resets
    long loops_ = 0;           // loop passes since the last rewind
    unsigned rng_ = 0x2545F491;  // step probabilities; reseeded on rewind
    MidiOut* midi_ = nullptr;
    int frame_ = 0;  // position within the current process() call, for MIDI events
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
    void preview_stop() { preview_on_ = false, preview_seq_++; }
    float lfo_value(int lfo_id) const;
    Engine engine;

private:
    std::string build_fx(const std::vector<FxModel>& in, double bpm, std::vector<FxRT>& out,
                         std::map<int, std::shared_ptr<FxInstance>>& keep);
    Library& lib_;
    std::map<int, std::shared_ptr<TrackState>> tracks_;
    std::map<int, std::shared_ptr<FxInstance>> fx_;
    std::map<std::string, std::shared_ptr<Sample>> samples_;
    std::shared_ptr<TrackState> master_;
    std::map<int, std::shared_ptr<LfoState>> lfos_;
    std::shared_ptr<Sample> preview_;
    unsigned preview_seq_ = 0;
    bool preview_on_ = false;
};

// A pattern's steps as text: one char each with its {condition} and [repeat] parts.
std::vector<std::string> pattern_steps(const std::string& p);
std::vector<Step> parse_pattern(const std::string& p, std::string& err);
int parse_note(const std::string& s);  // "c4" = 60, "eb3", "f#2"; -1 if not a note
std::string note_name(int note);
int parse_shape(const std::string& s);  // LfoShape, -1 if unknown
bool parse_cond(const std::string& s, Cond& c);  // "4" every 4th time, "25%" chance
// "1/8", "1/8t", "1/4d", "2" (bars) -> sync, beats per cycle; "0.5hz" -> free, Hz.
bool parse_rate(const std::string& s, bool& sync, double& value);
// A rate (see parse_rate) as the value of a "ms" or "Hz" param at `bpm`; false if not a rate.
bool rate_value(const std::string& s, const std::string& unit, double bpm, float& value);
