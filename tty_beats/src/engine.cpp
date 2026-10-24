#include "engine.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <sndfile.h>
#include <sstream>

static float db2lin(float db) { return std::pow(10.f, db / 20.f); }

// ---------------------------------------------------------------- objects

PluginLib::~PluginLib() {
    if (handle) dlclose(handle);
}

int PluginLib::param_index(const std::string& id) const {
    for (int i = 0; i < desc->num_params; i++)
        if (id == desc->params[i].id) return i;
    return -1;
}

FxInstance::FxInstance(std::shared_ptr<PluginLib> l, float sr) : lib(std::move(l)) {
    inst = lib->desc->create(sr, MAX_BLOCK);
    applied.assign(lib->desc->num_params, NAN);
}

FxInstance::~FxInstance() {
    if (inst) lib->desc->destroy(inst);
}

TrackState::TrackState() {
    for (auto& b : buf) b.fill(0.f);
}

int parse_shape(const std::string& s) {
    const char* names[] = {"sine", "tri", "saw", "sawdown", "square", "random"};
    for (int i = 0; i < 6; i++)
        if (s == names[i]) return i;
    return -1;
}

bool parse_rate(const std::string& s, bool& sync, double& value) {
    char* end;
    double a = std::strtod(s.c_str(), &end);
    std::string rest = end;
    if (rest == "hz" || rest == "Hz") {
        sync = false;
        value = a;
        return a > 0 && a <= 100;
    }
    double b = 1;
    if (!rest.empty() && rest[0] == '/') {
        b = std::strtod(rest.c_str() + 1, &end);
        rest = end;
    }
    double beats = 4 * a / b;  // "1" = one bar
    if (rest == "t") beats *= 2.0 / 3;
    else if (rest == "d") beats *= 1.5;
    else if (!rest.empty()) return false;
    sync = true;
    value = beats;
    return a > 0 && b > 0 && beats >= 1.0 / 16 && beats <= 256;
}

bool rate_value(const std::string& s, const std::string& unit, double bpm, float& value) {
    bool sync;
    double v;
    if (!parse_rate(s, sync, v)) return false;
    double hz = sync ? bpm / 60.0 / v : v;
    value = (float)(unit == "ms" ? 1000.0 / hz : hz);
    return true;
}

std::vector<std::string> pattern_steps(const std::string& p) {
    std::vector<std::string> steps;
    for (size_t i = 0; i < p.size(); i++) {
        if (p[i] == ' ' || p[i] == '|') continue;
        if (p[i] == '~' && !steps.empty()) {  // ~-20: a sign, then digits ('.' and '-' are rests)
            size_t j = i + 1;
            if (j < p.size() && (p[j] == '-' || p[j] == '+')) j++;
            while (j < p.size() && isdigit((unsigned char)p[j])) j++;
            steps.back() += p.substr(i, j - i);
            i = j - 1;
        } else if (p[i] == ':' && !steps.empty()) {  // :c3,eb4 - letter, accidental, octave digit
            size_t j = i + 1;
            while (j < p.size() && strchr("abcdefgABCDEFG", p[j])) {
                j++;
                if (j < p.size() && (p[j] == '#' || p[j] == 'b')) j++;
                if (j < p.size() && isdigit((unsigned char)p[j])) j++;
                if (j < p.size() && p[j] == ',') j++;
                else break;
            }
            steps.back() += p.substr(i, j - i);
            i = j - 1;
        } else if ((p[i] == '[' || p[i] == '{' || p[i] == '(') && !steps.empty()) {
            size_t j = p.find(p[i] == '[' ? ']' : p[i] == '{' ? '}' : ')', i);
            if (j == std::string::npos) j = p.size() - 1;
            steps.back() += p.substr(i, j - i + 1);
            i = j;
        } else {
            steps.push_back(p.substr(i, 1));
        }
    }
    return steps;
}

int parse_note(const std::string& s) {
    static const int pcs[] = {9, 11, 0, 2, 4, 5, 7};  // a..g
    if (s.size() < 2 || tolower(s[0]) < 'a' || tolower(s[0]) > 'g') return -1;
    int n = pcs[tolower(s[0]) - 'a'];
    size_t i = 1;
    if (s[i] == '#' || s[i] == 'b') n += s[i++] == '#' ? 1 : -1;
    if (i + 1 != s.size() || !isdigit((unsigned char)s[i])) return -1;
    n += (s[i] - '0' + 1) * 12;
    return n >= 0 && n <= 127 ? n : -1;
}

std::string note_name(int n) {
    static const char* names[] = {"c", "c#", "d", "d#", "e", "f", "f#", "g", "g#", "a", "a#", "b"};
    return names[n % 12] + std::to_string(n / 12 - 1);
}

bool parse_cond(const std::string& s, Cond& c) {
    char* end;
    double v = std::strtod(s.c_str(), &end);
    if (std::string(end) == "%") return (c.prob = (float)(v / 100)) > 0 && v <= 100;
    return *end == 0 && (c.every = (int)v) >= 1 && v == c.every;
}

