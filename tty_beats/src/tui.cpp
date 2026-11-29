#include "tui.h"
#include "util.h"

#include <numeric>
#include <algorithm>
#include <cmath>
#include <sys/ioctl.h>
#include <unistd.h>
#include <cstring>
#include <utility>

namespace {

constexpr int AUTO_H = 3;  // rows of an automation in the song view

int u8len(const std::string& s) {
    int n = 0;
    for (unsigned char c : s) n += (c & 0xC0) != 0x80;
    return n;
}

std::string u8cut(const std::string& s, int max) {
    int n = 0;
    size_t i = 0;
    for (; i < s.size(); i++)
        if (((unsigned char)s[i] & 0xC0) != 0x80 && n++ == max) break;
    return s.substr(0, i);
}

// A name that is too long: its start and its end around a "…" ("sc_k…ead").
std::string shorten(const std::string& s, int max) {
    if (u8len(s) <= max) return s;
    int tail = (max - 1) / 2, head = max - 1 - tail;
    size_t i = s.size();
    for (int n = 0; i > 0 && n < tail;) n += (s[--i] & 0xC0) != 0x80;
    return u8cut(s, head) + "…" + s.substr(i);
}

// A grid cell's name: the param id without the group in front ("drive_amount" in "drive": "amount").
std::string cell_name(const std::string& id, const std::string& group) {
    return id.starts_with(group + "_") ? id.substr(group.size() + 1) : id;
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), ::tolower);
    return s;
}

std::string repeat(const std::string& s, int n) {
    std::string r;
    for (int i = 0; i < n; i++) r += s;
    return r;
}

// One screen line: tracks visible width, truncates at `max`.
struct Row {
    int max, w = 0;
    std::string s;
    explicit Row(int m) : max(m) {}
    Row& add(const std::string& t, const char* sgr = "") {
        int room = max - w;
        if (room <= 0) return *this;
        std::string c = u8len(t) > room ? u8cut(t, room) : t;
        if (*sgr) s += std::string("\x1b[") + sgr + "m" + c + "\x1b[0m";
        else s += c;
        w += u8len(c);
        return *this;
    }
    Row& pad(int col) { return col > w ? add(std::string(col - w, ' ')) : *this; }
};

void meter(Row& r, float lin) {
    constexpr int W = 8;
    float db = lin < 1e-5f ? -100 : 20 * std::log10(lin);
    int n = std::clamp((int)std::ceil((db + 48) / 48 * W), 0, W);
    const char* c = db > 0 ? "31" : db > -6 ? "33" : "32";
    r.add(repeat("▮", n), c).add(repeat("·", W - n), "2");
}

const char* glyph(float v) {
    return v <= 0 ? "·" : v >= 0.9f ? "█" : v >= 0.6f ? "▆" : v >= 0.35f ? "▄" : "▂";
}

constexpr int GRID = 34;  // first grid column (at least; a wide window widens the name column)
constexpr int NAME_W = 9, MIN_W = 100;  // the name column up to the gain; from this window width on it may grow

bool has_lock(const TrackSteps& t, long step) {
    return std::any_of(t.locks.begin(), t.locks.end(), [&](auto& l) { return l.step == step; });
}

// A step's cell: the velocity as height. A repeated step is a coloured cell with a dark symbol that gets busier
// with the repeat count: first rasters that get finer and denser, then diamonds. One symbol per level of the repeat menu
// (2 3 4 6 8 12 16 32 64); a count in between has the symbol of the level below.
std::string step_glyph(const Step& s) {
    if (s.silent) return "_";
    if (s.repeats < 2 || s.vel <= 0) return s.ghost ? "o" : glyph(s.vel);
    static const char* ladder[] = {"▚", "⣒", "⢕", "░", "▒", "◇", "◈", "◆", "❖"};
    static const int from[] = {2, 3, 4, 5, 7, 9, 13, 17, 33};
    int i = (int)(std::upper_bound(std::begin(from), std::end(from), s.repeats) - std::begin(from)) - 1;
    return ladder[std::max(i, 0)];
}

// The colours mix like paint: a normal step is cyan, a conditional one magenta, one with parameter locks yellow,
// both together red.
enum Hue { CYAN, MAGENTA, YELLOW, RED };

Hue hue_of(const Step& s, bool locked) {
    bool cond = s.cond.every > 1 || s.cond.prob < 1 || s.repeat_cond.every > 1 || s.repeat_cond.prob < 1;
    return cond ? (locked ? RED : MAGENTA) : locked ? YELLOW : CYAN;
}

// A repeated step has the colour as its background (brighter for a higher velocity) and dark dots.
// The playhead on it: the same cell, lighter.
std::string hit_style(const Step& s, bool locked, bool lighter = false) {
    Hue h = hue_of(s, locked);
    if (s.repeats < 2 || s.vel <= 0) return std::string(h == CYAN ? "36" : h == MAGENTA ? "35" : h == YELLOW ? "33" : "31");
    static const char* shade[4][4] = {{"30", "37", "44", "51"}, {"90", "127", "164", "201"}, {"94", "136", "178", "220"}, {"88", "124", "160", "196"}};
    int v = s.ghost ? 0 : s.vel >= 0.9f ? 3 : s.vel >= 0.6f ? 2 : s.vel >= 0.35f ? 1 : 0;
    if (!lighter) return std::string("30;48;5;") + shade[h][v];
    int i = atoi(shade[h][v]), rgb[3];  // the 256-colour index as rgb, halfway to white
    for (int k = 0; k < 3; k++) {
        int lv = i < 232 ? (i - 16) / (k == 0 ? 36 : k == 1 ? 6 : 1) % 6 : 0;
        rgb[k] = i < 232 ? (lv ? 55 + 40 * lv : 0) : 8 + 10 * (i - 232);
        rgb[k] = (rgb[k] + 255) / 2;
    }
    return "30;48;2;" + std::to_string(rgb[0]) + ";" + std::to_string(rgb[1]) + ";" + std::to_string(rgb[2]);
}

double pulse_bpm = 120;  // the tempo, set when drawing

// The cursor cell: a background that pulses between orange and yellow, once per two beats, and the text a little darker
// than that (a set step is a block drawn in the text colour, so a dark text would make the whole cell dark).
std::string cursor_sgr() {
    double t = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    double k = 0.5 + 0.5 * std::sin(2 * M_PI * t * pulse_bpm / 120);  // 0..1
    int g = int(120 + 110 * k), b = int(40 * k);
    return "27;38;2;" + std::to_string(int(255 * 0.7)) + ";" + std::to_string(int(g * 0.7)) + ";" + std::to_string(int(b * 0.7)) +
           ";48;2;255;" + std::to_string(g) + ";" + std::to_string(b);  // 27: not reversed (the playhead step is)
}

// The cursor cell gets the lava background, a selected one a blue background.
std::string marked(std::string sgr, int mark) {
    if (!mark) return sgr;
    // dim text turns grey on the coloured background and is hard to read
    std::vector<std::string> toks;
    for (size_t i = 0, e; i <= sgr.size(); i = e + 1) {
        e = std::min(sgr.find(';', i), sgr.size());
        toks.push_back(sgr.substr(i, e - i));
    }
    std::string clean;
    for (size_t i = 0; i < toks.size(); i++) {
        int keep = toks[i] == "38" || toks[i] == "48" ? 3 : 1;  // 38;5;2 is a colour, not dim
        for (int k = 0; k < keep && i < toks.size(); k++, i++)
            if (!toks[i].empty() && !(keep == 1 && toks[i] == "2")) clean += (clean.empty() ? "" : ";") + toks[i];
        i--;
    }
    return clean + (clean.empty() ? "" : ";") + (mark == 1 ? cursor_sgr() : "48;5;24");
}

// A step's text with its repeat [n] one level up (dir > 0) or down; "" if it stays (a rest, or at the end of the levels).
// Going down to 1 drops [n] and the condition that follows it.
std::string with_repeat(const std::string& t, int to) {
    size_t a = t.find('['), b = a == std::string::npos ? a : t.find(']', a);
    std::string head = a == std::string::npos ? t : t.substr(0, a);
    return to == 1 ? head : head + "[" + std::to_string(to) + "]" + (a == std::string::npos ? "" : t.substr(b + 1));
}

std::string bump_repeat(const std::string& t, int dir) {
    if (t.empty() || t[0] == '.') return "";
    static const int levels[] = {1, 2, 3, 4, 6, 8, 12, 16, 32, 64};
    size_t a = t.find('['), b = a == std::string::npos ? a : t.find(']', a);
    if (a != std::string::npos && b == std::string::npos) return "";
    int n = a == std::string::npos ? 1 : atoi(t.c_str() + a + 1), to = n;
    if (dir > 0) {
        for (int v : levels)
            if (v > n) { to = v; break; }
    } else {
        for (int v : levels)
            if (v < n) to = v;
    }
    return to == n ? "" : with_repeat(t, to);
}

// A step's text with its microtiming ~n moved by delta (% of a 16th, -50..50); "" if it stays (a rest, or at the limit).
// 0 drops the ~n; a new one goes before the condition and the repeat.
std::string bump_nudge(const std::string& t, int dir, bool coarse) {
    if (t.empty() || t[0] == '.') return "";
    size_t a = t.find('~'), b = a;
    int n = 0;
    if (a != std::string::npos) {
        n = atoi(t.c_str() + a + 1);
        for (b = a + 1; b < t.size() && (t[b] == '-' || isdigit((unsigned char)t[b])); b++) {}
    } else {
        a = b = std::min(t.find('{'), t.find('['));
        if (a == std::string::npos) a = b = t.size();
    }
    int to = std::clamp(coarse ? (int)snap_step(n, 10, dir) : n + dir, -50, 50);
    if (to == n) return "";
    return t.substr(0, a) + (to ? "~" + std::to_string(to) : "") + t.substr(b);
}

}  // namespace

Tui::Tui() {
    tcgetattr(0, &saved_);
    termios raw = saved_;
    raw.c_lflag &= ~(ICANON | ECHO);
    raw.c_iflag &= ~(IXON | ICRNL);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    tcsetattr(0, TCSANOW, &raw);
    std::string s = "\x1b[?1049h\x1b[2J\x1b[?1003h\x1b[?1006h";  // alt screen, mouse with drag (SGR)
    (void)!write(1, s.data(), s.size());
}

Tui::~Tui() {
    std::string s = "\x1b[?1003l\x1b[?1006l\x1b[?1049l\x1b[?25h";
    (void)!write(1, s.data(), s.size());
    tcsetattr(0, TCSANOW, &saved_);
}

void Tui::log(const std::string& text, Kind kind) {
    size_t s = 0;
    while (s < text.size()) {
        size_t e = text.find('\n', s);
        if (e == std::string::npos) e = text.size();
        log_.emplace_back(kind, text.substr(s, e - s));
        s = e + 1;
    }
    while (log_.size() > 1000) log_.pop_front();
    scroll_ = 0;
}

void Tui::mouse(int b, int x, int y, bool release) {
    x--, y--;
    if (env_.open) return env_mouse(b, x, y, release);
    if (grid_.open) return grid_mouse(b, x, y, release);
    if (popup_.open) {  // the menu takes the mouse: hover selects, a click chooses, a click elsewhere closes
        auto& p = popup_;
        int n = (int)p.shown.size(), row = y - (p.y0 + 2);
        if (b & 64) p.sel = std::clamp(p.sel + ((b & 1) ? 3 : -3), 0, std::max(0, n - 1));
        else if (release) return;
        else if (x >= p.x0 && x < p.x0 + p.w && row >= 0 && row < p.rows && p.top + row < n) {
            p.sel = p.top + row;
            if (!(b & 32) && (b & 3) == 0) choose();
        } else if (!(b & 32)) p.open = false;
        return;
    }
    if (b & 64) {  // wheel: 64 up, 65 down; with Shift/Alt sideways in the song view
        int dir = (b & 1) ? 1 : -1;
        if (!geo_.song) scroll_ = std::max(0, scroll_ - 3 * dir);
        else if (b & (4 | 8 | 16)) song_bar_ += 4 * dir;  // Shift, Alt or Ctrl: sideways
        else song_row_ += dir;
        return;
    }
    int btn = b & 3;
    if (release) return finish_drag();
    if (btn == 1 || (b & 32 && drag_ < 0)) return;
    bool row_ok = y >= 0 && y < (int)geo_.row.size() && geo_.row[y];
    auto bar_at = [&](int col) { return std::clamp((col - geo_.grid) / geo_.bar_w, 0, geo_.visible - 1) + geo_.first_bar; };
    if (val_.on) {
        if (y != val_.y0) val_.moved = true;
        double v = val_.base + (val_.y0 == 0 ? y - val_.y0 : val_.y0 - y);  // up raises; the header is at the top, there down raises
        val_.value = val_.kind == ValDrag::TEMPO ? std::clamp(v, 20.0, 400.0)
                   : val_.kind == ValDrag::BARS  ? std::clamp(v, 1.0, 64.0)
                                                  : std::clamp(v, -60.0, 12.0);
        return;
    }
    if (loop_mode_) {  // dragging the loop markers: always a valid loop, 1 <= from <= to
        int at = bar_at(x), from = geo_.loop_from - 1, to = geo_.loop_to - 1;
        if (loop_mode_ == 1) loop_pf_ = std::min(at, to), loop_pt_ = to;
        else if (loop_mode_ == 2) loop_pf_ = from, loop_pt_ = std::max(at, from);
        else if (loop_mode_ == 3) {
            int shift = std::clamp(at - loop_anchor_, -from, MAX_SONG_BARS - 1 - to);
            loop_pf_ = from + shift, loop_pt_ = to + shift;
        } else loop_pf_ = std::min(at, from), loop_pt_ = std::max(at, to);
        return;
    }
    if (auto_drag_.on) {  // moving the point: the bar in quarters, the value by the row (above or below the rows: the ends)
        auto& a = geo_.autos[auto_drag_.idx];
        double bar = 1 + geo_.first_bar + std::clamp(x - geo_.grid, 0, geo_.visible * 4 - 1) / 4.0;
        double f = y < a.y ? 1.0 : y >= a.y + AUTO_H ? 0.0 : (AUTO_H - (y - a.y) - 0.5) / AUTO_H;
        if (bar != auto_drag_.bar || f != auto_drag_.f) auto_drag_.moved = true;
        auto_drag_.bar = bar, auto_drag_.f = f;
        return;
    }
    if (vel_ || (b & 32 && drag_ == 0 && !geo_.song && y != press_y_ && press_track_)) {
        if (!vel_) {  // the drag left the row: from now on it is a velocity drag of the pressed step only
            vel_ = true;
            drag_steps_ = {{press_track_, {press_step_}}};
        }
        vel_digit_ = std::clamp(vel_base_ + press_y_ - y, 1, 9);
        return;
    }
    if (!(b & 32)) {  // press
        drag_ = btn;
        press_track_ = 0;
        auto grab = [&](int kind, int track, double base) {
            val_ = {true, false, kind, track, y, base, base};
        };
        if (y == 0 && btn == 0 && x < 11) {  // the title switches the view
            done_.push_back(geo_.song ? "view pattern" : "view song");
            drag_ = -1;
            return;
        }
        if (y == 0 && btn == 0) {  // the header: tempo and pattern length
            if (x >= geo_.hdr_bpm[0] && x < geo_.hdr_bpm[1]) return grab(ValDrag::TEMPO, 0, geo_.bpm);
            if (x >= geo_.hdr_bars[0] && x < geo_.hdr_bars[1]) return grab(ValDrag::BARS, 0, geo_.bars);
        }
        if (geo_.song && y == geo_.loop_row && btn == 0 && x >= geo_.grid && (x - geo_.grid) / geo_.bar_w < geo_.visible) {
            int at = bar_at(x), from = geo_.loop_from - 1, to = geo_.loop_to - 1;
            loop_anchor_ = at;
            loop_pf_ = from, loop_pt_ = to;
            loop_mode_ = from == to ? (at == from ? 5 : 0) : at == from ? 1 : at == to ? 2 : at > from && at < to ? 3 : 0;
            if (!loop_mode_) drag_ = -1;  // outside the loop nothing happens
            return;
        }
        if (!geo_.song && btn == 0)  // an LFO: the name, the shape and rate, the routes
            for (size_t i = 0; i < geo_.lfos.size(); i++)
                for (int part = 0; part < 3; part++)
                    if (geo_.lfos[i].y == y && x >= geo_.lfos[i].x0[part] && x < geo_.lfos[i].x1[part]) return lfo_menu((int)i, part, x, y), drag_ = -1, void();
        if (!geo_.song && btn == 0 && y == geo_.free_y && x >= 3 && x < 7) return free_menu(x, y), drag_ = -1, void();
        for (auto& f : geo_.fx)  // an effect or the "+" behind a track: menus
            if (!geo_.song && f.y == y && x >= f.x0 && x < f.x1) {
                if (btn == 0) fx_menu(f, x, y);
                drag_ = -1;
                return;
            }
        if (!geo_.song && y >= 0 && y < (int)geo_.head.size() && geo_.head[y] != 0 && x >= 3 && x < geo_.grid) {
            int n = geo_.head[y];
            bool gain = x >= geo_.name_end && x < geo_.name_end + 10;
            drag_ = -1;
            if (n < 0) {  // the master
                if (gain && btn == 0) grab(ValDrag::MASTER_GAIN, 0, geo_.master_db), drag_ = 0;
                return;
            }
            auto& t = geo_.info[n - 1];
            if (gain && btn == 0) grab(ValDrag::TRACK_GAIN, n, t.gain_db), drag_ = 0;  // a click mutes, a drag sets the gain
            else if (gain && btn == 2) done_.push_back("track " + std::to_string(n) + (t.solo ? " unsolo" : " solo"));
            else if (x < geo_.name_end && btn == 0) name_menu(n, x, y);
            return;
        }
        if (!geo_.song && y == 1) {  // the pattern field: a menu; the squares: switch
            int sq = x - geo_.mini_x, top = 2 * sq;
            if (x >= geo_.pattern_field[0] && x < geo_.pattern_field[1]) pattern_menu(x, y);
            else if (sq >= 0 && top < geo_.patterns)  // a cell holds two patterns: the upper, or the lower if that is current
                done_.push_back("switch " + std::to_string(top == geo_.cur && top + 1 < geo_.patterns ? top + 2 : top + 1));
            drag_ = -1;
        }
        if (geo_.song && btn == 0 && y == geo_.add_y) return auto_add_menu(x, y), drag_ = -1, void();
        for (size_t i = 0; geo_.song && i < geo_.autos.size(); i++) {  // an automation: the label is a menu, the cells hold the points
            auto& a = geo_.autos[i];
            if (a.y < 0 || y < a.y || y >= a.y + AUTO_H) continue;
            int col = x - geo_.grid;
            if (col < 0) {
                if (btn == 0) auto_menu((int)i, 0, x, y);
                drag_ = -1;
                return;
            }
            drag_ = -1;
            if (col >= geo_.visible * 4) return;
            double bar = 1 + geo_.first_bar + col / 4.0, old = 0;
            for (auto& p : a.pts)
                if ((int)std::floor((p.bar - 1) * 4 + 1e-9) == geo_.first_bar * 4 + col) old = p.bar;
            if (btn == 2) {  // remove the point
                if (old > 0) done_.push_back("auto " + a.name + " rm " + fmt(old, 2));
                return;
            }
            double f = (AUTO_H - (y - a.y) - 0.5) / AUTO_H;
            if (old > 0) bar = old, f = auto_frac(a, std::find_if(a.pts.begin(), a.pts.end(), [&](auto& p) { return p.bar == old; })->value);
            auto_drag_ = {true, false, (int)i, old, bar, f};
            drag_ = 0;
            return;
        }
        if (geo_.song && row_ok && x < geo_.grid) done_.push_back("switch " + std::to_string(geo_.row[y])), drag_ = -1;
        if (drag_ < 0) return;
    }
    int c = x - geo_.grid;
    if (!row_ok || c < 0) return;
    int bar = c / geo_.bar_w;
    if (bar >= geo_.visible) return;
    if (geo_.song) {
        drag_bars_[geo_.first_bar + bar] = drag_ == 2 ? 0 : geo_.row[y];
    } else {
        int q = c % geo_.bar_w / geo_.beat_w, k = c % geo_.bar_w % geo_.beat_w;
        if (q >= 4 || k >= 4) return;
        int step = (geo_.first_bar + bar) * STEPS_PER_BAR + q * 4 + k;
        if (!(b & 32)) {  // the press: remember the step's velocity for a vertical drag
            press_y_ = y, press_track_ = geo_.row[y], press_step_ = step, vel_base_ = 7, vel_rest_.clear();
            auto& texts = geo_.texts[press_track_ - 1];
            std::string t = texts.empty() ? "." : texts[step % texts.size()];
            if (t[0] != '.') {
                vel_base_ = t[0] == 'X' ? 9 : t[0] == 'o' ? 4 : t[0] == '_' ? 1 : isdigit((unsigned char)t[0]) ? t[0] - '0' : 7;
                vel_rest_ = t.substr(1);
            }
            vel_digit_ = vel_base_;
        }
        drag_steps_[geo_.row[y]].insert(step);
    }
}

