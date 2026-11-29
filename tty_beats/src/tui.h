// Terminal UI for tbd: track grid with playhead, log, command line.
// Plain ANSI escapes + termios, redrawn as a whole frame.
#pragma once
#include "engine.h"

#include <array>
#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <termios.h>
#include <vector>

class Tui {
public:
    enum Kind { INFO, USER, REMOTE, ERROR };

    Tui();   // raw mode, alternate screen
    ~Tui();  // restores the terminal

    // Reads pending keys from stdin; returns the lines completed with Enter.
    std::vector<std::string> read_lines();
    void log(const std::string& text, Kind kind);
    // Name and description of what the popup menus offer: "sample", "instrument" or "effect".
    std::function<std::vector<std::pair<std::string, std::string>>(const std::string&)> choices;
    // The next value of a param in a menu for Alt+Up/Down (`what`: "fx <owner> <position> <param>" or
    // "lock <track> <param>", `now`: the lock's value, NaN = the param's own), "" if it stays.
    std::function<std::string(const std::string&)> default_for;  // the default of that value as text
    std::function<std::pair<double, double>(const std::string&)> auto_range;  // lowest and highest value of an automation's target (by name)
    std::function<std::string(const std::string&)> unit_for;  // the unit of the value `step_value` works on
    std::function<std::string(const std::string&, double, int, int)> step_value;  // dir, Grain
    // The cells of an effect's grid view (`owner`: track number or "master", `position` in the chain, both 1-based as in
    // commands): param, group and value as text. Empty if the plugin has no groups.
    struct GridCell {
        std::string id, group, value, info;  // info: the full name with description and range, shown for the cell under the mouse
    };
    struct Grid {
        std::string title;  // the heading line, "" = none
        std::vector<GridCell> cells;
        std::set<std::string> active;  // the groups that sound right now (marked with a dot)
    };
    std::function<Grid(const std::string&, const std::string&)> fx_grid;
    void draw(const Model& m, const Runtime& rt, bool jack);

private:
    void key(const std::string& seq);
    void mouse(int button, int x, int y, bool release);
    void finish_drag();
    bool cursor_key(const std::string& seq);
    bool escape();  // closes the menu, the one-line prompt or else the console; opens it if nothing was open
    void pattern_body(const Model& m, const Runtime& rt, int W, int step, std::vector<std::string>& lines);
    void song_body(const Model& m, const Runtime& rt, int W, int H, int step, std::vector<std::string>& lines);

    termios saved_;
    std::string input_, esc_;
    size_t cursor_ = 0;  // byte offset into input_
    std::vector<std::string> history_;
    size_t hist_pos_ = 0;
    int scroll_ = 0;  // log lines scrolled back
    std::vector<std::string> done_;
    std::deque<std::pair<Kind, std::string>> log_;
    int last_w_ = 0, last_h_ = 0;
    std::chrono::steady_clock::time_point esc_at_;

    struct FxHit;
    struct AutoInfo {
        std::string name;  // its target: "bass filter cutoff"
        bool step = false;
        bool onoff = false;  // mute or solo: the value is 0 or 1
        double lo = 0, hi = 1;
        std::vector<AutoPoint> pts;
        int y = 0;  // screen row of the first of its rows
    };

