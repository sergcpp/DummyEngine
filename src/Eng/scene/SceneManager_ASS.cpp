#include "SceneManager.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <numeric>
#include <regex>

#include <Net/hash/murmur.h>
#include <Ren/utils/Utils.h>
#include <Sys/AssetFile.h>
#include <Sys/Json.h>
#include <Sys/ThreadPool.h>
#include <Sys/Time_.h>

#include <Gui/Renderer.h>
#include <Gui/Utils.h>

namespace Eng::SceneManagerInternal {
const uint32_t AssetsBuildVersion = 130;

void LoadTGA(Sys::AssetFile &in_file, int w, int h, uint8_t *out_data) {
    auto in_file_size = size_t(in_file.size());

    std::vector<uint8_t> in_file_data(in_file_size);
    in_file.Read((char *)&in_file_data[0], in_file_size);

    Ren::eFormat format;
    int _w, _h;
    std::unique_ptr<uint8_t[]> pixels = Ren::ReadTGAFile(in_file_data, _w, _h, format);

    if (_w != w || _h != h) {
        return;
    }

    if (format == Ren::eFormat::RGB8) {
        int i = 0;
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                out_data[i++] = pixels[3ull * (y * w + x)];
                out_data[i++] = pixels[3ull * (y * w + x) + 1];
                out_data[i++] = pixels[3ull * (y * w + x) + 2];
                out_data[i++] = 255;
            }
        }
    } else if (format == Ren::eFormat::RGBA8) {
        int i = 0;
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                out_data[i++] = pixels[4ull * (y * w + x)];
                out_data[i++] = pixels[4ull * (y * w + x) + 1];
                out_data[i++] = pixels[4ull * (y * w + x) + 2];
                out_data[i++] = pixels[4ull * (y * w + x) + 3];
            }
        }
    } else {
        assert(false);
    }
}

std::vector<float> FlushSeams(const float *pixels, int width, int height, float invalid_threshold, int filter_size) {
    std::vector<float> temp_pixels1(pixels, pixels + 4 * width * height), temp_pixels2(4 * width * height);

    // Avoid bound checks in debug
    float *_temp_pixels1 = temp_pixels1.data(), *_temp_pixels2 = temp_pixels2.data();

    // apply dilation filter
    for (int i = 0; i < filter_size; i++) {
        bool has_invalid = false;

        for (int y = 0; y < height; y++) {
            for (int x = 0; x < width; x++) {
                const float *in_p = &_temp_pixels1[4 * (y * width + x)];
                float *out_p = &_temp_pixels2[4 * (y * width + x)];

                if (in_p[3] >= invalid_threshold) {
                    const float mul = 1.0f / in_p[3];

                    out_p[0] = in_p[0] * mul;
                    out_p[1] = in_p[1] * mul;
                    out_p[2] = in_p[2] * mul;
                    out_p[3] = in_p[3] * mul;
                } else {
                    has_invalid = true;

                    float new_p[4] = {};
                    int count = 0;

                    const int _ys[] = {y - 1, y, y + 1};
                    const int _xs[] = {x - 1, x, x + 1};
                    for (const int _y : _ys) {
                        if (_y < 0 || _y > height - 1) {
                            continue;
                        }

                        for (const int _x : _xs) {
                            if ((_x == x && _y == y) || _x < 0 || _x > width - 1) {
                                continue;
                            }

                            const float *p = &_temp_pixels1[4 * (_y * width + _x)];
                            if (p[3] >= invalid_threshold) {
                                new_p[0] += p[0];
                                new_p[1] += p[1];
                                new_p[2] += p[2];
                                new_p[3] += p[3];
                                ++count;
                            }
                        }
                    }

                    const float mul = count ? (1.0f / float(count)) : 1.0f;

                    out_p[0] = new_p[0] * mul;
                    out_p[1] = new_p[1] * mul;
                    out_p[2] = new_p[2] * mul;
                    out_p[3] = new_p[3] * mul;
                }
            }
        }

        std::swap(_temp_pixels1, _temp_pixels2);
        if (!has_invalid) {
            break;
        }
    }

    return temp_pixels1;
}

void VisitAllFiles_r(assets_context_t &ctx, const std::filesystem::path &in_folder,
                     const std::function<void(assets_context_t &ctx, const std::filesystem::path &)> &callback) {
    if (!std::filesystem::exists(in_folder)) {
        // ctx.log->Error("Cannot open folder %s", in_folder.generic_string().c_str());
        return;
    }

    for (const auto &entry : std::filesystem::directory_iterator(in_folder)) {
        if (std::filesystem::is_directory(entry.path())) {
            VisitAllFiles_r(ctx, entry.path(), callback);
        } else {
            callback(ctx, entry.path());
        }
    }
}

void VisitAllFiles_MT_r(assets_context_t &ctx, const std::filesystem::path &in_folder,
                        const std::function<void(assets_context_t &ctx, const std::filesystem::path &)> &callback,
                        Sys::ThreadPool *threads, std::deque<std::future<void>> &events) {
    if (!std::filesystem::exists(in_folder)) {
        // ctx.log->Error("Cannot open folder %s", in_folder.generic_string().c_str());
        return;
    }

    for (const auto &entry : std::filesystem::directory_iterator(in_folder)) {
        if (std::filesystem::is_directory(entry.path())) {
            VisitAllFiles_MT_r(ctx, entry.path(), callback, threads, events);
        } else {
            events.push_back(threads->Enqueue([entry, &ctx, callback]() { callback(ctx, entry.path()); }));
        }
    }
}

uint32_t HashFile(const std::filesystem::path &in_file, Ren::ILog *log) {
    std::ifstream in_file_stream(in_file, std::ios::binary | std::ios::ate);
    if (!in_file_stream) {
        return 0;
    }
    const size_t in_file_size = size_t(in_file_stream.tellg());
    in_file_stream.seekg(0, std::ios::beg);

    const size_t HashChunkSize = 8 * 1024;
    uint8_t in_file_buf[HashChunkSize];

    // log->Info("Hashing %s", in_file.generic_string().c_str());

    uint32_t hash = 0;

    for (size_t i = 0; i < in_file_size; i += HashChunkSize) {
        const size_t portion = std::min(HashChunkSize, in_file_size - i);
        in_file_stream.read((char *)&in_file_buf[0], portion);
#if 0
        hash = crc32_fast(&in_file_buf[0], portion, hash);
#else
        hash = murmur3_32(&in_file_buf[0], portion, hash);
#endif
    }

    return hash;
}

template <typename TP> std::time_t to_time_t(TP tp) {
    using namespace std::chrono;
    auto sctp = time_point_cast<system_clock::duration>(tp - TP::clock::now() + system_clock::now());
    return system_clock::to_time_t(sctp);
}

bool SkipAssetForCurrentBuild(const Ren::Bitmask<eAssetBuildFlags> flags) {
#if defined(NDEBUG)
    if (flags & eAssetBuildFlags::DebugOnly) {
        return true;
    }
#else
    if (flags & eAssetBuildFlags::ReleaseOnly) {
        return true;
    }
#endif
#if !defined(REN_GL_BACKEND)
    if (flags & eAssetBuildFlags::GLOnly) {
        return true;
    }
#endif
#if !defined(REN_VK_BACKEND)
    if (flags & eAssetBuildFlags::VKOnly) {
        return true;
    }
#endif
    return false;
}

struct AssetCache {
    Sys::JsObjectP js_db;
    Ren::HashMap32<std::string, uint32_t> texture_averages;
    Ren::HashMap32<std::string, uint32_t> file_hash_cache;

    explicit AssetCache(const Sys::MultiPoolAllocator<char> &mp_alloc) : js_db(mp_alloc) {}

    void WriteTextureAverage(const char *tex_name, const uint8_t average_color[4]) {
        uint32_t color;
        memcpy(&color, average_color, 4);
        texture_averages.Insert(tex_name, color);

        Sys::JsObjectP &js_files = js_db["files"].as_obj();
        if (const size_t i = js_files.IndexOf(tex_name); i < js_files.Size()) {
            Sys::JsObjectP &js_file = js_files[i].second.as_obj();
            if (const size_t color_ndx = js_file.IndexOf("color"); color_ndx < js_file.Size()) {
                Sys::JsNumber &js_color = js_file[color_ndx].second.as_num();
                js_color.val = double(color);
            } else {
                auto js_color = Sys::JsNumber{double(color)};
                js_file.Insert("color", js_color);
            }
        }
    }
};

void WriteTextureAverage(AssetCache &cache, const char *tex_name, const uint8_t average_color[4]) {
    cache.WriteTextureAverage(tex_name, average_color);
}

uint32_t HashFileCached(assets_context_t &ctx, const std::string &file) {
    if (const uint32_t *cached = ctx.cache->file_hash_cache.Find(file)) {
        return *cached;
    }
    const uint32_t hash = HashFile(file, ctx.log);
    ctx.cache->file_hash_cache[file] = hash;
    return hash;
}

std::string ComputeDepsSig(assets_context_t &ctx, Ren::SmallVectorImpl<std::string> &deps) {
    std::vector<uint32_t> hashes;
    hashes.reserve(deps.size());
    for (const std::string &dep : deps) {
        hashes.push_back(HashFileCached(ctx, dep));
    }
    std::sort(hashes.begin(), hashes.end());
    uint32_t sig = 0;
    for (const uint32_t h : hashes) {
        sig = murmur3_32(reinterpret_cast<const uint8_t *>(&h), sizeof(h), sig);
    }
    return std::to_string(sig);
}