// The drag becomes one command line (one undo step): runs of cells -> ranges.
void Tui::finish_drag() {
    if (drag_ < 0) return;
    std::string cmd;
    if (val_.on) {
        std::string v = val_.kind == ValDrag::BARS ? std::to_string((int)val_.value) : fmt(val_.value, val_.kind == ValDrag::TEMPO ? 0 : 1);
        if (val_.moved)
            cmd = val_.kind == ValDrag::TRACK_GAIN ? "track " + std::to_string(val_.track) + " gain " + v
                : val_.kind == ValDrag::MASTER_GAIN ? "master gain " + v
                : val_.kind == ValDrag::TEMPO ? "tempo " + v
                : "loop " + v;
        else if (val_.kind == ValDrag::TRACK_GAIN)  // no drag: a click
            cmd = "track " + std::to_string(val_.track) + (geo_.info[val_.track - 1].mute ? " unmute" : " mute");
        val_.on = false;
    }
    if (auto_drag_.on) {
        auto& a = geo_.autos[auto_drag_.idx];
        std::string pre = "auto " + a.name + " ";
        if (auto_drag_.moved || auto_drag_.old_bar == 0) {
            if (auto_drag_.old_bar > 0 && auto_drag_.old_bar != auto_drag_.bar) cmd = pre + "rm " + fmt(auto_drag_.old_bar, 2) + " ; ";
            cmd += pre + "set " + fmt(auto_drag_.bar, 2) + " " + fmt(auto_val(a, auto_drag_.f), a.hi - a.lo < 10 ? 3 : 2);
        }
        auto_drag_.on = false;
    }
    if (loop_mode_) {
        if (loop_pf_ != geo_.loop_from - 1 || loop_pt_ != geo_.loop_to - 1)
            cmd = "loop " + std::to_string(loop_pf_ + 1) + " " + std::to_string(loop_pt_ + 1);
        loop_mode_ = 0;
    }
    if (vel_) {
        cmd = "track " + std::to_string(press_track_) + " step " + std::to_string(press_step_ + 1) + " " + std::to_string(vel_digit_) + vel_rest_;
        drag_steps_.clear();
        vel_ = false;
    }
    auto add = [&](const std::string& c) { cmd += (cmd.empty() ? "" : " ; ") + c; };
    auto range = [](int a, int b) { return std::to_string(a) + (b > a ? "-" + std::to_string(b) : ""); };
    for (auto it = drag_bars_.begin(); it != drag_bars_.end();) {
        auto end = it;
        while (std::next(end) != drag_bars_.end() && std::next(end)->first == end->first + 1 && std::next(end)->second == it->second) ++end;
        std::string bars = std::to_string(it->first + 1) + " " + std::to_string(end->first + 1);
        add(it->second ? "song set " + std::to_string(it->second) + " " + bars : "song rm " + bars);
        it = std::next(end);
    }
    for (auto& [track, steps] : drag_steps_) {
        for (auto it = steps.begin(); it != steps.end();) {
            auto end = it;
            while (std::next(end) != steps.end() && *std::next(end) == *end + 1) ++end;
            add("track " + std::to_string(track) + " step " + range(*it + 1, *end + 1) + (drag_ == 2 ? " ." : " x"));
            it = std::next(end);
        }
    }
    drag_ = -1;
    drag_bars_.clear();
    drag_steps_.clear();
    if (!cmd.empty()) done_.push_back(cmd);
}

void Tui::key(const std::string& seq) {
    auto next = [&](size_t p) { do p++; while (p < input_.size() && (input_[p] & 0xC0) == 0x80); return p; };
    auto prev = [&](size_t p) { do p--; while (p > 0 && (input_[p] & 0xC0) == 0x80); return p; };
    auto is = [&](std::initializer_list<const char*> l) { return std::any_of(l.begin(), l.end(), [&](auto* x) { return seq == x; }); };
    if (env_.open && !seq.starts_with("\x1b[<")) return env_key(seq);
    if (grid_.open && !seq.starts_with("\x1b[<")) return grid_key(seq);
    if (popup_.open && !seq.starts_with("\x1b[<")) {  // the menu has the keyboard
        int n = (int)popup_.shown.size(), at = popup_.sel;
        if (seq == "\x1b[A") at--;
        else if (seq == "\x1b[B") at++;
        else if (seq == "\x1b[5~") at -= 8;
        else if (seq == "\x1b[6~") at += 8;
        else if (is({"\x1b[H", "\x1b[1~", "\x1bOH"})) at = 0;
        else if (is({"\x1b[F", "\x1b[4~", "\x1bOF"})) at = n;
        else if (is({"\x1b[1;3A", "\x1b[1;3B", "\x1b[1;4A", "\x1b[1;4B", "\x1b[1;7A", "\x1b[1;7B", "\x1b[1;8A", "\x1b[1;8B"})) {  // Alt+Up/Down: the value under the selection
            if (popup_.sel < n && popup_.items[popup_.shown[popup_.sel]].step) {
                std::string cmd = popup_.items[popup_.shown[popup_.sel]].step(seq[5] == 'A' ? 1 : -1, seq[4] >= '7' ? FINE : seq[4] == '4' ? COARSE : NORMAL);
                if (!cmd.empty()) done_.push_back(cmd), refresh_menu_ = true;
            }
            return;
        } else if (menu_stack_.empty() && popup_.sel < n && popup_.items[popup_.shown[popup_.sel]].step &&
                   (seq.size() == 3 || (seq.size() == 6 && seq.starts_with("\x1b[1;"))) && (seq.back() == 'C' || seq.back() == 'D') &&
                   (seq.back() == 'D' || !popup_.items[popup_.shown[popup_.sel]].sub)) {
            // in the top menu, where Left/Right do not navigate: Left/Right change the value like Alt+Down/Up
            char mod = seq.size() == 6 ? seq[4] : '1';
            std::string cmd = popup_.items[popup_.shown[popup_.sel]].step(seq.back() == 'C' ? 1 : -1, mod == '5' || mod >= '7' ? FINE : mod == '2' || mod == '4' ? COARSE : NORMAL);
            if (!cmd.empty()) done_.push_back(cmd), refresh_menu_ = true;
            return;
        } else if (seq == "\x1b[C") {  // right: into a submenu
            if (popup_.sel < n && popup_.items[popup_.shown[popup_.sel]].sub) choose();
            return;
        } else if (seq == "\x1b[D") {  // left: back to the menu above, or close
            if (menu_stack_.empty()) popup_.open = false;
            else popup_ = std::move(menu_stack_.back()), menu_stack_.pop_back();
            return;
        } else if (seq == "\x1b[3~" && reset_item()) {
            return;
        } else if (seq == "\x1b[3~" && popup_.sel < n && !popup_.items[popup_.shown[popup_.sel]].del.empty()) {
            done_.push_back(popup_.items[popup_.shown[popup_.sel]].del);
            popup_.open = false;
            return;
        }
        popup_.sel = std::clamp(at, 0, std::max(0, n - 1));
        return;
    }
    if (seq.starts_with("\x1b[<")) {  // mouse: button;column;row, M = press or drag, m = release
        int b = 0, x = 0, y = 0;
        if (sscanf(seq.c_str() + 3, "%d;%d;%d", &b, &x, &y) == 3) mouse(b, x, y, seq.back() == 'm');
    } else if (is({"\x1bOP", "\x1b[11~", "\x1b[[A"})) done_.push_back("view pattern");  // F1
    else if (is({"\x1bOQ", "\x1b[12~", "\x1b[[B"})) done_.push_back("view song");        // F2
    else if (seq == "\x1b[6~" && (geo_.cur + 1 < geo_.patterns || !geo_.cur_empty))  // PgDn, behind the last one: a new pattern, but only one empty
        done_.push_back(geo_.cur + 1 < geo_.patterns ? "switch " + std::to_string(geo_.cur + 2) : "pattern add");
    else if (seq == "\x1b[5~" && geo_.cur > 0) done_.push_back("switch " + std::to_string(geo_.cur));                       // PgUp
    else if (seq == "\x1b[5;5~") scroll_ += 10;                                                                              // Ctrl+PgUp
    else if (seq == "\x1b[6;5~") scroll_ = std::max(0, scroll_ - 10);
    else if (seq == "\x1b[5;3~") done_.push_back("pattern rm " + std::to_string(geo_.cur + 1));                           // Alt+PgUp
    else if (seq == "\x1b[6;3~") done_.push_back("pattern dup");                                                          // Alt+PgDn
    else if (!typing() && cursor_key(seq)) {}
    else if (geo_.song && is({"\x1b[H", "\x1b[1~", "\x1bOH"})) song_bar_ = 0;
    else if (geo_.song && is({"\x1b[F", "\x1b[4~", "\x1bOF"})) song_bar_ = MAX_SONG_BARS;  // clamped when drawn
    else if (seq == "\x1b[A" && hist_pos_ > 0) {
        input_ = history_[--hist_pos_];
        cursor_ = input_.size();
    } else if (seq == "\x1b[B" && hist_pos_ < history_.size()) {
        input_ = ++hist_pos_ < history_.size() ? history_[hist_pos_] : "";
        cursor_ = input_.size();
    } else if (seq == "\x1b[C" && cursor_ < input_.size()) cursor_ = next(cursor_);
    else if (seq == "\x1b[D" && cursor_ > 0) cursor_ = prev(cursor_);
    else if (is({"\x1b[H", "\x1b[1~"})) cursor_ = 0;
    else if (is({"\x1b[F", "\x1b[4~"})) cursor_ = input_.size();
    else if (seq == "\x1b[3~" && cursor_ < input_.size()) input_.erase(cursor_, next(cursor_) - cursor_);
}

std::vector<std::string> Tui::read_lines() {
    char buf[256];
    ssize_t n = read(0, buf, sizeof buf);
    for (ssize_t i = 0; i < n; i++) {
        char c = buf[i];
        if (!esc_.empty()) {
            esc_ += c;
            if (esc_.size() == 2 && c != '[' && c != 'O') {
                esc_.clear();
                if (escape()) i--;  // a lone Esc closes the menu; the key after it still counts
            } else if (esc_.size() == 3 && esc_[1] == 'O') key(esc_), esc_.clear();
            else if (esc_[1] == 'O') {}
            else if (esc_.size() >= 3 && (isalpha((unsigned char)c) || c == '~')) key(esc_), esc_.clear();
            else if (esc_.size() > 32) esc_.clear();
        } else if (c == 27) {
            esc_ = "\x1b";
            esc_at_ = std::chrono::steady_clock::now();
        } else if (c == 0) {  // Ctrl+Space: play from the start (of the pattern, in the song view of the loop)
            done_.push_back("stop ; play");
        } else if (env_.open) {  // the envelope editor: Enter closes, Tab walks through the values
            if (c == '\r' || c == '\n') env_.open = false;
            else if (c == '\t') env_.sel = (env_.sel + 1) % (env_.page ? 8 : 4);
            else if (c == 'f') env_.page ^= 1, env_.sel = 0, env_.drag = false;
            else if (c == 'b' && env_.track >= 1 && env_.track <= (int)geo_.info.size())
                done_.push_back(env_cmd() + "envelope bypass " + (env_of(geo_.info[env_.track - 1]).bypass ? "off" : "on"));
        } else if (grid_.open) {  // the grid view: Enter types the value of the selected cell (in the cell), 0 and Backspace reset it
            if (grid_.groups.empty()) grid_.open = false;
            else if (grid_.editing) {
                if (c == '\r' || c == '\n') {
                    if (!grid_.input.empty()) done_.push_back(grid_cmd() + grid_.input);
                    grid_.editing = false;
                } else if (c == 127 || c == 8) {
                    while (!grid_.input.empty() && (grid_.input.back() & 0xC0) == 0x80) grid_.input.pop_back();
                    if (!grid_.input.empty()) grid_.input.pop_back();
                } else if ((unsigned char)c >= 32) grid_.input += c;
            }
            else if (c == 'l') grid_.open = false, fx_menu({grid_.y, 0, 0, grid_.track, grid_.pos - 1}, grid_.x, grid_.y, true);
            else if (c == 'm' || c == 's') fx_switch(grid_.track, grid_.pos - 1, c == 's');
            else if (c == '\r' || c == '\n') grid_.editing = true, grid_.input.clear();
            else if (c == 127 || c == 8 || c == '0') {
                std::string d = default_for ? default_for("fx " + grid_owner() + " " + std::to_string(grid_.pos) + " " + grid_.cells[grid_.groups[grid_.group][grid_.idx]].id) : "";
                if (!d.empty()) done_.push_back(grid_cmd() + d);
            }
        } else if (popup_.open) {  // typing filters the menu
            if (c == '\r' || c == '\n') {
                bool value = popup_.sel < (int)popup_.shown.size() && popup_.items[popup_.shown[popup_.sel]].edit && popup_.items[popup_.shown[popup_.sel]].step;
                if (popup_.typing_value && !popup_.filter.empty()) set_typed_value();
                else if (popup_.typing_value) popup_.typing_value = false, refilter();
                else if (value && popup_.filter.empty()) popup_.typing_value = true;  // a value: Enter makes it typeable, the menu stays
                else choose();
            } else if (c == 127 || c == 8) {
                if (popup_.filter.empty()) reset_item();
                else {
                    while (!popup_.filter.empty() && (popup_.filter.back() & 0xC0) == 0x80) popup_.filter.pop_back();
                    popup_.filter.pop_back();
                    if (popup_.filter.empty()) popup_.typing_value = false;
                    if (!popup_.typing_value) refilter();
                }
            } else if ((unsigned char)c >= 32) {
                bool value = popup_.sel < (int)popup_.shown.size() && popup_.items[popup_.shown[popup_.sel]].edit && popup_.items[popup_.shown[popup_.sel]].step;
                if (popup_.filter.empty() && value && strchr("0123456789+-.", c)) popup_.typing_value = true;  // a number: the value of the selected item
                popup_.filter += c;
                if (!popup_.typing_value) refilter();
            }
        } else if (c == '\t') {
            done_.push_back(geo_.song ? "view pattern" : "view song");
        } else if (c == '^') {  // opens and closes the console
            console_ = !console_;
            if (prompt_) prompt_ = false, input_.clear(), cursor_ = 0;
        } else if (!typing()) {  // the keys drive the cursor
            fix_cursor();
            if (c == '\r' || c == '\n') enter_key();
            else if (c == 'x' || c == 'o' || c == '.') set_key(c == '.' ? "." : std::string(1, c));
            else if (c == 'd' && geo_.song && auto_row() >= 0) auto_target_menu(auto_row(), cx_, cy_, true);
            else if (c == 'm' || c == 's') mute_key(c == 's');
            else if (c == ' ') done_.push_back(geo_.playing ? "pause" : "play");
            else if (c == 127 || c == 8) clear_key();
            else if (c >= '0' && c <= '9') digit_key(c - '0');
        } else if (c == '\r' || c == '\n') {
            if (!input_.empty()) {
                history_.push_back(input_);
                hist_pos_ = history_.size();
                done_.push_back(input_);
                input_.clear();
                cursor_ = 0;
            }
            prompt_ = false;
        } else if (c == 127 || c == 8) {
            if (cursor_ > 0) {
                size_t p = cursor_;
                do p--; while (p > 0 && (input_[p] & 0xC0) == 0x80);
                input_.erase(p, cursor_ - p);
                cursor_ = p;
            }
        } else if (c == 21) {  // ctrl-u
            input_.erase(0, cursor_);
            cursor_ = 0;
        } else if ((unsigned char)c >= 32) {
            input_.insert(cursor_++, 1, c);
        }
    }
    return std::exchange(done_, {});
}

