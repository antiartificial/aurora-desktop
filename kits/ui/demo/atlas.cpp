// Atlas -- Aurora's file explorer. First light, on aurora::ui. Stage 1 of docs/aurora-ui.md's build order:
// the window can draw before the listing arrives, and file metadata follows the visible rows.
//
// The measurement this is built around: readdir over 3,000-5,000 entries costs 0.9-1.8 ms, while
// lstat on every entry costs 13-43 ms -- about thirty times as much. Today's demos/browser does
// both synchronously before showing anything, so a large directory spends up to three frames on
// data that is not needed to draw the first screen. Atlas scans names off the window thread and
// requests metadata separately for the rows the list is actually looking at.
//
// ATLAS_DIR=path     where to start (default $HOME)
// ATLAS_SIZE=WxH     the window size (default 960x640, the design's first-run size)
// ATLAS_FRAMES=n     stop after n frames, for scripted runs
// ATLAS_REPORT=1     print the first-frame timing and what the list drew
// AURORA_SURFACE_PATH=file   write this window's surface descriptor (contracts/surface) there
//
// The same descriptor also goes over the bus as surface.publish@v1 when AURORA_BUS_SOCK (or
// $XDG_RUNTIME_DIR/aurora/bus.sock) is reachable, so the shell's relay can see an app that has
// no manifest. The file write stays: it is the fallback the compositor tests read.

#include "../ui.h"
#include "../selection.h"
#include "../commands.h"
#include "../schema_form.h"
#include "../shelf.h"
#include "../filebrowse.h"
#include "../surface.h"
#include "../folder_state.h"
#include "../media_cache.h"
#include "../trash_dirs.h"
#include "../text_util.h"
#include "../components/content_dialog.h"
#include "../preview_provider_bus.h"
#include "../au_draw.h"
#include "atlas_chrome.h"
#include "atlas_columns.h"
#include "atlas_column_dispatch.h"
#include "atlas_query_view.h"
#include "atlas_tabs.h"
#include "atlas_tx_view.h"

#include <BusClient.h>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <sys/file.h>
#include <sys/syscall.h>
#include <linux/fs.h>
#include <unistd.h>
#include <dirent.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <cstring>
#include <limits.h>
#include <mntent.h>
#include <fstream>
#include <filesystem>
#define _GNU_SOURCE 1
#include <strings.h>
#include <memory>
#include <mutex>
#include <random>
#include <sstream>
#include <set>
#include <string>
#include <thread>
#include <map>
#include <unordered_map>
#include <vector>

using namespace aurora::ui;
using namespace aurora::ui::browse;

// One identity for the window and the surface: a descriptor is matched to a window by app id, and
// before this existed every aurora::ui window called itself org.aurora.interface-kit.
static constexpr const char* kAppId = "org.example.atlas";

enum class ConfigRead { Missing, Ready, Failed };

// User config may survive crashes, manual edits, or another concurrently running window. Bound
// both the allocation and the read itself; checking size after istream iterators have consumed the
// file does not protect startup from a sparse or unexpectedly large config file. O_NOFOLLOW keeps
// the file path from silently redirecting this read through a symlink.
static ConfigRead read_config_bounded(const std::string& path, size_t limit, std::string* out) {
    if (!out) return ConfigRead::Failed;
    out->clear();
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return errno == ENOENT ? ConfigRead::Missing : ConfigRead::Failed;
    struct stat st {};
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        static_cast<uint64_t>(st.st_size) > limit) {
        close(fd);
        return ConfigRead::Failed;
    }
    try {
        out->reserve(static_cast<size_t>(st.st_size));
        char buffer[8192];
        for (;;) {
            const ssize_t n = read(fd, buffer, sizeof(buffer));
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) { out->clear(); close(fd); return ConfigRead::Failed; }
            if (n == 0) break;
            const size_t count = static_cast<size_t>(n);
            if (count > limit - out->size()) {
                out->clear(); close(fd); return ConfigRead::Failed;
            }
            out->append(buffer, count);
        }
    } catch (...) {
        out->clear();
        close(fd);
        return ConfigRead::Failed;
    }
    close(fd);
    return ConfigRead::Ready;
}

// Places used to be stored as one path per line. That format cannot represent a valid Linux path
// containing a newline, so new writes use a JSON string array while reads retain the legacy form.
// Keep both the source file and each decoded entry bounded; malformed or unsafe state must never
// be interpreted as an empty list and written back over another window's bookmarks.
static bool parse_places(const std::string& bytes, std::vector<std::string>* places) {
    if (!places) return false;
    places->clear();
    constexpr size_t kMaxPlaces = 1024;
    constexpr size_t kMaxPlaceBytes = 4096;
    const size_t first = bytes.find_first_not_of(" \t\r\n");
    if (first != std::string::npos && bytes[first] == '[') {
        Json root;
        if (!Json::Parse(bytes, &root) || !root.isArray()) return false;
        for (const Json& item : root.items()) {
            if (item.type() != Json::String || item.asString().empty() ||
                item.asString().size() > kMaxPlaceBytes || item.asString().front() != '/' ||
                item.asString().find('\0') != std::string::npos || places->size() >= kMaxPlaces) {
                places->clear();
                return false;
            }
            places->push_back(item.asString());
        }
        return true;
    }

    size_t start = 0;
    while (start < bytes.size()) {
        const size_t end = bytes.find('\n', start);
        const size_t stop = end == std::string::npos ? bytes.size() : end;
        const size_t length = stop - start;
        if (length > kMaxPlaceBytes || places->size() >= kMaxPlaces ||
            (length > 0 && bytes[start] != '/')) {
            places->clear();
            return false;
        }
        if (length > 0) places->emplace_back(bytes.data() + start, length);
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return true;
}

static ConfigRead read_places_bounded(const std::string& path, std::vector<std::string>* places) {
    std::string bytes;
    const ConfigRead read = read_config_bounded(path, 1024 * 1024, &bytes);
    if (read == ConfigRead::Missing) {
        if (places) places->clear();
        return read;
    }
    if (read != ConfigRead::Ready || !parse_places(bytes, places)) return ConfigRead::Failed;
    return ConfigRead::Ready;
}

using AtlasThumbnail = RasterThumbnail;

// The bus media provider keys cancellation by generation, so every caller sharing it must draw
// from one namespace. Keep icon, Masonry and selected-preview requests distinct even in a long
// running Atlas session.
static std::atomic<uint64_t> media_request_sequence{1};
static uint64_t next_media_request_generation() {
    uint64_t generation = media_request_sequence.fetch_add(1, std::memory_order_relaxed);
    while (generation == 0)
        generation = media_request_sequence.fetch_add(1, std::memory_order_relaxed);
    return generation;
}

static std::string bus_failure_message(const Json& payload, const std::string& fallback) {
    std::string message = payload.getString("message", "");
    if (message.empty()) message = payload.getString("error", "");
    const std::string code = payload.getString("code", "");
    const std::string detail = payload.getString("detail", "");
    if (!code.empty() && message != code) message = code + ": " + message;
    if (!detail.empty() && message.find(detail) == std::string::npos)
        message += (message.empty() ? "" : " · ") + detail;
    return message.empty() ? fallback : message;
}

static std::string task_error_message(std::exception_ptr error) {
    try {
        if (error) std::rethrow_exception(error);
    } catch (const std::exception& e) {
        return e.what();
    } catch (...) {
        return "unknown worker error";
    }
    return "unknown worker error";
}

struct ProvenanceInspection {
    std::string json;
    std::string summary;
    std::string error;
};

struct IndexedProvenanceInspection {
    std::string summary;
    std::string error;
};

// Production transport bridging ColumnDispatcher to the Aurora bus.
class BusColumnTransport final : public atlas::ColumnTransport {
public:
    atlas::ColumnCallResult Call(const std::string& service, const std::string& verb,
                                 const Json& payload) override {
        atlas::ColumnCallResult out;
        BusClient client;
        if (client.Connect() != B_OK) {
            out.error = "bus unavailable";
            return out;
        }
        BusEnvelope req;
        req.kind = "request";
        req.to = service;
        req.verb = verb;
        req.payload = payload;
        BusEnvelope rep;
        if (client.Call(req, &rep, 3000000) != B_OK) {
            out.error = "call failed";
            out.payload = std::move(rep.payload);
            return out;
        }
        out.ok = true;
        out.payload = std::move(rep.payload);
        return out;
    }
};

static std::vector<atlas::ProviderColumn> load_atlas_columns() {
    BusClient client;
    if (client.Connect() != B_OK) return {};
    BusEnvelope req;
    req.kind = "request";
    req.to = "registry";
    req.verb = "registry.apps@v1";
    req.payload = Json::MakeObject();
    BusEnvelope rep;
    if (client.Call(req, &rep, 2000000) != B_OK) return {};
    return atlas::ParseAllAtlasColumns(rep.payload);
}

static IndexedProvenanceInspection inspect_indexed_provenance(const std::string& path) {
    IndexedProvenanceInspection out;
    BusClient client;
    if (client.Connect() != B_OK) {
        out.error = "The controller is unavailable to this window.";
        return out;
    }
    Json payload = Json::MakeObject();
    payload.set("path", Json::MakeString(path));
    BusEnvelope req;
    req.kind = "request";
    req.to = "registry";
    req.verb = "registry.provenance.describe@v1";
    req.payload = std::move(payload);
    BusEnvelope rep;
    const status_t rc = client.Call(req, &rep, 5000000);
    if (rc != B_OK) {
        out.error = bus_failure_message(rep.payload, "the selected path is not covered by a live read-only drop");
        return out;
    }
    const Json* item = rep.payload.get("description");
    if (!item || !item->isObject()) {
        out.error = "The controller returned an invalid provenance response.";
        return out;
    }
    const Json* known = item->get("known");
    if (!known || known->type() != Json::Bool || !known->asBool()) {
        out.summary = "No indexed provenance record is visible for this file. This does not prove no record exists.";
        return out;
    }
    const std::string app = item->getString("app");
    const std::string verb = item->getString("verb");
    const Json* attested = item->get("domain_attested");
    if (app.empty() || verb.empty() || !attested || attested->type() != Json::Bool) {
        out.error = "The provenance index returned incomplete record fields.";
        return out;
    }
    out.summary = "Indexed controller claim · " + app + " / " + verb +
        (attested->asBool() ? " · domain attested (claim)" : " · domain not attested (claim)") +
        " · not independently verified";
    return out;
}

static std::string provenance_label(const std::string& value) {
    std::string text = visible_text_controls(value);
    constexpr size_t kMaxLabelBytes = 160;
    if (text.size() <= kMaxLabelBytes) return text;
    size_t end = kMaxLabelBytes;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xc0) == 0x80) --end;
    text.resize(end);
    text += "…";
    return text;
}

static ProvenanceInspection inspect_provenance(const std::string& path) {
    ProvenanceInspection out;
    struct stat before {};
    if (lstat(path.c_str(), &before) != 0 || !S_ISREG(before.st_mode)) {
        out.error = "The selected item is no longer a regular file.";
        return out;
    }
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        out.error = "Cannot safely open the selected item.";
        return out;
    }
    struct stat opened {};
    if (fstat(fd, &opened) != 0 || !S_ISREG(opened.st_mode) ||
        opened.st_dev != before.st_dev || opened.st_ino != before.st_ino) {
        close(fd);
        out.error = "The selected item changed before its provenance could be read.";
        return out;
    }

    constexpr const char* kProvenanceAttr = "user.aurora.provenance";
    const ssize_t size = fgetxattr(fd, kProvenanceAttr, nullptr, 0);
    if (size < 0) {
        out.error = errno == ENODATA ? "This file has no provenance record."
                                     : "The provenance record is unavailable on this filesystem.";
        close(fd);
        return out;
    }
    constexpr size_t kMaxProvenanceBytes = 64 * 1024;
    if (static_cast<size_t>(size) > kMaxProvenanceBytes) {
        close(fd);
        out.error = "The provenance record exceeds the 64 KiB display limit.";
        return out;
    }
    out.json.resize(static_cast<size_t>(size));
    const ssize_t read = fgetxattr(fd, kProvenanceAttr, out.json.data(), out.json.size());
    close(fd);
    if (read != size) {
        out.json.clear();
        out.error = "The provenance record changed while it was being read.";
        return out;
    }

    Json record;
    std::string why;
    if (!Json::Parse(out.json, &record, &why) || !record.isObject()) {
        out.json.clear();
        out.error = "The file has a malformed provenance record.";
        return out;
    }
    const std::string app = provenance_label(record.getString("app"));
    const std::string verb = provenance_label(record.getString("verb"));
    if (app.empty() || verb.empty()) {
        out.json.clear();
        out.error = "The provenance record is missing its app or verb identity.";
        return out;
    }
    const Json* isolated = record.get("isolated");
    const Json* grants = record.get("grants");
    const Json* attested = record.get("domain_attested");
    const std::string when = provenance_label(record.getString("ts"));
    const size_t grant_count = grants && grants->isArray() ? grants->items().size() : 0;
    const auto bool_label = [](const Json* value, const char* yes, const char* no,
                               const char* unknown) -> const char* {
        if (!value || value->type() != Json::Bool) return unknown;
        return value->asBool() ? yes : no;
    };
    // This reader sees a user xattr, not the controller's hash-chained event log.
    // Keep the UI useful while making that trust boundary visible every time.
    out.summary = "Stored provenance (not log-verified) · " + app + " / " + verb +
                  " · " + bool_label(isolated, "isolated", "not isolated", "isolation unknown") +
                  " · " + bool_label(attested, "domain attested", "domain not attested",
                                    "attestation unknown") +
                  " · " + std::to_string(grant_count) + " grants";
    if (!when.empty()) out.summary += " · " + when;
    return out;
}

static ShelfProvenance read_shelf_provenance(const std::string& path) {
    ShelfProvenance prov;
    const ProvenanceInspection info = inspect_provenance(path);
    if (info.json.empty()) return prov;
    Json record;
    if (!Json::Parse(info.json, &record) || !record.isObject()) return prov;
    const std::string app = record.getString("app");
    const std::string verb = record.getString("verb");
    if (app.empty() && verb.empty()) return prov;
    prov.app = app;
    prov.verb = verb;
    prov.event_id = record.getString("event_id");
    prov.known = true;
    return prov;
}

class ThumbnailNode final : public Node {
public:
    explicit ThumbnailNode(State<std::shared_ptr<const AtlasThumbnail>>& image) : image_(image) {
        image_.attach(this);
    }
    Size Measure(const Env&, Constraints c) override {
        // Keep the preview's layout stable while the isolated decoder is working. The image arrives
        // asynchronously and invalidates pixels; changing height from zero here would require a
        // layout invalidation, and otherwise the ready image would have no frame to draw into.
        return {c.max_w > 0 ? c.max_w : 280.0f, 184.0f};
    }
    void Draw(au_surface* surface, const Env& env) override {
        au_fill_rect(surface, frame.box(), env.content);
        const auto& image = image_.get();
        if (!image || image->width <= 0 || image->height <= 0 || image->argb.empty()) return;
        const float scale = std::min((frame.w - 24.0f) / image->width,
                                     (frame.h - 24.0f) / image->height);
        if (scale <= 0) return;
        const float w = image->width * scale, h = image->height * scale;
        au_draw_image(surface, image->argb.data(), image->width, image->height,
                      au_rect{frame.x + (frame.w - w) * 0.5f,
                              frame.y + (frame.h - h) * 0.5f,
                              frame.x + (frame.w + w) * 0.5f - 1.0f,
                              frame.y + (frame.h + h) * 0.5f - 1.0f});
    }
private:
    State<std::shared_ptr<const AtlasThumbnail>>& image_;
};

static const char* image_mime(const std::string& path) {
    const auto dot = path.find_last_of('.');
    if (dot == std::string::npos) return nullptr;
    std::string ext = path.substr(dot);
    for (char& c : ext) c = (char)tolower((unsigned char)c);
    if (ext == ".png") return "image/png";
    if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
    if (ext == ".gif") return "image/gif";
    if (ext == ".webp") return "image/webp";
    if (ext == ".bmp") return "image/bmp";
    if (ext == ".svg") return "image/svg+xml";
    return nullptr;
}

static bool is_pdf_file(const std::string& path) {
    const auto dot = path.find_last_of('.');
    if (dot == std::string::npos) return false;
    std::string ext = path.substr(dot);
    for (char& c : ext) c = (char)tolower((unsigned char)c);
    return ext == ".pdf";
}

static bool is_drop_grant_path(const std::string& path) {
    static constexpr char root[] = "/run/aurora/drops/";
    return path.compare(0, sizeof(root) - 1, root) == 0;
}

static std::string drop_grant_root(const std::string& path) {
    static constexpr char prefix[] = "/run/aurora/drops/";
    if (!is_drop_grant_path(path)) return {};
    const size_t id_start = sizeof(prefix) - 1;
    const size_t slash = path.find('/', id_start);
    if (slash == std::string::npos) return path;
    return path.substr(0, slash);
}

static const char* video_mime(const std::string& path) {
    const auto dot = path.find_last_of('.');
    if (dot == std::string::npos) return nullptr;
    std::string ext = path.substr(dot);
    for (char& c : ext) c = (char)tolower((unsigned char)c);
    if (ext == ".mp4" || ext == ".m4v") return "video/mp4";
    if (ext == ".webm") return "video/webm";
    return nullptr;
}

static std::string video_timestamp(double seconds) {
    // Show the actual selected time: a whole-second label makes distinct interior positions
    // look identical even though the scrubber and decoder preserve sub-second precision.
    if (!std::isfinite(seconds) || seconds < 0.0) seconds = 0.0;
    seconds = std::min(seconds, 1.0e12); // bound conversion to integer milliseconds
    const uint64_t milliseconds = static_cast<uint64_t>(std::llround(seconds * 1000.0));
    const uint64_t whole_seconds = milliseconds / 1000;
    const uint64_t minutes = whole_seconds / 60;
    const uint64_t remainder = whole_seconds % 60;
    const uint64_t fraction = milliseconds % 1000;
    const std::string millis = fraction < 10 ? "00" + std::to_string(fraction)
        : fraction < 100 ? "0" + std::to_string(fraction) : std::to_string(fraction);
    return std::to_string(minutes) + ":" + (remainder < 10 ? "0" : "") +
           std::to_string(remainder) + "." + millis;
}

static uint64_t folder_view_stamp(uint64_t previous) {
    const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    return std::max<uint64_t>(previous + 1, now > 0 ? static_cast<uint64_t>(now) : 1);
}

static bool under_pictures(const std::string& path, std::string* canonical);

static bool under_media(const std::string& path, std::string* canonical) {
    if (under_pictures(path, canonical)) return true;
    const char* home = getenv("HOME");
    if (!home || !*home) return false;
    char videos_buf[PATH_MAX], file_buf[PATH_MAX];
    const std::string videos = std::string(home) + "/Videos";
    if (!realpath(videos.c_str(), videos_buf) || !realpath(path.c_str(), file_buf)) return false;
    const std::string root(videos_buf), file(file_buf);
    if (file.size() <= root.size() || file.compare(0, root.size(), root) != 0 ||
        file[root.size()] != '/') return false;
    struct stat st;
    if (stat(file_buf, &st) != 0 || !S_ISREG(st.st_mode)) return false;
    if (canonical) *canonical = file;
    return true;
}

static bool under_pictures(const std::string& path, std::string* canonical) {
    const char* home = getenv("HOME");
    if (!home || !*home) return false;
    char pictures_buf[PATH_MAX], file_buf[PATH_MAX];
    const std::string pictures = std::string(home) + "/Pictures";
    if (!realpath(pictures.c_str(), pictures_buf) || !realpath(path.c_str(), file_buf)) return false;
    const std::string root(pictures_buf), file(file_buf);
    if (file.size() <= root.size() || file.compare(0, root.size(), root) != 0 ||
        file[root.size()] != '/') return false;
    struct stat st;
    if (stat(file_buf, &st) != 0 || !S_ISREG(st.st_mode)) return false;
    if (canonical) *canonical = file;
    return true;
}

// Theme files are looked up only beneath the two declared icon-theme roots. PNG bytes cross the
// isolated media-provider boundary before they reach the UI; SVG entries use the toolkit's small,
// bounded path/shape parser. Unsupported or malformed entries leave the procedural icon in place.
class AtlasRows final : public DirRows {
    using Pixels = aurora::ui::media_cache::Image;
    struct Vector {
        std::shared_ptr<const IconVectorData> data;
        uint64_t id = 0;
    };
    struct Gate {
        std::mutex mu;
        bool alive = true;
        std::map<std::string, std::shared_ptr<Pixels>> pixels;
        std::map<std::string, Vector> vectors;
        std::map<std::string, uint64_t> pending;
        std::string directory_path;
        std::string theme_root;
        std::map<std::string, std::string> theme_icons;
        std::function<void()> invalidate;
    };
    struct ThemeIndex {
        std::string root;
        std::map<std::string, std::string> icons;
    };
    struct Worker {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;
    };
public:
    AtlasRows(aurora::ui::preview::Provider& provider, std::vector<atlas::ProviderColumn> columns)
        : provider_(provider),
          dispatcher_(std::make_shared<atlas::ColumnDispatcher>(std::move(columns))) {
        const char* cache_home = getenv("XDG_CACHE_HOME");
        const std::string home = getenv("HOME") ? getenv("HOME") : "/";
        cache_dir_ = cache_home && *cache_home ? std::string(cache_home) + "/aurora/atlas/media"
                                               : home + "/.cache/aurora/atlas/media";
        const char* theme_env = getenv("AURORA_ICON_THEME");
        const std::string theme = theme_env && *theme_env ? theme_env : "aurora";
        if (theme.empty() || theme.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos)
            return;
        const char* data = getenv("XDG_DATA_HOME");
        const std::string user_data = data && *data ? data : home + "/.local/share";
        const std::string user_theme = user_data + "/aurora/icons/" + theme;
        const std::string system_theme = "/usr/share/aurora/icons/" + theme;
        auto done = std::make_shared<std::atomic<bool>>(false);
        Worker worker;
        worker.done = done;
        const auto gate = gate_;
        try {
            worker.thread = std::thread([gate, done, user_theme, system_theme] {
                ThemeIndex index;
                try {
                    index = read_theme(user_theme);
                    if (index.icons.empty()) index = read_theme(system_theme);
                } catch (...) {
                    // Theme icons are optional; malformed or unavailable indexes keep procedural icons.
                }
                {
                    std::lock_guard<std::mutex> lock(gate->mu);
                    if (gate->alive) {
                        gate->theme_root = std::move(index.root);
                        gate->theme_icons = std::move(index.icons);
                        if (gate->invalidate) {
                            try { gate->invalidate(); } catch (...) {}
                        }
                    }
                }
                done->store(true, std::memory_order_release);
            });
            workers_.push_back(std::move(worker));
        } catch (...) {
            // Theme icons are optional; if the worker cannot be started, use procedural icons.
            if (worker.thread.joinable()) worker.thread.join();
        }
    }

    ~AtlasRows() override {
        std::vector<uint64_t> cancel;
        {
            std::lock_guard<std::mutex> lock(gate_->mu);
            gate_->alive = false;
            for (const auto& item : gate_->pending) cancel.push_back(item.second);
            gate_->pending.clear();
        }
        for (uint64_t generation : cancel) provider_.Cancel(generation);
        for (auto& worker : workers_) if (worker.thread.joinable()) worker.thread.join();
    }
    void Commit(DirectoryScan result) {
        {
            std::lock_guard<std::mutex> lock(gate_->mu);
            gate_->directory_path = result.path;
        }
        dispatcher_->SetDirectory(result.path);
        DirRows::Commit(std::move(result));
    }
    int Columns() const override {
        return 3 + static_cast<int>(dispatcher_->ActiveColumns().size());
    }
    ColumnSpec Column(int col) const override {
        if (col < 3) return DirRows::Column(col);
        const std::vector<atlas::ProviderColumn> active = dispatcher_->ActiveColumns();
        const size_t idx = static_cast<size_t>(col - 3);
        if (idx >= active.size()) return DirRows::Column(col);
        const atlas::ProviderColumn& c = active[idx];
        ColumnSpec spec;
        spec.title = visible_text_controls(c.display_title());
        spec.width = c.col.width;
        spec.min = std::min(150.0f, c.col.width);
        spec.visible_from = 600.0f;
        spec.sortable = false;
        return spec;
    }
    float ColumnWidth(int col) const override {
        if (col < 3) return DirRows::ColumnWidth(col);
        const std::vector<atlas::ProviderColumn> active = dispatcher_->ActiveColumns();
        const size_t idx = static_cast<size_t>(col - 3);
        return idx < active.size() ? active[idx].col.width : DirRows::ColumnWidth(col);
    }
    std::string ColumnTitle(int col) const override {
        if (col < 3) return DirRows::ColumnTitle(col);
        const std::vector<atlas::ProviderColumn> active = dispatcher_->ActiveColumns();
        const size_t idx = static_cast<size_t>(col - 3);
        return idx < active.size() ? visible_text_controls(active[idx].display_title())
                                   : DirRows::ColumnTitle(col);
    }
    std::vector<atlas::ProviderColumn> AllProviderColumns() const {
        return dispatcher_->AllColumns();
    }
    bool IsProviderColumnVisible(const std::string& col_key) const {
        return dispatcher_->IsVisible(col_key);
    }
    void SetProviderColumnVisible(const std::string& col_key, bool visible) {
        if (!dispatcher_->SetVisible(col_key, visible)) return;
        std::lock_guard<std::mutex> lock(gate_->mu);
        if (gate_->invalidate) gate_->invalidate();
    }
    CellValue Cell(int row, int col) const override {
        if (col < 3) return DirRows::Cell(row, col);
        const std::vector<atlas::ProviderColumn> active = dispatcher_->ActiveColumns();
        const size_t idx = static_cast<size_t>(col - 3);
        if (idx >= active.size()) return DirRows::Cell(row, col);
        const std::string name = DirRows::Cell(row, 0).text;
        if (name.empty()) return CellValue{};
        std::string base;
        {
            std::lock_guard<std::mutex> lock(gate_->mu);
            base = gate_->directory_path;
        }
        if (base.empty()) return CellValue{CellState::Unknown, "Unavailable"};
        const std::string path = base == "/" ? base + name : base + "/" + name;
        const std::string key = !path.empty() && path.back() == '/' ? path.substr(0, path.size() - 1) : path;
        const atlas::ColumnCellLookup lookup = dispatcher_->Lookup(active[idx].key(), key);
        if (lookup.state == atlas::ColumnCellState::Cached)
            return CellValue{CellState::Ready, lookup.text};
        return CellValue{CellState::Ready, "Checking\xe2\x80\xa6"};
    }
    void SetInvalidate(std::function<void()> invalidate) {
        std::lock_guard<std::mutex> lock(gate_->mu);
        gate_->invalidate = std::move(invalidate);
    }
    void SetTargetPixels(int pixels) {
        target_px_ = std::clamp(pixels, 16, 128);
    }

    IconSpec Icon(int row) const override {
        IconSpec icon = Rows::Icon(row);
        const std::string file = theme_file(row);
        if (file.empty()) return icon;
        if (file.size() >= 4 && file.compare(file.size() - 4, 4, ".svg") == 0) {
            const std::string key = vector_key(file);
            std::lock_guard<std::mutex> lock(gate_->mu);
            const auto it = gate_->vectors.find(key);
            if (it != gate_->vectors.end()) {
                icon.format = IconFormat::Vector;
                icon.path.clear();
                icon.vector_data = it->second.data;
                icon.id = it->second.id;
            }
            return icon;
        }
        std::lock_guard<std::mutex> lock(gate_->mu);
        const std::string key = slot_key(file, target_px_);
        const auto it = gate_->pixels.find(key);
        if (it == gate_->pixels.end()) return icon;
        icon.format = IconFormat::Bitmap;
        icon.path.clear();
        icon.argb = it->second->argb.data();
        icon.argb_w = it->second->width;
        icon.argb_h = it->second->height;
        icon.id = it->second->id;
        return icon;
    }

    void Want(int first, int last) override {
        DirRows::Want(first, last);
        std::set<std::string> visible;
        for (int row = std::max(0, first); row <= last && row < Count(); ++row) {
            const std::string file = theme_file(row);
            if (file.size() >= 4 && file.compare(file.size() - 4, 4, ".png") == 0)
                visible.insert(slot_key(file, target_px_));
            else if (file.size() >= 4 && file.compare(file.size() - 4, 4, ".svg") == 0)
                visible.insert(vector_key(file));
        }
        std::vector<uint64_t> cancel;
        {
            std::lock_guard<std::mutex> lock(gate_->mu);
            for (auto it = gate_->pending.begin(); it != gate_->pending.end();) {
                if (visible.count(it->first)) { ++it; continue; }
                cancel.push_back(it->second);
                attempted_.erase(it->first);
                it = gate_->pending.erase(it);
            }
        }
        for (uint64_t generation : cancel) provider_.Cancel(generation);

        if (dispatcher_->VisibleCount() > 0) want_provider_columns(first, last);

        // Reap finished metadata/cache workers. Outstanding work is bounded by pending.size().
        for (auto it = workers_.begin(); it != workers_.end();) {
            if (!it->done->load(std::memory_order_acquire)) { ++it; continue; }
            if (it->thread.joinable()) it->thread.join();
            it = workers_.erase(it);
        }
        size_t active_workers = 0;
        for (const auto& worker : workers_)
            if (!worker.done->load(std::memory_order_acquire)) ++active_workers;

        for (int row = std::max(0, first); row <= last && row < Count(); ++row) {
            const std::string file = theme_file(row);
            if (file.size() < 4 || file.compare(file.size() - 4, 4, ".png") != 0) continue;
            const int target_px = target_px_;
            const std::string key = slot_key(file, target_px);
            // Reserve before starting a thread. If vector growth failed after
            // construction, destroying the still-joinable thread would terminate Atlas.
            try { workers_.reserve(workers_.size() + 1); }
            catch (...) { continue; }
            {
                std::lock_guard<std::mutex> lock(gate_->mu);
                if (gate_->pixels.count(key) || gate_->pending.count(key) || attempted_.count(key) ||
                    gate_->pending.size() >= 8 || active_workers >= 8 || attempted_.size() >= 512 ||
                    !gate_->alive) continue;
                attempted_.insert(key);
            }
            const uint64_t generation = next_media_request_generation();
            {
                std::lock_guard<std::mutex> lock(gate_->mu);
                gate_->pending[key] = generation;
            }
            auto done = std::make_shared<std::atomic<bool>>(false);
            const auto gate = gate_;
            auto* provider = &provider_;
            const std::string cache_dir = cache_dir_;
            const std::string root = theme_root();
            Worker worker;
            worker.done = done;
            try {
            worker.thread = std::thread([gate, provider, file, root, cache_dir, key, target_px,
                                         generation, done] {
                auto finish = [&] {
                    {
                        std::lock_guard<std::mutex> lock(gate->mu);
                        const auto pending = gate->pending.find(key);
                        if (pending != gate->pending.end() && pending->second == generation)
                            gate->pending.erase(pending);
                    }
                    done->store(true, std::memory_order_release);
                };
                try {
                char resolved_buf[PATH_MAX];
                if (!realpath(file.c_str(), resolved_buf)) { finish(); return; }
                const std::string resolved(resolved_buf);
                if (resolved.size() <= root.size() || resolved.compare(0, root.size(), root) != 0 ||
                    resolved[root.size()] != '/') { finish(); return; }
                const std::string versioned = cache_key(resolved, target_px);
                if (versioned.empty()) { finish(); return; }
                if (cache_directory(cache_dir)) {
                    auto disk = read_cache(cache_dir, versioned, 128);
                    if (disk) {
                        {
                            std::lock_guard<std::mutex> lock(gate->mu);
                            auto pending = gate->pending.find(key);
                            if (gate->alive && pending != gate->pending.end() && pending->second == generation) {
                                gate->pending.erase(pending);
                                disk->id = hash_key(key);
                                gate->pixels.emplace(key, std::move(disk));
                                if (gate->invalidate) gate->invalidate();
                            }
                        }
                        finish();
                        return;
                    }
                }
                bool still_current = false;
                {
                    std::lock_guard<std::mutex> lock(gate->mu);
                    const auto pending = gate->pending.find(key);
                    still_current = gate->alive && pending != gate->pending.end() &&
                                    pending->second == generation;
                }
                if (!still_current) { finish(); return; }
                if (getenv("AURORA_UI_TRACE"))
                    fprintf(stderr, "atlas: isolated theme icon request: %s\n", resolved.c_str());
                std::weak_ptr<Gate> weak_gate = gate;
                provider->RequestPreview(
                    aurora::ui::preview::Request{generation, resolved, "image/png",
                                                 aurora::ui::preview::Kind::Icon, target_px},
                    [weak_gate, key, cache_dir, versioned, generation](uint64_t returned,
                                                    aurora::ui::preview::Reply reply) {
                        const auto gate = weak_gate.lock();
                        if (!gate || returned != generation) return;
                        try {
                        if (getenv("AURORA_UI_TRACE"))
                            fprintf(stderr, "atlas: theme icon result status=%d size=%dx%d: %s\n",
                                    (int)reply.status, reply.width, reply.height, reply.message.c_str());
                        std::shared_ptr<Pixels> data;
                        {
                            std::lock_guard<std::mutex> lock(gate->mu);
                            const auto pending = gate->pending.find(key);
                            if (pending == gate->pending.end() || pending->second != generation) return;
                            gate->pending.erase(pending);
                            if (!gate->alive) return;
                            if (reply.status == aurora::ui::preview::Status::Ready &&
                                reply.width > 0 && reply.height > 0 && reply.width <= 128 &&
                                reply.height <= 128 && reply.rgba.size() ==
                                (size_t)reply.width * reply.height * 4 && gate->pixels.size() < 256) {
                                data = std::make_shared<Pixels>();
                                data->width = reply.width;
                                data->height = reply.height;
                                data->id = hash_key(key);
                                data->argb.resize((size_t)data->width * data->height);
                                for (size_t i = 0; i < data->argb.size(); ++i) {
                                    const uint8_t* p = reply.rgba.data() + i * 4;
                                    data->argb[i] = ((uint32_t)p[3] << 24) | ((uint32_t)p[0] << 16) |
                                                    ((uint32_t)p[1] << 8) | p[2];
                                }
                                gate->pixels.emplace(key, data);
                                // Keep the destructor's lifetime gate closed around the window
                                // closure so it cannot run after Atlas teardown.
                                if (gate->invalidate) gate->invalidate();
                            }
                        }
                        if (data) write_cache(cache_dir, versioned, *data);
                        } catch (...) {
                            std::lock_guard<std::mutex> lock(gate->mu);
                            const auto pending = gate->pending.find(key);
                            if (pending != gate->pending.end() && pending->second == generation)
                                gate->pending.erase(pending);
                        }
                    });
                bool still_wanted = false;
                {
                    std::lock_guard<std::mutex> lock(gate->mu);
                    const auto pending = gate->pending.find(key);
                    still_wanted = gate->alive && pending != gate->pending.end() &&
                                   pending->second == generation;
                }
                if (!still_wanted) provider->Cancel(generation);
                finish();
                } catch (...) {
                    finish();
                }
            });
            } catch (...) {
                std::lock_guard<std::mutex> lock(gate_->mu);
                const auto pending = gate_->pending.find(key);
                if (pending != gate_->pending.end() && pending->second == generation)
                    gate_->pending.erase(pending);
                attempted_.erase(key);
                done->store(true, std::memory_order_release);
                continue;
            }
            workers_.push_back(std::move(worker));
            ++active_workers;
        }

        // Resolve, read, and parse only the bounded SVG icon subset on workers. The render path
        // sees either an immutable parsed vector or the procedural fallback; it never opens or
        // parses a theme file.
        for (int row = std::max(0, first); row <= last && row < Count(); ++row) {
            const std::string file = theme_file(row);
            if (file.size() < 4 || file.compare(file.size() - 4, 4, ".svg") != 0) continue;
            const std::string key = vector_key(file);
            try { workers_.reserve(workers_.size() + 1); }
            catch (...) { continue; }
            {
                std::lock_guard<std::mutex> lock(gate_->mu);
                if (gate_->vectors.count(key) || gate_->pending.count(key) || attempted_.count(key) ||
                    gate_->pending.size() >= 8 || active_workers >= 8 || attempted_.size() >= 512 ||
                    !gate_->alive) continue;
                attempted_.insert(key);
            }
            const uint64_t generation = next_media_request_generation();
            {
                std::lock_guard<std::mutex> lock(gate_->mu);
                gate_->pending[key] = generation;
            }
            auto done = std::make_shared<std::atomic<bool>>(false);
            const auto gate = gate_;
            const std::string root = theme_root();
            Worker worker;
            worker.done = done;
            try {
            worker.thread = std::thread([gate, file, root, key, generation, done] {
                auto complete = [&](std::shared_ptr<const IconVectorData> data, uint64_t id) {
                    std::lock_guard<std::mutex> lock(gate->mu);
                    auto pending = gate->pending.find(key);
                    if (pending != gate->pending.end() && pending->second == generation) {
                        gate->pending.erase(pending);
                        if (gate->alive && data && gate->vectors.size() < 256) {
                            gate->vectors.emplace(key, Vector{std::move(data), id});
                            if (gate->invalidate) gate->invalidate();
                        }
                    }
                    done->store(true, std::memory_order_release);
                };
                try {
                char resolved_buf[PATH_MAX];
                if (!realpath(file.c_str(), resolved_buf)) { complete({}, 0); return; }
                const std::string resolved(resolved_buf);
                if (resolved.size() <= root.size() || resolved.compare(0, root.size(), root) != 0 ||
                    resolved[root.size()] != '/') { complete({}, 0); return; }
                const int fd = open(resolved.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
                if (fd < 0) { complete({}, 0); return; }
                struct stat st{};
                if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
                    st.st_size > (1 << 20)) {
                    close(fd);
                    complete({}, 0);
                    return;
                }
                std::string bytes;
                bytes.resize(static_cast<size_t>(st.st_size));
                size_t offset = 0;
                while (offset < bytes.size()) {
                    const ssize_t n = read(fd, &bytes[offset], bytes.size() - offset);
                    if (n <= 0) break;
                    offset += static_cast<size_t>(n);
                }
                close(fd);
                if (offset != bytes.size()) { complete({}, 0); return; }
                const std::string versioned = cache_key(resolved, 0);
                auto parsed = ParseIconVector(bytes);
                complete(std::move(parsed), hash_key(versioned));
                } catch (...) {
                    std::lock_guard<std::mutex> lock(gate->mu);
                    const auto pending = gate->pending.find(key);
                    if (pending != gate->pending.end() && pending->second == generation)
                        gate->pending.erase(pending);
                    done->store(true, std::memory_order_release);
                }
            });
            } catch (...) {
                std::lock_guard<std::mutex> lock(gate_->mu);
                const auto pending = gate_->pending.find(key);
                if (pending != gate_->pending.end() && pending->second == generation)
                    gate_->pending.erase(pending);
                attempted_.erase(key);
                done->store(true, std::memory_order_release);
                continue;
            }
            workers_.push_back(std::move(worker));
            ++active_workers;
        }
    }

private:
    void want_provider_columns(int first, int last) {
        std::string base;
        {
            std::lock_guard<std::mutex> lock(gate_->mu);
            if (!gate_->alive) return;
            base = gate_->directory_path;
        }
        if (base.empty()) return;
        std::vector<std::string> visible_paths;
        for (int row = std::max(0, first); row <= last && row < Count() && visible_paths.size() < 256; ++row) {
            std::string name = DirRows::Cell(row, 0).text;
            if (name.empty()) continue;
            if (name.back() == '/') name.pop_back();
            if (name.empty()) continue;
            visible_paths.push_back(base == "/" ? base + name : base + "/" + name);
        }
        if (visible_paths.empty()) return;

        for (const atlas::ProviderColumn& column : dispatcher_->ActiveColumns()) {
            const std::string col_key = column.key();
            uint64_t generation = 0;
            std::vector<std::string> batch = dispatcher_->PrepareBatch(col_key, visible_paths, &generation);
            if (batch.empty()) continue;
            try { workers_.reserve(workers_.size() + 1); }
            catch (...) {
                dispatcher_->CancelPending(col_key, generation, batch);
                continue;
            }
            auto done = std::make_shared<std::atomic<bool>>(false);
            const auto gate = gate_;
            const auto dispatcher = dispatcher_;
            Worker worker;
            worker.done = done;
            try {
                worker.thread = std::thread([gate, dispatcher, done, column, col_key, batch, generation] {
                    std::map<std::string, std::string> values;
                    try {
                        BusColumnTransport transport;
                        values = atlas::ColumnDispatcher::ExecuteBatch(transport, column, batch);
                    } catch (...) {
                        // Failed optional column lookups become visible "Unavailable" cells.
                    }
                    const bool updated = dispatcher->CompleteBatch(col_key, generation, batch, values);
                    if (updated) {
                        std::lock_guard<std::mutex> lock(gate->mu);
                        if (gate->alive && gate->invalidate) {
                            try { gate->invalidate(); } catch (...) {}
                        }
                    }
                    done->store(true, std::memory_order_release);
                });
                workers_.push_back(std::move(worker));
            } catch (...) {
                if (worker.thread.joinable()) worker.thread.join();
                dispatcher_->CancelPending(col_key, generation, batch);
            }
        }
    }
    static std::string cache_key(const std::string& file, int target_px) {
        struct stat st{};
        if (stat(file.c_str(), &st) == 0) {
            return file + "\n" + std::to_string((unsigned long long)st.st_dev) + ":" +
                   std::to_string((unsigned long long)st.st_ino) + ":" +
                   std::to_string((long long)st.st_size) + ":" +
                   std::to_string((long long)st.st_mtime) + ":" +
                   std::to_string((long long)st.st_mtim.tv_nsec) + ":" +
                   std::to_string((long long)st.st_ctime) + ":" +
                   std::to_string((long long)st.st_ctim.tv_nsec) + ":" +
                   std::to_string(target_px);
        }
        return file + "\nmissing:" + std::to_string(target_px);
    }

