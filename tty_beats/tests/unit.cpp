// Unit tests for the engine's parsers and its MIDI output (which needs no JACK to test).
// The rest of tty_beats is tested through the daemon, see tests/test_*.py.
#include "../src/engine.h"
#include "../src/util.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <string>
#include <vector>

// Counts allocations and frees while g_count is set: the audio thread must not make any.
static std::atomic<long> g_allocs{0};
static std::atomic<bool> g_count{false};

void* operator new(size_t n) {
    if (g_count) g_allocs++;
    if (void* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept {
    if (g_count && p) g_allocs++;
    std::free(p);
}
void operator delete(void* p, size_t) noexcept { operator delete(p); }

static int g_checks = 0, g_failed = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        g_checks++;                                                              \
        if (!(cond)) {                                                           \
            g_failed++;                                                          \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);               \
        }                                                                        \
    } while (0)

#define CHECK_NEAR(a, b, eps) CHECK(std::fabs((double)(a) - (double)(b)) <= (eps))

using Steps = std::vector<std::string>;

// ---------------------------------------------------------------- pattern text

static void test_pattern_steps() {
    CHECK(pattern_steps("x.x.") == (Steps{"x", ".", "x", "."}));
    CHECK(pattern_steps("x... | x...  X") == (Steps{"x", ".", ".", ".", "x", ".", ".", ".", "X"}));  // spaces and | are layout
    CHECK(pattern_steps("").empty());
    // modifiers belong to the step before them
    CHECK(pattern_steps("x[4].") == (Steps{"x[4]", "."}));
    CHECK(pattern_steps("x{25%}[8]{4}x") == (Steps{"x{25%}[8]{4}", "x"}));
    CHECK(pattern_steps("x~-20.") == (Steps{"x~-20", "."}));
    CHECK(pattern_steps("x~30x") == (Steps{"x~30", "x"}));
    CHECK(pattern_steps("x:c3,eb3.") == (Steps{"x:c3,eb3", "."}));
    CHECK(pattern_steps("x:c3(2).") == (Steps{"x:c3(2)", "."}));
    CHECK(pattern_steps("x:f#2,bb3x") == (Steps{"x:f#2,bb3", "x"}));
    CHECK(pattern_steps("x:c3~-10{50%}[8]{4}(50%)") == (Steps{"x:c3~-10{50%}[8]{4}(50%)"}));
}

static std::vector<Step> parse(const std::string& p, std::string& err) {
    err.clear();
    return parse_pattern(p, err);
}

// A pattern that must be rejected / accepted.
#define BAD(p) do { std::string e_; parse(p, e_); CHECK(!e_.empty()); } while (0)
#define GOOD(p) do { std::string e_; parse(p, e_); CHECK(e_.empty()); } while (0)

