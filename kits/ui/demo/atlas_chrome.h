// Atlas's own chrome: the three things docs/atlas-design.md section 2.1 asks for that are
// regions rather than widgets -- a band of chrome colour with a hairline on one edge, and a
// status line whose two halves know each other's width.
//
// Why these are here and not in kits/aurora-ui/ui.h: neither is a control. A Band is "this strip
// of the window is the toolbar", which is an application's layout and not a toolkit widget, and
// a StatusLine is one app's sentence drawn two ways. Both are built from Node, which is public
// API, so this is the toolkit being used rather than extended.
//
// The display-integrity rule is the whole reason StatusLine is a node at all. An
// HStack{Label, Spacer, Label} measures each label on its own and places them where they fall,
// so at 480 wide the two halves of one line overlap and the window shows a sentence that is
// neither of them. A line whose halves are drawn without each knowing the other's width is the
// same defect class this codebase has shipped four times.
#pragma once

#include "../ui.h"
#include "../text_util.h"
#include "atlas_tabs.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <string>
#include <vector>

namespace atlas {

using namespace aurora::ui;

// Which colour role the band is filled with, and which edge carries its hairline. Roles, not
// colours: the band is drawn from the Env it is handed, so a theme change is a theme change.
enum class BandFill { Chrome, Content };
enum class BandEdge { None, Top, Bottom, Left };

// A strip of the window: a size it states on either axis (-1 means "whatever the child is"),
// one fill, one hairline, and one child inset by `pad`.
//
// The child is placed in the INSET box, which is how the toolbar's 28 px buttons end up centred
// in a 44 px bar: a stack stretches its children to its cross size, so the only way to give a
// button 28 of 44 is to hand the stack 28.
//
// Stating the WIDTH matters for the preview pane and is the kind of thing that is wrong before
// it is seen: a band that answered "all of it" beside a weighted sibling starved the sibling to
// zero and the preview opened over the whole listing instead of beside it. The toolkit's own
// `sized` carries the same warning for the same reason.
class BandNode : public Node {
public:
    BandNode(Desc c, float w, float h, BandFill fill, BandEdge edge, Insets p)
        : c_(std::move(c)), w_(w), h_(h), fill_(fill), edge_(edge) {
        pad = p;
    }

    Size Measure(const Env& e, Constraints c) override {
        Constraints cc = shrink(c);
        if (w_ >= 0) cc.max_w = w_ - pad.l - pad.r;
        if (h_ >= 0) cc.max_h = h_ - pad.t - pad.b;
        const Size s = c_->Measure(e, cc);
        return Size{w_ >= 0 ? w_ : s.w + pad.l + pad.r,
                    h_ >= 0 ? h_ : s.h + pad.t + pad.b};
    }
    void Place(Rect r) override {
        frame = r;
        c_->parent = this;
        c_->Place(inner());
    }
    void Draw(au_surface* s, const Env& e) override {
        if (frame.w <= 0 || frame.h <= 0) return;
        au_fill_rect(s, frame.box(), fill_ == BandFill::Chrome ? e.surface : e.content);
        c_->Draw(s, e);
        // One pixel, in `hairline`, drawn last so nothing the child painted sits on it. Regions
        // are separated by hairlines and never by shadows or boxes (section 3.4).
        const float r = frame.x + frame.w - 1, b = frame.y + frame.h - 1;
        switch (edge_) {
            case BandEdge::Top:    au_stroke_line(s, frame.x, frame.y, r, frame.y, e.hairline, 1); break;
            case BandEdge::Bottom: au_stroke_line(s, frame.x, b, r, b, e.hairline, 1); break;
            case BandEdge::Left:   au_stroke_line(s, frame.x, frame.y, frame.x, b, e.hairline, 1); break;
            case BandEdge::None:   break;
        }
    }
    Node* HitTest(float x, float y) override {
        if (!frame.has(x, y)) return nullptr;
        if (Node* n = c_->HitTest(x, y)) return n;
        return this;    // the band swallows a click on its own padding; see 6.10
    }
    void Children(std::vector<Node*>* out) override { out->push_back(c_.get()); }

private:
    Desc c_;
    float w_, h_;
    BandFill fill_;
    BandEdge edge_;
};

// A horizontal band: the width it is given, the height it states.
inline Desc Band(Desc child, float h, BandFill fill, BandEdge edge, Insets p = Insets()) {
    return std::make_shared<BandNode>(std::move(child), -1, h, fill, edge, p);
}
// A vertical one: the width it states, the height it is given.
inline Desc SideBand(Desc child, float w, BandFill fill, BandEdge edge, Insets p = Insets()) {
    return std::make_shared<BandNode>(std::move(child), w, -1, fill, edge, p);
}

// The status bar's one line: a count on the left, the last action on the right, and the
// guarantee that they never touch.
//
// The right half is the one that gives, because the left is the shorter and the more often
// read; it middle-elides into whatever the left leaves. If the LEFT alone would fill the line it
// is end-elided too, so the worst case is a short sentence and never two sentences on top of
// one another.
class StatusLineNode : public Node {
public:
    StatusLineNode(State<std::string>* left, State<std::string>* right) : l_(left), r_(right) {
        if (l_) l_->attach(this);
        if (r_) r_->attach(this);
    }

