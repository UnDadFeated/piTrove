#include <thread>
#include <malloc.h>
#include "cache.h"
#include "video_decoder.h"
#include "video_input.h"
#include "nv12_converter.h"
#include <span>
#include <SDL3/SDL_timer.h>
#include "util.h"
#include "config.h"

#include <fstream>
#include <array>
#include <limits>
extern Logger g_logger;

// FFmpeg APIs may replace or null these pointers, so cleanup follows the variable.
template<typename T, void (*Release)(T**)>
struct AvResource {
    T*& pointer;
    ~AvResource() { Release(&pointer); }
};

extern "C" {
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>
#include <libavutil/opt.h>
#include <libavutil/imgutils.h>
#include <libavutil/time.h>
#include <libavutil/display.h>


struct VideoLimits {
    bool enabled = false;
    int max_width = 1920;
    int max_height = 1080;
    int64_t max_bitrate = 20 * 1000 * 1000;
    int max_duration_seconds = 300;
};

static bool video_within_budget(AVFormatContext* fmt, const VideoLimits& limits) {
    if (!limits.enabled) {
        return true; // Budget enforcement disabled: downscale and play any video using HW decoding
    }
    for (unsigned int i = 0; i < fmt->nb_streams; ++i) {
        AVStream* stream = fmt->streams[i];
        if (stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            if (stream->codecpar->width > limits.max_width ||
                stream->codecpar->height > limits.max_height) {
                return false;
            }
            if (stream->codecpar->bit_rate > limits.max_bitrate) {
                return false;
            }
        }
    }
    if (fmt->duration > 0) {
        const int64_t seconds = fmt->duration / AV_TIME_BASE;
        if (seconds > limits.max_duration_seconds) {
            return false;
        }
    }
    return true;
}

// Set when the HW M2M pipeline stalls (frame crawl): stay on software
// decode for the rest of the process lifetime — kernel M2M state is
// degraded until the container restarts (see is_pi5() gate history).
static std::atomic<bool> hw_disabled_session{false};
static bool is_pi5() {
    static const bool result = []() {
        std::ifstream f("/proc/cpuinfo");
        std::string m((std::istreambuf_iterator<char>(f)), {});
        return m.find("Cortex-A76") != std::string::npos || m.find("0xd0b") != std::string::npos;
    }();
    return result;
}
static enum AVPixelFormat get_hw_format(AVCodecContext* ctx, const enum AVPixelFormat* pix_fmts) {
    for (const enum AVPixelFormat* p = pix_fmts; *p != -1; p++) {
        if (*p == AV_PIX_FMT_DRM_PRIME || *p == AV_PIX_FMT_NV12) {
            return *p;
        }
    }
    return pix_fmts[0];
}

static AVBufferRef* create_hw_device() {
    if (hw_disabled_session.load(std::memory_order_relaxed)) return nullptr; // session-wide SW fallback after crawl
    AVBufferRef* hw_device_ctx = nullptr;
    if (av_hwdevice_ctx_create(&hw_device_ctx,
                               AV_HWDEVICE_TYPE_DRM,
                               nullptr, nullptr, 0) >= 0) {
        return hw_device_ctx;
    }
    return nullptr;
}

}

