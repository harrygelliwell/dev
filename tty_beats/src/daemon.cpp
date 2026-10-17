// tbd - the tty_beats engine daemon.
//
// Plays audio through JACK (PipeWire) or, without a JACK server, on an
// internal clock (--offline). Listens on a Unix socket for commands from `tb`
// and, when started in a terminal, shows the TUI with its own command line.
// Each request is one batch: all commands apply, then one snapshot is
// published, so the change is heard atomically. A failing command rolls
// back the whole batch.
#include "engine.h"
#include "tui.h"
#include "util.h"

#include <jack/jack.h>
#include <sndfile.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <poll.h>
#include <sstream>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <tuple>
#include <unistd.h>

namespace fs = std::filesystem;
using Args = std::vector<std::string>;

static volatile std::sig_atomic_t g_quit = 0;

struct Error : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// ---------------------------------------------------------------- helpers

static const char* HELP = R"(commands (in the tbd window type them directly, from a shell prefix them with `tb`)
  several commands separated by ';' are applied atomically. Tracks are addressed by
  name or 1-based index. Numbers accept units (-6dB, 2k, 250ms) and relative forms (+=3, -=1.5).
  Short forms: t = track, p = pattern, b = bar.  `help <word>` shows only matching entries.

transport
  play | stop | pause | rewind      stop = pause + back to loop start
  tempo <bpm>
  loop <bars>                       loop length, 16 steps per bar
  status [json]                     tempo, position, tracks, fx, peak meters

tracks (sample tracks)
  track add [free] <name> <sample> [pattern]    free: see `track <track> free`
  track rm <track>
  track <track> gain <dB>
  track <track> pan <-1..1>
  track <track> pitch <semitones>
  track <track> mute | unmute | solo | unsolo
  track <track> pattern [<steps>]   no steps: show it. One char per 16th: . rest, x hit, X accent,
                                    o ghost, 1-9 velocity; spaces and | ignored.
                                    The pattern repeats on its own length.
  track <track> bar <n> <steps>     replace bar n only (fills, variations); a shorter
                                    pattern is first unrolled to the loop length
  track <track> nudge [<v> ...]     microtiming per step in % of a 16th (-50..50),
                                    repeats on its own length; no values = off.
                                    Shuffle: nudge 0 25   (every 2nd 16th 25% late)
  track <track> choke <group>       a hit cuts all voices of the same group
                                    (also its own track); 0 = off
  track <track> free [on|off]       free track: runs on its own pattern length and
                                    ignores the loop (real polyrhythms); stop/rewind
                                    restart it. All track commands work on free tracks.
  track <track> sample <file>       relative paths are looked up in samples/
  track <track> sample [list]       list samples (all files below samples/)
  track <track> rename <name>
  master gain <dB>
  samples [list]                    list samples (also: sample)
  samples play <file>               audition a sample once, dry (also: sample play,
                                    play sample)

insert effects (<chain> = track or 'master', <slot> = 1-based index or plugin name)
  fx <chain> add <plugin> [param=value ...]
  fx <chain> rm <slot>
  fx <chain> move <slot> <new-slot>
  fx <chain> clear
  fx <chain> <slot> set <param> <value> [<param> <value> ...]   (or param=value)
  fx <chain> <slot> bypass [on|off]

lfos (modulation: the target swings +-amount around its set value, clamped to its range)
  lfo add <name> [shape] [rate]     defaults: sine 1/4
  lfo rm <lfo>
  lfo <lfo> shape <shape>           sine tri saw sawdown square random (sample & hold)
  lfo <lfo> rate <rate>             synced: 1/16 1/8 1/4 1/2 1 (= 1 bar) 2 ..., add t for
                                    triplet, d for dotted (1/8t, 1/4d); free: 0.5hz.
                                    Synced LFOs follow the transport.
  lfo <lfo> depth <0..1>            scales all of the LFO's routes
  lfo <lfo> phase <0..360>          phase offset in degrees
  lfo <lfo> reset on|off            restart at every loop start
  lfo <lfo> to <target> <amount>    route (again = change amount); amount in the
                                    target's units. Several LFOs on one target add up.
                                    targets: <track>.gain|pan|pitch  <track>.<fx>.<param>
                                    master.gain  master.<fx>.<param>
                                    <lfo>.rate (amount in octaves)|depth|phase
                                    <fx> = plugin name or slot number
  lfo <lfo> unmap <target>|all

plugins (sources in plugins/<name>.cpp, interface in include/tb_plugin.h)
  plugin list
  plugin info <plugin>              params with unit, range, default
  plugin build [<plugin> ...]       compile changed sources, hot-swap running instances

project
  undo | redo
  save [file]                       project file is a script of these commands
  load <file>
  render <file.wav> [bars]          offline render of the current project, prints peak/rms
  quit                              stop tbd
)";

// Help entries (a command line plus its indented continuation lines) that
// mention `word`; a matching section title selects the whole section.
static std::string help_for(std::string word) {
    auto lower = [](std::string s) {
        std::transform(s.begin(), s.end(), s.begin(), ::tolower);
        return s;
    };
    struct Entry {
        std::string section, text;
    };
    std::vector<Entry> entries;
    std::string section;
    std::istringstream in(HELP);
    for (std::string line; std::getline(in, line);) {
        if (line.empty()) continue;
        if (line[0] != ' ') section = line;
        else if (line.starts_with("    ") && !entries.empty()) entries.back().text += line + "\n";
        else entries.push_back({section, line + "\n"});
    }
    word = lower(word);
    std::string out;
    for (auto& e : entries)
        if (lower(e.section + e.text).find(word) != std::string::npos) out += e.text;
    return out.empty() ? "no help for '" + word + "'\n" : out;
}

// Pattern chars that are steps (spaces and | only structure the text).
static std::string steps_of(const std::string& p) {
    std::string s;
    for (char c : p)
        if (c != ' ' && c != '|') s += c;
    return s;
}

static std::string group_bars(const std::string& steps) {
    std::string s;
    for (size_t i = 0; i < steps.size(); i++) s += (i && i % STEPS_PER_BAR == 0 ? " " : "") + std::string(1, steps[i]);
    return s;
}

static std::string db_json(float lin) { return lin < 1e-5f ? "null" : fmt(20 * std::log10(lin), 1); }

static std::string json_str(const std::string& s) {
    std::string o = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') o += '\\', o += c;
        else if (c == '\n') o += "\\n";
        else if ((unsigned char)c < 0x20) o += ' ';
        else o += c;
    }
    return o + "\"";
}

static std::string quote(const std::string& s) {
    if (!s.empty() && s.find_first_of(" \t\"';#") == std::string::npos) return s;
    return "\"" + s + "\"";
}