void Tui::draw(const Model& m, const Runtime& rt, bool jack) {
    pulse_bpm = m.bpm;
    winsize ws{};
    ioctl(1, TIOCGWINSZ, &ws);
    int W = ws.ws_col ? ws.ws_col : 80, H = ws.ws_row ? ws.ws_row : 24;
    std::string out = "\x1b[?25l";
    if (W != last_w_ || H != last_h_) out += "\x1b[2J";
    last_w_ = W, last_h_ = H;
    out += "\x1b[H";

    if (esc_ == "\x1b" && std::chrono::steady_clock::now() - esc_at_ > std::chrono::milliseconds(100)) {
        esc_.clear();  // a lone Esc
        (void)escape();
    }
    geo_ = {};
    // The area below the grid is the same height in both views: the info area (a step with everything on it needs 8
    // lines) or, with the console open, as much of the log.
    int bottom = std::clamp(H - 14, 0, 9);
    log_rows_ = std::max(5, bottom - 2);
    // The console slides open and shut: the log grows from the command line upwards (about 0.2 s).
    auto now = std::chrono::steady_clock::now();
    float dt = std::chrono::duration<float>(now - anim_at_).count();
    anim_at_ = now;
    slide_ = std::clamp(slide_ + (console_ ? dt : -dt) / 0.2f, 0.f, 1.f);
    float eased = slide_ * slide_ * (3 - 2 * slide_);
    cons_ = console_ || slide_ > 0;
    slide_rows_ = (int)std::lround(eased * log_rows_);
    info_rows_ = cons_ ? 0 : bottom;
    geo_.song = m.song_view;
    geo_.playing = m.playing;
    geo_.patterns = (int)m.patterns.size();
    geo_.cur = m.cur;
    for (auto& p : m.patterns) geo_.patterns_info.emplace_back(p.name, p.bars);
    geo_.cur_empty = std::none_of(m.tracks.begin(), m.tracks.end(), [&](const TrackModel& t) {
        std::string err;
        auto pat = parse_pattern(t.steps[m.cur].pattern, err);
        return std::any_of(pat.begin(), pat.end(), [](const Step& s) { return s.vel > 0 || s.silent; });
    });
    int pos = (int)rt.engine.position.load();
    int step = m.song_view ? pos : pos % (m.bars() * STEPS_PER_BAR);
    std::vector<std::string> lines;

    Row h{W};
    h.add(" tty_beats ", "1;7").add("  ");
    if (m.playing) h.add("▶ playing", "1;32");
    else h.add("■ stopped", "2");
    bool dragging = val_.on && val_.moved;  // a number being dragged shows its new value
    auto shown = [&](int kind, double v) { return dragging && val_.kind == kind ? val_.value : v; };
    geo_.bpm = m.bpm, geo_.bars = m.bars(), geo_.master_db = m.master_db;
    h.add("  ");
    geo_.hdr_bpm[0] = h.w;
    if (mark_of(Cur::TEMPO, 0, 0)) cx_ = h.w, cy_ = 0;
    h.add(fmt(shown(ValDrag::TEMPO, m.bpm), dragging && val_.kind == ValDrag::TEMPO ? 0 : 2) + " bpm",
          marked(dragging && val_.kind == ValDrag::TEMPO ? "1;35" : "1", mark_of(Cur::TEMPO, 0, 0)).c_str());
    geo_.hdr_bpm[1] = h.w;
    if (m.song_view) h.add(m.loop_on() ? "  song, loop " + std::to_string(m.loop_from) + "-" + std::to_string(m.loop_to) : "  song, no loop");
    else {
        int bars = (int)shown(ValDrag::BARS, m.bars());
        h.add("  " + m.patterns[m.cur].name + ", ");
        geo_.hdr_bars[0] = h.w;
        if (mark_of(Cur::BARS, 0, 0)) cx_ = h.w, cy_ = 0;
        h.add(std::to_string(bars) + (bars > 1 ? " bars" : " bar"), marked(dragging && val_.kind == ValDrag::BARS ? "1;35" : "0", mark_of(Cur::BARS, 0, 0)).c_str());
        geo_.hdr_bars[1] = h.w;
    }
    h.add("  " + pos_str(step), "1;33");
    std::string eng = std::string(jack ? "jack " : "offline ") + fmt(rt.engine.sr / 1000, 1) + " kHz ";
    h.pad(W - u8len(eng)).add(eng, "2");
    lines.push_back(h.s);

    if (m.song_view) song_body(m, rt, W, H, step, lines);
    else pattern_body(m, rt, W, step, lines);

    int reserve = cons_ ? 4 + slide_rows_ : 2 + info_rows_;  // below the body: the separator and the command line box, or the separator, the info and one line
    if ((int)lines.size() > H - reserve) lines.resize(std::max(0, H - reserve));
    std::string place;  // where the terminal cursor goes: in the command line, else hidden
    if (cons_) {
        while ((int)lines.size() < H - 4 - slide_rows_) lines.push_back("");
        lines.push_back("\x1b[2m" + repeat("─", W) + "\x1b[0m");

        int log_rows = std::min(slide_rows_, H - 3 - (int)lines.size());
        scroll_ = std::clamp(scroll_, 0, std::max(0, (int)log_.size() - log_rows));
        int end = (int)log_.size() - scroll_, begin = std::max(0, end - log_rows);
        for (int i = 0; i < log_rows - (end - begin); i++) lines.push_back("");
        for (int i = begin; i < end; i++) {
            auto& [kind, text] = log_[i];
            const char* sgr = kind == USER ? "1" : kind == REMOTE ? "36" : kind == ERROR ? "31" : "";
            lines.push_back(Row{W}.add(text, sgr).s);
        }

        // input box
        std::string hint = scroll_ ? " scrolled · Ctrl+PgDn " : prompt_ ? " Enter runs · Esc cancels " : " ^ keys · Tab view · PgUp/PgDn pattern · Ctrl+PgUp/PgDn log · help · quit ";
        lines.push_back("\x1b[2m╭" + repeat("─", W - 2) + "╮\x1b[0m");
        int room = W - 6;
        int cur = u8len(input_.substr(0, cursor_));
        int skip = std::max(0, cur - room);
        std::string vis = input_;
        for (int i = 0; i < skip; i++) vis = vis.substr(u8cut(vis, 1).size());
        Row in{W};
        in.add("│", "2").add(" > ", "1").add(u8cut(vis, room)).pad(W - 1).add("│", "2");
        lines.push_back(in.s);
        int dashes = std::max(0, W - 2 - u8len(hint) - 1);
        lines.push_back("\x1b[2m╰" + repeat("─", dashes) + hint + "─╯\x1b[0m");
        place = "\x1b[" + std::to_string(H - 1) + ";" + std::to_string(5 + cur - skip) + "H\x1b[?25h";
    } else {  // the console is folded: what the cursor is on, then one line for the last message or what is being typed
        while ((int)lines.size() < H - 2 - info_rows_) lines.push_back("");
        std::string hint = prompt_ ? " Enter runs · Esc cancels " : " ^ console · Tab view · PgUp/PgDn pattern · arrows move (Shift: far, Ctrl: select) · Enter menu ";
        lines.push_back("\x1b[2m──" + hint + repeat("─", std::max(0, W - 2 - u8len(hint))) + "\x1b[0m");
        auto info = info_rows_ ? info_lines() : std::vector<std::string>{};
        for (int i = 0; i < info_rows_; i++) lines.push_back(i < (int)info.size() ? Row{W}.add(i ? "  " + info[i] : info[i], i ? "2" : "1").s : "");
        if (prompt_) {
            int room = W - 4, cur = u8len(input_.substr(0, cursor_)), skip = std::max(0, cur - room);
            std::string vis = input_;
            for (int i = 0; i < skip; i++) vis = vis.substr(u8cut(vis, 1).size());
            lines.push_back(Row{W}.add(" > ", "1").add(u8cut(vis, room)).s);
            place = "\x1b[" + std::to_string(H) + ";" + std::to_string(4 + cur - skip) + "H\x1b[?25h";
        } else if (!log_.empty()) {
            auto& [kind, text] = log_.back();
            lines.push_back(Row{W}.add(text, kind == USER ? "1" : kind == REMOTE ? "36" : kind == ERROR ? "31" : "").s);
        }
    }

    for (int i = 0; i < (int)lines.size() && i < H; i++) out += lines[i] + "\x1b[K" + (i < H - 1 ? "\r\n" : "");
    if (popup_.open) draw_popup(W, H, out);
    if (env_.open) draw_envelope(W, H, rt, out);
    if (grid_.open) draw_grid(W, H, out);
    out += place;
    for (size_t off = 0; off < out.size();) {
        ssize_t w = write(1, out.data() + off, out.size() - off);
        if (w <= 0) break;
        off += w;
    }
}

void Tui::refilter() {
    std::string f = lower(popup_.filter);
    popup_.shown.clear();
    for (size_t i = 0; i < popup_.items.size(); i++)
        if (f.empty() || lower(popup_.items[i].label + " " + popup_.items[i].info).find(f) != std::string::npos) popup_.shown.push_back((int)i);
    popup_.sel = popup_.top = 0;
}

// Backspace, Del or 0 on a value in a menu: back to its default. False if the item has none.
bool Tui::reset_item() {
    if (popup_.sel >= (int)popup_.shown.size()) return false;
    auto& it = popup_.items[popup_.shown[popup_.sel]];
    if (it.reset.empty()) return false;
    done_.push_back(it.reset);
    refresh_menu_ = true;
    return true;
}

// Enter after typing a number in a menu: it is the value of the selected item. The menu stays.
void Tui::set_typed_value() {
    if (popup_.sel < (int)popup_.shown.size()) done_.push_back(popup_.items[popup_.shown[popup_.sel]].cmd + popup_.filter);
    popup_.filter.clear();
    popup_.typing_value = false;
    refresh_menu_ = true;
}

void Tui::choose() {
    popup_.open = false;  // (a menu pushed for a submenu is opened again when coming back)
    if (popup_.sel >= (int)popup_.shown.size()) return;
    auto& it = popup_.items[popup_.shown[popup_.sel]];
    if (it.sub) {  // opens the next menu, which replaces this one
        auto sub = it.sub;
        menu_stack_.push_back(popup_);
        menu_stack_.back().open = true;
        in_sub_ = true;
        sub();
        in_sub_ = false;
        return;
    }
    if (it.edit) prompt(it.cmd);
    else done_.push_back(it.cmd);
}

// The menu again with the model's current values; the selection and filter stay.
void Tui::refresh_menu() {
    if (!popup_.open || !popup_.rebuild) return;
    Popup old = popup_;
    in_sub_ = true;
    old.rebuild();
    in_sub_ = false;
    popup_.filter = old.filter;
    popup_.typing_value = old.typing_value;
    if (!popup_.typing_value) refilter();
    popup_.sel = std::clamp(old.sel, 0, std::max(0, (int)popup_.shown.size() - 1));
    popup_.top = old.top;
}

void Tui::open_menu(const std::string& title, std::vector<Popup::Item> items, const std::string& current, int x, int y, const std::string& filter) {
    if (!in_sub_) menu_stack_.clear();
    popup_ = {};
    popup_.open = true;
    popup_.title = title;
    popup_.items = std::move(items);
    popup_.ax = x, popup_.ay = y;
    popup_.filter = filter;
    refilter();
    if (popup_.shown.empty() && !filter.empty()) popup_.filter.clear(), refilter();  // a filter that finds nothing is no help
    for (size_t i = 0; i < popup_.shown.size(); i++)
        if (popup_.items[popup_.shown[i]].label == current) popup_.sel = (int)i;
}

namespace {
std::string quoted(const std::string& s) { return "\"" + s + "\""; }

// The samples a track's name selects (its default filter): those with the name in the file name, any case.
// All of them if there is none.
std::vector<std::string> samples_for(const std::string& track, std::vector<std::string> names) {
    std::vector<std::string> hit;
    for (auto& n : names)
        if (lower(n).find(lower(track)) != std::string::npos) hit.push_back(n);
    return hit.empty() ? names : hit;
}

// An LFO rate one step faster (dir > 0) or slower: note values along 1/32 .. 8 bars (keeping t and d), free
// rates by 0.1 hz (coarse: whole hz, fine: 0.01). Coarse on note values takes 4 steps. "" if it stays.
std::string step_rate(const std::string& r, int dir, int grain) {
    if (r.ends_with("hz")) {
        double hz = atof(r.c_str()), v = grain > 0 ? snap_step(hz, 1, dir) : hz + dir * (grain < 0 ? 0.01 : 0.1);
        v = std::max(grain < 0 ? 0.01 : 0.1, std::round(v * 100) / 100);
        return fmt(v, 2) + "hz";
    }
    static const std::vector<std::string> notes = {"8", "4", "2", "1", "1/2", "1/4", "1/8", "1/16", "1/32"};  // slow to fast
    std::string suffix = !r.empty() && (r.back() == 't' || r.back() == 'd') ? r.substr(r.size() - 1) : "";
    auto at = std::find(notes.begin(), notes.end(), r.substr(0, r.size() - suffix.size()));
    if (at == notes.end()) return "";
    int to = std::clamp((int)(at - notes.begin()) + dir * (grain > 0 ? 4 : 1), 0, (int)notes.size() - 1);
    return to == at - notes.begin() ? "" : notes[to] + suffix;
}

// A sample as the menu names it: without the extension where that is unambiguous.
std::string menu_name(const std::string& sample, const std::vector<std::string>& names) {
    std::string base = sample.substr(0, sample.rfind('.'));
    return std::find(names.begin(), names.end(), base) != names.end() ? base : sample;
}
}

// Click on a track's name: its sample, instrument or MIDI channel.
void Tui::name_menu(int n, int x, int y) {
    auto& t = geo_.info[n - 1];
    std::string track = "track " + std::to_string(n);
    std::vector<Popup::Item> items;
    std::string current, title = t.name + " · ";
    if (t.kind == "midi") {
        for (int c = 1; c <= 16; c++) items.push_back({"channel " + std::to_string(c), "", track + " midi " + std::to_string(c)});
        current = "channel " + std::to_string(t.channel);
        title += "MIDI channel";
    } else if (t.kind == "synth") {
        for (auto& [name, info] : choices ? choices("instrument") : std::vector<std::pair<std::string, std::string>>{})
            items.push_back({name, info, track + " synth " + name});
        current = t.fx.empty() ? "" : t.fx[0].first;
        title += "instrument";
    } else {  // the parts of a sample track; the samples themselves are one level down
        std::vector<Popup::Item> opts;
        for (auto& [name, info] : choices ? choices("sample") : std::vector<std::pair<std::string, std::string>>{})
            opts.push_back({name, info, track + " sample " + quoted(name)});
        std::vector<std::string> names;
        for (auto& it : opts) names.push_back(it.label);
        std::string sample = menu_name(t.sample, names);
        Popup::Item pick{"sample…", sample, ""};
        pick.sub = [this, title = t.name + " · sample", opts, sample, x, y, name = t.name] { open_menu(title, opts, sample, x, y, name); };
        items.push_back(std::move(pick));
        Popup::Item env{"envelope…", t.env.bypass ? "bypassed" : "attack, decay, sustain, release of each hit", ""};
        env.sub = [this, n] { open_envelope(n); };
        items.push_back(std::move(env));
        title += "track";
    }
    items.push_back({t.free ? "● free" : "  free", "its own length, ignores the loop", track + " free " + (t.free ? "off" : "on")});
    if (!items.empty()) open_menu(title, std::move(items), current, x, y);
}

// Click on the current pattern: all patterns, to add or duplicate one.
void Tui::pattern_menu(int x, int y) {
    std::vector<Popup::Item> items;
    for (size_t i = 0; i < geo_.patterns_info.size(); i++) {
        auto& [name, bars] = geo_.patterns_info[i];
        items.push_back({std::to_string(i + 1) + " " + name, std::to_string(bars) + (bars > 1 ? " bars" : " bar"), "switch " + std::to_string(i + 1)});
    }
    std::string current = items[geo_.cur].label;
    items.push_back({"+ new pattern", "empty", "pattern add"});
    items.push_back({"+ duplicate", "copy of the current", "pattern dup"});
    open_menu("patterns", std::move(items), current, x, y);
}

// Click on an effect: its params (choosing one asks for the value in the console), then bypass, remove and replace;
// on a synth's instrument: its params and the instrument. On the "+": add an effect. A plugin with param groups opens its
// grid instead (`menu`: the menu anyway, m in the grid).
void Tui::fx_menu(const FxHit& f, int x, int y, bool menu) {
    bool master = f.track < 0;
    std::string pre = master ? "master fx " : "track " + std::to_string(f.track) + " fx ";
    auto& chain = master ? geo_.master_fx : geo_.info[f.track - 1].fx;
    auto list = [&](const std::string& kind) { return choices ? choices(kind) : std::vector<std::pair<std::string, std::string>>{}; };
    std::vector<Popup::Item> items;
    if (f.idx < 0) {
        for (auto& [name, info] : list("effect")) items.push_back({name, info, pre + "add " + name});
        open_menu("add effect", std::move(items), "", x, y);
        return;
    }
    std::string pos = std::to_string(f.idx + 1), count = std::to_string(chain.size());
    if (!menu && fx_grid && !fx_grid(master ? "master" : std::to_string(f.track), pos).cells.empty()) return open_grid(f.track, f.idx + 1, x, y);
    bool instrument = !master && f.idx == 0 && geo_.info[f.track - 1].kind == "synth";
    for (auto& [name, info] : list("fx " + (master ? std::string("master") : std::to_string(f.track)) + " " + pos)) {
        items.push_back({name, info, pre + pos + " " + name + " ", true});
        items.back().step = [this, what = std::string("fx ") + (master ? "master" : std::to_string(f.track)) + " " + pos + " " + name, cmd = pre + pos + " " + name + " "](int dir, int grain) -> std::string {
            std::string v = step_value ? step_value(what, std::nan(""), dir, grain) : "";
            return v.empty() ? "" : cmd + v;
        };
        if (std::string d = default_for ? default_for("fx " + std::string(master ? "master" : std::to_string(f.track)) + " " + pos + " " + name) : ""; !d.empty())
            items.back().reset = pre + pos + " " + name + " " + d;
    }
    auto submenu = [&](const std::string& label, const std::string& info, const std::string& title, std::vector<Popup::Item> opts, const std::string& current) {
        Popup::Item it{label, info, ""};
        it.sub = [this, title, opts, current, x, y] { open_menu(title, opts, current, x, y); };
        items.push_back(std::move(it));
    };
    std::vector<Popup::Item> opts{{"save…", "all params under a name", pre + pos + " preset save ", true}};
    for (auto& [name, info] : list("preset " + (master ? std::string("master") : std::to_string(f.track)) + " " + pos)) opts.push_back({name, "load", pre + pos + " preset load " + name});
    submenu("presets…", "save and load", chain[f.idx].first + " · presets", opts, "");
    opts.clear();
    if (instrument) {
        for (auto& [name, info] : list("instrument")) opts.push_back({name, info, "track " + std::to_string(f.track) + " synth " + name});
        submenu("instrument…", "change it", chain[0].first + " · instrument", opts, chain[0].first);
    } else {
        bool off = chain[f.idx].second;
        items.push_back({off ? "switch on" : "bypass", "", pre + pos + " bypass " + (off ? "off" : "on")});
        items.push_back({"remove", "", pre + "rm " + pos});
        for (auto& [name, info] : list("effect"))  // add at the end, drop the old one, move the new one into its place
            opts.push_back({name, info, pre + "add " + name + " ; " + pre + "rm " + pos + " ; " + pre + "move " + count + " " + pos});
        submenu("replace…", "with another effect", chain[f.idx].first + " · replace", opts, "");
    }
    open_menu(chain[f.idx].first, std::move(items), "", x, y);
    popup_.rebuild = [this, f, x, y] { fx_menu(f, x, y, true); };
}

// An LFO's menus: the name (everything), the shape and rate (its settings), the routes. Alt+Up/Down changes the
// value under the selection, Shift in bigger steps; Enter types it.
void Tui::lfo_menu(int i, int part, int x, int y) {
    if (i < 0 || i >= (int)geo_.lfos.size()) return;
    auto& l = geo_.lfos[i];
    std::string pre = "lfo " + l.name + " ";
    static const std::vector<std::string> shapes = {"sine", "tri", "saw", "sawdown", "square", "random"};
    std::vector<Popup::Item> items;
    if (part != 2) {
        std::vector<Popup::Item> opts, tracks{{"off", "", pre + "trigger off"}};
        for (auto& sh : shapes) opts.push_back({sh, "", pre + "shape " + sh});
        for (auto& t : geo_.info) tracks.push_back({t.name, "restart on each hit", pre + "trigger " + t.name});
        std::string trig = l.trigger.empty() ? "off" : l.trigger;
        auto submenu = [&](const std::string& label, const std::string& info, std::vector<Popup::Item> sub, const std::string& current) -> Popup::Item& {
            Popup::Item it{label, info, ""};
            std::string title = l.name + " · " + label;
            it.sub = [this, title, sub, current, x, y] { open_menu(title, sub, current, x, y); };
            items.push_back(std::move(it));
            return items.back();
        };
        auto choice = [&](const std::string& cmd, const std::vector<std::string>& all, const std::string& cur) {  // Alt+Up/Down walks the list
            return [cmd, all, cur](int dir, int) {
                int to = std::clamp((int)(std::find(all.begin(), all.end(), cur) - all.begin()) + dir, 0, (int)all.size() - 1);
                return all[to] == cur ? "" : cmd + all[to];
            };
        };
        submenu("shape", l.shape, opts, l.shape).step = [pre, cur = l.shape](int dir, int) {
            int to = std::clamp((int)(std::find(shapes.begin(), shapes.end(), cur) - shapes.begin()) + dir, 0, (int)shapes.size() - 1);
            return shapes[to] == cur ? "" : pre + "shape " + shapes[to];
        };
        items.push_back({"rate", l.rate, pre + "rate ", true});
        items.back().reset = pre + "rate " + LfoModel{}.rate;
        items.back().step = [pre, r = l.rate](int dir, int grain) {
            std::string n = step_rate(r, dir, grain);
            return n.empty() ? "" : pre + "rate " + n;
        };
        items.push_back({"depth", fmt(l.depth), pre + "depth ", true});
        items.back().reset = pre + "depth " + fmt(LfoModel{}.depth);
        items.back().step = [pre, d = l.depth](int dir, int grain) {
            double v = std::clamp(std::round((grain > 0 ? snap_step(d, 0.1, dir) : d + dir * (grain < 0 ? 0.001 : 0.01)) * 1000) / 1000, 0.0, 1.0);
            return v == d ? "" : pre + "depth " + fmt(v, 3);
        };
        items.push_back({"phase", fmt(l.phase) + "°", pre + "phase ", true});
        items.back().reset = pre + "phase " + fmt(LfoModel{}.phase);
        items.back().step = [pre, p = l.phase](int dir, int grain) {
            double v = grain > 0 ? snap_step(p, 10, dir) : p + dir * (grain < 0 ? 0.1 : 1);
            return pre + "phase " + fmt(std::fmod(std::fmod(v, 360) + 360, 360), 1);
        };
        items.push_back({"polarity", l.uni ? "uni 0..1" : "bi -1..1", pre + "polarity " + (l.uni ? "bi" : "uni")});
        items.back().step = choice(pre + "polarity ", {"bi", "uni"}, l.uni ? "uni" : "bi");
        items.push_back({"reset", l.reset ? "on: restarts every loop" : "off", pre + "reset " + (l.reset ? "off" : "on")});
        items.back().step = choice(pre + "reset ", {"off", "on"}, l.reset ? "on" : "off");
        items.push_back({"oneshot", l.oneshot ? "on: one cycle per restart" : "off", pre + "oneshot " + (l.oneshot ? "off" : "on")});
        items.back().step = choice(pre + "oneshot ", {"off", "on"}, l.oneshot ? "on" : "off");
        std::vector<std::string> trigs{"off"};
        for (auto& t : geo_.info) trigs.push_back(t.name);
        submenu("trigger", trig, tracks, trig).step = choice(pre + "trigger ", trigs, trig);
    }
    if (part != 1) {
        for (auto& [target, amount] : l.routes) {
            items.push_back({"→ " + target, fmt(amount), pre + "to " + target + " ", true, pre + "unmap " + target});
            items.back().step = [pre, target = target, a = (double)amount](int dir, int grain) {
                double step = std::max(0.1, std::fabs(a) / 20.0);
                double v = grain > 0 ? snap_step(a, std::pow(10, std::floor(std::log10(std::max(std::fabs(a), 1.0)))), dir) : a + dir * step * (grain < 0 ? 0.1 : 1);
                return pre + "to " + target + " " + fmt(v, grain < 0 ? 3 : 2);
            };
        }
        items.push_back({"+ route", "type the target and amount", pre + "to ", true});
    }
    if (part == 0) items.push_back({"remove", "", "lfo rm " + l.name});
    open_menu(part == 2 ? l.name + " · routes" : "lfo " + l.name, std::move(items), "", x, y);
    popup_.rebuild = [this, i, part, x, y] { lfo_menu(i, part, x, y); };
}

