#include "engine.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <sndfile.h>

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
    for (auto& b : buf) b.assign(MAX_BLOCK, 0.f);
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

std::vector<float> parse_pattern(const std::string& p, std::string& err) {
    std::vector<float> v;
    for (char c : p) {
        if (c == ' ' || c == '|') continue;
        if (c == '.' || c == '-' || c == '_') v.push_back(0);
        else if (c == 'x') v.push_back(0.75f);
        else if (c == 'X') v.push_back(1.f);
        else if (c == 'o') v.push_back(0.4f);
        else if (c >= '1' && c <= '9') v.push_back((c - '0') / 9.f);
        else {
            err = std::string("bad pattern char '") + c + "' (use . x X o 1-9, spaces and | are ignored)";
            return {};
        }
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
        step_ = 0;
        frac_ = 0;
        free_ = 0;
        count_++;
        rewound_ = true;
    }
    if (step_ >= s.loop_steps) step_ %= s.loop_steps;
    if (s.preview_seq != preview_seen_) {
        preview_seen_ = s.preview_seq;
        preview_ = {s.preview.get(), 0, 1};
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

void Engine::process(float* outL, float* outR, int frames) {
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
        process_block(*s, outL + off, outR + off, n);
    }
    blocks.fetch_add(1, std::memory_order_relaxed);
}

void Engine::fire(Snapshot& s, TrackRT& t, long step) {
    float vel = t.pattern[step % t.pattern.size()];
    if (vel <= 0 || !t.sample) return;
    if (t.choke)
        for (auto& o : s.tracks)
            if (o.choke == t.choke)
                for (auto& v : o.st->voices)
                    if (v.s && !v.release) v.release = CHOKE_FADE;
    Voice* best = nullptr;
    for (auto& v : t.st->voices) {
        if (!v.s) { best = &v; break; }
        if (!best || v.pos > best->pos) best = &v;  // steal the oldest
    }
    best->s = t.sample.get();
    best->pos = 0;
    best->gain = vel;
    best->release = 0;
}

static float next_random(unsigned& s) {
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    return s / 2147483648.f - 1;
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
            st.phase = 0;
            st.seed = 0x9E3779B9;
            st.held = next_random(st.seed);
        }
        // Sampled in the middle of the block; blocks start on steps, so synced edges land exactly.
        double hz = l.sync ? (s.playing ? s.bpm / 60.0 / l.rate : 0) : l.rate;
        double inc = hz * std::pow(2.0, l.mod_rate) * n / sr;
        double p = st.phase + inc / 2 + (l.phase + l.mod_phase) / 360.0;
        st.value = lfo_shape(l.shape, p - std::floor(p), st.held) * std::clamp(l.depth + l.mod_depth, 0.f, 1.f);
        st.out.store(st.value, std::memory_order_relaxed);
        st.phase += inc;
        if (st.phase >= 1) {
            st.phase -= std::floor(st.phase);
            st.held = next_random(st.seed);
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

static double nudge_at(const TrackRT& t, long step) {
    return t.nudge.empty() ? 0 : t.nudge[step % t.nudge.size()];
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

static void render_voices(TrackRT& t, int a, int b) {
    for (auto& v : t.st->voices) render_voice(v, t.rate, t.st->buf[0].data(), t.st->buf[1].data(), a, b);
}

// Runs a chain on st.buf[0..1]; returns pointers to the result channels.
static void run_chain(std::vector<FxRT>& chain, TrackState& st, int n, float*& L, float*& R) {
    float* src[2] = {st.buf[0].data(), st.buf[1].data()};
    float* dst[2] = {st.buf[2].data(), st.buf[3].data()};
    for (auto& f : chain) {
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
    update_mods(s, n);
    for (auto& t : s.tracks) {
        std::fill_n(t.st->buf[0].data(), n, 0.f);
        std::fill_n(t.st->buf[1].data(), n, 0.f);
    }

    double step_len = sr * 60.0 / s.bpm / 4.0;
    for (int off = 0; off < n;) {
        int chunk = n - off;
        if (s.playing) {
            // A hit of step k sounds at k + nudge (|nudge| <= 0.5), so only the
            // current step and early hits of the next step can be due.
            // Loop tracks count steps within the loop, free tracks since rewind.
            int next = (step_ + 1) % s.loop_steps;
            double due = 1.0;
            for (auto& t : s.tracks) {
                if (t.pattern.empty()) continue;
                long cur = t.free ? free_ : step_, nxt = t.free ? free_ + 1 : next;
                double a = nudge_at(t, cur), b = 1 + nudge_at(t, nxt);
                if (t.st->fired < count_) {
                    if (frac_ >= a) fire(s, t, cur), t.st->fired = count_;
                    else due = std::min(due, a);
                }
                if (b < 1 && t.st->fired == count_) {
                    if (frac_ >= b) fire(s, t, nxt), t.st->fired = count_ + 1;
                    else due = std::min(due, b);
                }
            }
            chunk = std::min(chunk, std::max(1, (int)std::ceil((due - frac_) * step_len)));
        }
        for (auto& t : s.tracks) render_voices(t, off, off + chunk);
        if (s.playing) {
            frac_ += chunk / step_len;
            if (frac_ >= 1) {
                frac_ = std::max(0.0, frac_ - 1);
                step_ = (step_ + 1) % s.loop_steps;
                if (step_ == 0) loop_restart_ = true;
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
        run_chain(t.fx, *t.st, n, L, R);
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

std::string Runtime::build_fx(const std::vector<FxModel>& in, std::vector<FxRT>& out,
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
            rt.params.push_back(std::clamp(v == f.params.end() ? p.def : v->second, p.min, p.max));
        }
        rt.mod.assign(rt.params.size(), 0.f);
        out.push_back(std::move(rt));
    }
    return "";
}

// Where a route's offset goes: a mod_* field in `s` (whose vectors are final), or null.
static float* mod_slot(const Model& m, Snapshot& s, const ModTarget& t) {
    auto index = [](auto& v, int id) {
        for (size_t i = 0; i < v.size(); i++)
            if (v[i].id == id) return (int)i;
        return -1;
    };
    if (t.lfo) {
        int i = index(m.lfos, t.lfo);
        if (i < 0) return nullptr;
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
        f.modulated = true;
        return &f.mod[p];
    }
    if (tr) return t.param == "gain" ? &tr->mod_gain : t.param == "pan" ? &tr->mod_pan : t.param == "pitch" ? &tr->mod_pitch : nullptr;
    return t.param == "gain" ? &s.mod_master : nullptr;
}

std::string Runtime::sync(const Model& m) {
    auto s = std::make_unique<Snapshot>();
    s->bpm = std::clamp(m.bpm, 20.0, 999.0);
    s->loop_steps = std::max(1, m.loop_bars) * STEPS_PER_BAR;
    s->playing = m.playing;
    s->rewind = m.rewind;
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

        std::string err;
        if (!t.sample.empty()) {
            rt.sample = lib_.load_sample(t.sample, engine.sr, err);
            if (!rt.sample) return err;
            keep_samples[t.sample] = rt.sample;
        }
        rt.pattern = parse_pattern(t.pattern, err);
        if (!err.empty()) return "track " + t.name + ": " + err;

        rt.gain_db = t.gain_db;
        rt.pan = t.pan;
        rt.pitch = t.pitch;
        rt.audible = !t.mute && (!any_solo || t.solo);
        track_gains(rt);
        rt.choke = t.choke;
        rt.free = t.free;
        for (float v : t.nudge) rt.nudge.push_back(std::clamp(v, -50.f, 50.f) / 100.0f);
        if (fresh) {  // start at the target gain instead of fading in
            st->gl = rt.gl;
            st->gr = rt.gr;
        }
        if (auto e = build_fx(t.fx, rt.fx, keep_fx); !e.empty()) return e;
        s->tracks.push_back(std::move(rt));
    }
    if (!master_) {
        master_ = std::make_shared<TrackState>();
        master_->gl = s->master_gain;
    }
    s->master = master_;
    s->preview = preview_;
    s->preview_seq = preview_seq_;
    if (auto e = build_fx(m.master_fx, s->master_fx, keep_fx); !e.empty()) return e;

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
        rt.depth = l.depth;
        rt.phase = l.phase;
        s->lfos.push_back(rt);
    }
    for (size_t i = 0; i < m.lfos.size(); i++)
        for (auto& r : m.lfos[i].routes)
            if (float* acc = mod_slot(m, *s, r.target)) s->mods.push_back({(int)i, r.amount, acc, r.target.lfo != 0});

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
