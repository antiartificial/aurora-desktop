#include "vterm_terminal.h"

#include <cstdlib>
#include <chrono>
#include <iostream>
#include <string>
#include <thread>

namespace {
void check(bool ok, const char* what) {
    if (!ok) { std::cerr << "FAIL: " << what << '\n'; std::exit(1); }
}
}

int main() {
    std::string pty_input;
    aurora::terminal::VTermTerminal term(3, 12, [&](const char* p, size_t n) { pty_input.append(p, n); });
    term.Feed("hello", 5);
    VTermScreenCell cell{};
    check(term.GetCell(0, 0, &cell) && cell.chars[0] == 'h', "plain shell output");
    check(term.cursor().col == 5, "cursor advances with text");

    term.Feed("\x1b[31mR\x1b[0m", 10);
    check(term.GetCell(0, 5, &cell) && cell.chars[0] == 'R', "colored text retained");
    check(VTERM_COLOR_IS_INDEXED(&cell.fg) && cell.fg.indexed.idx == 1, "ANSI foreground color");
    au_font fixed{};
    float font_size = 0;
    check(au_font_system("fixed", &fixed, &font_size) != 0, "Aurora fixed font available");
    au_surface* surface = au_surface_new(120, 80, 1.0);
    term.Draw(surface, fixed, font_size, 0, 0, 8, 16,
              au_color{220, 220, 220, 255}, au_color{10, 10, 10, 255});
    au_surface_free(surface);

    term.Resize(4, 20);
    check(term.rows() == 4 && term.columns() == 20, "terminal resize");
    term.Feed("\x1b[?1049hALT\x1b[?1049l", 19);
    check(term.GetCell(0, 0, &cell) && cell.chars[0] == 'h', "alternate screen restores primary");

    au_key key{};
    key.pressed = 1;
    key.raw_char = 'x';
    key.utf8[0] = 'x';
    term.Key(key);
    check(pty_input == "x", "typed key encoded to PTY output");
    key.raw_char = 0x1c;
    key.utf8[0] = 0;
    term.Key(key);
    check(pty_input.find("\x1b[D") != std::string::npos, "cursor key encoded");

    int wakes = 0;
    aurora::terminal::TerminalSession session(
        {"/bin/sh", "-c", "printf '\\033[32mready\\033[0m'"}, 3, 12, [&] { ++wakes; });
    for (int i = 0; i < 200 && !session.PollExit(); ++i) {
        session.Pump();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    session.Pump();
    check(session.terminal().GetCell(0, 0, &cell) && cell.chars[0] == 'r', "real shell PTY output");
    check(wakes > 0, "screen output requests a UI wake");
    std::cout << "libvterm parser, screen, resize, ANSI color, alternate screen, and key paths passed\n";
}