static void test_parse_pattern() {
    std::string err;
    // velocities: . rest, x hit, X accent, o ghost (a hit, flagged), _ silent step (no velocity, but not a rest), 1-9
    auto v = parse(".-_xXo159", err);
    CHECK(err.empty() && v.size() == 9);
    CHECK(v[0].vel == 0 && v[1].vel == 0 && v[2].vel == 0);
    CHECK(v[3].vel < 1.f && v[4].vel == 1.f && v[3].vel > 0);  // accent > hit
    CHECK(v[5].ghost && v[5].vel == v[3].vel && !v[5].silent && !v[3].ghost);
    CHECK(v[2].silent && !v[2].ghost && !v[0].silent && !v[1].silent && !v[3].silent);
    CHECK_NEAR(v[6].vel, 1 / 9.0, 1e-6);
    CHECK_NEAR(v[8].vel, 1.0, 1e-6);
    CHECK(v[3].repeats == 1 && v[3].notes.empty() && v[3].len == 0 && v[3].len_ms == 0 && v[3].nudge == 0);

    parse("x.z.", err);
    CHECK(err.find("bad pattern char 'z'") != std::string::npos);
    parse("0", err);  // 0 is not a velocity
    CHECK(!err.empty());
    CHECK(parse("", err).empty() && err.empty());

    // repeats: x[n] hits n times within the step
    v = parse("x[4]x[128]x[1]", err);
    CHECK(err.empty() && v[0].repeats == 4 && v[1].repeats == 128 && v[2].repeats == 1);
    BAD("x[0]");
    BAD("x[129]");
    BAD("x[4][4]");
    BAD("x[4");
    BAD("x[a]");

    // conditions: {4} every 4th time, {25%} chance; after [n] they belong to the repeat
    v = parse("x{4}x{25%}x{100%}", err);
    CHECK(err.empty() && v[0].cond.every == 4 && v[0].cond.prob == 1.f);
    CHECK_NEAR(v[1].cond.prob, 0.25, 1e-6);
    CHECK(v[1].cond.every == 1 && v[2].cond.prob == 1.f);
    v = parse("x[8]{4}", err);
    CHECK(err.empty() && v[0].repeat_cond.every == 4 && v[0].cond.every == 1);
    v = parse("x{50%}[8]{4}", err);
    CHECK(err.empty() && v[0].cond.prob == 0.5f && v[0].repeat_cond.every == 4 && v[0].cond.every == 1);
    for (const char* bad : {"x{0}", "x{0%}", "x{101%}", "x{2.5}", "x{-1}", "x{abc}", "x{4}{4}", "x{4"}) {
        parse(bad, err);
        if (err.empty()) printf("accepted: %s\n", bad);
        CHECK(!err.empty());
    }

    // notes
    v = parse("x:c3x:c3,eb3,g3X:f#2", err);
    CHECK(err.empty() && v[0].notes == std::vector<int>{48});
    CHECK((v[1].notes == std::vector<int>{48, 51, 55}));
    CHECK(v[2].notes == std::vector<int>{42});
    BAD("x:h3");
    BAD("x:");
    BAD("x:c3,");
    BAD("x:c3,,e3");
    v = parse("x:c0,c1,c2,c3,c4,c5,c6,c7,c8,c9,c0,c1,c2,c3,c4,c5", err);  // 16 notes at most
    CHECK(err.empty() && v[0].notes.size() == 16);
    BAD("x:c0,c1,c2,c3,c4,c5,c6,c7,c8,c9,c0,c1,c2,c3,c4,c5,c6");

    // nudge in % of a 16th (-50..50), stored as a fraction of a step
    v = parse("x~30x~-10x~50x~-50", err);
    CHECK(err.empty());
    CHECK_NEAR(v[0].nudge, 0.30, 1e-6);
    CHECK_NEAR(v[1].nudge, -0.10, 1e-6);
    CHECK_NEAR(v[2].nudge, 0.50, 1e-6);
    CHECK_NEAR(v[3].nudge, -0.50, 1e-6);
    BAD("x~51");
    BAD("x~-51");
    BAD("x~");
    BAD("x~3~4");

    // note length: steps, fraction of a step in %, milliseconds
    v = parse("x:c3(2)x:c3(0.5)x:c3(50%)x:c3(120ms)", err);
    CHECK(err.empty());
    CHECK(v[0].len == 2 && v[1].len == 0.5f && v[2].len == 0.5f);
    CHECK(v[3].len_ms == 120 && v[3].len == 0);
    for (const char* bad : {"x(0)", "x(-1)", "x(2s)", "x(", "x(2)(3)", "x()"}) {
        parse(bad, err);
        if (err.empty()) printf("accepted: %s\n", bad);
        CHECK(!err.empty());
    }

    // everything together (the example from `help`)
    v = parse("x:c3~-10{50%}[8]{4}(50%)", err);
    CHECK(err.empty() && v.size() == 1);
    CHECK(v[0].notes == std::vector<int>{48} && v[0].repeats == 8);
    CHECK_NEAR(v[0].nudge, -0.1, 1e-6);
    CHECK(v[0].cond.prob == 0.5f && v[0].repeat_cond.every == 4 && v[0].len == 0.5f);

    // length limit
    GOOD(std::string(1024, 'x'));
    BAD(std::string(1025, 'x'));
}

