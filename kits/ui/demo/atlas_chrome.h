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
#include "../commands.h"
#include "../shelf.h"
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

// Compact horizontal staging shelf bar (docs/aurora-ui.md §8). Measures to 0 px tall when empty
// so default layouts and golden frames remain bit-identical; when non-empty displays staged count,
// provenance summary badge, item chips with remove buttons, and a Clear button.
class ShelfBarNode : public Node {
public:
    static constexpr float kHeight = 32.0f;
    static constexpr float kChipHeight = 22.0f;
    static constexpr float kChipMaxWidth = 148.0f;
    static constexpr float kChipCloseWidth = 16.0f;
    static constexpr float kClearWidth = 52.0f;

    ShelfBarNode(const ShelfModel* model, State<int>* revision,
                 std::function<void(const std::string&)> on_remove,
                 std::function<void()> on_clear)
        : model_(model),
          revision_(revision),
          on_remove_(std::move(on_remove)),
          on_clear_(std::move(on_clear)) {
        if (revision_) revision_->attach(this);
    }

    const char* Role() const override { return "region"; }

    Size Measure(const Env&, Constraints c) override {
        const float w = c.max_w >= 0 ? c.max_w : 400.0f;
        if (!model_ || model_->Empty()) return Size{w, 0.0f};
        return Size{w, kHeight};
    }

