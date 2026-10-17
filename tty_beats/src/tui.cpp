#include "tui.h"
#include "util.h"

#include <algorithm>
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

}  // namespace

Tui::Tui() {
    tcgetattr(0, &saved_);
    termios raw = saved_;
    raw.c_lflag &= ~(ICANON | ECHO);
    raw.c_iflag &= ~(IXON | ICRNL);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    tcsetattr(0, TCSANOW, &raw);
    std::string s = "\x1b[?1049h\x1b[2J\x1b[?1000h\x1b[?1006h";  // alt screen, mouse (SGR)
    (void)!write(1, s.data(), s.size());
}

Tui::~Tui() {
    std::string s = "\x1b[?1000l\x1b[?1006l\x1b[?1049l\x1b[?25h";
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

void Tui::key(const std::string& seq) {
    auto next = [&](size_t p) { do p++; while (p < input_.size() && (input_[p] & 0xC0) == 0x80); return p; };
    auto prev = [&](size_t p) { do p--; while (p > 0 && (input_[p] & 0xC0) == 0x80); return p; };
    if (seq.starts_with("\x1b[<")) {  // mouse: 64 wheel up, 65 wheel down
        int button = atoi(seq.c_str() + 3);
        if (button == 64) scroll_ += 3;
        else if (button == 65) scroll_ = std::max(0, scroll_ - 3);
    } else if (seq == "\x1b[A" && hist_pos_ > 0) {
        input_ = history_[--hist_pos_];
        cursor_ = input_.size();
    } else if (seq == "\x1b[B" && hist_pos_ < history_.size()) {
        input_ = ++hist_pos_ < history_.size() ? history_[hist_pos_] : "";
        cursor_ = input_.size();
    } else if (seq == "\x1b[C" && cursor_ < input_.size()) cursor_ = next(cursor_);
    else if (seq == "\x1b[D" && cursor_ > 0) cursor_ = prev(cursor_);
    else if (seq == "\x1b[H") cursor_ = 0;
    else if (seq == "\x1b[F") cursor_ = input_.size();
    else if (seq == "\x1b[3~" && cursor_ < input_.size()) input_.erase(cursor_, next(cursor_) - cursor_);
    else if (seq == "\x1b[5~") scroll_ += 10;
    else if (seq == "\x1b[6~") scroll_ = std::max(0, scroll_ - 10);
}

std::vector<std::string> Tui::read_lines() {
    char buf[256];
    ssize_t n = read(0, buf, sizeof buf);
    for (ssize_t i = 0; i < n; i++) {
        char c = buf[i];
        if (!esc_.empty()) {
            esc_ += c;
            if (esc_.size() == 2 && c != '[') esc_.clear();
            else if (esc_.size() >= 3 && (isalpha((unsigned char)c) || c == '~')) key(esc_), esc_.clear();
            else if (esc_.size() > 32) esc_.clear();
        } else if (c == 27) {
            esc_ = "\x1b";
        } else if (c == '\r' || c == '\n') {
            if (input_.empty()) continue;
            history_.push_back(input_);
            hist_pos_ = history_.size();
            done_.push_back(input_);
            input_.clear();
            cursor_ = 0;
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

    int loop_steps = m.loop_bars * STEPS_PER_BAR;
    int step = (int)rt.engine.position.load() % loop_steps;
    // With room for all bars, beats get a gap (20 cols per bar), else only bars (17).
    bool gaps = (W - GRID) / 20 >= m.loop_bars;
    int bar_w = gaps ? 20 : 17, beat_w = gaps ? 5 : 4;
    int bars_fit = std::max(1, (W - GRID) / bar_w);
    int first_bar = step / STEPS_PER_BAR / bars_fit * bars_fit;
    int shown = std::min(bars_fit, m.loop_bars - first_bar);
    std::vector<std::string> lines;

    Row h{W};
    h.add(" tty_beats ", "1;7").add("  ");
    if (m.playing) h.add("▶ playing", "1;32");
    else h.add("■ stopped", "2");
    h.add("  " + fmt(m.bpm) + " bpm", "1");
    h.add("  loop " + std::to_string(m.loop_bars) + (m.loop_bars > 1 ? " bars" : " bar"));
    h.add("  " + pos_str(step), "1;33");
    std::string eng = std::string(jack ? "jack " : "offline ") + fmt(rt.engine.sr / 1000, 1) + " kHz ";
    h.pad(W - u8len(eng)).add(eng, "2");
    lines.push_back(h.s);
    lines.push_back("");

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
    if (first_bar + shown == m.loop_bars) ruler.add("⟲", "2");
    lines.push_back(ruler.s);

    bool any_solo = std::any_of(m.tracks.begin(), m.tracks.end(), [](auto& t) { return t.solo; });
    // Index, name, gain, flags, meter; the grid starts at GRID.
    auto head = [&](size_t i, bool& audible) {
        auto& t = m.tracks[i];
        audible = !t.mute && (!any_solo || t.solo);
        Row r{W};
        r.add((i < 9 ? " " : "") + std::to_string(i + 1), "2").pad(3);
        r.add(t.name, audible ? "1" : "2").pad(12);
        r.add(fmt(t.gain_db, 1) + "dB", "2").pad(19);
        r.add(t.mute ? "M" : " ", "1;31").add(t.solo ? "S" : " ", "1;33");
        if (!t.nudge.empty()) r.add("~", "36");
        if (t.choke) r.add("c" + std::to_string(t.choke), "36");
        r.pad(25);
        meter(r, rt.track_peak(t.id));
        return r.pad(GRID);
    };
    auto fx_names = [](const std::vector<FxModel>& c) {
        std::string s;
        for (auto& f : c) s += " " + f.plugin + (f.bypass ? "(off)" : "");
        return s;
    };

    for (size_t i = 0; i < m.tracks.size(); i++) {
        auto& t = m.tracks[i];
        if (t.free) continue;
        bool audible;
        Row r = head(i, audible);
        std::string err;
        auto pat = parse_pattern(t.pattern, err);
        for (int b = first_bar; b < first_bar + shown; b++) {
            for (int q = 0; q < 4; q++) {
                for (int k = 0; k < 4; k++) {
                    int gs = b * STEPS_PER_BAR + q * 4 + k;
                    float v = pat.empty() ? 0 : pat[gs % pat.size()];
                    r.add(glyph(v), gs == step ? "7" : (v > 0 && audible) ? "36" : "2");
                }
                if (gaps || q == 3) r.add(" ");
            }
        }
        lines.push_back(r.add(fx_names(t.fx), "2").s);
    }

    // Free tracks: each pattern on its own length, playhead = steps since rewind.
    long free_step = rt.engine.free_step.load();
    bool header = false;
    for (size_t i = 0; i < m.tracks.size(); i++) {
        auto& t = m.tracks[i];
        if (!t.free) continue;
        if (!header) {
            lines.push_back("");
            lines.push_back(Row{W}.pad(3).add("free", "2").s);
            header = true;
        }
        bool audible;
        Row r = head(i, audible);
        std::string err;
        auto pat = parse_pattern(t.pattern, err);
        long len = (long)pat.size(), at = len ? free_step % len : 0;
        long fit = std::max(4, (W - GRID) / 5 * 4), first = at / fit * fit;
        for (long k = first; k < std::min(len, first + fit); k++) {
            r.add(glyph(pat[k]), k == at ? "7" : (pat[k] > 0 && audible) ? "36" : "2");
            if (k % 4 == 3) r.add(" ");
        }
        lines.push_back(r.add(" (" + std::to_string(len) + ")" + fx_names(t.fx), "2").s);
    }

    // LFOs: a dot swinging between -1 and +1, then the routes.
    if (!m.lfos.empty()) {
        lines.push_back("");
        lines.push_back(Row{W}.pad(3).add("lfo", "2").s);
    }
    for (auto& l : m.lfos) {
        Row r{W};
        r.pad(3).add(l.name, "1").pad(12).add(l.shape + " " + l.rate, "2").pad(23);
        if (l.reset) r.add("R", "36");
        r.pad(25);
        int dot = std::clamp((int)std::lround((rt.lfo_value(l.id) + 1) * 4), 0, 8);
        for (int k = 0; k < 9; k++) r.add(k == dot ? "●" : k == 4 ? "┼" : "─", k == dot ? "1;35" : "2");
        r.pad(GRID);
        std::string routes;
        for (auto& route : l.routes) routes += (routes.empty() ? " → " : ", ") + target_name(m, route.target) + " " + fmt(route.amount);
        lines.push_back(r.add(routes, "2").s);
    }

    Row mr{W};
    mr.pad(3).add("master", "1").pad(12).add(fmt(m.master_db, 1) + "dB", "2").pad(25);
    meter(mr, rt.master_peak());
    mr.pad(GRID);
    mr.add(fx_names(m.master_fx), "2");
    lines.push_back("");
    lines.push_back(mr.s);

    if ((int)lines.size() > H - 4) lines.resize(std::max(0, H - 4));
    lines.push_back("\x1b[2m" + repeat("─", W) + "\x1b[0m");

    int log_rows = H - 3 - (int)lines.size();
    scroll_ = std::clamp(scroll_, 0, std::max(0, (int)log_.size() - log_rows));
    int end = (int)log_.size() - scroll_, begin = std::max(0, end - log_rows);
    for (int i = 0; i < log_rows - (end - begin); i++) lines.push_back("");
    for (int i = begin; i < end; i++) {
        auto& [kind, text] = log_[i];
        const char* sgr = kind == USER ? "1" : kind == REMOTE ? "36" : kind == ERROR ? "31" : "";
        lines.push_back(Row{W}.add(text, sgr).s);
    }

    // input box
    std::string hint = scroll_ ? " scrolled · PgDn " : " help · status · quit ";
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

    for (int i = 0; i < (int)lines.size() && i < H; i++) out += lines[i] + "\x1b[K" + (i < H - 1 ? "\r\n" : "");
    out += "\x1b[" + std::to_string(H - 1) + ";" + std::to_string(5 + cur - skip) + "H\x1b[?25h";
    for (size_t off = 0; off < out.size();) {
        ssize_t w = write(1, out.data() + off, out.size() - off);
        if (w <= 0) break;
        off += w;
    }
}
