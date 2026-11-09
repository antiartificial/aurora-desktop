/*
 * text_util.h -- the toolkit's one implementation of eliding and prefix-fitting.
 *
 * Internal to kits/ui: not installed and not part of the public ui.h surface. The list, the info
 * bar, the status line and the content dialog all truncate text, and before this header each had
 * its own copy. The copies disagreed about the ellipsis character and, worse, some could cut a
 * UTF-8 sequence in half. One implementation is the only way those stay the same sentence.
 */
#ifndef AURORA_UI_TEXT_UTIL_H
#define AURORA_UI_TEXT_UTIL_H

#include "au_draw.h"

#include <cstddef>
#include <string>

namespace aurora {
namespace ui {

// A UTF-8 code point boundary at or before `i`, so a cut never lands inside a character. `i` may
// be `s.size()` -- the end is a boundary and is returned unchanged.
inline size_t utf8_back(const std::string& s, size_t i) {
    while (i > 0 && i < s.size() && ((unsigned char)s[i] & 0xC0) == 0x80) i--;
    return i;
}

// By BINARY SEARCH over the kept length, not by shrinking one character at a time. The first
// version did the latter and cost up to twenty au_text_width calls per cell; at a hundred tiles
// that is two thousand shaping calls a frame, and it measured p50 8.665 ms with four of five
// frames over the 8 ms budget. Binary search is at most seven, and the result is identical.
//
// Middle for a name, end for anything else. The middle is not a preference: truncating the tail
// of a file name hides the extension, which is the part that says what the thing is.
inline std::string elide_middle(au_font f, float size, const std::string& t, float maxw) {
    if (maxw <= 0) return std::string();
    if (au_text_width(f, size, t.c_str(), -1) <= maxw) return t;
    const char* ell = "\xe2\x80\xa6";
    if (t.size() <= 4) return ell;
    size_t lo = 0, hi = t.size();
    std::string best = ell;
    while (lo <= hi) {
        const size_t keep = (lo + hi) / 2;
        const size_t half = utf8_back(t, keep / 2);
        const size_t tail = utf8_back(t, t.size() - (keep - keep / 2));
        const std::string cand = t.substr(0, half) + ell + t.substr(tail);
        if (au_text_width(f, size, cand.c_str(), -1) <= maxw) {
            best = cand;
            lo = keep + 1;
        } else {
            if (keep == 0) break;
            hi = keep - 1;
        }
    }
    return best;
}

inline std::string elide_end(au_font f, float size, const std::string& t, float maxw) {
    if (maxw <= 0) return std::string();
    if (au_text_width(f, size, t.c_str(), -1) <= maxw) return t;
    const char* ell = "\xe2\x80\xa6";
    size_t lo = 0, hi = t.size();
    std::string best = ell;
    while (lo <= hi) {
        const size_t keep = utf8_back(t, (lo + hi) / 2);
        const std::string cand = t.substr(0, keep) + ell;
        if (au_text_width(f, size, cand.c_str(), -1) <= maxw) {
            best = cand;
            lo = (lo + hi) / 2 + 1;
        } else {
            if ((lo + hi) / 2 == 0) break;
            hi = (lo + hi) / 2 - 1;
        }
    }
    return best;
}

// How many bytes from `start` fit in `width` when a single word is too wide for its line. This is
// a hard break, not an elision: no ellipsis is inserted, because the remainder continues on the
// next line. Binary search over the kept length -- measuring every prefix would be one shaping
// call per character of every long word -- and the answer is always on a UTF-8 boundary, so the
// next line starts at a character and never in the middle of one.
inline size_t prefix_that_fits(au_font f, float size, const std::string& s, size_t start,
                               float width) {
    const size_t avail = s.size() - start;
    size_t lo = 1, hi = avail, best = 1;
    while (lo <= hi) {
        const size_t mid = (lo + hi) / 2;
        const std::string cand = s.substr(start, mid);
        if (au_text_width(f, size, cand.c_str(), -1) <= width) {
            best = mid;
            lo = mid + 1;
        } else {
            if (mid == 1) break;
            hi = mid - 1;
        }
    }
    // Back off to a boundary. If the first character itself is multi-byte, back off to `start`
    // would return zero and the caller would stop making progress, so take the whole character:
    // it is wider than the line but splitting it would leave a replacement glyph behind.
    const size_t keep = utf8_back(s, start + best);
    if (keep > start) return keep - start;
    size_t next = start + 1;
    while (next < s.size() && ((unsigned char)s[next] & 0xC0) == 0x80) next++;
    return next - start;
}

}  // namespace ui
}  // namespace aurora

#endif  // AURORA_UI_TEXT_UTIL_H
