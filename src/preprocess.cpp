#include "preprocess.h"
#include "cache.h"
#include "util.h"
#include "config.h"
#include "media_item.h"
#include "image_loader.h"
#include "scanner.h"
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <filesystem>
#include <thread>
#include <chrono>
#include <vector>
#include <string>
#include <mutex>
#include <cstdio>
#include <memory>
#include <fstream>
#include <unordered_map>
#include <cmath>
#include <cerrno>
#include <cstring>
extern "C" {
#include <libavutil/display.h>
}
#include "video_input.h"

static std::mutex g_preprocess_lifecycle_mtx;
static std::jthread g_preprocess_thread;
static std::atomic<bool> g_preprocess_running{false};
static std::atomic<bool> g_preprocess_finished{true};
static std::atomic<int> g_metadata_workers{0};
static constexpr int MAX_METADATA_WORKERS = 2;
struct MetadataSlot { ~MetadataSlot() { g_metadata_workers.fetch_sub(1); } };

enum class ProbeStatus { Ok, PermanentFailure, TransientIoError };

static bool is_transient_errno(int e) {
    return e == EIO || e == ESTALE || e == ETIMEDOUT || e == EHOSTDOWN || e == EHOSTUNREACH ||
           e == ENETDOWN || e == ENETUNREACH || e == ECONNRESET || e == EAGAIN || e == ENOMEM || e == ECANCELED;
}

static bool read_exact_fd(int fd, uint8_t* dst, size_t len, int& out_err) {
    size_t got = 0;
    while (got < len) {
        const ssize_t n = ::read(fd, dst + got, len - got);
        if (n < 0) {
            if (errno == EINTR) continue;
            out_err = errno;
            return false;
        }
        if (n == 0) { out_err = 0; return false; }
        got += static_cast<size_t>(n);
    }
    return true;
}

// Fast marker scan for JPEGs with >256KB APPn depth/XMP blocks before SOF0.
static bool scan_jpeg_sof_fd(int fd, off_t file_size, int& out_w, int& out_h, int& out_err) {
    out_err = 0;
    if (::lseek(fd, 0, SEEK_SET) < 0) { out_err = errno; return false; }
    uint8_t soi[2]{};
    if (!read_exact_fd(fd, soi, 2, out_err) || soi[0] != 0xFF || soi[1] != 0xD8) return false;
    off_t pos = 2;
    for (int iter = 0; iter < 512 && pos < file_size; ++iter) {
        uint8_t b = 0;
        do {
            if (!read_exact_fd(fd, &b, 1, out_err)) return false;
            ++pos;
        } while (b != 0xFF && pos < file_size);
        if (b != 0xFF) return false;
        do {
            if (!read_exact_fd(fd, &b, 1, out_err)) return false;
            ++pos;
        } while (b == 0xFF && pos < file_size);
        const uint8_t marker = b;
        if (marker == 0xD9 || marker == 0xDA) return false; // EOI or SOS before SOF
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) continue; // standalone
        uint8_t len_be[2]{};
        if (!read_exact_fd(fd, len_be, 2, out_err)) return false;
        pos += 2;
        const size_t seg_len = (static_cast<size_t>(len_be[0]) << 8) | len_be[1];
        if (seg_len < 2) return false;
        const bool is_sof = (marker >= 0xC0 && marker <= 0xCF) &&
                            marker != 0xC4 && marker != 0xC8 && marker != 0xCC;
        if (is_sof) {
            if (seg_len < 7) return false;
            uint8_t sof[5]{};
            if (!read_exact_fd(fd, sof, 5, out_err)) return false;
            const int h = (static_cast<int>(sof[1]) << 8) | sof[2];
            const int w = (static_cast<int>(sof[3]) << 8) | sof[4];
            if (w > 0 && h > 0) { out_w = w; out_h = h; return true; }
            return false;
        }
        const off_t skip = static_cast<off_t>(seg_len - 2);
        if (pos + skip > file_size) return false;
        if (::lseek(fd, skip, SEEK_CUR) < 0) { out_err = errno; return false; }
        pos += skip;
    }
    return false;
}