    static uint64_t hash_key(const std::string& value) {
        return aurora::ui::media_cache::Hash(value);
    }
    static std::string slot_key(const std::string& file, int target_px) {
        return file + "\nslot:" + std::to_string(target_px);
    }
    static std::string vector_key(const std::string& file) { return file + "\nvector"; }
    static bool cache_directory(const std::string& path) {
        return aurora::ui::media_cache::Directory(path);
    }
    std::string theme_root() const {
        std::lock_guard<std::mutex> lock(gate_->mu);
        return gate_->theme_root;
    }
    static std::shared_ptr<Pixels> read_cache(const std::string& cache_dir, const std::string& key,
                                             int max_edge) {
        return aurora::ui::media_cache::Read(cache_dir, key, max_edge);
    }
    static void write_cache(const std::string& cache_dir, const std::string& key, const Pixels& data) {
        aurora::ui::media_cache::Write(cache_dir, key, data, 128);
    }

    static ThemeIndex read_theme(const std::string& directory) {
        ThemeIndex index;
        char root_buf[PATH_MAX];
        if (!realpath(directory.c_str(), root_buf)) return index;
        index.root = root_buf;
        char index_buf[PATH_MAX];
        const std::string index_path = index.root + "/index.toml";
        if (!realpath(index_path.c_str(), index_buf)) return ThemeIndex{};
        const std::string canonical_index(index_buf);
        if (canonical_index.size() <= index.root.size() ||
            canonical_index.compare(0, index.root.size(), index.root) != 0 ||
            canonical_index[index.root.size()] != '/') return ThemeIndex{};
        std::ifstream in(canonical_index, std::ios::binary);
        if (!in) return ThemeIndex{};
        std::string bytes(65537, '\0');
        in.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        const auto count = in.gcount();
        if (in.bad() || count < 0 || count > 65536) return ThemeIndex{};
        bytes.resize(static_cast<size_t>(count));
        std::istringstream lines(bytes);
        std::string section, line;
        while (std::getline(lines, line)) {
            const size_t comment = line.find('#');
            if (comment != std::string::npos) line.resize(comment);
            auto trim = [](std::string s) {
                const size_t a = s.find_first_not_of(" \t\r\n\"");
                if (a == std::string::npos) return std::string();
                const size_t b = s.find_last_not_of(" \t\r\n\"");
                return s.substr(a, b - a + 1);
            };
            const size_t a = line.find('['), b = line.find(']');
            if (a != std::string::npos && b > a) { section = trim(line.substr(a + 1, b - a - 1)); continue; }
            const size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            const std::string key = trim(line.substr(0, eq)), value = trim(line.substr(eq + 1));
            if (key.empty() || value.empty()) continue;
            const bool supported_icon = (value.size() > 4 && value.substr(value.size() - 4) == ".png") ||
                                        (value.size() > 4 && value.substr(value.size() - 4) == ".svg");
            if (index.icons.size() < 512 && (section == "kinds" || section == "ext" || section == "mime") &&
                supported_icon &&
                value.find('/') == std::string::npos && value.find("..") == std::string::npos)
                index.icons[section + ":" + key] = value;
        }
        return index;
    }

    std::string theme_file(int row) const {
        std::string name = Cell(row, 0).text;
        const bool dir = !name.empty() && name.back() == '/';
        if (dir) name.pop_back();
        IconSpec base = IconFromName(name, dir);
        const char* kind = "generic";
        switch (base.kind) {
            case IconKind::Folder: kind = "folder"; break;
            case IconKind::Document: kind = "document"; break;
            case IconKind::Code: kind = "code"; break;
            case IconKind::Image: kind = "image"; break;
            case IconKind::Audio: kind = "audio"; break;
            case IconKind::Video: kind = "video"; break;
            case IconKind::Archive: kind = "archive"; break;
            case IconKind::Executable: kind = "executable"; break;
            default: break;
        }
        std::lock_guard<std::mutex> lock(gate_->mu);
        auto it = gate_->theme_icons.find(std::string("kinds:") + kind);
        if (const char* mime = image_mime(name)) {
            auto by_mime = gate_->theme_icons.find(std::string("mime:") + mime);
            if (by_mime != gate_->theme_icons.end()) it = by_mime;
        }
        const size_t dot = name.find_last_of('.');
        if (dot != std::string::npos && dot + 1 < name.size()) {
            auto ext = gate_->theme_icons.find("ext:" + name.substr(dot + 1));
            if (ext != gate_->theme_icons.end()) it = ext;
        }
        if (it == gate_->theme_icons.end() || gate_->theme_root.empty()) return {};
        // The manifest only accepts basenames. Symlink containment is checked by the preview
        // worker so resolving this path does not block the drawing thread.
        return gate_->theme_root + "/" + it->second;
    }

    aurora::ui::preview::Provider& provider_;
    std::shared_ptr<atlas::ColumnDispatcher> dispatcher_;
    std::shared_ptr<Gate> gate_ = std::make_shared<Gate>();
    std::string cache_dir_;
    std::set<std::string> attempted_;
    std::vector<Worker> workers_;
    int target_px_ = 48;
};

// Rows adapter presenting a live saved query from atlas::QueryViewModel inside ListView.
class QueryRows final : public Rows {
public:
    atlas::QueryViewModel& Model() { return model_; }
    const atlas::QueryViewModel& Model() const { return model_; }

    int Count() const override { return static_cast<int>(model_.Rows().size()); }
    int Columns() const override { return atlas::kQueryColCount; }

    ColumnSpec Column(int col) const override {
        ColumnSpec s;
        s.title = atlas::QueryViewModel::ColumnTitle(col);
        switch (col) {
            case atlas::kQueryColName:
                s.width = 200; s.min = 140; s.flex = 1.0f; break;
            case atlas::kQueryColAppVerb:
                s.width = 180; s.min = 120; s.visible_from = 560; break;
            case atlas::kQueryColPath:
                s.width = 240; s.min = 140; s.flex = 1.0f; s.visible_from = 760; break;
            case atlas::kQueryColTimestamp:
                s.width = 160; s.min = 110; s.align = Align::Right; s.visible_from = 600; break;
            case atlas::kQueryColExists:
                s.width = 76; s.min = 64; s.align = Align::Right; s.visible_from = 520; break;
            default:
                break;
        }
        return s;
    }

    float ColumnWidth(int col) const override { return Column(col).width; }
    std::string ColumnTitle(int col) const override { return Column(col).title; }

    CellValue Cell(int row, int col) const override {
        const auto& rows = model_.Rows();
        if (row < 0 || static_cast<size_t>(row) >= rows.size()) return {};
        return CellValue{CellState::Ready, atlas::QueryViewModel::CellText(rows[row], col)};
    }

    std::string Identity(int row) const override {
        const auto& rows = model_.Rows();
        if (row < 0 || static_cast<size_t>(row) >= rows.size()) return {};
        return rows[row].file;
    }

    int SortColumn() const override { return model_.SortColumn(); }
    bool SortAscending() const override { return model_.SortAscending(); }
    void Sort(int col, bool ascending) override { model_.Sort(col, ascending); }

private:
    atlas::QueryViewModel model_;
};

struct CopyStatus {
    bool cancelled = false;
    bool created = false;
    uint64_t bytes = 0;
    std::string error;
};

static CopyStatus remove_entry_at(int parent_fd, const char* name,
                                 const std::shared_ptr<std::atomic<bool>>& cancel);

struct AtlasFileOpResult {
    int done = 0;
    bool cancelled = false;
    bool copy_retained = false;
    std::string error;
};

struct AtlasRestoreResult {
    bool restored = false;
    bool cancelled = false;
    std::string error;
};

struct AtlasPasteResult {
    int done = 0;
    int moved = 0;
    int copied = 0;
    bool cancelled = false;
    std::string error;
    std::vector<std::string> remaining;
};

struct AtlasScopedFd {
    int value = -1;
    explicit AtlasScopedFd(int fd = -1) : value(fd) {}
    ~AtlasScopedFd() { if (value >= 0) close(value); }
    AtlasScopedFd(const AtlasScopedFd&) = delete;
    AtlasScopedFd& operator=(const AtlasScopedFd&) = delete;
};

static std::string atlas_stat_version(const struct stat& st) {
    return std::to_string(static_cast<uint64_t>(st.st_dev)) + ":" +
           std::to_string(static_cast<uint64_t>(st.st_ino)) + ":" +
           std::to_string(static_cast<int64_t>(st.st_size)) + ":" +
           std::to_string(static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000LL + st.st_mtim.tv_nsec) + ":" +
           std::to_string(static_cast<int64_t>(st.st_ctim.tv_sec) * 1000000000LL + st.st_ctim.tv_nsec);
}

static int rename_no_replace(const std::string& from, const std::string& to) {
#if defined(SYS_renameat2) && defined(RENAME_NOREPLACE)
    if (syscall(SYS_renameat2, AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) == 0)
        return 0;
    if (errno != ENOSYS && errno != EINVAL) return -1;
#endif
    // A check followed by rename is not a no-replace operation: another process can create the
    // destination between the two calls, and rename would silently destroy it. Linux has no
    // portable atomic replacement for renameat2(RENAME_NOREPLACE), especially for directories,
    // so preserve the file manager's no-clobber guarantee by refusing this move on old kernels.
    errno = ENOTSUP;
    return -1;
}

static int rename_no_replace_at(int from_dir, const char* from, int to_dir, const char* to) {
#if defined(SYS_renameat2) && defined(RENAME_NOREPLACE)
    if (syscall(SYS_renameat2, from_dir, from, to_dir, to, RENAME_NOREPLACE) == 0)
        return 0;
    if (errno != ENOSYS && errno != EINVAL) return -1;
#endif
    errno = ENOTSUP;
    return -1;
}