static bool is_int(const std::string& s) {
    return !s.empty() && std::all_of(s.begin(), s.end(), ::isdigit);
}

// "-6", "-6dB", "+=3", "-=2.5", "2k", "125bpm". Relative forms add to `cur`.
static double value(const std::string& in, double cur) {
    std::string s = in;
    bool rel = false;
    if (s.size() > 2 && (s.substr(0, 2) == "+=" || s.substr(0, 2) == "-=")) {
        rel = true;
        if (s[0] == '+') s = s.substr(2);
        else s = "-" + s.substr(2);
    }
    char* end;
    double v = std::strtod(s.c_str(), &end);
    if (end == s.c_str()) throw Error("not a number: '" + in + "'");
    std::string unit = end;
    std::transform(unit.begin(), unit.end(), unit.begin(), ::tolower);
    if (unit == "k" || unit == "khz") v *= 1000;
    else if (!unit.empty() && unit != "db" && unit != "hz" && unit != "ms" && unit != "%" &&
             unit != "st" && unit != "bpm" && unit != "x")
        throw Error("unknown unit in '" + in + "'");
    return rel ? cur + v : v;
}

// Shell-like tokenizer for scripts: quotes, '#' comments, ';' and newlines split commands.
static std::vector<Args> tokenize(const std::string& text) {
    std::vector<Args> cmds(1);
    std::string tok;
    bool have = false;
    auto flush = [&] {
        if (have) cmds.back().push_back(tok);
        tok.clear();
        have = false;
    };
    for (size_t i = 0; i < text.size(); i++) {
        char c = text[i];
        if (c == '"' || c == '\'') {
            size_t j = text.find(c, i + 1);
            if (j == std::string::npos) throw Error("unterminated quote");
            tok += text.substr(i + 1, j - i - 1);
            have = true;
            i = j;
        } else if (c == '#' && !have) {
            while (i < text.size() && text[i] != '\n') i++;
            flush();
            cmds.emplace_back();
        } else if (c == ';' || c == '\n') {
            flush();
            cmds.emplace_back();
        } else if (isspace((unsigned char)c)) {
            flush();
        } else {
            tok += c;
            have = true;
        }
    }
    flush();
    std::erase_if(cmds, [](auto& c) { return c.empty(); });
    return cmds;
}

// ---------------------------------------------------------------- plugins

static std::string g_root;

static std::string plugin_src(const std::string& name) { return g_root + "/plugins/" + name + ".cpp"; }

// Compiles (if needed) and loads plugins/<name>.cpp. Versioned file names
// make dlopen load fresh code; the old library lives on until its last
// instance is gone.
static std::string load_plugin(Library& lib, const std::string& name, std::string& log) {
    std::string src = plugin_src(name);
    if (!fs::exists(src)) return "no such plugin source: plugins/" + name + ".cpp";
    struct stat stt;
    stat(src.c_str(), &stt);
    long version = stt.st_mtim.tv_sec * 1000000000L + stt.st_mtim.tv_nsec;
    auto cur = lib.plugins.find(name);
    if (cur != lib.plugins.end() && cur->second->version == version) {
        log = "up to date";
        return "";
    }
    fs::create_directories(g_root + "/build/plugins");
    std::string so = g_root + "/build/plugins/" + name + "." + std::to_string(version) + ".so";
    if (!fs::exists(so)) {
        std::string tmp = so + ".tmp";
        std::string cmd = "g++ -std=c++20 -O2 -shared -fPIC -I'" + g_root + "/include' '" + src +
                          "' -o '" + tmp + "' 2>&1";
        FILE* p = popen(cmd.c_str(), "r");
        if (!p) return "cannot run g++";
        char buf[512];
        while (fgets(buf, sizeof buf, p)) log += buf;
        if (pclose(p) != 0) {
            fs::remove(tmp);
            return "compile failed:\n" + log;
        }
        fs::rename(tmp, so);
    }
    void* h = dlopen(so.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!h) return std::string("dlopen failed: ") + dlerror();
    auto entry = (const tb_plugin* (*)())dlsym(h, "tb_plugin_entry");
    const tb_plugin* desc = entry ? entry() : nullptr;
    if (!desc || desc->api != TB_PLUGIN_API) {
        dlclose(h);
        return "plugin does not export tb_plugin_entry() with api " + std::to_string(TB_PLUGIN_API);
    }
    auto pl = std::make_shared<PluginLib>();
    pl->name = name;
    pl->so_path = so;
    pl->handle = h;
    pl->desc = desc;
    pl->version = version;
    lib.plugins[name] = pl;

    for (auto& e : fs::directory_iterator(g_root + "/build/plugins")) {
        std::string f = e.path().filename();
        if (f.starts_with(name + ".") && e.path() != so) fs::remove(e.path());
    }
    if (log.empty()) log = "built";
    return "";
}

// ---------------------------------------------------------------- daemon

class Daemon {
public:
    Daemon(float sr) : rt_(std::make_unique<Runtime>(lib_, sr)) {
        lib_.root = g_root;
        for (auto& e : fs::directory_iterator(g_root + "/plugins")) {
            if (e.path().extension() != ".cpp") continue;
            std::string log, name = e.path().stem();
            auto err = load_plugin(lib_, name, log);
            if (!err.empty()) std::cerr << "plugin " << name << ": " << err << "\n";
        }
        rt_->sync(model_);
    }

    Engine& engine() { return rt_->engine; }
    const Runtime& runtime() const { return *rt_; }
    const Model& model() const { return model_; }
    void gc() { rt_->engine.gc(); }

    // Runs one request. Returns false on error (and leaves the model untouched).
    bool request(const std::string& cwd, const Args& argv, std::string& reply) {
        cwd_ = cwd;
        std::ostringstream out;
        Model backup = model_;
        edited_ = transport_ = false;
        try {
            std::vector<Args> cmds;
            if (argv.size() == 1 && argv[0].find_first_of(" \t;\n") != std::string::npos)
                cmds = tokenize(argv[0]);
            else if (!argv.empty())
                cmds.push_back(argv);
            if (cmds.empty()) cmds.push_back({"status"});
            for (auto& c : cmds) run(c, out);
            if (edited_)  // routes to removed tracks, fx or LFOs go with them
                for (auto& l : model_.lfos)
                    std::erase_if(l.routes, [&](auto& r) { return target_name(model_, r.target).empty(); });
            if (edited_ || transport_) {
                auto err = rt_->sync(model_);
                if (!err.empty()) throw Error(err);
            }
            if (edited_) {
                undo_.push_back(backup);
                if (undo_.size() > 200) undo_.erase(undo_.begin());
                redo_.clear();
            }
        } catch (std::exception& e) {
            model_ = backup;
            reply = std::string("error: ") + e.what() + "\n";
            return false;
        }
        reply = out.str();
        return true;
    }

private:
    // ------------------------------------------------ lookup

