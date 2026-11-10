#include "vterm_terminal.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <unistd.h>

namespace aurora::terminal {

VTermTerminal::VTermTerminal(int rows, int columns, Output output_cb)
    : output_(std::move(output_cb)), rows_(std::max(1, rows)), columns_(std::max(1, columns)) {
    vt_ = vterm_new(rows_, columns_);
    if (!vt_) throw std::bad_alloc();
    vterm_set_utf8(vt_, 1);
    vterm_output_set_callback(vt_, &VTermTerminal::output, this);
    screen_ = vterm_obtain_screen(vt_);
    vterm_screen_enable_altscreen(screen_, 1);
    vterm_screen_set_damage_merge(screen_, VTERM_DAMAGE_ROW);
    static const VTermScreenCallbacks callbacks = {
        &VTermTerminal::damaged, nullptr, &VTermTerminal::cursor_moved,
        nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
    vterm_screen_set_callbacks(screen_, &callbacks, this);
    vterm_screen_reset(screen_, 1);
}

VTermTerminal::~VTermTerminal() { if (vt_) vterm_free(vt_); }

void VTermTerminal::output(const char* bytes, size_t length, void* user) {
    auto* self = static_cast<VTermTerminal*>(user);
    if (self->output_) self->output_(bytes, length);
}

int VTermTerminal::damaged(VTermRect, void*) { return 1; }

int VTermTerminal::cursor_moved(VTermPos pos, VTermPos, int visible, void* user) {
    auto* self = static_cast<VTermTerminal*>(user);
    self->cursor_ = pos;
    self->cursor_visible_ = visible != 0;
    return 1;
}

void VTermTerminal::Feed(const char* bytes, size_t length) {
    if (!bytes || !length) return;
    vterm_input_write(vt_, bytes, length);
    vterm_screen_flush_damage(screen_);
}

void VTermTerminal::Resize(int rows, int columns) {
    rows_ = std::max(1, rows);
    columns_ = std::max(1, columns);
    vterm_set_size(vt_, rows_, columns_);
    vterm_screen_flush_damage(screen_);
}

VTermPos VTermTerminal::cursor() const {
    VTermPos pos{};
    vterm_state_get_cursorpos(vterm_obtain_state(vt_), &pos);
    return pos;
}

bool VTermTerminal::GetCell(int row, int column, VTermScreenCell* cell) const {
    return cell && row >= 0 && row < rows_ && column >= 0 && column < columns_ &&
           vterm_screen_get_cell(screen_, VTermPos{row, column}, cell) != 0;
}

static VTermModifier modifiers(uint32_t bits) {
    int result = VTERM_MOD_NONE;
    if (bits & AU_MOD_SHIFT) result |= VTERM_MOD_SHIFT;
    if (bits & AU_MOD_ALT) result |= VTERM_MOD_ALT;
    if (bits & AU_MOD_CTRL) result |= VTERM_MOD_CTRL;
    return static_cast<VTermModifier>(result);
}

void VTermTerminal::Key(const au_key& key) {
    if (key.pressed) emit_key(key);
}

void VTermTerminal::emit_key(const au_key& key) {
    const VTermModifier mod = modifiers(key.mods);
    switch (key.raw_char) {
        case 0x1b: vterm_keyboard_key(vt_, VTERM_KEY_ESCAPE, mod); return;
        case 0x08: case 0x7f: vterm_keyboard_key(vt_, VTERM_KEY_BACKSPACE, mod); return;
        case 0x0a: case 0x0d: vterm_keyboard_key(vt_, VTERM_KEY_ENTER, mod); return;
        case 0x09: vterm_keyboard_key(vt_, VTERM_KEY_TAB, mod); return;
        case 0x1c: vterm_keyboard_key(vt_, VTERM_KEY_LEFT, mod); return;
        case 0x1d: vterm_keyboard_key(vt_, VTERM_KEY_RIGHT, mod); return;
        case 0x1e: vterm_keyboard_key(vt_, VTERM_KEY_UP, mod); return;
        case 0x1f: vterm_keyboard_key(vt_, VTERM_KEY_DOWN, mod); return;
        case 0x01: vterm_keyboard_key(vt_, VTERM_KEY_HOME, mod); return;
        case 0x04: vterm_keyboard_key(vt_, VTERM_KEY_END, mod); return;
        default: break;
    }
    if (key.utf8[0] == 0) return;
    const auto* p = reinterpret_cast<const unsigned char*>(key.utf8);
    uint32_t cp = p[0];
    if ((p[0] & 0xe0) == 0xc0 && p[1]) cp = ((p[0] & 0x1f) << 6) | (p[1] & 0x3f);
    else if ((p[0] & 0xf0) == 0xe0 && p[1] && p[2])
        cp = ((p[0] & 0x0f) << 12) | ((p[1] & 0x3f) << 6) | (p[2] & 0x3f);
    else if ((p[0] & 0xf8) == 0xf0 && p[1] && p[2] && p[3])
        cp = ((p[0] & 0x07) << 18) | ((p[1] & 0x3f) << 12) | ((p[2] & 0x3f) << 6) | (p[3] & 0x3f);
    vterm_keyboard_unichar(vt_, cp, mod);
}

static std::string utf8(uint32_t cp) {
    std::string s;
    if (cp == 0) return s;
    if (cp <= 0x7f) s.push_back(static_cast<char>(cp));
    else if (cp <= 0x7ff) {
        s.push_back(static_cast<char>(0xc0 | (cp >> 6)));
        s.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    } else if (cp <= 0xffff) {
        s.push_back(static_cast<char>(0xe0 | (cp >> 12)));
        s.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
        s.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    } else {
        s.push_back(static_cast<char>(0xf0 | (cp >> 18)));
        s.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3f)));
        s.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
        s.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    }
    return s;
}