// ---------------------------------------------------------------- notes, conditions, rates, shapes

static void test_notes() {
    CHECK(parse_note("c4") == 60 && parse_note("a4") == 69 && parse_note("c0") == 12);
    CHECK(parse_note("eb3") == 51 && parse_note("f#2") == 42 && parse_note("c#4") == 61);
    CHECK(parse_note("b3") == 59 && parse_note("g9") == 127);
    CHECK(parse_note("g#9") == -1);  // 128
    for (const char* bad : {"", "c", "4", "h4", "c10", "cc4", "c4x", "#4", "4c", "c-1"}) {
        if (parse_note(bad) != -1) printf("accepted note: %s\n", bad);
        CHECK(parse_note(bad) == -1);
    }
    CHECK(note_name(60) == "c4" && note_name(61) == "c#4" && note_name(127) == "g9" && note_name(12) == "c0");
    for (int n = 12; n <= 127; n++) CHECK(parse_note(note_name(n)) == n);  // what status prints can be typed back
}

static void test_cond() {
    Cond c;
    CHECK(parse_cond("4", c) && c.every == 4);
    c = {};
    CHECK(parse_cond("25%", c) && std::fabs(c.prob - 0.25f) < 1e-6 && c.every == 1);
    c = {};
    CHECK(parse_cond("100%", c) && c.prob == 1.f);
    CHECK(parse_cond("1", c));
    Cond d;
    for (const char* bad : {"", "0", "-2", "2.5", "0%", "101%", "abc", "%", "4x"}) {
        if (parse_cond(bad, d)) printf("accepted cond: %s\n", bad);
        CHECK(!parse_cond(bad, d));
    }
}

static void test_rate() {
    bool sync;
    double v;
    // synced: the value is beats per cycle ("1" = one bar = 4 beats)
    CHECK(parse_rate("1/4", sync, v) && sync && v == 1);
    CHECK(parse_rate("1/8", sync, v) && sync && v == 0.5);
    CHECK(parse_rate("1/16", sync, v) && sync && v == 0.25);
    CHECK(parse_rate("1/2", sync, v) && v == 2);
    CHECK(parse_rate("1", sync, v) && sync && v == 4);
    CHECK(parse_rate("2", sync, v) && v == 8);
    CHECK(parse_rate("1/8t", sync, v) && sync && std::fabs(v - 1.0 / 3) < 1e-9);
    CHECK(parse_rate("1/4d", sync, v) && sync && v == 1.5);
    CHECK(parse_rate("3/8", sync, v) && v == 1.5);
    CHECK(parse_rate("64", sync, v) && v == 256);
    // free: Hz
    CHECK(parse_rate("0.3hz", sync, v) && !sync && v == 0.3);
    CHECK(parse_rate("100hz", sync, v) && !sync);
    CHECK(parse_rate("2Hz", sync, v) && !sync && v == 2);
    for (const char* bad : {"", "abc", "0", "0hz", "101hz", "hz", "1/0", "1/8x", "-1/4", "65", "1/128", "1/8dt", "/4"}) {
        if (parse_rate(bad, sync, v)) printf("accepted rate: %s\n", bad);
        CHECK(!parse_rate(bad, sync, v));
    }
}