std::vector<Step> parse_pattern(const std::string& p, std::string& err) {
    std::vector<Step> v;
    for (auto& text : pattern_steps(p)) {
        Step st;
        char c = text[0];
        if (c == '.' || c == '-' || c == '_') st.vel = 0;
        else if (c == 'x') st.vel = 0.75f;
        else if (c == 'X') st.vel = 1.f;
        else if (c == 'o') st.vel = 0.4f;
        else if (c >= '1' && c <= '9') st.vel = (c - '0') / 9.f;
        else {
            err = std::string("bad pattern char '") + c + "' (use . x X o 1-9, spaces and | are ignored)";
            return {};
        }
        // char :notes? ~nudge? {cond}? [n]? {cond}? (length)?  - a {cond} after [n] belongs to the repeat
        bool repeat = false, step_cond = false, repeat_cond = false, nudged = false, ok = true;
        for (size_t i = 1; i < text.size() && ok;) {
            if (text[i] == ':') {
                size_t j = text.find_first_of("~[{(", i);
                std::string list = text.substr(i + 1, j == std::string::npos ? std::string::npos : j - i - 1);
                std::istringstream in(list);
                for (std::string n; ok && std::getline(in, n, ',');) {
                    int note = parse_note(n);
                    ok = note >= 0 && (int)st.notes.size() < MAX_NOTES;
                    st.notes.push_back(note);
                }
                ok = ok && !list.empty() && list.back() != ',';
                i = j == std::string::npos ? text.size() : j;
                continue;
            }
            if (text[i] == '(') {  // (2) steps, (0.3), (50%), (120ms)
                size_t j = text.find(')', i);
                std::string in = text.substr(i + 1, j == std::string::npos ? std::string::npos : j - i - 1);
                char* end;
                double v = std::strtod(in.c_str(), &end);
                std::string unit = end;
                ok = j != std::string::npos && v > 0 && st.len == 0 && st.len_ms == 0 && (unit.empty() || unit == "%" || unit == "ms");
                if (unit == "ms") st.len_ms = (float)v;
                else st.len = (float)(unit == "%" ? v / 100 : v);
                i = j == std::string::npos ? text.size() : j + 1;
                continue;
            }
            if (text[i] == '~') {
                size_t j = text.find_first_of("[{", i);
                std::string num = text.substr(i + 1, j == std::string::npos ? std::string::npos : j - i - 1);
                char* end;
                double v = std::strtod(num.c_str(), &end);
                ok = !nudged && !num.empty() && *end == 0 && v >= -50 && v <= 50;
                st.nudge = (float)(v / 100);
                nudged = true;
                i = j == std::string::npos ? text.size() : j;
                continue;
            }
            char open = text[i], close = open == '[' ? ']' : '}';
            size_t j = text.find(close, i);
            if (j == std::string::npos || (open != '[' && open != '{')) {
                ok = false;
                break;
            }
            std::string in = text.substr(i + 1, j - i - 1);
            if (open == '[') {
                char* end;
                st.repeats = (int)strtol(in.c_str(), &end, 10);
                ok = !repeat && *end == 0 && st.repeats >= 1 && st.repeats <= 128;
                repeat = true;
            } else {
                bool& seen = repeat ? repeat_cond : step_cond;  // one each, the step's before [n]
                ok = !seen && parse_cond(in, repeat ? st.repeat_cond : st.cond);
                seen = true;
            }
            i = j + 1;
        }
        if (!ok) {
            err = "bad step '" + text + "' (x:c3,e3 notes, x~30 nudge -50..50, x{4} every 4th time, x{25%} chance, x[8] repeat 2..128, x(2) length in steps/%/ms; all: x:c3~-10{50%}[8]{4}(50%))";
            return {};
        }
        v.push_back(st);
    }
    if (v.size() > 1024) err = "pattern too long (max 1024 steps)";
    return v;
}

// ---------------------------------------------------------------- engine

Engine::Engine(float sr_) : sr(sr_) {}

Engine::~Engine() {
    delete current_.load();
    for (auto* s : retired_) delete s;
}

void Engine::publish(Snapshot* s) {
    s->seq = next_seq_++;
    Snapshot* old = current_.exchange(s);
    if (old) retired_.push_back(old);
}

void Engine::gc() {
    Snapshot* h = hazard_.load();
    std::erase_if(retired_, [h](Snapshot* s) {
        if (s == h) return false;
        delete s;
        return true;
    });
}