    void Draw(au_surface* s, const Env& e) override {
        chips_.clear();
        clear_box_ = Rect{};
        if (!model_ || model_->Empty() || frame.w <= 0 || frame.h <= 0) return;

        au_fill_rect(s, frame.box(), e.surface);
        au_stroke_line(s, frame.x, frame.y, frame.x + frame.w - 1.0f, frame.y, e.hairline, 1.0f);

        const float cap = e.size * 0.85f;
        const float cy = frame.y + (frame.h - kChipHeight) * 0.5f;
        const float base = cy + kChipHeight * 0.72f;
        float x = frame.x + 8.0f;

        // Reserve space for the trailing Clear button.
        clear_box_ = Rect{std::max(x, frame.x + frame.w - kClearWidth - 8.0f), cy,
                          std::min(kClearWidth, std::max(0.0f, frame.w - 16.0f)), kChipHeight};
        const float right_limit = clear_box_.x - 8.0f;

        // Staged count badge.
        const std::string count_label = "Shelf (" + std::to_string(model_->Count()) + ")";
        const float count_w = au_text_width(e.bold, cap, count_label.c_str(), -1) + 14.0f;
        if (x + count_w <= right_limit) {
            au_fill_round_rect(s, Rect{x, cy, count_w, kChipHeight}.box(), 4.0f, 4.0f, e.accent);
            au_text_draw(s, e.bold, cap, count_label.c_str(), -1, x + 7.0f, base, e.accent_ink);
            x += count_w + 6.0f;
        }

        // Optional provenance summary badge when at least one item has known provenance.
        const std::vector<ProvenanceGroup> groups = model_->GroupedByProvenance();
        std::string prov_badge;
        size_t attributed = 0;
        const ProvenanceGroup* first_attr = nullptr;
        for (const ProvenanceGroup& g : groups) {
            if (!g.app.empty() || !g.verb.empty()) {
                if (!first_attr) first_attr = &g;
                ++attributed;
            }
        }
        if (attributed == 1 && first_attr) {
            prov_badge = visible_text_controls(first_attr->label);
        } else if (attributed > 1) {
            prov_badge = std::to_string(attributed) + " provenance sources";
        }
        if (!prov_badge.empty() && x + 48.0f < right_limit) {
            const float max_pw = std::min(220.0f, (right_limit - x) * 0.45f);
            const std::string shown = elide_end(e.font, cap, prov_badge, std::max(0.0f, max_pw - 12.0f));
            const float pw = au_text_width(e.font, cap, shown.c_str(), -1) + 12.0f;
            if (x + pw <= right_limit) {
                au_fill_round_rect(s, Rect{x, cy, pw, kChipHeight}.box(), 4.0f, 4.0f, e.surface_hi);
                au_stroke_round_rect(s, Rect{x, cy, pw, kChipHeight}.box(), 4.0f, 4.0f, e.hairline, 1.0f);
                au_text_draw(s, e.font, cap, shown.c_str(), -1, x + 6.0f, base, e.dim);
                x += pw + 6.0f;
            }
        }

        // Item chips with per-item remove ("×") affordance.
        const auto& items = model_->Items();
        size_t drawn = 0;
        for (size_t i = 0; i < items.size(); ++i) {
            const float remaining = right_limit - x;
            const bool more_after = (i + 1) < items.size();
            const float reserve_more = more_after ? 54.0f : 0.0f;
            if (remaining < 46.0f + reserve_more) break;

            const std::string raw_name =
                items[i].item.name.empty() ? items[i].item.path : items[i].item.name;
            const std::string clean = visible_text_controls(raw_name);
            const float text_max = std::min(kChipMaxWidth, remaining - reserve_more) -
                                   kChipCloseWidth - 10.0f;
            const std::string label = elide_middle(e.font, cap, clean, std::max(0.0f, text_max));
            const float label_w = au_text_width(e.font, cap, label.c_str(), -1);
            const float chip_w = std::min(kChipMaxWidth, label_w + kChipCloseWidth + 12.0f);
            if (x + chip_w > right_limit - reserve_more) break;

            const Rect box{x, cy, chip_w, kChipHeight};
            const Rect close_rect{x + chip_w - kChipCloseWidth, cy, kChipCloseWidth, kChipHeight};
            const bool hov = static_cast<int>(i) == hover_chip_;

            au_fill_round_rect(s, box.box(), 4.0f, 4.0f, hov ? e.hover : e.content);
            au_stroke_round_rect(s, box.box(), 4.0f, 4.0f, e.hairline, 1.0f);
            au_text_draw(s, e.font, cap, label.c_str(), -1, x + 6.0f, base, e.fg);
            au_text_draw(s, e.font, cap, "\xc3\x97", -1, close_rect.x + 3.0f, base,
                         (hov && hover_close_) ? e.destructive : e.dim);

            chips_.push_back(ChipHit{items[i].item.path, box, close_rect});
            x += chip_w + 5.0f;
            ++drawn;
        }

        if (drawn < items.size() && x + 24.0f <= right_limit) {
            const std::string more = "+" + std::to_string(items.size() - drawn) + " more";
            au_text_draw(s, e.font, cap, more.c_str(), -1, x + 2.0f, base, e.dim);
        }

        // Trailing Clear button.
        if (clear_box_.w >= 24.0f) {
            au_fill_round_rect(s, clear_box_.box(), 4.0f, 4.0f,
                               hover_clear_ ? e.hover : e.surface_hi);
            au_stroke_round_rect(s, clear_box_.box(), 4.0f, 4.0f, e.hairline, 1.0f);
            const float cw = au_text_width(e.font, cap, "Clear", -1);
            au_text_draw(s, e.font, cap, "Clear", -1,
                         clear_box_.x + std::max(2.0f, (clear_box_.w - cw) * 0.5f), base,
                         hover_clear_ ? e.destructive : e.fg);
        }
    }

    Node* HitTest(float x, float y) override {
        if (!model_ || model_->Empty() || frame.h <= 0 || !frame.has(x, y)) return nullptr;
        return this;
    }

    bool OnHoverAt(float x, float y) override {
        if (!model_ || model_->Empty() || !frame.has(x, y)) {
            const bool changed = hover_chip_ != -1 || hover_close_ || hover_clear_;
            hover_chip_ = -1;
            hover_close_ = false;
            hover_clear_ = false;
            return changed;
        }
        int next_chip = -1;
        bool next_close = false;
        const bool next_clear = clear_box_.has(x, y);
        if (!next_clear) {
            for (size_t i = 0; i < chips_.size(); ++i) {
                if (chips_[i].box.has(x, y)) {
                    next_chip = static_cast<int>(i);
                    next_close = chips_[i].close_box.has(x, y);
                    break;
                }
            }
        }
        const bool changed = next_chip != hover_chip_ || next_close != hover_close_ ||
                             next_clear != hover_clear_;
        hover_chip_ = next_chip;
        hover_close_ = next_close;
        hover_clear_ = next_clear;
        return changed;
    }