// Deletes outputs of assets whose source file is gone, and drops their cache entries.
void CleanupStaleOutputs(assets_context_t &ctx) {
    std::lock_guard<std::mutex> _(ctx.cache_mtx);

    const size_t files_ndx = ctx.cache->js_db.IndexOf("files");
    if (files_ndx >= ctx.cache->js_db.Size()) {
        return;
    }

    Sys::JsObjectP &js_files = ctx.cache->js_db[files_ndx].second.as_obj();

    std::vector<std::string> stale_keys;
    for (const auto &file : js_files.elements) {
        if (!std::filesystem::exists(file.first)) {
            stale_keys.emplace_back(file.first.c_str());
        }
    }

    for (const std::string &key : stale_keys) {
        const size_t file_ndx = js_files.IndexOf(key);
        if (file_ndx >= js_files.Size()) {
            continue;
        }
        Sys::JsObjectP &js_file = js_files[file_ndx].second.as_obj();

        if (const size_t outputs_ndx = js_file.IndexOf("outputs"); outputs_ndx < js_file.Size()) {
            const Sys::JsObjectP &js_outputs = js_file[outputs_ndx].second.as_obj();
            for (const auto &output : js_outputs.elements) {
                std::error_code ec;
                std::filesystem::remove(output.first, ec);
            }
        }

        ctx.cache->texture_averages.Erase(key);
        js_files.Erase(key);

        ctx.log->Info("Removed stale asset %s", key.c_str());
    }
}

bool ProcessContinuation(assets_context_t &ctx) {
    std::function<void()> task;
    bool ret = false;
    { // grab task
        std::unique_lock<std::mutex> lock(ctx.continuations_mtx);
        if (!ctx.continuations.empty()) {
            task = std::move(ctx.continuations.front());
            ctx.continuations.pop_front();
            ret = !ctx.continuations.empty();
        }
    }
    if (task) {
        task();
    }
    return ret;
}

bool CheckAssetChanged(const std::filesystem::path &in_file, const std::filesystem::path &out_file,
                       assets_context_t &ctx) {
#if !defined(NDEBUG) && 0
    ctx.log->Info("Warning: glsl is forced to be not skipped!");
    if (in_file.extension() == ".glsl") {
        return true;
    }
#endif
    namespace fs = std::filesystem;

    if (!fs::exists(in_file)) {
        ctx.log->Error("File does not exist: %s!", in_file.generic_string().c_str());
        return false;
    }
    const time_t in_t = to_time_t(fs::last_write_time(in_file));
    const std::string in_t_str = std::to_string(in_t);

    std::lock_guard<std::mutex> _(ctx.cache_mtx);
    Sys::JsObjectP &js_files = ctx.cache->js_db["files"].as_obj();

    // const int *in_ndx = ctx.cache->db_map.Find(in_file.generic_string().c_str());
    const size_t in_ndx = js_files.IndexOf(in_file.generic_string());
    if (in_ndx < js_files.Size()) {
        bool file_not_changed = true;

        Sys::JsObjectP &js_in_file = js_files[in_ndx].second.as_obj();

        // Compute the current dependency signature. Stored dep hashes are reused when timestamps
        // match, so unchanged files are not re-read.
        bool dependencies_have_changed = false;
        std::string cur_deps_sig;
        if (const size_t deps_ndx = js_in_file.IndexOf("deps"); deps_ndx < js_in_file.Size()) {
            const Sys::JsObjectP &js_deps = js_in_file[deps_ndx].second.as_obj();
            std::vector<uint32_t> dep_hashes;
            dep_hashes.reserve(js_deps.elements.size());
            for (const auto &dep : js_deps.elements) {
                const Sys::JsObjectP &js_dep = dep.second.as_obj();

                const size_t time_ndx = js_dep.IndexOf("time"), hash_ndx = js_dep.IndexOf("hash");
                if (time_ndx >= js_dep.Size() || hash_ndx >= js_dep.Size()) {
                    dependencies_have_changed = true;
                    break;
                }

                const Sys::JsStringP &js_dep_time = js_dep[time_ndx].second.as_str();

                if (!fs::exists(dep.first)) {
                    ctx.log->Error("File does not exist: %s!", dep.first.c_str());
                    dependencies_have_changed = true;
                    break;
                }

                const auto dep_t = to_time_t(fs::last_write_time(dep.first));
                const std::string dep_t_str = std::to_string(dep_t);

                uint32_t dep_hash = {};
                if (strncmp(js_dep_time.val.c_str(), dep_t_str.c_str(), 32) == 0) {
                    dep_hash = uint32_t(strtoul(js_dep[hash_ndx].second.as_str().val.c_str(), nullptr, 10));
                } else {
                    dep_hash = HashFileCached(ctx, dep.first.c_str());
                }
                dep_hashes.push_back(dep_hash);
            }
            if (!dependencies_have_changed) {
                std::sort(dep_hashes.begin(), dep_hashes.end());
                uint32_t sig = 0;
                for (const uint32_t h : dep_hashes) {
                    sig = murmur3_32(reinterpret_cast<const uint8_t *>(&h), sizeof(h), sig);
                }
                cur_deps_sig = std::to_string(sig);
            }
        }

        if (const size_t time_ndx = js_in_file.IndexOf("time"), outputs_ndx = js_in_file.IndexOf("outputs");
            time_ndx < js_in_file.Size() && outputs_ndx < js_in_file.Size()) {
            const Sys::JsStringP &js_in_file_time = js_in_file[time_ndx].second.as_str();
            file_not_changed &= (strncmp(js_in_file_time.val.c_str(), in_t_str.c_str(), 32) == 0);

            const Sys::JsObjectP &js_outputs = js_in_file[outputs_ndx].second.as_obj();
            for (const auto &output : js_outputs.elements) {
                const Ren::Bitmask<eAssetBuildFlags> flags = Ren::Bitmask<eAssetBuildFlags>{
                    uint32_t(atoi(output.second.as_obj().at("flags").as_str().val.c_str()))};
                if (SkipAssetForCurrentBuild(flags)) {
                    continue;
                }

                // An output is stale when it was built against different dependency contents,
                // even if the input file itself never changed.
                if (!cur_deps_sig.empty()) {
                    const Sys::JsObjectP &js_output = output.second.as_obj();
                    if (const size_t sig_ndx = js_output.IndexOf("deps_hash"); sig_ndx < js_output.Size()) {
                        file_not_changed &= (js_output[sig_ndx].second.as_str().val == cur_deps_sig);
                    }
                }

                time_t out_t = {};
                if (fs::exists(output.first)) {
                    out_t = to_time_t(fs::last_write_time(output.first));
                } else {
                    file_not_changed = false;
                }
                const std::string out_t_str = std::to_string(out_t);

                const size_t in_time_ndx = output.second.as_obj().IndexOf("in_time"),
                             out_time_ndx = output.second.as_obj().IndexOf("out_time");
                if (in_time_ndx >= output.second.as_obj().Size() || out_time_ndx >= output.second.as_obj().Size()) {
                    file_not_changed = false;
                    continue;
                }

                const Sys::JsStringP &js_out_in_file_time = output.second.as_obj()[in_time_ndx].second.as_str();
                const Sys::JsStringP &js_out_file_time = output.second.as_obj()[out_time_ndx].second.as_str();

                file_not_changed &= (js_out_in_file_time.val == js_in_file_time.val);
                file_not_changed &= (strncmp(js_out_file_time.val.c_str(), out_t_str.c_str(), 32) == 0);
            }
        } else {
            file_not_changed = false;
        }

        if (!file_not_changed) {
            const uint32_t in_hash = HashFile(in_file, ctx.log);
            const std::string in_hash_str = std::to_string(in_hash);

            if (const size_t in_hash_ndx = js_in_file.IndexOf("hash"), outputs_ndx = js_in_file.IndexOf("outputs");
                in_hash_ndx < js_in_file.Size() && outputs_ndx < js_in_file.Size()) {
                const Sys::JsStringP &js_in_file_hash = js_in_file[in_hash_ndx].second.as_str();
                if (js_in_file_hash.val == in_hash_str) {
                    Sys::JsObjectP &js_outputs = js_in_file[outputs_ndx].second.as_obj();
                    for (auto &output : js_outputs.elements) {
                        const Ren::Bitmask<eAssetBuildFlags> flags = Ren::Bitmask<eAssetBuildFlags>{
                            uint32_t(atoi(output.second.as_obj().at("flags").as_str().val.c_str()))};
                        if (SkipAssetForCurrentBuild(flags)) {
                            continue;
                        }

                        Sys::JsObjectP &js_output = output.second.as_obj();

                        const size_t out_hash_ndx = js_output.IndexOf("hash");
                        if (out_hash_ndx >= js_output.Size()) {
                            file_not_changed = false;
                            continue;
                        }

                        const uint32_t out_hash = HashFile(output.first, ctx.log);
                        const std::string out_hash_str = std::to_string(out_hash);

                        const Sys::JsStringP &js_out_file_hash = js_output[out_hash_ndx].second.as_str();
                        if (js_out_file_hash.val == out_hash_str) {
                            // write new time
                            time_t out_t = {};
                            if (fs::exists(output.first)) {
                                out_t = to_time_t(fs::last_write_time(output.first));
                            } else {
                                file_not_changed = false;
                            }

                            const std::string out_t_str = std::to_string(out_t);

                            if (!js_output.Has("out_time")) {
                                js_output.Insert("out_time", Sys::JsStringP(out_t_str, *ctx.mp_alloc));
                            } else {
                                Sys::JsStringP &js_out_file_time = js_output.at("out_time").as_str();
                                js_out_file_time.val = out_t_str;
                            }

                            // The input content is unchanged; only its timestamp moved.
                            if (!js_output.Has("in_time")) {
                                js_output.Insert("in_time", Sys::JsStringP(in_t_str, *ctx.mp_alloc));
                            } else {
                                Sys::JsStringP &js_out_in_time = js_output.at("in_time").as_str();
                                js_out_in_time.val = in_t_str;
                            }
                        } else {
                            file_not_changed = false;
                        }
                    }
                } else {
                    file_not_changed = false;
                }
            } else {
                file_not_changed = false;
            }

            if (!file_not_changed) {
                // store new hash and time value
                if (!js_in_file.Has("hash")) {
                    js_in_file.Insert("hash", Sys::JsStringP(in_hash_str, *ctx.mp_alloc));
                } else {
                    Sys::JsStringP &js_in_file_hash = js_in_file["hash"].as_str();
                    js_in_file_hash.val = in_hash_str;
                }

                // write new time
                if (!js_in_file.Has("time")) {
                    js_in_file.Insert("time", Sys::JsStringP(in_t_str, *ctx.mp_alloc));
                } else {
                    Sys::JsStringP &js_in_file_time = js_in_file["time"].as_str();
                    js_in_file_time.val = in_t_str;
                }
            }
        }

        if (file_not_changed && !dependencies_have_changed) {
            // can skip
            return false;
        }

    } else {
        const uint32_t in_hash = HashFile(in_file, ctx.log);
        const std::string in_hash_str = std::to_string(in_hash);

        Sys::JsObjectP new_entry(*ctx.mp_alloc);
        new_entry.Insert("time", Sys::JsStringP(in_t_str, *ctx.mp_alloc));
        new_entry.Insert("hash", Sys::JsStringP(in_hash_str, *ctx.mp_alloc));
        js_files.Insert(in_file.generic_string(), std::move(new_entry));
    }

    return true;
}