void Engine::apply_new_snapshot(Snapshot& s) {
    if (s.rewind != rewind_seen_) {
        rewind_seen_ = s.rewind;
        step_ = s.lo;
        frac_ = 0;
        free_ = 0;
        count_++;
        loops_ = 0;
        rng_ = 0x2545F491;  // the same random choices after every rewind
        rewound_ = true;
        for (auto& t : s.tracks) t.st->repeats_left = 0;
    }
    if (s.jump_seq != jump_seen_) {
        jump_seen_ = s.jump_seq;
        step_ = s.jump_step;
        frac_ = 0;
        count_++;
        for (auto& t : s.tracks) t.st->repeats_left = 0;
    }
    if (step_ < s.lo) step_ = s.lo;
    else if (step_ >= s.hi) step_ = s.lo + (step_ - s.lo) % (s.hi - s.lo);
    if (s.preview_seq != preview_seen_) {
        preview_seen_ = s.preview_seq;
        if (s.preview_on) preview_ = {s.preview.get(), 0, 1};
        else if (preview_.s && !preview_.release) preview_.release = CHOKE_FADE;
    }

    auto apply_fx = [](std::vector<FxRT>& chain) {
        for (auto& f : chain)
            for (size_t i = 0; i < f.params.size(); i++)
                if (f.fx->applied[i] != f.params[i]) {
                    f.fx->lib->desc->set_param(f.fx->inst, (int)i, f.params[i]);
                    f.fx->applied[i] = f.params[i];
                }
    };
    for (auto& t : s.tracks) {
        // Voices holding a replaced sample must stop before it can be freed.
        for (auto& v : t.st->voices)
            if (v.s && v.s != t.sample.get()) v.s = nullptr;
        apply_fx(t.fx);
    }
    apply_fx(s.master_fx);
}

void Engine::process(float* outL, float* outR, int frames, MidiOut* midi) {
    midi_ = midi;
    Snapshot* s;
    for (;;) {
        s = current_.load();
        hazard_.store(s);
        if (current_.load() == s) break;
    }
    if (!s) {
        std::memset(outL, 0, frames * sizeof(float));
        std::memset(outR, 0, frames * sizeof(float));
        return;
    }
    if (s->seq != last_seq_) {
        apply_new_snapshot(*s);
        last_seq_ = s->seq;
    }
    // Blocks also end at step boundaries, so modulation is exact where hits start.
    for (int off = 0, n; off < frames; off += n) {
        n = std::min(MOD_BLOCK, frames - off);
        if (s->playing) n = std::min(n, std::max(1, (int)std::ceil((1 - frac_) * sr * 60.0 / s->bpm / 4.0)));
        frame_ = off;
        process_block(*s, outL + off, outR + off, n);
    }
    blocks.fetch_add(1, std::memory_order_relaxed);
}

static float next_random(unsigned& s) {
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    return s / 2147483648.f - 1;
}

static void restart(LfoState& st) {
    st.phase = 0;
    st.done = false;
    st.held = next_random(st.seed);
}

bool Engine::passes(const Cond& c, long count) {
    if (count % c.every) return false;
    return c.prob >= 1 || (next_random(rng_) + 1) / 2 < c.prob;
}

// The pattern a track plays at loop step g (null: nothing) and the step within it. A free
// track counts steps since the rewind in the pattern that plays at g; `next` is the step after.
PatRT* Engine::locate(const Snapshot& s, TrackRT& t, int g, bool next, long& local) const {
    int p = s.cur;
    local = g;
    if (s.song) {
        int bar = g / STEPS_PER_BAR;
        p = bar < (int)s.bar_pat.size() ? s.bar_pat[bar] : -1;
        if (p < 0) return nullptr;
        local = (g - s.bar_run[bar] * STEPS_PER_BAR) % s.pat_len[p];
    }
    if (t.free) local = free_ + next;
    PatRT& pat = t.pats[p];
    return pat.steps.empty() ? nullptr : &pat;
}

// The current (or, early by nudge, the next) step's hit. A repeat (x[4]) schedules the
// rest across one step length. Conditions count how often this step came up since rewind.
void Engine::fire(Snapshot& s, TrackRT& t, bool next) {
    int g = step_ + next, loops = loops_;
    if (g >= s.hi) g = s.lo, loops++;
    long local;
    PatRT* pat = locate(s, t, g, next, local);
    if (!pat) return;
    long len = (long)pat->steps.size(), idx = local % len, count;
    if (t.free) {
        count = local / len + 1;
    } else {
        long in_loop = g - s.lo, c = in_loop % len;
        count = loops * ((s.hi - s.lo - c + len - 1) / len) + in_loop / len + 1;
    }
    const Step* st = &pat->steps[idx];
    if (st->vel <= 0 || !passes(st->cond, count)) return;
    for (auto& p : t.pats)  // the previous hit's locks end here
        for (auto& l : p.locks)
            if (l.on) *l.base = l.orig, l.on = false;
    for (auto& l : pat->locks)
        if (l.step == idx && passes(l.cond, count)) *l.base = l.value, l.on = true;
    hit(s, t, *st);
    if (st->repeats > 1 && passes(st->repeat_cond, count)) {
        TrackState& ts = *t.st;
        ts.repeats_left = st->repeats - 1;
        ts.repeat_dt = 1.0 / st->repeats;
        ts.repeat_at = count_ + frac_ + ts.repeat_dt;
        ts.repeat_idx = idx;
        ts.repeat_pat = pat - t.pats.data();
    }
}

