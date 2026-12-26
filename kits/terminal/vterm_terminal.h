#pragma once

#include <functional>
#include <deque>
#include <cstddef>
#include <string>
#include <vector>

#include "au_draw.h"
#include "present.h"
#include "pty_session.h"
#include "vterm.h"

struct au_surface;
namespace aurora::terminal {

// libvterm owns terminal semantics; Aurora owns pixels. The output callback
// carries terminal replies and encoded key input back to the PTY master.
class VTermTerminal {
public:
    using Output = std::function<void(const char*, size_t)>;
    VTermTerminal(int rows, int columns, Output output = {});
    ~VTermTerminal();
    VTermTerminal(const VTermTerminal&) = delete;
    VTermTerminal& operator=(const VTermTerminal&) = delete;

    void Feed(const char* bytes, size_t length);
    void Resize(int rows, int columns);
    void Scroll(int lines);
    void Key(const au_key& key);
    std::string SelectedText(int start_row, int start_column, int end_row, int end_column) const;
    int rows() const { return rows_; }
    int columns() const { return columns_; }
    bool bracketed_paste() const { return bracketed_paste_; }
    VTermPos cursor() const;
    bool cursor_visible() const { return cursor_visible_; }
    bool GetCell(int row, int column, VTermScreenCell* cell) const;

    // Draw through Aurora's existing text and canvas functions. Supply the
    // fixed font selected by the caller so terminal columns have equal width.
    void Draw(au_surface* surface, au_font regular_font, au_font bold_font,
              au_font italic_font, au_font bold_italic_font, float font_size, float x, float y,
              float cell_width, float cell_height, au_color foreground,
              au_color background, int selection_start = -1, int selection_end = -1,
              au_color selection_background = {63, 92, 151, 255},
              au_color selection_foreground = {255, 255, 255, 255}) const;

private:
    static void output(const char* bytes, size_t length, void* user);
    static int damaged(VTermRect rect, void* user);
    static int cursor_moved(VTermPos pos, VTermPos old, int visible, void* user);
    static int scrollback_push(int columns, const VTermScreenCell* cells, void* user);
    static int scrollback_pop(int columns, VTermScreenCell* cells, void* user);
    static int scrollback_clear(void* user);
    static int set_termprop(VTermProp prop, VTermValue* value, void* user);
    void emit_key(const au_key& key);
    VTerm* vt_ = nullptr;
    VTermScreen* screen_ = nullptr;
    Output output_;
    int rows_ = 0, columns_ = 0;
    VTermPos cursor_{0, 0};
    bool cursor_visible_ = true;
    bool bracketed_paste_ = false;
    std::deque<std::vector<VTermScreenCell>> scrollback_;
    size_t scrollback_offset_ = 0;
    static constexpr size_t kScrollbackLimit = 2000;
};

// Small synchronous bridge for an event loop or a poll worker. Pump() drains
// available PTY bytes into libvterm; the supplied wake callback is called when
// the screen changed, so a UI can post Window::Defer and wake its eventfd.
class TerminalSession {
public:
    TerminalSession(const std::vector<std::string>& argv, int rows, int columns,
                    std::function<void()> wake = {});
    int fd() const { return pty_.fd(); }
    size_t Pump();
    void Resize(int rows, int columns);
    bool Paste(const std::string& text);
    size_t FlushWrites();
    bool WantsWrite() const { return !pending_output_.empty(); }
    void Key(const au_key& key) { terminal_.Key(key); }
    VTermTerminal& terminal() { return terminal_; }
    const VTermTerminal& terminal() const { return terminal_; }
    std::optional<int> PollExit() { return pty_.PollExit(); }

private:
    bool Write(const char* bytes, size_t length);
    bool DrainWrites();
    PtySession pty_;
    VTermTerminal terminal_;
    std::function<void()> wake_;
    std::string pending_output_;
    size_t pending_offset_ = 0;
    static constexpr size_t kMaxPendingOutput = 1024 * 1024;
};

} // namespace aurora::terminal