static ProbeStatus get_image_metadata_fast(const std::string& path, int& out_w, int& out_h, int& out_exif, int& out_is_camera, int64_t& out_creation_time, double& out_lat, double& out_lon, bool& out_has_gps) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return is_transient_errno(errno) ? ProbeStatus::TransientIoError : ProbeStatus::PermanentFailure;
    struct FdGuard { int fd; ~FdGuard() { if (fd >= 0) ::close(fd); } } guard{fd};

    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        return is_transient_errno(errno) ? ProbeStatus::TransientIoError : ProbeStatus::PermanentFailure;
    }
    if (!S_ISREG(st.st_mode) || st.st_size <= 0) return ProbeStatus::PermanentFailure;

    constexpr size_t initial_cap = 256 * 1024;
    std::vector<uint8_t> buffer(std::min<size_t>(static_cast<size_t>(st.st_size), initial_cap));
    size_t got = 0;
    while (got < buffer.size()) {
        const ssize_t n = ::read(fd, buffer.data() + got, buffer.size() - got);
        if (n < 0) {
            if (errno == EINTR) continue;
            return is_transient_errno(errno) ? ProbeStatus::TransientIoError : ProbeStatus::PermanentFailure;
        }
        if (n == 0) break;
        got += static_cast<size_t>(n);
    }
    buffer.resize(got);
    if (buffer.empty()) return ProbeStatus::PermanentFailure;

    int w = 0, h = 0;
    bool have_dims = ImageLoader::image_dimensions(buffer, w, h);
    if (!have_dims && static_cast<off_t>(got) < st.st_size) {
        if (buffer.size() >= 2 && buffer[0] == 0xFF && buffer[1] == 0xD8) {
            int scan_err = 0;
            have_dims = scan_jpeg_sof_fd(fd, st.st_size, w, h, scan_err);
            if (!have_dims && is_transient_errno(scan_err)) return ProbeStatus::TransientIoError;
        } else {
            // Non-JPEG with late header (e.g. EOF-IFD TIFF or mdat-first HEIF): bounded retry up to 4 MB
            const size_t retry_cap = std::min<size_t>(static_cast<size_t>(st.st_size), 4 * 1024 * 1024);
            if (retry_cap > buffer.size()) {
                buffer.resize(retry_cap);
                while (got < retry_cap) {
                    const ssize_t n = ::read(fd, buffer.data() + got, retry_cap - got);
                    if (n < 0) {
                        if (errno == EINTR) continue;
                        return is_transient_errno(errno) ? ProbeStatus::TransientIoError : ProbeStatus::PermanentFailure;
                    }
                    if (n == 0) break;
                    got += static_cast<size_t>(n);
                }
                buffer.resize(got);
                have_dims = ImageLoader::image_dimensions(buffer, w, h);
            }
        }
    }
    if (!have_dims) return ProbeStatus::PermanentFailure;

    ImageMetadata meta = ImageLoader::read_metadata_from_memory(buffer);
    const bool swap_dimensions = meta.rotation >= 5 && meta.rotation <= 8;
    out_w = swap_dimensions ? h : w;
    out_h = swap_dimensions ? w : h;
    out_exif = meta.rotation;
    out_is_camera = meta.is_camera ? 1 : 0;
    out_creation_time = meta.creation_time;
    out_lat = meta.latitude;
    out_lon = meta.longitude;
    out_has_gps = meta.has_gps;
    return ProbeStatus::Ok;
}