// A hit plays the step's notes (the root if it names none): sample voices at the
// notes' pitches, or note-ons that last until the track's next note or the step's length.
void Engine::hit(Snapshot& s, TrackRT& t, const Step& step) {
    for (int i : t.triggers) restart(*s.lfos[i].st);  // also from muted or sample-less tracks
    const int* notes = step.notes.empty() ? &t.root : step.notes.data();
    size_t count = step.notes.empty() ? 1 : step.notes.size();
    if (t.kind != SAMPLE) {
        notes_off(t);
        if (t.kind == MIDI && !t.audible) return;  // mute and solo cannot work through the gain here
        int transpose = (int)std::lround(t.pitch + t.mod_pitch);
        TrackState& ts = *t.st;
        for (size_t k = 0; k < count; k++) {
            int n = std::clamp(notes[k] + transpose, 0, 127);
            note(t, n, step.vel);
            ts.held[ts.nheld++] = n;
        }
        ts.held_channel = t.channel;
        double len = step.len_ms > 0 ? step.len_ms / 1000.0 * s.bpm / 60 * 4 : step.len;
        ts.off_at = len > 0 ? count_ + frac_ + len : -1;
        return;
    }
    if (!t.sample) return;
    if (t.choke)
        for (auto& o : s.tracks)
            if (o.choke == t.choke)
                for (auto& v : o.st->voices)
                    if (v.s && !v.release) v.release = CHOKE_FADE;
    for (size_t k = 0; k < count; k++) {
        Voice* best = nullptr;
        for (auto& v : t.st->voices) {
            if (!v.s) { best = &v; break; }
            if (!best || v.pos > best->pos) best = &v;  // steal the oldest
        }
        *best = {t.sample.get(), 0, step.vel, 0, std::pow(2.0, (notes[k] - t.root) / 12.0)};
    }
}

void Engine::note(TrackRT& t, int n, float vel) {
    if (t.kind == SYNTH && !t.fx.empty()) {
        auto* d = t.fx[0].fx->lib->desc;
        if (vel > 0) d->note_on(t.fx[0].fx->inst, n, vel);
        else d->note_off(t.fx[0].fx->inst, n);
    } else if (t.kind == MIDI && midi_ && midi_->count < 1024) {
        int ch = (vel > 0 ? t.channel : t.st->held_channel) - 1;
        auto& e = midi_->events[midi_->count++];
        e.frame = frame_;
        e.data[0] = (unsigned char)((vel > 0 ? 0x90 : 0x80) | ch);
        e.data[1] = (unsigned char)n;
        e.data[2] = (unsigned char)(vel > 0 ? std::clamp((int)std::lround(vel * 127), 1, 127) : 0);
    }
}

void Engine::notes_off(TrackRT& t) {
    TrackState& ts = *t.st;
    for (int i = 0; i < ts.nheld; i++) note(t, ts.held[i], 0);
    ts.nheld = 0;
    ts.off_at = -1;
}

static float lfo_shape(int shape, double p, float held) {
    switch (shape) {
    case SINE: return (float)std::sin(2 * M_PI * p);
    case TRI: return (float)(p < 0.5 ? 4 * p - 1 : 3 - 4 * p);
    case SAW: return (float)(2 * p - 1);
    case SAWDOWN: return (float)(1 - 2 * p);
    case SQUARE: return p < 0.5 ? 1.f : -1.f;
    default: return held;
    }
}

static void track_gains(TrackRT& t) {
    float g = t.audible ? db2lin(t.gain_db + t.mod_gain) : 0.f;
    float pan = std::clamp(t.pan + t.mod_pan, -1.f, 1.f);
    t.gl = g * std::min(1.f, 1.f - pan);
    t.gr = g * std::min(1.f, 1.f + pan);
    t.rate = std::pow(2.f, (t.pitch + t.mod_pitch) / 12.f);
}

// LFO -> LFO routes use the previous block's values, so the order of LFOs never matters.
void Engine::update_mods(Snapshot& s, int n) {
    for (auto& m : s.mods) *m.acc = 0;
    for (auto& m : s.mods)
        if (m.to_lfo) *m.acc += s.lfos[m.lfo].st->value * m.amount;

    for (auto& l : s.lfos) {
        LfoState& st = *l.st;
        if ((l.reset && loop_restart_) || (rewound_ && (l.sync || l.reset))) {
            st.seed = 0x9E3779B9;
            restart(st);
        }
        // Sampled in the middle of the block; blocks start on steps, so synced edges land exactly.
        double hz = l.sync ? (s.playing ? s.bpm / 60.0 / l.rate : 0) : l.rate;
        double inc = hz * std::pow(2.0, l.mod_rate) * n / sr;
        bool hold = l.oneshot && st.done;  // a finished oneshot holds its end value
        double cycle = hold ? 1 : st.phase + inc / 2;
        if (l.oneshot) cycle = std::min(cycle, 0.999999);  // never wrap into the next cycle
        double p = cycle + (l.phase + l.mod_phase) / 360.0;
        float v = lfo_shape(l.shape, p - std::floor(p), st.held);
        if (l.uni) v = (v + 1) / 2;
        st.value = v * std::clamp(l.depth + l.mod_depth, 0.f, 1.f);
        st.out.store(st.value, std::memory_order_relaxed);
        if (hold) continue;
        st.phase += inc;
        if (st.phase >= 1 - 1e-9) {
            if (l.oneshot) st.phase = 1, st.done = true;
            else st.phase -= std::floor(st.phase), st.held = next_random(st.seed);
        }
    }
    loop_restart_ = rewound_ = false;
    for (auto& m : s.mods)
        if (!m.to_lfo) *m.acc += s.lfos[m.lfo].st->value * m.amount;

    auto apply = [](std::vector<FxRT>& chain) {
        for (auto& f : chain) {
            if (!f.modulated) continue;
            for (size_t i = 0; i < f.params.size(); i++) {
                auto& p = f.fx->lib->desc->params[i];
                float v = std::clamp(f.params[i] + f.mod[i], p.min, p.max);
                if (f.fx->applied[i] != v) {
                    f.fx->lib->desc->set_param(f.fx->inst, (int)i, v);
                    f.fx->applied[i] = v;
                }
            }
        }
    };
    for (auto& t : s.tracks) {
        track_gains(t);
        apply(t.fx);
    }
    apply(s.master_fx);
    s.master_gain = db2lin(s.master_db + s.mod_master);
}

