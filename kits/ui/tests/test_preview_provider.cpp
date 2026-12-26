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

    FakeProvider dispatched_provider;
    std::function<void()> pending_ui;
    int dispatched_received = 0;
    Selection dispatched(dispatched_provider, [&](std::function<void()> task) {
        pending_ui = std::move(task);
    });
    const uint64_t dispatched_generation = dispatched.Request("/home/dispatched.png", "image/png",
        Kind::Image, [&](uint64_t, Reply) { ++dispatched_received; });
    Reply dispatched_reply;
    dispatched_reply.status = Status::Ready;
    dispatched_provider.Complete(dispatched_generation, std::move(dispatched_reply));
    CHECK(dispatched_received == 0 && static_cast<bool>(pending_ui),
          "completion is queued through the supplied UI dispatcher");
    auto deliver_ui = std::move(pending_ui);
    deliver_ui();
    CHECK(dispatched_received == 1 && dispatched.active_generation() == 0,
          "dispatched completion updates the selection on the UI thread");

    const uint64_t cancelled_generation = dispatched.Request("/home/cancelled.png", "image/png",
        Kind::Image, [&](uint64_t, Reply) { ++dispatched_received; });
    Reply queued_reply;
    queued_reply.status = Status::Ready;
    dispatched_provider.Complete(cancelled_generation, std::move(queued_reply));
    auto cancelled_ui = std::move(pending_ui);
    dispatched.Cancel();
    cancelled_ui();
    CHECK(dispatched_provider.cancelled == cancelled_generation && dispatched_received == 1,
          "cancellation suppresses a completion already queued for the UI");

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

    FakeProvider shared_provider;
    Selection first_window(shared_provider);
    Selection second_window(shared_provider);
    int first_window_received = 0;
    int second_window_received = 0;
    const uint64_t first_window_generation = first_window.Request(
        "/home/first-window.png", "image/png", Kind::Image,
        [&](uint64_t, Reply) { ++first_window_received; });
    const uint64_t second_window_generation = second_window.Request(
        "/home/second-window.png", "image/png", Kind::Image,
        [&](uint64_t, Reply) { ++second_window_received; });
    CHECK(first_window_generation != second_window_generation,
          "separate windows sharing a provider receive distinct cancellation tokens");
    first_window.Cancel();
    Reply second_window_reply;
    second_window_reply.status = Status::Ready;
    shared_provider.Complete(second_window_generation, std::move(second_window_reply));
    Reply first_window_reply;
    first_window_reply.status = Status::Ready;
    shared_provider.Complete(first_window_generation, std::move(first_window_reply));
    CHECK(first_window_received == 0 && second_window_received == 1,
          "cancelling one window leaves another window's shared-provider request intact");

    if (failures) return 1;
    std::puts("preview provider contract: ok");
    return 0;
}
