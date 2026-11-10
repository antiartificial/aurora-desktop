#include "../preview_provider.h"

#include <cstdio>
#include <map>
#include <utility>

using namespace aurora::ui::preview;

namespace {
int failures = 0;
#define CHECK(expr, msg) do { if (!(expr)) { std::fprintf(stderr, "FAIL: %s\n", msg); ++failures; } } while (0)

struct FakeProvider final : Provider {
    Request last;
    std::map<uint64_t, Completion> completions;
    uint64_t cancelled = 0;

    void RequestPreview(const Request& request, Completion done) override {
        last = request;
        completions[request.generation] = std::move(done);
    }
    void Cancel(uint64_t generation) override { cancelled = generation; }
    void Complete(uint64_t generation, Reply reply) {
        auto it = completions.find(generation);
        if (it == completions.end()) return;
        auto done = std::move(it->second);
        completions.erase(it);
        if (done) done(generation, std::move(reply));
    }
};
}

int main() {
    UnavailableProvider unavailable;
    bool explicitly_unsupported = false;
    unavailable.RequestPreview({42, "/home/photo.png", "image/png", Kind::Image},
        [&](uint64_t generation, Reply reply) {
            explicitly_unsupported = generation == 42 && reply.status == Status::Unsupported &&
                reply.title == "/home/photo.png" && !reply.message.empty() &&
                reply.width == 0 && reply.height == 0 && reply.rgba.empty();
        });
    CHECK(explicitly_unsupported,
          "missing isolated service reports Unsupported without pixel data");

    FakeProvider provider;
    Selection selection(provider);
    int received = 0;
    Reply latest;
    const uint64_t first = selection.Request("/home/a.png", "image/png", Kind::Image,
        [&](uint64_t, Reply r) { ++received; latest = std::move(r); });
    CHECK(provider.last.path == "/home/a.png" && provider.last.mime == "image/png" &&
          provider.last.kind == Kind::Image, "image request carries selected file and media type");

    const uint64_t second = selection.Request("/home/b.pdf", "application/pdf", Kind::Pdf,
        [&](uint64_t, Reply r) { ++received; latest = std::move(r); });
    CHECK(provider.cancelled == first, "selection change cancels outstanding decoder request");
    CHECK(provider.last.generation == second && provider.last.kind == Kind::Pdf,
          "PDF request has a distinct generation and type");

    Reply old;
    old.status = Status::Ready;
    old.title = "stale image";
    provider.Complete(first, std::move(old));
    CHECK(received == 0, "late completion for prior selection is discarded");

    Reply pdf;
    pdf.status = Status::Ready;
    pdf.title = "b.pdf";
    pdf.width = 1;
    pdf.height = 1;
    pdf.rgba = {10, 20, 30, 255};
    provider.Complete(second, std::move(pdf));
    CHECK(received == 1 && latest.title == "b.pdf" && latest.rgba.size() == 4,
          "current completion reaches the UI with bounded display data");
    CHECK(selection.active_generation() == 0, "completed request is no longer active");

    const uint64_t third = selection.Request("/home/c.webp", "image/webp", Kind::Image,
        [&](uint64_t, Reply) { ++received; });
    selection.Cancel();
    Reply cancelled;
    cancelled.status = Status::Ready;
    provider.Complete(third, std::move(cancelled));
    CHECK(provider.cancelled == third && received == 1,
          "closing preview cancels and suppresses its pending completion");

    FakeProvider orphan_provider;
    uint64_t orphan_generation = 0;
    {
        Selection temporary(orphan_provider);
        orphan_generation = temporary.Request("/home/d.pdf", "application/pdf", Kind::Pdf,
            [&](uint64_t, Reply) { ++received; });
    }
    Reply orphan;
    orphan.status = Status::Ready;
    orphan_provider.Complete(orphan_generation, std::move(orphan));
    CHECK(received == 1, "completion after selection coordinator destruction is harmless");

    if (failures) return 1;
    std::puts("preview provider contract: ok");
    return 0;
}