static void test_rate_value() {
    float x;
    // at 120 bpm a quarter note is 500 ms = 2 Hz
    CHECK(rate_value("1/4", "ms", 120, x) && std::fabs(x - 500) < 1e-3);
    CHECK(rate_value("1/8", "ms", 120, x) && std::fabs(x - 250) < 1e-3);
    CHECK(rate_value("1/4d", "ms", 120, x) && std::fabs(x - 750) < 1e-3);
    CHECK(rate_value("1/8t", "ms", 120, x) && std::fabs(x - 500.0 / 3) < 1e-2);
    CHECK(rate_value("1/4", "Hz", 120, x) && std::fabs(x - 2) < 1e-4);
    CHECK(rate_value("1/8", "ms", 60, x) && std::fabs(x - 500) < 1e-3);  // follows the tempo
    CHECK(rate_value("0.5hz", "ms", 120, x) && std::fabs(x - 2000) < 1e-3);  // a free rate converts either way
    CHECK(rate_value("4hz", "Hz", 99, x) && x == 4);
    CHECK(!rate_value("junk", "ms", 120, x));
}

static void test_shape() {
    CHECK(parse_shape("sine") == SINE && parse_shape("tri") == TRI && parse_shape("saw") == SAW);
    CHECK(parse_shape("sawdown") == SAWDOWN && parse_shape("square") == SQUARE && parse_shape("random") == RANDOM);
    CHECK(parse_shape("") == -1 && parse_shape("Sine") == -1 && parse_shape("noise") == -1);
}

// ---------------------------------------------------------------- MIDI output

struct Ev {
    long frame;
    int status, note, vel;
    bool operator==(const Ev&) const = default;
};

// Plays `m` for `steps` 16ths at 120 bpm (6000 frames each) and collects the MIDI events.
static std::vector<Ev> play_midi(Model m, int steps, Library& lib, int block = 250) {
    Runtime rt(lib, 48000);
    std::vector<Ev> out;
    std::string err = rt.sync(m);
    CHECK(err.empty());
    std::vector<float> L(block), R(block);
    long total = steps * 6000L, done = 0;
    while (done < total) {
        MidiOut mo;
        rt.engine.process(L.data(), R.data(), block, &mo);
        for (int i = 0; i < mo.count; i++) out.push_back({done + mo.events[i].frame, mo.events[i].data[0], mo.events[i].data[1], mo.events[i].data[2]});
        done += block;
    }
    return out;
}

static Model midi_model(const std::string& pattern, int channel = 3) {
    Model m;
    m.bpm = 120;
    m.playing = true;
    TrackModel t;
    t.id = 1;
    t.name = "ext";
    t.kind = "midi";
    t.channel = channel;
    t.steps = {{pattern, {}, {}}};
    m.tracks.push_back(t);
    return m;
}

static const long STEP = 6000;

