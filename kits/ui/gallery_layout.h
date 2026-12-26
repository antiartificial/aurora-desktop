#pragma once

#include <algorithm>
#include <cmath>
#include <vector>

namespace aurora::ui::gallery {

struct Tile {
    int index = -1;
    int column = 0;
    float x = 0, y = 0, w = 0, h = 0;
};

struct Layout {
    std::vector<Tile> tiles;
    // Indices per column, ordered by y. Pointer hit-testing and drawing can visit visible tiles
    // without scanning every item in a large directory.
    std::vector<std::vector<int>> columns_by_y;
    float height = 0;
    float gap = 0;
    int columns = 0;
};

// A deterministic shortest-column masonry layout. `aspects` are stable visual card proportions
// supplied by row kind (not decoded image dimensions); using metadata that can arrive later would
// move every card below it while a directory scan is still settling.
inline Layout Compute(float width, const std::vector<float>& aspects,
                     float min_tile_width = 168.0f, float gap = 12.0f) {
    Layout out;
    if (!std::isfinite(width) || width <= 0 || aspects.empty()) return out;
    if (!std::isfinite(min_tile_width) || min_tile_width < 1.0f) min_tile_width = 168.0f;
    if (!std::isfinite(gap) || gap < 0.0f) gap = 12.0f;
    const double proposed = std::floor((static_cast<double>(width) + gap) /
                                       (static_cast<double>(min_tile_width) + gap));
    out.columns = proposed >= static_cast<double>(aspects.size())
                      ? static_cast<int>(aspects.size())
                      : std::max(1, static_cast<int>(proposed));
    // Keep the configured gutters at normal widths. When the window shrinks below the
    // gutters plus one minimum-width tile per column, drop the gutters before allowing
    // the first/last card to escape the viewport. This makes continuous window resizing
    // safe down to a one-pixel content width.
    if (static_cast<double>(width) <
        static_cast<double>(min_tile_width) * out.columns +
            static_cast<double>(gap) * (out.columns + 1))
        gap = 0.0f;
    out.gap = gap;
    const float tile_width = (width - gap * (out.columns + 1)) / out.columns;
    std::vector<float> bottoms(static_cast<size_t>(out.columns), gap);
    out.columns_by_y.resize(static_cast<size_t>(out.columns));
    out.tiles.reserve(aspects.size());
    for (size_t i = 0; i < aspects.size(); ++i) {
        const int col = static_cast<int>(std::min_element(bottoms.begin(), bottoms.end()) - bottoms.begin());
        float aspect = aspects[i];
        if (!std::isfinite(aspect) || aspect <= 0) aspect = 1.0f;
        aspect = std::clamp(aspect, 0.65f, 1.65f);
        // Image well plus a two-line label/footer band. Ratios only come from stable file kind,
        // so lstat/thumbnail completion cannot cause a reflow.
        const float h = std::clamp(tile_width / aspect + 64.0f, 156.0f, 356.0f);
        const float x = gap + col * (tile_width + gap);
        const float y = bottoms[static_cast<size_t>(col)];
        out.tiles.push_back(Tile{static_cast<int>(i), col, x, y, tile_width, h});
        out.columns_by_y[static_cast<size_t>(col)].push_back(static_cast<int>(i));
        bottoms[static_cast<size_t>(col)] = y + h + gap;
    }
    out.height = *std::max_element(bottoms.begin(), bottoms.end());
    return out;
}

// Return the column under a viewport-local x coordinate. A point in a gutter or outside the
// content is not a card hit. Using Layout::gap keeps pointer targeting aligned with responsive
// layouts that collapse gutters in narrow windows.
inline int ColumnAt(const Layout& layout, float x) {
    if (layout.columns <= 0 || layout.tiles.empty() || !std::isfinite(x)) return -1;
    const float tile_width = layout.tiles.front().w;
    const float stride = tile_width + layout.gap;
    if (tile_width <= 0.0f || stride <= 0.0f) return -1;
    const float rel = x - layout.tiles.front().x;
    if (rel < 0.0f) return -1;
    const int column = static_cast<int>(std::floor(rel / stride));
    if (column < 0 || column >= layout.columns) return -1;
    const float left = layout.tiles.front().x + column * stride;
    return x >= left && x < left + tile_width ? column : -1;
}

} // namespace aurora::ui::gallery