void ReplaceTextureExtension(std::string_view platform, std::string &tex) {
    size_t n;
    if ((n = tex.find(".uncompressed")) == std::string::npos) {
        if ((n = tex.find(".tga")) != std::string::npos) {
            if (platform == "pc") {
                tex.replace(n + 1, 3, "dds");
            } else if (platform == "android") {
                tex.replace(n + 1, 3, "ktx");
            }
        } else if ((n = tex.find(".png")) != std::string::npos || (n = tex.find(".jpg")) != std::string::npos ||
                   (n = tex.find(".img")) != std::string::npos) {
            if (platform == "pc") {
                tex.replace(n + 1, 3, "dds");
            } else if (platform == "android") {
                tex.replace(n + 1, 3, "ktx");
            }
        } else if ((n = tex.find(".hdr")) != std::string::npos || (n = tex.find(".tex")) != std::string::npos) {
            tex.replace(n + 1, 3, "dds");
        }
    }
}

void LoadDB(const std::string_view out_folder, Sys::JsObjectP &out_js_assets_db) {
    const std::string file_names[] = {std::string(out_folder) + "/assets_db.json",
                                      std::string(out_folder) + "/assets_db.json1",
                                      std::string(out_folder) + "/assets_db.json2"};

    int i = 0;
    for (; i < 3; i++) {
        std::ifstream in_file(file_names[i], std::ios::binary);
        if (in_file) {
            try {
                if (out_js_assets_db.Read(in_file)) {
                    if (!out_js_assets_db.Has("version")) {
                        out_js_assets_db.Clear();
                    } else {
                        const Sys::JsStringP &js_assets_version = out_js_assets_db.at("version").as_str();
                        if (js_assets_version.val != std::to_string(AssetsBuildVersion)) {
                            out_js_assets_db.Clear();
                        }
                    }
                    break;
                } else {
                    // unsuccessful read can leave junk
                    out_js_assets_db.Clear();
                }
            } catch (...) {
                // unsuccessful read can leave junk
                out_js_assets_db.Clear();
            }
        }
    }

    if (!out_js_assets_db.Has("version")) {
        out_js_assets_db.Insert("version",
                                Sys::JsStringP{std::to_string(AssetsBuildVersion), out_js_assets_db.get_allocator()});
    } else {
        Sys::JsStringP &js_assets_version = out_js_assets_db.at("version").as_str();
        js_assets_version.val = std::to_string(AssetsBuildVersion);
    }

    if (i != 0 && !out_js_assets_db.elements.empty()) {
        // write loaded db as the most recent one
        std::ofstream out_file(file_names[0], std::ios::binary);
        try {
            out_js_assets_db.Write(out_file);
        } catch (...) {
        }
    }
}

bool WriteDB(const Sys::JsObjectP &js_db, const char *out_folder, Ren::ILog *log) {
    const std::string name1 = std::string(out_folder) + "/assets_db.json";
    const std::string name2 = std::string(out_folder) + "/assets_db.json1";
    const std::string name3 = std::string(out_folder) + "/assets_db.json2";
    const std::string temp = std::string(out_folder) + "/assets_db.json_temp";

    bool write_successful = false;

    try {
        std::ofstream out_file(temp, std::ios::binary);
        out_file.precision(std::numeric_limits<double>::max_digits10);
        js_db.Write(out_file);
        write_successful = out_file.good();
    } catch (...) {
        log->Error("Failed to write %s", temp.c_str());
    }

    if (write_successful) {
        remove(name3.c_str());
        if (rename(name2.c_str(), name3.c_str()) != 0) {
            // log->Error("Failed to rename %s -> %s", name2.c_str(), name3.c_str());
        }
        if (rename(name1.c_str(), name2.c_str()) != 0) {
            // log->Error("Failed to rename %s -> %s", name1.c_str(), name2.c_str());
        }
        if (rename(temp.c_str(), name1.c_str()) != 0) {
            // log->Error("Failed to rename %s -> %s", temp.c_str(), name1.c_str());
        }
    }

    return write_successful;
}

std::string ExtractHTMLData(assets_context_t &ctx, const char *in_file, std::string &out_caption) {
    std::ifstream src_stream(in_file, std::ios::binary | std::ios::ate);
    const int file_size = int(src_stream.tellg());
    src_stream.seekg(0, std::ios::beg);

    // TODO: buffered read?
    std::unique_ptr<char[]> in_buf(new char[file_size]);
    src_stream.read(&in_buf[0], file_size);

    std::string out_str;
    out_str.reserve(file_size);

    bool body_active = false, header_active = false;
    bool p_active = false;

    int buf_pos = 0;
    while (buf_pos < file_size) {
        int start_pos = buf_pos;

        uint32_t unicode;
        buf_pos += Gui::ConvChar_UTF8_to_Unicode(&in_buf[buf_pos], unicode);

        if (unicode == Gui::g_unicode_less_than) {
            char tag_str[32];
            int tag_str_len = 0;

            while (unicode != Gui::g_unicode_greater_than) {
                buf_pos += Gui::ConvChar_UTF8_to_Unicode(&in_buf[buf_pos], unicode);
                tag_str[tag_str_len++] = char(unicode);
            }
            tag_str[tag_str_len - 1] = '\0';

            if (strcmp(tag_str, "body") == 0) {
                body_active = true;
                continue;
            } else if (strcmp(tag_str, "/body") == 0) {
                body_active = false;
                continue;
            } else if (strcmp(tag_str, "header") == 0) {
                header_active = true;
                continue;
            } else if (strcmp(tag_str, "p") == 0) {
                p_active = true;
            } else if (strcmp(tag_str, "/p") == 0) {
                out_str += "</p>";
                p_active = false;
                continue;
            } else if (strcmp(tag_str, "/header") == 0) {
                header_active = false;
                continue;
            }
        }

        if (body_active) {
            if (p_active) {
                out_str.append(&in_buf[start_pos], buf_pos - start_pos);
            } else if (header_active) {
                out_caption.append(&in_buf[start_pos], buf_pos - start_pos);
            }
        }
    }

    return out_str;
}

static const char g_base64_chars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                     "abcdefghijklmnopqrstuvwxyz"
                                     "0123456789+/";

bool is_base64(const uint8_t c) { return (isalnum(c) || (c == '+') || (c == '/')); }