// Click on "free": the tracks, ● = runs free; choosing one switches it.
void Tui::free_menu(int x, int y) {
    std::vector<Popup::Item> items;
    for (size_t i = 0; i < geo_.info.size(); i++) {
        auto& t = geo_.info[i];
        items.push_back({(t.free ? "● " : "  ") + t.name, t.free ? "free" : "", "track " + std::to_string(i + 1) + " free " + (t.free ? "off" : "on")});
    }
    open_menu("free tracks", std::move(items), "", x, y);
}

// ---------------------------------------------------------------- keyboard cursor

bool Tui::escape() {
    if (env_.open) return env_.open = false, true;
    if (grid_.open) return grid_.editing ? grid_.editing = false : grid_.open = false, true;
    if (popup_.open && popup_.typing_value) return popup_.typing_value = false, popup_.filter.clear(), refilter(), true;  // only the typing ends
    if (popup_.open) return popup_.open = false, true;
    if (prompt_) return prompt_ = false, input_.clear(), cursor_ = 0, true;
    if (console_) return console_ = false, true;  // like ^
    return console_ = true;  // nothing to close: Esc opens the console
}

// One line to type in place of the message line (a value, the rest of a command); Enter runs it, Esc cancels.
void Tui::prompt(const std::string& text) {
    prompt_ = true;
    input_ = text;
    cursor_ = input_.size();
}

void Tui::emit(const std::vector<std::string>& cmds) {
    std::string line;
    for (auto& c : cmds) line += (line.empty() ? "" : " ; ") + c;
    if (!line.empty()) done_.push_back(line);  // one line: one undo step
}

// Back to a cell that exists (a track or an effect may be gone, a pattern shorter).
void Tui::fix_cursor() {
    cur_ = place(cur_.row, cur_.kind, cur_.idx);
    anchor_ = place(anchor_.row, anchor_.kind, anchor_.idx);
}

// Rows: the header, the tracks, the LFOs, the master. Track number, 0 = header, -1 = master, -2 = an LFO.
int Tui::section_of(int row) const {
    int t = row_track(row);
    return t == 0 ? 0 : t == -2 ? 3 : t == -1 ? 4 : geo_.info[t - 1].free ? 2 : 1;
}

int Tui::far_row(int row, int dy) const {
    int last = (int)(geo_.order.size() + geo_.lfos.size()) + 1, sec = section_of(row), s0 = row, s1 = row;
    while (s0 > 0 && section_of(s0 - 1) == sec) s0--;
    while (s1 < last && section_of(s1 + 1) == sec) s1++;
    if (s1 - s0 + 1 >= 10) return row + dy * 10;
    if (dy > 0) return s1 < last ? s1 + 1 : row;
    if (row > s0 || s0 == 0) return s0;
    int p = s0 - 1;
    while (p > 0 && section_of(p - 1) == section_of(p)) p--;
    return p;
}

int Tui::row_track(int row) const {
    int tracks = (int)geo_.order.size();
    return row <= 0 ? 0 : row <= tracks ? geo_.order[row - 1] : row <= tracks + (int)geo_.lfos.size() ? -2 : -1;
}

// The cell nearest to (kind, idx) in a row: moving up or down keeps the column where the row has it.
Tui::Cur Tui::place(int row, Cur::Kind k, int idx) const {
    row = std::clamp(row, 0, (int)(geo_.order.size() + geo_.lfos.size()) + 1);
    int t = row_track(row);
    if (t == -2) return {row, Cur::LFO, k == Cur::LFO ? std::clamp(idx, 0, 2) : 0};
    if (t == 0) return {row, k == Cur::TEMPO || k == Cur::BARS ? k : Cur::PATTERN, 0};
    if (t < 0) return k == Cur::FX ? Cur{row, k, std::clamp(idx, 0, (int)geo_.master_fx.size())} : Cur{row, Cur::GAIN, 0};
    int n = geo_.nsteps[t - 1];
    if (k == Cur::STEP && n > 0) return {row, k, std::clamp(idx, 0, n - 1)};
    if (k == Cur::FX) return {row, k, std::clamp(idx, 0, (int)geo_.info[t - 1].fx.size())};
    return {row, k == Cur::GAIN ? k : Cur::NAME, 0};
}

// All cells of a row, left to right.
std::vector<Tui::Cur> Tui::cells(int row) const {
    int t = row_track(row);
    if (t == 0) return {{row, Cur::PATTERN, 0}, {row, Cur::TEMPO, 0}, {row, Cur::BARS, 0}};
    if (t == -2) return {{row, Cur::LFO, 0}, {row, Cur::LFO, 1}, {row, Cur::LFO, 2}};  // name, shape and rate, routes
    std::vector<Cur> r;
    if (t > 0) r.push_back({row, Cur::NAME, 0});
    r.push_back({row, Cur::GAIN, 0});
    for (int i = 0; t > 0 && i < geo_.nsteps[t - 1]; i++) r.push_back({row, Cur::STEP, i});
    int fx = t > 0 ? (int)geo_.info[t - 1].fx.size() : (int)geo_.master_fx.size();
    for (int i = 0; i <= fx; i++) r.push_back({row, Cur::FX, i});
    return r;
}

std::array<int, 4> Tui::sel_rect() const {
    Cur a = anchor_.kind == Cur::STEP ? anchor_ : cur_;
    return {std::min(a.row, cur_.row), std::max(a.row, cur_.row), std::min(a.idx, cur_.idx), std::max(a.idx, cur_.idx)};
}

int Tui::mark_of(Cur::Kind k, int row, int idx) const {
    if (geo_.song) return 0;
    if (cur_.kind == k && cur_.row == row && cur_.idx == idx) return 1;
    if (k == Cur::STEP && cur_.kind == Cur::STEP && anchor_.kind == Cur::STEP) {
        auto [r0, r1, s0, s1] = sel_rect();
        if (row >= r0 && row <= r1 && idx >= s0 && idx <= s1) return 2;
    }
    return 0;
}

std::string Tui::step_text(int track, int step) const {
    auto& tx = geo_.texts[track - 1];
    return tx.empty() ? "." : tx[step % tx.size()];
}

void Tui::move(int dx, int dy, bool select, bool far) {
    if (geo_.song) {  // the selection is bars of one row
        int n = far ? 4 : 1;
        if (dx && song_label_) song_label_ = dx < 0;
        else if (dx < 0 && song_cur_bar_ == 0 && auto_row() >= 0) song_label_ = true;
        else if (dx) song_cur_bar_ = std::clamp(song_cur_bar_ + dx * n, 0, MAX_SONG_BARS - 1);
        if (dy) song_cur_row_ = std::clamp(song_cur_row_ + dy * n, 0, std::max(0, geo_.patterns + (int)geo_.autos.size()));
        if (!select || dy) song_anchor_ = song_cur_bar_;
        song_follow_ = true;
        return;
    }
    Cur to = cur_;
    int t = row_track(cur_.row);
    if (select && far && dx && cur_.kind == Cur::STEP && t > 0) {  // whole blocks: 16 steps to the right; up and down stay one row
        int last = geo_.nsteps[t - 1] - 1;
        to.idx = std::clamp(dx > 0 ? (cur_.idx % 16 == 15 ? cur_.idx + 16 : cur_.idx | 15) : (cur_.idx % 16 == 0 ? cur_.idx - 16 : cur_.idx & ~15), 0, last);
    } else if (dx) {
        auto c = cells(cur_.row);
        auto it = std::find(c.begin(), c.end(), cur_);
        if (it == c.end()) return;
        int last = (int)c.size() - 1, i = (int)(it - c.begin());
        if (!far) {
            to = c[std::clamp(i + dx, 0, last)];
            if (dx < 0 && i == 0 && !select) to = c[last];  // one more to the left of the first cell: the last, on a track the effects
            if (dx > 0 && i == last && !select) to = c[0];  // and the other way round
        } else {  // to the start of the next or this cell group: 16 steps, the effects, a single cell
            auto start = [&](const Cur& k) { return k.kind == Cur::STEP ? k.idx % 16 == 0 : k.kind == Cur::FX ? k.idx == 0 : true; };
            // A Shift jump into the steps, followed at once by another (Shift still held; the terminal does not tell),
            // goes through them to the next part. After a pause it is a jump within the steps again.
            auto now = std::chrono::steady_clock::now();
            bool through = shift_in_.on && shift_in_.at == cur_ && now - shift_in_.t < std::chrono::milliseconds(600);
            int j = std::clamp(i + dx, 0, last);
            while (j > 0 && j < last && (!start(c[j]) || (through && c[j].kind == Cur::STEP))) j += dx;
            to = c[j];
            shift_in_ = {cur_.kind != Cur::STEP && to.kind == Cur::STEP, to, now};
        }
    } else {
        to = place(far && !select ? far_row(cur_.row, dy) : cur_.row + dy, cur_.kind, cur_.idx);
    }
    if (select && (cur_.kind != Cur::STEP || to.kind != Cur::STEP)) return;  // only steps can be selected
    cur_ = to;
    if (!select) anchor_ = cur_;
    follow_cursor_ = true;
}

// The selected steps as (track number, step).
std::vector<std::pair<int, int>> Tui::selected_steps() const {
    std::vector<std::pair<int, int>> r;
    if (cur_.kind != Cur::STEP) return r;
    auto [r0, r1, s0, s1] = sel_rect();
    for (int row = r0; row <= r1; row++)
        for (int t = row_track(row), s = s0; t > 0 && s <= std::min(s1, geo_.nsteps[t - 1] - 1); s++) r.emplace_back(t, s);
    return r;
}

// x, .: set or clear the selected steps (or the selected song bars).
void Tui::set_key(const std::string& sym) {
    bool on = sym != ".";
    std::vector<std::string> cmds;
    if (geo_.song && song_cur_row_ >= geo_.patterns) {  // an automation: a point at the cursor bar (on the curve), or none
        int i = auto_row();
        if (i >= 0 && !song_label_) {
            auto& a = geo_.autos[i];
            std::string at = fmt(song_cur_bar_ + 1, 0);
            bool has = std::any_of(a.pts.begin(), a.pts.end(), [&](auto& p) { return p.bar == song_cur_bar_ + 1; });
            if (on && !has) cmds.push_back("auto " + a.name + " set " + at + " " + fmt(auto_at(a, song_cur_bar_ + 1), a.hi - a.lo < 10 ? 3 : 2));
            if (!on && has) cmds.push_back("auto " + a.name + " rm " + at);
        }
    } else if (geo_.song) {
        std::string bars = std::to_string(std::min(song_cur_bar_, song_anchor_) + 1) + " " + std::to_string(std::max(song_cur_bar_, song_anchor_) + 1);
        cmds.push_back(on ? "song set " + std::to_string(song_cur_row_ + 1) + " " + bars : "song rm " + bars);
    } else if (cur_.kind == Cur::STEP) {
        auto [r0, r1, s0, s1] = sel_rect();
        for (int row = r0; row <= r1; row++) {
            int tr = row_track(row), last = std::min(s1, geo_.nsteps[tr - 1] - 1);
            if (last >= s0)
                cmds.push_back("track " + std::to_string(tr) + " step " + std::to_string(s0 + 1) + (last > s0 ? "-" + std::to_string(last + 1) : "") + " " + sym);
        }
    }
    emit(cmds);
}

// Alt+Left/Right on an effect: it swaps places with its neighbour and the cursor goes along.
// (The instrument of a synth track stays first.)
void Tui::fx_move(int dir) {
    int owner = row_track(cur_.row);
    if (owner <= 0 && owner != -1) return;
    auto& chain = owner < 0 ? geo_.master_fx : geo_.info[owner - 1].fx;
    int first = owner > 0 && geo_.info[owner - 1].kind == "synth", to = cur_.idx + dir;
    if (cur_.idx < first || cur_.idx >= (int)chain.size() || to < first || to >= (int)chain.size()) return;
    emit({(owner < 0 ? "master fx move " : "track " + std::to_string(owner) + " fx move ") + std::to_string(cur_.idx + 1) + " " + std::to_string(to + 1)});
    cur_.idx = to;
    anchor_ = cur_;
}

// m, s on an effect: bypass it; solo it, i.e. bypass all the others of the chain (again: bring them back).
// (The instrument of a synth track stays as it is.)
void Tui::fx_switch(int owner, int idx, bool solo) {
    auto& chain = owner < 0 ? geo_.master_fx : geo_.info[owner - 1].fx;
    if (idx < 0 || idx >= (int)chain.size()) return;
    int first = owner > 0 && geo_.info[owner - 1].kind == "synth";  // chain[0] is the instrument
    std::string pre = owner < 0 ? "master fx " : "track " + std::to_string(owner) + " fx ";
    std::vector<bool> off(chain.size());
    for (size_t i = 0; i < chain.size(); i++) off[i] = chain[i].second;
    if (!solo) off[idx] = !off[idx];
    else {
        bool soloed = !off[idx];
        for (int i = first; i < (int)chain.size(); i++)
            if (i != idx && !off[i]) soloed = false;
        for (int i = first; i < (int)chain.size(); i++) off[i] = i != idx && !soloed;
        off[idx] = false;
    }
    std::vector<std::string> cmds;
    for (size_t i = 0; i < chain.size(); i++)
        if (off[i] != chain[i].second) cmds.push_back(pre + std::to_string(i + 1) + " bypass " + (off[i] ? "on" : "off"));
    emit(cmds);
}

// m, s: mute or solo the track under the cursor (on an effect: bypass or solo it).
void Tui::mute_key(bool solo) {
    int t = row_track(cur_.row);
    if (geo_.song) return;
    if (cur_.kind == Cur::FX && (t > 0 || t == -1)) return fx_switch(t, cur_.idx, solo);
    if (t <= 0) return;
    auto& i = geo_.info[t - 1];
    emit({"track " + std::to_string(t) + (solo ? (i.solo ? " unsolo" : " solo") : (i.mute ? " unmute" : " mute"))});
}

// Enter: the menu or the line to type for the cell.
void Tui::enter_key() {
    if (geo_.song) {
        if (int i = auto_row(); i >= 0) song_label_ ? auto_target_menu(i, cx_, cy_) : auto_menu(i, song_cur_bar_ + 1, cx_, cy_);
        else if (song_cur_row_ >= geo_.patterns) auto_add_menu(cx_, cy_);
        return;
    }
    int t = row_track(cur_.row);
    switch (cur_.kind) {
    case Cur::PATTERN: pattern_menu(cx_, cy_); break;
    case Cur::TEMPO: prompt("tempo "); break;
    case Cur::BARS: prompt("loop "); break;
    case Cur::NAME: name_menu(t, cx_, cy_); break;
    case Cur::GAIN: prompt(t > 0 ? "track " + std::to_string(t) + " gain " : "master gain "); break;
    case Cur::STEP: lock_menu(cx_, cy_); break;
    case Cur::LFO: lfo_menu(cur_.row - (int)geo_.order.size() - 1, cur_.idx, cx_, cy_); break;
    case Cur::FX: {
        int n = t > 0 ? (int)geo_.info[t - 1].fx.size() : (int)geo_.master_fx.size();
        fx_menu({cy_, cx_, cx_, t, cur_.idx < n ? cur_.idx : -1}, cx_, cy_);
    }
    }
}

// Backspace, Del: clear the selected steps or bars, remove an effect.
void Tui::clear_key() {
    std::vector<std::string> cmds;
    int t = row_track(cur_.row);
    if (geo_.song && song_cur_row_ >= geo_.patterns) {
        if (auto_row() >= 0) return set_key(".");
    } else if (geo_.song) {
        cmds.push_back("song rm " + std::to_string(std::min(song_cur_bar_, song_anchor_) + 1) + " " + std::to_string(std::max(song_cur_bar_, song_anchor_) + 1));
    } else if (cur_.kind == Cur::STEP) {
        auto [r0, r1, s0, s1] = sel_rect();
        for (int row = r0; row <= r1; row++) {
            int tr = row_track(row), last = std::min(s1, geo_.nsteps[tr - 1] - 1);
            if (last >= s0)
                cmds.push_back("track " + std::to_string(tr) + " step " + std::to_string(s0 + 1) + (last > s0 ? "-" + std::to_string(last + 1) : "") + " .");
        }
    } else if (cur_.kind == Cur::FX) {
        auto& chain = t < 0 ? geo_.master_fx : geo_.info[t - 1].fx;
        if (cur_.idx < (int)chain.size())
            cmds.push_back((t < 0 ? "master fx rm " : "track " + std::to_string(t) + " fx rm ") + std::to_string(cur_.idx + 1));
    }
    emit(cmds);
}

// 1-9: velocity of the selected steps, 0: a silent step (_); their other settings stay.
void Tui::digit_key(int d) {
    if (geo_.song || cur_.kind != Cur::STEP) return;
    std::vector<std::string> cmds;
    for (auto [t, s] : selected_steps()) {
        std::string x = step_text(t, s);
        cmds.push_back("track " + std::to_string(t) + " step " + std::to_string(s + 1) + " " + (d ? std::to_string(d) : "_") + (x[0] == '.' ? "" : x.substr(1)));
    }
    emit(cmds);
}

// Alt+Up/Down: more or fewer repeats [n] of the selected hits.
void Tui::repeat_key(int dir) {
    if (geo_.song || cur_.kind != Cur::STEP) return;
    std::vector<std::string> cmds;
    for (auto [t, s] : selected_steps()) {
        std::string x = bump_repeat(step_text(t, s), dir);
        if (!x.empty()) cmds.push_back("track " + std::to_string(t) + " step " + std::to_string(s + 1) + " " + x);
    }
    emit(cmds);
}

// Alt+Up/Down on the cell under the cursor.
void Tui::field_key(int dir, int grain) {
    if (geo_.song) return auto_step(dir, grain);
    if (cur_.kind == Cur::STEP) return repeat_key(dir);
    int t = row_track(cur_.row);
    std::string cmd;
    switch (cur_.kind) {
    case Cur::TEMPO: cmd = "tempo " + fmt(grain > 0 ? snap_step(geo_.bpm, 10, dir) : geo_.bpm + dir * (grain < 0 ? 0.1 : 1)); break;
    case Cur::PATTERN:
        if (geo_.cur + dir >= 0 && geo_.cur + dir < geo_.patterns) cmd = "switch " + std::to_string(geo_.cur + dir + 1);
        break;
    case Cur::BARS: cmd = "loop " + std::to_string(std::max(1, grain > 0 ? (int)snap_step(geo_.bars, 4, dir) : geo_.bars + dir)); break;
    case Cur::GAIN: {
        double g = t > 0 ? geo_.info[t - 1].gain_db : geo_.master_db;
        cmd = (t > 0 ? "track " + std::to_string(t) + " gain " : "master gain ") + fmt(grain > 0 ? snap_step(g, 5, dir) : g + dir * (grain < 0 ? 0.1 : 0.5), 1);
        break;
    }
    case Cur::NAME: {
        auto& i = geo_.info[t - 1];
        std::string track = "track " + std::to_string(t);
        if (i.kind == "midi") cmd = track + " midi " + std::to_string(std::clamp(i.channel + dir, 1, 16));
        else if (i.kind == "sample") {
            std::vector<std::string> names;
            for (auto& [name, info] : choices ? choices("sample") : std::vector<std::pair<std::string, std::string>>{}) names.push_back(name);
            names = samples_for(i.name, names);
            auto at = std::find(names.begin(), names.end(), menu_name(i.sample, names));
            int to = at == names.end() ? (dir > 0 ? 0 : (int)names.size() - 1) : (int)(at - names.begin()) + dir;
            if (to >= 0 && to < (int)names.size()) cmd = track + " sample " + quoted(names[to]);
        }
        break;
    }
    default: break;
    }
    if (!cmd.empty()) emit({cmd});
}