static ProbeStatus get_video_metadata(const std::string& path, int& out_w, int& out_h, double& out_duration) {
    AVFormatContext* context = avformat_alloc_context();
    if (!context) return ProbeStatus::TransientIoError;
    struct Input {
        AVFormatContext*& context;
        ~Input() { avformat_close_input(&context); }
    } input{context};
    context->probesize = 500000;
    context->max_analyze_duration = 1000000;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    context->interrupt_callback = {
        [](void* data) -> int {
            return std::chrono::steady_clock::now() >=
                   *static_cast<const std::chrono::steady_clock::time_point*>(data);
        }, &deadline
    };
    const int opened = open_local_video_input(&context, path.c_str());
    if (opened < 0) {
        if (opened == AVERROR_EXIT || std::chrono::steady_clock::now() >= deadline ||
            is_transient_errno(AVUNERROR(opened))) {
            return ProbeStatus::TransientIoError;
        }
        return ProbeStatus::PermanentFailure;
    }
    const int info_rc = avformat_find_stream_info(context, nullptr);
    if (info_rc < 0) {
        if (info_rc == AVERROR_EXIT || std::chrono::steady_clock::now() >= deadline ||
            is_transient_errno(AVUNERROR(info_rc))) {
            return ProbeStatus::TransientIoError;
        }
        return ProbeStatus::PermanentFailure;
    }
    const int video = av_find_best_stream(context, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (video < 0) return ProbeStatus::PermanentFailure;
    const AVStream* vs = context->streams[video];
    const AVCodecParameters* stream = vs->codecpar;
    int w = stream->width;
    int h = stream->height;
    if (const auto* display = av_packet_side_data_get(stream->coded_side_data,
            stream->nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX);
        display && display->size >= sizeof(int32_t) * 9) {
        const double angle = std::abs(std::remainder(-av_display_rotation_get(reinterpret_cast<const int32_t*>(display->data)), 360.0));
        if (angle > 45.0 && angle < 135.0) std::swap(w, h);
    }
    out_w = w;
    out_h = h;
    double dur = context->duration > 0 ? static_cast<double>(context->duration) / AV_TIME_BASE : 0.0;
    if (dur <= 0.0 && vs->duration > 0 && vs->time_base.num > 0 && vs->time_base.den > 0) {
        dur = static_cast<double>(vs->duration) * av_q2d(vs->time_base);
    }
    out_duration = std::max(0.0, dur);
    return (out_w > 0 && out_h > 0) ? ProbeStatus::Ok : ProbeStatus::PermanentFailure;
}

static std::vector<std::pair<std::string, std::string>> fetch_preprocess_batch(const std::string& after_path) {
    std::vector<std::pair<std::string, std::string>> batch;
    if (!g_cache) return batch;
    std::lock_guard<std::mutex> lk(g_cache->db_mutex);
    if (!g_cache->db) return batch;

    const int batch_size = std::clamp(static_cast<int>(std::thread::hardware_concurrency() * 5), 10, 50);
    const char* sql = "SELECT path, type FROM cache WHERE bad = 0 AND preprocessed = 0 AND path > ? ORDER BY path LIMIT ?;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(g_cache->db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, after_path.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, 2, batch_size);
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const char* p = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
            const char* t = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
            if (p && t) {
                batch.push_back({p, t});
            }
        }
        sqlite3_finalize(stmt);
    }
    return batch;
}