std::vector<uint8_t> base64_decode(const std::string_view encoded_string) {
    int in_len = int(encoded_string.size());
    int i = 0;
    int j = 0;
    int in_ = 0;
    uint8_t char_array_4[4], char_array_3[3];
    std::vector<uint8_t> ret;

    while (in_len-- && (encoded_string[in_] != '=') && is_base64(encoded_string[in_])) {
        char_array_4[i++] = encoded_string[in_];
        in_++;
        if (i == 4) {
            for (i = 0; i < 4; i++) {
                char_array_4[i] =
                    char(std::find(std::begin(g_base64_chars), std::end(g_base64_chars), char_array_4[i]) -
                         std::begin(g_base64_chars));
            }
            char_array_3[0] = (char_array_4[0] << 2) + ((char_array_4[1] & 0x30) >> 4);
            char_array_3[1] = ((char_array_4[1] & 0xf) << 4) + ((char_array_4[2] & 0x3c) >> 2);
            char_array_3[2] = ((char_array_4[2] & 0x3) << 6) + char_array_4[3];

            for (i = 0; (i < 3); i++)
                ret.push_back(char_array_3[i]);
            i = 0;
        }
    }

    if (i) {
        for (j = i; j < 4; j++) {
            char_array_4[j] = 0;
        }
        for (j = 0; j < 4; j++) {
            char_array_4[j] = char(std::find(std::begin(g_base64_chars), std::end(g_base64_chars), char_array_4[j]) -
                                   std::begin(g_base64_chars));
        }
        char_array_3[0] = (char_array_4[0] << 2) + ((char_array_4[1] & 0x30) >> 4);
        char_array_3[1] = ((char_array_4[1] & 0xf) << 4) + ((char_array_4[2] & 0x3c) >> 2);
        char_array_3[2] = ((char_array_4[2] & 0x3) << 6) + char_array_4[3];

        for (j = 0; (j < i - 1); j++) {
            ret.push_back(char_array_3[j]);
        }
    }

    return ret;
}

std::string uri_percent_decode(const std::string_view encoded) {
    static const auto hex_val = [](const char c) -> int {
        if (c >= '0' && c <= '9') {
            return c - '0';
        }
        if (c >= 'a' && c <= 'f') {
            return c - 'a' + 10;
        }
        if (c >= 'A' && c <= 'F') {
            return c - 'A' + 10;
        }
        return -1;
    };

    std::string ret;
    ret.reserve(encoded.size());
    for (size_t i = 0; i < encoded.size(); ++i) {
        if (encoded[i] == '%' && i + 2 < encoded.size()) {
            const int hi = hex_val(encoded[i + 1]);
            const int lo = hex_val(encoded[i + 2]);
            if (hi >= 0 && lo >= 0) {
                ret += char(hi * 16 + lo);
                i += 2;
                continue;
            }
        }
        ret += encoded[i];
    }
    return ret;
}

enum class eGLTFComponentType { Byte = 5120, UByte = 5121, Short = 5122, UShort = 5123, UInt = 5125, Float = 5126 };

bool GetTexturesAverageColor(const char *in_file, uint8_t out_color[4]);
} // namespace Eng::SceneManagerInternal

Ren::HashMap32<std::string, Eng::SceneManager::Handler> Eng::SceneManager::g_asset_handlers;

void Eng::SceneManager::RegisterAsset(const char *in_ext, const char *out_ext, const ConvertAssetFunc &convert_func) {
    g_asset_handlers[in_ext] = {out_ext, convert_func};
}