#define DEBUG_LOG(fmt, ...) \
    do { g_logger.debug(fmt, ##__VA_ARGS__); } while (0)

namespace {

size_t estimated_frame_bytes(int width, int height) {
    if (width <= 0) width = 1920;
    if (height <= 0) height = 1080;
    return static_cast<size_t>(width) * static_cast<size_t>(height) * 3 / 2 + 64;
}

} // namespace

size_t VideoDecoder::calculate_max_queued_frames(int target_w, int target_h) {
    constexpr uint64_t max_lookahead_bytes = 512ULL * 1024 * 1024;
    const uint64_t budget = std::min(get_available_ram_bytes() / 4, max_lookahead_bytes);
    return std::clamp(static_cast<size_t>(budget / estimated_frame_bytes(target_w, target_h)),
                      size_t{1}, size_t{8192});
}

size_t VideoDecoder::get_max_queued_frames() const {
    const auto limit = m_max_queued_frames.load(std::memory_order_relaxed);
    const auto warm = m_prewarm_limit.load(std::memory_order_relaxed);
    return warm == 0 ? limit : std::min(warm, limit);
}

VideoDecoder::VideoDecoder() {}


VideoDecoder::~VideoDecoder() {
    if (m_thread.joinable()) stop();
}

void VideoDecoder::init_audio() {
    std::lock_guard lk(m_audio_mtx);
    if (m_audio_initialized) return;

    DEBUG_LOG("AUDIO: Initializing SDL audio device");

    SDL_AudioSpec spec;
    SDL_zero(spec);
    spec.freq = 48000;
    spec.format = SDL_AUDIO_S16LE;
    spec.channels = 2;

    m_audio_device = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec);
    if (m_audio_device == 0) {
        DEBUG_LOG("AUDIO: SDL_OpenAudioDevice failed: {}", SDL_GetError());
        return;
    }

    m_audio_stream = SDL_CreateAudioStream(&spec, &spec);
    if (!m_audio_stream) {
        DEBUG_LOG("AUDIO: SDL_CreateAudioStream failed: {}", SDL_GetError());
        SDL_CloseAudioDevice(m_audio_device);
        m_audio_device = 0;
        return;
    }

    if (!SDL_BindAudioStream(m_audio_device, m_audio_stream) ||
        !SDL_PauseAudioStreamDevice(m_audio_stream)) {
        DEBUG_LOG("AUDIO: Failed to prepare audio stream: {}", SDL_GetError());
        SDL_DestroyAudioStream(m_audio_stream);
        m_audio_stream = nullptr;
        SDL_CloseAudioDevice(m_audio_device);
        m_audio_device = 0;
        return;
    }
    m_audio_initialized = true;
    DEBUG_LOG("AUDIO: Device opened id={} (paused for prebuffering)", m_audio_device);
}

void VideoDecoder::shutdown_audio() {
    std::lock_guard lk(m_audio_mtx);
    m_audio_prebuffer = {};
    m_audio_prebuffer_samples = 0;
    m_audio_frames_submitted = 0;
    m_paused_at.reset();
    if (!m_audio_initialized) return;

    DEBUG_LOG("AUDIO: Shutting down audio device");
    m_audio_initialized = false;
    if (m_audio_stream) {
        SDL_DestroyAudioStream(m_audio_stream);
        m_audio_stream = nullptr;
    }
    if (m_audio_device != 0) {
        SDL_CloseAudioDevice(m_audio_device);
        m_audio_device = 0;
    }
}

namespace {
constexpr int audio_rate = 48000;
constexpr int audio_channels = 2;
constexpr int max_audio_frames = audio_rate * 16;
}

bool VideoDecoder::queue_audio_locked(std::span<const int16_t> samples, double pts, bool syncing) {
    const int queued = SDL_GetAudioStreamQueued(m_audio_stream);
    if (queued < 0) return true;
    constexpr int frame_size = sizeof(int16_t) * audio_channels;
    int capacity = max_audio_frames - queued / frame_size;
    if (capacity <= 0) return false;
    if (syncing && std::isfinite(pts)) {
        const double relative = pts - m_anchor_pts.load(std::memory_order_relaxed);
        if (std::abs(relative) > 7 * 86400) return true;
        const int64_t desired = std::llround(relative * audio_rate);
        if (queued == 0) {
            const auto elapsed_ms = std::max(0.0, m_paused_at.value_or(SDL_GetTicks()) - m_anchor_wall_ms.load());
            m_audio_frames_submitted = std::max(m_audio_frames_submitted,
                static_cast<int64_t>(elapsed_ms * audio_rate / 1000));
        }
        const int64_t offset = desired - m_audio_frames_submitted;
        // Fill short audio gaps with silence; trim packets preceding the frame clock.
        if (offset > capacity) return false;
        if (offset > 0) {
            static constexpr std::array<int16_t, 2048> silence{};
            for (int64_t left = offset; left > 0;) {
                const int frames = static_cast<int>(std::min<int64_t>(left, silence.size() / audio_channels));
                if (!SDL_PutAudioStreamData(m_audio_stream, silence.data(), frames * frame_size)) return false;
                left -= frames;
                capacity -= frames;
                m_audio_frames_submitted += frames;
            }
        } else if (offset < 0) {
            const size_t trim = static_cast<size_t>(-offset) * audio_channels;
            if (trim >= samples.size()) return true;
            samples = samples.subspan(trim);
        }
    }
    // Retain the entire chunk for the next drain if SDL can only accept a prefix.
    const auto frames = samples.size() / audio_channels;
    if (frames > static_cast<size_t>(capacity)) return false;
    if (frames > 0) {
        if (!SDL_PutAudioStreamData(m_audio_stream, samples.data(), static_cast<int>(frames) * frame_size))
            return false;
        m_audio_frames_submitted += frames;
    }
    return true;
}

void VideoDecoder::push_audio_samples(std::span<const int16_t> samples, double pts) {
    int volume;
    {
        std::shared_lock lock(g_config_mtx);
        volume = g_cfg.video_volume;
    }
    std::lock_guard lock(m_audio_mtx);
    if (!m_audio_initialized || !m_audio_stream) return;
    SDL_SetAudioStreamGain(m_audio_stream, volume / 100.0f);

    const bool anchor_set = m_anchor_set.load(std::memory_order_relaxed);
    const bool syncing = m_av_sync.load(std::memory_order_relaxed) && m_pts_valid.load();
    if (anchor_set) {
        submit_ready_audio_locked(syncing);
        if (!syncing && m_audio_prebuffer.empty() && queue_audio_locked(samples, pts, false)) return;
    }
    if (m_audio_prebuffer_samples + samples.size() <= max_audio_frames * audio_channels) {
        m_audio_prebuffer.push({{samples.begin(), samples.end()}, pts});
        m_audio_prebuffer_samples += samples.size();
        if (anchor_set && syncing) submit_ready_audio_locked(true);
    }
}

void VideoDecoder::submit_ready_audio_locked(bool syncing) {
    // Keep future audio timestamped until video approaches it. A jump can then
    // discard the SDL queue for the old clock without losing the new segment.
    while (!m_audio_prebuffer.empty()) {
        const auto& chunk = m_audio_prebuffer.front();
        if (syncing && std::isfinite(chunk.pts) && chunk.pts > m_audio_reference_pts + 0.5) break;
        if (!queue_audio_locked(chunk.samples, chunk.pts, syncing)) break;
        m_audio_prebuffer_samples -= chunk.samples.size();
        m_audio_prebuffer.pop();
    }
}

void VideoDecoder::set_av_sync(bool on) { m_av_sync.store(on, std::memory_order_relaxed); }

bool VideoDecoder::av_sync_ready() const {
    return m_av_sync.load(std::memory_order_relaxed)
        && m_pts_valid.load(std::memory_order_relaxed)
        && m_anchor_set.load(std::memory_order_acquire);
}

double VideoDecoder::get_anchor_wall_ms() const { return m_anchor_wall_ms.load(std::memory_order_acquire); }

double VideoDecoder::get_anchor_pts() const { return m_anchor_pts.load(std::memory_order_acquire); }

void VideoDecoder::note_frame_anchor(double pts_s, bool has_pts, bool stream_eof) {
    if (!m_av_sync.load(std::memory_order_relaxed)) return;
    if (!has_pts) {
        // Trailing flush frames after demux EOF carry no pts - expected, not a
        // stream problem. Only latch the fallback for genuine mid-stream pts loss.
        if ((!stream_eof || !m_v0_set.load(std::memory_order_relaxed)) && m_pts_valid.load(std::memory_order_relaxed)) {
            m_pts_valid.store(false, std::memory_order_relaxed);
            g_logger.warn("AV_SYNC: frame without valid pts, falling back to counter pacing");
        }
        return;
    }
    if (!m_v0_set.load(std::memory_order_relaxed)) {
        m_v0_pts.store(pts_s, std::memory_order_relaxed);
        m_v0_set.store(true, std::memory_order_release);
    }
}

void VideoDecoder::note_presentation_start(double pts_s) {
    if (m_anchor_set.load(std::memory_order_acquire)) return;
    std::lock_guard lock(m_audio_mtx);
    if (m_anchor_set.load(std::memory_order_relaxed)) return;
    m_anchor_pts.store(pts_s, std::memory_order_relaxed);
    m_anchor_wall_ms.store(static_cast<double>(m_paused_at.value_or(SDL_GetTicks())), std::memory_order_relaxed);
    m_audio_reference_pts = pts_s;
    if (m_audio_initialized && m_audio_stream) {
        submit_ready_audio_locked(m_av_sync.load(std::memory_order_relaxed) && m_pts_valid.load());
        if (!m_paused_at) SDL_ResumeAudioStreamDevice(m_audio_stream);
    }
    m_anchor_set.store(true, std::memory_order_release);
}

void VideoDecoder::rebase_presentation(double pts_s) {
    std::lock_guard lock(m_audio_mtx);
    m_anchor_pts.store(pts_s, std::memory_order_relaxed);
    m_anchor_wall_ms.store(static_cast<double>(m_paused_at.value_or(SDL_GetTicks())), std::memory_order_relaxed);
    m_audio_reference_pts = pts_s;
    m_audio_frames_submitted = 0;
    if (m_audio_stream) {
        SDL_ClearAudioStream(m_audio_stream);
        submit_ready_audio_locked(m_av_sync.load(std::memory_order_relaxed) && m_pts_valid.load());
    }
}

void VideoDecoder::set_paused(bool paused) {
    std::lock_guard lock(m_audio_mtx);
    if (paused == m_paused_at.has_value()) return;
    const bool started = m_anchor_set.load(std::memory_order_relaxed);
    const auto now = SDL_GetTicks();
    if (paused) {
        m_paused_at = now;
        if (started && m_audio_stream) SDL_PauseAudioStreamDevice(m_audio_stream);
    } else {
        if (started) {
            m_anchor_wall_ms.store(m_anchor_wall_ms.load(std::memory_order_relaxed) + (now - *m_paused_at),
                                   std::memory_order_relaxed);
            if (m_audio_stream) SDL_ResumeAudioStreamDevice(m_audio_stream);
        }
        m_paused_at.reset();
    }
}

bool VideoDecoder::has_queued_audio() {
    std::lock_guard lock(m_audio_mtx);
    if (!m_audio_stream) return false;
    if (!m_audio_prebuffer.empty() && m_anchor_set.load(std::memory_order_relaxed)) {
        submit_ready_audio_locked(m_av_sync.load(std::memory_order_relaxed) && m_pts_valid.load());
    }
    return SDL_GetAudioStreamQueued(m_audio_stream) > 0 || !m_audio_prebuffer.empty();
}

std::string VideoDecoder::get_current_path() const {
    std::lock_guard lk(m_path_mtx);
    return m_path;
}

bool VideoDecoder::prewarm(const std::string& path, int target_width, int target_height) {
    if (path.empty()) return false;
    if (m_running.load() || has_frames()) return get_current_path() == path;
    if (m_thread.joinable() && !m_eof.load()) return false;
    {
        std::lock_guard lock(m_path_mtx);
        if (const auto failure = m_prewarm_failures.find(path); failure != m_prewarm_failures.end()) {
            if (std::chrono::steady_clock::now() - failure->second < std::chrono::seconds(60)) return false;
            m_prewarm_failures.erase(failure);
        }
    }
    g_logger.info("VIDEO_DEC: Pre-warming upcoming video in background: {}", path.c_str());
    return start_impl(path, target_width, target_height, true);
}

bool VideoDecoder::start(const std::string& path, int target_width, int target_height) {
    return start_impl(path, target_width, target_height, false);
}

bool VideoDecoder::start_impl(const std::string& path, int target_width, int target_height, bool prewarm) {
    {
        std::lock_guard lk(m_path_mtx);
        if (m_path == path && (m_running.load(std::memory_order_relaxed) || has_frames())) {
            g_logger.info("VIDEO_DEC: Using pre-warmed video context for: {}", path.c_str());
            m_anchor_set.store(false, std::memory_order_release);
            if (!prewarm) {
                m_is_prewarm.store(false, std::memory_order_relaxed);
                {
                    std::lock_guard queue_lock(m_queue_mtx);
                    m_prewarm_limit.store(0, std::memory_order_relaxed);
                }
                m_queue_cv.notify_one();
            }
            return true;
        }
    }
    stop();
    {
        std::lock_guard lk(m_path_mtx);
        m_path = path;
    }
    m_target_width = target_width;
    m_target_height = target_height;
    m_max_queued_frames.store(calculate_max_queued_frames(target_width, target_height), std::memory_order_relaxed);
    constexpr size_t warm_bytes = 48 * 1024 * 1024;
    const size_t warm_limit = std::max(size_t{1}, warm_bytes / estimated_frame_bytes(target_width, target_height));
    m_prewarm_limit.store(prewarm ? warm_limit : 0, std::memory_order_relaxed);
    m_is_prewarm.store(prewarm, std::memory_order_relaxed);
    m_eof.store(false);
    m_anchor_set.store(false);
    m_v0_set.store(false);
    m_current_displayed_pts.store(0.0);
    m_pts_valid.store(true);
    m_decoded_frames.store(0);
    m_produced_frame = false;
    m_video_total_duration.store(0.0);
    m_start_failed.store(false);
    decode_start_time.store(0.0, std::memory_order_relaxed);
    m_running.store(true);
    auto note_prewarm_failure = [this, prewarm] {
        if (!prewarm) return;
        std::lock_guard lock(m_path_mtx);
        if (m_prewarm_failures.size() >= 1000) m_prewarm_failures.clear();
        m_prewarm_failures[m_path] = std::chrono::steady_clock::now();
    };
    if (!spawn_thread_safe(m_thread, "video_decoder", [this, note_prewarm_failure](std::stop_token stop) {
        try { this->decode_loop(); }
        catch (const std::exception& error) { g_logger.error("VIDEO_DEC: Worker failed: {}", error.what()); }
        catch (...) { g_logger.error("VIDEO_DEC: Worker failed with unknown exception"); }
        if (!m_produced_frame && !stop.stop_requested()) {
            m_start_failed.store(true);
            note_prewarm_failure();
        }
        m_running.store(false);
        m_eof.store(true);
    })) {
        note_prewarm_failure();
        m_start_failed.store(true);
        m_running.store(false);
        m_eof.store(true);
        return false;
    }
    return true;
}

// Join before resetting shared state or destroying members. In particular, start()
// must not set m_running=true while an older worker is still using that flag.
void VideoDecoder::stop() {
    g_logger.info("VIDEO_DEC: stop() called, m_running={}", m_running.load());
    {
        std::lock_guard lock(m_queue_mtx);
        m_running.store(false);
    }
    m_thread.request_stop();
    m_queue_cv.notify_all();
    if (m_thread.joinable()) m_thread.join();
    shutdown_audio();
    {
        std::lock_guard lock(m_path_mtx);
        m_path.clear();
    }
    {
        std::lock_guard lk(m_queue_mtx);
        while (!m_frame_queue.empty()) {
            m_frame_queue.pop();
        }
        m_eof.store(false);
    }
    // Decoded frames are multi-MB allocations; glibc otherwise keeps them in the heap
    // after free(), leaving RSS at several GB while only a still photo is on screen.
    malloc_trim(0);
}

bool VideoDecoder::is_running() const { return m_running.load(); }
bool VideoDecoder::is_eof() const { return m_eof.load(); }
// Atomic exchange: main loop consumes the flag so a stale failure from a
// previous item never causes the next item to be skipped.
bool VideoDecoder::consume_start_failed() { return m_start_failed.exchange(false); }

double VideoDecoder::get_frame_duration() const {
    return m_frame_duration;
}

void VideoDecoder::set_displayed_pts(double pts_s) {
    m_current_displayed_pts.store(pts_s, std::memory_order_relaxed);
    std::lock_guard lock(m_audio_mtx);
    m_audio_reference_pts = pts_s;
    if (m_audio_stream) submit_ready_audio_locked(av_sync_ready());
}

double VideoDecoder::get_video_remaining(double fallback_duration) const {
    if (m_eof.load(std::memory_order_relaxed) && !has_frames()) return 0.0;
    double total = m_video_total_duration.load(std::memory_order_relaxed);
    if (total <= 0.0) total = fallback_duration;
    if (total <= 0.0) return 0.0;
    if (!m_anchor_set.load(std::memory_order_acquire)) return total;

    double displayed = m_current_displayed_pts.load(std::memory_order_relaxed);
    if (displayed >= 0.0 && m_v0_set.load(std::memory_order_acquire)) {
        double v0 = m_v0_pts.load(std::memory_order_acquire);
        double elapsed_video = std::max(0.0, displayed - v0);
        return std::max(0.0, total - elapsed_video);
    }
    if (av_sync_ready() && m_v0_set.load(std::memory_order_acquire)) {
        double t_rel = ((double)SDL_GetTicks() - m_anchor_wall_ms.load(std::memory_order_acquire)) / 1000.0
                     + (m_anchor_pts.load(std::memory_order_acquire) - m_v0_pts.load(std::memory_order_acquire));
        return std::max(0.0, total - t_rel);
    }
    double last_pts = m_last_frame_pts.load(std::memory_order_relaxed);
    if (total > 0.0 && last_pts > 0.0) {
        return std::max(0.0, total - last_pts);
    }
    return total;
}


bool VideoDecoder::get_frame(VideoFrame& out) {
    std::lock_guard lk(m_queue_mtx);
    if (m_frame_queue.empty()) return false;
    out = std::move(m_frame_queue.front());
    m_frame_queue.pop();
    // The first consumer pop begins playback. The worker can now refill to
    // its normal lookahead limit, including after waiting on a full warm queue.
    m_is_prewarm.store(false, std::memory_order_relaxed);
    m_prewarm_limit.store(0, std::memory_order_relaxed);
    m_queue_cv.notify_one();
    return true;
}
std::optional<double> VideoDecoder::next_frame_pts() const {
    std::lock_guard lock(m_queue_mtx);
    if (m_frame_queue.empty()) return std::nullopt;
    return m_frame_queue.front().pts;
}

bool VideoDecoder::has_frames() const {
    std::lock_guard lk(m_queue_mtx);
    return !m_frame_queue.empty();
}
size_t VideoDecoder::frame_queue_size() const {
    std::lock_guard lk(m_queue_mtx);
    return m_frame_queue.size();
}

void VideoDecoder::decode_loop() {
    static constexpr int MAX_AUDIO_SAMPLES = 8192;
    std::vector<int16_t> audio_resample_buf(MAX_AUDIO_SAMPLES * 2);
    try {
    DEBUG_LOG("VIDEO_DEC: Starting decode thread for {}", m_path);

    AVFormatContext* fmt_ctx = avformat_alloc_context();
    if (!fmt_ctx) { m_start_failed.store(true); m_running.store(false); return; }
    fmt_ctx->flags |= AVFMT_FLAG_DISCARD_CORRUPT;

    static const int64_t IO_TIMEOUT_US = 30LL * 1000000LL; // 30s timeout for CIFS NAS network share reads
    struct IOInterruptData { int64_t start_time; std::atomic<bool>* running; };
    IOInterruptData io_data{av_gettime_relative(), &m_running};
    AvResource<AVFormatContext, avformat_close_input> format_guard{fmt_ctx};

    fmt_ctx->interrupt_callback.callback = [](void* opaque) -> int {
        auto* d = static_cast<IOInterruptData*>(opaque);
        if (!d->running->load()) return 1;
        return (av_gettime_relative() - d->start_time > IO_TIMEOUT_US) ? 1 : 0;
    };
    fmt_ctx->interrupt_callback.opaque = &io_data;

    auto format_av_err = [](int rc) -> std::string {
        char buf[AV_ERROR_MAX_STRING_SIZE]{};
        av_strerror(rc, buf, sizeof(buf));
        return buf[0] ? std::string(buf) : std::to_string(rc);
    };
    auto is_storage_io_error = [](int rc, bool timed_out) -> bool {
        return timed_out || rc == AVERROR_EXIT || rc == AVERROR(ETIMEDOUT) ||
               rc == AVERROR(EIO) || rc == AVERROR(ESTALE) || rc == AVERROR(EHOSTDOWN) ||
               rc == AVERROR(EHOSTUNREACH) || rc == AVERROR(ENETUNREACH) || rc == AVERROR(ECONNRESET);
    };

    if (fmt_ctx->interrupt_callback.callback(&io_data)) return;
    const int open_rc = open_local_video_input(&fmt_ctx, m_path.c_str());
    const bool open_timed_out = (av_gettime_relative() - io_data.start_time > IO_TIMEOUT_US);
    if (open_rc != 0 || open_timed_out) {
        if (!m_running.load()) return;
        const std::string reason = open_timed_out ? "I/O timeout" : format_av_err(open_rc);
        if (m_is_prewarm.load(std::memory_order_relaxed)) {
            g_logger.warn("VIDEO_DEC: Pre-warm failed to open {} ({})", m_path.c_str(), reason);
        } else if (is_storage_io_error(open_rc, open_timed_out)) {
            g_logger.warn("VIDEO_DEC: Storage/IO error opening {} ({})", m_path.c_str(), reason);
            trigger_error(101);
        } else {
            g_logger.error("VIDEO_DEC: Failed to open {} ({})", m_path.c_str(), reason);
            trigger_error(532);
        }
        m_start_failed.store(true);
        m_running.store(false);

        return;
    }

    if (fmt_ctx->interrupt_callback.callback(&io_data)) return;

    // Small chunk probing for instant video startup over network SMB/CIFS shares (YouTube style)
    g_logger.info("[TRACE] VIDEO_DEC: Probing stream metadata (probesize=500KB, max_analyze=1s)...");
    fmt_ctx->probesize = 500000;              // 500 KB probe chunk instead of default 5 MB
    fmt_ctx->max_analyze_duration = 1000000; // 1s analyze duration max

    io_data.start_time = av_gettime_relative();
    const int probe_rc = avformat_find_stream_info(fmt_ctx, nullptr);
    const bool probe_timed_out = (av_gettime_relative() - io_data.start_time > IO_TIMEOUT_US);
    if (probe_rc < 0 || probe_timed_out) {
        if (!m_running.load()) return;
        const std::string reason = probe_timed_out ? "I/O timeout" : format_av_err(probe_rc);
        if (m_is_prewarm.load(std::memory_order_relaxed)) {
            g_logger.warn("VIDEO_DEC: Pre-warm failed to probe stream info for {} ({})", m_path.c_str(), reason);
        } else if (is_storage_io_error(probe_rc, probe_timed_out)) {
            g_logger.warn("VIDEO_DEC: Storage/IO error probing stream info for {} ({})", m_path.c_str(), reason);
            trigger_error(101);
        } else {
            g_logger.error("VIDEO_DEC: Failed to find stream info for {} ({})", m_path.c_str(), reason);
            trigger_error(532);
        }
        m_start_failed.store(true);
        avformat_close_input(&fmt_ctx);
        m_running.store(false);

        return;
    }

    // Video decode budget check (must run AFTER successful stream info extraction)
    VideoLimits limits;
    {
        std::shared_lock lk(g_config_mtx);
        limits.enabled = g_cfg.video_decode_budget_enabled;
        limits.max_width = g_cfg.video_max_width;
        limits.max_height = g_cfg.video_max_height;
        limits.max_bitrate = g_cfg.video_max_bitrate;
        limits.max_duration_seconds = g_cfg.video_max_duration_seconds;
    }
    if (!video_within_budget(fmt_ctx, limits)) {
        g_logger.warn("VIDEO_DEC: {} exceeds decode budget. Skipping.", m_path.c_str());
        m_start_failed.store(true);
        avformat_close_input(&fmt_ctx);
        m_running.store(false);

        return;
    }

    int video_stream_idx = -1, audio_stream_idx = -1;
    for (unsigned int i = 0; i < fmt_ctx->nb_streams; i++) {
        if (video_stream_idx == -1 && fmt_ctx->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
            video_stream_idx = (int)i;
        if (audio_stream_idx == -1 && fmt_ctx->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO)
            audio_stream_idx = (int)i;
        if (video_stream_idx >= 0 && audio_stream_idx >= 0) break;
    }

    if (video_stream_idx == -1) {
        g_logger.error("VIDEO_DEC: No video stream found in {}", m_path.c_str());
        avformat_close_input(&fmt_ctx);
        m_running.store(false);

        return;
    }

    DEBUG_LOG("VIDEO_DEC: Video stream={}, Audio stream={}", video_stream_idx, audio_stream_idx);

    // Extract video framerate from stream metadata (prefer avg_framerate, clamp to sane range)
    AVRational fr = fmt_ctx->streams[video_stream_idx]->avg_frame_rate;
    if (fr.num == 0) fr = fmt_ctx->streams[video_stream_idx]->r_frame_rate;
    if (fr.num == 0) fr = av_guess_frame_rate(fmt_ctx, fmt_ctx->streams[video_stream_idx], nullptr);
    if (fr.num > 0 && fr.den > 0) {
        double framerate = av_q2d(fr);
        if (framerate > 1.0 && framerate <= 144.0) {
            m_frame_duration = 1.0 / framerate;
        } else {
            // Clamp to 30fps if framerate seems wrong
            m_frame_duration = 0.033333;
        }
        DEBUG_LOG("VIDEO_DEC: Detected framerate={:.2f} via stream avg_framerate, frame_duration={:.3f}s", framerate, m_frame_duration.load());
    } else {
        m_frame_duration = 0.033333; // fallback 30fps
        DEBUG_LOG("VIDEO_DEC: Could not detect framerate, using fallback 30fps");
    }
    // Extract video duration (prioritize video frame count * frame_duration for exact stream sync)
    m_video_total_duration.store(0.0);
    AVStream* st = (video_stream_idx >= 0) ? fmt_ctx->streams[video_stream_idx] : nullptr;
    if (st && st->nb_frames > 0 && m_frame_duration > 0.0) {
        double dur = (double)st->nb_frames * m_frame_duration;
        m_video_total_duration.store(dur);
    }
    if (m_video_total_duration.load() <= 0.0 && st && st->duration > 0 && st->time_base.den > 0) {
        double dur = st->duration * av_q2d(st->time_base);
        m_video_total_duration.store(dur);
    }
    if (m_video_total_duration.load() <= 0.0 && fmt_ctx->duration > 0 && (int64_t)fmt_ctx->duration != (int64_t)0x8000000000000000LL) {
        m_video_total_duration.store(fmt_ctx->duration / 1000000.0);
    }


    m_last_frame_pts.store(0.0);
    m_decoded_frames.store(0, std::memory_order_relaxed);
    m_anchor_set.store(false, std::memory_order_relaxed);
    m_anchor_pts.store(0.0, std::memory_order_relaxed);
    m_anchor_wall_ms.store(0.0, std::memory_order_relaxed);
    m_v0_set.store(false, std::memory_order_relaxed);
    m_v0_pts.store(0.0, std::memory_order_relaxed);
    m_pts_valid.store(true, std::memory_order_relaxed);

    // Video codec — probe hardware acceleration (V4L2 M2M) first, fallback to software
    AVCodecParameters* vp = fmt_ctx->streams[video_stream_idx]->codecpar;
    // DRM hwaccel for V4L2 stateless decode (Pi 4/5 H264, Pi 4 HEVC)
    AVBufferRef* hw_dev = create_hw_device();
    AvResource<AVBufferRef, av_buffer_unref> hw_guard{hw_dev};
    if (!hw_dev && hw_disabled_session.load(std::memory_order_relaxed)) {
        g_logger.warn("VIDEO_DEC: HW accel disabled for this session (crawl recovery); using software decode");
    }
    // The Pi 5 decoder is stateless. The distro M2M codec is the stateful
    // path used on Pi 4 and remains guarded by the frame-rate watchdog.
    const AVCodec* vc = avcodec_find_decoder(vp->codec_id);
    bool is_m2m = false;
    if (vp->codec_id == AV_CODEC_ID_HEVC && !is_pi5() && !hw_disabled_session.load(std::memory_order_relaxed)) {
        const AVCodec* m2m = avcodec_find_decoder_by_name("hevc_v4l2m2m");
        if (m2m) {
            g_logger.info("VIDEO_DEC: HEVC: using hevc_v4l2m2m kernel HW decoder ({}x{})", vp->width, vp->height);
            if (hw_dev) {
                av_buffer_unref(&hw_dev);
                hw_dev = nullptr;
            }
            vc = m2m;
            is_m2m = true;
        } else {
            g_logger.info("VIDEO_DEC: HEVC: hevc_v4l2m2m unavailable, using software decode");
        }
    }
    if (vc && hw_dev) {
        g_logger.info("VIDEO_DEC: Hardware video acceleration enabled ({})", vc->name);
    }
    if (!vc) {
    av_buffer_unref(&hw_dev);
        g_logger.error("VIDEO_DEC: Unsupported video codec for {}", m_path.c_str());
        if (!m_is_prewarm.load(std::memory_order_relaxed)) trigger_error(533);
        avformat_close_input(&fmt_ctx);
        m_running.store(false);

        return;
    }
    AVCodecContext* vcc = avcodec_alloc_context3(vc);
    AvResource<AVCodecContext, avcodec_free_context> video_guard{vcc};
    if (!vcc) throw std::bad_alloc();
    if (avcodec_parameters_to_context(vcc, vp) < 0) throw std::runtime_error("Invalid video codec parameters");
    vcc->err_recognition = AV_EF_IGNORE_ERR;
    vcc->error_concealment = FF_EC_GUESS_MVS | FF_EC_DEBLOCK;
    vcc->flags2 |= AV_CODEC_FLAG2_FAST;
    if (hw_dev) {
        vcc->hw_device_ctx = av_buffer_ref(hw_dev);
        vcc->get_format = get_hw_format;
        vcc->extra_hw_frames = 16; // Provide 16 hardware surface frames for complex 4K DPB reference structures
    }
    // Enable multi-threaded decoding (reserve 1 core for watchdogs and render loop)
    {
        int threads = std::thread::hardware_concurrency();
        vcc->thread_count = (threads > 1) ? std::max(1, threads - 1) : 1;
        if ((vc->capabilities & AV_CODEC_CAP_FRAME_THREADS) && (vc->capabilities & AV_CODEC_CAP_SLICE_THREADS)) {
            vcc->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
        } else if (vc->capabilities & AV_CODEC_CAP_FRAME_THREADS) {
            vcc->thread_type = FF_THREAD_FRAME;
        } else if (vc->capabilities & AV_CODEC_CAP_SLICE_THREADS) {
            vcc->thread_type = FF_THREAD_SLICE;
        }
    }
    bool is_hw = (hw_dev != nullptr);
    int open_err = avcodec_open2(vcc, vc, nullptr);
    if (open_err < 0) {
        char ebuf[AV_ERROR_MAX_STRING_SIZE] = {0};
        av_strerror(open_err, ebuf, sizeof(ebuf));
        // M2M decoders carry no hw_device_ctx (the kernel M2M node is the
        // device), so is_hw alone misses them: fall back to software when
        // the M2M open fails, or the main loop livelocks on the file.
        bool fallback_opened = false;
        if (is_hw || is_m2m) {
            g_logger.warn("VIDEO_DEC: {} failed to open ({}) - falling back to software decoder",
                          vc->name, ebuf);
            avcodec_free_context(&vcc);
            vc = avcodec_find_decoder(vp->codec_id);
            if (vc) {
                vcc = avcodec_alloc_context3(vc);
                if (!vcc) throw std::bad_alloc();
                if (avcodec_parameters_to_context(vcc, vp) < 0) throw std::runtime_error("Invalid fallback codec parameters");
                int threads = std::thread::hardware_concurrency();
                // Software decoder uses max_cores - 1 to preserve 1 core for system watchdogs & render loop
                vcc->err_recognition = AV_EF_IGNORE_ERR;
                vcc->error_concealment = FF_EC_GUESS_MVS | FF_EC_DEBLOCK;
                vcc->flags2 |= AV_CODEC_FLAG2_FAST;
                vcc->thread_count = (threads > 1) ? std::max(1, threads - 1) : 1;
                if ((vc->capabilities & AV_CODEC_CAP_FRAME_THREADS) && (vc->capabilities & AV_CODEC_CAP_SLICE_THREADS)) {
                    vcc->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
                } else if (vc->capabilities & AV_CODEC_CAP_FRAME_THREADS) {
                    vcc->thread_type = FF_THREAD_FRAME;
                } else if (vc->capabilities & AV_CODEC_CAP_SLICE_THREADS) {
                    vcc->thread_type = FF_THREAD_SLICE;
                }
                fallback_opened = (avcodec_open2(vcc, vc, nullptr) >= 0);
                if (fallback_opened) {
                    is_hw = false;
                    is_m2m = false;
                    av_buffer_unref(&hw_dev);
                }
            }
        }
        if (!fallback_opened) {
            g_logger.error("VIDEO_DEC: Failed to open video codec for {} ({})",
                           m_path.c_str(), ebuf);
            m_start_failed.store(true); // main loop skips the file instead of retrying forever
            if (vcc) avcodec_free_context(&vcc);
            avformat_close_input(&fmt_ctx);
            m_running.store(false);

            return;
        }
    }

    // Audio codec
    AVCodecContext* acc = nullptr;
    AvResource<AVCodecContext, avcodec_free_context> audio_guard{acc};
    int audio_channels = 2;
    int audio_sample_rate = 48000;
    if (audio_stream_idx >= 0) {
        AVCodecParameters* ap = fmt_ctx->streams[audio_stream_idx]->codecpar;
        const AVCodec* ac = avcodec_find_decoder(ap->codec_id);
        if (ac) {
            acc = avcodec_alloc_context3(ac);
            if (!acc) throw std::bad_alloc();
            if (avcodec_parameters_to_context(acc, ap) < 0) throw std::runtime_error("Invalid audio codec parameters");
            if (avcodec_open2(acc, ac, nullptr) >= 0) {
                audio_channels = acc->ch_layout.nb_channels;
                audio_sample_rate = acc->sample_rate;
                DEBUG_LOG("AUDIO: Codec={} sr={} ch={} fmt={}",
                          ac->name, audio_sample_rate, audio_channels, (int)acc->sample_fmt);
            } else {
                DEBUG_LOG("AUDIO: Failed to open audio codec");
                avcodec_free_context(&acc);
                acc = nullptr;
            }
        }
    }

    const size_t audio_lookahead = (acc && audio_sample_rate > 0)
        ? std::max(size_t{1}, static_cast<size_t>(12.0 / std::max(0.001, m_frame_duration.load()))) : SIZE_MAX;
    if (acc && audio_sample_rate > 0) init_audio();
    m_max_queued_frames.store(std::min(m_max_queued_frames.load(), audio_lookahead));

    // Swresample — FFmpeg 6 uses swr_alloc_set_opts2 with robust channel layout fallbacks
    SwrContext* swr = nullptr;
    AvResource<SwrContext, swr_free> resampler_guard{swr};
    if (acc && audio_sample_rate > 0) {
        AVChannelLayout src_ch, dst_ch;
        memset(&src_ch, 0, sizeof(src_ch));
        memset(&dst_ch, 0, sizeof(dst_ch));

        int ch_cnt = (acc->ch_layout.nb_channels > 0) ? acc->ch_layout.nb_channels : (audio_channels > 0 ? audio_channels : 2);
        av_channel_layout_default(&src_ch, ch_cnt);
        av_channel_layout_default(&dst_ch, 2);

        int ret = swr_alloc_set_opts2(&swr,
            &dst_ch, AV_SAMPLE_FMT_S16, 48000,
            &src_ch, (AVSampleFormat)acc->sample_fmt, audio_sample_rate,
            0, nullptr);
        if (ret < 0 || !swr) {
            DEBUG_LOG("AUDIO: swr_alloc_set_opts2 failed: {}", ret);
            swr_free(&swr);
        } else {
            ret = swr_init(swr);
            [[unlikely]]
            if (ret < 0) {
                DEBUG_LOG("AUDIO: swr_init failed: {}", ret);
                swr_free(&swr);
                swr = nullptr;
            }
        }
        av_channel_layout_uninit(&src_ch);
        av_channel_layout_uninit(&dst_ch);
    }
    auto* video_stream = fmt_ctx->streams[video_stream_idx];
    double rotation = 0.0;
    if (const auto* display = av_packet_side_data_get(video_stream->codecpar->coded_side_data,
            video_stream->codecpar->nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX);
        display && display->size >= sizeof(int32_t) * 9) {
        const double angle = -av_display_rotation_get(reinterpret_cast<const int32_t*>(display->data));
        if (std::isfinite(angle)) rotation = std::remainder(angle, 360.0);
    }
    const auto sar = av_guess_sample_aspect_ratio(fmt_ctx, video_stream, nullptr);
    const double pixel_aspect = sar.num > 0 && sar.den > 0 ? std::clamp(av_q2d(sar), 0.1, 10.0) : 1.0;
    const auto convert = [&](AVFrame* source, VideoFrame& output, NV12Converter& converter, int width, int height) {
        if (!converter.convert(source, output, width, height)) return false;
        const double frame_sar = source->sample_aspect_ratio.num > 0 && source->sample_aspect_ratio.den > 0
            ? std::clamp(av_q2d(source->sample_aspect_ratio), 0.1, 10.0) : pixel_aspect;
        output.aspect_ratio = static_cast<double>(source->width) * frame_sar / source->height;
        output.rotation = rotation;
        const auto matrix = source->colorspace != AVCOL_SPC_UNSPECIFIED ? source->colorspace : vcc->colorspace;
        const bool full = source->color_range == AVCOL_RANGE_JPEG || source->format == AV_PIX_FMT_YUVJ420P ||
                          (source->color_range == AVCOL_RANGE_UNSPECIFIED && vcc->color_range == AVCOL_RANGE_JPEG);
        if (matrix == AVCOL_SPC_BT2020_NCL || matrix == AVCOL_SPC_BT2020_CL) {
            output.colorspace = static_cast<SDL_Colorspace>(SDL_DEFINE_COLORSPACE(SDL_COLOR_TYPE_YCBCR,
                full ? SDL_COLOR_RANGE_FULL : SDL_COLOR_RANGE_LIMITED, SDL_COLOR_PRIMARIES_BT2020,
                (source->color_trc == AVCOL_TRC_SMPTE2084 || vcc->color_trc == AVCOL_TRC_SMPTE2084)
                    ? SDL_TRANSFER_CHARACTERISTICS_PQ
                    : ((source->color_trc == AVCOL_TRC_ARIB_STD_B67 || vcc->color_trc == AVCOL_TRC_ARIB_STD_B67)
                        ? SDL_TRANSFER_CHARACTERISTICS_HLG : SDL_TRANSFER_CHARACTERISTICS_BT2020_10BIT),
                matrix == AVCOL_SPC_BT2020_CL ? SDL_MATRIX_COEFFICIENTS_BT2020_CL : SDL_MATRIX_COEFFICIENTS_BT2020_NCL,
                SDL_CHROMA_LOCATION_LEFT));
        } else if (matrix == AVCOL_SPC_BT470BG || matrix == AVCOL_SPC_SMPTE170M ||
                   (matrix == AVCOL_SPC_UNSPECIFIED && source->height <= 576)) {
            output.colorspace = full ? SDL_COLORSPACE_BT601_FULL : SDL_COLORSPACE_BT601_LIMITED;
        } else {
            output.colorspace = full ? SDL_COLORSPACE_BT709_FULL : SDL_COLORSPACE_BT709_LIMITED;
        }
        return true;
    };
    // Calculate decode dimensions in coded orientation; the renderer applies rotation.
    int dst_w = vcc->width, dst_h = vcc->height;
    if (dst_w > 0 && dst_h > 0 && m_target_width > 0 && m_target_height > 0) {
        const bool sideways = std::abs(rotation) > 45 && std::abs(rotation) < 135;
        const int max_w = sideways ? m_target_height : m_target_width;
        const int max_h = sideways ? m_target_width : m_target_height;
        const double scale = std::min({1.0, static_cast<double>(max_w) / dst_w, static_cast<double>(max_h) / dst_h});
        if (scale < 1.0) {
            dst_w = std::min(dst_w, std::max(2, static_cast<int>(dst_w * scale) & ~1));
            dst_h = std::min(dst_h, std::max(2, static_cast<int>(dst_h * scale) & ~1));
        }
    }
    // 4K pacing fix: sources above the display target (1080p) are downscaled to
    // the target size as NV12 (bilinear, no color conversion) so the queued frame,
    // texture upload and queue stay small and the display loop can pace 60fps.
    // 1080p and below keep native resolution (renderer GPU-scales to display).
    NV12Converter converter;
    if (m_target_width > 0 && m_target_height > 0 &&
        (vcc->width > dst_w || vcc->height > dst_h)) {
        g_logger.info("VIDEO_DEC: downscaling {}x{} -> {}x{} NV12 (display pacing)", vcc->width, vcc->height, dst_w, dst_h);
    }
    g_logger.info("VIDEO_DEC: Decoding {} ({}x{} -> {}x{})", m_path.c_str(), vcc->width, vcc->height, dst_w, dst_h);
    const double video_time_base = av_q2d(fmt_ctx->streams[video_stream_idx]->time_base);
    AVPacket* pkt = av_packet_alloc();
    AvResource<AVPacket, av_packet_free> packet_guard{pkt};
    AVFrame* frame = av_frame_alloc();
    AvResource<AVFrame, av_frame_free> frame_guard{frame};
    if (!pkt || !frame) throw std::bad_alloc();

    AVFrame* aframe = nullptr;
    AvResource<AVFrame, av_frame_free> audio_frame_guard{aframe};
    if (acc) { aframe = av_frame_alloc(); if (!aframe) throw std::bad_alloc(); }

    decode_start_time.store(av_gettime_relative() / 1000000.0, std::memory_order_relaxed);
    bool eof = false;
    int vf_count = 0, af_count = 0, ret = 0;
    // Stall detection: if no video frame produced within this many ms, abort
    static constexpr long long STALL_TIMEOUT_US = 3000000; // 3-second fast recovery for GPU stalls // 5 seconds in microseconds
    long long last_frame_ms = av_gettime_relative();
    // Crawl window state (decode-thread-local): count frames pushed per 3s window
    long long crawl_start_us = last_frame_ms;
    int crawl_count = 0;
    int crawl_strikes = 0;
    int consecutive_demux_fails = 0;
    // Decode-speed probe: measured over 120 active decode frames after playback starts
    // (m_prewarm_limit == 0), excluding time spent sleeping on a full frame queue.
    long long probe_start_us = 0;
    long long probe_wait_start_us = 0;
    long long queue_wait_us = 0;
    int probe_start_vf = 0;
    bool rate_probed = false;
    m_decode_fast.store(false, std::memory_order_relaxed);
    while (is_running() && !eof) {

        // Stall detection: abort if queue is empty and no frame produced for too long
        if (video_stream_idx >= 0 && !has_frames() && (av_gettime_relative() - last_frame_ms) > STALL_TIMEOUT_US) {
            g_logger.warn("VIDEO_DEC: Decoder stalled for {}s, aborting decode of {}", (av_gettime_relative() - last_frame_ms) / 1000000, m_path.c_str());
            break;
        }
        // Crawl watchdog: a stalled HW M2M pipeline keeps demuxing (resetting
        // last_frame_ms above) while delivering frames at a crawl, so the
        // hard-stall check never fires. Only trigger if the queue is actually starving (<10 frames),
        // preventing false E530 triggers when the decode thread pauses on a full buffer.
        long long now_us_crawl = av_gettime_relative();
        if ((is_hw || is_m2m) && video_stream_idx >= 0 && now_us_crawl - crawl_start_us >= 3000000LL) {
            size_t q_sz = 0;
            {
                std::lock_guard lk(m_queue_mtx);
                q_sz = m_frame_queue.size();
            }
            if (q_sz < 10 && crawl_count < 10) {
                if (++crawl_strikes >= 2) {
                    g_logger.error("VIDEO_DEC: [E530] Frame crawl detected ({} frames/3s window, queue_size={}): HW M2M pipeline stalled, disabling HW accel for this session, advancing item", crawl_count, q_sz);
                    if (!m_is_prewarm.load(std::memory_order_relaxed)) trigger_error(530);
                    hw_disabled_session.store(true, std::memory_order_relaxed);

                    eof = true;
                    break;
                }
            } else {
                crawl_strikes = 0;
            }
            crawl_start_us = now_us_crawl;
            crawl_count = 0;
        }
        io_data.start_time = av_gettime_relative();
        ret = av_read_frame(fmt_ctx, pkt);
        if (ret >= 0) {
            last_frame_ms = av_gettime_relative(); // Reset watchdog on active demux progress
        }
        if (ret == AVERROR(EAGAIN)) {
            av_packet_unref(pkt);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        [[unlikely]]
        if (ret < 0) {
            g_logger.info("VIDEO_DEC: av_read_frame error ret={} (AVERROR_EOF={}, AVERROR(EAGAIN)={})", ret, AVERROR_EOF, AVERROR(EAGAIN));
            if (ret != AVERROR_EOF) {
                const bool read_timed_out = (av_gettime_relative() - io_data.start_time > IO_TIMEOUT_US);
                if (!m_running.load() || is_storage_io_error(ret, read_timed_out)) {
                    g_logger.warn("VIDEO_DEC: Storage/IO error during demux ({}), stopping item {}",
                                  read_timed_out ? "I/O timeout" : format_av_err(ret), m_path.c_str());
                    if (m_running.load() && !m_is_prewarm.load(std::memory_order_relaxed)) trigger_error(101);
                    av_packet_unref(pkt);
                    eof = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                if (++consecutive_demux_fails > 100) {
                    g_logger.warn("VIDEO_DEC: Packet starvation detected (100 consecutive failed reads), triggering EOF recovery for {}", m_path.c_str());
                    eof = true;
                    break;
                }
                g_logger.warn("VIDEO_DEC: [E527] av_read_frame error ret={}, bypassing corrupt packet", ret);
                if (!m_is_prewarm.load(std::memory_order_relaxed)) trigger_error(527);
                av_packet_unref(pkt);
                continue;
            }
        }
        if (ret == AVERROR_EOF) {
            eof = true;
            // Flush audio decoder
            if (acc && aframe) {
                ret = avcodec_send_packet(acc, nullptr);
                if (ret >= 0) {
                    while (ret >= 0) {
                        ret = avcodec_receive_frame(acc, aframe);
                        if (ret != 0) break;
                        if (swr && audio_sample_rate > 0 && aframe->nb_samples > 0 && aframe->extended_data) {
                            const int64_t delay = std::max<int64_t>(0, swr_get_delay(swr, audio_sample_rate));
                            const int64_t scaled = av_rescale_rnd(delay + aframe->nb_samples, 48000, audio_sample_rate, AV_ROUND_UP);
                            const int max_s = static_cast<int>(std::clamp<int64_t>(scaled, 1, 48000LL * 10));
                            if (static_cast<size_t>(max_s) * 2 > audio_resample_buf.size()) {
                                audio_resample_buf.resize(static_cast<size_t>(max_s) * 2 + 1024);
                            }
                            uint8_t* outbuf[1] = { reinterpret_cast<uint8_t*>(audio_resample_buf.data()) };
                            int os = swr_convert(swr, outbuf, max_s,
                                                 const_cast<const uint8_t**>(aframe->extended_data), aframe->nb_samples);
                            int64_t apts = (aframe->best_effort_timestamp != AV_NOPTS_VALUE) ? aframe->best_effort_timestamp : aframe->pts;
                            double pa_s = (apts != AV_NOPTS_VALUE) ? av_q2d(fmt_ctx->streams[audio_stream_idx]->time_base) * apts : std::numeric_limits<double>::quiet_NaN();
                            if (os > 0) { push_audio_samples({audio_resample_buf.data(), static_cast<size_t>(os) * 2}, pa_s); af_count += os; }
                        }
                    }
                }
                // Drain any remaining resampler filter delay samples at EOF
                if (swr && audio_sample_rate > 0) {
                    const int64_t rem = av_rescale_rnd(std::max<int64_t>(0, swr_get_delay(swr, audio_sample_rate)), 48000, audio_sample_rate, AV_ROUND_UP);
                    if (rem > 0) {
                        const int max_s = static_cast<int>(std::clamp<int64_t>(rem, 1, 48000LL * 4));
                        if (static_cast<size_t>(max_s) * 2 > audio_resample_buf.size()) {
                            audio_resample_buf.resize(static_cast<size_t>(max_s) * 2 + 1024);
                        }
                        uint8_t* outbuf[1] = { reinterpret_cast<uint8_t*>(audio_resample_buf.data()) };
                        int os = swr_convert(swr, outbuf, max_s, nullptr, 0);
                        if (os > 0) { push_audio_samples({audio_resample_buf.data(), static_cast<size_t>(os) * 2}, std::numeric_limits<double>::quiet_NaN()); af_count += os; }
                    }
                }
            }
            g_logger.info("VIDEO_DEC: Outer loop exited. is_running={} eof={} vf_count={} af_count={}", is_running(), eof, vf_count, af_count);
    g_logger.info("VIDEO_DEC: After outer loop. is_running={} eof={} vf={} pkt={}", is_running(), eof, vf_count, af_count);

    // Flush video decoder to drain remaining buffered frames
            if (vcc) {
                int send_ret = avcodec_send_packet(vcc, nullptr);
                g_logger.debug("VIDEO_DEC: flush send ret={}", send_ret);
                bool flush_pending = (send_ret == AVERROR(EAGAIN));
                if (send_ret == 0 || flush_pending) {
                    while (is_running()) {
                        int flush_ret = avcodec_receive_frame(vcc, frame);
                        g_logger.debug("VIDEO_DEC: flush receive ret={}", flush_ret);
                        if (flush_ret == AVERROR(EAGAIN) && flush_pending) {
                            send_ret = avcodec_send_packet(vcc, nullptr);
                            flush_pending = (send_ret == AVERROR(EAGAIN));
                            if (send_ret == 0 || flush_pending) continue;
                            break;
                        }
                        if (flush_ret == AVERROR(EAGAIN) || flush_ret == AVERROR_EOF) break;
                        if (flush_ret < 0) {
                            g_logger.warn("VIDEO_DEC: Bad frame during flush ret={}, skipping", flush_ret);
                            break;
                        }
                        vf_count++;
                        last_frame_ms = av_gettime_relative();
                        m_decoded_frames.fetch_add(1, std::memory_order_relaxed);
                        AVFrame* sw_frame2 = frame;
                        AVFrame* tmp_sw2 = nullptr;
                        AvResource<AVFrame, av_frame_free> tmp_sw2_guard{tmp_sw2};
                        const double duration = frame->duration * video_time_base;
                        int64_t pts_raw1_pre = (frame->best_effort_timestamp != AV_NOPTS_VALUE) ? frame->best_effort_timestamp : (frame->pts != AV_NOPTS_VALUE ? frame->pts : frame->pkt_dts);
                        if (frame->format == AV_PIX_FMT_DRM_PRIME || frame->hw_frames_ctx) {
                            tmp_sw2 = av_frame_alloc();
                            if (!tmp_sw2) throw std::bad_alloc();
                            if (av_hwframe_transfer_data(tmp_sw2, frame, 0) >= 0) {
                                sw_frame2 = tmp_sw2;
                                av_frame_unref(frame);
                            } else {
                                g_logger.warn("VIDEO_DEC: flush hw transfer failed, skipping");
                                av_frame_free(&tmp_sw2);
                                av_frame_unref(frame);
                                continue;
                            }
                        }
                        VideoFrame vf;
                        vf.duration = duration;
                        vf.format = sw_frame2->format;
                        if (!convert(sw_frame2, vf, converter, dst_w, dst_h)) {
                            if (tmp_sw2) av_frame_free(&tmp_sw2);
                            av_frame_unref(frame);
                            continue;
                        }
                        if (tmp_sw2) av_frame_free(&tmp_sw2); // after last use of sw_frame2
                        int64_t pts_raw1 = pts_raw1_pre;
                        if (pts_raw1 != AV_NOPTS_VALUE) {
                            vf.pts = video_time_base * pts_raw1;
                        }
                        note_frame_anchor(vf.pts, pts_raw1 != AV_NOPTS_VALUE, eof);
                        {
                            std::unique_lock<std::mutex> lk(m_queue_mtx);
                            m_queue_cv.wait(lk, [this] {
                                return m_frame_queue.size() < get_max_queued_frames() || !m_running.load();
                            });
                            if (!m_running.load()) break;
                            if (decode_start_time.load(std::memory_order_relaxed) == 0.0) {
                                decode_start_time.store(av_gettime_relative() / 1000000.0, std::memory_order_relaxed);
                            }
                            m_frame_queue.push(std::move(vf));
                            ++crawl_count;
                            m_produced_frame = true;
                        }
                        last_frame_ms = av_gettime_relative();
                        g_logger.debug("[TRACE] VIDEO_DEC: Pushed frame #{}, queue_size={}", vf_count, frame_queue_size());
                        av_frame_unref(frame);
                        if (vf_count % 100 == 0) g_logger.debug("VIDEO_DEC: queue_depth={}", frame_queue_size());
                    }
                }
            }
            // Set EOF flag after flush completes so guards know decoder truly finished
            if (eof) g_logger.info("VIDEO_DEC: Natural EOF reached. vf={} pkt={}", vf_count, af_count);
            break;
        }
        if (pkt->stream_index == video_stream_idx) {
            // Start speed probe once active playback begins (prewarm cap lifted).
            if (!rate_probed && m_prewarm_limit.load(std::memory_order_relaxed) == 0) {
                if (probe_start_us == 0) {
                    probe_start_us = av_gettime_relative();
                    probe_wait_start_us = queue_wait_us;
                    probe_start_vf = vf_count;
                } else if (vf_count - probe_start_vf >= 120) {
                    rate_probed = true;
                    const long long active_us = (av_gettime_relative() - probe_start_us) - (queue_wait_us - probe_wait_start_us);
                    const double secs = active_us / 1000000.0;
                    const double play_fps = m_frame_duration > 0 ? 1.0 / m_frame_duration : 30.0;
                    if (secs > 0.0) {
                        const double dec_fps = (vf_count - probe_start_vf) / secs;
                        const bool fast = dec_fps >= play_fps * 1.5;
                        m_decode_fast.store(fast, std::memory_order_relaxed);
                        g_logger.info("VIDEO_DEC: decode speed {:.1f}fps vs {:.1f}fps playback -> {} lookahead",
                                      dec_fps, play_fps, fast ? "bounded" : "deep");
                    }
                }
            }
            // Periodically refresh available RAM budget as played frames are freed from memory
            static thread_local int last_ram_refresh_vf = -1;
            if (vf_count > 0 && (last_ram_refresh_vf < 0 || vf_count - last_ram_refresh_vf >= 60)) {
                last_ram_refresh_vf = vf_count;
                size_t cap = calculate_max_queued_frames(dst_w > 0 ? dst_w : m_target_width,
                                                         dst_h > 0 ? dst_h : m_target_height);
                if (m_decode_fast.load(std::memory_order_relaxed)) {
                    const size_t time_cap = m_frame_duration > 0 ? static_cast<size_t>(12.0 / m_frame_duration) : 360;
                    cap = std::min(std::max(time_cap, size_t{1}), cap);
                }
                m_max_queued_frames.store(std::min(cap, audio_lookahead), std::memory_order_relaxed);
            }
            vcc->skip_frame = AVDISCARD_DEFAULT;
            vcc->skip_loop_filter = AVDISCARD_DEFAULT;
            vcc->skip_idct = AVDISCARD_DEFAULT;

            ret = avcodec_send_packet(vcc, pkt);
            if (ret == AVERROR(EAGAIN)) {
                // GPU Decoder queue full: drain decoded frames first to release HW buffers
                while (is_running()) {
                    int r_drain = avcodec_receive_frame(vcc, frame);
                    if (r_drain == AVERROR(EAGAIN) || r_drain == AVERROR_EOF) break;
                    if (r_drain < 0) { av_frame_unref(frame); break; }
                    if (frame->decode_error_flags != 0 || (frame->flags & AV_FRAME_FLAG_CORRUPT)) {
                        av_frame_unref(frame);
                        continue;
                    }
                    
                    vf_count++;
                    m_decoded_frames.fetch_add(1, std::memory_order_relaxed);
                    consecutive_demux_fails = 0;
                    
                    AVFrame* sw_frame = frame;
                    AVFrame* tmp_sw = nullptr;
                    AvResource<AVFrame, av_frame_free> tmp_sw_guard{tmp_sw};
                    const double duration = frame->duration * video_time_base;
                    int64_t pts_raw_pre = (frame->best_effort_timestamp != AV_NOPTS_VALUE) ? frame->best_effort_timestamp : (frame->pts != AV_NOPTS_VALUE ? frame->pts : frame->pkt_dts);
                    if (frame->format == AV_PIX_FMT_DRM_PRIME || frame->hw_frames_ctx) {
                        tmp_sw = av_frame_alloc();
                        if (!tmp_sw) throw std::bad_alloc();
                        if (av_hwframe_transfer_data(tmp_sw, frame, 0) >= 0) {
                            sw_frame = tmp_sw;
                            av_frame_unref(frame);
                        } else {
                            av_frame_free(&tmp_sw);
                            av_frame_unref(frame);
                            continue;
                        }
                    }
                    VideoFrame vf;
                    vf.duration = duration;
                    vf.format = sw_frame->format;
                    if (!convert(sw_frame, vf, converter, dst_w, dst_h)) {
                        if (tmp_sw) av_frame_free(&tmp_sw);
                        av_frame_unref(frame);
                        continue;
                    }
                    if (tmp_sw) av_frame_free(&tmp_sw);
                    int64_t pts_raw2 = pts_raw_pre;
                    if (pts_raw2 != AV_NOPTS_VALUE) {
                        vf.pts = video_time_base * pts_raw2;
                        m_last_frame_pts.store(vf.pts, std::memory_order_relaxed);
                    }
                    note_frame_anchor(vf.pts, pts_raw2 != AV_NOPTS_VALUE, eof);
                    {
                        const long long wait_t0 = av_gettime_relative();
                        std::unique_lock<std::mutex> lk(m_queue_mtx);
                        m_queue_cv.wait(lk, [this] { return m_frame_queue.size() < get_max_queued_frames() || !m_running.load(); });
                        queue_wait_us += av_gettime_relative() - wait_t0;
                        if (!m_running.load()) break;
                        m_frame_queue.push(std::move(vf));
                        ++crawl_count;
                        m_produced_frame = true;
                    }
                    last_frame_ms = av_gettime_relative();
                }
                // Retry sending the packet after GPU buffer space freed up
                if (!is_running()) { av_packet_unref(pkt); break; }
                ret = avcodec_send_packet(vcc, pkt);
            }
            av_packet_unref(pkt);
            if (ret < 0 || !is_running()) continue;

            // Drain remaining frames from decoder
            while (is_running()) {
            ret = avcodec_receive_frame(vcc, frame);
            // hot-path debug log omitted
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) break;
            [[unlikely]]
            if (ret < 0) {
                g_logger.warn("VIDEO_DEC: [E527] Bad frame ret={}, skipping frame", ret);
                if (!m_is_prewarm.load(std::memory_order_relaxed)) trigger_error(527);
                av_frame_unref(frame);
                continue;
            }

            // Skip corrupted noise frames flagged by decoder
            if (frame->decode_error_flags != 0 || (frame->flags & AV_FRAME_FLAG_CORRUPT)) {
                g_logger.warn("VIDEO_DEC: [E527] Skipping corrupt frame flags=0x{} error=0x{}", frame->flags, frame->decode_error_flags);
                if (!m_is_prewarm.load(std::memory_order_relaxed)) trigger_error(527);
                av_frame_unref(frame);
                continue;
            }

            vf_count++;
            m_decoded_frames.fetch_add(1, std::memory_order_relaxed);
            consecutive_demux_fails = 0;
            last_frame_ms = av_gettime_relative(); // Stall detection

            // Capture PTS before any av_frame_unref() to prevent use-after-free on HW path
            const double duration = frame->duration * video_time_base;
            int64_t pts_raw = (frame->best_effort_timestamp != AV_NOPTS_VALUE)
                ? frame->best_effort_timestamp
                : (frame->pts != AV_NOPTS_VALUE ? frame->pts : frame->pkt_dts);

            // Transfer HW frames (DRM_PRIME/V4L2) to CPU-accessible format before scaling
            AVFrame* sw_frame = frame;
            AVFrame* tmp_sw = nullptr;
            AvResource<AVFrame, av_frame_free> tmp_sw_guard{tmp_sw};
            if (frame->format == AV_PIX_FMT_DRM_PRIME || frame->hw_frames_ctx) {
                tmp_sw = av_frame_alloc();
                if (!tmp_sw) throw std::bad_alloc();
                if (av_hwframe_transfer_data(tmp_sw, frame, 0) >= 0) {
                    sw_frame = tmp_sw;
                    av_frame_unref(frame); // Release V4L2 output buffer immediately to prevent DPB overflow
                } else {
                    g_logger.warn("VIDEO_DEC: av_hwframe_transfer_data failed, skipping frame");
                    if (!m_is_prewarm.load(std::memory_order_relaxed)) trigger_error(528);
                    av_frame_free(&tmp_sw);
                    av_frame_unref(frame);
                    continue;
                }
            }
            VideoFrame vf;
            vf.duration = duration;
            vf.format = sw_frame->format;
            if (!convert(sw_frame, vf, converter, dst_w, dst_h)) {
                if (tmp_sw) av_frame_free(&tmp_sw);
                av_frame_unref(frame);
                continue;
            }
            if (tmp_sw) av_frame_free(&tmp_sw);
            // Use pre-captured PTS (saved before av_frame_unref on HW path)
            if (pts_raw != AV_NOPTS_VALUE) {
                vf.pts = video_time_base * pts_raw;
            }
            // Track last decoded frame PTS for accurate countdown timer
            if (vf.pts > 0) m_last_frame_pts.store(vf.pts + m_frame_duration, std::memory_order_relaxed);
            note_frame_anchor(vf.pts, pts_raw != AV_NOPTS_VALUE, eof);

            {
                const long long wait_t0 = av_gettime_relative();
                std::unique_lock<std::mutex> lk(m_queue_mtx);
                m_queue_cv.wait(lk, [this] {
                    return m_frame_queue.size() < get_max_queued_frames() || !m_running.load();
                });
                queue_wait_us += av_gettime_relative() - wait_t0;
                if (!m_running.load()) break;
                m_frame_queue.push(std::move(vf));
                ++crawl_count;
                m_produced_frame = true;
            }
            last_frame_ms = av_gettime_relative();
            av_frame_unref(frame);
            } // end while drain
            if (ret < 0 && ret != AVERROR(EAGAIN) && ret != AVERROR_EOF) {
                g_logger.warn("VIDEO_DEC: Skipping to next packet after bad frame");
                continue;
            }
            }

        else if (pkt->stream_index == audio_stream_idx && acc && aframe) {
            ret = avcodec_send_packet(acc, pkt);
            av_packet_unref(pkt);
            [[unlikely]]
            if (ret < 0) continue;
            while (ret >= 0) {
                ret = avcodec_receive_frame(acc, aframe);
                if (ret != 0) break;
                if (swr && audio_sample_rate > 0 && aframe->nb_samples > 0 && aframe->extended_data) {
                    const int64_t delay = std::max<int64_t>(0, swr_get_delay(swr, audio_sample_rate));
                    const int64_t scaled = av_rescale_rnd(delay + aframe->nb_samples, 48000, audio_sample_rate, AV_ROUND_UP);
                    const int max_s = static_cast<int>(std::clamp<int64_t>(scaled, 1, 48000LL * 10));
                    if (static_cast<size_t>(max_s) * 2 > audio_resample_buf.size()) {
                        audio_resample_buf.resize(static_cast<size_t>(max_s) * 2 + 1024);
                    }
                    uint8_t* outbuf[1] = { reinterpret_cast<uint8_t*>(audio_resample_buf.data()) };
                    int os = swr_convert(swr, outbuf, max_s,
                                         const_cast<const uint8_t**>(aframe->extended_data), aframe->nb_samples);
                    int64_t apts = (aframe->best_effort_timestamp != AV_NOPTS_VALUE) ? aframe->best_effort_timestamp : aframe->pts;
                    double pa_s = (apts != AV_NOPTS_VALUE) ? av_q2d(fmt_ctx->streams[audio_stream_idx]->time_base) * apts : std::numeric_limits<double>::quiet_NaN();
                    if (os > 0) { push_audio_samples({audio_resample_buf.data(), static_cast<size_t>(os) * 2}, pa_s); af_count += os; }
                }
            }
        } else {
            av_packet_unref(pkt);
        }
    }

    g_logger.info("VIDEO_DEC: Done {} ({} vf, {} af)", m_path.c_str(), vf_count, af_count);


    try {
    av_frame_free(&frame);
    if (aframe) av_frame_free(&aframe);
    av_packet_free(&pkt);
    swr_free(&swr);
    av_buffer_unref(&hw_dev);
    if (acc) avcodec_free_context(&acc);
    avcodec_free_context(&vcc);
    avformat_close_input(&fmt_ctx);
    } catch (...) {}

    } catch (const std::exception& e) {
    [[unlikely]]
        g_logger.error("VIDEO_DEC: Exception: {}", e.what());
    } catch (...) {
        g_logger.error("VIDEO_DEC: Unknown exception");
        m_running.store(false);
    }
}
