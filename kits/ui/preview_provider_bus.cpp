#include "preview_provider_bus.h"

#include <BusClient.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cmath>
#include <map>
#include <memory>
#include <mutex>
#include <list>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <utility>

namespace aurora::ui::preview {
namespace {

constexpr int kMaxDimension = 256;
constexpr size_t kMaxRGBA = 256u * 256u * 4u;
constexpr size_t kPreviewCacheBytes = 32u * 1024u * 1024u;
constexpr size_t kPreviewCacheEntries = 128;
constexpr size_t kPreviewWorkerCount = 2;
constexpr size_t kPreviewQueueLimit = 64;
constexpr bigtime_t kInvokeTimeout = 20'000'000;  // probe and frame decode each have an 8 s bound.

struct Job {
    std::atomic<bool> cancelled{false};
    // Accessed under Shared::mu. Cancel closes the socket without waiting for the
    // worker to finish its blocking Call(). The worker moves this pointer out when
    // it is done, under the same lock.
    std::shared_ptr<BusClient> client;
    Provider::Completion completion;
    uint64_t generation = 0;
};

std::string detail(const Json& j, const char* key) {
    const Json* v = j.get(key);
    return v && v->type() == Json::String ? v->asString() : std::string();
}

Reply failure(const std::string& path, std::string message, Status status = Status::Failed) {
    Reply out;
    out.status = status;
    out.title = path;
    out.message = std::move(message);
    return out;
}

// Decode only the standard padded base64 form emitted by the app wrapper. The result is bounded
// before each byte is appended, so even a malformed service reply cannot grow an unbounded buffer.
bool decode_rgba(const std::string& encoded, size_t expected, std::vector<uint8_t>* out) {
    if (!out || expected > kMaxRGBA || encoded.size() > ((kMaxRGBA + 2) / 3) * 4 ||
        encoded.size() % 4 != 0)
        return false;
    auto value = [](unsigned char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };

    out->clear();
    out->reserve(expected);
    uint32_t bits = 0;
    int have = 0;
    bool padding = false;
    int padding_count = 0;
    for (size_t i = 0; i < encoded.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(encoded[i]);
        if (c == '=') {
            padding = true;
            ++padding_count;
            if (padding_count > 2 || i < encoded.size() - 2) return false;
            continue;
        }
        if (padding) return false;
        const int v = value(c);
        if (v < 0) return false;
        bits = (bits << 6) | static_cast<uint32_t>(v);
        have += 6;
        if (have >= 8) {
            have -= 8;
            if (out->size() >= expected) return false;
            out->push_back(static_cast<uint8_t>((bits >> have) & 0xff));
            bits &= (1u << have) - 1u;
        }
    }
    if (out->size() != expected || (have != 0 && bits != 0)) return false;
    if ((padding_count == 1 && have != 2) || (padding_count == 2 && have != 4)) return false;
    if (padding_count == 0 && have != 0) return false;
    return true;
}

Reply parse_invoke_reply(const std::string& path, const BusEnvelope& envelope, status_t status,
                         int max_dimension) {
    if (status == B_ERROR) {
        const std::string code = detail(envelope.payload, "code");
        std::string message = detail(envelope.payload, "message");
        const std::string extra = detail(envelope.payload, "detail");
        if (message.empty()) message = detail(envelope.payload, "error");
        if (message.empty()) message = "the controller rejected the thumbnail request";
        if (!code.empty()) message = code + ": " + message;
        if (!extra.empty()) message += " (" + extra + ")";
        const Status result = code == "unsupported_type" || code == "no_such_app" ||
                                      code == "no_such_verb"
                                  ? Status::Unsupported
                                  : Status::Failed;
        return failure(path, std::move(message), result);
    }
    if (status == B_TIMED_OUT) return failure(path, "the isolated thumbnail request timed out");
    if (status != B_OK) return failure(path, "the controller bus connection closed during preview");
    if (!envelope.payload.isObject()) return failure(path, "the controller returned an invalid preview reply");

    const Json* ok = envelope.payload.get("ok");
    if (!ok || ok->type() != Json::Bool || !ok->asBool()) {
        std::string message = detail(envelope.payload, "error");
        const std::string extra = detail(envelope.payload, "detail");
        if (message.empty()) message = "the controller did not complete the thumbnail request";
        if (!extra.empty()) message += " (" + extra + ")";
        return failure(path, std::move(message));
    }
    const Json* isolated = envelope.payload.get("isolated");
    if (!isolated || isolated->type() != Json::Bool || !isolated->asBool())
        return failure(path, "the preview service did not attest an isolated execution");

    const Json* result = envelope.payload.get("result");
    if (!result || !result->isObject()) return failure(path, "the preview service returned no image data");
    if (detail(*result, "format") != "rgba8") return failure(path, "the preview service returned an unknown pixel format");

    const Json* width = result->get("width");
    const Json* height = result->get("height");
    const Json* pixels = result->get("rgba");
    if (!width || width->type() != Json::Int || !height || height->type() != Json::Int ||
        !pixels || pixels->type() != Json::String)
        return failure(path, "the preview service returned malformed dimensions or pixels");
    const int64_t w = width->asInt(), h = height->asInt();
    if (w < 1 || h < 1 || w > max_dimension || h > max_dimension)
        return failure(path, "the media dimensions exceeded the requested pixel bound");
    const size_t byte_count = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
    if (byte_count > kMaxRGBA) return failure(path, "the preview pixel buffer exceeded its size limit");

    Reply out;
    out.status = Status::Ready;
    out.title = path;
    out.width = static_cast<int>(w);
    out.height = static_cast<int>(h);
    if (const Json* duration = result->get("duration"); duration &&
        (duration->type() == Json::Double || duration->type() == Json::Int) &&
        std::isfinite(duration->asDouble()) && duration->asDouble() >= 0.0)
        out.duration_seconds = duration->asDouble();
    if (const Json* frame = result->get("frame_seconds"); frame &&
        (frame->type() == Json::Double || frame->type() == Json::Int) &&
        std::isfinite(frame->asDouble()) && frame->asDouble() >= 0.0)
        out.frame_seconds = frame->asDouble();
    if (!decode_rgba(pixels->asString(), byte_count, &out.rgba))
        return failure(path, "the preview service returned an invalid RGBA8 buffer");
    return out;
}

}  // namespace

struct BusThumbnailProvider::Shared {
    explicit Shared(std::string path) : socket(std::move(path)) {}
    std::string socket;
    std::mutex mu;
    std::condition_variable work_ready;
    std::list<std::shared_ptr<Job>> jobs;
    struct Work { std::shared_ptr<Job> job; Request request; };
    std::list<Work> pending;
    std::vector<std::thread> workers;
    struct CacheEntry {
        Reply reply;
        size_t bytes = 0;
        std::list<std::string>::iterator lru;
    };
    std::map<std::string, CacheEntry> cache;
    std::list<std::string> cache_lru;
    size_t cache_bytes = 0;
    bool shutting_down = false;
};

namespace {

std::string cache_key(const Request& request) {
    struct stat st{};
    if (::stat(request.path.c_str(), &st) != 0) return {};
    // A replaced or edited file naturally selects a new entry. Keep the path as well as the
    // filesystem identity because symlink aliases are distinct user-visible preview requests.
    return request.path + "\n" + std::to_string(static_cast<int>(request.kind)) + "\n" +
           request.mime + "\n" + std::to_string(request.target_px) + "\n" +
           std::to_string(request.at_seconds) + "\n" +
           std::to_string(static_cast<uint64_t>(st.st_dev)) + ":" +
           std::to_string(static_cast<uint64_t>(st.st_ino)) + ":" +
           std::to_string(static_cast<int64_t>(st.st_size)) + ":" +
           std::to_string(static_cast<int64_t>(st.st_mtim.tv_sec)) + ":" +
           std::to_string(static_cast<int64_t>(st.st_mtim.tv_nsec)) + ":" +
           std::to_string(static_cast<int64_t>(st.st_ctim.tv_sec)) + ":" +
           std::to_string(static_cast<int64_t>(st.st_ctim.tv_nsec));
}

size_t reply_size(const Reply& reply) {
    return reply.rgba.size() + reply.title.size() + reply.message.size() + reply.text.size();
}

bool cached_reply(const std::shared_ptr<BusThumbnailProvider::Shared>& shared,
                  const std::string& key, Reply* reply) {
    if (key.empty() || !reply) return false;
    std::lock_guard<std::mutex> lock(shared->mu);
    const auto it = shared->cache.find(key);
    if (it == shared->cache.end()) return false;
    shared->cache_lru.splice(shared->cache_lru.begin(), shared->cache_lru, it->second.lru);
    *reply = it->second.reply;
    return true;
}

void cache_reply(const std::shared_ptr<BusThumbnailProvider::Shared>& shared,
                 const std::string& key, const Reply& reply) {
    if (key.empty() || reply.status != Status::Ready || reply.rgba.empty() ||
        reply.rgba.size() > kMaxRGBA)
        return;
    const size_t bytes = reply_size(reply);
    if (bytes > kPreviewCacheBytes) return;

    std::lock_guard<std::mutex> lock(shared->mu);
    const auto old = shared->cache.find(key);
    if (old != shared->cache.end()) {
        shared->cache_bytes -= old->second.bytes;
        shared->cache_lru.erase(old->second.lru);
        shared->cache.erase(old);
    }
    while (!shared->cache_lru.empty() &&
           (shared->cache_bytes + bytes > kPreviewCacheBytes ||
            shared->cache.size() >= kPreviewCacheEntries)) {
        const std::string evict = shared->cache_lru.back();
        shared->cache_lru.pop_back();
        const auto it = shared->cache.find(evict);
        if (it == shared->cache.end()) continue;
        shared->cache_bytes -= it->second.bytes;
        shared->cache.erase(it);
    }
    shared->cache_lru.push_front(key);
    shared->cache.emplace(key, BusThumbnailProvider::Shared::CacheEntry{
                                   reply, bytes, shared->cache_lru.begin()});
    shared->cache_bytes += bytes;
}

void erase_job(const std::shared_ptr<BusThumbnailProvider::Shared>& shared,
               const std::shared_ptr<Job>& job) {
    std::lock_guard<std::mutex> lock(shared->mu);
    shared->jobs.remove(job);
}

void complete_job(const std::shared_ptr<BusThumbnailProvider::Shared>& shared,
                  const std::shared_ptr<Job>& job, Reply reply) {
    Provider::Completion completion;
    {
        std::lock_guard<std::mutex> lock(shared->mu);
        if (!job->cancelled.load(std::memory_order_acquire)) completion = std::move(job->completion);
    }
    erase_job(shared, job);
    if (completion) {
        try {
            completion(job->generation, std::move(reply));
        } catch (...) {
            // A client callback must not terminate a provider worker.
        }
    }
}

void run_request(const std::shared_ptr<BusThumbnailProvider::Shared>& shared,
                 const std::shared_ptr<Job>& job, Request request) {
    // Even cache identity needs filesystem metadata. Resolve it here rather than in
    // RequestPreview(), since stat() can block on a remote or unhealthy mount.
    const std::string key = cache_key(request);
    if (job->cancelled.load(std::memory_order_acquire)) {
        erase_job(shared, job);
        return;
    }
    Reply cached;
    if (cached_reply(shared, key, &cached)) {
        complete_job(shared, job, std::move(cached));
        return;
    }

    auto client = std::make_shared<BusClient>();
    const char* socket = shared->socket.empty() ? nullptr : shared->socket.c_str();
    if (client->Connect(socket) != B_OK) {
        complete_job(shared, job, failure(request.path, "cannot connect to the controller bus"));
        return;
    }
    BusClient* call_client = nullptr;
    {
        std::lock_guard<std::mutex> lock(shared->mu);
        if (job->cancelled.load(std::memory_order_acquire)) return;
        job->client = std::move(client);
        call_client = job->client.get();
    }

    Json args = Json::MakeObject();
    const bool icon = request.kind == Kind::Icon;
    const bool pdf = request.kind == Kind::Pdf;
    const bool video = request.kind == Kind::Video;
    const int edge = icon ? std::clamp(request.target_px, 16, 128) : kMaxDimension;
    if (!video) {
        args.set("width", Json::MakeInt(edge));
        args.set("height", Json::MakeInt(edge));
    } else if (std::isfinite(request.at_seconds) && request.at_seconds >= 0.0) {
        args.set("at", Json::MakeDouble(request.at_seconds));
    }
    Json payload = Json::MakeObject();
    if (request.delegated_drop) {
        payload.set("path", Json::MakeString(request.path));
        payload.set("kind", Json::MakeString(video ? "video" : pdf ? "pdf" : "image"));
        if (video && std::isfinite(request.at_seconds) && request.at_seconds >= 0.0)
            payload.set("at", Json::MakeDouble(request.at_seconds));
    } else {
        payload.set("app", Json::MakeString(video ? "org.aurora.ffmpeg" : "org.aurora.magick"));
        payload.set("verb", Json::MakeString(video ? "frame.thumbnail@v1"
                                    : icon ? "icon.rasterise@v1"
                                    : pdf ? "pdf.thumbnail@v1" : "thumbnail@v1"));
        payload.set("input", Json::MakeString(request.path));
        payload.set("args", args);
    }

    BusEnvelope req, response;
    req.to = "registry";
    req.verb = request.delegated_drop ? "registry.media.preview@v1" : "registry.invoke@v1";
    req.kind = "request";
    req.payload = std::move(payload);
    const bigtime_t timeout = request.delegated_drop ? 90'000'000 : kInvokeTimeout;
    const status_t status = call_client->Call(req, &response, timeout);
    {
        std::lock_guard<std::mutex> lock(shared->mu);
        job->client.reset();
    }
    if (job->cancelled.load(std::memory_order_acquire)) {
        erase_job(shared, job);
        return;
    }
    Reply reply = parse_invoke_reply(request.path, response, status, edge);
    cache_reply(shared, key, reply);
    complete_job(shared, job, std::move(reply));
}

void cancel_job(const std::shared_ptr<BusThumbnailProvider::Shared>& shared,
                const std::shared_ptr<Job>& job) {
    std::shared_ptr<BusClient> client;
    {
        std::lock_guard<std::mutex> lock(shared->mu);
        job->cancelled.store(true, std::memory_order_release);
        job->completion = {};
        client = job->client;
        const auto it = std::find_if(shared->pending.begin(), shared->pending.end(),
                                     [&](const auto& work) { return work.job == job; });
        if (it != shared->pending.end()) shared->pending.erase(it);
    }
    // Interrupt outside Shared::mu: a preview Call wakes promptly, while its
    // worker remains responsible for joining and destroying the reader thread.
    if (client) client->Interrupt();
}

void worker_loop(const std::shared_ptr<BusThumbnailProvider::Shared>& shared) {
    for (;;) {
        BusThumbnailProvider::Shared::Work work;
        {
            std::unique_lock<std::mutex> lock(shared->mu);
            shared->work_ready.wait(lock, [&] {
                return shared->shutting_down || !shared->pending.empty();
            });
            if (shared->shutting_down && shared->pending.empty()) return;
            work = std::move(shared->pending.front());
            shared->pending.pop_front();
        }
        if (!work.job->cancelled.load(std::memory_order_acquire))
            run_request(shared, work.job, std::move(work.request));
    }
}

}  // namespace

BusThumbnailProvider::BusThumbnailProvider(std::string socket)
    : shared_(std::make_shared<Shared>(std::move(socket))) {
    for (size_t i = 0; i < kPreviewWorkerCount; ++i)
        shared_->workers.emplace_back([shared = shared_] { worker_loop(shared); });
}

BusThumbnailProvider::~BusThumbnailProvider() {
    auto shared = shared_;
    std::vector<std::shared_ptr<Job>> jobs;
    {
        std::lock_guard<std::mutex> lock(shared->mu);
        shared->shutting_down = true;
        jobs.assign(shared->jobs.begin(), shared->jobs.end());
        shared->jobs.clear();
        shared->pending.clear();
    }
    for (const auto& job : jobs) cancel_job(shared, job);
    shared->work_ready.notify_all();
    for (auto& worker : shared->workers) if (worker.joinable()) worker.join();
    shared->workers.clear();
}

void BusThumbnailProvider::RequestPreview(const Request& request, Completion completion) {
    if (!completion) return;
    if (request.kind != Kind::Image && request.kind != Kind::Icon && request.kind != Kind::Pdf &&
        request.kind != Kind::Video) {
        completion(request.generation,
                   failure(request.path,
                           "the isolated media service supports image, PDF, video, and PNG theme icon previews",
                           Status::Unsupported));
        return;
    }
    if (request.kind == Kind::Icon && request.mime != "image/png") {
        completion(request.generation,
                   failure(request.path, "isolated theme icon rasterization accepts PNG files only",
                           Status::Unsupported));
        return;
    }
    if (request.path.empty()) {
        completion(request.generation, failure({}, "the preview request has no file path"));
        return;
    }

    auto job = std::make_shared<Job>();
    job->generation = request.generation;
    job->completion = std::move(completion);
    auto shared = shared_;
    bool queue_full = false;
    {
        std::lock_guard<std::mutex> lock(shared->mu);
        if (shared->shutting_down) {
            job->cancelled.store(true, std::memory_order_release);
        } else {
            if (shared->pending.size() >= kPreviewQueueLimit) {
                queue_full = true;
            } else {
                shared->jobs.push_back(job);
                shared->pending.push_back(Shared::Work{job, request});
            }
        }
    }
    if (queue_full) {
        Provider::Completion rejected = std::move(job->completion);
        if (rejected) rejected(request.generation,
                               failure(request.path, "the preview queue is busy; scroll to retry"));
        return;
    }
    if (job->cancelled.load(std::memory_order_acquire)) {
        Provider::Completion done = std::move(job->completion);
        if (done) done(request.generation, failure(request.path, "the preview provider is shutting down"));
        return;
    }
    shared->work_ready.notify_one();
}

void BusThumbnailProvider::Cancel(uint64_t generation) {
    auto shared = shared_;
    std::vector<std::shared_ptr<Job>> jobs;
    {
        std::lock_guard<std::mutex> lock(shared->mu);
        for (auto it = shared->jobs.begin(); it != shared->jobs.end();) {
            if ((*it)->generation == generation) {
                jobs.push_back(*it);
                it = shared->jobs.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (const auto& job : jobs) cancel_job(shared, job);
}

}  // namespace aurora::ui::preview
