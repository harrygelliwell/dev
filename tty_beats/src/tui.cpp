#include "tui.h"
#include "util.h"

#include <algorithm>
#include <cmath>
#include <sys/ioctl.h>
#include <unistd.h>
#include <utility>

namespace {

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

constexpr int GRID = 34;  // first grid column

// steps with parameter locks are underlined
std::string styled(const TrackSteps& t, long step, const std::string& sgr) {
    bool locked = std::any_of(t.locks.begin(), t.locks.end(), [&](auto& l) { return l.step == step; });
    return locked ? "4;" + sgr : sgr;
}

// A step's cell: the velocity as height. Repeats are braille dots from the bottom up, the faster the denser:
// 2 left column, 3 zigzag, 4-5 ladder, 6+ solid.
std::string step_glyph(const Step& s) {
    if (s.repeats < 2 || s.vel <= 0) return glyph(s.vel);
    static const int left[4] = {0x01, 0x02, 0x04, 0x40}, right[4] = {0x08, 0x10, 0x20, 0x80};  // dots by row, top to bottom
    int h = s.vel >= 0.9f ? 4 : s.vel >= 0.6f ? 3 : s.vel >= 0.35f ? 2 : 1, bits = 0;
    for (int r = 4 - h; r < 4; r++) {
        bool odd = (3 - r) % 2;  // counted from the bottom
        int n = s.repeats;
        bits |= n == 2 ? left[r] : n == 3 ? (odd ? right[r] : left[r]) : n < 6 ? left[r] | (odd ? 0 : right[r]) : left[r] | right[r];
    }
    int cp = 0x2800 + bits;
    return {(char)(0xE0 | cp >> 12), (char)(0x80 | (cp >> 6 & 0x3F)), (char)(0x80 | (cp & 0x3F))};
}

// conditional steps magenta; repeated ones from yellow to red, the faster the hotter; others cyan
const char* hit_color(const Step& s) {
    bool cond = s.cond.every > 1 || s.cond.prob < 1 || s.repeat_cond.every > 1 || s.repeat_cond.prob < 1;
    return cond ? "35" : s.repeats >= 16 ? "1;31" : s.repeats >= 8 ? "31" : s.repeats >= 4 ? "38;5;208" : s.repeats > 1 ? "33" : "36";
}

// repeated hits get a dark blue background, since braille dots are thin
std::string hit_style(const Step& s) { return std::string(hit_color(s)) + (s.repeats > 1 ? ";48;5;26" : ""); }

// The cursor cell: dark brown on a background that drifts slowly between orange and yellow like a lava lamp.
std::string cursor_sgr() {
    double t = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    double k = (std::sin(t * 0.9) + std::sin(t * 0.37 + 1.3) + 2) / 4;  // 0..1
    return "38;2;70;30;0;48;2;255;" + std::to_string(int(120 + 110 * k)) + ";" + std::to_string(int(40 * k));
}

// The cursor cell gets the lava background, a selected one a blue background.
std::string marked(std::string sgr, int mark) {
    if (mark == 1) return sgr + ";" + cursor_sgr();
    if (mark == 2) return sgr + ";48;5;24";
    return sgr;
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
std::string bump_nudge(const std::string& t, int delta) {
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
    int to = std::clamp(n + delta, -50, 50);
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
                if (geo_.lfos[i].y == y && x >= 3 && (x < 25 || x >= GRID)) return lfo_menu((int)i, x < 12 ? 0 : x < 25 ? 1 : 2, x, y), drag_ = -1, void();
        if (!geo_.song && btn == 0 && y == geo_.free_y && x >= 3 && x < 7) return free_menu(x, y), drag_ = -1, void();
        for (auto& f : geo_.fx)  // an effect or the "+" behind a track: menus
            if (!geo_.song && f.y == y && x >= f.x0 && x < f.x1) {
                if (btn == 0) fx_menu(f, x, y);
                drag_ = -1;
                return;
            }
        if (!geo_.song && y >= 0 && y < (int)geo_.head.size() && geo_.head[y] != 0 && x >= 3 && x < geo_.grid) {
            int n = geo_.head[y];
            bool gain = x >= 12 && x < 22;
            drag_ = -1;
            if (n < 0) {  // the master
                if (gain && btn == 0) grab(ValDrag::MASTER_GAIN, 0, geo_.master_db), drag_ = 0;
                return;
            }
            auto& t = geo_.info[n - 1];
            if (gain && btn == 0) grab(ValDrag::TRACK_GAIN, n, t.gain_db), drag_ = 0;  // a click mutes, a drag sets the gain
            else if (gain && btn == 2) done_.push_back("track " + std::to_string(n) + (t.solo ? " unsolo" : " solo"));
            else if (x < 12 && btn == 0) name_menu(n, x, y);
            return;
        }
        if (!geo_.song && y == 1) {  // the pattern field: a menu; the squares: switch
            int sq = x - geo_.mini_x, top = 2 * sq;
            if (x >= geo_.pattern_field[0] && x < geo_.pattern_field[1]) pattern_menu(x, y);
            else if (sq >= 0 && top < geo_.patterns)  // a cell holds two patterns: the upper, or the lower if that is current
                done_.push_back("switch " + std::to_string(top == geo_.cur && top + 1 < geo_.patterns ? top + 2 : top + 1));
            drag_ = -1;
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
                vel_base_ = t[0] == 'X' ? 9 : t[0] == 'o' ? 4 : isdigit((unsigned char)t[0]) ? t[0] - '0' : 7;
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
    if (popup_.open && !seq.starts_with("\x1b[<")) {  // the menu has the keyboard
        int n = (int)popup_.shown.size(), at = popup_.sel;
        if (seq == "\x1b[A") at--;
        else if (seq == "\x1b[B") at++;
        else if (seq == "\x1b[5~") at -= 8;
        else if (seq == "\x1b[6~") at += 8;
        else if (is({"\x1b[H", "\x1b[1~", "\x1bOH"})) at = 0;
        else if (is({"\x1b[F", "\x1b[4~", "\x1bOF"})) at = n;
        else if (is({"\x1b[1;3A", "\x1b[1;3B", "\x1b[1;4A", "\x1b[1;4B"})) {  // Alt+Up/Down: the value under the selection
            if (popup_.sel < n && popup_.items[popup_.shown[popup_.sel]].step) {
                std::string cmd = popup_.items[popup_.shown[popup_.sel]].step(seq[5] == 'A' ? 1 : -1, seq[4] == '4');
                if (!cmd.empty()) done_.push_back(cmd), refresh_menu_ = true;
            }
            return;
        } else if (seq == "\x1b[C") {  // right: into a submenu
            if (popup_.sel < n && popup_.items[popup_.shown[popup_.sel]].sub) choose();
            return;
        } else if (seq == "\x1b[D") {  // left: back to the menu above, or close
            if (menu_stack_.empty()) popup_.open = false;
            else popup_ = std::move(menu_stack_.back()), menu_stack_.pop_back();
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
        } else if (c == 0) {  // Ctrl+Space: play or stop; in the song view play or pause
            done_.push_back(geo_.playing ? (geo_.song ? "pause" : "stop") : geo_.song ? "play" : "rewind ; play");
        } else if (popup_.open) {  // typing filters the menu
            if (c == '\r' || c == '\n') choose();
            else if (c == 127 || c == 8) {
                while (!popup_.filter.empty() && (popup_.filter.back() & 0xC0) == 0x80) popup_.filter.pop_back();
                if (!popup_.filter.empty()) popup_.filter.pop_back();
                refilter();
            } else if ((unsigned char)c >= 32) {
                popup_.filter += c;
                refilter();
            }
        } else if (c == '\t') {
            done_.push_back(geo_.song ? "view pattern" : "view song");
        } else if (c == '^') {  // opens and closes the console
            console_ = !console_;
            if (prompt_) prompt_ = false, input_.clear(), cursor_ = 0;
        } else if (!typing()) {  // the keys drive the cursor
            fix_cursor();
            if (c == '\r' || c == '\n') enter_key();
            else if (c == ' ') toggle_key();
            else if (c == 127 || c == 8) clear_key();
            else if (c >= '1' && c <= '9') digit_key(c - '0');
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
    info_rows_ = console_ ? 0 : bottom;
    log_rows_ = std::max(5, bottom - 2);
    geo_.song = m.song_view;
    geo_.playing = m.playing;
    geo_.patterns = (int)m.patterns.size();
    geo_.cur = m.cur;
    for (auto& p : m.patterns) geo_.patterns_info.emplace_back(p.name, p.bars);
    geo_.cur_empty = std::none_of(m.tracks.begin(), m.tracks.end(), [&](const TrackModel& t) {
        std::string err;
        auto pat = parse_pattern(t.steps[m.cur].pattern, err);
        return std::any_of(pat.begin(), pat.end(), [](const Step& s) { return s.vel > 0; });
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

    int reserve = console_ ? 4 + log_rows_ : 2 + info_rows_;  // below the body: the separator and the command line box, or the separator, the info and one line
    if ((int)lines.size() > H - reserve) lines.resize(std::max(0, H - reserve));
    std::string place;  // where the terminal cursor goes: in the command line, else hidden
    if (console_) {
        while ((int)lines.size() < H - 4 - log_rows_) lines.push_back("");
        lines.push_back("\x1b[2m" + repeat("─", W) + "\x1b[0m");

        int log_rows = std::min(log_rows_, H - 3 - (int)lines.size());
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
    refilter();
    popup_.sel = std::clamp(old.sel, 0, std::max(0, (int)popup_.shown.size() - 1));
    popup_.top = old.top;
}

void Tui::open_menu(const std::string& title, std::vector<Popup::Item> items, const std::string& current, int x, int y) {
    if (!in_sub_) menu_stack_.clear();
    popup_ = {};
    popup_.open = true;
    popup_.title = title;
    popup_.items = std::move(items);
    popup_.ax = x, popup_.ay = y;
    refilter();
    for (size_t i = 0; i < popup_.shown.size(); i++)
        if (popup_.items[popup_.shown[i]].label == current) popup_.sel = (int)i;
}

namespace {
std::string quoted(const std::string& s) { return "\"" + s + "\""; }

// An LFO rate one step faster (dir > 0) or slower: note values along 1/32 .. 8 bars (keeping t and d), free
// rates by 0.1 hz (Shift 1). Shift on note values takes 4 steps. "" if it stays.
std::string step_rate(const std::string& r, int dir, bool shift) {
    if (r.ends_with("hz")) {
        double v = std::max(0.1, std::round((atof(r.c_str()) + dir * (shift ? 1 : 0.1)) * 10) / 10);
        return fmt(v, 1) + "hz";
    }
    static const std::vector<std::string> notes = {"8", "4", "2", "1", "1/2", "1/4", "1/8", "1/16", "1/32"};  // slow to fast
    std::string suffix = !r.empty() && (r.back() == 't' || r.back() == 'd') ? r.substr(r.size() - 1) : "";
    auto at = std::find(notes.begin(), notes.end(), r.substr(0, r.size() - suffix.size()));
    if (at == notes.end()) return "";
    int to = std::clamp((int)(at - notes.begin()) + dir * (shift ? 4 : 1), 0, (int)notes.size() - 1);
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
    } else {
        for (auto& [name, info] : choices ? choices("sample") : std::vector<std::pair<std::string, std::string>>{})
            items.push_back({name, info, track + " sample " + quoted(name)});
        std::vector<std::string> names;
        for (auto& it : items) names.push_back(it.label);
        current = menu_name(t.sample, names);
        title += "sample";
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
// on a synth's instrument: its params and the instrument. On the "+": add an effect.
void Tui::fx_menu(const FxHit& f, int x, int y) {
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
    bool instrument = !master && f.idx == 0 && geo_.info[f.track - 1].kind == "synth";
    for (auto& [name, info] : list("fx " + (master ? std::string("master") : std::to_string(f.track)) + " " + pos))
        items.push_back({name, info, pre + pos + " " + name + " ", true});
    auto submenu = [&](const std::string& label, const std::string& info, const std::string& title, std::vector<Popup::Item> opts, const std::string& current) {
        Popup::Item it{label, info, ""};
        it.sub = [this, title, opts, current, x, y] { open_menu(title, opts, current, x, y); };
        items.push_back(std::move(it));
    };
    std::vector<Popup::Item> opts;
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
            return [cmd, all, cur](int dir, bool) {
                int to = std::clamp((int)(std::find(all.begin(), all.end(), cur) - all.begin()) + dir, 0, (int)all.size() - 1);
                return all[to] == cur ? "" : cmd + all[to];
            };
        };
        submenu("shape", l.shape, opts, l.shape).step = [pre, cur = l.shape](int dir, bool) {
            int to = std::clamp((int)(std::find(shapes.begin(), shapes.end(), cur) - shapes.begin()) + dir, 0, (int)shapes.size() - 1);
            return shapes[to] == cur ? "" : pre + "shape " + shapes[to];
        };
        items.push_back({"rate", l.rate, pre + "rate ", true});
        items.back().step = [pre, r = l.rate](int dir, bool shift) {
            std::string n = step_rate(r, dir, shift);
            return n.empty() ? "" : pre + "rate " + n;
        };
        items.push_back({"depth", fmt(l.depth), pre + "depth ", true});
        items.back().step = [pre, d = l.depth](int dir, bool shift) {
            double v = std::clamp(std::round((d + dir * (shift ? 0.1 : 0.01)) * 100) / 100, 0.0, 1.0);
            return v == d ? "" : pre + "depth " + fmt(v);
        };
        items.push_back({"phase", fmt(l.phase) + "°", pre + "phase ", true});
        items.back().step = [pre, p = l.phase](int dir, bool shift) { return pre + "phase " + fmt(std::fmod(std::fmod(p + dir * (shift ? 10 : 1), 360) + 360, 360)); };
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
            items.back().step = [pre, target = target, a = (double)amount](int dir, bool shift) {
                return pre + "to " + target + " " + fmt(a + dir * std::max(0.1, std::fabs(a) / 20.0) * (shift ? 10 : 1));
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
    if (popup_.open) return popup_.open = false, true;
    if (prompt_) return prompt_ = false, input_.clear(), cursor_ = 0, true;
    return false;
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
        if (dx) song_cur_bar_ = std::clamp(song_cur_bar_ + dx * n, 0, MAX_SONG_BARS - 1);
        if (dy) song_cur_row_ = std::clamp(song_cur_row_ + dy * n, 0, std::max(0, geo_.patterns - 1));
        if (!select || dy) song_anchor_ = song_cur_bar_;
        song_follow_ = true;
        return;
    }
    Cur to = cur_;
    int t = row_track(cur_.row);
    if (select && far && dx && cur_.kind == Cur::STEP && t > 0) {  // whole blocks: 8 steps to the right; up and down stay one row
        int last = geo_.nsteps[t - 1] - 1;
        to.idx = std::clamp(dx > 0 ? (cur_.idx % 8 == 7 ? cur_.idx + 8 : cur_.idx | 7) : (cur_.idx % 8 == 0 ? cur_.idx - 8 : cur_.idx & ~7), 0, last);
    } else if (dx) {
        auto c = cells(cur_.row);
        auto it = std::find(c.begin(), c.end(), cur_);
        if (it == c.end()) return;
        int last = (int)c.size() - 1, i = (int)(it - c.begin());
        if (!far) {
            to = c[std::clamp(i + dx, 0, last)];
        } else {  // to the start of the next or this cell group: 8 steps, the effects, a single cell
            auto start = [&](const Cur& k) { return k.kind == Cur::STEP ? k.idx % 8 == 0 : k.kind == Cur::FX ? k.idx == 0 : true; };
            int j = std::clamp(i + dx, 0, last);
            while (j > 0 && j < last && !start(c[j])) j += dx;
            to = c[j];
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

// Space: set or clear the selected steps (as the first one is not), a song bar, mute a track, bypass an effect.
void Tui::toggle_key() {
    std::vector<std::string> cmds;
    int t = row_track(cur_.row);
    if (geo_.song) {
        int a = std::min(song_cur_bar_, song_anchor_) + 1, b = std::max(song_cur_bar_, song_anchor_) + 1;
        std::string bars = std::to_string(a) + " " + std::to_string(b);
        bool set = song_cur_bar_ < (int)geo_.song_bars.size() && geo_.song_bars[song_cur_bar_] == song_cur_row_;
        cmds.push_back(set ? "song rm " + bars : "song set " + std::to_string(song_cur_row_ + 1) + " " + bars);
    } else if (cur_.kind == Cur::STEP) {
        bool set = step_text(t, cur_.idx)[0] != '.';
        auto [r0, r1, s0, s1] = sel_rect();
        for (int row = r0; row <= r1; row++) {
            int tr = row_track(row), last = std::min(s1, geo_.nsteps[tr - 1] - 1);
            if (last >= s0)
                cmds.push_back("track " + std::to_string(tr) + " step " + std::to_string(s0 + 1) + (last > s0 ? "-" + std::to_string(last + 1) : "") + (set ? " ." : " x"));
        }
    } else if (cur_.kind == Cur::NAME) {
        cmds.push_back("track " + std::to_string(t) + (geo_.info[t - 1].mute ? " unmute" : " mute"));
    } else if (cur_.kind == Cur::FX) {
        auto& chain = t < 0 ? geo_.master_fx : geo_.info[t - 1].fx;
        if (cur_.idx < (int)chain.size())
            cmds.push_back((t < 0 ? "master fx " : "track " + std::to_string(t) + " fx ") + std::to_string(cur_.idx + 1) + " bypass " + (chain[cur_.idx].second ? "off" : "on"));
    }
    emit(cmds);
}

// Enter: the menu or the line to type for the cell.
void Tui::enter_key() {
    if (geo_.song) return;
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
    if (geo_.song) {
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

// 1-9: velocity of the selected steps; their other settings stay.
void Tui::digit_key(int d) {
    if (geo_.song || cur_.kind != Cur::STEP) return;
    std::vector<std::string> cmds;
    for (auto [t, s] : selected_steps()) {
        std::string x = step_text(t, s);
        cmds.push_back("track " + std::to_string(t) + " step " + std::to_string(s + 1) + " " + std::to_string(d) + (x[0] == '.' ? "" : x.substr(1)));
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
void Tui::field_key(int dir, bool shift) {
    if (geo_.song) return;
    if (cur_.kind == Cur::STEP) return repeat_key(dir);
    int t = row_track(cur_.row);
    std::string cmd;
    switch (cur_.kind) {
    case Cur::TEMPO: cmd = "tempo " + fmt(geo_.bpm + dir * (shift ? 10 : 1)); break;
    case Cur::PATTERN:
        if (geo_.cur + dir >= 0 && geo_.cur + dir < geo_.patterns) cmd = "switch " + std::to_string(geo_.cur + dir + 1);
        break;
    case Cur::BARS: cmd = "loop " + std::to_string(std::max(1, geo_.bars + dir * (shift ? 4 : 1))); break;
    case Cur::GAIN: cmd = (t > 0 ? "track " + std::to_string(t) + " gain " : "master gain ") + fmt((t > 0 ? geo_.info[t - 1].gain_db : geo_.master_db) + dir * (shift ? 5 : 0.5), 1); break;
    case Cur::NAME: {
        auto& i = geo_.info[t - 1];
        std::string track = "track " + std::to_string(t);
        if (i.kind == "midi") cmd = track + " midi " + std::to_string(std::clamp(i.channel + dir, 1, 16));
        else if (i.kind == "sample") {
            std::vector<std::string> names;
            for (auto& [name, info] : choices ? choices("sample") : std::vector<std::pair<std::string, std::string>>{}) names.push_back(name);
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
void Tui::nudge_key(int delta) {
    if (geo_.song || cur_.kind != Cur::STEP) return;
    std::vector<std::string> cmds;
    for (auto [t, s] : selected_steps()) {
        std::string x = bump_nudge(step_text(t, s), delta);
        if (!x.empty()) cmds.push_back("track " + std::to_string(t) + " step " + std::to_string(s + 1) + " " + x);
    }
    emit(cmds);
}

// Arrows move the cursor, with Shift far (8 steps, 4 bars, a section of rows; not up/down while selecting), with Ctrl they extend the selection;
// Alt+Up/Down changes the field (the repeats of a step, tempo, pattern, length, sample, MIDI channel, gain; Shift:
// bigger steps), Alt+Left/Right the microtiming. Not for synths and effects: a setting would be lost too fast.
bool Tui::cursor_key(const std::string& seq) {
    fix_cursor();
    auto is = [&](std::initializer_list<const char*> l) { return std::any_of(l.begin(), l.end(), [&](auto* x) { return seq == x; }); };
    if (seq == "\x1b[3~") return clear_key(), true;
    if (geo_.song && is({"\x1b[H", "\x1b[1~", "\x1bOH"})) return song_cur_bar_ = song_anchor_ = 0, song_follow_ = true, true;
    if (geo_.song && is({"\x1b[F", "\x1b[4~", "\x1bOF"})) return song_cur_bar_ = song_anchor_ = std::max(0, (int)geo_.song_bars.size() - 1), song_follow_ = true, true;
    char d = 0, mod = '1';
    if (seq.size() == 3 && seq.starts_with("\x1b[")) d = seq[2];
    else if (seq.size() == 6 && seq.starts_with("\x1b[1;")) d = seq[5], mod = seq[4];
    if (d < 'A' || d > 'D' || mod < '1' || mod > '8') return false;
    int dy = d == 'A' ? -1 : d == 'B' ? 1 : 0, dx = d == 'C' ? 1 : d == 'D' ? -1 : 0;
    bool shift = (mod - '1') & 1, alt = (mod - '1') & 2, ctrl = (mod - '1') & 4;  // the modifier is 1 + Shift 1 + Alt 2 + Ctrl 4
    if (alt) {
        if (dy) field_key(-dy, shift);
        else nudge_key(dx * (shift ? 10 : 1));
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
    r.push_back(t[0] == 'X' ? "X  accent (velocity 9)" : t[0] == 'o' ? "o  ghost note (velocity 4)" : isdigit((unsigned char)t[0]) ? std::string(1, t[0]) + "  velocity " + t[0] : "x  hit");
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
            items.push_back({"● " + l.name, "= " + fmt(l.value) + (l.cond.empty() ? "" : " {" + l.cond + "}"), pre + l.name + " ", true, pre + l.name + " off"});
        }
    for (auto& [name, info] : choices ? choices("lock " + std::to_string(t)) : std::vector<std::pair<std::string, std::string>>{})
        if (!active.count(name)) items.push_back({"  " + name, info, pre + name + " ", true, ""});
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
}

// The area below the grid while the console is folded: what the cursor cell is and what its keys do. For a step
// every symbol of its text is explained.
std::vector<std::string> Tui::info_lines() const {
    int t = row_track(cur_.row);
    if (geo_.song) {
        int row = std::clamp(song_cur_row_, 0, std::max(0, geo_.patterns - 1));
        int a = std::min(song_cur_bar_, song_anchor_), b = std::max(song_cur_bar_, song_anchor_);
        int at = song_cur_bar_ < (int)geo_.song_bars.size() ? geo_.song_bars[song_cur_bar_] : -1;
        return {"bar " + std::to_string(a + 1) + (b > a ? "-" + std::to_string(b + 1) : "") + " · row " + geo_.patterns_info[row].first,
                at >= 0 && at < geo_.patterns ? "plays pattern " + geo_.patterns_info[at].first : "empty: nothing plays here",
                "Space: set this pattern / clear · Del: clear · Ctrl+arrows: select bars"};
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
                "Enter: choose the " + std::string(i.kind == "sample" ? "sample" : i.kind == "synth" ? "instrument" : "MIDI channel") + " · Space: mute"};
    }
    case Cur::GAIN: return {n + " gain " + fmt(t > 0 ? geo_.info[t - 1].gain_db : geo_.master_db, 1) + " dB", "Enter: type a value"};
    case Cur::FX: {
        auto& chain = t > 0 ? geo_.info[t - 1].fx : geo_.master_fx;
        if (cur_.idx >= (int)chain.size()) return {n + ": add an effect", "Enter: choose one"};
        return {n + " effect " + chain[cur_.idx].first + (chain[cur_.idx].second ? " (bypassed)" : ""), "Enter: menu (bypass, remove, replace) · Space: bypass · Del: remove"};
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
    else fill(fl, "› " + p.filter, "", inner - 2);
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

// The song: one row per pattern, one 4-column cell per bar, a time scale and the loop markers above.
void Tui::song_body(const Model& m, const Runtime& rt, int W, int H, int step, std::vector<std::string>& lines) {
    constexpr int LEFT = 18, CW = 4;
    int visible = std::max(1, (W - LEFT) / CW);
    int rows = std::clamp(H - 4 - (console_ ? 4 + log_rows_ : 2 + info_rows_), 1, (int)m.patterns.size());
    song_cur_row_ = std::clamp(song_cur_row_, 0, (int)m.patterns.size() - 1);
    song_cur_bar_ = std::clamp(song_cur_bar_, 0, MAX_SONG_BARS - 1);
    song_anchor_ = std::clamp(song_anchor_, 0, MAX_SONG_BARS - 1);
    if (song_follow_) {  // scroll to the cursor after it moved
        song_bar_ = std::clamp(song_bar_, song_cur_bar_ - visible + 1, song_cur_bar_);
        song_row_ = std::clamp(song_row_, song_cur_row_ - rows + 1, song_cur_row_);
        song_follow_ = false;
    }
    int used = std::max<int>({(int)m.song.size(), m.loop_to, song_cur_bar_ + 1});
    song_bar_ = std::clamp(song_bar_, 0, std::max(0, std::min(MAX_SONG_BARS, used + 1) - 1));
    if (song_bar_ > MAX_SONG_BARS - visible) song_bar_ = std::max(0, MAX_SONG_BARS - visible);
    song_row_ = std::clamp(song_row_, 0, (int)m.patterns.size() - rows);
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

    // With room for all bars, beats get a gap (20 cols per bar), else only bars (17).
    int bars_n = m.bars();
    bool gaps = (W - GRID) / 20 >= bars_n;
    int bar_w = gaps ? 20 : 17, beat_w = gaps ? 5 : 4;
    int bars_fit = std::max(1, (W - GRID) / bar_w);
    auto steps_of = [&](const TrackModel& t) -> const TrackSteps& { return t.steps[m.cur]; };

    for (auto& t : m.tracks) {
        TrackInfo ti{t.name, t.kind, t.sample, t.channel, t.mute, t.solo, t.gain_db, {}, t.free};
        for (auto& f : t.fx) ti.fx.emplace_back(f.plugin, f.bypass);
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
    if (refresh_menu_) refresh_menu_ = false, refresh_menu();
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

    // The page follows the playhead, but after the cursor moved it shows the cursor until the playhead turns the page.
    int play_page = step / STEPS_PER_BAR / bars_fit;
    if (play_page != last_play_page_) follow_cursor_ = false, last_play_page_ = play_page;
    bool on_step = cur_.kind == Cur::STEP && row_track(cur_.row) > 0 && !m.tracks[row_track(cur_.row) - 1].free;
    int first_bar = (follow_cursor_ && on_step ? cur_.idx / STEPS_PER_BAR / bars_fit : play_page) * bars_fit;
    int shown = std::min(bars_fit, bars_n - first_bar);
    geo_.grid = GRID, geo_.first_bar = first_bar, geo_.bar_w = bar_w, geo_.beat_w = beat_w, geo_.visible = shown;

    Row ruler{W};
    ruler.pad(GRID);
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
        r.add(t.name, marked(audible ? "1" : "2", mark(Cur::NAME)).c_str()).pad(12);
        bool drag_gain = val_.on && val_.moved && val_.kind == ValDrag::TRACK_GAIN && val_.track == (int)i + 1;
        r.add(fmt(drag_gain ? val_.value : t.gain_db, 1) + "dB", marked(drag_gain ? "1;35" : "2", mark(Cur::GAIN)).c_str()).pad(19);
        r.add(t.mute ? "M" : " ", "1;31").add(t.solo ? "S" : " ", "1;33");
        if (!steps_of(t).nudge.empty()) r.add("~", "36");
        if (t.choke) r.add("c" + std::to_string(t.choke), "36");
        r.pad(25);
        meter(r, rt.track_peak(t.id));
        return r.pad(GRID);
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
                        std::string sgr = styled(steps_of(t), pat.empty() ? 0 : gs % pat.size(), gs == step ? std::string("7") : (st.vel > 0 && audible) ? hit_style(st) : "2");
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
        long fit = std::max(4, (W - GRID) / 5 * 4), first = at / fit * fit;
        if (follow_cursor_ && cur_.kind == Cur::STEP && row_track(cur_.row) == (int)i + 1) first = cur_.idx / fit * fit;
        for (long k = first; k < std::min(len, first + fit); k++) {
            std::string sgr = styled(steps_of(t), k, k == at ? std::string("7") : (pat[k].vel > 0 && audible) ? hit_style(pat[k]) : "2");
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
            r.add(text, marked(sgr, mk).c_str());
        };
        r.pad(3);
        cell(0, l.name, "1");
        r.pad(12);
        cell(1, l.shape + " " + l.rate, "2");
        r.pad(23);
        if (l.reset) r.add("R", "36");
        if (l.uni) r.add("U", "36");
        r.pad(25);
        int dot = std::clamp((int)std::lround((rt.lfo_value(l.id) + 1) * 4), 0, 8);
        for (int k = 0; k < 9; k++) r.add(k == dot ? "●" : k == 4 ? "┼" : "─", k == dot ? "1;35" : "2");
        r.pad(GRID);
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
    mr.pad(3).add("master", "1").pad(12);
    if (master_mark == 1) cx_ = mr.w, cy_ = (int)lines.size() + 1;  // behind the blank line
    mr.add(fmt(drag_master ? val_.value : m.master_db, 1) + "dB", marked(drag_master ? "1;35" : "2", master_mark).c_str()).pad(25);
    meter(mr, rt.master_peak());
    mr.pad(GRID);
    lines.push_back("");
    mark_head(-1);
    fx_cells(mr, m.master_fx, -1);
    lines.push_back(mr.s);
}