static double nudge_at(const PatRT& p, long step) {
    double n = p.nudge.empty() ? 0 : p.nudge[step % p.nudge.size()];
    return std::clamp(n + p.steps[step % p.steps.size()].nudge, -0.5, 0.5);
}

// Fires the hits due at the current position; returns when the next one is due
// (in steps, 1 = next step boundary). A hit of step k sounds at k + nudge
// (|nudge| <= 0.5), so only the current step and early hits of the next step
// can be due. Loop tracks count steps within the loop, free tracks since rewind.
double Engine::fire_due(Snapshot& s) {
    int next = step_ + 1 >= s.hi ? s.lo : step_ + 1;
    double due = 1.0;
    for (auto& t : s.tracks) {
        TrackState& st = *t.st;
        if (t.kind == MIDI && !t.audible && st.nheld) notes_off(t);  // muted while a note sounds
        if (st.nheld && st.off_at >= 0) {  // a note with a length ends
            if (count_ + frac_ >= st.off_at - 1e-9) notes_off(t);
            else due = std::min(due, st.off_at - count_);
        }
        long lc, ln;
        PatRT* pc = locate(s, t, step_, false, lc);
        PatRT* pn = locate(s, t, next, true, ln);
        double a = pc ? nudge_at(*pc, lc) : 0, b = 1 + (pn ? nudge_at(*pn, ln) : 0);
        if (t.st->fired < count_) {
            if (frac_ >= a) fire(s, t, false), t.st->fired = count_;
            else due = std::min(due, a);
        }
        if (b < 1 && t.st->fired == count_) {
            if (frac_ >= b) fire(s, t, true), t.st->fired = count_ + 1;
            else due = std::min(due, b);
        }
        for (; st.repeats_left && count_ + frac_ >= st.repeat_at - 1e-9; st.repeats_left--) {
            if (st.repeat_pat < t.pats.size() && !t.pats[st.repeat_pat].steps.empty()) {
                auto& steps = t.pats[st.repeat_pat].steps;
                hit(s, t, steps[st.repeat_idx % steps.size()]);
            }
            st.repeat_at += st.repeat_dt;
        }
        if (st.repeats_left) due = std::min(due, st.repeat_at - count_);
    }
    return due;
}

// Adds a voice into L/R over [a, b); clears v.s when the sample (or a choke fade) ends.
static void render_voice(Voice& v, double rate, float* L, float* R, int a, int b) {
    if (!v.s) return;
    const auto& sl = v.s->L;
    const auto& sr = v.s->R;
    size_t len = sl.size();
    for (int i = a; i < b; i++) {
        size_t idx = (size_t)v.pos;
        if (idx + 1 >= len) { v.s = nullptr; return; }
        float fr = (float)(v.pos - idx), g = v.gain;
        if (v.release) g *= (float)v.release / CHOKE_FADE;
        L[i] += (sl[idx] + (sl[idx + 1] - sl[idx]) * fr) * g;
        R[i] += (sr[idx] + (sr[idx + 1] - sr[idx]) * fr) * g;
        v.pos += rate;
        if (v.release && --v.release == 0) { v.s = nullptr; return; }
    }
}

// Sample voices, or a synth track's instrument (its input is the silent buf[2..3]).
static void render_voices(TrackRT& t, int a, int b) {
    TrackState& st = *t.st;
    if (t.kind == SYNTH && !t.fx.empty()) {
        const float* in[2] = {st.buf[2].data() + a, st.buf[3].data() + a};
        float* out[2] = {st.buf[0].data() + a, st.buf[1].data() + a};
        t.fx[0].fx->lib->desc->process(t.fx[0].fx->inst, in, out, b - a);
        return;
    }
    for (auto& v : st.voices) render_voice(v, t.rate * v.rate, st.buf[0].data(), st.buf[1].data(), a, b);
}

