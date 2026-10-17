// Terminal UI for tbd: track grid with playhead, log, command line.
// Plain ANSI escapes + termios, redrawn as a whole frame.
#pragma once
#include "engine.h"

#include <deque>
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
    void draw(const Model& m, const Runtime& rt, bool jack);

private:
    void key(const std::string& seq);

    termios saved_;
    std::string input_, esc_;
    size_t cursor_ = 0;  // byte offset into input_
    std::vector<std::string> history_;
    size_t hist_pos_ = 0;
    int scroll_ = 0;  // log lines scrolled back
    std::vector<std::string> done_;
    std::deque<std::pair<Kind, std::string>> log_;
    int last_w_ = 0, last_h_ = 0;
};