    TrackModel& track(const std::string& ref) {
        if (is_int(ref)) {
            size_t i = std::stoul(ref);
            if (i < 1 || i > model_.tracks.size()) throw Error("no track " + ref);
            return model_.tracks[i - 1];
        }
        for (auto& t : model_.tracks)
            if (strcasecmp(t.name.c_str(), ref.c_str()) == 0) return t;
        throw Error("no track '" + ref + "'");
    }

    std::vector<FxModel>& chain(const std::string& ref) {
        return ref == "master" ? model_.master_fx : track(ref).fx;
    }

    static size_t slot(std::vector<FxModel>& c, const std::string& ref) {
        if (is_int(ref)) {
            size_t i = std::stoul(ref);
            if (i < 1 || i > c.size()) throw Error("no fx slot " + ref);
            return i - 1;
        }
        for (size_t i = 0; i < c.size(); i++)
            if (c[i].plugin == ref) return i;
        throw Error("no fx '" + ref + "' in chain");
    }

    PluginLib& plugin(const std::string& name) {
        auto it = lib_.plugins.find(name);
        if (it == lib_.plugins.end()) throw Error("unknown plugin '" + name + "' (see: tb plugin list)");
        return *it->second;
    }

    static const std::string& need(const Args& a, size_t i, const char* what) {
        if (i >= a.size()) throw Error(std::string("missing ") + what);
        return a[i];
    }

    std::string sample_path(const std::string& p) {
        if (p.empty()) return p;
        if (fs::exists(lib_.resolve(p))) return p;
        fs::path c = fs::path(cwd_) / p;
        if (fs::exists(c)) return fs::canonical(c);
        throw Error("sample not found: " + p);
    }

    std::string out_path(const std::string& p) { return p[0] == '/' ? p : cwd_ + "/" + p; }

    // Valid and not used by another track or LFO (they share one namespace in target paths).
    void check_name(const std::string& n) {
        if (n.empty() || n == "master" || n == "free" || is_int(n) ||
            !std::all_of(n.begin(), n.end(), [](char c) { return isalnum(c) || c == '_' || c == '-'; }))
            throw Error("bad name '" + n + "' (letters, digits, _ and -; not purely numeric; master and free are reserved)");
        for (auto& t : model_.tracks)
            if (strcasecmp(t.name.c_str(), n.c_str()) == 0) throw Error("name '" + n + "' is taken by a track");
        for (auto& l : model_.lfos)
            if (strcasecmp(l.name.c_str(), n.c_str()) == 0) throw Error("name '" + n + "' is taken by an lfo");
    }

    LfoModel& lfo(const std::string& ref) {
        for (auto& l : model_.lfos)
            if (strcasecmp(l.name.c_str(), ref.c_str()) == 0) return l;
        throw Error("no lfo '" + ref + "'");
    }

    // "bass.filter.cutoff", "kick.gain", "master.comp.ratio", "wobble.rate"
    ModTarget parse_target(const std::string& path) {
        Args p;
        for (size_t s = 0, e; s <= path.size(); s = e + 1) {
            e = path.find('.', s);
            if (e == std::string::npos) e = path.size();
            p.push_back(path.substr(s, e - s));
        }
        if (p.size() < 2 || p.size() > 3) throw Error("bad target '" + path + "' (see: help lfo)");
        ModTarget t;
        for (auto& l : model_.lfos)
            if (strcasecmp(l.name.c_str(), p[0].c_str()) == 0) {
                if (p.size() != 2 || (p[1] != "rate" && p[1] != "depth" && p[1] != "phase"))
                    throw Error("lfo targets: " + l.name + ".rate|depth|phase");
                t.lfo = l.id;
                t.param = p[1];
                return t;
            }
        std::vector<FxModel>* c = &model_.master_fx;
        if (p[0] != "master") {
            TrackModel& tr = track(p[0]);
            t.track = tr.id;
            c = &tr.fx;
        }
        if (p.size() == 2) {
            if (p[1] != "gain" && (!t.track || (p[1] != "pan" && p[1] != "pitch")))
                throw Error("bad target '" + path + "' (" + (t.track ? "gain pan pitch" : "gain") + ", or <fx>.<param>)");
            t.param = p[1];
            return t;
        }
        FxModel& f = (*c)[slot(*c, p[1])];
        if (plugin(f.plugin).param_index(p[2]) < 0) throw Error("plugin " + f.plugin + " has no param '" + p[2] + "'");
        t.fx = f.id;
        t.param = p[2];
        return t;
    }

    static void check_lfo(const LfoModel& l) {
        bool sync;
        double v;
        if (parse_shape(l.shape) < 0) throw Error("unknown shape '" + l.shape + "' (sine tri saw sawdown square random)");
        if (!parse_rate(l.rate, sync, v)) throw Error("bad rate '" + l.rate + "' (1/16 .. 64 bars, t/d suffix, or 0.01hz .. 100hz)");
    }

    // Everything below samples/, symlinked files and directories included.
    static void list_samples(std::ostream& out) {
        std::string dir = g_root + "/samples";
        std::vector<std::string> files;
        for (auto& e : fs::recursive_directory_iterator(dir, fs::directory_options::follow_directory_symlink))
            if (e.is_regular_file()) files.push_back(e.path().lexically_relative(dir).string());
        std::sort(files.begin(), files.end());
        for (auto& f : files) out << f << "\n";
    }

    // ------------------------------------------------ commands