static void preprocess_loop(std::stop_token stop) {
    g_logger.info("Preprocess: Background preprocessing thread started.");
    g_preprocess_finished.store(false);

    std::unordered_map<std::string, std::chrono::steady_clock::time_point> deferred_until;
    constexpr auto defer_cooldown = std::chrono::minutes(10);
    constexpr size_t max_deferred_entries = 4096;
    std::string cursor;
    bool pass_made_progress = false;

    auto sleep_backoff = [&]() {
        for (int i = 0; i < 50 && g_preprocess_running.load() && g_running.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    };

    auto defer_path = [&](const std::string& p) {
        const auto now = std::chrono::steady_clock::now();
        if (deferred_until.size() >= max_deferred_entries) {
            std::erase_if(deferred_until, [&](const auto& kv) { return kv.second <= now; });
            if (deferred_until.size() >= max_deferred_entries) {
                deferred_until.clear();
            }
        }
        deferred_until[p] = now + defer_cooldown;
    };

    while (g_preprocess_running.load() && g_running.load()) {
        if (g_metadata_workers.load() >= MAX_METADATA_WORKERS) {
            sleep_backoff();
            continue;
        }
        auto batch = fetch_preprocess_batch(cursor);
        if (batch.empty()) {
            const bool wrapped = !cursor.empty();
            cursor.clear();
            const bool had_progress = pass_made_progress;
            pass_made_progress = false;
            const auto now = std::chrono::steady_clock::now();
            std::erase_if(deferred_until, [&](const auto& kv) { return kv.second <= now; });
            if (!wrapped || !had_progress) {
                sleep_backoff();
            }
            continue;
        }
        g_logger.info("Preprocess: Found {} items needing preprocessing. Processing...", batch.size());

        std::vector<MediaItem> processed;
        std::vector<std::string> completed_without_metadata;
        bool deferred_any = false;
        for (const auto& [path, type] : batch) {
            if (!g_preprocess_running.load() || !g_running.load()) break;
            cursor = path;

            const auto now = std::chrono::steady_clock::now();
            if (const auto it = deferred_until.find(path); it != deferred_until.end()) {
                if (now < it->second) continue;
                deferred_until.erase(it);
            }

            struct stat st;
            if (!stat_timeout(path, st, 5000, stop)) {
                g_logger.debug("Preprocess: File '{}' inaccessible; deferring metadata.", path);
                defer_path(path);
                deferred_any = true;
                continue;
            }

            MediaItem mi;
            mi.path = path;
            mi.filename = std::filesystem::path(path).filename().string();
            mi.ext = std::filesystem::path(path).extension().string();
            mi.type = type;
            mi.file_size = st.st_size;
            mi.modified_time = st.st_mtime;

            struct PreprocessResult {
                std::atomic<bool> done{false};
                ProbeStatus status{ProbeStatus::PermanentFailure};
                MediaItem item;
            };
            auto pr = std::make_shared<PreprocessResult>();
            pr->item = mi;

            if (g_metadata_workers.load() >= MAX_METADATA_WORKERS) {
                // Only this coordinator reserves slots; blocked workers keep their slots.
                // Do not mark unprocessed items complete just because the NAS is hung.
                deferred_any = true;
                break;
            }
            g_metadata_workers.fetch_add(1);
            std::jthread t;
            if (spawn_thread_safe(t, "preprocess_item", [pr, path, type]() {
                MetadataSlot slot;
                try {
                if (type == "image") {
                    int w = 0, h = 0, exif = 1, is_camera = 0;
                    int64_t creation = 0;
                    double lat = 0.0, lon = 0.0;
                    bool has_gps = false;
                    pr->status = get_image_metadata_fast(path, w, h, exif, is_camera, creation, lat, lon, has_gps);
                    if (pr->status == ProbeStatus::Ok) {
                        pr->item.width = w;
                        pr->item.height = h;
                        pr->item.exif_rotation = exif;
                        pr->item.is_camera = is_camera;
                        pr->item.creation_time = creation;
                        pr->item.latitude = lat;
                        pr->item.longitude = lon;
                        pr->item.has_gps = has_gps;
                    }
                } else if (type == "video") {
                    int w = 0, h = 0;
                    double dur = 0.0;
                    pr->status = get_video_metadata(path, w, h, dur);
                    if (pr->status == ProbeStatus::Ok) {
                        pr->item.width = w;
                        pr->item.height = h;
                        pr->item.duration = dur;
                    }
                }
                } catch (...) { pr->status = ProbeStatus::PermanentFailure; }
                pr->done.store(true);
            })) {
                t.detach();
            } else {
                g_metadata_workers.fetch_sub(1);
                // Leave metadata pending when resources are temporarily exhausted.
                defer_path(path);
                deferred_any = true;
                continue;
            }

            auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(10000); // 10s timeout
            while (!pr->done.load() && std::chrono::steady_clock::now() < deadline && g_preprocess_running.load() && g_running.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }

            if (pr->done.load()) {
                if (pr->status == ProbeStatus::Ok) {
                    processed.push_back(std::move(pr->item));
                } else if (pr->status == ProbeStatus::TransientIoError) {
                    g_logger.debug("Preprocess: Transient I/O error probing '{}'; deferring.", path);
                    defer_path(path);
                    deferred_any = true;
                } else {
                    g_logger.warn("Preprocess: Metadata probe failed for '{}'.", path);
                    completed_without_metadata.push_back(path);
                }
            } else if (g_preprocess_running.load() && g_running.load()) {
                // Never mark timed-out probes as preprocessed=1 with empty metadata;
                // defer and retry after cooldown so transient NAS stalls self-heal.
                g_logger.warn("Preprocess: Metadata probe timed out for '{}'; deferring.", path);
                defer_path(path);
                deferred_any = true;
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        const bool had_updates = !processed.empty() || !completed_without_metadata.empty();
        const bool saved = !had_updates || (g_cache && g_cache->upsert_batch(processed, 1, completed_without_metadata));
        if (had_updates && saved) {
            pass_made_progress = true;
        }
        if (deferred_any || !saved) {
            if (deferred_any) g_logger.warn("Preprocess: NAS metadata reads deferred; continuing after backoff.");
            sleep_backoff();
        }
    }

    g_preprocess_finished.store(true);
    g_logger.info("Preprocess: Background preprocessing thread exiting.");
}

void start_preprocess_worker() {
    std::lock_guard lifecycle(g_preprocess_lifecycle_mtx);
    if (g_preprocess_running.load()) return;
    if (g_preprocess_thread.joinable()) g_preprocess_thread.join();
    g_preprocess_running.store(true);
    g_preprocess_finished.store(false);
    if (spawn_thread_safe(g_preprocess_thread, "preprocess", preprocess_loop)) {
        g_logger.info("Preprocess: Background preprocessing thread spawned successfully.");
    } else {
        g_preprocess_running.store(false);
        g_preprocess_finished.store(true);
    }
}

void stop_preprocess_worker() {
    std::lock_guard lifecycle(g_preprocess_lifecycle_mtx);
    g_preprocess_running.store(false);
    g_preprocess_thread.request_stop();
    if (g_preprocess_thread.joinable()) {
        g_preprocess_thread.join();
        g_logger.info("Preprocess: Background preprocessing thread joined cleanly.");
    }
}