static bool write_trash_info_durable(int dir_fd, const std::string& record_name,
                                     const std::string& contents, std::string* why) {
    if (dir_fd < 0 || record_name.empty() || record_name == "." || record_name == ".." ||
        record_name.find('/') != std::string::npos) {
        if (why) *why = "invalid Trash record destination";
        return false;
    }
    int fd = -1;
    std::string temporary;
    for (unsigned suffix = 0; suffix < 10000; ++suffix) {
        temporary = ".aurora-trashinfo-" + std::to_string(getpid()) + "-" +
                    std::to_string(suffix);
        fd = openat(dir_fd, temporary.c_str(),
                    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd >= 0) break;
        if (errno != EEXIST) {
            if (why) *why = strerror(errno);
            return false;
        }
    }
    if (fd < 0) {
        if (why) *why = "cannot reserve a temporary Trash record";
        return false;
    }
    auto fail = [&](int error) {
        close(fd);
        unlinkat(dir_fd, temporary.c_str(), 0);
        if (why) *why = strerror(error);
        return false;
    };
    for (size_t offset = 0; offset < contents.size();) {
        const ssize_t n = write(fd, contents.data() + offset, contents.size() - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return fail(n == 0 ? EIO : errno);
        offset += static_cast<size_t>(n);
    }
    if (fsync(fd) != 0) return fail(errno);
    if (close(fd) != 0) {
        const int saved = errno;
        fd = -1;
        unlinkat(dir_fd, temporary.c_str(), 0);
        if (why) *why = strerror(saved);
        return false;
    }
    fd = -1;
    if (rename_no_replace_at(dir_fd, temporary.c_str(), dir_fd, record_name.c_str()) != 0) {
        const int saved = errno;
        unlinkat(dir_fd, temporary.c_str(), 0);
        if (why) *why = strerror(saved);
        return false;
    }
    const int synced = fsync(dir_fd);
    const int saved = errno;
    if (synced != 0) {
        if (why) *why = strerror(saved);
        return false;  // Do not move the source until the restore record is durable.
    }
    return true;
}

static std::string sync_trash_directory(int fd, const char* description) {
    if (fsync(fd) == 0) return {};
    return std::string("cannot sync ") + description + ": " + strerror(errno);
}

static std::string sync_parent_directory(const std::string& path, const char* description) {
    const size_t slash = path.find_last_of('/');
    const std::string parent = slash == std::string::npos ? "." :
                               slash == 0 ? "/" : path.substr(0, slash);
    const int fd = open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return std::string("cannot open ") + description + ": " + strerror(errno);
    const std::string error = sync_trash_directory(fd, description);
    close(fd);
    return error;
}

struct TrashLocation {
    std::string root;
    std::string files;
    std::string info;
};

static bool is_trash_files_path(const std::string& path) {
    return aurora::ui::trash_dirs::IsFilesPath(path);
}

static std::string absolute_existing_path(const std::string& path) {
    char resolved[PATH_MAX];
    if (realpath(path.c_str(), resolved)) return resolved;
    return {};
}

static bool path_is_at_or_below(const std::string& parent, const std::string& child) {
    if (parent.empty() || child.empty()) return false;
    if (parent == "/") return !child.empty() && child.front() == '/';
    return child == parent || (child.size() > parent.size() &&
        child.compare(0, parent.size(), parent) == 0 && child[parent.size()] == '/');
}

static std::vector<std::string> mount_roots_for(const std::string& source) {
    std::vector<std::pair<size_t, std::string>> matches;
    FILE* mounts = setmntent("/proc/self/mounts", "r");
    if (!mounts) return {};
    while (struct mntent* entry = getmntent(mounts)) {
        const std::string target = entry->mnt_dir ? entry->mnt_dir : "";
        if (target.empty() || target.front() != '/') continue;
        const std::string resolved = absolute_existing_path(target);
        if (resolved.empty()) continue;
        if (source == resolved || (source.size() > resolved.size() &&
            source.compare(0, resolved.size(), resolved) == 0 &&
            (resolved == "/" || source[resolved.size()] == '/'))) {
            matches.emplace_back(resolved.size(), resolved);
        }
    }
    endmntent(mounts);
    std::sort(matches.begin(), matches.end(), [](const auto& a, const auto& b) {
        return a.first > b.first;
    });
    std::vector<std::string> roots;
    for (const auto& item : matches)
        if (std::find(roots.begin(), roots.end(), item.second) == roots.end())
            roots.push_back(item.second);
    return roots;
}

static std::vector<TrashLocation> trash_locations_for(const std::string& source,
                                                       const std::string& user_trash) {
    std::vector<TrashLocation> locations;
    struct stat st {};
    const uid_t uid = getuid();
    for (const std::string& root : mount_roots_for(source)) {
        if (root == "/") continue; // the home filesystem already has the XDG Trash location
        const std::string shared = root + "/.Trash";
        const std::string uid_dir = root + "/.Trash-" + std::to_string(uid);
        std::string base;
        if (lstat(shared.c_str(), &st) == 0 && S_ISDIR(st.st_mode) &&
            (st.st_mode & S_ISVTX) && access(shared.c_str(), W_OK | X_OK) == 0) {
            base = shared + "/" + std::to_string(uid);
            if (lstat(base.c_str(), &st) == 0) {
                if (!S_ISDIR(st.st_mode) || st.st_uid != uid || (st.st_mode & 0077)) base.clear();
            } else if (errno != ENOENT || mkdir(base.c_str(), 0700) != 0) base.clear();
        } else if (lstat(uid_dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode) &&
                   st.st_uid == uid && !(st.st_mode & 0077) &&
                   access(uid_dir.c_str(), W_OK | X_OK) == 0) {
            base = uid_dir;
        } else if (errno == ENOENT && mkdir(uid_dir.c_str(), 0700) == 0) {
            base = uid_dir;
        }
        if (base.empty()) continue;
        const std::string files = base + "/files", info = base + "/info";
        if (mkdir(files.c_str(), 0700) != 0 && errno != EEXIST) continue;
        if (mkdir(info.c_str(), 0700) != 0 && errno != EEXIST) continue;
        if (lstat(files.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != uid ||
            (st.st_mode & 0077) || lstat(info.c_str(), &st) != 0 ||
            !S_ISDIR(st.st_mode) || st.st_uid != uid || (st.st_mode & 0077)) continue;
        locations.push_back(TrashLocation{base, files, info});
    }
    if (locations.empty()) {
        const std::string base = user_trash;
        if (::aurora::ui::trash_dirs::EnsurePrivate(base))
            locations.push_back(TrashLocation{base, base + "/files", base + "/info"});
    }
    return locations;
}

// Copy a file tree without handing an uninterruptible whole-file operation to the UI task. Regular
// files are copied in bounded chunks, directory walks check cancellation between entries, and
// symlinks are recreated as links rather than followed.
static CopyStatus copy_entry_at(int source_parent, const char* source_name,
                                int destination_parent, const char* destination_name,
                                const std::shared_ptr<std::atomic<bool>>& cancel,
                                const std::function<void(uint64_t)>& progress,
                                const struct stat* expected = nullptr,
                                const struct stat* excluded = nullptr) {
    CopyStatus out;
    auto stopped = [&] { return cancel && cancel->load(std::memory_order_acquire); };
    if (stopped()) { out.cancelled = true; return out; }
    struct stat st {};
    if (fstatat(source_parent, source_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        out.error = strerror(errno);
        return out;
    }
    if (expected && (expected->st_dev != st.st_dev || expected->st_ino != st.st_ino)) {
        out.error = "source changed before copying";
        return out;
    }
    // If a concurrent rename moves the destination parent under the source after the initial
    // containment check, never recurse into our own staging root.
    if (excluded && excluded->st_dev == st.st_dev && excluded->st_ino == st.st_ino)
        return out;
    if (S_ISLNK(st.st_mode)) {
        char target[PATH_MAX + 1];
        const ssize_t length = readlinkat(source_parent, source_name, target, PATH_MAX);
        if (length < 0) { out.error = strerror(errno); return out; }
        if (length == PATH_MAX) { out.error = "symbolic link target is too long"; return out; }
        target[length] = '\0';
        if (symlinkat(target, destination_parent, destination_name) != 0) {
            out.error = strerror(errno);
            return out;
        }
        out.created = true;
        const struct timespec times[2] = {st.st_atim, st.st_mtim};
        if (utimensat(destination_parent, destination_name, times, AT_SYMLINK_NOFOLLOW) != 0) {
            const int saved = errno;
            unlinkat(destination_parent, destination_name, 0);
            out.created = false;
            out.error = std::string("cannot preserve symlink timestamps: ") + strerror(saved);
        }
        return out;
    }
    if (S_ISDIR(st.st_mode)) {
        const int source_fd = openat(source_parent, source_name,
                                     O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (source_fd < 0) { out.error = std::string("cannot open source directory: ") + strerror(errno); return out; }
        struct stat opened {};
        if (fstat(source_fd, &opened) != 0) {
            const int saved = errno;
            close(source_fd);
            out.error = std::string("cannot inspect source directory: ") + strerror(saved);
            return out;
        }
        if (opened.st_dev != st.st_dev || opened.st_ino != st.st_ino) {
            close(source_fd);
            out.error = "source directory changed while copying";
            return out;
        }
        if (mkdirat(destination_parent, destination_name, 0700) != 0) {
            const int saved = errno;
            close(source_fd);
            out.error = strerror(saved);
            return out;
        }
        out.created = true;
        auto cleanup_partial = [&] {
            // Removal ignores the user's copy cancellation request so a half copied tree
            // does not become an orphan when Escape is pressed or a nested copy fails.
            (void)remove_entry_at(destination_parent, destination_name, {});
            out.created = false;
        };
        const int destination_fd = openat(destination_parent, destination_name,
                                          O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (destination_fd < 0) {
            const int saved = errno;
            close(source_fd);
            out.error = std::string("cannot open staged directory: ") + strerror(saved);
            cleanup_partial();
            return out;
        }
        struct stat excluded_root {};
        if (fstat(destination_fd, &excluded_root) != 0) {
            const int saved = errno;
            close(destination_fd);
            close(source_fd);
            out.error = std::string("cannot inspect staged directory: ") + strerror(saved);
            cleanup_partial();
            return out;
        }
        const int scan_fd = dup(source_fd);
        if (scan_fd < 0) {
            const int saved = errno;
            close(destination_fd);
            close(source_fd);
            out.error = strerror(saved);
            cleanup_partial();
            return out;
        }
        DIR* dir = fdopendir(scan_fd);
        if (!dir) {
            const int saved = errno;
            close(scan_fd);
            close(destination_fd);
            close(source_fd);
            out.error = strerror(saved);
            cleanup_partial();
            return out;
        }
        for (;;) {
            errno = 0;
            dirent* entry = readdir(dir);
            if (!entry) {
                if (errno != 0) out.error = strerror(errno);
                break;
            }
            if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
            if (stopped()) { out.cancelled = true; break; }
            CopyStatus part = copy_entry_at(source_fd, entry->d_name, destination_fd,
                                            entry->d_name, cancel, progress, nullptr,
                                            &excluded_root);
            out.bytes += part.bytes;
            if (part.cancelled || !part.error.empty()) {
                out.cancelled = part.cancelled;
                out.error = std::move(part.error);
                break;
            }
        }
        closedir(dir);
        if (!out.cancelled && out.error.empty()) {
            struct stat after_walk {};
            if (fstat(source_fd, &after_walk) != 0) {
                out.error = std::string("cannot verify source directory: ") + strerror(errno);
            } else if (after_walk.st_dev != opened.st_dev || after_walk.st_ino != opened.st_ino ||
                       after_walk.st_mtim.tv_sec != opened.st_mtim.tv_sec ||
                       after_walk.st_mtim.tv_nsec != opened.st_mtim.tv_nsec ||
                       after_walk.st_ctim.tv_sec != opened.st_ctim.tv_sec ||
                       after_walk.st_ctim.tv_nsec != opened.st_ctim.tv_nsec) {
                out.error = "source directory changed while copying";
            } else if (fchmod(destination_fd, st.st_mode & 07777) != 0) {
                out.error = strerror(errno);
            } else {
                const struct timespec times[2] = {st.st_atim, st.st_mtim};
                if (futimens(destination_fd, times) != 0)
                    out.error = std::string("cannot preserve directory timestamps: ") + strerror(errno);
            }
        }
        if (!out.cancelled && out.error.empty() && fsync(destination_fd) != 0)
            out.error = std::string("cannot sync copied directory: ") + strerror(errno);
        close(destination_fd);
        close(source_fd);
        if (out.cancelled || !out.error.empty()) cleanup_partial();
        return out;
    }
    if (!S_ISREG(st.st_mode)) { out.error = "unsupported special file"; return out; }

    const int source_fd = openat(source_parent, source_name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (source_fd < 0) { out.error = strerror(errno); return out; }
    struct stat opened {};
    if (fstat(source_fd, &opened) != 0) {
        const int saved = errno;
        close(source_fd);
        out.error = std::string("source changed while copying: ") + strerror(saved);
        return out;
    }
    if (!S_ISREG(opened.st_mode) || opened.st_dev != st.st_dev || opened.st_ino != st.st_ino) {
        close(source_fd);
        out.error = "source changed while copying";
        return out;
    }
    const int destination_fd = openat(destination_parent, destination_name,
                                      O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                                      st.st_mode & 0777);
    if (destination_fd < 0) {
        const int saved = errno;
        close(source_fd);
        out.error = strerror(saved);
        return out;
    }
    out.created = true;
    char buffer[64 * 1024];
    for (;;) {
        if (stopped()) { out.cancelled = true; break; }
        const ssize_t n = read(source_fd, buffer, sizeof buffer);
        if (n == 0) break;
        if (n < 0) { if (errno == EINTR) continue; out.error = strerror(errno); break; }
        for (ssize_t offset = 0; offset < n;) {
            if (stopped()) { out.cancelled = true; break; }
            const ssize_t written = write(destination_fd, buffer + offset, static_cast<size_t>(n - offset));
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) { out.error = strerror(errno); break; }
            offset += written;
            out.bytes += static_cast<uint64_t>(written);
        }
        if (progress && n > 0) progress(out.bytes);
        if (out.cancelled || !out.error.empty()) break;
    }
    if (out.error.empty() && !out.cancelled) {
        struct stat after_copy {};
        if (fstat(source_fd, &after_copy) != 0) {
            out.error = std::string("cannot verify source after copying: ") + strerror(errno);
        } else if (after_copy.st_size != opened.st_size ||
                   after_copy.st_mtim.tv_sec != opened.st_mtim.tv_sec ||
                   after_copy.st_mtim.tv_nsec != opened.st_mtim.tv_nsec ||
                   after_copy.st_ctim.tv_sec != opened.st_ctim.tv_sec ||
                   after_copy.st_ctim.tv_nsec != opened.st_ctim.tv_nsec ||
                   out.bytes != static_cast<uint64_t>(opened.st_size)) {
            out.error = "source changed while copying";
        }
    }
    if (out.error.empty() && !out.cancelled) {
        if (fchmod(destination_fd, st.st_mode & 07777) != 0) {
            out.error = strerror(errno);
        } else {
            const struct timespec times[2] = {st.st_atim, st.st_mtim};
            if (futimens(destination_fd, times) != 0)
                out.error = std::string("cannot preserve file timestamps: ") + strerror(errno);
        }
    }
    if (out.error.empty() && !out.cancelled && fsync(destination_fd) != 0)
        out.error = std::string("cannot sync copied file: ") + strerror(errno);
    if (close(destination_fd) != 0 && out.error.empty() && !out.cancelled)
        out.error = std::string("cannot close copied file: ") + strerror(errno);
    close(source_fd);
    if (out.cancelled || !out.error.empty()) {
        unlinkat(destination_parent, destination_name, 0);
        out.created = false;
    }
    return out;
}

static CopyStatus copy_tree(const std::string& from, const std::string& to,
                            const std::shared_ptr<std::atomic<bool>>& cancel,
                            const std::function<void(uint64_t)>& progress,
                            const struct stat* expected_source = nullptr) {
    CopyStatus out;
    auto split = [](const std::string& path, std::string* parent, std::string* leaf) {
        std::string clean = path;
        while (clean.size() > 1 && clean.back() == '/') clean.pop_back();
        const size_t slash = clean.find_last_of('/');
        *leaf = slash == std::string::npos ? clean : clean.substr(slash + 1);
        if (leaf->empty() || *leaf == "." || *leaf == "..") return false;
        *parent = slash == std::string::npos ? "." : slash == 0 ? "/" : clean.substr(0, slash);
        return true;
    };
    std::string source_parent_path, source_name, destination_parent_path, destination_name;
    if (!split(from, &source_parent_path, &source_name) ||
        !split(to, &destination_parent_path, &destination_name)) {
        out.error = "refusing to copy a filesystem root";
        return out;
    }
    const int source_parent = open(source_parent_path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (source_parent < 0) { out.error = std::string("cannot open source folder: ") + strerror(errno); return out; }
    const int destination_parent = open(destination_parent_path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (destination_parent < 0) {
        const int saved = errno;
        close(source_parent);
        out.error = std::string("cannot open destination folder: ") + strerror(saved);
        return out;
    }
    struct stat source_stat {};
    if (fstatat(source_parent, source_name.c_str(), &source_stat, AT_SYMLINK_NOFOLLOW) != 0) {
        const int saved = errno;
        close(destination_parent);
        close(source_parent);
        out.error = strerror(saved);
        return out;
    }
    if (expected_source && atlas_stat_version(source_stat) != atlas_stat_version(*expected_source)) {
        close(destination_parent);
        close(source_parent);
        out.error = "source changed before copying";
        return out;
    }
    if (S_ISDIR(source_stat.st_mode)) {
        const int source_dir = openat(source_parent, source_name.c_str(),
                                      O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (source_dir < 0) {
            const int saved = errno;
            close(destination_parent);
            close(source_parent);
            out.error = std::string("cannot open source directory: ") + strerror(saved);
            return out;
        }
        struct stat opened_source {}, opened_destination {}, resolved_source {}, resolved_destination {};
        const std::string source_root = absolute_existing_path(from);
        const std::string destination_root = absolute_existing_path(destination_parent_path);
        const bool inspected = fstat(source_dir, &opened_source) == 0 &&
            fstat(destination_parent, &opened_destination) == 0 &&
            !source_root.empty() && !destination_root.empty() &&
            stat(source_root.c_str(), &resolved_source) == 0 &&
            stat(destination_root.c_str(), &resolved_destination) == 0 &&
            opened_source.st_dev == resolved_source.st_dev && opened_source.st_ino == resolved_source.st_ino &&
            opened_destination.st_dev == resolved_destination.st_dev &&
            opened_destination.st_ino == resolved_destination.st_ino;
        close(source_dir);
        if (!inspected) {
            close(destination_parent);
            close(source_parent);
            out.error = "cannot verify directory copy paths";
            return out;
        }
        if (path_is_at_or_below(source_root, destination_root)) {
            close(destination_parent);
            close(source_parent);
            out.error = "cannot copy a folder into itself or one of its subfolders";
            return out;
        }
    }
    out = copy_entry_at(source_parent, source_name.c_str(), destination_parent,
                        destination_name.c_str(), cancel, progress, &source_stat);
    close(destination_parent);
    close(source_parent);
    return out;
}

static CopyStatus remove_entry_at(int parent_fd, const char* name,
                                  const std::shared_ptr<std::atomic<bool>>& cancel) {
    CopyStatus out;
    if (cancel && cancel->load(std::memory_order_acquire)) { out.cancelled = true; return out; }
    struct stat st {};
    if (fstatat(parent_fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        out.error = strerror(errno);
        return out;
    }
    if (!S_ISDIR(st.st_mode)) {
        if (unlinkat(parent_fd, name, 0) != 0) out.error = strerror(errno);
        return out;
    }
    const int child_fd = openat(parent_fd, name,
                                O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (child_fd < 0) { out.error = strerror(errno); return out; }
    struct stat opened {};
    if (fstat(child_fd, &opened) != 0) {
        const int saved = errno;
        close(child_fd);
        out.error = std::string("directory changed during removal: ") + strerror(saved);
        return out;
    }
    if (opened.st_dev != st.st_dev || opened.st_ino != st.st_ino) {
        close(child_fd);
        out.error = std::string("directory changed during removal: ") + strerror(EAGAIN);
        return out;
    }
    const int scan_fd = dup(child_fd);
    if (scan_fd < 0) {
        const int saved = errno;
        close(child_fd);
        out.error = strerror(saved);
        return out;
    }
    DIR* dir = fdopendir(scan_fd);
    if (!dir) {
        const int saved = errno;
        close(scan_fd);
        close(child_fd);
        out.error = strerror(saved);
        return out;
    }
    for (;;) {
        errno = 0;
        dirent* entry = readdir(dir);
        if (!entry) {
            if (errno != 0) out.error = strerror(errno);
            break;
        }
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        if (cancel && cancel->load(std::memory_order_acquire)) {
            out.cancelled = true;
            break;
        }
        CopyStatus part = remove_entry_at(child_fd, entry->d_name, cancel);
        if (part.cancelled || !part.error.empty()) { out = std::move(part); break; }
    }
    closedir(dir);
    if (!out.cancelled && out.error.empty()) {
        struct stat current {};
        if (fstatat(parent_fd, name, &current, AT_SYMLINK_NOFOLLOW) != 0) {
            const int saved = errno;
            out.error = std::string("directory changed during removal: ") + strerror(saved);
        } else if (current.st_dev != opened.st_dev || current.st_ino != opened.st_ino) {
            out.error = std::string("directory changed during removal: ") + strerror(EAGAIN);
        } else if (unlinkat(parent_fd, name, AT_REMOVEDIR) != 0) {
            out.error = strerror(errno);
        }
    }
    close(child_fd);
    return out;
}

static CopyStatus remove_tree(const std::string& path,
                              const std::shared_ptr<std::atomic<bool>>& cancel) {
    CopyStatus out;
    const size_t slash = path.find_last_of('/');
    const std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
    if (name.empty() || name == "." || name == "..") {
        out.error = "refusing to remove a filesystem root";
        return out;
    }
    const std::string parent = slash == 0 ? "/"
        : slash == std::string::npos ? "." : path.substr(0, slash);
    const int parent_fd = open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (parent_fd < 0) { out.error = strerror(errno); return out; }
    out = remove_entry_at(parent_fd, name.c_str(), cancel);
    close(parent_fd);
    return out;
}

int main() {
    // ---- the surface Atlas publishes -------------------------------------------------------------
    //
    // A descriptor is a claim about what the window OFFERS, not a map of where the pixels are.
    // Most of Atlas's verbs have no widget of their own -- open is Enter on the list, rename is F2
    // or a menu item, new folder is Ctrl+Shift+N, move to trash is Delete -- so the toolkit's
    // naming rule ("a node named act:<verb> is an action") is applied to a declaration tree of
    // the command set rather than to the layout tree. These are the verbs the context menu builds
    // and the key hook runs; a name here that no command implements, or a command added without
    // a name here, is the drift this tree must not have, so the two lists are edited together.
    //
    // What is deliberately NOT named: the toolbar's Back / Forward / Up are navigation, and
    // navigation is a location affordance rather than an action on the user's files -- naming
    // them would put three "verbs" in the shell header that only move Atlas's own history. The
    // sidebar, view-mode, sort, hidden-files and preview-pane controls are presentation preferences;
    // preview-frame is different because it performs a selected read-only media task and returns
    // the extracted frame. The surface contract still cannot describe a stateful toggle.
    //
    // Effects are Atlas's own classification, the one its context menu already uses (decision
    // 0009): open and copy-path observe (read); rename, new-folder and move-to-trash change the
    // filesystem (write). Trash is destructive in the menu's words, and the contract has three
    // effects with destructive mapping onto write -- which is the word published.
    //
    // Grants are the caller's claim and Atlas makes none: it is the session's own file manager,
    // not a manifest-composed app, and declaring "path:/" would be an access claim the controller
    // cannot police. The contract allows an empty list, and empty is the honest claim.
    Desc surface_tree = VStack({
        Label("Open").name("act:open=Open#read"),
        Label("Copy path").name("act:copy-path=Copy path#read"),
        Label("Rename").name("act:rename=Rename#write"),
        Label("New folder").name("act:new-folder=New folder#write"),
        Label("Move to trash").name("act:move-to-trash=Move to trash#write"),
        Label("Preview video frame").name("act:preview-frame=Preview video frame#read"),
    });

    // ---- who draws the chrome -------------------------------------------------------------------
    //
    // Atlas has a header band of its own (the 44 px toolbar below) and the shell draws a header
    // band from this descriptor, so a window that publishes AND draws its own chrome shows two.
    // shell_chrome is the app saying "the shell's band is mine; I will not draw one", and it is a
    // field of the descriptor rather than a command-line switch because it describes THIS window's
    // surface -- the same app can publish a chrome-less full-bleed surface and a chromed one.
    //
    // What the shell's band carries is the descriptor: app, title and the six actions. What is
    // therefore LOST when Atlas stops drawing its toolbar is everything else that row held -- the
    // filter field, the view menu (list/icons, sort, dotfiles), the preview toggle, the sidebar
    // toggle, and the visible Back / Forward / Up buttons. Navigation is not lost, only its
    // buttons: Alt+Left, Alt+Right, Alt+Up, Backspace, Ctrl+F and the folder list itself still
    // work, because those are key hooks and list behaviour rather than toolbar widgets. The
    // sidebar toggle and the view/sort controls have no key, so with the shell drawing the chrome
    // they are genuinely gone until a header is built that can carry them as actions -- the
    // contract cannot express a toggle with state today, which is why they are not verbs.
    //
    // The full in-window toolbar is the default: the shell action header has no controls for
    // filtering, view selection, preview, or navigation. ATLAS_SHELL_CHROME=1 opts into the
    // compact shell-owned header for comparison when those controls are not needed.
    SurfaceOpts surface_opts;
    surface_opts.shell_chrome = getenv("ATLAS_SHELL_CHROME") != nullptr;

    // AURORA_SURFACE_PATH says where the shell reads this window's surface. SurfaceJson owns the
    // bytes -- actions sorted by id, grants sorted, the escaping encoding/json uses -- so nothing
    // here reformats the result; a post-processing step would be a second encoder to keep in step.
    //
    // Published once, before the window exists and before anything is read, because every field is
    // about the app and its command set and none about the directory being shown: navigating does
    // not change the descriptor and must not rewrite it. The write is temp + rename, so a shell
    // watching the path sees one whole document and never half of one.
    //
    // The bytes are built even when no path is set, because the bus publish below carries the SAME
    // document: two encodings of one descriptor would be two claims about one app, and the drift
    // between them would only show up in a header nobody could explain.
    std::string surface_bytes, surface_why;
    const bool surface_ok =
        SurfaceJson(surface_tree, kAppId, "Atlas", {}, surface_opts, &surface_bytes, &surface_why);
    if (!surface_ok) fprintf(stderr, "atlas: surface: %s\n", surface_why.c_str());

    if (const char* path = getenv("AURORA_SURFACE_PATH"); surface_ok && path && *path) {
        const std::string tmp = std::string(path) + ".tmp";
        FILE* f = fopen(tmp.c_str(), "wb");
        if (!f) {
            fprintf(stderr, "atlas: cannot publish the surface: %s: %s\n", tmp.c_str(),
                    strerror(errno));
        } else {
            const size_t n = fwrite(surface_bytes.data(), 1, surface_bytes.size(), f);
            const bool closed = fclose(f) == 0;
            if (n != surface_bytes.size() || !closed || rename(tmp.c_str(), path) != 0) {
                fprintf(stderr, "atlas: cannot publish the surface: %s: %s\n", path,
                        strerror(errno));
                unlink(tmp.c_str());
            }
        }
    }

    // ---- the bus, and the same descriptor on it -----------------------------------------------
    //
    // Declared up here rather than beside the plumber for two reasons: it must outlive the window,
    // because the nodes' callbacks call it during Run(), and the descriptor has to be announced
    // before the first frame so the shell's relay has it by the time the window maps.
    //
    // surface.publish@v1 is the channel for an app with no manifest. The controller builds a
    // descriptor from a manifest with registry.describe@v1, and Atlas has none -- so Atlas states
    // its own, once, for the location-independent command set above.
    //
    // The payload is the canonical bytes re-parsed, not fields rebuilt by hand: the bus and the
    // file then carry one document, and the controller validates and re-canonicalises it on its
    // side anyway (contracts/surface, publish.go).
    //
    // A failure here is reported and survived. The file publish is untouched and still the path
    // the compositor tests read, and an app that refused to open because a relay was down would
    // be trading a working window for a missing header.
    BusClient bus;
    std::string surface_action_service;
    const bool bus_up = bus.Connect() == B_OK;
    if (!bus_up) {
        fprintf(stderr, "atlas: no bus; the menu offers local actions only\n");
    } else if (surface_ok) {
        Json descriptor;
        std::string parse_why;
        if (!Json::Parse(surface_bytes, &descriptor, &parse_why)) {
            // SurfaceJson emits JSON, so this is unreachable; naming it beats sending null.
            fprintf(stderr, "atlas: surface: cannot re-read the descriptor for the bus: %s\n",
                    parse_why.c_str());
        } else {
            Json payload = Json::MakeObject();
            payload.set("surface", descriptor);
            BusEnvelope req;
            req.kind = "request";
            req.to = "registry";        // what controllerd registers as; not its app id
            req.verb = "surface.publish@v1";
            req.payload = std::move(payload);
            BusEnvelope rep;
            // 2 s, the menu's budget. A relay that has not answered by then is a header that can
            // wait for the next start; startup must not stall on one.
            const status_t rc = bus.Call(req, &rep, 2000000);
            if (rc != B_OK) {
                const std::string why = rep.payload.getString("message", "");
                fprintf(stderr, "atlas: surface: the bus did not take the descriptor (%d)%s%s\n",
                        (int)rc, why.empty() ? "" : ": ", why.c_str());
            } else if (getenv("AURORA_UI_TRACE")) {
                fprintf(stderr, "atlas: surface.publish@v1 ok (%zu bytes)\n",
                        surface_bytes.size());
            }
            if (rc == B_OK)
                surface_action_service = rep.payload.getString("action_service", "");
        }
    }

    const char* d = getenv("ATLAS_DIR");
    std::string dir = d && *d ? d : (getenv("HOME") ? getenv("HOME") : "/");

    double readdir_ms = 0;

    // 960x640 is the design's first-run size (section 2.1), and it is a measured number rather
    // than a round one: it is what puts 24 rows of 24 px on screen with the 44 px toolbar, the
    // 26 px header and the 26 px status bar, which is the density the whole spec is derived
    // from. The 640x420 this opened at before showed eleven.
    int win_w = 960, win_h = 640;
    if (const char* sz = getenv("ATLAS_SIZE")) {
        int a = 0, b = 0;
        if (sscanf(sz, "%dx%d", &a, &b) == 2 && a >= 480 && b >= 320) { win_w = a; win_h = b; }
    }
    aurora::ui::preview::BusMediaProvider media_provider;
    std::vector<atlas::ProviderColumn> atlas_columns = load_atlas_columns();
    Window w("Atlas", win_w, win_h);
    AtlasRows rows(media_provider, std::move(atlas_columns));
    rows.SetInvalidate([&w] { w.InvalidateThreadsafe(); });
    int current_width = win_w, current_height = win_h;
    w.SetAppId(kAppId);   // the shell matches this app's surface descriptor by it
    if (const char* scheme = getenv("AURORA_UI_SCHEME"); scheme && strcmp(scheme, "light") == 0) {
        Env& e = w.env();
        e.light_scheme = true;
        e.fg = au_color{35, 38, 46, 255};
        e.dim = au_color{91, 97, 112, 255};
        e.dim3 = au_color{138, 144, 160, 255};
        e.accent = au_color{59, 130, 246, 255};
        e.accent_ink = au_color{255, 255, 255, 255};
        e.surface = au_color{237, 238, 241, 255};
        e.surface_hi = au_color{225, 227, 233, 255};
        e.content = au_color{252, 252, 253, 255};
        e.content_alt = au_color{247, 248, 250, 255};
        e.sidebar = au_color{242, 243, 246, 255};
        e.field = au_color{255, 255, 255, 255};
        e.hover = au_color{240, 241, 245, 255};
        e.hairline = au_color{201, 204, 214, 255};
        e.divider = au_color{227, 229, 235, 255};
        e.sel_unfocused = au_color{220, 224, 234, 255};
        e.focus_ring = au_color{59, 111, 224, 255};
        e.destructive = au_color{196, 59, 59, 255};
        e.warning = au_color{154, 101, 0, 255};
        e.success = au_color{46, 125, 50, 255};
    }
    if (!w.ok()) {
        fprintf(stderr, "atlas: no Wayland compositor reachable\n");
        return 2;
    }

    // Counts, written the way section 6.3 writes them: thousands grouped with a THIN SPACE
    // (U+2009) rather than a comma or a full space, because a comma is a decimal point in half
    // of Europe and a full space breaks the number in two when the line wraps.
    auto grouped = [](long long n) {
        std::string d = std::to_string(n), out;
        for (size_t i = 0; i < d.size(); i++) {
            if (i && (d.size() - i) % 3 == 0) out += "\u2009";
            out += d[i];
        }
        return out;
    };

    struct FolderViewMemory {
        int view = 0;
        int masonry_density = 0;
        int sort_column = 0;
        bool sort_ascending = true;
        bool manual = false;
        std::vector<std::string> manual_order;
        std::vector<std::string> selection;
        std::vector<float> list_column_deltas;
        std::string cursor;
        float scroll = 0;
        uint64_t last_used = 0;
    };
    constexpr size_t kMaxRememberedFolders = 256;
    constexpr size_t kMaxRememberedIdentities = 512;
    constexpr size_t kMaxRememberedIdentityBytes = 1024;
    uint64_t folder_view_clock = 0;
    State<int> selected(-1);
    State<int> view_mode(0); // 0 list, 1 icons, 2 Masonry
    State<int> masonry_density(0); // compact, comfortable, spacious
    State<std::string> path(dir);
    atlas::TabModel tabs(dir, 0);
    State<int> tab_rev(0);
    tab_rev.bind(&w);
    QueryRows query_rows;
    State<bool> query_mode(false);
    query_mode.bind(&w);
    State<int> query_selected(-1);
    query_selected.bind(&w);
    uint64_t query_generation = 0;
    std::map<std::string, FolderViewMemory> folder_views;
    std::function<std::string(const std::string&)> save_folder_view;
    std::function<bool(const std::string&)> restore_folder_view;
    std::function<std::string()> persist_folder_views;
    std::function<void()> reset_folder_scroll;
    // Places are part of Atlas's small per-user settings file. The built-in places are always
    // derived from the XDG directories and mounted media; bookmarks are the only persisted data.
    const std::string home_path = getenv("HOME") ? getenv("HOME") : "/";
    State<std::string> last_action(path.get() == home_path
        ? "Private Home · drop a folder from your desktop to browse it"
        : "");
    last_action.bind(&w);
    const std::string data_home = getenv("XDG_DATA_HOME") ? getenv("XDG_DATA_HOME")
                                                            : home_path + "/.local/share";
    const std::string trash_path = data_home + "/Trash/files";
    (void)mkdir(data_home.c_str(), 0700);
    (void)mkdir((data_home + "/Trash").c_str(), 0700);
    (void)mkdir(trash_path.c_str(), 0700);
    (void)mkdir((data_home + "/Trash/info").c_str(), 0700);
    const std::string config_home = getenv("XDG_CONFIG_HOME") ? getenv("XDG_CONFIG_HOME")
                                                                : home_path + "/.config";
    const std::string atlas_config = config_home + "/aurora";
    const bool shared_app_config = getenv("AURORA_APP_CONFIG_SHARED") != nullptr;
    const mode_t config_dir_mode = shared_app_config ? 0777 : 0700;
    const mode_t config_file_mode = shared_app_config ? 0666 : 0600;
    auto ensure_config_dirs = [&] {
        std::error_code create_error;
        std::filesystem::create_directories(config_home, create_error);
        if (create_error) return false;
        auto ensure_directory = [&](const std::string& path) {
            if (mkdir(path.c_str(), config_dir_mode) != 0 && errno != EEXIST) return false;
            const int fd = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
            if (fd < 0) return false; // refuse a symlink or non-directory config path
            const bool ok = !shared_app_config || fchmod(fd, config_dir_mode) == 0;
            close(fd);
            return ok;
        };
        return ensure_directory(config_home) && ensure_directory(atlas_config);
    };
    const std::string places_file = atlas_config + "/atlas-places.json";
    const std::string legacy_places_file = atlas_config + "/atlas-places.txt";
    const std::string folder_views_file = atlas_config + "/atlas-views.json";
    auto lock_config_directory = [&]() {
        const int fd = open(atlas_config.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) return -1;
        if (flock(fd, LOCK_EX) != 0) { close(fd); return -1; }
        return fd;
    };
    std::vector<std::string> saved_places;
    ConfigRead places_read = read_places_bounded(places_file, &saved_places);
    if (places_read == ConfigRead::Missing)
        (void)read_places_bounded(legacy_places_file, &saved_places);
    // The sidebar's tree source keeps Places flat and Filesystem expandable.
    std::vector<std::string> places_base = saved_places;
    PlacesTree places(home_path, trash_path, std::move(saved_places));
    auto save_places = [&]() -> std::string {
        if (!ensure_config_dirs()) return "cannot access the Atlas config directory";
        const int lock_fd = lock_config_directory();
        if (lock_fd < 0) return "cannot lock the Places settings";

        const std::vector<std::string> local = places.Bookmarks();
        std::vector<std::string> disk;
        ConfigRead disk_read = read_places_bounded(places_file, &disk);
        if (disk_read == ConfigRead::Missing)
            disk_read = read_places_bounded(legacy_places_file, &disk);
        // Do not turn a symlink, oversized, malformed, or otherwise unreadable shared state file
        // into an empty disk snapshot. Doing so would let this window erase another one's entries.
        if (disk_read == ConfigRead::Failed) {
            flock(lock_fd, LOCK_UN); close(lock_fd);
            return "existing Places settings are unreadable or invalid";
        }
        // Local deletions apply to the shared state; unrelated additions from other windows stay.
        std::vector<std::string> merged =
            ::aurora::ui::folder_state::MergeBookmarks(places_base, local, disk);

        const std::string temp = places_file + ".tmp";
        (void)unlink(temp.c_str()); // discard a stale or symlink temp left by an interrupted writer
        const int temp_fd = open(temp.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC | O_NOFOLLOW,
                                 config_file_mode);
        FILE* out = temp_fd >= 0 ? fdopen(temp_fd, "wb") : nullptr;
        if (!out) {
            if (temp_fd >= 0) close(temp_fd);
            (void)unlink(temp.c_str());
            const std::string error = std::string("cannot create Places settings: ") + strerror(errno);
            flock(lock_fd, LOCK_UN); close(lock_fd); return error;
        }
        (void)fchmod(fileno(out), config_file_mode);
        Json serialized_places = Json::MakeArray();
        constexpr size_t kMaxPlaces = 1024;
        constexpr size_t kMaxPlaceBytes = 4096;
        if (merged.size() > kMaxPlaces || std::any_of(merged.begin(), merged.end(),
                [&](const std::string& bookmark) {
                    return bookmark.empty() || bookmark.size() > kMaxPlaceBytes ||
                           bookmark.front() != '/' || bookmark.find('\0') != std::string::npos;
                })) {
            fclose(out);
            (void)unlink(temp.c_str());
            flock(lock_fd, LOCK_UN); close(lock_fd);
            return "Places settings exceed the supported path or entry limit";
        }
        for (const auto& bookmark : merged) serialized_places.push(Json::MakeString(bookmark));
        const std::string serialized = serialized_places.Dump() + "\n";
        if (serialized.size() > 1024 * 1024) {
            fclose(out);
            (void)unlink(temp.c_str());
            flock(lock_fd, LOCK_UN); close(lock_fd);
            return "Places settings exceed the 1 MiB size limit";
        }
        const bool written = fwrite(serialized.data(), 1, serialized.size(), out) == serialized.size();
        const bool flushed = fflush(out) == 0 && fsync(fileno(out)) == 0;
        const bool closed = fclose(out) == 0;
        int save_errno = errno;
        const bool renamed = written && flushed && closed &&
                             rename(temp.c_str(), places_file.c_str()) == 0;
        if (renamed) {
            (void)unlink(legacy_places_file.c_str());
            places_base = merged;
            places.SetBookmarks(std::move(merged));
        } else {
            if (written && flushed && closed) save_errno = errno;
            (void)unlink(temp.c_str());
        }
        flock(lock_fd, LOCK_UN);
        close(lock_fd);
        return renamed ? std::string() :
            std::string("cannot save Places settings: ") + strerror(save_errno);
    };
    State<std::string> place(dir);
    // Keep the Places sidebar in its design range (160..360 logical pixels) while retaining a
    // draggable divider. The remembered ratio supplies the preferred width; SplitOpts clamps it
    // to this range as the window grows or shrinks.
    State<float> sidebar(200.0f / (float)(win_w - 4));   // the split divides what is left after its 4 px divider
    Desc tree;                     // built below; `go` reveals into it, so it is named first
    bool revealing = false;         // the tree selecting a folder calls go, which reveals: once
    std::vector<std::string> history, forward;
    State<std::string> status(grouped(rows.Count()) + " items");
    State<std::string> filter("");
    State<bool> filter_open(false);
    State<bool> compact_filter(false), compact_filter_open(false);
    // What the three navigation buttons may do. A disabled button stays visible with its glyph
    // in the tertiary ink (6.9): the absence is shown, not hidden, so the toolbar does not
    // change shape as you walk a tree.
    State<bool> can_back(false), can_fwd(false);
    // "Up" is not a cell of its own: it is path != "/". Derived says that once, so navigating
    // cannot forget to update it -- the bug the manual set() at every navigation was waiting for.
    Derived<bool> can_up([](const std::string& p) { return p != "/"; }, path);
    // The location bar: Ctrl+L, or a click past the last breadcrumb segment. Separate from the
    // filter because they mean opposite things -- one narrows what you are looking at, the other
    // leaves for somewhere else -- and a single box that did both would have to guess which.
    State<std::string> path_text("");
    State<bool> path_edit(false);
    // Dotfiles. Off by default, as every file manager has it, and remembered only for the
    // session: a hidden-files toggle that persisted would surprise someone who turned it on to
    // look at one thing.
    State<bool> show_hidden(false);
    path_text.bind(&w);
    path_edit.bind(&w);
    show_hidden.bind(&w);
    status.bind(&w);
    filter.bind(&w);
    filter_open.bind(&w);
    compact_filter.bind(&w);
    compact_filter_open.bind(&w);
    path.bind(&w);
    selected.bind(&w);          // the list/icon cursor cell
    can_back.bind(&w);
    can_fwd.bind(&w);

    // The filter narrows as you type. It is not a search box and it does not open a mode: it is
    // one of the three distinct things docs/aurora-ui.md separates -- type-ahead moves the
    // selection, the filter narrows the listing, and a query opens its own window.
    auto refilter = [&](const std::string& f) {
        rows.SetFilter(f);
        selected.set(-1);
        status.set(f.empty() ? grouped(rows.Count()) + " items"
                             : grouped(rows.Count()) + " of " + grouped(rows.Total()) +
                                   " match \"" + f + "\"");
    };

    // `/` opens the filter and focuses it; Escape clears it, closes it, and gives the keyboard
    // back to the list. The bar is revealed rather than always present, which is what the
    // transition is for and also what keeps the chrome out of the way when it is not in use.
    auto close_filter = [&] {
        filter.set("");
        refilter("");
        filter_open.set(false);
        compact_filter_open.set(false);
        w.FocusNamed("files");
    };
    auto open_filter = [&] {
        filter_open.set(true);
        if (current_width < 720) compact_filter_open.set(true);
        w.FocusNamed("filter");
    };

    // Navigation. A directory's name comes back from readdir with a trailing slash (the list
    // appends it), so entering one is: strip the slash, join, re-open. The row source bumps its
    // generation on Open, which is what cancels the previous directory's outstanding lstats --
    // no token to forget to check.
    // Resolve "." and ".." and collapse repeated slashes, so a path typed or assembled by hand
    // is the same string as one navigated to. Without this /usr/bin/.. and /usr are different
    // places as far as the breadcrumb and the history are concerned.
    auto normalise = [](std::string p) {
        if (p.empty()) return std::string("/");
        std::vector<std::string> out;
        size_t i = 0;
        while (i < p.size()) {
            while (i < p.size() && p[i] == '/') i++;
            const size_t j = p.find('/', i);
            const std::string part =
                p.substr(i, j == std::string::npos ? std::string::npos : j - i);
            if (part == "..") { if (!out.empty()) out.pop_back(); }
            else if (!part.empty() && part != ".") out.push_back(part);
            if (j == std::string::npos) break;
            i = j;
        }
        std::string r;
        for (const std::string& seg : out) r += "/" + seg;
        return r.empty() ? std::string("/") : r;
    };
    auto folder_title = [&](const std::string& p) {
        const std::string home = getenv("HOME") ? getenv("HOME") : "/";
        if (p == home) return std::string("Home");
        if (p == "/") return std::string("Filesystem");
        const size_t slash = p.find_last_of('/');
        return slash == std::string::npos ? p : p.substr(slash + 1);
    };

    enum class Navigation { Open, Back, Forward, Refresh };
    Navigation pending_navigation = Navigation::Refresh;
    // The first successful directory scan is also the startup restore point. Later Refresh scans
    // must preserve live widget state instead of reapplying a stale snapshot from disk.
    bool initial_folder_view_pending = true;
    std::string pending_folder_view_save_warning;
    std::function<void(int)> after_refresh;
    std::function<void()> reset_selection, restore_selection;
    std::function<void(int)> refresh_selected_preview;
    std::function<void()> refresh_navigation_preview;
    DirectoryReader reader([&](uint64_t generation, DirectoryScan result) {
        auto scan = std::make_shared<DirectoryScan>(std::move(result));
        const auto is_current = reader.CurrentChecker();
        w.Defer([&, generation, scan, is_current] {
            if (!is_current(generation)) return;
            const Navigation navigation = pending_navigation;
            pending_navigation = Navigation::Refresh;
            auto done = std::move(after_refresh);
            after_refresh = {};
            const std::string to = scan->path;
            if (scan->error != 0) {
                status.set("Cannot open " + to + ": " + strerror(scan->error));
                if (done) done(scan->error);
            } else {
                if (navigation == Navigation::Back) {
                    history.pop_back();
                    forward.push_back(path.get());
                } else if (navigation == Navigation::Forward) {
                    forward.pop_back();
                    history.push_back(path.get());
                } else if (navigation == Navigation::Open && to != path.get()) {
                    history.push_back(path.get());
                    forward.clear();
                }
                readdir_ms = scan->elapsed_ms;
                const bool disk_update = scan->changed_on_disk;
                const size_t removed_from_disk = disk_update ? rows.MissingCount(*scan) : 0;
                rows.Commit(std::move(*scan));
                path.set(to);
                w.SetTitle(folder_title(to).c_str());
                const bool initial_folder_load = initial_folder_view_pending;
                initial_folder_view_pending = false;
                const Node* focused = w.focus();
                const bool file_view_had_focus =
                    focused && (focused->name == "files" || focused->name == "icons" ||
                                focused->name == "masonry");
                if (navigation == Navigation::Refresh) {
                    if (initial_folder_load && restore_folder_view)
                        (void)restore_folder_view(to);
                    restore_selection();
                    // A filesystem watcher refresh can keep the same selected identity while its
                    // contents changed. Selection restoration alone does not fire a selection
                    // callback, so an open Quick Look would otherwise keep showing stale text or
                    // pixels indefinitely.
                    if (refresh_selected_preview) refresh_selected_preview(selected.get());
                } else if (!restore_folder_view || !restore_folder_view(to)) {
                    reset_selection();
                    if (reset_folder_scroll) reset_folder_scroll();
                }
                // A folder navigation may reset or restore its own selection, but the previous
                // folder's Quick Look pixels are never valid for the new location. In particular,
                // releasing a host drop must not leave its preview visible after access is gone.
                if (navigation != Navigation::Refresh && refresh_navigation_preview)
                    refresh_navigation_preview();
                // Restoring a folder may replace the active collection (for example, list in the
                // parent and Masonry in this folder). Keep keyboard navigation in the file pane
                // when that pane owned focus, while leaving focus on the tree, path bar, or toolbar
                // when one of those initiated the navigation.
                if (navigation != Navigation::Refresh && file_view_had_focus) {
                    switch (view_mode.get()) {
                        case 1: w.FocusNamed("icons"); break;
                        case 2: w.FocusNamed("masonry"); break;
                        default: w.FocusNamed("files"); break;
                    }
                }
                if (removed_from_disk == 1) {
                    status.set("1 item removed from disk · " + grouped(rows.Count()) + " items");
                } else if (removed_from_disk > 1) {
                    status.set(grouped(static_cast<long long>(removed_from_disk)) +
                               " items removed from disk · " + grouped(rows.Count()) + " items");
                } else if (disk_update) {
                    status.set("Folder updated · " + grouped(rows.Count()) + " items");
                } else if (!done) {
                    status.set(grouped(rows.Count()) + " items");
                }
                if (done) done(0);
            }
            if (!pending_folder_view_save_warning.empty()) {
                const std::string current_status = status.get();
                status.set("Folder view settings not saved · " + pending_folder_view_save_warning +
                           (current_status.empty() ? "" : " · " + current_status));
                pending_folder_view_save_warning.clear();
            }
            // Restore the highlight on failure, or follow the newly committed path on success.
            if (tree && navigation != Navigation::Refresh && !revealing) {
                revealing = true;
                RevealInTree(tree, path.get());
                revealing = false;
            }
            can_back.set(!history.empty());
            can_fwd.set(!forward.empty());
            if (!query_mode.get() && tabs.Active().kind == atlas::TabKind::Folder) {
                tabs.Active().path = path.get();
                tabs.Active().history = history;
                tabs.Active().forward = forward;
                tabs.Active().view_mode = view_mode.get();
                tab_rev.set(tab_rev.get() + 1);
            }
            w.Invalidate();
        });
    });
    auto request = [&](const std::string& to, Navigation navigation) {
        if (query_mode.get()) {
            query_mode.set(false);
            tabs.Active().kind = atlas::TabKind::Folder;
            tabs.Active().path = to;
            tab_rev.set(tab_rev.get() + 1);
        }
        if (to != path.get() && save_folder_view)
            pending_folder_view_save_warning = save_folder_view(path.get());
        after_refresh = {};
        pending_navigation = navigation;
        status.set("Loading " + to + "…");
        reader.Request(to);
    };
    auto go = [&](const std::string& raw) {
        const std::string to = normalise(raw);
        if (!to.empty()) request(to, Navigation::Open);
    };
    auto refresh = [&](std::function<void(int)> done = {}) {
        // A file operation in the visible folder must not supersede pending navigation.
        if (pending_navigation != Navigation::Refresh) return;
        request(path.get(), Navigation::Refresh);
        after_refresh = std::move(done);
    };
    auto parent_of = [](const std::string& p) {
        if (p == "/" || p.empty()) return std::string("/");
        const size_t i = p.find_last_of('/');
        if (i == std::string::npos) return std::string("/");
        return i == 0 ? std::string("/") : p.substr(0, i);
    };

    // The context menu. Its shape is the plumber's (decision 0009): the default first and bold,
    // effects marked, destructive behind a separator, and a disabled item left visible with its
    // reason. The verbs come from registry.plumb@v1, so what the menu offers is what an
    // installed app's manifest actually claims -- Atlas does not know what a PNG can have done
    // to it, and should not.
    // Re-apply the dotfile rule and tell everything that counts rows. Selection is dropped
    // rather than remapped: the row a person had selected may not be in the list any more, and
    // keeping an index that now names a different file is how a Delete goes to the wrong place.
    auto apply_hidden = [&] {
        rows.SetShowHidden(show_hidden.get());
        selected.set(-1);
        status.set(grouped(rows.Count()) + " items");
        w.Invalidate();
    };

    // History changes only when the request that used it commits.
    auto go_back = [&] {
        if (!history.empty()) request(history.back(), Navigation::Back);
    };
    auto go_forward = [&] {
        if (!forward.empty()) request(forward.back(), Navigation::Forward);
    };

    // Opening it fills it with where you ARE and selects the lot, so typing replaces and
    // Backspace edits -- which is what makes it useful both for jumping somewhere unrelated and
    // for trimming a path by a segment.
    auto open_path_bar = [&] {
        path_text.set(path.get());
        path_edit.set(true);
        w.FocusNamed("pathbar");
    };

    // ---- the preview pane ----
    //
    // docs/aurora-ui.md section 2: the explorer links NO decoder for image, video, PDF or
    // archive, ever. Decoding an untrusted file is preview@v1 -- effect read, run in a domain
    // holding the file read-only -- and this pane asks for it rather than doing it.
    //
    // Plain text is the exception and it is a real one, not a loophole: rendering bytes with the
    // text stack we already use for filenames involves no parser and no library with a CVE
    // history. It is capped at 256 KiB and 2,000 lines, the caps porpoise uses, and the cap is
    // here because here is where the read happens.
    //
    // Everything else reports Unavailable WITH A REASON, which names the verb as the thing that
    // would supply it. A blank pane would imply the file has nothing to show.
    State<std::string> preview_text("");
    State<std::string> preview_head("");
    State<std::shared_ptr<const AtlasThumbnail>> preview_image(nullptr);
    State<bool> preview_video(false);
    State<float> video_frame_position(0.5f);
    State<float> video_duration(0.0f);
    State<std::string> video_frame_label("Frame position");
    preview_text.bind(&w);
    preview_head.bind(&w);
    preview_image.bind(&w);
    preview_video.bind(&w);
    video_frame_position.bind(&w);
    video_duration.bind(&w);
    video_frame_label.bind(&w);
    auto preview_node = Desc(std::make_shared<ThumbnailNode>(preview_image));
    auto quicklook_thumbnail_node = Desc(std::make_shared<ThumbnailNode>(preview_image));
    auto& thumbnail_provider = media_provider;
    struct PreviewCallbackGate { std::mutex mutex; bool alive = true; };
    auto preview_callback_gate = std::make_shared<PreviewCallbackGate>();
    // Keep decoding and pixel conversion on the provider worker; the completion below explicitly
    // defers only the final state update to the window loop.
    aurora::ui::preview::Selection preview_selection(thumbnail_provider);
    struct GalleryThumbRequest { std::string identity, version, key, mime; };
    struct MediaAuthorization { bool allowed = false; std::string path; };
    std::deque<GalleryThumbRequest> gallery_thumb_queue;
    std::map<uint64_t, std::string> gallery_thumb_active;
    std::set<std::string> gallery_thumb_requested;
    std::deque<std::string> gallery_thumb_requested_order;
    std::map<std::string, std::chrono::steady_clock::time_point> gallery_thumb_retry_after;
    uint64_t gallery_folder_generation = 0;
    size_t gallery_thumb_active_count = 0;
    std::string gallery_thumb_folder;
    auto forget_gallery_thumbnail_request = [&](const std::string& key) {
        gallery_thumb_requested.erase(key);
        gallery_thumb_requested_order.erase(
            std::remove(gallery_thumb_requested_order.begin(),
                        gallery_thumb_requested_order.end(), key),
            gallery_thumb_requested_order.end());
    };
    auto retry_gallery_thumbnail_later = [&](const std::string& key) {
        forget_gallery_thumbnail_request(key);
        gallery_thumb_retry_after[key] = std::chrono::steady_clock::now() +
                                         timing::kThumbnailRetry;
        while (gallery_thumb_retry_after.size() > 512)
            gallery_thumb_retry_after.erase(gallery_thumb_retry_after.begin());
    };
    const char* cache_home_env = getenv("XDG_CACHE_HOME");
    const std::string atlas_home = getenv("HOME") ? getenv("HOME") : "/";
    const std::string gallery_cache_dir = cache_home_env && *cache_home_env
        ? std::string(cache_home_env) + "/aurora/atlas/media"
        : atlas_home + "/.cache/aurora/atlas/media";
    std::function<void()> pump_gallery_thumbnails;
    pump_gallery_thumbnails = [&] {
        while (gallery_thumb_active_count < 2 && !gallery_thumb_queue.empty()) {
            GalleryThumbRequest item = std::move(gallery_thumb_queue.front());
            gallery_thumb_queue.pop_front();
            const uint64_t generation = next_media_request_generation();
            const uint64_t folder_generation = gallery_folder_generation;
            gallery_thumb_active[generation] = item.key;
            ++gallery_thumb_active_count;
            // Copy before constructing Task's other callback argument: its capture moves `item`,
            // and C++ does not order evaluation of those arguments. Capturing from item directly
            // could therefore authorize an empty path and silently suppress every gallery decode.
            const std::string authorization_identity = item.identity;
            Task(w, [identity = authorization_identity] {
                MediaAuthorization result;
                result.allowed = under_media(identity, &result.path);
                return result;
            }, [&gallery_thumb_active, &gallery_thumb_active_count, &gallery_folder_generation,
                &gallery_thumb_folder, path, &pump_gallery_thumbnails, &rows,
                &forget_gallery_thumbnail_request, &gallery_thumb_retry_after,
                &thumbnail_provider, generation, folder_generation, item = std::move(item),
                preview_callback_gate, gallery_cache_dir, &w,
                &retry_gallery_thumbnail_later](MediaAuthorization authorized) mutable {
                if (!gallery_thumb_active.count(generation)) return;
                if (folder_generation != gallery_folder_generation ||
                    path.get() != gallery_thumb_folder || !authorized.allowed) {
                    gallery_thumb_active.erase(generation);
                    if (gallery_thumb_active_count) --gallery_thumb_active_count;
                    pump_gallery_thumbnails();
                    return;
                }
                const std::string identity = item.identity;
                const std::string version = item.version;
                const bool video = video_mime(identity) != nullptr;
                const std::string cache_key = aurora::ui::media_cache::Key(
                    video ? "gallery-video-v1" : "gallery-image-v1", identity, version, 256);
                const std::string cache_dir = gallery_cache_dir;
                Task(w, [cache_key, cache_dir] {
                    return aurora::ui::media_cache::Read(cache_dir, cache_key, 256);
                }, [&gallery_thumb_active, &gallery_thumb_active_count, &gallery_folder_generation,
                    &gallery_thumb_folder, path, &pump_gallery_thumbnails, &rows,
                    &forget_gallery_thumbnail_request, &gallery_thumb_retry_after,
                    &retry_gallery_thumbnail_later, &thumbnail_provider, generation,
                    folder_generation, item = std::move(item), authorized = std::move(authorized),
                    cache_key, cache_dir, preview_callback_gate, &w, video](
                        std::shared_ptr<aurora::ui::media_cache::Image> cached) mutable {
                auto retire = [&gallery_thumb_active, &gallery_thumb_active_count,
                               &pump_gallery_thumbnails, generation] {
                    const bool was_active = gallery_thumb_active.erase(generation) != 0;
                    if (was_active && gallery_thumb_active_count) --gallery_thumb_active_count;
                    pump_gallery_thumbnails();
                };
                if (!gallery_thumb_active.count(generation)) return;
                if (folder_generation != gallery_folder_generation ||
                    path.get() != gallery_thumb_folder) { retire(); return; }
                if (cached && cached->width > 0 && cached->height > 0 &&
                    cached->width <= 256 && cached->height <= 256 &&
                    cached->argb.size() == (size_t)cached->width * cached->height) {
                    auto thumb = std::make_shared<RasterThumbnail>();
                    thumb->width = cached->width;
                    thumb->height = cached->height;
                    thumb->argb = std::move(cached->argb);
                    bool alive = false;
                    {
                        std::lock_guard<std::mutex> guard(preview_callback_gate->mutex);
                        alive = preview_callback_gate->alive;
                    }
                    if (!alive) { retire(); return; }
                    const bool was_active = gallery_thumb_active.erase(generation) != 0;
                    if (was_active && gallery_thumb_active_count) --gallery_thumb_active_count;
                    if (was_active && folder_generation == gallery_folder_generation &&
                        path.get() == gallery_thumb_folder) {
                        rows.SetThumbnail(item.identity, item.version, std::move(thumb));
                        forget_gallery_thumbnail_request(item.key);
                        gallery_thumb_retry_after.erase(item.key);
                    }
                    pump_gallery_thumbnails();
                    return;
                }
                thumbnail_provider.RequestPreview(
                    aurora::ui::preview::Request{generation, authorized.path, item.mime,
                                                 video ? aurora::ui::preview::Kind::Video
                                                       : aurora::ui::preview::Kind::Image},
                    [&w, &gallery_thumb_active, &gallery_thumb_active_count,
                     &gallery_folder_generation, &gallery_thumb_folder, path, &rows,
                     &forget_gallery_thumbnail_request, &gallery_thumb_retry_after,
                     &retry_gallery_thumbnail_later, &pump_gallery_thumbnails, generation,
                     folder_generation, item = std::move(item), cache_key, cache_dir,
                     preview_callback_gate, video](uint64_t returned,
                                                       aurora::ui::preview::Reply reply) mutable {
                    if (returned != generation) return;
                    std::unique_lock<std::mutex> lifetime(preview_callback_gate->mutex);
                    if (!preview_callback_gate->alive) return;
                    std::shared_ptr<const RasterThumbnail> thumb;
                    std::shared_ptr<aurora::ui::media_cache::Image> cache_image;
                    if (reply.status == aurora::ui::preview::Status::Ready &&
                        reply.width > 0 && reply.height > 0 && reply.width <= 256 &&
                        reply.height <= 256 && reply.rgba.size() ==
                            static_cast<size_t>(reply.width) *
                            static_cast<size_t>(reply.height) * 4) {
                        auto value = std::make_shared<RasterThumbnail>();
                        value->width = reply.width;
                        value->height = reply.height;
                        value->argb.resize((size_t)reply.width * reply.height);
                        cache_image = std::make_shared<aurora::ui::media_cache::Image>();
                        cache_image->width = reply.width;
                        cache_image->height = reply.height;
                        cache_image->id = aurora::ui::media_cache::Hash(cache_key);
                        cache_image->argb.resize(value->argb.size());
                        for (size_t i = 0, p = 0; i < value->argb.size(); ++i, p += 4) {
                            value->argb[i] = ((uint32_t)reply.rgba[p + 3] << 24) |
                                             ((uint32_t)reply.rgba[p] << 16) |
                                             ((uint32_t)reply.rgba[p + 1] << 8) |
                                             reply.rgba[p + 2];
                            cache_image->argb[i] = value->argb[i];
                        }
                        thumb = std::move(value);
                    }
                    const std::string request_key = item.key;
                    auto finish = [&w, &gallery_thumb_active, &gallery_thumb_active_count,
                                   &gallery_folder_generation, &gallery_thumb_folder, path, &rows,
                                   &forget_gallery_thumbnail_request, &gallery_thumb_retry_after,
                                   &retry_gallery_thumbnail_later, &pump_gallery_thumbnails,
                                   generation, folder_generation,
                                   identity = std::move(item.identity),
                                   version = std::move(item.version),
                                   request_key,
                                   preview_callback_gate](std::shared_ptr<const RasterThumbnail> result) mutable {
                        if (!preview_callback_gate->alive) return;
                        w.Defer([&gallery_thumb_active, &gallery_thumb_active_count,
                                 &gallery_folder_generation, &gallery_thumb_folder, path, &rows,
                                 &forget_gallery_thumbnail_request, &gallery_thumb_retry_after,
                                 &retry_gallery_thumbnail_later, &pump_gallery_thumbnails,
                                 generation, folder_generation, identity = std::move(identity),
                                 version = std::move(version), request_key,
                                 thumb = std::move(result),
                                 preview_callback_gate]() mutable {
                            std::lock_guard<std::mutex> guard(preview_callback_gate->mutex);
                            if (!preview_callback_gate->alive) return;
                            const bool was_active = gallery_thumb_active.erase(generation) != 0;
                            if (was_active && gallery_thumb_active_count) --gallery_thumb_active_count;
                            if (was_active && folder_generation == gallery_folder_generation &&
                                path.get() == gallery_thumb_folder && thumb) {
                                rows.SetThumbnail(identity, version, std::move(thumb));
                                forget_gallery_thumbnail_request(request_key);
                                gallery_thumb_retry_after.erase(request_key);
                            } else if (was_active && folder_generation == gallery_folder_generation &&
                                       path.get() == gallery_thumb_folder && !thumb) {
                                retry_gallery_thumbnail_later(request_key);
                            }
                            pump_gallery_thumbnails();
                        });
                    };
                    if (thumb && cache_image) {
                        Task(w, [cache_dir, cache_key, cache_image] {
                            aurora::ui::media_cache::Write(cache_dir, cache_key, *cache_image, 256);
                        }, [finish = std::move(finish), thumb = std::move(thumb)]() mutable {
                            finish(std::move(thumb));
                        });
                    } else {
                        finish(std::move(thumb));
                    }
                    lifetime.unlock();
                });
                });
            });
        }
    };
    int preview_row = -1;
    std::string preview_identity;
    std::string preview_version;
    std::atomic<uint64_t> preview_generation{0};
    std::atomic<uint64_t> preview_action_generation{0};

    auto looks_like_text = [](const char* buf, size_t n) {
        if (n == 0) return true;
        size_t odd = 0;
        for (size_t i = 0; i < n; i++) {
            const unsigned char c = (unsigned char)buf[i];
            if (c == 0) return false;                       // a NUL settles it
            if (c < 0x09 || (c > 0x0d && c < 0x20)) odd++;  // control bytes that are not whitespace
        }
        return odd * 100 < n * 5;    // under 5% odd bytes: a heuristic, and labelled as one
    };

    auto load_preview = [&](int row, double video_at_seconds = -1.0) {
        std::string name;
        std::string full;
        std::string identity;
        std::string version;
        bool dir = false;
        if (row >= 0) {
            name = rows.Cell(row, 0).text;
            dir = !name.empty() && name.back() == '/';
            if (dir) name.pop_back();
            const std::string base = path.get() == "/" ? "" : path.get();
            full = base + "/" + name;
            // A row number is only a position. Sorts and directory refreshes can place a different
            // file at the same index, and a file can change in place while keeping its path.
            // Bind the preview to the file identity and version so an old frame is never presented
            // as if it belonged to the newly selected item.
            identity = full;
            version = rows.ThumbnailVersion(row);
        }
        const bool same_preview = row >= 0 && preview_identity == identity &&
                                  preview_version == version;
        preview_row = row;
        preview_identity = std::move(identity);
        preview_version = std::move(version);
        preview_selection.Cancel();
        if (!same_preview) {
            preview_image.set(nullptr);
            preview_video.set(false);
            video_duration.set(0.0f);
            video_frame_position.set(0.5f);
            video_frame_label.set("Frame position");
        }
        const uint64_t generation = next_media_request_generation();
        preview_generation.store(generation, std::memory_order_release);
        if (row < 0) {
            preview_head.set("");
            preview_text.set("");
            return;
        }

        if (dir) {
            preview_head.set(name + "  (directory)");
            preview_text.set("A directory. Enter to open it.");
            return;
        }
        preview_head.set(name);
        preview_text.set("Reading preview…");
        const char* raster_mime = image_mime(full);
        const char* media_mime = video_mime(full);
        const bool pdf = !raster_mime && !media_mime && is_pdf_file(full);
        const bool video = media_mime != nullptr;
        const bool delegated_drop = is_drop_grant_path(full);
        if (raster_mime || pdf || video) {
            const std::string requested_mime = video ? media_mime : pdf ? "application/pdf" : raster_mime;
            preview_text.set("Checking the media location…");
            Task(w, [full, video] {
                MediaAuthorization result;
                result.allowed = video ? under_media(full, &result.path)
                                       : under_pictures(full, &result.path);
                return result;
            }, [&, generation, pdf, video, delegated_drop, video_at_seconds, full,
                requested_mime, preview_callback_gate]
               (MediaAuthorization authorized) {
                if (generation != preview_generation.load()) return;
                if (!authorized.allowed && !delegated_drop) {
                    preview_text.set(video
                        ? "Video preview is currently limited to files in ~/Pictures or ~/Videos."
                        : "Image and PDF preview is currently limited to files in ~/Pictures.");
                    if (video && generation == preview_action_generation.load(std::memory_order_acquire))
                        last_action.set("Video frame preview unavailable: this file is outside the allowed media folders");
                    return;
                }
                const std::string frame_request = video_at_seconds >= 0.0
                    ? " at " + video_timestamp(video_at_seconds)
                    : " near the middle";
                preview_text.set(delegated_drop
                    ? "Requesting isolated preview access for this dropped file…"
                    : video ? "Rendering a bounded video frame" + frame_request +
                                             " in the isolated FFmpeg service…"
                    : pdf ? "Rendering the first PDF page in the isolated preview service…"
                          : "Decoding a bounded thumbnail in the isolated image service…");
                preview_selection.Request(
                    aurora::ui::preview::Request{0,
                                                 delegated_drop ? full : authorized.path,
                                                 requested_mime,
                                                 video ? aurora::ui::preview::Kind::Video
                                                     : pdf ? aurora::ui::preview::Kind::Pdf
                                                           : aurora::ui::preview::Kind::Image,
                                                 256, video_at_seconds, delegated_drop},
                    [&, generation, pdf, video, video_at_seconds,
                     preview_callback_gate](uint64_t, aurora::ui::preview::Reply reply) mutable {
                        if (generation != preview_generation.load()) return;
                        std::shared_ptr<AtlasThumbnail> thumb;
                        std::string message;
                        if (reply.status != aurora::ui::preview::Status::Ready) {
                            message = "Thumbnail unavailable: " + reply.message;
                        } else if (reply.width <= 0 || reply.height <= 0 || reply.width > 256 ||
                                   reply.height > 256 || reply.rgba.size() !=
                                       static_cast<size_t>(reply.width) * reply.height * 4) {
                            message = "Thumbnail unavailable: the isolated service returned invalid pixels";
                        } else {
                            thumb = std::make_shared<AtlasThumbnail>();
                            thumb->width = reply.width;
                            thumb->height = reply.height;
                            thumb->argb.resize(static_cast<size_t>(reply.width) * reply.height);
                            for (size_t i = 0, p = 0; i < thumb->argb.size(); ++i, p += 4) {
                                thumb->argb[i] = ((uint32_t)reply.rgba[p + 3] << 24) |
                                                 ((uint32_t)reply.rgba[p] << 16) |
                                                 ((uint32_t)reply.rgba[p + 1] << 8) | reply.rgba[p + 2];
                            }
                            message = std::string(video ? "Isolated video frame · "
                                             : pdf ? "Isolated PDF page · " : "Isolated thumbnail · ") +
                                      std::to_string(reply.width) + " × " +
                                      std::to_string(reply.height);
                        }
                        const double duration = reply.duration_seconds;
                        const double frame_seconds = reply.frame_seconds;
                        const bool preview_ready = static_cast<bool>(thumb);
                        {
                            // Serialize enqueue against shutdown: once alive is cleared, no worker may
                            // call Defer through this window reference.
                            std::lock_guard<std::mutex> guard(preview_callback_gate->mutex);
                            if (!preview_callback_gate->alive ||
                                generation != preview_generation.load()) return;
                            w.Defer([&, generation, preview_callback_gate, thumb = std::move(thumb),
                                     message = std::move(message), video, duration, frame_seconds,
                                     preview_ready, requested_at = video_at_seconds]() mutable {
                                std::lock_guard<std::mutex> guard(preview_callback_gate->mutex);
                                if (!preview_callback_gate->alive ||
                                    generation != preview_generation.load()) return;
                                preview_image.set(std::move(thumb));
                                preview_text.set(message);
                                if (video && duration > 0.0) {
                                    video_duration.set(static_cast<float>(duration));
                                    // Keep the requested point under the user's thumb. FFmpeg may return
                                    // the preceding decoded frame (especially for sparse keyframes); that
                                    // is useful status, but must not make the timeline jump after a seek.
                                    const float position = requested_at >= 0.0
                                        ? static_cast<float>(requested_at / duration)
                                        : static_cast<float>(frame_seconds / duration);
                                    video_frame_position.set(std::clamp(position, 0.0f, 1.0f));
                                    const double selected_at = requested_at >= 0.0
                                        ? requested_at : frame_seconds;
                                    video_frame_label.set("Selected " + video_timestamp(selected_at) +
                                        " / " + video_timestamp(duration));
                                    if (requested_at >= 0.0 &&
                                        std::abs(frame_seconds - requested_at) >= 0.05) {
                                        preview_text.set(message + " · decoded " +
                                                         video_timestamp(frame_seconds));
                                    }
                                    preview_video.set(true);
                                    if (generation == preview_action_generation.load(std::memory_order_acquire)) {
                                        const double reported_at = requested_at >= 0.0
                                            ? requested_at : frame_seconds;
                                        last_action.set(preview_ready
                                            ? "Video frame ready at " + video_timestamp(reported_at)
                                            : "Video frame unavailable: " + message);
                                    }
                                }
                            });
                        }
                    });
            });
            return;
        }
        Task(w, [full, name, looks_like_text] {
            struct Result { std::string head, text; } result;
            struct stat st;
            if (lstat(full.c_str(), &st) != 0) {
                result.head = name + "  (unreadable)";
                result.text = std::string("Unavailable: cannot open (") + strerror(errno) + ")";
                return result;
            }
            result.head = name + "  (" + human(st.st_size) + ")";
            if (!S_ISREG(st.st_mode)) {
                result.text = "Unavailable: text preview is limited to regular files.";
                return result;
            }
            // Preview is an opportunistic read, not permission to open arbitrary filesystem
            // objects. O_NOFOLLOW and the identity check below prevent a replaced path or
            // symlink from redirecting this worker; O_NONBLOCK keeps a raced-in special file
            // from hanging the worker while open() waits for a peer.
            const int fd = open(full.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
            if (fd < 0) {
                result.text = std::string("Unavailable: cannot open (") + strerror(errno) + ")";
                return result;
            }
            struct stat opened {};
            if (fstat(fd, &opened) != 0 || !S_ISREG(opened.st_mode) ||
                opened.st_dev != st.st_dev || opened.st_ino != st.st_ino) {
                close(fd);
                result.text = "Unavailable: the file changed before its preview could be read.";
                return result;
            }
            static const size_t kCap = 256 * 1024;
            std::string buf;
            buf.reserve(kCap);
            char chunk[16 * 1024];
            int read_error = 0;
            while (buf.size() < kCap) {
                const size_t room = std::min(sizeof chunk, kCap - buf.size());
                const ssize_t n = read(fd, chunk, room);
                if (n == 0) break;
                if (n < 0) {
                    if (errno == EINTR) continue;
                    read_error = errno;
                    break;
                }
                buf.append(chunk, static_cast<size_t>(n));
            }
            close(fd);
            const size_t n = buf.size();
            if (read_error) {
                result.text = std::string("Unavailable: cannot read (") + strerror(read_error) + ")";
                return result;
            }
            if (!looks_like_text(buf.data(), std::min<size_t>(n, 1024))) {
                result.text =
                    "Unavailable: not text.\n\n"
                    "Previewing this type needs preview@v1 -- a verb that runs in a domain holding "
                    "the file read-only. Atlas links no image, video, PDF or archive decoder, so it "
                    "cannot and will not decode this itself.";
                return result;
            }
            size_t lines = 0, cut = buf.size();
            for (size_t i = 0; i < buf.size(); i++)
                if (buf[i] == '\n' && ++lines >= 2000) { cut = i; break; }
            if (cut < buf.size()) buf.resize(cut);
            if (n == kCap) buf += "\n\n[truncated at 256 KiB]";
            result.text = std::move(buf);
            return result;
        }, [&, generation](auto result) {
            if (generation != preview_generation.load()) return;
            preview_head.set(std::move(result.head));
            preview_text.set(std::move(result.text));
        });
    };
    place.bind(&w);
    sidebar.bind(&w);
    tree = (TreeView(&places, place)).name("places");
    const auto places_active = places.ActiveChecker();
    places.SetOnChange([&w, &tree, places_active] {
        w.Defer([&w, &tree, places_active] {
            if (places_active()) TreeInvalidate(w, tree);
        });
    });
    // Selecting in the sidebar navigates. That is single-click-to-navigate, which is what a
    // sidebar is for and what every explorer does there -- unlike the main pane, where a single
    // click selects and only a double-click opens. The two panes mean different things by a
    // click because the user means different things by them.
    OnTreeSelect(tree, [&](const std::string& id) {
        if (!revealing) go(id);
    });
    OnTreeActivate(tree, [&](const std::string& id) {
        if (!revealing) go(id);
    });
    State<bool> preview_open(false);
    State<bool> quicklook_open(false);
    State<bool> rename_confirm_open(false);
    State<std::string> rename_from(""), rename_to(""), rename_src(""), rename_dst("");
    view_mode.bind(&w);
    masonry_density.bind(&w);
    preview_open.bind(&w);
    refresh_navigation_preview = [&] {
        if (preview_open.get()) load_preview(selected.get());
    };
    refresh_selected_preview = [&](int row) {
        if (preview_open.get()) load_preview(row);
    };
    quicklook_open.bind(&w);
    rename_confirm_open.bind(&w);
    rename_from.bind(&w);
    rename_to.bind(&w);
    rename_src.bind(&w);
    rename_dst.bind(&w);
    // Tab advances through files while this pane owns focus. At either end, the view yields to
    // the window's focus order, which continues from this component.
    auto list = (ListView(&rows, selected, true)).name("files");
    ListIcons(list);   // a folder should look like a folder, not like a name with a slash
    auto icons = (IconView(&rows, selected, true)).name("icons");
    auto gallery = (MasonryView(&rows, selected, true)).name("masonry");
    OnGalleryVisibleRows(gallery, [&](const std::vector<int>& visible) {
        const std::string folder = path.get();
        if (gallery_thumb_folder != folder) {
            ++gallery_folder_generation;
            for (const auto& [generation, identity] : gallery_thumb_active) {
                (void)identity;
                thumbnail_provider.Cancel(generation);
            }
            gallery_thumb_active.clear();
            gallery_thumb_active_count = 0;
            gallery_thumb_queue.clear();
            gallery_thumb_requested.clear();
            gallery_thumb_requested_order.clear();
            gallery_thumb_retry_after.clear();
            gallery_thumb_folder = folder;
        }
        for (int row : visible) {
            const std::string identity = rows.Identity(row);
            const std::string version = rows.ThumbnailVersion(row);
            const auto cached_thumbnail = rows.Thumbnail(row);
            if (identity.empty() || version.empty() || cached_thumbnail) continue;
            const std::string request_key = identity + "\n" + version;
            const auto retry = gallery_thumb_retry_after.find(request_key);
            if (retry != gallery_thumb_retry_after.end()) {
                if (std::chrono::steady_clock::now() < retry->second) continue;
                gallery_thumb_retry_after.erase(retry);
            }
            if (gallery_thumb_requested.count(request_key)) continue;
            const char* mime = image_mime(identity);
            if (!mime) mime = video_mime(identity);
            if (!mime) continue;
            if (gallery_thumb_queue.size() >= 24) continue;
            gallery_thumb_requested.insert(request_key);
            gallery_thumb_requested_order.push_back(request_key);
            while (gallery_thumb_requested_order.size() > 512) {
                gallery_thumb_requested.erase(gallery_thumb_requested_order.front());
                gallery_thumb_requested_order.pop_front();
            }
            gallery_thumb_queue.push_back({identity, version, request_key, mime});
        }
        pump_gallery_thumbnails();
        // Only the requests started from this exact visible set survive the frame. If both
        // in-flight slots were occupied, the next draw will offer still-visible rows again.
        for (const GalleryThumbRequest& pending : gallery_thumb_queue)
            gallery_thumb_requested.erase(pending.key);
        gallery_thumb_queue.clear();
    });
    Derived<bool> list_mode([](int mode) { return mode == 0; }, view_mode);
    Derived<bool> gallery_mode([](int mode) { return mode == 2; }, view_mode);
    std::mutex identity_mutex;
    std::vector<std::string> selected_identities;
    std::string cursor_identity;
    auto remember_selection = [&](const std::vector<int>& chosen) {
        std::vector<std::string> ids;
        for (int row : chosen) {
            const std::string id = rows.Identity(row);
            if (!id.empty()) ids.push_back(id);
        }
        const int cursor = selected.get();
        const std::string cursor_id = rows.Identity(cursor);
        std::lock_guard<std::mutex> lock(identity_mutex);
        selected_identities = std::move(ids);
        cursor_identity = cursor_id;
    };
    restore_selection = [&] {
        std::vector<std::string> ids;
        std::string cursor_id;
        {
            std::lock_guard<std::mutex> lock(identity_mutex);
            ids = selected_identities;
            cursor_id = cursor_identity;
        }
        std::vector<int> restored;
        for (const std::string& id : ids) {
            const int row = rows.RowForIdentity(id);
            if (row >= 0) restored.push_back(row);
        }
        int cursor = rows.RowForIdentity(cursor_id);
        if (cursor < 0 && !restored.empty()) cursor = restored.front();
        {
            // A refresh may have removed the cursor or some selected files. Keep only identities
            // that still exist so a later Back/Forward or shutdown cannot resurrect stale state.
            std::vector<std::string> surviving;
            surviving.reserve(restored.size());
            for (int row : restored) surviving.push_back(rows.Identity(row));
            std::lock_guard<std::mutex> lock(identity_mutex);
            selected_identities = std::move(surviving);
            cursor_identity = cursor >= 0 ? rows.Identity(cursor) : std::string();
        }
        ListSetSelection(list, restored, cursor);
        IconsSetSelection(icons, restored, cursor);
        GallerySetSelection(gallery, restored, cursor);
        if (cursor >= 0) {
            switch (view_mode.get()) {
                case 1: IconsRevealRow(icons, cursor); break;
                case 2: GalleryRevealRow(gallery, cursor); break;
                default: ListRevealRow(list, cursor); break;
            }
        }
    };
    reset_selection = [&] {
        {
            std::lock_guard<std::mutex> lock(identity_mutex);
            selected_identities.clear();
            cursor_identity.clear();
        }
        ListSetCursor(list, -1);
        IconsClearSelection(icons);
        GalleryClearSelection(gallery);
    };
    reset_folder_scroll = [&] {
        ListSetScrollOffset(list, 0);
        IconsSetScrollOffset(icons, 0);
        GallerySetScrollOffset(gallery, 0);
    };
    persist_folder_views = [&]() -> std::string {
        if (!ensure_config_dirs()) return "cannot access the Atlas config directory";
        const int lock_fd = lock_config_directory();
        if (lock_fd < 0) return "cannot lock the folder view settings";
        const auto unlock = [&] {
            flock(lock_fd, LOCK_UN);
            close(lock_fd);
        };
        Json root = Json::MakeObject();
        Json local_folders = Json::MakeObject();
        Json prior_folders = Json::MakeObject();
        // A second Atlas window may have saved while this process was open. Load those records
        // under the same lock, then replace only folders this window has touched more recently.
        {
            std::string prior_bytes;
            const ConfigRead read = read_config_bounded(folder_views_file, 1024 * 1024, &prior_bytes);
            // Do not replace a state file we could not safely read: doing so would discard other
            // windows' folder records when merging an oversized, unreadable, or symlinked file.
            if (read == ConfigRead::Failed) {
                unlock();
                return "existing folder view settings are unreadable; they were left unchanged";
            }
            if (read == ConfigRead::Ready) {
                Json prior_root;
                if (!Json::Parse(prior_bytes, &prior_root) || !prior_root.isObject()) {
                    unlock();
                    return "existing folder view settings are malformed; they were left unchanged";
                }
                const Json* saved_folders = prior_root.get("folders");
                if (!saved_folders || !saved_folders->isObject()) {
                    unlock();
                    return "existing folder view settings have an invalid folders section; they were left unchanged";
                }
                for (const auto& entry : saved_folders->members())
                    prior_folders.set(entry.first, entry.second);
            }
        }
        for (const auto& entry : folder_views) {
            Json item = Json::MakeObject();
            item.set("view", Json::MakeInt(entry.second.view));
            item.set("density", Json::MakeInt(entry.second.masonry_density));
            item.set("sort_column", Json::MakeInt(entry.second.sort_column));
            item.set("sort_ascending", Json::MakeBool(entry.second.sort_ascending));
            item.set("manual", Json::MakeBool(entry.second.manual));
            item.set("scroll", Json::MakeDouble(entry.second.scroll));
            item.set("cursor", Json::MakeString(entry.second.cursor));
            item.set("last_used", Json::MakeInt(static_cast<long long>(entry.second.last_used)));
            Json selection = Json::MakeArray();
            for (const std::string& identity : entry.second.selection)
                selection.push(Json::MakeString(identity));
            item.set("selection", selection);
            Json order = Json::MakeArray();
            for (const std::string& identity : entry.second.manual_order) order.push(Json::MakeString(identity));
            item.set("manual_order", order);
            Json widths = Json::MakeArray();
            for (float delta : entry.second.list_column_deltas) widths.push(Json::MakeDouble(delta));
            item.set("list_column_deltas", widths);
            local_folders.set(entry.first, item);
        }
        Json folders = ::aurora::ui::folder_state::MergeRecent(
            local_folders, prior_folders, kMaxRememberedFolders, 900 * 1024);
        root.set("folders", folders);
        std::string bytes = root.Dump();
        const std::string temp = folder_views_file + ".tmp";
        (void)unlink(temp.c_str()); // stale temps are safe to discard while holding the directory lock
        const int temp_fd = open(temp.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC | O_NOFOLLOW,
                                 config_file_mode);
        FILE* out = temp_fd >= 0 ? fdopen(temp_fd, "wb") : nullptr;
        if (!out) {
            if (temp_fd >= 0) close(temp_fd);
            (void)unlink(temp.c_str());
            const std::string error = std::string("cannot create folder view settings: ") + strerror(errno);
            unlock();
            return error;
        }
        if (fchmod(fileno(out), config_file_mode) != 0) {
            const std::string error = std::string("cannot set folder view settings permissions: ") + strerror(errno);
            fclose(out);
            (void)unlink(temp.c_str());
            unlock();
            return error;
        }
        const bool written = fwrite(bytes.data(), 1, bytes.size(), out) == bytes.size();
        int save_errno = written ? 0 : (errno ? errno : EIO);
        const bool flushed = fflush(out) == 0 && fsync(fileno(out)) == 0;
        if (!flushed) save_errno = errno ? errno : EIO;
        const bool closed = fclose(out) == 0;
        if (!closed && save_errno == 0) save_errno = errno ? errno : EIO;
        if (!written || !flushed || !closed) {
            (void)unlink(temp.c_str());
            unlock();
            return std::string("cannot write folder view settings: ") + strerror(save_errno);
        }
        if (rename(temp.c_str(), folder_views_file.c_str()) != 0) {
            save_errno = errno;
            (void)unlink(temp.c_str());
            unlock();
            return std::string("cannot publish folder view settings: ") + strerror(save_errno);
        }
        unlock();
        return {};
    };
    {
        std::string bytes;
        if (read_config_bounded(folder_views_file, 1024 * 1024, &bytes) == ConfigRead::Ready) {
            Json root;
            if (Json::Parse(bytes, &root) && root.isObject()) {
                const Json* folders = root.get("folders");
                if (folders && folders->isObject()) {
                    for (const auto& entry : folders->members()) {
                        if (!entry.second.isObject() || entry.first.empty()) continue;
                        FolderViewMemory memory;
                        const Json* view = entry.second.get("view");
                        const Json* density = entry.second.get("density");
                        const Json* sort_column = entry.second.get("sort_column");
                        const Json* sort_ascending = entry.second.get("sort_ascending");
                        const Json* scroll = entry.second.get("scroll");
                        const Json* cursor = entry.second.get("cursor");
                        const Json* selection = entry.second.get("selection");
                        const Json* manual = entry.second.get("manual");
                        const Json* manual_order = entry.second.get("manual_order");
                        const Json* list_column_deltas = entry.second.get("list_column_deltas");
                        const Json* last_used = entry.second.get("last_used");
                        memory.view = view ? std::clamp((int)view->asInt(), 0, 2) : 0;
                        memory.masonry_density = density ? std::clamp((int)density->asInt(), 0, 2) : 0;
                        memory.sort_column = sort_column ? std::clamp((int)sort_column->asInt(), 0, 3) : 0;
                        memory.sort_ascending = !sort_ascending || sort_ascending->type() != Json::Bool ||
                                                sort_ascending->asBool();
                        memory.manual = manual && manual->type() == Json::Bool && manual->asBool();
                        memory.scroll = scroll ? std::clamp((float)scroll->asDouble(), 0.0f, 10000000.0f) : 0;
                        if (cursor && cursor->type() == Json::String) memory.cursor = cursor->asString();
                        if (last_used) {
                            const long long stamp = last_used->asInt();
                            memory.last_used = stamp > 0 ? static_cast<uint64_t>(stamp) : 0;
                            folder_view_clock = std::max(folder_view_clock, memory.last_used);
                        }
                        if (selection && selection->isArray()) {
                            for (const Json& identity : selection->items()) {
                                if (memory.selection.size() >= kMaxRememberedIdentities) break;
                                if (identity.type() == Json::String &&
                                    identity.asString().size() <= kMaxRememberedIdentityBytes)
                                    memory.selection.push_back(identity.asString());
                            }
                        }
                        if (manual_order && manual_order->isArray()) {
                            for (const Json& identity : manual_order->items()) {
                                if (memory.manual_order.size() + memory.selection.size() >=
                                    kMaxRememberedIdentities) break;
                                if (identity.type() == Json::String &&
                                    identity.asString().size() <= kMaxRememberedIdentityBytes)
                                    memory.manual_order.push_back(identity.asString());
                            }
                        }
                        if (list_column_deltas && list_column_deltas->isArray()) {
                            const size_t limit = std::min<size_t>(list_column_deltas->items().size(), 32);
                            for (size_t i = 0; i < limit; ++i) {
                                const Json& value = list_column_deltas->items()[i];
                                if (value.type() != Json::Double && value.type() != Json::Int) continue;
                                const double delta = value.asDouble();
                                if (std::isfinite(delta))
                                    memory.list_column_deltas.push_back(static_cast<float>(std::clamp(delta, -4096.0, 4096.0)));
                            }
                        }
                        folder_views.emplace(entry.first, std::move(memory));
                    }
                }
            }
        }
    }
    while (folder_views.size() > kMaxRememberedFolders) {
        auto oldest = std::min_element(folder_views.begin(), folder_views.end(),
            [](const auto& a, const auto& b) { return a.second.last_used < b.second.last_used; });
        if (oldest == folder_views.end()) break;
        folder_views.erase(oldest);
    }
    save_folder_view = [&](const std::string& folder) {
        FolderViewMemory memory;
        memory.view = view_mode.get();
        memory.masonry_density = masonry_density.get();
        memory.sort_column = rows.SortColumn() < 0 ? 0 : std::clamp(rows.SortColumn(), 0, 3);
        memory.sort_ascending = rows.SortAscending();
        memory.manual = rows.ManualOrderEnabled();
        memory.manual_order = rows.ManualOrder();
        {
            std::lock_guard<std::mutex> lock(identity_mutex);
            memory.selection = selected_identities;
            memory.cursor = cursor_identity;
        }
        auto trim_identities = [](std::vector<std::string>& values, size_t room) {
            if (values.size() > room) values.resize(room);
            values.erase(std::remove_if(values.begin(), values.end(), [](const std::string& value) {
                return value.size() > kMaxRememberedIdentityBytes;
            }), values.end());
        };
        trim_identities(memory.selection, kMaxRememberedIdentities);
        trim_identities(memory.manual_order,
                        kMaxRememberedIdentities - memory.selection.size());
        if (memory.cursor.size() > kMaxRememberedIdentityBytes) memory.cursor.clear();
        memory.scroll = memory.view == 0 ? ListScrollOffset(list)
            : memory.view == 1 ? IconsScrollOffset(icons) : GalleryScrollOffset(gallery);
        memory.list_column_deltas = ListColumnResizeDeltas(list);
        memory.last_used = folder_view_clock = folder_view_stamp(folder_view_clock);
        folder_views[folder] = std::move(memory);
        while (folder_views.size() > kMaxRememberedFolders) {
            auto oldest = std::min_element(folder_views.begin(), folder_views.end(),
                [](const auto& a, const auto& b) { return a.second.last_used < b.second.last_used; });
            if (oldest == folder_views.end()) break;
            folder_views.erase(oldest);
        }
        const std::string error = persist_folder_views ? persist_folder_views() :
            "folder view persistence is unavailable";
        if (!error.empty()) status.set("Folder view settings not saved · " + error);
        return error;
    };
    restore_folder_view = [&](const std::string& folder) {
        const auto it = folder_views.find(folder);
        if (it == folder_views.end()) {
            ListSetColumnResizeDeltas(list, {});
            rows.Sort(0, true);
            return false;
        }
        it->second.last_used = folder_view_clock = folder_view_stamp(folder_view_clock);
        view_mode.set(it->second.view);
        masonry_density.set(std::clamp(it->second.masonry_density, 0, 2));
        rows.Sort(std::clamp(it->second.sort_column, 0, 3), it->second.sort_ascending);
        if (it->second.manual) rows.SetManualOrder(it->second.manual_order);
        else rows.ClearManualOrder();
        GallerySetDensity(gallery, masonry_density.get());
        ListSetColumnResizeDeltas(list, it->second.list_column_deltas);
        {
            std::lock_guard<std::mutex> lock(identity_mutex);
            selected_identities = it->second.selection;
            cursor_identity = it->second.cursor;
        }
        restore_selection();
        if (it->second.view == 0) ListSetScrollOffset(list, it->second.scroll);
        else if (it->second.view == 1) IconsSetScrollOffset(icons, it->second.scroll);
        else GallerySetScrollOffset(gallery, it->second.scroll);
        return true;
    };
    OnListColumnResize(list, [&] { save_folder_view(path.get()); });
    OnListSort(list, [&] {
        restore_selection();
        save_folder_view(path.get());
    });
    std::shared_ptr<std::atomic<bool>> active_file_op;

    auto invoke_verb = [&](const std::string& app, const std::string& verb,
                           const std::string& input) {
        last_action.set("running " + verb + "…");
        Task(w, [app, verb, input] {
            BusClient client;
            if (client.Connect() != B_OK) return std::string("Failed: controller is unavailable");
            BusEnvelope req;
            req.kind = "request";
            req.to = "registry";
            req.verb = "registry.invoke@v1";
            Json payload = Json::MakeObject();
            payload.set("app", Json::MakeString(app));
            payload.set("verb", Json::MakeString(verb));
            payload.set("input", Json::MakeString(input));
            req.payload = std::move(payload);
            BusEnvelope rep;
            const status_t rc = client.Call(req, &rep, 60000000);
            if (rc != B_OK) {
                return std::string("Failed: ") + bus_failure_message(rep.payload, "request failed");
            }
            return std::string("completed ") + verb + " (" + app + ")";
        }, [&](std::string message) { last_action.set(std::move(message)); });
    };

    auto open_default = [&](const std::string& input) {
        last_action.set("finding an app…");
        Task(w, [input] {
            BusClient client;
            if (client.Connect() != B_OK) return std::string("Failed: controller is unavailable");
            auto call = [&](const char* verb, Json payload, BusEnvelope* rep) {
                BusEnvelope req;
                req.kind = "request";
                req.to = "registry";
                req.verb = verb;
                req.payload = std::move(payload);
                return client.Call(req, rep, 60000000);
            };
            Json selection = Json::MakeObject();
            selection.set("kind", Json::MakeString("path"));
            selection.set("value", Json::MakeString(input));
            Json query = Json::MakeObject();
            query.set("selection", std::move(selection));
            BusEnvelope choices;
            status_t rc = call("registry.plumb@v1", std::move(query), &choices);
            if (rc != B_OK)
                return std::string("Failed: ") + bus_failure_message(choices.payload, "could not find an app");
            const Json* candidates = choices.payload.get("candidates");
            if (!candidates || !candidates->isArray() || candidates->items().empty()) {
                const std::string why = choices.payload.getString("reason", "no app handles this file");
                return std::string("No app: ") + why;
            }
            const Json* chosen = nullptr;
            for (const Json& candidate : candidates->items()) {
                const Json* is_default = candidate.get("default");
                if (is_default && is_default->asBool()) { chosen = &candidate; break; }
            }
            if (!chosen && candidates->items().size() == 1) chosen = &candidates->items().front();
            if (!chosen) return std::string("Choose an app from the file's context menu");
            const std::string app = chosen->getString("app", "");
            const std::string verb = chosen->getString("verb", "");
            if (app.empty() || verb.empty()) return std::string("Failed: invalid app action");
            Json invoke = Json::MakeObject();
            invoke.set("app", Json::MakeString(app));
            invoke.set("verb", Json::MakeString(verb));
            invoke.set("input", Json::MakeString(input));
            BusEnvelope result;
            rc = call("registry.invoke@v1", std::move(invoke), &result);
            if (rc != B_OK) {
                return std::string("Failed: ") + bus_failure_message(result.payload, "request failed");
            }
            return std::string("opened with ") + app;
        }, [&](std::string message) { last_action.set(std::move(message)); });
    };

    OnTreeContext(tree, [&](const std::string& id, float x, float y) {
        const size_t slash = id.find_last_of('/');
        const std::string leaf = id.substr(slash == std::string::npos ? 0 : slash + 1);
        const bool root_place = places.Parent(id).empty();
        std::vector<MenuItem> items;
        items.push_back(MenuItem{"Open folder", "Enter", Effect::Read, true, true, false,
                                 [&, id] { w.Defer([&, id] { go(id); }); }});
        items.push_back(MenuItem{"Copy path", "", Effect::Read, true, false, false,
                                 [&, id] { w.RequestCopy(id); last_action.set("copied path"); }});
        if (places.IsBookmark(id)) {
            items.push_back(MenuItem{"Remove from Places", "", Effect::Write, true, false, false,
                                     [&, id] {
                                         if (places.RemoveBookmark(id)) {
                                             const std::string error = save_places();
                                             TreeInvalidate(w, tree);
                                             last_action.set(error.empty() ? "removed place"
                                                 : "removed place for this session; " + error);
                                         }
                                     }});
        }
        items.push_back(MenuItem{"Rename folder", "", Effect::Write, !root_place, false, false,
                                 [&, id, leaf, root_place] {
                                     if (root_place) return;
                                     const std::string parent = parent_of(id);
                                     w.Defer([&, id, parent, leaf] {
                                         // Reuse the file list editor so Escape, collision
                                         // checks and keyboard editing stay identical.
                                         request(parent, Navigation::Open);
                                         after_refresh = [&, id, leaf](int error) {
                                             if (error != 0) {
                                                 last_action.set("could not open that folder: " +
                                                                  std::string(strerror(error)));
                                                 return;
                                             }
                                             const std::string wanted = leaf + "/";
                                             for (int row = 0; row < rows.Count(); ++row) {
                                                 if (rows.Cell(row, 0).text != wanted) continue;
                                                 selected.set(row);
                                                 w.FocusNamed("files");
                                                 BeginListRename(list, row);
                                                 return;
                                             }
                                             last_action.set("folder no longer exists");
                                         };
                                     });
                                 }});
        w.Defer([&w, x, y, items = std::move(items)]() mutable {
            w.ShowMenu(x, y, std::move(items), 4000);
        });
    });

    // Enter or a double-click enters a directory; files run the plumber's default action.
    OnListActivate(list, [&](int row) {
        const std::string name = rows.Cell(row, 0).text;
        if (name.empty()) return;
        if (name.back() == '/') {
            const std::string leaf = name.substr(0, name.size() - 1);
            const std::string base = path.get() == "/" ? "" : path.get();
            go(base + "/" + leaf);
        } else {
            const std::string base = path.get() == "/" ? "" : path.get();
            open_default(base + "/" + name);
        }
    });

    OnIconsActivate(icons, [&](int row) {
        const std::string name = rows.Cell(row, 0).text;
        if (name.empty()) return;
        if (name.back() == '/') {
            const std::string leaf = name.substr(0, name.size() - 1);
            const std::string base = path.get() == "/" ? "" : path.get();
            go(base + "/" + leaf);
        } else {
            const std::string base = path.get() == "/" ? "" : path.get();
            open_default(base + "/" + name);
        }
    });

    OnGalleryActivate(gallery, [&](int row) {
        const std::string name = rows.Cell(row, 0).text;
        if (name.empty()) return;
        if (name.back() == '/') {
            const std::string leaf = name.substr(0, name.size() - 1);
            const std::string base = path.get() == "/" ? "" : path.get();
            go(base + "/" + leaf);
        } else {
            const std::string base = path.get() == "/" ? "" : path.get();
            open_default(base + "/" + name);
        }
    });

    // Rename, for real: rename(2) in the current directory. Returning false keeps the field
    // open, which is what a collision or a refusal from the filesystem should do.
    OnListSelect(list, [&](int row) {
        if (preview_open.get()) load_preview(row);
        if (getenv("ATLAS_REPORT"))
            printf("ATLAS preview open=%s head=\"%s\" bytes=%zu first=\"%.40s\"\n",
                   preview_open.get() ? "yes" : "no", preview_head.get().c_str(),
                   preview_text.get().size(), preview_text.get().c_str()),
                fflush(stdout);
    });
    // One place decides what the status bar says about a selection, so the two views cannot
    // disagree about it.
    auto report_selection = [&](const std::vector<int>& v) {
        const int n = rows.Count();
        if (v.empty()) {
            status.set(grouped(n) + " items");
            return;
        }
        // "1 of 33 selected \u00b7 4.2 KB", for one row as for several: a count of one is still
        // a count, and a status line that switched sentence shape at two would make the number
        // harder to find than it is to compute.
        off_t total = 0;
        for (int r : v) total += rows.RowSize(r);
        status.set(grouped((long long)v.size()) + " of " + grouped(n) + " selected \u00b7 " +
                   human(total));
    };
    OnIconsSelect(icons, [&](int row) {
        if (preview_open.get()) load_preview(row);
    });

    // The grid is a drag source and reports its selection, exactly like the list. A view that
    // could only do half of what the other does would make switching views a decision rather
    // than a preference.
    OnIconsDragPaths(icons, [&](int row) -> std::vector<std::string> {
        std::string name = rows.Cell(row, 0).text;
        if (name.empty()) return {};
        if (name.back() == '/') name.pop_back();
        const std::string base = path.get() == "/" ? "" : path.get();
        return {base + "/" + name};
    });
    OnGalleryDragPaths(gallery, [&](int row) -> std::vector<std::string> {
        std::string name = rows.Cell(row, 0).text;
        if (name.empty()) return {};
        if (name.back() == '/') name.pop_back();
        const std::string base = path.get() == "/" ? "" : path.get();
        return {base + "/" + name};
    });
    OnIconsSelectionChanged(icons, [&](const std::vector<int>& v) {
        remember_selection(v);
        report_selection(v);
    });
    OnGallerySelectionChanged(gallery, [&](const std::vector<int>& v) {
        remember_selection(v);
        report_selection(v);
        if (preview_open.get()) load_preview(selected.get());
    });

    // The status line says what is selected, because a multi-selection you cannot count is one
    // you cannot trust before pressing Delete.
    OnListSelectionChanged(list, [&](const std::vector<int>& v) {
        remember_selection(v);
        report_selection(v);
    });

    OnListRename(list, [&](int row, const std::string& to) -> bool {
        std::string from = rows.Cell(row, 0).text;
        if (!from.empty() && from.back() == '/') from.pop_back();
        if (to == from) return true;
        if (to.empty() || to == "." || to == ".." || to.find('/') != std::string::npos) {
            last_action.set("rename refused: enter a valid name");
            ListRenameNote(list, "Enter a valid name");
            return false;
        }
        const std::string base = path.get() == "/" ? "" : path.get();
        const std::string a = base + "/" + from, b = base + "/" + to;
        // Refuse rather than clobber: renaming onto an existing name would destroy it silently,
        // and rename(2) is happy to do that.
        struct stat st;
        if (lstat(b.c_str(), &st) == 0) {
            last_action.set("rename refused: \"" + to + "\" already exists");
            ListRenameNote(list, "Name already exists");
            return false;
        }
        if (!ListRenameNeedsConfirmation(list)) {
            if (rename_no_replace(a, b) != 0) {
                const std::string reason = strerror(errno);
                last_action.set("rename refused: " + reason);
                ListRenameNote(list, reason);
                return false;
            }
            last_action.set("renamed " + from + " → " + to);
            places.ForgetAll();
            TreeInvalidate(w, tree);
            refresh();
            return true;
        }
        rename_from.set(from);
        rename_to.set(to);
        rename_src.set(a);
        rename_dst.set(b);
        rename_confirm_open.set(true);
        return true;
    });

    // ---- deleting, which means the trash ---------------------------------------------------------
    //
    // Delete moves to the XDG trash (~/.local/share/Trash), it does not unlink. A file manager
    // that destroys on one keystroke is one people learn to be frightened of, and "are you
    // sure?" is a worse answer than "it is in the trash": a confirmation interrupts every
    // deletion to guard against the rare wrong one, while the trash costs nothing and undoes
    // all of them.
    //
    // The .trashinfo file is what makes it RECOVERABLE rather than merely hidden -- it records
    // where the file came from, and without it a restore has nowhere to go. It is written
    // BEFORE the move, so a crash in between leaves an orphaned info file (harmless) rather
    // than a trashed file nobody can put back.
    auto trash_dir = []() -> std::string {
        const char* data = getenv("XDG_DATA_HOME");
        const char* home = getenv("HOME");
        if (data && *data) return std::string(data) + "/Trash";
        return std::string(home ? home : "/tmp") + "/.local/share/Trash";
    };

    auto iso_now = [] {
        const time_t t = time(nullptr);
        struct tm tm {};
        localtime_r(&t, &tm);
        char buf[32];
        strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%S", &tm);
        return std::string(buf);
    };

    auto encode_trash_path = [](const std::string& raw) {
        static constexpr char hex[] = "0123456789ABCDEF";
        std::string encoded;
        for (unsigned char c : raw) {
            if (c == '%' || c == ' ' || c < 0x20 || c == 0x7f) {
                encoded.push_back('%');
                encoded.push_back(hex[c >> 4]);
                encoded.push_back(hex[c & 0x0f]);
            } else {
                encoded.push_back(static_cast<char>(c));
            }
        }
        return encoded;
    };

    auto to_trash = [&](std::vector<std::string> paths) {
        if (active_file_op) {
            last_action.set("a file operation is already running");
            return;
        }
        auto cancel = std::make_shared<std::atomic<bool>>(false);
        active_file_op = cancel;
        const std::string folder = path.get();
        const auto window_alive = w.lifetimeToken();
        const auto status_alive = last_action.aliveToken();
        last_action.set("Moving items to Trash… · Esc cancels cross-filesystem copies");
        Task(w,
        [&w, &last_action, folder, paths = std::move(paths), trash_dir, iso_now, encode_trash_path,
         cancel, window_alive, status_alive] {
        AtlasFileOpResult result;
        auto last_progress = std::chrono::steady_clock::now();
        auto publish_status = [&](std::string message) {
            if (!window_alive->load(std::memory_order_acquire) ||
                !status_alive->load(std::memory_order_acquire)) return;
            w.Defer([&last_action, status_alive, message = std::move(message)] {
                if (status_alive->load(std::memory_order_acquire)) last_action.set(message);
            });
        };
        auto report_progress = [&](uint64_t bytes) {
            const auto now = std::chrono::steady_clock::now();
            if (now - last_progress < timing::kFileProgressRefresh) return;
            last_progress = now;
            publish_status("Copying to Trash · current file " +
                           human(static_cast<off_t>(bytes)) + " · Esc cancels");
        };
        for (const std::string& from : paths) {
            if (cancel->load(std::memory_order_acquire)) { result.cancelled = true; break; }
            const std::vector<TrashLocation> targets = trash_locations_for(from, trash_dir());
            if (targets.empty()) {
                result.error = "cannot safely create or open the user's Trash directory";
                break;
            }
            const TrashLocation& target = targets.front();
            const std::string& files = target.files;
            const std::string& info = target.info;
            const bool local_trash = target.root != trash_dir();
            AtlasScopedFd files_dir(open(files.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
            AtlasScopedFd info_dir(open(info.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
            auto private_owned_directory = [](int fd) {
                struct stat directory_stat {};
                return fd >= 0 && fstat(fd, &directory_stat) == 0 &&
                    S_ISDIR(directory_stat.st_mode) && directory_stat.st_uid == getuid() &&
                    (directory_stat.st_mode & 0077) == 0;
            };
            if (!private_owned_directory(files_dir.value) || !private_owned_directory(info_dir.value)) {
                result.error = "Trash directories changed or are not private user-owned folders";
                continue;
            }
            const size_t slash = from.find_last_of('/');
            const std::string leaf = slash == std::string::npos ? from : from.substr(slash + 1);
            if (leaf.empty() || leaf == "." || leaf == "..") continue;
            const std::string source_parent_path = slash == std::string::npos ? "."
                : slash == 0 ? "/" : from.substr(0, slash);
            AtlasScopedFd source_parent(open(source_parent_path.c_str(),
                O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
            struct stat source_stat {};
            if (source_parent.value < 0 ||
                fstatat(source_parent.value, leaf.c_str(), &source_stat, AT_SYMLINK_NOFOLLOW) != 0) {
                result.error = "cannot safely inspect the item to move to Trash";
                continue;
            }
            // A name already in the trash does not overwrite what is there. Two files called
            // notes.txt deleted on two days must both be recoverable.
            std::string name = leaf;
            struct stat st {};
            auto occupied = [&] {
                return lstat((files + "/" + name).c_str(), &st) == 0 ||
                       lstat((info + "/" + name + ".trashinfo").c_str(), &st) == 0;
            };
            for (int n = 1; occupied() && n < 10000; n++)
                name = leaf + "." + std::to_string(n);
            if (occupied()) {
                result.error = "cannot find a free name for " + leaf;
                continue;
            }
            const std::string info_record = name + ".trashinfo";
            std::string info_source = from;
            if (local_trash) {
                const auto roots = mount_roots_for(from);
                if (roots.empty() || from.size() <= roots.front().size()) {
                    result.error = "cannot identify the source volume for its Trash record";
                    continue;
                }
                info_source = from.substr(roots.front().size() + (roots.front() == "/" ? 0 : 1));
            }
            const std::string encoded_path = encode_trash_path(info_source);
            const std::string info_contents = "[Trash Info]\nPath=" + encoded_path +
                "\nDeletionDate=" + iso_now() + "\n";
            std::string info_error;
            if (!write_trash_info_durable(info_dir.value, info_record, info_contents, &info_error)) {
                result.error = "cannot write a durable Trash record: " + info_error;
                continue;
            }
            if (rename_no_replace_at(source_parent.value, leaf.c_str(),
                                     files_dir.value, name.c_str()) != 0) {
                const int move_error = errno;
                if (move_error != EXDEV) {
                    unlinkat(info_dir.value, info_record.c_str(), 0); // no orphan for a failed move
                    result.error = strerror(move_error);
                    continue;
                }

                // A mounted volume cannot be renamed into the per-user Trash. Copy it into a
                // hidden staging name on the Trash filesystem first, then publish the completed
                // item under its final name. Only after that succeeds do we remove the original.
                // This keeps the source intact for copy failures and avoids exposing a half-copied
                // directory in the Trash view.
                std::string staging = "." + name + ".aurora-staging-" + std::to_string(getpid());
                struct stat staging_stat {};
                for (unsigned suffix = 0;
                     fstatat(files_dir.value, staging.c_str(), &staging_stat, AT_SYMLINK_NOFOLLOW) == 0 &&
                         suffix < 10000; ++suffix)
                    staging = "." + name + ".aurora-staging-" + std::to_string(getpid()) +
                              "-" + std::to_string(suffix + 1);
                if (fstatat(files_dir.value, staging.c_str(), &staging_stat, AT_SYMLINK_NOFOLLOW) == 0) {
                    result.error = "cannot reserve a temporary Trash name";
                    unlinkat(info_dir.value, info_record.c_str(), 0);
                    continue;
                }

                CopyStatus copied = copy_entry_at(source_parent.value, leaf.c_str(),
                    files_dir.value, staging.c_str(), cancel, report_progress, &source_stat);
                if (copied.cancelled || !copied.error.empty()) {
                    if (copied.created) (void)remove_entry_at(files_dir.value, staging.c_str(), {});
                    unlinkat(info_dir.value, info_record.c_str(), 0);
                    if (copied.cancelled) { result.cancelled = true; break; }
                    result.error = "cannot copy across filesystems: " + copied.error;
                    continue;
                }
                if (rename_no_replace_at(files_dir.value, staging.c_str(),
                                         files_dir.value, name.c_str()) != 0) {
                    const int saved = errno;
                    if (copied.created) (void)remove_entry_at(files_dir.value, staging.c_str(), {});
                    unlinkat(info_dir.value, info_record.c_str(), 0);
                    result.error = std::string("cannot finish the Trash copy: ") + strerror(saved);
                    continue;
                }

                const std::string publish_sync_error =
                    sync_trash_directory(files_dir.value, "the Trash files directory");
                if (!publish_sync_error.empty()) {
                    // The complete copy and its record exist, but do not remove the original
                    // until the destination entry is durable.
                    result.copy_retained = true;
                    result.error = "complete Trash copy retained; original remains; " + publish_sync_error;
                    result.done++;
                    break;
                }

                if (cancel->load(std::memory_order_acquire)) {
                    // Publication has completed, so preserve the complete copy and its restore
                    // record. Rolling it back is another recursive delete that can itself fail
                    // halfway; retaining both copies is the recoverable cancellation outcome.
                    result.copy_retained = true;
                    result.error = "complete Trash copy retained; original remains";
                    result.done++;
                    result.cancelled = true;
                    break;
                }
                publish_status("Removing originals · complete Trash copy is safe · Esc cancels");
                CopyStatus removed = remove_entry_at(source_parent.value, leaf.c_str(), cancel);
                const std::string source_sync_error =
                    sync_trash_directory(source_parent.value, "the source directory");
                if (removed.cancelled || !removed.error.empty()) {
                    // Keep the complete copy and its .trashinfo entry. The original may be only
                    // partly removable (for example, a read-only child); retaining both copies
                    // is safer than deleting the only complete one.
                    result.error = removed.cancelled
                        ? "a complete Trash copy is retained; the original may be partly present"
                        : "copied to Trash, but could not remove the original: " + removed.error;
                    if (!source_sync_error.empty()) result.error += "; " + source_sync_error;
                    result.copy_retained = true;
                    result.cancelled = removed.cancelled;
                    result.done++;
                    break;
                }
                if (!source_sync_error.empty()) {
                    result.copy_retained = true;
                    result.error = "Trash copy is complete; source removal may reappear after a crash; " +
                                   source_sync_error;
                    result.done++;
                    break;
                }
            } else {
                const std::string destination_sync_error =
                    sync_trash_directory(files_dir.value, "the Trash files directory");
                const std::string source_sync_error =
                    sync_trash_directory(source_parent.value, "the source directory");
                if (!destination_sync_error.empty() || !source_sync_error.empty()) {
                    result.done++;
                    result.error = !destination_sync_error.empty()
                        ? destination_sync_error : source_sync_error;
                    continue;
                }
            }
            result.done++;
        }
        return result;
        },
        [&, folder, cancel](AtlasFileOpResult result) {
        if (active_file_op == cancel) active_file_op.reset();
        std::string msg;
        if (result.done) {
            msg = std::string(result.copy_retained ? "copied " : "moved ") +
                  std::to_string(result.done) +
                  (result.done == 1 ? " item" : " items") + " to the trash";
            if (path.get() == folder) refresh();
        }
        if (result.cancelled) msg += (msg.empty() ? "" : "; ") + std::string("Trash operation cancelled");
        if (!result.error.empty())
            msg += (msg.empty() ? "" : "; ") +
                   (result.cancelled || result.done > 0 ? result.error : "refused: " + result.error);
        if (!msg.empty()) last_action.set(msg);
        w.Invalidate();
        },
        [&, folder, cancel](std::exception_ptr error) {
            if (active_file_op == cancel) active_file_op.reset();
            if (path.get() == folder) refresh(); // the worker may have made partial progress
            last_action.set("Trash operation failed: " + task_error_message(error));
            w.Invalidate();
        });
    };

    // Restore is the other half of Trash: the original absolute path is read only from the
    // matching .trashinfo record, never guessed from the visible filename. The copy fallback
    // covers removable volumes whose Trash directory lives on another filesystem.
    auto restore_from_trash = [](
        const std::string& stored, const std::shared_ptr<std::atomic<bool>>& cancel,
        const std::function<void(uint64_t)>& progress) -> AtlasRestoreResult {
        auto refuse = [](std::string why) { return AtlasRestoreResult{false, false, std::move(why)}; };
        struct ScopedFd {
            int value;
            explicit ScopedFd(int fd = -1) : value(fd) {}
            ~ScopedFd() { if (value >= 0) close(value); }
            ScopedFd(const ScopedFd&) = delete;
            ScopedFd& operator=(const ScopedFd&) = delete;
        };
        const size_t files_slash = stored.find_last_of('/');
        if (files_slash == std::string::npos) return refuse("the selected item is not in Trash");
        const std::string files = stored.substr(0, files_slash);
        if (!is_trash_files_path(files))
            return refuse("the selected item is not directly inside Trash");
        const size_t files_leaf = files.find_last_of('/');
        if (files_leaf == std::string::npos || files.substr(files_leaf + 1) != "files")
            return refuse("the selected item is not directly inside Trash");
        const std::string base = files.substr(0, files_leaf);
        const size_t slash = stored.find_last_of('/');
        if (slash == std::string::npos || stored.substr(0, slash) != files || slash + 1 == stored.size())
            return refuse("the selected item is not directly inside Trash");
        const std::string name = stored.substr(slash + 1);
        if (name == "." || name == ".." || name.find('/') != std::string::npos)
            return refuse("the selected item has an invalid Trash name");

        // Pin the validated Trash directory, its files and its records before reading or moving
        // anything. A rename of one of these paths cannot redirect the later operations.
        ScopedFd trash_fd(open(base.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        if (trash_fd.value < 0) return refuse(std::string("cannot open Trash: ") + strerror(errno));
        ScopedFd files_fd(openat(trash_fd.value, "files", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        if (files_fd.value < 0) return refuse(std::string("cannot open Trash files: ") + strerror(errno));
        ScopedFd info_fd(openat(trash_fd.value, "info", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        if (info_fd.value < 0) return refuse(std::string("cannot open Trash records: ") + strerror(errno));
        const std::string record_name = name + ".trashinfo";
        ScopedFd metadata_fd(openat(info_fd.value, record_name.c_str(),
                                    O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
        if (metadata_fd.value < 0) return refuse("Trash has no readable restore record for this item");
        struct stat metadata_stat {};
        if (fstat(metadata_fd.value, &metadata_stat) != 0 || !S_ISREG(metadata_stat.st_mode))
            return refuse("the Trash restore record is not a regular file");
        std::string metadata_text;
        char metadata_buffer[4096];
        for (;;) {
            const ssize_t n = read(metadata_fd.value, metadata_buffer, sizeof metadata_buffer);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) return refuse(std::string("cannot read Trash restore record: ") + strerror(errno));
            if (n == 0) break;
            if (metadata_text.size() + static_cast<size_t>(n) > 65536)
                return refuse("the Trash restore record is too large");
            metadata_text.append(metadata_buffer, static_cast<size_t>(n));
        }
        std::istringstream metadata(metadata_text);
        std::string encoded, line;
        bool in_trash_info = false;
        bool found_trash_info = false;
        bool found_path = false;
        while (std::getline(metadata, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            if (line.front() == '[' && line.back() == ']') {
                in_trash_info = line == "[Trash Info]";
                if (in_trash_info) {
                    if (found_trash_info)
                        return refuse("the Trash restore record has duplicate Trash Info sections");
                    found_trash_info = true;
                }
                continue;
            }
            if (!in_trash_info || line.rfind("Path=", 0) != 0) continue;
            if (found_path) return refuse("the Trash restore record has duplicate original paths");
            encoded = line.substr(5);
            found_path = true;
        }
        if (!found_trash_info || !found_path || encoded.empty())
            return refuse("the Trash restore record has no valid original path");

        auto hex = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        std::string recorded_path;
        for (size_t i = 0; i < encoded.size(); ++i) {
            if (encoded[i] != '%') {
                recorded_path.push_back(encoded[i]);
                continue;
            }
            if (i + 2 >= encoded.size() || hex(encoded[i + 1]) < 0 || hex(encoded[i + 2]) < 0)
                return refuse("the Trash restore record has invalid path encoding");
            const char decoded = static_cast<char>((hex(encoded[i + 1]) << 4) | hex(encoded[i + 2]));
            if (decoded == '\0') return refuse("the Trash restore record contains an invalid path");
            recorded_path.push_back(decoded);
            i += 2;
        }
        std::string destination;
        std::string local_trash_volume;
        const std::vector<std::string> roots = mount_roots_for(base);
        if (!roots.empty() && roots.front() != "/" && base.rfind(roots.front() + "/.Trash", 0) == 0) {
            const std::string volume_root = roots.front();
            if (recorded_path.empty() || recorded_path.front() == '/')
                return refuse("the local Trash restore record has an unsafe path");
            const std::filesystem::path relative(recorded_path);
            for (const auto& component : relative)
                if (component == "..") return refuse("the local Trash restore record escapes its volume");
            destination = volume_root + "/" + recorded_path;
            local_trash_volume = volume_root;
        } else {
            destination = recorded_path;
        }
        if (destination.empty() || destination.front() != '/' || destination == "/" || destination == stored)
            return refuse("the Trash restore record has an unsafe destination");
        const size_t parent_slash = destination.find_last_of('/');
        const std::string parent = parent_slash == 0 ? "/" : destination.substr(0, parent_slash);
        const std::string destination_name = destination.substr(parent_slash + 1);
        if (destination_name.empty() || destination_name == "." || destination_name == "..")
            return refuse("the Trash restore record has an unsafe destination name");
        ScopedFd destination_fd(open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        if (destination_fd.value < 0)
            return refuse("the original folder no longer exists or cannot be opened");
        if (!local_trash_volume.empty()) {
            // A relative path without `..` is not sufficient confinement: an existing symlink in
            // the original parent can still redirect the restore outside the removable volume.
            // Resolve both directories, then prove the descriptors refer to those exact directories.
            std::error_code root_error, parent_error;
            const auto volume = std::filesystem::canonical(local_trash_volume, root_error);
            const auto resolved_parent = std::filesystem::canonical(parent, parent_error);
            if (root_error || parent_error)
                return refuse("cannot verify the local Trash restore destination");
            const std::string root_path = volume.string();
            const std::string parent_path = resolved_parent.string();
            if (parent_path != root_path &&
                (parent_path.size() <= root_path.size() ||
                 parent_path.compare(0, root_path.size(), root_path) != 0 ||
                 parent_path[root_path.size()] != '/'))
                return refuse("the local Trash restore destination resolves outside its volume");
            ScopedFd volume_fd(open(local_trash_volume.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
            struct stat opened_volume {}, resolved_volume {}, opened_parent {}, resolved_parent_stat {};
            if (volume_fd.value < 0 || fstat(volume_fd.value, &opened_volume) != 0 ||
                stat(root_path.c_str(), &resolved_volume) != 0 ||
                fstat(destination_fd.value, &opened_parent) != 0 ||
                stat(parent_path.c_str(), &resolved_parent_stat) != 0 ||
                opened_volume.st_dev != resolved_volume.st_dev || opened_volume.st_ino != resolved_volume.st_ino ||
                opened_parent.st_dev != resolved_parent_stat.st_dev || opened_parent.st_ino != resolved_parent_stat.st_ino)
                return refuse("the local Trash restore destination changed during verification");
        }
        if (cancel && cancel->load(std::memory_order_acquire))
            return AtlasRestoreResult{false, true, {}};
        struct stat destination_stat {};
        if (fstatat(destination_fd.value, destination_name.c_str(), &destination_stat, AT_SYMLINK_NOFOLLOW) == 0)
            return refuse("the original path already exists");
        if (errno != ENOENT)
            return refuse(std::string("cannot inspect the original path: ") + strerror(errno));
        struct stat source_stat {};
        if (fstatat(files_fd.value, name.c_str(), &source_stat, AT_SYMLINK_NOFOLLOW) != 0)
            return refuse(std::string("cannot inspect the Trash item: ") + strerror(errno));
        bool cross_filesystem_copy = false;
        if (rename_no_replace_at(files_fd.value, name.c_str(), destination_fd.value, destination_name.c_str()) != 0) {
            const int move_error = errno;
            if (move_error != EXDEV) return refuse(std::string("cannot restore item: ") + strerror(move_error));
            cross_filesystem_copy = true;
            std::string staging;
            for (unsigned suffix = 0; suffix < 10000; ++suffix) {
                staging = ".aurora-restore-" + std::to_string(getpid()) + "-" + std::to_string(suffix);
                if (fstatat(destination_fd.value, staging.c_str(), &destination_stat, AT_SYMLINK_NOFOLLOW) != 0 && errno == ENOENT) break;
                staging.clear();
            }
            if (staging.empty()) return refuse("cannot reserve a temporary restore name");
            CopyStatus copied = copy_entry_at(files_fd.value, name.c_str(), destination_fd.value,
                                              staging.c_str(), cancel, progress, &source_stat);
            if (copied.cancelled || !copied.error.empty()) {
                if (copied.created) (void)remove_entry_at(destination_fd.value, staging.c_str(), {});
                if (copied.cancelled) return AtlasRestoreResult{false, true, {}};
                return refuse("cannot copy back across filesystems: " + copied.error);
            }
            if (rename_no_replace_at(destination_fd.value, staging.c_str(),
                                     destination_fd.value, destination_name.c_str()) != 0) {
                const int saved = errno;
                if (copied.created) (void)remove_entry_at(destination_fd.value, staging.c_str(), {});
                return refuse(std::string("cannot finish restoring item: ") + strerror(saved));
            }
            const std::string destination_sync_error =
                sync_trash_directory(destination_fd.value, "the restored destination directory");
            if (!destination_sync_error.empty())
                return AtlasRestoreResult{true, false,
                    "complete restored copy retained; Trash item remains; " + destination_sync_error};
            if (cancel && cancel->load(std::memory_order_acquire)) {
                // The restored destination is complete and already published. Keep it and the
                // Trash entry together if cancellation lands before source cleanup.
                return AtlasRestoreResult{true, true,
                    "complete restored copy retained; Trash item remains"};
            }
            CopyStatus removed = remove_entry_at(files_fd.value, name.c_str(), cancel);
            if (removed.cancelled)
                return AtlasRestoreResult{true, true,
                    "complete restored copy retained; the Trash item may be partly present"};
            if (!removed.error.empty())
                return AtlasRestoreResult{true, false,
                    "restored a copy, but could not remove the Trash copy: " + removed.error};
            const std::string trash_sync_error =
                sync_trash_directory(files_fd.value, "the Trash files directory");
            if (!trash_sync_error.empty())
                return AtlasRestoreResult{true, false,
                    "restored a durable copy; Trash removal may reappear after a crash; " + trash_sync_error};
        }
        if (!cross_filesystem_copy) {
            const std::string destination_sync_error =
                sync_trash_directory(destination_fd.value, "the restored destination directory");
            const std::string trash_sync_error =
                sync_trash_directory(files_fd.value, "the Trash files directory");
            if (!destination_sync_error.empty() || !trash_sync_error.empty())
                return AtlasRestoreResult{true, false,
                    !destination_sync_error.empty() ? destination_sync_error : trash_sync_error};
        }
        if (unlinkat(info_fd.value, record_name.c_str(), 0) != 0)
            return AtlasRestoreResult{true, false,
                std::string("restored item, but could not remove its Trash record: ") + strerror(errno)};
        const std::string record_sync_error =
            sync_trash_directory(info_fd.value, "the Trash records directory");
        if (!record_sync_error.empty())
            return AtlasRestoreResult{true, false,
                "restored item, but its Trash record removal may reappear after a crash; " + record_sync_error};
        return AtlasRestoreResult{true, false, {}};
    };
    auto restore_items = [&](std::vector<std::string> items) {
        if (items.empty()) {
            last_action.set("select an item to restore");
            return;
        }
        if (active_file_op) {
            last_action.set("a file operation is already running");
            return;
        }
        auto cancel = std::make_shared<std::atomic<bool>>(false);
        active_file_op = cancel;
        last_action.set("Restoring items… · Esc cancels cross-filesystem copies");
        const std::string folder = path.get();
        const auto window_alive = w.lifetimeToken();
        const auto status_alive = last_action.aliveToken();
        Task(w,
            [&w, &last_action, folder, items = std::move(items), restore_from_trash, cancel, window_alive, status_alive] {
                AtlasFileOpResult result;
                auto last_progress = std::chrono::steady_clock::now();
                auto progress = [&](uint64_t bytes) {
                    const auto now = std::chrono::steady_clock::now();
                    if (now - last_progress < timing::kFileProgressRefresh) return;
                    last_progress = now;
                    if (!window_alive->load(std::memory_order_acquire) ||
                        !status_alive->load(std::memory_order_acquire)) return;
                    std::string message = "Restoring · current file " +
                                          human(static_cast<off_t>(bytes)) + " · Esc cancels";
                    w.Defer([&last_action, status_alive, message = std::move(message)] {
                        if (status_alive->load(std::memory_order_acquire)) last_action.set(message);
                    });
                };
                for (const std::string& item : items) {
                    if (cancel->load(std::memory_order_acquire)) { result.cancelled = true; break; }
                    AtlasRestoreResult one = restore_from_trash(item, cancel, progress);
                    if (one.restored) ++result.done;
                    if (one.cancelled) result.cancelled = true;
                    const bool failed = !one.error.empty();
                    if (failed && result.error.empty()) result.error = std::move(one.error);
                    if (one.cancelled || failed) break;
                }
                return result;
            },
            [&, folder, cancel](AtlasFileOpResult result) {
                if (active_file_op == cancel) active_file_op.reset();
                std::string message;
                if (result.done > 0) {
                    message = "restored " + std::to_string(result.done) +
                              (result.done == 1 ? " item" : " items");
                    if (path.get() == folder) refresh();
                }
                if (result.cancelled)
                    message += (message.empty() ? "" : "; ") + std::string("restore cancelled");
                if (!result.error.empty())
                    message += (message.empty() ? "" : "; ") +
                       (result.cancelled || result.done > 0 ? result.error : "refused: " + result.error);
                last_action.set(message.empty() ? "nothing was restored" : message);
                w.Invalidate();
            },
            [&, folder, cancel](std::exception_ptr error) {
                if (active_file_op == cancel) active_file_op.reset();
                if (path.get() == folder) refresh();
                last_action.set("Restore failed: " + task_error_message(error));
                w.Invalidate();
            });
    };

    auto restore_availability = [](const std::vector<std::string>& items) -> std::string {
        if (items.empty()) return "select a trashed item";
        for (const std::string& stored : items) {
            const size_t slash = stored.find_last_of('/');
            if (slash == std::string::npos) return "item is not in Trash";
            const std::string files = stored.substr(0, slash);
            if (!is_trash_files_path(files) || files.substr(files.find_last_of('/') + 1) != "files")
                return "item is not directly inside Trash";
            const std::string base = files.substr(0, files.find_last_of('/'));
            const std::string name = stored.substr(slash + 1);
            if (name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos)
                return "invalid Trash entry name";
            const int trash_fd = open(base.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
            if (trash_fd < 0) return "Trash location is unavailable";
            const int info_fd = openat(trash_fd, "info", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
            close(trash_fd);
            if (info_fd < 0) return "Trash recovery records are unavailable";
            const int record_fd = openat(info_fd, (name + ".trashinfo").c_str(),
                                         O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
            close(info_fd);
            if (record_fd < 0) return "no readable .trashinfo recovery record";
            struct stat st {};
            const bool regular = fstat(record_fd, &st) == 0 && S_ISREG(st.st_mode);
            close(record_fd);
            if (!regular) return "Trash recovery record is not a regular file";
        }
        return {};
    };

    // What the current selection is, as paths. One place, because Delete, copy and the context
    // menu must all mean the same thing by "what is selected".
    auto selected_paths = [&]() -> std::vector<std::string> {
        std::vector<std::string> out;
        const std::string base = path.get() == "/" ? "" : path.get();
        std::vector<int> rowsel = view_mode.get() == 0 ? ListSelection(list)
                                    : view_mode.get() == 1 ? IconsSelection(icons)
                                                          : GallerySelection(gallery);
        // The keyboard cursor can outlive the selection after Ctrl-click deselects the last row.
        // It still drives focus and preview, but must never become an implicit file-operation
        // target (especially for Delete).
        for (int r : rowsel) {
            if (r < 0 || r >= rows.Count()) continue;
            std::string n = rows.Cell(r, 0).text;
            if (n.empty()) continue;
            if (n.back() == '/') n.pop_back();
            out.push_back(base + "/" + n);
        }
        return out;
    };
    auto capture_versions = [&](const std::vector<std::string>& identities) {
        std::map<std::string, std::string> versions;
        for (const std::string& identity : identities) {
            const int row = rows.RowForIdentity(identity);
            if (row < 0) continue;
            const std::string version = rows.EntryVersion(row);
            if (!version.empty()) versions.emplace(identity, version);
        }
        return versions;
    };

    // A new folder, named by typing rather than by a dialog: it is created as "New Folder" and
    // the list opens its rename field on it, so the keystrokes go straight into the name. A
    // modal asking for a name before the thing exists is a step people have to read.
    auto new_folder = [&]() -> bool {
        const std::string base = path.get() == "/" ? "" : path.get();
        std::string name = "New Folder";
        struct stat st;
        for (int n = 2; lstat((base + "/" + name).c_str(), &st) == 0 && n < 1000; n++)
            name = "New Folder " + std::to_string(n);
        if (mkdir((base + "/" + name).c_str(), 0755) != 0) {
            last_action.set(std::string("could not create a folder: ") + strerror(errno));
            return false;
        }
        refresh([&, name](int error) {
            if (error != 0) {
                last_action.set("created " + name + " · refresh failed: " +
                                std::string(strerror(error)));
                return;
            }
            // Find it in the committed listing and open its name for editing.
            for (int i = 0; i < rows.Count(); i++) {
                if (rows.Cell(i, 0).text == name + "/") {
                    selected.set(i);
                    BeginListRename(list, i);
                    break;
                }
            }
        });
        last_action.set("created " + name);
        w.Invalidate();
        return true;
    };

    // ---- copy, cut and paste ---------------------------------------------------------------------
    //
    // The clipboard holds PATHS, not bytes: that is what text/uri-list is and what every other
    // file manager puts there, so a copy here can be pasted elsewhere and vice versa.
    //
    // A paste copies on a worker thread. Bytes take time proportional to the file, and a file
    // manager that freezes while copying a video is one people kill. Task posts the result to
    // the window thread, where a refresh can be requested safely.
    //
    // File and directory transfers use staged recursive copies, byte progress and Escape
    // cancellation. A failed or cancelled copy removes its incomplete staging tree; a cut across
    // filesystems retains the complete destination copy if source cleanup is interrupted.
    struct Pending {
        std::vector<std::string> paths;
        std::map<std::string, std::string> versions;
        bool cut = false;
    };
    auto clip = std::make_shared<Pending>();

    auto paste_into = [&, clip](const std::string& dest_dir) {
        if (clip->paths.empty()) {
            last_action.set("nothing to paste");
            return;
        }
        if (active_file_op) {
            last_action.set("a file operation is already running");
            return;
        }
        const std::vector<std::string> src = clip->paths;
        const std::map<std::string, std::string> source_versions = clip->versions;
        const bool cut = clip->cut;
        const std::string source_folder = path.get();
        std::set<std::string> validated_sources;
        for (const std::string& from : src) {
            const std::string prefix = source_folder == "/" ? "/" : source_folder + "/";
            if (from.rfind(prefix, 0) == 0 && rows.ContainsIdentity(from))
                validated_sources.insert(from);
        }
        auto cancel = std::make_shared<std::atomic<bool>>(false);
        active_file_op = cancel;
        last_action.set((cut ? "Moving " : "Copying ") + std::to_string(src.size()) +
                        (src.size() == 1 ? " item… · Esc cancels" : " items… · Esc cancels"));
        const auto window_alive = w.lifetimeToken();
        const auto status_alive = last_action.aliveToken();
        Task(w, [&w, &last_action, src, source_versions, cut, dest_dir, source_folder, validated_sources = std::move(validated_sources), cancel, window_alive, status_alive] {
            AtlasPasteResult result;
            result.remaining = cut ? src : std::vector<std::string>{};
            std::string current_name;
            auto last_progress = std::chrono::steady_clock::now();
            auto progress = [&](uint64_t bytes) {
                const auto now = std::chrono::steady_clock::now();
                if (now - last_progress < timing::kFileProgressRefresh) return;
                last_progress = now;
                if (!window_alive->load(std::memory_order_acquire) ||
                    !status_alive->load(std::memory_order_acquire)) return;
                std::string message = (cut ? "Moving " : "Copying ") + current_name + " · " +
                                      human(static_cast<off_t>(bytes)) + " in current file · Esc cancels";
                w.Defer([&last_action, status_alive, message = std::move(message)] {
                    if (status_alive->load(std::memory_order_acquire)) last_action.set(message);
                });
            };
            auto consumed = [&](const std::string& from) {
                if (!cut) return;
                auto it = std::find(result.remaining.begin(), result.remaining.end(), from);
                if (it != result.remaining.end()) result.remaining.erase(it);
            };
            for (const std::string& from : src) {
                if (cancel->load(std::memory_order_acquire)) { result.cancelled = true; break; }
                const size_t slash = from.find_last_of('/');
                const std::string leaf = slash == std::string::npos ? from : from.substr(slash + 1);
                if (leaf.empty()) continue;
                // A CUT pasted into the folder it came from is nothing at all. Checked before
                // the collision rename below, or the file collides with ITSELF and gets moved
                // to "source copy 2.txt" -- which is what the first version did: cut, paste in
                // place, and the file quietly acquired a new name.
                //
                // A COPY in the same folder is different and is meant to duplicate.
                if (cut && from == dest_dir + "/" + leaf) { consumed(from); continue; }
                struct stat source_stat {};
                const std::string prefix = source_folder == "/" ? "/" : source_folder + "/";
                if (from.rfind(prefix, 0) == 0 && !validated_sources.count(from)) {
                    result.error = "source changed before transfer: " + leaf;
                    break;
                }
                if (lstat(from.c_str(), &source_stat) != 0) {
                    result.error = "cannot inspect " + leaf + ": " + strerror(errno);
                    break;
                }
                const auto expected = source_versions.find(from);
                if (expected != source_versions.end() && atlas_stat_version(source_stat) != expected->second) {
                    result.error = "source changed after it was selected: " + leaf;
                    break;
                }
                // Never overwrite. "notes.txt" pasted beside itself becomes "notes copy.txt",
                // which is what a person means by pasting into the folder they copied from.
                std::string name = leaf;
                struct stat st;
                if (lstat((dest_dir + "/" + name).c_str(), &st) == 0) {
                    const size_t dot = S_ISDIR(source_stat.st_mode) ? std::string::npos : leaf.find_last_of('.');
                    const std::string stem = dot == std::string::npos || dot == 0 ? leaf : leaf.substr(0, dot);
                    const std::string ext = dot == std::string::npos || dot == 0 ? "" : leaf.substr(dot);
                    name = stem + " copy" + ext;
                    for (int n = 2; lstat((dest_dir + "/" + name).c_str(), &st) == 0 && n < 1000; n++)
                        name = stem + " copy " + std::to_string(n) + ext;
                    if (lstat((dest_dir + "/" + name).c_str(), &st) == 0) {
                        result.error = "cannot find a free name for " + leaf;
                        break;
                    }
                }
                const std::string to = dest_dir + "/" + name;
                if (from == to) continue;
                if (cut) {
                    if (rename_no_replace(from, to) == 0) {
                        ++result.done;
                        ++result.moved;
                        consumed(from);
                        const std::string destination_sync_error =
                            sync_parent_directory(to, "the destination directory");
                        const std::string source_sync_error =
                            sync_parent_directory(from, "the source directory");
                        if (!destination_sync_error.empty() || !source_sync_error.empty()) {
                            result.error = "move completed, but " +
                                (!destination_sync_error.empty() ? destination_sync_error : source_sync_error);
                            break;
                        }
                        continue;
                    }
                    const int move_error = errno;
                    if (move_error != EXDEV) {
                        result.error = strerror(move_error);
                        continue;
                    }
                }

                std::string staging;
                for (unsigned suffix = 0; suffix < 10000; ++suffix) {
                    staging = dest_dir + "/.aurora-transfer-" + std::to_string(getpid()) + "-" +
                              std::to_string(suffix);
                    if (lstat(staging.c_str(), &st) != 0 && errno == ENOENT) break;
                    staging.clear();
                }
                if (staging.empty()) { result.error = "cannot reserve a staging name"; break; }
                current_name = leaf;
                CopyStatus copied = copy_tree(from, staging, cancel, progress, &source_stat);
                if (copied.cancelled || !copied.error.empty()) {
                    if (copied.created) (void)remove_tree(staging, {});
                    if (copied.cancelled) { result.cancelled = true; break; }
                    result.error = "cannot copy " + leaf + ": " + copied.error;
                    break;
                }
                if (rename_no_replace(staging, to) != 0) {
                    const int saved = errno;
                    if (copied.created) (void)remove_tree(staging, {});
                    result.error = "cannot finish copying " + leaf + ": " + strerror(saved);
                    break;
                }
                const std::string destination_sync_error =
                    sync_parent_directory(to, "the destination directory");
                if (!destination_sync_error.empty()) {
                    ++result.done;
                    ++result.copied;
                    if (cut) consumed(from);
                    result.error = "complete destination copy retained; source remains; " +
                                   destination_sync_error;
                    break;
                }
                if (cut) {
                    if (cancel->load(std::memory_order_acquire)) {
                        // Keep the complete published copy and leave the original untouched.
                        // A second recursive delete could fail partway and leave neither side
                        // complete. Consume this cut entry so retrying Paste cannot duplicate it.
                        ++result.done;
                        ++result.copied;
                        consumed(from);
                        result.error = "complete destination copy retained; source remains";
                        result.cancelled = true;
                        break;
                    }
                    if (window_alive->load(std::memory_order_acquire) &&
                        status_alive->load(std::memory_order_acquire)) {
                        w.Defer([&last_action, status_alive] {
                            if (status_alive->load(std::memory_order_acquire))
                                last_action.set("Removing source · complete destination copy is safe · Esc cancels");
                        });
                    }
                    CopyStatus removed = remove_tree(from, cancel);
                    if (removed.cancelled || !removed.error.empty()) {
                        ++result.done;
                        ++result.copied;
                        consumed(from);
                        result.cancelled = removed.cancelled;
                        result.error = removed.cancelled
                            ? "complete destination copy retained; source may be partly present"
                            : "copied, but could not remove the source: " + removed.error;
                        const std::string source_sync_error =
                            sync_parent_directory(from, "the source directory");
                        if (!source_sync_error.empty()) result.error += "; " + source_sync_error;
                        break;
                    }
                    const std::string source_sync_error =
                        sync_parent_directory(from, "the source directory");
                    if (!source_sync_error.empty()) {
                        ++result.done;
                        ++result.copied;
                        consumed(from);
                        result.error = "destination copy is complete; source removal may reappear after a crash; " +
                                       source_sync_error;
                        break;
                    }
                }
                ++result.done;
                if (cut) ++result.moved;
                else ++result.copied;
                consumed(from);
            }
            return result;
        }, [&, cut, src, cancel](AtlasPasteResult result) {
            if (active_file_op == cancel) active_file_op.reset();
            if (cut && clip->cut && clip->paths == src) clip->paths = result.remaining;
            if (cut && clip->paths.empty()) clip->cut = false;
            std::string message;
            if (result.moved) message = "moved " + std::to_string(result.moved) +
                                        (result.moved == 1 ? " item" : " items");
            if (result.copied) {
                if (!message.empty()) message += "; ";
                message += "copied " + std::to_string(result.copied) +
                           (result.copied == 1 ? " item" : " items");
            }
            if (result.cancelled) message += (message.empty() ? "" : "; ") + std::string("transfer cancelled");
            if (!result.error.empty()) message += (message.empty() ? "" : "; ") + result.error;
            last_action.set(message.empty() ? "nothing to paste" : message);
            if (result.done) refresh();
            w.Invalidate();
        }, [&, cancel](std::exception_ptr error) {
            if (active_file_op == cancel) active_file_op.reset();
            refresh(); // a copy or move may have completed some entries before failing
            last_action.set("Paste failed: " + task_error_message(error));
            w.Invalidate();
        });
    };

    // ---- dragging files ------------------------------------------------------------------------
    //
    // A drag inside Atlas MOVES, by rename(2). It is deliberately not a copy and deliberately
    // not a cross-filesystem move: rename within one filesystem is atomic and instant, and the
    // moment a move has to read and rewrite bytes it is a long-running operation that wants
    // progress, cancellation and a verb to run it in -- which is `move@v1` in a domain, not a
    // drop handler in a widget. EXDEV therefore says so instead of pretending.
    //
    // Nothing here overwrites. rename(2) is happy to clobber the destination, and a file manager
    // that silently destroyed a file because two folders had one with the same name would be the
    // worst bug in this program.
    auto move_into = [&](const std::string& dest_dir, const std::vector<std::string>& paths) {
        int moved = 0;
        std::string err;
        for (const std::string& from : paths) {
            const size_t slash = from.find_last_of('/');
            const std::string leaf = slash == std::string::npos ? from : from.substr(slash + 1);
            if (leaf.empty() || leaf == "." || leaf == "..") continue;
            const std::string to = (dest_dir == "/" ? "" : dest_dir) + "/" + leaf;
            if (to == from) continue;                    // dropped where it already is
            // Into itself, or into its own subtree: rename(2) returns EINVAL for this, but the
            // message it produces is not one anybody can act on.
            if (dest_dir == from || dest_dir.compare(0, from.size() + 1, from + "/") == 0) {
                err = "a folder cannot be moved into itself";
                continue;
            }
            struct stat st;
            if (lstat(to.c_str(), &st) == 0) {
                err = "\"" + leaf + "\" already exists there";
                continue;
            }
            if (rename_no_replace(from, to) != 0) {
                err = errno == EXDEV
                          ? std::string("that is a different filesystem; a copy is move@v1, not a drag")
                          : std::string(strerror(errno));
                continue;
            }
            moved++;
        }
        if (moved) refresh();
        // Both halves are reported. "3 moved, 1 refused" is the honest answer to a multi-file
        // drop, and silence about the refusal is how a user loses track of a file.
        std::string msg;
        if (moved) msg = "moved " + std::to_string(moved) + (moved == 1 ? " item" : " items");
        if (!err.empty()) msg += (msg.empty() ? "" : "; ") + ("refused: " + err);
        if (!msg.empty()) last_action.set(msg);
        w.Invalidate();
        return moved > 0;
    };

    // Host paths arrive here only after the compositor's controller-backed powerbox flow has
    // mounted them read-only beneath this per-window directory. They are not files to move into
    // Atlas's current folder: that would always fail with EXDEV/read-only, and a bookmark to one
    // would outlive the window-scoped grant. Browse the grant's mount directory instead. Opening
    // the parent works for both a dropped file and a dropped folder, without probing a possibly
    // remote directory on the UI thread; the granted entry is then visible for normal navigation.
    constexpr const char* kDropGrantRoot = "/run/aurora/drops/";
    auto browse_grant = [&](const DragData& d) {
        if (d.paths.empty()) return false;
        for (const auto& item : d.paths) {
            if (item.compare(0, strlen(kDropGrantRoot), kDropGrantRoot) != 0) return false;
        }
        const std::string granted_path = d.paths.front();
        const bool multiple_drops = d.paths.size() > 1;
        const std::string drop_root(kDropGrantRoot, strlen(kDropGrantRoot) - 1);
        // The controller mounts each dropped path under its own numbered directory. For a
        // multi-item gesture, browsing only the first mount hides every sibling grant from the
        // user's immediate view. Open the shared root and focus that first mount instead.
        const std::string parent = multiple_drops ? drop_root : parent_of(granted_path);
        const size_t slash = granted_path.find_last_of('/');
        const std::string leaf = granted_path.substr(slash == std::string::npos ? 0 : slash + 1);
        const bool contains_hidden = std::any_of(d.paths.begin(), d.paths.end(), [](const std::string& item) {
            const size_t item_slash = item.find_last_of('/');
            return item_slash != std::string::npos && item_slash + 1 < item.size() &&
                   item[item_slash + 1] == '.';
        });
        const bool revealed_hidden = contains_hidden && !show_hidden.get();
        if (revealed_hidden) {
            show_hidden.set(true);
            rows.SetShowHidden(true);
        }
        const bool cleared_filter = !filter.get().empty();
        if (cleared_filter) {
            filter.set("");
            refilter("");
        }
        const std::string grant_note = d.paths.size() == 1
            ? "temporary read-only access · use the item's menu to revoke"
            : std::to_string(d.paths.size()) +
                  " temporary read-only items · open a numbered folder to browse; use its menu to revoke";
        const std::string reveal_note = revealed_hidden
            ? "Hidden files shown · "
            : (cleared_filter ? "Filter cleared · " : "");
        go(parent);
        const std::string first_mount = parent_of(granted_path);
        const std::string focus_name = multiple_drops && first_mount.size() > drop_root.size()
            ? first_mount.substr(drop_root.size() + 1)
            : leaf;
        after_refresh = [&, focus_name, grant_note, reveal_note](int error) {
            if (error != 0) {
                last_action.set("Temporary access granted · cannot open dropped item location: " +
                                std::string(strerror(error)));
                return;
            }
            for (int row = 0; row < rows.Count(); ++row) {
                std::string name = rows.Cell(row, 0).text;
                if (!name.empty() && name.back() == '/') name.pop_back();
                if (name != focus_name) continue;
                selected.set(row);
                w.FocusNamed("files");
                last_action.set(reveal_note + grant_note);
                return;
            }
            last_action.set("Temporary access granted · dropped item is no longer listed");
        };
        last_action.set(reveal_note + "opening dropped item… · " + grant_note);
        return true;
    };

    // A row is a path. Without this the list is not a drag source at all.
    OnListDragPaths(list, [&](int row) -> std::vector<std::string> {
        std::string name = rows.Cell(row, 0).text;
        if (name.empty()) return {};
        if (name.back() == '/') name.pop_back();
        const std::string base = path.get() == "/" ? "" : path.get();
        return {base + "/" + name};
    });

    // A drop on a FOLDER row moves into it; anywhere else in the list means this directory,
    // which for a drag that started here is a no-op and for one from the sidebar is a move out.
    OnListDrop(list, [&](int row, const DragData& d) {
        if (browse_grant(d)) return true;
        std::string dest = path.get();
        if (row >= 0) {
            const std::string name = rows.Cell(row, 0).text;
            if (!name.empty() && name.back() == '/') {
                const std::string base = path.get() == "/" ? "" : path.get();
                dest = base + "/" + name.substr(0, name.size() - 1);
            }
        }
        return move_into(dest, d.paths);
    });
    OnGalleryDrop(gallery, [&](int row, const DragData& d) {
        if (browse_grant(d)) return true;
        std::string dest = path.get();
        if (row >= 0) {
            const std::string name = rows.Cell(row, 0).text;
            if (!name.empty() && name.back() == '/') {
                const std::string base = path.get() == "/" ? "" : path.get();
                dest = base + "/" + name.substr(0, name.size() - 1);
            }
        }
        return move_into(dest, d.paths);
    });
    OnGalleryReorder(gallery, [&](int from, int to) {
        if (!rows.ManualOrderEnabled() || from < 0 || to < 0 || from >= rows.Count() || to >= rows.Count()) return;
        const std::string source = rows.Identity(from), before = rows.Identity(to);
        rows.MoveManual(source, before);
        save_folder_view(path.get());
        restore_selection();
        w.Invalidate();
    });
    OnGalleryReorderMany(gallery, [&](const std::vector<std::string>& identities,
                                       const std::string& before) {
        if (!rows.ManualOrderEnabled() || identities.empty()) return;
        rows.MoveManual(identities, before);
        save_folder_view(path.get());
        restore_selection();
        w.Invalidate();
    });
    OnGalleryDropOpen(gallery, [&](int row) {
        if (row < 0 || row >= rows.Count() || rows.Icon(row).kind != IconKind::Folder) return;
        std::string name = rows.Cell(row, 0).text;
        if (name.empty()) return;
        if (name.back() == '/') name.pop_back();
        const std::string base = path.get() == "/" ? "" : path.get();
        go(base + "/" + name);
    });

    // realpath/stat may block on a removable or network mount. Resolve candidates on a joined
    // worker, then commit the presentation-only bookmark on the window loop thread.
    auto add_bookmarks_async = [&](std::vector<std::string> candidates) {
        Task(w, [candidates = std::move(candidates)] {
            std::vector<std::string> resolved;
            resolved.reserve(candidates.size());
            for (const std::string& candidate : candidates) {
                std::string directory = browse::PlacesTree::ResolveBookmark(candidate);
                if (!directory.empty()) resolved.push_back(std::move(directory));
            }
            return resolved;
        }, [&](std::vector<std::string> resolved) {
            int added = 0;
            for (const std::string& directory : resolved)
                if (places.AddBookmarkResolved(directory)) ++added;
            if (added > 0) {
                const std::string error = save_places();
                TreeInvalidate(w, tree);
                std::string message = "added " + std::to_string(added) +
                    (added == 1 ? " folder to Places" : " folders to Places");
                if (!error.empty()) message += " for this session; " + error;
                last_action.set(std::move(message));
            } else {
                last_action.set("no new folders to add to Places");
            }
        });
        last_action.set("checking folders for Places…");
    };

    // Pausing a drag over a directory enters it without releasing the pointer. The row's
    // directory bit was captured by the detached scan (including DT_UNKNOWN fallbacks), so do not
    // probe a remote mount with stat() on the UI thread here. If the entry changed meanwhile,
    // the ordinary asynchronous navigation reports the open error without stalling pointer input.
    OnListDropOpen(list, [&](int row) {
        if (row < 0 || row >= rows.Count()) return;
        const std::string name = rows.Cell(row, 0).text;
        if (name.empty() || name.back() != '/') return;
        const std::string base = path.get() == "/" ? "" : path.get();
        go(base + "/" + name.substr(0, name.size() - 1));
    });

    // The sidebar takes drops too: dragging into a folder you can see but are not inside is
    // most of what dragging is for.
    OnTreeDrop(tree, [&](const std::string& id, const DragData& d) {
        if (browse_grant(d)) return true;
        if (id == "__atlas_places") {
            add_bookmarks_async(d.paths);
            return true;
        }
        const bool ok = move_into(id, d.paths);
        if (ok) { places.Forget(id); TreeInvalidate(w, tree); }   // its children changed: repaint
        return ok;
    }, [](const std::string& id) {
        // Places is an intentional action on its section row; the other valid targets are
        // absolute directory ids from the Places and Filesystem rows. Don't advertise the
        // Devices heading or status rows as destinations.
        return id == "__atlas_places" || (!id.empty() && id.front() == '/');
    });

    // ---- asynchronous registry action lookup ---------------------------------------------------
    // The controller ranks app verbs and supplies their effect classes. Keep the bus call on a
    // Task worker: a context-menu gesture must never wait on a service round trip.
    struct AppAction {
        std::string app, verb, summary, effect;
        bool is_default = false;
    };
    struct AppActionResult {
        bool succeeded = false;
        std::string reason, mime;
        std::vector<AppAction> actions;
    };
    struct AppActionState {
        std::mutex mu;
        bool ready = false;
        bool started = false;
        AppActionResult result;
    };
    struct AppActionCacheEntry {
        std::chrono::steady_clock::time_point expires;
        std::shared_ptr<AppActionState> state;
    };
    auto app_action_cache = std::make_shared<std::map<std::string, AppActionCacheEntry>>();
    auto app_action_cache_mu = std::make_shared<std::mutex>();
    auto active_action_lookups = std::make_shared<std::atomic<unsigned>>(0);
    auto fetch_app_actions = [](const std::string& full) {
        AppActionResult result;
#ifdef AURORA_ATLAS_REVIEW
        // The review-only binary can hold the first lookup open long enough to capture the
        // loading-to-ready menu transition. The shipped Atlas target has no delay hook.
        if (const char* configured = std::getenv("AURORA_ATLAS_REVIEW_ACTION_DELAY_MS")) {
            char* end = nullptr;
            const long delay_ms = std::strtol(configured, &end, 10);
            if (end != configured && *end == '\0' && delay_ms > 0 && delay_ms <= 5000)
                std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
        }
#endif
        BusClient client;
        if (client.Connect() != B_OK) {
            result.reason = "controller is unavailable";
            return result;
        }
        BusEnvelope req;
        req.kind = "request";
        req.to = "registry";
        req.verb = "registry.plumb@v1";
        Json selection = Json::MakeObject();
        selection.set("kind", Json::MakeString("path"));
        selection.set("value", Json::MakeString(full));
        Json payload = Json::MakeObject();
        payload.set("selection", std::move(selection));
        req.payload = std::move(payload);
        BusEnvelope rep;
        const status_t rc = client.Call(req, &rep, 2000000);
        if (rc != B_OK) {
            result.reason = rc == B_TIMED_OUT ? "registry request timed out" :
                                                "controller did not answer";
            return result;
        }
        result.succeeded = true;
        result.reason = rep.payload.getString("reason", "");
        if (const Json* selected = rep.payload.get("selection"))
            result.mime = selected->getString("mime", "");
        const Json* candidates = rep.payload.get("candidates");
        if (!candidates || !candidates->isArray()) return result;
        for (const Json& candidate : candidates->items()) {
            AppAction action;
            action.verb = candidate.getString("verb", "");
            action.app = candidate.getString("app", "");
            if (action.verb.empty() || action.app.empty()) continue;
            action.summary = candidate.getString("summary", action.verb);
            action.effect = candidate.getString("effect", "read");
            if (const Json* is_default = candidate.get("default"))
                action.is_default = is_default->asBool();
            result.actions.push_back(std::move(action));
        }
        return result;
    };

    auto show_context_menu = [&](int row, float x, float y) {
        const std::string name = rows.Cell(row, 0).text;
        const bool is_dir = !name.empty() && name.back() == '/';
        std::string leaf = name;
        if (is_dir && !leaf.empty()) leaf.pop_back();
        const std::string base = path.get() == "/" ? "" : path.get();
        const std::string full = base + "/" + leaf;
        const std::string folder = path.get();
        const std::string clicked_identity = full;
        const std::vector<std::string> targets = selected_paths();
        const std::string item_word = targets.size() == 1 ? "item" : "items";
        const bool in_trash = is_trash_files_path(folder);
        const bool in_drop = is_drop_grant_path(full);
        const bool selection_has_drop = std::any_of(targets.begin(), targets.end(), is_drop_grant_path);
        std::shared_ptr<AppActionState> action_lookup;
        if (!in_drop) {
            {
                const auto now = std::chrono::steady_clock::now();
                std::lock_guard<std::mutex> lock(*app_action_cache_mu);
                for (auto it = app_action_cache->begin(); it != app_action_cache->end();) {
                    if (it->second.expires <= now) it = app_action_cache->erase(it);
                    else ++it;
                }
                const auto cached = app_action_cache->find(full);
                if (cached != app_action_cache->end()) {
                    action_lookup = cached->second.state;
                } else {
                    if (app_action_cache->size() >= 128)
                        app_action_cache->erase(app_action_cache->begin());
                    action_lookup = std::make_shared<AppActionState>();
                    app_action_cache->emplace(full, AppActionCacheEntry{
                        now + timing::kAppActionCacheMiss, action_lookup});
                }
            }
        }
        // Do not query the registry just because a context menu was opened. Start only when the
        // person chooses More actions, which makes the loading row truthful and avoids bus work
        // for the common local-action path. The state lives in the short-lived cache so concurrent
        // menus for the same path share one request.
        const auto start_action_lookup = [&, full, action_lookup] {
            if (!action_lookup) return;
            {
                std::lock_guard<std::mutex> lock(action_lookup->mu);
                if (action_lookup->started || action_lookup->ready) return;
                action_lookup->started = true;
            }
            if (!bus_up) {
                std::lock_guard<std::mutex> lock(action_lookup->mu);
                action_lookup->ready = true;
                action_lookup->result.reason = "no bus: controller unreachable";
                return;
            }
            unsigned active = active_action_lookups->load(std::memory_order_relaxed);
            while (active < 2 && !active_action_lookups->compare_exchange_weak(
                       active, active + 1, std::memory_order_acq_rel,
                       std::memory_order_relaxed)) {}
            if (active >= 2) {
                std::lock_guard<std::mutex> lock(action_lookup->mu);
                action_lookup->ready = true;
                action_lookup->result.reason = "another app-action lookup is still running";
                return;
            }
            Task(w, [fetch_app_actions, full, action_lookup, app_action_cache,
                     app_action_cache_mu, active_action_lookups] {
                AppActionResult result = fetch_app_actions(full);
                active_action_lookups->fetch_sub(1, std::memory_order_release);
                const bool succeeded = result.succeeded;
                {
                    std::lock_guard<std::mutex> lock(action_lookup->mu);
                    action_lookup->result = std::move(result);
                    action_lookup->ready = true;
                }
                // Keep completed results briefly so reopening the context menu does not repeat
                // an identical registry query while the user reviews the available actions.
                std::lock_guard<std::mutex> lock(*app_action_cache_mu);
                const auto cached = app_action_cache->find(full);
                if (cached != app_action_cache->end() && cached->second.state == action_lookup)
                    cached->second.expires = std::chrono::steady_clock::now() +
                        (succeeded ? timing::kAppActionCacheSuccess : timing::kAppActionCacheFailure);
            }, [] {},
            [full, action_lookup, app_action_cache, app_action_cache_mu,
             active_action_lookups](std::exception_ptr error) {
                active_action_lookups->fetch_sub(1, std::memory_order_release);
                {
                    std::lock_guard<std::mutex> lock(action_lookup->mu);
                    action_lookup->result.reason = "lookup failed: " + task_error_message(error);
                    action_lookup->ready = true;
                }
                std::lock_guard<std::mutex> lock(*app_action_cache_mu);
                const auto cached = app_action_cache->find(full);
                if (cached != app_action_cache->end() && cached->second.state == action_lookup)
                    cached->second.expires = std::chrono::steady_clock::now() +
                        timing::kAppActionCacheFailure;
            });
        };

        // The directory watcher can commit a new row ordering between the pointer callback and
        // the deferred popup draw. Never carry a row number over that boundary: actions use the
        // path identity observed at the click and are refused if that entry has since vanished.
        const auto current_target = [&, folder](const std::string& identity) {
            return path.get() == folder && rows.ContainsIdentity(identity);
        };
        const auto valid_targets = [&, targets, current_target, folder] {
            if (path.get() != folder) return false;
            for (const std::string& target : targets)
                if (!current_target(target)) return false;
            return !targets.empty();
        };

        // The primary menu keeps the common file operations in reach. Less frequent actions and
        // app-provided verbs live one level down so the menu stays short in large registries.
        std::vector<MenuItem> items;
        items.push_back(MenuItem{"Open", "Enter", Effect::Read, true, true,
                                 false, [&, clicked_identity, full, is_dir, current_target] {
                                     w.Defer([&, clicked_identity, full, is_dir, current_target] {
                                         if (!current_target(clicked_identity)) {
                                             last_action.set("item changed or was removed");
                                             return;
                                         }
                                         if (is_dir) go(full);
                                         else last_action.set("open " + full.substr(full.find_last_of('/') + 1));
                                     }); }});
        if (in_trash) {
            items.push_back(MenuItem::sep());
            const std::string restore_problem = restore_availability(targets);
            items.push_back(MenuItem{"Restore", "", Effect::Write, restore_problem.empty(),
                                     false, false,
                                     [&, targets, valid_targets, restore_problem] {
                                         if (!restore_problem.empty()) {
                                             last_action.set(restore_problem);
                                             return;
                                         }
                                         if (valid_targets()) restore_items(targets);
                                         else last_action.set("selection changed; choose the items again");
                                     }});
            if (!restore_problem.empty()) {
                items.back().note = restore_problem;
            }
        }
        if (!selection_has_drop) items.push_back(MenuItem{"Cut " + std::to_string(targets.size()) + " " + item_word,
                                 "Ctrl+X", Effect::Write, true, false, false,
                                 [&, targets, valid_targets] {
                                     if (!valid_targets()) {
                                         last_action.set("selection changed; choose the items again");
                                         return;
                                     }
                                     clip->paths = targets;
                                     clip->versions = capture_versions(targets);
                                     clip->cut = true;
                                     w.RequestCopy(DragData::uri_list(targets).bytes);
                                     last_action.set("cut " + std::to_string(targets.size()) +
                                                     (targets.size() == 1 ? " item" : " items"));
                                 }});
        items.push_back(MenuItem{"Copy " + std::to_string(targets.size()) + " " + item_word,
                                 "Ctrl+C", Effect::Read, true, false, false,
                                 [&, targets, valid_targets] {
                                     if (!valid_targets()) {
                                         last_action.set("selection changed; choose the items again");
                                         return;
                                     }
                                     clip->paths = targets;
                                     clip->versions = capture_versions(targets);
                                     clip->cut = false;
                                     w.RequestCopy(DragData::uri_list(targets).bytes);
                                     last_action.set("copied " + std::to_string(targets.size()) +
                                                     (targets.size() == 1 ? " item" : " items"));
                                 }});
        items.push_back(MenuItem{"Paste into folder", "Ctrl+V", Effect::Write,
                                 !clip->paths.empty() && is_dir && !in_drop, false, false,
                                 [&, full, is_dir] {
                                     paste_into(is_dir ? full : path.get());
                                 }});
        const int current_row = rows.RowForIdentity(clicked_identity);
        items.push_back(MenuItem{"Rename", "F2", Effect::Write, current_row >= 0 && !in_drop, false, false,
                                 [&, clicked_identity] {
                                     const int row = rows.RowForIdentity(clicked_identity);
                                     if (row < 0) {
                                         last_action.set("item changed or was removed");
                                         return;
                                     }
                                     if (view_mode.get() != 0) {
                                         view_mode.set(0);
                                         w.Invalidate();
                                     }
                                     w.Defer([&, clicked_identity] {
                                         const int current = rows.RowForIdentity(clicked_identity);
                                         if (current < 0) {
                                             last_action.set("item changed or was removed");
                                             return;
                                         }
                                         w.FocusNamed("files");
                                         BeginListRename(list, current, true);
                                     });
                                 }});
        if (!in_trash && !selection_has_drop) {
            items.push_back(MenuItem::sep());
            items.push_back(MenuItem{"Move " + std::to_string(targets.size()) + " " + item_word +
                                         " to Trash", "Delete", Effect::Destructive, true, false, false,
                                     [&, targets, valid_targets] {
                                         if (!valid_targets()) {
                                             last_action.set("selection changed; choose the items again");
                                             return;
                                         }
                                         w.Defer([&, targets, valid_targets] {
                                             if (valid_targets()) to_trash(targets);
                                             else last_action.set("selection changed; choose the items again");
                                         });
                                     }});
        }

        if (is_drop_grant_path(full)) {
            items.push_back(MenuItem::sep());
            items.push_back(MenuItem{"Release access to this drop", "revokes the whole drop",
                                     Effect::Destructive, true, false, false, [&, full, clicked_identity,
                                                          current_target] {
                if (!current_target(clicked_identity)) {
                    last_action.set("item changed or was removed");
                    return;
                }
                last_action.set("Releasing dropped access…");
                Task(w, [full] {
                    BusClient client;
                    if (client.Connect() != B_OK)
                        return std::string("Failed: controller is unavailable");
                    BusEnvelope req;
                    req.kind = "request";
                    req.to = "registry";
                    req.verb = "registry.media.release@v1";
                    Json payload = Json::MakeObject();
                    payload.set("path", Json::MakeString(full));
                    req.payload = std::move(payload);
                    BusEnvelope rep;
                    if (client.Call(req, &rep, 10000000) != B_OK)
                        return std::string("Failed: ") +
                               bus_failure_message(rep.payload, "could not release this drop");
                    return std::string();
                }, [&, drop_root = drop_grant_root(full)](std::string error) {
                    if (!error.empty()) {
                        last_action.set(std::move(error));
                        return;
                    }
                    // The drop's mount may have supplied children to the asynchronous Places
                    // tree. Revoking it changes that filesystem view too; clear cached branches
                    // before rebuilding so the sidebar cannot advertise an unreachable folder.
                    places.ForgetAll();
                    TreeInvalidate(w, tree);
                    const std::string current = path.get();
                    if (!drop_root.empty() &&
                        (current == drop_root ||
                         (current.compare(0, drop_root.size(), drop_root) == 0 &&
                          current.size() > drop_root.size() &&
                          current[drop_root.size()] == '/')))
                        go(home_path);
                    else
                        refresh();
                    last_action.set("Dropped access released");
                });
            }});
        }

        // Secondary actions are deliberately grouped in their own popup. App verbs can be
        // numerous, and keeping them here preserves their effect labels without burying Rename
        // or Trash below a long provider list.
        std::vector<MenuItem> more_items;
        more_items.push_back(MenuItem{"Copy path", "", Effect::Read, true, false, false,
                                      [&, full, clicked_identity, current_target] {
                                          if (!current_target(clicked_identity)) {
                                              last_action.set("item changed or was removed");
                                              return;
                                          }
                                          w.RequestCopy(full); last_action.set("copied path");
                                      }});
        more_items.push_back(MenuItem{"Copy provenance JSON", "", Effect::Read,
                                       !is_dir, false, false,
                                       [&, full, clicked_identity, current_target] {
            if (!current_target(clicked_identity)) {
                last_action.set("item changed or was removed");
                return;
            }
            const int row = rows.RowForIdentity(clicked_identity);
            const std::string version = row >= 0 ? rows.EntryVersion(row) : std::string{};
            if (version.empty()) {
                last_action.set("file details are still loading; try again in a moment");
                return;
            }
            last_action.set("Reading controller provenance…");
            Task(w, [full] { return inspect_provenance(full); },
                 [&, full, clicked_identity, current_target, version](ProvenanceInspection result) {
                if (!current_target(clicked_identity)) {
                    last_action.set("item changed or was removed");
                    return;
                }
                const int current = rows.RowForIdentity(clicked_identity);
                if (current < 0 || rows.EntryVersion(current) != version) {
                    last_action.set("item changed while its provenance was being read");
                    return;
                }
                if (!result.error.empty()) {
                    last_action.set(std::move(result.error));
                    return;
                }
                w.RequestCopy(result.json);
                last_action.set("Copied provenance JSON · " + result.summary);
            });
        }});
        more_items.push_back(MenuItem{"Show indexed provenance", "", Effect::Read,
                                       !is_dir, false, false,
                                       [&, full, clicked_identity, current_target] {
            if (!current_target(clicked_identity)) {
                last_action.set("item changed or was removed");
                return;
            }
            const int row = rows.RowForIdentity(clicked_identity);
            const std::string version = row >= 0 ? rows.EntryVersion(row) : std::string{};
            if (version.empty()) {
                last_action.set("file details are still loading; try again in a moment");
                return;
            }
            last_action.set("Checking indexed provenance…");
            Task(w, [full] { return inspect_indexed_provenance(full); },
                 [&, clicked_identity, current_target, version](IndexedProvenanceInspection result) {
                if (!current_target(clicked_identity)) {
                    last_action.set("item changed or was removed");
                    return;
                }
                const int current = rows.RowForIdentity(clicked_identity);
                if (current < 0 || rows.EntryVersion(current) != version) {
                    last_action.set("item changed while indexed provenance was being checked");
                    return;
                }
                last_action.set(result.error.empty() ? std::move(result.summary)
                                                     : std::move(result.error));
            });
        }});
        if (!in_drop) more_items.push_back(MenuItem{"New folder", "Ctrl+Shift+N", Effect::Write, true, false,
                                      false, [&] { w.Defer([&] { new_folder(); }); }});
        if (is_dir && !in_drop && !places.IsPlace(full)) {
            more_items.push_back(MenuItem{"Add folder to Places", "", Effect::Write, true, false, false,
                                     [&, full] { add_bookmarks_async({full}); }});
        }
        items.push_back(MenuItem{"More actions…", "", Effect::Read, true, false, false,
                                 [&, x, y, full, clicked_identity, in_drop, current_target,
                                  local_items = std::move(more_items), action_lookup,
                                  start_action_lookup]() mutable {
            std::vector<MenuItem> submenu = local_items;
            if (in_drop) {
                // App actions are intentionally unavailable for host-drop paths; the drop route
                // exposes only its explicitly scoped local operations.
            } else {
                start_action_lookup();
                bool ready = false;
                AppActionResult result;
                {
                    std::lock_guard<std::mutex> lock(action_lookup->mu);
                    ready = action_lookup->ready;
                    if (ready) result = action_lookup->result;
                }
                const auto action_note = [](const AppActionResult& state, bool is_ready) {
                    if (!is_ready) return std::string("Finding actions…");
                    if (!state.succeeded) return std::string("Unavailable");
                    if (state.actions.empty()) return std::string("No actions");
                    return std::to_string(state.actions.size()) + " actions";
                };
                auto show_app_actions = [&, x, y, full, clicked_identity, current_target,
                                         action_lookup] {
                    AppActionResult ready_result;
                    bool lookup_ready = false;
                    {
                        std::lock_guard<std::mutex> lock(action_lookup->mu);
                        lookup_ready = action_lookup->ready;
                        if (lookup_ready) ready_result = action_lookup->result;
                    }
                    if (!lookup_ready || !ready_result.succeeded || ready_result.actions.empty()) return;
                    std::vector<MenuItem> choices;
                    for (const AppAction& action : ready_result.actions) {
                        const Effect effect = action.effect == "destructive" ? Effect::Destructive
                                            : action.effect == "external" ? Effect::External
                                            : action.effect == "write" ? Effect::Write : Effect::Read;
                        choices.push_back(MenuItem{action.summary, action.verb, effect, true,
                                                   action.is_default, false,
                                                   [&, app = action.app, verb = action.verb, full,
                                                    clicked_identity, current_target] {
                            if (!current_target(clicked_identity)) {
                                last_action.set("item changed or was removed");
                                return;
                            }
                            invoke_verb(app, verb, full);
                        }});
                    }
                    w.Defer([&w, x, y, choices = std::move(choices)]() mutable {
                        w.ShowMenu(x, y, std::move(choices), 4000);
                    });
                };
                submenu.push_back(MenuItem::sep());
                submenu.push_back(MenuItem{"App actions…", action_note(result, ready), Effect::Read,
                                           ready && result.succeeded && !result.actions.empty(),
                                           false, false, std::move(show_app_actions)});
            }
            // The popup's nested event loop polls this state on the UI thread. A single stable row
            // becomes enabled when discovery completes, avoiding a close-and-reopen retry.
            auto row_updated = std::make_shared<bool>(false);
            auto refresh_actions = [in_drop, action_lookup, row_updated](std::vector<MenuItem>& menu) {
                if (in_drop || *row_updated) return false;
                AppActionResult state;
                {
                    std::lock_guard<std::mutex> lock(action_lookup->mu);
                    if (!action_lookup->ready) return false;
                    state = action_lookup->result;
                }
                *row_updated = true;
                const auto row = std::find_if(menu.begin(), menu.end(), [](const MenuItem& item) {
                    return item.label == "App actions…";
                });
                if (row == menu.end()) return false;
                row->enabled = state.succeeded && !state.actions.empty();
                row->note = !state.succeeded ? "Unavailable"
                           : state.actions.empty() ? "No actions"
                           : std::to_string(state.actions.size()) + " actions";
                return true;
            };
            w.Defer([&w, x, y, submenu = std::move(submenu),
                     refresh_actions = std::move(refresh_actions)]() mutable {
                w.ShowMenu(x, y, std::move(submenu), 4000, std::move(refresh_actions));
            });
        }});
        // Deferred, not called here: this runs on the event thread, which holds the display
        // mutex, and creating the popup's surface would deadlock against it.
        w.Defer([&w, x, y, items = std::move(items)]() mutable {
            w.ShowMenu(x, y, std::move(items), 4000);
        });
    };
    OnListContext(list, show_context_menu);
    OnIconsContext(icons, show_context_menu);
    OnGalleryContext(gallery, show_context_menu);

    // ---- the frame (docs/atlas-design.md section 2.1) ---------------------------------------
    //
    // Toolbar 44, content, status bar 26, and nothing else at the top level. What this replaces
    // was a 1.35x "Atlas" heading, five word buttons and a checkbox on one row, the breadcrumb
    // on a second row, and two reveal-able field rows under that -- four bands of chrome above
    // the listing, one of which repeated the window title the compositor already draws.
    //
    // The location lives IN the toolbar, and the path field swaps into the same slot with an
    // Either rather than appearing on a row of its own: section 6.10 asks for the swap to be in
    // place with no vertical motion, and a reveal under the toolbar is vertical motion by
    // construction -- everything below it moved by 28 px every time Ctrl+L was pressed.
    State<bool> sidebar_open(true);
    sidebar_open.bind(&w);
    State<bool> glass_sidebar(false);
    glass_sidebar.bind(&w);
    bool panel_effect_enabled = false;
    bool sidebar_preference = true;
    bool preview_preference = false;
    auto apply_width_band = [&](int width, int height) {
        current_width = width;
        current_height = height;
        // The provider rasterizes once at the current output scale. Its memory cache key includes
        // this pixel edge, so a later scale change gets a correctly sized image rather than
        // stretching a low-resolution decode.
        rows.SetTargetPixels((int)std::lround(48.0 * w.scale()));
        compact_filter.set(width < 720);
        if (width >= 720) compact_filter_open.set(false);
        bool show_sidebar = sidebar_preference;
        bool show_preview = preview_preference;
        if (width < 600) {
            show_sidebar = false;
            show_preview = false;
        } else if (show_preview && width < 800) {
            show_sidebar = false;
        }
        sidebar_open.set(show_sidebar);
        preview_open.set(show_preview);
    };
    w.SetResizeHook(apply_width_band);
    apply_width_band(win_w, win_h);

    // Saved live-query list and multi-tab helpers. The query view is dormant until opened, and the
    // tab strip measures to 0 px while only one tab exists, keeping the default single-tab frame
    // untouched.
    Desc query_list = (ListView(&query_rows, query_selected, true)).name("query-files");
    auto load_query_lineage = [&](const std::string& file) {
        if (file.empty() || !preview_open.get()) return;
        const uint64_t generation = ++preview_generation;
        preview_video.set(false);
        preview_head.set("Lineage");
        preview_text.set("Loading lineage\xe2\x80\xa6");
        Task(w, [file] {
            atlas::BusIndexTransport transport;
            atlas::QueryViewModel tmp;
            atlas::LineageInfo info;
            struct LineageResult { bool ok = false; std::string text; std::string error; };
            LineageResult out;
            if (tmp.LoadLineage(transport, file, &info)) {
                out.ok = true;
                out.text = info.FormatSummary();
            } else {
                out.error = tmp.LastError();
            }
            return out;
        }, [&, generation, file](auto result) {
            if (generation != preview_generation.load()) return;
            preview_head.set(visible_text_controls(file));
            preview_text.set(result.ok ? result.text
                                       : ("Unavailable: " + result.error));
        });
    };
    OnListSelect(query_list, [&](int row) {
        const std::string file = query_rows.Identity(row);
        if (!file.empty()) load_query_lineage(file);
    });
    OnListActivate(query_list, [&](int row) {
        const std::string file = query_rows.Identity(row);
        if (file.empty()) return;
        const std::string parent = parent_of(file);
        if (!parent.empty()) go(parent);
    });

    auto sync_active_tab = [&] {
        atlas::TabState& t = tabs.Active();
        if (query_mode.get()) {
            t.kind = atlas::TabKind::Query;
            t.query_name = query_rows.Model().ActiveQuery();
            t.query_title = query_rows.Model().ActiveTitle();
            t.as_of_seq = query_rows.Model().AsOfSeq();
        } else {
            t.kind = atlas::TabKind::Folder;
            t.path = path.get();
            t.history = history;
            t.forward = forward;
            t.filter = filter.get();
            t.view_mode = view_mode.get();
            t.selection = selected_paths();
            t.cursor_identity = selected.get() >= 0 ? rows.Identity(selected.get()) : "";
        }
    };

    auto run_saved_query = [&](const std::string& query_name, const std::string& query_title) {
        const uint64_t qgen = ++query_generation;
        query_mode.set(true);
        query_selected.set(-1);
        status.set("Running query " + visible_text_controls(query_name) + "\xe2\x80\xa6");
        w.SetTitle(tabs.TitleAt(tabs.ActiveIndex(), home_path).c_str());
        tab_rev.set(tab_rev.get() + 1);
        Task(w, [query_name] {
            atlas::BusIndexTransport transport;
            Json payload = Json::MakeObject();
            payload.set("name", Json::MakeString(query_name));
            return transport.Call("index.run@v1", payload, 5000);
        }, [&, qgen, query_name, query_title](atlas::IndexCallResult res) {
            if (qgen != query_generation) return;
            if (!res.ok) {
                status.set("Query failed");
                last_action.set("Failed: " + res.error);
                w.Invalidate();
                return;
            }
            query_rows.Model().ApplyRun(res.payload);
            if (tabs.Active().kind == atlas::TabKind::Query) {
                tabs.Active().query_name = query_name;
                tabs.Active().query_title = !query_rows.Model().ActiveTitle().empty()
                                                ? query_rows.Model().ActiveTitle()
                                                : query_title;
                tabs.Active().as_of_seq = query_rows.Model().AsOfSeq();
                tab_rev.set(tab_rev.get() + 1);
            }
            status.set(grouped(static_cast<long long>(query_rows.Count())) + " hits \xc2\xb7 seq " +
                       std::to_string(query_rows.Model().AsOfSeq()));
            last_action.set("Query: " + visible_text_controls(query_rows.Model().ActiveTitle()));
            w.SetTitle(tabs.TitleAt(tabs.ActiveIndex(), home_path).c_str());
            w.Invalidate();
            w.FocusNamed("query-files");
        });
    };

    auto poll_saved_query = [&] {
        const std::string qname = query_rows.Model().ActiveQuery();
        if (!query_mode.get() || qname.empty()) return;
        const int64_t after = query_rows.Model().AsOfSeq();
        const uint64_t qgen = query_generation;
        last_action.set("Checking live query updates\xe2\x80\xa6");
        Task(w, [qname, after] {
            atlas::BusIndexTransport transport;
            Json payload = Json::MakeObject();
            payload.set("name", Json::MakeString(qname));
            payload.set("after", Json::MakeInt(after));
            payload.set("wait_ms", Json::MakeInt(0));
            return transport.Call("index.next@v1", payload, 5000);
        }, [&, qgen](atlas::IndexCallResult res) {
            if (qgen != query_generation || !query_mode.get()) return;
            if (!res.ok) {
                last_action.set("Failed: " + res.error);
                return;
            }
            const size_t changed = query_rows.Model().ApplyNext(res.payload);
            if (tabs.Active().kind == atlas::TabKind::Query) {
                tabs.Active().as_of_seq = query_rows.Model().AsOfSeq();
            }
            status.set(grouped(static_cast<long long>(query_rows.Count())) + " hits \xc2\xb7 seq " +
                       std::to_string(query_rows.Model().AsOfSeq()));
            last_action.set(changed > 0
                                ? ("Updated " + std::to_string(changed) + " query hit(s)")
                                : "Query up to date");
            w.Invalidate();
        });
    };

    auto apply_active_tab = [&] {
        const atlas::TabState tab = tabs.Active();
        tab_rev.set(tab_rev.get() + 1);
        if (tab.kind == atlas::TabKind::Query) {
            run_saved_query(tab.query_name, tab.query_title);
            return;
        }
        query_mode.set(false);
        history = tab.history;
        forward = tab.forward;
        can_back.set(!history.empty());
        can_fwd.set(!forward.empty());
        view_mode.set(tab.view_mode);
        filter.set(tab.filter);
        rows.SetFilter(tab.filter);
        w.SetTitle(tabs.TitleAt(tabs.ActiveIndex(), home_path).c_str());
        if (tab.path != path.get()) {
            request(tab.path, Navigation::Refresh);
        } else {
            w.Invalidate();
            w.FocusNamed(view_mode.get() == 0 ? "files"
                                              : view_mode.get() == 1 ? "icons" : "masonry");
        }
    };

    auto open_new_folder_tab = [&] {
        sync_active_tab();
        const std::string target = query_mode.get() ? home_path : path.get();
        tabs.NewFolderTab(target, view_mode.get(), true);
        apply_active_tab();
        last_action.set("Opened tab " + std::to_string(tabs.ActiveIndex() + 1) + " of " +
                        std::to_string(tabs.Count()));
    };

    auto close_tab_at = [&](size_t idx) {
        if (!tabs.CloseTab(idx)) return;
        apply_active_tab();
        last_action.set("Closed tab");
    };

    auto activate_tab_at = [&](size_t idx) {
        if (idx == tabs.ActiveIndex()) return;
        sync_active_tab();
        if (tabs.ActivateTab(idx)) apply_active_tab();
    };

    auto open_saved_query_tab = [&](const atlas::SavedQueryInfo& q) {
        sync_active_tab();
        tabs.NewQueryTab(q.name, q.display_title(), 0, true);
        apply_active_tab();
    };

    // Cached list of saved queries from index.queries@v1 (populated on demand so startup stays fast).
    auto refresh_saved_queries_list = [&] {
        Task(w, [] {
            atlas::BusIndexTransport transport;
            return transport.Call("index.queries@v1", Json::MakeObject(), 3000);
        }, [&](atlas::IndexCallResult res) {
            if (!res.ok) {
                last_action.set("Saved queries unavailable: " + res.error);
                return;
            }
            query_rows.Model().ApplyQueries(res.payload);
            const auto& qs = query_rows.Model().Queries();
            if (qs.empty()) {
                last_action.set("No saved queries found in index");
                return;
            }
            last_action.set("Loaded " + std::to_string(qs.size()) + " saved query(ies)");
        });
    };

    // The view menu's items are built at PRESS time, which is the whole reason MenuButton takes
    // a function: a tick decided when the tree was built shows the state the app started in.
    auto presentation_items = [&]() -> std::vector<MenuItem> {
        const char* tick = "\xe2\x9c\x93";
        std::vector<MenuItem> it;
        it.push_back(MenuItem{"View as list", !query_mode.get() && view_mode.get() == 0 ? tick : "", Effect::Read, true,
                              false, false, [&] {
                                  query_mode.set(false);
                                  tabs.Active().kind = atlas::TabKind::Folder;
                                  view_mode.set(0);
                                  save_folder_view(path.get());
                                  w.Invalidate();
                                  w.FocusNamed("files");
                              }});
        it.push_back(MenuItem{"View as icons", !query_mode.get() && view_mode.get() == 1 ? tick : "", Effect::Read, true,
                              false, false, [&] {
                                  query_mode.set(false);
                                  tabs.Active().kind = atlas::TabKind::Folder;
                                  view_mode.set(1);
                                  save_folder_view(path.get());
                                  w.Invalidate();
                                  w.FocusNamed("icons");
                              }});
        it.push_back(MenuItem{"View as Masonry", !query_mode.get() && view_mode.get() == 2 ? tick : "", Effect::Read, true,
                              false, false, [&] {
                                  query_mode.set(false);
                                  tabs.Active().kind = atlas::TabKind::Folder;
                                  view_mode.set(2);
                                  save_folder_view(path.get());
                                  w.Invalidate();
                                  w.FocusNamed("masonry");
                              }});
        for (const atlas::ProviderColumn& col : rows.AllProviderColumns()) {
            const std::string key = col.key();
            const std::string label =
                (col.col.id == atlas::kProvenanceColumnId &&
                 col.col.verb == atlas::kProvenanceColumnVerb)
                    ? std::string("Show indexed provenance")
                    : ("Show column: " + visible_text_controls(col.display_title()));
            it.push_back(MenuItem{label, rows.IsProviderColumnVisible(key) ? tick : "",
                                  Effect::Read, !query_mode.get() && view_mode.get() == 0,
                                  false, false, [&, key] {
                                      rows.SetProviderColumnVisible(
                                          key, !rows.IsProviderColumnVisible(key));
                                      w.Invalidate();
                                      w.FocusNamed("files");
                                  }});
        }
        it.push_back(MenuItem::sep());
        it.push_back(MenuItem{"New tab", "Ctrl+T", Effect::Read, true, false, false,
                              [&] { open_new_folder_tab(); }});
        it.push_back(MenuItem{"Refresh saved queries", "", Effect::Read, true, false, false,
                              [&] { refresh_saved_queries_list(); }});
        if (query_mode.get()) {
            it.push_back(MenuItem{"Poll live query updates", "", Effect::Read, true, false, false,
                                  [&] { poll_saved_query(); }});
        }
        for (const atlas::SavedQueryInfo& sq : query_rows.Model().Queries()) {
            const bool active_q = query_mode.get() && query_rows.Model().ActiveQuery() == sq.name;
            MenuItem qi{"Query: " + visible_text_controls(sq.display_title()),
                        active_q ? tick : "", Effect::Read, !sq.broken(), false, false,
                        [&, sq] { open_saved_query_tab(sq); }};
            if (sq.broken()) qi.note = visible_text_controls(sq.error);
            it.push_back(std::move(qi));
        }
        it.push_back(MenuItem::sep());
        const std::vector<float> column_deltas = ListColumnResizeDeltas(list);
        const bool custom_columns = std::any_of(column_deltas.begin(), column_deltas.end(),
                                                [](float delta) { return std::abs(delta) > 0.5f; });
        it.push_back(MenuItem{"Reset column widths", "", Effect::Read,
                              view_mode.get() == 0 && custom_columns, false, false, [&] {
                                  ListSetColumnResizeDeltas(list, {});
                                  if (save_folder_view) save_folder_view(path.get());
                                  w.Invalidate();
                              }});
        it.push_back(MenuItem{"Glass sidebar", glass_sidebar.get() ? tick : "", Effect::Read, true,
                              false, false, [&] {
                                  const bool enabled = !glass_sidebar.get();
                                  glass_sidebar.set(enabled);
                                  w.env().sidebar.a = enabled ? 232 : 255;
                                  w.SetTransparentSurface(enabled || panel_effect_enabled);
                              }});
        it.push_back(MenuItem{"Manual arrangement", rows.ManualOrderEnabled() ? tick : "",
                              Effect::Read, view_mode.get() == 2, false, false, [&] {
                                  if (rows.ManualOrderEnabled()) rows.ClearManualOrder();
                                  else rows.SetManualOrder({});
                                  restore_selection();
                                  save_folder_view(path.get());
                                  w.Invalidate();
                              }});
        const char* density_names[] = {"Masonry density: compact", "Masonry density: comfortable",
                                       "Masonry density: spacious"};
        for (int d = 0; d < 3; ++d) {
            it.push_back(MenuItem{density_names[d], masonry_density.get() == d ? tick : "",
                                  Effect::Read, view_mode.get() == 2, false, false, [&, d] {
                                      masonry_density.set(d);
                                      GallerySetDensity(gallery, d);
                                  save_folder_view(path.get());
                                      w.Invalidate();
                                  }});
        }
        return it;
    };

    auto sort_filter_items = [&]() -> std::vector<MenuItem> {
        const char* tick = "\xe2\x9c\x93";
        std::vector<MenuItem> it;
        const char* names[4] = {"Sort by name", "Sort by type", "Sort by size", "Sort by modified"};
        static constexpr int sort_columns[4] = {0, 3, 1, 2};
        for (int c = 0; c < 4; c++) {
            it.push_back(MenuItem{names[c], rows.SortColumn() == sort_columns[c] ? tick : "", Effect::Read,
                                  true, false, false, [&, c] {
                                      const int column = sort_columns[c];
                                      const bool ascending = rows.SortColumn() == column
                                          ? !rows.SortAscending() : true;
                                      // Choosing a sort is an explicit request to leave a
                                      // hand-arranged Masonry order; otherwise the menu's sort
                                      // choice appears to do nothing while manual_ dominates
                                      // sort_locked().
                                      if (rows.ManualOrderEnabled()) rows.ClearManualOrder();
                                      rows.Sort(column, ascending);
                                      restore_selection();
                                      save_folder_view(path.get());
                                      w.Invalidate();
                                  }});
        }
        it.push_back(MenuItem::sep());
        it.push_back(MenuItem{"Manual arrangement", rows.ManualOrderEnabled() ? tick : "",
                              Effect::Read, view_mode.get() == 2, false, false, [&] {
                                  if (rows.ManualOrderEnabled()) rows.ClearManualOrder();
                                  else rows.SetManualOrder({});
                                  restore_selection();
                                  save_folder_view(path.get());
                                  w.Invalidate();
                              }});
        it.push_back(MenuItem::sep());
        it.push_back(MenuItem{"Show hidden files", show_hidden.get() ? tick : "", Effect::Read,
                              true, false, false, [&] {
                                  show_hidden.set(!show_hidden.get());
                                  apply_hidden();
                              }});
        it.push_back(MenuItem::sep());
        MenuItem clear{"Clear filter", "", Effect::Read, !filter.get().empty(), false, false,
                       [&] { close_filter(); }};
        if (filter.get().empty()) clear.note = "no filter active";
        it.push_back(std::move(clear));
        return it;
    };

    // The listing and the preview, named once because the sidebar toggle holds them in both
    // arms of an Either: with the sidebar open they are the split's second pane, with it closed
    // they are the whole body. Only one arm is ever measured, placed, drawn or walked for focus,
    // which is what makes sharing the subtree between them safe rather than clever.
    Desc body = HStack({
                           (Either(query_mode, query_list,
                                   Either(list_mode, list,
                                          Either(gallery_mode, gallery, icons)))).weight(2),
                           (Reveal(preview_open,
                                        // 280 wide, the design's default, and STATED: a pane
                                        // that answers "all of it" beside a weighted sibling
                                        // starves the sibling to zero, which is how the preview
                                        // first opened over the listing instead of beside it.
                                        // 16 px padding all round, and a hairline on its left
                                        // edge: the separator between content and preview.
                                        atlas::SideBand(VStack({
                                                            (Label(preview_head)).style(TextStyle{Ratio(1.0f), true}),
                                                            preview_node,
                                                            Either(preview_video,
                                                                VStack({
                                                                    Label(video_frame_label),
                                                                    HStack({
                                                                        Slider(video_frame_position, 0.0f, 1.0f,
                                                                            [&](float position) {
                                                                                video_frame_position.set(position);
                                                                                const double at = position * video_duration.get();
                                                                                video_frame_label.set("Frame " +
                                                                                    video_timestamp(at) + " / " +
                                                                                    video_timestamp(video_duration.get()));
                                                                            }, 0.001f).weight(1),
                                                                        Button("Preview frame", [&] {
                                                                            if (preview_row >= 0 && video_duration.get() > 0.0f)
                                                                                load_preview(preview_row,
                                                                                    video_frame_position.get() * video_duration.get());
                                                                        }),
                                                                    }, 0.5f),
                                                                }, 0.5f), Spacer()),
                                                            ((TextView(preview_text)).name("preview")).weight(1),
                                                        }, 0.5f),
                                                        280, atlas::BandFill::Content,
                                                        atlas::BandEdge::Left, Insets(16, 16)),
                                        // RevealX: a side pane reveals by WIDTH. A height
                                        // reveal here kept its full width while invisible and
                                        // swallowed the list's hit test.
                                        Transition{Motion::RevealX, 160, Curve::EaseOut})).name("previewpane"),
                       },
                       0);

    // The location, built once and drawn by both chrome owners. It is the one thing in the
    // toolbar that has to survive: the contract publishes verbs, and navigation is deliberately
    // not one of them (contracts/surface/README: Back and Forward change what you are looking
    // at, not what the app does to anything), so a band built from the descriptor has nowhere to
    // put "where am I" and the app must keep drawing it.
    Desc path_text_field = TextField(path_text, nullptr,
                                     [&](const std::string& to) {
                                         path_edit.set(false);
                                         go(to);
                                         w.FocusNamed("files");
                                     },
                                     [&] {
                                         path_edit.set(false);
                                         w.FocusNamed("files");
                                     },
                                     FieldOpts{"go to…", false, 0, true}).name("pathbar");
    Node* path_input = path_text_field.get();
    Desc location = (Either(path_edit,
                            path_text_field,
                            (Breadcrumb(path,
                                        [&](const std::string& to) { go(to); },
                                        [&] { open_path_bar(); })).name("crumbs"))).name("location");

    // The toolbar's two control clusters, as functions rather than as values: when the shell draws
    // the chrome these nodes must not be built at all. A button that exists and is never placed is
    // a second copy of an affordance the header already offers, and its closure would still hold
    // the window for no reason.
    auto nav_cluster = [&]() -> Desc {
        // Cluster one: the sidebar toggle and the navigation triplet, 4 apart.
        return HStack({
                          IconButton(Glyph::Sidebar,
                                     [&] {
                                         if (current_width < 600) {
                                             last_action.set("Sidebar needs a wider window");
                                             return;
                                         }
                                         const bool was = sidebar_open.get();
                                         sidebar_open.set(!was);
                                         sidebar_preference = !was;
                                         // A toggle that fires more than once per
                                         // gesture is a bug nobody can diagnose from
                                         // "it flickers". ATLAS_TRACE makes each one
                                         // say when it happened, so a loop reported
                                         // from a live session arrives as a timestamped
                                         // count rather than an impression.
                                         if (getenv("ATLAS_TRACE")) {
                                             static int n = 0;
                                             static auto t0 = std::chrono::steady_clock::now();
                                             const double ms = std::chrono::duration<double, std::milli>(
                                                 std::chrono::steady_clock::now() - t0).count();
                                             fprintf(stderr, "ATLAS sidebar toggle #%d at %.1f ms: %s -> %s\n",
                                                     ++n, ms, was ? "open" : "closed",
                                                     was ? "closed" : "open");
                                             fflush(stderr);
                                         }
                                         w.Invalidate();
                                     }).tooltip("Toggle Places sidebar"),
                          IconButton(Glyph::Back, [&] { go_back(); }, can_back).tooltip("Back"),
                          IconButton(Glyph::Forward, [&] { go_forward(); }, can_fwd).tooltip("Forward"),
                          IconButton(Glyph::Up, [&] { go(parent_of(path.get())); },
                                     can_up).tooltip("Open parent folder"),
                      },
                      0.5f);
    };

    // Keep the text field as one node so the application accelerator can yield editing keys to
    // it. A global Delete handler otherwise treats Delete as a file operation even while the
    // filter owns keyboard focus.
    Desc filter_text = (TextField(filter, refilter, nullptr, close_filter,
                                  FieldOpts{"filter files", false, 0, false})).name("filter");
    Node* filter_input = filter_text.get();

    // Cluster two: filter, presentation, sort/filter, and preview are separate affordances.
    auto tool_cluster = [&]() -> Desc {
        Desc field = sized(filter_text, 180);
        Desc compact = Either(compact_filter_open, field,
                             IconButton(Glyph::Filter, [&] { open_filter(); })
                                 .tooltip("Filter files"));
        return HStack({
                          Either(compact_filter, compact, field),
                          MenuButton(Glyph::View, presentation_items).tooltip("Presentation"),
                          MenuButton(Glyph::More, sort_filter_items).tooltip("Sort and filter"),
                          IconButton(Glyph::Preview,
                                     [&] {
                                         if (current_width < 600) {
                                             last_action.set("Preview needs a wider window");
                                             return;
                                         }
                                         preview_preference = !preview_open.get();
                                         apply_width_band(current_width, current_height);
                                         load_preview(preview_open.get() ? selected.get() : -1);
                                         w.Invalidate();
                                     }).tooltip("Toggle Preview pane"),
                      },
                      0.5f);
    };

    // One row, two shapes. With the shell drawing the chrome the band is 36 and holds only the
    // location: the header above it carries the app, the title and the verbs, so a 44 px row of
    // Atlas's own buttons under it would be the doubling this whole path exists to stop. The
    // location stays a row of its own because the alternative -- no path anywhere on screen -- is
    // worse than a slimmer band.
    Desc chrome_row = surface_opts.shell_chrome
                          ? atlas::Band(HStack({location.weight(1)}, 1.5f), 36,
                                        atlas::BandFill::Chrome, atlas::BandEdge::Bottom,
                                        Insets(8, 8))
                          : atlas::Band(HStack({nav_cluster(), location.weight(1), tool_cluster()},
                                               1.5f),
                                        44, atlas::BandFill::Chrome, atlas::BandEdge::Bottom,
                                        Insets(8, 8));

    ShelfModel shelf;
    State<int> shelf_rev(0);
    shelf_rev.bind(&w);

    Desc shelf_bar = atlas::ShelfBar(
        &shelf, &shelf_rev,
        [&](const std::string& remove_path) {
            if (shelf.Remove(remove_path)) {
                shelf_rev.set(shelf_rev.get() + 1);
                last_action.set(shelf.Empty() ? "Cleared shelf" : "Shelf · " + shelf.Summary());
                w.Invalidate();
            }
        },
        [&] {
            if (!shelf.Empty()) {
                shelf.Clear();
                shelf_rev.set(shelf_rev.get() + 1);
                last_action.set("Cleared shelf");
                w.Invalidate();
            }
        }).name("shelfbar");

    Desc tab_strip = atlas::TabStrip(&tabs, &tab_rev, home_path,
                                     activate_tab_at, close_tab_at, open_new_folder_tab)
                         .name("tabstrip");

    Desc explorer = VStack({
        chrome_row,
        tab_strip,
        // The sidebar and the rest. The preview stays a RevealX rather than becoming a second
        // split, and the difference is real: appearing is not resizing.
        (Either(sidebar_open,
                      HSplit(tree, body, sidebar, SplitOpts{20, 40, 0.5f, 3, 45}),
                      body)).weight(1),
        shelf_bar,
        // The status bar, 26 tall with a hairline above: the count on the left and the last
        // action on the right, in one node, because two halves of one line are never drawn
        // without each knowing the other's width.
        atlas::Band((atlas::StatusLine(&status, &last_action)).name("statusline"), 26,
                    atlas::BandFill::Chrome, atlas::BandEdge::Top, Insets(8, 4)),
    }, 0);

    Desc rename_dialog = ContentDialog(
        "Rename this item?",
        "The item will keep its contents and location. Its name will change from \"" +
            rename_from.get() + "\" to \"" + rename_to.get() + "\".",
        Affirm::Apply,
        [&] {
            const std::string from = rename_src.get(), to = rename_dst.get();
            rename_confirm_open.set(false);
            if (rename_no_replace(from, to) != 0) {
                last_action.set(std::string("rename failed: ") + strerror(errno));
                w.Defer([&w] { w.FocusNamed("files"); });
                return;
            }
            last_action.set("renamed " + rename_from.get() + " → " + rename_to.get());
            places.ForgetAll();
            TreeInvalidate(w, tree);
            refresh();
            w.Defer([&w] { w.FocusNamed("files"); });
        },
        [&] {
            rename_confirm_open.set(false);
            last_action.set("rename cancelled");
            w.Defer([&w] { w.FocusNamed("files"); });
        }).name("rename-confirmation");
    Desc explorer_with_dialog = Either(rename_confirm_open, rename_dialog, explorer);

    // ---- Toolkit Selection snapshot + Unified Command Registry + Keyboard Palette ---------------
    auto row_selection_item = [&](int row) -> SelectionItem {
        SelectionItem item;
        if (row < 0 || row >= rows.Count()) return item;
        std::string raw = rows.Cell(row, 0).text;
        if (raw.empty()) return item;
        item.is_dir = raw.back() == '/';
        item.name = item.is_dir ? raw.substr(0, raw.size() - 1) : raw;
        const std::string base = path.get() == "/" ? "" : path.get();
        item.path = base + "/" + item.name;
        if (item.is_dir) {
            item.mime = "inode/directory";
        } else if (const char* im = image_mime(item.path)) {
            item.mime = im;
        } else if (const char* vm = video_mime(item.path)) {
            item.mime = vm;
        } else if (is_pdf_file(item.path)) {
            item.mime = "application/pdf";
        }
        return item;
    };

    auto current_selection = [&]() -> Selection {
        Selection sel;
        if (query_mode.get()) return sel;
        const std::vector<int> rowsel = view_mode.get() == 0 ? ListSelection(list)
                                      : view_mode.get() == 1 ? IconsSelection(icons)
                                                             : GallerySelection(gallery);
        for (int r : rowsel) {
            SelectionItem item = row_selection_item(r);
            if (!item.path.empty()) sel.items.push_back(std::move(item));
        }
        sel.cursor = selected.get();
        sel.anchor = rowsel.empty() ? -1 : rowsel.front();
        return sel;
    };

    auto toggle_focused_selection = [&] {
        if (query_mode.get() || rows.Count() <= 0) return;
        int cursor = selected.get();
        if (cursor < 0 || cursor >= rows.Count()) cursor = 0;
        Selection sel = current_selection();
        const bool added = sel.Toggle(cursor, row_selection_item(cursor));
        std::vector<int> next_rows;
        next_rows.reserve(sel.Count());
        for (const std::string& p : sel.Paths()) {
            const int r = rows.RowForIdentity(p);
            if (r >= 0) next_rows.push_back(r);
        }
        std::sort(next_rows.begin(), next_rows.end());
        next_rows.erase(std::unique(next_rows.begin(), next_rows.end()), next_rows.end());
        ListSetSelection(list, next_rows, cursor);
        IconsSetSelection(icons, next_rows, cursor);
        GallerySetSelection(gallery, next_rows, cursor);
        remember_selection(next_rows);
        report_selection(next_rows);
        if (sel.Empty()) {
            last_action.set("Cleared selection");
        } else {
            last_action.set(std::string(added ? "Selected: " : "Deselected · ") + sel.Summary());
        }
        w.Invalidate();
    };

    auto focus_active_view = [&] {
        w.FocusNamed(query_mode.get() ? "query-files"
                                      : view_mode.get() == 0 ? "files"
                                                             : view_mode.get() == 1 ? "icons"
                                                                                    : "masonry");
    };

    State<bool> palette_open(false);
    palette_open.bind(&w);
    std::shared_ptr<atlas::CommandPaletteOverlayNode> palette_overlay;

    State<bool> schema_form_open(false);
    schema_form_open.bind(&w);
    std::shared_ptr<atlas::SchemaFormOverlayNode> schema_form_overlay;

    atlas::TxDiffViewModel tx_diff_vm;
    std::string active_tx_id;
    if (const char* env_tx = getenv("ATLAS_TX_ID"); env_tx && *env_tx) active_tx_id = env_tx;
    State<bool> tx_diff_open(false);
    tx_diff_open.bind(&w);
    State<int> tx_diff_rev(0);
    tx_diff_rev.bind(&w);
    std::shared_ptr<atlas::TxDiffOverlayNode> tx_diff_overlay;

    auto build_tx_sheet_data = [](const atlas::TxDiffViewModel& vm) -> atlas::TxDiffSheetData {
        atlas::TxDiffSheetData data;
        data.tx_id = vm.TxId();
        data.base_dir = vm.BaseDir();
        data.snapshot_dir = vm.SnapshotDir();
        data.summary = vm.Summary();
        data.status_label = vm.StatusLabel();
        data.error = vm.LastError();
        data.is_error = vm.Status() == atlas::TxStatus::Error;
        data.can_commit = vm.CanCommit();
        data.can_discard = vm.CanDiscard();
        data.active_filter = static_cast<int>(vm.Filter());
        const std::vector<atlas::TxFileChange> visible = vm.VisibleChanges();
        data.rows.reserve(visible.size());
        for (const atlas::TxFileChange& ch : visible) {
            atlas::TxDiffRowView row;
            row.badge = ch.StatusBadge();
            row.path = ch.path;
            row.size_label = ch.SizeLabel();
            row.digest_short = ch.ShortDigest();
            row.provenance_badge = ch.ProvenanceBadge();
            row.taint_badge = ch.TaintBadge();
            data.rows.push_back(std::move(row));
        }
        return data;
    };

    auto open_tx_diff = [&](const std::string& tx_id) {
        if (tx_id.empty()) return;
        active_tx_id = tx_id;
        last_action.set("loading transaction diff " + tx_id + "\xe2\x80\xa6");
        if (tx_diff_overlay) tx_diff_overlay->Open();
        w.Invalidate();
        Task(
            w,
            [tx_id] {
                atlas::BusTxTransport transport;
                Json payload = Json::MakeObject();
                payload.set("tx_id", Json::MakeString(tx_id));
                return transport.Call("registry.tx.diff@v1", payload);
            },
            [&, tx_id](atlas::TxCallResult res) {
                if (tx_diff_vm.ApplyDiffResult(tx_id, res)) {
                    last_action.set("Transaction " + tx_diff_vm.TxId() + " \xc2\xb7 " +
                                    tx_diff_vm.Summary());
                } else {
                    last_action.set("Failed: " + tx_diff_vm.LastError());
                }
                tx_diff_rev.set(tx_diff_rev.get() + 1);
                if (tx_diff_overlay && tx_diff_open.get()) tx_diff_overlay->Refresh();
                w.Invalidate();
            });
    };

    auto commit_active_tx = [&] {
        if (!tx_diff_vm.CanCommit()) {
            last_action.set("Refused: transaction is " + tx_diff_vm.StatusLabel());
            w.Invalidate();
            return;
        }
        const std::string tx_id = tx_diff_vm.TxId();
        last_action.set("committing transaction " + tx_id + "\xe2\x80\xa6");
        Task(
            w,
            [tx_id] {
                atlas::BusTxTransport transport;
                Json payload = Json::MakeObject();
                payload.set("tx_id", Json::MakeString(tx_id));
                return transport.Call("registry.tx.commit@v1", payload);
            },
            [&](atlas::TxCallResult res) {
                if (tx_diff_vm.ApplyCommitResult(res)) {
                    last_action.set("Committed transaction " + tx_diff_vm.TxId() + " (" +
                                    tx_diff_vm.Summary() + ")");
                    refresh();
                } else {
                    last_action.set("Failed: " + tx_diff_vm.LastError());
                }
                tx_diff_rev.set(tx_diff_rev.get() + 1);
                if (tx_diff_overlay) tx_diff_overlay->Refresh();
                w.Invalidate();
            });
    };

    auto discard_active_tx = [&] {
        if (!tx_diff_vm.CanDiscard()) {
            last_action.set("Refused: transaction is " + tx_diff_vm.StatusLabel());
            w.Invalidate();
            return;
        }
        const std::string tx_id = tx_diff_vm.TxId();
        last_action.set("discarding transaction " + tx_id + "\xe2\x80\xa6");
        Task(
            w,
            [tx_id] {
                atlas::BusTxTransport transport;
                Json payload = Json::MakeObject();
                payload.set("tx_id", Json::MakeString(tx_id));
                return transport.Call("registry.tx.discard@v1", payload);
            },
            [&](atlas::TxCallResult res) {
                if (tx_diff_vm.ApplyDiscardResult(res)) {
                    last_action.set("Discarded transaction " + tx_diff_vm.TxId());
                } else {
                    last_action.set("Failed: " + tx_diff_vm.LastError());
                }
                tx_diff_rev.set(tx_diff_rev.get() + 1);
                if (tx_diff_overlay) tx_diff_overlay->Refresh();
                w.Invalidate();
            });
    };

    auto dispatch_shelf_batch = [&](const Selection& batch_sel, const std::string& args_json) {
        const std::vector<std::string> batch_paths = batch_sel.Paths();
        if (batch_paths.empty()) {
            last_action.set("Refused: shelf is empty");
            return;
        }
        last_action.set("running batch on " + std::to_string(batch_paths.size()) +
                        (batch_paths.size() == 1 ? " staged item\xe2\x80\xa6" : " staged items\xe2\x80\xa6"));
        struct BatchOutcome {
            std::string message;
            std::string tx_id;
        };
        Task(
            w,
            [batch_paths, args_json] {
                BatchOutcome out;
                Json parsed_args;
                if (!Json::Parse(args_json, &parsed_args) || !parsed_args.isObject()) {
                    out.message = "Failed: invalid batch form parameters";
                    return out;
                }
                const std::string app = parsed_args.getString("app");
                const std::string verb = parsed_args.getString("verb");
                const std::string mode = parsed_args.getString("mode", "snapshot-tx");
                const std::string output_dir = parsed_args.getString("output_dir");
                const Json* dry_node = parsed_args.get("dry_run");
                const bool dry_run = dry_node && dry_node->type() == Json::Bool && dry_node->asBool();

                if (dry_run) {
                    out.message = "Dry run: " + app + " / " + verb + " (" + mode + ") on " +
                                  std::to_string(batch_paths.size()) +
                                  (batch_paths.size() == 1 ? " item" : " items");
                    return out;
                }

                BusClient client;
                if (client.Connect() != B_OK) {
                    out.message = "Failed: controller is unavailable";
                    return out;
                }

                // When running in snapshot-tx mode with a target directory, open a copy-on-write
                // snapshot transaction first so Atlas can inspect and commit/discard the result.
                if (mode == "snapshot-tx" && !output_dir.empty()) {
                    BusEnvelope tx_req;
                    tx_req.kind = "request";
                    tx_req.to = "registry";
                    tx_req.verb = "registry.tx.begin@v1";
                    Json tx_payload = Json::MakeObject();
                    tx_payload.set("base_dir", Json::MakeString(output_dir));
                    tx_payload.set("label", Json::MakeString(app + "/" + verb));
                    tx_req.payload = std::move(tx_payload);
                    BusEnvelope tx_rep;
                    if (client.Call(tx_req, &tx_rep, 15000000) == B_OK) {
                        out.tx_id = tx_rep.payload.getString("tx_id");
                    }
                }

                Json inputs_arr = Json::MakeArray();
                for (const std::string& p : batch_paths) {
                    inputs_arr.push(Json::MakeString(p));
                }
                Json payload = Json::MakeObject();
                payload.set("app", Json::MakeString(app));
                payload.set("verb", Json::MakeString(verb));
                payload.set("input", Json::MakeString(batch_paths.front()));
                payload.set("inputs", std::move(inputs_arr));
                payload.set("args", parsed_args);
                if (!out.tx_id.empty()) {
                    payload.set("tx_id", Json::MakeString(out.tx_id));
                }

                BusEnvelope req;
                req.kind = "request";
                req.to = "registry";
                req.verb = "registry.invoke@v1";
                req.payload = std::move(payload);
                BusEnvelope rep;
                const status_t rc = client.Call(req, &rep, 60000000);
                if (rc != B_OK) {
                    out.message =
                        "Failed: " + bus_failure_message(rep.payload, "batch dispatch failed");
                    return out;
                }
                if (out.tx_id.empty()) {
                    out.tx_id = rep.payload.getString("tx_id");
                }
                out.message = "completed batch " + verb + " (" +
                              std::to_string(batch_paths.size()) +
                              (batch_paths.size() == 1 ? " item)" : " items)");
                return out;
            },
            [&](BatchOutcome outcome) {
                last_action.set(outcome.message);
                if (!outcome.tx_id.empty()) {
                    open_tx_diff(outcome.tx_id);
                }
                w.Invalidate();
            });
    };

    CommandRegistry commands;
    commands.Register(Command{
        "navigate.up", "Go Up", "Navigation", CommandEffect::Read,
        Shortcut{AU_MOD_ALT, 0x1e, "Alt+Up"},
        [&](const Selection&) {
            return path.get() == "/" ? EnableState::Disabled("Already at filesystem root")
                                     : EnableState::Enabled();
        },
        [&](const Selection&) { go(parent_of(path.get())); },
    });
    commands.Register(Command{
        "navigate.home", "Go Home", "Navigation", CommandEffect::Read,
        Shortcut{0, 0, ""},
        [&](const Selection&) {
            return path.get() == home_path && !query_mode.get()
                       ? EnableState::Disabled("Already in Home")
                       : EnableState::Enabled();
        },
        [&](const Selection&) {
            query_mode.set(false);
            tabs.Active().kind = atlas::TabKind::Folder;
            go(home_path);
        },
    });
    commands.Register(Command{
        "navigate.back", "Go Back", "Navigation", CommandEffect::Read,
        Shortcut{AU_MOD_ALT, 0x1c, "Alt+Left"},
        [&](const Selection&) {
            return history.empty() ? EnableState::Disabled("No back history")
                                   : EnableState::Enabled();
        },
        [&](const Selection&) { go_back(); },
    });
    commands.Register(Command{
        "navigate.forward", "Go Forward", "Navigation", CommandEffect::Read,
        Shortcut{AU_MOD_ALT, 0x1d, "Alt+Right"},
        [&](const Selection&) {
            return forward.empty() ? EnableState::Disabled("No forward history")
                                   : EnableState::Enabled();
        },
        [&](const Selection&) { go_forward(); },
    });
    commands.Register(Command{
        "navigate.refresh", "Refresh Folder", "Navigation", CommandEffect::Read,
        Shortcut{0, 0, "F5"},
        nullptr,
        [&](const Selection&) {
            refresh();
            last_action.set("refreshed");
        },
    });
    commands.Register(Command{
        "tab.new", "New Tab", "Tabs", CommandEffect::Read,
        Shortcut{AU_MOD_CTRL, 't', "Ctrl+T"},
        nullptr,
        [&](const Selection&) { open_new_folder_tab(); },
    });
    commands.Register(Command{
        "tab.close", "Close Tab", "Tabs", CommandEffect::Read,
        Shortcut{AU_MOD_CTRL, 'w', "Ctrl+W"},
        [&](const Selection&) {
            return tabs.Count() <= 1 ? EnableState::Disabled("Cannot close the last tab")
                                     : EnableState::Enabled();
        },
        [&](const Selection&) { close_tab_at(tabs.ActiveIndex()); },
    });
    commands.Register(Command{
        "view.list", "View as List", "View", CommandEffect::Read,
        Shortcut{0, 0, ""},
        [&](const Selection&) {
            return (!query_mode.get() && view_mode.get() == 0)
                       ? EnableState::Disabled("Already in List view")
                       : EnableState::Enabled();
        },
        [&](const Selection&) {
            query_mode.set(false);
            tabs.Active().kind = atlas::TabKind::Folder;
            view_mode.set(0);
            save_folder_view(path.get());
            w.Invalidate();
            w.FocusNamed("files");
        },
    });
    commands.Register(Command{
        "view.icon", "View as Icons", "View", CommandEffect::Read,
        Shortcut{0, 0, ""},
        [&](const Selection&) {
            return (!query_mode.get() && view_mode.get() == 1)
                       ? EnableState::Disabled("Already in Icons view")
                       : EnableState::Enabled();
        },
        [&](const Selection&) {
            query_mode.set(false);
            tabs.Active().kind = atlas::TabKind::Folder;
            view_mode.set(1);
            save_folder_view(path.get());
            w.Invalidate();
            w.FocusNamed("icons");
        },
    });
    commands.Register(Command{
        "view.masonry", "View as Masonry", "View", CommandEffect::Read,
        Shortcut{0, 0, ""},
        [&](const Selection&) {
            return (!query_mode.get() && view_mode.get() == 2)
                       ? EnableState::Disabled("Already in Masonry view")
                       : EnableState::Enabled();
        },
        [&](const Selection&) {
            query_mode.set(false);
            tabs.Active().kind = atlas::TabKind::Folder;
            view_mode.set(2);
            save_folder_view(path.get());
            w.Invalidate();
            w.FocusNamed("masonry");
        },
    });
    commands.Register(Command{
        "view.hidden", "Toggle Hidden Files", "View", CommandEffect::Read,
        Shortcut{AU_MOD_CTRL, 'h', "Ctrl+H"},
        nullptr,
        [&](const Selection&) {
            show_hidden.set(!show_hidden.get());
            apply_hidden();
        },
    });
    commands.Register(Command{
        "file.open", "Open", "File", CommandEffect::External,
        Shortcut{0, 0, "Enter"},
        [](const Selection& sel) {
            if (sel.Empty()) return EnableState::Disabled("Select an item first");
            if (!sel.Single()) return EnableState::Disabled("Select a single item to open");
            return EnableState::Enabled();
        },
        [&](const Selection& sel) {
            const SelectionItem* item = sel.Single();
            if (!item) return;
            if (item->is_dir) go(item->path);
            else open_default(item->path);
        },
    });
    commands.Register(Command{
        "file.copy", "Copy", "File", CommandEffect::Read,
        Shortcut{AU_MOD_CTRL, 'c', "Ctrl+C"},
        [](const Selection& sel) {
            return sel.Empty() ? EnableState::Disabled("Select one or more items first")
                               : EnableState::Enabled();
        },
        [&](const Selection& sel) {
            const std::vector<std::string> paths = sel.Paths();
            if (paths.empty()) return;
            clip->paths = paths;
            clip->versions = capture_versions(paths);
            clip->cut = false;
            w.RequestCopy(DragData::uri_list(paths).bytes);
            last_action.set("copied " + std::to_string(paths.size()) +
                            (paths.size() == 1 ? " item" : " items"));
        },
    });
    commands.Register(Command{
        "file.cut", "Cut", "File", CommandEffect::Write,
        Shortcut{AU_MOD_CTRL, 'x', "Ctrl+X"},
        [](const Selection& sel) {
            if (sel.Empty()) return EnableState::Disabled("Select one or more items first");
            const std::vector<std::string> paths = sel.Paths();
            if (std::any_of(paths.begin(), paths.end(), is_drop_grant_path)) {
                return EnableState::Disabled("Host-drop items cannot be cut");
            }
            return EnableState::Enabled();
        },
        [&](const Selection& sel) {
            const std::vector<std::string> paths = sel.Paths();
            if (paths.empty()) return;
            clip->paths = paths;
            clip->versions = capture_versions(paths);
            clip->cut = true;
            w.RequestCopy(DragData::uri_list(paths).bytes);
            last_action.set("cut " + std::to_string(paths.size()) +
                            (paths.size() == 1 ? " item" : " items"));
        },
    });
    commands.Register(Command{
        "file.paste", "Paste", "File", CommandEffect::Write,
        Shortcut{AU_MOD_CTRL, 'v', "Ctrl+V"},
        [&](const Selection&) {
            if (clip->paths.empty()) return EnableState::Disabled("Clipboard is empty");
            if (active_file_op) return EnableState::Disabled("Another file operation is running");
            return EnableState::Enabled();
        },
        [&](const Selection&) { paste_into(path.get()); },
    });
    commands.Register(Command{
        "file.new_folder", "New Folder", "File", CommandEffect::Write,
        Shortcut{AU_MOD_CTRL | AU_MOD_SHIFT, 'n', "Ctrl+Shift+N"},
        [&](const Selection&) {
            if (query_mode.get()) return EnableState::Disabled("Switch to a folder tab first");
            if (is_drop_grant_path(path.get())) {
                return EnableState::Disabled("New folders cannot be created inside a host drop");
            }
            return EnableState::Enabled();
        },
        [&](const Selection&) { new_folder(); },
    });
    commands.Register(Command{
        "file.trash", "Move to Trash", "File", CommandEffect::Destructive,
        Shortcut{0, 0, "Delete"},
        [&](const Selection& sel) {
            if (sel.Empty()) return EnableState::Disabled("Select one or more items first");
            if (active_file_op) return EnableState::Disabled("Another file operation is running");
            const std::vector<std::string> paths = sel.Paths();
            if (is_trash_files_path(path.get()) ||
                std::any_of(paths.begin(), paths.end(), is_drop_grant_path)) {
                return EnableState::Disabled("These selected items cannot be moved to Trash");
            }
            return EnableState::Enabled();
        },
        [&](const Selection& sel) {
            const std::vector<std::string> paths = sel.Paths();
            if (!paths.empty()) to_trash(paths);
        },
    });
    commands.Register(Command{
        "file.preview", "Quick Look Preview", "File", CommandEffect::Read,
        Shortcut{0, 0, "Space"},
        [&](const Selection& sel) {
            if (sel.Empty() && selected.get() < 0) {
                return EnableState::Disabled("Select an item to preview");
            }
            return EnableState::Enabled();
        },
        [&](const Selection& sel) {
            int row = sel.cursor;
            if (row < 0 && !sel.Empty()) row = rows.RowForIdentity(sel.items.front().path);
            if (row < 0) row = selected.get();
            if (row >= 0) {
                quicklook_open.set(true);
                load_preview(row);
            }
        },
    });
    commands.Register(Command{
        "file.toggle_select", "Toggle Item Selection", "Selection", CommandEffect::Read,
        Shortcut{0, 0, "Ctrl+Space"},
        [&](const Selection&) {
            if (query_mode.get() || rows.Count() <= 0) {
                return EnableState::Disabled("No folder items available");
            }
            return EnableState::Enabled();
        },
        [&](const Selection&) { toggle_focused_selection(); },
    });
    commands.Register(Command{
        "shelf.stage", "Stage Selection to Shelf", "Shelf", CommandEffect::Read,
        Shortcut{AU_MOD_CTRL | AU_MOD_SHIFT, 's', "Ctrl+Shift+S"},
        [](const Selection& sel) {
            return sel.Empty() ? EnableState::Disabled("Select one or more items to stage")
                               : EnableState::Enabled();
        },
        [&](const Selection& sel) {
            size_t added = 0;
            for (const SelectionItem& item : sel.items) {
                if (shelf.StageItem(item, read_shelf_provenance(item.path))) ++added;
            }
            shelf_rev.set(shelf_rev.get() + 1);
            last_action.set(added > 0 ? "Staged · " + shelf.Summary()
                                      : "Already on shelf · " + shelf.Summary());
            w.Invalidate();
        },
    });
    commands.Register(Command{
        "shelf.clear", "Clear Shelf", "Shelf", CommandEffect::Read,
        Shortcut{0, 0, ""},
        [&](const Selection&) {
            return shelf.Empty() ? EnableState::Disabled("Shelf is empty")
                                 : EnableState::Enabled();
        },
        [&](const Selection&) {
            shelf.Clear();
            shelf_rev.set(shelf_rev.get() + 1);
            last_action.set("Cleared shelf");
            w.Invalidate();
        },
    });
    commands.Register(Command{
        "shelf.run_batch", "Run Batch Action on Shelf", "Shelf", CommandEffect::Write,
        Shortcut{AU_MOD_CTRL | AU_MOD_SHIFT, 'b', "Ctrl+Shift+B"},
        [&](const Selection&) {
            return shelf.Empty() ? EnableState::Disabled("Shelf is empty")
                                 : EnableState::Enabled();
        },
        [&](const Selection&) {
            if (!schema_form_overlay || shelf.Empty()) return;
            const Selection batch_sel = shelf.AsSelection();
            const std::string batch_summary = shelf.Summary();
            std::string default_app = "org.aurora.batch";
            std::string default_verb = "process@v1";
            const auto groups = shelf.GroupedByProvenance();
            for (const ProvenanceGroup& g : groups) {
                if (!g.app.empty()) {
                    default_app = g.app;
                    if (!g.verb.empty()) default_verb = g.verb;
                    break;
                }
            }
            static constexpr const char* kBatchSchema = R"json({
                "type": "object",
                "required": ["app", "verb", "mode"],
                "properties": {
                    "app": {
                        "type": "string",
                        "title": "Target App",
                        "description": "App ID serving the batch verb"
                    },
                    "verb": {
                        "type": "string",
                        "title": "Verb",
                        "description": "Versioned verb to run (e.g. resize@v1)"
                    },
                    "output_dir": {
                        "type": "path",
                        "title": "Output Directory",
                        "description": "Optional target directory (used for snapshot-tx)"
                    },
                    "mode": {
                        "type": "string",
                        "title": "Execution Mode",
                        "enum": ["snapshot-tx", "copy", "in-place"],
                        "default": "snapshot-tx"
                    },
                    "dry_run": {
                        "type": "boolean",
                        "title": "Dry Run (preview only)",
                        "default": false
                    }
                }
            })json";
            std::string parse_err;
            std::optional<SchemaFormModel> parsed = SchemaFormModel::FromJson(kBatchSchema, &parse_err);
            if (!parsed) {
                last_action.set("Failed: " + parse_err);
                return;
            }
            parsed->SetValue("app", default_app);
            parsed->SetValue("verb", default_verb);
            parsed->SetValue("output_dir", path.get());
            schema_form_overlay->Open(
                std::move(*parsed), "Run Batch Action", batch_summary, "Run Batch",
                [&, batch_sel](const std::string& args_json) {
                    dispatch_shelf_batch(batch_sel, args_json);
                });
            w.Defer([&w] { w.FocusFirst(); });
        },
    });
    commands.Register(Command{
        "tx.review", "Review Snapshot Transaction", "Transaction", CommandEffect::Write,
        Shortcut{AU_MOD_CTRL | AU_MOD_SHIFT, 'd', "Ctrl+Shift+D"},
        nullptr,
        [&](const Selection&) {
            if (!tx_diff_vm.TxId().empty()) {
                if (tx_diff_overlay) {
                    tx_diff_overlay->Open();
                    w.Invalidate();
                }
                if (tx_diff_vm.Status() == atlas::TxStatus::Open) {
                    open_tx_diff(tx_diff_vm.TxId());
                }
                return;
            }
            if (!active_tx_id.empty()) {
                open_tx_diff(active_tx_id);
                return;
            }
            if (!schema_form_overlay) return;
            static constexpr const char* kTxSchema = R"json({
                "fields": [
                    {
                        "name": "tx_id",
                        "label": "Transaction ID",
                        "type": "string",
                        "required": true,
                        "description": "Snapshot transaction identifier (e.g. tx-...)"
                    }
                ]
            })json";
            std::string parse_err;
            std::optional<SchemaFormModel> parsed = SchemaFormModel::FromJson(kTxSchema, &parse_err);
            if (!parsed) {
                last_action.set("Failed: " + parse_err);
                return;
            }
            schema_form_overlay->Open(
                std::move(*parsed), "Review Snapshot Transaction",
                "Inspect file diff, provenance, and taint before committing",
                "Inspect Diff",
                [&](const std::string& args_json) {
                    Json obj;
                    if (Json::Parse(args_json, &obj) && obj.isObject()) {
                        const std::string tx_id = obj.getString("tx_id");
                        if (!tx_id.empty()) open_tx_diff(tx_id);
                    }
                });
            w.Defer([&w] { w.FocusFirst(); });
        },
    });
    commands.Register(Command{
        "palette.open", "Command Palette", "Palette", CommandEffect::Read,
        Shortcut{AU_MOD_CTRL, 'k', "Ctrl+K"},
        nullptr,
        [&](const Selection&) {
            if (palette_overlay) {
                palette_overlay->Open();
                w.Invalidate();
            }
        },
    });

    auto palette_extra_entries = [&]() -> std::vector<PaletteItem> {
        std::vector<PaletteItem> out;
        std::set<std::string> seen_places;
        auto add_place = [&](const std::string& p, const std::string& label, const char* cat) {
            if (p.empty() || !seen_places.insert(p).second) return;
            out.push_back(PaletteItem{
                std::string(cat) + ":" + p,
                label,
                cat,
                "",
                CommandEffect::Read,
                true,
                "",
                0,
                [&, p] {
                    query_mode.set(false);
                    tabs.Active().kind = atlas::TabKind::Folder;
                    go(p);
                },
            });
        };

        // Places (Home, Temporary, Trash, Bookmarks).
        add_place(home_path, "Home", "Place");
        add_place("/tmp", "Temporary", "Place");
        add_place(trash_path, "Trash", "Place");
        for (const std::string& bm : places.Bookmarks()) {
            const size_t slash = bm.find_last_of('/');
            const std::string label =
                (slash == std::string::npos || slash + 1 >= bm.size()) ? bm : bm.substr(slash + 1);
            add_place(bm, label, "Place");
        }

        // Recent locations from back/forward navigation stacks.
        for (auto it = history.rbegin(); it != history.rend(); ++it) {
            add_place(*it, *it, "Recent");
        }
        for (auto it = forward.rbegin(); it != forward.rend(); ++it) {
            add_place(*it, *it, "Recent");
        }

        // Open tabs.
        for (size_t i = 0; i < tabs.Count(); ++i) {
            const std::string title = tabs.TitleAt(i, home_path);
            out.push_back(PaletteItem{
                "tab:" + std::to_string(tabs.At(i).id),
                title,
                "Tab",
                i == tabs.ActiveIndex() ? "active" : "",
                CommandEffect::Read,
                true,
                "",
                0,
                [&, i] { activate_tab_at(i); },
            });
        }

        // Saved queries.
        for (const atlas::SavedQueryInfo& sq : query_rows.Model().Queries()) {
            PaletteItem qi;
            qi.id = "query:" + sq.name;
            qi.title = visible_text_controls(sq.display_title());
            qi.category = "Query";
            qi.effect = CommandEffect::Read;
            qi.enabled = !sq.broken();
            qi.disabled_reason = sq.broken() ? visible_text_controls(sq.error) : std::string();
            if (!sq.broken()) {
                qi.invoke = [&, sq] { open_saved_query_tab(sq); };
            }
            out.push_back(std::move(qi));
        }

        return out;
    };

    schema_form_overlay = atlas::SchemaFormOverlay(
        explorer_with_dialog, &schema_form_open,
        [&] {
            w.Invalidate();
            focus_active_view();
        });
    Desc explorer_with_form = Desc(schema_form_overlay).name("schema-form-overlay");

    tx_diff_overlay = atlas::TxDiffOverlay(
        explorer_with_form, &tx_diff_open, &tx_diff_rev,
        [&] { return build_tx_sheet_data(tx_diff_vm); },
        commit_active_tx,
        discard_active_tx,
        [&] {
            w.Invalidate();
            focus_active_view();
        },
        [&](int filter_idx) {
            tx_diff_vm.SetFilter(static_cast<atlas::TxFilter>(std::clamp(filter_idx, 0, 3)));
            tx_diff_rev.set(tx_diff_rev.get() + 1);
            if (tx_diff_overlay) tx_diff_overlay->Refresh();
            w.Invalidate();
        });
    Desc explorer_with_tx = Desc(tx_diff_overlay).name("tx-diff-overlay");

    palette_overlay = atlas::CommandPaletteOverlay(
        explorer_with_tx, &palette_open,
        [&](const std::string& q) {
            return commands.SearchPalette(q, current_selection(), palette_extra_entries());
        },
        [&] {
            w.Invalidate();
            focus_active_view();
        },
        [&](const PaletteItem& refused) {
            last_action.set("Refused: " +
                            (refused.disabled_reason.empty() ? "command unavailable"
                                                             : refused.disabled_reason));
            w.Invalidate();
        });
    Desc explorer_with_palette = Desc(palette_overlay).name("palette-overlay");

    // Quick Look replaces the browsing surface temporarily. The row cursor and its scroll
    // container remain owned by explorer, so closing the preview returns to the same place.
    Desc quicklook = atlas::Band(
        VStack({
            HStack({Label("Quick Look"), Spacer(), Label("Space or Esc to close")}, 1.0f),
            Label(preview_head).style(TextStyle{Ratio(1.0f), true}),
            quicklook_thumbnail_node,
            Either(preview_video,
                   VStack({
                       Label(video_frame_label),
                       HStack({
                           Slider(video_frame_position, 0.0f, 1.0f,
                               [&](float position) {
                                   video_frame_position.set(position);
                                   const double at = position * video_duration.get();
                                   video_frame_label.set("Frame " + video_timestamp(at) + " / " +
                                                         video_timestamp(video_duration.get()));
                               }, 0.001f).weight(1),
                           Button("Preview frame", [&] {
                               if (preview_row >= 0 && video_duration.get() > 0.0f)
                                   load_preview(preview_row,
                                       video_frame_position.get() * video_duration.get());
                           }),
                       }, 0.5f),
                   }, 0.5f), Spacer()),
            (TextView(preview_text)).weight(1),
        }, 0.75f),
        -1, atlas::BandFill::Chrome, atlas::BandEdge::Bottom, Insets(24, 20));
    Desc quicklook_page = Reveal(quicklook_open, quicklook,
                                 Transition{Motion::Fade, 130, Curve::EaseOut});
    w.SetRoot(Either(quicklook_open, quicklook_page, explorer_with_palette));

    // Focus the LIST on open, by name. FocusFirst would focus the toolbar's button, because
    // tree order is reading order and the toolbar comes first -- correct for Tab, wrong for
    // "what should the arrow keys talk to". The keyboard should work without a click.
    if (!w.FocusNamed("files")) fprintf(stderr, "atlas: could not focus the file list\n");
    // ATLAS_FOCUS=filter starts in the filter field, so a scripted run can type into it.
    if (const char* f = getenv("ATLAS_FOCUS")) w.FocusNamed(f);

    // ATLAS_OPEN_FILTER=1 opens the bar at startup, so a scripted run can measure the reveal
    // without a key injection race.
    // ATLAS_VIEW=icons starts in the grid, so a scripted run does not depend on hitting a
    // toolbar button by guessed coordinates -- which cost two runs before this existed.
    if (const char* v = getenv("ATLAS_VIEW")) {
        if (!strcmp(v, "icons")) { view_mode.set(1); w.FocusNamed("icons"); }
        else if (!strcmp(v, "gallery") || !strcmp(v, "masonry")) {
            view_mode.set(2);
            w.FocusNamed("masonry");
        }
    }
    if (getenv("ATLAS_PREVIEW")) {
        preview_preference = true;
        apply_width_band(current_width, current_height);
        if (preview_open.get()) load_preview(selected.get());
    }
    if (getenv("ATLAS_OPEN_FILTER")) {
        open_filter();
    }
    // The keys a file manager is expected to have, wherever the focus happens to be. These are
    // the ones Dolphin, Finder and every browser agree on; an explorer that needed the mouse for
    // "go up" would be one people stop using without being able to say why.
    w.SetKeyHook([&](const au_key& k) -> bool {
        if (!k.pressed) return false;
        if (palette_open.get()) {
            const bool handled = palette_overlay && palette_overlay->HandleKey(k);
            w.Invalidate();
            return handled;
        }
        if (tx_diff_open.get()) {
            const bool handled = tx_diff_overlay && tx_diff_overlay->HandleKey(k);
            w.Invalidate();
            return handled;
        }
        if (schema_form_open.get()) {
            if (schema_form_overlay && schema_form_overlay->HandleKey(k)) {
                w.Invalidate();
                return true;
            }
            if (w.focus() && schema_form_overlay && schema_form_overlay->OwnsFocus(w.focus())) {
                return false;
            }
            return true;
        }
        if (quicklook_open.get()) {
            if (k.evdev == 57 || k.evdev == 1) { // Space or Escape
                quicklook_open.set(false);
                w.FocusNamed(view_mode.get() == 0 ? "files" : view_mode.get() == 1 ? "icons" : "masonry");
                return true;
            }
            return false;
        }
        // The app hook runs before the focused widget. Let text fields and inline rename handle
        // their own editing keys before file-manager accelerators get a chance to consume them.
        if (w.focus() == filter_input || w.focus() == path_input || ListIsRenaming(list)) return false;
        if (k.evdev == 1 && active_file_op) {  // Escape cancels an in-flight Trash transfer
            active_file_op->store(true, std::memory_order_release);
            last_action.set("Cancelling file operation…");
            return true;
        }
        const bool alt = (k.mods & AU_MOD_ALT) != 0;
        const bool ctrl = (k.mods & AU_MOD_CTRL) != 0;
        const uint32_t folded = (k.raw_char >= 'A' && k.raw_char <= 'Z')
                                    ? (k.raw_char | 0x20u)
                                    : k.raw_char;
        // Ctrl+K / Ctrl+P opens the Command Palette.
        if (ctrl && !alt && (folded == 'k' || folded == 'p')) {
            if (palette_overlay) {
                palette_overlay->Open();
                w.Invalidate();
            }
            return true;
        }
        // Ctrl+Space toggles selection on the focused item (disjoint keyboard multi-select).
        if (ctrl && !alt && (k.evdev == 57 || k.raw_char == ' ')) {
            commands.InvokeById("file.toggle_select", current_selection());
            return true;
        }
        if (k.evdev == 57 && !ctrl && !alt && !filter_open.get() && !path_edit.get()) {
            if (selected.get() >= 0) {
                commands.InvokeById("file.preview", current_selection());
                return true;
            }
        }
        // Backspace, and only when Ctrl is NOT held: Ctrl+H types 0x08 on every layout, and a
        // "go up" that fired on the hidden-files shortcut would be baffling.
        if (!ctrl && k.raw_char == 0x08) { go(parent_of(path.get())); return true; }
        if (k.evdev == 63) {                                             // F5
            commands.InvokeById("navigate.refresh", current_selection());
            return true;
        }
        // A Ctrl shortcut is matched on raw_char, NOT on utf8. utf8 is what the key TYPES with
        // the modifiers applied, so Ctrl+H is 0x08 and Ctrl+A is 0x01; raw_char is the symbol
        // at level 0 of the layout, which is the letter. Matching utf8 means none of these ever
        // fire, which is exactly what happened.
        if (ctrl && (k.evdev == 15 || k.raw_char == '\t')) {              // Ctrl+Tab / Ctrl+Shift+Tab
            if (tabs.Count() > 1) {
                sync_active_tab();
                if (k.mods & AU_MOD_SHIFT) tabs.PrevTab();
                else tabs.NextTab();
                apply_active_tab();
            }
            return true;
        }
        if (ctrl && folded == 'l') {                                      // Ctrl+L: the location
            open_path_bar();
            return true;
        }
        if (ctrl && folded == 'f') {                                      // Ctrl+F: the filter
            open_filter();
            return true;
        }
        // Delete, and Shift+Delete is NOT a shortcut for destroying things here. Everything
        // goes to the trash; a modifier that silently made it permanent would be a trap.
        if (k.evdev == 111) {                                             // KEY_DELETE
            const Selection sel = current_selection();
            if (getenv("AURORA_UI_TRACE"))
                fprintf(stderr, "atlas: Delete, %zu selected\n", sel.Count());
            if (!sel.Empty()) commands.InvokeById("file.trash", sel);
            return true;
        }
        // Dispatch all registered shortcuts (Alt+Left/Right/Up, Ctrl+T/W/H/Shift+N/C/X/V)
        // through the unified CommandRegistry.
        const DispatchResult disp = commands.DispatchShortcut(k.mods, folded, current_selection());
        if (disp.matched) {
            if (disp.command_id == "tab.close" && !disp.state.enabled) return false;
            return true;
        }
        return false;
    });

    rows.SetOnChange([&w, &restore_selection] {
        w.Defer([&w, &restore_selection] {
            restore_selection();
            w.Invalidate();
        });
    });
    rows.StartWorker();
    refresh();

    // Published Atlas actions are served by this exact window identity. The bus invokes the
    // callback on its reader thread, so validate the small action envelope there, then perform all
    // selection and UI work on Window's loop. These actions intentionally operate on the current
    // selection at dispatch time; callers cannot pass arbitrary filesystem paths or bypass the
    // drop-mount restrictions used by the local menus.
    if (bus_up && !surface_action_service.empty()) {
        bus.SetRequestCallback([&](const BusEnvelope& request) {
            if (request.verb != "ui.action@v1") {
                bus.ReplyError(request, "unsupported", "Atlas only serves ui.action@v1");
                return;
            }
            const std::string app = request.payload.getString("app", "");
            const std::string action = request.payload.getString("action", "");
            const std::string input = request.payload.getString("input", "");
            const Json* args = request.payload.get("args");
            double requested_at = -1.0;
            bool bad_args = false;
            if (args && !args->isNull()) {
                if (action != "preview-frame" || !args->isObject() || args->members().size() != 1) {
                    bad_args = true;
                } else {
                    const Json* at = args->get("at_seconds");
                    if (!at || (at->type() != Json::Int && at->type() != Json::Double)) {
                        bad_args = true;
                    } else {
                        requested_at = at->asDouble();
                        bad_args = !std::isfinite(requested_at) || requested_at < 0.0 ||
                                   requested_at > 86400.0;
                    }
                }
            }
            if (app != kAppId || action.empty() || bad_args) {
                bus.ReplyError(request, "bad_request",
                               "Atlas actions require this app; preview-frame accepts only a finite at_seconds from 0 to 86400");
                return;
            }
            w.Defer([&, request, action, input, requested_at] {
                const auto refuse = [&](const char* code, const std::string& message) {
                    bus.ReplyError(request, code, message.c_str());
                    last_action.set(message);
                };
                Json result = Json::MakeObject();
                result.set("action", Json::MakeString(action));
                result.set("status", Json::MakeString("accepted"));

                if (action == "open" || action == "copy-path" || action == "rename") {
                    const std::vector<std::string> targets = selected_paths();
                    if (targets.size() != 1) {
                        refuse("selection_required", "select exactly one item first");
                        return;
                    }
                    const std::string target = targets.front();
                    if (!input.empty() && input != target) {
                        refuse("selection_mismatch", "the requested path is not the selected item in this window");
                        return;
                    }
                    const int row = rows.RowForIdentity(target);
                    if (row < 0) {
                        refuse("selection_changed", "the selected item changed or was removed");
                        return;
                    }
                    if (action == "copy-path") {
                        w.RequestCopy(target);
                        result.set("path", Json::MakeString(target));
                        last_action.set("copied path");
                    } else if (action == "open") {
                        const std::string name = rows.Cell(row, 0).text;
                        if (name.empty()) {
                            refuse("selection_changed", "the selected item changed or was removed");
                            return;
                        }
                        if (name.back() == '/') go(target);
                        else open_default(target);
                        result.set("path", Json::MakeString(target));
                        last_action.set("opened " + target);
                    } else {
                        if (is_drop_grant_path(target)) {
                            refuse("drop_restricted", "rename is unavailable for host-drop items");
                            return;
                        }
                        if (view_mode.get() != 0) {
                            view_mode.set(0);
                            w.Invalidate();
                        }
                        w.Defer([&, target] {
                            const int current = rows.RowForIdentity(target);
                            if (current < 0) {
                                last_action.set("the selected item changed or was removed");
                                return;
                            }
                            w.FocusNamed("files");
                            BeginListRename(list, current, true);
                        });
                        result.set("next_step", Json::MakeString("enter the new name in the focused rename field"));
                        last_action.set("rename started");
                    }
                } else if (action == "preview-frame") {
                    const std::vector<std::string> targets = selected_paths();
                    if (targets.size() != 1) {
                        refuse("selection_required", "select exactly one video first");
                        return;
                    }
                    const std::string target = targets.front();
                    if (!input.empty() && input != target) {
                        refuse("selection_mismatch", "the requested path is not the selected item in this window");
                        return;
                    }
                    const int row = rows.RowForIdentity(target);
                    if (row < 0 || video_mime(target) == nullptr) {
                        refuse("unsupported_type", "select a video file to preview a frame");
                        return;
                    }
                    preview_open.set(true);
                    load_preview(row, requested_at);
                    preview_action_generation.store(preview_generation.load(std::memory_order_acquire),
                                                    std::memory_order_release);
                    result.set("status", Json::MakeString("started"));
                    if (requested_at >= 0.0)
                        result.set("at_seconds", Json::MakeDouble(requested_at));
                    else
                        result.set("frame", Json::MakeString("midpoint"));
                    last_action.set(requested_at >= 0.0
                        ? "requesting video frame at " + video_timestamp(requested_at)
                        : "requesting video midpoint frame");
                } else if (action == "new-folder") {
                    if (!input.empty() && input != path.get()) {
                        refuse("directory_mismatch", "new-folder can only use the directory currently shown");
                        return;
                    }
                    if (is_drop_grant_path(path.get())) {
                        refuse("drop_restricted", "new folders cannot be created inside a host drop");
                        return;
                    }
                    if (!new_folder()) {
                        refuse("create_failed", last_action.get());
                        return;
                    }
                    result.set("next_step", Json::MakeString("enter a name in the focused rename field"));
                } else if (action == "move-to-trash") {
                    const std::vector<std::string> targets = selected_paths();
                    if (targets.empty()) {
                        refuse("selection_required", "select one or more items first");
                        return;
                    }
                    if (!input.empty() && (targets.size() != 1 || targets.front() != input)) {
                        refuse("selection_mismatch", "the requested path is not the sole selected item in this window");
                        return;
                    }
                    if (is_trash_files_path(path.get()) ||
                        std::any_of(targets.begin(), targets.end(), is_drop_grant_path)) {
                        refuse("operation_restricted", "these selected items cannot be moved to Trash");
                        return;
                    }
                    if (active_file_op) {
                        refuse("operation_busy", "another file operation is already running");
                        return;
                    }
                    to_trash(targets);
                    result.set("status", Json::MakeString("started"));
                    result.set("note", Json::MakeString("items move to recoverable Trash; progress appears in Atlas"));
                } else {
                    refuse("no_such_action", "Atlas does not offer that action");
                    return;
                }
                bus.Reply(request, result);
            });
        });
        if (bus.Register(surface_action_service.c_str()) != B_OK) {
            fprintf(stderr, "atlas: could not register surface action service %s\n",
                    surface_action_service.c_str());
            bus.SetRequestCallback({});
        } else if (getenv("AURORA_UI_TRACE")) {
            fprintf(stderr, "atlas: serving ui.action@v1 as %s\n",
                    surface_action_service.c_str());
        }
    }

    // The compositor owns the visual treatment. Atlas sends only an aggregate directory
    // inventory, its active content rectangle, and the selected row's on-screen center; paths,
    // names, MIME values and item identities stay inside the file manager. The presenter sends a
    // state change only when this bounded snapshot differs from the last one.
    const uint32_t panel_palette_seed = [] {
        try {
            return static_cast<uint32_t>(std::random_device{}());
        } catch (...) {
            // The effect is decorative; a process-local fallback is enough if the host has no
            // random source. Do not derive this seed from the directory path.
            return static_cast<uint32_t>(std::chrono::steady_clock::now()
                                             .time_since_epoch().count()) ^
                   static_cast<uint32_t>(getpid());
        }
    }();
    w.SetFrameHook([&](Window& window) {
        int policy_enabled = 0;
        uint32_t policy_motion = 0;
        const bool policy_known = au_wl_win_get_atlas_panel_policy(
            window.native(), &policy_enabled, nullptr, nullptr, nullptr, &policy_motion) != 0;
        const bool effect_enabled = policy_known && policy_enabled && policy_motion != 0;
        if (effect_enabled != panel_effect_enabled) {
            panel_effect_enabled = effect_enabled;
            ListSetPanelEffectEnabled(list, effect_enabled);
            IconsSetPanelEffectEnabled(icons, effect_enabled);
            GallerySetPanelEffectEnabled(gallery, effect_enabled);
            window.SetTransparentSurface(effect_enabled || glass_sidebar.get());
        }
        // Quick Look covers the explorer completely, so leave its last valid region in place
        // rather than submit the zero-sized region used by that separate page.
        if (quicklook_open.get()) return;
        const Desc& active = view_mode.get() == 0 ? list
                           : view_mode.get() == 1 ? icons : gallery;
        const Rect region = active.get() ? active.get()->frame : Rect{};
        if (region.w <= 0 || region.h <= 0) return;
        const DirectoryMediaCounts media = rows.MediaCounts();
        const int cursor = selected.get();
        float cx = 0.0f, cy = 0.0f;
        const bool visible = cursor >= 0 &&
            (view_mode.get() == 0 ? ListRowCenter(active, cursor, &cx, &cy)
             : view_mode.get() == 1 ? IconsRowCenter(active, cursor, &cx, &cy)
                                    : GalleryRowCenter(active, cursor, &cx, &cy));
        const size_t selected_rows = view_mode.get() == 0 ? ListSelection(active).size()
                                  : view_mode.get() == 1 ? IconsSelection(active).size()
                                                         : GallerySelection(active).size();
        uint32_t selected_x = 0, selected_y = 0;
        const uint32_t selected_count = visible ? static_cast<uint32_t>(
            std::min<size_t>(selected_rows, 1'000'000)) : 0;
        if (visible) {
            selected_x = static_cast<uint32_t>(std::clamp(
                (cx - region.x) / region.w * 10'000.0f, 0.0f, 10'000.0f));
            selected_y = static_cast<uint32_t>(std::clamp(
                (cy - region.y) / region.h * 10'000.0f, 0.0f, 10'000.0f));
        }
        (void)au_wl_win_set_atlas_panel_state(
            window.native(), std::max(0, static_cast<int>(region.x)),
            std::max(0, static_cast<int>(region.y)),
            static_cast<uint32_t>(std::clamp(region.w, 1.0f, 100'000.0f)),
            static_cast<uint32_t>(std::clamp(region.h, 1.0f, 100'000.0f)),
            panel_palette_seed,
            media.images, media.videos, media.documents, selected_x, selected_y, selected_count);
    });

    const char* fr = getenv("ATLAS_FRAMES");
    const bool force = getenv("ATLAS_FORCE") != nullptr;
    const char* ms = getenv("ATLAS_MAX_MS");
    w.Run(fr ? atoi(fr) : 0, force, ms ? atoi(ms) : 0);
    // Stop incoming actions while the Window and its UI state are still alive.
    bus.Close();
    // A close is also cancellation for an in-flight cross-filesystem operation. The worker is
    // joined below, but should not keep copying after the user has closed the window.
    if (active_file_op) active_file_op->store(true, std::memory_order_release);
    // Navigation saves the folder being left, but the currently open folder has no "leave" event
    // when the user closes Atlas. Persist it on normal shutdown so its final scroll, selection,
    // view and manual Masonry order survive the next launch too.
    save_folder_view(path.get());
    {
        std::lock_guard<std::mutex> guard(preview_callback_gate->mutex);
        preview_callback_gate->alive = false;
    }
    preview_selection.Cancel();
    for (const auto& [generation, identity] : gallery_thumb_active) {
        (void)identity;
        thumbnail_provider.Cancel(generation);
    }
    places.Stop();
    reader.Stop();
    rows.Stop();
    // Workers may still be finishing filesystem operations after Run returns. Join them before
    // this function's state cells and callbacks are destroyed; late UI completions are suppressed
    // by the Window lifetime token.
    w.ShutdownTasks();

    if (getenv("ATLAS_REPORT")) {
        const Window::Timing t = w.timing();
        printf("ATLAS dir=%s entries=%d readdir_ms=%.2f\n", dir.c_str(), rows.Total(), readdir_ms);
        printf("ATLAS frames=%zu draw_ms p50=%.3f p95=%.3f max=%.3f over_8ms=%zu\n",
               t.frames, t.p50, t.p95, t.max, t.over_8ms);
        printf("ATLAS stated=%d of %d (lstat is demand-driven: only what the list looked at)\n",
               rows.stated(), rows.Total());
        const Window::DamageStats ds = w.damage_stats();
        printf("ATLAS damage full=%zu partial=%zu mean_fraction=%.3f\n",
               ds.full, ds.partial, ds.mean_fraction);
        printf("ATLAS focusables=%zu focused=%s keys_seen=%zu\n", w.focusable_count(),
               w.focus() ? "yes" : "no", w.keys_seen());
        printf("ATLAS filter=\"%s\" matched=%d of %d open=%s\n", filter.get().c_str(),
               rows.Count(), rows.Total(), filter_open.get() ? "yes" : "no");
        printf("ATLAS motion_degraded=%zu\n", w.motion_degraded());
        printf("ATLAS last_action=\"%s\"\n", last_action.get().c_str());
        printf("ATLAS path=%s history=%zu view=%s\n", path.get().c_str(), history.size(),
               view_mode.get() == 0 ? "list" : view_mode.get() == 1 ? "icons" : "masonry");
        printf("ATLAS preview open=%s head=\"%s\" bytes=%zu first=\"%.48s\"\n",
               preview_open.get() ? "yes" : "no", preview_head.get().c_str(),
               preview_text.get().size(), preview_text.get().c_str());
        printf("ATLAS selected=%d name=%s\n", selected.get(),
               selected.get() >= 0 ? rows.Cell(selected.get(), 0).text.c_str() : "(none)");
        fflush(stdout);
    }
    return 0;
}
