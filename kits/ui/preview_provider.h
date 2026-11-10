#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace aurora::ui::preview {

// Atlas must not decode files selected by the user in its own process. A concrete provider is an
// adapter to an isolated preview service: it arranges read-only access to the requested file and
// returns only bounded display data. Text previews may still be produced locally by Atlas.
enum class Kind { Image, Pdf, Other };
enum class Status { Ready, Unsupported, Failed };

struct Request {
    uint64_t generation = 0;
    std::string path;
    std::string mime;
    Kind kind = Kind::Other;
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
    std::vector<uint8_t> rgba;
    std::string text;
};

class Provider {
public:
    using Completion = std::function<void(uint64_t, Reply)>;
    virtual ~Provider() = default;

    // Must return promptly. The request identifies one selected file and grants the decoder
    // read-only access. completion is called at most once and carries the same generation back.
    virtual void RequestPreview(const Request& request, Completion completion) = 0;
    virtual void Cancel(uint64_t generation) = 0;
};

// Used when no isolated decoder service is installed. This provider makes the
// limitation an explicit result in the UI instead of silently attempting to
// decode an untrusted image or PDF in the Atlas process.
class UnavailableProvider final : public Provider {
public:
    explicit UnavailableProvider(std::string reason =
        "isolated image and PDF preview service is unavailable")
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
// All methods and completions are expected on the UI thread; a provider worker must marshal its
// completion through the window's deferred queue before calling it.
class Selection {
public:
    using Completion = Provider::Completion;

    explicit Selection(Provider& provider) : provider_(provider), gate_(std::make_shared<Gate>()) {}
    ~Selection() { Cancel(); gate_.reset(); }
    Selection(const Selection&) = delete;
    Selection& operator=(const Selection&) = delete;

    uint64_t Request(std::string path, std::string mime, Kind kind, Completion completion) {
        Cancel();
        const uint64_t generation = ++gate_->generation;
        gate_->active = generation;
        std::weak_ptr<Gate> weak_gate = gate_;
        provider_.RequestPreview(aurora::ui::preview::Request{
                                     generation, std::move(path), std::move(mime), kind},
            [weak_gate, generation, completion = std::move(completion)](uint64_t returned, Reply reply) mutable {
                const auto gate = weak_gate.lock();
                if (!gate || gate->active != generation || returned != generation) return;
                gate->active = 0;
                completion(generation, std::move(reply));
            });
        return generation;
    }

    void Cancel() {
        if (gate_->active != 0) provider_.Cancel(gate_->active);
        gate_->active = 0;
        ++gate_->generation;
    }

    uint64_t active_generation() const { return gate_->active; }

private:
    struct Gate { uint64_t generation = 0; uint64_t active = 0; };
    Provider& provider_;
    std::shared_ptr<Gate> gate_;
};

} // namespace aurora::ui::preview