// Alt+Left/Right: microtiming of the selected hits earlier or later, 1% (Shift: 10%).
void Tui::nudge_key(int dir, bool coarse) {
    if (geo_.song || cur_.kind != Cur::STEP) return;
    std::vector<std::string> cmds;
    for (auto [t, s] : selected_steps()) {
        std::string x = bump_nudge(step_text(t, s), dir, coarse);
        if (!x.empty()) cmds.push_back("track " + std::to_string(t) + " step " + std::to_string(s + 1) + " " + x);
    }
    emit(cmds);
}

// Home and End go to the first and last step of the track. Arrows move the cursor, with Shift far (16 steps, 4 bars, a section of rows; not up/down while selecting; a second Shift jump right after one into the steps goes through them), with Ctrl they extend the selection;
// Alt+Up/Down changes the field (the repeats of a step, tempo, pattern, length, sample, MIDI channel, gain; Shift:
// round steps, Ctrl+Alt fine ones), Alt+Left/Right the microtiming. Not for synths and effects: a setting would be lost too fast.
bool Tui::cursor_key(const std::string& seq) {
    fix_cursor();
    auto is = [&](std::initializer_list<const char*> l) { return std::any_of(l.begin(), l.end(), [&](auto* x) { return seq == x; }); };
    if (seq == "\x1b[3~") return clear_key(), true;
    if (geo_.song && is({"\x1b[H", "\x1b[1~", "\x1bOH"})) return song_cur_bar_ = song_anchor_ = 0, song_follow_ = true, true;
    if (geo_.song && is({"\x1b[F", "\x1b[4~", "\x1bOF"})) return song_cur_bar_ = song_anchor_ = std::max(0, (int)geo_.song_bars.size() - 1), song_follow_ = true, true;
    bool home = is({"\x1b[H", "\x1b[1~", "\x1bOH", "\x1b[1;5H"}), end = is({"\x1b[F", "\x1b[4~", "\x1bOF", "\x1b[1;5F"});
    if (home || end) {  // the first or last step of the track (Ctrl: selecting up to it)
        int t = row_track(cur_.row);
        if (t <= 0) return true;
        bool select = seq.size() > 3 && seq[4] == '5' && cur_.kind == Cur::STEP;
        cur_ = {cur_.row, Cur::STEP, home ? 0 : geo_.nsteps[t - 1] - 1};
        if (!select) anchor_ = cur_;
        follow_cursor_ = true;
        return true;
    }
    char d = 0, mod = '1';
    if (seq.size() == 3 && seq.starts_with("\x1b[")) d = seq[2];
    else if (seq.size() == 6 && seq.starts_with("\x1b[1;")) d = seq[5], mod = seq[4];
    if (d < 'A' || d > 'D' || mod < '1' || mod > '8') return false;
    int dy = d == 'A' ? -1 : d == 'B' ? 1 : 0, dx = d == 'C' ? 1 : d == 'D' ? -1 : 0;
    bool shift = (mod - '1') & 1, alt = (mod - '1') & 2, ctrl = (mod - '1') & 4;  // the modifier is 1 + Shift 1 + Alt 2 + Ctrl 4
    if (alt) {
        if (dy) field_key(-dy, ctrl ? FINE : shift ? COARSE : NORMAL);  // Ctrl alone selects, with Alt it is fine
        else if (cur_.kind == Cur::FX) fx_move(dx);
        else nudge_key(dx, shift && !ctrl);
    } else {
        move(dx, dy, ctrl, shift);
    }
    return true;
}

namespace {

// What the symbols of a step's text mean, one line each: x:c3,e3(2)~10{50%}[4]{25%}.
std::vector<std::string> step_details(const std::string& t) {
    std::vector<std::string> r;
    if (t.empty() || t[0] == '.') return {"rest"};
    r.push_back(t[0] == 'X' ? "X  accent (velocity 9)" : t[0] == 'o' ? "o  ghost note: a hit that also applies the track's ghost lock (Enter, ghost lock)" : t[0] == '_' ? "_  silent step: no sound, but its locks, choke group and LFO triggers run, and held notes end" : isdigit((unsigned char)t[0]) ? std::string(1, t[0]) + "  velocity " + t[0] : "x  hit");
    bool repeated = false;
    for (size_t i = 1; i < t.size();) {
        char open = t[i];
        size_t end = open == '{' ? t.find('}', i) : open == '(' ? t.find(')', i) : open == '[' ? t.find(']', i) : t.find_first_of(":(~{[", i + 1);
        end = open == ':' || open == '~' ? (end == std::string::npos ? t.size() : end) : (end == std::string::npos ? t.size() : end + 1);
        std::string tok = t.substr(i, end - i), v = tok.substr(1, open == '~' || open == ':' ? std::string::npos : tok.size() - 2);
        if (open == ':') r.push_back(tok + "  note(s) of the hit, a chord with commas (none: the track's root note)");
        else if (open == '(') r.push_back(tok + "  length: sounds for that long (steps, 0.3, 50% or 120ms)");
        else if (open == '~') r.push_back(tok + "  microtiming: " + fmt(std::abs(atof(v.c_str()))) + "% of a 16th " + (atof(v.c_str()) < 0 ? "earlier" : "later"));
        else if (open == '[') r.push_back(tok + "  repeats: " + v + " hits within the step"), repeated = true;
        else if (open == '{') {
            std::string what = v.find('%') != std::string::npos ? "plays with a chance of " + v : "plays every " + v + (v == "2" ? "nd" : v == "3" ? "rd" : "th") + " time";
            r.push_back(tok + "  " + (repeated ? "the repeats: " : "condition: ") + what);
        }
        i = std::max(end, i + 1);
    }
    return r;
}

}  // namespace

// The track's ghost lock: vel and the params a ghost note (o) offsets; choosing one asks for the offset in the console.
void Tui::ghost_menu(int t, int x, int y) {
    auto& info = geo_.info[t - 1];
    std::string pre = "track " + std::to_string(t) + " ghost ";
    std::vector<Popup::Item> items;
    auto add = [&](const std::string& name, const std::string& info_text, const std::string& what, double offset, bool set) {
        std::string label = (set ? "● " : "  ") + name;
        items.push_back({label, info_text, pre + name + " ", true, set ? pre + name + " off" : ""});
        items.back().step = [this, what, cmd = pre + name + " ", offset](int dir, int grain) -> std::string {
            std::string v = step_value ? step_value(what, offset, dir, grain) : "";
            return v.empty() ? "" : cmd + v;
        };
        if (set || name == "vel") items.back().reset = pre + name + " 0";
    };
    auto unit = [&](const std::string& what) { return unit_for ? unit_for(what) : std::string(); };
    add("vel", "= " + with_unit(fmt(info.ghost_vel, 1), "%") + "  (percent points of the velocity; a hit x is 75%)", "ghost " + std::to_string(t) + " vel", info.ghost_vel, false);
    std::set<std::string> active;
    for (auto& [name, off] : info.ghost) {
        active.insert(name);
        add(name, (off > 0 ? "+" : "") + with_unit(fmt(off, 3), unit("ghost " + std::to_string(t) + " " + name)) + "  (added while a ghost note sounds)", "ghost " + std::to_string(t) + " " + name, off, true);
    }
    for (auto& [name, text] : choices ? choices("lock " + std::to_string(t)) : std::vector<std::pair<std::string, std::string>>{})
        if (!active.count(name)) add(name, text, "ghost " + std::to_string(t) + " " + name, 0, false);
    open_menu("ghost lock · " + info.name, std::move(items), "", x, y);
    popup_.rebuild = [this, t, x, y] { ghost_menu(t, x, y); };
}

// Enter on a step: its parameter locks (● = set here); choosing one asks for the value in the console.
void Tui::lock_menu(int x, int y) {
    int t = row_track(cur_.row);
    int from = anchor_.kind == Cur::STEP && anchor_.row == cur_.row ? std::min(anchor_.idx, cur_.idx) : cur_.idx;
    int to = anchor_.kind == Cur::STEP && anchor_.row == cur_.row ? std::max(anchor_.idx, cur_.idx) : cur_.idx;
    std::string pos = pos_str(from) + (to > from ? "-" + pos_str(to) : "");
    std::string pre = "track " + std::to_string(t) + " step " + std::to_string(from + 1) + (to > from ? "-" + std::to_string(to + 1) : "") + " ";
    int at = cur_.idx % std::max<int>(1, geo_.texts[t - 1].size());  // the pattern step; the pattern may be shorter than the loop
    std::vector<Popup::Item> items;
    std::set<std::string> active;
    for (auto& l : geo_.locks[t - 1])
        if (l.step == at) {
            active.insert(l.name);
            items.push_back({"● " + l.name, "= " + with_unit(fmt(l.value), unit_for ? unit_for("lock " + std::to_string(t) + " " + l.name) : "") + (l.cond.empty() ? "" : " {" + l.cond + "}"), pre + l.name + " ", true, pre + l.name + " off"});
            items.back().step = [this, t, name = l.name, value = l.value, cmd = pre + l.name + " ", cond = l.cond.empty() ? "" : " {" + l.cond + "}"](int dir, int grain) -> std::string {
                std::string v = step_value ? step_value("lock " + std::to_string(t) + " " + name, value, dir, grain) : "";
                return v.empty() ? "" : cmd + v + cond;
            };
            if (std::string d = default_for ? default_for("lock " + std::to_string(t) + " " + l.name) : ""; !d.empty())
                items.back().reset = pre + l.name + " " + d + (l.cond.empty() ? "" : " {" + l.cond + "}");
        }
    for (auto& [name, info] : choices ? choices("lock " + std::to_string(t)) : std::vector<std::pair<std::string, std::string>>{})
        if (!active.count(name)) {
            items.push_back({"  " + name, info, pre + name + " ", true, ""});
            items.back().step = [this, t, name, cmd = pre + name + " "](int dir, int grain) -> std::string {
                std::string v = step_value ? step_value("lock " + std::to_string(t) + " " + name, std::nan(""), dir, grain) : "";
                return v.empty() ? "" : cmd + v;
            };
        }
    Popup::Item ghost{"  ghost lock…", "what a ghost note (o) of this track changes", ""};
    ghost.sub = [this, t, x, y] { ghost_menu(t, x, y); };
    items.push_back(std::move(ghost));
    std::vector<std::pair<int, int>> hits;
    for (auto [tr, s] : selected_steps())
        if (std::string tx = step_text(tr, s); !tx.empty() && tx[0] != '.') hits.push_back({tr, s});
    if (!hits.empty()) {
        Popup::Item rep{"  repeat", "hits within the step", ""};
        rep.sub = [this, x, y, hits, pos] {
            std::vector<Popup::Item> ri;
            for (int n : {1, 2, 3, 4, 6, 8, 12, 16, 32, 64}) {
                std::string cmd;
                for (auto [tr, s] : hits)
                    cmd += (cmd.empty() ? "" : " ; ") + std::string("track ") + std::to_string(tr) + " step " + std::to_string(s + 1) + " " + with_repeat(step_text(tr, s), n);
                ri.push_back({std::to_string(n), n == 1 ? "no repeat" : "[" + std::to_string(n) + "]", cmd});
            }
            open_menu("repeat · step " + pos, std::move(ri), "", x, y);
        };
        items.insert(items.begin(), std::move(rep));
    }
    open_menu("locks · step " + pos, std::move(items), "", x, y);
    popup_.rebuild = [this, x, y] { lock_menu(x, y); };
}

// ---- automations in the song view

int Tui::auto_row() const {
    int i = song_cur_row_ - geo_.patterns;
    return geo_.song && i >= 0 && i < (int)geo_.autos.size() ? i : -1;
}

// The scale is logarithmic for a wide range of positive values (a cutoff), as Alt+Up/Down steps them.
double Tui::auto_frac(const AutoInfo& a, double v) const {
    bool log = a.lo > 0 && a.hi / a.lo >= 100;
    double f = log ? std::log(std::max(v, a.lo) / a.lo) / std::log(a.hi / a.lo) : a.hi > a.lo ? (v - a.lo) / (a.hi - a.lo) : 0;
    return std::clamp(f, 0.0, 1.0);
}

double Tui::auto_val(const AutoInfo& a, double f) const {
    if (a.onoff) return f >= 0.5 ? 1 : 0;
    return a.lo > 0 && a.hi / a.lo >= 100 ? a.lo * std::pow(a.hi / a.lo, f) : a.lo + f * (a.hi - a.lo);
}

// Like the engine: held before the first point and after the last, a ramp or (step) a jump in between.
double Tui::auto_at(const AutoInfo& a, double bar) const {
    auto& p = a.pts;
    if (p.empty()) return a.lo;
    size_t i = std::upper_bound(p.begin(), p.end(), bar, [](double b, auto& x) { return b < x.bar; }) - p.begin();
    if (i == 0) return p.front().value;
    if (i == p.size() || a.step) return p[i - 1].value;
    return p[i - 1].value + (p[i].value - p[i - 1].value) * (bar - p[i - 1].bar) / (p[i].bar - p[i - 1].bar);
}

// Alt+Up/Down: the point at the cursor bar (made on the curve if there is none) one step up or down.
void Tui::auto_step(int dir, int grain) {
    int i = auto_row();
    if (i < 0 || song_label_ || !step_value) return;
    auto& a = geo_.autos[i];
    auto p = std::find_if(a.pts.begin(), a.pts.end(), [&](auto& q) { return q.bar == song_cur_bar_ + 1; });
    std::string v = step_value("auto " + a.name, p == a.pts.end() ? auto_at(a, song_cur_bar_ + 1) : p->value, dir, grain);
    if (!v.empty()) emit({"auto " + a.name + " set " + std::to_string(song_cur_bar_ + 1) + " " + v});
}

// Shape and clear; from the keyboard (bar > 0) also a value for the point at the cursor.
void Tui::auto_menu(int i, int bar, int x, int y) {
    auto& a = geo_.autos[i];
    std::string pre = "auto " + a.name + " ";
    std::vector<Popup::Item> items;
    if (bar > 0) items.push_back({"set bar " + std::to_string(bar) + "…", "type the value", pre + "set " + std::to_string(bar) + " ", true});
    items.push_back({std::string(a.step ? "  " : "● ") + "linear", "ramp from point to point", pre + "shape linear"});
    items.push_back({std::string(a.step ? "● " : "  ") + "step", "jump at each point", pre + "shape step"});
    items.push_back({"target…", "automate something else, the curve stays", ""});
    items.back().sub = [this, i, x, y] { auto_target_menu(i, x, y); };
    items.push_back({"copy…", "the same curve on another target (d)", ""});
    items.back().sub = [this, i, x, y] { auto_target_menu(i, x, y, true); };
    items.push_back({"clear", "remove the automation", pre + "clear"});
    open_menu("auto " + a.name, std::move(items), "", x, y);
}

// The same curve on another target: `auto <target> to <target>`, or as a copy `auto <target> copy <target>`.
void Tui::auto_target_menu(int i, int x, int y, bool copy) {
    std::vector<Popup::Item> items;
    for (auto& [name, info] : choices ? choices("automation") : std::vector<std::pair<std::string, std::string>>{})
        items.push_back({name, info, "auto " + geo_.autos[i].name + (copy ? " copy " : " to ") + name});
    open_menu((copy ? "copy " : "move ") + geo_.autos[i].name + " to", std::move(items), "", x, y);
}

// What to automate: the targets without one, `auto <target> add`.
void Tui::auto_add_menu(int x, int y) {
    std::vector<Popup::Item> items;
    for (auto& [name, info] : choices ? choices("automation") : std::vector<std::pair<std::string, std::string>>{})
        items.push_back({name, info, "auto " + name + " add"});
    open_menu("automate", std::move(items), "", x, y);
}

// The area below the grid while the console is folded: what the cursor cell is and what its keys do. For a step
// every symbol of its text is explained.
std::vector<std::string> Tui::info_lines() const {
    int t = row_track(cur_.row);
    if (geo_.song && song_cur_row_ >= geo_.patterns) {
        int i = auto_row();
        if (i < 0) return {"+ automation", "Enter: choose what to automate"};
        auto& a = geo_.autos[i];
        if (song_label_) return {"automation " + a.name, "Enter: change the target (the curve stays) · Right: back to the bars"};
        auto p = std::find_if(a.pts.begin(), a.pts.end(), [&](auto& q) { return q.bar == song_cur_bar_ + 1; });
        return {"automation " + a.name + " · bar " + std::to_string(song_cur_bar_ + 1) + (p == a.pts.end() ? ": " + fmt(auto_at(a, song_cur_bar_ + 1), 3) : ": point " + fmt(p->value, 3)),
                "x: point here · ./Del: remove it · Alt+Up/Down: change it · d: copy to another target · Enter: menu (type a value, shape, clear)",
                "mouse: click or drag in the curve sets and moves points (quarter bars), right click removes · plays in the song view only"};
    }
    if (geo_.song) {
        int row = std::clamp(song_cur_row_, 0, std::max(0, geo_.patterns - 1));
        int a = std::min(song_cur_bar_, song_anchor_), b = std::max(song_cur_bar_, song_anchor_);
        int at = song_cur_bar_ < (int)geo_.song_bars.size() ? geo_.song_bars[song_cur_bar_] : -1;
        return {"bar " + std::to_string(a + 1) + (b > a ? "-" + std::to_string(b + 1) : "") + " · row " + geo_.patterns_info[row].first,
                at >= 0 && at < geo_.patterns ? "plays pattern " + geo_.patterns_info[at].first : "empty: nothing plays here",
                "x: set this pattern · ./Del: clear · Ctrl+arrows: select bars"};
    }
    if ((cur_.kind == Cur::NAME || cur_.kind == Cur::STEP) && t <= 0) return {};  // no tracks yet
    std::string n = t > 0 ? geo_.info[t - 1].name : "master";
    switch (cur_.kind) {
    case Cur::PATTERN: return {"pattern " + std::to_string(geo_.cur + 1) + " of " + std::to_string(geo_.patterns), "Enter: all patterns (switch, add, duplicate) · PgUp/PgDn: switch"};
    case Cur::TEMPO: return {"tempo", "Enter: type a new tempo"};
    case Cur::BARS: return {"length of the pattern in bars", "Enter: type a new length"};
    case Cur::NAME: {
        auto& i = geo_.info[t - 1];
        return {"track " + std::to_string(t) + " " + n + " · " + i.kind + (i.kind == "sample" ? " " + i.sample : "") + (i.mute ? " · muted" : ""),
                "Enter: choose the " + std::string(i.kind == "sample" ? "sample" : i.kind == "synth" ? "instrument" : "MIDI channel") + " · m: mute · s: solo"};
    }
    case Cur::GAIN: return {n + " gain " + fmt(t > 0 ? geo_.info[t - 1].gain_db : geo_.master_db, 1) + " dB", "Enter: type a value"};
    case Cur::FX: {
        auto& chain = t > 0 ? geo_.info[t - 1].fx : geo_.master_fx;
        if (cur_.idx >= (int)chain.size()) return {n + ": add an effect", "Enter: choose one"};
        return {n + " effect " + chain[cur_.idx].first + (chain[cur_.idx].second ? " (bypassed)" : ""), "Enter: menu (bypass, remove, replace) · m: bypass · s: solo · Alt+Left/Right: move · Del: remove"};
    }
    case Cur::LFO: {
        auto& l = geo_.lfos[cur_.row - geo_.order.size() - 1];
        return {"lfo " + l.name + " · " + l.shape + " " + l.rate + " · depth " + fmt(l.depth) + " · " + std::to_string(l.routes.size()) + (l.routes.size() == 1 ? " route" : " routes"),
                cur_.idx == 0 ? "Enter: menu (all of it)" : cur_.idx == 1 ? "Enter: menu of the settings (Alt+Up/Down changes the value) · arrows: the cells"
                                                                           : "Enter: menu of the routes (Alt+Up/Down changes the amount, Del removes one)"};
    }
    case Cur::STEP: break;
    }
    std::string text = step_text(t, cur_.idx);
    auto [r0, r1, s0, s1] = sel_rect();
    std::vector<std::string> r = {"track " + std::to_string(t) + " " + n + " step " + pos_str(cur_.idx) + (text == "." ? "" : "  " + text) +
                                  (r1 > r0 || s1 > s0 ? "  (selection " + std::to_string(r1 - r0 + 1) + " x " + std::to_string(s1 - s0 + 1) + ")" : "")};
    for (auto& l : step_details(text)) r.push_back(l);
    int at = cur_.idx % std::max<int>(1, geo_.texts[t - 1].size());
    for (auto& l : geo_.locks[t - 1])
        if (l.step == at) r.push_back("lock " + l.name + " = " + fmt(l.value) + (l.cond.empty() ? "" : " {" + l.cond + "}") + "  while this hit sounds");
    return r;
}

