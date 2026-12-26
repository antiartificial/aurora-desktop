#include "../media_cache.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

using namespace aurora::ui::media_cache;

static int checks = 0;
static int failures = 0;
static void check(bool value, const char* message) {
    ++checks;
    if (!value) { ++failures; std::fprintf(stderr, "FAIL: %s\n", message); }
}

int main() {
    char root_template[] = "/tmp/aurora-media-cache.XXXXXX";
    char* root = mkdtemp(root_template);
    check(root != nullptr, "temporary cache directory is created");
    if (!root) return 1;
    const std::string dir = std::string(root) + "/cache";
    const std::string identity = "/home/user/Pictures/photo.png";
    const std::string version = "1:42:2048:1700000000:4";
    const std::string key = Key("gallery-image-v1", identity, version, 256);

    Image image;
    image.width = 2;
    image.height = 2;
    image.argb = {0x11223344, 0x55667788, 0x99aabbcc, 0xddeeff00};
    Write(dir, key, image, 256, 256);
    auto restored = Read(dir, key, 256);
    check(restored && restored->width == 2 && restored->height == 2 &&
              restored->argb == image.argb,
          "a bounded thumbnail survives cache reuse after process restart");
    check(!Read(dir, Key("gallery-image-v1", identity, "changed-version", 256), 256),
          "changed source metadata misses the old thumbnail");
    check(!Read(dir, Key("theme-icon-v1", identity, version, 256), 256),
          "different cache classes cannot alias");
    check(!Read(dir, Key("gallery-image-v1", identity, version, 128), 128),
          "different output bounds cannot alias");

    char cache_name[32];
    std::snprintf(cache_name, sizeof cache_name, "%016llx.rgba",
                  (unsigned long long)Hash(key));
    const std::string entry = dir + "/" + cache_name;
    const std::string collision_key = "different full key with same cache filename";
    {
        const std::string collision_path = dir + "/" + [&] {
            char name[32];
            std::snprintf(name, sizeof name, "%016llx.rgba", (unsigned long long)Hash(key));
            return std::string(name);
        }();
        std::ofstream f(collision_path, std::ios::binary | std::ios::trunc);
        const uint32_t key_size = (uint32_t)collision_key.size();
        const uint32_t dims[2] = {1, 1};
        const uint32_t pixel = 0xabcdef12;
        f.write(reinterpret_cast<const char*>(&key_size), sizeof key_size);
        f.write(collision_key.data(), collision_key.size());
        f.write(reinterpret_cast<const char*>(dims), sizeof dims);
        f.write(reinterpret_cast<const char*>(&pixel), sizeof pixel);
    }
    check(!Read(dir, key, 256), "a cache filename hash collision is rejected by the full key");
    Write(dir, key, image, 256, 256);
    const std::string corrupt = dir + "/0000000000000000.rgba";
    { std::ofstream f(corrupt, std::ios::binary); f << "bad"; }
    check(!Read(dir, Key("test", "bad", "entry", 16), 16),
          "truncated and malformed entries are rejected");
    const std::string link = dir + "/0000000000000001.rgba";
    (void)symlink(entry.c_str(), link.c_str());
    check(!Read(dir, Key("test", "symlink", "entry", 256), 256),
          "cache reads do not follow symlinks");

    const std::string target = std::string(root) + "/target";
    const std::string linked_parent = std::string(root) + "/linked-parent";
    check(mkdir(target.c_str(), 0700) == 0, "symlink target directory is created");
    check(symlink(target.c_str(), linked_parent.c_str()) == 0,
          "symlinked cache parent is created");
    Write(linked_parent + "/cache", key, image, 256, 3);
    check(access((target + "/cache").c_str(), F_OK) != 0,
          "cache creation refuses a symlink in a parent component");
    check(!Directory(linked_parent + "/cache"),
          "cache directory validation refuses a symlink in a parent component");

    const std::string eviction_dir = dir + "/eviction";
    for (int i = 0; i < 5; ++i) {
        Image small{1, 1, {static_cast<uint32_t>(i)}, 0};
        Write(eviction_dir, Key("evict", std::to_string(i), "v1", 1), small, 1, 3);
    }
    size_t entries = 0;
    DIR* d = opendir(eviction_dir.c_str());
    if (d) {
        while (dirent* e = readdir(d)) {
            const std::string name = e->d_name;
            if (name.size() == 21 && name.substr(16) == ".rgba") ++entries;
        }
        closedir(d);
    }
    check(entries <= 3, "the cache enforces its configured entry cap");

    std::vector<std::thread> writers;
    for (int worker = 0; worker < 6; ++worker) {
        writers.emplace_back([&, worker] {
            for (int i = 0; i < 16; ++i) {
                Image small{1, 1, {static_cast<uint32_t>(worker * 16 + i)}, 0};
                Write(eviction_dir,
                      Key("concurrent", std::to_string(worker * 16 + i), "v1", 1),
                      small, 1, 3);
            }
        });
    }
    for (auto& writer : writers) writer.join();
    entries = 0;
    d = opendir(eviction_dir.c_str());
    if (d) {
        while (dirent* e = readdir(d)) {
            const std::string name = e->d_name;
            if (name.size() == 21 && name.substr(16) == ".rgba") ++entries;
        }
        closedir(d);
    }
    check(entries <= 3, "concurrent writers preserve the configured cache entry cap");

    unlink(link.c_str());
    unlink(entry.c_str());
    unlink(corrupt.c_str());
    unlink(linked_parent.c_str());
    rmdir(target.c_str());
    d = opendir(eviction_dir.c_str());
    if (d) {
        while (dirent* e = readdir(d)) {
            const std::string name = e->d_name;
            if (name.size() == 21 && name.substr(16) == ".rgba") unlink((eviction_dir + "/" + name).c_str());
        }
        closedir(d);
    }
    rmdir(eviction_dir.c_str());
    rmdir(dir.c_str());
    rmdir(root);
    std::printf("%d media cache checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
