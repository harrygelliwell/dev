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
#include <jack/midiport.h>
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
#include <utility>
#include <unistd.h>

namespace fs = std::filesystem;
using Args = std::vector<std::string>;

static volatile std::sig_atomic_t g_quit = 0;
static std::string g_root;  // project root: plugins/, samples/, macros.tb

struct Error : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// An effect name that two slots share.
struct AmbiguousFx : Error {
    using Error::Error;
};

// ---------------------------------------------------------------- helpers

static const char* HELP = R"(commands (in the tbd window type them directly, from a shell prefix them with `tb`)
  several commands separated by ';' are applied atomically. Tracks are addressed by
  name or 1-based index. Numbers accept units (-6dB, 2k, 250ms) and relative forms (+=3, -=1.5).
  Short forms: t = track, p = pattern, b = bar, s = step.  `help <word>` shows only matching
  entries. A command may also start with a name: bass p x.x. / comp ratio 4 / wobble rate 1/8
  (a track, an lfo, or an effect that exists only once).

transport
  play | stop | pause | rewind      stop = pause + back to loop start
  tempo <bpm>
  loop <bars>                       pattern view: length of the pattern, 16 steps per bar.
                                    song view: loop markers 1..<bars>
  loop <from> <to>                  song loop markers: bars from..to, inclusive (any view).
                                    The same bar twice switches the loop off: the song plays
                                    from bar 1 to its last bar and starts over; the markers stay
  jump <position>                   move the playhead inside the loop: a bar (5), bar.beat.16th
                                    (5.3.1) or a time from the start (1:30, 45s)
  status [json]                     tempo, position, tracks, fx, peak meters

patterns and song (a pattern = the steps of all tracks + its length; the song says which
pattern plays in each bar, at most one per bar; a run of bars starts the pattern at its first bar)
  view pattern|song                 pattern view: edit and loop the current pattern.
                                    song view: play the song between the loop markers.
                                    The window follows it: F1 pattern, F2 song, Tab toggles,
                                    or a click on the title "tty_beats".
                                    Mouse, pattern view: the squares next to the pattern name show all
                                    patterns (click: switch), the name opens a menu. Click sets a step, right click clears it,
                                    drag along a track paints, drag up/down changes the velocity.
                                    Click a track's gain: mute, right click: solo, drag up/down: set it
                                    (also the master gain, the tempo and the pattern length in the
                                    header: there drag down to raise). Click its name:
                                    menu for sample / instrument / MIDI channel; click an effect: bypass,
                                    remove or replace it; the + behind the effects adds one. In a menu
                                    type to filter, arrows/hover select, Enter/click choose, Esc closes.
                                    Song view: the wheel scrolls the patterns, Ctrl/Alt/Shift+wheel or
                                    Home/End the bars. Click sets the pattern of that row in a bar, right click
                                    removes it, drag paints; drag the loop markers (▶ ◀) or the loop.
                                    Keyboard: the console (log and command line) is folded at the start and
                                    the keys drive a cursor; ^ opens and folds it. Below the grid the cursor
                                    cell is explained (for a step every symbol of its text: ~10 microtiming,
                                    {50%} chance, [4] repeats ...), the bottom line shows the last message or
                                    the line being typed. PgUp/PgDn switch the pattern, Tab the view, in the
                                    console too; Ctrl+PgUp/PgDn scroll its log; Alt+PgDn duplicates the pattern, Alt+PgUp removes it. A repeated step is a cell with a dark symbol (finer rasters, then diamonds)
                                    (denser = faster, each repeat count has its own pattern). Arrows move the cursor (Left of the first cell wraps to the last), Shift+arrows far (to the next part: name,
                                    gain, steps, effects; in the steps 16 at a time, but a Shift jump right after
                                    one into the steps goes through them to the next part; 4 bars; Up/Down: the next section - tracks,
                                    free tracks, LFOs, master - or 10 rows within one of 10 or more), Ctrl+arrows
                                    select (steps of several tracks, or bars of one row), Ctrl+Shift whole blocks of 16 steps (Up/Down: one row).
                                    The LFO rows have three cells (name, shape and rate, routes), each with a menu;
                                    in a menu Right enters a submenu, Left goes back, Alt+Up/Down changes the
                                    value under the selection (Shift: round steps, Ctrl+Alt: fine ones), Enter types it.
                                    Pattern view: the cursor visits the header (pattern, tempo, length), each
                                    track (name, gain, steps, effects, +) and the master. x / . set / clear
                                    the selected steps, m / s mute / solo the track (on an effect: bypass it / bypass all the others), 1-9 set their velocity, 0 makes them silent (_), Backspace/Del clear them,
                                    Alt+Up/Down add / remove repeats [n] of the hits, Alt+Left/Right move
                                    their microtiming ~n by 1% (with Shift to multiples of 10%). Alt+Up/Down on the other
                                    fields: tempo (Shift: multiples of 10, Ctrl+Alt 0.1), pattern, length (Shift: multiples of 4), sample,
                                    MIDI channel, gain (0.5 dB, Shift: multiples of 5, Ctrl+Alt 0.1); not on synths and effects. Space plays / pauses,
                                    Ctrl+Space plays from the start (in the song view from the loop start). Enter opens what a
                                    click would: a menu on a name, effect (its params, then bypass, remove,
                                    replace), LFO (its settings and routes) or the pattern; on a gain, tempo or length
                                    a line for a value; on a step the lock menu (● = locked here, choose
                                    one to type its value, off removes it, Del removes it too). Del on an
                                    effect removes it; Alt+Left/Right on an effect move it in the chain.
                                    Song view: x sets the cursor row's pattern in the selected bars, . and
                                    Backspace/Del clear them.
  switch <pattern>                  edit this pattern (number or name); PgUp/PgDn
  pattern                           list the patterns
  pattern add [<name>]              (p add) new empty pattern, switch to it
  pattern dup [<name>]              copy of the current pattern right behind it, switch to it
  pattern rm <pattern>              also removes it from the song
  pattern rename <pattern> <name>
  song                              show the arrangement
  song set <pattern> <from> [<to>]  place the pattern in the bars from..to (replaces what was there)
  song rm <from> [<to>]             empty those bars

tracks (sample tracks)
  track add [free] <name> <sample> [pattern]    free: see `track <track> free`
  track add [free] <name> synth <instrument> [pattern]
                                    a synth track: the instrument is its first effect,
                                    its params work like effect params (lead poly cutoff 800)
  track add [free] <name> midi <channel> [pattern]
                                    sends its notes to MIDI out (channel 1..16)
  track rm <track>
  track <track> gain <dB>
  track <track> pan <-1..1>
  track <track> pitch <semitones>
  track <track> mute | unmute | solo | unsolo
  track <track> pattern [<steps>]   the steps in the current pattern; no steps: show them. One char per 16th: . rest, x hit, X accent,
                                    o ghost (a hit with the track's ghost lock),
                                    _ silent step (velocity 0: no sound, but its locks, choke group and LFO triggers
                                    run and held notes end), 1-9 velocity; spaces and | ignored.
                                    x[4] repeats the hit 4 times within the step
                                    (2..128, x[4] = 64ths). Conditions: x{4} plays
                                    every 4th time, x{25%} with 25% chance; after
                                    [n] they apply to the repeat: x{50%}[8]{4}.
                                    Notes: x:c3, chords x:c3,eb3,g3 (none = the root
                                    note). A note sounds until the track's next one, or
                                    for x:c3(2) steps, (0.3), (50%) or (120ms).
                                    x~30 plays the step 30% of a 16th later (whole
                                    numbers -50..50, added to nudge). All: x~-10{50%}[8]{4}
                                    The pattern repeats on its own length.
  track <track> bar <n> <steps>     replace bar n only (fills, variations); a shorter
                                    pattern is first unrolled to the loop length
  track <track> step <pos> <step>   set steps; pos = bar.beat.16th (2.3.1) or the step
                                    number, or a range: 1.2.3-2.1.1, 1.2.3-5 (the end
                                    replaces the last parts, 1.2.5 = 1.3.1), 5-12.
                                    e.g. step 2.3.1 X, step 5 x~20[2], step 1.1.1-4.4 .
  track <track> step <pos> <param> <value> [{cond}]
                                    parameter lock: from this step's hit until the
                                    track's next hit the param has this value. Params
                                    of the track (gain pan pitch) or its effects
                                    (<effect> <param>). {4} / {20%} make it conditional.
                                    e.g. kick step 20 gain -4, kick s 2.1.1 filter cutoff 800 {20%}
  track <track> step <pos> <param> off      remove that lock (clear: all of the steps)
  track <track> step <pos>          show the steps and their locks
  track <track> ghost               the track's ghost lock: what a ghost note (o) changes while it sounds
  track <track> ghost vel <percent>   velocity relative to a hit x, in percent points (default -35: 40%)
  track <track> ghost <param> <offset>   added to the param's current value (a step lock first, then the
                                    offset on top); e.g. track hat ghost filter cutoff -500
  track <track> ghost <param> off | clear   remove one / all (clear also resets vel)
  track <track> nudge [<v> ...]     microtiming per step in % of a 16th (-50..50),
                                    repeats on its own length; no values = off.
                                    Shuffle: nudge 0 25   (every 2nd 16th 25% late)
  track <track> choke <group>       a hit cuts all voices of the same group
                                    (also its own track); 0 = off
  track <track> attack|decay|release <ms>    amplitude envelope of every hit of a sample
  track <track> sustain <level>     track (level 0..1). The hit is held until the
                                    release, which fades out the end of the sample.
  track <track> tension attack|decay|release <v>   bends that stage: 0 straight (default), -1..1;
                                    positive starts slow and ends fast, negative the other way.
  track <track> envelope bypass [on|off]   the sample plays as it is, the values stay
  track <track> vcf                 the voice filter of a sample track: every hit is filtered, the cutoff
                                    follows an envelope of its own over the sample. Off by default.
  track <track> vcf type off|lp|hp|bp   low-pass, high-pass or band-pass
  track <track> vcf cutoff <Hz>     20..20000 (default 2000)
  track <track> vcf res <0..1>      resonance (default 0.1)
  track <track> vcf amount <octaves>   the cutoff moves up (down if negative) by this much at the
                                    filter envelope's level 1; -8..8, 0 = a fixed cutoff
  track <track> vcf attack|decay|release <ms>   the filter envelope: like the amplitude envelope above,
  track <track> vcf sustain <level>   level 0..1; also tension and envelope bypass:
                                    track <track> vcf tension attack|decay|release <v>, vcf envelope bypass
                                    Params can be locked, modulated and automated like others:
                                    <track> attack|decay|sustain|release, <track> vcf cutoff|res|amount|attack|...|type
                                    (the type as a number: 0 off, 1 lp, 2 hp, 3 bp).
                                    All off by default (the sample plays as it is).
                                    Enter on the track's name opens an editor (f there: the voice filter page).
  track <track> free [on|off]       free track: runs on its own pattern length and
                                    ignores the loop (real polyrhythms); stop/rewind
                                    restart it. All track commands work on free tracks.
  track <track> note <note>         root note, c4 by default: an x without a note plays
                                    it; on sample tracks notes are pitches relative to it
  track <track> synth <instrument>  make it a synth track, or change its instrument
  track <track> midi <channel>      make it a MIDI track (channel 1..16)
  track <track> sample <sample>     looked up in samples/ (or a file by its path); the extension
                                    may be left out if only one file has that name. Samples are
                                    shown relative to samples/. Makes it a sample track
  track <track> sample [list]       list samples (all files below samples/)
  track <track> rename <name>
  master gain <dB>
  samples [list]                    list samples (also: sample)
  samples play <sample>             audition a sample once, dry (also: sample play,
                                    play sample)
  samples stop                      stop the audition (also: sample stop, stop sample)

insert effects (<effect> = plugin name or position 1, 2, ...)
  track <track> fx                  list the track's effects
  track <track> fx add <plugin> [param=value ...]
  track <track> fx rm <effect>
  track <track> fx move <effect> <position>
  track <track> fx clear
  track <track> fx <effect>         params: current value, range, default
  track <track> fx <effect> <param> <value> [<param> <value> ...]   (or param=value)
                                    time/rate params that list "or a note value" also
                                    take 1/8 1/4d 1/8t (follows the tempo) or 0.5hz
  track <track> fx <effect> bypass [on|off]
  track <track> fx <effect> preset                 list the plugin's presets
  track <track> fx <effect> preset save <name>     all params into plugins/<plugin>/presets/<name>.pre
  track <track> fx <effect> preset load <preset>   set all params from it (bypass stays)
  master fx ...                     the same for the master; short form: fx <track> ...
                                    `fx` may be left out: track bass filter cutoff 800
                                    (not for the gain plugin, gain is the track's gain)

automation (a curve over the song's bars; only the song view plays it. Bars count from 1,
fractions are allowed: 5.5 is the middle of bar 5. Locks sound over it, LFOs add on top)
  auto                              list the automations
  auto <target> add                 new, empty automation (set creates it too)
  auto <target> set <bar> <value>   point (again = change); value in the target's units,
                                    held before the first and after the last point
  auto <target> rm <bar>            remove the point at that bar
  auto <target> shape linear|step   ramp between points (default) or jump at each point
  auto <target> clear               remove the automation
  auto <target> to <target>         the automation moves to another target, its points stay (cut to the new range)
  auto <target> copy <target>       the same curve on another target as well (the new one must have none)
                                    targets: <track> gain|pan|pitch, <track> <effect> <param>,
                                    master gain, master <effect> <param>; sample tracks also
                                    <track> attack|decay|sustain|release and <track> vcf ... (not LFO params)
                                    e.g. auto bass filter cutoff set 5 400

lfos (modulation: target = set value + lfo output * amount, clamped to its range)
  lfo add <name> [shape] [rate]     defaults: sine 1/4
  lfo rm <lfo>
  lfo <lfo> shape <shape>           sine tri saw sawdown square random (sample & hold)
  lfo <lfo> rate <rate>             synced: 1/16 1/8 1/4 1/2 1 (= 1 bar) 2 ..., add t for
                                    triplet, d for dotted (1/8t, 1/4d); free: 0.5hz.
                                    Synced LFOs follow the transport.
  lfo <lfo> depth <0..1>            scales all of the LFO's routes
  lfo <lfo> phase <0..360>          phase offset in degrees
  lfo <lfo> reset on|off            restart at every loop start
  lfo <lfo> trigger <track>|off     restart on every hit of that track (muted tracks
                                    trigger too, so a silent track can be a trigger)
  lfo <lfo> oneshot on|off          one cycle per restart, then hold the end value
  lfo <lfo> polarity uni|bi         output 0..1 instead of -1..1
                                    trigger + oneshot + uni = sidechain ducking, see the
                                    macro `track <src> sidechain <dst>` in macros.tb
  lfo <lfo> to <target> <amount>    route (again = change amount); amount in the
                                    target's units. Several LFOs on one target add up.
                                    targets: <track> gain|pan|pitch, <track> <effect> <param>,
                                    <track> attack|decay|sustain|release and <track> vcf cutoff|res|amount|attack|
                                    decay|sustain|release (sample tracks), master gain, master <effect> <param>,
                                    <lfo> rate (amount in octaves)|depth|phase
                                    e.g. lfo wobble to bass filter cutoff 1500
  lfo <lfo> unmap <target>|all

plugins (sources in plugins/<name>/<name>.cpp, interface in include/tb_plugin.h)
  plugin list
  plugin info <plugin>              params with unit, range, default
  plugin build [<plugin> ...]       compile changed sources, hot-swap running instances

project
  undo | redo
  save [project]                    project file is a script of these commands
  load <project>
  render <file.wav> [bars]          offline render of the current project, prints peak/rms
  quit                              stop tbd
)";

static std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), ::tolower);
    return s;
}

// A help entry: a command line plus its indented continuation lines.
struct HelpEntry {
    std::string section, text;
};

// ---------------------------------------------------------------- macros
//
// macros.tb: "macro <pattern>" ... "end". The pattern reads like a help line:
// literal words, <name> binds a word, [name=default] is optional. Body lines are
// commands with $name substituted; a leading - ignores that command's error.
// '#' lines right before a macro describe it.

struct Macro {
    Args pattern;
    std::vector<std::string> body;
    std::string doc;
};

static std::vector<Macro> g_macros;
static std::string g_macro_help;  // help entries of all macros

// Top-level command words; names of tracks and LFOs may not be one of them.
static const Args COMMANDS = {"synth", "midi", "status", "help", "quit", "play", "stop", "pause", "rewind", "tempo", "loop", "jump", "view", "switch", "pattern", "song", "auto", "master",
                              "track", "t", "lfo", "fx", "plugin", "samples", "sample", "undo", "redo", "save",
                              "load", "render"};

static std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t"), b = s.find_last_not_of(" \t");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

