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
    float height = 0;
    int columns = 0;
};

// A deterministic shortest-column masonry layout. `aspects` are stable visual card proportions
// supplied by row kind (not decoded image dimensions); using metadata that can arrive later would
// move every card below it while a directory scan is still settling.
inline Layout Compute(float width, const std::vector<float>& aspects,
                     float min_tile_width = 168.0f, float gap = 12.0f) {
    Layout out;
    if (width <= 0 || aspects.empty()) return out;
    min_tile_width = std::max(1.0f, min_tile_width);
    gap = std::max(0.0f, gap);
    out.columns = std::max(1, static_cast<int>(std::floor((width + gap) / (min_tile_width + gap))));
    out.columns = std::min(out.columns, static_cast<int>(aspects.size()));
    const float tile_width = std::max(1.0f, (width - gap * (out.columns + 1)) / out.columns);
    std::vector<float> bottoms(static_cast<size_t>(out.columns), gap);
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
        bottoms[static_cast<size_t>(col)] = y + h + gap;
    }
    out.height = *std::max_element(bottoms.begin(), bottoms.end());
    return out;
}

} // namespace aurora::ui::gallery