// Runs a chain (from `first`, after an instrument) on st.buf[0..1]; returns the result channels.
static void run_chain(std::vector<FxRT>& chain, TrackState& st, int n, float*& L, float*& R, size_t first = 0) {
    float* src[2] = {st.buf[0].data(), st.buf[1].data()};
    float* dst[2] = {st.buf[2].data(), st.buf[3].data()};
    for (size_t i = first; i < chain.size(); i++) {
        auto& f = chain[i];
        if (f.bypass) continue;
        f.fx->lib->desc->process(f.fx->inst, src, dst, n);
        std::swap(src[0], dst[0]);
        std::swap(src[1], dst[1]);
    }
    L = src[0];
    R = src[1];
}

static float update_peak(std::atomic<float>& peak, const float* L, const float* R, int n, float decay) {
    float p = 0;
    for (int i = 0; i < n; i++) p = std::max({p, std::fabs(L[i]), std::fabs(R[i])});
    if (!std::isfinite(p)) p = 1e3f;
    peak.store(std::max(p, peak.load(std::memory_order_relaxed) * decay), std::memory_order_relaxed);
    return p;
}

void Engine::process_block(Snapshot& s, float* outL, float* outR, int n) {
    if (s.playing) fire_due(s);  // hits at the block start restart their LFOs before modulation is computed
    else
        for (auto& t : s.tracks)
            if (t.st->nheld) notes_off(t);  // stopped: no hanging notes
    update_mods(s, n);
    for (auto& t : s.tracks)
        for (auto& b : t.st->buf) std::fill_n(b.data(), n, 0.f);
    int block_frame = frame_;

    double step_len = sr * 60.0 / s.bpm / 4.0;
    for (int off = 0; off < n;) {
        int chunk = n - off;
        if (s.playing) {
            frame_ = block_frame + off;
            double due = fire_due(s);
            chunk = std::min(chunk, std::max(1, (int)std::ceil((due - frac_) * step_len)));
        }
        for (auto& t : s.tracks) render_voices(t, off, off + chunk);
        if (s.playing) {
            frac_ += chunk / step_len;
            if (frac_ >= 1) {
                frac_ = std::max(0.0, frac_ - 1);
                if (++step_ >= s.hi) step_ = s.lo, loop_restart_ = true, loops_++;
                free_++;
                count_++;
            }
        }
        off += chunk;
    }
    position.store(step_ + frac_, std::memory_order_relaxed);
    free_step.store(free_, std::memory_order_relaxed);

    float decay = std::exp(-n / (sr * 0.3f));
    TrackState& m = *s.master;
    std::fill_n(m.buf[0].data(), n, 0.f);
    std::fill_n(m.buf[1].data(), n, 0.f);
    for (auto& t : s.tracks) {
        float *L, *R;
        run_chain(t.fx, *t.st, n, L, R, t.kind == SYNTH);
        float gl = t.st->gl, gr = t.st->gr;
        float dl = (t.gl - gl) / n, dr = (t.gr - gr) / n;
        for (int i = 0; i < n; i++) {
            gl += dl;
            gr += dr;
            L[i] *= gl;
            R[i] *= gr;
            m.buf[0][i] += L[i];
            m.buf[1][i] += R[i];
        }
        t.st->gl = t.gl;
        t.st->gr = t.gr;
        update_peak(t.st->peak, L, R, n, decay);
    }

    float *L, *R;
    run_chain(s.master_fx, m, n, L, R);
    float g = m.gl, dg = (s.master_gain - g) / n;
    for (int i = 0; i < n; i++) {
        g += dg;
        outL[i] = L[i] * g;
        outR[i] = R[i] * g;
        if (!std::isfinite(outL[i])) outL[i] = 0;
        if (!std::isfinite(outR[i])) outR[i] = 0;
    }
    m.gl = s.master_gain;
    render_voice(preview_, 1, outL, outR, 0, n);  // dry, after the master chain
    update_peak(m.peak, outL, outR, n, decay);
}

// ---------------------------------------------------------------- library

std::string Library::resolve(const std::string& path) const {
    namespace fs = std::filesystem;
    if (path.empty() || path[0] == '/') return path;
    for (auto& base : {root + "/samples/", root + "/"})
        if (fs::exists(base + path)) return base + path;
    return path;
}