    void run(const Args& args, std::ostream& out) {
        Args a = args;
        if (a[0] == "t") a[0] = "track";
        if (a[0] == "track" && a.size() > 2) {
            if (a[2] == "p") a[2] = "pattern";
            else if (a[2] == "b") a[2] = "bar";
        }
        const std::string& c = a[0];
        if (c == "status") status(a.size() > 1 && a[1] == "json", out);
        else if (c == "help") out << (a.size() > 1 ? help_for(a[1] == "t" ? "track" : a[1]) : HELP);
        else if (c == "quit") { g_quit = 1; out << "bye\n"; }
        else if (c == "play" && a.size() == 1) { model_.playing = true; transport_ = true; out << "playing\n"; }
        else if (c == "stop") { model_.playing = false; model_.rewind++; transport_ = true; out << "stopped\n"; }
        else if (c == "pause") { model_.playing = false; transport_ = true; out << "paused\n"; }
        else if (c == "rewind") { model_.rewind++; transport_ = true; out << "rewound\n"; }
        else if (c == "tempo") {
            double v = value(need(a, 1, "bpm"), model_.bpm);
            if (v < 20 || v > 999) throw Error("tempo out of range (20..999)");
            model_.bpm = v;
            edited_ = true;
            out << "tempo " << fmt(v) << " bpm\n";
        } else if (c == "loop") {
            int v = (int)value(need(a, 1, "bars"), model_.loop_bars);
            if (v < 1 || v > 64) throw Error("loop out of range (1..64 bars)");
            model_.loop_bars = v;
            edited_ = true;
            out << "loop " << v << " bars\n";
        } else if (c == "master") {
            if (need(a, 1, "'gain'") != "gain") throw Error("usage: master gain <dB>");
            model_.master_db = (float)value(need(a, 2, "dB"), model_.master_db);
            edited_ = true;
            out << "master gain " << fmt(model_.master_db, 1) << " dB\n";
        } else if (c == "track") cmd_track(a, out);
        else if (c == "lfo") cmd_lfo(a, out);
        else if (c == "fx") cmd_fx(a, out);
        else if (c == "plugin") cmd_plugin(a, out);
        else if (c == "samples" || c == "sample" || (c == "play" && a.size() > 1)) {
            // samples [list] | samples play <file> | sample ... | play sample <file>
            if (c == "play" && a[1] != "sample") throw Error("usage: play | play sample <file>");
            if (a.size() == 1 || a[1] == "list") list_samples(out);
            else if (c == "play" || a[1] == "play") {
                std::string f = sample_path(need(a, 2, "sample file"));
                if (auto err = rt_->preview(f); !err.empty()) throw Error(err);
                transport_ = true;
                out << "preview " << f << "\n";
            } else throw Error("usage: samples [list] | samples play <file>");
        }
        else if (c == "undo" || c == "redo") {
            auto& from = c == "undo" ? undo_ : redo_;
            auto& to = c == "undo" ? redo_ : undo_;
            if (from.empty()) throw Error("nothing to " + c);
            Model m = from.back();
            from.pop_back();
            m.playing = model_.playing;
            m.rewind = model_.rewind;
            to.push_back(model_);
            model_ = m;
            transport_ = true;  // sync, but don't push onto the undo stack
            out << c << " ok\n";
        } else if (c == "save") {
            std::string p = a.size() > 1 ? out_path(a[1]) : project_;
            if (p.empty()) throw Error("usage: save <file>");
            std::ofstream f(p);
            if (!f) throw Error("cannot write " + p);
            f << serialize();
            project_ = p;
            out << "saved " << p << "\n";
        } else if (c == "load") {
            std::string p = out_path(need(a, 1, "file"));
            std::ifstream f(p);
            if (!f) throw Error("cannot read " + p);
            std::stringstream ss;
            ss << f.rdbuf();
            Model fresh;
            fresh.playing = model_.playing;
            fresh.rewind = model_.rewind;
            model_ = fresh;
            std::ostringstream ignore;
            for (auto& cmd : tokenize(ss.str())) run(cmd, ignore);
            edited_ = true;
            project_ = p;
            out << "loaded " << p << " (" << model_.tracks.size() << " tracks)\n";
        } else if (c == "render") cmd_render(a, out);
        else throw Error("unknown command '" + c + "' (see: tb help)");
    }

    void cmd_track(const Args& args, std::ostream& out) {
        Args a = args;
        const std::string& sub = need(a, 1, "track name or 'add'");
        if (sub == "add") {
            TrackModel t;
            t.free = a.size() > 2 && a[2] == "free";
            if (t.free) a.erase(a.begin() + 2);
            t.name = need(a, 2, "name");
            check_name(t.name);
            t.sample = a.size() > 3 ? sample_path(a[3]) : "";
            for (size_t i = 4; i < a.size(); i++) t.pattern += a[i];
            t.id = model_.next_id++;
            model_.tracks.push_back(t);
            edited_ = true;
            out << (t.free ? "free track " : "track ") << model_.tracks.size() << " " << t.name << " added\n";
            return;
        }
        if (sub == "rm") {
            TrackModel& t = track(need(a, 2, "track"));
            std::string n = t.name;
            std::erase_if(model_.tracks, [&](auto& o) { return o.id == t.id; });
            edited_ = true;
            out << "track " << n << " removed\n";
            return;
        }
        TrackModel& t = track(sub);
        const std::string& prop = need(a, 2, "property (gain pan pitch mute unmute solo unsolo pattern bar nudge choke free sample rename)");
        bool was_edited = edited_;
        edited_ = true;
        if (prop == "gain") t.gain_db = (float)value(need(a, 3, "dB"), t.gain_db), out << t.name << " gain " << fmt(t.gain_db, 1) << " dB\n";
        else if (prop == "pan") t.pan = std::clamp((float)value(need(a, 3, "pan"), t.pan), -1.f, 1.f), out << t.name << " pan " << fmt(t.pan) << "\n";
        else if (prop == "pitch") t.pitch = std::clamp((float)value(need(a, 3, "semitones"), t.pitch), -48.f, 48.f), out << t.name << " pitch " << fmt(t.pitch) << " st\n";
        else if (prop == "mute") t.mute = true, out << t.name << " muted\n";
        else if (prop == "unmute") t.mute = false, out << t.name << " unmuted\n";
        else if (prop == "solo") t.solo = true, out << t.name << " solo\n";
        else if (prop == "unsolo") t.solo = false, out << t.name << " unsolo\n";
        else if (prop == "pattern" && a.size() == 3) {
            edited_ = was_edited;  // only shown
            out << t.name << " pattern " << (t.pattern.empty() ? "(empty)" : t.pattern) << "\n";
        } else if (prop == "pattern") {
            t.pattern.clear();
            for (size_t i = 3; i < a.size(); i++) t.pattern += a[i];
            std::string err;
            auto steps = parse_pattern(t.pattern, err);
            if (!err.empty()) throw Error(err);
            out << t.name << " pattern " << steps.size() << " steps\n";
        } else if (prop == "free") {
            t.free = a.size() < 4 || a[3] == "on";
            out << t.name << (t.free ? " is free" : " follows the loop") << "\n";
        } else if (prop == "bar") {
            if (t.free) throw Error(t.name + " is a free track, it has no bars");
            int n = (int)value(need(a, 3, "bar number"), 0);
            if (n < 1 || n > model_.loop_bars) throw Error("bar outside the loop (1.." + std::to_string(model_.loop_bars) + ")");
            std::string bar, err;
            for (size_t i = 4; i < a.size(); i++) bar += a[i];
            bar = steps_of(bar);
            parse_pattern(bar, err);
            if (!err.empty()) throw Error(err);
            if (bar.empty() || bar.size() > STEPS_PER_BAR) throw Error("a bar has 1..16 steps");
            std::string p = steps_of(t.pattern);
            if (p.empty()) p = ".";
            std::string full;
            for (size_t i = 0; i < std::max<size_t>(p.size(), model_.loop_bars * STEPS_PER_BAR); i++) full += p[i % p.size()];
            for (int i = 0; i < STEPS_PER_BAR; i++) full[(n - 1) * STEPS_PER_BAR + i] = bar[i % bar.size()];
            t.pattern = group_bars(full);
            out << t.name << " bar " << n << " set, pattern " << full.size() << " steps\n";
        } else if (prop == "nudge") {
            t.nudge.clear();
            for (size_t i = 3; i < a.size(); i++) {
                float v = (float)value(a[i], 0);
                if (v < -50 || v > 50) throw Error("nudge out of range (-50..50 % of a 16th): " + a[i]);
                t.nudge.push_back(v);
            }
            out << t.name << " nudge " << (t.nudge.empty() ? "off" : join(t.nudge)) << "\n";
        } else if (prop == "choke") {
            t.choke = (int)value(need(a, 3, "group (0 = off)"), t.choke);
            if (t.choke < 0 || t.choke > 99) throw Error("choke group out of range (0..99)");
            out << t.name << " choke " << (t.choke ? std::to_string(t.choke) : "off") << "\n";
        } else if (prop == "sample" && (a.size() == 3 || a[3] == "list")) {
            edited_ = was_edited;  // only shown
            list_samples(out);
        } else if (prop == "sample") t.sample = sample_path(a[3]), out << t.name << " sample " << t.sample << "\n";
        else if (prop == "rename") {
            std::string n = need(a, 3, "name");
            if (strcasecmp(n.c_str(), t.name.c_str()) != 0) check_name(n);
            out << t.name << " renamed to " << n << "\n";
            t.name = n;
        } else throw Error("unknown track property '" + prop + "'");
    }