void Tui::draw_popup(int W, int H, std::string& out) {
    auto& p = popup_;
    size_t wl = 8, wi = 0;
    for (auto& it : p.items) wl = std::max<size_t>(wl, u8len(it.label)), wi = std::max<size_t>(wi, u8len(it.info));
    wl = std::min<size_t>(wl, 32);
    wi = std::min<size_t>(wi, 36);
    int inner = std::max<int>({(int)(wl + (wi ? wi + 2 : 0)) + 2, u8len(p.title) + 4, 22});
    p.w = std::min(inner + 2, W);
    inner = p.w - 2;
    if (inner < (int)wl + 2) wi = 0;  // no room for descriptions
    p.rows = std::clamp((int)p.shown.size(), 1, std::max(1, std::min(12, H - 8)));
    p.h = p.rows + 3;
    p.x0 = std::clamp(p.ax, 0, std::max(0, W - p.w));
    p.y0 = p.ay + 1 + p.h <= H ? p.ay + 1 : std::max(0, p.ay - p.h);
    int n = (int)p.shown.size();
    p.sel = std::clamp(p.sel, 0, std::max(0, n - 1));
    p.top = std::clamp(p.top, std::max(0, p.sel - p.rows + 1), p.sel);
    p.top = std::clamp(p.top, 0, std::max(0, n - p.rows));

    auto put = [&](int row, const Row& r) { out += "\x1b[" + std::to_string(p.y0 + row + 1) + ";" + std::to_string(p.x0 + 1) + "H" + r.s; };
    auto fill = [&](Row& r, const std::string& text, const char* sgr, int width) {
        std::string t = u8len(text) > width ? u8cut(text, width) : text;
        r.add(t + std::string(std::max(0, width - u8len(t)), ' '), sgr);
    };
    Row top{p.w};
    std::string title = " " + p.title + " ";
    top.add("╭", "2").add(title, "1").add(repeat("─", std::max(0, inner - u8len(title))) + "╮", "2");
    put(0, top);
    Row fl{p.w};
    fl.add("│", "2").add(" ");
    if (p.filter.empty()) fill(fl, "type to filter", "2", inner - 2);
    else fill(fl, (p.typing_value ? "= " : "› ") + p.filter, "", inner - 2);
    fl.add(" ").add("│", "2");
    put(1, fl);
    for (int i = 0; i < p.rows; i++) {
        Row r{p.w};
        r.add("│", "2");
        if (p.top + i < n) {
            auto& it = p.items[p.shown[p.top + i]];
            bool sel = p.top + i == p.sel;
            r.add(" ", sel ? "7" : "");
            fill(r, it.label, sel ? "7" : "", (int)wl);
            if (wi) {
                r.add("  ", sel ? "7" : "");
                fill(r, it.info, sel ? "7" : "2", (int)wi);
            }
            fill(r, "", sel ? "7" : "", std::max(0, inner - r.w + 1));
        } else {
            fill(r, n ? "" : " no match", "2", inner);
        }
        r.add("│", "2");
        put(2 + i, r);
    }
    Row bot{p.w};
    std::string count = " " + std::to_string(n ? p.sel + 1 : 0) + "/" + std::to_string(n) + " ";
    bot.add("╰", "2").add(repeat("─", std::max(0, inner - u8len(count))) + count + "╯", "2");
    put(2 + p.rows, bot);
}

// ---------------------------------------------------------------- envelope editor

namespace {

// Braille dots: 2 x 4 per cell.
struct Canvas {
    int w, h;  // cells
    std::vector<unsigned char> bits;
    Canvas(int w_, int h_) : w(w_), h(h_), bits((size_t)w_ * h_, 0) {}
    void dot(int x, int y) {
        if (x < 0 || y < 0 || x >= 2 * w || y >= 4 * h) return;
        static const unsigned char b[2][4] = {{0x01, 0x02, 0x04, 0x40}, {0x08, 0x10, 0x20, 0x80}};
        bits[(size_t)(y / 4) * w + x / 2] |= b[x % 2][y % 4];
    }
    void line(int x, int y0, int y1) {  // vertical, in either direction
        for (int y = std::min(y0, y1); y <= std::max(y0, y1); y++) dot(x, y);
    }
    unsigned char at(int cx, int cy) const { return bits[(size_t)cy * w + cx]; }
};

std::string braille(unsigned char bits) {
    unsigned cp = 0x2800 + bits;
    return std::string{(char)(0xE0 | (cp >> 12)), (char)(0x80 | ((cp >> 6) & 0x3F)), (char)(0x80 | (cp & 0x3F))};
}

}  // namespace

void Tui::open_envelope(int track) {
    env_ = {};
    env_.open = true;
    env_.track = track;
    popup_.open = false;
    menu_stack_.clear();
}

// One change = one line: the values the dragged dot moves.
void Tui::env_emit(const Envelope& e, int handle) {
    std::string pre = env_cmd();
    const Envelope& was = env_of(geo_.info[env_.track - 1]);
    std::vector<std::string> cmds;
    auto ms = [](float v) { return std::round(v); };
    auto hundredth = [](float v) { return std::round(v * 100) / 100; };
    if (handle == 0 && ms(e.attack) != was.attack) cmds.push_back(pre + "attack " + fmt(ms(e.attack)));
    if (handle == 1 && ms(e.decay) != was.decay) cmds.push_back(pre + "decay " + fmt(ms(e.decay)));
    if (handle >= 1 && hundredth(e.sustain) != hundredth(was.sustain)) cmds.push_back(pre + "sustain " + fmt(hundredth(e.sustain)));
    if (handle == 2 && ms(e.release) != was.release) cmds.push_back(pre + "release " + fmt(ms(e.release)));
    const char* stage[3] = {"attack", "decay", "release"};
    float now[3] = {e.attack_t, e.decay_t, e.release_t}, old[3] = {was.attack_t, was.decay_t, was.release_t};
    if (hundredth(now[handle]) != old[handle]) cmds.push_back(pre + "tension " + stage[handle] + " " + fmt(hundredth(now[handle])));
    emit(cmds);
}

// Left/Right (Tab) select a value, Up/Down change it (Shift round steps, Ctrl fine ones), with Alt its tension (not the sustain's),
// f switches between the amplitude envelope and the voice filter, whose settings are selected after the envelope's values.
// Esc and Enter close.
void Tui::env_key(const std::string& seq) {
    char d = 0, mod = '1';
    if (seq.size() == 3 && seq.starts_with("\x1b[")) d = seq[2];
    else if (seq.size() == 6 && seq.starts_with("\x1b[1;")) d = seq[5], mod = seq[4];
    if (d < 'A' || d > 'D') return;
    bool shift = (mod - '1') & 1, alt = (mod - '1') & 2, ctrl = (mod - '1') & 4;
    int grain = ctrl ? FINE : shift ? COARSE : NORMAL, count = env_.page ? 8 : 4;
    if ((d == 'C' || d == 'D') && !alt) {
        env_.sel = (env_.sel + (d == 'C' ? 1 : count - 1)) % count;
        return;
    }
    if (env_.track < 1 || env_.track > (int)geo_.info.size()) return;
    auto& info = geo_.info[env_.track - 1];
    const Envelope& was = env_of(info);
    Envelope e = was;
    int dir = d == 'A' || d == 'C' ? 1 : -1;
    std::string pre = env_cmd();
    if (env_.sel >= 4) {  // the filter's settings
        const VoiceFilter& f = info.vcf;
        if (env_.sel == 4) {
            static const std::vector<std::string> types = {"off", "lp", "hp", "bp"};
            int to = std::clamp((int)(std::find(types.begin(), types.end(), f.type) - types.begin()) + dir, 0, 3);
            if (types[to] != f.type) emit({pre + "type " + types[to]});
        } else if (env_.sel == 5) {
            double to = std::clamp(grain > 0 ? snap_ratio(f.cutoff, dir) : f.cutoff * std::pow(2.0, dir / (grain < 0 ? 48.0 : 12.0)), 20.0, 20000.0);
            if (std::round(to * 10) / 10 != f.cutoff) emit({pre + "cutoff " + fmt(to, 1)});
        } else if (env_.sel == 6) {
            float to = std::clamp((float)std::round((grain > 0 ? snap_step(f.res, 0.25, dir) : f.res + dir * (grain < 0 ? 0.01f : 0.05f)) * 100) / 100, 0.0f, 1.0f);
            if (to != f.res) emit({pre + "res " + fmt(to)});
        } else {
            float to = std::clamp((float)std::round((grain > 0 ? snap_step(f.amount, 1, dir) : f.amount + dir * (grain < 0 ? 0.01f : 0.1f)) * 100) / 100, -8.0f, 8.0f);
            if (to != f.amount) emit({pre + "amount " + fmt(to)});
        }
        return;
    }
    if (alt && (d == 'C' || d == 'D')) {  // Alt+Left/Right moves the dot of the selected value sideways
        if (env_.sel == 2) return;
        float* v[4] = {&e.attack, &e.decay, nullptr, &e.release};
        float& x = *v[env_.sel];
        int to = env_.sel == 3 ? -dir : dir;  // the release dot sits at the end of it
        x = std::clamp(grain > 0 ? (float)snap_step(x, 50, to) : x + to * (grain < 0 ? 1.0f : 5.0f), 0.0f, 10000.0f);
        if (x != (&was.attack)[env_.sel]) emit({pre + (env_.sel == 0 ? "attack " : env_.sel == 1 ? "decay " : "release ") + fmt(x)});
        return;
    }
    if (alt) {  // the tension of the selected stage
        if (env_.sel == 2) return;
        const char* stage[4] = {"attack", "decay", "", "release"};
        float* t[4] = {&e.attack_t, &e.decay_t, nullptr, &e.release_t};
        float to = std::clamp((float)std::round((grain > 0 ? snap_step(*t[env_.sel], 0.5, dir) : *t[env_.sel] + dir * (grain < 0 ? 0.01f : 0.1f)) * 100) / 100, -1.0f, 1.0f);
        if (to != *t[env_.sel]) emit({pre + "tension " + stage[env_.sel] + " " + fmt(to)});
        return;
    }
    float* v[4] = {&e.attack, &e.decay, &e.sustain, &e.release};
    float& x = *v[env_.sel];
    if (env_.sel == 2) x = std::clamp((float)std::round((grain > 0 ? snap_step(x, 0.25, dir) : x + dir * (grain < 0 ? 0.01f : 0.05f)) * 100) / 100, 0.0f, 1.0f);
    else x = std::clamp(grain > 0 ? (float)snap_step(x, 50, dir) : x + dir * (grain < 0 ? 1.0f : 5.0f), 0.0f, 10000.0f);
    if (x == (&was.attack)[env_.sel]) return;
    static const char* names[4] = {"attack ", "decay ", "sustain ", "release "};
    emit({pre + names[env_.sel] + fmt(x)});
}

// The three dots of the curve: the end of the attack, of the decay (the sustain level) and the start of the release.
void Tui::env_mouse(int b, int x, int y, bool release) {
    if (env_.track < 1 || env_.track > (int)geo_.info.size()) return env_.open = false, void();
    if (b & 64) return;
    auto time_at = [&] { return std::clamp((x - env_.cx + 0.5) / env_.cw, 0.0, 1.0) * env_.total_ms; };
    auto level_at = [&] { return (float)std::clamp(1 - (y - env_.cy + 0.5) / env_.ch, 0.0, 1.0); };
    if (release) {
        if (env_.drag) env_.drag = false, env_emit(env_.live, env_.handle);
        return;
    }
    if (!env_.drag && !(b & 32)) {
        Envelope e = env_of(geo_.info[env_.track - 1]);
        if (y < env_.cy || y >= env_.cy + env_.ch || x < env_.cx || x >= env_.cx + env_.cw) return;  // (a click outside does nothing)
        double T = env_.total_ms;
        double px[3] = {e.attack, e.attack + e.decay, T - e.release}, py[3] = {1, e.sustain, e.sustain};
        double best = 1e18;
        for (int i = 0; i < 3; i++) {
            double dx = (x - env_.cx + 0.5) / env_.cw - px[i] / T, dy = ((y - env_.cy + 0.5) / env_.ch - (1 - py[i])) * 0.5;
            if (dx * dx + dy * dy < best) best = dx * dx + dy * dy, env_.handle = i;
        }
        env_.drag = true;
        env_.alt = false;
        env_.live = e;
        env_.sel = env_.handle == 0 ? 0 : env_.handle == 1 ? 1 : 3;
    }
    if (!env_.drag) return;
    Envelope& e = env_.live;
    float* tension = env_.handle == 0 ? &e.attack_t : env_.handle == 1 ? &e.decay_t : &e.release_t;
    if (b & 8) {  // Alt: dragging up bends the stage one way, down the other
        if (!env_.alt) env_.alt = true, env_.alt_y = y, env_.alt_t = *tension;
        *tension = std::clamp(std::round((env_.alt_t + (env_.alt_y - y) * 0.15f) * 100) / 100, -1.0f, 1.0f);
        return;
    }
    env_.alt = false;
    double t = time_at();
    if (env_.handle == 0) e.attack = (float)std::min(t, 10000.0);
    else if (env_.handle == 1) e.decay = (float)std::clamp(t - e.attack, 0.0, 10000.0), e.sustain = level_at();
    else e.release = (float)std::clamp(env_.total_ms - t, 0.0, 10000.0), e.sustain = level_at();
}

void Tui::draw_envelope(int W, int H, const Runtime& rt, std::string& out) {
    if (env_.track < 1 || env_.track > (int)geo_.info.size()) return env_.open = false, void();
    auto& info = geo_.info[env_.track - 1];
    Envelope e = env_.drag ? env_.live : env_of(info);
    auto smp = rt.sample(info.sample);
    float sr = rt.engine.sr;
    double T = smp && !smp->L.empty() ? smp->L.size() * 1000.0 / sr : 1000;
    env_.total_ms = T;

    int bw = std::min(W, 74), bh = std::min(H, 19);
    int cw = bw - 4, wh = bh >= 19 ? 4 : 2, ch = std::max(2, bh - 7 - wh);
    int x0 = (W - bw) / 2, y0 = std::max(0, (H - bh) / 2);
    env_.cx = x0 + 2, env_.cy = y0 + 1, env_.cw = cw, env_.ch = ch;

    // the curve: its function, so that overlapping stages look right
    Canvas curve(cw, ch);
    int last = -1;
    for (int x = 0; x < 2 * cw; x++) {
        double t = (double)x / (2 * cw - 1) * T;
        int y = (int)std::lround((1 - e.level(t, T - t)) * (4 * ch - 1));
        curve.line(x, last < 0 ? y : last, y);
        last = y;
    }
    // the waveform before (dim) and after (bright) the envelope, mirrored around the middle
    Canvas before(cw, wh), after(cw, wh);
    if (smp && !smp->L.empty()) {
        size_t n = smp->L.size();
        std::vector<float> pb(2 * cw, 0), pa(2 * cw, 0);
        float top = 1e-6f;
        for (size_t i = 0; i < n; i++) {
            size_t x = std::min<size_t>(i * 2 * cw / n, 2 * cw - 1);
            float v = std::max(std::fabs(smp->L[i]), std::fabs(smp->R[i]));
            double t = i * 1000.0 / sr;
            pb[x] = std::max(pb[x], v);
            pa[x] = std::max(pa[x], v * (e.bypass ? 1.f : e.level(t, T - t)));
            top = std::max(top, v);
        }
        int mid = 2 * wh;
        for (int x = 0; x < 2 * cw; x++) {
            int hb = (int)std::lround(pb[x] / top * (mid - 1)), ha = (int)std::lround(pa[x] / top * (mid - 1));
            before.line(x, mid - hb - 1, mid + hb);
            after.line(x, mid - ha - 1, mid + ha);
        }
    }
    // the dots on the curve, as cells
    double px[3] = {e.attack, e.attack + e.decay, T - e.release}, py[3] = {1, e.sustain, e.sustain};
    int hx[3], hy[3];
    for (int i = 0; i < 3; i++) {
        hx[i] = std::clamp((int)std::lround(std::clamp(px[i] / T, 0.0, 1.0) * (cw - 1)), 0, cw - 1);
        hy[i] = std::clamp((int)std::lround((1 - py[i]) * (ch - 1)), 0, ch - 1);
    }

    auto at = [&](int row, const std::string& s) { out += "\x1b[" + std::to_string(y0 + row + 1) + ";" + std::to_string(x0 + 1) + "H" + s; };
    auto pad = [&](std::string text, int width) { return text + std::string(std::max(0, width - u8len(text)), ' '); };
    auto sgr = [](const char* c, const std::string& t) { return std::string("\x1b[") + c + "m" + t + "\x1b[0m"; };
    std::string title = " " + info.name + (env_.page ? " · filter envelope" : " · envelope") + (e.bypass ? " (bypassed) " : " ");
    at(0, sgr("2", "╭") + sgr("1", title) + sgr("2", repeat("─", std::max(0, bw - 2 - u8len(title))) + "╮"));
    int row = 1;
    for (int cy = 0; cy < ch; cy++, row++) {
        std::string line;
        for (int cx = 0; cx < cw; cx++) {
            int dot = -1;
            for (int i = 0; i < 3; i++)
                if (hx[i] == cx && hy[i] == cy) dot = i;
            int sel = env_.sel == 0 ? 0 : env_.sel == 1 ? 1 : env_.sel == 2 ? -1 : 2;
            if (dot >= 0) line += sgr(dot == sel || (env_.sel == 2 && dot > 0) ? "1;7;33" : "1;33", "●");
            else line += curve.at(cx, cy) ? sgr(e.bypass ? "2" : env_.page ? "35" : "36", braille(curve.at(cx, cy))) : " ";
        }
        at(row, sgr("2", "│") + " " + line + " " + sgr("2", "│"));
    }
    std::string total = fmt(std::round(T)) + " ms";
    at(row++, sgr("2", "│ 0" + std::string(std::max(0, cw - 1 - u8len(total)), ' ') + total + " │"));
    for (int cy = 0; cy < wh; cy++, row++) {
        if (env_.page) {  // the filter's settings instead of the waveform
            const VoiceFilter& f = info.vcf;
            std::string line;
            int used = 0;
            auto cell = [&](int sel, const std::string& text) {
                std::string c = u8cut(text, std::max(1, cw - used));
                line += sgr(env_.sel == sel ? "7" : "", c) + "  ";
                used += u8len(c) + 2;
            };
            if (cy == 0) {
                cell(4, "type " + f.type);
                cell(5, "cutoff " + fmt(f.cutoff) + " Hz");
                cell(6, "res " + fmt(f.res));
                cell(7, "amount " + std::string(f.amount > 0 ? "+" : "") + fmt(f.amount) + " oct");
            } else if (cy == 1) {
                std::string hint = f.type == "off" ? "the filter is off: select type and press ↑ to turn it on" :
                                   "level 0 of the envelope: " + fmt(f.cutoff) + " Hz · level 1: " + fmt(std::clamp(f.cutoff * std::pow(2.0f, f.amount), 20.0f, 20000.0f)) + " Hz";
                line = sgr("2", u8cut(hint, cw));
                used = std::min(cw, u8len(hint));
            }
            at(row, sgr("2", "│") + " " + line + std::string(std::max(0, cw - used), ' ') + " " + sgr("2", "│"));
            continue;
        }
        std::string line;
        for (int cx = 0; cx < cw; cx++) {
            if (after.at(cx, cy)) line += sgr("32", braille(after.at(cx, cy)));
            else if (before.at(cx, cy)) line += sgr("2", braille(before.at(cx, cy)));
            else line += " ";
        }
        at(row, sgr("2", "│") + " " + line + " " + sgr("2", "│"));
    }
    const char* names[4] = {"attack", "decay", "sustain", "release"};
    float v[4] = {e.attack, e.decay, e.sustain, e.release}, tn[4] = {e.attack_t, e.decay_t, 0, e.release_t};
    int colw = cw / 4;
    std::string vals, bends;
    for (int i = 0; i < 4; i++) {  // the values, and the bend of each stage below
        std::string t = std::string(names[i]) + " " + (i == 2 ? fmt(std::round(v[i] * 100) / 100) : fmt(std::round(v[i])) + " ms");
        std::string bend = tn[i] != 0 ? "bend " + fmt(tn[i]) : "";
        vals += sgr(i == env_.sel ? "7" : "", u8cut(t, colw - 1)) + std::string(std::max(0, colw - std::min(colw - 1, u8len(t))), ' ');
        bends += sgr("2", u8cut(bend, colw - 1)) + std::string(std::max(0, colw - std::min(colw - 1, u8len(bend))), ' ');
    }
    int used = colw * 4;
    at(row++, sgr("2", "│") + " " + vals + std::string(std::max(0, cw - used), ' ') + " " + sgr("2", "│"));
    at(row++, sgr("2", "│") + " " + bends + std::string(std::max(0, cw - used), ' ') + " " + sgr("2", "│"));
    std::string hint = std::string(" ←→ select · ↑↓ change · Alt+←→ move · Alt+↑↓ bend · b bypass · f ") + (env_.page ? "amplitude " : "filter ");
    at(row++, sgr("2", "│" + pad(u8cut(hint, bw - 2), bw - 2) + "│"));
    at(row, sgr("2", "╰" + repeat("─", bw - 2) + "╯"));
}