bool Eng::SceneManager::PrepareAssets(const char *in_folder, const char *out_folder, std::string_view platform,
                                      Sys::ThreadPool *p_threads, Ren::ILog *log) {
    using namespace SceneManagerInternal;

    if (!std::filesystem::is_directory(in_folder)) {
        return true;
    }

    g_asset_handlers["bff"] = {"bff", HCopy};
    g_asset_handlers["mesh"] = {"mesh", HCopy};
    g_asset_handlers["gltf"] = {"mesh", HConvGLTFToMesh};
    g_asset_handlers["anim"] = {"anim", HCopy};
    g_asset_handlers["wav"] = {"wav", HCopy};
    g_asset_handlers["ivf"] = {"ivf", HCopy};
    // g_asset_handlers["glsl"] = {"glsl", HCopy};
    g_asset_handlers["vert.glsl"] = {"vert.glsl", HCompileShader};
    g_asset_handlers["frag.glsl"] = {"frag.glsl", HCompileShader};
    g_asset_handlers["tesc.glsl"] = {"tesc.glsl", HCompileShader};
    g_asset_handlers["tese.glsl"] = {"tese.glsl", HCompileShader};
    g_asset_handlers["comp.glsl"] = {"comp.glsl", HCompileShader};
    g_asset_handlers["geom.glsl"] = {"geom.glsl", HCompileShader};
    g_asset_handlers["ttf"] = {"font", HConvTTFToFont};
    g_asset_handlers["json"] = {"json", HPreprocessJson};

    if (platform == "pc") {
        // g_asset_handlers["hdr"] = {"dds", HConvHDRToRGBM};
        g_asset_handlers["hdr"] = {"dds", HConvHDRToDDS};
        g_asset_handlers["tex"] = {"dds", HConvToDDS};
        g_asset_handlers["img"] = {"dds", HConvImgToDDS};
        // g_asset_handlers["dds"] = {"dds", HCopy};
        g_asset_handlers["rgen.glsl"] = {"rgen.glsl", HCompileShader};
        g_asset_handlers["rint.glsl"] = {"rint.glsl", HCompileShader};
        g_asset_handlers["rchit.glsl"] = {"rchit.glsl", HCompileShader};
        g_asset_handlers["rahit.glsl"] = {"rahit.glsl", HCompileShader};
        g_asset_handlers["rmiss.glsl"] = {"rmiss.glsl", HCompileShader};
        g_asset_handlers["rcall.glsl"] = {"rcall.glsl", HCompileShader};
    } else if (platform == "android") {
        // g_asset_handlers["tga"] = {"ktx", HConvToASTC};
        // g_asset_handlers["hdr"] = {"ktx", HConvHDRToRGBM};
        // g_asset_handlers["png"] = {"ktx", HConvToASTC};
        // g_asset_handlers["jpg"] = {"ktx", HConvToASTC};
        // g_asset_handlers["img"] = {"ktx", HConvImgToASTC};
        g_asset_handlers["ktx"] = {"ktx", HCopy};
    }
    g_asset_handlers["mat"] = {"mat", HPreprocessMaterial};

    g_asset_handlers["uncompressed.tga"] = {"uncompressed.tga", HCopy};
    g_asset_handlers["uncompressed.png"] = {"uncompressed.png", HCopy};
    g_asset_handlers["uncompressed.jpg"] = {"uncompressed.jpg", HCopy};

    double last_db_write = Sys::GetTimeS();
    auto convert_file = [out_folder, &last_db_write](assets_context_t &ctx, const std::filesystem::path &in_file) {
        const std::filesystem::path parent_path = in_file.parent_path();

        auto it = parent_path.begin();
        ++it;

        std::filesystem::path base_path;
        while (it != parent_path.end()) {
            base_path /= *it++;
        }

        const std::filesystem::path _ext = in_file.extension();
        if (_ext.empty()) {
            return;
        }

        const std::string filename = in_file.filename().generic_string();
        const std::string ext_str(std::find(filename.begin(), filename.end(), '.'), filename.end());
        const char *ext = ext_str.c_str() + 1;

        Handler *handler = g_asset_handlers.Find(ext);
        if (!handler) {
            // ctx.log->Info("No handler found for %s", in_file.generic_string().c_str());
            return;
        }

        std::filesystem::path out_file = out_folder / base_path / in_file.stem().stem();
        out_file += ".";
        out_file += handler->ext;

        if (!CheckAssetChanged(in_file, out_file, ctx)) {
            return;
        }

        std::error_code ec;
        std::filesystem::create_directories(out_file.parent_path());
        if (ec) {
            ctx.log->Info("Failed to create directories for %s", out_file.generic_string().c_str());
            return;
        }

        std::string in_t_str;
        if (std::filesystem::exists(in_file)) {
            const auto in_t = to_time_t(std::filesystem::last_write_time(in_file));
            in_t_str = std::to_string(in_t);
        }

        // std::lock_guard<std::mutex> _(ctx.cache_mtx);

        Ren::SmallVector<std::string, 32> dependencies;
        Ren::SmallVector<asset_output_t, 32> outputs;
        const bool res = handler->convert(ctx, in_file.generic_string().c_str(), out_file.generic_string().c_str(),
                                          dependencies, outputs);
        if (res) {
            if (outputs.empty()) {
                outputs.push_back({out_file.generic_string()});
            }

            std::lock_guard<std::mutex> _(ctx.cache_mtx);
            Sys::JsObjectP &js_files = ctx.cache->js_db["files"].as_obj();

            const size_t in_ndx = js_files.IndexOf(in_file.generic_string());
            if (in_ndx < js_files.Size()) {
                Sys::JsObjectP &js_in_file = js_files[in_ndx].second.as_obj();

                // store new outputs
                if (!js_in_file.Has("outputs")) {
                    js_in_file.Insert("outputs", Sys::JsObjectP{*ctx.mp_alloc});
                }

                Sys::JsObjectP &js_outputs = js_in_file["outputs"].as_obj();

                // Signature of the dependency contents this build was produced from.
                const std::string deps_sig = ComputeDepsSig(ctx, dependencies);

                for (const asset_output_t &_out_file : outputs) {
                    std::string out_t_str = "0", out_hash_str = "0";
                    if (std::filesystem::exists(_out_file.name)) {
                        const uint32_t out_hash = HashFile(_out_file.name, ctx.log);
                        out_hash_str = std::to_string(out_hash);

                        const auto out_t = to_time_t(std::filesystem::last_write_time(_out_file.name));
                        out_t_str = std::to_string(out_t);
                    }

                    if (!js_outputs.Has(_out_file.name)) {
                        js_outputs.Insert(_out_file.name, Sys::JsObjectP{*ctx.mp_alloc});
                    }

                    Sys::JsObjectP &js_output = js_outputs[_out_file.name].as_obj();

                    // store new flags
                    if (!js_output.Has("flags")) {
                        js_output.Insert("flags",
                                         Sys::JsStringP(std::to_string(uint32_t(_out_file.flags)), *ctx.mp_alloc));
                    } else {
                        Sys::JsStringP &js_flags = js_output["flags"].as_str();
                        js_flags.val = std::to_string(uint32_t(_out_file.flags));
                    }

                    if (SkipAssetForCurrentBuild(_out_file.flags)) {
                        continue;
                    }

                    // store new hash value
                    if (!js_output.Has("hash")) {
                        js_output.Insert("hash", Sys::JsStringP(out_hash_str, *ctx.mp_alloc));
                    } else {
                        Sys::JsStringP &js_hash = js_output["hash"].as_str();
                        js_hash.val = out_hash_str;
                    }

                    // store new time values
                    if (!js_output.Has("in_time")) {
                        js_output.Insert("in_time", Sys::JsStringP(in_t_str, *ctx.mp_alloc));
                    } else {
                        Sys::JsStringP &js_time = js_output["in_time"].as_str();
                        js_time.val = in_t_str;
                    }
                    if (!js_output.Has("out_time")) {
                        js_output.Insert("out_time", Sys::JsStringP(out_t_str, *ctx.mp_alloc));
                    } else {
                        Sys::JsStringP &js_time = js_output["out_time"].as_str();
                        js_time.val = out_t_str;
                    }
                    // Only rebuilt outputs adopt the new dependency signature; outputs skipped for
                    // this build keep their old one and stay marked stale until their own run.
                    if (!js_output.Has("deps_hash")) {
                        js_output.Insert("deps_hash", Sys::JsStringP(deps_sig, *ctx.mp_alloc));
                    } else {
                        Sys::JsStringP &js_depsig = js_output["deps_hash"].as_str();
                        js_depsig.val = deps_sig;
                    }
                }

                std::vector<std::string> obsolete_outputs;
                for (const auto &el : js_outputs.elements) {
                    if (!std::any_of(outputs.begin(), outputs.end(),
                                     [&](const asset_output_t &o) { return o.name == el.first.c_str(); })) {
                        obsolete_outputs.emplace_back(el.first.c_str());
                    }
                }
                for (const std::string &key : obsolete_outputs) {
                    js_outputs.Erase(key);
                }

                // store new dependencies list
                if (!js_in_file.Has("deps")) {
                    js_in_file.Insert("deps", Sys::JsObjectP{*ctx.mp_alloc});
                }

                Sys::JsObjectP &js_deps = js_in_file["deps"].as_obj();
                for (size_t i = 0; i < dependencies.size(); ++i) {
                    std::string dep_t_str;
                    if (std::filesystem::exists(dependencies[i])) {
                        const auto dep_t = to_time_t(std::filesystem::last_write_time(dependencies[i]));
                        dep_t_str = std::to_string(dep_t);
                    }

                    const uint32_t dep_hash = HashFileCached(ctx, dependencies[i]);
                    const std::string dep_hash_str = std::to_string(dep_hash);

                    Sys::JsObjectP js_dep(*ctx.mp_alloc);
                    js_dep.Insert("time", Sys::JsStringP(dep_t_str, *ctx.mp_alloc));
                    js_dep.Insert("hash", Sys::JsStringP(dep_hash_str, *ctx.mp_alloc));

                    js_deps[dependencies[i]] = std::move(js_dep);
                }

                std::vector<std::string> obsolete_deps;
                for (const auto &el : js_deps.elements) {
                    if (!std::any_of(dependencies.begin(), dependencies.end(),
                                     [&](const std::string &d) { return d == el.first.c_str(); })) {
                        obsolete_deps.emplace_back(el.first.c_str());
                    }
                }
                for (const std::string &key : obsolete_deps) {
                    js_deps.Erase(key);
                }
            }

            if (Sys::GetTimeS() - last_db_write > 5.0 && WriteDB(ctx.cache->js_db, out_folder, ctx.log)) {
                last_db_write = Sys::GetTimeS();
            }
        }
    };

    Sys::MultiPoolAllocator<char> mp_alloc(32, 512);
    assets_context_t ctx = {platform, log, {}, &mp_alloc};
    ctx.cache = std::make_unique<AssetCache>(*ctx.mp_alloc);

    LoadDB(out_folder, ctx.cache->js_db);

    if (const size_t files_ndx = ctx.cache->js_db.IndexOf("files"); files_ndx < ctx.cache->js_db.Size()) {
        const Sys::JsObjectP &js_files = ctx.cache->js_db[files_ndx].second.as_obj();
        for (auto it = begin(js_files.elements); it != end(js_files.elements); ++it) {
            const size_t color_ndx = it->second.as_obj().IndexOf("color");
            if (color_ndx < it->second.as_obj().Size()) {
                const Sys::JsNumber &js_color = it->second.as_obj()[color_ndx].second.as_num();
                ctx.cache->texture_averages[it->first.c_str()] = uint32_t(js_color.val);
            }
        }
    } else {
        ctx.cache->js_db.Insert("files", Sys::JsObjectP{mp_alloc});
    }

    ctx.spirv_compiler = Sys::DynLib{"./spirv_compiler"};
    if (ctx.spirv_compiler) {
        int (*initialize)() = reinterpret_cast<int (*)()>(ctx.spirv_compiler.GetProcAddress("initialize"));
        initialize();
    }

    if (p_threads) {
        std::deque<std::future<void>> events;
        VisitAllFiles_MT_r(ctx, in_folder, convert_file, p_threads, events);

        for (int i = 0; i < p_threads->workers_count(); ++i) {
            events.push_back(p_threads->Enqueue([&ctx]() {
                while (ProcessContinuation(ctx))
                    ;
            }));
        }

        for (std::future<void> &e : events) {
            e.wait();
        }
    } else {
        VisitAllFiles_r(ctx, in_folder, convert_file);
    }

    CleanupStaleOutputs(ctx);

    WriteDB(ctx.cache->js_db, out_folder, ctx.log);

    if (ctx.spirv_compiler) {
        void (*finalize)() = reinterpret_cast<void (*)()>(ctx.spirv_compiler.GetProcAddress("finalize"));
        finalize();
    }

    return true;
}

bool Eng::SceneManager::HSkip(assets_context_t &ctx, const char *in_file, const char *out_file,
                              Ren::SmallVectorImpl<std::string> &, Ren::SmallVectorImpl<asset_output_t> &) {
    ctx.log->Info("Skip %s", out_file);
    return true;
}

bool Eng::SceneManager::HCopy(assets_context_t &ctx, const char *in_file, const char *out_file,
                              Ren::SmallVectorImpl<std::string> &, Ren::SmallVectorImpl<asset_output_t> &) {
    ctx.log->Info("Copy %s", out_file);

    return std::filesystem::copy_file(in_file, out_file, std::filesystem::copy_options::overwrite_existing);
}

