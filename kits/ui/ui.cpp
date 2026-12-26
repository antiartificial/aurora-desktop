// aurora::ui -- layout, widgets and the window. See ui.h for the model and docs/aurora-ui.md for
// the reasoning.

#include "ui.h"
#include "gallery_layout.h"
#include "timing.h"
#include "text_util.h"

#include <algorithm>
#include <map>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include <cctype>
#include <cmath>
#include <climits>
#include <limits>
#include <set>
#include <sys/stat.h>

namespace aurora {
namespace ui {

void DerivedBase::markDirty(Window* w) {
    dirty_ = true;
    if (w) for (Node* n : readers_) w->Invalidate(n->frame);
    for (DerivedBase* d : dependents_) d->markDirty(w);   // derived-of-derived follows in one pass
}

void DerivedBase::removeReader(Node* n) {
    readers_.erase(std::remove(readers_.begin(), readers_.end(), n), readers_.end());
}

float TextHeight(const Env& e, const TextStyle& st) {
    au_font_metrics m;
    m.ascent = m.descent = m.leading = 0;
    au_font_metrics_get(e.face(st), e.sized(st), &m);
    return m.ascent + m.descent + m.leading;
}
float BaselineIn(const Env& e, Rect r, const TextStyle& st) {
    au_font_metrics m;
    m.ascent = m.descent = m.leading = 0;
    au_font_metrics_get(e.face(st), e.sized(st), &m);
    return r.y + (r.h + m.ascent - m.descent) / 2;
}


namespace {

float text_h(const Env& e) {
    au_font_metrics m;
    m.ascent = m.descent = m.leading = 0;
    au_font_metrics_get(e.font, e.size, &m);
    return m.ascent + m.descent + m.leading;
}
// One mapping from a widget's own flags to the six states, so every list-like widget asks the same
// question (8.5). "Hover loses to the selection" and "a focused selection is a different picture
// from an unfocused one" are properties of the table now, not of each Draw.
static VState row_state(bool selected, bool focused, bool hovered) {
    if (selected) return focused ? VState::SelectedFocused : VState::Selected;
    return hovered ? VState::Hover : VState::Normal;
}

float baseline_in(const Env& e, Rect r) {
    au_font_metrics m;
    m.ascent = m.descent = m.leading = 0;
    au_font_metrics_get(e.font, e.size, &m);
    return r.y + (r.h + m.ascent - m.descent) / 2;
}

// ---- drag payloads ----------------------------------------------------------------------------

// Percent-encoding, as text/uri-list requires. Only the unreserved set survives literally; a
// space in a filename is the common case and a newline in one is the dangerous case, because
// text/uri-list is line-delimited and an unescaped newline would split one file into two URIs.
static std::string uri_escape(const std::string& p) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : p) {
        const bool plain = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                           (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
                           c == '~' || c == '/';
        if (plain) {
            out += (char)c;
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

static std::string uri_unescape(const std::string& p) {
    std::string out;
    for (size_t i = 0; i < p.size(); i++) {
        if (p[i] == '%' && i + 2 < p.size() && isxdigit((unsigned char)p[i + 1]) &&
            isxdigit((unsigned char)p[i + 2])) {
            out += (char)strtol(p.substr(i + 1, 2).c_str(), nullptr, 16);
            i += 2;
        } else {
            out += p[i];
        }
    }
    return out;
}

// ---- the scrollbar ----------------------------------------------------------------------------
//
// A VALUE, not a widget. Four things scroll here -- the list, the icon grid, the text view and
// the tree -- and they differ only in what a unit is: a row, a grid row, a wrapped line. Each
// owns a Scroller, lays it out from (total, visible, top) and routes a press to it before its
// own hit handling. Making it a widget instead would mean a container around every scrollable
// thing, and the scrollable thing is the only one that knows what a unit is anyway.
//
// It overlays the right edge rather than taking width from the content. That is the modern
// convention and it is also the only one that works here: taking width would mean the content's
// measured size changed when a directory grew past the last visible row, which is a layout that
// depends on its own result.
//
// It draws only when there is something to scroll. A track with a full-length thumb is furniture
// that says nothing, and a list that fits is a list with nowhere to go.
struct Scroller {
    Rect track;
    float thumb_y = 0, thumb_h = 0;
    float grab = 0;
    bool shown = false, dragging = false, hot = false;

    static constexpr float kWidth = 9;
    static constexpr float kMinThumb = 24;

    // Lay out inside `box` for `n` units of which `vis` are visible, starting at `top`.
    void set(Rect box, int n, int vis, int top) {
        shown = n > vis && vis > 0;
        if (!shown) return;
        track = Rect{box.x + box.w - kWidth, box.y, kWidth, box.h};
        const float frac = (float)vis / (float)n;
        thumb_h = std::max(kMinThumb, track.h * frac);
        const float room = std::max(0.0f, track.h - thumb_h);
        const float at = n - vis > 0 ? (float)top / (float)(n - vis) : 0.0f;
        thumb_y = track.y + room * std::max(0.0f, std::min(1.0f, at));
    }

    void draw(au_surface* s, const Env& e) const {
        if (!shown) return;
        au_fill_rect(s, track.box(), au_color{34, 37, 48, 255});
        const au_color c = (hot || dragging) ? e.accent : e.surface_hi;
        au_fill_round_rect(s, au_rect{track.x + 2, thumb_y, track.x + track.w - 3,
                                      thumb_y + thumb_h - 1},
                           3, 3, c);
    }

    bool hit(float x, float y) const { return shown && track.has(x, y); }

    // A press. On the thumb it starts a drag from where it was grabbed; on the track it pages
    // toward the click, which is the behaviour people expect from a track and which a jump-to-
    // position would break -- a track click is "a bit further", not "go here".
    int press(float y, int n, int vis, int top) {
        if (!shown) return top;
        if (y >= thumb_y && y < thumb_y + thumb_h) {
            dragging = true;
            grab = y - thumb_y;
            return top;
        }
        dragging = false;
        const int page = std::max(1, vis - 1);
        return clamp(y < thumb_y ? top - page : top + page, n, vis);
    }

    int drag(float y, int n, int vis, int top) const {
        if (!dragging || !shown) return top;
        const float room = std::max(1.0f, track.h - thumb_h);
        const float at = (y - grab - track.y) / room;
        return clamp((int)std::lround(at * (n - vis)), n, vis);
    }

    static int clamp(int top, int n, int vis) {
        return std::max(0, std::min(top, std::max(0, n - vis)));
    }
};

// ---- Text -------------------------------------------------------------------------------------

class TextNode : public Node {
public:
    const char* Role() const override { return "label"; }
    TextNode(std::string t, bool bold) : b_(std::move(t)) { st_.bold = bold; }
    TextNode(Binding<std::string> b, bool bold) : b_(std::move(b)) {
        st_.bold = bold;
        b_.attach(this);              // attach to the cell so set() invalidates this node
    }

    const std::string& str() const { return b_.get(); }

    Size Measure(const Env& e, Constraints) override {
        laid_ = str();
        return Size{au_text_width(e.face(st_), e.sized(st_), str().c_str(), -1) + pad.l + pad.r,
                    TextHeight(e, st_) + pad.t + pad.b};
    }

    // A bound label's WIDTH is its text, so new text is a new layout.
    //
    // Without this, setting the State invalidated the node's old, narrower frame, the window
    // clipped the frame to the damage it was given, and the longer string came out cut off:
    // "3 of 4 selected  9.3 KB" rendered as "3 of 4 s". It looks like the program is confused
    // rather than like a label short of room, which is the worst kind of wrong.
    //
    // The same mistake as Split, Either and Reveal: a state change that alters the LAYOUT and
    // only asks for a repaint.
    bool Animating() const override { return b_.live() && str() != laid_; }
    void Draw(au_surface* s, const Env& e) override {
        const Rect in = inner();
        au_text_draw(s, e.face(st_), e.sized(st_), str().c_str(), -1, in.x,
                     BaselineIn(e, in, st_), e.ink(st_));
    }
    void SetStyle(const TextStyle& st) override {
        const bool keep_bold = st_.bold && !st.bold;   // Bold("x") must stay bold unless asked
        st_ = st;
        if (keep_bold) st_.bold = true;
    }
    Node* HitTest(float, float) override { return nullptr; }   // text is not a target

private:
    std::string laid_;            // the text the last layout measured
    Binding<std::string> b_;
    TextStyle st_;
};

// ---- Button -----------------------------------------------------------------------------------

class ButtonNode : public Node {
public:
    const char* Role() const override { return "button"; }
    ButtonNode(std::string l, std::function<void()> f, Binding<bool> enabled = Binding<bool>(true))
        : l_(std::move(l)), f_(std::move(f)), enabled_(std::move(enabled)) {
        enabled_.attach(this);
    }

    Size Measure(const Env& e, Constraints) override {
        const float w = au_text_width(e.face(st_), e.sized(st_), l_.c_str(), -1);
        return Size{w + e.unit * 3, TextHeight(e, st_) + e.unit * 1.75f};
    }
    void SetStyle(const TextStyle& st) override { st_ = st; }
    void Draw(au_surface* s, const Env& e) override {
        // Switched off: the resting fill and dim text, whatever the pointer is doing. It stays
        // visible, as a disabled menu item does, because a button that vanished would hide that
        // the action exists and what is missing before it can happen.
        const bool on = enabled();
        const au_color bg = !on ? e.surface : (down_ ? e.accent : (over_ ? e.surface_hi : e.surface));
        au_fill_round_rect(s, frame.box(), 7, 7, bg);
        // A visible focus ring, always. Hiding where focus is makes a keyboard user guess.
        if (focused_) au_stroke_rect(s, frame.box(), e.accent, 2);
        const float tw = au_text_width(e.face(st_), e.sized(st_), l_.c_str(), -1);
        au_text_draw(s, e.face(st_), e.sized(st_), l_.c_str(), -1, frame.x + (frame.w - tw) / 2,
                     BaselineIn(e, frame, st_), !on ? e.dim : (down_ ? e.surface : e.ink(st_)));
    }
    void OnEnter() override { over_ = true; }
    void OnLeave() override { over_ = false; down_ = false; }
    void OnPress() override { down_ = true; }
    void OnRelease(bool inside) override {
        down_ = false;
        if (inside && enabled() && f_) f_();
    }
    bool CanFocus() const override { return true; }
    void OnFocus(bool g) override { focused_ = g; }
    bool OnKey(const au_key& k) override {
        // Space and Enter activate, which is what every toolkit since the 1980s does and what a
        // keyboard-only user reaches for first.
        if (!k.pressed || !enabled()) return false;
        if (k.utf8[0] == ' ' || k.utf8[0] == '\r' || k.utf8[0] == '\n') {
            if (f_) f_();
            return true;
        }
        return false;
    }

private:
    bool enabled() const { return enabled_.get_or(true); }

    std::string l_;
    std::function<void()> f_;
    Binding<bool> enabled_;
    TextStyle st_;
    bool over_ = false, down_ = false, focused_ = false;

public:
    bool is_focused() const { return focused_; }
};

// ---- glyph buttons -----------------------------------------------------------------------------

// The toolbar's glyphs, drawn from strokes inside the box they are given, so one routine serves
// a 28 px toolbar button and whatever size a theme asks for next.
void draw_glyph(au_surface* s, Rect r, Glyph g, au_color c, float pen) {
    const float cx = r.x + r.w / 2, cy = r.y + r.h / 2;
    const float a = r.w * 0.22f;
    switch (g) {
        case Glyph::Back:
            au_stroke_line(s, cx + a * 0.5f, cy - a, cx - a * 0.5f, cy, c, pen);
            au_stroke_line(s, cx - a * 0.5f, cy, cx + a * 0.5f, cy + a, c, pen);
            break;
        case Glyph::Forward:
            au_stroke_line(s, cx - a * 0.5f, cy - a, cx + a * 0.5f, cy, c, pen);
            au_stroke_line(s, cx + a * 0.5f, cy, cx - a * 0.5f, cy + a, c, pen);
            break;
        case Glyph::Up:
            au_stroke_line(s, cx - a, cy + a * 0.5f, cx, cy - a * 0.5f, c, pen);
            au_stroke_line(s, cx, cy - a * 0.5f, cx + a, cy + a * 0.5f, c, pen);
            break;
        case Glyph::Sidebar:
            // A pane with its left third filled: the thing the button shows and hides.
            au_stroke_rect(s, au_rect{cx - a, cy - a, cx + a, cy + a}, c, pen);
            au_fill_rect(s, au_rect{cx - a, cy - a, cx - a * 0.25f, cy + a}, c);
            break;
        case Glyph::Preview:
            au_stroke_rect(s, au_rect{cx - a, cy - a, cx + a, cy + a}, c, pen);
            au_fill_rect(s, au_rect{cx + a * 0.25f, cy - a, cx + a, cy + a}, c);
            break;
        case Glyph::View:
            for (int i = 0; i < 3; i++) {
                const float y = cy - a + i * a;
                au_stroke_line(s, cx - a, y, cx + a, y, c, pen);
            }
            break;
        case Glyph::Filter:
            au_stroke_line(s, cx - a, cy - a, cx + a, cy - a, c, pen);
            au_stroke_line(s, cx - a, cy - a, cx - a * 0.1f, cy + a * 0.2f, c, pen);
            au_stroke_line(s, cx + a, cy - a, cx + a * 0.1f, cy + a * 0.2f, c, pen);
            au_stroke_line(s, cx - a * 0.1f, cy + a * 0.2f, cx + a * 0.1f, cy + a, c, pen);
            break;
        case Glyph::Search: {
            const float rr = a * 0.7f;
            au_stroke_round_rect(s, au_rect{cx - a, cy - a, cx - a + rr * 2, cy - a + rr * 2}, rr,
                                 rr, c, pen);
            au_stroke_line(s, cx - a + rr * 1.7f, cy - a + rr * 1.7f, cx + a, cy + a, c, pen);
            break;
        }
        case Glyph::Plus:
            au_stroke_line(s, cx - a, cy, cx + a, cy, c, pen);
            au_stroke_line(s, cx, cy - a, cx, cy + a, c, pen);
            break;
        case Glyph::Minus:
            au_stroke_line(s, cx - a, cy, cx + a, cy, c, pen);
            break;
        case Glyph::More:
            for (int i = -1; i <= 1; i++)
                au_fill_ellipse(s, au_rect{cx + i * a - pen, cy - pen, cx + i * a + pen, cy + pen},
                                c);
            break;
        case Glyph::Refresh:
            au_stroke_line(s, cx - a, cy + a * 0.4f, cx - a, cy - a * 0.4f, c, pen);
            au_stroke_line(s, cx - a, cy - a * 0.4f, cx + a, cy - a * 0.4f, c, pen);
            au_stroke_line(s, cx + a * 0.4f, cy - a, cx + a, cy - a * 0.4f, c, pen);
            au_stroke_line(s, cx + a * 0.4f, cy + a * 0.2f, cx + a, cy - a * 0.4f, c, pen);
            break;
        case Glyph::Close:
            au_stroke_line(s, cx - a, cy - a, cx + a, cy + a, c, pen);
            au_stroke_line(s, cx + a, cy - a, cx - a, cy + a, c, pen);
            break;
    }
}

// A chevron, for the menu button. Drawn rather than typed, for the same reason the sort
// indicator is: an arrow glyph is a font's opinion and half of them have none.
void draw_chevron(au_surface* s, float cx, float cy, float r, au_color c) {
    au_stroke_line(s, cx - r, cy - r * 0.4f, cx, cy + r * 0.4f, c, 1.5f);
    au_stroke_line(s, cx, cy + r * 0.4f, cx + r, cy - r * 0.4f, c, 1.5f);
}

class GlyphButtonNode : public Node {
public:
    const char* Role() const override { return "button"; }
    GlyphButtonNode(Glyph g, std::function<void()> f, Binding<bool> enabled)
        : g_(g), f_(std::move(f)), enabled_(std::move(enabled)) {
        enabled_.attach(this);
        set_tooltip();
    }
    // The menu form: the items are asked for at PRESS time, so a tick in the menu shows the
    // state now and not the state the tree was built in.
    GlyphButtonNode(Glyph g, std::function<std::vector<MenuItem>()> items)
        : g_(g), items_(std::move(items)), chevron_(true) { set_tooltip(); }

    void set_tooltip() {
        switch (g_) {
            case Glyph::Back: tooltip = "Back"; break;
            case Glyph::Forward: tooltip = "Forward"; break;
            case Glyph::Up: tooltip = "Go to parent folder"; break;
            case Glyph::Sidebar: tooltip = "Toggle sidebar"; break;
            case Glyph::Preview: tooltip = "Toggle preview"; break;
            case Glyph::View: tooltip = "Change view"; break;
            case Glyph::Filter: tooltip = "Filter items"; break;
            case Glyph::Search: tooltip = "Search"; break;
            case Glyph::Plus: tooltip = "Add"; break;
            case Glyph::Minus: tooltip = "Remove"; break;
            case Glyph::More: tooltip = "More options"; break;
            case Glyph::Refresh: tooltip = "Refresh"; break;
            case Glyph::Close: tooltip = "Close"; break;
        }
    }

    Size Measure(const Env& e, Constraints) override {
        side_ = std::round(e.unit * 3.5f);                 // 28 at the unit of 8
        return Size{side_ + (chevron_ ? e.unit * 1.25f : 0), side_};
    }

    void Draw(au_surface* s, const Env& e) override {
        const bool on = enabled();
        // A disabled button keeps its resting fill and dims its GLYPH. It stays visible for the
        // reason a disabled menu item does: hiding what is unavailable teaches the wrong model.
        const au_color bg = !on ? e.surface
                                : (down_ ? au_color{(uint8_t)(e.surface_hi.r * 9 / 10),
                                                    (uint8_t)(e.surface_hi.g * 9 / 10),
                                                    (uint8_t)(e.surface_hi.b * 9 / 10), 255}
                                         : (over_ ? e.surface_hi : e.surface));
        au_fill_round_rect(s, frame.box(), 6, 6, bg);
        if (focused_) au_stroke_round_rect(s, frame.box(), 6, 6, e.focus_ring, 1);
        const au_color ink = on ? e.fg : e.dim3;
        // The glyph does not MOVE when pressed. A glyph that shifts a pixel under the pointer
        // reads as the button wobbling, and at 28 px it is a third of the mark.
        draw_glyph(s, Rect{frame.x, frame.y, side_, side_}, g_, ink, 1.5f);
        if (chevron_)
            draw_chevron(s, frame.x + side_ + e.unit * 0.5f, frame.y + side_ * 0.5f, 3.5f, ink);
    }

    void OnEnter() override { over_ = true; }
    void OnLeave() override { over_ = false; down_ = false; }
    void OnPress() override { down_ = true; }
    void OnRelease(bool inside) override {
        down_ = false;
        if (!inside || !enabled()) return;
        fire();
    }
    bool CanFocus() const override { return true; }
    void OnFocus(bool g) override { focused_ = g; }
    void Attached(Window* w) override { win_ = w; }
    bool OnKey(const au_key& k) override {
        if (!k.pressed || !enabled()) return false;
        if (k.utf8[0] == ' ' || k.utf8[0] == '\r' || k.utf8[0] == '\n') {
            fire();
            return true;
        }
        return false;
    }

private:
    void fire() {
        if (f_) { f_(); return; }
        if (!items_ || !win_) return;
        // Deferred, and it has to be: a handler runs on present_wl's event thread holding the
        // display mutex, and creating the menu surface takes that same mutex. Handlers decide,
        // the loop acts.
        Window* w = win_;
        const Rect r = frame;
        std::function<std::vector<MenuItem>()> items = items_;
        w->Defer([w, r, items] { w->ShowMenu(r.x, r.y + r.h + 2, items()); });
    }
    bool enabled() const { return enabled_.get_or(true); }

    Glyph g_;
    std::function<void()> f_;
    std::function<std::vector<MenuItem>()> items_;
    Binding<bool> enabled_;
    Window* win_ = nullptr;
    float side_ = 28;
    bool chevron_ = false, over_ = false, down_ = false, focused_ = false;
};

// ---- what a layout box answers ---------------------------------------------------------------
//
// A container in this file is a LAYOUT box: it positions other nodes and has no semantics of its
// own. ARIA's vocabulary for exactly that is `none` (alias `presentation`) -- "the element has no
// role, and its children are exposed as if it were not there". `group` was the other candidate and
// is rejected on two counts. First, `group` is a CLAIM that these objects belong together for an
// assistive consumer; a VStack of a label and a field makes that claim no more than a <div> does.
// Second, and worse for this codebase: the Expander IS a group and answers `group`, so a layout
// box answering it too would leave `aurora-uitree` unable to tell a component with a real role
// from a wrapper wearing one -- the exact distinction 8.7's check exists to test, reproducing the
// "everything is a control" problem one level up.
//
// The one-child decorators (sized, Reveal, Either) deliberately do NOT answer `none`. They
// relocate, reveal or choose exactly one child and add no structure, so they ARE that child and
// answer its role -- ARIA's presentational wrapper. Delegation also keeps the 8.7 check sound in
// the only direction that matters: a wrapper around a bare layout box resolves to `none` and
// still fails, because Role() can only ever surface a child's real answer, never invent one.
constexpr const char* kRoleLayout = "none";

// An empty box that takes leftover space. It draws nothing and hit-tests to nothing, so it is the
// purest case of the rule above: a reader that heard "control" would look for a widget that is
// not there.
class SpacerNode : public Node {
public:
    const char* Role() const override { return kRoleLayout; }
    Size Measure(const Env&, Constraints) override { return Size{0, 0}; }
    void Draw(au_surface*, const Env&) override {}
    Node* HitTest(float, float) override { return nullptr; }
    bool Wants(float* w) override { *w = 1; return true; }
};

// ---- Checkbox and Switch ----------------------------------------------------------------------

// One class for both, because they are the same control with two drawings and the difference is
// a visual convention, not a behaviour: a checkbox reads as "this option is on", a switch as
// "this thing is running". Splitting them into two classes would duplicate the focus handling,
// the keyboard and the state binding to express a choice of shape.
class ToggleNode : public Node {
public:
    const char* Role() const override { return "checkbox"; }
    ToggleNode(std::string label, Binding<bool> on, bool as_switch, std::function<void(bool)> f)
        : l_(std::move(label)), on_(std::move(on)), sw_(as_switch), f_(std::move(f)) {
        on_.attach(this);
    }

    // The same, but the node OWNS the cell. RadioGroup needs one per option and has nowhere to
    // keep them; a raw `new` there would leak one cell per option per tree.
    ToggleNode(std::string label, std::unique_ptr<State<bool>> own, bool as_switch,
               std::function<void(bool)> f)
        : ToggleNode(std::move(label), own ? Binding<bool>(*own) : Binding<bool>(false), as_switch,
                     std::move(f)) {
        owned_ = std::move(own);   // the State does not move; on_ already points at it
    }

    Size Measure(const Env& e, Constraints) override {
        box_ = TextHeight(e, st_) + e.unit * 0.25f;
        const float w = l_.empty() ? 0 : au_text_width(e.face(st_), e.sized(st_), l_.c_str(), -1);
        const float lead = sw_ ? box_ * 1.9f : box_;
        return Size{lead + (l_.empty() ? 0 : e.unit * 0.75f + w), std::max(box_, TextHeight(e, st_)) + e.unit * 0.5f};
    }
    void SetStyle(const TextStyle& st) override { st_ = st; }

    void Draw(au_surface* s, const Env& e) override {
        const bool on = on_.get_or(false);
        const float cy = frame.y + frame.h * 0.5f;
        if (sw_) {
            // A track with a knob that slides. The knob is drawn at the end it is AT, with no
            // animation: a switch that animated while the window was not would be the one
            // moving thing on a still page.
            const float w = box_ * 1.9f, h = box_ * 0.9f;
            const au_rect track{frame.x, cy - h / 2, frame.x + w - 1, cy + h / 2 - 1};
            au_fill_round_rect(s, track, h / 2, h / 2, on ? e.accent : e.surface_hi);
            const float r = h * 0.40f;
            const float kx = on ? frame.x + w - h / 2 : frame.x + h / 2;
            au_fill_ellipse(s, au_rect{kx - r, cy - r, kx + r, cy + r}, on ? e.surface : e.fg);
        } else {
            const au_rect box{frame.x, cy - box_ / 2, frame.x + box_ - 1, cy + box_ / 2 - 1};
            au_fill_round_rect(s, box, 4, 4, on ? e.accent : e.surface);
            au_stroke_rect(s, box, on ? e.accent : e.surface_hi, 1);
            if (on) {
                // A drawn tick rather than a glyph: a check mark is a font's opinion and plenty
                // of faces do not have one.
                const float x0 = frame.x + box_ * 0.24f, x1 = frame.x + box_ * 0.44f,
                            x2 = frame.x + box_ * 0.76f;
                au_stroke_line(s, x0, cy, x1, cy + box_ * 0.20f, e.surface, 2);
                au_stroke_line(s, x1, cy + box_ * 0.20f, x2, cy - box_ * 0.22f, e.surface, 2);
            }
        }
        if (focused_) au_stroke_rect(s, frame.box(), e.accent, 1);
        if (!l_.empty()) {
            const float lead = sw_ ? box_ * 1.9f : box_;
            au_text_draw(s, e.face(st_), e.sized(st_), l_.c_str(), -1,
                         frame.x + lead + e.unit * 0.75f, BaselineIn(e, frame, st_), e.ink(st_));
        }
    }

    Node* HitTest(float x, float y) override { return frame.has(x, y) ? this : nullptr; }
    bool CanFocus() const override { return true; }
    void OnFocus(bool g) override { focused_ = g; }
    void OnRelease(bool inside) override {
        if (inside) flip();
    }
    bool OnKey(const au_key& k) override {
        // Space only. Enter is "accept the dialog" in every toolkit, and a checkbox that
        // swallowed it would make a form impossible to submit from the keyboard.
        if (!k.pressed || k.utf8[0] != ' ') return false;
        flip();
        return true;
    }

private:
    void flip() {
        if (!on_.live()) return;
        const bool next = !on_.get();   // not a read-back: set() is async off the loop
        on_.set(next);
        if (f_) f_(next);
    }

    std::string l_;
    std::unique_ptr<State<bool>> owned_;   // set only by the owning constructor
    Binding<bool> on_;
    bool sw_;
    std::function<void(bool)> f_;
    TextStyle st_;
    float box_ = 14;
    bool focused_ = false;
};

// ---- Slider -----------------------------------------------------------------------------------

class SliderNode : public Node {
public:
    const char* Role() const override { return "slider"; }
    SliderNode(Binding<float> v, float lo, float hi, std::function<void(float)> f,
               float keyboard_step)
        : v_(std::move(v)), lo_(lo), hi_(std::max(hi, lo + 1e-6f)),
          keyboard_step_(std::clamp(keyboard_step, 1e-6f, 1.0f)), f_(std::move(f)) {
        v_.attach(this);
    }

    Size Measure(const Env& e, Constraints c) override {
        knob_ = TextHeight(e, st_) * 0.6f;
        // As wide as it is given. A slider's width IS its resolution: a narrow one cannot
        // express the values it claims to, so it takes the room rather than picking a number.
        return Size{c.max_w >= 0 ? c.max_w : 160, knob_ * 2 + e.unit * 0.5f};
    }
    void SetStyle(const TextStyle& st) override { st_ = st; }

    void Draw(au_surface* s, const Env& e) override {
        const float cy = frame.y + frame.h * 0.5f;
        const float x0 = frame.x + knob_, x1 = frame.x + frame.w - knob_;
        au_fill_round_rect(s, au_rect{x0, cy - 2, x1, cy + 1}, 2, 2, e.surface_hi);
        const float t = frac();
        const float kx = x0 + (x1 - x0) * t;
        au_fill_round_rect(s, au_rect{x0, cy - 2, kx, cy + 1}, 2, 2, e.accent);
        au_fill_ellipse(s, au_rect{kx - knob_, cy - knob_, kx + knob_, cy + knob_},
                        down_ || focused_ ? e.accent : e.fg);
        if (focused_) au_stroke_rect(s, frame.box(), e.accent, 1);
    }

    Node* HitTest(float x, float y) override { return frame.has(x, y) ? this : nullptr; }
    bool CanFocus() const override { return true; }
    void OnFocus(bool g) override { focused_ = g; }

    void OnPressAt(float x, float, int) override {
        down_ = true;
        set_from(x);
    }
    void OnDragTo(float x, float) override {
        if (down_) set_from(x);
    }
    void OnRelease(bool) override { down_ = false; }

    bool OnKey(const au_key& k) override {
        if (!k.pressed || !v_.live()) return false;
        // The configured fraction of the range per press, a fifth on Page. Arrow keys that moved by one
        // unit would make a 0-to-1 slider take a hundred presses to cross.
        const float step = (hi_ - lo_) * keyboard_step_;
        switch (k.raw_char) {
            case 0x1c: case 0x1f: put(v_.get() - step); return true;   // left, down
            case 0x1d: case 0x1e: put(v_.get() + step); return true;   // right, up
            case 0x0b: put(v_.get() + (hi_ - lo_) / 5.0f); return true;
            case 0x0c: put(v_.get() - (hi_ - lo_) / 5.0f); return true;
            case 0x01: put(lo_); return true;
            case 0x04: put(hi_); return true;
            default: return false;
        }
    }

private:
    float frac() const {
        if (!v_.live()) return 0;
        return std::max(0.0f, std::min(1.0f, (v_.get() - lo_) / (hi_ - lo_)));
    }
    void set_from(float x) {
        const float x0 = frame.x + knob_, x1 = frame.x + frame.w - knob_;
        const float t = x1 > x0 ? (x - x0) / (x1 - x0) : 0.0f;
        put(lo_ + (hi_ - lo_) * std::max(0.0f, std::min(1.0f, t)));
    }
    void put(float nv) {
        if (!v_.live()) return;
        nv = std::max(lo_, std::min(hi_, nv));
        if (nv == v_.get()) return;
        v_.set(nv);
        if (f_) f_(nv);
    }

    Binding<float> v_;
    float lo_, hi_;
    float keyboard_step_;
    std::function<void(float)> f_;
    TextStyle st_;
    float knob_ = 7;
    bool down_ = false, focused_ = false;
};

// ---- Progress ---------------------------------------------------------------------------------

// Deliberately not focusable and not clickable. A progress bar reports; it is not a control, and
// making it a Tab stop would put a dead stop in a keyboard user's path.
class ProgressNode : public Node {
public:
    const char* Role() const override { return "progressbar"; }
    explicit ProgressNode(Binding<float> v) : v_(std::move(v)) {
        v_.attach(this);
    }

    Size Measure(const Env& e, Constraints c) override {
        return Size{c.max_w >= 0 ? c.max_w : 160, e.unit * 0.75f};
    }
    void Draw(au_surface* s, const Env& e) override {
        const float r = frame.h * 0.5f;
        au_fill_round_rect(s, frame.box(), r, r, e.surface_hi);
        const float t = std::max(0.0f, std::min(1.0f, v_.get_or(0.0f)));
        if (t <= 0.0f) return;
        // At least as wide as it is tall, so a value just above zero is a dot rather than a
        // sliver too thin to see: "barely started" and "not started" must not look the same.
        const float w = std::max(frame.h, frame.w * t);
        au_fill_round_rect(s, au_rect{frame.x, frame.y, frame.x + w - 1, frame.y + frame.h - 1}, r, r, e.accent);
    }
    Node* HitTest(float, float) override { return nullptr; }

private:
    Binding<float> v_;
};

// ---- Stacks -----------------------------------------------------------------------------------

class StackNode : public Node {
public:
    StackNode(std::vector<Desc> c, bool vertical, float gap)
        : c_(std::move(c)), vert_(vertical), gap_(gap) {}

    // A stack groups siblings but never says what they are, so it reports `none` rather than
    // deriving a role from its contents: a stack with one button stays a stack, because it can
    // gain a second child and a role that changed with the child count would be a lie in the
    // other direction (see kRoleLayout).
    const char* Role() const override { return kRoleLayout; }

    Size Measure(const Env& e, Constraints c) override {
        const float gap = gap_ * e.unit;
        const Constraints inner_c = shrink(c);
        float main = 0, cross = 0;
        wsum_ = 0;
        meas_.clear();
        meas_.reserve(c_.size());
        // Each child measured ONCE. Weighted children are measured too, for their cross size and
        // their minimum, but their main size is decided after the leftovers are known.
        for (size_t i = 0; i < c_.size(); i++) {
            const Size s = c_[i]->Measure(e, inner_c);
            meas_.push_back(s);
            float w = c_[i]->weight;
            float ww = 0;
            // An explicit weight() WINS over the node's own Wants. Place already decided it that
            // way, and for a while Measure decided the opposite: Wants overrode the weight here,
            // so weight(Spacer(), 3) was counted as one share while being placed at three. The
            // shares then did not sum to the available space and the stack's children overran
            // their box. Two places deciding the same thing differently is the whole bug, so
            // whichever rule wins, it has to be this one line and that one.
            if (w <= 0 && c_[i]->Wants(&ww)) w = ww > 0 ? ww : 1;
            wsum_ += w;
            main += vert_ ? s.h : s.w;
            cross = std::max(cross, vert_ ? s.w : s.h);
        }
        if (!c_.empty()) main += gap * (c_.size() - 1);
        return vert_ ? Size{cross + pad.l + pad.r, main + pad.t + pad.b}
                     : Size{main + pad.l + pad.r, cross + pad.t + pad.b};
    }

    void Place(Rect r) override {
        frame = r;
        const Rect in = inner();
        const float gap = gap_ * env_unit_;
        float fixed = 0;
        for (size_t i = 0; i < c_.size(); i++) {
            float ww = 0;
            const bool flex = c_[i]->weight > 0 || c_[i]->Wants(&ww);
            if (!flex) fixed += vert_ ? meas_[i].h : meas_[i].w;
        }
        if (!c_.empty()) fixed += gap * (c_.size() - 1);
        const float avail = (vert_ ? in.h : in.w) - fixed;
        const float per = wsum_ > 0 ? std::max(0.0f, avail) / wsum_ : 0;

        float at = vert_ ? in.y : in.x;
        for (size_t i = 0; i < c_.size(); i++) {
            float ww = 0;
            const bool wants = c_[i]->Wants(&ww);
            const float w = c_[i]->weight > 0 ? c_[i]->weight : (wants ? (ww > 0 ? ww : 1) : 0);
            const float m = w > 0 ? per * w : (vert_ ? meas_[i].h : meas_[i].w);
            c_[i]->parent = this;
            c_[i]->Place(vert_ ? Rect{in.x, at, in.w, m} : Rect{at, in.y, m, in.h});
            at += m + gap;
        }
    }

    void Draw(au_surface* s, const Env& e) override {
        env_unit_ = e.unit;
        for (auto& ch : c_) ch->Draw(s, e);
    }

    Node* HitTest(float x, float y) override {
        if (!frame.has(x, y)) return nullptr;
        for (auto& ch : c_) if (Node* n = ch->HitTest(x, y)) return n;
        return nullptr;
    }
    void Children(std::vector<Node*>* out) override {
        for (auto& ch : c_) out->push_back(ch.get());
    }

    void SetUnit(float u) { env_unit_ = u; }

private:
    std::vector<Desc> c_;
    std::vector<Size> meas_;
    bool vert_;
    float gap_;
    float wsum_ = 0;
    float env_unit_ = 8;
};

// ---- ListView ---------------------------------------------------------------------------------

// Rows are built for the visible band plus a margin and for nothing else, which is what makes a
// directory of 50,000 entries cost the same as one of 40.
// Defined further down; the list needs one and the field needs nothing from the list.
Desc make_field(Binding<std::string> t, std::function<void(const std::string&)> ch,
                std::function<void(const std::string&)> co, std::function<void()> ca,
                FieldOpts o);

// Defined with the icon grid further down: the list draws the same glyphs at row size, so a
// folder reads as a folder in either view rather than as a name with a slash on it. Declared
// inside the anonymous namespace, which is one entity per translation unit, so these name the
// definitions below rather than a second pair the linker cannot find.
namespace {
// Defined with the icon family further down. `pane` is the colour the icon will sit on, which
// the badge plate needs: a link badge is a plate of the pane colour with an arrow on it, and a
// plate drawn in the wrong colour is a grey square over the icon.
void draw_icon(au_surface* s, Rect r, const IconSpec& sp, double scale, bool on_accent,
               au_color pane, bool light = false);
}  // namespace

// ---- eliding ----------------------------------------------------------------------------------
//
// By BINARY SEARCH over the kept length, not by shrinking one character at a time. The first
// version did the latter and cost up to twenty au_text_width calls per cell; at a hundred tiles
// that is two thousand shaping calls a frame, and it measured p50 8.665 ms with four of five
// frames over the 8 ms budget. Binary search is at most seven, and the result is identical.
//
// Middle for a name, end for anything else. The middle is not a preference: truncating the tail
// of a file name hides the extension, which is the part that says what the thing is.
namespace {

// ---- the focus halo -----------------------------------------------------------------------------
//
// Which element the keyboard is on, drawn as a 2 px ring in `focus` with a 1 px gap of the
// surface colour under it, at a radius two larger than the element's own
// (docs/atlas-design.md 6.3). The gap is the part that is easy to leave out and the part that
// makes it work: without it, a ring around an `accent` fill and the fill are one shape.
//
// It is drawn AROUND the element, which for a 24 px row means overlapping the 3 px of the rows
// either side. That is deliberate -- it keeps the row at 24 and the fill at 22, which a 17.7 px
// line of text needs -- and it is why the damage hint for a cursor row is the row plus 3 px.
void draw_halo(au_surface* s, au_rect fill, float fill_radius, au_color ring, au_color gap) {
    au_stroke_round_rect(s, au_rect{fill.l - 1, fill.t - 1, fill.r + 1, fill.b + 1},
                         fill_radius + 1, fill_radius + 1, gap, 1);
    au_stroke_round_rect(s, au_rect{fill.l - 3, fill.t - 3, fill.r + 3, fill.b + 3},
                         fill_radius + 2, fill_radius + 2, ring, 2);
}

static au_color band_tint(au_color a, au_color b, float t) {
    return au_color{(uint8_t)(a.r + (b.r - a.r) * t), (uint8_t)(a.g + (b.g - a.g) * t),
                    (uint8_t)(a.b + (b.b - a.b) * t), 255};
}

}  // namespace

class ListNode : public Node {
public:
    const char* Role() const override { return "list"; }
    ListNode(Rows* r, Binding<int> sel, bool tab_items)
        : r_(r), tab_items_(tab_items), sel_(std::move(sel)),
        resize_delta_(static_cast<size_t>(std::max(0, r ? r->Columns() : 0)), 0.0f), edit_text_("") {
        sel_.attach(this);
    }

    Size Measure(const Env& e, Constraints c) override {
        // Whole pixels. The design's row is round(text_h + 6) = 24 at the base size of 13 with
        // the Noto metrics the kits load; a fractional row height puts every row's text on a
        // different sub-pixel baseline and the list looks unevenly spaced for no nameable reason.
        row_h_ = std::round(text_h(e) + e.unit * 0.75f);
        head_h_ = std::round(row_h_ + 2);
        return Size{c.max_w >= 0 ? c.max_w : 400, c.max_h >= 0 ? c.max_h : 300};
    }

    void Draw(au_surface* s, const Env& e) override {
        // Nothing to draw, and more importantly nothing that MAY be drawn: the cells clip to
        // their column, not to the list, so a list placed at zero width went on painting its
        // header and rows across whatever was beside it.
        if (frame.w <= 0 || frame.h <= 0) return;
        // The app clears the selection by writing -1 into the int it gave us, as Atlas does when it opens a directory.
        // The list's own set of highlighted rows has to follow, or the old row NUMBERS stay lit in the new listing
        // while nothing is selected: the screen would show a choice that the app does not hold. The list itself never
        // leaves the cursor at -1 with rows highlighted (set_only(-1) clears both), so this state is only ever the app's.
        if (sel_.live() && sel_.get() < 0 && !multi_.empty()) {
            multi_.clear();
            anchor_ = -1;
        }
        au_color content = e.content;
        if (panel_effect_) content.a = 216;
        au_fill_rect(s, frame.box(), content);
        solve(frame.w);

        // header
        const int sort_col = r_->SortColumn();
        au_fill_rect(s, au_rect{frame.x, frame.y, frame.x + frame.w - 1, frame.y + head_h_ - 1},
                     e.surface);
        float x = frame.x;
        for (int col = 0; col < (int)colw_.size(); col++) {
            const float cw = colw_[col];
            if (cw <= 0) continue;               // dropped at this width: not drawn, not hit
            const ColumnSpec sp = r_->Column(col);
            const bool sorted = sp.sortable && col == sort_col;
            const float l = x + (col == 0 ? e.unit * 1.5f : e.unit);
            const float rgt = x + cw - e.unit;
            au_clip_set(s, au_rect{l, frame.y, rgt, frame.y + head_h_ - 1});
            // Caption size, never bold: the sorted column changes INK, not weight, so the
            // header's width does not move when the sort does.
            const float cap = e.size * 0.85f;
            const float tw = au_text_width(e.font, cap, sp.title.c_str(), -1);
            const float chev = sorted ? e.unit * 1.75f : 0;
            const float tx = sp.align == Align::Right ? std::max(l, rgt - tw - chev) : l;
            au_text_draw(s, e.font, cap, sp.title.c_str(), -1, tx, frame.y + head_h_ * 0.72f,
                         sorted ? e.fg : e.dim);
            if (sorted) {
                // A chevron after the title, pointing the way the rows run. Drawn rather than
                // typed: an arrow glyph is a font's opinion and half of them have none.
                const float ax = tx + tw + e.unit * 0.5f;
                const float ay = frame.y + head_h_ * 0.5f;
                const float rr = 3;
                const float dir = r_->SortAscending() ? -1.0f : 1.0f;
                au_stroke_line(s, ax, ay - rr * dir * 0.5f, ax + rr, ay + rr * dir * 0.5f, e.fg,
                               1.5f);
                au_stroke_line(s, ax + rr, ay + rr * dir * 0.5f, ax + rr * 2,
                               ay - rr * dir * 0.5f, e.fg, 1.5f);
            }
            au_clip_reset(s);
            if (col + 1 < (int)colw_.size() && cw > 0 && colw_[(size_t)col + 1] > 0) {
                const au_color grip = resize_hover_ == col ? e.accent : e.divider;
                au_stroke_line(s, x + cw, frame.y + 4, x + cw, frame.y + head_h_ - 5,
                               grip, resize_hover_ == col ? 2.0f : 1.0f);
            }
            x += cw;
        }
        au_stroke_line(s, frame.x, frame.y + head_h_, frame.x + frame.w - 1,
                       frame.y + head_h_, e.divider, 1);
        if (!ahead_.empty()) {
            // What you typed, shown where you are looking. Type-ahead that gives no feedback
            // feels like the program ignoring you.
            const float w = au_text_width(e.bold, e.size, ahead_.c_str(), -1) + e.unit * 2;
            const au_rect box{frame.x + frame.w - w - 8, frame.y + head_h_ + 6,
                              frame.x + frame.w - 8, frame.y + head_h_ + 6 + row_h_ + 4};
            au_fill_round_rect(s, box, 8, 8, e.accent);
            au_text_draw(s, e.bold, e.size, ahead_.c_str(), -1, box.l + e.unit,
                         box.t + row_h_ * 0.78f + 2, e.accent_ink);
        }

        const int n = r_->Count();
        const int vis = std::max(1, (int)std::ceil((frame.h - head_h_ - 1 + scroll_sub_) / row_h_));
        const int first = std::max(0, top_);
        const int last = std::min(n - 1, first + vis - 1);
        if (n > 0) r_->Want(std::max(0, first - 8), std::min(n - 1, last + 16));

        // Rows the clip would throw away are not drawn at all.
        //
        // `Want` above has already told the stat worker the whole visible range, so skipping
        // here costs it nothing. Without this a hover that damages two rows still pays for
        // every visible row -- the fills, the icon lookups, the text -- and the clip discards
        // the result at the raster stage, which is the reason a 0.09-damage frame cost almost
        // as much as a full one. The edit row is never skipped: its field is PLACED here, and
        // hit-testing needs that whether or not it is on screen this frame.
        const au_rect clip = au_clip_get(s);
        for (int i = first; i <= last; i++) {
            const float ry = frame.y + head_h_ + 1 + (i - first) * row_h_ - scroll_sub_;
            if (!(i == edit_row_ && edit_field_) && (ry + row_h_ < clip.t || ry > clip.b)) continue;
            if (i == edit_row_ && edit_field_) {
                // The field replaces the row's first cell. Placed every frame because the row
                // moves when the list scrolls, and measured once here rather than in Measure:
                // the list's own size does not depend on it.
                const Rect fr{frame.x + 2, ry - 1, (colw_.empty() ? frame.w : colw_[0]) - 4,
                              row_h_ + 2};
                const float field_w = rename_note_.empty() ? fr.w : fr.w * 0.58f;
                const Rect field{fr.x, fr.y, field_w, fr.h};
                edit_field_->Measure(e, Constraints{field.w, field.h});
                edit_field_->Place(field);
                edit_field_->Draw(s, e);
                if (!rename_note_.empty()) {
                    const float note_x = field.x + field.w + e.unit * 0.5f;
                    const float note_w = std::max(0.0f, fr.x + fr.w - note_x);
                    const std::string note = visible_text_controls(rename_note_);
                    const std::string shown = elide_end(e.font, e.size * 0.78f, note, note_w);
                    au_clip_set(s, au_rect{note_x, ry, fr.x + fr.w, ry + row_h_});
                    au_text_draw(s, e.font, e.size * 0.78f, shown.c_str(), -1,
                                 note_x, ry + row_h_ * 0.72f, e.destructive);
                    au_clip_reset(s);
                }
                continue;
            }
            const bool picked = is_selected(i);
            const bool cursor = sel_.get_or(-1) == i;
            const au_rect band{frame.x, ry, frame.x + frame.w - 1, ry + row_h_ - 1};
            // Zebra first: it is the row's own colour, and everything else sits on it. Odd
            // rows, by absolute index, so the stripes do not swap when the list scrolls.
            if (i & 1) au_fill_rect(s, band, e.content_alt);
            // The fill inset of docs/atlas-design.md 3.3: 4 horizontally, 1 vertically, radius 5.
            const au_rect in{band.l + 4, band.t + 1, band.r - 4, band.b - 1};
            // Focused and unfocused selection are DIFFERENT FILLS, not the same fill at two alphas:
            // the states (selected-focused, selected-unfocused, cursor-only) have to be different
            // pictures, and two of them drawn alike is the bug this codebase has shipped four
            // times. The table holds that now (8.5); this widget only reports its flags.
            const ControlSkin skin = ResolveSkin(
                e, row_state(picked, focused_, i == hover_row_ && !(cursor && focused_ && halo())));
            if (skin.fill.a) au_fill_round_rect(s, in, 5, 5, skin.fill);
            float cx = frame.x;
            for (int col = 0; col < (int)colw_.size(); col++) {
                const float cw = colw_[col];
                if (cw <= 0) continue;
                const ColumnSpec sp = r_->Column(col);
                const CellValue v = r_->Cell(i, col);
                std::string txt = v.state == CellState::Unknown ? "unknown" : v.text;
                if (v.state == CellState::Pending) txt.clear();
                const au_color c = picked && focused_ ? skin.ink
                                                      : (v.state == CellState::Ready ? e.fg : e.dim);
                const float lpad = col == 0 ? e.unit * 1.5f : e.unit;
                float tx = cx + lpad;
                const float rgt = cx + cw - e.unit;
                au_clip_set(s, au_rect{cx + (col == 0 ? 0 : lpad), ry, rgt, ry + row_h_ - 1});
                if (icons_ && col == 0 && v.state == CellState::Ready) {
                    const bool dir = !txt.empty() && txt.back() == '/';
                    if (dir) txt.pop_back();   // the icon says it; the slash would say it twice
                    static const bool no_icons = getenv("AURORA_UI_NO_ICONS") != nullptr;
                    if (!no_icons) {
                        // 16 at the design's 24 px row, and the row height's share of it below
                        // that, so a smaller base size does not crop the glyph.
                        const float side = std::min(16.0f, row_h_ - 6);
                        draw_icon(s, Rect{tx, ry + (row_h_ - side) / 2, side, side},
                                  r_->Icon(i), au_surface_scale(s), picked && focused_,
                                  (i & 1) ? e.content_alt : e.content, e.light_scheme);
                        tx += side + e.unit;
                    }
                }
                if (col == 0 && v.state == CellState::Ready)
                    txt = visible_text_controls(txt);
                // A value is elided, never cut: the fixed columns are wide enough for what they
                // hold (that is what the drop rule is for), and the Name column is the one that
                // has to give, so it gives in the middle and keeps its extension.
                const float room = rgt - tx;
                const std::string shown =
                    col == 0 ? elide_middle(e.font, e.size, txt, room)
                             : elide_end(e.font, e.size, txt, room);
                if (sp.align == Align::Right) {
                    const float w = au_text_width(e.font, e.size, shown.c_str(), -1);
                    tx = std::max(tx, rgt - w);
                }
                au_text_draw(s, e.font, e.size, shown.c_str(), -1, tx, ry + row_h_ * 0.72f, c);
                au_clip_reset(s);
                cx += cw;
            }
        }
        // The halo last, over every row, because it overlaps the rows either side (6.3).
        // Cursor-only ALWAYS shows it: it is the only thing marking a row that has no fill.
        const int cur = sel_.get_or(-1);
        if (focused_ && cur >= first && cur <= last && (halo() || !is_selected(cur))) {
            const float ry = frame.y + head_h_ + 1 + (cur - first) * row_h_ - scroll_sub_;
            draw_halo(s, au_rect{frame.x + 4, ry + 1, frame.x + frame.w - 5, ry + row_h_ - 2}, 5,
                      e.focus_ring, (cur & 1) ? e.content_alt : e.content);
        }
        rows_drawn_ = last >= first ? (last - first + 1) : 0;

        // Where the drop would land. A row gets an outline; "no row" outlines the whole list,
        // because dropping below the last row means into this directory and the user is owed
        // the difference between those two before they let go, not after.
        if (drop_active_) {
            if (drop_row_ >= first && drop_row_ <= last) {
                const float ry = frame.y + head_h_ + 1 + (drop_row_ - first) * row_h_ - scroll_sub_;
                au_stroke_round_rect(s, au_rect{frame.x + 4, ry + 1, frame.x + frame.w - 5,
                                                ry + row_h_ - 2}, 5, 5, e.accent, 2);
            } else if (drop_row_ < 0) {
                au_stroke_rect(s, frame.box(), e.accent, 2);
            }
        }
        if (band_) {
            const au_rect b{std::min(bx0_, bx1_), std::min(by0_, by1_),
                            std::max(bx0_, bx1_), std::max(by0_, by1_)};
            au_fill_round_rect(s, b, 5, 5, band_tint(e.content, e.accent, 0.16f));
            au_stroke_round_rect(s, b, 5, 5, e.accent, 1.25f);
        }
        // Below the header, so the thumb measures the rows and not the chrome.
        sb_.set(Rect{frame.x, frame.y + head_h_ + 1, frame.w, frame.h - head_h_ - 1}, n,
                visible(), top_);
        sb_.draw(s, e);
    }

    // ---- columns ----
    //
    // The rule, in one place, so the header, the cells and the hit test cannot disagree about
    // where a column is: see SolveColumns.
    void solve(float avail) {
        if (avail == solved_for_ && (int)colw_.size() == r_->Columns()) return;
        colw_ = SolveColumns(r_, avail);
        if ((int)resize_delta_.size() != (int)colw_.size()) resize_delta_.assign(colw_.size(), 0.0f);
        // A separator transfers width between its adjacent columns. Store that transfer
        // separately from the responsive base widths so the layout can still adapt when
        // the pane itself is resized.
        for (int i = 0; i + 1 < (int)colw_.size(); ++i) {
            if (colw_[i] <= 0 || colw_[i + 1] <= 0) continue;
            const float prior = i > 0 ? resize_delta_[(size_t)i - 1] : 0.0f;
            const float floor_left = std::max(48.0f, r_->Column(i).min);
            const float floor_right = std::max(40.0f, r_->Column(i + 1).min);
            const float pair = colw_[i] + colw_[i + 1];
            const float left = std::clamp(colw_[i] + resize_delta_[(size_t)i] - prior,
                                          std::min(floor_left, pair),
                                          std::max(std::min(floor_left, pair), pair - std::min(floor_right, pair)));
            resize_delta_[(size_t)i] = left - colw_[i] + prior;
            colw_[i] = left;
            colw_[i + 1] = pair - left;
        }
        solved_for_ = avail;
    }
    const std::vector<float>& widths() const { return colw_; }
    const std::vector<float>& resize_deltas() const { return resize_delta_; }
    void set_resize_deltas(const std::vector<float>& values) {
        resize_delta_.assign(static_cast<size_t>(std::max(0, r_->Columns())), 0.0f);
        for (size_t i = 0; i < std::min(values.size(), resize_delta_.size()); ++i) {
            if (std::isfinite(values[i])) resize_delta_[i] = std::clamp(values[i], -4096.0f, 4096.0f);
        }
        solved_for_ = -1;
        dirty_ = true;
        whole_ = true;
    }

    // ---- hover ----
    //
    // The pointer moved inside the list. Two rows change and the window is told exactly those
    // two: this is the whole reason the damage machinery exists, and the measurement that
    // proves it is the mean damage fraction of a run that hovers down a listing.
    bool OnHoverAt(float x, float y) override {
        solve(frame.w);
        int grip = -1;
        if (y < frame.y + head_h_) {
            float edge = frame.x;
            for (int col = 0; col + 1 < (int)colw_.size(); ++col) {
                edge += colw_[(size_t)col];
                if (colw_[(size_t)col] > 0 && colw_[(size_t)col + 1] > 0 && std::abs(x - edge) <= 6.0f) {
                    grip = col;
                    break;
                }
            }
        }
        const bool grip_changed = grip != resize_hover_;
        resize_hover_ = grip;
        const int was = hover_row_;
        hover_row_ = row_at(y);
        if (hover_row_ == was && !grip_changed) return false;
        if (grip_changed) { whole_ = true; dirty_ = true; }
        if (hover_row_ == was) return true;
        rows_dirty_.push_back(was);
        rows_dirty_.push_back(hover_row_);
        hinted_ = true;
        dirty_ = true;
        return true;
    }
    int CursorAt(float x, float y) const override {
        if (y >= frame.y + head_h_) return AU_CURSOR_DEFAULT;
        float edge = frame.x;
        for (int col = 0; col + 1 < (int)colw_.size(); ++col) {
            edge += colw_[(size_t)col];
            if (colw_[(size_t)col] > 0 && colw_[(size_t)col + 1] > 0 &&
                std::abs(x - edge) <= 6.0f) {
                return AU_CURSOR_RESIZE_HORIZONTAL;
            }
        }
        return AU_CURSOR_DEFAULT;
    }
    // The pointer left. `hinted_` is set even when no row was hovered -- over the header, say --
    // because DamageHint's "false" means "repaint my whole frame", and a list that answered
    // false here repainted the pane every time the pointer crossed its edge. That cost four
    // full-list frames in a sixty-move hover and showed up as the measured damage fraction
    // rising by half.
    void OnLeave() override {
        if (resize_hover_ >= 0) { resize_hover_ = -1; whole_ = true; dirty_ = true; }
        hinted_ = true;
        if (hover_row_ < 0) return;
        rows_dirty_.push_back(hover_row_);
        hover_row_ = -1;
        dirty_ = true;
    }

    Node* HitTest(float x, float y) override { return frame.has(x, y) ? this : nullptr; }
    void OnPress() override {}

    // The selection happens on the PRESS (see OnPressAt). What is left for the release is the
    // second click of a double-click, which is activation: a folder opens when the second click
    // is let go, not half way through it.
    void OnRelease(bool inside) override {
        const bool was_header = header_press_, was_bar = on_bar_ || sb_.dragging;
        const bool was_band = band_;
        const bool resized_columns = resizing_col_ >= 0;
        header_press_ = false;
        on_bar_ = false;
        resizing_col_ = -1;
        sb_.dragging = false;
        band_ = false;
        band_base_.clear();
        if (resized_columns && on_resize_) on_resize_();
        if (was_header || was_bar || was_band || !inside || !sel_.live()) return;
        const int i = row_at(click_y_);
        if (i < 0) return;
        if (clicks_ >= 2 && on_act_ && !(mods_now() & (AU_MOD_CTRL | AU_MOD_SHIFT))) on_act_(i);
    }

    // A single-select list reads no modifiers, so Ctrl-click and Shift-click are plain clicks.
    uint32_t mods_now() const { return win_ && !single_ ? win_->mods() : 0u; }

    // Whether the focus halo shows: it follows keyboard use, so the window answers. Without a
    // window (a headless layout test) the keyboard is the only input there is.
    bool halo() const { return !win_ || win_->keyboard_driven(); }
    void SetIcons(bool on) { icons_ = on; dirty_ = true; whole_ = true; }

    void SetSingleSelect() { single_ = true; }
    void OnPressAt(float x, float y, int clicks) override {
        click_y_ = y;
        clicks_ = clicks;
        band_ = false;
        band_base_.clear();
        solve(frame.w);
        if (y < frame.y + head_h_) {
            float edge = frame.x;
            for (int col = 0; col + 1 < (int)colw_.size(); ++col) {
                edge += colw_[(size_t)col];
                if (colw_[(size_t)col] > 0 && colw_[(size_t)col + 1] > 0 && std::abs(x - edge) <= 6.0f) {
                    resizing_col_ = col;
                    resize_x_ = x;
                    resize_left0_ = colw_[(size_t)col];
                    resize_pair_ = resize_left0_ + colw_[(size_t)col + 1];
                    header_press_ = true;
                    return;
                }
            }
        }
        // A click in the header sorts by that column, and clicking the sorted one reverses it.
        // Nothing else in the header is clickable, so this is checked before anything else.
        if (y < frame.y + head_h_ && r_->SortColumn() >= -1) {
            float cx = frame.x;
            for (int col = 0; col < (int)colw_.size(); col++) {
                const float cw = colw_[col];
                if (cw <= 0) continue;        // a dropped column is not on screen to be clicked
                if (x >= cx && x < cx + cw) {
                    if (!r_->Column(col).sortable) { header_press_ = true; return; }
                    const bool same = col == r_->SortColumn();
                    r_->Sort(col, same ? !r_->SortAscending() : true);
                    top_ = 0;              // the rows under you are different rows now
                    scroll_sub_ = 0;
                    if (on_sort_) on_sort_();
                    whole_ = true;
                    dirty_ = true;
                    header_press_ = true;
                    return;
                }
                cx += cw;
            }
        }
        header_press_ = false;
        on_bar_ = sb_.hit(x, y);
        if (on_bar_) {
            const int to = sb_.press(y, r_->Count(), visible(), top_);
            if (to != top_) { top_ = to; scroll_sub_ = 0; whole_ = true; dirty_ = true; }
            return;
        }
        // Selection on the PRESS, not the release. That is what lets a drag start on a row that
        // was not selected: by the time the pointer has moved 6 px the row is already the
        // selection, so the drag carries what the person pointed at. On release it was always
        // one frame late, and a drag from an unselected row carried the previous selection.
        if (!sel_.live()) return;
        const int i = row_at(y);
        if (i < 0) {
            // Empty space below the rows starts a selection band, matching icon and Masonry
            // views. Ctrl/Shift preserves the existing selection and adds to it; a plain press
            // clears it.
            const uint32_t m = mods_now();
            if (!(m & (AU_MOD_CTRL | AU_MOD_SHIFT))) set_only(-1);
            if (m & (AU_MOD_CTRL | AU_MOD_SHIFT)) band_base_ = selection();
            band_ = true;
            bx0_ = bx1_ = std::clamp(x, frame.x, frame.x + frame.w);
            by0_ = by1_ = std::clamp(y, frame.y, frame.y + frame.h);
            return;
        }
        const uint32_t m = mods_now();
        if (m & AU_MOD_CTRL) toggle_one(i);
        else if (m & AU_MOD_SHIFT) extend_to(i);
        else select(i);
    }
    void OnDragTo(float x, float y) override {
        if (resizing_col_ >= 0) {
            const int i = resizing_col_;
            const float lo = std::min(std::max(48.0f, r_->Column(i).min), resize_pair_);
            const float hi = std::max(lo, resize_pair_ - std::min(std::max(40.0f, r_->Column(i + 1).min), resize_pair_));
            const float left = std::clamp(resize_left0_ + x - resize_x_, lo, hi);
            const float prior = i > 0 ? resize_delta_[(size_t)i - 1] : 0.0f;
            resize_delta_[(size_t)i] = left - SolveColumns(r_, frame.w)[(size_t)i] + prior;
            colw_[(size_t)i] = left;
            colw_[(size_t)i + 1] = resize_pair_ - left;
            whole_ = true;
            dirty_ = true;
            return;
        }
        if (band_) {
            bx1_ = std::clamp(x, frame.x, frame.x + frame.w);
            by1_ = std::clamp(y, frame.y, frame.y + frame.h);
            const float left = std::min(bx0_, bx1_), right = std::max(bx0_, bx1_);
            const float top = std::min(by0_, by1_), bottom = std::max(by0_, by1_);
            multi_.clear();
            for (int row : band_base_) multi_.insert(row);
            if (right > left && bottom > top) {
                const int first = std::max(0, top_);
                const int last = std::min(r_->Count() - 1, first + visible());
                for (int row = first; row <= last; ++row) {
                    const float row_top = frame.y + head_h_ + 1 + (row - first) * row_h_ - scroll_sub_;
                    if (row_top < bottom && row_top + row_h_ > top)
                        multi_.insert(row);
                }
            }
            dirty_ = whole_ = true;
            if (on_multi_) on_multi_(selection());
            return;
        }
        if (!sb_.dragging) return;
        const int to = sb_.drag(y, r_->Count(), visible(), top_);
        if (to != top_) { top_ = to; scroll_sub_ = 0; whole_ = true; dirty_ = true; }
    }
    void SetClickY(float y) { click_y_ = y; }
    void SetActivateHandler(std::function<void(int)> f) { on_act_ = std::move(f); }
    void SetResizeHandler(std::function<void()> f) { on_resize_ = std::move(f); }
    void SetSortHandler(std::function<void()> f) { on_sort_ = std::move(f); }
    void SetDragPaths(std::function<std::vector<std::string>(int)> f) { drag_paths_ = std::move(f); }
    void SetDropHandler(std::function<bool(int, const DragData&)> f) { on_drop_ = std::move(f); }
    void SetDropOpenHandler(std::function<void(int)> f) { on_drop_open_ = std::move(f); }

    // The row under a y, or -1 for the header, past the last row, or outside. One place decides
    // it, because a press, a drag and a drop all have to agree about which row they mean.
    int row_at(float y) const {
        if (y < frame.y + head_h_ + 1) return -1;
        const int i = top_ + (int)((y - frame.y - head_h_ - 1 + scroll_sub_) / row_h_);
        return (i >= 0 && i < r_->Count()) ? i : -1;
    }

    bool OnDragStart(float x, float y, DragData* out) override {
        // The app says what a row IS -- the list only knows cells of text, and a path is the
        // app's business. No mapping means this list is not a drag source, which is the right
        // default: a list of search results should not hand out file URIs by accident.
        if (!drag_paths_ || sb_.hit(x, y)) return false;
        const int row = row_at(y);
        if (row < 0) return false;
        // Dragging a row that is part of a selection drags the WHOLE selection; dragging one
        // outside it drags just that row. Anything else loses files on the way to a folder.
        std::vector<int> rows;
        if (is_selected(row) && multi_.size() > 1) rows = selection();
        else rows.push_back(row);
        std::vector<std::string> p;
        for (int r : rows) {
            const std::vector<std::string> one = drag_paths_(r);
            p.insert(p.end(), one.begin(), one.end());
        }
        if (p.empty()) return false;
        *out = DragData::uri_list(p);
        out->has_directory_hint = true;
        out->first_is_directory = r_->Icon(rows.front()).kind == IconKind::Folder;
        return true;
    }

    bool CanAcceptDrop(const DragData& d) const override {
        return on_drop_ && d.mime == "text/uri-list";
    }

    void OnDropHover(float x, float y, bool inside) override {
        drop_x_ = x;
        drop_y_ = y;
        drop_edge_ = inside && y >= frame.y + head_h_ &&
                     (y < frame.y + head_h_ + 28 || y >= frame.y + frame.h - 28);
        const int r = inside ? row_at(y) : -1;
        const std::string identity = r >= 0 ? r_->Identity(r) : std::string();
        if (identity != drop_hover_identity_) {
            drop_hover_identity_ = identity;
            drop_hover_since_ = inside ? std::chrono::steady_clock::now()
                                       : std::chrono::steady_clock::time_point{};
            drop_opened_identity_.clear();
        }
        if (r == drop_row_ && inside == drop_active_) return;
        drop_row_ = r;
        drop_active_ = inside;
        whole_ = true;
        dirty_ = true;
    }

    bool OnDrop(float x, float y, const DragData& d) override {
        (void)x;
        // -1 means the list's own directory: dropping below the last row is dropping "in here",
        // which is what every file manager means by it.
        const int r = row_at(y);
        drop_row_ = -1;
        drop_active_ = false;
        whole_ = true;
        return on_drop_ ? on_drop_(r, d) : false;
    }

    int TickMs() const override {
        return drop_active_ && (drop_edge_ || (on_drop_open_ && !drop_hover_identity_.empty() &&
                                                 drop_hover_identity_ != drop_opened_identity_)) ? 16 : 0;
    }
    void OnTick() override {
        const float top = frame.y + head_h_ + 1;
        const float bottom = frame.y + frame.h;
        if (drop_y_ < top + 28) ScrollPixels(-6.0f);
        else if (drop_y_ >= bottom - 28) ScrollPixels(6.0f);
        const int row = row_at(drop_y_);
        const std::string identity = row >= 0 ? r_->Identity(row) : std::string();
        if (identity != drop_hover_identity_) {
            drop_hover_identity_ = identity;
            drop_hover_since_ = std::chrono::steady_clock::now();
            drop_opened_identity_.clear();
            drop_row_ = row;
            whole_ = true;
        }
        if (on_drop_open_ && !identity.empty() && identity != drop_opened_identity_ &&
            std::chrono::steady_clock::now() - drop_hover_since_ >= timing::kSpringOpenDelay) {
            drop_opened_identity_ = identity;
            on_drop_open_(row);
        }
    }

    int visible() const { return std::max(1, (int)((frame.h - head_h_) / row_h_)); }

    void ScrollBy(int rows) {
        SetScrollOffset(scroll_offset() + rows * row_h_);
    }
    void ScrollPixels(float amount) {
        SetScrollOffset(scroll_offset() + amount);
    }
    // Keep the selection on screen after a keyboard move, scrolling the least that will do it.
    void Reveal(int row) {
        if (row < top_) SetScrollOffset(row * row_h_);
        else if (row >= top_ + visible()) SetScrollOffset((row - visible() + 1) * row_h_);
    }

    bool OnWheel(float dy) override {
        ScrollPixels(-dy * 40.0f);
        return true;
    }

    bool CanFocus() const override { return true; }
    bool WantsTabNavigation() const override { return tab_items_; }
    void OnFocus(bool g) override { focused_ = g; whole_ = true; dirty_ = true; }

    // ---- inline rename ----

    void BeginRename(int row, bool confirm = false) {
        if (row < 0 || row >= r_->Count() || !on_ren_) return;
        rename_note_.clear();
        rename_needs_confirmation_ = confirm;
        std::string name = r_->Cell(row, 0).text;
        if (!name.empty() && name.back() == '/') name.pop_back();   // edit the name, not the mark
        edit_row_ = row;
        edit_text_ = State<std::string>(name);
        edit_text_.bind(win_);
        FieldOpts o;
        o.select_all_on_focus = true;      // typing replaces, which is what a rename usually is
        edit_field_ = make_field(
            edit_text_, [this](const std::string&) {
                if (!rename_note_.empty()) {
                    rename_note_.clear();
                    whole_ = true;
                    dirty_ = true;
                }
            },
            [this](const std::string& v) { CommitRename(v); },
            [this] { CancelRename(); }, o);
        Reveal(row);
        whole_ = true;
        dirty_ = true;
    }
    void CommitRename(const std::string& v) {
        if (edit_row_ < 0) return;
        if (v.empty()) { CancelRename(); return; }
        // A handler that refuses keeps the field open: discarding what someone typed because the
        // name collided is worse than making them change it.
        if (on_ren_ && !on_ren_(edit_row_, v)) return;
        edit_row_ = -1;
        edit_field_.reset();
        rename_note_.clear();
        rename_needs_confirmation_ = false;
        whole_ = true;
        dirty_ = true;
    }
    void CancelRename() {
        edit_row_ = -1;
        edit_field_.reset();
        rename_note_.clear();
        rename_needs_confirmation_ = false;
        whole_ = true;
        dirty_ = true;
    }
    bool renaming() const { return edit_row_ >= 0 && edit_field_ != nullptr; }
    bool RenameNeedsConfirmation() const { return renaming() && rename_needs_confirmation_; }
    void SetRenameHandler(std::function<bool(int, const std::string&)> f) { on_ren_ = std::move(f); }
    void SetRenameNote(const std::string& note) {
        rename_note_ = note;
        whole_ = true;
        dirty_ = true;
    }
    void SetSelectHandler(std::function<void(int)> f) { on_sel_ = std::move(f); }

    // Every path that moves the selection goes through here, so a listener cannot miss one.
    // ---- selection ----
    //
    // `sel_.get()` stays what it always was: the CURSOR, the row the keyboard is on and the one a
    // preview pane follows. The set is what is highlighted. They are usually the same single
    // row, and they come apart exactly when a file manager needs them to -- Ctrl-click adds a
    // row without moving the cursor's meaning, Shift-click sweeps a range from the anchor.
    //
    // Keeping the old int rather than replacing it with the set is deliberate: every existing
    // caller, every preview pane and every activate handler keeps working, and a widget that
    // never multi-selects pays nothing.
    void select(int row) {
        set_only(row);
        anchor_ = row;
    }

    // The cursor with nothing selected. The same state a Ctrl-click that DESELECTED a row
    // leaves behind, reachable by an app that has just navigated or just deleted something.
    void SetCursorOnly(int row) {
        if (row < 0 && renaming()) CancelRename();
        mark_all_dirty();
        multi_.clear();
        if (sel_.live()) sel_.set(row);
        anchor_ = row;
        dirty_ = true;
        if (on_sel_) on_sel_(row);
        if (on_multi_) on_multi_(selection());
    }

    void set_only(int row) {
        band_ = false;
        band_base_.clear();
        const bool same = sel_.get_or(-1) == row && multi_.size() == 1 && multi_.count(row);
        if (same) return;
        mark_all_dirty();
        multi_.clear();
        if (row >= 0) multi_.insert(row);
        if (sel_.live()) {
            const int before = sel_.get();
            sel_.set(row);
            rows_dirty_.push_back(before);
        }
        rows_dirty_.push_back(row);
        dirty_ = true;
        if (on_sel_) on_sel_(row);
        if (on_multi_) on_multi_(selection());
    }

    // Ctrl-click: add or remove one row, leaving the rest alone.
    void toggle_one(int row) {
        band_ = false;
        band_base_.clear();
        if (row < 0) return;
        if (multi_.count(row)) multi_.erase(row);
        else multi_.insert(row);
        // The cursor follows the row you touched even when you have just DESELECTED it, because
        // the next Shift-click has to sweep from somewhere and that somewhere is here.
        if (sel_.live()) sel_.set(row);
        anchor_ = row;
        rows_dirty_.push_back(row);
        dirty_ = true;
        if (on_sel_) on_sel_(row);
        if (on_multi_) on_multi_(selection());
    }

    // Shift-click: everything between the anchor and here, replacing what was selected.
    void extend_to(int row) {
        band_ = false;
        band_base_.clear();
        if (row < 0) return;
        if (anchor_ < 0) anchor_ = row;
        mark_all_dirty();
        multi_.clear();
        const int lo = std::min(anchor_, row), hi = std::max(anchor_, row);
        for (int i = lo; i <= hi && i < r_->Count(); i++)
            if (i >= 0) multi_.insert(i);
        if (sel_.live()) sel_.set(row);
        dirty_ = true;
        if (on_sel_) on_sel_(row);
        if (on_multi_) on_multi_(selection());
    }

    void select_all() {
        band_ = false;
        band_base_.clear();
        mark_all_dirty();
        multi_.clear();
        for (int i = 0; i < r_->Count(); i++) multi_.insert(i);
        dirty_ = true;
        if (on_multi_) on_multi_(selection());
    }

    std::vector<int> selection() const { return std::vector<int>(multi_.begin(), multi_.end()); }
    bool is_selected(int row) const { return multi_.count(row) != 0; }
    void SetMultiHandler(std::function<void(const std::vector<int>&)> f) { on_multi_ = std::move(f); }
    void SetSelectionRows(const std::vector<int>& rows, int cursor) {
        band_ = false;
        band_base_.clear();
        mark_all_dirty();
        multi_.clear();
        for (int row : rows) if (row >= 0 && row < r_->Count()) multi_.insert(row);
        if (cursor < 0 || cursor >= r_->Count()) cursor = -1;
        if (sel_.live()) sel_.set(cursor);
        anchor_ = cursor;
        dirty_ = true;
    }

private:
    void mark_all_dirty() {
        // A change that can touch any highlighted row cannot name them one by one cheaply, and
        // the rows that LOSE their highlight are as dirty as the ones that gain it.
        whole_ = true;
    }

public:
    void Attached(Window* w) override { win_ = w; }

    bool OnKey(const au_key& k) override {
        if (!k.pressed) return false;
        // While renaming, the field has the keyboard. Everything below is the list's bindings and
        // must not fire: typing a name should not also jump the selection via type-ahead.
        if (renaming()) return edit_field_->OnKey(k);
        if (!sel_.live()) return false;
        const int n = r_->Count();
        if (n == 0) return false;
        const int cur = sel_.get() < 0 ? -1 : sel_.get();
        if (k.raw_char == '\t') {
            if (!tab_items_) return false;
            const int direction = (k.mods & AU_MOD_SHIFT) ? -1 : 1;
            // Use Tab to walk the collection first. At its edge, let Window continue component
            // traversal from this focused pane; wrapping here would trap keyboard users in files.
            if ((direction > 0 && cur == n - 1) || (direction < 0 && cur == 0)) return false;
            const int next = cur < 0 ? (direction > 0 ? 0 : n - 1) : cur + direction;
            select(next);
            Reveal(next);
            ahead_.clear();
            dirty_ = true;
            return true;
        }
        // F2 by its evdev code, not by raw_char. raw_char carries what a key TYPES, and a
        // function key types nothing -- BeOS reports B_FUNCTION_KEY for all of them and
        // distinguishes by scancode, so a raw_char test for F2 is meaningless. KEY_F2 is 60.
        if (k.evdev == 60 && cur >= 0) { BeginRename(cur); return true; }
        // Enter activates the selection, the same thing a double-click means.
        if ((k.raw_char == 0x0a || k.raw_char == 0x0d) && cur >= 0) {
            if (on_act_) on_act_(cur);
            return true;
        }
        int next = cur;
        switch (k.raw_char) {
            case 0x1e: next = cur <= 0 ? 0 : cur - 1; break;                        // up
            case 0x1f: next = cur < 0 ? 0 : std::min(n - 1, cur + 1); break;        // down
            case 0x0b: next = std::max(0, cur - visible()); break;                  // page up
            case 0x0c: next = std::min(n - 1, (cur < 0 ? 0 : cur) + visible()); break;  // page down
            case 0x01: next = 0; break;                                             // home
            case 0x04: next = n - 1; break;                                         // end
            default: next = cur; break;
        }
        // Ctrl+A is the one shortcut a list owes a keyboard user, and it is checked before the
        // arrows because 'a' is also a type-ahead character.
        // raw_char, not utf8: utf8 carries the modifiers, so Ctrl+A types 0x01 and never
        // compares equal to 'a'. raw_char is the layout's level-0 symbol, which is the letter.
        if (!single_ && (k.mods & AU_MOD_CTRL) && (k.raw_char | 0x20) == 'a') {
            select_all();
            return true;
        }
        if (next != cur) {
            const int before_top = top_;
            // Shift+arrow sweeps from the anchor instead of moving a single selection, which is
            // how a keyboard user selects a run of files without touching the mouse.
            if (!single_ && (k.mods & AU_MOD_SHIFT)) extend_to(next);
            else select(next);
            Reveal(next);
            ahead_.clear();
            if (top_ != before_top) whole_ = true;        // it scrolled: every row moved
            dirty_ = true;
            return true;
        }
        // Type-ahead. It is never a dialog and never a search box: typing moves the selection,
        // which is Tracker's behaviour and the one the HIG position in the framework doc argues
        // for. A printable character extends the buffer; the buffer resets after a pause or on
        // any navigation key above.
        if (k.utf8[0] && (unsigned char)k.utf8[0] >= 0x20) {
            const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
            if (std::chrono::duration<double>(now - last_type_).count() > 1.0) ahead_.clear();
            last_type_ = now;
            ahead_ += k.utf8;
            for (int i = 0; i < n; i++) {
                const int row = (cur + 1 + i) % n;   // search forward from the selection, wrapping
                const CellValue v = r_->Cell(row, 0);
                if (v.text.size() >= ahead_.size() &&
                    strncasecmp(v.text.c_str(), ahead_.c_str(), ahead_.size()) == 0) {
                    const int before_top = top_;
                    select(row);
                    Reveal(row);
                    if (top_ != before_top) whole_ = true;
                    dirty_ = true;
                    return true;
                }
            }
            return true;    // no match: swallow it rather than letting it do something else
        }
        return false;
    }

    // The rows whose appearance changed, rather than the whole list. A selection moving one row
    // repaints two rows; a scroll or a focus change repaints the list, and says so by returning
    // false. Reported in layout units, clipped to the list's own frame.
    bool DamageHint(std::vector<Rect>* out) override {
        if (whole_) { whole_ = false; rows_dirty_.clear(); hinted_ = false; return false; }
        const bool said = hinted_;
        hinted_ = false;
        if (rows_dirty_.empty()) return said;   // nothing changed is not "repaint everything"
        // The rows that changed appearance: a selection moving one row, or a hover crossing from
        // one row to the next, is two rectangles of 24 units -- not the pane. Measured at 0.906
        // of the window before this existed, against 0.03 for a hover.
        for (int row : rows_dirty_) {
            if (row < top_ || row >= top_ + visible()) continue;
            const float ry = frame.y + head_h_ + 1 + (row - top_) * row_h_ - scroll_sub_;
            // The cursor row, and only the cursor row, is 3 px taller each way: its halo is
            // drawn OUTSIDE the row, and a hint that named only the row would leave the old
            // halo's top and bottom edges behind as two hairlines that never go away. A hovered
            // row has no halo, so paying for the overhang on every hovered row would be a
            // measurable waste -- it took the damage fraction of a hover from 0.078 to 0.097.
            const bool has_halo = sel_.live() && sel_.get() == row;
            const float pad = has_halo ? 3.0f : 0.0f;
            out->push_back(Rect{frame.x, std::max(frame.y, ry - pad), frame.w, row_h_ + pad * 2});
        }
        rows_dirty_.clear();
        // The type-ahead badge sits top-right of the list and changes with the buffer.
        if (!ahead_.empty())
            out->push_back(Rect{frame.x + frame.w * 0.5f, frame.y + head_h_,
                                frame.w * 0.5f, row_h_ + 12});
        // True even when every dirty row is off screen: the list KNOWS what changed, and
        // "nothing visible changed" is a smaller answer than "repaint the pane".
        return true;
    }

    // A right-click inside the selection keeps the group; outside it, the clicked row becomes the
    // sole target. Context actions can then safely apply to the visible selection.
    bool OnContext(float x, float y) override {
        const int row = top_ + (int)((y - frame.y - head_h_ - 1 + scroll_sub_) / row_h_);
        if (row < 0 || row >= r_->Count()) {
            // Worth tracing: a right-click below the last row is a legitimate miss, and it looks
            // identical to a broken handler from the outside. It cost a run to tell apart.
            if (getenv("AURORA_UI_TRACE"))
                fprintf(stderr, "ui: context row=%d of %d -- past the end, no menu\n", row,
                        r_->Count());
            return false;
        }
        ctx_row_ = row;
        if (multi_.count(row) == 0) select(row);
        if (on_ctx_) on_ctx_(row, x, y);
        return true;
    }
    void SetContextHandler(std::function<void(int, float, float)> f) { on_ctx_ = std::move(f); }
    int context_row() const { return ctx_row_; }

    bool take_dirty() { const bool d = dirty_; dirty_ = false; return d; }
    const std::string& ahead() const { return ahead_; }
    float row_height() const { return row_h_; }
    float header_height() const { return head_h_; }
    float scroll_offset() const { return top_ * row_h_ + scroll_sub_; }
    bool row_center(int row, float* x, float* y) const {
        if (!x || !y || row < 0 || row >= r_->Count() || row_h_ <= 0) return false;
        const float cy = frame.y + head_h_ + 1 + (row - top_) * row_h_ - scroll_sub_ + row_h_ * 0.5f;
        if (cy < frame.y + head_h_ || cy >= frame.y + frame.h) return false;
        *x = frame.x + frame.w * 0.5f;
        *y = cy;
        return true;
    }
    void SetPanelEffectEnabled(bool enabled) {
        if (panel_effect_ == enabled) return;
        panel_effect_ = enabled;
        dirty_ = whole_ = true;
        if (win_) win_->Invalidate(frame);
    }
    void SetScrollOffset(float offset) {
        if (row_h_ <= 0) return;
        const float max_offset = std::max(0.0f, r_->Count() * row_h_ - (frame.h - head_h_ - 1));
        const float next = std::clamp(offset, 0.0f, max_offset);
        const int top = (int)(next / row_h_);
        const float sub = next - top * row_h_;
        if (top_ == top && std::abs(scroll_sub_ - sub) < 0.01f) return;
        top_ = top;
        scroll_sub_ = sub;
        dirty_ = true;
        whole_ = true;
    }
    int rows_drawn() const { return rows_drawn_; }

private:
    Rows* r_;
    bool tab_items_ = false;
    Binding<int> sel_;
    int top_ = 0, rows_drawn_ = 0;
    float scroll_sub_ = 0;
    Scroller sb_;
    bool on_bar_ = false;
    std::set<int> multi_;
    bool band_ = false;
    std::vector<int> band_base_;
    float bx0_ = 0, by0_ = 0, bx1_ = 0, by1_ = 0;
    bool single_ = false;
    bool icons_ = false;
    bool panel_effect_ = false;
    int anchor_ = -1;
    std::function<void(const std::vector<int>&)> on_multi_;
    std::function<std::vector<std::string>(int)> drag_paths_;
    std::function<bool(int, const DragData&)> on_drop_;
    std::function<void(int)> on_drop_open_;
    int drop_row_ = -1;
    bool drop_active_ = false, header_press_ = false;
    float drop_x_ = 0, drop_y_ = 0;
    bool drop_edge_ = false;
    std::string drop_hover_identity_, drop_opened_identity_;
    std::chrono::steady_clock::time_point drop_hover_since_{};
    int resizing_col_ = -1;
    int resize_hover_ = -1;
    float resize_x_ = 0, resize_left0_ = 0, resize_pair_ = 0;
    std::vector<float> resize_delta_;
    float row_h_ = 18, head_h_ = 20, click_y_ = 0;
    std::vector<float> colw_;
    float solved_for_ = -1;
    int hover_row_ = -1;
    bool hinted_ = false;
    bool focused_ = false, dirty_ = false, whole_ = false;
    std::vector<int> rows_dirty_;
    std::function<void(int, float, float)> on_ctx_;
    std::function<void(int)> on_act_;
    std::function<void()> on_resize_;
    std::function<void()> on_sort_;
    std::function<bool(int, const std::string&)> on_ren_;
    std::string rename_note_;
    std::function<void(int)> on_sel_;
    int ctx_row_ = -1, clicks_ = 1, edit_row_ = -1;
    bool rename_needs_confirmation_ = false;
    State<std::string> edit_text_;
    Desc edit_field_;
    Window* win_ = nullptr;
    std::string ahead_;
    std::chrono::steady_clock::time_point last_type_{};
};

// ---- icons ------------------------------------------------------------------------------------
//
// A kind, a mark inside it and a badge over it, rasterised once per
// (kind, mark, badge, variant, size, scale) and blitted thereafter.
//
// Drawing the geometry per tile measured 62% of the frame: 8.418 ms with icons against 3.248 ms
// without, at about a hundred tiles. Round-rect fills compute per-pixel coverage for their
// corners, so a 36x40 icon is ~1,400 pixels of coverage maths and a grid is 140,000. Cached,
// each icon is rasterised once and every tile after that is a copy.
//
// SCALE is part of the key, and that is a fix rather than a flourish: the old key was
// (kind, w * 1000 + h) and the surface it cached was rasterised at whatever scale asked first.
// One window has one scale so nothing had gone wrong yet, but at the 1.45 a real display here
// asks for, the first 16-unit icon decided the device size of every 16-unit icon afterwards.
//
// A vector or a bitmap icon enters the same cache through the same key, because the bargain is
// the same one: decode once at the size in use, blit after that.

namespace {

au_color kind_color(IconKind k, bool light) {
    if (light) {
        switch (k) {
            case IconKind::Folder: return au_color{59, 130, 246, 255};
            case IconKind::Document: return au_color{14, 138, 201, 255};
            case IconKind::Code: return au_color{76, 154, 42, 255};
            case IconKind::Image: return au_color{139, 92, 246, 255};
            case IconKind::Audio: return au_color{232, 115, 30, 255};
            case IconKind::Video: return au_color{194, 67, 122, 255};
            case IconKind::Archive: return au_color{185, 122, 18, 255};
            case IconKind::Executable: return au_color{215, 55, 95, 255};
            default: return au_color{125, 133, 150, 255};
        }
    }
    switch (k) {
        case IconKind::Folder: return au_color{122, 162, 247, 255};      // #7AA2F7
        case IconKind::Document: return au_color{125, 207, 255, 255};    // #7DCFFF
        case IconKind::Code: return au_color{158, 206, 106, 255};        // #9ECE6A
        case IconKind::Image: return au_color{187, 154, 247, 255};       // #BB9AF7
        case IconKind::Audio: return au_color{255, 158, 100, 255};       // #FF9E64
        case IconKind::Video: return au_color{224, 114, 158, 255};       // #E0729E
        case IconKind::Archive: return au_color{224, 175, 104, 255};     // #E0AF68
        case IconKind::Executable: return au_color{247, 118, 142, 255};  // #F7768E
        default: return au_color{138, 146, 166, 255};                    // #8A92A6
    }
}

// ---- the vector reader (a subset of SVG; see IconSpec for exactly which) ----------------------

using VecShape = IconVectorShape;
using VecIcon = IconVectorData;

std::string attr(const std::string& tag, const char* name) {
    const std::string pat = std::string(name) + "=";
    size_t at = 0;
    while ((at = tag.find(pat, at)) != std::string::npos) {
        // Only an attribute boundary, so `fill=` does not match `fill-opacity=` or `xfill=`.
        const bool left = at == 0 || isspace((unsigned char)tag[at - 1]);
        if (left && at + pat.size() < tag.size()) {
            const char q = tag[at + pat.size()];
            if (q == '"' || q == '\'') {
                const size_t b = at + pat.size() + 1;
                const size_t e = tag.find(q, b);
                if (e == std::string::npos) return std::string();
                return tag.substr(b, e - b);
            }
        }
        at += pat.size();
    }
    return std::string();
}

bool parse_color(const std::string& v, au_color* out, bool* kind_hue) {
    *kind_hue = false;
    std::string t;
    for (char c : v)
        if (!isspace((unsigned char)c)) t += (char)tolower((unsigned char)c);
    if (t.empty()) return false;
    if (t == "currentcolor") { *kind_hue = true; return true; }
    if (t == "black") { *out = au_color{0, 0, 0, 255}; return true; }
    if (t == "white") { *out = au_color{255, 255, 255, 255}; return true; }
    if (t[0] != '#') return false;                       // url(#grad), rgb(), a name: refused
    const std::string h = t.substr(1);
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return -1;
    };
    for (char c : h)
        if (hex(c) < 0) return false;
    if (h.size() == 3) {
        *out = au_color{(uint8_t)(hex(h[0]) * 17), (uint8_t)(hex(h[1]) * 17),
                        (uint8_t)(hex(h[2]) * 17), 255};
        return true;
    }
    if (h.size() == 6) {
        *out = au_color{(uint8_t)(hex(h[0]) * 16 + hex(h[1])),
                        (uint8_t)(hex(h[2]) * 16 + hex(h[3])),
                        (uint8_t)(hex(h[4]) * 16 + hex(h[5])), 255};
        return true;
    }
    return false;
}

// Numbers as SVG writes them: separated by spaces, commas, or by a sign.
struct NumScan {
    const std::string& s;
    size_t i = 0;
    explicit NumScan(const std::string& t) : s(t) {}
    void skip() {
        while (i < s.size() && (isspace((unsigned char)s[i]) || s[i] == ',')) i++;
    }
    bool more() {
        skip();
        return i < s.size() && (isdigit((unsigned char)s[i]) || s[i] == '-' || s[i] == '+' ||
                                s[i] == '.');
    }
    bool next(float* out) {
        skip();
        if (i >= s.size()) return false;
        const char* b = s.c_str() + i;
        char* e = nullptr;
        const double v = strtod(b, &e);
        if (e == b) return false;
        i += (size_t)(e - b);
        *out = (float)v;
        return true;
    }
};

void flatten_cubic(std::vector<float>* p, float x0, float y0, float x1, float y1, float x2,
                   float y2, float x3, float y3) {
    // A fixed 12 segments. The icons here are 16 to 80 units across, where the error of 12
    // segments is well under a device pixel, and a subdivision loop would be code with a
    // tolerance nobody can state.
    const int N = 12;
    for (int k = 1; k <= N; k++) {
        const float t = (float)k / N, u = 1 - t;
        const float x = u * u * u * x0 + 3 * u * u * t * x1 + 3 * u * t * t * x2 + t * t * t * x3;
        const float y = u * u * u * y0 + 3 * u * u * t * y1 + 3 * u * t * t * y2 + t * t * t * y3;
        p->push_back(x);
        p->push_back(y);
    }
}

// One `d` attribute into loops. Returns false on anything outside the documented subset, which
// makes the whole FILE unreadable rather than drawing half a shape.
bool parse_path(const std::string& d, VecShape* sh) {
    NumScan n(d);
    float cx = 0, cy = 0, sx = 0, sy = 0;        // current point, subpath start
    float lcx = 0, lcy = 0;                      // last cubic control, for S
    float lqx = 0, lqy = 0;                      // last quadratic control, for T
    char prev = 0;
    std::vector<float> loop;
    auto close_loop = [&]() {
        if (loop.size() >= 6) {
            sh->counts.push_back((int)(loop.size() / 2));
            sh->xy.insert(sh->xy.end(), loop.begin(), loop.end());
        }
        loop.clear();
    };
    while (true) {
        n.skip();
        if (n.i >= d.size()) break;
        char c = d[n.i];
        if (isalpha((unsigned char)c)) {
            n.i++;
        } else if (prev) {
            c = prev == 'M' ? 'L' : (prev == 'm' ? 'l' : prev);    // an implicit repeat
        } else {
            return false;
        }
        const bool rel = islower((unsigned char)c) != 0;
        const char u = (char)toupper((unsigned char)c);
        float a[6];
        switch (u) {
            case 'M':
                if (!n.next(&a[0]) || !n.next(&a[1])) return false;
                close_loop();
                cx = rel ? cx + a[0] : a[0];
                cy = rel ? cy + a[1] : a[1];
                sx = cx; sy = cy;
                loop.push_back(cx); loop.push_back(cy);
                break;
            case 'L':
                if (!n.next(&a[0]) || !n.next(&a[1])) return false;
                cx = rel ? cx + a[0] : a[0];
                cy = rel ? cy + a[1] : a[1];
                loop.push_back(cx); loop.push_back(cy);
                break;
            case 'H':
                if (!n.next(&a[0])) return false;
                cx = rel ? cx + a[0] : a[0];
                loop.push_back(cx); loop.push_back(cy);
                break;
            case 'V':
                if (!n.next(&a[0])) return false;
                cy = rel ? cy + a[0] : a[0];
                loop.push_back(cx); loop.push_back(cy);
                break;
            case 'C': {
                for (int k = 0; k < 6; k++)
                    if (!n.next(&a[k])) return false;
                const float x1 = rel ? cx + a[0] : a[0], y1 = rel ? cy + a[1] : a[1];
                const float x2 = rel ? cx + a[2] : a[2], y2 = rel ? cy + a[3] : a[3];
                const float x3 = rel ? cx + a[4] : a[4], y3 = rel ? cy + a[5] : a[5];
                flatten_cubic(&loop, cx, cy, x1, y1, x2, y2, x3, y3);
                lcx = x2; lcy = y2;
                cx = x3; cy = y3;
                break;
            }
            case 'S': {
                for (int k = 0; k < 4; k++)
                    if (!n.next(&a[k])) return false;
                const bool had = prev == 'C' || prev == 'c' || prev == 'S' || prev == 's';
                const float x1 = had ? 2 * cx - lcx : cx, y1 = had ? 2 * cy - lcy : cy;
                const float x2 = rel ? cx + a[0] : a[0], y2 = rel ? cy + a[1] : a[1];
                const float x3 = rel ? cx + a[2] : a[2], y3 = rel ? cy + a[3] : a[3];
                flatten_cubic(&loop, cx, cy, x1, y1, x2, y2, x3, y3);
                lcx = x2; lcy = y2;
                cx = x3; cy = y3;
                break;
            }
            case 'Q': {
                for (int k = 0; k < 4; k++)
                    if (!n.next(&a[k])) return false;
                const float qx = rel ? cx + a[0] : a[0], qy = rel ? cy + a[1] : a[1];
                const float ex = rel ? cx + a[2] : a[2], ey = rel ? cy + a[3] : a[3];
                flatten_cubic(&loop, cx, cy, cx + 2.0f / 3 * (qx - cx), cy + 2.0f / 3 * (qy - cy),
                              ex + 2.0f / 3 * (qx - ex), ey + 2.0f / 3 * (qy - ey), ex, ey);
                lqx = qx; lqy = qy;
                cx = ex; cy = ey;
                break;
            }
            case 'T': {
                for (int k = 0; k < 2; k++)
                    if (!n.next(&a[k])) return false;
                const bool had = prev == 'Q' || prev == 'q' || prev == 'T' || prev == 't';
                const float qx = had ? 2 * cx - lqx : cx, qy = had ? 2 * cy - lqy : cy;
                const float ex = rel ? cx + a[0] : a[0], ey = rel ? cy + a[1] : a[1];
                flatten_cubic(&loop, cx, cy, cx + 2.0f / 3 * (qx - cx), cy + 2.0f / 3 * (qy - cy),
                              ex + 2.0f / 3 * (qx - ex), ey + 2.0f / 3 * (qy - ey), ex, ey);
                lqx = qx; lqy = qy;
                cx = ex; cy = ey;
                break;
            }
            case 'Z':
                close_loop();
                cx = sx; cy = sy;
                break;
            default:
                return false;          // A (arc) and anything else: refused, and said so
        }
        prev = c;
    }
    close_loop();
    return !sh->counts.empty();
}

void push_rect_loop(VecShape* sh, float x, float y, float w, float h) {
    const float p[8] = {x, y, x + w, y, x + w, y + h, x, y + h};
    sh->counts.push_back(4);
    sh->xy.insert(sh->xy.end(), p, p + 8);
}

void push_ellipse_loop(VecShape* sh, float cx, float cy, float rx, float ry) {
    const int N = 32;
    for (int k = 0; k < N; k++) {
        const float t = (float)(2 * M_PI * k / N);
        sh->xy.push_back(cx + rx * cosf(t));
        sh->xy.push_back(cy + ry * sinf(t));
    }
    sh->counts.push_back(N);
}

bool parse_points(const std::string& v, VecShape* sh) {
    NumScan n(v);
    std::vector<float> loop;
    float x = 0, y = 0;
    while (n.more()) {
        if (!n.next(&x) || !n.next(&y)) return false;
        loop.push_back(x);
        loop.push_back(y);
    }
    if (loop.size() < 6) return false;
    sh->counts.push_back((int)(loop.size() / 2));
    sh->xy.insert(sh->xy.end(), loop.begin(), loop.end());
    return true;
}

bool svg_parse(const std::string& text, VecIcon* out) {
    if (text.empty() || text.size() > (1u << 20)) return false;

    // The viewBox, which every coordinate is a fraction of. Without one there is no way to know
    // what the numbers mean, so width and height are tried and then it is refused.
    const size_t sv = text.find("<svg");
    if (sv == std::string::npos) return false;
    const size_t sve = text.find('>', sv);
    if (sve == std::string::npos) return false;
    const std::string head = text.substr(sv, sve - sv);
    const std::string vb = attr(head, "viewBox");
    if (!vb.empty()) {
        NumScan n(vb);
        float v[4];
        for (int k = 0; k < 4; k++)
            if (!n.next(&v[k])) return false;
        // A non-zero origin would need a translate, which is the transform case: refused.
        if (v[0] != 0 || v[1] != 0) return false;
        out->vw = v[2];
        out->vh = v[3];
    } else {
        out->vw = (float)atof(attr(head, "width").c_str());
        out->vh = (float)atof(attr(head, "height").c_str());
    }
    if (!(out->vw > 0) || !(out->vh > 0)) return false;

    au_color inherited{0, 0, 0, 255};
    bool inherited_hue = false, have_inherited = false;
    const std::string svg_fill = attr(head, "fill");
    if (!svg_fill.empty()) {
        if (!parse_color(svg_fill, &inherited, &inherited_hue)) {
            if (svg_fill != "none") return false;
        } else {
            have_inherited = true;
        }
    }

    size_t at = sve;
    while ((at = text.find('<', at)) != std::string::npos) {
        const size_t end = text.find('>', at);
        if (end == std::string::npos) break;
        std::string tag = text.substr(at, end - at + 1);
        at = end + 1;
        if (tag.size() < 2) continue;
        if (tag[1] == '!' || tag[1] == '?' || tag[1] == '/') continue;
        std::string name;
        for (size_t i = 1; i < tag.size() && (isalnum((unsigned char)tag[i]) || tag[i] == ':'); i++)
            name += (char)tolower((unsigned char)tag[i]);
        if (name == "svg") continue;
        if (!attr(tag, "transform").empty() || !attr(tag, "style").empty()) return false;
        const std::string stroke = attr(tag, "stroke");
        if (!stroke.empty() && stroke != "none") return false;
        if (name == "g" || name == "defs" || name == "title" || name == "desc" ||
            name == "metadata") {
            if (name == "g") {
                const std::string gf = attr(tag, "fill");
                if (!gf.empty() && gf != "none") {
                    if (!parse_color(gf, &inherited, &inherited_hue)) return false;
                    have_inherited = true;
                }
            }
            continue;
        }
        if (name != "path" && name != "rect" && name != "circle" && name != "ellipse" &&
            name != "polygon" && name != "polyline") return false;

        VecShape sh;
        const std::string fill = attr(tag, "fill");
        if (fill == "none") continue;
        if (!fill.empty()) {
            if (!parse_color(fill, &sh.color, &sh.use_kind_hue)) return false;
        } else if (have_inherited) {
            sh.color = inherited;
            sh.use_kind_hue = inherited_hue;
        } else {
            sh.use_kind_hue = true;
        }
        const std::string fo = attr(tag, "fill-opacity");
        if (!fo.empty()) {
            const double a = atof(fo.c_str());
            if (a < 0 || a > 1) return false;
            sh.color.a = (uint8_t)(a * 255 + 0.5);
        }

        if (name == "path") {
            if (!parse_path(attr(tag, "d"), &sh)) return false;
        } else if (name == "rect") {
            const float x = (float)atof(attr(tag, "x").c_str());
            const float y = (float)atof(attr(tag, "y").c_str());
            const float w = (float)atof(attr(tag, "width").c_str());
            const float h = (float)atof(attr(tag, "height").c_str());
            if (!(w > 0) || !(h > 0)) return false;
            push_rect_loop(&sh, x, y, w, h);
        } else if (name == "circle") {
            const float r = (float)atof(attr(tag, "r").c_str());
            if (!(r > 0)) return false;
            push_ellipse_loop(&sh, (float)atof(attr(tag, "cx").c_str()),
                              (float)atof(attr(tag, "cy").c_str()), r, r);
        } else if (name == "ellipse") {
            const float rx = (float)atof(attr(tag, "rx").c_str());
            const float ry = (float)atof(attr(tag, "ry").c_str());
            if (!(rx > 0) || !(ry > 0)) return false;
            push_ellipse_loop(&sh, (float)atof(attr(tag, "cx").c_str()),
                              (float)atof(attr(tag, "cy").c_str()), rx, ry);
        } else {
            if (!parse_points(attr(tag, "points"), &sh)) return false;
        }
        out->shapes.push_back(std::move(sh));
    }
    return !out->shapes.empty();
}

bool svg_read(const std::string& path, VecIcon* out) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    std::string text;
    char buf[4096];
    size_t got = 0;
    while ((got = fread(buf, 1, sizeof buf, f)) > 0) {
        text.append(buf, got);
        if (text.size() > 1u << 20) { fclose(f); return false; }   // an icon, not a document
    }
    fclose(f);
    return svg_parse(text, out);
}

// Draw a parsed vector into a box, scaling the viewBox to fit and keeping its aspect.
void draw_vector(au_surface* s, Rect r, const VecIcon& v, au_color hue) {
    const float k = std::min(r.w / v.vw, r.h / v.vh);
    const float ox = r.x + (r.w - v.vw * k) / 2, oy = r.y + (r.h - v.vh * k) / 2;
    std::vector<float> pts;
    for (const VecShape& sh : v.shapes) {
        pts.resize(sh.xy.size());
        for (size_t i = 0; i + 1 < sh.xy.size(); i += 2) {
            pts[i] = ox + sh.xy[i] * k;
            pts[i + 1] = oy + sh.xy[i + 1] * k;
        }
        au_color c = sh.use_kind_hue ? hue : sh.color;
        if (sh.use_kind_hue) c.a = sh.color.a;
        au_fill_polys(s, pts.data(), sh.counts.data(), (int)sh.counts.size(), c);
    }
}

// ---- the bitmap reader (PPM / PAM: no decoder, by design) --------------------------------------

struct Bitmap {
    std::vector<uint32_t> px;
    int w = 0, h = 0;
};

bool pnm_read(const std::string& path, Bitmap* out) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    // A tiny header scanner: P6 (RGB) or P5 (grey), comments allowed, maxval 255.
    auto tok = [&](std::string* t) {
        t->clear();
        int c;
        while ((c = fgetc(f)) != EOF) {
            if (c == '#') { while ((c = fgetc(f)) != EOF && c != '\n') {} continue; }
            if (isspace(c)) { if (!t->empty()) return true; continue; }
            *t += (char)c;
        }
        return !t->empty();
    };
    std::string magic, w, h, mx;
    if (!tok(&magic) || !tok(&w) || !tok(&h) || !tok(&mx)) { fclose(f); return false; }
    if (magic != "P6" && magic != "P5") { fclose(f); return false; }
    const int iw = atoi(w.c_str()), ih = atoi(h.c_str());
    if (iw <= 0 || ih <= 0 || iw > 4096 || ih > 4096 || atoi(mx.c_str()) != 255) {
        fclose(f);
        return false;
    }
    const int comps = magic == "P6" ? 3 : 1;
    std::vector<uint8_t> raw((size_t)iw * ih * comps);
    if (fread(raw.data(), 1, raw.size(), f) != raw.size()) { fclose(f); return false; }
    fclose(f);
    out->w = iw;
    out->h = ih;
    out->px.resize((size_t)iw * ih);
    for (size_t i = 0; i < out->px.size(); i++) {
        const uint8_t r = raw[i * comps];
        const uint8_t g = comps == 3 ? raw[i * comps + 1] : r;
        const uint8_t b = comps == 3 ? raw[i * comps + 2] : r;
        out->px[i] = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
    }
    return true;
}

// ---- the procedural family ---------------------------------------------------------------------

// Everything is a fraction of the box, so one routine draws 16, 24, 48 and 80. The radii are
// per size because a fraction of 16 rounds badly (docs/atlas-design.md section 4.3).
float icon_radius(float side) { return side <= 20 ? 2.0f : (side <= 56 ? 4.0f : 6.0f); }
float icon_stroke(float side) { return side <= 20 ? 1.5f : (side <= 56 ? 2.5f : 3.5f); }

void draw_mark(au_surface* s, Rect r, IconMark m, au_color c, float pen);

void draw_kind(au_surface* s, Rect r, IconKind k, IconMark mark, au_color c, au_color dim) {
    const float rad = icon_radius(r.w);
    const float pen = icon_stroke(r.w);
    const bool small = r.w <= 20;
    if (k == IconKind::Folder) {
        // tab, then body: drawn tab-first so the body's corner radius covers the seam
        au_fill_round_rect(s, au_rect{r.x, r.y + r.h * 0.12f, r.x + r.w * 0.45f, r.y + r.h * 0.35f},
                           rad, rad, dim);
        au_fill_round_rect(s, au_rect{r.x, r.y + r.h * 0.26f, r.x + r.w - 1, r.y + r.h - 1}, rad,
                           rad, c);
        // A special folder carries its mark on the body, which is what tells Documents from
        // Downloads without reading either name.
        if (mark != IconMark::None)
            draw_mark(s, Rect{r.x + r.w * 0.2f, r.y + r.h * 0.42f, r.w * 0.6f, r.h * 0.46f}, mark,
                      dim, pen);
        return;
    }
    if (k == IconKind::Executable) {
        // Not a page: a rounded square with a prompt in it.
        const float in = r.w * 0.08f;
        au_fill_round_rect(s, au_rect{r.x + in, r.y + in, r.x + r.w - 1 - in, r.y + r.h - 1 - in},
                           rad + 1, rad + 1, c);
        const float cx = r.x + r.w * 0.30f, cy = r.y + r.h * 0.50f, a = r.w * 0.10f;
        au_stroke_line(s, cx - a * 0.5f, cy - a, cx + a * 0.5f, cy, dim, pen);
        au_stroke_line(s, cx + a * 0.5f, cy, cx - a * 0.5f, cy + a, dim, pen);
        au_stroke_line(s, r.x + r.w * 0.54f, r.y + r.h * 0.68f, r.x + r.w * 0.78f,
                       r.y + r.h * 0.68f, dim, pen);
        return;
    }
    // The page, with its folded corner, for every file kind.
    const float px0 = r.x + r.w * 0.12f, px1 = r.x + r.w * 0.88f;
    const float fold = r.w * 0.34f;
    au_fill_round_rect(s, au_rect{px0, r.y, px1, r.y + r.h - 1}, rad, rad, c);
    for (int i = 0; i < (int)fold; i++) {
        const float y = r.y + 1 + i;
        au_stroke_line(s, px1 - fold + i, y, px1 - 1, y, dim, 1);
    }
    // The mark lives in the page's lower 55%.
    const Rect page{px0, r.y, px1 - px0, r.h};
    const float mx = page.x, mw = page.w;
    switch (k) {
        case IconKind::Document: {
            const float lens[3] = {0.56f, 0.56f, 0.36f};
            const float ys[3] = {0.60f, 0.72f, 0.84f};
            for (int i = 0; i < 3; i++) {
                const float y = r.y + r.h * ys[i];
                au_stroke_line(s, mx + mw * 0.24f, y, mx + mw * (0.24f + lens[i]), y, dim,
                               small ? 1.0f : pen * 0.7f);
            }
            break;
        }
        case IconKind::Code: {
            const float cy = r.y + r.h * 0.70f, a = mw * 0.11f;
            const float l = mx + mw * 0.34f, rr = mx + mw * 0.66f;
            au_stroke_line(s, l + a, cy - a, l - a, cy, dim, small ? 1.4f : pen);
            au_stroke_line(s, l - a, cy, l + a, cy + a, dim, small ? 1.4f : pen);
            au_stroke_line(s, rr - a, cy - a, rr + a, cy, dim, small ? 1.4f : pen);
            au_stroke_line(s, rr + a, cy, rr - a, cy + a, dim, small ? 1.4f : pen);
            break;
        }
        case IconKind::Image: {
            // The mountain always; the sun only where there is room for it to read as a sun.
            au_stroke_line(s, mx + mw * 0.24f, r.y + r.h * 0.86f, mx + mw * 0.48f,
                           r.y + r.h * 0.60f, dim, small ? 1.4f : pen);
            au_stroke_line(s, mx + mw * 0.48f, r.y + r.h * 0.60f, mx + mw * 0.72f,
                           r.y + r.h * 0.86f, dim, small ? 1.4f : pen);
            if (!small) {
                const float d = mw * 0.18f;
                au_fill_ellipse(s, au_rect{mx + mw * 0.62f - d / 2, r.y + r.h * 0.55f - d / 2,
                                           mx + mw * 0.62f + d / 2, r.y + r.h * 0.55f + d / 2},
                                dim);
            }
            break;
        }
        case IconKind::Audio: {
            const float xs[4] = {0.32f, 0.44f, 0.56f, 0.68f};
            const float hs[4] = {0.18f, 0.36f, 0.28f, 0.44f};
            const int n = small ? 3 : 4;
            for (int i = 0; i < n; i++) {
                const float x = mx + mw * xs[i], b = r.y + r.h * 0.84f;
                au_stroke_line(s, x, b, x, b - r.h * hs[i], dim, small ? 1.4f : pen);
            }
            break;
        }
        case IconKind::Video: {
            const float ax = mx + mw * 0.66f, ay = r.y + r.h * 0.70f;
            const float bx = mx + mw * 0.36f;
            au_stroke_line(s, bx, r.y + r.h * 0.56f, ax, ay, dim, small ? 1.6f : pen);
            if (!small) {
                au_stroke_line(s, ax, ay, bx, r.y + r.h * 0.84f, dim, pen);
                au_stroke_line(s, bx, r.y + r.h * 0.56f, bx, r.y + r.h * 0.84f, dim, pen);
            }
            break;
        }
        case IconKind::Archive: {
            // A dashed seam down the middle, which is what a zip looks like from the side.
            const float x = mx + mw * 0.5f;
            const float step = r.h * (small ? 0.14f : 0.14f);
            for (float y = r.y + r.h * 0.10f; y < r.y + r.h * 0.90f; y += step)
                au_stroke_line(s, x, y, x, std::min(y + r.h * 0.08f, r.y + r.h * 0.90f), dim,
                               small ? 1.4f : pen);
            break;
        }
        default:
            break;             // Generic: the page, no mark
    }
}

// The special-folder marks. Each is strokes inside the box it is handed, so the same routine
// serves 16 and 48 with only the pen changing.
void draw_mark(au_surface* s, Rect r, IconMark m, au_color c, float pen) {
    const float p = std::max(1.0f, pen * 0.7f);
    switch (m) {
        case IconMark::Home:
            au_stroke_line(s, r.x, r.y + r.h * 0.55f, r.x + r.w * 0.5f, r.y + r.h * 0.1f, c, p);
            au_stroke_line(s, r.x + r.w * 0.5f, r.y + r.h * 0.1f, r.x + r.w, r.y + r.h * 0.55f, c, p);
            au_stroke_line(s, r.x + r.w * 0.18f, r.y + r.h * 0.5f, r.x + r.w * 0.18f, r.y + r.h, c, p);
            au_stroke_line(s, r.x + r.w * 0.82f, r.y + r.h * 0.5f, r.x + r.w * 0.82f, r.y + r.h, c, p);
            au_stroke_line(s, r.x + r.w * 0.18f, r.y + r.h, r.x + r.w * 0.82f, r.y + r.h, c, p);
            break;
        case IconMark::Documents:
            for (int i = 0; i < 3; i++) {
                const float y = r.y + r.h * (0.25f + 0.25f * i);
                au_stroke_line(s, r.x + r.w * 0.15f, y, r.x + r.w * (i == 2 ? 0.6f : 0.85f), y, c, p);
            }
            break;
        case IconMark::Downloads:
            au_stroke_line(s, r.x + r.w * 0.5f, r.y + r.h * 0.1f, r.x + r.w * 0.5f, r.y + r.h * 0.6f, c, p);
            au_stroke_line(s, r.x + r.w * 0.28f, r.y + r.h * 0.38f, r.x + r.w * 0.5f, r.y + r.h * 0.6f, c, p);
            au_stroke_line(s, r.x + r.w * 0.72f, r.y + r.h * 0.38f, r.x + r.w * 0.5f, r.y + r.h * 0.6f, c, p);
            au_stroke_line(s, r.x + r.w * 0.2f, r.y + r.h * 0.85f, r.x + r.w * 0.8f, r.y + r.h * 0.85f, c, p);
            break;
        case IconMark::Pictures:
            au_stroke_line(s, r.x + r.w * 0.1f, r.y + r.h * 0.85f, r.x + r.w * 0.45f, r.y + r.h * 0.35f, c, p);
            au_stroke_line(s, r.x + r.w * 0.45f, r.y + r.h * 0.35f, r.x + r.w * 0.8f, r.y + r.h * 0.85f, c, p);
            break;
        case IconMark::Music:
            au_stroke_line(s, r.x + r.w * 0.35f, r.y + r.h * 0.9f, r.x + r.w * 0.35f, r.y + r.h * 0.35f, c, p);
            au_stroke_line(s, r.x + r.w * 0.65f, r.y + r.h * 0.9f, r.x + r.w * 0.65f, r.y + r.h * 0.15f, c, p);
            break;
        case IconMark::Videos:
            au_stroke_line(s, r.x + r.w * 0.3f, r.y + r.h * 0.2f, r.x + r.w * 0.8f, r.y + r.h * 0.5f, c, p);
            au_stroke_line(s, r.x + r.w * 0.8f, r.y + r.h * 0.5f, r.x + r.w * 0.3f, r.y + r.h * 0.8f, c, p);
            au_stroke_line(s, r.x + r.w * 0.3f, r.y + r.h * 0.2f, r.x + r.w * 0.3f, r.y + r.h * 0.8f, c, p);
            break;
        case IconMark::Trash:
            au_stroke_line(s, r.x + r.w * 0.2f, r.y + r.h * 0.2f, r.x + r.w * 0.8f, r.y + r.h * 0.2f, c, p);
            for (int i = 0; i < 3; i++) {
                const float x = r.x + r.w * (0.32f + 0.18f * i);
                au_stroke_line(s, x, r.y + r.h * 0.32f, x, r.y + r.h * 0.85f, c, p);
            }
            break;
        case IconMark::Desktop:
            au_stroke_line(s, r.x + r.w * 0.15f, r.y + r.h * 0.25f, r.x + r.w * 0.85f, r.y + r.h * 0.25f, c, p);
            au_stroke_line(s, r.x + r.w * 0.15f, r.y + r.h * 0.25f, r.x + r.w * 0.15f, r.y + r.h * 0.7f, c, p);
            au_stroke_line(s, r.x + r.w * 0.85f, r.y + r.h * 0.25f, r.x + r.w * 0.85f, r.y + r.h * 0.7f, c, p);
            au_stroke_line(s, r.x + r.w * 0.15f, r.y + r.h * 0.7f, r.x + r.w * 0.85f, r.y + r.h * 0.7f, c, p);
            au_stroke_line(s, r.x + r.w * 0.3f, r.y + r.h * 0.9f, r.x + r.w * 0.7f, r.y + r.h * 0.9f, c, p);
            break;
        default:
            break;
    }
}

// The badge: a plate of the pane colour at the bottom-left with an arrow on it. Part of the
// CACHED image, so a link costs no more per frame than anything else.
void draw_badge(au_surface* s, Rect r, IconBadge b, au_color plate, au_color ink) {
    if (b == IconBadge::None) return;
    const float side = std::max(7.0f, r.w * 0.44f);
    const float rad = side <= 8 ? 2.0f : (side <= 18 ? 4.0f : 6.0f);
    const au_rect box{r.x, r.y + r.h - side, r.x + side - 1, r.y + r.h - 1};
    au_fill_round_rect(s, box, rad, rad, plate);
    const float pen = side <= 8 ? 1.0f : 1.6f;
    // A curved arrow, drawn as a corner and a head: at 7 px there is no room for a curve.
    au_stroke_line(s, box.l + side * 0.25f, box.t + side * 0.72f, box.l + side * 0.25f,
                   box.t + side * 0.35f, ink, pen);
    au_stroke_line(s, box.l + side * 0.25f, box.t + side * 0.35f, box.l + side * 0.75f,
                   box.t + side * 0.35f, ink, pen);
    au_stroke_line(s, box.l + side * 0.55f, box.t + side * 0.15f, box.l + side * 0.78f,
                   box.t + side * 0.35f, ink, pen);
    au_stroke_line(s, box.l + side * 0.55f, box.t + side * 0.55f, box.l + side * 0.78f,
                   box.t + side * 0.35f, ink, pen);
}

// ---- the cache ---------------------------------------------------------------------------------

uint64_t hash64(const std::string& s) {
    uint64_t h = 1469598103934665603ull;
    for (char c : s) { h ^= (unsigned char)c; h *= 1099511628211ull; }
    return h;
}

struct IconKey {
    uint32_t a = 0;          // kind, mark, badge, variant, format, palette
    uint32_t pane = 0;       // link badge plate follows the active pane colour
    int w = 0, h = 0;
    int scale_q = 0;         // scale * 256: a 1.45 window must not be served a 1.0 rasterisation
    uint64_t src = 0;        // the vector/bitmap identity, 0 for procedural
    bool operator==(const IconKey& o) const {
        return a == o.a && pane == o.pane && w == o.w && h == o.h &&
               scale_q == o.scale_q && src == o.src;
    }
};

struct IconCache {
    struct Entry {
        au_surface* sf = nullptr;
        int w = 0, h = 0;
        size_t bytes = 0;
        uint64_t last_used = 0;
    };
    std::vector<std::pair<IconKey, Entry> > e;
    size_t rasterised = 0;        // what the cost rule is checked against
    size_t bytes_used = 0;
    uint64_t use_clock = 0;
    static constexpr size_t kMaxBytes = 16u * 1024u * 1024u;

    Entry get(const IconSpec& sp, int w, int h, double scale, bool on_accent,
              au_color pane, bool light, bool* cached) {
        if (cached) *cached = false;
        if (w <= 0 || h <= 0) return {};
        IconKey key;
        key.a = (uint32_t)sp.kind | ((uint32_t)sp.mark << 4) | ((uint32_t)sp.badge << 9) |
                ((uint32_t)(on_accent ? 1 : 0) << 12) | ((uint32_t)(sp.dimmed ? 1 : 0) << 13) |
                ((uint32_t)sp.format << 14) | ((uint32_t)(light ? 1 : 0) << 16);
        key.pane = (uint32_t(pane.r) << 24) | (uint32_t(pane.g) << 16) |
                   (uint32_t(pane.b) << 8) | uint32_t(pane.a);
        key.w = w;
        key.h = h;
        key.scale_q = (int)(scale * 256 + 0.5);
        if (sp.format == IconFormat::Vector) key.src = sp.id ? sp.id : hash64(sp.path);
        else if (sp.format == IconFormat::Bitmap) key.src = sp.id ? sp.id : hash64(sp.path);
        for (auto& it : e) {
            if (!(it.first == key)) continue;
            it.second.last_used = ++use_clock;
            if (cached) *cached = true;
            return it.second;
        }

        Entry fresh;
        fresh.sf = au_surface_new(w, h, scale);
        if (!fresh.sf) return {};
        au_clear(fresh.sf, au_color{0, 0, 0, 0});
        rasterise(fresh.sf, sp, w, h, on_accent, pane, light);
        fresh.w = au_surface_px_w(fresh.sf);
        fresh.h = au_surface_px_h(fresh.sf);
        fresh.bytes = static_cast<size_t>(fresh.w) * static_cast<size_t>(fresh.h) * 4u;
        rasterised++;
        // A pathological one-off size must not evict the useful cache and then
        // exceed its budget. Return it to draw_icon as a temporary surface.
        if (fresh.bytes > kMaxBytes) return fresh;
        while (!e.empty() && bytes_used > kMaxBytes - fresh.bytes) {
            const auto oldest = std::min_element(e.begin(), e.end(),
                [](const auto& a, const auto& b) {
                    return a.second.last_used < b.second.last_used;
                });
            bytes_used -= oldest->second.bytes;
            au_surface_free(oldest->second.sf);
            e.erase(oldest);
        }
        fresh.last_used = ++use_clock;
        e.push_back(std::make_pair(key, fresh));
        bytes_used += fresh.bytes;
        if (cached) *cached = true;
        return fresh;
    }

    void rasterise(au_surface* sf, const IconSpec& sp, int w, int h, bool on_accent,
                   au_color pane, bool light) {
        const Rect box{0, 0, (float)w, (float)h};
        // On a focused selection the fill is the accent, which is light. The row's text already
        // switches to a dark ink there; an icon that did not came out as a faint outline, and
        // the selected row was the one row whose type you could not read. Same hues, taken down
        // far enough to carry on a light fill.
        const au_color base = kind_color(sp.kind, light);
        const au_color c = on_accent
                               ? au_color{(uint8_t)(base.r * 2 / 5), (uint8_t)(base.g * 2 / 5),
                                          (uint8_t)(base.b * 2 / 5), 255}
                               : base;
        const au_color dim{(uint8_t)(c.r * 2 / 3), (uint8_t)(c.g * 2 / 3), (uint8_t)(c.b * 2 / 3),
                           255};
        bool drawn = false;
        if (sp.format == IconFormat::Vector) {
            VecIcon file_icon;
            const VecIcon* v = sp.vector_data.get();
            if (!v && svg_read(sp.path, &file_icon)) v = &file_icon;
            if (v) {
                draw_vector(sf, box, *v, c);
                drawn = true;
            }
        } else if (sp.format == IconFormat::Bitmap) {
            if (sp.argb && sp.argb_w > 0 && sp.argb_h > 0) {
                au_draw_image(sf, sp.argb, sp.argb_w, sp.argb_h,
                              au_rect{0, 0, (float)w - 1, (float)h - 1});
                drawn = true;
            } else {
                Bitmap bm;
                if (pnm_read(sp.path, &bm)) {
                    au_draw_image(sf, bm.px.data(), bm.w, bm.h,
                                  au_rect{0, 0, (float)w - 1, (float)h - 1});
                    drawn = true;
                }
            }
        }
        // A source that could not be read falls back to the kind's own glyph. A wrong icon is a
        // picture; a missing one is a hole, and a half-read one is a lie.
        if (!drawn) draw_kind(sf, box, sp.kind, sp.mark, c, dim);
        draw_badge(sf, box, sp.badge,
                   sp.badge == IconBadge::Broken
                       ? (light ? au_color{196, 59, 59, 255} : au_color{240, 138, 138, 255})
                       : pane,
                   sp.badge == IconBadge::Broken ? pane : c);
        // Hidden entries are drawn at 55% -- as a variant of the CACHED image and not as a
        // per-frame blend, which is the cost rule of section 4.5. Straight alpha over the pane
        // is exactly "mixed toward the pane colour".
        if (sp.dimmed) {
            uint32_t* px = au_surface_pixels_mut(sf);
            const int n = au_surface_px_w(sf) * au_surface_px_h(sf);
            for (int i = 0; i < n && px; i++) {
                const uint32_t p = px[i];
                const uint32_t a = ((p >> 24) & 0xFF) * 55 / 100;
                px[i] = (a << 24) | (p & 0x00FFFFFFu);
            }
        }
    }
};

IconCache& icons_cache() {
    static IconCache* c = new IconCache();
    return *c;
}

void draw_icon(au_surface* s, Rect r, const IconSpec& sp, double scale, bool on_accent,
               au_color pane, bool light) {
    bool cached = false;
    const IconCache::Entry en =
        icons_cache().get(sp, (int)r.w, (int)r.h, scale, on_accent, pane, light, &cached);
    if (!en.sf) return;
    au_draw_image(s, au_surface_pixels(en.sf), en.w, en.h,
                  au_rect{r.x, r.y, r.x + r.w - 1, r.y + r.h - 1});
    if (!cached) au_surface_free(en.sf);
}

}  // namespace

// ---- TextView ---------------------------------------------------------------------------------

class TextViewNode : public Node {
public:
    const char* Role() const override { return "text"; }
    TextViewNode(Binding<std::string> t, bool wrap) : t_(std::move(t)), wrap_(wrap) {
        t_.attach(this);
    }

    Size Measure(const Env& e, Constraints c) override {
        line_h_ = text_h(e) + 2;
        return Size{c.max_w >= 0 ? c.max_w : 300, c.max_h >= 0 ? c.max_h : 200};
    }

    void Draw(au_surface* s, const Env& e) override {
        au_fill_rect(s, frame.box(), au_color{22, 24, 32, 255});
        if (focused_) au_stroke_rect(s, frame.box(), e.accent, 1);
        rewrap(e);

        au_clip_set(s, frame.box());
        const int vis = std::max(1, (int)(frame.h / line_h_));
        const int first = std::min(top_, std::max(0, (int)lines_.size() - 1));
        const int last = std::min((int)lines_.size() - 1, first + vis);
        for (int i = first; i <= last; i++) {
            const float y = frame.y + 4 + (i - first) * line_h_ + line_h_ * 0.75f;
            au_text_draw(s, e.font, e.size, lines_[i].c_str(), -1, frame.x + e.unit * 0.75f, y,
                         e.fg);
        }
        // The same bar the list and the tree use, rather than the hint this drew before: a hint
        // tells you there is more, and a bar lets you go there.
        sb_.set(frame, (int)lines_.size(), vis, first);
        sb_.draw(s, e);
        au_clip_reset(s);
    }

    void OnPressAt(float x, float y, int clicks) override {
        (void)clicks;
        if (!sb_.hit(x, y)) return;
        top_ = sb_.press(y, (int)lines_.size(), visible(), top_);
    }
    void OnDragTo(float, float y) override {
        if (sb_.dragging) top_ = sb_.drag(y, (int)lines_.size(), visible(), top_);
    }
    void OnRelease(bool) override { sb_.dragging = false; }

    Node* HitTest(float x, float y) override { return frame.has(x, y) ? this : nullptr; }
    bool CanFocus() const override { return true; }
    void OnFocus(bool g) override { focused_ = g; }

    bool OnWheel(float dy) override {
        scroll(dy > 0 ? 3 : -3);
        return true;
    }
    bool OnKey(const au_key& k) override {
        if (!k.pressed) return false;
        const int vis = std::max(1, (int)(frame.h / line_h_));
        switch (k.raw_char) {
            case 0x1e: scroll(-1); return true;
            case 0x1f: scroll(1); return true;
            case 0x0b: scroll(-vis); return true;
            case 0x0c: scroll(vis); return true;
            case 0x01: top_ = 0; return true;
            case 0x04: top_ = std::max(0, (int)lines_.size() - vis); return true;
            default: return false;
        }
    }

    int line_count() const { return (int)lines_.size(); }

private:
    int visible() const { return std::max(1, (int)(frame.h / line_h_)); }

    void scroll(int by) {
        top_ = Scroller::clamp(top_ + by, (int)lines_.size(), visible());
    }

    // Split and wrap once per (text, width). A scroll must not re-measure the document, which is
    // what doing this in Draw unconditionally would cost: wrapping calls au_text_width per word.
    void rewrap(const Env& e) {
        const std::string& v = t_.get();
        if (v == cached_ && frame.w == cached_w_ && lines_valid_) return;
        cached_ = v;
        cached_w_ = frame.w;
        lines_valid_ = true;
        lines_.clear();
        top_ = 0;
        const float maxw = frame.w - e.unit * 2;
        size_t i = 0;
        while (i <= v.size()) {
            const size_t nl = v.find('\n', i);
            std::string line = v.substr(i, nl == std::string::npos ? std::string::npos : nl - i);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            // Tabs as four spaces: a tab drawn as a glyph is a box, and as zero width it hides
            // the indentation that is most of what makes a text preview readable.
            std::string flat;
            for (char c : line) {
                if (c == '\t') flat += "    ";
                else if ((unsigned char)c < 0x20) flat += ' ';   // other control bytes
                else flat += c;
            }
            if (!wrap_ || au_text_width(e.font, e.size, flat.c_str(), -1) <= maxw) {
                lines_.push_back(flat);
            } else {
                // Wrap at spaces when there is one, mid-word when there is not: a path or a long
                // token must still be readable rather than vanishing off the edge.
                size_t start = 0;
                while (start < flat.size()) {
                    size_t lo = 1, hi = flat.size() - start, best = 1;
                    while (lo <= hi) {
                        const size_t mid = (lo + hi) / 2;
                        if (au_text_width(e.font, e.size, flat.substr(start, mid).c_str(),
                                          (int)mid) <= maxw) {
                            best = mid;
                            lo = mid + 1;
                        } else {
                            if (mid == 0) break;
                            hi = mid - 1;
                        }
                    }
                    size_t take = best;
                    if (start + take < flat.size()) {
                        const size_t sp = flat.rfind(' ', start + take);
                        if (sp != std::string::npos && sp > start) take = sp - start + 1;
                    }
                    lines_.push_back(flat.substr(start, take));
                    start += take;
                    if (lines_.size() > 20000) break;   // a cap, so a pathological line cannot hang
                }
            }
            if (nl == std::string::npos) break;
            i = nl + 1;
        }
    }

    Binding<std::string> t_;
    bool wrap_;
    std::vector<std::string> lines_;
    std::string cached_;
    float cached_w_ = -1, line_h_ = 16;
    Scroller sb_;
    int top_ = 0;
    bool focused_ = false, lines_valid_ = false;
};

// ---- Breadcrumb -------------------------------------------------------------------------------

class CrumbNode : public Node {
public:
    const char* Role() const override { return "breadcrumb"; }
    CrumbNode(Binding<std::string> p, std::function<void(const std::string&)> pick,
              std::function<void()> edit)
        : p_(std::move(p)), pick_(std::move(pick)), edit_(std::move(edit)) {
        p_.attach(this);
    }

    Size Measure(const Env& e, Constraints c) override {
        env_ = e;
        return Size{c.max_w >= 0 ? c.max_w : 400, text_h(e) + e.unit * 1.5f};
    }

    void Draw(au_surface* s, const Env& e) override {
        env_ = e;
        segs_.clear();
        split();
        au_clip_set(s, frame.box());
        float x = frame.x + e.unit * 0.5f;
        const float base = frame.y + frame.h * 0.72f;
        for (size_t i = 0; i < segs_.size(); i++) {
            const Seg& g = segs_[i];
            const std::string label = visible_text_controls(g.label);
            const float w = au_text_width(e.font, e.size, label.c_str(), -1);
            const bool last = i + 1 == segs_.size();
            if ((int)i == hover_)
                au_fill_round_rect(s, au_rect{x - 3, frame.y + 3, x + w + 2, frame.y + frame.h - 4},
                                   5, 5, e.surface_hi);
            // The last segment is where you are: bold, and not a link to itself.
            au_text_draw(s, last ? e.bold : e.font, e.size, label.c_str(), -1, x, base,
                         last ? e.fg : e.dim);
            segs_[i].x0 = x;
            segs_[i].x1 = x + w;
            x += w + e.unit * 0.5f;
            if (!last) {
                au_text_draw(s, e.font, e.size, "\xe2\x80\xba", -1, x, base, e.dim);  // >
                x += au_text_width(e.font, e.size, "\xe2\x80\xba", -1) + e.unit * 0.5f;
            }
        }
        end_x_ = x;
        au_clip_reset(s);
    }

    Node* HitTest(float x, float y) override { return frame.has(x, y) ? this : nullptr; }

    void OnPressAt(float x, float y, int clicks) override {
        (void)y;
        (void)clicks;
        const int i = seg_at(x);
        if (i < 0) {
            // Past the last segment: that empty strip is the affordance for editing the path.
            if (edit_) edit_();
            return;
        }
        if (i + 1 == (int)segs_.size()) return;      // already here
        if (pick_) pick_(segs_[i].path);
    }

    void OnEnter() override {}
    void OnLeave() override { hover_ = -1; }

    bool DamageHint(std::vector<Rect>* out) override {
        (void)out;
        return false;                                 // the whole strip; it is one line tall
    }

private:
    struct Seg {
        std::string label, path;
        float x0 = 0, x1 = 0;
    };

    void split() {
        const std::string& p = p_.get();
        segs_.push_back(Seg{"/", "/"});
        size_t i = 0;
        std::string acc = "";
        while (i < p.size()) {
            while (i < p.size() && p[i] == '/') i++;
            const size_t j = p.find('/', i);
            const std::string part = p.substr(i, j == std::string::npos ? std::string::npos : j - i);
            if (!part.empty()) {
                acc += "/" + part;
                segs_.push_back(Seg{part, acc});
            }
            if (j == std::string::npos) break;
            i = j;
        }
    }
    int seg_at(float x) const {
        for (size_t i = 0; i < segs_.size(); i++)
            if (x >= segs_[i].x0 - 3 && x <= segs_[i].x1 + 2) return (int)i;
        return -1;
    }

    Binding<std::string> p_;
    std::function<void(const std::string&)> pick_;
    std::function<void()> edit_;
    std::vector<Seg> segs_;
    Env env_;
    float end_x_ = 0;
    int hover_ = -1;
};

// ---- IconView ---------------------------------------------------------------------------------

class IconsNode : public Node {
public:
    const char* Role() const override { return "list"; }
    IconsNode(Rows* r, Binding<int> sel, bool tab_items)
        : r_(r), tab_items_(tab_items), sel_(std::move(sel)) { sel_.attach(this); }

    Size Measure(const Env& e, Constraints c) override {
        env_ = e;
        // Compact everyday tiles: enough room for a 40 px glyph and a readable label without
        // wasting a third of the pane on empty space. The pitch is a grid decision, not font-derived.
        tile_w_ = 96;
        tile_h_ = 92;
        return Size{c.max_w >= 0 ? c.max_w : 400, c.max_h >= 0 ? c.max_h : 300};
    }

    int cols() const { return std::max(1, (int)(frame.w / tile_w_)); }
    int visible_rows() const { return std::max(1, (int)(frame.h / tile_h_)); }

    void Draw(au_surface* s, const Env& e) override {
        env_ = e;
        au_color content = e.content;
        if (panel_effect_) content.a = 216;
        au_fill_rect(s, frame.box(), content);

        const int n = r_->Count();
        const Transition cascade_policy = e.motion.resolve(
            Transition{Motion::Reveal, 180, Curve::EaseOut}, MotionCategory::Interaction);
        if (cascade_policy.motion == Motion::None) cascade_active_ = false;
        if (n != observed_count_) {
            observed_count_ = n;
            cascade_active_ = cascade_policy.motion != Motion::None && n > 0;
            cascade_start_ = std::chrono::steady_clock::now();
        }
        const int c = cols();
        const int first = top_row_ * c;
        const int draw_rows = std::max(1, (int)std::ceil((frame.h + scroll_sub_) / tile_h_));
        const int last = std::min(n - 1, first + draw_rows * c - 1);
        if (n > 0) r_->Want(std::max(0, first - c), std::min(n - 1, last + c * 2));

        au_clip_set(s, frame.box());
        for (int i = first; i <= last; i++) {
            const int col = (i - first) % c;
            const int row = (i - first) / c;
            Rect t{frame.x + col * tile_w_, frame.y + row * tile_h_ - scroll_sub_, tile_w_, tile_h_};
            if (t.y > frame.y + frame.h) break;
            // Stagger the first visible rows, with a fixed cap so a large directory does not
            // leave later tiles waiting behind the animation.
            if (cascade_active_ && row < std::min(4, visible_rows())) {
                const float delay = row * 28.0f;
                const float elapsed = std::chrono::duration<float, std::milli>(
                    std::chrono::steady_clock::now() - cascade_start_).count() - delay;
                const float progress = std::clamp(elapsed / 180.0f, 0.0f, 1.0f);
                const float eased = 1.0f - std::pow(1.0f - progress, 3.0f);
                t.y += (1.0f - eased) * 7.0f;
                if (progress < 1.0f) cascade_running_ = true;
            }
            const bool is_sel = is_selected(i);
            const bool cursor = sel_.get_or(-1) == i;
            // Inset 3, radius 8 (3.3). The same three states as a row, drawn as three different
            // pictures: the fill says selected, WHICH fill says whether this pane has the
            // keyboard, and a ring with no fill says the cursor is here and nothing is chosen.
            const au_rect in{t.x + 3, t.y + 3, t.x + t.w - 4, t.y + t.h - 4};
            const ControlSkin skin = ResolveSkin(
                e, row_state(is_sel, focused_, i == hover_ && !(cursor && focused_ && halo())));
            if (skin.fill.a) au_fill_round_rect(s, in, 8, 8, skin.fill);

            const CellValue v = r_->Cell(i, 0);
            std::string name = v.text;
            const bool dir = !name.empty() && name.back() == '/';
            if (dir) name.pop_back();
            name = visible_text_controls(name);
            // Attribution knobs. Two wrong guesses cost two runs each; measuring which half of
            // the tile is expensive costs one run.
            static const bool no_icons = getenv("AURORA_UI_NO_ICONS") != nullptr;
            static const bool no_labels = getenv("AURORA_UI_NO_LABELS") != nullptr;
            // The halo, when the keyboard is what put the cursor here, and always for a tile
            // that is the cursor without being selected -- there is nothing else marking it.
            if (focused_ && cursor && (halo() || !is_sel))
                draw_halo(s, in, 8, skin.ring, e.content);
            if (!no_icons)
                draw_icon(s, Rect{t.x + t.w / 2 - 20, t.y + 8, 40, 40}, r_->Icon(i),
                          au_surface_scale(s), is_sel && focused_, e.content, e.light_scheme);
            if (no_labels) continue;

            // One line, middle-elided: a tile is narrower than most names, and truncating the
            // tail hides the extension, which is the part that tells you what the thing is.
            const std::string shown = elide_middle(e.font, e.size, name, t.w - 12);
            const float tw = au_text_width(e.font, e.size, shown.c_str(), -1);
            au_text_draw(s, e.font, e.size, shown.c_str(), -1, t.x + (t.w - tw) / 2,
                         t.y + t.h - 16, is_sel && focused_ ? skin.ink : e.fg);
        }
        if (band_) {
            const au_rect b{std::min(bx0_, bx1_), std::min(by0_, by1_),
                            std::max(bx0_, bx1_), std::max(by0_, by1_)};
            // A softly filled glass tint makes the live selection area easy to track
            // across busy icon art; the brighter rim keeps its bounds crisp.
            au_fill_round_rect(s, b, 5, 5, band_tint(e.content, e.accent, 0.16f));
            au_stroke_round_rect(s, b, 5, 5, e.accent, 1.25f);
        }
        // A unit here is a tile ROW, not an item: the thumb has to measure what a scroll moves.
        sb_.set(frame, grid_rows(), visible_rows(), top_row_);
        sb_.draw(s, e);
        au_clip_reset(s);
        if (!cascade_running_) cascade_active_ = false;
    }

    int TickMs() const override { return cascade_active_ ? 16 : 0; }
    void OnTick() override { cascade_running_ = false; }

    // The tile under the pointer, and the two tiles the window has to repaint when it changes.
    bool OnHoverAt(float x, float y) override {
        const int was = hover_;
        hover_ = index_at(x, y);
        if (hover_ == was) return false;
        hinted_ = true;
        hint_.clear();
        if (was >= 0) hint_.push_back(was);
        if (hover_ >= 0) hint_.push_back(hover_);
        return true;
    }
    void OnLeave() override {
        hinted_ = true;
        if (hover_ < 0) return;
        hint_.clear();
        hint_.push_back(hover_);
        hover_ = -1;
    }
    bool DamageHint(std::vector<Rect>* out) override {
        const bool said = hinted_;
        hinted_ = false;
        if (hint_.empty()) return said;   // see ListNode::OnLeave
        const int c = cols();
        for (int i : hint_) {
            const int row = i / c - top_row_, col = i % c;
            if (row < 0) continue;
            out->push_back(Rect{frame.x + col * tile_w_, frame.y + row * tile_h_ - scroll_sub_, tile_w_,
                                tile_h_});
        }
        hint_.clear();
        return !out->empty();
    }

    int grid_rows() const { return (r_->Count() + cols() - 1) / std::max(1, cols()); }
    float scroll_offset() const { return top_row_ * tile_h_ + scroll_sub_; }
    bool row_center(int index, float* x, float* y) const {
        if (!x || !y || index < 0 || index >= r_->Count() || tile_w_ <= 0 || tile_h_ <= 0) return false;
        const int count = cols();
        const int row = index / count;
        const int col = index % count;
        const float cx = frame.x + col * tile_w_ + tile_w_ * 0.5f;
        const float cy = frame.y + (row - top_row_) * tile_h_ - scroll_sub_ + tile_h_ * 0.5f;
        if (!frame.has(cx, cy)) return false;
        *x = cx;
        *y = cy;
        return true;
    }
    void SetScrollOffset(float offset) {
        const float max_offset = std::max(0.0f, grid_rows() * tile_h_ - frame.h);
        const float next = std::clamp(offset, 0.0f, max_offset);
        const int row = (int)(next / tile_h_);
        const float sub = next - row * tile_h_;
        if (top_row_ == row && std::abs(scroll_sub_ - sub) < 0.01f) return;
        top_row_ = row;
        scroll_sub_ = sub;
        hinted_ = true;
    }
    void Reveal(int index) {
        if (index < 0 || index >= r_->Count()) return;
        const int row = index / cols();
        if (row < top_row_) SetScrollOffset(row * tile_h_);
        else if (row >= top_row_ + visible_rows())
            SetScrollOffset((row - visible_rows() + 1) * tile_h_);
    }

    Node* HitTest(float x, float y) override { return frame.has(x, y) ? this : nullptr; }
    bool CanFocus() const override { return true; }
    bool WantsTabNavigation() const override { return tab_items_; }
    void OnFocus(bool g) override { focused_ = g; }

    int index_at(float x, float y) const {
        const int c = cols();
        const int col = (int)((x - frame.x) / tile_w_);
        const int row = (int)((y - frame.y + scroll_sub_) / tile_h_);
        if (col < 0 || col >= c || row < 0) return -1;
        const int i = (top_row_ + row) * c + col;
        return (i >= 0 && i < r_->Count()) ? i : -1;
    }

    void OnPressAt(float x, float y, int clicks) override {
        if (sb_.hit(x, y)) {
            top_row_ = sb_.press(y, grid_rows(), visible_rows(), top_row_);
            scroll_sub_ = 0;
            return;
        }
        const int i = index_at(x, y);
        const uint32_t m = mods_now();
        if (i < 0) {
            // Empty space clears, unless a modifier is held: that is someone mid-selection.
            // It also ARMS a rubber band, which is the gesture people reach for in a grid
            // before they reach for Ctrl-click.
            if (!(m & (AU_MOD_CTRL | AU_MOD_SHIFT))) set_only(-1);
            band_ = true;
            band_base_ = (m & (AU_MOD_CTRL | AU_MOD_SHIFT)) ? selection() : std::vector<int>();
            bx0_ = bx1_ = x;
            by0_ = by1_ = y;
            return;
        }
        if (m & AU_MOD_CTRL) {
            toggle_one(i);
            return;
        }
        if (m & AU_MOD_SHIFT) {
            extend_to(i);
            return;
        }
        select(i);
        if (clicks >= 2 && on_act_) on_act_(i);
    }
    bool OnContext(float x, float y) override {
        const int i = index_at(x, y);
        if (i < 0) return false;
        // Match the file-manager convention used by GalleryNode: a context click inside the
        // current selection keeps the multi-selection, while a click outside it targets only
        // that item. Atlas's context callback is row-scoped, so leaving an unrelated selection
        // active here makes keyboard state and destructive actions disagree with the pointer.
        if (multi_.count(i) == 0) select(i);
        if (on_ctx_) on_ctx_(i, x, y);
        return true;
    }
    bool OnWheel(float dy) override {
        SetScrollOffset(scroll_offset() - dy * 52.0f);
        return true;
    }

    void OnDragTo(float x, float y) override {
        if (sb_.dragging) {
            top_row_ = sb_.drag(y, grid_rows(), visible_rows(), top_row_);
            scroll_sub_ = 0;
            return;
        }
        if (!band_) return;
        bx1_ = x;
        by1_ = y;
        // Rebuilt from the BASE each time rather than accumulated, so shrinking the band
        // deselects again. A band that only ever added would make an overshoot unfixable
        // without starting over.
        multi_.clear();
        for (int k : band_base_) multi_.insert(k);
        const float lo_x = std::min(bx0_, bx1_), hi_x = std::max(bx0_, bx1_);
        const float lo_y = std::min(by0_, by1_), hi_y = std::max(by0_, by1_);
        const int c = cols();
        const int n = r_->Count();
        for (int k = 0; k < n; k++) {
            const int row = k / c - top_row_, col = k % c;
            if (row < 0) continue;
            const float tx = frame.x + col * tile_w_, ty = frame.y + row * tile_h_ - scroll_sub_;
            // Touched, not enclosed: a band has to select what it grazes, or picking up a row
            // of icons means carefully boxing every one.
            if (tx < hi_x && tx + tile_w_ > lo_x && ty < hi_y && ty + tile_h_ > lo_y) {
                multi_.insert(k);
            }
        }
        if (on_multi_) on_multi_(selection());
    }

    void OnRelease(bool) override {
        sb_.dragging = false;
        band_ = false;
    }

    bool band_active() const { return band_; }
    bool OnKey(const au_key& k) override {
        if (!k.pressed || !sel_.live()) return false;
        const int n = r_->Count();
        if (n == 0) return false;
        if (k.raw_char == '\t') {
            if (!tab_items_) return false;
            const int direction = (k.mods & AU_MOD_SHIFT) ? -1 : 1;
            const int cur = sel_.get() < 0 ? -1 : sel_.get();
            if ((direction > 0 && cur == n - 1) || (direction < 0 && cur == 0)) return false;
            const int next = cur < 0 ? (direction > 0 ? 0 : n - 1) : cur + direction;
            select(next);
            const int row = next / cols();
            if (row < top_row_) { top_row_ = row; scroll_sub_ = 0; }
            else if (row >= top_row_ + visible_rows()) {
                top_row_ = row - visible_rows() + 1;
                scroll_sub_ = 0;
            }
            hinted_ = true;
            return true;
        }
        // Before the switch: the switch's default returns, so anything checked after it is
        // never reached. Ctrl+A is a letter, and a letter is exactly what that default catches.
        // raw_char, not utf8: utf8 carries the modifiers, so Ctrl+A types 0x01 and never
        // compares equal to 'a'. raw_char is the layout's level-0 symbol, which is the letter.
        if ((k.mods & AU_MOD_CTRL) && (k.raw_char | 0x20) == 'a') {
            select_all();
            return true;
        }
        const int c = cols();
        const int cur = sel_.get() < 0 ? -1 : sel_.get();
        int next = cur;
        switch (k.raw_char) {
            case 0x1c: next = std::max(0, cur - 1); break;          // left
            case 0x1d: next = std::min(n - 1, cur + 1); break;      // right
            case 0x1e: next = cur < c ? cur : cur - c; break;       // up
            case 0x1f: next = std::min(n - 1, cur < 0 ? 0 : cur + c); break;  // down
            case 0x01: next = 0; break;
            case 0x04: next = n - 1; break;
            case 0x0a:
            case 0x0d:
                if (cur >= 0 && on_act_) { on_act_(cur); return true; }
                return false;
            default: return false;
        }
        if (next == cur) return true;
        if (k.mods & AU_MOD_SHIFT) extend_to(next);
        else select(next);
        // Keep it on screen, scrolling by whole tile rows.
        const int r = next / c;
        if (r < top_row_) { top_row_ = r; scroll_sub_ = 0; }
        else if (r >= top_row_ + visible_rows()) { top_row_ = r - visible_rows() + 1; scroll_sub_ = 0; }
        return true;
    }

    void SetActivateHandler(std::function<void(int)> f) { on_act_ = std::move(f); }
    void SetContextHandler(std::function<void(int, float, float)> f) { on_ctx_ = std::move(f); }
    void SetSelectHandler(std::function<void(int)> f) { on_sel_ = std::move(f); }
    void SetMultiHandler(std::function<void(const std::vector<int>&)> f) { on_multi_ = std::move(f); }
    void SetPanelEffectEnabled(bool enabled) {
        if (panel_effect_ == enabled) return;
        panel_effect_ = enabled;
        if (win_) win_->Invalidate(frame);
    }
    void SetDragPaths(std::function<std::vector<std::string>(int)> f) { drag_paths_ = std::move(f); }

    // The same model the list uses, for the same reason: a grid you cannot rubber-band or
    // Ctrl-click is a grid you have to leave to do anything with more than one file. `sel_.get()`
    // stays the cursor; the set is what is highlighted.
    bool is_selected(int i) const { return multi_.count(i) != 0; }
    std::vector<int> selection() const { return std::vector<int>(multi_.begin(), multi_.end()); }

    void SetSelectionRows(const std::vector<int>& rows, int cursor) {
        multi_.clear();
        for (int row : rows) if (row >= 0 && row < r_->Count()) multi_.insert(row);
        if (cursor < 0 || cursor >= r_->Count()) cursor = -1;
        if (sel_.live()) sel_.set(cursor);
        anchor_ = cursor;
        hinted_ = true;
        hint_.clear();
    }

    void select(int i) {
        set_only(i);
        anchor_ = i;
    }

    void set_only(int i) {
        if (sel_.get_or(-1) == i && multi_.size() == 1 && multi_.count(i)) return;
        multi_.clear();
        if (i >= 0) multi_.insert(i);
        if (sel_.live()) sel_.set(i);
        if (on_sel_) on_sel_(i);
        if (on_multi_) on_multi_(selection());
    }

    void toggle_one(int i) {
        if (i < 0) return;
        if (multi_.count(i)) multi_.erase(i);
        else multi_.insert(i);
        if (sel_.live()) sel_.set(i);
        anchor_ = i;
        if (on_sel_) on_sel_(i);
        if (on_multi_) on_multi_(selection());
    }

    void extend_to(int i) {
        if (i < 0) return;
        if (anchor_ < 0) anchor_ = i;
        multi_.clear();
        // A grid's range is by INDEX, not by rectangle: Shift-clicking the tile below picks up
        // the whole row between, which is what a reading order means and what every icon view
        // does. A rectangular block would be a different gesture (a rubber band).
        for (int k = std::min(anchor_, i); k <= std::max(anchor_, i) && k < r_->Count(); k++)
            if (k >= 0) multi_.insert(k);
        if (sel_.live()) sel_.set(i);
        if (on_sel_) on_sel_(i);
        if (on_multi_) on_multi_(selection());
    }

    void select_all() {
        multi_.clear();
        for (int k = 0; k < r_->Count(); k++) multi_.insert(k);
        if (on_multi_) on_multi_(selection());
    }

    uint32_t mods_now() const { return win_ ? win_->mods() : 0u; }
    bool halo() const { return !win_ || win_->keyboard_driven(); }
    void Attached(Window* w) override { win_ = w; }

    bool OnDragStart(float x, float y, DragData* out) override {
        if (!drag_paths_) return false;
        const int i = index_at(x, y);
        if (i < 0) return false;
        std::vector<int> rows;
        if (is_selected(i) && multi_.size() > 1) rows = selection();
        else rows.push_back(i);
        std::vector<std::string> p;
        for (int r : rows) {
            const std::vector<std::string> one = drag_paths_(r);
            p.insert(p.end(), one.begin(), one.end());
        }
        if (p.empty()) return false;
        *out = DragData::uri_list(p);
        out->has_directory_hint = true;
        out->first_is_directory = r_->Icon(rows.front()).kind == IconKind::Folder;
        return true;
    }

private:
    Rows* r_;
    bool tab_items_ = false;
    Binding<int> sel_;
    Env env_;
    std::function<void(int)> on_sel_;
    Scroller sb_;
    std::set<int> multi_;
    std::vector<int> band_base_;        // what was selected when the band started
    float bx0_ = 0, by0_ = 0, bx1_ = 0, by1_ = 0;
    bool band_ = false;
    Window* win_ = nullptr;
    int anchor_ = -1;
    std::function<void(const std::vector<int>&)> on_multi_;
    std::function<std::vector<std::string>(int)> drag_paths_;
    float tile_w_ = 112, tile_h_ = 104;
    int top_row_ = 0;
    float scroll_sub_ = 0;
    bool focused_ = false;
    bool panel_effect_ = false;
    int observed_count_ = -1;
    bool cascade_active_ = false, cascade_running_ = false;
    std::chrono::steady_clock::time_point cascade_start_{};
    int hover_ = -1;
    bool hinted_ = false;
    std::vector<int> hint_;        // the tiles whose appearance changed, for DamageHint
    std::function<void(int)> on_act_;
    std::function<void(int, float, float)> on_ctx_;
};

// ---- GalleryView -------------------------------------------------------------------------------

class GalleryNode final : public Node {
public:
    GalleryNode(Rows* rows, Binding<int> selected, bool tab_items)
        : rows_(rows), tab_items_(tab_items), selected_(std::move(selected)),
          drag_token_(next_drag_token()) {
        selected_.attach(this);
    }
    const char* Role() const override { return "list"; }
    Size Measure(const Env&, Constraints c) override {
        return Size{c.max_w >= 0 ? c.max_w : 640, c.max_h >= 0 ? c.max_h : 420};
    }
    void Place(Rect r) override { Node::Place(r); ensure_layout(); }
    void Attached(Window* w) override { win_ = w; }

    void Draw(au_surface* s, const Env& e) override {
        ensure_layout();
        if (reflow_pending_) begin_reflow(e);
        const auto now = std::chrono::steady_clock::now();
        au_color content = e.content;
        if (panel_effect_) content.a = 216;
        au_fill_rect(s, frame.box(), content);
        if (layout_.tiles.empty()) {
            if (drop_hover_ == -2 && frame.w > 8 && frame.h > 8)
                au_stroke_round_rect(s, au_rect{frame.x + 2, frame.y + 2,
                                                frame.x + frame.w - 3, frame.y + frame.h - 3},
                                     14, 14, e.accent, 2.0f);
            const char* msg = "This folder is empty";
            au_text_draw(s, e.font, e.size, msg, -1, frame.x + 20, frame.y + e.size * 2, e.fg);
            return;
        }
        if (drop_hover_ == -2 && frame.w > 8 && frame.h > 8)
            au_stroke_round_rect(s, au_rect{frame.x + 2, frame.y + 2,
                                            frame.x + frame.w - 3, frame.y + frame.h - 3},
                                 14, 14, e.accent, 2.0f);
        int first = INT_MAX, last = -1;
        std::vector<int> draw_indices;
        std::vector<int> visible_rows;
        if (reflow_active_) {
            draw_indices.reserve(layout_.tiles.size());
            for (int i = 0; i < static_cast<int>(layout_.tiles.size()); ++i) draw_indices.push_back(i);
        } else {
            const float top = scroll_y_, bottom = scroll_y_ + frame.h;
            for (const auto& column : layout_.columns_by_y) {
                auto begin = std::lower_bound(column.begin(), column.end(), top,
                    [&](int index, float value) { return layout_.tiles[(size_t)index].y < value; });
                while (begin != column.begin()) {
                    auto prior = begin - 1;
                    if (top - layout_.tiles[(size_t)*prior].y > 356.0f) break;
                    begin = prior;
                }
                for (auto it = begin; it != column.end(); ++it) {
                    if (layout_.tiles[(size_t)*it].y > bottom) break;
                    draw_indices.push_back(*it);
                }
            }
        }
        au_clip_set(s, frame.box());
        for (int index : draw_indices) {
            const gallery::Tile& tile = layout_.tiles[(size_t)index];
            const Rect local = tile_rect(index, now);
            const float y = frame.y + local.y - scroll_y_;
            if (y + local.h < frame.y || y > frame.y + frame.h) continue;
            first = std::min(first, tile.index);
            last = std::max(last, tile.index);
            visible_rows.push_back(tile.index);
            const bool chosen = multi_.count(tile.index) != 0;
            const bool cursor = selected_.get_or(-1) == tile.index;
            const ControlSkin skin = ResolveSkin(
                e, row_state(chosen, focused_, tile.index == hover_ && !(cursor && focused_)));
            Rect card{frame.x + local.x, y, local.w, local.h};
            const au_rect box = card.box();
            if (skin.fill.a) au_fill_round_rect(s, box, 12, 12, skin.fill);
            if (drop_hover_ == tile.index)
                au_stroke_round_rect(s, box, 12, 12, e.accent, 2.0f);
            const float icon_size = std::min(48.0f, card.w * 0.34f);
            const float icon_well_h = std::max(icon_size, card.h - 72.0f);
            const Rect icon{card.x + (card.w - icon_size) / 2,
                            card.y + 10.0f + (icon_well_h - icon_size) / 2.0f,
                            icon_size, icon_size};
            if (focused_ && cursor && (win_ ? win_->keyboard_driven() : true))
                draw_halo(s, box, 12, skin.ring, e.content);
            const auto thumbnail = rows_->Thumbnail(tile.index);
            if (thumbnail && thumbnail->width > 0 && thumbnail->height > 0 &&
                thumbnail->width <= 256 && thumbnail->height <= 256 &&
                thumbnail->argb.size() == static_cast<size_t>(thumbnail->width) *
                                              static_cast<size_t>(thumbnail->height)) {
                const float image_w = card.w - 20.0f;
                const float image_h = std::max(24.0f, card.h - 72.0f);
                const float scale = std::min(image_w / thumbnail->width,
                                             image_h / thumbnail->height);
                const float w = thumbnail->width * scale, h = thumbnail->height * scale;
                au_draw_image(s, thumbnail->argb.data(), thumbnail->width, thumbnail->height,
                    au_rect{card.x + (card.w - w) * 0.5f, card.y + 10.0f,
                            card.x + (card.w + w) * 0.5f - 1.0f,
                            card.y + 10.0f + h - 1.0f});
            } else {
                draw_icon(s, icon, rows_->Icon(tile.index), au_surface_scale(s),
                          chosen && focused_, e.content, e.light_scheme);
            }

            const CellValue name_cell = rows_->Cell(tile.index, 0);
            const std::string label = name_cell.text.empty()
                                          ? "Untitled"
                                          : visible_text_controls(name_cell.text);
            const float label_y = card.y + card.h - 38;
            const std::string shown = elide_middle(e.font, e.size, label, card.w - 20);
            au_text_draw(s, e.font, e.size, shown.c_str(), -1, card.x + 10, label_y,
                         chosen && focused_ ? skin.ink : e.fg);
            const CellValue detail = rows_->Cell(tile.index, 1);
            if (!detail.text.empty()) {
                const std::string short_detail = elide_middle(e.font, e.size * 0.82f, detail.text,
                                                               card.w - 20);
                au_text_draw(s, e.font, e.size * 0.82f, short_detail.c_str(), -1,
                             card.x + 10, card.y + card.h - 14, e.dim);
            }
        }
        if (band_) {
            const au_rect b{std::min(bx0_, bx1_), std::min(by0_, by1_),
                            std::max(bx0_, bx1_), std::max(by0_, by1_)};
            // Keep the live selection visible over thumbnails and labels alike. The soft tint
            // carries the gesture across busy cards; the narrow accent rim makes its bounds clear.
            au_fill_round_rect(s, b, 5, 5, band_tint(e.content, e.accent, 0.16f));
            au_stroke_round_rect(s, b, 5, 5, e.accent, 1.25f);
        }
        au_clip_reset(s);
        if (last >= first && rows_->Count() > 0)
            rows_->Want(std::max(0, first - layout_.columns),
                        std::min(rows_->Count() - 1, last + layout_.columns * 2));
        if (on_visible_) on_visible_(visible_rows);
        sb_.set(frame, static_cast<int>(std::ceil(layout_.height)),
                std::max(1, static_cast<int>(frame.h)), static_cast<int>(scroll_y_));
        sb_.draw(s, e);
        if (reflow_active_ &&
            std::chrono::steady_clock::now() - reflow_start_ >= std::chrono::milliseconds(reflow_ms_)) {
            reflow_active_ = false;
            motion_from_.clear();
        }
    }

    int TickMs() const override {
        if (reflow_active_) return 16;
        if (!drop_active_) return 0;
        if (drop_edge_) {
            const float max_scroll = std::max(0.0f, layout_.height - frame.h);
            if ((drop_y_ < frame.y + 28 && scroll_y_ > 0.0f) ||
                (drop_y_ >= frame.y + 28 && scroll_y_ < max_scroll)) return 16;
        }
        const bool hovering_folder = drop_hover_ >= 0 && drop_hover_ < rows_->Count() &&
                                     rows_->Icon(drop_hover_).kind == IconKind::Folder;
        return on_drop_open_ && hovering_folder && !drop_hover_identity_.empty() &&
                       drop_hover_identity_ != drop_opened_identity_
                   ? 16 : 0;
    }
    void OnTick() override {
        bool changed = false;
        if (drop_active_ && drop_edge_) {
            const float before = scroll_y_;
            scroll_y_ = clamp_scroll(scroll_y_ + (drop_y_ < frame.y + 28 ? -6.0f : 6.0f));
            changed = scroll_y_ != before;
        }
        if (drop_active_) {
            const int row = index_at(drop_x_, drop_y_);
            const std::string identity = row >= 0 ? rows_->Identity(row) : std::string();
            if (identity != drop_hover_identity_) {
                drop_hover_identity_ = identity;
                drop_hover_since_ = std::chrono::steady_clock::now();
                drop_opened_identity_.clear();
            }
            const int next = row < 0 ? -2 : row;
            if (next != drop_hover_) {
                drop_hover_ = next;
                changed = true;
            }
            if (on_drop_open_ && row >= 0 && rows_->Icon(row).kind == IconKind::Folder &&
                !identity.empty() &&
                identity != drop_opened_identity_ &&
                std::chrono::steady_clock::now() - drop_hover_since_ >=
                    timing::kSpringOpenDelay) {
                // Consume the dwell even for a leaf or an entry removed by a refresh; otherwise
                // TickMs would keep rendering for a destination that cannot open.
                drop_opened_identity_ = identity;
                on_drop_open_(row);
            }
        }
        if (reflow_active_ &&
            std::chrono::steady_clock::now() - reflow_start_ >= std::chrono::milliseconds(reflow_ms_)) {
            reflow_active_ = false;
            motion_from_.clear();
        }
        if (changed && win_) win_->Invalidate(frame);
    }

    bool CanFocus() const override { return true; }
    bool WantsTabNavigation() const override { return tab_items_; }
    void OnFocus(bool f) override { focused_ = f; }
    Node* HitTest(float x, float y) override { return frame.has(x, y) ? this : nullptr; }
    bool OnHoverAt(float x, float y) override {
        const int was = hover_;
        hover_ = index_at(x, y);
        return was != hover_;
    }
    void OnLeave() override { hover_ = -1; }
    bool OnWheel(float dy) override {
        scroll_y_ = clamp_scroll(scroll_y_ + (dy > 0 ? -112.0f : 112.0f));
        return true;
    }
    void OnPressAt(float x, float y, int clicks) override {
        if (sb_.hit(x, y)) {
            scroll_y_ = clamp_scroll(static_cast<float>(sb_.press(y,
                static_cast<int>(std::ceil(layout_.height)), std::max(1, static_cast<int>(frame.h)),
                static_cast<int>(scroll_y_))));
            return;
        }
        const int i = index_at(x, y);
        if (i < 0) {
            const uint32_t m = mods();
            if (!(m & (AU_MOD_CTRL | AU_MOD_SHIFT))) set_only(-1);
            band_ = true;
            band_base_ = (m & (AU_MOD_CTRL | AU_MOD_SHIFT)) ? selection() : std::vector<int>();
            bx0_ = bx1_ = std::clamp(x, frame.x, frame.x + frame.w);
            by0_ = by1_ = std::clamp(y, frame.y, frame.y + frame.h);
            return;
        }
        if (mods() & AU_MOD_CTRL) toggle(i);
        else if (mods() & AU_MOD_SHIFT) extend(i);
        else select(i);
        if (clicks >= 2 && on_activate_) on_activate_(i);
    }
    void OnDragTo(float x, float y) override {
        if (!band_) return;
        bx1_ = std::clamp(x, frame.x, frame.x + frame.w);
        by1_ = std::clamp(y, frame.y, frame.y + frame.h);
        const float left = std::min(bx0_, bx1_);
        const float right = std::max(bx0_, bx1_);
        const float top = std::min(by0_, by1_);
        const float bottom = std::max(by0_, by1_);
        std::set<int> next(band_base_.begin(), band_base_.end());
        if (right > left && bottom > top) {
            const auto now = std::chrono::steady_clock::now();
            if (reflow_active_) {
                // Reflow keeps the moving-card count capped, so use current animated rectangles.
                for (const gallery::Tile& tile : layout_.tiles) {
                    const Rect local = tile_rect(tile.index, now);
                    const float x0 = frame.x + local.x, y0 = frame.y + local.y - scroll_y_;
                    if (x0 < right && x0 + local.w > left && y0 < bottom && y0 + local.h > top)
                        next.insert(tile.index);
                }
            } else {
                const float local_top = top - frame.y + scroll_y_;
                const float local_bottom = bottom - frame.y + scroll_y_;
                for (const auto& column : layout_.columns_by_y) {
                    auto it = std::lower_bound(column.begin(), column.end(), local_top,
                        [&](int index, float value) { return layout_.tiles[(size_t)index].y < value; });
                    // Cards can begin above the band and still intersect it. Their maximum height
                    // is bounded to 356 px, matching the gallery's hit-test look-back.
                    while (it != column.begin() &&
                           local_top - layout_.tiles[(size_t)*(it - 1)].y <= 356.0f) --it;
                    for (; it != column.end() && layout_.tiles[(size_t)*it].y < local_bottom; ++it) {
                        const int index = *it;
                        const auto& tile = layout_.tiles[(size_t)index];
                        const float x0 = frame.x + tile.x, y0 = frame.y + tile.y - scroll_y_;
                        if (x0 < right && x0 + tile.w > left && y0 < bottom && y0 + tile.h > top)
                            next.insert(index);
                    }
                }
            }
        }
        multi_ = std::move(next);
        if (on_multi_) on_multi_(selection());
    }
    void OnRelease(bool) override {
        band_base_.clear();
        band_ = false;
    }
    bool OnContext(float x, float y) override {
        const int i = index_at(x, y);
        if (i < 0) return false;
        if (multi_.count(i) == 0) select(i);
        if (on_context_) on_context_(i, x, y);
        return true;
    }
    bool OnDragStart(float x, float y, DragData* out) override {
        if (band_ || !drag_paths_) return false;
        const int i = index_at(x, y);
        if (i < 0) return false;
        std::vector<int> chosen = multi_.count(i) && multi_.size() > 1 ? selection() : std::vector<int>{i};
        std::vector<std::string> paths;
        for (int row : chosen) {
            const auto one = drag_paths_(row);
            paths.insert(paths.end(), one.begin(), one.end());
        }
        if (paths.empty()) return false;
        *out = DragData::uri_list(paths);
        out->has_directory_hint = true;
        out->first_is_directory = rows_->Icon(chosen.front()).kind == IconKind::Folder;
        // Keep the transferable URI payload for external and folder drops. A Masonry drop back
        // onto this same gallery can additionally recognize the local row token and reorder it.
        if (on_reorder_many_ || (on_reorder_ && chosen.size() == 1)) {
            out->internal_source = drag_token_;
            if (on_reorder_many_) {
                for (int row : chosen) out->internal_identities.push_back(rows_->Identity(row));
            }
            if (chosen.size() == 1) out->internal_identity = rows_->Identity(i);
        }
        return true;
    }
    bool CanAcceptDrop(const DragData& d) const override {
        const bool reorder_here = (on_reorder_ || on_reorder_many_) && d.mime == "text/uri-list" &&
                                  d.internal_source == drag_token_ &&
                                  (!d.internal_identities.empty() || !d.internal_identity.empty());
        return reorder_here || (on_drop_ && d.mime == "text/uri-list");
    }
    void OnDropHover(float x, float y, bool inside) override {
        const int previous_row = drop_hover_;
        const std::string previous_identity = drop_hover_identity_;
        const bool previous_active = drop_active_, previous_edge = drop_edge_;
        drop_active_ = inside;
        drop_x_ = x;
        drop_y_ = y;
        drop_edge_ = inside && (y < frame.y + 28 || y >= frame.y + frame.h - 28);
        if (!inside) {
            drop_hover_ = -1;
            drop_hover_identity_.clear();
            drop_opened_identity_.clear();
            drop_hover_since_ = {};
        } else {
            const int row = index_at(x, y);
            drop_hover_ = row < 0 ? -2 : row;
            drop_hover_identity_ = row >= 0 ? rows_->Identity(row) : std::string();
            if (drop_hover_identity_ != previous_identity) {
                drop_hover_since_ = std::chrono::steady_clock::now();
                drop_opened_identity_.clear();
            }
        }
        if (drop_hover_ != previous_row || drop_hover_identity_ != previous_identity ||
            drop_active_ != previous_active || drop_edge_ != previous_edge) {
            if (win_) win_->Invalidate(frame);
        }
    }
    bool OnDrop(float x, float y, const DragData& d) override {
        const int row = index_at(x, y);
        drop_hover_ = -1;
        drop_active_ = false;
        drop_edge_ = false;
        drop_hover_identity_.clear();
        const bool folder_target = row >= 0 && rows_->Icon(row).kind == IconKind::Folder;
        if (!folder_target && on_reorder_many_ && d.mime == "text/uri-list" &&
            d.internal_source == drag_token_ && !d.internal_identities.empty()) {
            std::vector<int> from_rows;
            from_rows.reserve(d.internal_identities.size());
            for (const std::string& identity : d.internal_identities) {
                int from = -1;
                for (int i = 0; i < rows_->Count(); ++i) {
                    if (rows_->Identity(i) == identity) { from = i; break; }
                }
                if (from < 0 || std::find(from_rows.begin(), from_rows.end(), from) != from_rows.end()) {
                    from_rows.clear();
                    break;
                }
                from_rows.push_back(from);
            }
            if (from_rows.size() == d.internal_identities.size()) {
                const std::string before = row >= 0 ? rows_->Identity(row) : std::string();
                if (row < 0 || !before.empty()) {
                    on_reorder_many_(d.internal_identities, before);
                    if (win_) win_->Invalidate(frame);
                    return true;
                }
            }
        }
        if (row >= 0 && !folder_target && on_reorder_ && d.mime == "text/uri-list" &&
            d.internal_source == drag_token_ && !d.internal_identity.empty()) {
            int from = -1;
            for (int i = 0; i < rows_->Count(); ++i) {
                if (rows_->Identity(i) == d.internal_identity) { from = i; break; }
            }
            if (from >= 0) {
                if (from != row) on_reorder_(from, row);
                if (win_) win_->Invalidate(frame);
                return true;
            }
        }
        return on_drop_ ? on_drop_(row, d) : false;
    }
    bool OnKey(const au_key& k) override {
        if (!k.pressed || rows_->Count() == 0) return false;
        const int cur = selected_.get_or(-1);
        if (k.raw_char == '\t') {
            if (!tab_items_) return false;
            const int direction = (k.mods & AU_MOD_SHIFT) ? -1 : 1;
            const int count = rows_->Count();
            // Advance through the visible collection, then yield to component traversal at its
            // boundary. The window will continue from this focused pane, not restart at the top.
            if ((direction > 0 && cur == count - 1) || (direction < 0 && cur == 0)) return false;
            const int next = cur < 0 ? (direction > 0 ? 0 : count - 1) : cur + direction;
            select(next);
            reveal(next);
            return true;
        }
        if ((k.mods & AU_MOD_CTRL) && (k.raw_char | 0x20) == 'a') {
            multi_.clear();
            for (int i = 0; i < rows_->Count(); ++i) multi_.insert(i);
            if (on_multi_) on_multi_(selection());
            return true;
        }
        if (k.raw_char == 0x01 || k.raw_char == 0x04) {
            const int next = k.raw_char == 0x01 ? 0 : rows_->Count() - 1;
            if (k.mods & AU_MOD_SHIFT) extend(next); else select(next);
            reveal(next);
            return true;
        }
        if (k.raw_char == 0x0a || k.raw_char == 0x0d) {
            if (cur >= 0 && on_activate_) on_activate_(cur);
            return cur >= 0;
        }
        int next = directional(cur, k.raw_char);
        if (next < 0) return false;
        if (k.mods & AU_MOD_SHIFT) extend(next); else select(next);
        reveal(next);
        return true;
    }

    void SetActivate(std::function<void(int)> f) { on_activate_ = std::move(f); }
    void SetContext(std::function<void(int, float, float)> f) { on_context_ = std::move(f); }
    void SetSelectionChanged(std::function<void(const std::vector<int>&)> f) { on_multi_ = std::move(f); }
    void SetDragPaths(std::function<std::vector<std::string>(int)> f) { drag_paths_ = std::move(f); }
    void SetDropHandler(std::function<bool(int, const DragData&)> f) { on_drop_ = std::move(f); }
    void SetReorderHandler(std::function<void(int, int)> f) { on_reorder_ = std::move(f); }
    void SetReorderManyHandler(
        std::function<void(const std::vector<std::string>&, const std::string&)> f) {
        on_reorder_many_ = std::move(f);
    }
    void SetDropOpenHandler(std::function<void(int)> f) { on_drop_open_ = std::move(f); }
    void SetVisibleRows(std::function<void(const std::vector<int>&)> f) {
        on_visible_ = std::move(f);
    }
    void SetPanelEffectEnabled(bool enabled) {
        if (panel_effect_ == enabled) return;
        panel_effect_ = enabled;
        if (win_) win_->Invalidate(frame);
    }
    std::vector<int> selection() const { return {multi_.begin(), multi_.end()}; }
    void SetSelection(const std::vector<int>& rows, int cursor) {
        band_ = false;
        band_base_.clear();
        multi_.clear();
        for (int r : rows) if (r >= 0 && r < rows_->Count()) multi_.insert(r);
        if (cursor < 0 || cursor >= rows_->Count()) cursor = -1;
        selected_.set(cursor);
        anchor_ = cursor;
        reveal(cursor);
    }
    void ClearSelection() { set_only(-1); }
    float scroll_offset() const { return scroll_y_; }
    bool row_center(int index, float* x, float* y) {
        if (!x || !y || index < 0 || index >= rows_->Count()) return false;
        ensure_layout();
        const Rect card = tile_rect(index, std::chrono::steady_clock::now());
        const float cx = frame.x + card.x + card.w * 0.5f;
        const float cy = frame.y + card.y - scroll_y_ + card.h * 0.5f;
        if (!frame.has(cx, cy)) return false;
        *x = cx;
        *y = cy;
        return true;
    }
    void SetScrollOffset(float offset) {
        const float previous = scroll_y_;
        ensure_layout();
        const float next = clamp_scroll(offset);
        scroll_y_ = next;
        if (win_ && std::abs(previous - next) >= 0.01f) win_->Invalidate(frame);
    }
    void Reveal(int index) {
        ensure_layout();
        reveal(index);
        if (win_) win_->Invalidate(frame);
    }
    int density() const { return density_; }
    void SetDensity(int density) {
        density = std::clamp(density, 0, 2);
        if (density_ == density) return;
        density_ = density;
        layout_width_ = -1;
        if (win_) win_->Invalidate(frame);
    }

private:
    static uint64_t next_drag_token() {
        static std::atomic<uint64_t> next{1};
        return next.fetch_add(1, std::memory_order_relaxed);
    }

    void ensure_layout() {
        const int count = rows_->Count();
        std::vector<std::string> ids;
        std::vector<float> aspects;
        ids.reserve(static_cast<size_t>(count));
        aspects.reserve(static_cast<size_t>(count));
        for (int i = 0; i < count; ++i) {
            ids.push_back(rows_->Identity(i));
            aspects.push_back(rows_->GalleryAspectRatio(i));
        }
        if (layout_count_ == count && layout_width_ == frame.w && layout_density_ == density_ &&
            layout_ids_ == ids && layout_aspects_ == aspects) return;

        const auto now = std::chrono::steady_clock::now();
        std::map<std::string, Rect> previous;
        for (const gallery::Tile& tile : layout_.tiles) {
            if (tile.index < 0 || tile.index >= static_cast<int>(layout_ids_.size())) continue;
            const std::string& id = layout_ids_[(size_t)tile.index];
            if (!id.empty()) previous[id] = tile_rect(tile.index, now);
        }
        static constexpr float kMinWidths[] = {136.0f, 168.0f, 216.0f};
        gallery::Layout next = gallery::Compute(frame.w, aspects, kMinWidths[density_]);
        motion_from_.assign(next.tiles.size(), Rect{});
        for (const gallery::Tile& tile : next.tiles) {
            const Rect target{tile.x, tile.y, tile.w, tile.h};
            const auto found = tile.index >= 0 && tile.index < static_cast<int>(ids.size())
                                   ? previous.find(ids[(size_t)tile.index]) : previous.end();
            motion_from_[(size_t)tile.index] = found == previous.end() ? target : found->second;
        }
        reflow_pending_ = !layout_.tiles.empty() && !next.tiles.empty();
        reflow_active_ = false;
        layout_ = std::move(next);
        layout_ids_ = std::move(ids);
        layout_aspects_ = std::move(aspects);
        layout_count_ = count;
        layout_width_ = frame.w;
        layout_density_ = density_;
        scroll_y_ = clamp_scroll(scroll_y_);
    }
    Rect tile_rect(int index, std::chrono::steady_clock::time_point now) const {
        if (index < 0 || index >= static_cast<int>(layout_.tiles.size())) return {};
        const auto& tile = layout_.tiles[(size_t)index];
        const Rect target{tile.x, tile.y, tile.w, tile.h};
        if (!reflow_active_ || index >= static_cast<int>(motion_from_.size()) || !reflow_ms_)
            return target;
        const float elapsed = std::chrono::duration<float, std::milli>(now - reflow_start_).count();
        const float p = std::clamp(elapsed / static_cast<float>(reflow_ms_), 0.0f, 1.0f);
        const float t = 1.0f - std::pow(1.0f - p, 3.0f);
        const Rect& from = motion_from_[(size_t)index];
        return Rect{from.x + (target.x - from.x) * t, from.y + (target.y - from.y) * t,
                    from.w + (target.w - from.w) * t, from.h + (target.h - from.h) * t};
    }
    void begin_reflow(const Env& e) {
        reflow_pending_ = false;
        const Transition tr = e.motion.resolve(
            Transition{Motion::Reveal, 180, Curve::EaseOut}, MotionCategory::Interaction);
        if (tr.motion == Motion::None || layout_.tiles.size() > 1600) {
            reflow_active_ = false;
            motion_from_.clear();
            return;
        }
        reflow_ms_ = std::max<uint32_t>(1, tr.ms);
        reflow_start_ = std::chrono::steady_clock::now();
        reflow_active_ = true;
    }
    float clamp_scroll(float y) const {
        return std::clamp(y, 0.0f, std::max(0.0f, layout_.height - frame.h));
    }
    int index_at(float x, float y) const {
        const auto now = std::chrono::steady_clock::now();
        if (reflow_active_) {
            for (const gallery::Tile& t : layout_.tiles) {
                const Rect local = tile_rect(t.index, now);
                const Rect r{frame.x + local.x, frame.y + local.y - scroll_y_, local.w, local.h};
                if (r.has(x, y)) return t.index;
            }
            return -1;
        }
        const int col = gallery::ColumnAt(layout_, x - frame.x);
        if (col < 0) return -1;
        const auto& indices = layout_.columns_by_y[(size_t)col];
        const float local_y = y - frame.y + scroll_y_;
        auto stop = std::upper_bound(indices.begin(), indices.end(), local_y,
            [&](float value, int index) { return value < layout_.tiles[(size_t)index].y; });
        while (stop != indices.begin()) {
            --stop;
            const auto& tile = layout_.tiles[(size_t)*stop];
            if (local_y - tile.y > 356.0f) break;
            const Rect r{frame.x + tile.x, frame.y + tile.y - scroll_y_, tile.w, tile.h};
            if (r.has(x, y)) return tile.index;
        }
        return -1;
    }
    uint32_t mods() const { return win_ ? win_->mods() : 0; }
    void select(int i) { anchor_ = i; set_only(i); }
    void set_only(int i) {
        band_ = false;
        band_base_.clear();
        multi_.clear();
        if (i >= 0) multi_.insert(i);
        selected_.set(i);
        if (on_multi_) on_multi_(selection());
    }
    void toggle(int i) {
        band_ = false;
        band_base_.clear();
        if (multi_.count(i)) multi_.erase(i); else multi_.insert(i);
        anchor_ = i;
        selected_.set(i);
        if (on_multi_) on_multi_(selection());
    }
    void extend(int i) {
        band_ = false;
        band_base_.clear();
        if (anchor_ < 0) anchor_ = i;
        multi_.clear();
        for (int j = std::min(anchor_, i); j <= std::max(anchor_, i); ++j) multi_.insert(j);
        selected_.set(i);
        if (on_multi_) on_multi_(selection());
    }
    void reveal(int i) {
        if (i < 0 || i >= static_cast<int>(layout_.tiles.size())) return;
        const auto& t = layout_.tiles[static_cast<size_t>(i)];
        if (t.y < scroll_y_) scroll_y_ = clamp_scroll(t.y);
        else if (t.y + t.h > scroll_y_ + frame.h)
            scroll_y_ = clamp_scroll(t.y + t.h - frame.h);
    }
    int directional(int cur, uint32_t key) const {
        if (cur < 0) return 0;
        const bool left = key == 0x1c, right = key == 0x1d;
        const bool up = key == 0x1e, down = key == 0x1f;
        if (!(left || right || up || down)) return -1;
        const auto& from = layout_.tiles[static_cast<size_t>(cur)];
        const float fx = from.x + from.w / 2, fy = from.y + from.h / 2;
        int best = -1;
        float best_score = std::numeric_limits<float>::max();
        for (const auto& to : layout_.tiles) {
            if (to.index == cur) continue;
            const float dx = to.x + to.w / 2 - fx, dy = to.y + to.h / 2 - fy;
            if ((left && dx >= -1) || (right && dx <= 1) || (up && dy >= -1) || (down && dy <= 1)) continue;
            const float primary = (left || right) ? std::abs(dx) : std::abs(dy);
            const float secondary = (left || right) ? std::abs(dy) : std::abs(dx);
            const float score = primary + secondary * 2.5f;
            if (score < best_score) { best = to.index; best_score = score; }
        }
        return best;
    }

    Rows* rows_;
    bool tab_items_ = false;
    Binding<int> selected_;
    uint64_t drag_token_;
    Window* win_ = nullptr;
    Scroller sb_;
    gallery::Layout layout_;
    std::vector<std::string> layout_ids_;
    std::vector<float> layout_aspects_;
    std::vector<Rect> motion_from_;
    std::set<int> multi_;
    std::function<void(int)> on_activate_;
    std::function<void(int, float, float)> on_context_;
    std::function<void(const std::vector<int>&)> on_multi_;
    std::function<std::vector<std::string>(int)> drag_paths_;
    std::function<bool(int, const DragData&)> on_drop_;
    std::function<void(int, int)> on_reorder_;
    std::function<void(const std::vector<std::string>&, const std::string&)> on_reorder_many_;
    std::function<void(int)> on_drop_open_;
    std::function<void(const std::vector<int>&)> on_visible_;
    int layout_count_ = -1, layout_density_ = -1, hover_ = -1, anchor_ = -1, drop_hover_ = -1;
    int density_ = 0;
    float layout_width_ = -1, scroll_y_ = 0, drop_x_ = 0, drop_y_ = 0;
    uint32_t reflow_ms_ = 180;
    std::chrono::steady_clock::time_point reflow_start_{};
    bool focused_ = false, reflow_pending_ = false, reflow_active_ = false;
    bool panel_effect_ = false;
    bool drop_active_ = false, drop_edge_ = false;
    bool band_ = false;
    std::vector<int> band_base_;
    std::string drop_hover_identity_, drop_opened_identity_;
    std::chrono::steady_clock::time_point drop_hover_since_{};
    float bx0_ = 0, by0_ = 0, bx1_ = 0, by1_ = 0;
};

// ---- TextField --------------------------------------------------------------------------------

// Caret and selection are BYTE offsets into a UTF-8 string, moved a codepoint at a time. Byte
// offsets keep insertion and deletion trivial; the two helpers below are what keep them from
// ever landing inside a multi-byte sequence, which would corrupt the text and draw mojibake.
size_t utf8_prev(const std::string& s, size_t i) {
    if (i == 0) return 0;
    do { i--; } while (i > 0 && ((unsigned char)s[i] & 0xC0) == 0x80);
    return i;
}
size_t utf8_next(const std::string& s, size_t i) {
    if (i >= s.size()) return s.size();
    do { i++; } while (i < s.size() && ((unsigned char)s[i] & 0xC0) == 0x80);
    return i;
}

class FieldNode : public Node {
public:
    const char* Role() const override { return "textbox"; }
    FieldNode(Binding<std::string> t, std::function<void(const std::string&)> ch,
              std::function<void(const std::string&)> co, std::function<void()> ca,
              FieldOpts o)
        : t_(std::move(t)), ch_(std::move(ch)), co_(std::move(co)), ca_(std::move(ca)), o_(std::move(o)) {
        t_.attach(this);
    }

    Size Measure(const Env& e, Constraints c) override {
        h_ = text_h(e) + e.unit * 1.5f;
        env_ = e;                      // kept for hit testing, which needs font metrics
        return Size{c.max_w >= 0 ? std::min(c.max_w, 260.0f) : 260, h_};
    }

    void Draw(au_surface* s, const Env& e) override {
        env_ = e;
        const std::string& v = t_.get();
        const float pad = e.unit;
        const float avail = frame.w - pad * 2;

        au_fill_round_rect(s, frame.box(), 6, 6,
                           o_.read_only ? e.surface : e.field);
        au_stroke_rect(s, frame.box(), focused_ ? e.accent : e.hairline,
                       focused_ ? 2 : 1);

        // Keep the caret in view: scroll horizontally only as far as needed, and never past the
        // end of the text, so a field you have scrolled right does not show empty space when you
        // delete back. This is the overflow behaviour a single-line field has to have.
        const float caret_x = au_text_width(e.font, e.size, v.c_str(), (int)caret_);
        const float full_w = au_text_width(e.font, e.size, v.c_str(), -1);
        if (caret_x - scroll_ > avail - 2) scroll_ = caret_x - avail + 2;
        if (caret_x - scroll_ < 0) scroll_ = caret_x;
        if (full_w - scroll_ < avail && scroll_ > 0) scroll_ = std::max(0.0f, full_w - avail);
        if (full_w <= avail) scroll_ = 0;

        au_clip_set(s, au_rect{frame.x + 2, frame.y, frame.x + frame.w - 3, frame.y + frame.h - 1});
        const float tx = frame.x + pad - scroll_;
        const float base = baseline_in(e, frame);

        if (v.empty() && !focused_ && !o_.placeholder.empty()) {
            au_text_draw(s, e.font, e.size, o_.placeholder.c_str(), -1, frame.x + pad, base, e.dim);
        } else {
            if (sel_ != caret_) {
                const size_t a = std::min(sel_, caret_), b = std::max(sel_, caret_);
                const float x0 = tx + au_text_width(e.font, e.size, v.c_str(), (int)a);
                const float x1 = tx + au_text_width(e.font, e.size, v.c_str(), (int)b);
                // Selection keeps its own contrast: the accent at low alpha over a dark field
                // would leave the text unreadable, so it is a solid surface tone instead.
                au_fill_rect(s, au_rect{x0, frame.y + 3, x1 - 1, frame.y + frame.h - 4},
                             e.surface_hi);
            }
            au_text_draw(s, e.font, e.size, v.c_str(), -1, tx, base, e.fg);
            if (focused_ && caret_on_ && !o_.read_only) {
                const float cx = tx + caret_x;
                au_fill_rect(s, au_rect{cx, frame.y + 3, cx + 1, frame.y + frame.h - 4}, e.accent);
            }
        }
        // Overflow is shown, not hidden: a fade at whichever edge has more text off-screen.
        if (scroll_ > 0)
            au_fill_rect_gradient(s, au_rect{frame.x + 2, frame.y + 2, frame.x + 14,
                                             frame.y + frame.h - 3},
                                  au_color{e.field.r, e.field.g, e.field.b, 255},
                                  au_color{e.field.r, e.field.g, e.field.b, 0});
        if (full_w - scroll_ > avail)
            au_fill_rect_gradient(s, au_rect{frame.x + frame.w - 15, frame.y + 2,
                                             frame.x + frame.w - 3, frame.y + frame.h - 3},
                                  au_color{e.field.r, e.field.g, e.field.b, 0},
                                  au_color{e.field.r, e.field.g, e.field.b, 255});
        au_clip_reset(s);
    }

    void Attached(Window* w) override { win_ = w; }

    bool CanFocus() const override { return !o_.read_only; }
    void OnFocus(bool g) override {
        focused_ = g;
        caret_on_ = true;
        if (g) {
            if (o_.select_all_on_focus) { sel_ = 0; caret_ = t_.get().size(); }
            else { caret_ = t_.get().size(); sel_ = caret_; }
        }
    }

    // A caret that does not blink reads as a frozen program. 530 ms is the long-standing
    // platform interval; the window only wakes for it while this field has focus.
    int TickMs() const override { return focused_ && !o_.read_only ? 530 : 0; }
    void OnTick() override { caret_on_ = !caret_on_; }

    // ---- pointer: click to place, drag to select, double-click a word, triple-click all ----

    void OnPressAt(float x, float y, int clicks) override {
        (void)y;
        const std::string& v = t_.get();
        const size_t at = offset_at(x);
        if (clicks >= 3) { sel_ = 0; caret_ = v.size(); }
        else if (clicks == 2) { word_at(at, &sel_, &caret_); }
        else { caret_ = at; sel_ = at; }
        caret_on_ = true;
    }
    void OnDragTo(float x, float y) override {
        (void)y;
        caret_ = offset_at(x);     // sel_ stays: dragging extends from where the press landed
        caret_on_ = true;
    }

    bool OnKey(const au_key& k) override {
        if (!k.pressed) return false;
        std::string v = t_.get();
        const bool shift = (k.mods & AU_MOD_SHIFT) != 0;
        const bool ctrl = (k.mods & AU_MOD_CTRL) != 0;
        const uint32_t rc = k.raw_char;
        caret_on_ = true;

        if (rc == 0x1b) { if (ca_) ca_(); return true; }                 // Escape
        if (rc == 0x0a || rc == 0x0d) { if (co_) co_(v); return true; }  // Enter

        // Ctrl+A, C, X and V.
        //
        // The letter comes from EVDEV, not from utf8: with ctrl held many layouts deliver a
        // control character or nothing at all in utf8, so testing that would make the shortcuts
        // work on some keyboards and not others.
        if (ctrl) {
            switch (k.evdev) {
                case 30:                          // KEY_A: select all
                    sel_ = 0;
                    caret_ = v.size();
                    return true;
                case 46:                          // KEY_C: copy
                case 45: {                        // KEY_X: cut
                    if (sel_ == caret_) return true;
                    const size_t a = std::min(sel_, caret_), b = std::max(sel_, caret_);
                    if (win_) win_->RequestCopy(v.substr(a, b - a));
                    if (k.evdev == 45 && !o_.read_only) {
                        v.erase(a, b - a);
                        caret_ = a;
                        commit(v);
                    }
                    return true;
                }
                case 47:                          // KEY_V: paste
                    if (!o_.read_only && win_) win_->RequestPaste(this);
                    return true;
                default: break;
            }
        }

        if (o_.read_only) return rc == 0x1c || rc == 0x1d;   // navigable, not editable

        if (rc == 0x08) {                                                 // Backspace
            if (!erase_selection(&v)) {
                if (caret_ == 0) return true;
                const size_t p = ctrl ? word_start(v, caret_) : utf8_prev(v, caret_);
                v.erase(p, caret_ - p);
                caret_ = p;
            }
            commit(v);
            return true;
        }
        if (rc == 0x7f) {                                                 // Delete
            if (!erase_selection(&v)) {
                if (caret_ >= v.size()) return true;
                const size_t e2 = ctrl ? word_end(v, caret_) : utf8_next(v, caret_);
                v.erase(caret_, e2 - caret_);
            }
            commit(v);
            return true;
        }
        if (rc == 0x1c) { move(ctrl ? word_start(v, caret_) : utf8_prev(v, caret_), shift); return true; }
        if (rc == 0x1d) { move(ctrl ? word_end(v, caret_) : utf8_next(v, caret_), shift); return true; }
        if (rc == 0x01) { move(0, shift); return true; }                  // Home
        if (rc == 0x04) { move(v.size(), shift); return true; }           // End

        if (k.utf8[0] && (unsigned char)k.utf8[0] >= 0x20 && !ctrl) {
            if (o_.max_len && v.size() >= o_.max_len && sel_ == caret_) return true;
            erase_selection(&v);
            v.insert(caret_, k.utf8);
            caret_ += strlen(k.utf8);
            commit(v);
            return true;
        }
        return false;
    }

    void InsertText(const std::string& raw) override {
        if (o_.read_only) return;
        std::string in = raw;
        // A single-line field takes one line. A pasted newline would otherwise be an invisible
        // character in a filename, so everything after the first break is dropped rather than
        // flattened silently into the name.
        const size_t nl = in.find_first_of("\r\n");
        if (nl != std::string::npos) in.resize(nl);
        if (in.empty()) return;
        std::string v = t_.get();
        erase_selection(&v);
        if (o_.max_len && v.size() + in.size() > o_.max_len)
            in.resize(o_.max_len - std::min(o_.max_len, v.size()));
        if (caret_ > v.size()) caret_ = v.size();
        v.insert(caret_, in);
        caret_ += in.size();
        commit(v);
    }

private:
    void commit(const std::string& v) {
        sel_ = caret_;
        t_.set(v);
        if (ch_) ch_(v);
    }
    void move(size_t to, bool extend) {
        caret_ = to;
        if (!extend) sel_ = caret_;
    }
    bool erase_selection(std::string* v) {
        if (sel_ == caret_) return false;
        const size_t a = std::min(sel_, caret_), b = std::max(sel_, caret_);
        v->erase(a, b - a);
        caret_ = a;
        sel_ = a;
        return true;
    }

    // The byte offset whose glyph boundary is nearest x. Nearest, not "the one containing x", so
    // clicking the right half of a character puts the caret after it, as every editor does.
    size_t offset_at(float x) const {
        const std::string& v = t_.get();
        const float tx = frame.x + env_.unit - scroll_;
        size_t best = 0;
        float bestd = 1e9f;
        for (size_t i = 0; i <= v.size(); i = (i < v.size() ? utf8_next(v, i) : v.size() + 1)) {
            const float gx = tx + au_text_width(env_.font, env_.size, v.c_str(), (int)i);
            const float d = std::fabs(gx - x);
            if (d < bestd) { bestd = d; best = i; }
            if (i >= v.size()) break;
        }
        return best;
    }
    static bool wordch(unsigned char c) {
        return isalnum(c) || c == '_' || c == '.' || c == '-' || c >= 0x80;
    }
    static size_t word_start(const std::string& v, size_t i) {
        while (i > 0 && !wordch((unsigned char)v[i - 1])) i--;
        while (i > 0 && wordch((unsigned char)v[i - 1])) i--;
        return i;
    }
    static size_t word_end(const std::string& v, size_t i) {
        while (i < v.size() && !wordch((unsigned char)v[i])) i++;
        while (i < v.size() && wordch((unsigned char)v[i])) i++;
        return i;
    }
    void word_at(size_t at, size_t* a, size_t* b) const {
        const std::string& v = t_.get();
        size_t s2 = at, e2 = at;
        while (s2 > 0 && wordch((unsigned char)v[s2 - 1])) s2--;
        while (e2 < v.size() && wordch((unsigned char)v[e2])) e2++;
        *a = s2;
        *b = e2;
    }

    Binding<std::string> t_;
    std::function<void(const std::string&)> ch_, co_;
    std::function<void()> ca_;
    FieldOpts o_;
    Env env_;
    size_t caret_ = 0, sel_ = 0;
    float h_ = 24, scroll_ = 0;
    bool focused_ = false, caret_on_ = true;
    Window* win_ = nullptr;
};

// ---- Sized ------------------------------------------------------------------------------------

// A fixed size on one axis or both.
//
// Its absence was a real bug and not a missing convenience. A child that is not weighted gets
// its NATURAL size from a stack, and several widgets answer "as much as you will give me" --
// TextView returns the constraint it was handed, because a wrapped document has no width of its
// own. Put one of those in a row beside a weighted sibling and it takes everything, and the
// weighted sibling is placed at zero: the preview pane opened over the file list rather than
// beside it, and the list was still drawn only because it did not clip to its own frame.
//
// So a pane that should be 260 units wide has to be able to SAY 260. Every toolkit in this
// family has this (SwiftUI's .frame(width:), Flutter's SizedBox); we had left it out.
class SizedNode : public Node {
public:
    SizedNode(Desc c, float w, float h) : c_(std::move(c)), w_(w), h_(h) {}

    Size Measure(const Env& e, Constraints c) override {
        Constraints cc = c;
        // The child is measured against the fixed size, not the parent's offer, so a wrapping
        // child wraps to the width it will be drawn at.
        if (w_ >= 0) cc.max_w = w_;
        if (h_ >= 0) cc.max_h = h_;
        const Size s = c_->Measure(e, cc);
        return Size{w_ >= 0 ? w_ : s.w, h_ >= 0 ? h_ : s.h};
    }
    void Place(Rect r) override {
        frame = r;
        c_->parent = this;
        c_->Place(r);
    }
    void Draw(au_surface* s, const Env& e) override { c_->Draw(s, e); }
    Node* HitTest(float x, float y) override { return c_->HitTest(x, y); }
    void Children(std::vector<Node*>* out) override { out->push_back(c_.get()); }

    // A fixed frame is not a new thing: `sized(x, 260)` IS x, moved and bounded, so it answers
    // what x answers. Answering `none` here would file every fixed-width pane as a semantics-free
    // box even when the child is a button.
    const char* Role() const override { return c_->Role(); }

private:
    Desc c_;
    float w_, h_;
};

// ---- role decorator ---------------------------------------------------------------------------
// SizedNode's shape: it measures, places and draws exactly its child, and answers a role.
class RoleNode : public Node {
public:
    RoleNode(Desc c, const char* role) : c_(std::move(c)), role_(role) {}

    const char* Role() const override { return role_; }
    Size Measure(const Env& e, Constraints c) override { return c_->Measure(e, c); }
    void Place(Rect r) override {
        frame = r;
        c_->parent = this;
        c_->Place(r);
    }
    void Draw(au_surface* s, const Env& e) override { c_->Draw(s, e); }
    Node* HitTest(float x, float y) override { return c_->HitTest(x, y); }
    void Children(std::vector<Node*>* out) override { out->push_back(c_.get()); }

private:
    Desc c_;
    const char* role_;
};

// ---- Either -----------------------------------------------------------------------------------

class EitherNode : public Node {
public:
    EitherNode(Binding<bool> f, Desc a, Desc b) : f_(std::move(f)), a_(std::move(a)), b_(std::move(b)) {
        f_.attach(this);
    }
    Node* live() const { return pick() ? a_.get() : b_.get(); }

    Size Measure(const Env& e, Constraints c) override {
        applied_ = pick();
        return live()->Measure(e, c);
    }
    void Place(Rect r) override {
        frame = r;
        live()->parent = this;
        live()->Place(r);
    }
    void Draw(au_surface* s, const Env& e) override { live()->Draw(s, e); }
    Node* HitTest(float x, float y) override { return live()->HitTest(x, y); }
    void Children(std::vector<Node*>* out) override { out->push_back(live()); }

    // Either holds two widgets and picks one; the node itself is a switch, not a thing a reader
    // should hear. Answering the live child's role keeps the dump honest at the moment it is
    // taken -- a view switch is whatever view is showing -- and never lets a bare Either claim a
    // role of its own.
    const char* Role() const override { return live()->Role(); }

    // A switch needs a LAYOUT, not just a repaint, and saying so is this node's whole job beyond
    // picking. The child that was not live has never been measured or placed -- that is the
    // point of Either, and it is stated in the header -- so on the switch it still holds the
    // frame it was born with, which is nothing. It then drew nothing: an icon view that was
    // reached by pressing the button, rather than by starting in it, was a blank pane.
    //
    // Animating() is the existing way to tell the window "my layout is stale", the same way the
    // splitter uses it. `applied_` starts at -1 so the first layout settles it.
    bool Animating() const override { return (int)pick() != applied_; }

private:
    bool pick() const { return f_.get_or(false); }

    Binding<bool> f_;
    Desc a_, b_;
    int applied_ = -1;
};

// ---- Reveal -----------------------------------------------------------------------------------

class RevealNode : public Node {
public:
    RevealNode(Binding<bool> shown, Desc child, Transition t)
        : shown_(std::move(shown)), c_(std::move(child)), t_(t), eff_(t) {
        shown_.attach(this);
        e_.target(shown_.get_or(false) ? 1.0f : 0.0f, 0);   // start at the end state
        e_.snap();
    }

    Size Measure(const Env& env, Constraints c) override {
        nat_ = c_->Measure(env, c);          // the child's NATURAL size, measured once
        want_ = (shown_.get_or(false)) ? 1.0f : 0.0f;
        // Resolve the transition against the environment's table EVERY pass, so a theme that
        // turns motion down (or a frame budget that cannot afford it) is honoured at run time
        // rather than at the moment the tree was built. The axis is not resolvable -- it is what
        // this node IS -- so it comes from the transition the caller gave, and `eff_` only ever
        // decides how long the move takes, or whether it moves at all.
        eff_ = env.motion.resolve(t_, MotionCategory::Panel, affordable_);
        eff_none_ = eff_.motion == Motion::None;
        eff_.motion = t_.motion;
        if (eff_none_) e_.snap();
        const float f = e_.value();
        applied_ = f;
        return t_.motion == Motion::RevealX ? Size{nat_.w * f, nat_.h} : Size{nat_.w, nat_.h * f};
    }

    void Place(Rect r) override {
        frame = r;
        c_->parent = this;
        // The child keeps its natural size on the revealed axis and is clipped, so revealing
        // never reflows its contents. A child re-laid-out every frame of the animation would be
        // the expensive, janky version of this.
        c_->Place(t_.motion == Motion::RevealX ? Rect{r.x, r.y, nat_.w, r.h}
                                               : Rect{r.x, r.y, r.w, nat_.h});
    }

    void Draw(au_surface* s, const Env& env) override {
        if (e_.value() <= 0.001f) return;
        au_clip_set(s, frame.box());
        c_->Draw(s, env);
        au_clip_reset(s);
    }

    // Hit testing follows the STATE, not the animation: the target state is live immediately.
    Node* HitTest(float x, float y) override {
        if (!shown_.get_or(false)) return nullptr;
        return c_->HitTest(x, y);
    }
    void Children(std::vector<Node*>* out) override {
        if (shown_.get_or(false)) out->push_back(c_.get());
    }

    // Reveal is a transition on ONE child, not a container: it answers the child's role even
    // while hidden, because collapsing a pane does not change what the pane is. Reporting `none`
    // here would make a hidden button indistinguishable from a layout box.
    const char* Role() const override { return c_->Role(); }

    // While moving, ask for a frame at display rate. When settled, stop asking: an idle window
    // must go back to sleeping.
    int TickMs() const override { return e_.running() ? 16 : 0; }
    void OnTick() override { e_.tick(); }

    void Retarget(bool allowed) override {
        affordable_ = allowed;
        want_ = (shown_.get_or(false)) ? 1.0f : 0.0f;
        // Three ways not to move, and they resolve in ONE place: the caller asked for none,
        // the theme turned motion down (eff_none_, decided in Measure against Env's table), or
        // the frame budget cannot afford it. Each must land on the end state THIS frame, which
        // is what Animating() then reports against the fraction the layout actually used.
        if (!allowed || eff_none_ || t_.motion == Motion::None) {
            e_.target(want_, 0);
            e_.snap();
            return;
        }
        // The duration and the curve come from the table the environment carried in, through
        // Measure: one Transition value, not two numbers read at this call site.
        Transition run = eff_;
        run.motion = Motion::Reveal;     // "it moves"; the axis is this node's own
        e_.target(want_, run);
    }
    // Running is not the only way to be stale. When motion is NOT allowed -- Motion::None, or
    // the budget gate degrading under frame pressure -- Retarget SNAPS and nothing is running,
    // so a check of e_.running() alone said "settled" while the layout still held the old
    // fraction. The pane then never appeared at all.
    //
    // That is the worst possible shape for a degradation path: it failed precisely when the
    // system was already struggling, and it failed by disappearing rather than by being abrupt.
    // Comparing against the fraction the last layout actually used covers both cases, and it is
    // the same thing Split and Either answer.
    bool Animating() const override { return e_.running() || e_.value() != applied_; }

private:
    Binding<bool> shown_;
    Desc c_;
    Transition t_;
    Transition eff_;
    bool affordable_ = true, eff_none_ = false;
    Ease e_;
    float applied_ = -1;
    Size nat_{};
    float want_ = 0;
};

}  // namespace

// ---- columns ----------------------------------------------------------------------------------

// The column rule, in one function, because the header, the cells and the hit test all have to
// agree about where a column is -- and because this IS the fix for the loudest defect in Atlas
// today, so it belongs somewhere a test can call without a window.
//
// Three steps, in this order:
//   1. Drop every column whose `visible_from` is wider than the list. A narrow window shows
//      Name and Size; it does not show a sixth of a Modified.
//   2. Give each remaining column its natural width. If they do not fit, take the flexible ones
//      down to their floors, and then DROP from the right until the rest fit whole. A column is
//      never clipped to make room, which is what "cut off mid-value" was.
//   3. Share the slack among the flexible columns in proportion to `flex`. If nothing flexes the
//      slack stays empty, which is honest: no column pretends to be wider than it is.
// The first column is never dropped -- a listing with no names is not a listing -- so it is the
// one that may be narrower than its floor, and its text elides.
std::vector<float> SolveColumns(const Rows* rows, float avail) {
    const int n = rows ? rows->Columns() : 0;
    std::vector<float> w((size_t)std::max(n, 0), 0.0f);
    if (n <= 0) return w;
    std::vector<ColumnSpec> sp((size_t)n);
    std::vector<bool> show((size_t)n, false);
    for (int i = 0; i < n; i++) {
        sp[(size_t)i] = rows->Column(i);
        show[(size_t)i] = i == 0 || sp[(size_t)i].visible_from <= avail;
    }
    auto total = [&](bool floors) {
        float t = 0;
        for (int i = 0; i < n; i++) {
            if (!show[(size_t)i]) continue;
            const ColumnSpec& c = sp[(size_t)i];
            t += (floors && c.flex > 0) ? std::min(c.width, c.min) : c.width;
        }
        return t;
    };
    if (total(false) > avail) {
        // The flexible columns give first, down to their floors.
        if (total(true) > avail) {
            for (int i = n - 1; i > 0; i--) {
                if (!show[(size_t)i]) continue;
                show[(size_t)i] = false;
                if (total(true) <= avail) break;
            }
        }
    }
    float fixed = 0, flex_sum = 0, flex_floor = 0;
    for (int i = 0; i < n; i++) {
        if (!show[(size_t)i]) continue;
        const ColumnSpec& c = sp[(size_t)i];
        if (c.flex > 0) {
            flex_sum += c.flex;
            flex_floor += std::min(c.width, c.min);
        } else {
            fixed += c.width;
        }
    }
    const float slack = avail - fixed - flex_floor;
    for (int i = 0; i < n; i++) {
        if (!show[(size_t)i]) continue;
        const ColumnSpec& c = sp[(size_t)i];
        if (c.flex > 0 && flex_sum > 0)
            w[(size_t)i] = std::max(0.0f, std::min(c.width, c.min) +
                                              std::max(0.0f, slack) * (c.flex / flex_sum));
        else
            w[(size_t)i] = c.width;
    }
    // Nothing flexes and the fixed columns still overflow: only the first column is left to
    // give, and it gives rather than painting over its neighbour or over the next pane.
    float sum = 0;
    for (int i = 0; i < n; i++) sum += w[(size_t)i];
    if (sum > avail && w[0] > 0) w[0] = std::max(0.0f, w[0] - (sum - avail));
    return w;
}

// ---- classification ----------------------------------------------------------------------------

// From the EXTENSION and directory-ness, which is all a listing has before a stat lands. MIME
// here would mean sniffing content, and content sniffing is a read of a file nobody asked to
// open. Decision 0019's rule: the cheap honest signal, and never imply more than is known.
IconSpec IconFromName(const std::string& name, bool dir) {
    IconSpec sp;
    if (dir) {
        sp.kind = IconKind::Folder;
        // The special folders, by their XDG names and their English fallbacks. Matched on the
        // LEAF name, so any Pictures directory gets the mark, which is what makes the mark
        // information rather than a reward for being in $HOME.
        std::string leaf = name;
        const size_t sl = leaf.find_last_of('/');
        if (sl != std::string::npos) leaf = leaf.substr(sl + 1);
        std::string low;
        for (char c : leaf) low += (char)tolower((unsigned char)c);
        if (low == "home") sp.mark = IconMark::Home;
        else if (low == "desktop") sp.mark = IconMark::Desktop;
        else if (low == "documents") sp.mark = IconMark::Documents;
        else if (low == "downloads") sp.mark = IconMark::Downloads;
        else if (low == "pictures") sp.mark = IconMark::Pictures;
        else if (low == "music") sp.mark = IconMark::Music;
        else if (low == "videos") sp.mark = IconMark::Videos;
        else if (low == "trash") sp.mark = IconMark::Trash;
        if (!leaf.empty() && leaf[0] == '.') sp.dimmed = true;
        return sp;
    }
    if (!name.empty() && name[0] == '.') sp.dimmed = true;
    const size_t d = name.find_last_of('.');
    if (d == std::string::npos || d == 0 || d + 1 >= name.size()) {
        sp.kind = IconKind::Generic;
        return sp;
    }
    std::string e = name.substr(d + 1);
    for (char& c : e) c = (char)tolower((unsigned char)c);
    static const char* doc[] = {"txt", "md", "rst", "pdf", "doc", "docx", "odt", "rtf", "html",
                                "htm", "tex", "epub", nullptr};
    static const char* code[] = {"c", "h", "cc", "cpp", "hpp", "cxx", "rs", "go", "py", "js",
                                 "ts", "tsx", "jsx", "java", "kt", "swift", "sh", "bash", "fish",
                                 "zsh", "rb", "lua", "toml", "json", "yaml", "yml", "xml", "ini",
                                 "cfg", "cmake", "mk", "make", "nix", "sql", nullptr};
    static const char* img[] = {"png", "jpg", "jpeg", "gif", "svg", "webp", "bmp", "ppm", "tiff",
                                "tif", "heic", "avif", "ico", nullptr};
    static const char* aud[] = {"mp3", "flac", "ogg", "oga", "wav", "aac", "m4a", "opus", "mid",
                                nullptr};
    static const char* vid[] = {"mp4", "mkv", "webm", "mov", "avi", "m4v", nullptr};
    static const char* arc[] = {"zip", "gz", "xz", "bz2", "tar", "tgz", "zst", "7z", "rar", "rpm",
                                "deb", nullptr};
    static const char* exe[] = {"so", "a", "o", "ko", "exe", "appimage", nullptr};
    struct Table { const char** ext; IconKind kind; };
    const Table tables[] = {{doc, IconKind::Document}, {code, IconKind::Code},
                            {img, IconKind::Image},    {aud, IconKind::Audio},
                            {vid, IconKind::Video},    {arc, IconKind::Archive},
                            {exe, IconKind::Executable}};
    for (const Table& t : tables)
        for (const char** p = t.ext; *p; p++)
            if (e == *p) { sp.kind = t.kind; return sp; }
    sp.kind = IconKind::Generic;
    return sp;
}

bool IconVectorOk(const std::string& svg_path) {
    VecIcon v;
    return svg_read(svg_path, &v);
}

std::shared_ptr<const IconVectorData> ParseIconVector(const std::string& svg) {
    auto parsed = std::make_shared<IconVectorData>();
    if (!svg_parse(svg, parsed.get())) return {};
    return parsed;
}

// The default for any Rows: the first cell's text, with the trailing '/' that meant "directory"
// before IconSpec existed kept as its input. That is what lets every existing source go on
// working without growing a field.
IconSpec Rows::Icon(int row) const {
    std::string name = Cell(row, 0).text;
    const bool dir = !name.empty() && name.back() == '/';
    if (dir) name.pop_back();
    return IconFromName(name, dir);
}

size_t IconsRasterised() { return icons_cache().rasterised; }

// ---- Tree -------------------------------------------------------------------------------------

class TreeNode : public Node {
public:
    const char* Role() const override { return "tree"; }
    TreeNode(TreeSource* src, Binding<std::string> sel) : src_(src), sel_(std::move(sel)) {
        sel_.attach(this);
    }

    Size Measure(const Env& e, Constraints c) override {
        // 26 at the base size of 13, which is the sidebar row of docs/atlas-design.md 2.3, and
        // whole pixels for the same reason the list's row is.
        row_h_ = std::round(text_h(e) + e.unit);
        unit_ = e.unit;
        return Size{c.max_w >= 0 ? c.max_w : 200, c.max_h >= 0 ? c.max_h : 300};
    }

    void Draw(au_surface* s, const Env& e) override {
        unit_ = e.unit;
        const Transition tree_transition = e.motion.resolve(
            Transition{Motion::Reveal, 170, Curve::EaseOut}, MotionCategory::Directory);
        const bool animate_tree = tree_transition.motion != Motion::None && tree_transition.ms > 0;
        if (!animate_tree) reveal_.clear();
        au_fill_rect(s, frame.box(), e.sidebar);
        // No ring around the pane. A frame drawn on focus is a box the design does not have
        // (check C3.5); which pane has the keyboard is said by the selection's own colour, and
        // by the ring on the cursor row below.
        // Rebuilt here and not in Measure: the flattening asks the source for children, and the
        // tree's own size does not depend on the answer. Rebuilding in Measure would ask on
        // every layout pass instead of only when something actually opened or closed.
        ensure();

        au_clip_set(s, frame.box());
        const int vis = visible();
        const int first = std::max(0, std::min(top_, std::max(0, (int)flat_.size() - 1)));
        const int last = std::min((int)flat_.size() - 1, first + vis);
        for (int i = first; i <= last; i++) {
            const Row& r = flat_[i];
            float ry = frame.y + (i - first) * row_h_;
            float reveal_x = 0.0f;
            if (animate_tree) {
                if (auto it = reveal_.find(r.id); it != reveal_.end()) {
                    const auto now = std::chrono::steady_clock::now();
                    if (now < it->second) {
                        // A stagger timestamp is the start of this row's transition. Keep later
                        // rows settled until their turn instead of showing them at the fully
                        // offset starting position while the preceding rows animate.
                        reveal_running_ = true;
                        const float reveal_y = std::min(10.0f, row_h_ * 0.42f);
                        ry += reveal_y;
                        reveal_x = -std::min(9.0f, unit_ * 0.9f);
                    } else {
                    const float elapsed = std::chrono::duration<float, std::milli>(
                        now - it->second).count();
                    const float progress = std::clamp(elapsed / tree_transition.ms, 0.0f, 1.0f);
                    const float eased = 1.0f - std::pow(1.0f - progress, 3.0f);
                    ry += (1.0f - eased) * std::min(10.0f, row_h_ * 0.42f);
                    reveal_x = -(1.0f - eased) * std::min(9.0f, unit_ * 0.9f);
                    if (progress < 1.0f) reveal_running_ = true;
                    else reveal_.erase(it);
                    }
                }
            }
            // A section header is a label, not a row: no fill, no hover, no selection, and the
            // keyboard steps over it. One widget then draws a sidebar with "Places" and
            // "Filesystem" in it, which two stacked widgets could not do -- they would scroll
            // apart from each other.
            if (r.section) {
                const float sx = frame.x + e.unit * 1.5f + reveal_x;
                if (i == drop_row_) {
                    const au_rect target{frame.x + 2, ry, frame.x + frame.w - 3, ry + row_h_ - 1};
                    au_fill_round_rect(s, target, 6, 6, e.hover);
                    au_stroke_round_rect(s, target, 6, 6, e.accent, 1.5f);
                }
                au_clip_set(s, au_rect{sx, ry, frame.x + frame.w - 2, ry + row_h_ - 1});
                // A translucent sidebar can sit over bright desktop imagery. Keep its section
                // labels at primary ink so the glass mode preserves the design's contrast floor.
                const au_color section_ink = e.sidebar.a < 255 ? e.fg : e.dim;
                const std::string label = visible_text_controls(r.label);
                au_text_draw(s, e.font, e.size * 0.85f, label.c_str(), -1, sx,
                             ry + row_h_ * 0.78f, section_ink);
                au_clip_reset(s);
                if (i == drop_row_ && r.id == "__atlas_places") {
                    const char* hint = "Add folder";
                    const float hw = au_text_width(e.font, e.size - 2, hint, -1);
                    au_text_draw(s, e.font, e.size - 2, hint, -1,
                                 frame.x + frame.w - e.unit - hw,
                                 ry + row_h_ * 0.78f, e.accent);
                }
                continue;
            }
            const bool is_sel = sel_.get_or(std::string()) == r.id;
            // Inset 6 horizontally and 1 vertically, radius 6 (3.3). Three states, three
            // pictures: which fill says whether this pane has the keyboard, and a ring with no
            // fill is the cursor with nothing selected.
            const au_rect in{frame.x + 6 + reveal_x, ry + 1,
                             frame.x + frame.w - 7 + reveal_x, ry + row_h_ - 2};
            const bool cursor = i == cur_ && focused_;
            // One table answers the six states (8.5). Which fill says whether this pane has the
            // keyboard, and a ring with no fill is the cursor with nothing selected, fall out of
            // ResolveSkin rather than being re-derived here.
            const VState vs = is_sel ? (focused_ ? VState::SelectedFocused : VState::Selected)
                             : !r.enabled ? VState::Disabled
                             : (i == hover_ && !(cursor && halo_)) ? VState::Hover
                                                                   : VState::Normal;
            const ControlSkin skin = ResolveSkin(e, vs);
            if (skin.fill.a) au_fill_round_rect(s, in, 6, 6, skin.fill);
            // The keyboard cursor, distinct from the selection. They are usually the same row;
            // they come apart when the app sets the selection from elsewhere, and a tree that
            // showed only one of them would lose the user's place.
            if (cursor && (halo_ || !is_sel)) draw_halo(s, in, 6, skin.ring, e.sidebar);

            const float ind = frame.x + e.unit * 1.5f + r.depth * e.unit * 2 + reveal_x;
            const au_color ink = skin.ink;   // fg normally, accent-ink on the focused selection, dim3 disabled
            // A flat item has no chevron and no children: Places are destinations, the
            // Filesystem is a tree, and one widget draws both.
            if (r.expandable && !r.flat) {
                const bool is_open = open_.count(r.id) != 0;
                float chevron_progress = is_open ? 1.0f : 0.0f;
                auto& motion = chevron_motion_[r.id];
                const auto now = std::chrono::steady_clock::now();
                if (!animate_tree) {
                    motion.from = motion.to = chevron_progress;
                    motion.at = now;
                    motion.initialized = true;
                } else if (!motion.initialized) {
                    motion.from = motion.to = chevron_progress;
                    motion.at = now;
                    motion.initialized = true;
                } else {
                    const float elapsed = std::chrono::duration<float, std::milli>(now - motion.at).count();
                    const float t = std::clamp(elapsed / tree_transition.ms, 0.0f, 1.0f);
                    const float eased = 1.0f - std::pow(1.0f - t, 3.0f);
                    if (std::abs(motion.to - chevron_progress) > 0.001f) {
                        motion.from += (motion.to - motion.from) * eased;
                        motion.to = chevron_progress;
                        motion.at = now;
                    }
                    const float p = std::clamp(elapsed / tree_transition.ms, 0.0f, 1.0f);
                    const float ease = 1.0f - std::pow(1.0f - p, 3.0f);
                    chevron_progress = motion.from + (motion.to - motion.from) * ease;
                    if (p < 1.0f && motion.from != motion.to) reveal_running_ = true;
                }
                chevron(s, ind + e.unit * 0.5f, ry + row_h_ * 0.5f, chevron_progress,
                        is_sel && focused_ ? ink : e.dim);
            }
            const float tx = ind + e.unit * 1.5f;
            // A note is right-aligned at the small size, so the label is clipped before it rather
            // than allowed to run under it. Measured with the same face and size it is drawn at.
            const std::string label = visible_text_controls(r.label);
            const std::string note = visible_text_controls(r.note);
            const float note_w = note.empty() ? 0.0f : au_text_width(e.font, e.size - 2, note.c_str(), -1) + e.unit;
            au_clip_set(s, au_rect{tx, ry, frame.x + frame.w - 2 - note_w, ry + row_h_ - 1});
            // Never bold on selection: a bolder label changes its width, so the row's text
            // would shift as the selection moved over it (3.1).
            au_text_draw(s, e.font, e.size, label.c_str(), -1, tx, ry + row_h_ * 0.74f, ink);
            au_clip_reset(s);
            if (!note.empty()) {
                const float nx = std::max(tx, frame.x + frame.w - e.unit - (note_w - e.unit));
                au_clip_set(s, au_rect{nx, ry, frame.x + frame.w - 2, ry + row_h_ - 1});
                au_text_draw(s, e.font, e.size - 2, note.c_str(), -1, nx, ry + row_h_ * 0.74f, e.dim);
                au_clip_reset(s);
            }
            // A node whose children are not here yet says so, rather than looking like a leaf.
            if (r.expandable && open_.count(r.id) && pending_.count(r.id))
                au_text_draw(s, e.font, e.size - 2, "...", -1, frame.x + frame.w - e.unit * 2,
                             ry + row_h_ * 0.74f, e.dim);
        }
        if (drop_row_ >= first && drop_row_ <= last) {
            const float ry = frame.y + (drop_row_ - first) * row_h_;
            au_stroke_rect(s, au_rect{frame.x + 1, ry, frame.x + frame.w - 2, ry + row_h_ - 1},
                           e.accent, 2);
        }
        sb_.set(frame, (int)flat_.size(), vis, first);
        sb_.draw(s, e);
        au_clip_reset(s);
    }

    int TickMs() const override {
        const bool spring_pending = !drop_hover_id_.empty() && drop_hover_id_ != drop_opened_id_ &&
                                    !open_.count(drop_hover_id_);
        return reveal_running_ || (drop_active_ && (drop_edge_ || spring_pending)) ? 16 : 0;
    }
    Node* HitTest(float x, float y) override { return frame.has(x, y) ? this : nullptr; }
    bool CanFocus() const override { return true; }
    void OnFocus(bool g) override { focused_ = g; whole_ = true; }

    // The row under the pointer, and the two rows the window repaints when it changes. A
    // section header never hovers: there is nothing to click.
    bool OnHoverAt(float x, float y) override {
        (void)x;
        ensure();
        const int i = top_ + (int)((y - frame.y) / row_h_);
        const int to = (i >= 0 && i < (int)flat_.size() && !flat_[(size_t)i].section) ? i : -1;
        if (to == hover_) return false;
        dirty_rows_.push_back(hover_);
        dirty_rows_.push_back(to);
        hover_ = to;
        return true;
    }
    void OnLeave() override {
        if (hover_ < 0) return;
        dirty_rows_.push_back(hover_);
        hover_ = -1;
    }

    bool OnWheel(float dy) override {
        const int before = top_;
        top_ = Scroller::clamp(top_ + (dy > 0 ? 3 : -3), (int)flat_.size(), visible());
        if (top_ != before) whole_ = true;
        return top_ != before;
    }

    void OnDragTo(float, float y) override {
        if (!sb_.dragging) return;
        const int to = sb_.drag(y, (int)flat_.size(), visible(), top_);
        if (to != top_) { top_ = to; whole_ = true; }
    }
    void OnRelease(bool) override { sb_.dragging = false; }

    void OnPressAt(float x, float y, int clicks) override {
        ensure();
        if (sb_.hit(x, y)) {
            const int to = sb_.press(y, (int)flat_.size(), visible(), top_);
            if (to != top_) { top_ = to; whole_ = true; }
            return;
        }
        const int i = top_ + (int)((y - frame.y) / row_h_);
        if (i < 0 || i >= (int)flat_.size()) return;
        halo_ = false;                               // a pointer press puts the halo away
        if (flat_[(size_t)i].section) return;        // a heading is not a row to press
        if (!flat_[(size_t)i].enabled) return;       // a disabled row says why in its note; it is not pressed
        cur_ = i;
        const Row& r = flat_[i];
        // Hitting the twisty toggles without selecting. Clicking the row selects. These are
        // different intents -- "show me what is in there" is not "go there" -- and a tree that
        // conflates them navigates every time someone peeks.
        const float tw = frame.x + unit_ * 1.5f + r.depth * unit_ * 2 + unit_ * 1.5f;
        if (r.expandable && !r.flat && x < tw) {
            toggle(i);
            return;
        }
        select(i);
        if (clicks >= 2 && on_act_) on_act_(r.id);
    }

    bool OnContext(float x, float y) override {
        ensure();
        const int i = top_ + (int)((y - frame.y) / row_h_);
        if (i < 0 || i >= (int)flat_.size()) return false;
        const Row& r = flat_[(size_t)i];
        if (r.section || !r.enabled) return false;
        dirty_rows_.push_back(cur_);
        dirty_rows_.push_back(i);
        cur_ = i;                         // show which row the menu belongs to, without navigating
        halo_ = false;
        if (on_context_) on_context_(r.id, x, y);
        return true;
    }

    bool OnKey(const au_key& k) override {
        if (!k.pressed) return false;
        halo_ = true;                                // keyboard navigation shows the halo
        ensure();
        const int n = (int)flat_.size();
        if (n == 0) return false;
        // Nothing selected yet is -1, and each key decides what that means for itself rather
        // than being clamped to 0 up front: clamping first made the FIRST Down land on row one,
        // because it then incremented a cursor that had already been moved to row zero.
        const int cur = cur_;
        const int from = cur < 0 ? 0 : cur;
        switch (k.raw_char) {
            case 0x1e: move(cur <= 0 ? 0 : cur - 1); return true;                  // up
            case 0x1f: move(cur < 0 ? 0 : std::min(n - 1, cur + 1)); return true;  // down
            case 0x0b: move(std::max(0, from - visible())); return true;           // page up
            case 0x0c: move(std::min(n - 1, from + visible())); return true;       // page down
            case 0x01: move(0); return true;                                       // home
            case 0x04: move(n - 1); return true;                                   // end
            case 0x1d: {                                                           // right
                if (cur < 0) { move(0); return true; }
                const Row& r = flat_[cur];
                if (r.expandable && !open_.count(r.id)) { toggle(cur); return true; }
                if (cur + 1 < n && flat_[cur + 1].depth > r.depth) { move(cur + 1); return true; }
                // Nothing to open and nowhere further in: DECLINE, so the window can move focus
                // out of the sidebar and into the pane beside it. Swallowing it here is what
                // makes a tree a place you can get into and not out of.
                return false;
            }
            case 0x1c: {                                                           // left
                if (cur < 0) { move(0); return true; }
                const Row& r = flat_[cur];
                if (r.expandable && open_.count(r.id)) { toggle(cur); return true; }
                // Climbing to the parent is the part people use. Walking BACK through the flat
                // rows finds it without asking the source, which is right: the flattening
                // already knows the shape, and TreeSource::Parent is only for a reveal from
                // outside, where there is no row to walk back from.
                for (int i = cur - 1; i >= 0; i--)
                    if (flat_[i].depth < r.depth) { move(i); return true; }
                return false;        // at the root with nothing to collapse: let focus leave
            }
            case 0x0a:
            case 0x0d:
                if (cur >= 0 && flat_[cur].enabled && on_act_) on_act_(flat_[cur].id);
                return true;
            default: break;
        }
        return false;
    }

    bool DamageHint(std::vector<Rect>* out) override {
        if (whole_) { whole_ = false; return false; }
        if (dirty_rows_.empty()) return false;
        for (int row : dirty_rows_) {
            if (row < top_ || row >= top_ + visible()) continue;
            out->push_back(Rect{frame.x, frame.y + (row - top_) * row_h_, frame.w, row_h_});
        }
        dirty_rows_.clear();
        return true;
    }

    void SetSelectHandler(std::function<void(const std::string&)> f) { on_sel_ = std::move(f); }
    void SetActivateHandler(std::function<void(const std::string&)> f) { on_act_ = std::move(f); }
    void SetContextHandler(std::function<void(const std::string&, float, float)> f) {
        on_context_ = std::move(f);
    }
    // Re-ask the source on the next frame. Keeps top_/cur_/sel_; the caller repaints.
    void Invalidate() { flat_valid_ = false; whole_ = true; }
    void SetDropHandler(std::function<bool(const std::string&, const DragData&)> f,
                        std::function<bool(const std::string&)> can_drop) {
        on_drop_ = std::move(f);
        can_drop_ = std::move(can_drop);
    }

    // The sidebar is the other half of a file manager's drag: dragging into a folder you can
    // see but are not inside is most of what dragging is FOR.
    bool CanAcceptDrop(const DragData& d) const override {
        return on_drop_ && d.mime == "text/uri-list";
    }

    void OnDropHover(float x, float y, bool inside) override {
        (void)x;
        const int row = inside ? row_at(y) : -1;
        int r = -1;
        std::string id;
        if (accepts_drop_target(row)) { r = row; id = flat_[(size_t)row].id; }
        if (id != drop_hover_id_) {
            drop_hover_id_ = id;
            drop_hover_since_ = inside ? std::chrono::steady_clock::now()
                                       : std::chrono::steady_clock::time_point{};
            drop_opened_id_.clear();
        }
        drop_y_ = y;
        drop_edge_ = inside && (y < frame.y + 28 || y >= frame.y + frame.h - 28);
        if (r == drop_row_ && inside == drop_active_) return;
        drop_row_ = r;
        drop_active_ = inside;
        whole_ = true;
    }

    bool OnDrop(float x, float y, const DragData& d) override {
        (void)x;
        ensure();
        const int r = row_at(y);
        drop_row_ = -1;
        whole_ = true;
        if (!on_drop_ || !accepts_drop_target(r)) return false;
        return on_drop_(flat_[r].id, d);
    }

    void OnTick() override {
        reveal_running_ = false;
        ensure();
        if (drop_edge_) {
            const int max_top = std::max(0, (int)flat_.size() - visible());
            const int next = std::clamp(top_ + (drop_y_ < frame.y + 28 ? -1 : 1), 0, max_top);
            if (next != top_) { top_ = next; whole_ = true; }
        }
        if (!drop_hover_id_.empty() && drop_hover_id_ != drop_opened_id_ &&
            std::chrono::steady_clock::now() - drop_hover_since_ >= timing::kGallerySpringOpenDelay) {
            // Consume this hover dwell even when the row is a leaf or vanished while an async
            // refresh rebuilt the tree. Otherwise spring_pending keeps requesting frames forever
            // for a destination that can never open.
            const std::string hovered_id = drop_hover_id_;
            drop_opened_id_ = hovered_id;
            for (int i = 0; i < (int)flat_.size(); ++i) {
                const Row& row = flat_[(size_t)i];
                if (row.id == hovered_id && row.expandable && !open_.count(row.id)) {
                    toggle(i);
                    break;
                }
            }
        }
    }

    int row_at(float y) const {
        const int i = top_ + (int)((y - frame.y) / row_h_);
        return (i >= 0 && i < (int)flat_.size()) ? i : -1;
    }

    bool accepts_drop_target(int row) const {
        if (row < 0 || row >= (int)flat_.size()) return false;
        const Row& target = flat_[(size_t)row];
        if (!target.enabled) return false;
        if (can_drop_) return can_drop_(target.id);
        return !target.section;
    }

    // Expand down to `id` and select it. The chain is collected from the source's Parent and
    // opened from the top, because opening a node is what makes its children askable at all.
    void RevealId(const std::string& id) {
        if (id.empty()) return;
        std::vector<std::string> chain;
        for (std::string p = src_->Parent(id); !p.empty() && chain.size() < 64;
             p = src_->Parent(p))
            chain.push_back(p);
        for (size_t i = chain.size(); i-- > 0;) open_.insert(chain[i]);
        flat_valid_ = false;
        whole_ = true;
        rebuild();
        if (sel_.live()) sel_.set(id);
        for (size_t i = 0; i < flat_.size(); i++)
            if (flat_[i].id == id) { cur_ = (int)i; show(cur_); break; }
    }

    // These flatten first if the flattening is stale. Reading "what is showing" must not depend
    // on a Draw having happened: an accessibility consumer asking before the first frame, or
    // between an expand and the next frame, would otherwise get the previous answer.
    int row_count() {
        ensure();
        return (int)flat_.size();
    }
    int cursor() const { return cur_; }
    std::string row_id(int i) {
        ensure();
        return i >= 0 && i < (int)flat_.size() ? flat_[i].id : std::string();
    }
    int row_depth(int i) {
        ensure();
        return i >= 0 && i < (int)flat_.size() ? flat_[i].depth : -1;
    }

private:
    struct Row {
        std::string id, label;
        int depth = 0;
        bool expandable = false;
        bool section = false;
        bool flat = false;
        bool enabled = true;
        std::string note;
    };

    int visible() const { return std::max(1, (int)(frame.h / row_h_)); }

    void ensure() {
        if (!flat_valid_) rebuild();
    }

    void move(int to) {
        if (to == cur_ || to < 0 || to >= (int)flat_.size()) return;
        // A heading is not a stop. Step past it in the direction of travel, so Down from the
        // last Place lands on the first Filesystem row and not on the word "Filesystem".
        const int dir = to > cur_ ? 1 : -1;
        while (to >= 0 && to < (int)flat_.size() && flat_[(size_t)to].section) to += dir;   // disabled rows are cursor-reachable
        if (to < 0 || to >= (int)flat_.size() || to == cur_) return;
        dirty_rows_.push_back(cur_);
        dirty_rows_.push_back(to);
        cur_ = to;
        show(to);
        select(to);
    }

    void select(int i) {
        if (i < 0 || i >= (int)flat_.size() || flat_[(size_t)i].section || !flat_[(size_t)i].enabled) return;
        dirty_rows_.push_back(i);
        cur_ = i;
        const std::string& id = flat_[i].id;
        if (sel_.get_or(std::string()) == id) return;
        if (sel_.live()) sel_.set(id);
        if (on_sel_) on_sel_(id);
    }

    void show(int i) {
        const int before = top_;
        if (i < top_) top_ = i;
        else if (i >= top_ + visible()) top_ = i - visible() + 1;
        if (top_ != before) whole_ = true;      // it scrolled: every row moved
    }

    void toggle(int i) {
        const std::string id = flat_[i].id;
        if (open_.count(id)) open_.erase(id);
        else open_.insert(id);
        flat_valid_ = false;
        whole_ = true;                          // rows below it all moved
        rebuild();
        // Keep the cursor on the row the user acted on, which after a collapse may have moved.
        for (size_t j = 0; j < flat_.size(); j++)
            if (flat_[j].id == id) { cur_ = (int)j; break; }
    }

    void chevron(au_surface* s, float cx, float cy, float progress, au_color c) {
        const float r = std::max(3.0f, unit_ * 0.33f);
        // Rotate the disclosure mark from right (closed) to down (open), with its
        // centre fixed so expanding a folder never makes the glyph jump.
        const float angle = std::clamp(progress, 0.0f, 1.0f) * 1.57079632679f;
        const float cs = std::cos(angle), sn = std::sin(angle);
        auto point = [&](float x, float y) {
            return std::pair<float, float>{cx + x * cs - y * sn, cy + x * sn + y * cs};
        };
        auto [x0, y0] = point(-r * 0.5f, -r);
        auto [x1, y1] = point(r * 0.5f, 0);
        auto [x2, y2] = point(-r * 0.5f, r);
        au_stroke_line(s, x0, y0, x1, y1, c, 1.5f);
        au_stroke_line(s, x1, y1, x2, y2, c, 1.5f);
    }

    void rebuild() {
        std::set<std::string> previous;
        for (const Row& row : flat_) if (!row.id.empty()) previous.insert(row.id);
        flat_.clear();
        pending_.clear();
        flat_valid_ = true;
        walk(std::string(), 0);
        const auto now = std::chrono::steady_clock::now();
        int stagger = 0;
        std::set<std::string> present;
        for (const Row& row : flat_) {
            if (row.id.empty() || row.section) continue;
            present.insert(row.id);
            if (!previous.count(row.id)) {
                reveal_[row.id] = now + (timing::kTreeRevealStagger * std::min(stagger++, 8));
            }
        }
        for (auto it = reveal_.begin(); it != reveal_.end();) {
            if (!present.count(it->first)) it = reveal_.erase(it); else ++it;
        }
        if (cur_ >= (int)flat_.size()) cur_ = (int)flat_.size() - 1;
    }

    void walk(const std::string& id, int depth) {
        // Two caps, and both are reachable by accident rather than by malice: a symlink loop
        // makes a path tree infinitely deep, and a directory of directories makes it wide. A
        // widget that hangs on either is worse than one that stops drawing.
        if (depth > 32 || flat_.size() > 20000) return;
        std::vector<TreeItem> kids;
        if (!src_->Children(id, &kids)) {
            if (!id.empty()) pending_.insert(id);
            return;
        }
        for (const TreeItem& k : kids) {
            Row r;
            r.id = k.id;
            r.label = k.label;
            r.depth = depth;
            r.expandable = k.expandable && !k.flat && !k.section;
            r.section = k.section;
            r.flat = k.flat;
            r.enabled = k.enabled;
            r.note = k.note;
            flat_.push_back(r);
            // A flat item is a destination and a section is a heading: neither is ever asked
            // for children, which is the whole cost bargain of the tree kept for both.
            if (r.expandable && open_.count(k.id)) walk(k.id, depth + 1);
        }
    }

    TreeSource* src_;
    Binding<std::string> sel_;
    std::vector<Row> flat_;
    std::set<std::string> open_, pending_;
    std::map<std::string, std::chrono::steady_clock::time_point> reveal_;
    struct ChevronMotion {
        float from = 0.0f, to = 0.0f;
        std::chrono::steady_clock::time_point at{};
        bool initialized = false;
    };
    std::map<std::string, ChevronMotion> chevron_motion_;
    std::vector<int> dirty_rows_;
    std::function<void(const std::string&)> on_sel_, on_act_;
    std::function<void(const std::string&, float, float)> on_context_;
    Scroller sb_;
    std::function<bool(const std::string&, const DragData&)> on_drop_;
    std::function<bool(const std::string&)> can_drop_;
    float row_h_ = 16, unit_ = 8;
    int top_ = 0, cur_ = -1, drop_row_ = -1, hover_ = -1;
    float drop_y_ = 0;
    std::string drop_hover_id_, drop_opened_id_;
    std::chrono::steady_clock::time_point drop_hover_since_{};
    bool drop_active_ = false, drop_edge_ = false;
    bool halo_ = true;        // the focus halo follows keyboard use; see Window::keyboard_driven
    bool focused_ = false, flat_valid_ = false, whole_ = true, reveal_running_ = false;
};

// ---- Split ------------------------------------------------------------------------------------

class SplitNode;

// The divider is a real focusable separator between its panes in the component tree. Keeping it
// distinct from the layout node gives keyboard and accessibility traversal a control that can be
// named, focused and adjusted without making the two pane containers pretend to be controls.
class SplitHandleNode : public Node {
public:
    explicit SplitHandleNode(SplitNode* owner) : owner_(owner) { name = "Resize panes"; }
    const char* Role() const override { return "separator"; }
    Size Measure(const Env&, Constraints) override { return Size{0, 0}; }
    void Draw(au_surface*, const Env&) override {}
    bool CanFocus() const override;
    void OnFocus(bool gained) override;
    void OnEnter() override;
    void OnLeave() override;
    int CursorAt(float x, float y) const override;
    void OnPressAt(float x, float y, int clicks) override;
    void OnDragTo(float x, float y) override;
    void OnRelease(bool) override;
    bool OnKey(const au_key& key) override;

private:
    SplitNode* owner_;
};

// Two panes and a divider the user drags.
//
// Relayout is driven through Animating(), which is not a borrowed mechanism but exactly the one
// this needs: Animating means "my size is part of the layout and it changed, lay out again", and
// a dragged divider is that statement. The window already lays out before drawing when anything
// answers true, so the new ratio shows in the SAME frame as the drag, and setting the ratio from
// outside the widget works for free -- which is what makes `ratio` being the app's State honest
// rather than decorative.
class SplitNode : public Node {
public:
    SplitNode(Desc a, Desc b, Binding<float> r, bool vert, SplitOpts o)
        : a_(std::move(a)), b_(std::move(b)), r_(std::move(r)),
          handle_(std::make_shared<SplitHandleNode>(this)), vert_(vert), o_(o) {
        r_.attach(this);
    }

    Size Measure(const Env& e, Constraints c) override {
        unit_ = e.unit;
        div_ = std::max(2.0f, o_.thickness * e.unit);
        const Constraints in = shrink(c);
        // A split divides the space it is GIVEN. With no constraint on the main axis there is
        // nothing to take a fraction of, so it falls back to a size rather than asking its
        // children and inventing a ratio from their natural sizes -- which would make the
        // divider jump the first time a pane's content changed.
        const float main = vert_ ? (in.max_h >= 0 ? in.max_h : 300) : (in.max_w >= 0 ? in.max_w : 400);
        const float cross = vert_ ? in.max_w : in.max_h;
        geom(main);
        // Each child measured once, at the main size it will actually be placed at: a pane that
        // wraps text must wrap to its own width, not to the split's.
        a_->Measure(e, vert_ ? Constraints{cross, ma_} : Constraints{ma_, cross});
        b_->Measure(e, vert_ ? Constraints{cross, mb_} : Constraints{mb_, cross});
        applied_ = raw();
        return vert_ ? Size{(cross >= 0 ? cross : 400) + pad.l + pad.r, main + pad.t + pad.b}
                     : Size{main + pad.l + pad.r, (cross >= 0 ? cross : 300) + pad.t + pad.b};
    }

    void Place(Rect r) override {
        frame = r;
        const Rect in = inner();
        geom(vert_ ? in.h : in.w);
        a_->parent = this;
        b_->parent = this;
        handle_->parent = this;
        if (vert_) {
            a_->Place(Rect{in.x, in.y, in.w, ma_});
            dv_ = Rect{in.x, in.y + ma_, in.w, div_};
            handle_->Place(grab());
            b_->Place(Rect{in.x, in.y + ma_ + div_, in.w, mb_});
        } else {
            a_->Place(Rect{in.x, in.y, ma_, in.h});
            dv_ = Rect{in.x + ma_, in.y, div_, in.h};
            handle_->Place(grab());
            b_->Place(Rect{in.x + ma_ + div_, in.y, mb_, in.h});
        }
    }

    void Draw(au_surface* s, const Env& e) override {
        unit_ = e.unit;
        a_->Draw(s, e);
        b_->Draw(s, e);
        au_fill_rect(s, dv_.box(), (hot_ || drag_) ? e.accent : e.surface_hi);
        // The grip: three marks at the middle of the divider. There is no cursor change to
        // discover the gesture with, so the divider has to say what it is.
        const float cx = dv_.x + dv_.w * 0.5f, cy = dv_.y + dv_.h * 0.5f;
        const float step = std::max(3.0f, unit_ * 0.4f);
        for (int i = -1; i <= 1; i++) {
            const float gx = vert_ ? cx + i * step * 2 : cx;
            const float gy = vert_ ? cy : cy + i * step * 2;
            au_fill_round_rect(s, au_rect{gx - 1, gy - 1, gx + 1, gy + 1}, 1, 1,
                               (hot_ || drag_) ? e.fg : e.dim);
        }
        if (handle_focused_) au_stroke_rect(s, dv_.box(), e.focus_ring, 1);
    }

    Node* HitTest(float x, float y) override {
        if (!frame.has(x, y)) return nullptr;
        // The divider wins inside its grab zone, which is wider than it is drawn: a 4 px target
        // is a target people miss, and missing it hits a pane instead, which moves a selection.
        if (handle_->frame.has(x, y)) return handle_.get();
        if (Node* n = a_->HitTest(x, y)) return n;
        if (Node* n = b_->HitTest(x, y)) return n;
        return nullptr;
    }
    int CursorAt(float x, float y) const override {
        if (!grab().has(x, y)) return AU_CURSOR_DEFAULT;
        return vert_ ? AU_CURSOR_RESIZE_VERTICAL : AU_CURSOR_RESIZE_HORIZONTAL;
    }

    void Children(std::vector<Node*>* out) override {
        out->push_back(a_.get());
        out->push_back(handle_.get());
        out->push_back(b_.get());
    }

    // The two panes and their handle are layout; the handle itself owns separator semantics.
    const char* Role() const override { return kRoleLayout; }

    void HandleFocus(bool gained) { handle_focused_ = gained; }
    void HandleHover(bool entered) { hot_ = entered && r_.writable(); }
    bool HandleCanFocus() const { return r_.writable(); }
    int HandleCursor(float x, float y) const {
        if (!r_.writable() || !grab().has(x, y)) return AU_CURSOR_DEFAULT;
        return vert_ ? AU_CURSOR_RESIZE_VERTICAL : AU_CURSOR_RESIZE_HORIZONTAL;
    }
    void BeginDrag(float x, float y, int clicks) {
        if (!r_.writable()) return;
        if (clicks >= 2) {
            // Collapse and restore. Remembering the old ratio is what makes this a toggle: a
            // collapse with no way back would be the one gesture on this widget that destroys
            // something, and it would be the easiest one to trigger by accident.
            drag_ = false;
            if (collapsed_) {
                set(restore_);
                collapsed_ = false;
            } else {
                restore_ = raw();
                set(0.0f);
                collapsed_ = true;
            }
            return;
        }
        drag_ = true;
        grab_at_ = vert_ ? y - dv_.y : x - dv_.x;
    }

    void DragTo(float x, float y) {
        if (!drag_) return;
        const Rect in = inner();
        const float avail = std::max(1.0f, (vert_ ? in.h : in.w) - div_);
        const float at = (vert_ ? y - in.y : x - in.x) - grab_at_;
        set(std::max(0.0f, std::min(1.0f, at / avail)));
        collapsed_ = false;
    }

    void EndDrag() { drag_ = false; }

    bool Adjust(const au_key& key) {
        if (!key.pressed || !r_.writable()) return false;
        int direction = 0;
        if (vert_) {
            if (key.raw_char == 0x1e) direction = -1;  // Up
            if (key.raw_char == 0x1f) direction = 1;   // Down
        } else {
            if (key.raw_char == 0x1c) direction = -1;  // Left
            if (key.raw_char == 0x1d) direction = 1;   // Right
        }
        if (!direction) return false;
        const float step = (key.mods & AU_MOD_SHIFT) ? 0.10f :
                           (key.mods & AU_MOD_CTRL) ? 0.01f : 0.025f;
        set(std::clamp(raw() + direction * step, 0.0f, 1.0f));
        collapsed_ = false;
        return true;
    }

    // The ratio changed since the last layout, so the layout is stale. `applied_` holds the RAW
    // value seen at layout time, not the clamped one: storing the clamp would leave the two
    // permanently unequal whenever a min kicked in, and the window would lay out every frame
    // forever.
    bool Animating() const override { return raw() != applied_; }

    float divider_pos() const { return vert_ ? dv_.y : dv_.x; }   // for tests

private:
    float raw() const { return r_.get_or(0.5f); }
    void set(float v) {
        if (r_.writable()) r_.set(v);
    }

    // The two main-axis sizes for a given total. One place decides this, so Measure and Place
    // cannot disagree about where the divider is -- which would put a pane's hit test and its
    // pixels in different places.
    void geom(float main) {
        const float avail = std::max(0.0f, main - div_);
        if (collapsed_) {
            ma_ = 0;
            mb_ = avail;
            return;
        }
        const float lo = std::min(o_.min_a * unit_, avail);
        float hi = std::max(lo, avail - o_.min_b * unit_);
        if (o_.max_a > 0) hi = std::max(lo, std::min(hi, o_.max_a * unit_));
        ma_ = std::max(lo, std::min(raw() * avail, hi));
        mb_ = avail - ma_;
    }

    Rect grab() const {
        const float s = o_.grab_slop;
        return vert_ ? Rect{dv_.x, dv_.y - s, dv_.w, dv_.h + 2 * s}
                     : Rect{dv_.x - s, dv_.y, dv_.w + 2 * s, dv_.h};
    }

    Desc a_, b_;
    Binding<float> r_;
    std::shared_ptr<SplitHandleNode> handle_;
    bool vert_;
    SplitOpts o_;
    Rect dv_;
    float unit_ = 8, div_ = 4, ma_ = 0, mb_ = 0, grab_at_ = 0;
    float applied_ = -1, restore_ = 0.5f;
    bool hot_ = false, drag_ = false, collapsed_ = false, handle_focused_ = false;
};

bool SplitHandleNode::CanFocus() const { return owner_->HandleCanFocus(); }
void SplitHandleNode::OnFocus(bool gained) { owner_->HandleFocus(gained); }
void SplitHandleNode::OnEnter() { owner_->HandleHover(true); }
void SplitHandleNode::OnLeave() { owner_->HandleHover(false); }
int SplitHandleNode::CursorAt(float x, float y) const { return owner_->HandleCursor(x, y); }
void SplitHandleNode::OnPressAt(float x, float y, int clicks) { owner_->BeginDrag(x, y, clicks); }
void SplitHandleNode::OnDragTo(float x, float y) { owner_->DragTo(x, y); }
void SplitHandleNode::OnRelease(bool) { owner_->EndDrag(); }
bool SplitHandleNode::OnKey(const au_key& key) { return owner_->Adjust(key); }

// ---- Ease -------------------------------------------------------------------------------------

// The curves, as one function of a value. Nothing else in the toolkit may shape a transition:
// an easing written at a call site is the thing that makes motion unexplorable later.
//
// There is no ease-IN for anything a person initiated: a slow start reads as the program
// hesitating. EaseInOut is here for motion the program begins by itself, which Phase 1 has none
// of and Phase 2's glass promotion will.
float curve_at(Curve c, float t) {
    if (t <= 0) return 0;
    if (t >= 1) return 1;
    switch (c) {
        case Curve::Linear: return t;
        case Curve::EaseInOut:
            return t < 0.5f ? 4 * t * t * t : 1 - (-2 * t + 2) * (-2 * t + 2) * (-2 * t + 2) / 2;
        case Curve::EaseOut:
        default: return 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t);   // cubic
    }
}

void Ease::target(float t, uint32_t ms) {
    if (t == want_ && running_) return;      // already heading there
    from_ = cur_;                            // resume from where it got to, not from the start
    want_ = t;
    ms_ = ms;
    t0_ = std::chrono::steady_clock::now();
    running_ = ms > 0 && cur_ != want_;
    if (!running_) cur_ = want_;
}

void Ease::target(float t, Transition tr) {
    curve_ = tr.curve;
    // Motion::None is not a zero-length animation with a curve: it is no animation, and it has
    // to land on the end state in the same frame. Resolving it here means no animating node has
    // to remember to.
    target(t, tr.motion == Motion::None ? 0u : tr.ms);
}

bool Ease::tick() {
    if (!running_) return false;
    const double el =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0_).count();
    float p = ms_ > 0 ? (float)(el / ms_) : 1.0f;
    if (p >= 1.0f) { cur_ = want_; running_ = false; return false; }
    cur_ = from_ + (want_ - from_) * curve_at(curve_, p);
    return true;
}

// ---- damage -----------------------------------------------------------------------------------

void Damage::add(Rect r) {
    if (all_) return;
    if (r.w <= 0 || r.h <= 0) return;
    // Merge into an existing rect when one already covers it: a hover that invalidates the same
    // button twice in a frame should not add two entries.
    for (const Rect& e : r_)
        if (r.x >= e.x && r.y >= e.y && r.x + r.w <= e.x + e.w && r.y + r.h <= e.y + e.h) return;
    if (r_.size() >= kMax) { all(); return; }
    r_.push_back(r);
}

Rect Damage::bounds() const {
    if (r_.empty()) return Rect{};
    float x0 = r_[0].x, y0 = r_[0].y, x1 = r_[0].x + r_[0].w, y1 = r_[0].y + r_[0].h;
    for (const Rect& e : r_) {
        x0 = std::min(x0, e.x);
        y0 = std::min(y0, e.y);
        x1 = std::max(x1, e.x + e.w);
        y1 = std::max(y1, e.y + e.h);
    }
    return Rect{x0, y0, x1 - x0, y1 - y0};
}

// ---- drag payloads ----------------------------------------------------------------------------

DragData DragData::uri_list(const std::vector<std::string>& files) {
    DragData d;
    d.mime = "text/uri-list";
    d.paths = files;
    // CRLF, which RFC 2483 asks for and which every other toolkit sends.
    for (const std::string& f : files) d.bytes += "file://" + uri_escape(f) + "\r\n";
    return d;
}

DragData DragData::parse_uri_list(const std::string& bytes) {
    DragData d;
    d.mime = "text/uri-list";
    d.bytes = bytes;
    size_t i = 0;
    while (i < bytes.size()) {
        size_t j = bytes.find('\n', i);
        std::string line = bytes.substr(i, j == std::string::npos ? std::string::npos : j - i);
        i = j == std::string::npos ? bytes.size() : j + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        // "#" is a comment in text/uri-list, and a blank line is nothing. Both appear in the
        // wild and a file manager that treated them as filenames would be the one with the bug.
        if (line.empty() || line[0] == '#') continue;
        if (line.compare(0, 7, "file://") == 0) d.paths.push_back(uri_unescape(line.substr(7)));
    }
    return d;
}

// ---- modifiers --------------------------------------------------------------------------------

namespace {
void walk_names(Node* n, std::map<std::string, int>& seen, std::vector<std::string>* dup, int depth) {
    if (!n || depth > 512) return;   // a malformed tree cannot hang the check
    if (!n->name.empty() && ++seen[n->name] == 2) dup->push_back(n->name);
    std::vector<Node*> kids;
    n->Children(&kids);
    for (Node* k : kids) walk_names(k, seen, dup, depth + 1);
}
}   // namespace

std::vector<std::string> DuplicateNames(Desc root) {
    std::map<std::string, int> seen;
    std::vector<std::string> dup;
    if (root) walk_names(root.get(), seen, &dup, 0);
    return dup;
}

const char* VStateName(VState s) {
    switch (s) {
        case VState::Normal: return "normal";
        case VState::Hover: return "hover";
        case VState::Focused: return "focused";
        case VState::Selected: return "selected";
        case VState::SelectedFocused: return "selected+focused";
        case VState::Disabled: return "disabled";
    }
    return "?";
}


ControlSkin ResolveSkin(const Env& e, VState s) {
    ControlSkin k;
    k.fill = au_color{0, 0, 0, 0};   // nothing under it: the pane shows through
    k.ink = e.fg;
    k.ring = e.focus_ring;
    switch (s) {
        case VState::Normal: break;
        case VState::Hover: k.fill = e.hover; break;
        case VState::Focused: k.ring_visible = true; break;
        case VState::Selected:
            k.fill = e.sel_unfocused;
            k.selected = true;
            break;
        case VState::SelectedFocused:
            k.fill = e.accent;
            k.ink = e.accent_ink;
            k.selected = true;
            k.ring_visible = true;
            break;
        case VState::Disabled: k.ink = e.dim3; break;
    }
    return k;
}

Desc Desc::padding(float units) const { n_->pad = Insets(units * 8); return *this; }
Desc Desc::padding(Insets i) const { n_->pad = i; return *this; }
Desc Desc::weight(float w) const { n_->weight = w; return *this; }
Desc Desc::name(std::string nm) const { n_->name = std::move(nm); return *this; }
Desc Desc::tooltip(std::string text) const { n_->tooltip = std::move(text); return *this; }
Desc Desc::style(TextStyle st) const { n_->SetStyle(st); return *this; }


// ---- primitives -------------------------------------------------------------------------------

Desc Label(std::string t) { return std::make_shared<TextNode>(std::move(t), false); }
Desc Label(Binding<std::string> b) { return std::make_shared<TextNode>(std::move(b), false); }
Desc Bold(std::string t) { return std::make_shared<TextNode>(std::move(t), true); }
Desc Button(std::string l, std::function<void()> f) {
    return std::make_shared<ButtonNode>(std::move(l), std::move(f));
}
Desc Button(std::string l, std::function<void()> f, Binding<bool> enabled) {
    return std::make_shared<ButtonNode>(std::move(l), std::move(f), std::move(enabled));
}

Desc WithRole(Desc child, const char* role) {
    return std::make_shared<RoleNode>(std::move(child), role);
}

Desc Spacer() { return std::make_shared<SpacerNode>(); }

Desc IconButton(Glyph g, std::function<void()> on_click, Binding<bool> enabled) {
    return std::make_shared<GlyphButtonNode>(g, std::move(on_click), std::move(enabled));
}

Desc MenuButton(Glyph g, std::function<std::vector<MenuItem>()> items) {
    return std::make_shared<GlyphButtonNode>(g, std::move(items));
}

Desc Checkbox(std::string label, Binding<bool> on, std::function<void(bool)> f) {
    return std::make_shared<ToggleNode>(std::move(label), std::move(on), false, std::move(f));
}

Desc Switch(std::string label, Binding<bool> on, std::function<void(bool)> f) {
    return std::make_shared<ToggleNode>(std::move(label), std::move(on), true, std::move(f));
}

Desc Slider(Binding<float> value, float lo, float hi, std::function<void(float)> f) {
    return std::make_shared<SliderNode>(std::move(value), lo, hi, std::move(f), 0.05f);
}
Desc Slider(Binding<float> value, float lo, float hi, std::function<void(float)> f,
            float keyboard_step) {
    return std::make_shared<SliderNode>(std::move(value), lo, hi, std::move(f), keyboard_step);
}

Desc Progress(Binding<float> fraction) { return std::make_shared<ProgressNode>(std::move(fraction)); }

Desc RadioGroup(std::vector<std::string> labels, Binding<int> chosen,
                std::function<void(int)> f, bool horizontal) {
    // A radio group is a STACK of toggles that agree to be exclusive, not a new widget. The
    // exclusivity is the only thing it adds, and it is one line per option.
    std::vector<Desc> items;
    for (size_t i = 0; i < labels.size(); i++) {
        auto cell = std::make_unique<State<bool>>(chosen.live() && chosen.get() == (int)i);
        items.push_back(std::make_shared<ToggleNode>(labels[i], std::move(cell), false,
            [chosen, f, i](bool on) {
                if (!on || !chosen.live()) return;
                chosen.set((int)i);
                if (f) f((int)i);
            }));
    }
    return horizontal ? HStack(std::move(items), 1.0f) : VStack(std::move(items), 0.35f);
}
Desc VStack(std::vector<Desc> c, float gap) {
    return std::make_shared<StackNode>(std::move(c), true, gap);
}
Desc HStack(std::vector<Desc> c, float gap) {
    return std::make_shared<StackNode>(std::move(c), false, gap);
}
Desc ListView(Rows* r, Binding<int> sel, bool tab_items) {
    return std::make_shared<ListNode>(r, std::move(sel), tab_items);
}
void OnListContext(const Desc& list, std::function<void(int, float, float)> f) {
    if (auto* l = dynamic_cast<ListNode*>(list.get())) l->SetContextHandler(std::move(f));
}
void OnListDragPaths(const Desc& list, std::function<std::vector<std::string>(int)> f) {
    if (ListNode* l = dynamic_cast<ListNode*>(list.get())) l->SetDragPaths(std::move(f));
}

void OnListDrop(const Desc& list, std::function<bool(int, const DragData&)> f) {
    if (ListNode* l = dynamic_cast<ListNode*>(list.get())) l->SetDropHandler(std::move(f));
}

void OnListDropOpen(const Desc& list, std::function<void(int)> f) {
    if (ListNode* l = dynamic_cast<ListNode*>(list.get())) l->SetDropOpenHandler(std::move(f));
}

void OnListActivate(const Desc& list, std::function<void(int)> f) {
    if (auto* l = dynamic_cast<ListNode*>(list.get())) l->SetActivateHandler(std::move(f));
}
void OnListColumnResize(const Desc& list, std::function<void()> f) {
    if (auto* l = dynamic_cast<ListNode*>(list.get())) l->SetResizeHandler(std::move(f));
}
void OnListSort(const Desc& list, std::function<void()> f) {
    if (auto* l = dynamic_cast<ListNode*>(list.get())) l->SetSortHandler(std::move(f));
}
void OnListSelect(const Desc& list, std::function<void(int)> f) {
    if (auto* l = dynamic_cast<ListNode*>(list.get())) l->SetSelectHandler(std::move(f));
}
void OnIconsSelectionChanged(const Desc& d, std::function<void(const std::vector<int>&)> f) {
    if (IconsNode* i = dynamic_cast<IconsNode*>(d.get())) i->SetMultiHandler(std::move(f));
}

std::vector<int> IconsSelection(const Desc& d) {
    IconsNode* i = dynamic_cast<IconsNode*>(d.get());
    return i ? i->selection() : std::vector<int>();
}

void IconsClearSelection(const Desc& d) {
    if (IconsNode* i = dynamic_cast<IconsNode*>(d.get())) i->select(-1);
}

void IconsSetSelection(const Desc& d, const std::vector<int>& rows, int cursor) {
    if (IconsNode* i = dynamic_cast<IconsNode*>(d.get())) i->SetSelectionRows(rows, cursor);
}

void OnIconsDragPaths(const Desc& d, std::function<std::vector<std::string>(int)> f) {
    if (IconsNode* i = dynamic_cast<IconsNode*>(d.get())) i->SetDragPaths(std::move(f));
}

void OnIconsSelect(const Desc& d, std::function<void(int)> f) {
    if (auto* n = dynamic_cast<IconsNode*>(d.get())) n->SetSelectHandler(std::move(f));
}

void OnListSelectionChanged(const Desc& list, std::function<void(const std::vector<int>&)> f) {
    if (ListNode* l = dynamic_cast<ListNode*>(list.get())) l->SetMultiHandler(std::move(f));
}

void ListIcons(const Desc& list, bool on) {
    if (ListNode* l = dynamic_cast<ListNode*>(list.get())) l->SetIcons(on);
}

float ListRowHeight(const Desc& list) {
    const ListNode* l = dynamic_cast<const ListNode*>(list.get());
    return l ? l->row_height() : 0;
}

float ListHeaderHeight(const Desc& list) {
    const ListNode* l = dynamic_cast<const ListNode*>(list.get());
    return l ? l->header_height() : 0;
}

float ListScrollOffset(const Desc& list) {
    const ListNode* l = dynamic_cast<const ListNode*>(list.get());
    return l ? l->scroll_offset() : 0;
}

bool ListRowCenter(const Desc& list, int row, float* x, float* y) {
    const ListNode* l = dynamic_cast<const ListNode*>(list.get());
    return l && l->row_center(row, x, y);
}

void ListSetPanelEffectEnabled(const Desc& list, bool enabled) {
    if (ListNode* l = dynamic_cast<ListNode*>(list.get())) l->SetPanelEffectEnabled(enabled);
}

void ListSetScrollOffset(const Desc& list, float offset) {
    if (ListNode* l = dynamic_cast<ListNode*>(list.get())) l->SetScrollOffset(offset);
}

void ListRevealRow(const Desc& list, int row) {
    if (ListNode* l = dynamic_cast<ListNode*>(list.get())) l->Reveal(row);
}

std::vector<float> ListColumnResizeDeltas(const Desc& list) {
    const ListNode* l = dynamic_cast<const ListNode*>(list.get());
    return l ? l->resize_deltas() : std::vector<float>{};
}

void ListSetColumnResizeDeltas(const Desc& list, const std::vector<float>& deltas) {
    if (ListNode* l = dynamic_cast<ListNode*>(list.get())) l->set_resize_deltas(deltas);
}

float IconsScrollOffset(const Desc& icons) {
    const IconsNode* i = dynamic_cast<const IconsNode*>(icons.get());
    return i ? i->scroll_offset() : 0;
}

bool IconsRowCenter(const Desc& icons, int row, float* x, float* y) {
    const IconsNode* i = dynamic_cast<const IconsNode*>(icons.get());
    return i && i->row_center(row, x, y);
}

void IconsSetPanelEffectEnabled(const Desc& icons, bool enabled) {
    if (IconsNode* i = dynamic_cast<IconsNode*>(icons.get())) i->SetPanelEffectEnabled(enabled);
}

void IconsSetScrollOffset(const Desc& icons, float offset) {
    if (IconsNode* i = dynamic_cast<IconsNode*>(icons.get())) i->SetScrollOffset(offset);
}

void IconsRevealRow(const Desc& icons, int row) {
    if (IconsNode* i = dynamic_cast<IconsNode*>(icons.get())) i->Reveal(row);
}

float GalleryScrollOffset(const Desc& gallery) {
    const GalleryNode* g = dynamic_cast<const GalleryNode*>(gallery.get());
    return g ? g->scroll_offset() : 0;
}

bool GalleryRowCenter(const Desc& gallery, int row, float* x, float* y) {
    GalleryNode* g = dynamic_cast<GalleryNode*>(gallery.get());
    return g && g->row_center(row, x, y);
}

void GallerySetPanelEffectEnabled(const Desc& gallery, bool enabled) {
    if (GalleryNode* g = dynamic_cast<GalleryNode*>(gallery.get())) g->SetPanelEffectEnabled(enabled);
}

void GallerySetScrollOffset(const Desc& gallery, float offset) {
    if (GalleryNode* g = dynamic_cast<GalleryNode*>(gallery.get())) g->SetScrollOffset(offset);
}

void GalleryRevealRow(const Desc& gallery, int row) {
    if (GalleryNode* g = dynamic_cast<GalleryNode*>(gallery.get())) g->Reveal(row);
}

void ListSetCursor(const Desc& list, int row) {
    if (ListNode* l = dynamic_cast<ListNode*>(list.get())) l->SetCursorOnly(row);
}

void ListSingleSelect(const Desc& list) {
    if (ListNode* l = dynamic_cast<ListNode*>(list.get())) l->SetSingleSelect();
}

std::vector<int> ListSelection(const Desc& list) {
    ListNode* l = dynamic_cast<ListNode*>(list.get());
    return l ? l->selection() : std::vector<int>();
}

void ListSetSelection(const Desc& list, const std::vector<int>& rows, int cursor) {
    if (ListNode* l = dynamic_cast<ListNode*>(list.get())) l->SetSelectionRows(rows, cursor);
}

void OnListRename(const Desc& list, std::function<bool(int, const std::string&)> f) {
    if (auto* l = dynamic_cast<ListNode*>(list.get())) l->SetRenameHandler(std::move(f));
}
void ListRenameNote(const Desc& list, const std::string& note) {
    if (auto* l = dynamic_cast<ListNode*>(list.get())) l->SetRenameNote(note);
}
bool ListRenameNeedsConfirmation(const Desc& list) {
    if (auto* l = dynamic_cast<ListNode*>(list.get())) return l->RenameNeedsConfirmation();
    return false;
}
bool ListIsRenaming(const Desc& list) {
    if (auto* l = dynamic_cast<ListNode*>(list.get())) return l->renaming();
    return false;
}
void BeginListRename(const Desc& list, int row, bool confirm) {
    if (auto* l = dynamic_cast<ListNode*>(list.get())) l->BeginRename(row, confirm);
}
Desc sized(Desc child, float w, float h) {
    return std::make_shared<SizedNode>(std::move(child), w, h);
}

Desc Either(Binding<bool> first, Desc a, Desc b) {
    return std::make_shared<EitherNode>(std::move(first), std::move(a), std::move(b));
}

Desc TreeView(TreeSource* src, Binding<std::string> selected) {
    return std::make_shared<TreeNode>(src, std::move(selected));
}

void OnTreeSelect(const Desc& tree, std::function<void(const std::string&)> f) {
    if (TreeNode* t = dynamic_cast<TreeNode*>(tree.get())) t->SetSelectHandler(std::move(f));
}

void OnTreeActivate(const Desc& tree, std::function<void(const std::string&)> f) {
    if (TreeNode* t = dynamic_cast<TreeNode*>(tree.get())) t->SetActivateHandler(std::move(f));
}
void OnTreeContext(const Desc& tree, std::function<void(const std::string&, float, float)> f) {
    if (TreeNode* t = dynamic_cast<TreeNode*>(tree.get())) t->SetContextHandler(std::move(f));
}

void TreeInvalidate(Window& w, const Desc& tree) {
    if (!tree) return;
    if (TreeNode* t = dynamic_cast<TreeNode*>(tree.get())) {
        t->Invalidate();
        w.Invalidate(t->frame);
    }
}

void OnTreeDrop(const Desc& tree, std::function<bool(const std::string&, const DragData&)> f,
                std::function<bool(const std::string&)> can_drop) {
    if (TreeNode* t = dynamic_cast<TreeNode*>(tree.get()))
        t->SetDropHandler(std::move(f), std::move(can_drop));
}

void RevealInTree(const Desc& tree, const std::string& id) {
    if (TreeNode* t = dynamic_cast<TreeNode*>(tree.get())) t->RevealId(id);
}

int TreeRowCount(const Desc& tree) {
    TreeNode* t = dynamic_cast<TreeNode*>(tree.get());
    return t ? t->row_count() : 0;
}

std::string TreeRowId(const Desc& tree, int row) {
    TreeNode* t = dynamic_cast<TreeNode*>(tree.get());
    return t ? t->row_id(row) : std::string();
}

int TreeRowDepth(const Desc& tree, int row) {
    TreeNode* t = dynamic_cast<TreeNode*>(tree.get());
    return t ? t->row_depth(row) : -1;
}

int TreeCursor(const Desc& tree) {
    TreeNode* t = dynamic_cast<TreeNode*>(tree.get());
    return t ? t->cursor() : -1;
}

Desc HSplit(Desc a, Desc b, Binding<float> ratio, SplitOpts o) {
    return std::make_shared<SplitNode>(std::move(a), std::move(b), std::move(ratio), false, o);
}

Desc VSplit(Desc a, Desc b, Binding<float> ratio, SplitOpts o) {
    return std::make_shared<SplitNode>(std::move(a), std::move(b), std::move(ratio), true, o);
}

Desc Reveal(Binding<bool> shown, Desc child, Transition t) {
    return std::make_shared<RevealNode>(std::move(shown), std::move(child), t);
}

Desc TextView(Binding<std::string> t, bool wrap) {
    return std::make_shared<TextViewNode>(t, wrap);
}

Desc IconView(Rows* r, Binding<int> sel, bool tab_items) {
    return std::make_shared<IconsNode>(r, std::move(sel), tab_items);
}
Desc GalleryView(Rows* r, Binding<int> sel, bool tab_items) {
    return std::make_shared<GalleryNode>(r, std::move(sel), tab_items);
}
Desc MasonryView(Rows* r, Binding<int> sel, bool tab_items) {
    return GalleryView(r, std::move(sel), tab_items);
}
void OnGalleryActivate(const Desc& d, std::function<void(int)> f) {
    if (auto* n = dynamic_cast<GalleryNode*>(d.get())) n->SetActivate(std::move(f));
}
void OnGalleryContext(const Desc& d, std::function<void(int, float, float)> f) {
    if (auto* n = dynamic_cast<GalleryNode*>(d.get())) n->SetContext(std::move(f));
}
void OnGallerySelectionChanged(const Desc& d, std::function<void(const std::vector<int>&)> f) {
    if (auto* n = dynamic_cast<GalleryNode*>(d.get())) n->SetSelectionChanged(std::move(f));
}
void OnGalleryDragPaths(const Desc& d, std::function<std::vector<std::string>(int)> f) {
    if (auto* n = dynamic_cast<GalleryNode*>(d.get())) n->SetDragPaths(std::move(f));
}
void OnGalleryDrop(const Desc& d, std::function<bool(int, const DragData&)> f) {
    if (auto* n = dynamic_cast<GalleryNode*>(d.get())) n->SetDropHandler(std::move(f));
}
void OnGalleryReorder(const Desc& d, std::function<void(int, int)> f) {
    if (auto* n = dynamic_cast<GalleryNode*>(d.get())) n->SetReorderHandler(std::move(f));
}
void OnGalleryReorderMany(
    const Desc& d, std::function<void(const std::vector<std::string>&, const std::string&)> f) {
    if (auto* n = dynamic_cast<GalleryNode*>(d.get())) n->SetReorderManyHandler(std::move(f));
}
void OnGalleryDropOpen(const Desc& d, std::function<void(int)> f) {
    if (auto* n = dynamic_cast<GalleryNode*>(d.get())) n->SetDropOpenHandler(std::move(f));
}
void OnGalleryVisibleRows(const Desc& d, std::function<void(const std::vector<int>&)> f) {
    if (auto* n = dynamic_cast<GalleryNode*>(d.get())) n->SetVisibleRows(std::move(f));
}
std::vector<int> GallerySelection(const Desc& d) {
    auto* n = dynamic_cast<GalleryNode*>(d.get());
    return n ? n->selection() : std::vector<int>();
}
void GalleryClearSelection(const Desc& d) {
    if (auto* n = dynamic_cast<GalleryNode*>(d.get())) n->ClearSelection();
}
void GallerySetSelection(const Desc& d, const std::vector<int>& rows, int cursor) {
    if (auto* n = dynamic_cast<GalleryNode*>(d.get())) n->SetSelection(rows, cursor);
}
int GalleryDensity(const Desc& d) {
    auto* n = dynamic_cast<GalleryNode*>(d.get());
    return n ? n->density() : 0;
}
void GallerySetDensity(const Desc& d, int density) {
    if (auto* n = dynamic_cast<GalleryNode*>(d.get())) n->SetDensity(density);
}
void OnIconsActivate(const Desc& d, std::function<void(int)> f) {
    if (auto* n = dynamic_cast<IconsNode*>(d.get())) n->SetActivateHandler(std::move(f));
}
void OnIconsContext(const Desc& d, std::function<void(int, float, float)> f) {
    if (auto* n = dynamic_cast<IconsNode*>(d.get())) n->SetContextHandler(std::move(f));
}

Desc Breadcrumb(Binding<std::string> p, std::function<void(const std::string&)> pick,
                std::function<void()> edit) {
    return std::make_shared<CrumbNode>(std::move(p), std::move(pick), std::move(edit));
}

Desc TextField(Binding<std::string> t, std::function<void(const std::string&)> ch,
               std::function<void(const std::string&)> co, std::function<void()> ca,
               FieldOpts o) {
    return std::make_shared<FieldNode>(t, std::move(ch), std::move(co), std::move(ca),
                                       std::move(o));
}

namespace {
Desc make_field(Binding<std::string> t, std::function<void(const std::string&)> ch,
                std::function<void(const std::string&)> co, std::function<void()> ca,
                FieldOpts o) {
    auto f = std::make_shared<FieldNode>(t, std::move(ch), std::move(co), std::move(ca),
                                         std::move(o));
    f->OnFocus(true);     // it appears already focused: nobody clicks a field they just summoned
    return f;
}
}  // namespace

// ---- Menu -------------------------------------------------------------------------------------

namespace {

// A glyph per effect class. Deliberately not colour alone: colour is the second signal, and a
// person who cannot distinguish red from grey still has to be able to tell a delete from an open.
const char* effect_mark(Effect e) {
    switch (e) {
        case Effect::Destructive: return "\xe2\x9c\x95";   // multiplication x
        case Effect::External: return "\xe2\x86\x97";      // north-east arrow: leaves the machine
        case Effect::Write: return "\xe2\x97\x8f";         // filled circle
        default: return "";
    }
}

// Default first, then by effect so reads precede writes, with destructive last behind a
// separator. The plumber already ranks candidates; this preserves that order and only forces
// the two rules the UI owes the user.
std::vector<MenuItem> arrange(std::vector<MenuItem> in) {
    std::vector<MenuItem> safe, destructive;
    for (MenuItem& m : in) {
        if (m.separator) continue;                       // callers do not place separators
        (m.effect == Effect::Destructive ? destructive : safe).push_back(std::move(m));
    }
    std::stable_sort(safe.begin(), safe.end(),
                     [](const MenuItem& a, const MenuItem& b) { return a.is_default > b.is_default; });
    std::vector<MenuItem> out = std::move(safe);
    if (!destructive.empty()) {
        out.push_back(MenuItem::sep());
        for (MenuItem& m : destructive) out.push_back(std::move(m));
    }
    return out;
}

}  // namespace

Menu::Menu(Window* parent, float x, float y, std::vector<MenuItem> items)
    : parent_(parent), items_(arrange(std::move(items))) {
    if (!parent_ || !parent_->native()) return;
    const Env& e = parent_->env_const();
    scale_ = parent_->scale();
    row_ = text_h(e) + e.unit * 1.25f;

    float widest = 0;
    for (const MenuItem& m : items_) {
        if (m.separator) continue;
        float wm = au_text_width(e.font, e.size, m.label.c_str(), -1) + e.unit * 4;
        if (!m.note.empty()) wm += au_text_width(e.font, e.size - 1, m.note.c_str(), -1) + e.unit * 2;
        widest = std::max(widest, wm);
    }
    w_ = std::max(140.0f, widest);
    h_ = e.unit;
    for (const MenuItem& m : items_) h_ += m.separator ? e.unit : row_;
    h_ += e.unit;

    sf_ = au_surface_new((int)w_, (int)h_, scale_);
    win_ = au_wl_popup_create(parent_->display(), parent_->native(), (int)x, (int)y, (int)w_,
                              (int)h_, &Menu::Event, this);
    if (win_) au_wl_win_set_key_fn(win_, &Menu::Key);
}

Menu::~Menu() {
    if (win_) au_wl_win_destroy(win_);
    if (sf_) au_surface_free(sf_);
}

int Menu::at(float y) const {
    const Env& e = parent_->env_const();
    float cy = e.unit;
    for (size_t i = 0; i < items_.size(); i++) {
        const float hh = items_[i].separator ? e.unit : row_;
        if (y >= cy && y < cy + hh) return items_[i].separator ? -1 : (int)i;
        cy += hh;
    }
    return -1;
}

void Menu::Draw() {
    if (!sf_) return;
    const Env& e = parent_->env_const();
    au_clear(sf_, e.surface);
    au_fill_round_rect(sf_, au_rect{0, 0, w_ - 1, h_ - 1}, 8, 8, e.surface);
    au_stroke_rect(sf_, au_rect{0, 0, w_ - 1, h_ - 1}, e.hairline, 1);

    float cy = e.unit;
    for (size_t i = 0; i < items_.size(); i++) {
        const MenuItem& m = items_[i];
        if (m.separator) {
            au_stroke_line(sf_, e.unit, cy + e.unit / 2, w_ - e.unit - 1, cy + e.unit / 2,
                           e.hairline, 1);
            cy += e.unit;
            continue;
        }
        if ((int)i == hover_ && m.enabled)
            au_fill_round_rect(sf_, au_rect{4, cy, w_ - 5, cy + row_ - 1}, 6, 6, e.hover);

        // Disabled items are dimmed, never removed, and their note says why.
        const au_color fg = !m.enabled ? e.dim
                            : m.effect == Effect::Destructive ? au_color{240, 138, 138, 255}
                                                              : e.fg;
        const float base = cy + row_ * 0.72f;
        const char* mark = effect_mark(m.effect);
        float tx = e.unit;
        if (*mark) {
            au_text_draw(sf_, e.font, e.size - 1, mark, -1, tx, base, fg);
            tx += e.unit * 1.75f;
        } else {
            tx += e.unit * 1.75f;
        }
        au_text_draw(sf_, m.is_default ? e.bold : e.font, e.size, m.label.c_str(), -1, tx, base, fg);
        if (!m.note.empty()) {
            const float nw = au_text_width(e.font, e.size - 1, m.note.c_str(), -1);
            au_text_draw(sf_, e.font, e.size - 1, m.note.c_str(), -1, w_ - e.unit - nw, base, e.dim);
        }
        cy += row_;
    }
    au_wl_win_present_damage(win_, au_surface_pixels(sf_), au_surface_px_w(sf_),
                             au_surface_px_h(sf_), (int)scale_, nullptr, 0);
    dirty_ = false;
}

void Menu::Event(void* user, int kind, int a, int b) {
    Menu* m = static_cast<Menu*>(user);
    if (!m) return;
    if (kind == AU_EV_CLOSE) { m->done_ = true; return; }
    if (kind == AU_EV_POINTER_MOVE) {
        const int h = m->at(b / 256.0f);
        if (h != m->hover_) { m->hover_ = h; m->dirty_ = true; }
        return;
    }
    if (kind == AU_EV_POINTER_LEAVE) {
        if (m->hover_ != -1) { m->hover_ = -1; m->dirty_ = true; }
        return;
    }
    if (kind == AU_EV_POINTER_BUTTON && a == 1 && !b) {
        // Picked on RELEASE, not press: a press-and-drag off the item must be able to change its
        // mind, which is how menus have always worked and how a mis-aimed click is survivable.
        if (m->hover_ >= 0 && m->items_[m->hover_].enabled) m->picked_ = m->hover_;
        m->done_ = true;
    }
}

void Menu::Key(void* user, const au_key* k) {
    Menu* m = static_cast<Menu*>(user);
    if (!m || !k || !k->pressed) return;
    const int n = (int)m->items_.size();
    if (k->raw_char == 0x1b) { m->done_ = true; return; }                  // Escape
    if (k->raw_char == 0x0a || k->raw_char == 0x0d) {                       // Enter
        if (m->hover_ >= 0 && m->items_[m->hover_].enabled) m->picked_ = m->hover_;
        m->done_ = true;
        return;
    }
    const int step = k->raw_char == 0x1e ? -1 : (k->raw_char == 0x1f ? 1 : 0);
    if (!step) return;
    // Skip separators and disabled items: arrowing onto something you cannot pick is a dead end.
    int i = m->hover_;
    for (int tries = 0; tries < n; tries++) {
        i = i < 0 ? (step > 0 ? 0 : n - 1) : ((i + step) % n + n) % n;
        if (!m->items_[i].separator && m->items_[i].enabled) { m->hover_ = i; m->dirty_ = true; return; }
    }
}

int Menu::Run(int max_ms, std::function<bool(std::vector<MenuItem>&)> refresh) {
    if (!win_) return -1;
    const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    Draw();
    while (!done_) {
        if (max_ms > 0 &&
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                    .count() > max_ms)
            break;
        if (refresh && refresh(items_)) dirty_ = true;
        if (dirty_) { Draw(); continue; }
        au_wl_wait(parent_->display(), 50);
    }
    if (picked_ >= 0 && picked_ < (int)items_.size() && items_[picked_].run) items_[picked_].run();
    return picked_;
}

void Window::Defer(std::function<void()> f) {
    {
        std::lock_guard<std::mutex> g(deferred_mu_);
        deferred_.push_back(std::move(f));
    }
    // Wake the loop. ext_dirty_ is atomic and the loop turns it into real damage on its own thread;
    // Defer is called OFF the loop (an event handler's thread), so a plain dirty_ = true would race.
    ext_dirty_.store(true, std::memory_order_release);
    au_wl_wake(wl_);
}

void Window::reapTasks() {
    std::vector<std::thread> joining;
    {
        std::lock_guard<std::mutex> g(tasks_mu_);
        auto it = tasks_.begin();
        while (it != tasks_.end()) {
            if (it->finished && it->finished->load(std::memory_order_acquire)) {
                if (it->thread.joinable()) joining.push_back(std::move(it->thread));
                it = tasks_.erase(it);
            } else {
                ++it;
            }
        }
    }
    // Join outside the bookkeeping lock. A worker is marked finished at the end of its function,
    // so this wait is only the final thread-exit bookkeeping, not the worker's operation.
    for (auto& t : joining) t.join();
}

void Window::RequestCopy(const std::string& text) {
    Defer([this, text] { au_clipboard_set_text(wl_, text.c_str()); });
}

void Window::RequestPaste(Node* target) {
    Defer([this, target] {
        char buf[4096];
        const int n = au_clipboard_get_text(wl_, buf, sizeof buf);
        if (n <= 0) return;
        // Still in the tree? A rename field is gone once its edit commits.
        if (std::find(all_.begin(), all_.end(), target) == all_.end()) return;
        target->InsertText(std::string(buf, (size_t)n));
        Invalidate(target->frame);
    });
}

int Window::ShowMenu(float x, float y, std::vector<MenuItem> items, int max_ms,
                     std::function<bool(std::vector<MenuItem>&)> refresh) {
    Menu m(this, x, y, std::move(items));
    if (getenv("AURORA_UI_TRACE"))
        fprintf(stderr, "ui: menu at %.0f,%.0f -> %s\n", x, y, m.ok() ? "created" : "FAILED");
    if (!m.ok()) return -1;
    const int picked = m.Run(max_ms, std::move(refresh));
    Invalidate();          // the menu covered part of the window; it owes a full frame back
    return picked;
}

// ---- window -----------------------------------------------------------------------------------

// The base text size a window starts at.
//
// The plain system font reports 12 -- a size the shell abandoned for 14 -- and the window used
// to adopt it. Every size in a design is a multiplier on this base (TextStyle::size), so that
// put the whole interface one step low, with nothing on screen to say why and every caller
// having to remember `env().size = 13` to get the design they were handed. The toolkit states
// its own base instead, and a person who wants a bigger interface says so once.
float default_base_size() {
    if (const char* s = getenv("AURORA_UI_SIZE")) {
        const float v = (float)atof(s);
        if (v >= 8 && v <= 48) return v;
    }
    return Env::kBaseSize;
}


Window::Window(const char* title, int lw, int lh) : lw_(lw), lh_(lh) {
    loop_tid_ = std::this_thread::get_id();
    wl_ = au_wl_connect();
    if (!wl_) return;
    scale_ = au_wl_output_scale(wl_);
    if (scale_ < 1) scale_ = 1;
    // The FACE comes from the system; the SIZE does not. See default_base_size.
    float sz = 13;
    au_font_system("plain", &env_.font, &sz);
    env_.size = default_base_size();
    // A scheme is a property of the toolkit window, not of one demo's widget tree. Apply it
    // before the first layout so every node (including wrappers and popup menus) sees the same
    // palette from its first Measure/Draw pass. Apps may still override individual tokens.
    if (const char* scheme = getenv("AURORA_UI_SCHEME"); scheme && strcmp(scheme, "light") == 0) {
        env_.light_scheme = true;
        env_.fg = au_color{35, 38, 46, 255};
        env_.dim = au_color{91, 97, 112, 255};
        env_.dim3 = au_color{138, 144, 160, 255};
        env_.accent = au_color{59, 130, 246, 255};
        env_.accent_ink = au_color{255, 255, 255, 255};
        env_.surface = au_color{237, 238, 241, 255};
        env_.surface_hi = au_color{225, 227, 233, 255};
        env_.content = au_color{252, 252, 253, 255};
        env_.content_alt = au_color{247, 248, 250, 255};
        env_.sidebar = au_color{242, 243, 246, 255};
        env_.field = au_color{255, 255, 255, 255};
        env_.hover = au_color{240, 241, 245, 255};
        env_.hairline = au_color{201, 204, 214, 255};
        env_.divider = au_color{227, 229, 235, 255};
        env_.sel_unfocused = au_color{220, 224, 234, 255};
        env_.focus_ring = au_color{59, 111, 224, 255};
        env_.destructive = au_color{196, 59, 59, 255};
        env_.warning = au_color{154, 101, 0, 255};
        env_.success = au_color{46, 125, 50, 255};
    }
    if (!au_font_system("bold", &env_.bold, &sz)) env_.bold = env_.font;
    // Italic is not a system font: Haiku's SystemFont only knows plain, bold and fixed. So find
    // the plain face's family and ask for its italic sibling by name, falling back to upright
    // rather than drawing nothing. "Oblique" is tried too, which is what many families call it.
    env_.italic = env_.font;
    env_.bold_italic = env_.bold;
    char fam[128];
    if (au_font_family_of(env_.font, fam, sizeof fam)) {
        au_font f{};
        if (au_font_lookup(fam, "Italic", &f) || au_font_lookup(fam, "Oblique", &f))
            env_.italic = f;
        if (au_font_lookup(fam, "Bold Italic", &f) || au_font_lookup(fam, "Bold Oblique", &f))
            env_.bold_italic = f;
    }
    sf_ = au_surface_new(lw_, lh_, scale_);
    win_ = au_wl_win_create(wl_, title, lw_, lh_, &Window::Event, this);
    if (win_) {
        au_wl_win_set_key_fn(win_, &Window::Key);
        au_wl_win_extra_buttons(win_, 1);   // this toolkit distinguishes the secondary button
        au_wl_popups_grab(wl_, 1);          // menus need a grab to receive keys at all
    }
}

void Window::ShutdownTasks() {
    // Close first, then join every live task: a worker may be inside Defer (holding deferred_mu_),
    // so the queue must outlive the join. The token makes a task skip its done() once closed.
    lifetime_->store(false, std::memory_order_release);
    std::vector<std::thread> joining;
    {
        std::lock_guard<std::mutex> g(tasks_mu_);
        joining.reserve(tasks_.size());
        for (auto& task : tasks_)
            if (task.thread.joinable()) joining.push_back(std::move(task.thread));
        tasks_.clear();
    }
    for (auto& t : joining) t.join();
}

Window::~Window() {
    ShutdownTasks();
    if (win_) au_wl_win_destroy(win_);
    if (sf_) au_surface_free(sf_);
}

bool g_thread_audit = false;

void note_read_slow(Window* w) { w->note_off_loop_read(); }

void Window::note_off_loop_read() const {
    if (!on_loop_thread()) off_loop_reads_.fetch_add(1, std::memory_order_relaxed);
}

void Window::adoptTask(std::thread t) {
    std::lock_guard<std::mutex> g(tasks_mu_);
    tasks_.push_back(TaskThread{std::move(t), {}});
}

void Window::adoptTask(std::thread t, std::shared_ptr<std::atomic<bool>> finished) {
    std::lock_guard<std::mutex> g(tasks_mu_);
    tasks_.push_back(TaskThread{std::move(t), std::move(finished)});
}

void Window::SetMotionPolicy(MotionMode mode, MotionCategory categories) {
    const bool enabled = mode != MotionMode::Off;
    const bool reduced = mode == MotionMode::Reduced;
    MotionTable& motion = env_.motion;
    if (motion.enabled == enabled && motion.reduced == reduced && motion.categories == categories)
        return;
    motion.enabled = enabled;
    motion.reduced = reduced;
    motion.categories = categories;
    laid_ = false;
    Invalidate();
}

void Window::Layout() {
    if (!root_) return;
    root_->Measure(env_, Constraints{(float)lw_, (float)lh_});
    root_->Place(Rect{0, 0, (float)lw_, (float)lh_});
    laid_ = true;
}

void Window::Draw() {
    if (!sf_) return;
    // Apply a resize the event thread asked for. Here, because this is the main thread and the
    // surface belongs to it; before the damage check, because a resize is always a full frame.
    {
        int nw = 0, nh = 0;
        {
            std::lock_guard<std::mutex> g(size_mu_);
            nw = want_w_;
            nh = want_h_;
            want_w_ = want_h_ = 0;
        }
        if (nw > 0 && nh > 0 && (nw != lw_ || nh != lh_)) {
            lw_ = nw;
            lh_ = nh;
            au_surface_resize(sf_, nw, nh, scale_);   // keeps the pixels; no white flash
            if (resize_hook_) resize_hook_(nw, nh);
            laid_ = false;
            damage_.all();
            dirty_ = true;
        }
    }
    if (damage_.empty()) { dirty_ = false; return; }   // nothing asked to be redrawn
    const std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();

    if (!laid_) { Layout(); CollectFocusables(); damage_.all(); }   // new layout: all of it

    // Drive transitions. Retarget first, so a state change that happened since the last frame
    // starts moving; then, if anything IS moving, lay out again -- an animating node's size is
    // part of the layout, so the frame would otherwise show the old geometry.
    const bool allow = motion_allowed();
    bool moving = false;
    for (Node* n : all_) {
        n->Retarget(allow);
        if (n->Animating()) moving = true;
    }
    if (moving) {
        Layout();
        // Re-collect, because what answered Animating may have changed WHICH children exist:
        // an Either hands over a different subtree, and the focus order and the tick scan are
        // both built from that walk. Without this, Tab still led to the view you had left.
        // CollectFocusables already drops a focus that is no longer in the tree.
        CollectFocusables();
        damage_.all();        // a reveal moves everything below it; its own rect is not enough
    }

    const bool full = damage_.is_all();
    const Rect clip = full ? Rect{0, 0, (float)lw_, (float)lh_} : damage_.bounds();

    // Clip to the damaged union and redraw the tree through it. The nodes are not asked which
    // of them intersect: the clip rejects their pixels cheaply, and an intersection test per
    // node would cost more than it saves at this tree size. That stops being true for a tree
    // with thousands of nodes, which is what the list's virtualisation already prevents.
    // The damaged union bounds every clip the tree sets, so a widget cannot widen past it and
    // `au_clip_reset` cannot open the window back up.
    au_clip_base(sf_, clip.box());
    if (sf_ && surface_alpha_) au_clear_rect(sf_, clip.box(), au_color{0, 0, 0, 0});
    else au_fill_rect(sf_, clip.box(), env_.content);
    if (root_) root_->Draw(sf_, env_);
    if (getenv("AURORA_UI_TRACE")) {
        static bool reported_first_frame = false;
        if (!reported_first_frame) {
            reported_first_frame = true;
            const uint32_t* pixels = au_surface_pixels(sf_);
            const int px_w = au_surface_px_w(sf_);
            const int px_h = au_surface_px_h(sf_);
            const uint32_t center = pixels && px_w > 0 && px_h > 0
                ? pixels[(size_t)(px_h / 2) * (size_t)px_w + (size_t)(px_w / 2)] : 0;
            fprintf(stderr,
                    "ui: first frame %dx%d light=%d content=%u,%u,%u,%u center=%08x\n",
                    lw_, lh_, env_.light_scheme, env_.content.r, env_.content.g,
                    env_.content.b, env_.content.a, center);
        }
    }
    au_clip_base_clear(sf_);
    // Last, and by the window: a ghost has to be able to leave the widget it came from, and a
    // node can only draw inside its own frame.
    draw_ghost();
    DrawTooltip();
    au_clip_reset(sf_);
    if (frame_hook_) frame_hook_(*this);

    // AURORA_UI_SLOW_MS burns that many milliseconds inside the draw. It exists to prove the
    // budget gate fires: a safety mechanism nobody has watched trip is a mechanism that does not
    // work. Nothing reads it in a normal run.
    if (const char* sl = getenv("AURORA_UI_SLOW_MS")) {
        const double want = atof(sl);
        const std::chrono::steady_clock::time_point s0 = std::chrono::steady_clock::now();
        while (std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - s0)
                   .count() < want) {}
    }
    draw_ms_.push_back(
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());

    // Report the damage in BUFFER pixels, which is layout times scale.
    const double sc = scale_;
    total_px_ += (double)lw_ * lh_;
    if (full) {
        full_frames_++;
        damaged_px_ += (double)lw_ * lh_;
        au_wl_win_present_damage(win_, au_surface_pixels(sf_), au_surface_px_w(sf_),
                                 au_surface_px_h(sf_), (int)sc, nullptr, 0);
    } else {
        partial_frames_++;
        std::vector<int> r;
        r.reserve(damage_.rects().size() * 4);
        for (const Rect& e : damage_.rects()) {
            r.push_back((int)(e.x * sc));
            r.push_back((int)(e.y * sc));
            r.push_back((int)(e.w * sc) + 1);
            r.push_back((int)(e.h * sc) + 1);
            damaged_px_ += (double)e.w * e.h;
        }
        au_wl_win_present_damage(win_, au_surface_pixels(sf_), au_surface_px_w(sf_),
                                 au_surface_px_h(sf_), (int)sc, r.data(),
                                 (int)(r.size() / 4));
    }
    damage_.clear();
    dirty_ = false;
}

void Window::SetTransparentSurface(bool enabled) {
    if (surface_alpha_ == enabled) return;
    surface_alpha_ = enabled;
    if (sf_) au_surface_set_alpha_mode(sf_, enabled ? 1 : 0);
    Invalidate();
}

void Window::SetCursor(int shape) {
    if (cursor_shape_ == shape) return;
    cursor_shape_ = shape;
    if (win_) au_wl_win_set_cursor(win_, shape);
}

void Window::SetTooltipTarget(Node* target) {
    Node* candidate = target && !target->tooltip.empty() ? target : nullptr;
    const std::string text = candidate ? candidate->tooltip : std::string();
    if (candidate == tooltip_node_ && text == tooltip_text_) return;
    if (tooltip_visible_) Invalidate(tooltip_rect_);
    tooltip_node_ = candidate;
    tooltip_text_ = text;
    tooltip_since_ = std::chrono::steady_clock::now();
    tooltip_visible_ = false;
}

Rect Window::TooltipBounds() const {
    if (tooltip_text_.empty()) return {};
    const float fs = env_.size * 0.88f;
    const float pad_x = std::max(7.0f, env_.unit * 0.75f), pad_y = 4.0f;
    const float max_w = std::max(32.0f, std::min(420.0f, lw_ - 8.0f));
    const float w = std::min(max_w,
                             au_text_width(env_.font, fs, tooltip_text_.c_str(), -1) + pad_x * 2);
    const float h = fs + pad_y * 2 + 2;
    float x = px_ + 12, y = py_ + 18;
    if (x + w > lw_ - 4) x = std::max(4.0f, px_ - w - 12);
    if (y + h > lh_ - 4) y = std::max(4.0f, py_ - h - 12);
    x = std::max(4.0f, std::min(x, std::max(4.0f, lw_ - w - 4)));
    y = std::max(4.0f, std::min(y, std::max(4.0f, lh_ - h - 4)));
    return Rect{x, y, w, h};
}

void Window::DrawTooltip() {
    if (!tooltip_visible_ || tooltip_text_.empty() || ghost_on_) return;
    const Rect r = TooltipBounds();
    tooltip_rect_ = r;
    au_fill_round_rect(sf_, r.box(), 6, 6, au_color{27, 31, 42, 248});
    au_stroke_round_rect(sf_, r.box(), 6, 6, au_color{111, 126, 153, 150}, 1);
    au_clip_set(sf_, r.box());
    const float pad_x = std::max(7.0f, env_.unit * 0.75f);
    const std::string shown = elide_end(env_.font, env_.size * 0.88f, tooltip_text_,
                                        std::max(0.0f, r.w - pad_x * 2));
    au_text_draw(sf_, env_.font, env_.size * 0.88f, shown.c_str(), -1,
                 r.x + std::max(7.0f, env_.unit * 0.75f), r.y + r.h * 0.68f,
                 au_color{238, 242, 250, 255});
    au_clip_reset(sf_);
}

bool Window::motion_allowed() const {
    // The last eight frames decide. Eight is enough to notice sustained pressure and few enough
    // that one slow frame does not switch motion off for a whole interaction.
    const size_t n = draw_ms_.size();
    if (n < 8) return true;
    size_t over = 0;
    for (size_t i = n - 8; i < n; i++)
        if (draw_ms_[i] > 8.0) over++;
    if (over >= 3) { motion_degraded_++; return false; }
    return true;
}

Window::DamageStats Window::damage_stats() const {
    DamageStats s;
    s.full = full_frames_;
    s.partial = partial_frames_;
    s.mean_fraction = total_px_ > 0 ? damaged_px_ / total_px_ : 1.0;
    return s;
}

// The present_wl callbacks. These run on ITS thread and do exactly one thing: record.
void Window::Event(void* user, int kind, int a, int b) {
    Window* w = static_cast<Window*>(user);
    if (!w) return;
    std::lock_guard<std::mutex> g(w->q_mu_);
    // Pointer motion COALESCES. A pointer moving at 1000 Hz into a window drawing at 60 would
    // otherwise build a queue of positions that are all stale but the last, and the cursor would
    // lag behind the hand by however far behind the queue had fallen.
    if (kind == AU_EV_POINTER_MOVE && !w->queue_.empty() &&
        w->queue_.back().kind == AU_EV_POINTER_MOVE) {
        w->queue_.back().a = a;
        w->queue_.back().b = b;
        return;
    }
    // A bound, so a wedged main loop cannot be made to eat memory by waggling the mouse. Dropping
    // the OLDEST keeps the newest state, which is the one worth having.
    if (w->queue_.size() > 4096) w->queue_.erase(w->queue_.begin());
    InputEvent ev;
    ev.kind = kind;
    ev.a = a;
    ev.b = b;
    w->queue_.push_back(ev);
}

void Window::Key(void* user, const au_key* k) {
    Window* w = static_cast<Window*>(user);
    if (!w || !k) return;
    std::lock_guard<std::mutex> g(w->q_mu_);
    if (w->queue_.size() > 4096) w->queue_.erase(w->queue_.begin());
    InputEvent ev;
    ev.kind = InputEvent::kKey;
    ev.key = *k;
    w->queue_.push_back(ev);
}

// Main thread. Everything below here touches nodes, focus, damage and the surface, and is only
// ever reached from the loop.
void Window::DrainInput() {
    std::vector<InputEvent> todo;
    {
        std::lock_guard<std::mutex> g(q_mu_);
        todo.swap(queue_);
    }
    for (const InputEvent& ev : todo) {
        if (ev.kind == InputEvent::kKey) HandleKey(ev.key);
        else HandleEvent(ev.kind, ev.a, ev.b);
    }
}

void Window::HandleEvent(int kind, int a, int b) {
    Window* w = this;
    switch (kind) {
        case AU_EV_DND_ENTER:
        case AU_EV_DND_MOTION: {
            w->px_ = a / 256.0f; w->py_ = b / 256.0f;
            if (!w->external_drag_) {
                w->external_drag_ = true;
                w->drag_ = DragData{};
                w->drag_.mime = "text/uri-list";
            }
            Node* hit = w->root_ ? w->root_->HitTest(w->px_, w->py_) : nullptr;
            Node* want = nullptr;
            for (Node* n = hit; n; n = n->parent)
                if (n->CanAcceptDrop(w->drag_)) { want = n; break; }
            if (getenv("AURORA_DND_TRACE"))
                fprintf(stderr, "ui: dnd %s at %.1f,%.1f hit=%p target=%p\n",
                        kind == AU_EV_DND_ENTER ? "enter" : "motion", w->px_, w->py_,
                        (void*)hit, (void*)want);
            if (want != w->drag_tgt_) {
                if (w->drag_tgt_) { w->drag_tgt_->OnDropHover(w->px_, w->py_, false); w->Invalidate(w->drag_tgt_->frame); }
                w->drag_tgt_ = want;
            }
            if (w->drag_tgt_) { w->drag_tgt_->OnDropHover(w->px_, w->py_, true); w->Invalidate(w->drag_tgt_->frame); }
            au_wl_win_accept_uri_drop(w->win_, w->drag_tgt_ != nullptr);
            break;
        }
        case AU_EV_DND_LEAVE:
            if (w->external_drag_) {
                if (w->drag_tgt_) { w->drag_tgt_->OnDropHover(w->px_, w->py_, false); w->Invalidate(w->drag_tgt_->frame); }
                w->drag_tgt_ = nullptr; w->drag_ = DragData{}; w->external_drag_ = false;
            }
            break;
        case AU_EV_DND_DROP: {
            char bytes[1024 * 1024 + 1];
            int n = au_wl_win_take_uri_drop(w->win_, bytes, sizeof bytes);
            if (n >= 0) {
                w->drag_ = DragData::parse_uri_list(std::string(bytes, (size_t)n));
                if (w->drag_tgt_) {
                    Node* tgt = w->drag_tgt_; w->drag_tgt_ = nullptr;
                    tgt->OnDropHover(w->px_, w->py_, false);
                    tgt->OnDrop(w->px_, w->py_, w->drag_);
                }
            }
            w->drag_ = DragData{}; w->external_drag_ = false; w->Invalidate();
            break;
        }
        case AU_EV_CLOSE:
            w->quit_ = true;
            break;
        case AU_EV_MODS:
            // Which modifiers are held, kept so a PRESS can know. OnPressAt carries where and
            // how many clicks, not what was held, and a file manager needs Ctrl-click and
            // Shift-click to mean different things from a plain one.
            w->mods_ = (uint32_t)a;
            break;
        case AU_EV_RESIZE:
            // RECORD it; the loop applies it. This handler runs on present_wl's event thread,
            // and it used to call au_surface_resize here -- reallocating the pixel buffer while
            // the main thread was drawing into it. At scale 1 the sizes were benign enough to
            // get away with; at the 1.45 a real display asks for, Atlas aborted inside
            // Canvas::FillRect on the first fill of Window::Draw, indexing the vector that had
            // just been replaced underneath it.
            //
            // This is the same rule the menu and the clipboard already follow and it is the
            // third time it has been learned: handlers decide, the loop acts.
            if (a > 0 && b > 0) {
                std::lock_guard<std::mutex> g(w->size_mu_);
                w->want_w_ = a;
                w->want_h_ = b;
                w->dirty_ = true;
            }
            break;
        case AU_EV_ATLAS_PANEL_POLICY:
            // The policy listener runs on the presenter thread. It records only this event; the
            // toolkit updates widget colors and alpha on its own event-loop thread.
            w->Invalidate();
            break;
        case AU_EV_POINTER_MOVE: {
            if (w->ghost_on_) w->Invalidate(w->drag_ghost_rect());    // where it was
            w->px_ = a / 256.0f;
            w->py_ = b / 256.0f;
            if (w->ghost_on_) w->Invalidate(w->drag_ghost_rect());    // where it is now
            // A drag goes to the node the press landed on, not to whatever is under the
            // pointer now: dragging a selection past the end of a field must keep selecting in
            // that field rather than hand the motion to a neighbour.
            if (w->pressed_) {
                w->SetTooltipTarget(nullptr);
                w->drag_motion(w->px_, w->py_);
                // While a payload is in flight the press no longer means "scrub inside this
                // widget": a scrollbar thumb must not follow the pointer that is carrying a file.
                if (!w->drag_live_) {
                    w->pressed_->OnDragTo(w->px_, w->py_);
                    w->Invalidate(w->pressed_->frame);
                }
                break;
            }
            Node* n = w->root_ ? w->root_->HitTest(w->px_, w->py_) : nullptr;
            if (n != w->hover_) {
                // The payoff: a hover repaints the two nodes whose appearance changed, not the
                // window. Before damage tracking this was a full repaint of every frame a
                // pointer crossed a button.
                if (w->hover_) { w->hover_->OnLeave(); w->damage_hinted(w->hover_); }
                w->hover_ = n;
                if (n) { n->OnEnter(); n->OnHoverAt(w->px_, w->py_); w->damage_hinted(n); }
                w->SetTooltipTarget(n);
                w->SetCursor(n ? n->CursorAt(w->px_, w->py_) : AU_CURSOR_DEFAULT);
                break;
            }
            // The pointer moved INSIDE the node it was already in, which for a list or a grid
            // is a different row under it. The node says whether that changed anything, and
            // then says which rectangles: a hover down a listing is two rows per step, not the
            // pane, and a node that does not track the pointer answers false and costs nothing.
            if (n && n->OnHoverAt(w->px_, w->py_)) w->damage_hinted(n);
            w->SetCursor(n ? n->CursorAt(w->px_, w->py_) : AU_CURSOR_DEFAULT);
            break;
        }
        case AU_EV_POINTER_LEAVE:
            w->SetTooltipTarget(nullptr);
            w->SetCursor(AU_CURSOR_DEFAULT);
            if (w->hover_) {
                w->hover_->OnLeave();
                w->Invalidate(w->hover_->frame);
                w->hover_ = nullptr;
            }
            break;
        case AU_EV_POINTER_BUTTON: {
            if (getenv("AURORA_UI_TRACE"))
                fprintf(stderr, "ui: button a=%d pressed=%d at %.0f,%.0f\n", a, b, w->px_, w->py_);
            if (a == 2 || a == 3) {        // secondary button: BTN_RIGHT arrives as 2 or 3
                if (!b) break;             // act on press, as a context menu does
                Node* hit = w->root_ ? w->root_->HitTest(w->px_, w->py_) : nullptr;
                if (getenv("AURORA_UI_TRACE"))
                    fprintf(stderr, "ui: context hit=%s frame=%.0f,%.0f %.0fx%.0f\n",
                            hit ? (hit->name.empty() ? "(unnamed)" : hit->name.c_str()) : "NONE",
                            hit ? hit->frame.x : 0, hit ? hit->frame.y : 0,
                            hit ? hit->frame.w : 0, hit ? hit->frame.h : 0);
                for (Node* n = hit; n; n = n->parent)
                    if (n->OnContext(w->px_, w->py_)) { w->Invalidate(); break; }
                break;
            }
            if (a != 1) break;
            Node* n = w->root_ ? w->root_->HitTest(w->px_, w->py_) : nullptr;
            if (b) {
                w->SetTooltipTarget(nullptr);
                // Click counting: the same node, within 400 ms and 4 layout units, is a repeat.
                // Both bounds matter -- time alone makes two deliberate clicks in different
                // places a double-click, which is how a selection gets destroyed by accident.
                const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
                const double since =
                    std::chrono::duration<double, std::milli>(now - w->last_click_).count();
                const bool near = std::fabs(w->px_ - w->last_x_) < 4 &&
                                  std::fabs(w->py_ - w->last_y_) < 4;
                w->clicks_ = (n == w->last_node_ && since < 400 && near) ? w->clicks_ + 1 : 1;
                w->last_click_ = now;
                w->last_node_ = n;
                w->last_x_ = w->px_;
                w->last_y_ = w->py_;

                w->pressed_ = n;
                w->keyboard_driven_ = false;      // a press puts the halo away
                // Arm, do not start: whether this press is a drag is not known until it moves.
                w->drag_armed_ = n != nullptr;
                w->drag_x0_ = w->px_;
                w->drag_y0_ = w->py_;
                if (n) {
                    // A press moves focus to what was pressed, if it takes focus. Clicking a
                    // thing and then typing should talk to that thing.
                    if (n->CanFocus()) w->SetFocus(n);
                    n->OnPressAt(w->px_, w->py_, w->clicks_);
                    w->Invalidate(n->frame);
                }
            } else {
                // A drag that was in flight ends here and the release is ITS ending, not a
                // click on whatever happens to be under the pointer: releasing over a folder
                // after dragging a file there must not also select that folder.
                const bool was_drag = w->drag_live_;
                w->drag_finish(w->px_, w->py_);
                if (w->pressed_ && !was_drag) {
                    w->pressed_->OnRelease(w->pressed_ == n);
                    w->Invalidate(w->pressed_->frame);
                }
                w->pressed_ = nullptr;
                // A click handler can change anything, so after a release the safe answer is a
                // full frame. A node that knows better can call Invalidate(rect) itself.
                w->Invalidate();
            }
            break;
        }
        case AU_EV_WHEEL: {
            // Route to the node under the pointer and bubble up until something handles it.
            // This replaced a global pointer to the one list a window happened to have, which
            // worked only because there was exactly one.
            Node* n = w->root_ ? w->root_->HitTest(w->px_, w->py_) : nullptr;
            for (; n; n = n->parent) {
                if (n->OnWheel(b / 256.0f)) {
                    // A scroll changes every row, so the handler's own rect is the damage --
                    // still less than the window.
                    w->Invalidate(n->frame);
                    break;
                }
            }
            break;
        }
        default:
            break;
    }
}

void Window::HandleKey(const au_key& kk) {
    Window* w = this;
    const au_key* k = &kk;
    w->keys_seen_++;
    // The focus halo follows keyboard use: see Window::keyboard_driven.
    if (k->pressed) w->keyboard_driven_ = true;
    // A focused collection owns plain Tab before app accelerators: in Atlas, Tab advances the
    // file cursor until its edge, then follows component order from the current focus ring. Ctrl+Tab
    // leaves the collection immediately. Tab from other components continues from their focus.
    if (k->pressed && k->raw_char == '\t' &&
        !(w->focus_ && w->focus_->CapturesTabInput())) {
        // A stateful container can swap its active child between input and the next draw. Refresh
        // first, so Tab is delivered to the visible file view rather than a stale view node.
        w->CollectFocusables();
        if (!(k->mods & AU_MOD_CTRL) && w->focus_ && w->focus_->WantsTabNavigation()) {
            const bool took = w->focus_->OnKey(*k);
            if (took) {
                std::vector<Rect> hint;
                if (w->focus_->DamageHint(&hint))
                    for (const Rect& r : hint) w->Invalidate(r);
                else
                    w->Invalidate(w->focus_->frame);
                return;
            }
        }
        w->MoveFocus((k->mods & AU_MOD_SHIFT) ? -1 : 1);
        return;
    }
    // The app's accelerators first: they must work wherever the focus is, after toolkit-owned
    // Tab navigation has had the focused component's contextual behavior.
    if (w->key_hook_ && w->key_hook_(*k)) return;
    // OnKey is asked ONCE and the answer kept. Asking twice -- once to see whether it declined,
    // then again to let it act -- delivers every keystroke to the widget twice, which for a
    // list's type-ahead means every letter typed lands two deep.
    const bool took = w->focus_ && w->focus_->OnKey(*k);

    // An arrow the focused widget DECLINED moves focus instead. A list keeps its own up and
    // down, and a tree keeps expand and collapse; what reaches here is an arrow that meant
    // nothing where it was, which is exactly when a person expects to leave.
    if (!took && k->pressed && !(k->mods & AU_MOD_ALT) && w->focus_) {
        int dx = 0, dy = 0;
        switch (k->raw_char) {
            case 0x1c: dx = -1; break;
            case 0x1d: dx = 1; break;
            case 0x1e: dy = -1; break;
            case 0x1f: dy = 1; break;
            default: break;
        }
        if ((dx || dy) && w->MoveFocusSpatial(dx, dy)) return;
    }
    if (took) {
        std::vector<Rect> hint;
        if (w->focus_->DamageHint(&hint))
            for (const Rect& r : hint) w->Invalidate(r);
        else
            w->Invalidate(w->focus_->frame);
        return;
    }
    // Unhandled: bubble to the ancestors, so a container can act for a child.
    for (Node* n = w->focus_ ? w->focus_->parent : nullptr; n; n = n->parent)
        if (n->OnKey(*k)) { w->Invalidate(n->frame); return; }
}

void Window::CollectFocusables() {
    // A state change can replace a focused view node (Atlas swaps list, icon and masonry views
    // through Either). Preserve that component's focus by its stable name across the layout pass.
    // Views are often intentionally unnamed, so also remember the focused slot and semantic role.
    // This lets the replacement file view inherit focus without transferring it to an unrelated
    // toolbar control when Atlas changes presentation mode.
    int old_focus_index = -1;
    std::string old_focus_role;
    if (focus_) {
        const auto old = std::find(focusables_.begin(), focusables_.end(), focus_);
        if (old != focusables_.end()) {
            old_focus_index = (int)(old - focusables_.begin());
            old_focus_role = focus_->Role();
        }
    }
    if (focus_ && !focus_->name.empty()) focus_name_before_layout_ = focus_->name;
    focusables_.clear();
    all_.clear();
    if (!root_) return;
    // Depth-first in layout order, which is the order a reader's eye takes and therefore the
    // order Tab should follow.
    std::vector<Node*> stack{root_.get()};
    std::vector<Node*> order;
    while (!stack.empty()) {
        Node* n = stack.back();
        stack.pop_back();
        order.push_back(n);
        std::vector<Node*> kids;
        n->Children(&kids);
        for (size_t i = kids.size(); i > 0; i--) stack.push_back(kids[i - 1]);
    }
    all_ = order;
    for (Node* n : order) {
        n->Attached(this);
        if (n->CanFocus()) focusables_.push_back(n);
    }
    if (focus_ && std::find(focusables_.begin(), focusables_.end(), focus_) == focusables_.end()) {
        Node* replacement = nullptr;
        if (!focus_name_before_layout_.empty()) {
            for (Node* n : focusables_) {
                if (n->name == focus_name_before_layout_) { replacement = n; break; }
            }
        }
        if (!replacement && focus_->WantsTabNavigation() && old_focus_index >= 0 &&
            old_focus_index < (int)focusables_.size() &&
            old_focus_role == focusables_[old_focus_index]->Role() &&
            focusables_[old_focus_index]->WantsTabNavigation()) {
            replacement = focusables_[old_focus_index];
        }
        // If a component was replaced, transfer the focus ring to its same-named counterpart.
        // If it simply disappeared (for example, a modal replaced the page), clear focus and
        // let the new branch choose its own initial target.
        focus_->OnFocus(false);
        focus_ = replacement;
        if (focus_) focus_->OnFocus(true);
    }
    focus_name_before_layout_.clear();
}

void Window::SetFocus(Node* n) {
    if (n == focus_) return;
    if (getenv("AURORA_UI_TRACE"))
        fprintf(stderr, "ui: focus %s -> %s\n",
                focus_ ? (focus_->name.empty() ? "(unnamed)" : focus_->name.c_str()) : "NONE",
                n ? (n->name.empty() ? "(unnamed)" : n->name.c_str()) : "NONE");
    if (focus_) { focus_->OnFocus(false); Invalidate(focus_->frame); }
    focus_ = n;
    if (focus_) { focus_->OnFocus(true); Invalidate(focus_->frame); }
}

void Window::MoveFocus(int delta) {
    if (focusables_.empty()) return;
    // Collections such as Atlas's file pane handle Tab themselves before this method is reached.
    // For ordinary controls, follow the global tree order starting from the current focus ring.
    // With no owner, Tab starts first and Shift+Tab starts last.
    const int n = (int)focusables_.size();
    int current = -1;
    int destination = -1;
    for (size_t i = 0; i < focusables_.size(); ++i)
        if (focusables_[i] == focus_) { current = (int)i; break; }
    // A focused container can survive a layout change while its inner focusable gets replaced.
    // Use its position in the current tree to find the next stop in that direction instead of
    // defaulting to the toolbar (or the final control) at the start of traversal.
    if (current < 0 && focus_) {
        Node* ancestor = focus_->parent;
        while (ancestor && current < 0) {
            for (size_t i = 0; i < focusables_.size(); ++i)
                if (focusables_[i] == ancestor) { current = (int)i; break; }
            ancestor = ancestor->parent;
        }
        if (current < 0) {
            const auto pos = std::find(all_.begin(), all_.end(), focus_);
            if (pos != all_.end()) {
                const int tree_index = (int)(pos - all_.begin());
                int distance = INT_MAX;
                for (size_t i = 0; i < focusables_.size(); ++i) {
                    const auto candidate = std::find(all_.begin(), all_.end(), focusables_[i]);
                    if (candidate == all_.end()) continue;
                    const int candidate_index = (int)(candidate - all_.begin());
                    const int signed_distance = candidate_index - tree_index;
                    if ((delta > 0 && signed_distance > 0 && signed_distance < distance) ||
                        (delta < 0 && signed_distance < 0 && -signed_distance < distance)) {
                        distance = std::abs(signed_distance);
                        destination = (int)i;
                    }
                }
            }
        }
    }
    int at = destination >= 0 ? destination
                              : (current >= 0 ? current + delta : (delta < 0 ? n - 1 : 0));
    at = ((at % n) + n) % n;
    SetFocus(focusables_[at]);
}

Node* Window::FindNamed(const char* name) {
    if (!root_ || !name) return nullptr;
    std::vector<Node*> stack{root_.get()};
    while (!stack.empty()) {
        Node* n = stack.back();
        stack.pop_back();
        if (n->name == name) return n;
        std::vector<Node*> kids;
        n->Children(&kids);
        for (size_t i = kids.size(); i > 0; i--) stack.push_back(kids[i - 1]);
    }
    return nullptr;
}

bool Window::FocusNamed(const char* name) {
    if (focusables_.empty()) CollectFocusables();
    Node* n = FindNamed(name);
    if (!n || !n->CanFocus()) return false;
    SetFocus(n);
    return true;
}

bool Window::MoveFocusSpatial(int dx, int dy) {
    if (focusables_.empty()) CollectFocusables();
    if (!focus_ || focusables_.size() < 2) return false;
    const Rect f = focus_->frame;
    const float cx = f.x + f.w * 0.5f, cy = f.y + f.h * 0.5f;
    Node* best = nullptr;
    float best_d = 0;
    for (Node* n : focusables_) {
        if (n == focus_ || n->frame.w <= 0 || n->frame.h <= 0) continue;
        const float ddx = n->frame.x + n->frame.w * 0.5f - cx;
        const float ddy = n->frame.y + n->frame.h * 0.5f - cy;
        // Strictly in the direction asked for. Without this, Left from a left-hand pane picks
        // the thing to its RIGHT because it happens to be nearest.
        if (dx != 0 && ddx * dx <= 0) continue;
        if (dy != 0 && ddy * dy <= 0) continue;
        const float along = dx != 0 ? std::fabs(ddx) : std::fabs(ddy);
        const float across = dx != 0 ? std::fabs(ddy) : std::fabs(ddx);
        // Drift across the axis costs double, so Left from the list prefers the sidebar beside
        // it over the toolbar button that is also technically to the left, but far above.
        const float d = along + across * 2;
        if (!best || d < best_d) {
            best = n;
            best_d = d;
        }
    }
    if (!best) return false;
    SetFocus(best);
    return true;
}

void Window::FocusFirst() {
    if (focusables_.empty()) CollectFocusables();
    if (!focusables_.empty()) SetFocus(focusables_.front());
}

// ---- the drag state machine ---------------------------------------------------------------------
//
// A drag is a PRESS THAT MOVED, not a mode. The pressed node is asked for a payload only once
// the pointer has travelled past a threshold, and a node with nothing to drag declines, leaving
// the press meaning what it meant before. Without the threshold every click on a filename would
// begin a drag and nothing could be selected; without the decline, a list could not both select
// and drag.
void Window::drag_motion(float x, float y) {
    if (getenv("AURORA_UI_TRACE"))
        fprintf(stderr, "ui: drag_motion armed=%d live=%d pressed=%s d=%.1f,%.1f\n",
                (int)drag_armed_, (int)drag_live_,
                pressed_ ? (pressed_->name.empty() ? "(unnamed)" : pressed_->name.c_str()) : "NONE",
                x - drag_x0_, y - drag_y0_);
    if (drag_armed_ && !drag_live_) {
        // 6 layout units. Below about four, a drag starts on the hand tremor of an ordinary
        // click; far above it, dragging feels like it is resisting.
        if (std::fabs(x - drag_x0_) < 6 && std::fabs(y - drag_y0_) < 6) return;
        drag_armed_ = false;
        DragData d;
        if (!pressed_ || !pressed_->OnDragStart(drag_x0_, drag_y0_, &d) || d.mime.empty()) return;
        drag_ = std::move(d);
        drag_src_ = pressed_;
        drag_live_ = true;
        // The ghost, built once here from what is being dragged. The window can do this
        // because a uri-list IS the payload: the leaf name and the count are in it, and an app
        // that wants a different ghost says so with SetDragGhost. Without a default, every app
        // would have to build one and the gesture would have no feedback until it did -- and
        // the presenter cannot change the cursor, so the ghost is the only feedback there is.
        if (!drag_.paths.empty()) {
            DragGhost g;
            std::string leaf = drag_.paths[0];
            while (!leaf.empty() && leaf.back() == '/') leaf.pop_back();
            const size_t sl = leaf.find_last_of('/');
            if (sl != std::string::npos) leaf = leaf.substr(sl + 1);
            // Row-backed file managers already know the item kind from their directory scan.
            // Falling back to stat here stalls the UI on slow, removable or network filesystems.
            const bool dir = drag_.has_directory_hint && drag_.first_is_directory;
            g.label = leaf;
            g.icon = IconFromName(leaf, dir);
            g.count = (int)drag_.paths.size();
            SetDragGhost(g);
        }
        if (getenv("AURORA_UI_TRACE"))
            fprintf(stderr, "ui: drag START %zu path(s) first=%s\n", drag_.paths.size(),
                    drag_.paths.empty() ? "-" : drag_.paths[0].c_str());
        Invalidate();
    }
    if (!drag_live_) return;

    // The target is whatever is under the pointer and willing, walking UP from the hit so a row
    // inside a list can decline and let the list answer.
    //
    // The SOURCE is not excluded, and that is the important part. Excluding it to stop a drop on
    // itself looked like care and broke the main gesture outright: dragging a file onto a folder
    // in the same list is a drop on the source. Whether a particular drop is a no-op is a
    // question only the node can answer -- the list compares destination against origin per path
    // -- so the node answers it.
    Node* hit = root_ ? root_->HitTest(x, y) : nullptr;
    Node* want = nullptr;
    for (Node* n = hit; n; n = n->parent)
        if (n->CanAcceptDrop(drag_)) { want = n; break; }

    if (want != drag_tgt_) {
        // The leave is guaranteed: a target that highlighted itself gets told, even when the
        // pointer left the window entirely or the drag was cancelled.
        if (drag_tgt_) { drag_tgt_->OnDropHover(x, y, false); Invalidate(drag_tgt_->frame); }
        drag_tgt_ = want;
        if (drag_tgt_) Invalidate(drag_tgt_->frame);
    }
    if (drag_tgt_) { drag_tgt_->OnDropHover(x, y, true); Invalidate(drag_tgt_->frame); }
}

void Window::drag_finish(float x, float y) {
    ClearDragGhost();
    drag_armed_ = false;
    if (!drag_live_) return;
    Node* tgt = drag_tgt_;
    // Cleared BEFORE the handler runs: a drop handler may rebuild the tree (dropping a file into
    // a folder re-reads the directory), and leaving a pointer to a node it might free is how a
    // use-after-free gets written.
    drag_live_ = false;
    drag_tgt_ = nullptr;
    drag_src_ = nullptr;
    if (getenv("AURORA_UI_TRACE"))
        fprintf(stderr, "ui: drag FINISH tgt=%s\n",
                tgt ? (tgt->name.empty() ? "(unnamed)" : tgt->name.c_str()) : "NONE");
    if (tgt) {
        tgt->OnDropHover(x, y, false);
        tgt->OnDrop(x, y, drag_);
    }
    drag_ = DragData{};
    Invalidate();
}

// Damage for a node that has just ticked.
//
// A node animating its own GEOMETRY cannot damage itself. While a reveal opens from zero its
// frame is zero-WIDE, so Invalidate(frame) adds a degenerate rectangle, the damage list stays
// empty, and Draw returns at its first line -- before the layout that would have given the node
// a frame to damage. The animation then advanced correctly and invisibly, forever: the preview
// pane reported open and running at fraction 0.000 every frame.
//
// A node whose size is part of the layout owes the window a full frame anyway; Draw's own
// `moving` branch already says so with damage_.all(). This is that same rule, one step earlier.
// ---- the drag ghost -----------------------------------------------------------------------
//
// The plate is 85% opaque in the design; the surface is opaque, so the plate is MIXED with what
// it covers rather than blended per pixel -- which is also what keeps it one fill instead of a
// read-modify-write over the frame underneath.
static au_color mix(au_color a, au_color b, float t) {
    return au_color{(uint8_t)(a.r + (b.r - a.r) * t), (uint8_t)(a.g + (b.g - a.g) * t),
                    (uint8_t)(a.b + (b.b - a.b) * t), 255};
}

void Window::SetDragGhost(const DragGhost& g) {
    if (ghost_on_) Invalidate(drag_ghost_rect());      // where it was
    ghost_ = g;
    ghost_on_ = true;
    Invalidate(drag_ghost_rect());                     // where it is
}

void Window::ClearDragGhost() {
    if (!ghost_on_) return;
    Invalidate(drag_ghost_rect());
    ghost_on_ = false;
}

Rect Window::drag_ghost_rect() const {
    if (!ghost_on_) return Rect{};
    const float u = env_.unit;
    const float icon = ghost_.has_icon ? u * 3 : 0;          // 24 at the unit of 8
    const float label = std::min(ghost_.max_label,
                                 au_text_width(env_.font, env_.size, ghost_.label.c_str(), -1));
    const float w = u + icon + (icon > 0 ? u : 0) + label + u;
    const float h = std::max(icon, text_h(env_)) + u;
    // Offset from the pointer, not under it: a ghost centred on the pointer hides the row it is
    // about to be dropped on. Clamped into the window, because the offset puts it outside near
    // the right and bottom edges, and a ghost you cannot see is a drag with no feedback at all
    // -- which is the state this exists to fix, the presenter having no cursor to change.
    const float x = std::max(0.0f, std::min(px_ + 12, (float)lw_ - w));
    const float y = std::max(0.0f, std::min(py_ + 12, (float)lh_ - h));
    return Rect{x, y, w, h};
}

void Window::draw_ghost() {
    if (!ghost_on_) return;
    const Rect r = drag_ghost_rect();
    const float u = env_.unit;
    au_fill_round_rect(sf_, r.box(), 6, 6, mix(env_.content, env_.surface_hi, 0.85f));
    float x = r.x + u;
    if (ghost_.has_icon) {
        draw_icon(sf_, Rect{x, r.y + (r.h - u * 3) / 2, u * 3, u * 3}, ghost_.icon,
                  au_surface_scale(sf_), false, env_.surface_hi, env_.light_scheme);
        x += u * 3 + u;
    }
    const std::string shown = elide_middle(env_.font, env_.size, ghost_.label, ghost_.max_label);
    au_text_draw(sf_, env_.font, env_.size, shown.c_str(), -1, x,
                 baseline_in(env_, Rect{x, r.y, r.w, r.h}), env_.fg);
    if (ghost_.count > 1) {
        // The count, in a circle at the plate's top-right corner. A drag of three files that
        // looked like a drag of one is how two of them get left behind.
        const float d = u * 2.25f;
        const au_rect b{r.x + r.w - d * 0.6f, r.y - d * 0.4f, r.x + r.w + d * 0.4f,
                        r.y + d * 0.6f};
        au_fill_ellipse(sf_, b, env_.accent);
        char n[16];
        snprintf(n, sizeof n, "%d", ghost_.count > 99 ? 99 : ghost_.count);
        const float tw = au_text_width(env_.font, env_.size * 0.85f, n, -1);
        au_text_draw(sf_, env_.font, env_.size * 0.85f, n, -1, (b.l + b.r) / 2 - tw / 2,
                     (b.t + b.b) / 2 + env_.size * 0.3f, env_.accent_ink);
    }
}

// Damage what a node says changed, or its whole frame when it has nothing better to say. The
// same three lines were written out at every call site that handled an event; a hover is the
// one where getting it wrong is a full repaint per pointer move.
void Window::damage_hinted(Node* n) {
    if (!n) return;
    std::vector<Rect> hint;
    if (n->DamageHint(&hint)) {
        for (const Rect& r : hint) Invalidate(r);
        return;
    }
    Invalidate(n->frame);
}

void Window::damage_for(Node* n) {
    if (n->Animating()) Invalidate();
    else Invalidate(n->frame);
}

int Window::Run(int frames, bool force_redraw, int max_ms) {
    if (!win_) return 1;
    const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    Draw();
    while (!quit_) {
        if (frames > 0 && (int)draw_ms_.size() >= frames) break;
        if (max_ms > 0 &&
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                    .count() > max_ms)
            break;
        // Input first: dispatch what the event thread recorded, on THIS thread, where the
        // nodes live. Before the deferred queue, because a handler may defer something.
        DrainInput();
        // Then deferred work, BEFORE drawing. An event handler cannot create a surface -- it
        // runs on present_wl's event thread, which holds the display mutex, so au_wl_popup_create
        // would deadlock against it. Handlers decide; the loop acts.
        {
            std::vector<std::function<void()>> todo;
            {
                std::lock_guard<std::mutex> g(deferred_mu_);
                todo.swap(deferred_);
            }
            for (auto& f : todo) f();
        }
        reapTasks();
        // A worker asked for a frame. Turned into damage HERE, on the main thread, because the
        // damage list is the main thread's.
        if (ext_dirty_.exchange(false, std::memory_order_acquire)) Invalidate();
        if (force_redraw) Invalidate();
        if (dirty_) {
            Draw();
            continue;             // drain the work that is already pending before sleeping
        }
        // Sleep until the event thread dispatched something. Events arrive on present_wl's own
        // thread and set dirty_ through the handlers, so this is the whole loop: wake, redraw
        // what changed, sleep. The old version called Draw() unconditionally, which spun a core
        // and made every frame measurement a measurement of a busy loop.
        //
        // The timeout is a floor on responsiveness, not a tick: nothing animates yet. When the
        // animation driver lands it shortens this while a transition is running.
        // Sleep no longer than the shortest tick anything asks for: a caret blinks at 530 ms, a
        // running transition wants 16. An idle window with nothing animating sleeps the full
        // interval, which is what keeps a desktop of open windows off the CPU.
        int tick = 0;
        for (Node* n : all_) {
            const int t = n->TickMs();
            if (t > 0 && (tick == 0 || t < tick)) tick = t;
        }
        if (focus_) {
            const int t = focus_->TickMs();
            if (t > 0 && (tick == 0 || t < tick)) tick = t;
        }
        int wait = max_ms > 0 ? std::min(20, tick > 0 ? tick : 20)
                              : (tick > 0 ? tick : 100);
        if (tooltip_node_ && !tooltip_visible_) {
            const auto due = tooltip_since_ + timing::kTooltipDelay;
            const auto now = std::chrono::steady_clock::now();
            const int remaining = std::max(0, (int)std::chrono::duration_cast<std::chrono::milliseconds>(due - now).count());
            wait = std::min(wait, remaining);
        }
        // Tick after the wait WHATEVER the wait returned. This used to tick only on a timeout,
        // which meant an animation advanced only while nothing else was happening: under a
        // compositor sending frame callbacks the wait is woken every time, so the ease never
        // got a tick and every transition in the toolkit sat frozen at its starting value. The
        // preview pane reported itself open, running and at fraction 0.000, forever.
        //
        // Ticking extra times is free and correct because Ease::tick reads the clock rather
        // than counting calls; ticking too rarely was the bug.
        au_wl_wait(wl_, wait);
        if (tooltip_node_ && !tooltip_visible_ && !ghost_on_ &&
            std::chrono::steady_clock::now() - tooltip_since_ >= timing::kTooltipDelay) {
            tooltip_visible_ = true;
            tooltip_rect_ = TooltipBounds();
            Invalidate(tooltip_rect_);
        }
        if (tick > 0) {
            for (Node* n : all_)
                if (n->TickMs() > 0) { n->OnTick(); damage_for(n); }
            if (focus_ && focus_->TickMs() > 0) { focus_->OnTick(); damage_for(focus_); }
        }
    }
    return 0;
}

Window::Timing Window::timing() const {
    Timing t;
    if (draw_ms_.empty()) return t;
    std::vector<double> v = draw_ms_;
    std::sort(v.begin(), v.end());
    t.frames = v.size();
    t.p50 = v[v.size() / 2];
    t.p95 = v[(size_t)(v.size() * 0.95)];
    t.max = v.back();
    t.over_8ms = (size_t)std::count_if(v.begin(), v.end(), [](double d) { return d > 8.0; });
    return t;
}

}  // namespace ui
}  // namespace aurora
