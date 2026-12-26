#include "vterm_terminal.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <linux/input-event-codes.h>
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
        &VTermTerminal::set_termprop, nullptr, nullptr, &VTermTerminal::scrollback_push,
        &VTermTerminal::scrollback_pop, &VTermTerminal::scrollback_clear};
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

int VTermTerminal::scrollback_push(int columns, const VTermScreenCell* cells, void* user) {
    auto* self = static_cast<VTermTerminal*>(user);
    if (columns <= 0 || !cells) return 1;
    std::vector<VTermScreenCell> line(cells, cells + columns);
    if (self->scrollback_offset_ > 0) ++self->scrollback_offset_;
    if (self->scrollback_.size() == kScrollbackLimit) self->scrollback_.pop_front();
    self->scrollback_.push_back(std::move(line));
    self->scrollback_offset_ = std::min(self->scrollback_offset_, self->scrollback_.size());
    return 1;
}

int VTermTerminal::scrollback_pop(int columns, VTermScreenCell* cells, void* user) {
    auto* self = static_cast<VTermTerminal*>(user);
    if (self->scrollback_.empty() || columns <= 0 || !cells) return 0;
    const auto& line = self->scrollback_.back();
    const int copied = std::min<int>(columns, line.size());
    std::copy_n(line.begin(), copied, cells);
    for (int col = copied; col < columns; ++col) {
        cells[col] = VTermScreenCell{};
        cells[col].width = 1;
        cells[col].fg.type = VTERM_COLOR_DEFAULT_FG;
        cells[col].bg.type = VTERM_COLOR_DEFAULT_BG;
    }
    self->scrollback_.pop_back();
    self->scrollback_offset_ = std::min(self->scrollback_offset_, self->scrollback_.size());
    return 1;
}

int VTermTerminal::scrollback_clear(void* user) {
    auto* self = static_cast<VTermTerminal*>(user);
    self->scrollback_.clear();
    self->scrollback_offset_ = 0;
    return 1;
}