static void test_midi_notes() {
    Library lib;
    // x:c4 until the next note, x:e4(1) for one step
    auto ev = play_midi(midi_model("x:c4.x:e4(1)..."), 6, lib);
    // note-on c4 at 0 on channel 3 (0x92), velocity of x = 0.75 -> 95
    CHECK(ev.size() >= 4);
    if (ev.size() >= 4) {
        CHECK((ev[0] == Ev{0, 0x92, 60, 95}));
        CHECK((ev[1] == Ev{2 * STEP, 0x82, 60, 0}));    // c4 ends where e4 starts
        CHECK((ev[2] == Ev{2 * STEP, 0x92, 64, 95}));
        CHECK((ev[3] == Ev{3 * STEP, 0x82, 64, 0}));    // e4(1) lasts one step
    }
    CHECK(ev.size() == 4);

    // velocity: X = 127, digit n -> n/9; _ is silent: it only ends the held note
    ev = play_midi(midi_model("X._.5."), 6, lib);
    CHECK(ev.size() >= 3 && ev[0].vel == 127);
    std::vector<int> vels;
    for (auto& e : ev)
        if (e.status == 0x92) vels.push_back(e.vel);
    CHECK((vels == std::vector<int>{127, 71}));  // 5/9 * 127 = 70.6
    CHECK(ev.size() >= 2 && ev[1].status == 0x82 && ev[1].frame == 2 * STEP);

    // x without a note plays the track's root; the channel is the track's
    ev = play_midi(midi_model("x...", 16), 2, lib);
    CHECK(ev.size() >= 1 && ev[0].status == 0x9F && ev[0].note == 60);
    Model m = midi_model("x...");
    m.tracks[0].root = 36;
    ev = play_midi(m, 2, lib);
    CHECK(ev.size() >= 1 && ev[0].note == 36);

    // a chord: all note-ons at once, all note-offs at the next note
    ev = play_midi(midi_model("x:c4,e4,g4.x:d4"), 4, lib);
    std::vector<int> on, off;
    for (auto& e : ev) {
        if (e.status == 0x92 && e.frame == 0) on.push_back(e.note);
        if (e.status == 0x82 && e.frame == 2 * STEP) off.push_back(e.note);
    }
    CHECK((on == std::vector<int>{60, 64, 67}));
    CHECK((off == std::vector<int>{60, 64, 67}));

    // length in ms and in %
    ev = play_midi(midi_model("x:c4(500ms)......."), 5, lib);
    CHECK(ev.size() == 2 && ev[1].status == 0x82 && std::labs(ev[1].frame - 24000) <= 256);
    ev = play_midi(midi_model("x:c4(50%)...."), 4, lib);
    CHECK(ev.size() == 2 && ev[1].status == 0x82 && std::labs(ev[1].frame - STEP / 2) <= 256);

    // the track's pitch transposes the notes (semitones)
    m = midi_model("x:c4.");
    m.tracks[0].pitch = 2;
    ev = play_midi(m, 2, lib);
    CHECK(ev.size() >= 1 && ev[0].note == 62);

    // the pattern loops with the loop
    m = midi_model("x:c4...");
    m.patterns[0].bars = 1;
    ev = play_midi(m, 20, lib);
    int ons = 0;
    for (auto& e : ev) ons += e.status == 0x92;
    CHECK(ons == 5);  // steps 0 4 8 12 16

    // repeats: x[4] sends 4 note-ons within the step
    ev = play_midi(midi_model("x:c4[4]...."), 2, lib);
    ons = 0;
    for (auto& e : ev) ons += e.status == 0x92;
    CHECK(ons == 4);
}

static void test_midi_transport() {
    Library lib;
    // pausing ends the held notes (no hanging notes)
    Model m = midi_model("x:c4......");
    Runtime rt(lib, 48000);
    CHECK(rt.sync(m).empty());
    std::vector<float> L(256), R(256);
    MidiOut mo;
    for (int i = 0; i < 4; i++) rt.engine.process(L.data(), R.data(), 256, &mo);
    CHECK(mo.count >= 1);
    m.playing = false;
    CHECK(rt.sync(m).empty());
    mo.count = 0;
    rt.engine.process(L.data(), R.data(), 256, &mo);
    CHECK(mo.count == 1 && mo.events[0].data[0] == 0x82 && mo.events[0].data[1] == 60);
    mo.count = 0;
    rt.engine.process(L.data(), R.data(), 256, &mo);
    CHECK(mo.count == 0);

    // a muted MIDI track sends no notes
    m = midi_model("x:c4.x:e4.");
    m.tracks[0].mute = true;
    auto ev = play_midi(m, 6, lib);
    CHECK(ev.empty());

    // muting while a note sounds ends it
    m = midi_model("x:c4..........");
    Runtime rt2(lib, 48000);
    CHECK(rt2.sync(m).empty());
    mo.count = 0;
    rt2.engine.process(L.data(), R.data(), 250, &mo);
    CHECK(mo.count == 1 && mo.events[0].data[0] == 0x92);
    m.tracks[0].mute = true;
    CHECK(rt2.sync(m).empty());
    mo.count = 0;
    rt2.engine.process(L.data(), R.data(), 250, &mo);
    CHECK(mo.count == 1 && mo.events[0].data[0] == 0x82 && mo.events[0].data[1] == 60);

    // with a solo on another track, a MIDI track is silent too
    m = midi_model("x:c4.x:e4.");
    TrackModel other;
    other.steps.resize(1);
    other.id = 2;
    other.name = "other";
    other.solo = true;
    m.tracks.push_back(other);
    ev = play_midi(m, 6, lib);
    CHECK(ev.empty());
}