    void OnPressAt(float x, float y, int) override {
        if (!model_ || model_->Empty() || !frame.has(x, y)) return;
        if (clear_box_.has(x, y)) {
            if (on_clear_) on_clear_();
            return;
        }
        for (const ChipHit& chip : chips_) {
            if (chip.close_box.has(x, y)) {
                if (on_remove_) on_remove_(chip.path);
                return;
            }
        }
    }

private:
    struct ChipHit {
        std::string path;
        Rect box;
        Rect close_box;
    };

    const ShelfModel* model_ = nullptr;
    State<int>* revision_ = nullptr;
    std::function<void(const std::string&)> on_remove_;
    std::function<void()> on_clear_;
    std::vector<ChipHit> chips_;
    Rect clear_box_;
    int hover_chip_ = -1;
    bool hover_close_ = false;
    bool hover_clear_ = false;
};

inline Desc ShelfBar(const ShelfModel* model, State<int>* revision,
                     std::function<void(const std::string&)> on_remove,
                     std::function<void()> on_clear) {
    return std::make_shared<ShelfBarNode>(model, revision, std::move(on_remove),
                                          std::move(on_clear));
}

// Floating keyboard Command Palette overlay (docs/aurora-ui.md §7).
// When closed (`open == false`), this node is a transparent pass-through to `base` in Measure,
// Place, Draw, HitTest, and Children so existing layouts and goldens remain bit-identical.
class CommandPaletteOverlayNode : public Node {
public:
    static constexpr float kHeaderHeight = 42.0f;
    static constexpr float kRowHeight = 30.0f;
    static constexpr float kFooterHeight = 24.0f;
    static constexpr int kMaxVisibleRows = 10;

    CommandPaletteOverlayNode(
        Desc base, State<bool>* open,
        std::function<std::vector<PaletteItem>(const std::string&)> search,
        std::function<void()> on_close,
        std::function<void(const PaletteItem&)> on_refused = nullptr)
        : base_(std::move(base)),
          open_(open),
          search_(std::move(search)),
          on_close_(std::move(on_close)),
          on_refused_(std::move(on_refused)) {
        if (open_) open_->attach(this);
    }

    const char* Role() const override {
        return is_open() ? "dialog" : (base_ ? base_->Role() : "control");
    }

    void Open() {
        query_.clear();
        selected_ = 0;
        scroll_ = 0;
        hover_ = -1;
        Refresh();
        if (open_) open_->set(true);
    }

    void Close() {
        if (open_) open_->set(false);
        if (on_close_) on_close_();
    }

    void Refresh() {
        items_ = search_ ? search_(query_) : std::vector<PaletteItem>{};
        if (items_.empty()) {
            selected_ = -1;
            scroll_ = 0;
        } else {
            selected_ = std::clamp(selected_, 0, static_cast<int>(items_.size()) - 1);
            ensure_visible();
        }
        hover_ = -1;
    }