int VTermTerminal::set_termprop(VTermProp prop, VTermValue* value, void* user) {
    auto* self = static_cast<VTermTerminal*>(user);
    if (prop == VTERM_PROP_BRACKETPASTE && value)
        self->bracketed_paste_ = value->boolean != 0;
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

void VTermTerminal::Scroll(int lines) {
    const int64_t next = static_cast<int64_t>(scrollback_offset_) + lines;
    scrollback_offset_ = static_cast<size_t>(std::clamp<int64_t>(
        next, 0, static_cast<int64_t>(scrollback_.size())));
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
    // `raw_char` intentionally collapses several physical keys to the same
    // BeOS character (for example Backspace/Delete and PageUp/PageDown). Use
    // the evdev identity first so the terminal sends the distinct VT sequence
    // expected by shells and full-screen programs.
    VTermKey special = VTERM_KEY_NONE;
    switch (key.evdev) {
        case KEY_ESC: special = VTERM_KEY_ESCAPE; break;
        case KEY_BACKSPACE: special = VTERM_KEY_BACKSPACE; break;
        case KEY_ENTER: special = VTERM_KEY_ENTER; break;
        case KEY_KPENTER: special = VTERM_KEY_KP_ENTER; break;
        case KEY_TAB: special = VTERM_KEY_TAB; break;
        case KEY_LEFT: special = VTERM_KEY_LEFT; break;
        case KEY_RIGHT: special = VTERM_KEY_RIGHT; break;
        case KEY_UP: special = VTERM_KEY_UP; break;
        case KEY_DOWN: special = VTERM_KEY_DOWN; break;
        case KEY_HOME: special = VTERM_KEY_HOME; break;
        case KEY_END: special = VTERM_KEY_END; break;
        case KEY_INSERT: special = VTERM_KEY_INS; break;
        case KEY_DELETE: special = VTERM_KEY_DEL; break;
        case KEY_PAGEUP: special = VTERM_KEY_PAGEUP; break;
        case KEY_PAGEDOWN: special = VTERM_KEY_PAGEDOWN; break;
        default:
            if (key.evdev >= KEY_F1 && key.evdev <= KEY_F10)
                special = static_cast<VTermKey>(VTERM_KEY_FUNCTION(key.evdev - KEY_F1 + 1));
            else if (key.evdev == KEY_F11)
                special = static_cast<VTermKey>(VTERM_KEY_FUNCTION(11));
            else if (key.evdev == KEY_F12)
                special = static_cast<VTermKey>(VTERM_KEY_FUNCTION(12));
            break;
    }
    if (special != VTERM_KEY_NONE) {
        vterm_keyboard_key(vt_, special, mod);
        return;
    }

    // Keep raw_char fallback for synthetic callers that do not set evdev.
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

std::string VTermTerminal::SelectedText(int start_row, int start_column,
                                        int end_row, int end_column) const {
    const int last_row = rows_ - 1;
    const int last_column = columns_ - 1;
    start_row = std::clamp(start_row, 0, last_row);
    end_row = std::clamp(end_row, 0, last_row);
    start_column = std::clamp(start_column, 0, last_column);
    end_column = std::clamp(end_column, 0, last_column);
    if (start_row > end_row || (start_row == end_row && start_column > end_column)) {
        std::swap(start_row, end_row);
        std::swap(start_column, end_column);
    }

    const size_t history = scrollback_.size();
    const size_t offset = std::min(scrollback_offset_, history);
    const size_t first = history - offset;
    auto cell_at = [&](int row, int column, VTermScreenCell* cell) {
        const size_t line = first + static_cast<size_t>(row);
        if (line < history) {
            const auto& old = scrollback_[line];
            if (static_cast<size_t>(column) < old.size()) {
                *cell = old[static_cast<size_t>(column)];
            } else {
                *cell = VTermScreenCell{};
                cell->width = 1;
            }
            return true;
        }
        const int screen_row = static_cast<int>(line - history);
        return screen_row >= 0 && screen_row < rows_ && GetCell(screen_row, column, cell);
    };

    std::string result;
    for (int row = start_row; row <= end_row; ++row) {
        const size_t line_start = result.size();
        const int first_column = row == start_row ? start_column : 0;
        const int final_column = row == end_row ? end_column : last_column;
        for (int column = first_column; column <= final_column; ++column) {
            VTermScreenCell cell{};
            if (!cell_at(row, column, &cell) || cell.width == 0) continue;
            bool has_character = false;
            for (uint32_t cp : cell.chars) {
                if (!cp) break;
                result += utf8(cp);
                has_character = true;
            }
            if (!has_character) result.push_back(' ');
        }
        while (result.size() > line_start && result.back() == ' ') result.pop_back();
        if (row < end_row) result.push_back('\n');
    }
    return result;
}

void VTermTerminal::Draw(au_surface* surface, au_font regular_font, au_font bold_font,
                         au_font italic_font, au_font bold_italic_font,
                         float font_size, float x, float y,
                         float cell_width, float cell_height, au_color foreground,
                         au_color background, int selection_start, int selection_end,
                         au_color selection_background, au_color selection_foreground) const {
    if (!surface || cell_width <= 0 || cell_height <= 0) return;
    au_fill_rect(surface, au_rect{x, y, x + columns_ * cell_width - 1,
                                  y + rows_ * cell_height - 1}, background);
    au_font_metrics metrics{};
    const float baseline = au_font_metrics_get(regular_font, font_size, &metrics)
        ? metrics.ascent + std::max(0.0f, (cell_height - metrics.ascent - metrics.descent) / 2.0f)
        : cell_height * 0.8f;
    const size_t history = scrollback_.size();
    const size_t offset = std::min(scrollback_offset_, history);
    const size_t first = history - offset;
    auto cell_at = [&](int row, int column, VTermScreenCell* cell) {
        const size_t line = first + static_cast<size_t>(row);
        if (line < history) {
            const auto& old = scrollback_[line];
            if (static_cast<size_t>(column) < old.size()) *cell = old[column];
            else {
                *cell = VTermScreenCell{};
                cell->width = 1;
                cell->fg.type = VTERM_COLOR_DEFAULT_FG;
                cell->bg.type = VTERM_COLOR_DEFAULT_BG;
            }
            return true;
        }
        const int screen_row = static_cast<int>(line - history);
        if (screen_row < 0 || screen_row >= rows_) return false;
        return GetCell(screen_row, column, cell);
    };
    for (int row = 0; row < rows_; ++row) {
        for (int col = 0; col < columns_; ++col) {
            VTermScreenCell cell{};
            if (!cell_at(row, col, &cell) || cell.width == 0) continue;
            VTermColor fg = cell.fg, bg = cell.bg;
            vterm_screen_convert_color_to_rgb(screen_, &fg);
            vterm_screen_convert_color_to_rgb(screen_, &bg);
            const bool default_fg = VTERM_COLOR_IS_DEFAULT_FG(&cell.fg);
            const bool default_bg = VTERM_COLOR_IS_DEFAULT_BG(&cell.bg);
            if (cell.attrs.reverse) std::swap(fg, bg);
            const bool effective_default_bg = cell.attrs.reverse ? default_fg : default_bg;
            const bool effective_default_fg = cell.attrs.reverse ? default_bg : default_fg;
            const int cell_first = row * columns_ + col;
            const int cell_last = cell_first + std::max(1, (int)cell.width) - 1;
            const bool selected = selection_start >= 0 && selection_end >= selection_start &&
                                  cell_first <= selection_end && cell_last >= selection_start;
            if (selected) {
                au_fill_rect(surface, au_rect{x + col * cell_width, y + row * cell_height,
                    x + (col + std::max(1, (int)cell.width)) * cell_width - 1,
                    y + (row + 1) * cell_height - 1}, selection_background);
            } else if (!effective_default_bg) {
                au_fill_rect(surface, au_rect{x + col * cell_width, y + row * cell_height,
                    x + (col + std::max(1, (int)cell.width)) * cell_width - 1,
                    y + (row + 1) * cell_height - 1},
                    au_color{bg.rgb.red, bg.rgb.green, bg.rgb.blue, 255});
            }
            const au_color ink = selected ? selection_foreground : (effective_default_fg
                ? foreground : au_color{fg.rgb.red, fg.rgb.green, fg.rgb.blue, 255});
            std::string text;
            for (uint32_t cp : cell.chars) {
                if (!cp) break;
                text += utf8(cp);
            }
            // Conceal is commonly used by password prompts. Keep the cell's background and
            // selection, but never reveal its glyph through a terminal selection.
            if (!text.empty() && !cell.attrs.conceal) {
                const au_font draw_font = cell.attrs.bold
                    ? (cell.attrs.italic ? bold_italic_font : bold_font)
                    : (cell.attrs.italic ? italic_font : regular_font);
                au_text_draw(surface, draw_font, font_size, text.c_str(), (int)text.size(),
                             x + col * cell_width, y + row * cell_height + baseline, ink);
            }
            if (cell.attrs.underline != VTERM_UNDERLINE_OFF) {
                const float uy = y + (row + 1) * cell_height - 2.0f;
                au_stroke_line(surface, x + col * cell_width, uy,
                               x + (col + std::max(1, (int)cell.width)) * cell_width - 1.0f,
                               uy, ink, 1.0f);
                if (cell.attrs.underline == VTERM_UNDERLINE_DOUBLE)
                    au_stroke_line(surface, x + col * cell_width, uy - 2.0f,
                                   x + (col + std::max(1, (int)cell.width)) * cell_width - 1.0f,
                                   uy - 2.0f, ink, 1.0f);
            }
            if (cell.attrs.strike) {
                const float sy = y + row * cell_height + cell_height * 0.55f;
                au_stroke_line(surface, x + col * cell_width, sy,
                               x + (col + std::max(1, (int)cell.width)) * cell_width - 1.0f,
                               sy, ink, 1.0f);
            }
        }
    }
    if (offset == 0 && cursor_visible_ && cursor_.row >= 0 && cursor_.row < rows_ &&
        cursor_.col >= 0 && cursor_.col < columns_) {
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

bool TerminalSession::Write(const char* bytes, size_t length) {
    if (!bytes || !length) return true;
    const size_t queued = pending_output_.size() - pending_offset_;
    // Preserve complete input records. Dropping a suffix from a paste or a
    // terminal reply can turn into a different command or leave an escape
    // sequence half-written, so reject the new record when the bounded queue
    // cannot hold it.
    if (length > kMaxPendingOutput - std::min(queued, kMaxPendingOutput)) return false;
    if (pending_offset_ > 0 &&
        pending_offset_ >= pending_output_.size() / 2) {
        pending_output_.erase(0, pending_offset_);
        pending_offset_ = 0;
    }
    pending_output_.append(bytes, length);
    (void)DrainWrites();
    return true;
}

bool TerminalSession::DrainWrites() {
    while (pending_offset_ < pending_output_.size()) {
        const ssize_t n = ::write(pty_.fd(), pending_output_.data() + pending_offset_,
                                  pending_output_.size() - pending_offset_);
        if (n > 0) {
            pending_offset_ += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return true;
        pending_output_.clear();
        pending_offset_ = 0;
        return false;
    }
    pending_output_.clear();
    pending_offset_ = 0;
    return true;
}

size_t TerminalSession::FlushWrites() {
    if (pending_output_.empty()) return 0;
    const size_t before = pending_output_.size() - pending_offset_;
    (void)DrainWrites();
    const size_t after = pending_output_.size() - pending_offset_;
    return before - std::min(before, after);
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

bool TerminalSession::Paste(const std::string& text) {
    if (text.size() > kMaxPendingOutput) return false;
    if (text.empty()) return true;
    if (!terminal_.bracketed_paste()) return Write(text.data(), text.size());
    std::string framed;
    framed.reserve(text.size() + 12);
    framed.append("\x1b[200~", 6);
    framed.append(text);
    framed.append("\x1b[201~", 6);
    return Write(framed.data(), framed.size());
}

} // namespace aurora::terminal