    // Popup menu: a filterable list that runs a command when an item is chosen.
    struct Popup {
        struct Item {
            Item(std::string l, std::string i, std::string c, bool e = false, std::string d = "")
                : label(std::move(l)), info(std::move(i)), cmd(std::move(c)), edit(e), del(std::move(d)) {}
            std::string label, info, cmd;
            bool edit;        // cmd is put in the console to be completed instead of run
            std::string del;  // Del runs this
            std::function<void()> sub;  // instead of cmd: opens a submenu
            std::string reset;  // Backspace, Del or 0 on a value runs this (the default), the menu stays
            std::function<std::string(int, int)> step;  // Alt+Up/Down (dir, Grain) on a value: the command, "" if it stays
        };
        bool open = false;
        std::string title, filter;
        bool typing_value = false;  // the filter is a value for the selected item (Enter sets it), the list is not filtered
        std::vector<Item> items;
        std::vector<int> shown;  // items matching the filter
        int sel = 0, top = 0;    // in `shown`
        int ax = 0, ay = 0;      // where it was opened
        int x0 = 0, y0 = 0, w = 0, h = 0, rows = 0;  // on screen, set when drawn
        std::function<void()> rebuild;  // opens the same menu again with the current values
    } popup_;
    std::vector<Popup> menu_stack_;  // the menus above a submenu
    bool in_sub_ = false;
    bool refresh_menu_ = false;  // after a value was stepped: rebuild the menu once the model has it
    void refresh_menu();
    void open_menu(const std::string& title, std::vector<Popup::Item> items, const std::string& current, int x, int y, const std::string& filter = "");
    void name_menu(int track, int x, int y);
    void pattern_menu(int x, int y);
    void fx_menu(const FxHit& f, int x, int y, bool menu = false);
    void lock_menu(int x, int y);
    void ghost_menu(int t, int x, int y);
    void lfo_menu(int i, int part, int x, int y);  // part: 0 the name (everything), 1 shape and rate, 2 routes
    void free_menu(int x, int y);
    void auto_menu(int i, int bar, int x, int y);
    void auto_add_menu(int x, int y);
    void auto_target_menu(int i, int x, int y, bool copy = false);
    int auto_row() const;  // the automation under the song cursor, -1 = none
    double auto_at(const AutoInfo& a, double bar) const;  // its value at a bar (1-based, fractions)
    double auto_frac(const AutoInfo& a, double v) const;  // value -> 0..1 on its scale (logarithmic for wide ranges)
    double auto_val(const AutoInfo& a, double f) const;
    void auto_step(int dir, int grain);

    struct TrackInfo {
        std::string name, kind, sample;
        int channel = 1;
        bool mute = false, solo = false;
        float gain_db = 0;
        std::vector<std::pair<std::string, bool>> fx;  // plugin, bypassed
        bool free = false;
        Envelope env;
        VoiceFilter vcf;
        float ghost_vel = 0;
        std::vector<std::pair<std::string, float>> ghost;  // ghost lock: param, offset
    };

    // The envelope editor of a sample track: a box over everything, with the curve (drag its dots), the waveform
    // before and after the envelope, and the four values. Every change is a normal `track … attack|decay|sustain|release`.
    struct EnvEd {
        bool open = false, drag = false;
        int track = 0, sel = 0;  // sel: 0 attack, 1 decay, 2 sustain, 3 release; filter page: 4 type, 5 cutoff, 6 res, 7 amount
        int page = 0;            // 0 the amplitude envelope, 1 the voice filter: its envelope and settings
        int handle = 0;          // being dragged: 0 attack, 1 decay (and sustain), 2 release (and sustain)
        bool alt = false;        // Alt is held in the drag: it bends the stage instead of moving the dot
        int alt_y = 0;           // ... from this row, starting at this tension
        float alt_t = 0;
        Envelope live;           // while dragging
        double total_ms = 1000;  // the length of the sample, the time axis
        int cx = 0, cy = 0, cw = 1, ch = 1;  // the curve on screen (cells), set when drawn
    } env_;
    // The grid view of a plugin with param groups: a row per group, a cell per param; every change is a normal
    // `track <t> fx <n> <param> <value>`.
    struct GridEd {
        bool open = false;
        bool editing = false;    // a value is being typed in the selected cell
        std::string input;       // ... this far
        int track = 0, pos = 1;  // track: number, -1 = master; pos: position in the chain (1-based)
        int x = 0, y = 0;        // where the effect was clicked
        int group = 0, idx = 0;  // the selected cell: a group, and the param in it
        int hover_group = -1, hover_idx = -1;  // under the mouse
        std::string title;
        std::vector<GridCell> cells;
        std::set<std::string> active;
        std::vector<std::vector<int>> groups;  // cells of each group, as they are laid out: its own params, then the shared ones
        std::vector<int> slot;                 // by cell: its column (a name that several groups have stands in the same column)
        int cols = 1;                          // columns of the widest row
        struct Hit {
            int x0, x1, y, group, idx;
        };
        std::vector<Hit> hits;  // on screen, set when drawn
    } grid_;
    void open_grid(int track, int pos, int x, int y);  // x, y: where the menu opens (m)
    void grid_load();
    void grid_key(const std::string& seq);
    void grid_mouse(int b, int x, int y, bool release);
    void grid_step(int dir, int grain);
    std::string grid_owner() const { return grid_.track < 0 ? "master" : std::to_string(grid_.track); }
    std::string grid_cmd() const;  // "track 1 fx 2 cutoff " for the selected cell
    void draw_grid(int W, int H, std::string& out);
    void open_envelope(int track);
    void env_key(const std::string& seq);
    void env_mouse(int b, int x, int y, bool release);
    void env_emit(const Envelope& e, int handle);
    const Envelope& env_of(const TrackInfo& i) const { return env_.page ? i.vcf.env : i.env; }
    std::string env_cmd() const { return "track " + std::to_string(env_.track) + (env_.page ? " vcf " : " "); }
    void draw_envelope(int W, int H, const Runtime& rt, std::string& out);
    void refilter();
    bool reset_item();
    void set_typed_value();
    void choose();
    void draw_popup(int W, int H, std::string& out);