void VTermTerminal::Draw(au_surface* surface, au_font font, float font_size, float x, float y,
                         float cell_width, float cell_height, au_color foreground,
                         au_color background) const {
    if (!surface || cell_width <= 0 || cell_height <= 0) return;
    au_fill_rect(surface, au_rect{x, y, x + columns_ * cell_width - 1,
                                  y + rows_ * cell_height - 1}, background);
    au_font_metrics metrics{};
    const float baseline = au_font_metrics_get(font, font_size, &metrics)
        ? metrics.ascent + std::max(0.0f, (cell_height - metrics.ascent - metrics.descent) / 2.0f)
        : cell_height * 0.8f;
    for (int row = 0; row < rows_; ++row) {
        for (int col = 0; col < columns_; ++col) {
            VTermScreenCell cell{};
            if (!GetCell(row, col, &cell) || cell.width == 0) continue;
            VTermColor fg = cell.fg, bg = cell.bg;
            vterm_screen_convert_color_to_rgb(screen_, &fg);
            vterm_screen_convert_color_to_rgb(screen_, &bg);
            const bool default_fg = VTERM_COLOR_IS_DEFAULT_FG(&cell.fg);
            const bool default_bg = VTERM_COLOR_IS_DEFAULT_BG(&cell.bg);
            if (cell.attrs.reverse) std::swap(fg, bg);
            const bool effective_default_bg = cell.attrs.reverse ? default_fg : default_bg;
            const bool effective_default_fg = cell.attrs.reverse ? default_bg : default_fg;
            if (!effective_default_bg) {
                au_fill_rect(surface, au_rect{x + col * cell_width, y + row * cell_height,
                    x + (col + std::max(1, (int)cell.width)) * cell_width - 1,
                    y + (row + 1) * cell_height - 1},
                    au_color{bg.rgb.red, bg.rgb.green, bg.rgb.blue, 255});
            }
            const au_color ink = effective_default_fg
                ? foreground : au_color{fg.rgb.red, fg.rgb.green, fg.rgb.blue, 255};
            std::string text;
            for (uint32_t cp : cell.chars) {
                if (!cp) break;
                text += utf8(cp);
            }
            if (!text.empty())
                au_text_draw(surface, font, font_size, text.c_str(), (int)text.size(),
                             x + col * cell_width, y + row * cell_height + baseline, ink);
        }
    }
    if (cursor_visible_ && cursor_.row >= 0 && cursor_.row < rows_ && cursor_.col >= 0 && cursor_.col < columns_) {
        const float cx = x + cursor_.col * cell_width, cy = y + cursor_.row * cell_height;
        au_stroke_rect(surface, au_rect{cx, cy, cx + cell_width - 1, cy + cell_height - 1}, foreground, 1);
    }
}

TerminalSession::TerminalSession(const std::vector<std::string>& argv, int rows, int columns,
                                 std::function<void()> wake)
    : pty_(argv, static_cast<unsigned short>(std::clamp(rows, 1, 65535)),
           static_cast<unsigned short>(std::clamp(columns, 1, 65535))),
      terminal_(rows, columns, [this](const char* p, size_t n) { Write(p, n); }),
      wake_(std::move(wake)) {}

void TerminalSession::Write(const char* bytes, size_t length) {
    size_t sent = 0;
    while (sent < length) {
        const ssize_t n = ::write(pty_.fd(), bytes + sent, length - sent);
        if (n > 0) { sent += static_cast<size_t>(n); continue; }
        if (n < 0 && errno == EINTR) continue;
        // Key sequences are short. A nonblocking PTY that cannot accept one is
        // already closing or saturated; avoid blocking the UI thread.
        return;
    }
}

size_t TerminalSession::Pump() {
    char buf[8192];
    size_t total = 0;
    for (;;) {
        const ssize_t n = ::read(pty_.fd(), buf, sizeof buf);
        if (n > 0) {
            terminal_.Feed(buf, static_cast<size_t>(n));
            total += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        break;
    }
    if (total && wake_) wake_();
    return total;
}

void TerminalSession::Resize(int rows, int columns) {
    rows = std::clamp(rows, 1, 65535);
    columns = std::clamp(columns, 1, 65535);
    pty_.Resize(static_cast<unsigned short>(rows), static_cast<unsigned short>(columns));
    terminal_.Resize(rows, columns);
}

} // namespace aurora::terminal