std::shared_ptr<Sample> Library::load_sample(const std::string& path, float sr, std::string& err) {
    std::string key = resolve(path) + "@" + std::to_string((int)sr);
    if (auto s = samples[key].lock()) return s;

    SF_INFO info{};
    SNDFILE* f = sf_open(resolve(path).c_str(), SFM_READ, &info);
    if (!f) {
        err = "cannot load sample '" + path + "': " + sf_strerror(nullptr);
        return nullptr;
    }
    std::vector<float> raw((size_t)info.frames * info.channels);
    sf_readf_float(f, raw.data(), info.frames);
    sf_close(f);

    auto s = std::make_shared<Sample>();
    s->path = path;
    double ratio = (double)info.samplerate / sr;
    size_t out = (size_t)(info.frames / ratio);
    s->L.resize(out + 1);
    s->R.resize(out + 1);
    int ch = info.channels;
    auto at = [&](size_t i, int c) { return raw[std::min<size_t>(i, info.frames - 1) * ch + std::min(c, ch - 1)]; };
    for (size_t i = 0; i < out; i++) {
        double p = i * ratio;
        size_t k = (size_t)p;
        float fr = (float)(p - k);
        s->L[i] = at(k, 0) + (at(k + 1, 0) - at(k, 0)) * fr;
        s->R[i] = at(k, 1) + (at(k + 1, 1) - at(k, 1)) * fr;
    }
    s->L[out] = s->R[out] = 0;
    samples[key] = s;
    return s;
}

// ---------------------------------------------------------------- runtime

std::string Runtime::build_fx(const std::vector<FxModel>& in, double bpm, std::vector<FxRT>& out,
                              std::map<int, std::shared_ptr<FxInstance>>& keep) {
    for (auto& f : in) {
        auto it = lib_.plugins.find(f.plugin);
        if (it == lib_.plugins.end()) return "unknown plugin '" + f.plugin + "'";
        auto& lib = it->second;
        auto& inst = fx_[f.id];
        if (!inst || inst->lib != lib) inst = std::make_shared<FxInstance>(lib, engine.sr);
        keep[f.id] = inst;

        FxRT rt;
        rt.fx = inst;
        rt.bypass = f.bypass;
        for (int i = 0; i < lib->desc->num_params; i++) {
            auto& p = lib->desc->params[i];
            auto v = f.params.find(p.id);
            float x = v == f.params.end() ? p.def : v->second;
            if (auto n = f.synced.find(p.id); n != f.synced.end()) rate_value(n->second, p.unit, bpm, x);
            rt.params.push_back(std::clamp(x, p.min, p.max));
        }
        rt.mod.assign(rt.params.size(), 0.f);
        out.push_back(std::move(rt));
    }
    return "";
}

// A target's value in `s` (whose vectors are final): its LFO offset (mod_*), or with
// `base` the set value itself (for locks); null if the target does not resolve.
static float* param_slot(const Model& m, Snapshot& s, const ModTarget& t, bool base = false) {
    auto index = [](auto& v, int id) {
        for (size_t i = 0; i < v.size(); i++)
            if (v[i].id == id) return (int)i;
        return -1;
    };
    if (t.lfo) {
        int i = index(m.lfos, t.lfo);
        if (i < 0 || base) return nullptr;
        auto& l = s.lfos[i];
        return t.param == "rate" ? &l.mod_rate : t.param == "depth" ? &l.mod_depth : t.param == "phase" ? &l.mod_phase : nullptr;
    }
    const std::vector<FxModel>* chain = &m.master_fx;
    std::vector<FxRT>* rts = &s.master_fx;
    TrackRT* tr = nullptr;
    if (t.track) {
        int i = index(m.tracks, t.track);
        if (i < 0) return nullptr;
        chain = &m.tracks[i].fx;
        rts = &s.tracks[i].fx;
        tr = &s.tracks[i];
    }
    if (t.fx) {
        int j = index(*chain, t.fx);
        if (j < 0) return nullptr;
        FxRT& f = (*rts)[j];
        int p = f.fx->lib->param_index(t.param);
        if (p < 0) return nullptr;
        f.modulated = true;  // applied every block
        return base ? &f.params[p] : &f.mod[p];
    }
    if (tr) {
        if (t.param == "gain") return base ? &tr->gain_db : &tr->mod_gain;
        if (t.param == "pan") return base ? &tr->pan : &tr->mod_pan;
        if (t.param == "pitch") return base ? &tr->pitch : &tr->mod_pitch;
        return nullptr;
    }
    return t.param == "gain" ? (base ? &s.master_db : &s.mod_master) : nullptr;
}