    void cmd_lfo(const Args& a, std::ostream& out) {
        const std::string& sub = need(a, 1, "lfo name, 'add' or 'rm'");
        edited_ = true;
        if (sub == "add") {
            LfoModel l;
            l.name = need(a, 2, "name");
            check_name(l.name);
            if (a.size() > 3) l.shape = a[3];
            if (a.size() > 4) l.rate = a[4];
            check_lfo(l);
            l.id = model_.next_id++;
            model_.lfos.push_back(l);
            out << "lfo " << l.name << " " << l.shape << " " << l.rate << " added\n";
            return;
        }
        if (sub == "rm") {
            int id = lfo(need(a, 2, "lfo")).id;
            std::erase_if(model_.lfos, [&](auto& l) { return l.id == id; });
            out << "lfo " << a[2] << " removed\n";
            return;
        }
        LfoModel& l = lfo(sub);
        const std::string& prop = need(a, 2, "property (shape rate depth phase reset to unmap)");
        if (prop == "shape") l.shape = need(a, 3, "shape"), check_lfo(l), out << l.name << " shape " << l.shape << "\n";
        else if (prop == "rate") l.rate = need(a, 3, "rate"), check_lfo(l), out << l.name << " rate " << l.rate << "\n";
        else if (prop == "depth") l.depth = std::clamp((float)value(need(a, 3, "0..1"), l.depth), 0.f, 1.f), out << l.name << " depth " << fmt(l.depth) << "\n";
        else if (prop == "phase") l.phase = std::clamp((float)value(need(a, 3, "degrees"), l.phase), 0.f, 360.f), out << l.name << " phase " << fmt(l.phase) << "\n";
        else if (prop == "reset") l.reset = a.size() < 4 || a[3] == "on", out << l.name << " reset " << (l.reset ? "on" : "off") << "\n";
        else if (prop == "to") {
            ModTarget t = parse_target(need(a, 3, "target"));
            auto it = std::find_if(l.routes.begin(), l.routes.end(), [&](auto& r) { return r.target == t; });
            if (it == l.routes.end()) it = l.routes.insert(l.routes.end(), Route{t, 0});
            it->amount = (float)value(need(a, 4, "amount"), it->amount);
            out << l.name << " -> " << target_name(model_, t) << " " << fmt(it->amount) << "\n";
        } else if (prop == "unmap") {
            const std::string& what = need(a, 3, "target or 'all'");
            if (what == "all") l.routes.clear();
            else {
                ModTarget t = parse_target(what);
                if (!std::erase_if(l.routes, [&](auto& r) { return r.target == t; })) throw Error(l.name + " is not routed to " + what);
            }
            out << l.name << " unmapped " << what << "\n";
        } else throw Error("unknown lfo property '" + prop + "'");
    }

    // k=v or k v pairs starting at a[i]
    void set_params(FxModel& f, const Args& a, size_t i, std::ostream& out) {
        PluginLib& pl = plugin(f.plugin);
        while (i < a.size()) {
            std::string k = a[i], v;
            if (auto eq = k.find('='); eq != std::string::npos) {
                v = k.substr(eq + 1);
                k = k.substr(0, eq);
                i++;
            } else {
                v = need(a, i + 1, "value");
                i += 2;
            }
            int idx = pl.param_index(k);
            if (idx < 0) {
                std::string ids;
                for (int j = 0; j < pl.desc->num_params; j++) ids += std::string(" ") + pl.desc->params[j].id;
                throw Error("plugin " + f.plugin + " has no param '" + k + "' (params:" + ids + ")");
            }
            auto& p = pl.desc->params[idx];
            auto cur = f.params.count(k) ? f.params[k] : p.def;
            float want = (float)value(v, cur), val = std::clamp(want, p.min, p.max);
            f.params[k] = val;
            out << "  " << k << " = " << fmt(val) << " " << p.unit
                << (val != want ? " (clamped, range " + fmt(p.min) + ".." + fmt(p.max) + ")" : "") << "\n";
        }
    }

    void cmd_fx(const Args& a, std::ostream& out) {
        const std::string& where = need(a, 1, "track or 'master'");
        auto& c = chain(where);
        const std::string& op = need(a, 2, "'add', 'rm', 'move', 'clear' or slot");
        edited_ = true;
        if (op == "add") {
            FxModel f;
            f.plugin = need(a, 3, "plugin");
            PluginLib& pl = plugin(f.plugin);
            for (int i = 0; i < pl.desc->num_params; i++) f.params[pl.desc->params[i].id] = pl.desc->params[i].def;
            f.id = model_.next_id++;
            out << "fx " << where << " " << c.size() + 1 << " " << f.plugin << " added\n";
            set_params(f, a, 4, out);
            c.push_back(f);
        } else if (op == "rm") {
            size_t i = slot(c, need(a, 3, "slot"));
            out << "fx " << where << " " << c[i].plugin << " removed\n";
            c.erase(c.begin() + i);
        } else if (op == "clear") {
            c.clear();
            out << "fx " << where << " cleared\n";
        } else if (op == "move") {
            size_t i = slot(c, need(a, 3, "slot"));
            size_t to = (size_t)std::clamp((int)value(need(a, 4, "new slot"), 0), 1, (int)c.size()) - 1;
            FxModel f = c[i];
            c.erase(c.begin() + i);
            c.insert(c.begin() + to, f);
            out << "fx " << where << " " << f.plugin << " moved to " << to + 1 << "\n";
        } else {
            FxModel& f = c[slot(c, op)];
            const std::string& what = need(a, 3, "'set' or 'bypass'");
            if (what == "set") {
                out << "fx " << where << " " << f.plugin << "\n";
                set_params(f, a, 4, out);
            } else if (what == "bypass") {
                f.bypass = a.size() < 5 || a[4] == "on";
                out << "fx " << where << " " << f.plugin << " bypass " << (f.bypass ? "on" : "off") << "\n";
            } else throw Error("unknown fx op '" + what + "'");
        }
    }

