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
    void draw(const Model& m, const Runtime& rt, bool jack);

private:
    void key(const std::string& seq);
    void mouse(int button, int x, int y, bool release);
    void finish_drag();
    bool cursor_key(const std::string& seq);
    bool escape();  // closes the menu or the one-line console; false if there was nothing to close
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

    // Popup menu: a filterable list that runs a command when an item is chosen.
    struct Popup {
        struct Item {
            Item(std::string l, std::string i, std::string c, bool e = false, std::string d = "")
                : label(std::move(l)), info(std::move(i)), cmd(std::move(c)), edit(e), del(std::move(d)) {}
            std::string label, info, cmd;
            bool edit;        // cmd is put in the console to be completed instead of run
            std::string del;  // Del runs this
            std::function<void()> sub;  // instead of cmd: opens a submenu
            std::function<std::string(int, bool)> step;  // Alt+Up/Down (dir, Shift) on a value: the command, "" if it stays
        };
        bool open = false;
        std::string title, filter;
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
    void open_menu(const std::string& title, std::vector<Popup::Item> items, const std::string& current, int x, int y);
    void name_menu(int track, int x, int y);
    void pattern_menu(int x, int y);
    void fx_menu(const FxHit& f, int x, int y);
    void lock_menu(int x, int y);
    void lfo_menu(int i, int part, int x, int y);  // part: 0 the name (everything), 1 shape and rate, 2 routes
    void free_menu(int x, int y);
    void refilter();
    void choose();
    void draw_popup(int W, int H, std::string& out);

    struct TrackInfo {
        std::string name, kind, sample;
        int channel = 1;
        bool mute = false, solo = false;
        float gain_db = 0;
        std::vector<std::pair<std::string, bool>> fx;  // plugin, bypassed
        bool free = false;
    };
    struct LfoInfo {
        int y = 0;  // screen row
        std::string name, shape, rate, trigger;
        float depth = 1, phase = 0;
        bool reset = false, uni = false, oneshot = false;
        std::vector<std::pair<std::string, float>> routes;  // target, amount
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
    int song_cur_row_ = 0, song_cur_bar_ = 0, song_anchor_ = 0;
    bool follow_cursor_ = false, song_follow_ = false;  // scroll to the cursor after it moved
    int last_play_page_ = -1;
    int cx_ = 0, cy_ = 0;  // screen position of the cursor cell in the last frame, where its menu opens
    bool console_ = false;  // the log and command line are shown and take the keys; else the keys drive the cursor
    bool prompt_ = false;   // one line to type is open in place of the message line (a value, the rest of a command)
    int info_rows_ = 0;     // lines of the info area in the last frame
    int log_rows_ = 0;      // lines of the log with the console open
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
    void toggle_key();
    void enter_key();
    void clear_key();
    void digit_key(int d);
    void repeat_key(int dir);
    void field_key(int dir, bool shift);
    void nudge_key(int delta);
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
    int loop_mode_ = 0, loop_anchor_ = 0, loop_pf_ = 0, loop_pt_ = 0;  // anchor: 0-based bar; pf/pt: the loop being dragged
};