    bool HandleKey(const au_key& k) {
        if (!is_open() || !k.pressed) return false;
        const bool ctrl = (k.mods & AU_MOD_CTRL) != 0;
        const bool alt = (k.mods & AU_MOD_ALT) != 0;
        const uint32_t folded = (k.raw_char >= 'A' && k.raw_char <= 'Z')
                                    ? (k.raw_char | 0x20u)
                                    : k.raw_char;
        if (k.evdev == 1 || (ctrl && (folded == 'k' || folded == 'p'))) {
            Close();
            return true;
        }
        if (k.evdev == 103 || k.raw_char == 0x1e) {  // Up
            if (!items_.empty()) {
                selected_ = selected_ <= 0 ? static_cast<int>(items_.size()) - 1 : selected_ - 1;
                ensure_visible();
            }
            return true;
        }
        if (k.evdev == 108 || k.raw_char == 0x1f) {  // Down
            if (!items_.empty()) {
                selected_ = (selected_ + 1) % static_cast<int>(items_.size());
                ensure_visible();
            }
            return true;
        }
        if (k.evdev == 28 || k.raw_char == '\r' || k.raw_char == '\n') {  // Enter
            activate(selected_);
            return true;
        }
        if (k.evdev == 14 || k.raw_char == 0x08) {  // Backspace
            if (!query_.empty()) {
                while (!query_.empty() &&
                       (static_cast<unsigned char>(query_.back()) & 0xc0u) == 0x80u) {
                    query_.pop_back();
                }
                if (!query_.empty()) query_.pop_back();
                selected_ = 0;
                scroll_ = 0;
                Refresh();
            }
            return true;
        }
        if (!ctrl && !alt && k.utf8[0] != '\0' && static_cast<unsigned char>(k.utf8[0]) >= 0x20u) {
            query_.append(k.utf8);
            selected_ = 0;
            scroll_ = 0;
            Refresh();
            return true;
        }
        return true;
    }

    Size Measure(const Env& e, Constraints c) override {
        return base_ ? base_->Measure(e, c) : Size{};
    }

    void Place(Rect r) override {
        frame = r;
        if (base_) {
            base_->parent = this;
            base_->Place(r);
        }
    }