    struct LfoInfo {
        int y = 0;  // screen row
        std::string name, shape, rate, trigger;
        float depth = 1, phase = 0;
        bool reset = false, uni = false, oneshot = false;
        std::vector<std::pair<std::string, float>> routes;  // target, amount
        int x0[3] = {0, 0, 0}, x1[3] = {0, 0, 0};  // the columns of the three cells (name, shape and rate, routes), set when drawn
    };
    struct FxHit {
        int y, x0, x1, track, idx;  // track: number, -1 = master; idx: position in the chain, -1 = the "+"
    };

    // Layout of the last frame, for the mouse. Screen rows and columns are 0-based.
    struct Geo {
        bool song = false, playing = false;
        int patterns = 0, cur = 0;  // number of patterns, the current one (0-based)
        bool cur_empty = false;     // the current pattern has no hit
        int grid = 0;               // first grid column
        int name_end = 12;          // the column where the gain starts (pattern view)
        int first_bar = 0, bar_w = 1, beat_w = 1, visible = 0;  // 0-based bar; width of a bar (song: of a cell)
        std::vector<int> row;       // screen row -> track number (pattern view) / pattern number (song view), 0 = none
        // pattern view: the field with the current pattern (first, last+1 column) and the squares of all patterns
        // behind it (first column; each column holds two patterns, one above the other)
        std::array<int, 2> pattern_field{0, 0};
        int mini_x = 0;
        std::vector<std::pair<std::string, int>> patterns_info;  // name, bars
        std::vector<std::vector<std::string>> texts;  // pattern view: the steps of each track (by track number - 1)
        int loop_row = -1, loop_from = 0, loop_to = 0;  // song view: the row of the loop markers and their bars (1-based)
        std::array<int, 2> hdr_bpm{-1, -1}, hdr_bars{-1, -1};  // header columns of the tempo and the pattern length
        double bpm = 120;
        int bars = 1;
        float master_db = 0;
        std::vector<int> head;  // pattern view: screen row -> track number, -1 = master, 0 = none
        std::vector<TrackInfo> info;
        std::vector<std::pair<std::string, bool>> master_fx;
        std::vector<FxHit> fx;
        std::vector<LfoInfo> lfos;  // pattern view: the LFO rows, between the tracks and the master
        int free_y = -1;            // screen row of the "free" label, -1 = no free tracks
        // keyboard cursor: pattern view rows are the header, the tracks in display order, the master
        std::vector<int> order;   // track numbers
        std::vector<int> nsteps;  // by track number - 1: steps the cursor can reach
        struct LockInfo {
            int step;  // in the pattern, 0-based
            std::string name, cond;
            float value;
        };
        std::vector<std::vector<LockInfo>> locks;  // by track number - 1
        std::vector<int> song_bars;                // song view: the pattern of each bar
        std::vector<AutoInfo> autos;  // song view: the automations under the patterns, AUTO_H rows each
        int add_y = -1;                            // song view: the row of "+ automation"
    } geo_;