bool Eng::SceneManager::HConvGLTFToMesh(assets_context_t &ctx, const char *in_file, const char *out_file,
                                        Ren::SmallVectorImpl<std::string> &out_dependencies,
                                        Ren::SmallVectorImpl<asset_output_t> &) {
    using namespace SceneManagerInternal;

    ctx.log->Info("Prep %s", out_file);

    std::ifstream src_stream(in_file, std::ios::binary);
    if (!src_stream) {
        return false;
    }

    Sys::JsObject js_gltf;
    if (!js_gltf.Read(src_stream)) {
        ctx.log->Error("Failed to parse %s", in_file);
        return false;
    }

    try {
        std::vector<std::vector<uint8_t>> buffers;
        const Sys::JsArray &js_buffers = js_gltf.at("buffers").as_arr();
        for (const Sys::JsElement &js_buffer : js_buffers.elements) {
            const Sys::JsObject &js_buf = js_buffer.as_obj();

            const Sys::JsNumber &js_byte_length = js_buf.at("byteLength").as_num();
            const Sys::JsString &js_uri = js_buf.at("uri").as_str();

            if (std::string_view(js_uri.val.c_str(), 5) == "data:") {
                const size_t n = js_uri.val.find(',', 5);
                if (n != std::string::npos) {
                    std::vector<uint8_t> data = base64_decode(std::string_view(js_uri.val.c_str() + n + 1));
                    data.resize(size_t(js_byte_length.val));
                    buffers.emplace_back(std::move(data));
                } else {
                    ctx.log->Error("Unsupported URI");
                    return false;
                }
            } else {
                // external buffer file, resolved relative to the .gltf location
                std::filesystem::path buf_path(uri_percent_decode(js_uri.val));
                if (!buf_path.is_absolute()) {
                    buf_path = std::filesystem::path(in_file).parent_path() / buf_path;
                }

                std::ifstream buf_stream(buf_path, std::ios::binary | std::ios::ate);
                if (!buf_stream) {
                    ctx.log->Error("Failed to open buffer file %s", buf_path.generic_string().c_str());
                    return false;
                }
                const size_t buf_size = size_t(buf_stream.tellg());
                if (buf_size < size_t(js_byte_length.val)) {
                    ctx.log->Error("Buffer file %s is smaller than the declared byteLength",
                                   buf_path.generic_string().c_str());
                    return false;
                }
                buf_stream.seekg(0, std::ios::beg);
                std::vector<uint8_t> data(buf_size);
                buf_stream.read((char *)data.data(), std::streamsize(buf_size));
                data.resize(size_t(js_byte_length.val));
                buffers.emplace_back(std::move(data));

                const std::string dep = buf_path.generic_string();
                if (std::find(std::begin(out_dependencies), std::end(out_dependencies), dep)
                    == std::end(out_dependencies)) {
                    out_dependencies.emplace_back(dep);
                }
            }
        }

        std::vector<float> positions, normals, tangents, uvs, uvs2, weights;
        std::vector<std::string> materials;
        std::vector<std::vector<uint32_t>> indices;

        int tangents_stride = 3;

        const Sys::JsArray &js_materials = js_gltf.at("materials").as_arr();
        for (const Sys::JsElement &js_material : js_materials.elements) {
            const Sys::JsObject &js_mat = js_material.as_obj();
            materials.push_back(js_mat.at("name").as_str().val);
        }

        const Sys::JsArray &js_accessors = js_gltf.at("accessors").as_arr();
        const Sys::JsArray &js_buffer_views = js_gltf.at("bufferViews").as_arr();

        const Sys::JsArray &js_meshes = js_gltf.at("meshes").as_arr();
        if (js_meshes.Size() == 1) {
            const Sys::JsObject &js_mesh = js_meshes.at(0).as_obj();

            const Sys::JsArray &js_primitives = js_mesh.at("primitives").as_arr();
            for (const Sys::JsElement &js_primitive : js_primitives.elements) {
                const Sys::JsObject &js_prim = js_primitive.as_obj();

                const Sys::JsObject &js_attributes = js_prim.at("attributes").as_obj();
                const uint32_t index_offset = uint32_t(positions.size()) / 3;

                { // parse positions
                    const int pos_ndx = int(js_attributes.at("POSITION").as_num().val);
                    const Sys::JsObject &js_pos_accessor = js_accessors.at(pos_ndx).as_obj();
                    const Sys::JsObject &js_pos_view =
                        js_buffer_views.at(int(js_pos_accessor.at("bufferView").as_num().val)).as_obj();
                    assert(int(js_pos_accessor.at("componentType").as_num().val) == int(eGLTFComponentType::Float));
                    assert(js_pos_accessor.at("type").as_str().val == "VEC3");

                    const auto &pos_buf = buffers[int(js_pos_view.at("buffer").as_num().val)];
                    const int pos_byte_len = int(js_pos_view.at("byteLength").as_num().val);
                    const int pos_byte_off = int(js_pos_view.at("byteOffset").as_num().val);
                    assert((pos_byte_len % sizeof(float)) == 0);
                    const size_t pos_off = positions.size();
                    positions.resize(positions.size() + pos_byte_len / sizeof(float));
                    memcpy(&positions[pos_off], &pos_buf[pos_byte_off], pos_byte_len);
                }

                { // parse normals
                    const int norm_ndx = int(js_attributes.at("NORMAL").as_num().val);
                    const Sys::JsObject &js_norm_accessor = js_accessors.at(norm_ndx).as_obj();
                    const Sys::JsObject &js_norm_view =
                        js_buffer_views.at(int(js_norm_accessor.at("bufferView").as_num().val)).as_obj();
                    assert(int(js_norm_accessor.at("componentType").as_num().val) == int(eGLTFComponentType::Float));
                    assert(js_norm_accessor.at("type").as_str().val == "VEC3");

                    const auto &norm_buf = buffers[int(js_norm_view.at("buffer").as_num().val)];
                    const int norm_byte_len = int(js_norm_view.at("byteLength").as_num().val);
                    const int norm_byte_off = int(js_norm_view.at("byteOffset").as_num().val);
                    assert((norm_byte_len % sizeof(float)) == 0);
                    const size_t norm_off = normals.size();
                    normals.resize(normals.size() + norm_byte_len / sizeof(float));
                    memcpy(&normals[norm_off], &norm_buf[norm_byte_off], norm_byte_len);
                }

                { // parse uvs
                    const int uvs_ndx = int(js_attributes.at("TEXCOORD_0").as_num().val);
                    const Sys::JsObject &js_uvs_accessor = js_accessors.at(uvs_ndx).as_obj();
                    const Sys::JsObject &js_uvs_view =
                        js_buffer_views.at(int(js_uvs_accessor.at("bufferView").as_num().val)).as_obj();
                    assert(int(js_uvs_accessor.at("componentType").as_num().val) == int(eGLTFComponentType::Float));
                    assert(js_uvs_accessor.at("type").as_str().val == "VEC2");

                    const auto &uvs_buf = buffers[int(js_uvs_view.at("buffer").as_num().val)];
                    const int uvs_byte_len = int(js_uvs_view.at("byteLength").as_num().val);
                    const int uvs_byte_off = int(js_uvs_view.at("byteOffset").as_num().val);
                    assert((uvs_byte_len % sizeof(float)) == 0);
                    const size_t uvs_off = uvs.size();
                    uvs.resize(uvs.size() + uvs_byte_len / sizeof(float));
                    memcpy(&uvs[uvs_off], &uvs_buf[uvs_byte_off], uvs_byte_len);
                }

                if (const size_t tangent_ndx = js_attributes.IndexOf("TANGENT"); tangent_ndx < js_attributes.Size()) {
                    const int tan_ndx = int(js_attributes[tangent_ndx].second.as_num().val);
                    const Sys::JsObject &js_tan_accessor = js_accessors.at(tan_ndx).as_obj();
                    const Sys::JsObject &js_tan_view =
                        js_buffer_views.at(int(js_tan_accessor.at("bufferView").as_num().val)).as_obj();
                    assert(int(js_tan_accessor.at("componentType").as_num().val) == int(eGLTFComponentType::Float));
                    assert(js_tan_accessor.at("type").as_str().val == "VEC4");

                    const auto &tan_buf = buffers[int(js_tan_view.at("buffer").as_num().val)];
                    const int tan_byte_len = int(js_tan_view.at("byteLength").as_num().val);
                    const int tan_byte_off = int(js_tan_view.at("byteOffset").as_num().val);
                    assert((tan_byte_len % sizeof(float)) == 0);
                    const size_t tan_off = tangents.size();
                    tangents.resize(tangents.size() + tan_byte_len / sizeof(float));
                    memcpy(&tangents[tan_off], &tan_buf[tan_byte_off], tan_byte_len);

                    tangents_stride = 4;
                }

                { // parse indices
                    const int indices_ndx = int(js_prim.at("indices").as_num().val);
                    const Sys::JsObject &js_indices_accessor = js_accessors.at(indices_ndx).as_obj();
                    const Sys::JsObject &js_indices_view =
                        js_buffer_views.at(int(js_indices_accessor.at("bufferView").as_num().val)).as_obj();
                    const auto comp_type = eGLTFComponentType(js_indices_accessor.at("componentType").as_num().val);
                    assert(js_indices_accessor.at("type").as_str().val == "SCALAR");

                    const auto &indices_buf = buffers[int(js_indices_view.at("buffer").as_num().val)];
                    const int indices_byte_len = int(js_indices_view.at("byteLength").as_num().val);
                    const int indices_byte_off = int(js_indices_view.at("byteOffset").as_num().val);
                    auto &ndx = indices.emplace_back();
                    if (comp_type == eGLTFComponentType::UByte) {
                        ndx.resize(indices_byte_len);
                        const uint8_t *src = &indices_buf[indices_byte_off];
                        for (uint32_t &n : ndx) {
                            n = index_offset + uint32_t(*src++);
                        }
                    } else if (comp_type == eGLTFComponentType::UShort) {
                        ndx.resize(indices_byte_len / sizeof(uint16_t));
                        const auto *src = reinterpret_cast<const uint16_t *>(&indices_buf[indices_byte_off]);
                        for (uint32_t &n : ndx) {
                            n = index_offset + uint32_t(*src++);
                        }
                    } else if (comp_type == eGLTFComponentType::UInt) {
                        ndx.resize(indices_byte_len / sizeof(uint32_t));
                        const auto *src = reinterpret_cast<const uint32_t *>(&indices_buf[indices_byte_off]);
                        for (uint32_t &n : ndx) {
                            n = index_offset + uint32_t(*src++);
                        }
                    } else {
                        ctx.log->Error("Unsupported indices format");
                        return false;
                    }
                }
            }

            int vertex_count = int(positions.size() / 3);
            uvs2.resize(2 * vertex_count, 0.0f);

            if (tangents.empty()) {
                // generate tangents
                std::vector<Ren::vertex_t> vertices(vertex_count);

                for (int i = 0; i < vertex_count; ++i) {
                    memcpy(&vertices[i].p[0], &positions[i * 3ull], sizeof(float) * 3);
                    memcpy(&vertices[i].n[0], &normals[i * 3ull], sizeof(float) * 3);
                    memset(&vertices[i].b[0], 0, sizeof(float) * 3);
                    memcpy(&vertices[i].t[0][0], &uvs[i * 2ull], sizeof(float) * 2);
                    vertices[i].t[1][0] = vertices[i].t[1][1] = 0;
                    vertices[i].index = i;
                }

                Ren::ComputeTangentBasis(vertices, &indices[0], int(indices.size()));

                tangents.resize(vertices.size() * 3);

                for (size_t i = 0; i < vertices.size(); ++i) {
                    vertices[i].b[0] = -vertices[i].b[0];
                    vertices[i].b[1] = -vertices[i].b[1];
                    vertices[i].b[2] = -vertices[i].b[2];
                    memcpy(&tangents[i * 3], &vertices[i].b[0], sizeof(float) * 3);
                }

                for (int i = vertex_count; i < int(vertices.size()); ++i) {
                    positions.push_back(vertices[i].p[0]);
                    positions.push_back(vertices[i].p[1]);
                    positions.push_back(vertices[i].p[2]);
                    normals.push_back(vertices[i].n[0]);
                    normals.push_back(vertices[i].n[1]);
                    normals.push_back(vertices[i].n[2]);
                    uvs.push_back(vertices[i].t[0][0]);
                    uvs.push_back(vertices[i].t[0][1]);
                    uvs2.push_back(vertices[i].t[1][0]);
                    uvs2.push_back(vertices[i].t[1][1]);
                }

                vertex_count = int(vertices.size());
            }

#ifdef NDEBUG
            const bool OptimizeMesh = false;
#else
            const bool OptimizeMesh = false;
#endif

            std::vector<std::vector<uint32_t>> reordered_indices;
            if (OptimizeMesh) {
                for (std::vector<uint32_t> &index_group : indices) {
                    std::vector<uint32_t> &cur_strip = reordered_indices.emplace_back();
                    cur_strip.resize(index_group.size());
                    Ren::ReorderTriangleIndices(&index_group[0], uint32_t(index_group.size()), uint32_t(vertex_count),
                                                &cur_strip[0]);
                }
            } else {
                reordered_indices = indices;
            }

            struct MeshChunk {
                uint32_t index, num_indices;
                uint32_t alpha;

                MeshChunk(uint32_t ndx, uint32_t num, uint32_t has_alpha)
                    : index(ndx), num_indices(num), alpha(has_alpha) {}
            };
            std::vector<uint32_t> total_indices;
            std::vector<MeshChunk> total_chunks;

            for (int i = 0; i < int(reordered_indices.size()); ++i) {
                total_chunks.emplace_back(uint32_t(total_indices.size()), uint32_t(reordered_indices[i].size()), 0);
                total_indices.insert(end(total_indices), begin(reordered_indices[i]), end(reordered_indices[i]));
            }

            std::ofstream out_f(out_file, std::ios::binary);
            out_f.write("STATIC_MESH\0", 12);

            struct Header {
                int32_t num_chunks;
                Ren::mesh_chunk_pos_t p[7];
            } file_header = {};
            file_header.num_chunks = 5;

            Ren::MeshFileInfo mesh_info = {};
            for (int i = 0; i < vertex_count; ++i) {
                for (int j : {0, 1, 2}) {
                    mesh_info.bbox_min[j] = fminf(mesh_info.bbox_min[j], positions[i * 3 + j]);
                    mesh_info.bbox_max[j] = fmaxf(mesh_info.bbox_max[j], positions[i * 3 + j]);
                }
            }

            const int32_t header_size = sizeof(int32_t) + file_header.num_chunks * sizeof(Ren::mesh_chunk_pos_t);
            int32_t file_offset = 12 + header_size;

            file_header.p[int(Ren::eMeshFileChunk::Info)].offset = file_offset;
            file_header.p[int(Ren::eMeshFileChunk::Info)].length = sizeof(Ren::MeshFileInfo);
            file_offset += file_header.p[int(Ren::eMeshFileChunk::Info)].length;

            file_header.p[int(Ren::eMeshFileChunk::VtxAttributes)].offset = file_offset;
            file_header.p[int(Ren::eMeshFileChunk::VtxAttributes)].length =
                int32_t(sizeof(float) * (positions.size() / 3) * 13);
            file_offset += file_header.p[int(Ren::eMeshFileChunk::VtxAttributes)].length;

            file_header.p[int(Ren::eMeshFileChunk::TriIndices)].offset = file_offset;
            file_header.p[int(Ren::eMeshFileChunk::TriIndices)].length =
                int32_t(sizeof(uint32_t) * total_indices.size());
            file_offset += file_header.p[int(Ren::eMeshFileChunk::TriIndices)].length;

            file_header.p[int(Ren::eMeshFileChunk::Materials)].offset = file_offset;
            file_header.p[int(Ren::eMeshFileChunk::Materials)].length = int32_t(64 * materials.size());
            file_offset += file_header.p[int(Ren::eMeshFileChunk::Materials)].length;

            file_header.p[int(Ren::eMeshFileChunk::TriGroups)].offset = file_offset;
            file_header.p[int(Ren::eMeshFileChunk::TriGroups)].length =
                int32_t(sizeof(MeshChunk) * total_chunks.size());
            file_offset += file_header.p[int(Ren::eMeshFileChunk::TriGroups)].length;

            out_f.write((char *)&file_header, header_size);
            out_f.write((char *)&mesh_info, sizeof(Ren::MeshFileInfo));

            for (int i = 0; i < int(positions.size()) / 3; ++i) {
                out_f.write((char *)&positions[i * 3ull], sizeof(float) * 3);
                out_f.write((char *)&normals[i * 3ull], sizeof(float) * 3);
                out_f.write((char *)&tangents[i * tangents_stride], sizeof(float) * 3);
                out_f.write((char *)&uvs[i * 2ull], sizeof(float) * 2);
                out_f.write((char *)&uvs2[i * 2ull], sizeof(float) * 2);
            }

            out_f.write((char *)&total_indices[0], sizeof(uint32_t) * total_indices.size());

            for (const std::string &str : materials) {
                std::string name = str;
                name += ".mat";
                name.resize(64);
                out_f.write(name.c_str(), 64);
            }

            out_f.write((char *)&total_chunks[0], sizeof(MeshChunk) * total_chunks.size());
        } else {
            ctx.log->Error("Multiple meshes are not supported");
            return false;
        }
    } catch (...) {
        ctx.log->Error("Failed to parse %s", in_file);
        return false;
    }

    return true;
}