    void Draw(au_surface* s, const Env& e) override {
        if (base_) base_->Draw(s, e);
        if (!is_open() || frame.w <= 0 || frame.h <= 0) return;

        // Subtle backdrop scrim over the window.
        au_fill_rect(s, frame.box(), au_color{12, 14, 20, 140});

        const Rect panel = panel_rect();
        au_fill_round_rect(s, panel.box(), 8.0f, 8.0f, e.surface);
        au_stroke_round_rect(s, panel.box(), 8.0f, 8.0f, e.hairline, 1.0f);

        // Search input field.
        const Rect input{panel.x + 10.0f, panel.y + 8.0f, std::max(0.0f, panel.w - 20.0f),
                         kHeaderHeight - 14.0f};
        au_fill_round_rect(s, input.box(), 5.0f, 5.0f, e.field);
        au_stroke_round_rect(s, input.box(), 5.0f, 5.0f, e.focus_ring, 1.0f);

        const float input_base = input.y + input.h * 0.68f;
        const float text_x = input.x + 10.0f;
        const float text_room = std::max(0.0f, input.w - 20.0f);
        if (query_.empty()) {
            const std::string ph =
                elide_end(e.font, e.size, "Type a command, place, tab, or query\xe2\x80\xa6",
                          text_room);
            au_text_draw(s, e.font, e.size, ph.c_str(), -1, text_x, input_base, e.dim3);
        } else {
            const std::string shown = elide_middle(e.font, e.size, query_, text_room);
            const float adv =
                au_text_draw(s, e.font, e.size, shown.c_str(), -1, text_x, input_base, e.fg);
            au_stroke_line(s, text_x + adv + 1.0f, input.y + 5.0f, text_x + adv + 1.0f,
                           input.y + input.h - 5.0f, e.accent, 1.5f);
        }

        const float sep_y = panel.y + kHeaderHeight;
        au_stroke_line(s, panel.x + 1.0f, sep_y, panel.x + panel.w - 2.0f, sep_y, e.hairline, 1.0f);

        const int vis = visible_row_count(panel);
        const float cap = e.size * 0.85f;
        const au_font em = (e.italic.family || e.italic.style) ? e.italic : e.font;

        for (int i = 0; i < vis; ++i) {
            const int idx = scroll_ + i;
            if (idx < 0 || idx >= static_cast<int>(items_.size())) break;
            const PaletteItem& item = items_[static_cast<size_t>(idx)];
            const Rect row{panel.x + 6.0f, sep_y + 2.0f + static_cast<float>(i) * kRowHeight,
                           std::max(0.0f, panel.w - 12.0f), kRowHeight - 2.0f};
            const bool is_sel = idx == selected_;
            const bool is_hov = idx == hover_;

            if (is_sel) {
                au_fill_round_rect(s, row.box(), 4.0f, 4.0f,
                                   item.enabled ? e.accent : e.sel_unfocused);
            } else if (is_hov) {
                au_fill_round_rect(s, row.box(), 4.0f, 4.0f, e.hover);
            }

            const float base_y = row.y + row.h * 0.68f;
            const au_color primary_ink =
                !item.enabled ? e.dim3 : (is_sel ? e.accent_ink : e.fg);
            const au_color secondary_ink =
                !item.enabled ? e.dim3 : (is_sel ? e.accent_ink : e.dim);

            // Right-side hint: disabled reason when disabled, otherwise shortcut / destructive tag.
            std::string right_text;
            au_color right_ink = secondary_ink;
            au_font right_font = e.font;
            if (!item.enabled) {
                right_text = item.disabled_reason;
                right_font = em;
            } else if (!item.shortcut.empty()) {
                right_text = item.shortcut;
            } else if (item.effect == CommandEffect::Destructive) {
                right_text = "destructive";
                right_ink = is_sel ? e.accent_ink : e.destructive;
            }

            const float max_right = row.w * 0.45f;
            const std::string right_elided =
                right_text.empty() ? std::string() : elide_end(right_font, cap, right_text, max_right);
            const float right_w =
                right_elided.empty()
                    ? 0.0f
                    : au_text_width(right_font, cap, right_elided.c_str(), -1);

            float lx = row.x + 8.0f;
            const float left_limit =
                std::max(0.0f, row.w - 16.0f - (right_w > 0 ? right_w + 12.0f : 0.0f));
            if (!item.category.empty()) {
                const std::string cat = item.category + " \xc2\xb7 ";
                const float cw = au_text_width(e.font, cap, cat.c_str(), -1);
                if (cw < left_limit * 0.45f) {
                    au_text_draw(s, e.font, cap, cat.c_str(), -1, lx, base_y, secondary_ink);
                    lx += cw;
                }
            }
            const float title_room = std::max(0.0f, (row.x + 8.0f + left_limit) - lx);
            const std::string title_shown = elide_end(e.font, e.size, item.title, title_room);
            au_text_draw(s, e.font, e.size, title_shown.c_str(), -1, lx, base_y, primary_ink);

            if (!right_elided.empty()) {
                au_text_draw(s, right_font, cap, right_elided.c_str(), -1,
                             row.x + row.w - 8.0f - right_w, base_y, right_ink);
            }
        }

        const float foot_y = panel.y + panel.h - kFooterHeight;
        au_stroke_line(s, panel.x + 1.0f, foot_y, panel.x + panel.w - 2.0f, foot_y, e.hairline,
                       1.0f);
        const std::string hint =
            items_.empty()
                ? "No matching commands \xc2\xb7 Esc Close"
                : "\xe2\x86\x91\xe2\x86\x93 Navigate \xc2\xb7 Enter Run \xc2\xb7 Esc Close";
        au_text_draw(s, e.font, cap, hint.c_str(), -1, panel.x + 10.0f,
                     foot_y + kFooterHeight * 0.68f, e.dim);
    }

    Node* HitTest(float x, float y) override {
        if (!is_open()) return base_ ? base_->HitTest(x, y) : nullptr;
        return frame.has(x, y) ? this : nullptr;
    }

    bool OnHoverAt(float x, float y) override {
        if (!is_open()) return false;
        const int next = row_at(x, y);
        if (next == hover_) return false;
        hover_ = next;
        return true;
    }

    void OnPressAt(float x, float y, int) override {
        if (!is_open()) return;
        const Rect panel = panel_rect();
        if (!panel.has(x, y)) {
            Close();
            return;
        }
        const int idx = row_at(x, y);
        if (idx >= 0) {
            selected_ = idx;
            activate(idx);
        }
    }