void Tui::open_grid(int track, int pos, int x, int y) {
    grid_ = {};
    grid_.x = x, grid_.y = y;
    grid_.open = true;
    grid_.track = track;
    grid_.pos = pos;
    popup_.open = false;
    menu_stack_.clear();
    grid_load();
}

// The cells as the daemon has them now: a row per group, in order of appearance. A name that several groups have
// (route, mix, rate ...) stands in the same column in each of them, at the end of the row; the group's own params
// come first. Names that never share a group (rate, freq, amount) share a column too. The selection stays where it was.
void Tui::grid_load() {
    Grid g = fx_grid ? fx_grid(grid_owner(), std::to_string(grid_.pos)) : Grid{};
    grid_.title = g.title;
    grid_.cells = std::move(g.cells);
    grid_.active = std::move(g.active);
    grid_.groups.clear();
    std::vector<std::string> groups;
    for (int i = 0; i < (int)grid_.cells.size(); i++) {
        size_t k = std::find(groups.begin(), groups.end(), grid_.cells[i].group) - groups.begin();
        if (k == groups.size()) groups.push_back(grid_.cells[i].group), grid_.groups.emplace_back();
        grid_.groups[k].push_back(i);
    }
    if (grid_.groups.empty()) return grid_.open = false, void();
    auto name = [&](int i) { return cell_name(grid_.cells[i].id, grid_.cells[i].group); };
    std::map<std::string, int> count;  // name -> number of groups that have it
    std::vector<std::set<std::string>> has;
    for (auto& cells : grid_.groups) {
        has.emplace_back();
        for (int i : cells) count[name(i)]++, has.back().insert(name(i));
    }
    // the shared names, those of the most groups first, in the order of the group that has most of them
    std::vector<std::string> shared;
    int best = 0, most = -1;
    for (int k = 0; k < (int)grid_.groups.size(); k++) {
        int n = (int)std::count_if(has[k].begin(), has[k].end(), [&](const std::string& x) { return count[x] > 1; });
        if (n > most) best = k, most = n;
    }
    for (auto* cells : {&grid_.groups[best]})
        for (int i : *cells)
            if (count[name(i)] > 1) shared.push_back(name(i));
    for (auto& cells : grid_.groups)
        for (int i : cells)
            if (count[name(i)] > 1 && std::find(shared.begin(), shared.end(), name(i)) == shared.end()) shared.push_back(name(i));
    std::stable_sort(shared.begin(), shared.end(), [&](const std::string& a, const std::string& b) { return count[a] > count[b]; });
    // names that are never in one group together may share a column
    std::map<std::string, int> color;
    std::vector<int> first_count;  // by color: how many groups the first name in it has
    for (auto& n : shared) {
        int c = 0;
        for (;; c++) {
            bool clash = false;
            for (auto& [other, oc] : color)
                if (oc == c && std::any_of(has.begin(), has.end(), [&](auto& h) { return h.count(n) && h.count(other); })) clash = true;
            if (!clash) break;
        }
        color[n] = c;
        if (c == (int)first_count.size()) first_count.push_back(count[n]);
    }
    int K = (int)first_count.size();
    std::vector<int> order(K), rank(K);  // the columns at the end: those of fewer groups first
    std::iota(order.begin(), order.end(), 0);
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return first_count[a] < first_count[b]; });
    for (int r = 0; r < K; r++) rank[order[r]] = r;
    int cols = 1;
    for (auto& cells : grid_.groups) {
        int own = (int)std::count_if(cells.begin(), cells.end(), [&](int i) { return !color.count(name(i)); });
        cols = std::max(cols, own + K);
    }
    grid_.cols = cols;
    grid_.slot.assign(grid_.cells.size(), 0);
    for (auto& cells : grid_.groups) {
        std::vector<int> own, mine;
        for (int i : cells) (color.count(name(i)) ? mine : own).push_back(i);
        for (int k = 0; k < (int)own.size(); k++) grid_.slot[own[k]] = k;
        for (int i : mine) grid_.slot[i] = cols - K + rank[color[name(i)]];
        std::sort(mine.begin(), mine.end(), [&](int a, int b) { return grid_.slot[a] < grid_.slot[b]; });
        cells = own;
        cells.insert(cells.end(), mine.begin(), mine.end());
    }
    grid_.group = std::clamp(grid_.group, 0, (int)grid_.groups.size() - 1);
    grid_.idx = std::clamp(grid_.idx, 0, (int)grid_.groups[grid_.group].size() - 1);
}

std::string Tui::grid_cmd() const {
    return (grid_.track < 0 ? "master fx " : "track " + std::to_string(grid_.track) + " fx ") + std::to_string(grid_.pos) + " " +
           grid_.cells[grid_.groups[grid_.group][grid_.idx]].id + " ";
}

// Alt+Up/Down: the next value of the selected param (as in the menus).
void Tui::grid_step(int dir, int grain) {
    std::string v = step_value ? step_value("fx " + grid_owner() + " " + std::to_string(grid_.pos) + " " + grid_.cells[grid_.groups[grid_.group][grid_.idx]].id, std::nan(""), dir, grain) : "";
    if (!v.empty()) done_.push_back(grid_cmd() + v);
}

// Left/Right select a param in the group (empty places are skipped), Up/Down the next one in the same column; Alt+Up/Down change the value (Shift round steps, Ctrl+Alt fine ones).
// Enter types a value in the cell (Enter sets it, Esc cancels), Backspace or 0 resets it, m bypasses the effect, s solos it, l opens its list (menu), Esc closes.
void Tui::grid_key(const std::string& seq) {
    char d = 0, mod = '1';
    if (seq.size() == 3 && seq.starts_with("\x1b[")) d = seq[2];
    else if (seq.size() == 6 && seq.starts_with("\x1b[1;")) d = seq[5], mod = seq[4];
    if (d < 'A' || d > 'D' || grid_.groups.empty() || grid_.editing) return;
    int dir = d == 'A' || d == 'C' ? 1 : -1;
    if (mod >= '3' && (d == 'A' || d == 'B')) return grid_step(dir, mod >= '7' ? FINE : mod == '4' ? COARSE : NORMAL);
    int n = (int)grid_.groups.size();
    if (d == 'C' || d == 'D') grid_.idx = std::clamp(grid_.idx + dir, 0, (int)grid_.groups[grid_.group].size() - 1);
    else {  // the same column in the next group that has a cell there (groups without one are skipped)
        int col = grid_.slot[grid_.groups[grid_.group][grid_.idx]];
        for (int g = grid_.group - dir; g >= 0 && g < n; g -= dir) {
            auto& cells = grid_.groups[g];
            auto at = std::find_if(cells.begin(), cells.end(), [&](int i) { return grid_.slot[i] == col; });
            if (at != cells.end()) {
                grid_.group = g, grid_.idx = (int)(at - cells.begin());
                break;
            }
        }
    }
}

// A click selects a param; a click outside the grid closes it. Hovering shows the full name; the wheel is neutral.
void Tui::grid_mouse(int b, int x, int y, bool release) {
    if (grid_.groups.empty() || (b & 64)) return;  // (the wheel does nothing here)
    if (!(b & 32) && !release) grid_.editing = false;  // a click ends the typing
    if (b & 32) {  // moving: the cell under the mouse shows its full name
        grid_.hover_group = grid_.hover_idx = -1;
        for (auto& h : grid_.hits)
            if (y == h.y && x >= h.x0 && x < h.x1) grid_.hover_group = h.group, grid_.hover_idx = h.idx;
        return;
    }
    if (release) return;
    for (auto& h : grid_.hits)
        if (y == h.y && x >= h.x0 && x < h.x1) {
            grid_.group = h.group, grid_.idx = h.idx;
            return;
        }
    if (!(b & 64)) grid_.open = false;
}

void Tui::draw_grid(int W, int H, std::string& out) {
    grid_load();
    if (!grid_.open) return;
    constexpr int LABEL = 9, MIN_CELL = 9, MAX_CELL = 15;
    int per = std::max(1, std::min((W - LABEL - 2) / MIN_CELL, 12));  // cells in a line
    bool aligned = grid_.cols <= per;  // all in the columns of their names; else the cells just wrap
    int ncols = aligned ? grid_.cols : per, CELL = std::min(MAX_CELL, (W - LABEL - 2) / ncols);
    auto line_of = [&](int k) { return aligned ? 0 : k / per; };
    auto col_of = [&](int k, int slot) { return aligned ? slot : k % per; };
    int lines = 0;
    for (auto& cells : grid_.groups) lines += aligned ? 1 : ((int)cells.size() + per - 1) / per;
    int head = grid_.title.empty() ? 0 : 1;
    int bw = std::min(W, LABEL + 2 + ncols * CELL), bh = std::min(H, lines + head + 4);
    int x0 = (W - bw) / 2, y0 = std::max(0, (H - bh) / 2);
    auto at = [&](int row, const std::string& s) { out += "\x1b[" + std::to_string(y0 + row + 1) + ";" + std::to_string(x0 + 1) + "H" + s; };
    auto pad = [&](std::string text, int width) { return text + std::string(std::max(0, width - u8len(text)), ' '); };
    auto sgr = [](const char* c, const std::string& t) { return std::string("\x1b[") + c + "m" + t + "\x1b[0m"; };
    std::string name = grid_.track < 0 ? "master" : (grid_.track <= (int)geo_.info.size() ? geo_.info[grid_.track - 1].name : "?");
    std::string title = " " + name + " · fx " + std::to_string(grid_.pos) + " ";
    at(0, sgr("2", "╭") + sgr("1", title) + sgr("2", repeat("─", std::max(0, bw - 2 - u8len(title))) + "╮"));
    grid_.hits.clear();
    int row = 1;
    if (head) at(row++, sgr("2", "│") + " " + sgr("1;36", pad(u8cut(grid_.title, bw - 4), bw - 3)) + sgr("2", "│"));
    for (int g = 0; g < (int)grid_.groups.size() && row < bh - 3; g++) {
        auto& cells = grid_.groups[g];
        int nlines = aligned ? 1 : ((int)cells.size() + per - 1) / per;
        for (int ln = 0; ln < nlines && row < bh - 3; ln++, row++) {
            bool on = ln == 0 && grid_.active.count(grid_.cells[cells[0]].group);  // (a dot: this group sounds)
            std::string line = sgr("2", "│") + (on ? sgr("1;32", "●") : " ") + sgr("1;33", pad(ln == 0 ? grid_.cells[cells[0]].group : "", LABEL - 1));
            int col = 0;
            for (int k = 0; k < (int)cells.size(); k++) {
                auto& c = grid_.cells[cells[k]];
                if (line_of(k) != ln) continue;
                int at_col = col_of(k, grid_.slot[cells[k]]);
                line += std::string(std::max(0, at_col - col) * CELL, ' ');
                col = at_col + 1;
                int cx = x0 + LABEL + 1 + at_col * CELL, room = CELL - 1;
                bool sel = g == grid_.group && k == grid_.idx;
                std::string val = u8cut(c.value, room - 3);
                if (sel && grid_.editing) {  // the typed value, with a caret; the end of it if it is too long
                    std::string typed = grid_.input;
                    while (u8len(typed) > room - 3) {
                        size_t n = 1;
                        while (n < typed.size() && (typed[n] & 0xC0) == 0x80) n++;
                        typed.erase(0, n);
                    }
                    val = typed + "▏";
                }
                std::string id = u8cut(cell_name(c.id, c.group), std::min(7, room - u8len(val) - 1));  // (the value comes first)
                std::string gap(std::max(0, room - u8len(id) - 1 - u8len(val)), ' ');
                line += (sel ? sgr("7", id + " " + val + gap) : sgr("2", id) + " " + sgr("1", val) + gap) + " ";
                grid_.hits.push_back({cx, cx + CELL - 1, y0 + row, g, k});
            }
            line += std::string(std::max(0, bw - 1 - (LABEL + 1 + col * CELL)), ' ') + sgr("2", "│");
            at(row, line);
        }
    }
    for (; row < bh - 3; row++) at(row, sgr("2", "│" + std::string(bw - 2, ' ') + "│"));
    bool hover = grid_.hover_group >= 0 && grid_.hover_group < (int)grid_.groups.size() && grid_.hover_idx < (int)grid_.groups[grid_.hover_group].size();
    auto& shown = grid_.cells[grid_.groups[hover ? grid_.hover_group : grid_.group][hover ? grid_.hover_idx : grid_.idx]];
    std::string info = grid_.editing ? grid_cmd() + grid_.input + "▏" : shown.info;  // (typing: the command it makes)
    at(row++, sgr("2", "│") + " " + sgr(hover || grid_.editing ? "1" : "", pad(u8cut(info, bw - 4), bw - 3)) + sgr("2", "│"));
    at(row++, sgr("2", "│" + pad(u8cut(" ←→ param · ↑↓ group · Alt+↑↓ change · Enter type · 0 reset · m bypass · s solo · l list · Esc", bw - 2), bw - 2) + "│"));
    at(row, sgr("2", "╰" + repeat("─", bw - 2) + "╯"));
}

