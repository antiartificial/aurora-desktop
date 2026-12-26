#pragma once

#include "preview_provider.h"

#include <memory>
#include <string>

namespace aurora::ui::preview {

// Bus adapter for isolated ImageMagick and FFmpeg preview verbs. This is a separate optional
// library so aurora_ui_tk itself remains independent of the session bus.
class BusThumbnailProvider final : public Provider {
public:
    struct Shared;
    // An empty socket uses BusClient's AURORA_BUS_SOCK / XDG_RUNTIME_DIR defaults.
    explicit BusThumbnailProvider(std::string socket = {});
    ~BusThumbnailProvider() override;

    BusThumbnailProvider(const BusThumbnailProvider&) = delete;
    BusThumbnailProvider& operator=(const BusThumbnailProvider&) = delete;

    void RequestPreview(const Request& request, Completion completion) override;
    void Cancel(uint64_t generation) override;

private:
    std::shared_ptr<Shared> shared_;
};

// The old name remains source-compatible while Atlas moves from thumbnail-only to media requests.
using BusMediaProvider = BusThumbnailProvider;

}  // namespace aurora::ui::preview
