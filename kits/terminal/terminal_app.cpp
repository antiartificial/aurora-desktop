#include "vterm_terminal.h"

#include "../ui/ui.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <linux/input-event-codes.h>
#include <memory>
#include <mutex>
#include <poll.h>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace aurora::ui;
using aurora::terminal::TerminalSession;

constexpr au_color kBackground{14, 17, 24, 255};
constexpr au_color kForeground{225, 231, 240, 255};
constexpr au_color kAccent{122, 162, 247, 255};
constexpr float kFontSize = 14.0f;
constexpr float kInset = 12.0f;

struct SharedSession {
    explicit SharedSession(const std::vector<std::string>& argv)
        : session(argv, 24, 80) {}
    TerminalSession session;
    std::mutex mutex;
    std::atomic<int> exit_code{-1};
};

class TerminalNode final : public Node {
public:
    TerminalNode(std::shared_ptr<SharedSession> session, au_font regular_font, au_font bold_font,
                 au_font italic_font, au_font bold_italic_font, float cell_w, float cell_h)
        : session_(std::move(session)), regular_font_(regular_font), bold_font_(bold_font),
          italic_font_(italic_font), bold_italic_font_(bold_italic_font),
          cell_w_(cell_w), cell_h_(cell_h) {}

    const char* Role() const override { return "terminal"; }
    Size Measure(const Env&, Constraints c) override {
        return Size{c.max_w > 0 ? c.max_w : 900, c.max_h > 0 ? c.max_h : 560};
    }
    void Place(Rect r) override {
        Node::Place(r);
        const int cols = std::max(1, static_cast<int>((r.w - 2 * kInset) / cell_w_));
        const int rows = std::max(1, static_cast<int>((r.h - 2 * kInset) / cell_h_));
        if (cols == columns_ && rows == rows_) return;
        columns_ = cols;
        rows_ = rows;
        std::lock_guard<std::mutex> lock(session_->mutex);
        session_->session.Resize(rows_, columns_);
    }
    void Draw(au_surface* surface, const Env&) override {
        au_fill_rect(surface, frame.box(), kBackground);
        std::lock_guard<std::mutex> lock(session_->mutex);
        session_->session.terminal().Draw(surface, regular_font_, bold_font_, italic_font_,
            bold_italic_font_, kFontSize, frame.x + kInset, frame.y + kInset,
            cell_w_, cell_h_, kForeground, kBackground,
            has_selection_ ? std::min(selection_start_, selection_end_) : -1,
            has_selection_ ? std::max(selection_start_, selection_end_) : -1);
        const int code = session_->exit_code.load(std::memory_order_acquire);
        if (code >= 0) {
            const std::string msg = "Process exited (" + std::to_string(code) + ")  ·  close this window to dismiss";
            au_text_draw(surface, regular_font_, 12.0f, msg.c_str(), -1, frame.x + kInset,
                         frame.y + frame.h - 8, kAccent);
        } else if (paste_rejected_) {
            constexpr char msg[] = "Paste is larger than the terminal's 1 MiB input buffer";
            au_text_draw(surface, regular_font_, 12.0f, msg, -1, frame.x + kInset,
                         frame.y + frame.h - 8, au_color{255, 190, 110, 255});
        }
    }
    bool CanFocus() const override { return true; }
    bool CapturesTabInput() const override { return true; }
    void Attached(Window* window) override { window_ = window; }
    void OnPressAt(float x, float y, int) override {
        selecting_ = true;
        selection_start_ = selection_end_ = cell_at(x, y);
        has_selection_ = false;
        if (window_) window_->Invalidate(frame);
    }
    void OnDragTo(float x, float y) override {
        if (!selecting_) return;
        selection_end_ = cell_at(x, y);
        has_selection_ = selection_start_ != selection_end_;
        if (window_) window_->Invalidate(frame);
    }
    void OnRelease(bool) override {
        selecting_ = false;
        if (window_) window_->Invalidate(frame);
    }
    bool OnWheel(float dy) override {
        if (dy == 0.0f) return false;
        clear_selection();
        std::lock_guard<std::mutex> lock(session_->mutex);
        session_->session.terminal().Scroll(-static_cast<int>(std::lround(dy * 3.0f)));
        return true;
    }
    bool OnKey(const au_key& key) override {
        if (!key.pressed) return true;
        if ((key.mods & AU_MOD_SHIFT) &&
            (key.evdev == KEY_PAGEUP || key.evdev == KEY_PAGEDOWN)) {
            clear_selection();
            std::lock_guard<std::mutex> lock(session_->mutex);
            const int page = std::max(1, rows_ - 1);
            session_->session.terminal().Scroll(key.evdev == KEY_PAGEUP ? page : -page);
            return true;
        }
        if ((key.mods & (AU_MOD_CTRL | AU_MOD_SHIFT)) == (AU_MOD_CTRL | AU_MOD_SHIFT) &&
            key.evdev == KEY_C) {
            if (has_selection_ && window_) {
                std::lock_guard<std::mutex> lock(session_->mutex);
                const std::string text = session_->session.terminal().SelectedText(
                    selection_start_ / columns_, selection_start_ % columns_,
                    selection_end_ / columns_, selection_end_ % columns_);
                if (!text.empty()) window_->RequestCopy(text);
            }
            return true;
        }
        if ((key.mods & (AU_MOD_CTRL | AU_MOD_SHIFT)) == (AU_MOD_CTRL | AU_MOD_SHIFT) &&
            key.evdev == KEY_V) {
            if (session_->exit_code.load(std::memory_order_acquire) < 0 && window_) {
                clear_selection();
                window_->RequestPaste(this);
            }
            return true;
        }
        if (session_->exit_code.load(std::memory_order_acquire) >= 0) return false;
        clear_selection();
        std::lock_guard<std::mutex> lock(session_->mutex);
        session_->session.Key(key);
        return true;
    }
    void InsertText(const std::string& text) override {
        if (session_->exit_code.load(std::memory_order_acquire) >= 0) return;
        bool accepted = false;
        {
            std::lock_guard<std::mutex> lock(session_->mutex);
            accepted = session_->session.Paste(text);
        }
        paste_rejected_ = !accepted;
        if (window_) window_->Invalidate(frame);
    }

private:
    int cell_at(float x, float y) const {
        const int column = std::clamp(static_cast<int>((x - frame.x - kInset) / cell_w_), 0,
                                      std::max(0, columns_ - 1));
        const int row = std::clamp(static_cast<int>((y - frame.y - kInset) / cell_h_), 0,
                                   std::max(0, rows_ - 1));
        return row * columns_ + column;
    }
    void clear_selection() {
        selecting_ = false;
        has_selection_ = false;
    }