    Size Measure(const Env& e, Constraints c) override {
        return Size{c.max_w >= 0 ? c.max_w : 200, std::round(e.size * 0.85f * 1.35f)};
    }
    void Draw(au_surface* s, const Env& e) override {
        if (frame.w <= 0) return;
        const float cap = e.size * 0.85f;                 // `caption`, 11 at the base of 13
        const float base = frame.y + frame.h * 0.72f;
        const std::string left = l_ ? l_->get() : std::string();
        const std::string right = r_ ? r_->get() : std::string();
        // An error says so in `destructive`, and the design names the two words it starts with
        // so that the colour is never the only carrier of the meaning.
        const bool bad = right.compare(0, 8, "Refused:") == 0 || right.compare(0, 7, "Failed:") == 0;
        const float gap = e.unit;                          // 8 between the halves, at minimum
        // The one italic in the whole window (section 3.1), with a fallback: au_font is a pair
        // of ids and an unset one draws nothing at all, which would hide the half rather than
        // de-emphasise it.
        const au_font em = (e.italic.family || e.italic.style) ? e.italic : e.font;
        const float lw = au_text_width(e.font, cap, left.c_str(), -1);
        // What the right half may have is what the left does not want, less the gap. This is
        // the whole point of the node: the number comes from the other half, not from a guess.
        const float room = std::max(0.0f, frame.w - std::min(lw, frame.w) - gap);
        const std::string rs = elide_middle(em, cap, right, room);
        const float rw = au_text_width(em, cap, rs.c_str(), -1);
        const std::string ls = lw <= frame.w - (rs.empty() ? 0 : rw + gap)
                                   ? left
                                   : elide_middle(e.font, cap, left,
                                                  frame.w - (rs.empty() ? 0 : rw + gap));
        au_text_draw(s, e.font, cap, ls.c_str(), -1, frame.x, base, e.dim);
        if (!rs.empty())
            au_text_draw(s, em, cap, rs.c_str(), -1,
                         frame.x + frame.w - rw, base, bad ? e.destructive : e.dim);
        last_left_w_ = au_text_width(e.font, cap, ls.c_str(), -1);
        last_right_x_ = rs.empty() ? frame.x + frame.w : frame.x + frame.w - rw;
        last_left_ = ls;
        last_right_ = rs;
    }