    void cmd_plugin(const Args& a, std::ostream& out) {
        const std::string& op = need(a, 1, "'list', 'info' or 'build'");
        if (op == "list") {
            for (auto& [n, pl] : lib_.plugins) out << n << " - " << pl->desc->description << "\n";
        } else if (op == "info") {
            PluginLib& pl = plugin(need(a, 2, "plugin"));
            out << pl.name << " - " << pl.desc->description << "\n";
            for (int i = 0; i < pl.desc->num_params; i++) {
                auto& p = pl.desc->params[i];
                out << "  " << p.id << " (" << p.name << ") " << fmt(p.min) << ".." << fmt(p.max) << " " << p.unit
                    << ", default " << fmt(p.def) << "\n";
            }
        } else if (op == "build") {
            Args names(a.begin() + 2, a.end());
            if (names.empty())
                for (auto& e : fs::directory_iterator(g_root + "/plugins"))
                    if (e.path().extension() == ".cpp") names.push_back(e.path().stem());
            for (auto& n : names) {
                std::string log;
                auto err = load_plugin(lib_, n, log);
                if (!err.empty()) throw Error(n + ": " + err);
                out << n << ": " << log << "\n";
            }
            transport_ = true;  // re-sync swaps running instances to the new code
        } else throw Error("unknown plugin op '" + op + "'");
    }

    void cmd_render(const Args& a, std::ostream& out) {
        std::string path = out_path(need(a, 1, "file.wav"));
        int bars = a.size() > 2 ? (int)value(a[2], 0) : model_.loop_bars;
        if (edited_) {  // render what this batch produced
            auto err = rt_->sync(model_);
            if (!err.empty()) throw Error(err);
        }
        Runtime r(lib_, rt_->engine.sr);
        Model m = model_;
        m.playing = true;
        if (auto err = r.sync(m); !err.empty()) throw Error(err);

        double frames = bars * STEPS_PER_BAR * (r.engine.sr * 60.0 / m.bpm / 4.0);
        SF_INFO info{};
        info.samplerate = (int)r.engine.sr;
        info.channels = 2;
        info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_24;
        SNDFILE* f = sf_open(path.c_str(), SFM_WRITE, &info);
        if (!f) throw Error("cannot write " + path);
        std::vector<float> L(512), R(512), inter(1024);
        double peak = 0, sum = 0;
        for (long done = 0, total = (long)frames; done < total;) {
            int n = (int)std::min<long>(512, total - done);
            r.engine.process(L.data(), R.data(), n);
            for (int i = 0; i < n; i++) {
                inter[2 * i] = L[i];
                inter[2 * i + 1] = R[i];
                peak = std::max({peak, (double)std::fabs(L[i]), (double)std::fabs(R[i])});
                sum += L[i] * L[i] + R[i] * R[i];
            }
            sf_writef_float(f, inter.data(), n);
            done += n;
        }
        sf_close(f);
        double rms = std::sqrt(sum / (2 * frames));
        out << "rendered " << path << ": " << bars << " bars, " << fmt(frames / r.engine.sr, 2) << " s, peak "
            << db_str((float)peak) << " dBFS, rms " << db_str((float)rms) << " dBFS"
            << (peak > 1 ? "  (CLIPPING)" : "") << "\n";
    }

    // ------------------------------------------------ status / save

    // Params in plugin order, with their unit ("" if the plugin is missing).
    std::vector<std::tuple<std::string, float, std::string>> ordered(const FxModel& f) {
        std::vector<std::tuple<std::string, float, std::string>> r;
        auto it = lib_.plugins.find(f.plugin);
        if (it != lib_.plugins.end())
            for (int i = 0; i < it->second->desc->num_params; i++) {
                auto& p = it->second->desc->params[i];
                if (auto v = f.params.find(p.id); v != f.params.end()) r.emplace_back(p.id, v->second, p.unit);
            }
        for (auto& [k, v] : f.params)
            if (std::none_of(r.begin(), r.end(), [&](auto& e) { return std::get<0>(e) == k; })) r.emplace_back(k, v, "");
        return r;
    }

    std::string fx_line(const FxModel& f) {
        std::string s = f.plugin + (f.bypass ? " [bypass]" : "");
        for (auto& [k, v, unit] : ordered(f)) s += " " + k + "=" + fmt(v) + (unit.size() <= 3 ? unit : "");
        return s;
    }

    static std::string join(const std::vector<float>& v, const char* sep = " ") {
        std::string s;
        for (float x : v) s += (s.empty() ? "" : sep) + fmt(x);
        return s;
    }