    std::shared_ptr<SharedSession> session_;
    Window* window_ = nullptr;
    au_font regular_font_{}, bold_font_{}, italic_font_{}, bold_italic_font_{};
    float cell_w_ = 8, cell_h_ = 18;
    int rows_ = 24, columns_ = 80;
    int selection_start_ = 0, selection_end_ = 0;
    bool selecting_ = false, has_selection_ = false, paste_rejected_ = false;
};

struct LaunchOptions {
    std::string app_id = "org.aurora.terminal";
    std::string title = "Terminal";
    std::vector<std::string> command;
};

LaunchOptions launch_options(int argc, char** argv) {
    LaunchOptions options;
    int i = 1;
    for (; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--") { ++i; break; }
        if (arg == "--app-id" && i + 1 < argc) {
            options.app_id = argv[++i];
            continue;
        }
        if (arg == "--title" && i + 1 < argc) {
            options.title = argv[++i];
            continue;
        }
        // Preserve the existing `aurora-terminal -e COMMAND ...` entry point.
        if (arg == "-e") { ++i; break; }
        // The first non-option begins a legacy command line; don't interpret its flags as ours.
        break;
    }
    for (; i < argc; ++i) options.command.emplace_back(argv[i]);
    if (options.command.empty()) {
        const char* shell = std::getenv("SHELL");
        options.command.emplace_back(shell && *shell ? shell : "/bin/sh");
    }
    return options;
}

} // namespace

