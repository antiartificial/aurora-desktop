#include "vterm_terminal.h"

#include <cstdlib>
#include <chrono>
#include <cerrno>
#include <iostream>
#include <cstring>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include <string>
#include <thread>

namespace {
void check(bool ok, const char* what) {
    if (!ok) { std::cerr << "FAIL: " << what << '\n'; std::exit(1); }
}

int paste_child() {
    termios tty{};
    if (tcgetattr(STDIN_FILENO, &tty) != 0) return 9;
    tty.c_lflag &= static_cast<tcflag_t>(~(ICANON | ECHO));
    if (tcsetattr(STDIN_FILENO, TCSANOW, &tty) != 0) return 9;
    static constexpr char enable[] = "\x1b[?2004h";
    if (write(STDOUT_FILENO, enable, sizeof(enable) - 1) != sizeof(enable) - 1) return 10;
    static constexpr char expected[] = "\x1b[200~hello\n\x1b[201~";
    char received[sizeof(expected) - 1];
    size_t offset = 0;
    while (offset < sizeof(received)) {
        const ssize_t n = read(STDIN_FILENO, received + offset, sizeof(received) - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return 11;
        offset += static_cast<size_t>(n);
    }
    if (std::memcmp(received, expected, sizeof(received)) != 0) return 12;
    static constexpr char ok[] = "paste-ok\n";
    return write(STDOUT_FILENO, ok, sizeof(ok) - 1) == sizeof(ok) - 1 ? 0 : 13;
}
}

int main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], "--paste-child") == 0) return paste_child();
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
    term.Draw(surface, fixed, fixed, fixed, fixed, font_size, 0, 0, 8, 16,
              au_color{220, 220, 220, 255}, au_color{10, 10, 10, 255});
    au_surface_free(surface);

    term.Resize(4, 20);
    check(term.rows() == 4 && term.columns() == 20, "terminal resize");
    term.Feed("\x1b[?1049hALT\x1b[?1049l", 19);
    check(term.GetCell(0, 0, &cell) && cell.chars[0] == 'h', "alternate screen restores primary");

    // Applications commonly enable bracketed paste in editors and shells. Verify
    // it is surfaced by the parser so TerminalSession can frame a whole paste.
    term.Feed("\x1b[?2004h", 8);
    check(term.bracketed_paste(), "bracketed-paste mode is reported");
    term.Feed("\x1b[?2004l", 8);
    check(!term.bracketed_paste(), "bracketed-paste mode can be disabled");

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

    aurora::terminal::TerminalSession paste_session({"/proc/self/exe", "--paste-child"}, 3, 24);
    bool paste_enabled = false;
    for (int i = 0; i < 200 && !paste_enabled; ++i) {
        paste_session.Pump();
        paste_enabled = paste_session.terminal().bracketed_paste();
        if (!paste_enabled) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    check(paste_enabled, "PTY child enables bracketed paste");
    check(paste_session.Paste("hello\n"), "bracketed paste is accepted");
    for (int i = 0; i < 200 && !paste_session.PollExit(); ++i) {
        paste_session.Pump();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    paste_session.Pump();
    check(paste_session.terminal().GetCell(0, 0, &cell) && cell.chars[0] == 'p',
          "PTY child received complete bracketed paste and acknowledged it");
    const auto paste_status = paste_session.PollExit();
    check(paste_status && WIFEXITED(*paste_status) && WEXITSTATUS(*paste_status) == 0,
          "bracketed-paste PTY child exits successfully");
    std::cout << "libvterm parser, screen, resize, ANSI color, alternate screen, bracketed paste, and key paths passed\n";
}