// Everything the audio thread does for a busy project - chords, repeats, an LFO triggered by a track, two
// patterns arranged in the song, a jump and a switch of the view - without one allocation or free. (The
// snapshot is built on the control thread; the audio thread only reads it.)
static void test_audio_thread_does_not_allocate() {
    g_allocs = 0;  // the counter itself works
    g_count = true;
    { std::vector<int> v(10); }
    g_count = false;
    CHECK(g_allocs == 2);

    Library lib;
    Model m;
    m.bpm = 600;  // many steps per block
    m.playing = true;
    TrackModel t;
    t.id = 1;
    t.name = "ext";
    t.kind = "midi";
    t.steps = {{"x:c4,e4,g4[4]{50%}.x:d4(2).x:c3(120ms)~20..", {5, -5}, {}}, {"x:d4.x:e4(2)..x[8]...", {}, {}}};
    m.tracks.push_back(t);
    m.patterns = {{"p1", 1}, {"p2", 2}};
    m.song = {0, 1, 1, 0};
    m.loop_from = 1, m.loop_to = 4;
    LfoModel l;
    l.id = 2;
    l.name = "l";
    l.shape = "random";
    l.rate = "1/16";
    l.trigger = 1;
    l.routes = {{ModTarget{1, 0, 0, "gain"}, 6}, {ModTarget{1, 0, 0, "pan"}, 0.5f}};
    m.lfos.push_back(l);
    m.next_id = 3;

    Runtime rt(lib, 48000);
    CHECK(rt.sync(m).empty());
    std::vector<float> L(256), R(256);
    MidiOut mo;
    auto run = [&](int blocks) {
        g_allocs = 0;
        g_count = true;
        for (int i = 0; i < blocks; i++) {
            mo.count = 0;
            rt.engine.process(L.data(), R.data(), 256, &mo);
        }
        g_count = false;
        return g_allocs.load();
    };
    CHECK(run(2000) == 0);  // pattern view
    m.song_view = true;
    CHECK(rt.sync(m).empty());
    CHECK(run(2000) == 0);  // song view
    m.jump_step = 20, m.jump_seq++;
    m.loop_from = 2;
    CHECK(rt.sync(m).empty());
    CHECK(run(2000) == 0);  // after a jump and with other markers
    m.playing = false;
    CHECK(rt.sync(m).empty());
    CHECK(run(100) == 0);  // stopped
}

// Shift+Alt+Up/Down lands on the next round value, also for floats that sit a hair off it (0.3f, 119.99999).
static void test_snap() {
    CHECK_NEAR(snap_step(0.3f, 0.1, -1), 0.2, 1e-9);
    CHECK_NEAR(snap_step(0.3f, 0.1, 1), 0.4, 1e-9);
    CHECK_NEAR(snap_step(3.0000002f, 0.1f, -1), 2.9, 1e-6);
    CHECK_NEAR(snap_step(119.99999, 10, 1), 130, 1e-9);
    CHECK_NEAR(snap_step(120.00001, 10, -1), 110, 1e-9);
    CHECK_NEAR(snap_step(-3.5, 5, -1), -5, 1e-9);
    CHECK_NEAR(snap_step(-3.5, 5, 1), 0, 1e-9);
    CHECK_NEAR(snap_ratio(1000.0001f, -1), 700, 1e-6);
    CHECK_NEAR(snap_ratio(999.9999f, 1), 1500, 1e-6);
}

int main() {
    test_snap();
    test_audio_thread_does_not_allocate();
    test_pattern_steps();
    test_parse_pattern();
    test_notes();
    test_cond();
    test_rate();
    test_rate_value();
    test_shape();
    test_midi_notes();
    test_midi_transport();
    printf("unit: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