bool Eng::SceneManager::HPreprocessMaterial(assets_context_t &ctx, const char *in_file, const char *out_file,
                                            Ren::SmallVectorImpl<std::string> &out_dependencies,
                                            Ren::SmallVectorImpl<asset_output_t> &) {
    ctx.log->Info("Prep %s", out_file);

    std::ifstream src_stream(in_file, std::ios::binary);
    if (!src_stream) {
        return false;
    }
    std::ofstream dst_stream(out_file, std::ios::binary);

    std::string line;
    while (std::getline(src_stream, line)) {
        if (!line.empty()) {
            if (line.back() == '\n' || line.back() == '\r') {
                line.pop_back();
            }

            if (line.rfind("textures:", 0) == 0) {
                dst_stream << line << "\n";
                while (std::getline(src_stream, line)) {
                    if (line.rfind("    - ", 0) != 0) {
                        break;
                    }

                    if (line.back() == '\n' || line.back() == '\r') {
                        line.pop_back();
                    }

                    std::string tex_val = line.substr(6);
                    if (!tex_val.empty() && tex_val[0] == '"') { // quoted names may contain spaces
                        const size_t n = tex_val.find('"', 1);
                        if (n != std::string::npos) {
                            tex_val = tex_val.substr(1, n - 1);
                        }
                    } else {
                        const size_t n = tex_val.find(' ');
                        if (n != std::string::npos) {
                            tex_val = tex_val.substr(0, n);
                        }
                    }
                    const std::string tex_name = "assets/textures/" + tex_val;

                    auto it = std::find(std::begin(out_dependencies), std::end(out_dependencies), tex_name);
                    if (it == std::end(out_dependencies)) {
                        out_dependencies.emplace_back(tex_name);
                    }

                    uint8_t average_color[4] = {0, 255, 255, 255};

                    bool found_cached = false;
                    { // texture_averages is shared between threads
                        std::lock_guard<std::mutex> _(ctx.cache_mtx);
                        if (const uint32_t *cached_color = ctx.cache->texture_averages.Find(tex_name.c_str())) {
                            memcpy(average_color, cached_color, 4);
                            found_cached = true;
                        }
                    }
                    if (!found_cached) {
                        if (!SceneManagerInternal::GetTexturesAverageColor(tex_name.c_str(), average_color)) {
                            ctx.log->Error("Failed to get average color of %s", tex_name.c_str());
                        } else {
                            std::lock_guard<std::mutex> _(ctx.cache_mtx);
                            ctx.cache->WriteTextureAverage(tex_name.c_str(), average_color);
                        }
                    }

                    SceneManagerInternal::ReplaceTextureExtension(ctx.platform, line);

                    static char const hex_chars[16] = {'0', '1', '2', '3', '4', '5', '6', '7',
                                                       '8', '9', 'A', 'B', 'C', 'D', 'E', 'F'};
                    line += " #";
                    for (int i = 0; i < 4; i++) {
                        line += hex_chars[average_color[i] / 16];
                        line += hex_chars[average_color[i] % 16];
                    }

                    dst_stream << line << "\n";
                }
            }
        }
        if (line.rfind("params:", 0) == 0) {
            dst_stream << line << "\n";
            while (std::getline(src_stream, line)) {
                if (line.rfind("    - ", 0) != 0) {
                    break;
                }

                if (line.back() == '\n' || line.back() == '\r') {
                    line.pop_back();
                }

                const size_t n = line.find('#');
                line = line.substr(0, n);

                while (line.back() == ' ') {
                    line.pop_back();
                }

                dst_stream << line << "\n";
            }
        }
        if (src_stream) {
            dst_stream << line << "\n";
        }
    }

    return true;
}