    void status(bool json, std::ostream& out) {
        double pos = rt_->engine.position.load();
        if (json) {
            auto fx_json = [&](const std::vector<FxModel>& c) {
                std::string s = "[";
                for (auto& f : c) {
                    s += (s.size() > 1 ? "," : "") + std::string("{\"plugin\":") + json_str(f.plugin) +
                         ",\"bypass\":" + (f.bypass ? "true" : "false") + ",\"params\":{";
                    bool first = true;
                    for (auto& [k, v, unit] : ordered(f)) s += (first ? "" : ",") + json_str(k) + ":" + fmt(v, 4), first = false;
                    s += "}}";
                }
                return s + "]";
            };
            out << "{\"playing\":" << (model_.playing ? "true" : "false") << ",\"bpm\":" << fmt(model_.bpm)
                << ",\"loop_bars\":" << model_.loop_bars << ",\"steps_per_bar\":" << STEPS_PER_BAR
                << ",\"position\":" << fmt(pos, 3) << ",\"free_step\":" << rt_->engine.free_step.load() << ",\"master\":{\"gain_db\":" << fmt(model_.master_db)
                << ",\"peak_db\":" << db_json(rt_->master_peak()) << ",\"fx\":" << fx_json(model_.master_fx)
                << "},\"tracks\":[";
            for (size_t i = 0; i < model_.tracks.size(); i++) {
                auto& t = model_.tracks[i];
                out << (i ? "," : "") << "{\"index\":" << i + 1 << ",\"name\":" << json_str(t.name)
                    << ",\"sample\":" << json_str(t.sample) << ",\"pattern\":" << json_str(t.pattern)
                    << ",\"gain_db\":" << fmt(t.gain_db) << ",\"pan\":" << fmt(t.pan) << ",\"pitch\":" << fmt(t.pitch)
                    << ",\"nudge\":[" << join(t.nudge, ",") << "],\"choke\":" << t.choke << ",\"free\":" << (t.free ? "true" : "false")
                    << ",\"mute\":" << (t.mute ? "true" : "false") << ",\"solo\":" << (t.solo ? "true" : "false")
                    << ",\"peak_db\":" << db_json(rt_->track_peak(t.id)) << ",\"fx\":" << fx_json(t.fx) << "}";
            }
            out << "],\"lfos\":[";
            for (size_t i = 0; i < model_.lfos.size(); i++) {
                auto& l = model_.lfos[i];
                out << (i ? "," : "") << "{\"name\":" << json_str(l.name) << ",\"shape\":" << json_str(l.shape)
                    << ",\"rate\":" << json_str(l.rate) << ",\"depth\":" << fmt(l.depth) << ",\"phase\":" << fmt(l.phase)
                    << ",\"reset\":" << (l.reset ? "true" : "false") << ",\"value\":" << fmt(rt_->lfo_value(l.id), 3)
                    << ",\"routes\":[";
                for (size_t j = 0; j < l.routes.size(); j++)
                    out << (j ? "," : "") << "{\"target\":" << json_str(target_name(model_, l.routes[j].target))
                        << ",\"amount\":" << fmt(l.routes[j].amount, 4) << "}";
                out << "]}";
            }
            out << "]}\n";
            return;
        }
        out << (model_.playing ? "playing" : "stopped") << "  " << fmt(model_.bpm) << " bpm  loop "
            << model_.loop_bars << " bar" << (model_.loop_bars > 1 ? "s" : "") << "  pos " << pos_str(pos)
            << "  engine " << (backend_jack ? "jack" : "offline") << " " << (int)rt_->engine.sr << " Hz\n";
        out << "master  gain " << fmt(model_.master_db, 1) << " dB  peak " << db_str(rt_->master_peak()) << " dB"
            << (rt_->master_peak() > 1 ? "  CLIP" : "") << "\n";
        for (size_t i = 0; i < model_.master_fx.size(); i++)
            out << "    fx " << i + 1 << " " << fx_line(model_.master_fx[i]) << "\n";
        for (size_t i = 0; i < model_.tracks.size(); i++) {
            auto& t = model_.tracks[i];
            out << i + 1 << " " << t.name << "  " << (t.sample.empty() ? "(no sample)" : fs::path(t.sample).filename().string())
                << "  gain " << fmt(t.gain_db, 1) << " dB  pan " << fmt(t.pan) << "  pitch " << fmt(t.pitch)
                << (t.mute ? "  MUTE" : "") << (t.solo ? "  SOLO" : "") << "  peak " << db_str(rt_->track_peak(t.id))
                << " dB" << (t.choke ? "  choke " + std::to_string(t.choke) : "") << (t.free ? "  FREE" : "") << "\n    pattern "
                << (t.pattern.empty() ? "(empty)" : t.pattern) << (t.nudge.empty() ? "" : "  nudge " + join(t.nudge)) << "\n";
            for (size_t j = 0; j < t.fx.size(); j++) out << "    fx " << j + 1 << " " << fx_line(t.fx[j]) << "\n";
        }
        for (auto& l : model_.lfos) {
            out << "lfo " << l.name << "  " << l.shape << " " << l.rate << "  depth " << fmt(l.depth) << "  phase "
                << fmt(l.phase) << (l.reset ? "  reset" : "") << "  value " << fmt(rt_->lfo_value(l.id)) << "\n";
            for (auto& r : l.routes) out << "    -> " << target_name(model_, r.target) << " " << fmt(r.amount) << "\n";
        }
    }

    std::string serialize() {
        std::ostringstream o;
        auto fx = [&](const std::string& where, const std::vector<FxModel>& c) {
            for (size_t i = 0; i < c.size(); i++) {
                o << "fx " << where << " add " << c[i].plugin;
                for (auto& [k, v, unit] : ordered(c[i])) o << " " << k << "=" << fmt(v, 4);
                o << "\n";
                if (c[i].bypass) o << "fx " << where << " " << i + 1 << " bypass on\n";
            }
        };
        o << "# tty_beats project\ntempo " << fmt(model_.bpm, 3) << "\nloop " << model_.loop_bars << "\nmaster gain "
          << fmt(model_.master_db, 2) << "\n";
        fx("master", model_.master_fx);
        for (auto& t : model_.tracks) {
            o << (t.free ? "\ntrack add free " : "\ntrack add ") << t.name << " " << quote(t.sample) << "\n";
            if (!t.pattern.empty()) o << "track " << t.name << " pattern " << quote(t.pattern) << "\n";
            if (t.gain_db) o << "track " << t.name << " gain " << fmt(t.gain_db, 2) << "\n";
            if (t.pan) o << "track " << t.name << " pan " << fmt(t.pan, 3) << "\n";
            if (t.pitch) o << "track " << t.name << " pitch " << fmt(t.pitch, 3) << "\n";
            if (!t.nudge.empty()) o << "track " << t.name << " nudge " << join(t.nudge) << "\n";
            if (t.choke) o << "track " << t.name << " choke " << t.choke << "\n";
            if (t.mute) o << "track " << t.name << " mute\n";
            if (t.solo) o << "track " << t.name << " solo\n";
            fx(t.name, t.fx);
        }
        for (auto& l : model_.lfos) {
            o << "\nlfo add " << l.name << " " << l.shape << " " << l.rate << "\n";
            if (l.depth != 1) o << "lfo " << l.name << " depth " << fmt(l.depth, 4) << "\n";
            if (l.phase) o << "lfo " << l.name << " phase " << fmt(l.phase, 2) << "\n";
            if (l.reset) o << "lfo " << l.name << " reset on\n";
        }
        for (auto& l : model_.lfos)  // after all LFOs exist, routes may point at any of them
            for (auto& r : l.routes)
                o << "lfo " << l.name << " to " << target_name(model_, r.target) << " " << fmt(r.amount, 4) << "\n";
        return o.str();
    }

    Library lib_;
    std::unique_ptr<Runtime> rt_;
    Model model_;
    std::vector<Model> undo_, redo_;
    std::string project_, cwd_;
    bool edited_ = false, transport_ = false;

public:
    bool backend_jack = false;
};