    // What was actually drawn, for the check that the two halves never overlap (C2.4). The
    // STRINGS as well as the geometry, because the geometry alone cannot fail: a node that
    // shortened the left half until the two fitted would satisfy every arithmetic check while
    // breaking the rule, which is that the right half is the one that gives.
    float left_width() const { return last_left_w_; }
    float right_x() const { return last_right_x_; }
    const std::string& left_shown() const { return last_left_; }
    const std::string& right_shown() const { return last_right_; }

private:
    State<std::string>* l_;
    State<std::string>* r_;
    float last_left_w_ = 0, last_right_x_ = 0;
    std::string last_left_, last_right_;
};

inline Desc StatusLine(State<std::string>* left, State<std::string>* right) {
    return std::make_shared<StatusLineNode>(left, right);
}

// Compact horizontal tab strip for Atlas's multi-tab workspace. Measures to 0 px tall when only
// one tab is open so the default single-tab layout and golden frames remain bit-identical.
class TabStripNode : public Node {
public:
    static constexpr float kHeight = 28.0f;
    static constexpr float kNewBtnWidth = 28.0f;
    static constexpr float kCloseWidth = 18.0f;

    TabStripNode(const TabModel* model, State<int>* revision, std::string home_path,
                 std::function<void(size_t)> on_activate,
                 std::function<void(size_t)> on_close,
                 std::function<void()> on_new)
        : model_(model),
          revision_(revision),
          home_path_(std::move(home_path)),
          on_activate_(std::move(on_activate)),
          on_close_(std::move(on_close)),
          on_new_(std::move(on_new)) {
        if (revision_) revision_->attach(this);
    }

    const char* Role() const override { return "tablist"; }

    Size Measure(const Env&, Constraints c) override {
        const float w = c.max_w >= 0 ? c.max_w : 400.0f;
        if (!model_ || !model_->ShowTabBar()) return Size{w, 0.0f};
        return Size{w, kHeight};
    }

    void Draw(au_surface* s, const Env& e) override {
        if (!model_ || !model_->ShowTabBar() || frame.w <= 0 || frame.h <= 0) return;
        au_fill_rect(s, frame.box(), e.surface);
        const size_t n = model_->Count();
        const float avail = std::max(0.0f, frame.w - kNewBtnWidth);
        const float tab_w = n > 0 ? std::min(200.0f, avail / static_cast<float>(n)) : 0.0f;
        const float cap = e.size * 0.9f;
        const float base = frame.y + frame.h * 0.68f;

        for (size_t i = 0; i < n; ++i) {
            const float tx = frame.x + static_cast<float>(i) * tab_w;
            const Rect box{tx, frame.y, tab_w, frame.h - 1.0f};
            const bool active = i == model_->ActiveIndex();
            const bool hovered = static_cast<int>(i) == hover_tab_;
            if (active) {
                au_fill_rect(s, box.box(), e.content);
                au_fill_rect(s, Rect{tx, frame.y, tab_w, 2.0f}.box(), e.accent);
            } else if (hovered) {
                au_fill_rect(s, box.box(), e.hover);
            }
            const float label_x = tx + 8.0f;
            const float label_room = std::max(0.0f, tab_w - 14.0f - kCloseWidth);
            const std::string title =
                elide_end(e.font, cap, model_->TitleAt(i, home_path_), label_room);
            au_text_draw(s, active ? e.bold : e.font, cap, title.c_str(), -1, label_x, base,
                         active ? e.fg : e.dim);
            const float close_x = tx + tab_w - kCloseWidth + 4.0f;
            au_text_draw(s, e.font, cap, "\xc3\x97", -1, close_x, base,
                         (hovered && hover_close_) ? e.destructive : e.dim);
            const float sep_x = tx + tab_w - 1.0f;
            au_stroke_line(s, sep_x, frame.y + 4.0f, sep_x, frame.y + frame.h - 5.0f,
                           e.hairline, 1.0f);
        }

        // "+" button to open a new tab.
        const float plus_x = frame.x + static_cast<float>(n) * tab_w;
        if (plus_x + kNewBtnWidth <= frame.x + frame.w + 0.5f) {
            if (hover_new_) {
                au_fill_rect(s, Rect{plus_x, frame.y, kNewBtnWidth, frame.h - 1.0f}.box(), e.hover);
            }
            au_text_draw(s, e.font, e.size, "+", -1, plus_x + 9.0f, base, e.dim);
        }

        const float b = frame.y + frame.h - 1.0f;
        au_stroke_line(s, frame.x, b, frame.x + frame.w - 1.0f, b, e.hairline, 1.0f);
    }

