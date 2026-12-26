#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace aurora::ui::preview {

// A provider can serve several windows, but cancellation is keyed by generation
// alone. Use process-wide tokens so one selection cannot cancel another's job.
namespace detail {
inline uint64_t next_generation() {
    static std::atomic<uint64_t> next{1};
    uint64_t value = next.fetch_add(1, std::memory_order_relaxed);
    if (value == 0) value = next.fetch_add(1, std::memory_order_relaxed);
    return value;
}
}  // namespace detail

// Atlas must not decode files selected by the user in its own process. A concrete provider is an
// adapter to an isolated preview service: it arranges read-only access to the requested file and
// returns only bounded display data. Text previews may still be produced locally by Atlas.
enum class Kind { Image, Icon, Pdf, Video, Other };
enum class Status { Ready, Unsupported, Failed };

struct Request {
    uint64_t generation = 0;
    std::string path;
    std::string mime;
    Kind kind = Kind::Other;
    // Icons are decoded to a square bounded by this edge. Image previews use the provider's
    // configured thumbnail edge; callers cannot request an unbounded decode.
    int target_px = 256;
    // Video only: negative asks the provider for its default representative frame (midpoint).
    double at_seconds = -1.0;
    // A drop path is a guest path, and must use the controller's exact-drop preview route.
    bool delegated_drop = false;
};

struct Reply {
    Status status = Status::Failed;
    std::string title;
    std::string message;
    // A successful image is tightly packed RGBA8, row-major. Providers must clamp output to
    // their configured thumbnail dimensions before returning it. PDF replies may return text or
    // an image of the first page, according to the provider's capabilities.
    int width = 0;
    int height = 0;
    // Video replies include clip duration and the selected frame timestamp; zero for other kinds.
    double duration_seconds = 0.0;
    double frame_seconds = 0.0;
    std::vector<uint8_t> rgba;
    std::string text;
};

class Provider {
public:
    using Completion = std::function<void(uint64_t, Reply)>;
    virtual ~Provider() = default;

    // Must return promptly. The request identifies one selected file and grants the decoder
    // read-only access. completion is called at most once, may run on a worker thread, and carries
    // the same generation back. UI consumers must marshal it before touching window state.
    virtual void RequestPreview(const Request& request, Completion completion) = 0;
    virtual void Cancel(uint64_t generation) = 0;
};

// Used when no isolated decoder service is installed. This provider makes the
// limitation an explicit result in the UI instead of silently attempting to
// decode untrusted media in the Atlas process.
class UnavailableProvider final : public Provider {
public:
    explicit UnavailableProvider(std::string reason =
        "isolated media preview service is unavailable")
        : reason_(std::move(reason)) {}

    void RequestPreview(const Request& request, Completion completion) override {
        if (!completion) return;
        Reply reply;
        reply.status = Status::Unsupported;
        reply.title = request.path;
        reply.message = reason_;
        completion(request.generation, std::move(reply));
    }

    void Cancel(uint64_t) override {}

private:
    std::string reason_;
};

// A single-selection coordinator. It cancels the prior request on selection changes and filters
// late completions, so a slow image/PDF cannot replace the preview for the item currently selected.
// Provider completions may arrive on worker threads. Supply a dispatch function (normally
// Window::Defer) when the final completion must run on the UI thread. The generation gate is
// synchronized, so cancellation also suppresses work that has been dispatched but not run yet.
class Selection {
public:
    using Completion = Provider::Completion;
    using Dispatch = std::function<void(std::function<void()>)>;

    explicit Selection(Provider& provider, Dispatch dispatch = {})
        : provider_(provider), dispatch_(std::move(dispatch)), gate_(std::make_shared<Gate>()) {}
    ~Selection() { Cancel(); gate_.reset(); }
    Selection(const Selection&) = delete;
    Selection& operator=(const Selection&) = delete;

    // Full request overload for features such as timestamped video frames and controller-routed
    // drop previews. The coordinator owns the generation so callers cannot accidentally reuse one.
    uint64_t Request(aurora::ui::preview::Request request, Completion completion) {
        uint64_t previous = 0;
        uint64_t generation = 0;
        {
            std::lock_guard<std::mutex> lock(gate_->mu);
            previous = gate_->active;
            generation = detail::next_generation();
            gate_->active = generation;
        }
        if (previous != 0) provider_.Cancel(previous);
        request.generation = generation;
        std::weak_ptr<Gate> weak_gate = gate_;
        Dispatch dispatch = dispatch_;
        provider_.RequestPreview(request,
            [weak_gate, generation, dispatch = std::move(dispatch),
             completion = std::move(completion)](uint64_t returned, Reply reply) mutable {
                auto deliver = [weak_gate, generation, returned, reply = std::move(reply),
                                completion = std::move(completion)]() mutable {
                    const auto gate = weak_gate.lock();
                    if (!gate || returned != generation) return;
                    {
                        std::lock_guard<std::mutex> lock(gate->mu);
                        if (gate->active != generation) return;
                        gate->active = 0;
                    }
                    if (completion) completion(generation, std::move(reply));
                };
                if (dispatch) dispatch(std::move(deliver));
                else deliver();
            });
        return generation;
    }

    // Convenience path for the common image, icon, and PDF case.
    uint64_t Request(std::string path, std::string mime, Kind kind, Completion completion,
                     int target_px = 256) {
        aurora::ui::preview::Request request;
        request.path = std::move(path);
        request.mime = std::move(mime);
        request.kind = kind;
        request.target_px = target_px;
        return Request(std::move(request), std::move(completion));
    }

    void Cancel() {
        uint64_t active = 0;
        {
            std::lock_guard<std::mutex> lock(gate_->mu);
            active = gate_->active;
            gate_->active = 0;
        }
        if (active != 0) provider_.Cancel(active);
    }

    uint64_t active_generation() const {
        std::lock_guard<std::mutex> lock(gate_->mu);
        return gate_->active;
    }

private:
    struct Gate {
        std::mutex mu;
        uint64_t active = 0;
    };
    Provider& provider_;
    Dispatch dispatch_;
    std::shared_ptr<Gate> gate_;
};

} // namespace aurora::ui::preview