    // The keyboard cursor. Pattern view: a cell of the header, of a track (name, gain, steps, effects) or of the
    // master; Ctrl extends a rectangle of steps from anchor_. Song view: a bar of a pattern's row.
    struct Cur {
        enum Kind { PATTERN, TEMPO, BARS, NAME, GAIN, STEP, FX, LFO };  // FX: idx = position in the chain, size = the "+"
        int row = 1;
        Kind kind = STEP;
        int idx = 0;
        bool operator==(const Cur&) const = default;
    } cur_, anchor_;
    struct ShiftIn {
        bool on = false;  // the last Shift jump went from another part into the steps
        Cur at;           // ... and landed here
        std::chrono::steady_clock::time_point t;
    } shift_in_;
    int song_cur_row_ = 0, song_cur_bar_ = 0, song_anchor_ = 0;
    bool follow_cursor_ = false, song_follow_ = false;  // scroll to the cursor after it moved
    int last_play_page_ = -1;
    int cx_ = 0, cy_ = 0;  // screen position of the cursor cell in the last frame, where its menu opens
    bool console_ = false;  // the log and command line are shown and take the keys; else the keys drive the cursor
    bool prompt_ = false;   // one line to type is open in place of the message line (a value, the rest of a command)
    int info_rows_ = 0;     // lines of the info area in the last frame
    int log_rows_ = 0;      // lines of the log with the console open
    bool cons_ = false;     // the console is drawn (open, or still sliding shut)
    float slide_ = 0;       // 0 shut .. 1 open, moves while the console opens or closes
    int slide_rows_ = 0;    // lines of the log in this frame
    std::chrono::steady_clock::time_point anim_at_ = std::chrono::steady_clock::now();
    bool typing() const { return console_ || prompt_; }
    std::vector<std::string> info_lines() const;  // what the cursor cell is, for the area below the grid
    std::array<int, 4> sel_rect() const;  // first and last row, first and last step of the selection
    std::vector<std::pair<int, int>> selected_steps() const;
    void fix_cursor();
    int section_of(int row) const;  // 0 header, 1 tracks, 2 free tracks, 3 LFOs, 4 master
    int far_row(int row, int dy) const;  // Shift+Up/Down: the next section, or 10 rows in one of 10 or more
    int row_track(int row) const;  // track number, 0 = header, -1 = master
    Cur place(int row, Cur::Kind k, int idx) const;
    std::vector<Cur> cells(int row) const;
    int mark_of(Cur::Kind k, int row, int idx) const;  // 1 cursor, 2 selected
    std::string step_text(int track, int step) const;
    void move(int dx, int dy, bool select, bool far);
    void set_key(const std::string& sym);  // x, o (ghost) or . on the selected steps
    void mute_key(bool solo);
    void fx_move(int dir);  // Alt+Left/Right on an effect: one place earlier or later in its chain
    void fx_switch(int owner, int idx, bool solo);  // owner: track number, -1 = master; idx: 0-based
    void enter_key();
    void clear_key();
    void digit_key(int d);
    void repeat_key(int dir);
    void field_key(int dir, int grain);
    void nudge_key(int dir, bool coarse);
    void emit(const std::vector<std::string>& cmds);
    void prompt(const std::string& text);
    int song_bar_ = 0, song_row_ = 0;  // song view scroll: first bar and first pattern
    int drag_ = -1;                    // mouse button held: 0 left (set), 2 right (remove), -1 none
    std::map<int, std::set<int>> drag_steps_;  // pattern view: track number -> steps (0-based) the drag passed
    std::map<int, int> drag_bars_;             // song view: bar (0-based) -> pattern number, 0 = remove
    // A left drag that leaves the pressed row sets that step's velocity (digit 1-9) instead of painting.
    bool vel_ = false;
    int press_y_ = 0, press_track_ = 0, press_step_ = 0, vel_base_ = 7, vel_digit_ = 7;
    std::string vel_rest_;  // the step's modifiers (:c3 [4] ...) stay
    // A left press on a number (a gain, the tempo, the pattern length) and a drag up/down changes it, a row at a time.
    struct ValDrag {
        enum Kind { TRACK_GAIN = 1, MASTER_GAIN, TEMPO, BARS };
        bool on = false, moved = false;
        int kind = 0, track = 0, y0 = 0;
        double base = 0, value = 0;
    } val_;
    // A left drag on the loop row moves a marker (1 start, 2 end), the loop (3), or both markers when they
    // share a bar (5: left of it moves the start, right of it the end).
    // A left press in an automation's cells grabs the point there or makes a new one; the drag moves it (bar in
    // quarters, value by the row), the release is one `auto … set` line.
    struct AutoDrag {
        bool on = false, moved = false;
        int idx = 0;
        double old_bar = 0, bar = 1, f = 0;  // old_bar: where the grabbed point was, 0 = a new one
    } auto_drag_;
    bool song_label_ = false;  // the song cursor is on the label of an automation (Left of the first bar): Enter changes its target
    int song_auto_ = 0;  // song view scroll: the first automation
    int loop_mode_ = 0, loop_anchor_ = 0, loop_pf_ = 0, loop_pt_ = 0;  // anchor: 0-based bar; pf/pt: the loop being dragged
};