// The song: one row per pattern, one 4-column cell per bar, a time scale and the loop markers above.
void Tui::song_body(const Model& m, const Runtime& rt, int W, int H, int step, std::vector<std::string>& lines) {
    constexpr int LEFT = 18, CW = 4;
    int visible = std::max(1, (W - LEFT) / CW);
    // Below the patterns: AUTO_H rows for each automation and one for "+ automation"; the patterns keep what is left.
    int avail = H - 4 - (cons_ ? 4 + slide_rows_ : 2 + info_rows_), np = (int)m.patterns.size(), na = (int)m.autos.size();
    int area = std::min(na ? AUTO_H * na + 1 : 1, std::max(4, avail - np));
    int rows = std::clamp(avail - area, 1, np), vis_a = na ? std::max(1, (area - 1) / AUTO_H) : 0;
    song_cur_row_ = std::clamp(song_cur_row_, 0, np + na);  // behind the patterns: the automations, then the "+"
    if (song_cur_row_ < np || song_cur_row_ >= np + na) song_label_ = false;
    song_cur_bar_ = std::clamp(song_cur_bar_, 0, MAX_SONG_BARS - 1);
    song_anchor_ = std::clamp(song_anchor_, 0, MAX_SONG_BARS - 1);
    if (song_follow_) {  // scroll to the cursor after it moved
        song_bar_ = std::clamp(song_bar_, song_cur_bar_ - visible + 1, song_cur_bar_);
        if (song_cur_row_ < np) song_row_ = std::clamp(song_row_, song_cur_row_ - rows + 1, song_cur_row_);
        else if (song_cur_row_ < np + na) song_auto_ = std::clamp(song_auto_, song_cur_row_ - np - vis_a + 1, song_cur_row_ - np);
        song_follow_ = false;
    }
    int used = std::max<int>({(int)m.song.size(), m.loop_to, song_cur_bar_ + 1});
    song_bar_ = std::clamp(song_bar_, 0, std::max(0, std::min(MAX_SONG_BARS, used + 1) - 1));
    if (song_bar_ > MAX_SONG_BARS - visible) song_bar_ = std::max(0, MAX_SONG_BARS - visible);
    song_row_ = std::clamp(song_row_, 0, (int)m.patterns.size() - rows);
    song_auto_ = std::clamp(song_auto_, 0, std::max(0, na - vis_a));
    geo_.song_bars = m.song;
    int first = song_bar_, play_bar = step / STEPS_PER_BAR;
    geo_.grid = LEFT, geo_.first_bar = first, geo_.bar_w = CW, geo_.beat_w = CW, geo_.visible = visible;

    int lf = loop_mode_ ? loop_pf_ + 1 : m.loop_from, lt = loop_mode_ ? loop_pt_ + 1 : m.loop_to;
    geo_.loop_row = (int)lines.size() + 2, geo_.loop_from = m.loop_from, geo_.loop_to = m.loop_to;
    Row time{W}, bars{W}, loop{W};
    time.pad(LEFT).add("", "2");
    bars.pad(LEFT);
    loop.add("loop", "2").pad(LEFT);
    for (int b = first; b < first + visible; b++) {
        if (b % 2 == 0) {  // m:ss at every second bar
            int sec = (int)std::lround(b * STEPS_PER_BAR * 60.0 / m.bpm / 4.0);
            std::string t = std::to_string(sec / 60) + ":" + (sec % 60 < 10 ? "0" : "") + std::to_string(sec % 60);
            time.pad(LEFT + (b - first) * CW).add(t, "2");
        }
        std::string num = std::to_string(b + 1);
        bars.add(num + std::string(std::max(0, CW - u8len(num)), ' '), b == play_bar ? (m.playing ? "1;7;33" : "1;33") : b % 4 == 0 ? "1" : "2");
        bool in = b >= lf - 1 && b < lt;
        std::string cell = in ? "━━━━" : "    ";
        if (b == lf - 1) cell.replace(0, 3, "▶");
        if (b == lt - 1) cell = cell.substr(0, cell.size() - 3) + "◀";
        if (in && lf == lt) cell = "▷··◁";  // the same bar: the loop is off
        loop.add(cell, loop_mode_ ? "1;35" : lf == lt ? "2" : "33");
    }
    lines.push_back(time.s);
    lines.push_back(bars.s);
    lines.push_back(loop.s);

    geo_.row.assign(lines.size(), 0);
    for (int pi = song_row_; pi < song_row_ + rows; pi++) {
        Row r{W};
        r.add(pi == m.cur ? "▸" : " ", "1;36").add((pi < 9 ? " " : "") + std::to_string(pi + 1), "2").add(" ");
        r.add(m.patterns[pi].name, pi == m.cur ? "1" : "").pad(LEFT);
        for (int b = first; b < first + visible; b++) {
            auto at = [&](int bar) { return drag_bars_.count(bar) ? drag_bars_.at(bar) - 1 : bar < (int)m.song.size() ? m.song[bar] : -1; };
            bool set = at(b) == pi;
            bool start = set && (b == 0 || at(b - 1) != pi);
            bool pending = drag_ >= 0 && drag_bars_.count(b);
            std::string cell = !set ? (b % 4 == 0 ? "·   " : "    ") : start ? "▐███" : "████";
            int mark = pi != song_cur_row_ ? 0 : b == song_cur_bar_ ? 1 : b >= std::min(song_cur_bar_, song_anchor_) && b <= std::max(song_cur_bar_, song_anchor_) ? 2 : 0;
            if (mark == 1) cx_ = r.w, cy_ = (int)lines.size();
            r.add(cell, marked(!set ? "2" : pending ? "1;35" : b == play_bar && m.playing ? "1;32" : "36", mark).c_str());
        }
        geo_.row.push_back(pi + 1);
        lines.push_back(r.s);
    }

    // The automations: the curve as a filled area, AUTO_H rows of eighth blocks, four columns a bar; the held ends
    // dim, the columns with a point yellow. The label holds the shape and the range.
    static const char* const blocks[9] = {" ", "▁", "▂", "▃", "▄", "▅", "▆", "▇", "█"};
    for (int ai = 0; ai < na; ai++) {
        AutoInfo a{target_name(m, m.autos[ai].target), m.autos[ai].step, false, 0, 1, m.autos[ai].points, -1};
        a.onoff = m.autos[ai].target.track && !m.autos[ai].target.fx && (m.autos[ai].target.param == "mute" || m.autos[ai].target.param == "solo");
        if (auto_range) std::tie(a.lo, a.hi) = auto_range(a.name);
        geo_.autos.push_back(a);
    }
    for (int k = 0; k < vis_a; k++) {
        int ai = song_auto_ + k;
        AutoInfo& a = geo_.autos[ai];
        a.y = (int)lines.size();
        AutoInfo e = a;  // what is drawn: the point being dragged at its new place
        if (auto_drag_.on && auto_drag_.idx == ai) {
            std::erase_if(e.pts, [&](auto& p) { return p.bar == auto_drag_.old_bar; });
            e.pts.insert(std::upper_bound(e.pts.begin(), e.pts.end(), auto_drag_.bar, [](double b, auto& p) { return b < p.bar; }),
                         AutoPoint{auto_drag_.bar, (float)auto_val(e, auto_drag_.f)});
        }
        std::string unit = unit_for ? unit_for("auto " + a.name) : "";
        std::vector<Row> out(AUTO_H, Row{W});
        bool here = song_cur_row_ == np + ai;
        auto label = [&](const std::string& t) { return u8cut(t, LEFT - 2); };  // longer would push the curve aside
        if (here && song_label_) cx_ = 1, cy_ = a.y;
        out[0].add(" ").add(label(a.name), here ? marked("1", song_label_).c_str() : "");
        out[1].add(" ").add(label(std::string(a.step ? "step" : "linear") + (e.pts.empty() ? ", no points" : "")), "2");
        out[2].add(" ").add(label(with_unit(fmt(a.lo, 1), unit) + " … " + with_unit(fmt(a.hi, 1), unit)), "2");
        for (auto& r : out) r.pad(LEFT);
        for (int b = first; b < first + visible; b++) {
            bool cur = here && !song_label_ && b == song_cur_bar_;
            if (cur) cx_ = out[0].w, cy_ = a.y;
            for (int c = 0; c < CW; c++) {
                double pos = b + 1 + (c + 0.5) / CW;
                bool pt = std::any_of(e.pts.begin(), e.pts.end(), [&](auto& p) { return (int)std::floor((p.bar - 1) * CW + 1e-9) == b * CW + c; });
                bool held = e.pts.empty() || pos < e.pts.front().bar || pos > e.pts.back().bar;
                int level = e.pts.empty() ? 0 : (int)std::lround(auto_frac(e, auto_at(e, pos)) * AUTO_H * 8);
                for (int r = 0; r < AUTO_H; r++) {
                    int fill = std::clamp(level - (AUTO_H - 1 - r) * 8, r == AUTO_H - 1 ? 1 : 0, 8);  // the bottom row always shows the line
                    bool top = pt && (level - 1) / 8 == AUTO_H - 1 - r;
                    std::string style = pt ? "1;33" : held ? "2" : "36";
                    out[r].add(top ? "●" : e.pts.empty() ? (r == AUTO_H - 1 ? "·" : " ") : blocks[fill], marked(style, cur).c_str());
                }
            }
        }
        for (auto& r : out) {
            geo_.row.push_back(0);
            lines.push_back(r.s);
        }
    }
    {
        Row r{W};
        bool cur = song_cur_row_ == np + na;
        r.add(" ").add("+ automation", marked("2", cur).c_str());
        if (cur) cx_ = 1, cy_ = (int)lines.size();
        geo_.add_y = (int)lines.size();
        geo_.row.push_back(0);
        lines.push_back(r.s);
    }
    (void)rt;
}

void Tui::pattern_body(const Model& m, const Runtime& rt, int W, int step, std::vector<std::string>& lines) {
    // The current pattern, and a map of all of them: a square each, two per character (▀ with a colour for the
    // upper half and a background for the lower), the current one bright.
    constexpr int FIELD = 16;
    Row tabs{W};
    std::string field = " " + std::to_string(m.cur + 1) + ":" + m.patterns[m.cur].name;
    if (mark_of(Cur::PATTERN, 0, 0)) cx_ = 0, cy_ = 1;
    tabs.add(field + std::string(std::max(0, FIELD - u8len(field)), ' '), (mark_of(Cur::PATTERN, 0, 0) ? "1;" + cursor_sgr() : std::string("1;7")).c_str()).add(" ");
    geo_.pattern_field = {0, FIELD};
    geo_.mini_x = tabs.w;
    auto square = [&](size_t i) { return std::string((int)i == m.cur ? "45" : "238"); };
    for (size_t i = 0; i < m.patterns.size(); i += 2) {
        std::string sgr = "38;5;" + square(i) + (i + 1 < m.patterns.size() ? ";48;5;" + square(i + 1) : "");
        tabs.add("▀", sgr.c_str());
    }
    lines.push_back(tabs.s);

    // A wider window gives the name column room for the longest track name (up to 12 and beyond if there is room).
    int longest = 0;
    for (auto& t : m.tracks) longest = std::max(longest, u8len(t.name));
    for (auto& l : m.lfos) longest = std::max(longest, u8len(l.name));
    int ex = std::clamp(longest + 1 - NAME_W, 0, std::max(0, W - MIN_W)), grid = GRID + ex;
    geo_.name_end = NAME_W + 3 + ex;

    // With room for all bars, beats get a gap (20 cols per bar), else only bars (17).
    int bars_n = m.bars();
    bool gaps = (W - grid) / 20 >= bars_n;
    int bar_w = gaps ? 20 : 17, beat_w = gaps ? 5 : 4;
    int bars_fit = std::max(1, (W - grid) / bar_w);
    auto steps_of = [&](const TrackModel& t) -> const TrackSteps& { return t.steps[m.cur]; };

    for (auto& t : m.tracks) {
        TrackInfo ti{t.name, t.kind, t.sample, t.channel, t.mute, t.solo, t.gain_db, {}, t.free, t.env, {}, 0, {}};
        for (auto& f : t.fx) ti.fx.emplace_back(f.plugin, f.bypass);
        ti.ghost_vel = t.ghost_vel;
        ti.vcf = t.vcf;
        for (auto& g : t.ghost)
            if (std::string n = target_name(m, g.target); n.size() > t.name.size()) ti.ghost.emplace_back(n.substr(t.name.size() + 1), g.offset);
        geo_.info.push_back(ti);
    }
    for (auto& f : m.master_fx) geo_.master_fx.emplace_back(f.plugin, f.bypass);
    for (auto& l : m.lfos) {
        LfoInfo li{0, l.name, l.shape, l.rate, "", l.depth, l.phase, l.reset, l.uni, l.oneshot, {}};
        for (auto& t : m.tracks)
            if (t.id == l.trigger) li.trigger = t.name;
        for (auto& route : l.routes) li.routes.emplace_back(target_name(m, route.target), route.amount);
        geo_.lfos.push_back(std::move(li));
    }
    // The keyboard cursor's rows: the tracks in display order (free ones last), what it can reach, the locks.
    geo_.texts.resize(m.tracks.size());
    geo_.nsteps.assign(m.tracks.size(), 0);
    geo_.locks.resize(m.tracks.size());
    std::vector<int> row_of(m.tracks.size());
    for (int pass = 0; pass < 2; pass++)
        for (size_t i = 0; i < m.tracks.size(); i++) {
            auto& t = m.tracks[i];
            if (t.free != (pass == 1)) continue;
            geo_.order.push_back((int)i + 1);
            row_of[i] = (int)geo_.order.size();
            geo_.texts[i] = pattern_steps(steps_of(t).pattern);
            geo_.nsteps[i] = t.free ? (int)geo_.texts[i].size() : bars_n * STEPS_PER_BAR;
            for (auto& l : steps_of(t).locks)
                if (std::string n = target_name(m, l.target); n.size() > t.name.size()) geo_.locks[i].push_back({l.step, n.substr(t.name.size() + 1), l.cond, l.value});
        }
    int lfo_row = (int)geo_.order.size() + 1, master_row = lfo_row + (int)m.lfos.size();
    if (!m.tracks.empty()) fix_cursor();  // without tracks it stays where it was, to be on the first step when there are some
    if (refresh_menu_) refresh_menu_ = false, refresh_menu();

    // The page follows the playhead, but after the cursor moved it shows the cursor until the playhead turns the page.
    int play_page = step / STEPS_PER_BAR / bars_fit;
    if (play_page != last_play_page_) follow_cursor_ = false, last_play_page_ = play_page;
    bool on_step = cur_.kind == Cur::STEP && row_track(cur_.row) > 0 && !m.tracks[row_track(cur_.row) - 1].free;
    int first_bar = (follow_cursor_ && on_step ? cur_.idx / STEPS_PER_BAR / bars_fit : play_page) * bars_fit;
    int shown = std::min(bars_fit, bars_n - first_bar);
    geo_.grid = grid, geo_.first_bar = first_bar, geo_.bar_w = bar_w, geo_.beat_w = beat_w, geo_.visible = shown;

    Row ruler{W};
    ruler.pad(grid);
    for (int b = first_bar; b < first_bar + shown; b++) {
        std::vector<std::string> cells(bar_w, " ");
        std::string num = std::to_string(b + 1);
        for (size_t i = 0; i < num.size(); i++) cells[i] = num.substr(i, 1);
        for (int q = 1; q < 4; q++)
            if (cells[q * beat_w] == " ") cells[q * beat_w] = "·";
        for (int q = 0; q < 4; q++)
            for (int k = 0; k < 4; k++)
                if (b * STEPS_PER_BAR + q * 4 + k == step) cells[q * beat_w + k] = "▼";
        for (auto& c : cells) ruler.add(c, c == "▼" ? "1;33" : "2");
    }
    if (first_bar + shown == bars_n) ruler.add("⟲", "2");
    lines.push_back(ruler.s);

    bool any_solo = std::any_of(m.tracks.begin(), m.tracks.end(), [](auto& t) { return t.solo; });
    // Index, name, gain, flags, meter; the grid starts at GRID.
    auto head = [&](size_t i, bool& audible) {
        auto& t = m.tracks[i];
        audible = !t.mute && (!any_solo || t.solo);
        Row r{W};
        auto mark = [&](Cur::Kind k) {
            int mk = mark_of(k, row_of[i], 0);
            if (mk == 1) cx_ = r.w, cy_ = (int)lines.size();
            return mk;
        };
        r.add((i < 9 ? " " : "") + std::to_string(i + 1), "2").pad(3);
        r.add(t.name, marked(audible ? "1" : "2", mark(Cur::NAME)).c_str()).pad(12 + ex);
        bool drag_gain = val_.on && val_.moved && val_.kind == ValDrag::TRACK_GAIN && val_.track == (int)i + 1;
        r.add(fmt(drag_gain ? val_.value : t.gain_db, 1) + "dB", marked(drag_gain ? "1;35" : "2", mark(Cur::GAIN)).c_str()).pad(19 + ex);
        r.add(t.mute ? "M" : " ", "1;31").add(t.solo ? "S" : " ", "1;33");
        if (!steps_of(t).nudge.empty()) r.add("~", "36");
        if (t.choke) r.add("c" + std::to_string(t.choke), "36");
        r.pad(25 + ex);
        meter(r, rt.track_peak(t.id));
        return r.pad(grid);
    };
    // The effects behind a track (owner: its number, -1 = master) and a "+" to add one; all clickable.
    auto fx_cells = [&](Row& r, const std::vector<FxModel>& c, int owner) {
        int y = (int)lines.size();  // the line r is going to be
        int row = owner < 0 ? master_row : row_of[owner - 1];
        for (size_t i = 0; i < c.size(); i++) {
            std::string t = " " + c[i].plugin + (c[i].bypass ? "(off)" : "");
            geo_.fx.push_back({y, r.w, r.w + u8len(t), owner, (int)i});
            int mk = mark_of(Cur::FX, row, (int)i);
            if (mk == 1) cx_ = r.w + 1, cy_ = y;
            r.add(t, marked("2", mk).c_str());
        }
        geo_.fx.push_back({y, r.w, r.w + 2, owner, -1});
        int mk = mark_of(Cur::FX, row, (int)c.size());
        if (mk == 1) cx_ = r.w + 1, cy_ = y;
        r.add(" +", marked("36", mk).c_str());
    };
    auto mark_head = [&](int id) {
        geo_.head.resize(lines.size() + 1, 0);
        geo_.head.back() = id;
    };

    geo_.row.assign(lines.size(), 0);
    for (size_t i = 0; i < m.tracks.size(); i++) {
        auto& t = m.tracks[i];
        if (t.free) continue;
        bool audible;
        Row r = head(i, audible);
        std::string err;
        auto pat = parse_pattern(steps_of(t).pattern, err);
        auto dragged = drag_steps_.find((int)i + 1);
        for (int b = first_bar; b < first_bar + shown; b++) {
            for (int q = 0; q < 4; q++) {
                for (int k = 0; k < 4; k++) {
                    int gs = b * STEPS_PER_BAR + q * 4 + k;
                    Step st = pat.empty() ? Step{} : pat[gs % pat.size()];
                    if (drag_ >= 0 && dragged != drag_steps_.end() && dragged->second.count(gs))
                        r.add(vel_ ? glyph(vel_digit_ / 9.f) : drag_ == 2 ? "·" : "█", "1;35");
                    else {
                        std::string sgr = gs == step ? (st.repeats >= 2 && st.vel > 0 && audible ? hit_style(st, has_lock(steps_of(t), pat.empty() ? 0 : gs % pat.size()), true) : std::string("7")) : (st.vel > 0 || st.silent) && audible ? hit_style(st, has_lock(steps_of(t), pat.empty() ? 0 : gs % pat.size())) : "2";
                        int mk = mark_of(Cur::STEP, row_of[i], gs);
                        if (mk == 1) cx_ = r.w, cy_ = (int)lines.size();
                        r.add(step_glyph(st), marked(sgr, mk).c_str());
                    }
                }
                if (gaps || q == 3) r.add(" ");
            }
        }
        geo_.row.push_back((int)i + 1);
        mark_head((int)i + 1);
        fx_cells(r, t.fx, (int)i + 1);
        lines.push_back(r.s);
    }

    // Free tracks: each pattern on its own length, playhead = steps since rewind.
    long free_step = rt.engine.free_step.load();
    bool header = false;
    for (size_t i = 0; i < m.tracks.size(); i++) {
        auto& t = m.tracks[i];
        if (!t.free) continue;
        if (!header) {
            lines.push_back("");
            geo_.free_y = (int)lines.size();
            lines.push_back(Row{W}.pad(3).add("free", "2").s);
            header = true;
        }
        bool audible;
        Row r = head(i, audible);
        std::string err;
        auto pat = parse_pattern(steps_of(t).pattern, err);
        long len = (long)pat.size(), at = len ? free_step % len : 0;
        long fit = std::max(4, (W - grid) / 5 * 4), first = at / fit * fit;
        if (follow_cursor_ && cur_.kind == Cur::STEP && row_track(cur_.row) == (int)i + 1) first = cur_.idx / fit * fit;
        for (long k = first; k < std::min(len, first + fit); k++) {
            std::string sgr = k == at ? (pat[k].repeats >= 2 && pat[k].vel > 0 && audible ? hit_style(pat[k], has_lock(steps_of(t), k), true) : std::string("7")) : (pat[k].vel > 0 || pat[k].silent) && audible ? hit_style(pat[k], has_lock(steps_of(t), k)) : "2";
            int mk = mark_of(Cur::STEP, row_of[i], (int)k);
            if (mk == 1) cx_ = r.w, cy_ = (int)lines.size();
            r.add(step_glyph(pat[k]), marked(sgr, mk).c_str());
            if (k % 4 == 3) r.add(" ");
        }
        mark_head((int)i + 1);
        r.add(" (" + std::to_string(len) + ")", "2");
        fx_cells(r, t.fx, (int)i + 1);
        lines.push_back(r.s);
    }

    // LFOs: a dot swinging between -1 and +1, then the routes.
    if (!m.lfos.empty()) {
        lines.push_back("");
        lines.push_back(Row{W}.pad(3).add("lfo", "2").s);
    }
    for (size_t li = 0; li < m.lfos.size(); li++) {
        auto& l = m.lfos[li];
        Row r{W};
        geo_.lfos[li].y = (int)lines.size();
        auto cell = [&](int idx, const std::string& text, const char* sgr) {
            int mk = mark_of(Cur::LFO, lfo_row + (int)li, idx);
            if (mk == 1) cx_ = r.w, cy_ = (int)lines.size();
            geo_.lfos[li].x0[idx] = r.w;
            r.add(text, marked(sgr, mk).c_str());
            geo_.lfos[li].x1[idx] = r.w;
        };
        r.pad(3);
        cell(0, shorten(l.name, 8 + ex), "1");
        r.pad(12 + ex);
        cell(1, l.shape + " " + l.rate, "2");
        r.pad(23 + ex);
        if (l.reset) r.add("R", "36");
        if (l.uni) r.add("U", "36");
        r.pad(25 + ex);
        int dot = std::clamp((int)std::lround((rt.lfo_value(l.id) + 1) * 4), 0, 8);
        for (int k = 0; k < 9; k++) r.add(k == dot ? "●" : k == 4 ? "┼" : "─", k == dot ? "1;35" : "2");
        r.pad(grid);
        std::string routes;
        if (l.trigger)
            for (auto& t : m.tracks)
                if (t.id == l.trigger) routes += " ⚡" + t.name + (l.oneshot ? " 1x" : "");
        for (auto& route : l.routes) routes += (routes.empty() || routes.find("→") == std::string::npos ? " → " : ", ") + target_name(m, route.target) + " " + fmt(route.amount);
        cell(2, routes.empty() ? " + route" : routes, routes.empty() ? "36" : "2");
        lines.push_back(r.s);
    }

    Row mr{W};
    bool drag_master = val_.on && val_.moved && val_.kind == ValDrag::MASTER_GAIN;
    int master_mark = mark_of(Cur::GAIN, master_row, 0);
    mr.pad(3).add("master", "1").pad(12 + ex);
    if (master_mark == 1) cx_ = mr.w, cy_ = (int)lines.size() + 1;  // behind the blank line
    mr.add(fmt(drag_master ? val_.value : m.master_db, 1) + "dB", marked(drag_master ? "1;35" : "2", master_mark).c_str()).pad(25 + ex);
    meter(mr, rt.master_peak());
    mr.pad(grid);
    lines.push_back("");
    mark_head(-1);
    fx_cells(mr, m.master_fx, -1);
    lines.push_back(mr.s);
}