    bool OnWheel(float dy) override {
        if (!is_open() || items_.empty()) return false;
        const int vis = visible_row_count(panel_rect());
        const int max_scroll = std::max(0, static_cast<int>(items_.size()) - vis);
        const int next = std::clamp(scroll_ + (dy > 0 ? 1 : -1), 0, max_scroll);
        if (next == scroll_) return true;
        scroll_ = next;
        return true;
    }

    void Children(std::vector<Node*>* out) override {
        if (base_) out->push_back(base_.get());
    }

    const std::vector<PaletteItem>& Items() const { return items_; }

private:
    bool is_open() const { return open_ && open_->get(); }

    int visible_row_count(const Rect& panel) const {
        const float body_h = std::max(0.0f, panel.h - kHeaderHeight - kFooterHeight - 4.0f);
        const int fit = std::max(0, static_cast<int>(body_h / kRowHeight));
        return std::min({fit, kMaxVisibleRows, static_cast<int>(items_.size())});
    }

    Rect panel_rect() const {
        const float w = std::min(560.0f, std::max(260.0f, frame.w - 48.0f));
        const int rows_wanted =
            std::max(1, std::min(kMaxVisibleRows, static_cast<int>(items_.size())));
        const float ideal_h =
            kHeaderHeight + 4.0f + static_cast<float>(rows_wanted) * kRowHeight + kFooterHeight;
        const float h = std::min(std::max(120.0f, frame.h - 48.0f), ideal_h);
        const float x = frame.x + (frame.w - w) * 0.5f;
        const float y = frame.y + std::min(56.0f, std::max(16.0f, (frame.h - h) * 0.2f));
        return Rect{x, y, w, h};
    }

    int row_at(float x, float y) const {
        const Rect panel = panel_rect();
        const float top = panel.y + kHeaderHeight + 2.0f;
        const int vis = visible_row_count(panel);
        if (x < panel.x + 6.0f || x >= panel.x + panel.w - 6.0f) return -1;
        if (y < top || y >= top + static_cast<float>(vis) * kRowHeight) return -1;
        const int idx = scroll_ + static_cast<int>((y - top) / kRowHeight);
        return (idx >= 0 && idx < static_cast<int>(items_.size())) ? idx : -1;
    }

    void ensure_visible() {
        if (selected_ < 0) {
            scroll_ = 0;
            return;
        }
        const int vis = std::max(1, visible_row_count(panel_rect()));
        if (selected_ < scroll_) scroll_ = selected_;
        else if (selected_ >= scroll_ + vis) scroll_ = selected_ - vis + 1;
        const int max_scroll = std::max(0, static_cast<int>(items_.size()) - vis);
        scroll_ = std::clamp(scroll_, 0, max_scroll);
    }

    void activate(int idx) {
        if (idx < 0 || idx >= static_cast<int>(items_.size())) return;
        const PaletteItem item = items_[static_cast<size_t>(idx)];
        if (!item.enabled) {
            if (on_refused_) on_refused_(item);
            return;
        }
        auto fn = item.invoke;
        Close();
        if (fn) fn();
    }

    Desc base_;
    State<bool>* open_ = nullptr;
    std::function<std::vector<PaletteItem>(const std::string&)> search_;
    std::function<void()> on_close_;
    std::function<void(const PaletteItem&)> on_refused_;
    std::string query_;
    std::vector<PaletteItem> items_;
    int selected_ = -1;
    int scroll_ = 0;
    int hover_ = -1;
};

inline std::shared_ptr<CommandPaletteOverlayNode> CommandPaletteOverlay(
    Desc base, State<bool>* open,
    std::function<std::vector<PaletteItem>(const std::string&)> search,
    std::function<void()> on_close,
    std::function<void(const PaletteItem&)> on_refused = nullptr) {
    return std::make_shared<CommandPaletteOverlayNode>(
        std::move(base), open, std::move(search), std::move(on_close), std::move(on_refused));
}

}  // namespace atlas