// (Re)reads macros.tb if it changed. Returns an error, "" if fine; on error the old macros stay.
static std::string load_macros() {
    static long seen = -1;
    std::string path = g_root + "/macros.tb";
    struct stat st;
    long mtime = stat(path.c_str(), &st) == 0 ? st.st_mtim.tv_sec * 1000000000L + st.st_mtim.tv_nsec : 0;
    if (mtime == seen) return "";
    seen = mtime;
    std::vector<Macro> macros;
    std::string doc, help;
    bool open = false;
    std::ifstream f(path);
    int n = 0;
    for (std::string raw; std::getline(f, raw);) {
        n++;
        std::string line = trim(raw);
        auto err = [&](const std::string& what) { return "macros.tb:" + std::to_string(n) + ": " + what; };
        if (line.empty()) {
            if (!open) doc.clear();  // a description belongs to the macro right below it
        } else if (line[0] == '#') {
            if (!open) doc += (doc.empty() ? "" : " ") + trim(line.substr(1));
        } else if (line.starts_with("macro ")) {
            if (open) return err("missing 'end'");
            Macro m;
            std::istringstream words(line.substr(6));
            for (std::string w; words >> w;) m.pattern.push_back(w);
            m.doc = std::exchange(doc, "");
            macros.push_back(m);
            open = true;
        } else if (line == "end") {
            if (!open) return err("'end' without 'macro'");
            open = false;
        } else if (open) {
            macros.back().body.push_back(line);
        } else {
            return err("command outside a macro");
        }
    }
    if (open) return "macros.tb: missing 'end'";
    for (auto& m : macros) {
        std::string head = " ";
        for (auto& w : m.pattern) head += " " + w;
        help += head + "\n" + (m.doc.empty() ? "" : "                                    " + m.doc + "\n");
    }
    g_macros = macros;
    g_macro_help = help;
    return "";
}

// The macro matching `a` best (most literal words), binding its placeholders into `vars`.
static const Macro* match_macro(const Args& a, std::map<std::string, std::string>& vars) {
    const Macro* best = nullptr;
    int best_hits = -1;
    for (auto& m : g_macros) {
        std::map<std::string, std::string> v;
        size_t j = 0;
        int hits = 0;
        bool ok = true;
        for (auto& w : m.pattern) {
            if (w[0] == '<') {
                if (j >= a.size()) ok = false;
                else v[w.substr(1, w.find(':') == std::string::npos ? w.size() - 2 : w.find(':') - 1)] = a[j++];
            } else if (w[0] == '[') {
                std::string spec = w.substr(1, w.size() - 2);
                size_t eq = spec.find('=');
                v[spec.substr(0, eq)] = j < a.size() ? a[j++] : eq == std::string::npos ? "" : spec.substr(eq + 1);
            } else if (j < a.size() && a[j] == w) {
                j++, hits++;
            } else {
                ok = false;
            }
            if (!ok) break;
        }
        if (ok && j == a.size() && hits > best_hits) best = &m, best_hits = hits, vars = v;
    }
    return best;
}

// $name -> its value; names are letters and digits, so $src_$dst works.
static std::string substitute(const std::string& line, const std::map<std::string, std::string>& vars) {
    std::string out;
    for (size_t i = 0; i < line.size(); i++) {
        if (line[i] != '$') {
            out += line[i];
            continue;
        }
        size_t j = i + 1;
        while (j < line.size() && isalnum((unsigned char)line[j])) j++;
        auto it = vars.find(line.substr(i + 1, j - i - 1));
        if (it == vars.end()) throw Error("macro uses unknown $" + line.substr(i + 1, j - i - 1));
        out += it->second;
        i = j - 1;
    }
    return out;
}

static std::vector<HelpEntry> help_entries() {
    std::vector<HelpEntry> entries;
    std::string section;
    std::istringstream in(std::string(HELP) + "\nmacros (macros.tb)\n" + g_macro_help);
    for (std::string line; std::getline(in, line);) {
        if (line.empty()) continue;
        if (line[0] != ' ') section = line;
        else if (line.starts_with("    ") && !entries.empty()) entries.back().text += line + "\n";
        else entries.push_back({section, line + "\n"});
    }
    return entries;
}

// Entries that mention `word`; a matching section title selects the whole section.
static std::string help_for(std::string word) {
    word = lower(word);
    std::string out;
    for (auto& e : help_entries())
        if (lower(e.section + e.text).find(word) != std::string::npos) out += e.text;
    return out.empty() ? "no help for '" + word + "'\n" : out;
}

// Words of a help entry's command, each a list of alternatives ("mute | unmute", "<track>|off").
static std::vector<Args> command_words(const HelpEntry& e) {
    std::string cmd = e.text.substr(2, e.text.find('\n') - 2);
    cmd = cmd.substr(0, cmd.find("  "));
    std::vector<Args> words;
    std::istringstream in(cmd);
    for (std::string w; in >> w;) {
        if (w == "|" && in >> w && !words.empty()) {
            words.back().push_back(w);
            continue;
        }
        Args alts;
        for (size_t s = 0, e; s <= w.size(); s = e + 1) {
            e = w.find('|', s);
            if (e == std::string::npos) e = w.size();
            alts.push_back(w.substr(s, e - s));
        }
        words.push_back(alts);
    }
    return words;
}

static bool is_placeholder(const std::string& w) { return !w.empty() && (w[0] == '<' || w[0] == '['); }

// "<dst:track>" -> "track", "[shape]" -> "shape", "[db=-10]" -> "db"
static std::string kind_of(const std::string& w) {
    std::string k = w.substr(1, w.size() - 2);
    k = k.substr(0, k.find('='));
    size_t colon = k.find(':');
    return colon == std::string::npos ? k : k.substr(colon + 1);
}

static bool is_int(const std::string& s);

// "2.3.1" or "5", or a range "1.2.3-2.1.1", "1.2.3-5", "5-12": steps first..last, 1-based,
// inclusive. A range's end replaces the start's last parts; overflowing parts carry (1.2.5 = 1.3.1).
static bool parse_steps(const std::string& s, int& first, int& last) {
    auto parts = [](const std::string& x, std::vector<int>& v) {
        v.clear();
        std::istringstream in(x);
        for (std::string p; std::getline(in, p, '.');) {
            if (p.empty() || !is_int(p)) return false;
            v.push_back(std::stoi(p));
        }
        return !v.empty() && v.size() <= 3;
    };
    auto index = [](const std::vector<int>& v) {
        return v.size() == 1 ? v[0] : (v[0] - 1) * STEPS_PER_BAR + (v[1] - 1) * 4 + v[2];
    };
    size_t dash = s.find('-');
    std::vector<int> a, b;
    if (!parts(s.substr(0, dash), a) || a.size() == 2) return false;
    if (a.size() == 3 && (a[1] < 1 || a[1] > 4 || a[2] < 1 || a[2] > 4)) return false;
    first = last = index(a);
    if (dash != std::string::npos) {
        if (!parts(s.substr(dash + 1), b) || b.size() > a.size()) return false;
        std::copy(b.begin(), b.end(), a.end() - b.size());
        last = index(a);
    }
    return first >= 1 && last >= first;
}