bool Eng::SceneManager::HPreprocessJson(assets_context_t &ctx, const char *in_file, const char *out_file,
                                        Ren::SmallVectorImpl<std::string> &, Ren::SmallVectorImpl<asset_output_t> &) {
    using namespace SceneManagerInternal;

    ctx.log->Info("Prep %s", out_file);

    std::ifstream src_stream(in_file, std::ios::binary);
    if (!src_stream) {
        return false;
    }
    std::ofstream dst_stream(out_file, std::ios::binary);

    Sys::JsElement js_root_el(Sys::JsLiteralType::Null);
    if (!js_root_el.Read(src_stream)) {
        ctx.log->Error("Failed to parse %s", in_file);
        return false;
    }

    if (js_root_el.type() == Sys::JsType::Object) {
        const std::filesystem::path base_path = std::filesystem::path(in_file).parent_path();
        Sys::JsObject &js_root = js_root_el.as_obj();
        if (const size_t objects_ndx = js_root.IndexOf("objects"); objects_ndx < js_root.Size()) {
            Sys::JsArray &js_objects = js_root[objects_ndx].second.as_arr();
            for (Sys::JsElement &js_obj_el : js_objects.elements) {
                Sys::JsObject &js_obj = js_obj_el.as_obj();

                if (const size_t decal_ndx = js_obj.IndexOf("decal"); decal_ndx < js_obj.Size()) {
                    Sys::JsObject &js_decal = js_obj[decal_ndx].second.as_obj();
                    if (const size_t diff_ndx = js_decal.IndexOf("diff"); diff_ndx < js_decal.Size()) {
                        Sys::JsString &js_diff_tex = js_decal[diff_ndx].second.as_str();
                        ReplaceTextureExtension(ctx.platform, js_diff_tex.val);
                    }
                    if (const size_t norm_ndx = js_decal.IndexOf("norm"); norm_ndx < js_decal.Size()) {
                        Sys::JsString &js_norm_tex = js_decal[norm_ndx].second.as_str();
                        ReplaceTextureExtension(ctx.platform, js_norm_tex.val);
                    }
                    if (const size_t spec_ndx = js_decal.IndexOf("spec"); spec_ndx < js_decal.Size()) {
                        Sys::JsString &js_spec_tex = js_decal[spec_ndx].second.as_str();
                        ReplaceTextureExtension(ctx.platform, js_spec_tex.val);
                    }
                    if (const size_t mask_ndx = js_decal.IndexOf("mask"); mask_ndx < js_decal.Size()) {
                        Sys::JsString &js_mask_tex = js_decal[mask_ndx].second.as_str();
                        ReplaceTextureExtension(ctx.platform, js_mask_tex.val);
                    }
                }
            }
        }

        if (const size_t probes_ndx = js_root.IndexOf("probes"); probes_ndx < js_root.Size()) {
            Sys::JsArray &js_probes = js_root[probes_ndx].second.as_arr();
            for (Sys::JsElement &js_probe_el : js_probes.elements) {
                Sys::JsObject &js_probe = js_probe_el.as_obj();

                if (const size_t faces_ndx = js_probe.IndexOf("faces"); faces_ndx < js_probe.Size()) {
                    Sys::JsArray &js_faces = js_probe[faces_ndx].second.as_arr();
                    for (Sys::JsElement &js_face_el : js_faces.elements) {
                        Sys::JsString &js_face_str = js_face_el.as_str();
                        ReplaceTextureExtension(ctx.platform, js_face_str.val);
                    }
                }
            }
        }

        if (const size_t chapters_ndx = js_root.IndexOf("chapters"); chapters_ndx < js_root.Size()) {
            Sys::JsArray &js_chapters = js_root[chapters_ndx].second.as_arr();
            for (Sys::JsElement &js_chapter_el : js_chapters.elements) {
                Sys::JsObject &js_chapter = js_chapter_el.as_obj();

                Sys::JsObject js_caption, js_text_data;

                if (const size_t html_src_ndx = js_chapter.IndexOf("html_src"); html_src_ndx < js_chapter.Size()) {
                    Sys::JsObject &js_html_src = js_chapter[html_src_ndx].second.as_obj();
                    for (auto &js_src_pair : js_html_src.elements) {
                        const std::string &js_lang = js_src_pair.first, &js_file_path = js_src_pair.second.as_str().val;

                        const std::filesystem::path html_file_path = base_path / std::filesystem::path(js_file_path);

                        std::string caption;
                        std::string html_body = ExtractHTMLData(ctx, html_file_path.u8string().c_str(), caption);

                        caption = std::regex_replace(caption, std::regex("\n"), "");
                        caption = std::regex_replace(caption, std::regex("\r"), "");
                        caption = std::regex_replace(caption, std::regex("\'"), "&apos;");
                        caption = std::regex_replace(caption, std::regex("\""), "&quot;");
                        caption = std::regex_replace(caption, std::regex("<h1>"), "");
                        caption = std::regex_replace(caption, std::regex("</h1>"), "");

                        html_body = std::regex_replace(html_body, std::regex("\n"), "");
                        html_body = std::regex_replace(html_body, std::regex("\'"), "&apos;");
                        html_body = std::regex_replace(html_body, std::regex("\""), "&quot;");

                        // remove spaces
                        if (!caption.empty()) {
                            int n = 0;
                            while (n < int(caption.length()) && caption[n] == ' ') {
                                n++;
                            }
                            caption.erase(0, n);
                            while (caption.back() == ' ') {
                                caption.pop_back();
                            }
                        }

                        if (!html_body.empty()) {
                            int n = 0;
                            while (n < int(html_body.length()) && html_body[n] == ' ') {
                                n++;
                            }
                            html_body.erase(0, n);
                            while (html_body.back() == ' ') {
                                html_body.pop_back();
                            }
                        }

                        js_caption[js_lang] = Sys::JsString{caption};
                        js_text_data[js_lang] = Sys::JsString{html_body};
                    }
                }

                js_chapter["caption"] = std::move(js_caption);
                js_chapter["text_data"] = std::move(js_text_data);
            }
        }

        if (const size_t environment_ndx = js_root.IndexOf("environment"); environment_ndx < js_root.Size()) {
            Sys::JsObject &js_environment = js_root[environment_ndx].second.as_obj();
            if (const size_t env_map_ndx = js_environment.IndexOf("env_map"); env_map_ndx < js_environment.Size()) {
                Sys::JsString &js_env_map = js_environment[env_map_ndx].second.as_str();
                ReplaceTextureExtension(ctx.platform, js_env_map.val);
            }
            if (const size_t back_map_ndx = js_environment.IndexOf("back_map"); back_map_ndx < js_environment.Size()) {
                Sys::JsString &js_back_map = js_environment[back_map_ndx].second.as_str();
                ReplaceTextureExtension(ctx.platform, js_back_map.val);
            }
        }

        if (const size_t objects_ndx = js_root.IndexOf("objects"); objects_ndx < js_root.Size()) {
            Sys::JsArray &js_objects = js_root[objects_ndx].second.as_arr();
            for (Sys::JsElement &js_obj_el : js_objects.elements) {
                Sys::JsObject &js_obj = js_obj_el.as_obj();
                if (const size_t drawable_ndx = js_obj.IndexOf("drawable"); drawable_ndx < js_obj.Size()) {
                    Sys::JsObject &js_drawable = js_obj[drawable_ndx].second.as_obj();
                    if (const size_t mesh_file_ndx = js_drawable.IndexOf("mesh_file");
                        mesh_file_ndx < js_drawable.Size()) {
                        Sys::JsString &js_mesh_file = js_drawable[mesh_file_ndx].second.as_str();
                        if (const size_t n = js_mesh_file.val.find(".gltf"); n != std::string::npos) {
                            js_mesh_file.val.replace(n + 1, 4, "mesh");
                        }
                    }
                }
                if (const size_t acc_structure_ndx = js_obj.IndexOf("acc_structure");
                    acc_structure_ndx < js_obj.Size()) {
                    Sys::JsObject &js_acc_structure = js_obj[acc_structure_ndx].second.as_obj();
                    if (const size_t mesh_file_ndx = js_acc_structure.IndexOf("mesh_file");
                        mesh_file_ndx < js_acc_structure.Size()) {
                        Sys::JsString &js_mesh_file = js_acc_structure[mesh_file_ndx].second.as_str();
                        if (const size_t n = js_mesh_file.val.find(".gltf"); n != std::string::npos) {
                            js_mesh_file.val.replace(n + 1, 4, "mesh");
                        }
                    }
                }
            }
        }
    }

    Sys::JsFlags flags;
    flags.use_new_lines = 0;
    flags.use_identation = 0;
    flags.prefer_spaces = 0;
    js_root_el.Write(dst_stream, flags);

    return true;
}
