#include "vterm_terminal.h"

#include "../ui/ui.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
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
    TerminalNode(std::shared_ptr<SharedSession> session, au_font font, float cell_w, float cell_h)
        : session_(std::move(session)), font_(font), cell_w_(cell_w), cell_h_(cell_h) {}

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
        session_->session.terminal().Draw(surface, font_, kFontSize, frame.x + kInset,
            frame.y + kInset, cell_w_, cell_h_, kForeground, kBackground);
        const int code = session_->exit_code.load(std::memory_order_acquire);
        if (code >= 0) {
            const std::string msg = "Process exited (" + std::to_string(code) + ")  ·  close this window to dismiss";
            au_text_draw(surface, font_, 12.0f, msg.c_str(), -1, frame.x + kInset,
                         frame.y + frame.h - 8, kAccent);
        }
    }
    bool CanFocus() const override { return true; }
    bool OnKey(const au_key& key) override {
        if (!key.pressed) return true;
        if (session_->exit_code.load(std::memory_order_acquire) >= 0) return false;
        std::lock_guard<std::mutex> lock(session_->mutex);
        session_->session.Key(key);
        return true;
    }

private:
    std::shared_ptr<SharedSession> session_;
    au_font font_{};
    float cell_w_ = 8, cell_h_ = 18;
    int rows_ = 24, columns_ = 80;
};

std::vector<std::string> command_line(int argc, char** argv) {
    std::vector<std::string> out;
    for (int i = 1; i < argc; ++i) out.emplace_back(argv[i]);
    if (out.empty()) {
        const char* shell = std::getenv("SHELL");
        out.emplace_back(shell && *shell ? shell : "/bin/sh");
    }
    return out;
}

} // namespace

int main(int argc, char** argv) {
    std::shared_ptr<SharedSession> shared;
    try {
        shared = std::make_shared<SharedSession>(command_line(argc, argv));
    } catch (const std::exception& e) {
        std::fprintf(stderr, "aurora-terminal: cannot start shell: %s\n", e.what());
        return 1;
    }

    Window window("Terminal", 900, 560);
    if (!window.ok()) {
        std::fprintf(stderr, "aurora-terminal: no Wayland compositor reachable\n");
        return 2;
    }
    window.SetAppId("org.aurora.terminal");

    au_font fixed{};
    float system_size = kFontSize;
    if (!au_font_system("fixed", &fixed, &system_size)) fixed = window.env().font;
    const float cell_w = std::max(1.0f, au_text_width(fixed, kFontSize, "M", 1));
    au_font_metrics metrics{};
    const float cell_h = au_font_metrics_get(fixed, kFontSize, &metrics)
        ? std::max(1.0f, metrics.ascent + metrics.descent + metrics.leading)
        : kFontSize + 4;

    Desc terminal = std::make_shared<TerminalNode>(shared, fixed, cell_w, cell_h);
    window.SetRoot(terminal);
    window.FocusFirst();

    auto life = window.lifetimeToken();
    std::thread io([&window, shared, life] {
        pollfd pfd{shared->session.fd(), POLLIN | POLLHUP | POLLERR, 0};
        while (life->load(std::memory_order_acquire)) {
            pfd.revents = 0;
            const int ready = ::poll(&pfd, 1, 100);
            if (ready < 0 && errno == EINTR) continue;
            if (ready < 0) break;
            bool changed = false;
            bool finished = false;
            if (ready > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR))) {
                std::lock_guard<std::mutex> lock(shared->mutex);
                changed = shared->session.Pump() > 0;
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