static std::string group_bars(const std::vector<std::string>& steps) {
    std::string s;
    for (size_t i = 0; i < steps.size(); i++) {
        // a space also keeps a nudge (x~1) from swallowing the digit of a velocity step behind it (x~13)
        bool glued = i && isdigit((unsigned char)steps[i - 1].back()) && isdigit((unsigned char)steps[i][0]);
        s += (i && (i % STEPS_PER_BAR == 0 || glued) ? " " : "") + steps[i];
    }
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

static double value(const std::string& in, double cur);

static bool is_number(const std::string& s) {
    try {
        value(s, 0);
        return true;
    } catch (Error&) {
        return false;
    }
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

// A count (bars, a group, a position): value(), but not 2.7.
static int whole_value(const std::string& in, double cur, const char* what) {
    double v = value(in, cur);
    if (v != std::floor(v) || std::abs(v) > 1e9) throw Error(std::string(what) + " takes whole numbers: '" + in + "'");
    return (int)v;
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

static std::string plugin_dir(const std::string& name) { return g_root + "/plugins/" + name; }
static std::string plugin_src(const std::string& name) { return plugin_dir(name) + "/" + name + ".cpp"; }
static std::string preset_dir(const std::string& name) { return plugin_dir(name) + "/presets"; }

// Names of the folders in plugins/ that hold a source.
static std::vector<std::string> plugin_names() {
    std::vector<std::string> r;
    for (auto& e : fs::directory_iterator(g_root + "/plugins"))
        if (e.is_directory() && fs::exists(plugin_src(e.path().filename()))) r.push_back(e.path().filename());
    return r;
}

// Compiles (if needed) and loads plugins/<name>/<name>.cpp. Versioned file names
// make dlopen load fresh code; the old library lives on until its last
// instance is gone.
static std::string load_plugin(Library& lib, const std::string& name, std::string& log) {
    std::string src = plugin_src(name);
    if (!fs::exists(src)) return "no such plugin source: plugins/" + name + "/" + name + ".cpp";
    auto mtime = [](const std::string& f) {
        struct stat st;
        stat(f.c_str(), &st);
        return st.st_mtim.tv_sec * 1000000000L + st.st_mtim.tv_nsec;
    };
    long version = std::max(mtime(src), mtime(g_root + "/include/tb_plugin.h"));  // the header changes the ABI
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
        for (auto& name : plugin_names()) {
            std::string log;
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
        if (auto err = load_macros(); !err.empty()) out << "warning: " << err << " (old macros kept)\n";
        Model backup = model_;
        edited_ = transport_ = changed_ = clean_ = false;
        try {
            std::vector<Args> cmds;
            if (argv.size() == 1 && argv[0].find_first_of(" \t;\n") != std::string::npos)
                cmds = tokenize(argv[0]);
            else if (!argv.empty())
                cmds.push_back(argv);
            if (cmds.empty()) cmds.push_back({"status"});
            for (auto& c : cmds) run(c, out);
            if (edited_) {
                // routes to removed tracks, fx or LFOs go with them
                for (auto& l : model_.lfos) {
                    std::erase_if(l.routes, [&](auto& r) { return target_name(model_, r.target).empty(); });
                    if (l.trigger && trigger_name(l).empty()) l.trigger = 0;
                }
                for (auto& t : model_.tracks) std::erase_if(t.ghost, [&](auto& g) { return target_name(model_, g.target).empty(); });
                std::erase_if(model_.autos, [&](auto& a) { return target_name(model_, a.target).empty(); });
                for (auto& t : model_.tracks)
                    for (auto& st : t.steps)
                        std::erase_if(st.locks, [&](auto& l) { return target_name(model_, l.target).empty(); });
                // note values shown in ms/Hz follow the tempo
                auto refresh = [&](std::vector<FxModel>& c) {
                    for (auto& f : c)
                        for (auto& [k, note] : f.synced) {
                            auto& pl = plugin(f.plugin);
                            auto& p = pl.desc->params[pl.param_index(k)];
                            rate_value(lower(note), p.unit, model_.bpm, f.params[k]);
                            f.params[k] = std::clamp(f.params[k], p.min, p.max);
                        }
                };
                refresh(model_.master_fx);
                for (auto& t : model_.tracks) refresh(t.fx);
            }
            if (edited_ || transport_) {
                auto err = rt_->sync(model_);
                if (!err.empty()) throw Error(err);
            }
            if (edited_) {
                undo_.push_back(backup);
                if (undo_.size() > 200) undo_.erase(undo_.begin());
                redo_.clear();
            }
            if (clean_) dirty_ = false;
            else if (edited_ || changed_) dirty_ = true;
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

    // A track's steps in the current pattern.
    TrackSteps& cur(TrackModel& t) { return t.steps[model_.cur]; }
    const TrackSteps& cur(const TrackModel& t) const { return t.steps[model_.cur]; }

    std::vector<FxModel>& chain(const std::string& ref) {
        return ref == "master" ? model_.master_fx : track(ref).fx;
    }

    // Index of an effect given by position (1-based) or plugin name; a name that two slots share is an error.
    static size_t effect(std::vector<FxModel>& c, const std::string& ref) {
        if (is_int(ref)) {
            size_t i = std::stoul(ref);
            if (i < 1 || i > c.size()) throw Error("no effect at position " + ref);
            return i - 1;
        }
        std::string slots;
        size_t first = 0;
        int hits = 0;
        for (size_t i = 0; i < c.size(); i++)
            if (c[i].plugin == ref) {
                if (!hits++) first = i;
                slots += (slots.empty() ? "" : ", ") + std::to_string(i + 1);
            }
        if (!hits) throw Error("no effect '" + ref + "' there");
        if (hits > 1) throw AmbiguousFx("'" + ref + "' is in slots " + slots + ": use the slot number");
        return first;
    }

    // Whether `ref` names a slot of the chain (an ambiguous name still does).
    static bool has_effect(const std::vector<FxModel>& c, const std::string& ref) {
        if (is_int(ref)) return std::stoul(ref) >= 1 && std::stoul(ref) <= c.size();
        return std::any_of(c.begin(), c.end(), [&](auto& f) { return f.plugin == ref; });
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

    // A sample as the project keeps it: files below samples/ by their name relative to it (the only place samples
    // are searched; "kick" finds kick.wav if no other kick.* exists). A file given by its own path (absolute, or
    // relative to where the command comes from) is kept as that path.
    std::string sample_path(const std::string& p) {
        if (p.empty()) return p;
        fs::path samples = fs::path(g_root) / "samples", found;
        std::vector<fs::path> tries;
        if (p[0] == '/') {
            tries = {p};
        } else {
            std::error_code ec;
            tries = {samples / p, fs::weakly_canonical(cwd_, ec) / p};
        }
        for (auto& t : tries)
            if (fs::is_regular_file(t)) {
                found = t.lexically_normal();
                break;
            }
        if (found.empty() && p[0] != '/') {  // without the extension
            Args hits;
            for (auto& f : sample_files())
                if (fs::path(f).replace_extension() == p) hits.push_back(f);
            if (hits.size() > 1) {
                std::string list;
                for (auto& h : hits) list += (list.empty() ? "" : ", ") + h;
                throw Error("'" + p + "' is ambiguous: " + list);
            }
            if (hits.size() == 1) found = (samples / hits[0]).lexically_normal();
        }
        if (found.empty()) throw Error("sample not found: " + p);
        fs::path rel = found.lexically_relative(samples);
        return !rel.empty() && *rel.begin() != ".." ? rel.string() : found.string();
    }

    // A sample's name for display: without the extension when no other sample file has the same name.
    static std::string sample_label(const std::string& path, const Args& files = sample_files()) {
        fs::path stem = fs::path(path).replace_extension();
        if (std::find(files.begin(), files.end(), path) == files.end()) return fs::path(path).filename().string();  // not in samples/
        int same = (int)std::count_if(files.begin(), files.end(), [&](auto& f) { return fs::path(f).replace_extension() == stem; });
        return same == 1 ? stem.string() : path;
    }

    std::string out_path(const std::string& p) { return p[0] == '/' ? p : cwd_ + "/" + p; }

    // A project file: the path as typed (relative to where the command comes from), else relative to
    // the project root, else a name in projects/ ("song" or "song.tb"). The names `load` lists work from anywhere.
    std::string project_path(const std::string& p) {
        for (auto& c : {out_path(p), g_root + "/" + p, g_root + "/projects/" + p, g_root + "/projects/" + p + ".tb"})
            if (fs::is_regular_file(c)) return c;
        throw Error("cannot read " + out_path(p));
    }

    // A new effect (or with `instrument`, an instrument) with default params.
    FxModel new_fx(const std::string& name, bool instrument) {
        PluginLib& pl = plugin(name);
        if (instrument != (pl.desc->note_on != nullptr))
            throw Error(name + (instrument ? " is an effect, not an instrument" : " is an instrument: track <track> synth " + name));
        FxModel f;
        f.plugin = name;
        for (int i = 0; i < pl.desc->num_params; i++) f.params[pl.desc->params[i].id] = pl.desc->params[i].def;
        f.id = model_.next_id++;
        return f;
    }

    static int midi_channel(const std::string& s) {
        if (!is_int(s) || std::stoi(s) < 1 || std::stoi(s) > 16) throw Error("bad MIDI channel '" + s + "' (1..16)");
        return std::stoi(s);
    }

    // Leaving synth drops the instrument.
    void set_kind(TrackModel& t, const std::string& kind) {
        if (t.kind == "synth" && kind != "synth" && !t.fx.empty()) t.fx.erase(t.fx.begin());
        t.kind = kind;
    }

    bool has_instrument(const std::string& where) {
        if (where == "master") return false;
        TrackModel& t = track(where);
        return t.kind == "synth" && !t.fx.empty();
    }

    // A target of track t without the track's name: "gain", "filter cutoff".
    std::string lock_name(const TrackModel& t, const ModTarget& target) {
        return target_name(model_, target).substr(t.name.size() + 1);
    }

    std::string lock_line(const TrackModel& t, const Lock& l) {
        return "lock " + lock_name(t, l.target) + " " + fmt(l.value) + (l.cond.empty() ? "" : " {" + l.cond + "}");
    }

    // The unit of a track or effect param ("" if it has none).
    std::string unit_of(const ModTarget& target) {
        if (target.fx) {
            const std::vector<FxModel>* chain = &model_.master_fx;
            if (target.track) {
                auto it = std::find_if(model_.tracks.begin(), model_.tracks.end(), [&](auto& t) { return t.id == target.track; });
                if (it == model_.tracks.end()) return "";
                chain = &it->fx;
            }
            for (auto& f : *chain)
                if (f.id == target.fx) {
                    auto& pl = plugin(f.plugin);
                    int i = pl.param_index(target.param);
                    return i < 0 ? "" : pl.desc->params[i].unit;
                }
            return "";
        }
        const std::string& p = target.param;
        if (p == "gain") return "dB";
        if (p == "pitch") return "st";
        if (p == "vcf cutoff") return "Hz";
        if (p == "vcf amount") return "oct";
        if (p == "attack" || p == "decay" || p == "release" || (p.starts_with("vcf ") && p != "vcf res" && p != "vcf sustain")) return "ms";
        return "";
    }

    // Range and set value of a track or effect param.
    std::tuple<float, float, float> target_range(const ModTarget& target) {
        const std::vector<FxModel>* chain = &model_.master_fx;
        if (target.track) {
            auto it = std::find_if(model_.tracks.begin(), model_.tracks.end(), [&](auto& t) { return t.id == target.track; });
            if (it == model_.tracks.end()) throw Error("unknown target");
            if (target.param == "pan" && !target.fx) return {-1.f, 1.f, it->pan};
            if (target.param == "pitch" && !target.fx) return {-48.f, 48.f, it->pitch};
            if (target.param == "mute" && !target.fx) return {0.f, 1.f, it->mute ? 1.f : 0.f};
            if (target.param == "solo" && !target.fx) return {0.f, 1.f, it->solo ? 1.f : 0.f};
            if (!target.fx) {
                const Envelope &e = it->env, &fe = it->vcf.env;
                const std::string& p = target.param;
                if (p == "attack") return {0.f, 10000.f, e.attack};
                if (p == "decay") return {0.f, 10000.f, e.decay};
                if (p == "sustain") return {0.f, 1.f, e.sustain};
                if (p == "release") return {0.f, 10000.f, e.release};
                if (p == "vcf cutoff") return {20.f, 20000.f, it->vcf.cutoff};
                if (p == "vcf res") return {0.f, 1.f, it->vcf.res};
                if (p == "vcf amount") return {-8.f, 8.f, it->vcf.amount};
                if (p == "vcf attack") return {0.f, 10000.f, fe.attack};
                if (p == "vcf decay") return {0.f, 10000.f, fe.decay};
                if (p == "vcf sustain") return {0.f, 1.f, fe.sustain};
                if (p == "vcf release") return {0.f, 10000.f, fe.release};
                if (p == "vcf type") return {0.f, 3.f, (float)vcf_type_index(it->vcf.type)};
                return {-96.f, 24.f, it->gain_db};
            }
            chain = &it->fx;
        } else if (!target.fx) return {-96.f, 24.f, model_.master_db};
        for (auto& f : *chain)
            if (f.id == target.fx) {
                auto& pl = plugin(f.plugin);
                auto& p = pl.desc->params[pl.param_index(target.param)];
                return {p.min, p.max, f.params.count(p.id) ? f.params.at(p.id) : p.def};
            }
        throw Error("unknown target");
    }

    // The pattern as steps; a loop track's is unrolled to (at least) the loop length.
    std::vector<std::string> unrolled(const TrackModel& t) {
        auto p = pattern_steps(cur(t).pattern);
        if (p.empty()) p = {"."};
        if (t.free) return p;
        std::vector<std::string> full;
        for (size_t i = 0; i < std::max<size_t>(p.size(), model_.bars() * STEPS_PER_BAR); i++) full.push_back(p[i % p.size()]);
        return full;
    }

    // Valid and not used by another track or LFO (they share one namespace in target paths).
    void check_name(const std::string& n) {
        if (n.empty() || n == "free" || std::find(COMMANDS.begin(), COMMANDS.end(), n) != COMMANDS.end() || is_int(n) ||
            !std::all_of(n.begin(), n.end(), [](char c) { return isalnum(c) || c == '_' || c == '-'; }))
            throw Error("bad name '" + n + "' (letters, digits, _ and -; not purely numeric, no command name)");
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

    // Every modulation target with its range.
    std::vector<std::pair<std::string, std::string>> all_targets(bool switches = false) {  // switches: mute and solo, which only automation takes
        std::vector<std::pair<std::string, std::string>> r;
        auto add = [&](ModTarget t, const std::string& now, const std::string& info) {
            r.emplace_back(target_name(model_, t), "now " + now + " · " + info);
        };
        auto add_fx = [&](int track, const std::vector<FxModel>& c) {
            for (auto& f : c)
                if (auto it = lib_.plugins.find(f.plugin); it != lib_.plugins.end())
                    for (int i = 0; i < it->second->desc->num_params; i++) {
                        auto& p = it->second->desc->params[i];
                        auto v = f.params.find(p.id);
                        add({track, 0, f.id, p.id}, with_unit(fmt(v == f.params.end() ? p.def : v->second), p.unit), range(p));
                    }
        };
        add({0, 0, 0, "gain"}, with_unit(fmt(model_.master_db, 1), "dB"), "dB");
        add_fx(0, model_.master_fx);
        for (auto& t : model_.tracks) {
            add({t.id, 0, 0, "gain"}, with_unit(fmt(t.gain_db, 1), "dB"), "dB");
            add({t.id, 0, 0, "pan"}, fmt(t.pan), "-1..1");
            add({t.id, 0, 0, "pitch"}, with_unit(fmt(t.pitch), "st"), "semitones");
            if (switches) {
                add({t.id, 0, 0, "mute"}, t.mute ? "1" : "0", "0 off, 1 on");
                add({t.id, 0, 0, "solo"}, t.solo ? "1" : "0", "0 off, 1 on");
            }
            if (t.kind == "sample") {
                add({t.id, 0, 0, "attack"}, with_unit(fmt(t.env.attack), "ms"), "ms");
                add({t.id, 0, 0, "decay"}, with_unit(fmt(t.env.decay), "ms"), "ms");
                add({t.id, 0, 0, "sustain"}, fmt(t.env.sustain), "0..1");
                add({t.id, 0, 0, "release"}, with_unit(fmt(t.env.release), "ms"), "ms");
                add({t.id, 0, 0, "vcf cutoff"}, with_unit(fmt(t.vcf.cutoff), "Hz"), "Hz");
                add({t.id, 0, 0, "vcf res"}, fmt(t.vcf.res), "0..1");
                add({t.id, 0, 0, "vcf amount"}, with_unit(fmt(t.vcf.amount), "oct"), "octaves");
                add({t.id, 0, 0, "vcf attack"}, with_unit(fmt(t.vcf.env.attack), "ms"), "ms");
                add({t.id, 0, 0, "vcf decay"}, with_unit(fmt(t.vcf.env.decay), "ms"), "ms");
                add({t.id, 0, 0, "vcf sustain"}, fmt(t.vcf.env.sustain), "0..1");
                add({t.id, 0, 0, "vcf release"}, with_unit(fmt(t.vcf.env.release), "ms"), "ms");
                add({t.id, 0, 0, "vcf type"}, fmt(vcf_type_index(t.vcf.type)), "0..3 = off lp hp bp");
            }
            add_fx(t.id, t.fx);
        }
        for (auto& l : model_.lfos) {
            add({0, l.id, 0, "rate"}, l.rate, "octaves");
            add({0, l.id, 0, "depth"}, fmt(l.depth), "0..1");
            add({0, l.id, 0, "phase"}, fmt(l.phase) + "°", "degrees");
        }
        return r;
    }

    // ------------------------------------------------ hints: what may come next

    using Items = std::vector<std::pair<std::string, std::string>>;  // word, what it is

    static std::string format(const Items& items) {
        size_t w = 0;
        for (auto& [name, info] : items) w = std::max(w, name.size());
        std::string out;
        for (auto& [name, info] : items)
            out += "  " + name + (info.empty() ? "" : std::string(w - name.size() + 2, ' ') + info) + "\n";
        return out;
    }

    // "slot 2: delay" for the effect `word` (a name or position) of a track or the master.
    std::string slot_info(const std::string& owner, const std::string& word) {
        try {
            auto& c = chain(owner);
            size_t i = effect(c, word);
            return "slot " + std::to_string(i + 1) + ": " + c[i].plugin;
        } catch (Error&) {
            return "effect";
        }
    }

    std::string plugin_at(const std::string& owner, const std::string& word) {
        auto& c = chain(owner);
        return c[effect(c, word)].plugin;
    }

    // A target's words with the effect called as target_name() writes it: `bass fx 4 cutoff` and
    // `bass 4 cutoff` become `bass drive cutoff`. Words that do not resolve stay as they are.
    Args canonical_target(Args w) {
        if (w.size() > 1 && w[1] == "fx") w.erase(w.begin() + 1);
        if (w.size() > 1)
            try {
                auto& c = chain(w[0]);
                if (has_effect(c, w[1])) w[1] = fx_name(c, effect(c, w[1]));
            } catch (Error&) {
            }
        return w;
    }

    // The next word of a modulation target after `prefix`: an owner, effect, or param with its range.
    Items target_next(const Args& prefix, bool switches) {
        Items r;
        for (auto& [name, info] : all_targets(switches)) {
            Args w;
            std::istringstream in(name);
            for (std::string x; in >> x;) w.push_back(x);
            if (w.size() <= prefix.size()) continue;
            bool ok = true;
            for (size_t i = 0; i < prefix.size(); i++) ok = ok && lower(w[i]) == lower(prefix[i]);
            if (!ok) continue;
            std::string what = w.size() == prefix.size() + 1 ? info : !prefix.empty() ? slot_info(prefix[0], w[prefix.size()]) : w[0] == "master" ? "master" : std::any_of(model_.lfos.begin(), model_.lfos.end(), [&](auto& l) { return l.name == w[0]; }) ? "lfo" : "track";
            std::string word = w[prefix.size()];
            if (what.starts_with("slot ")) word = plugin_at(prefix[0], word) + "(" + what.substr(5, what.find(':') - 5) + ")";  // shown with its slot; typed without the brackets
            if (std::none_of(r.begin(), r.end(), [&](auto& x) { return x.first == word; })) r.emplace_back(word, what);
        }
        return r;
    }

    // Current values of a placeholder kind; empty if it has no fixed list. `typed` and the
    // entry's `words` give context, e.g. the track whose effects an <effect> lists.
    Items values(const std::string& kind, const Args& typed, const std::vector<Args>& words) {
        Items r;
        if (kind == "track")
            for (auto& t : model_.tracks) r.emplace_back(t.name, t.free ? "free track" : "track");
        else if (kind == "lfo")
            for (auto& l : model_.lfos) r.emplace_back(l.name, "lfo " + l.shape + " " + l.rate);
        else if (kind == "pattern")
            for (size_t i = 0; i < model_.patterns.size(); i++)
                r.emplace_back(model_.patterns[i].name, "pattern " + std::to_string(i + 1) + ", " + std::to_string(model_.patterns[i].bars) + " bars");
        else if (kind == "plugin" || kind == "instrument") {
            for (auto& [n, pl] : lib_.plugins)
                if (kind == "plugin" || pl->desc->note_on) r.emplace_back(n, pl->desc->description);
        }
        else if (kind == "shape")
            for (auto* n : {"sine", "tri", "saw", "sawdown", "square", "random"}) r.emplace_back(n, "");
        else if (kind == "sample" || kind == "project") {
            std::ostringstream list;
            if (kind == "sample") list_samples(list);
            else if (fs::is_directory(g_root + "/projects"))
                for (auto& e : fs::directory_iterator(g_root + "/projects")) list << "projects/" << e.path().filename().string() << "\n";
            std::istringstream in(list.str());
            for (std::string l; std::getline(in, l);) r.emplace_back(l, "");
        } else if (kind == "target")
            r = target_next({}, !typed.empty() && typed[0] == "auto");
        else if (kind == "preset") {  // of the plugin of the <effect> typed so far
            auto at = [&](const std::string& k) {
                for (size_t i = 0; i < words.size() && i < typed.size(); i++)
                    if (is_placeholder(words[i][0]) && kind_of(words[i][0]) == k) return (int)i;
                return -1;
            };
            int t = at("track"), e = at("effect");
            if (t >= 0 && e >= 0) try {
                auto& c = chain(typed[t]);
                for (auto& n : presets(c[effect(c, typed[e])].plugin)) r.emplace_back(n, "preset");
            } catch (Error&) {
            }
        } else if (kind == "effect")
            for (size_t i = 0; i < words.size() && i < typed.size(); i++)
                if (is_placeholder(words[i][0]) && kind_of(words[i][0]) == "track") try {
                    for (auto& f : chain(typed[i])) r.emplace_back(f.plugin, "effect");
                } catch (Error&) {
                }
        return r;
    }

    // Help for what may follow the typed words: the matching help entries, and for a
    // placeholder with a list (<track>, <effect>, <target>, ...) its current values.
    std::string hint_for(const Args& a) {
        auto entries = help_entries();
        for (size_t k = a.size(); k > 0; k--) {
            std::vector<std::pair<const HelpEntry*, std::vector<Args>>> matched;
            int best = -1;
            for (auto& e : entries) {
                auto words = command_words(e);
                if (words.size() < k) continue;
                int hits = 0;
                bool ok = true;
                for (size_t i = 0; i < k && ok; i++) {
                    bool any = false;
                    for (auto& alt : words[i]) {
                        if (!is_placeholder(alt)) {
                            if (alt == a[i]) any = true, hits++;
                            continue;
                        }
                        auto vals = values(kind_of(alt), a, words);  // a listed kind must hold a listed value
                        any = any || vals.empty() || std::any_of(vals.begin(), vals.end(), [&](auto& v) { return lower(v.first) == lower(a[i]); });
                    }
                    ok = any;
                }
                if (!ok || hits < best) continue;
                if (hits > best) matched.clear(), best = hits;
                matched.emplace_back(&e, words);
            }
            if (matched.empty()) continue;
            std::string text;
            Items items;
            for (auto& [e, words] : matched) {
                bool show_entry = words.size() == k;
                if (words.size() > k)
                    for (auto& alt : words[k]) {
                        auto vals = is_placeholder(alt) ? values(kind_of(alt), a, words) : Items{};
                        if (vals.empty()) show_entry = true;
                        for (auto& v : vals)
                            if (std::none_of(items.begin(), items.end(), [&](auto& x) { return x.first == v.first; })) items.push_back(v);
                    }
                if (show_entry) text += e->text;
            }
            if (k == 2 && a[0] == "track")  // track bass filter ...: effects work without `fx`
                for (auto& v : values("effect", a, {{"track"}, {"<track>"}}))
                    if (std::none_of(items.begin(), items.end(), [&](auto& x) { return x.first == v.first; })) items.push_back(v);
            return text + format(items);
        }
        return "";
    }

    // Like parse_target_exact(), but a wrong or incomplete target lists what may come next.
    ModTarget parse_target(Args words, bool switches = false) {
        words = canonical_target(words);  // bass fx 4 cutoff, bass 4 cutoff, bass filter cutoff
        std::string path;
        for (auto& w : words) path += (path.empty() ? "" : " ") + w;
        try {
            return parse_target_exact(words, path, switches);
        } catch (Error& e) {
            for (size_t n = words.size();; n--) {  // the longest valid prefix
                Args prefix(words.begin(), words.begin() + n);
                auto next = target_next(prefix, switches);
                if (!next.empty()) {
                    std::string after;
                    for (auto& w : prefix) after += (after.empty() ? "" : " ") + w;
                    throw Error((n == words.size() ? "incomplete target '" + path + "'" : std::string(e.what())) +
                                (after.empty() ? ", targets:" : ", next after '" + after + "':") + "\n" + format(next));
                }
                if (n == 0) throw;
            }
        }
    }

    // bass filter cutoff | kick gain | master comp ratio | wobble rate
    ModTarget parse_target_exact(const Args& p, const std::string& path, bool switches) {
        if (p.size() < 2 || p.size() > 3) throw Error("bad target '" + path + "'");
        ModTarget t;
        for (auto& l : model_.lfos)
            if (strcasecmp(l.name.c_str(), p[0].c_str()) == 0) {
                if (p.size() != 2 || (p[1] != "rate" && p[1] != "depth" && p[1] != "phase"))
                    throw Error("bad target '" + path + "'");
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
        static const Args env_params = {"attack", "decay", "sustain", "release"}, vcf_params = {"cutoff", "res", "amount", "attack", "decay", "sustain", "release", "type"};
        auto sample_track = [&] { return t.track && track(p[0]).kind == "sample"; };
        auto has = [](const Args& v, const std::string& w) { return std::find(v.begin(), v.end(), w) != v.end(); };
        if (p.size() == 3 && p[1] == "vcf") {
            if (!sample_track() || !has(vcf_params, p[2])) throw Error("bad target '" + path + "'");
            t.param = "vcf " + p[2];
            return t;
        }
        if (p.size() == 2) {
            if (p[1] != "gain" && (!t.track || (p[1] != "pan" && p[1] != "pitch" && !(switches && (p[1] == "mute" || p[1] == "solo")))) && !(sample_track() && has(env_params, p[1])))
                throw Error("bad target '" + path + "'");
            t.param = p[1];
            return t;
        }
        FxModel& f = (*c)[effect(*c, p[1])];
        if (plugin(f.plugin).param_index(p[2]) < 0) {
            param_gone_ = true;
            throw Error("plugin " + f.plugin + " has no param '" + p[2] + "'");
        }
        t.fx = f.id;
        t.param = p[2];
        return t;
    }

    std::string trigger_name(const LfoModel& l) const {
        for (auto& t : model_.tracks)
            if (t.id == l.trigger) return t.name;
        return "";
    }

    // " trigger kick oneshot uni" - the non-default modes, for status lines
    std::string lfo_modes(const LfoModel& l) const {
        return (l.reset ? " reset" : "") + (l.trigger ? " trigger " + trigger_name(l) : "") +
               (l.oneshot ? " oneshot" : "") + (l.uni ? " uni" : "");
    }

    static void check_lfo(const LfoModel& l) {
        bool sync;
        double v;
        if (parse_shape(l.shape) < 0) throw Error("unknown shape '" + l.shape + "' (sine tri saw sawdown square random)");
        if (!parse_rate(l.rate, sync, v)) throw Error("bad rate '" + l.rate + "' (1/16 .. 64 bars, t/d suffix, or 0.01hz .. 100hz)");
    }

    // Everything below samples/, symlinked files and directories included.
    static Args sample_files() {
        std::string dir = g_root + "/samples";
        Args files;
        for (auto& e : fs::recursive_directory_iterator(dir, fs::directory_options::follow_directory_symlink))
            if (e.is_regular_file()) files.push_back(e.path().lexically_relative(dir).string());
        std::sort(files.begin(), files.end());
        return files;
    }

    static void list_samples(std::ostream& out) {
        for (auto& f : sample_files()) out << f << "\n";
    }

    // ------------------------------------------------ commands

    // A command may start with a name instead: a track, an lfo, or an effect that is on one
    // track (or the master) only. `bass p x.x.` = `track bass p x.x.`, `comp ratio 4` = ...
    Args resolve_name(const Args& a) {
        const std::string& w = a[0];
        if (std::find(COMMANDS.begin(), COMMANDS.end(), w) != COMMANDS.end() || is_int(w)) return a;
        for (auto& m : g_macros)
            if (m.pattern[0] == w) return a;
        Args owners, prefix;  // where the name is used, and how to address it
        for (auto& t : model_.tracks)
            if (strcasecmp(t.name.c_str(), w.c_str()) == 0) owners.push_back("track " + t.name), prefix = {"track"};
        for (auto& l : model_.lfos)
            if (strcasecmp(l.name.c_str(), w.c_str()) == 0) owners.push_back("lfo " + l.name), prefix = {"lfo"};
        auto has_fx = [&](const std::vector<FxModel>& c) {
            return std::any_of(c.begin(), c.end(), [&](auto& f) { return f.plugin == w; });
        };
        if (has_fx(model_.master_fx)) owners.push_back("master " + w), prefix = {"master", "fx"};
        for (auto& t : model_.tracks)
            if (has_fx(t.fx)) owners.push_back(t.name + " " + w), prefix = {"track", t.name, "fx"};
        if (owners.empty()) return a;  // an unknown command, reported later
        if (owners.size() > 1) {
            std::string list;
            for (auto& o : owners) list += (list.empty() ? "" : " / ") + o + " ...";
            throw Error("'" + w + "' is ambiguous: " + list);
        }
        prefix.insert(prefix.end(), a.begin(), a.end());
        return prefix;
    }

    void run(const Args& args, std::ostream& out) {
        Args a = resolve_name(args);
        if (a[0] == "t") a[0] = "track";
        if (a[0] == "p") a[0] = "pattern";
        if (a[0] == "track" && a.size() > 2 && a[1] != "add" && a[1] != "rm") {  // not in names
            if (a[2] == "p") a[2] = "pattern";
            else if (a[2] == "b") a[2] = "bar";
            else if (a[2] == "s") a[2] = "step";
        }
        std::map<std::string, std::string> vars;
        if (const Macro* m = match_macro(a, vars)) {
            if (macro_depth_ >= 8) throw Error("macros nested too deep");
            macro_depth_++;
            try {
                for (auto& line : m->body) {
                    bool ignore = line[0] == '-';
                    std::string text = substitute(ignore ? line.substr(1) : line, vars);
                    for (auto& cmd : tokenize(text)) {
                        std::ostringstream quiet;
                        try {
                            run(cmd, ignore ? quiet : out);
                        } catch (Error& e) {
                            if (!ignore) throw Error(std::string(e.what()) + "\n(in macro line: " + text + ")");
                        }
                    }
                }
            } catch (...) {
                macro_depth_--;
                throw;
            }
            macro_depth_--;
            return;
        }
        // track bass filter ... / master comp ... : the word names an fx of that track
        auto fx_word = [&](size_t owner, size_t word) {
            static const Args props = {"gain", "pan", "pitch", "mute", "unmute", "solo", "unsolo", "pattern", "bar",
                                       "nudge", "ghost", "vcf", "choke", "attack", "decay", "sustain", "release", "tension", "envelope", "free", "sample", "rename", "fx", "add", "rm", "step"};
            if (a.size() <= word || std::find(props.begin(), props.end(), a[word]) != props.end()) return false;
            try {
                return has_effect(chain(a[owner]), a[word]);
            } catch (Error&) {
                return false;
            }
        };
        if ((a[0] == "track" && fx_word(1, 2)) || (a[0] == "master" && fx_word(0, 1)))
            a.insert(a.begin() + (a[0] == "master" ? 1 : 2), "fx");
        Args typed = a;  // for the usage hint: the short form `fx <t> ...` is documented as `track <t> fx ...`
        if (a[0] == "fx" && a.size() > 1) {
            typed = {"track", a[1], "fx"};
            typed.insert(typed.end(), a.begin() + 2, a.end());
        }
        // track <t> fx ... and master fx ... are the fx command
        if ((a[0] == "track" && a.size() > 2 && a[2] == "fx") || (a[0] == "master" && a.size() > 1 && a[1] == "fx")) {
            Args f = {"fx", a[0] == "master" ? "master" : a[1]};
            f.insert(f.end(), a.begin() + (a[0] == "master" ? 2 : 3), a.end());
            a = f;
        }
        // A failing command shows the help for what was typed.
        try {
            exec(a, out);
        } catch (Error& e) {
            std::string msg = e.what(), usage = hint_for(typed);
            if (msg.find('\n') != std::string::npos || usage.empty()) throw;
            throw Error(msg + "\n" + usage);
        }
    }

    void exec(const Args& a, std::ostream& out) {
        const std::string& c = a[0];
        if (c == "status") status(a.size() > 1 && a[1] == "json", out);
        else if (c == "help") out << (a.size() > 1 ? help_for(a[1] == "t" ? "track" : a[1]) : HELP + std::string("\nmacros (macros.tb)\n") + g_macro_help);
        else if (c == "quit") { g_quit = 1; out << "bye\n"; }
        else if (c == "play" && a.size() == 1) { model_.playing = true; transport_ = true; out << "playing\n"; }
        else if (c == "stop" && a.size() == 1) { model_.playing = false; model_.rewind++; transport_ = true; out << "stopped\n"; }
        else if (c == "pause") { model_.playing = false; transport_ = true; out << "paused\n"; }
        else if (c == "rewind") { model_.rewind++; transport_ = true; out << "rewound\n"; }
        else if (c == "tempo") {
            double v = value(need(a, 1, "bpm"), model_.bpm);
            if (v < 20 || v > 999) throw Error("tempo out of range (20..999)");
            model_.bpm = v;
            edited_ = true;
            out << "tempo " << fmt(v) << " bpm\n";
        } else if (c == "loop") {
            edited_ = true;
            if (a.size() > 2) {
                set_loop(bar_no(a[1]), bar_no(a[2]), out);
            } else {
                int v = whole_value(need(a, 1, "bars"), model_.loop_bars(), "loop");
                if (model_.song_view) {
                    set_loop(1, v, out);
                } else {
                    if (v < 1 || v > 64) throw Error("loop out of range (1..64 bars)");
                    model_.patterns[model_.cur].bars = v;
                    out << "loop " << v << " bars\n";
                }
            }
        } else if (c == "jump") {
            int step = jump_target(need(a, 1, "position"));
            int lo = (model_.song_view ? model_.song_lo() : 0) * STEPS_PER_BAR;
            int hi = (model_.song_view ? model_.song_hi() : model_.bars()) * STEPS_PER_BAR;
            if (step < lo || step >= hi)
                throw Error("position outside the loop (bars " + std::to_string(lo / STEPS_PER_BAR + 1) + ".." + std::to_string(hi / STEPS_PER_BAR) + ")");
            model_.jump_step = step;
            model_.jump_seq++;
            transport_ = true;
            out << "jump " << pos_str(step) << "\n";
        } else if (c == "view") {
            if (a.size() > 1 && a[1] != "pattern" && a[1] != "song") throw Error("view pattern|song");
            if (a.size() > 1) model_.song_view = a[1] == "song", transport_ = true;
            out << "view " << (model_.song_view ? "song" : "pattern") << "\n";
        } else if (c == "switch") {
            model_.cur = pattern_index(need(a, 1, "pattern"));
            transport_ = true;
            out << "pattern " << model_.cur + 1 << " " << model_.patterns[model_.cur].name << "\n";
        } else if (c == "pattern") cmd_pattern(a, out);
        else if (c == "song") cmd_song(a, out);
        else if (c == "auto") cmd_auto(a, out);
        else if (c == "master") {
            if (need(a, 1, "'gain' or 'fx'") != "gain") throw Error("usage: master gain <dB> | master fx ...");
            if (a.size() > 2) model_.master_db = (float)value(a[2], model_.master_db), edited_ = true;  // no value: show it
            out << "master gain " << fmt(model_.master_db, 1) << " dB\n";
        } else if (c == "track") cmd_track(a, out);
        else if (c == "lfo") cmd_lfo(a, out);
        else if (c == "fx") cmd_fx(a, out);
        else if (c == "plugin") cmd_plugin(a, out);
        else if (c == "samples" || c == "sample" || ((c == "play" || c == "stop") && a.size() > 1)) {
            // samples [list] | samples play <file> | samples stop | sample ... | play sample <file> | stop sample
            if ((c == "play" || c == "stop") && a[1] != "sample") throw Error("usage: " + c + " | " + c + " sample");
            if (a.size() == 1 || a[1] == "list") list_samples(out);
            else if (c == "stop" || a[1] == "stop") {
                rt_->preview_stop();
                transport_ = true;
                out << "preview stopped\n";
            }
            else if (c == "play" || a[1] == "play") {
                std::string f = sample_path(need(a, 2, "sample file"));
                if (auto err = rt_->preview(f); !err.empty()) throw Error(err);
                transport_ = true;
                out << "preview " << f << "\n";
            } else throw Error("usage: samples [list] | samples play <file> | samples stop");
        }
        else if (c == "undo" || c == "redo") {
            auto& from = c == "undo" ? undo_ : redo_;
            auto& to = c == "undo" ? redo_ : undo_;
            if (from.empty()) throw Error("nothing to " + c);
            Model m = from.back();
            from.pop_back();
            keep_transport(m);
            m.cur = std::min(model_.cur, (int)m.patterns.size() - 1);
            to.push_back(model_);
            model_ = m;
            changed_ = true;
            transport_ = true;  // sync, but don't push onto the undo stack
            out << c << " ok\n";
        } else if (c == "save") {
            std::string p = a.size() > 1 ? out_path(a[1]) : project_;
            if (p.empty()) throw Error("usage: save <file>");
            std::ofstream f(p);
            if (!f) throw Error("cannot write " + p);
            f << serialize();
            project_ = p;
            clean_ = true;
            out << "saved " << p << "\n";
        } else if (c == "load") {
            std::string p = project_path(need(a, 1, "project"));
            std::ifstream f(p);
            if (!f) throw Error("cannot read " + p);
            std::stringstream ss;
            ss << f.rdbuf();
            Model fresh;
            keep_transport(fresh);
            fresh.song_view = false;  // a project's `loop <bars>` is a pattern length
            bool view = model_.song_view;
            model_ = fresh;
            std::ostringstream ignore;
            std::vector<std::string> warnings;
            load_warnings_ = &warnings;
            try {
                for (auto& cmd : tokenize(ss.str())) {
                    param_gone_ = false;
                    try {
                        run(cmd, ignore);
                    } catch (Error& e) {  // a route or lock on a param the plugin no longer has: skip it
                        if (!param_gone_) throw;
                        std::string line = e.what(), text;
                        for (auto& w : cmd) text += (text.empty() ? "" : " ") + w;
                        warnings.push_back("skipped '" + text + "': " + line.substr(0, line.find('\n')));
                    }
                }
            } catch (...) {
                load_warnings_ = nullptr;
                throw;
            }
            load_warnings_ = nullptr;
            model_.song_view = view;
            edited_ = true;
            clean_ = true;
            project_ = p;
            out << "loaded " << p << " (" << model_.tracks.size() << " tracks)\n";
            for (auto& w : warnings) out << "warning: " << w << "\n";
        } else if (c == "render") cmd_render(a, out);
        else throw Error("unknown command '" + c + "' (see: help)");
    }

    // What undo and load leave alone: the transport and the view.
    void keep_transport(Model& m) const {
        m.playing = model_.playing;
        m.rewind = model_.rewind;
        m.song_view = model_.song_view;
        m.jump_seq = model_.jump_seq;
        m.jump_step = model_.jump_step;
    }

    int pattern_index(const std::string& ref) const {
        if (is_int(ref)) {
            size_t i = std::stoul(ref);
            if (i < 1 || i > model_.patterns.size()) throw Error("no pattern " + ref);
            return (int)i - 1;
        }
        for (size_t i = 0; i < model_.patterns.size(); i++)
            if (strcasecmp(model_.patterns[i].name.c_str(), ref.c_str()) == 0) return (int)i;
        throw Error("no pattern '" + ref + "'");
    }

    void check_pattern_name(const std::string& n) const {
        if (n.empty() || is_int(n) || !std::all_of(n.begin(), n.end(), [](char c) { return isalnum(c) || c == '_' || c == '-'; }))
            throw Error("bad name '" + n + "' (letters, digits, _ and -; not purely numeric)");
        for (auto& p : model_.patterns)
            if (strcasecmp(p.name.c_str(), n.c_str()) == 0) throw Error("a pattern '" + n + "' exists already");
    }

    static int bar_no(const std::string& s) {
        if (!is_int(s) || std::stoi(s) < 1 || std::stoi(s) > MAX_SONG_BARS)
            throw Error("bad bar '" + s + "' (1.." + std::to_string(MAX_SONG_BARS) + ")");
        return std::stoi(s);
    }

    // The step (0-based) named by a bar (5), bar.beat.16th (5.3.1) or a time (1:30, 45s).
    int jump_target(const std::string& p) const {
        Error bad("bad position '" + p + "' (a bar: 5, bar.beat.16th: 5.3.1, or a time: 1:30, 45s)");
        double sec = -1;
        if (size_t colon = p.find(':'); colon != std::string::npos) {
            std::string m = p.substr(0, colon), s = p.substr(colon + 1);
            if (!is_int(m) || !is_number(s)) throw bad;
            sec = std::stoi(m) * 60 + value(s, 0);
        } else if (p.size() > 1 && p.back() == 's' && is_number(p.substr(0, p.size() - 1))) {
            sec = value(p.substr(0, p.size() - 1), 0);
        }
        if (sec >= 0) return (int)std::lround(sec * model_.bpm / 60 * 4);
        std::vector<int> v;
        std::istringstream in(p);
        for (std::string x; std::getline(in, x, '.');) {
            if (!is_int(x)) throw bad;
            v.push_back(std::stoi(x));
        }
        if (v.size() == 1 && v[0] >= 1) return (v[0] - 1) * STEPS_PER_BAR;
        if (v.size() == 3 && v[0] >= 1 && v[1] >= 1 && v[1] <= 4 && v[2] >= 1 && v[2] <= 4)
            return (v[0] - 1) * STEPS_PER_BAR + (v[1] - 1) * 4 + v[2] - 1;
        throw bad;
    }

    void set_loop(int from, int to, std::ostream& out) {
        if (from < 1 || to < from || to > MAX_SONG_BARS)
            throw Error("bad loop " + std::to_string(from) + " " + std::to_string(to) + " (from <= to, bars 1.." + std::to_string(MAX_SONG_BARS) + ")");
        model_.loop_from = from;
        model_.loop_to = to;
        out << "loop " << from << " " << to << (from == to ? " (off: the song plays through)" : "") << "\n";
    }

    void cmd_pattern(const Args& a, std::ostream& out) {
        if (a.size() == 1) {
            for (size_t i = 0; i < model_.patterns.size(); i++) {
                auto& p = model_.patterns[i];
                out << i + 1 << " " << p.name << "  " << p.bars << (p.bars > 1 ? " bars" : " bar") << (int(i) == model_.cur ? "  (current)" : "") << "\n";
            }
            return;
        }
        const std::string& sub = a[1];
        if (sub == "add" || sub == "dup") {
            std::string name = a.size() > 2 ? a[2] : "";
            for (size_t n = model_.patterns.size() + 1; name.empty(); n++) {
                bool taken = std::any_of(model_.patterns.begin(), model_.patterns.end(), [&](auto& p) { return p.name == "p" + std::to_string(n); });
                if (!taken) name = "p" + std::to_string(n);
            }
            check_pattern_name(name);
            // a copy goes right behind the current pattern, a new one to the end
            int at = sub == "dup" ? model_.cur + 1 : (int)model_.patterns.size();
            for (auto& t : model_.tracks) t.steps.insert(t.steps.begin() + at, sub == "dup" ? cur(t) : TrackSteps{});
            model_.patterns.insert(model_.patterns.begin() + at, {name, sub == "dup" ? model_.bars() : 1});
            for (auto& b : model_.song) b = b >= at ? b + 1 : b;
            model_.cur = at;
            edited_ = true;
            out << "pattern " << model_.cur + 1 << " " << name << " added\n";
        } else if (sub == "rm") {
            int i = pattern_index(need(a, 2, "pattern"));
            if (model_.patterns.size() == 1) throw Error("the last pattern cannot be removed");
            std::string name = model_.patterns[i].name;
            model_.patterns.erase(model_.patterns.begin() + i);
            for (auto& t : model_.tracks) t.steps.erase(t.steps.begin() + i);
            for (auto& b : model_.song) b = b == i ? -1 : b > i ? b - 1 : b;
            while (!model_.song.empty() && model_.song.back() < 0) model_.song.pop_back();
            model_.cur = model_.cur > i ? model_.cur - 1 : std::min(model_.cur, (int)model_.patterns.size() - 1);
            edited_ = true;
            out << "pattern " << name << " removed\n";
        } else if (sub == "rename") {
            int i = pattern_index(need(a, 2, "pattern"));
            check_pattern_name(need(a, 3, "name"));
            model_.patterns[i].name = a[3];
            edited_ = true;
            out << "pattern " << i + 1 << " is " << a[3] << "\n";
        } else throw Error("unknown pattern op '" + sub + "'");
    }

    void cmd_song(const Args& a, std::ostream& out) {
        if (a.size() == 1) {
            std::string runs;
            for (size_t b = 0; b < model_.song.size();) {
                size_t e = b;
                while (e + 1 < model_.song.size() && model_.song[e + 1] == model_.song[b]) e++;
                if (model_.song[b] >= 0)
                    runs += std::string(runs.empty() ? "" : ", ") + std::to_string(b + 1) + (e > b ? "-" + std::to_string(e + 1) : "") + " " + model_.patterns[model_.song[b]].name;
                b = e + 1;
            }
            out << "song  " << (runs.empty() ? "(empty)" : runs) << "  loop " << model_.loop_from << " " << model_.loop_to << (model_.loop_on() ? "" : " (off)") << "\n";
            return;
        }
        bool set = a[1] == "set";
        if (!set && a[1] != "rm") throw Error("unknown song op '" + a[1] + "'");
        size_t first = set ? 3 : 2;
        int pat = set ? pattern_index(need(a, 2, "pattern")) : -1;
        int from = bar_no(need(a, first, "from bar")), to = a.size() > first + 1 ? bar_no(a[first + 1]) : from;
        if (to < from) throw Error("bars from..to, from <= to");
        if (set && (int)model_.song.size() < to) model_.song.resize(to, -1);
        for (int b = from; b <= to && b <= (int)model_.song.size(); b++) model_.song[b - 1] = pat;
        while (!model_.song.empty() && model_.song.back() < 0) model_.song.pop_back();
        edited_ = true;
        out << "song bars " << from << (to > from ? "-" + std::to_string(to) : "") << (set ? " = " + model_.patterns[pat].name : " emptied") << "\n";
    }

    static double auto_bar(const std::string& s) {
        char* end;
        double b = std::strtod(s.c_str(), &end);
        if (s.empty() || *end || b < 1 || b > MAX_SONG_BARS + 1)
            throw Error("bad bar '" + s + "' (1.." + std::to_string(MAX_SONG_BARS + 1) + ", fractions allowed: 5.5)");
        return b;
    }

    std::string auto_line(const AutoModel& a) {
        std::string pts;
        for (auto& p : a.points) pts += (pts.empty() ? "" : "  ") + fmt(p.bar) + ":" + fmt(p.value);
        return "auto " + target_name(model_, a.target) + "  " + (a.step ? "step" : "linear") + "  " + (pts.empty() ? "(no points)" : pts);
    }

    // auto | auto <target> add|clear|shape <s>|set <bar> <value>|rm <bar>
    void cmd_auto(const Args& a, std::ostream& out) {
        if (a.size() == 1) {
            if (model_.autos.empty()) out << "no automations\n";
            for (auto& x : model_.autos) out << auto_line(x) << "\n";
            return;
        }
        Args w(a.begin() + 1, a.end());
        if (auto to = std::find_if(w.begin() + std::min<size_t>(2, w.size()), w.end(), [](auto& x) { return x == "to" || x == "copy"; }); to != w.end()) {  // (a target has two words at least)
            bool copy = *to == "copy";
            ModTarget from = parse_target(Args(w.begin(), to), true), dest = parse_target(Args(to + 1, w.end()), true);
            if (dest.lfo) throw Error("LFO params cannot be automated");
            auto it = std::find_if(model_.autos.begin(), model_.autos.end(), [&](auto& x) { return x.target == from; });
            if (it == model_.autos.end()) throw Error("no automation on " + target_name(model_, from));
            if (from == dest) throw Error("that is the target already");
            if (std::any_of(model_.autos.begin(), model_.autos.end(), [&](auto& x) { return x.target == dest; }))
                throw Error("there is already an automation on " + target_name(model_, dest));
            auto [lo, hi, now] = target_range(dest);
            AutoModel moved = *it;
            moved.target = dest;
            for (auto& p : moved.points) p.value = std::clamp(p.value, lo, hi);
            if (copy) model_.autos.push_back(moved);
            else *it = moved;
            edited_ = true;
            out << "auto " << target_name(model_, from) << (copy ? " copied to " : " now on ") << target_name(model_, dest) << "\n";
            return;
        }
        auto at = [&](size_t n) { return w.size() > n ? w[w.size() - 1 - n] : std::string(); };  // from the end
        std::string op = "show";
        Args args;
        if (w.size() > 3 && at(2) == "set") op = "set", args = {at(1), at(0)}, w.resize(w.size() - 3);
        else if (w.size() > 2 && at(1) == "rm") op = "rm", args = {at(0)}, w.resize(w.size() - 2);
        else if (w.size() > 2 && at(1) == "shape") op = "shape", args = {at(0)}, w.resize(w.size() - 2);
        else if (w.size() > 1 && (at(0) == "add" || at(0) == "clear")) op = at(0), w.pop_back();
        else if (w.size() > 1 && (at(0) == "set" || at(0) == "rm" || at(0) == "shape"))
            throw Error("missing " + std::string(at(0) == "set" ? "<bar> <value>" : at(0) == "rm" ? "<bar>" : "linear|step") + " after " + at(0));
        ModTarget target = parse_target(w, true);
        if (target.lfo) throw Error("LFO params cannot be automated");
        auto it = std::find_if(model_.autos.begin(), model_.autos.end(), [&](auto& x) { return x.target == target; });
        std::string name = target_name(model_, target);
        if (op == "show") {
            if (it == model_.autos.end()) throw Error("no automation on " + name + " (auto " + name + " add)");
            out << auto_line(*it) << "\n";
            return;
        }
        if (op == "clear") {
            if (it == model_.autos.end()) throw Error("no automation on " + name);
            model_.autos.erase(it);
            edited_ = true;
            out << "auto " << name << " cleared\n";
            return;
        }
        if (it == model_.autos.end()) {
            if (op == "rm" || op == "shape") throw Error("no automation on " + name + " (auto " + name + " add)");
            it = model_.autos.insert(model_.autos.end(), AutoModel{target, target.param == "mute" || target.param == "solo", {}});  // (an on/off value jumps)
        } else if (op == "add") throw Error("there is already an automation on " + name);
        edited_ = true;
        if (op == "add") out << "auto " << name << " added\n";
        else if (op == "shape") {
            if (args[0] != "linear" && args[0] != "step") throw Error("shape: linear|step");
            it->step = args[0] == "step";
            out << "auto " << name << " " << args[0] << "\n";
        } else if (op == "rm") {
            double bar = auto_bar(args[0]);
            if (!std::erase_if(it->points, [&](auto& p) { return p.bar == bar; })) throw Error("no point at bar " + fmt(bar) + " on " + name);
            out << "auto " << name << " point at " << fmt(bar) << " removed\n";
        } else {
            double bar = auto_bar(args[0]);
            auto [lo, hi, now] = target_range(target);
            float val = std::clamp((float)value(args[1], now), lo, hi);
            auto p = std::find_if(it->points.begin(), it->points.end(), [&](auto& x) { return x.bar == bar; });
            if (p == it->points.end())
                p = it->points.insert(std::upper_bound(it->points.begin(), it->points.end(), bar, [](double b, auto& x) { return b < x.bar; }), AutoPoint{bar, 0});
            p->value = val;
            out << "auto " << name << " bar " << fmt(bar) << " = " << fmt(val) << "\n";
        }
    }

    // attack|decay|sustain|release <v> | envelope bypass [on|off] | tension attack|decay|release <v>, the word at a[at];
    // `who` starts the reply ("kick", "kick vcf").
    void set_envelope(Envelope& env, const std::string& who, const Args& a, size_t at, std::ostream& out) {
        const std::string& prop = a[at];
        if (prop == "envelope") {
            if (need(a, at + 1, "bypass") != "bypass") throw Error("usage: track <track> " + std::string(who.find(' ') == std::string::npos ? "" : "vcf ") + "envelope bypass [on|off]");
            env.bypass = a.size() < at + 3 || a[at + 2] == "on";
            if (a.size() > at + 2 && a[at + 2] != "on" && a[at + 2] != "off") throw Error("bypass is on or off");
            out << who << " envelope " << (env.bypass ? "bypassed" : "on") << "\n";
        } else if (prop == "tension") {
            const std::string& stage = need(a, at + 1, "attack|decay|release");
            if (stage != "attack" && stage != "decay" && stage != "release") throw Error("tension is for attack, decay or release");
            float& v = stage == "attack" ? env.attack_t : stage == "decay" ? env.decay_t : env.release_t;
            v = (float)value(need(a, at + 2, "tension (-1..1)"), v);
            if (v < -1 || v > 1) throw Error("tension out of range (-1..1)");
            out << who << " " << stage << " tension " << fmt(v) << "\n";
        } else {
            float& v = prop == "attack" ? env.attack : prop == "decay" ? env.decay : prop == "sustain" ? env.sustain : env.release;
            v = (float)value(need(a, at + 1, prop == "sustain" ? "level (0..1)" : "ms"), v);
            if (prop == "sustain" ? v < 0 || v > 1 : v < 0 || v > 10000) throw Error(prop == "sustain" ? "sustain out of range (0..1)" : prop + " out of range (0..10000 ms)");
            out << who << " " << prop << " " << fmt(v) << (prop == "sustain" ? "" : " ms") << "\n";
        }
    }

    std::string vcf_line(const VoiceFilter& f) {
        return f.type + "  cutoff " + fmt(f.cutoff) + " Hz  res " + fmt(f.res) + "  amount " + fmt(f.amount) + " oct  env attack " + fmt(f.env.attack) +
               " decay " + fmt(f.env.decay) + " sustain " + fmt(f.env.sustain) + " release " + fmt(f.env.release) + (f.env.bypass ? " (bypassed)" : "");
    }

    // track <t> vcf [type|cutoff|res|amount <v> | attack|decay|sustain|release <v> | tension ... | envelope bypass]
    void cmd_vcf(TrackModel& t, const Args& a, std::ostream& out) {
        VoiceFilter& f = t.vcf;
        if (a.size() == 3) {
            edited_ = false;
            out << t.name << " vcf  " << vcf_line(f) << "\n";
            return;
        }
        const std::string& prop = a[3];
        std::string who = t.name + " vcf";
        if (prop == "type") {
            const std::string& ty = need(a, 4, "off|lp|hp|bp");
            if (ty != "off" && ty != "lp" && ty != "hp" && ty != "bp") throw Error("filter type: off lp hp bp");
            f.type = ty;
            out << who << " type " << ty << "\n";
        } else if (prop == "cutoff" || prop == "res" || prop == "amount") {
            float& v = prop == "cutoff" ? f.cutoff : prop == "res" ? f.res : f.amount;
            float lo = prop == "cutoff" ? 20 : prop == "res" ? 0 : -8, hi = prop == "cutoff" ? 20000 : prop == "res" ? 1 : 8;
            v = (float)value(need(a, 4, prop == "cutoff" ? "Hz" : prop == "res" ? "resonance (0..1)" : "octaves (-8..8)"), v);
            if (v < lo || v > hi) throw Error(prop + " out of range (" + fmt(lo) + ".." + fmt(hi) + ")");
            out << who << " " << prop << " " << fmt(v) << (prop == "cutoff" ? " Hz" : prop == "amount" ? " oct" : "") << "\n";
        } else if (prop == "attack" || prop == "decay" || prop == "sustain" || prop == "release" || prop == "envelope" || prop == "tension") {
            set_envelope(f.env, who, a, 3, out);
        } else throw Error("unknown vcf property '" + prop + "' (type cutoff res amount attack decay sustain release tension envelope)");
    }

    std::string ghost_line(const TrackModel& t) {
        std::string s = "vel " + fmt(t.ghost_vel, 1);
        for (auto& g : t.ghost) s += "  " + lock_name(t, g.target) + " " + fmt(g.offset, 3);
        return s;
    }

    // track <t> ghost [vel <percent> | <param> <offset> | <param> off | clear]
    void cmd_ghost(TrackModel& t, const Args& a, std::ostream& out) {
        if (a.size() == 3) {
            edited_ = false;
            out << t.name << " ghost  " << ghost_line(t) << "\n";
            return;
        }
        if (a[3] == "clear") {
            t.ghost.clear();
            t.ghost_vel = TrackModel{}.ghost_vel;
            out << t.name << " ghost cleared\n";
            return;
        }
        Args words(a.begin() + 3, a.end());
        std::string v = words.size() > 1 ? words.back() : "";
        bool off = v == "off";
        if (off || is_number(v)) words.pop_back();
        else v.clear();
        if (words.size() == 1 && words[0] == "vel") {
            if (v.empty()) throw Error("missing offset for vel (percent points of the velocity, -100..100; default -35)");
            t.ghost_vel = std::clamp((float)value(v, t.ghost_vel), -100.f, 100.f);
            out << t.name << " ghost vel " << fmt(t.ghost_vel, 1) << "\n";
            return;
        }
        words.insert(words.begin(), t.name);
        ModTarget target = parse_target(words);
        std::string name = lock_name(t, target);
        if (off) {
            if (!std::erase_if(t.ghost, [&](auto& g) { return g.target == target; })) throw Error("no ghost lock on " + name);
            out << t.name << " ghost " << name << " removed\n";
            return;
        }
        auto [lo, hi, now] = target_range(target);
        if (v.empty()) throw Error("missing offset for " + name + " (added to the value while a ghost note sounds; range " + fmt(lo) + ".." + fmt(hi) + ")");
        float off_by = std::clamp((float)value(v, 0), lo - hi, hi - lo);
        auto it = std::find_if(t.ghost.begin(), t.ghost.end(), [&](auto& g) { return g.target == target; });
        if (it == t.ghost.end()) it = t.ghost.insert(t.ghost.end(), GhostLock{target, 0});
        it->offset = off_by;
        out << t.name << " ghost " << name << " " << fmt(off_by, 3) << "\n";
    }

    void cmd_track(const Args& args, std::ostream& out) {
        Args a = args;
        const std::string& sub = need(a, 1, "track name or 'add'");
        if (sub == "add") {
            TrackModel t;
            t.steps.resize(model_.patterns.size());
            t.free = a.size() > 2 && a[2] == "free";
            if (t.free) a.erase(a.begin() + 2);
            t.name = need(a, 2, "name");
            check_name(t.name);
            size_t pat = 4;
            if (a.size() > 3 && (a[3] == "synth" || a[3] == "midi")) {
                t.kind = a[3];
                if (t.kind == "synth") t.fx.push_back(new_fx(need(a, 4, "instrument"), true));
                else t.channel = midi_channel(need(a, 4, "channel (1..16)"));
                pat = 5;
            } else {
                t.sample = a.size() > 3 ? sample_path(a[3]) : "";
            }
            for (size_t i = pat; i < a.size(); i++) cur(t).pattern += a[i];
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
        const std::string& prop = need(a, 2, "property (gain pan pitch mute unmute solo unsolo pattern bar step nudge choke attack decay sustain release tension envelope free sample rename)");
        bool was_edited = edited_;
        edited_ = true;
        if ((prop == "gain" || prop == "pan" || prop == "pitch") && a.size() == 3) {  // no value: show it
            edited_ = was_edited;
            out << t.name << " " << prop << " " << (prop == "gain" ? fmt(t.gain_db, 1) + " dB" : prop == "pan" ? fmt(t.pan) : fmt(t.pitch) + " st") << "\n";
        } else if (prop == "gain") t.gain_db = (float)value(need(a, 3, "dB"), t.gain_db), out << t.name << " gain " << fmt(t.gain_db, 1) << " dB\n";
        else if (prop == "pan") t.pan = std::clamp((float)value(need(a, 3, "pan"), t.pan), -1.f, 1.f), out << t.name << " pan " << fmt(t.pan) << "\n";
        else if (prop == "pitch") t.pitch = std::clamp((float)value(need(a, 3, "semitones"), t.pitch), -48.f, 48.f), out << t.name << " pitch " << fmt(t.pitch) << " st\n";
        else if (prop == "mute") t.mute = true, out << t.name << " muted\n";
        else if (prop == "unmute") t.mute = false, out << t.name << " unmuted\n";
        else if (prop == "solo") t.solo = true, out << t.name << " solo\n";
        else if (prop == "unsolo") t.solo = false, out << t.name << " unsolo\n";
        else if (prop == "pattern" && a.size() == 3) {
            edited_ = was_edited;  // only shown
            out << t.name << " pattern " << (cur(t).pattern.empty() ? "(empty)" : cur(t).pattern) << "\n";
        } else if (prop == "pattern") {
            cur(t).pattern.clear();
            for (size_t i = 3; i < a.size(); i++) cur(t).pattern += a[i];
            std::string err;
            auto steps = parse_pattern(cur(t).pattern, err);
            if (!err.empty()) throw Error(err);
            out << t.name << " pattern " << steps.size() << " steps\n";
        } else if (prop == "free") {
            t.free = a.size() < 4 || a[3] == "on";
            out << t.name << (t.free ? " is free" : " follows the loop") << "\n";
        } else if (prop == "bar") {
            if (t.free) throw Error(t.name + " is a free track, it has no bars");
            int n = whole_value(need(a, 3, "bar number"), 0, "bar");
            if (n < 1 || n > model_.bars()) throw Error("bar outside the loop (1.." + std::to_string(model_.bars()) + ")");
            std::string text, err;
            for (size_t i = 4; i < a.size(); i++) text += a[i];
            parse_pattern(text, err);
            if (!err.empty()) throw Error(err);
            auto bar = pattern_steps(text);
            if (bar.empty() || bar.size() > STEPS_PER_BAR) throw Error("a bar has 1..16 steps");
            auto full = unrolled(t);
            for (int i = 0; i < STEPS_PER_BAR; i++) full[(n - 1) * STEPS_PER_BAR + i] = bar[i % bar.size()];
            cur(t).pattern = group_bars(full);
            out << t.name << " bar " << n << " set, pattern " << full.size() << " steps\n";
        } else if (prop == "step") {
            const std::string& pos = need(a, 3, "position (bar.beat.16th or step number)");
            int first = 0, last = 0;
            if (!parse_steps(pos, first, last))
                throw Error("bad position '" + pos + "' (2.3.1, a step number, or a range: 1.2.3-2.1.1, 1.2.3-5, 5-12)");
            std::string range = pos_str(first - 1) + (last > first ? "-" + pos_str(last - 1) : "");
            auto full = unrolled(t);
            if (last > (int)full.size()) throw Error("position outside the pattern (1.." + std::to_string(full.size()) + ")");
            if (a.size() == 4) {  // show
                edited_ = was_edited;
                for (int n = first; n <= last; n++) {
                    out << pos_str(n - 1) << "  " << full[n - 1] << "\n";
                    for (auto& l : cur(t).locks)
                        if (l.step == n - 1) out << "    " << lock_line(t, l) << "\n";
                }
                return;
            }
            std::string err;
            auto step = pattern_steps(a[4]);
            if (a.size() == 5 && step.size() == 1 && (parse_pattern(a[4], err), err.empty())) {  // a pattern step
                for (int n = first; n <= last; n++) full[n - 1] = step[0];
                cur(t).pattern = group_bars(full);
                out << t.name << " step " << range << " = " << step[0] << "\n";
                return;
            }
            auto in_range = [&](const Lock& l) { return l.step >= first - 1 && l.step < last; };
            if (a[4] == "clear") {
                std::erase_if(cur(t).locks, in_range);
                out << t.name << " step " << range << " locks cleared\n";
                return;
            }
            // a lock: <param words> <value>|off [{cond}]
            Args words(a.begin() + 4, a.end());
            std::string cond;
            if (words.back().size() > 1 && words.back().front() == '{' && words.back().back() == '}')
                cond = words.back().substr(1, words.back().size() - 2), words.pop_back();
            std::string v = words.size() > 1 ? words.back() : "";
            bool off = v == "off";
            if (off || is_number(v)) words.pop_back();
            else v.clear();
            words.insert(words.begin(), t.name);
            ModTarget target = parse_target(words);
            if (target.track != t.id) throw Error("a lock can only set a param of " + t.name + " or its effects");
            std::string name = lock_name(t, target);
            if (off) {
                if (!std::erase_if(cur(t).locks, [&](auto& l) { return in_range(l) && l.target == target; }))
                    throw Error("no lock on " + name + " at " + range);
                out << t.name << " step " << range << " " << name << " lock removed\n";
                return;
            }
            std::string info;
            for (auto& [n, i] : all_targets())
                if (n == target_name(model_, target)) info = i;
            if (v.empty()) throw Error("missing value for " + name + " (" + info + ")");
            Cond c;
            if (!cond.empty() && !parse_cond(cond, c)) throw Error("bad condition {" + cond + "} ({4} every 4th time, {20%} chance)");
            auto [lo, hi, now] = target_range(target);
            float val = std::clamp((float)value(v, now), lo, hi);
            cur(t).pattern = group_bars(full);  // the locked steps exist in the pattern
            for (int n = first; n <= last; n++) {
                std::erase_if(cur(t).locks, [&](auto& l) { return l.step == n - 1 && l.target == target; });
                cur(t).locks.push_back({n - 1, target, val, cond});
            }
            std::sort(cur(t).locks.begin(), cur(t).locks.end(), [](auto& x, auto& y) { return x.step < y.step; });
            out << t.name << " step " << range << " " << name << " = " << fmt(val) << (cond.empty() ? "" : " {" + cond + "}") << "\n";
        } else if (prop == "ghost") {
            cmd_ghost(t, a, out);
        } else if (prop == "nudge") {
            cur(t).nudge.clear();
            for (size_t i = 3; i < a.size(); i++) {
                float v = (float)value(a[i], 0);
                if (v < -50 || v > 50) throw Error("nudge out of range (-50..50 % of a 16th): " + a[i]);
                cur(t).nudge.push_back(v);
            }
            out << t.name << " nudge " << (cur(t).nudge.empty() ? "off" : join(cur(t).nudge)) << "\n";
        } else if (prop == "choke") {
            t.choke = whole_value(need(a, 3, "group (0 = off)"), t.choke, "choke");
            if (t.choke < 0 || t.choke > 99) throw Error("choke group out of range (0..99)");
            out << t.name << " choke " << (t.choke ? std::to_string(t.choke) : "off") << "\n";
        } else if (prop == "attack" || prop == "decay" || prop == "sustain" || prop == "release" || prop == "envelope" || prop == "tension") {
            if (t.kind != "sample") throw Error("track " + t.name + ": the envelope is for sample tracks");
            set_envelope(t.env, t.name, a, 2, out);
        } else if (prop == "vcf") {
            if (t.kind != "sample") throw Error("track " + t.name + ": the voice filter is for sample tracks");
            cmd_vcf(t, a, out);
        } else if (prop == "sample" && (a.size() == 3 || a[3] == "list")) {
            edited_ = was_edited;  // only shown
            list_samples(out);
        } else if (prop == "sample") {
            t.sample = sample_path(a[3]);
            set_kind(t, "sample");
            out << t.name << " sample " << t.sample << "\n";
        } else if (prop == "synth") {
            FxModel f = new_fx(need(a, 3, "instrument"), true);
            set_kind(t, "synth");
            if (t.fx.empty() || !plugin(t.fx[0].plugin).desc->note_on) t.fx.insert(t.fx.begin(), f);
            else t.fx[0] = f;
            out << t.name << " is a synth track (" << f.plugin << ")\n";
        } else if (prop == "midi") {
            t.channel = midi_channel(need(a, 3, "channel (1..16)"));
            set_kind(t, "midi");
            out << t.name << " sends MIDI on channel " << t.channel << "\n";
        } else if (prop == "note") {
            int n = parse_note(lower(need(a, 3, "note (c4, eb3, f#2)")));
            if (n < 0) throw Error("bad note '" + a[3] + "' (c4, eb3, f#2: letter, # or b, octave 0..9)");
            t.root = n;
            out << t.name << " root note " << note_name(n) << "\n";
        } else if (prop == "rename") {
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
        const std::string& prop = need(a, 2, "property (shape rate depth phase reset trigger oneshot polarity to unmap)");
        if (prop == "shape") l.shape = need(a, 3, "shape"), check_lfo(l), out << l.name << " shape " << l.shape << "\n";
        else if (prop == "rate") l.rate = need(a, 3, "rate"), check_lfo(l), out << l.name << " rate " << l.rate << "\n";
        else if (prop == "depth") l.depth = std::clamp((float)value(need(a, 3, "0..1"), l.depth), 0.f, 1.f), out << l.name << " depth " << fmt(l.depth) << "\n";
        else if (prop == "phase") l.phase = std::clamp((float)value(need(a, 3, "degrees"), l.phase), 0.f, 360.f), out << l.name << " phase " << fmt(l.phase) << "\n";
        else if (prop == "reset") l.reset = a.size() < 4 || a[3] == "on", out << l.name << " reset " << (l.reset ? "on" : "off") << "\n";
        else if (prop == "oneshot") l.oneshot = a.size() < 4 || a[3] == "on", out << l.name << " oneshot " << (l.oneshot ? "on" : "off") << "\n";
        else if (prop == "polarity") {
            const std::string& p = need(a, 3, "uni or bi");
            if (p != "uni" && p != "bi") throw Error("polarity is uni or bi");
            l.uni = p == "uni";
            out << l.name << " polarity " << p << "\n";
        } else if (prop == "trigger") {
            const std::string& t = need(a, 3, "track or off");
            l.trigger = t == "off" ? 0 : track(t).id;
            out << l.name << " trigger " << (l.trigger ? track(t).name : "off") << "\n";
        }
        else if (prop == "to") {
            // lfo wobble to bass filter cutoff 1500: a number at the end is the amount
            Args words(a.begin() + 3, a.end());
            std::string amount;
            if (words.size() > 1 && is_number(words.back())) {  // only if a whole target stands before it: bass fx 4 is not "bass fx", 4
                Args head(words.begin(), words.end() - 1);
                try {
                    head = canonical_target(head);
                    parse_target_exact(head, "", false);
                    amount = words.back(), words.pop_back();
                } catch (AmbiguousFx&) {
                    throw;
                } catch (Error&) {
                }
            }
            if (words.empty()) throw Error("missing target");
            ModTarget t = parse_target(words);
            if (amount.empty()) {
                std::string name = target_name(model_, t), info;
                for (auto& [n, i] : all_targets())
                    if (n == name) info = i;
                throw Error("missing amount for " + name + " (" + info + "; the target swings +-amount)");
            }
            auto it = std::find_if(l.routes.begin(), l.routes.end(), [&](auto& r) { return r.target == t; });
            if (it == l.routes.end()) it = l.routes.insert(l.routes.end(), Route{t, 0});
            it->amount = (float)value(amount, it->amount);
            out << l.name << " -> " << target_name(model_, t) << " " << fmt(it->amount) << "\n";
        } else if (prop == "unmap") {
            Args words(a.begin() + 3, a.end());
            if (words.empty()) throw Error("missing target or 'all'");
            if (words[0] == "all") l.routes.clear();
            else {
                ModTarget t = parse_target(words);
                if (!std::erase_if(l.routes, [&](auto& r) { return r.target == t; }))
                    throw Error(l.name + " is not routed to " + target_name(model_, t));
            }
            out << l.name << " unmapped " << (words[0] == "all" ? "all" : target_name(model_, parse_target(words))) << "\n";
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
            if (idx < 0 && load_warnings_) {  // a project saved with an older plugin version
                load_warnings_->push_back(f.plugin + ": param '" + k + "' no longer exists, skipped");
                continue;
            }
            if (idx < 0) {
                std::ostringstream ps;
                param_lines(pl, &f, ps);
                throw Error("plugin " + f.plugin + " has no param '" + k + "', params:\n" + ps.str());
            }
            auto& p = pl.desc->params[idx];
            auto cur = f.params.count(k) ? f.params[k] : p.def;
            float want;
            bool note = v.find('/') != std::string::npos, hz = lower(v).ends_with("hz") && std::string(p.unit) == "ms";
            if ((p.flags & TB_PARAM_SYNC) && (note || hz)) {
                if (!rate_value(lower(v), p.unit, model_.bpm, want)) throw Error("bad note value '" + v + "' (1/8, 1/4d, 1/8t, 0.5hz)");
                if (note) f.synced[k] = v;
                else f.synced.erase(k);
            } else {
                if (note) throw Error(k + " takes no note values");
                want = (float)value(v, cur);
                f.synced.erase(k);
            }
            float val = std::clamp(want, p.min, p.max), clamped = val;
            if (p.flags & TB_PARAM_INT) val = std::round(val);
            f.params[k] = val;
            out << "  " << k << " = " << (note ? v + " (" + fmt(val) + " " + p.unit + " at " + fmt(model_.bpm) + " bpm)" : fmt(val) + " " + p.unit)
                << (clamped != want ? " (clamped, range " + fmt(p.min) + ".." + fmt(p.max) + ")" : "") << "\n";
        }
    }

    void cmd_fx(const Args& a, std::ostream& out) {
        const std::string& where = need(a, 1, "track or 'master'");
        auto& c = chain(where);
        if (a.size() == 2) {  // list
            for (size_t i = 0; i < c.size(); i++) out << i + 1 << " " << fx_line(c[i]) << "\n";
            if (c.empty()) out << "no fx on " << where << " (add one: " << (where == "master" ? "" : "track ") << where << " fx add <plugin>, see: plugin list)\n";
            return;
        }
        const std::string& op = a[2];
        bool show = a.size() == 3 && op != "add" && op != "rm" && op != "move" && op != "clear";
        if (show) {  // one fx in detail
            FxModel& f = c[effect(c, op)];
            out << f.plugin << (f.bypass ? " [bypass]" : "") << " - " << plugin(f.plugin).desc->description << "\n";
            param_lines(plugin(f.plugin), &f, out);
            out << "change: " << (where == "master" ? "master " : "track " + where + " ") << op << " <param> <value> ...\n";
            return;
        }
        bool on_fx = op != "add" && op != "rm" && op != "move" && op != "clear";
        if (on_fx && a.size() > 3 && a[3] == "preset") return cmd_preset(c[effect(c, op)], a, out);
        if (a.size() == 4 && a[3] != "bypass" && a[3].find('=') == std::string::npos && op != "add" && op != "rm" && op != "move") {
            FxModel& f = c[effect(c, op)];  // a param without a value: show it
            PluginLib& pl = plugin(f.plugin);
            if (pl.param_index(a[3]) < 0) {
                std::ostringstream ps;
                param_lines(pl, &f, ps);
                throw Error("plugin " + f.plugin + " has no param '" + a[3] + "', params:\n" + ps.str());
            }
            out << where << " " << fx_name(c, effect(c, op)) << " ";
            param_line(pl.desc->params[pl.param_index(a[3])], &f, out);
            return;
        }
        edited_ = true;
        bool inst = has_instrument(where);  // fx 1 of a synth track is its instrument and stays first
        auto keep_instrument = [&](size_t i) {
            if (inst && i == 0) throw Error(c[0].plugin + " is the instrument of " + where + " (change it: track " + where + " synth <instrument>)");
        };
        if (op == "add") {
            FxModel f = new_fx(need(a, 3, "plugin"), false);
            out << "fx " << where << " " << c.size() + 1 << " " << f.plugin << " added\n";
            set_params(f, a, 4, out);
            c.push_back(f);
        } else if (op == "rm") {
            size_t i = effect(c, need(a, 3, "effect"));
            keep_instrument(i);
            out << "fx " << where << " " << c[i].plugin << " removed\n";
            c.erase(c.begin() + i);
        } else if (op == "clear") {
            c.erase(c.begin() + inst, c.end());
            out << "fx " << where << " cleared\n";
        } else if (op == "move") {
            size_t i = effect(c, need(a, 3, "effect"));
            keep_instrument(i);
            size_t to = (size_t)std::clamp(whole_value(need(a, 4, "position"), 0, "position"), 1 + inst, (int)c.size()) - 1;
            FxModel f = c[i];
            c.erase(c.begin() + i);
            c.insert(c.begin() + to, f);
            out << "fx " << where << " " << f.plugin << " moved to " << to + 1 << "\n";
        } else {
            FxModel& f = c[effect(c, op)];
            if (a[3] == "bypass") {
                f.bypass = a.size() < 5 || a[4] == "on";
                out << "fx " << where << " " << f.plugin << " bypass " << (f.bypass ? "on" : "off") << "\n";
            } else {
                out << "fx " << where << " " << f.plugin << "\n";
                set_params(f, a, 3, out);
            }
        }
    }

    // Names of a plugin's presets.
    static std::vector<std::string> presets(const std::string& plugin) {
        std::vector<std::string> r;
        if (fs::is_directory(preset_dir(plugin)))
            for (auto& e : fs::directory_iterator(preset_dir(plugin)))
                if (e.path().extension() == ".pre") r.push_back(e.path().stem());
        std::sort(r.begin(), r.end());
        return r;
    }

    // fx <effect> preset [save <name> | load <preset>]: a preset is the effect's `param=value` list (as in the project file).
    void cmd_preset(FxModel& f, const Args& a, std::ostream& out) {
        if (a.size() == 4) {
            auto all = presets(f.plugin);
            for (auto& n : all) out << n << "\n";
            if (all.empty()) out << "no presets for " << f.plugin << " (save one: fx <effect> preset save <name>)\n";
            return;
        }
        const std::string& op = a[4];
        const std::string& name = need(a, 5, op == "save" ? "name" : "preset");
        if (a.size() > 6) throw Error("preset " + op + " takes one name");
        if (name.find_first_of("/\\") != std::string::npos || name[0] == '.') throw Error("bad preset name '" + name + "'");
        std::string path = preset_dir(f.plugin) + "/" + name + ".pre";
        if (op == "save") {
            fs::create_directories(preset_dir(f.plugin));
            std::ofstream file(path);
            for (auto& [k, v, unit] : ordered(f)) file << k << "=" << (f.synced.count(k) ? f.synced.at(k) : fmt(v, 4)) << "\n";
            if (!file) throw Error("cannot write " + path);
            out << f.plugin << " preset " << name << " saved\n";
        } else if (op == "load") {
            std::ifstream file(path);
            if (!file) throw Error("no preset '" + name + "' for " + f.plugin + " (see: fx <effect> preset)");
            Args words;
            for (std::string w; file >> w;) words.push_back(w);
            FxModel fresh = f;  // params the preset lacks go back to their defaults
            fresh.params.clear();
            fresh.synced.clear();
            set_params(fresh, words, 0, out);
            f = fresh;
            edited_ = true;
            out << f.plugin << " preset " << name << " loaded\n";
        } else throw Error("unknown preset op '" + op + "', use save or load");
    }

    static std::string range(const tb_param_info& p) {
        return fmt(p.min) + ".." + fmt(p.max) + " " + p.unit + ", default " + fmt(p.def);
    }

    // A param on one line; with `f`, its current value first.
    static void param_line(const tb_param_info& p, const FxModel* f, std::ostream& out) {
        out << p.id;
        if (f) {
            auto v = f->params.find(p.id);
            auto n = f->synced.find(p.id);
            out << " = " << (n != f->synced.end() ? n->second + " = " : "") << fmt(v == f->params.end() ? p.def : v->second);
        }
        out << "  (" << p.name << ": " << range(p) << (p.flags & TB_PARAM_INT ? ", whole numbers" : "") << (p.flags & TB_PARAM_SYNC ? ", or a note value: 1/8 1/4d 1/8t" : "") << ")\n";
    }

    static void param_lines(PluginLib& pl, const FxModel* f, std::ostream& out) {
        for (int i = 0; i < pl.desc->num_params; i++) {
            out << "  ";
            param_line(pl.desc->params[i], f, out);
        }
    }

    void cmd_plugin(const Args& a, std::ostream& out) {
        const std::string& op = need(a, 1, "'list', 'info' or 'build'");
        if (op == "list") {
            for (auto& [n, pl] : lib_.plugins)
                out << n << " - " << (pl->desc->note_on ? "(instrument) " : "") << pl->desc->description << "\n";
        } else if (op == "info") {
            PluginLib& pl = plugin(need(a, 2, "plugin"));
            out << pl.name << " - " << pl.desc->description << "\n";
            param_lines(pl, nullptr, out);
        } else if (op == "build") {
            Args names(a.begin() + 2, a.end());
            if (names.empty()) names = plugin_names();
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
        int bars = a.size() > 2 ? whole_value(a[2], 0, "render bars") : model_.loop_bars();
        if (bars < 1) throw Error("bars must be at least 1");
        if (edited_) {  // render what this batch produced
            auto err = rt_->sync(model_);
            if (!err.empty()) throw Error(err);
        }
        Runtime r(lib_, rt_->engine.sr);
        Model m = model_;
        m.playing = true;
        m.jump_seq = 0;  // a fresh engine starts at the loop start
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
        for (auto& [k, v, unit] : ordered(f))
            s += " " + k + "=" + (f.synced.count(k) ? f.synced.at(k) : fmt(v) + (unit.size() <= 3 ? unit : ""));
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
                << ",\"loop_bars\":" << model_.loop_bars() << ",\"steps_per_bar\":" << STEPS_PER_BAR
                << ",\"position\":" << fmt(pos, 3) << ",\"free_step\":" << rt_->engine.free_step.load() << ",\"master\":{\"gain_db\":" << fmt(model_.master_db)
                << ",\"peak_db\":" << db_json(rt_->master_peak()) << ",\"fx\":" << fx_json(model_.master_fx)
                << "},\"view\":\"" << (model_.song_view ? "song" : "pattern") << "\",\"pattern\":" << model_.cur + 1
                << ",\"patterns\":[";
            for (size_t i = 0; i < model_.patterns.size(); i++)
                out << (i ? "," : "") << "{\"name\":" << json_str(model_.patterns[i].name) << ",\"bars\":" << model_.patterns[i].bars << "}";
            out << "],\"song\":[";  // the pattern (1-based) in each bar, 0 = none
            for (size_t b = 0; b < model_.song.size(); b++) out << (b ? "," : "") << model_.song[b] + 1;
            out << "],\"song_loop\":[" << model_.loop_from << "," << model_.loop_to << "],\"song_loop_on\":"
                << (model_.loop_on() ? "true" : "false") << ",\"tracks\":[";
            for (size_t i = 0; i < model_.tracks.size(); i++) {
                auto& t = model_.tracks[i];
                out << (i ? "," : "") << "{\"index\":" << i + 1 << ",\"name\":" << json_str(t.name)
                    << ",\"kind\":" << json_str(t.kind) << ",\"channel\":" << t.channel << ",\"root\":" << json_str(note_name(t.root))
                    << ",\"sample\":" << json_str(t.sample) << ",\"pattern\":" << json_str(cur(t).pattern)
                    << ",\"gain_db\":" << fmt(t.gain_db) << ",\"pan\":" << fmt(t.pan) << ",\"pitch\":" << fmt(t.pitch)
                    << ",\"nudge\":[" << join(cur(t).nudge, ",") << "],\"choke\":" << t.choke << ",\"envelope\":{\"attack\":" << fmt(t.env.attack) << ",\"decay\":" << fmt(t.env.decay)
                    << ",\"sustain\":" << fmt(t.env.sustain) << ",\"release\":" << fmt(t.env.release) << ",\"attack_tension\":" << fmt(t.env.attack_t)
                    << ",\"bypass\":" << (t.env.bypass ? "true" : "false") << ",\"decay_tension\":" << fmt(t.env.decay_t) << ",\"release_tension\":" << fmt(t.env.release_t) << "},\"free\":" << (t.free ? "true" : "false")
                    << ",\"mute\":" << (t.mute ? "true" : "false") << ",\"solo\":" << (t.solo ? "true" : "false")
                    << ",\"peak_db\":" << db_json(rt_->track_peak(t.id)) << ",\"fx\":" << fx_json(t.fx) << ",\"vcf\":{\"type\":" << json_str(t.vcf.type) << ",\"cutoff\":" << fmt(t.vcf.cutoff, 2) << ",\"res\":" << fmt(t.vcf.res, 3)
                    << ",\"amount\":" << fmt(t.vcf.amount, 3) << ",\"envelope\":{\"attack\":" << fmt(t.vcf.env.attack) << ",\"decay\":" << fmt(t.vcf.env.decay)
                    << ",\"sustain\":" << fmt(t.vcf.env.sustain) << ",\"release\":" << fmt(t.vcf.env.release) << ",\"attack_tension\":" << fmt(t.vcf.env.attack_t)
                    << ",\"decay_tension\":" << fmt(t.vcf.env.decay_t) << ",\"release_tension\":" << fmt(t.vcf.env.release_t)
                    << ",\"bypass\":" << (t.vcf.env.bypass ? "true" : "false") << "}}"
                    << ",\"ghost\":{\"vel\":" << fmt(t.ghost_vel, 1) << ",\"locks\":[";
                for (size_t j = 0; j < t.ghost.size(); j++)
                    out << (j ? "," : "") << "{\"param\":" << json_str(lock_name(t, t.ghost[j].target)) << ",\"offset\":" << fmt(t.ghost[j].offset, 3) << "}";
                out << "]},\"locks\":[";
                for (size_t j = 0; j < cur(t).locks.size(); j++)
                    out << (j ? "," : "") << "{\"step\":" << cur(t).locks[j].step + 1 << ",\"param\":" << json_str(lock_name(t, cur(t).locks[j].target))
                        << ",\"value\":" << fmt(cur(t).locks[j].value, 4) << ",\"cond\":" << json_str(cur(t).locks[j].cond) << "}";
                out << "]}";
            }
            out << "],\"lfos\":[";
            for (size_t i = 0; i < model_.lfos.size(); i++) {
                auto& l = model_.lfos[i];
                out << (i ? "," : "") << "{\"name\":" << json_str(l.name) << ",\"shape\":" << json_str(l.shape)
                    << ",\"rate\":" << json_str(l.rate) << ",\"depth\":" << fmt(l.depth) << ",\"phase\":" << fmt(l.phase)
                    << ",\"reset\":" << (l.reset ? "true" : "false") << ",\"trigger\":" << json_str(trigger_name(l))
                    << ",\"oneshot\":" << (l.oneshot ? "true" : "false") << ",\"polarity\":" << (l.uni ? "\"uni\"" : "\"bi\"")
                    << ",\"value\":" << fmt(rt_->lfo_value(l.id), 3)
                    << ",\"routes\":[";
                for (size_t j = 0; j < l.routes.size(); j++)
                    out << (j ? "," : "") << "{\"target\":" << json_str(target_name(model_, l.routes[j].target))
                        << ",\"amount\":" << fmt(l.routes[j].amount, 4) << "}";
                out << "]}";
            }
            out << "],\"autos\":[";
            for (size_t i = 0; i < model_.autos.size(); i++) {
                auto& x = model_.autos[i];
                out << (i ? "," : "") << "{\"target\":" << json_str(target_name(model_, x.target)) << ",\"shape\":\"" << (x.step ? "step" : "linear")
                    << "\",\"points\":[";
                for (size_t j = 0; j < x.points.size(); j++)
                    out << (j ? "," : "") << "{\"bar\":" << fmt(x.points[j].bar, 4) << ",\"value\":" << fmt(x.points[j].value, 4) << "}";
                out << "]}";
            }
            out << "]}\n";
            return;
        }
        out << (model_.playing ? "playing" : "stopped") << "  " << fmt(model_.bpm) << " bpm  loop "
            << model_.loop_bars() << " bar" << (model_.loop_bars() > 1 ? "s" : "") << "  pos " << pos_str(pos)
            << "  engine " << (backend_jack ? "jack" : "offline") << " " << (int)rt_->engine.sr << " Hz  "
            << (model_.song_view ? "song view" : "pattern view") << ", pattern " << model_.cur + 1 << " " << model_.patterns[model_.cur].name << "\n";
        if (!model_.song.empty()) cmd_song({"song"}, out);
        for (auto& x : model_.autos) out << auto_line(x) << "\n";
        out << "master  gain " << fmt(model_.master_db, 1) << " dB  peak " << db_str(rt_->master_peak()) << " dB"
            << (rt_->master_peak() > 1 ? "  CLIP" : "") << "\n";
        for (size_t i = 0; i < model_.master_fx.size(); i++)
            out << "    fx " << i + 1 << " " << fx_line(model_.master_fx[i]) << "\n";
        for (size_t i = 0; i < model_.tracks.size(); i++) {
            auto& t = model_.tracks[i];
            std::string source = t.kind == "synth" ? "synth " + (t.fx.empty() ? "?" : t.fx[0].plugin)
                               : t.kind == "midi" ? "midi ch " + std::to_string(t.channel)
                               : t.sample.empty() ? "(no sample)" : sample_label(t.sample);
            out << i + 1 << " " << t.name << "  " << source << (t.root != 60 ? "  note " + note_name(t.root) : "")
                << "  gain " << fmt(t.gain_db, 1) << " dB  pan " << fmt(t.pan) << "  pitch " << fmt(t.pitch)
                << (t.mute ? "  MUTE" : "") << (t.solo ? "  SOLO" : "") << "  peak " << db_str(rt_->track_peak(t.id))
                << " dB" << (t.choke ? "  choke " + std::to_string(t.choke) : "") << (t.free ? "  FREE" : "") << "\n    pattern "
                << (cur(t).pattern.empty() ? "(empty)" : cur(t).pattern) << (cur(t).nudge.empty() ? "" : "  nudge " + join(cur(t).nudge)) << "\n";
            for (size_t j = 0; j < t.fx.size(); j++) out << "    fx " << j + 1 << " " << fx_line(t.fx[j]) << "\n";
            for (auto& l : cur(t).locks) out << "    step " << pos_str(l.step) << " " << lock_line(t, l) << "\n";
            if (!t.ghost.empty() || t.ghost_vel != TrackModel{}.ghost_vel) out << "    ghost " << ghost_line(t) << "\n";
            if (t.vcf.type != "off") out << "    vcf " << vcf_line(t.vcf) << "\n";
        }
        for (auto& l : model_.lfos) {
            out << "lfo " << l.name << "  " << l.shape << " " << l.rate << "  depth " << fmt(l.depth) << "  phase "
                << fmt(l.phase) << " " << lfo_modes(l) << "  value " << fmt(rt_->lfo_value(l.id)) << "\n";
            for (auto& r : l.routes) out << "    -> " << target_name(model_, r.target) << " " << fmt(r.amount) << "\n";
        }
    }

    std::string serialize() {
        std::ostringstream o;
        // fx 1 of a synth track is its instrument: created by track add, only its params are set
        auto fx = [&](const std::string& where, const std::vector<FxModel>& c, bool instrument = false) {
            for (size_t i = 0; i < c.size(); i++) {
                o << where << (instrument && i == 0 ? " fx 1" : " fx add " + c[i].plugin);
                for (auto& [k, v, unit] : ordered(c[i])) o << " " << k << "=" << (c[i].synced.count(k) ? c[i].synced.at(k) : fmt(v, 4));
                o << "\n";
                if (c[i].bypass) o << where << " fx " << i + 1 << " bypass on\n";
            }
        };
        // a pattern's steps, then its locks (they need the effects, so they come later)
        auto steps = [&](const TrackModel& t, size_t i) {
            if (!t.steps[i].pattern.empty()) o << "track " << t.name << " pattern " << quote(t.steps[i].pattern) << "\n";
            if (!t.steps[i].nudge.empty()) o << "track " << t.name << " nudge " << join(t.steps[i].nudge) << "\n";
        };
        auto locks = [&](const TrackModel& t, size_t i) {
            for (auto& l : t.steps[i].locks)
                o << "track " << t.name << " step " << l.step + 1 << " " << lock_name(t, l.target) << " " << fmt(l.value, 4)
                  << (l.cond.empty() ? "" : " {" + l.cond + "}") << "\n";
        };
        o << "# tty_beats project\ntempo " << fmt(model_.bpm, 3) << "\nloop " << model_.patterns[0].bars << "\nmaster gain "
          << fmt(model_.master_db, 2) << "\n";
        if (model_.patterns[0].name != "p1") o << "pattern rename 1 " << model_.patterns[0].name << "\n";
        fx("master", model_.master_fx);
        for (auto& t : model_.tracks) {
            o << (t.free ? "\ntrack add free " : "\ntrack add ") << t.name << " "
              << (t.kind == "synth" ? "synth " + (t.fx.empty() ? "" : t.fx[0].plugin)
                  : t.kind == "midi" ? "midi " + std::to_string(t.channel) : quote(t.sample)) << "\n";
            if (t.root != 60) o << "track " << t.name << " note " << note_name(t.root) << "\n";
            steps(t, 0);
            if (t.gain_db) o << "track " << t.name << " gain " << fmt(t.gain_db, 2) << "\n";
            if (t.pan) o << "track " << t.name << " pan " << fmt(t.pan, 3) << "\n";
            if (t.pitch) o << "track " << t.name << " pitch " << fmt(t.pitch, 3) << "\n";
            if (t.choke) o << "track " << t.name << " choke " << t.choke << "\n";
            if (t.env.attack) o << "track " << t.name << " attack " << fmt(t.env.attack) << "\n";
            if (t.env.decay) o << "track " << t.name << " decay " << fmt(t.env.decay) << "\n";
            if (t.env.sustain < 1) o << "track " << t.name << " sustain " << fmt(t.env.sustain, 3) << "\n";
            if (t.env.release) o << "track " << t.name << " release " << fmt(t.env.release) << "\n";
            if (t.env.bypass) o << "track " << t.name << " envelope bypass on\n";
            if (t.env.attack_t) o << "track " << t.name << " tension attack " << fmt(t.env.attack_t, 3) << "\n";
            if (t.env.decay_t) o << "track " << t.name << " tension decay " << fmt(t.env.decay_t, 3) << "\n";
            if (t.env.release_t) o << "track " << t.name << " tension release " << fmt(t.env.release_t, 3) << "\n";
            auto& f = t.vcf;
            if (f.type != "off") o << "track " << t.name << " vcf type " << f.type << "\n";
            if (f.cutoff != VoiceFilter{}.cutoff) o << "track " << t.name << " vcf cutoff " << fmt(f.cutoff, 2) << "\n";
            if (f.res != VoiceFilter{}.res) o << "track " << t.name << " vcf res " << fmt(f.res, 3) << "\n";
            if (f.amount) o << "track " << t.name << " vcf amount " << fmt(f.amount, 3) << "\n";
            if (f.env.attack) o << "track " << t.name << " vcf attack " << fmt(f.env.attack) << "\n";
            if (f.env.decay) o << "track " << t.name << " vcf decay " << fmt(f.env.decay) << "\n";
            if (f.env.sustain < 1) o << "track " << t.name << " vcf sustain " << fmt(f.env.sustain, 3) << "\n";
            if (f.env.release) o << "track " << t.name << " vcf release " << fmt(f.env.release) << "\n";
            if (f.env.bypass) o << "track " << t.name << " vcf envelope bypass on\n";
            if (f.env.attack_t) o << "track " << t.name << " vcf tension attack " << fmt(f.env.attack_t, 3) << "\n";
            if (f.env.decay_t) o << "track " << t.name << " vcf tension decay " << fmt(f.env.decay_t, 3) << "\n";
            if (f.env.release_t) o << "track " << t.name << " vcf tension release " << fmt(f.env.release_t, 3) << "\n";
            if (t.mute) o << "track " << t.name << " mute\n";
            if (t.solo) o << "track " << t.name << " solo\n";
            fx("track " + t.name, t.fx, t.kind == "synth");
            if (t.ghost_vel != TrackModel{}.ghost_vel) o << "track " << t.name << " ghost vel " << fmt(t.ghost_vel, 1) << "\n";
            for (auto& g : t.ghost) o << "track " << t.name << " ghost " << lock_name(t, g.target) << " " << fmt(g.offset, 4) << "\n";
            locks(t, 0);
        }
        for (size_t i = 1; i < model_.patterns.size(); i++) {
            o << "\npattern add " << model_.patterns[i].name << "\nloop " << model_.patterns[i].bars << "\n";
            for (auto& t : model_.tracks) steps(t, i), locks(t, i);
        }
        if (model_.patterns.size() > 1) o << "switch " << model_.patterns[model_.cur].name << "\n";
        for (size_t b = 0; b < model_.song.size();) {
            size_t e = b;
            while (e + 1 < model_.song.size() && model_.song[e + 1] == model_.song[b]) e++;
            if (model_.song[b] >= 0) o << "song set " << model_.patterns[model_.song[b]].name << " " << b + 1 << " " << e + 1 << "\n";
            b = e + 1;
        }
        if (model_.loop_from != 1 || model_.loop_to != 4) o << "loop " << model_.loop_from << " " << model_.loop_to << "\n";
        for (auto& l : model_.lfos) {
            o << "\nlfo add " << l.name << " " << l.shape << " " << l.rate << "\n";
            if (l.depth != 1) o << "lfo " << l.name << " depth " << fmt(l.depth, 4) << "\n";
            if (l.phase) o << "lfo " << l.name << " phase " << fmt(l.phase, 2) << "\n";
            if (l.reset) o << "lfo " << l.name << " reset on\n";
            if (l.trigger) o << "lfo " << l.name << " trigger " << trigger_name(l) << "\n";
            if (l.oneshot) o << "lfo " << l.name << " oneshot on\n";
            if (l.uni) o << "lfo " << l.name << " polarity uni\n";
        }
        for (auto& l : model_.lfos)  // after all LFOs exist, routes may point at any of them
            for (auto& r : l.routes)
                o << "lfo " << l.name << " to " << target_name(model_, r.target) << " " << fmt(r.amount, 4) << "\n";
        for (auto& x : model_.autos) {
            std::string name = target_name(model_, x.target);
            o << "\nauto " << name << " add\n";
            if (x.step) o << "auto " << name << " shape step\n";
            for (auto& p : x.points) o << "auto " << name << " set " << fmt(p.bar, 4) << " " << fmt(p.value, 4) << "\n";
        }
        return o.str();
    }

    Library lib_;
    std::unique_ptr<Runtime> rt_;
    Model model_;
    std::vector<Model> undo_, redo_;
    std::string project_, cwd_;
    bool edited_ = false, transport_ = false;
    bool changed_ = false;  // undo or redo ran in this request
    bool clean_ = false;    // the request saved or loaded the project
    bool dirty_ = false;    // the state differs from the last save or load
    int macro_depth_ = 0;
    std::vector<std::string>* load_warnings_ = nullptr;  // set while a project loads
    bool param_gone_ = false;                            // the last target named a plugin param that does not exist

public:
    bool backend_jack = false;

    // When tbd ends, work that was not saved goes to projects/last_unsaved.tb, so a quit never loses it.
    // Returns the file, "" if there was nothing to save.
    std::string save_unsaved() {
        if (!dirty_) return "";
        std::string p = g_root + "/projects/last_unsaved.tb";
        std::ofstream f(p);
        if (!f) return "";
        f << serialize();
        return f ? p : "";
    }

    // Everything a controller should know before its first command (tbd --context): the help with the
    // macros, every plugin with its params, the samples and the projects. Markdown.
    std::string context() {
        std::string reply, out = "## Commands\n\n```\n";
        auto run = [&](const Args& a) {
            request(g_root, a, reply);
            return reply;
        };
        out += run({"help"}) + "```\n\n## Plugins\n\n```\n";
        for (auto& [name, pl] : lib_.plugins) out += run({"plugin", "info", name}) + "\n";
        out += "```\n\n## Samples (below samples/; the extension may be left out where the name is unique)\n\n";
        for (auto& [label, info] : choices("sample")) out += label + "\n";
        out += "\n## Projects (`load <name>`)\n\n";
        if (fs::is_directory(g_root + "/projects")) {
            std::vector<std::string> names;
            for (auto& e : fs::directory_iterator(g_root + "/projects")) names.push_back(e.path().stem().string());
            std::sort(names.begin(), names.end());
            for (auto& n : names) out += n + "\n";
        }
        return out;
    }

    // What the TUI's popup menus offer: samples, instruments or effects, with a description.
    // Alt+Up/Down on a value in a menu: the next value as text, "" if it stays. `what`: "fx <owner> <position> <param>"
    // or "lock <track number> <param words>" (then `now` is the lock's value, or NaN for the param's own),
    // or "ghost <track number> <param words>|vel" (`now`: the offset).
    // Params with a wide positive range (a cutoff) move by ratio, the others by 1/50 of the range. Shift snaps to round
    // values, Ctrl+Alt moves finely.
    std::string step_value(const std::string& what, double now, int dir, int grain) {
        try {
            std::istringstream in(what);
            std::string kind;
            in >> kind;
            float lo, hi, cur;
            bool whole = false;
            if (kind == "fx") {
                std::string owner, pos, param;
                in >> owner >> pos >> param;
                FxModel& f = chain(owner)[effect(chain(owner), pos)];
                PluginLib& pl = plugin(f.plugin);
                int i = pl.param_index(param);
                if (i < 0 || f.synced.count(param)) return "";
                auto& p = pl.desc->params[i];
                whole = p.flags & TB_PARAM_INT;
                lo = p.min, hi = p.max, cur = f.params.count(param) ? f.params.at(param) : p.def;
            } else if (kind == "auto") {  // the rest is the target's name: "auto bass filter cutoff"
                Args words;
                for (std::string w; in >> w;) words.push_back(w);
                ModTarget t = parse_target(words, true);
                std::tie(lo, hi, cur) = target_range(t);
                whole = t.param == "mute" || t.param == "solo";  // (an automation of a track: no fx)
                if (!std::isnan(now)) cur = (float)now;
            } else {
                size_t n;
                in >> n;
                if (n < 1 || n > model_.tracks.size()) return "";
                Args words{model_.tracks[n - 1].name};
                for (std::string w; in >> w;) words.push_back(w);
                if (kind == "ghost" && words.size() == 2 && words[1] == "vel") lo = -100, hi = 100, cur = 0;
                else {
                    std::tie(lo, hi, cur) = target_range(parse_target(words));
                    if (kind == "ghost") lo = lo - hi, hi = -lo, cur = 0;  // an offset: as far as the param's range is wide
                }
                if (!std::isnan(now)) cur = (float)now;
            }
            double v;
            if (whole) v = cur + dir * (grain > 0 ? std::max(1.0, std::round((hi - lo) / 10.0)) : 1);  // one voice, one bit; Shift: a tenth of the range
            else if (lo > 0 && hi / lo >= 100) v = grain > 0 ? snap_ratio(cur, dir) : cur * std::pow(2.0, dir / (grain < 0 ? 48.0 : 12.0));
            else if (grain > 0) {  // a round grid of about a tenth of the range: 1, 2 or 5 times a power of ten
                double g = (hi - lo) / 10, e = std::pow(10, std::floor(std::log10(g))), m = g / e;
                v = snap_step(cur, e * (m < 1.5 ? 1 : m < 3.5 ? 2 : m < 7.5 ? 5 : 10), dir);
            } else v = cur + dir * (hi - lo) / (grain < 0 ? 500 : 50);
            v = std::clamp(v, (double)lo, (double)hi);
            return v == cur ? "" : fmt(v, hi - lo < 10 ? 3 : 2);
        } catch (Error&) {
            return "";
        }
    }

    // An effect's grid view in the TUI: the heading and a cell per param (value as the menus show it, but a unit only if it is
    // short; `info`: the full name with description and range). No cells if no param has a group.
    Tui::Grid fx_grid(const std::string& owner, const std::string& pos) {
        Tui::Grid r;
        try {
            FxModel& f = chain(owner)[effect(chain(owner), pos)];
            PluginLib& pl = plugin(f.plugin);
            bool any = false;
            for (int i = 0; i < pl.desc->num_params; i++) {
                auto& p = pl.desc->params[i];
                auto v = f.params.find(p.id);
                auto n = f.synced.find(p.id);
                any |= p.group != nullptr;
                float now = v == f.params.end() ? p.def : v->second;
                std::string unit = std::strlen(p.unit) <= 3 ? p.unit : "";  // (longer ones are hints or words like voices)
                std::string value = n != f.synced.end() ? n->second : with_unit(fmt(now), std::strchr(p.unit, '=') ? "" : unit);
                std::istringstream hint(p.unit);  // "0=off 1=on 2=select": show the word
                for (std::string w; hint >> w;)
                    if (size_t eq = w.find('='); eq != std::string::npos && std::atof(w.c_str()) == std::round(now)) value = w.substr(eq + 1);
                r.cells.push_back({p.id, p.group ? p.group : "", value, std::string(p.id) + ": " + p.name + " (" + range(p) + ")"});
            }
            if (any && pl.desc->title) r.title = pl.desc->title;
            if (any && pl.desc->group_active) {
                std::vector<float> values;
                for (int i = 0; i < pl.desc->num_params; i++) {
                    auto v = f.params.find(pl.desc->params[i].id);
                    values.push_back(v == f.params.end() ? pl.desc->params[i].def : v->second);
                }
                for (auto& c : r.cells)
                    if (!r.active.count(c.group) && pl.desc->group_active(values.data(), c.group.c_str())) r.active.insert(c.group);
            }
            if (!any) r.cells.clear();
        } catch (Error&) {
            r.cells.clear();
        }
        return r;
    }

    // The range of an automation's target, by its name ("bass filter cutoff"): lowest and highest value.
    std::pair<double, double> auto_range(const std::string& target) {
        try {
            std::istringstream in(target);
            Args words;
            for (std::string w; in >> w;) words.push_back(w);
            auto [lo, hi, now] = target_range(parse_target(words, true));
            return {lo, hi};
        } catch (Error&) {
            return {0, 1};
        }
    }

    // The unit of the value step_value() works on ("" if none), same `what`.
    std::string unit_for(const std::string& what) {
        try {
            std::istringstream in(what);
            std::string kind;
            in >> kind;
            if (kind == "fx") {
                std::string owner, pos, param;
                in >> owner >> pos >> param;
                FxModel& f = chain(owner)[effect(chain(owner), pos)];
                PluginLib& pl = plugin(f.plugin);
                int i = pl.param_index(param);
                return i < 0 ? "" : pl.desc->params[i].unit;
            }
            if (kind == "auto") {
                Args words;
                for (std::string w; in >> w;) words.push_back(w);
                return unit_of(parse_target(words, true));
            }
            size_t n;
            in >> n;
            if (n < 1 || n > model_.tracks.size()) return "";
            Args words{model_.tracks[n - 1].name};
            for (std::string w; in >> w;) words.push_back(w);
            if (kind == "ghost" && words.size() == 2 && words[1] == "vel") return "%";
            return unit_of(parse_target(words));
        } catch (Error&) {
            return "";
        }
    }

    // The default of the value step_value() works on, as text ("" if there is none), same `what`.
    std::string default_for(const std::string& what) {
        try {
            std::istringstream in(what);
            std::string kind;
            in >> kind;
            if (kind == "fx") {
                std::string owner, pos, param;
                in >> owner >> pos >> param;
                FxModel& f = chain(owner)[effect(chain(owner), pos)];
                PluginLib& pl = plugin(f.plugin);
                int i = pl.param_index(param);
                return i < 0 ? "" : fmt(pl.desc->params[i].def);
            }
            size_t n;
            in >> n;
            if (n < 1 || n > model_.tracks.size()) return "";
            Args words{model_.tracks[n - 1].name};
            for (std::string w; in >> w;) words.push_back(w);
            if (kind == "ghost") return "0";
            ModTarget t = parse_target(words);
            if (t.fx) {
                for (auto& f : t.track ? model_.tracks[n - 1].fx : model_.master_fx)
                    if (f.id == t.fx) {
                        auto& pl = plugin(f.plugin);
                        return fmt(pl.desc->params[pl.param_index(t.param)].def);
                    }
                return "";
            }
            const std::string& p = t.param;
            TrackModel d;
            if (p == "gain") return fmt(d.gain_db);
            if (p == "pan") return fmt(d.pan);
            if (p == "pitch") return fmt(d.pitch);
            Envelope e;
            VoiceFilter v;
            if (p == "attack") return fmt(e.attack);
            if (p == "decay") return fmt(e.decay);
            if (p == "sustain") return fmt(e.sustain);
            if (p == "release") return fmt(e.release);
            if (p == "vcf cutoff") return fmt(v.cutoff);
            if (p == "vcf res") return fmt(v.res);
            if (p == "vcf amount") return fmt(v.amount);
            if (p == "vcf attack") return fmt(v.env.attack);
            if (p == "vcf decay") return fmt(v.env.decay);
            if (p == "vcf sustain") return fmt(v.env.sustain);
            if (p == "vcf release") return fmt(v.env.release);
            if (p == "vcf type") return fmt(vcf_type_index(v.type));
            return "";
        } catch (Error&) {
            return "";
        }
    }

    Items choices(const std::string& kind) {
        Items r;
        if (kind == "automation") {  // what `auto <target> add` can still take: not the LFOs' params, not what has one already
            for (auto& [name, info] : all_targets(true)) {
                bool lfo = std::any_of(model_.lfos.begin(), model_.lfos.end(), [&](auto& l) { return name.starts_with(l.name + " "); });
                bool has = std::any_of(model_.autos.begin(), model_.autos.end(), [&](auto& x) { return target_name(model_, x.target) == name; });
                if (!lfo && !has) r.emplace_back(name, info);
            }
            return r;
        }
        if (kind == "sample") {  // names without the extension where that is unambiguous
            auto files = sample_files();
            for (auto& f : files) r.emplace_back(sample_label(f, files), "");
            return r;
        }
        if (kind.starts_with("lock ")) {  // what `track <t> step <pos> <param>` can set, named as there
            size_t n = std::strtoul(kind.c_str() + 5, nullptr, 10);
            if (n < 1 || n > model_.tracks.size()) return r;
            const std::string& name = model_.tracks[n - 1].name;
            for (auto& [target, info] : all_targets())
                if (target.starts_with(name + " ")) r.emplace_back(target.substr(name.size() + 1), info);
            return r;
        }
        if (kind.starts_with("preset ")) {  // "preset <track number|master> <position>": the presets of that effect's plugin
            std::istringstream in(kind.substr(7));
            std::string owner, pos;
            in >> owner >> pos;
            try {
                for (auto& n : presets(chain(owner)[effect(chain(owner), pos)].plugin)) r.emplace_back(n, "");
            } catch (Error&) {
            }
            return r;
        }
        if (kind.starts_with("fx ")) {  // "fx <track number|master> <position>": the effect's params with value and range
            std::istringstream in(kind.substr(3));
            std::string owner, pos;
            in >> owner >> pos;
            try {
                FxModel& f = chain(owner)[effect(chain(owner), pos)];
                PluginLib& pl = plugin(f.plugin);
                for (int i = 0; i < pl.desc->num_params; i++) {
                    auto& p = pl.desc->params[i];
                    auto v = f.params.find(p.id);
                    auto n = f.synced.find(p.id);
                    r.emplace_back(p.id, "= " + (n != f.synced.end() ? n->second : with_unit(fmt(v == f.params.end() ? p.def : v->second), p.unit)) + "  (" + p.name + ": " + range(p) + ")");
                }
            } catch (Error&) {
            }
            return r;
        }
        for (auto& [n, pl] : lib_.plugins)
            if ((pl->desc->note_on != nullptr) == (kind == "instrument")) r.emplace_back(n, pl->desc->description);
        return r;
    }
};

// ---------------------------------------------------------------- audio backends

static jack_port_t* g_ports[2];
static jack_port_t* g_midi;

static int jack_process(jack_nframes_t n, void* arg) {
    static MidiOut midi;
    midi.count = 0;
    auto* e = static_cast<Engine*>(arg);
    e->process((float*)jack_port_get_buffer(g_ports[0], n), (float*)jack_port_get_buffer(g_ports[1], n), (int)n, &midi);
    void* buf = jack_port_get_buffer(g_midi, n);
    jack_midi_clear_buffer(buf);
    for (int i = 0; i < midi.count; i++) jack_midi_event_write(buf, midi.events[i].frame, midi.events[i].data, 3);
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
        else if (a == "--context") {
            Daemon d(48000);
            std::cout << d.context();
            return 0;
        } else if (a == "-h" || a == "--help") {
            std::cout << "usage: tbd [--offline] [project.tb]\n       tbd --context    print the help, plugins, samples and projects as markdown\n";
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
        g_midi = jack_port_register(jc, "midi_out", JACK_DEFAULT_MIDI_TYPE, JackPortIsOutput, 0);
        jack_set_process_callback(jc, jack_process, &d.engine());
        jack_activate(jc);
        if (const char** phys = jack_get_ports(jc, nullptr, JACK_DEFAULT_AUDIO_TYPE, JackPortIsPhysical | JackPortIsInput)) {
            for (int i = 0; i < 2 && phys[i]; i++) jack_connect(jc, jack_port_name(g_ports[i]), phys[i]);
            jack_free(phys);
        }
        // MIDI out goes to the first hardware MIDI input (e.g. the sound card's MIDI out jack)
        const char** phys = jack_get_ports(jc, nullptr, JACK_DEFAULT_MIDI_TYPE, JackPortIsPhysical | JackPortIsInput);
        if (phys && phys[0] && jack_connect(jc, jack_port_name(g_midi), phys[0]) == 0) notes += std::string("midi out -> ") + phys[0] + "\n";
        else notes += "midi out: no hardware MIDI port found, connect tty_beats:midi_out yourself (qpwgraph)\n";
        if (phys) jack_free(phys);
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
            tui->choices = [&d](const std::string& kind) { return d.choices(kind); };
            tui->default_for = [&d](const std::string& what) { return d.default_for(what); };
            tui->unit_for = [&d](const std::string& what) { return d.unit_for(what); };
            tui->auto_range = [&d](const std::string& target) { return d.auto_range(target); };
            tui->fx_grid = [&d](const std::string& owner, const std::string& pos) { return d.fx_grid(owner, pos); };
            tui->step_value = [&d](const std::string& what, double now, int dir, int grain) { return d.step_value(what, now, dir, grain); };
            tui->log(notes, ok ? Tui::INFO : Tui::ERROR);
        } else {
            std::cerr << notes;
        }
        run_loop(d, lfd, tui.get());
    }
    if (auto saved = d.save_unsaved(); !saved.empty()) std::cerr << "tbd: unsaved changes saved to " << fs::path(saved).lexically_relative(g_root).string() << " (load last_unsaved)\n";

    if (jc) {
        std::string reply;
        d.request(fs::current_path(), {"pause"}, reply);  // the next cycles end all notes (no hanging MIDI notes)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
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