// ---------------------------------------------------------------- audio backends

static jack_port_t* g_ports[2];

static int jack_process(jack_nframes_t n, void* arg) {
    auto* e = static_cast<Engine*>(arg);
    e->process((float*)jack_port_get_buffer(g_ports[0], n), (float*)jack_port_get_buffer(g_ports[1], n), (int)n);
    return 0;
}

static void offline_loop(Engine* e, std::atomic<bool>* run) {
    constexpr int N = 256;
    std::vector<float> L(N), R(N);
    auto next = std::chrono::steady_clock::now();
    auto dt = std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(N / e->sr));
    while (*run) {
        e->process(L.data(), R.data(), N);
        next += dt;
        std::this_thread::sleep_until(next);
    }
}

// ---------------------------------------------------------------- main loop

static bool read_all(int fd, std::string& data) {
    char buf[4096];
    for (;;) {
        ssize_t r = read(fd, buf, sizeof buf);
        if (r < 0) return false;
        if (r == 0) return true;
        data.append(buf, r);
        if (data.size() > (1 << 20)) return false;
    }
}

// Request format: cwd \0 arg \0 arg \0 ...  Reply: '0' or '1' (error), then text.
static void handle_client(Daemon& d, int fd, Tui* tui) {
    timeval tv{5, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    std::string data;
    if (read_all(fd, data)) {
        Args parts;
        size_t s = 0;
        for (size_t i = 0; i < data.size(); i++)
            if (data[i] == '\0') parts.push_back(data.substr(s, i - s)), s = i + 1;
        std::string reply = "error: empty request\n";
        bool ok = !parts.empty() && d.request(parts[0], Args(parts.begin() + 1, parts.end()), reply);
        if (tui) {
            std::string cmd;
            for (size_t i = 1; i < parts.size(); i++) cmd += (i > 1 ? " " : "") + parts[i];
            std::replace(cmd.begin(), cmd.end(), '\n', ';');
            tui->log("tb> " + cmd, Tui::REMOTE);
            tui->log(reply, ok ? Tui::INFO : Tui::ERROR);
        }
        std::string msg = (ok ? "0" : "1") + reply;
        (void)!write(fd, msg.data(), msg.size());
    }
    close(fd);
}

static void run_loop(Daemon& d, int lfd, Tui* tui) {
    std::string cwd = fs::current_path();
    while (!g_quit) {
        pollfd p[2] = {{lfd, POLLIN, 0}, {0, POLLIN, 0}};
        int r = poll(p, tui ? 2 : 1, tui ? 33 : 100);
        d.gc();
        if (r > 0 && (p[0].revents & POLLIN)) {
            int fd = accept(lfd, nullptr, nullptr);
            if (fd >= 0) handle_client(d, fd, tui);
        }
        if (tui && r > 0 && (p[1].revents & POLLIN)) {
            for (auto& line : tui->read_lines()) {
                std::string reply;
                tui->log("> " + line, Tui::USER);
                bool ok = d.request(cwd, {line}, reply);
                tui->log(reply, ok ? Tui::INFO : Tui::ERROR);
            }
        }
        if (tui) tui->draw(d.model(), d.runtime(), d.backend_jack);
    }
}

int main(int argc, char** argv) {
    g_root = fs::canonical("/proc/self/exe").parent_path().parent_path();
    bool offline = false;
    std::string project;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--offline") offline = true;
        else if (a == "-h" || a == "--help") {
            std::cout << "usage: tbd [--offline] [project.tb]\n";
            return 0;
        } else project = a;
    }

    const char* env = getenv("TB_SOCKET");
    std::string sock = env ? env : g_root + "/.tb.sock";
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (sock.size() >= sizeof addr.sun_path) {
        std::cerr << "socket path too long: " << sock << "\n";
        return 1;
    }
    strcpy(addr.sun_path, sock.c_str());
    int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (connect(lfd, (sockaddr*)&addr, sizeof addr) == 0) {
        std::cerr << "tbd already running on " << sock << "\n";
        return 1;
    }
    close(lfd);
    lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    unlink(sock.c_str());
    if (bind(lfd, (sockaddr*)&addr, sizeof addr) != 0 || listen(lfd, 8) != 0) {
        std::cerr << "cannot listen on " << sock << ": " << strerror(errno) << "\n";
        return 1;
    }
    chmod(sock.c_str(), 0660);

    jack_client_t* jc = nullptr;
    float sr = 48000;
    std::string notes;
    if (!offline) {
        jack_status_t st;
        jc = jack_client_open("tty_beats", JackNoStartServer, &st);
        if (jc) sr = (float)jack_get_sample_rate(jc);
        else notes += "no JACK/PipeWire server reachable, running offline (silent)\n";
    }

    Daemon d(sr);
    std::atomic<bool> run{true};
    std::thread offline_thread;
    if (jc) {
        g_ports[0] = jack_port_register(jc, "out_L", JACK_DEFAULT_AUDIO_TYPE, JackPortIsOutput, 0);
        g_ports[1] = jack_port_register(jc, "out_R", JACK_DEFAULT_AUDIO_TYPE, JackPortIsOutput, 0);
        jack_set_process_callback(jc, jack_process, &d.engine());
        jack_activate(jc);
        if (const char** phys = jack_get_ports(jc, nullptr, JACK_DEFAULT_AUDIO_TYPE, JackPortIsPhysical | JackPortIsInput)) {
            for (int i = 0; i < 2 && phys[i]; i++) jack_connect(jc, jack_port_name(g_ports[i]), phys[i]);
            jack_free(phys);
        }
        d.backend_jack = true;
    } else {
        offline_thread = std::thread(offline_loop, &d.engine(), &run);
    }

    bool ok = true;
    if (!project.empty()) {
        std::string reply;
        ok = d.request(fs::current_path(), {"load", project}, reply);
        notes += reply;
    }
    notes += std::string("tbd: ") + (jc ? "jack" : "offline") + " " + std::to_string((int)sr) + " Hz, socket " + sock + "\n";

    std::signal(SIGINT, [](int) { g_quit = 1; });
    std::signal(SIGTERM, [](int) { g_quit = 1; });
    std::signal(SIGPIPE, SIG_IGN);
    {
        std::unique_ptr<Tui> tui;
        if (isatty(0) && isatty(1)) {
            tui = std::make_unique<Tui>();
            tui->log(notes, ok ? Tui::INFO : Tui::ERROR);
        } else {
            std::cerr << notes;
        }
        run_loop(d, lfd, tui.get());
    }

    if (jc) {
        jack_deactivate(jc);
        jack_client_close(jc);
    } else {
        run = false;
        offline_thread.join();
    }
    close(lfd);
    unlink(sock.c_str());
    std::cerr << "tbd: bye\n";
    return 0;
}