std::string Runtime::sync(const Model& m) {
    auto s = std::make_unique<Snapshot>();
    s->bpm = std::clamp(m.bpm, 20.0, 999.0);
    s->song = m.song_view;
    s->cur = m.cur;
    s->lo = s->song ? m.song_lo() * STEPS_PER_BAR : 0;
    s->hi = (s->song ? m.song_hi() : m.bars()) * STEPS_PER_BAR;
    for (auto& p : m.patterns) s->pat_len.push_back(p.bars * STEPS_PER_BAR);
    for (size_t b = 0; b < m.song.size(); b++) {  // a run of one pattern starts its steps at its first bar
        s->bar_pat.push_back(m.song[b]);
        s->bar_run.push_back(b && m.song[b] >= 0 && m.song[b] == m.song[b - 1] ? s->bar_run[b - 1] : (int)b);
    }
    s->playing = m.playing;
    s->rewind = m.rewind;
    s->jump_seq = m.jump_seq;
    s->jump_step = m.jump_step;
    s->master_db = m.master_db;
    s->master_gain = db2lin(m.master_db);

    std::map<int, std::shared_ptr<TrackState>> keep_tracks;
    std::map<int, std::shared_ptr<FxInstance>> keep_fx;
    std::map<std::string, std::shared_ptr<Sample>> keep_samples;
    bool any_solo = std::any_of(m.tracks.begin(), m.tracks.end(), [](auto& t) { return t.solo; });

    for (auto& t : m.tracks) {
        TrackRT rt;
        auto& st = tracks_[t.id];
        bool fresh = !st;
        if (fresh) st = std::make_shared<TrackState>();
        rt.st = keep_tracks[t.id] = st;

        rt.kind = t.kind == "synth" ? SYNTH : t.kind == "midi" ? MIDI : SAMPLE;
        rt.channel = t.channel;
        rt.root = t.root;
        std::string err;
        if (rt.kind == SAMPLE && !t.sample.empty()) {
            rt.sample = lib_.load_sample(t.sample, engine.sr, err);
            if (!rt.sample) return err;
            keep_samples[t.sample] = rt.sample;
        }
        for (size_t i = 0; i < m.patterns.size(); i++) {
            PatRT pat;
            pat.steps = parse_pattern(t.steps[i].pattern, err);
            if (!err.empty()) return "track " + t.name + ": " + err;
            for (float v : t.steps[i].nudge) pat.nudge.push_back(std::clamp(v, -50.f, 50.f) / 100.0f);
            rt.pats.push_back(std::move(pat));
        }

        rt.gain_db = t.gain_db;
        rt.pan = t.pan;
        rt.pitch = t.pitch;
        rt.audible = !t.mute && (!any_solo || t.solo);
        track_gains(rt);
        rt.choke = t.choke;
        rt.free = t.free;
        if (fresh) {  // start at the target gain instead of fading in
            st->gl = rt.gl;
            st->gr = rt.gr;
        }
        if (auto e = build_fx(t.fx, s->bpm, rt.fx, keep_fx); !e.empty()) return e;
        if (rt.kind == SYNTH && (rt.fx.empty() || !rt.fx[0].fx->lib->desc->note_on)) return "track " + t.name + ": no instrument";
        s->tracks.push_back(std::move(rt));
    }
    if (!master_) {
        master_ = std::make_shared<TrackState>();
        master_->gl = s->master_gain;
    }
    s->master = master_;
    s->preview = preview_;
    s->preview_seq = preview_seq_;
    s->preview_on = preview_on_;
    if (auto e = build_fx(m.master_fx, s->bpm, s->master_fx, keep_fx); !e.empty()) return e;

    std::map<int, std::shared_ptr<LfoState>> keep_lfos;
    for (auto& l : m.lfos) {
        LfoRT rt;
        auto& st = lfos_[l.id];
        if (!st) {
            st = std::make_shared<LfoState>();
            st->held = next_random(st->seed);
        }
        rt.st = keep_lfos[l.id] = st;
        rt.shape = parse_shape(l.shape);
        if (rt.shape < 0 || !parse_rate(l.rate, rt.sync, rt.rate)) return "lfo " + l.name + ": bad shape or rate";
        rt.reset = l.reset;
        rt.oneshot = l.oneshot;
        rt.uni = l.uni;
        rt.depth = l.depth;
        rt.phase = l.phase;
        s->lfos.push_back(rt);
    }
    for (size_t i = 0; i < m.lfos.size(); i++)
        for (size_t j = 0; j < m.tracks.size(); j++)
            if (m.lfos[i].trigger == m.tracks[j].id) s->tracks[j].triggers.push_back((int)i);
    for (size_t i = 0; i < m.lfos.size(); i++)
        for (auto& r : m.lfos[i].routes)
            if (float* acc = param_slot(m, *s, r.target)) s->mods.push_back({(int)i, r.amount, acc, r.target.lfo != 0});
    for (size_t j = 0; j < m.tracks.size(); j++)
        for (size_t i = 0; i < m.patterns.size(); i++)
            for (auto& l : m.tracks[j].steps[i].locks) {
                Cond c;
                float* base = param_slot(m, *s, l.target, true);
                if (base && (l.cond.empty() || parse_cond(l.cond, c))) s->tracks[j].pats[i].locks.push_back({l.step, base, l.value, *base, c});
            }

    // Dropped objects stay alive through the snapshots that still use them.
    tracks_ = std::move(keep_tracks);
    fx_ = std::move(keep_fx);
    samples_ = std::move(keep_samples);
    lfos_ = std::move(keep_lfos);
    engine.publish(s.release());
    engine.gc();
    return "";
}

std::string Runtime::preview(const std::string& path) {
    std::string err;
    auto s = lib_.load_sample(path, engine.sr, err);
    if (!s) return err;
    preview_ = s;
    preview_on_ = true;
    preview_seq_++;
    return "";
}

float Runtime::lfo_value(int id) const {
    auto it = lfos_.find(id);
    return it == lfos_.end() ? 0 : it->second->out.load();
}

float Runtime::track_peak(int id) const {
    auto it = tracks_.find(id);
    return it == tracks_.end() ? 0 : it->second->peak.load();
}