    Node* HitTest(float x, float y) override {
        if (!model_ || !model_->ShowTabBar() || frame.h <= 0 || !frame.has(x, y)) return nullptr;
        return this;
    }

    bool OnHoverAt(float x, float y) override {
        if (!model_ || !model_->ShowTabBar() || !frame.has(x, y)) {
            const bool changed = hover_tab_ != -1 || hover_close_ || hover_new_;
            hover_tab_ = -1;
            hover_close_ = false;
            hover_new_ = false;
            return changed;
        }
        int new_tab = -1;
        bool new_close = false;
        bool new_plus = false;
        hit_region(x, &new_tab, &new_close, &new_plus);
        const bool changed = new_tab != hover_tab_ || new_close != hover_close_ ||
                             new_plus != hover_new_;
        hover_tab_ = new_tab;
        hover_close_ = new_close;
        hover_new_ = new_plus;
        return changed;
    }

    void OnPressAt(float x, float y, int) override {
        if (!model_ || !model_->ShowTabBar() || !frame.has(x, y)) return;
        int tab = -1;
        bool close_hit = false;
        bool plus_hit = false;
        hit_region(x, &tab, &close_hit, &plus_hit);
        if (plus_hit) {
            if (on_new_) on_new_();
            return;
        }
        if (tab >= 0) {
            if (close_hit) {
                if (on_close_) on_close_(static_cast<size_t>(tab));
            } else if (on_activate_) {
                on_activate_(static_cast<size_t>(tab));
            }
        }
    }

private:
    void hit_region(float x, int* tab_out, bool* close_out, bool* plus_out) const {
        *tab_out = -1;
        *close_out = false;
        *plus_out = false;
        const size_t n = model_ ? model_->Count() : 0;
        if (n == 0) return;
        const float avail = std::max(0.0f, frame.w - kNewBtnWidth);
        const float tab_w = std::min(200.0f, avail / static_cast<float>(n));
        const float rel_x = x - frame.x;
        const float tabs_end = static_cast<float>(n) * tab_w;
        if (rel_x >= tabs_end && rel_x <= tabs_end + kNewBtnWidth) {
            *plus_out = true;
            return;
        }
        if (rel_x >= 0 && rel_x < tabs_end && tab_w > 0) {
            const size_t idx = std::min(n - 1, static_cast<size_t>(rel_x / tab_w));
            *tab_out = static_cast<int>(idx);
            const float local_x = rel_x - static_cast<float>(idx) * tab_w;
            *close_out = local_x >= tab_w - kCloseWidth;
        }
    }

    const TabModel* model_ = nullptr;
    State<int>* revision_ = nullptr;
    std::string home_path_;
    std::function<void(size_t)> on_activate_;
    std::function<void(size_t)> on_close_;
    std::function<void()> on_new_;
    int hover_tab_ = -1;
    bool hover_close_ = false;
    bool hover_new_ = false;
};

inline Desc TabStrip(const TabModel* model, State<int>* revision, std::string home_path,
                     std::function<void(size_t)> on_activate,
                     std::function<void(size_t)> on_close,
                     std::function<void()> on_new) {
    return std::make_shared<TabStripNode>(model, revision, std::move(home_path),
                                          std::move(on_activate), std::move(on_close),
                                          std::move(on_new));
}

}  // namespace atlas