int main(int argc, char** argv) {
    const LaunchOptions options = launch_options(argc, argv);
    std::shared_ptr<SharedSession> shared;
    try {
        shared = std::make_shared<SharedSession>(options.command);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "aurora-terminal: cannot start shell: %s\n", e.what());
        return 1;
    }

    Window window(options.title.c_str(), 900, 560);
    if (!window.ok()) {
        std::fprintf(stderr, "aurora-terminal: no Wayland compositor reachable\n");
        return 2;
    }
    window.SetAppId(options.app_id.c_str());

    au_font fixed{};
    const char* requested_font = std::getenv("AURORA_TERMINAL_FONT");
    const char* font_family = requested_font && *requested_font
        ? requested_font : "Hack Nerd Font Mono";
    bool selected_font = au_font_lookup(font_family, "Regular", &fixed) != 0;
    if (!selected_font)
        selected_font = au_font_lookup("Hack", "Regular", &fixed) != 0;
    if (!selected_font && !au_font_system("fixed", &fixed, nullptr))
        fixed = window.env().font;
    au_font bold = fixed, italic = fixed, bold_italic = fixed;
    bool has_bold = false, has_italic = false;
    char family[128]{};
    if (au_font_family_of(fixed, family, sizeof family)) {
        au_font candidate{};
        if (au_font_lookup(family, "Bold", &candidate)) {
            bold = candidate;
            has_bold = true;
        }
        if (au_font_lookup(family, "Italic", &candidate) ||
            au_font_lookup(family, "Oblique", &candidate)) {
            italic = candidate;
            has_italic = true;
        }
        if (au_font_lookup(family, "Bold Italic", &candidate) ||
            au_font_lookup(family, "Bold Oblique", &candidate)) {
            bold_italic = candidate;
        } else if (has_bold) {
            bold_italic = bold;
        } else if (has_italic) {
            bold_italic = italic;
        }
    }
    const float cell_w = std::max(1.0f, au_text_width(fixed, kFontSize, "M", 1));
    au_font_metrics metrics{};
    const float cell_h = au_font_metrics_get(fixed, kFontSize, &metrics)
        ? std::max(1.0f, metrics.ascent + metrics.descent + metrics.leading)
        : kFontSize + 4;

    Desc terminal = std::make_shared<TerminalNode>(shared, fixed, bold, italic, bold_italic,
                                                   cell_w, cell_h);
    window.SetRoot(terminal);
    window.FocusFirst();

    auto life = window.lifetimeToken();
    std::thread io([&window, shared, life] {
        pollfd pfd{shared->session.fd(), POLLIN | POLLHUP | POLLERR, 0};
        while (life->load(std::memory_order_acquire)) {
            {
                std::lock_guard<std::mutex> lock(shared->mutex);
                if (shared->session.WantsWrite()) pfd.events |= POLLOUT;
                else pfd.events &= static_cast<short>(~POLLOUT);
            }
            pfd.revents = 0;
            const int ready = ::poll(&pfd, 1, 100);
            if (ready < 0 && errno == EINTR) continue;
            if (ready < 0) break;
            bool changed = false;
            bool finished = false;
            if (ready > 0 && (pfd.revents & (POLLIN | POLLOUT | POLLHUP | POLLERR))) {
                std::lock_guard<std::mutex> lock(shared->mutex);
                if (pfd.revents & POLLIN) changed = shared->session.Pump() > 0;
                if (pfd.revents & POLLOUT) (void)shared->session.FlushWrites();
                if (auto status = shared->session.PollExit()) {
                    shared->exit_code.store(*status, std::memory_order_release);
                    finished = true;
                }
            }
            if (changed && life->load(std::memory_order_acquire))
                window.Defer([&window] { window.Invalidate(); });
            if (finished) {
                if (life->load(std::memory_order_acquire))
                    window.Defer([&window] { window.Invalidate(); });
                break;
            }
            if (ready == 0) {
                std::lock_guard<std::mutex> lock(shared->mutex);
                if (auto status = shared->session.PollExit()) {
                    shared->exit_code.store(*status, std::memory_order_release);
                    if (life->load(std::memory_order_acquire))
                        window.Defer([&window] { window.Invalidate(); });
                    break;
                }
            }
        }
    });
    window.adoptTask(std::move(io));
    return window.Run();
}
