#include "http_server.h"
#include "file_ops.h"
#include "http_protocol.h"
#include "http_transfer.h"
#include "chores_http.h"
#include "chores_page.h"
#include "dashboard_page.h"
#include "config_page.h"
#include "config_editor.h"
#include "oauth_state.h"
#include <sodium.h>
#include "auth.h"
#include "media_item.h"
#include "util.h"
#include "config.h"
#include "mqtt.h"
#include "google_photos.h"
#include "news_ticker.h"
#include "calendar.h"
#include "stock_streamer.h"
#include "renderer.h"
#include <SDL3_image/SDL_image.h>
extern std::mutex g_sdl_image_mutex;

#include <iostream>
#include <sstream>
#include <vector>
#include <string>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cctype>
#include <format>
#include <thread>
#include <utility>
#include <functional>
#include <fstream>
#include <cstring>
#include <unordered_map>
#include <cmath>
#include <limits>
#include <nlohmann/json.hpp>
#include <strings.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <algorithm>
#include <filesystem>
#include <iomanip>
#include <poll.h>
#include <cstdlib>
#include <csignal>

extern std::vector<MediaItem> g_eligible;
extern int current_idx;
extern std::mutex g_playlist_mtx;

static OAuthState g_oauth_state;
static std::mutex g_oauth_flow_mtx;
static std::string g_oauth_authority;
static std::jthread g_server_thread;
static std::atomic<bool> g_server_running{false};
static std::atomic<int> g_listen_fd{-1};
static std::mutex g_listen_fd_mtx;
static std::mutex g_connections_mtx;
static int g_active_connections = 0;
static std::unordered_map<uint32_t, int> g_peer_connections;

static bool reserve_connection(uint32_t peer_ip) {
    std::lock_guard lock(g_connections_mtx);
    if (g_active_connections >= 32) return false;
    auto& count = g_peer_connections[peer_ip];
    if (count >= 8) return false;
    ++count;
    ++g_active_connections;
    return true;
}

static void release_connection(uint32_t peer_ip) {
    std::lock_guard lock(g_connections_mtx);
    auto peer = g_peer_connections.find(peer_ip);
    if (--peer->second == 0) g_peer_connections.erase(peer);
    --g_active_connections;
}

static bool allow_unverified_request_log() {
    using Clock = std::chrono::steady_clock;
    static std::mutex mutex;
    static auto last = Clock::now();
    static int tokens = 8;
    std::lock_guard lock(mutex);
    const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - last);
    if (elapsed.count() > 0) {
        tokens = std::min<int64_t>(8, tokens + elapsed.count());
        last += elapsed;
    }
    if (!tokens) return false;
    --tokens;
    return true;
}

struct TrackedThreadInfo {
    std::jthread thread;
    std::shared_ptr<std::atomic<bool>> finished;
};
static std::vector<TrackedThreadInfo> g_http_client_threads;
static std::mutex g_http_threads_mtx;

static std::vector<int> g_active_client_fds;
static std::mutex g_active_fds_mtx;
static std::mutex g_capture_request_mtx;
static std::mutex g_infopanels_lifecycle_mtx;

static bool try_acquire_cooldown(std::atomic<int64_t>& last_ms, int64_t cooldown_ms) {
    const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    int64_t prev = last_ms.load(std::memory_order_relaxed);
    while (true) {
        if (now_ms - prev < cooldown_ms) return false;
        if (last_ms.compare_exchange_weak(prev, now_ms, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return true;
        }
    }
}

void register_client_fd(int fd) {
    std::lock_guard<std::mutex> lk(g_active_fds_mtx);
    g_active_client_fds.push_back(fd);
}

static void unregister_client_fd(int fd) {
    std::lock_guard<std::mutex> lk(g_active_fds_mtx);
    auto it = std::find(g_active_client_fds.begin(), g_active_client_fds.end(), fd);
    if (it != g_active_client_fds.end()) {
        g_active_client_fds.erase(it);
    }
}

static bool spawn_tracked_thread(std::function<void()> func) {
    std::lock_guard lock(g_http_threads_mtx);
    if (!g_server_running.load()) return false;
    for (auto it = g_http_client_threads.begin(); it != g_http_client_threads.end();) {
        if (it->finished->load()) {
            if (it->thread.joinable()) it->thread.join();
            it = g_http_client_threads.erase(it);
        } else ++it;
    }
    // Include background requests in the budget; HTTP connections already have a
    // separate cap. Reserve storage before starting a thread that may spawn work.
    if (g_http_client_threads.size() >= 64) return false;
    try {
        g_http_client_threads.reserve(g_http_client_threads.size() + 1);
        auto finished = std::make_shared<std::atomic<bool>>(false);
        std::jthread thread;
        if (!spawn_thread_safe(thread, "http_client", [func = std::move(func), finished] {
            try { func(); } catch (...) {}
            finished->store(true);
        })) return false;
        g_http_client_threads.push_back({std::move(thread), finished});
        return true;
    } catch (...) { return false; }
}

static std::string parse_json_value(const std::string& json, const std::string& key) {
    const auto parsed = nlohmann::json::parse(json, nullptr, false);
    if (!parsed.is_object()) return "";
    const auto it = parsed.find(key);
    if (it == parsed.end() || !it->is_string()) return "";
    return it->get<std::string>();
}

static bool has_query_param(const std::string& request, const std::string& key) {
    return http_protocol::query_param(request, key).has_value();
}
static std::string get_query_param(const std::string& request, const std::string& key) {
    return http_protocol::query_param(request, key).value_or("");
}
// Escape a value for interpolation into an HTML text/attribute context. The OAuth
// pages splice request-derived strings (?error=, the Host header) into markup, which
// was a reflected-XSS sink.
static std::string html_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (char c : s) {
        switch (c) {
            case '&':  out += "&amp;";  break;
            case '<':  out += "&lt;";   break;
            case '>':  out += "&gt;";   break;
            case '"':  out += "&quot;"; break;
            case '\'': out += "&#39;";  break;
            default:   out += c;         break;
        }
    }
    return out;
}

static std::string get_setup_html() {
    return webui::start("Google Photos", "settings") + R"PAGE(
<div class="page-heading"><div><h1>Google Photos</h1><p>Choose photos and videos to add to the frame.</p></div></div>
<div class="stack">
  <section class="card"><div class="card-heading"><h2>Import media</h2></div>
    <div class="row wrap"><button id="pick" class="primary">Start an import</button>
    <a id="picker" class="button" target="_blank" rel="noopener noreferrer" hidden>Open Google Photos</a></div>
    <p id="picker-status" class="status" role="status"></p>
  </section>
  <section class="card"><div class="card-heading"><h2>Link Google Photos</h2></div>
    <p class="hint">Enable the Google Photos Picker API for your Google Cloud project. Use a web OAuth client and add the loopback redirect URI shown below.</p>
    <p id="oauth-uri" class="hint"></p>
    <form id="link-photos">
      <div class="field"><label for="client-id">OAuth client ID</label><input id="client-id" required autocomplete="off" maxlength="512"></div>
      <div class="field"><label for="client-secret">OAuth client secret</label><input type="password" id="client-secret" required autocomplete="new-password" maxlength="512"></div>
      <button type="submit" class="primary">Link account</button>
    </form><p id="oauth-status" class="status" role="status"></p>
  </section>
</div>
<script>
document.addEventListener('DOMContentLoaded',()=>{
 const { $,request,onUnlock }=FrameUI;
 const loopback=location.hostname==='localhost'||location.hostname==='127.0.0.1';
 $('oauth-uri').textContent=loopback?location.origin+'/google_photos_callback':'Open this page through a localhost SSH tunnel to link an account.';
 $('link-photos').hidden=!loopback;
 let timer;
 const update=data=>{
   clearTimeout(timer);
   const labels={ready:'Start an import after linking your Google account.',creating:'Starting a Google Photos selection…',picking:'Open Google Photos, choose your media, and select Done.',importing:'Importing your selection…',complete:'Imported '+data.imported+' new items.',partial:'Imported '+data.imported+' new items. '+data.failed+' could not be saved.',expired:'Selection expired. Start a new import.',failed:'Import failed. Start a new import.',unlinked:'Link your Google Photos account first.',authorization_failed:'Google did not create a Picker session. Check the enabled API and relink your account.'};
   $('picker-status').textContent=labels[data.state]||'';
   const validLink=data.state==='picking'&&data.picker_url?.startsWith('https://photos.google.com/');
   const open=$('picker');open.hidden=!validLink;if(validLink)open.href=data.picker_url;else open.removeAttribute('href');
   $('pick').disabled=data.state==='creating'||data.state==='picking'||data.state==='importing';
   if($('pick').disabled)timer=setTimeout(refresh,5000);
 };
 const refresh=async()=>{try{update(await request('/api/google_photos/picker'));}catch(e){$('picker-status').textContent=e.message;}};
 onUnlock(refresh);
 $('pick').addEventListener('click',async()=>{
   $('pick').disabled=true;$('picker-status').textContent='Starting a Google Photos selection…';
   try{update(await request('/api/google_photos/picker',{fields:{},timeout:40000}));}catch(e){$('picker-status').textContent=e.message;$('pick').disabled=false;}
 });
 $('link-photos').addEventListener('submit',async e=>{
   e.preventDefault();const secret=$('client-secret');const button=e.currentTarget.querySelector('button');
   button.disabled=true;
   try{const result=await request('/google_photos_setup',{fields:{client_id:$('client-id').value,client_secret:secret.value}});secret.value='';
     if(result.authorization_url?.startsWith('https://accounts.google.com/'))location.assign(result.authorization_url);
   }catch(error){$('oauth-status').textContent=error.message;}finally{button.disabled=false;}
 });
 refresh();
});
</script>
)PAGE" + webui::end(VERSION);
}

static std::string get_success_html() {
    return webui::start("Google Photos linked", "settings") +
        R"PAGE(<section class="card stack"><h1>Google Photos linked</h1><p>Open the importer to choose the photos and videos you want on the frame.</p>
        <div><a class="button primary" href="/google_photos_setup">Choose media</a></div></section>)PAGE" +
        webui::end(VERSION);
}

static std::string get_error_html(const std::string& message) {
    return webui::start("Integration error", "settings") +
        "<section class=\"card stack\"><h1>Integration failed</h1><p>" + html_escape(message) +
        "</p><div><a class=\"button primary\" href=\"/google_photos_setup\">Try again</a></div></section>" +
        webui::end(VERSION);
}

static std::string escape_json(const std::string& s) {
    std::string result;
    result.reserve(s.size());
    for (char c : s) {
        switch (c) {
            case '"':  result += "\\\""; break;
            case '\\': result += "\\\\"; break;
            case '\b':  result += "\\b"; break;
            case '\f':  result += "\\f"; break;
            case '\n':  result += "\\n"; break;
            case '\r':  result += "\\r"; break;
            case '\t':  result += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) <= 0x1f) {
                    result += std::format("\\u{:04x}", static_cast<unsigned char>(c));
                } else {
                    result += c;
                }
        }
    }
    return result;
}

static std::string get_api_status(bool include_private_details) {
    int idx = 0;
    int total = 0;
    std::string filename;
    std::string type;
    bool shuffle = false;
    bool paused = false;

    {
        std::lock_guard<std::mutex> lk(g_playlist_mtx);
        total = std::ssize(g_eligible);
        if (total > 0 && current_idx >= 0 && current_idx < total) {
            idx = current_idx;
            if (include_private_details) filename = g_eligible[current_idx].filename;
            type = g_eligible[current_idx].type;
        }
    }
    
    bool mqtt_enabled = false;
    std::string mqtt_broker = "";
    int mqtt_port = 1883;
    bool screen_blanked = g_screen_blanked.load();
    double transition_delay = 15.0;

    {
        std::shared_lock lk(g_config_mtx);
        shuffle = g_cfg.shuffle;
        mqtt_enabled = g_cfg.mqtt_enabled;
        if (include_private_details) mqtt_broker = g_cfg.mqtt_broker;
        mqtt_port = g_cfg.mqtt_port;
        transition_delay = g_cfg.transition_delay;
    }

    paused = g_slideshow_paused.load();

    // Query SoC Temp (Linux sys thermal zone 0)
    double temp_c = 0.0;
    std::ifstream temp_file("/sys/class/thermal/thermal_zone0/temp");
    if (temp_file.is_open()) {
        int raw_temp;
        if (temp_file >> raw_temp) {
            temp_c = raw_temp / 1000.0;
        }
        temp_file.close();
    }

    // Query SQLite cache size
    double db_mb = 0.0;
    try {
        std::string cache_dir;
        { std::shared_lock lk(g_config_mtx); cache_dir = g_cfg.cache_dir; }
        std::string db_path = cache_dir + "/cache.db";
        if (std::filesystem::exists(db_path)) {
            db_mb = std::filesystem::file_size(db_path) / (1024.0 * 1024.0);
        }
    } catch (...) {}

    std::string temp_str = temp_c > 0.0 ? std::format("{:.1f}\u00b0C", temp_c) : std::string("N/A");
    std::string db_str = db_mb > 0.0 ? std::format("{:.2f} MB", db_mb) : std::string("0.00 MB");

    // Query uptime
    std::string uptime_str = "N/A";
    {
        std::ifstream uptime_file("/proc/uptime");
        if (uptime_file.is_open()) {
            double uptime_sec;
            if (uptime_file >> uptime_sec) {
                int days = static_cast<int>(uptime_sec) / 86400;
                int hours = (static_cast<int>(uptime_sec) % 86400) / 3600;
                int mins = (static_cast<int>(uptime_sec) % 3600) / 60;
                if (days > 0) {
                    uptime_str = std::format("{}d {}h", days, hours);
                } else {
                    uptime_str = std::format("{}h {}m", hours, mins);
                }
            }
            uptime_file.close();
        }
    }

    // Query memory usage
    std::string mem_str = "N/A";
    {
        std::ifstream meminfo("/proc/meminfo");
        if (meminfo.is_open()) {
            std::string line;
            uint64_t mem_total = 0, mem_available = 0;
            while (std::getline(meminfo, line)) {
                const auto colon = line.find(':');
                const auto name = std::string_view(line).substr(0, colon);
                if (name == "MemTotal" || name == "MemAvailable") {
                    uint64_t kilobytes = 0;
                    std::istringstream value(line.substr(colon + 1));
                    if (value >> kilobytes) {
                        (name == "MemTotal" ? mem_total : mem_available) = kilobytes / 1024;
                    }
                }
            }
            meminfo.close();
            if (mem_total > 0) {
                const auto used_mb = mem_total - std::min(mem_total, mem_available);
                const auto pct = static_cast<int>(100.0 * used_mb / mem_total);
                mem_str = std::format("{}MB/{}MB ({}%)", used_mb, mem_total, pct);
            }
        }
    }

    // Report the filesystem that backs the app. No subprocess is needed per poll.
    std::string disk_str = "N/A";
    struct statvfs disk{};
    if (statvfs("/", &disk) == 0 && disk.f_blocks >= disk.f_bfree) {
        const auto used = static_cast<long double>(disk.f_blocks - disk.f_bfree);
        const auto accessible = used + disk.f_bavail;
        if (accessible > 0)
            disk_str = std::format("{}%", static_cast<int>(std::ceil(100 * used / accessible)));
    }

    // Determine MQTT status string
    std::string mqtt_status = mqtt_enabled ? "enabled" : "disabled";

    return std::format(R"JSON({{
  "index": {},
  "total": {},
  "filename": "{}",
  "is_video": {},
  "shuffle": {},
  "paused": {},
  "uptime": "{}",
  "temp": "{}",
  "mem": "{}",
  "disk": "{}",
  "db_size": "{}",
  "mqtt_status": "{}",
  "mqtt_broker": "{}",
  "mqtt_port": {},
  "screen_blanked": {},
  "item_timer": {},
  "transition_delay": {}
}})JSON", idx, total, escape_json(filename),
        (type == "video" ? "true" : "false"),
        (shuffle ? "true" : "false"),
        (paused ? "true" : "false"),
        uptime_str, temp_str, mem_str, disk_str, db_str,
        mqtt_status, escape_json(mqtt_broker), mqtt_port,
        (screen_blanked ? "true" : "false"),
        g_item_timer.load(), transition_delay);
}

static std::string get_api_settings() {
    std::shared_lock lk(g_config_mtx);
    return std::format(R"JSON({{
  "transition_delay": {},
  "transition_duration": {},
  "transition_effect": "{}",
  "ken_burns": {},
  "ken_burns_speed": {},
  "shuffle": {},
  "play_just_photos": {},
  "play_just_videos": {},
  "twin_portrait_enabled": {},
  "video_volume": {},
  "timer_enabled": {},
  "filename_enabled": {},
  "count_enabled": {},
  "date_overlay_enabled": {},
  "clock_enabled": {},
  "blurred_background": {},
  "color_matched_matte": {},
  "matting": {},
  "matting_size": {},
  "mqtt_enabled": {},
  "mqtt_broker": "{}",
  "mqtt_port": {},
  "mqtt_topic_prefix": "{}",
  "google_photos_enabled": {},
  "google_photos_album_id": "{}",
  "google_photos_sync_interval": {},
  "api_key_set": {},
  "touch_enabled": {},
  "geotag_enabled": {},
  "geotag_x": {},
  "geotag_y": {},
  "geotag_offset_x": {},
  "geotag_offset_y": {},
  "geotag_font_size": {},
  "geotag_color": "{}",
  "log_level": "{}",
  "log_keep_count": {},
  "timezone": "{}",
  "infopanels_enabled": {},
  "left_panel_enabled": {},
  "left_panel_max_chores": {},
  "left_panel_show_completed": {},
  "left_panel_clock_enabled": {},
  "news_enabled": {},
  "news_source": "{}",
  "news_local_query": "{}",
  "news_blacklist": "{}",
  "news_refresh_minutes": {},
  "news_scroll_speed": {},
  "news_font_size": {},
  "gcalendar_enabled": {},
  "gcalendar_source_type": "{}",
  "gcalendar_ical_url_set": {},
  "gcalendar_name": "{}",
  "gcalendar_refresh_minutes": {},
  "gcalendar_max_events": {}
}})JSON",
        g_cfg.transition_delay,
        g_cfg.transition_duration,
        escape_json(g_cfg.transition_effect),
        g_cfg.ken_burns,
        g_cfg.ken_burns_speed,
        g_cfg.shuffle,
        g_cfg.play_just_photos,
        g_cfg.play_just_videos,
        g_cfg.twin_portrait_enabled,
        g_cfg.video_volume,
        g_cfg.timer_enabled,
        g_cfg.filename_enabled,
        g_cfg.count_enabled,
        g_cfg.date_overlay_enabled,
        g_cfg.clock_enabled,
        g_cfg.blurred_background,
        g_cfg.color_matched_matte,
        g_cfg.matting,
        g_cfg.matting_size,
        g_cfg.mqtt_enabled,
        escape_json(g_cfg.mqtt_broker),
        g_cfg.mqtt_port,
        escape_json(g_cfg.mqtt_topic_prefix),
        g_cfg.google_photos_enabled,
        escape_json(g_cfg.google_photos_album_id),
        g_cfg.google_photos_sync_interval,
        !g_cfg.http_api_key.empty(),
        g_cfg.touch_enabled,
        g_cfg.geotag_enabled,
        g_cfg.geotag_x,
        g_cfg.geotag_y,
        g_cfg.geotag_offset_x,
        g_cfg.geotag_offset_y,
        g_cfg.geotag_font_size,
        escape_json(g_cfg.geotag_color),
        escape_json(g_cfg.log_level),
        g_cfg.log_keep_count,
        escape_json(g_cfg.timezone),
        g_cfg.infopanels_enabled,
        g_cfg.left_panel_enabled,
        g_cfg.left_panel_max_chores,
        g_cfg.left_panel_show_completed,
        g_cfg.left_panel_clock_enabled,
        g_cfg.news_enabled,
        escape_json(g_cfg.news_source),
        escape_json(g_cfg.news_local_query),
        escape_json([&](){ std::string r; for (size_t k=0; k<g_cfg.news_blacklist.size(); ++k) { if(k>0) r += ", "; r += g_cfg.news_blacklist[k]; } return r; }()),
        g_cfg.news_refresh_minutes,
        g_cfg.news_scroll_speed,
        g_cfg.news_font_size,
        g_cfg.gcalendar_enabled,
        escape_json(g_cfg.gcalendar_source_type),
        !g_cfg.gcalendar_ical_url.empty(),
        escape_json(g_cfg.gcalendar_name),
        g_cfg.gcalendar_refresh_minutes,
        g_cfg.gcalendar_max_events);
}

static thread_local int response_timeout_ms = 2000;

static const std::string VIDEO_FALLBACK_SVG = R"SVG(
<svg xmlns="http://www.w3.org/2000/svg" width="400" height="300" viewBox="0 0 400 300">
  <defs>
    <linearGradient id="bg" x1="0%" y1="0%" x2="100%" y2="100%">
      <stop offset="0%" stop-color="#1e1b4b"/>
      <stop offset="100%" stop-color="#311042"/>
    </linearGradient>
  </defs>
  <rect width="100%" height="100%" fill="url(#bg)"/>
  <circle cx="200" cy="130" r="45" fill="none" stroke="#a21caf" stroke-width="4" stroke-dasharray="10 5" opacity="0.8"/>
  <path d="M190 110 L220 130 L190 150 Z" fill="#f43f5e"/>
  <text x="200" y="210" font-family="'Outfit', 'Inter', sans-serif" font-size="18" fill="#f8fafc" font-weight="600" text-anchor="middle">Video Playback Active</text>
  <text x="200" y="235" font-family="'Outfit', 'Inter', sans-serif" font-size="12" fill="#94a3b8" text-anchor="middle">Rendering directly on HDMI display</text>
</svg>
)SVG";

static void send_response(int fd, const std::string& status_line, const std::string& mime, const std::string& body) {
    std::string headers = std::format(
        "{}\r\nContent-Type: {}\r\nContent-Length: {}\r\n"
        "Cache-Control: no-store, must-revalidate\r\n"
        "X-Content-Type-Options: nosniff\r\nX-Frame-Options: DENY\r\n"
        "Referrer-Policy: no-referrer\r\n"
        "Content-Security-Policy: default-src 'self'; img-src 'self' blob:; style-src 'self' 'unsafe-inline'; script-src 'self' 'unsafe-inline'; connect-src 'self'; frame-ancestors 'none'; base-uri 'none'; object-src 'none'\r\n"
        "Connection: close\r\n\r\n",
        status_line, mime == "text/html" ? "text/html; charset=utf-8" : mime, body.size());
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(response_timeout_ms);
    if (http_protocol::send_until(fd, headers, deadline)) http_protocol::send_until(fd, body, deadline);
}

static bool valid_screenshot_name(std::string_view name) {
    return name.ends_with(".png") && name.size() <= 255 &&
           name.find("..") == name.npos && name.find_first_of("/\\") == name.npos &&
           name.find('\0') == name.npos;
}

static bool stream_regular_file(int fd, const std::string& path, std::string_view mime, const char* not_found_msg) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(response_timeout_ms);
    const int file_fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (file_fd < 0) {
        send_response(fd, "HTTP/1.1 404 Not Found", "text/plain", not_found_msg);
        return false;
    }
    struct FdGuard {
        int f;
        ~FdGuard() { if (f >= 0) ::close(f); }
    } guard{file_fd};

    struct stat st{};
    if (::fstat(file_fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
        send_response(fd, "HTTP/1.1 404 Not Found", "text/plain", not_found_msg);
        return false;
    }
    auto remaining = static_cast<uintmax_t>(st.st_size);
    const auto headers = std::format(
        "HTTP/1.1 200 OK\r\nContent-Type: {}\r\nContent-Length: {}\r\n"
        "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n"
        "X-Frame-Options: DENY\r\nReferrer-Policy: no-referrer\r\n"
        "Content-Security-Policy: default-src 'none'; frame-ancestors 'none'\r\n"
        "Connection: close\r\n\r\n",
        mime, remaining);
    if (!http_protocol::send_until(fd, headers, deadline)) return false;

    char buffer[8192];
    while (remaining && std::chrono::steady_clock::now() < deadline) {
        const size_t want = static_cast<size_t>(std::min<uintmax_t>(sizeof(buffer), remaining));
        const ssize_t bytes = ::read(file_fd, buffer, want);
        if (bytes < 0) {
            if (errno == EINTR) continue;
            // A regular file normally ignores O_NONBLOCK. Close on EAGAIN
            // instead of spinning on a file descriptor that always polls ready.
            break;
        }
        if (bytes == 0) break;
        if (!http_protocol::send_until(fd, std::string_view(buffer, static_cast<size_t>(bytes)), deadline)) break;
        remaining -= static_cast<uintmax_t>(bytes);
    }
    return remaining == 0;
}

// Retention only owns files created by the capture endpoint. Other PNGs may
// have been placed in the directory by the user.
static bool generated_screenshot(std::string_view name) {
    if (!name.starts_with("screenshot_") || !name.ends_with(".png")) return false;
    name.remove_prefix(11);
    name.remove_suffix(4);
    if (name.size() < 17 || name[8] != '_' || name[15] != '_') return false;
    const auto digits = [](std::string_view field) {
        return field.find_first_not_of("0123456789") == field.npos;
    };
    return digits(name.substr(0, 8)) && digits(name.substr(9, 6)) && digits(name.substr(16));
}

static void handle_screenshot(int fd) {
    std::unique_lock capture(g_capture_request_mtx, std::try_to_lock);
    if (!capture.owns_lock()) {
        send_response(fd, "HTTP/1.1 409 Conflict", "text/plain", "Screenshot capture already in progress");
        return;
    }
    std::string dir = "/app/screenshots";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    time_t now = time(nullptr);
    struct tm tm_buf;
    localtime_r(&now, &tm_buf);
    char time_str[64];
    strftime(time_str, sizeof(time_str), "%Y%m%d_%H%M%S", &tm_buf);

    std::string shot_filename = std::string("screenshot_") + time_str + "_" + std::to_string(SDL_GetTicks()) + ".png";
    std::string shot_path = dir + "/" + shot_filename;

    auto req = std::make_shared<ScreenshotRequest>();
    {
        std::lock_guard lk(g_screenshot_mtx);
        g_pending_screenshot = req;
        g_screenshot_pending.store(true, std::memory_order_release);
    }

    SDL_Surface* surf = nullptr;
    bool ok = false;
    {
        std::unique_lock rlk(req->mtx);
        const bool ready = req->cv.wait_for(rlk, std::chrono::milliseconds(5000), [&] {
            return req->ready;
        });
        if (!ready) {
            req->cancelled = true;
            rlk.unlock();
            {
                std::lock_guard lk(g_screenshot_mtx);
                if (g_pending_screenshot == req) {
                    g_pending_screenshot.reset();
                    g_screenshot_pending.store(false, std::memory_order_release);
                }
            }
            send_response(fd, "HTTP/1.1 504 Gateway Timeout", "text/plain", "Screenshot capture timed out");
            return;
        }
        ok = req->ok;
        surf = req->surface;
        req->surface = nullptr;
    }

    bool saved = false;
    if (ok && surf) {
        std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> surf_guard(surf, SDL_DestroySurface);
        std::unique_ptr<SDL_IOStream, decltype(&SDL_CloseIO)> png(SDL_IOFromDynamicMem(), SDL_CloseIO);
        bool encoded = false;
        if (png) {
            std::lock_guard lock(g_sdl_image_mutex);
            encoded = IMG_SavePNG_IO(surf_guard.get(), png.get(), false);
        }
        surf_guard.reset();
        if (encoded) {
            const auto size = SDL_GetIOSize(png.get());
            const auto* bytes = static_cast<const char*>(SDL_GetPointerProperty(
                SDL_GetIOProperties(png.get()), SDL_PROP_IOSTREAM_DYNAMIC_MEMORY_POINTER, nullptr));
            if (bytes && size > 0)
                saved = write_file_atomic(shot_path, std::string_view(bytes, static_cast<size_t>(size)));
        }
    }

    if (!saved) {
        send_response(fd, "HTTP/1.1 500 Internal Server Error", "text/plain", "Failed to capture screenshot");
        return;
    }

    // Auto-prune older screenshots keeping the latest 50
    try {
        std::vector<std::filesystem::directory_entry> entries;
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
            if (entry.path() != shot_path && std::filesystem::is_regular_file(entry.symlink_status()) &&
                generated_screenshot(entry.path().filename().string())) {
                entries.push_back(entry);
            }
        }
        if (entries.size() > 49) {
            std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
                return a.last_write_time() < b.last_write_time();
            });
            for (size_t i = 0; i < entries.size() - 49; ++i) {
                std::filesystem::remove(entries[i].path(), ec);
            }
        }
    } catch (...) {}

    stream_regular_file(fd, shot_path, "image/png", "Failed to open screenshot file");
}

static void handle_screenshots_list(int fd) {
    std::string dir = "/app/screenshots";
    std::error_code ec;
    std::vector<std::filesystem::directory_entry> entries;
    try {
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
            if (std::filesystem::is_regular_file(entry.symlink_status()) &&
                valid_screenshot_name(entry.path().filename().string())) {
                entries.push_back(entry);
            }
        }
        std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
            return a.last_write_time() > b.last_write_time(); // newest first
        });
    } catch (...) {}

    std::ostringstream ss;
    ss << "[";
    bool first = true;
    for (const auto& entry : entries) {
        const auto size = entry.file_size(ec);
        if (ec) continue; // A capture may have aged out after we listed the directory.
        if (!first) ss << ",";
        first = false;
        const auto name = entry.path().filename().string();
        ss << "{\"filename\":\"" << escape_json(name) << "\",\"size_bytes\":" << size
           << ",\"url\":\"/api/screenshots/" << http_protocol::url_encode(name) << "\"}";
    }
    ss << "]";
    send_response(fd, "HTTP/1.1 200 OK", "application/json", ss.str());
}

static void handle_screenshot_file(int fd, const std::string& filename) {
    if (!valid_screenshot_name(filename)) {
        send_response(fd, "HTTP/1.1 400 Bad Request", "text/plain", "Invalid filename");
        return;
    }
    const std::string path = "/app/screenshots/" + filename;
    stream_regular_file(fd, path, "image/png", "Screenshot not found");
}

static void handle_preview(int fd) {
    std::string path = "";
    std::string type = "image";

    {
        std::lock_guard<std::mutex> lk(g_playlist_mtx);
        if (!g_eligible.empty() && current_idx >= 0 && current_idx < std::ssize(g_eligible)) {
            path = g_eligible[current_idx].path;
            type = g_eligible[current_idx].type;
        }
    }

    // Video Fallback Card
    if (type == "video" || path.empty()) {
        send_response(fd, "HTTP/1.1 200 OK", "image/svg+xml", VIDEO_FALLBACK_SVG);
        return;
    }

    // Determine MIME type
    std::string mime = "image/jpeg";
    std::string lower_path = path;
    std::transform(lower_path.begin(), lower_path.end(), lower_path.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    std::string ext = std::filesystem::path(lower_path).extension().string();
    if (ext == ".png") mime = "image/png";
    else if (ext == ".webp") mime = "image/webp";
    else if (ext == ".gif") mime = "image/gif";
    else if (ext == ".bmp") mime = "image/bmp";

    // CIFS can block inside open/fstat/read even with O_NONBLOCK. Keep those
    // calls off joinable HTTP workers and let the active I/O retain its slot
    // until it actually exits, including after a client timeout.
    struct Transfer {
        std::shared_ptr<std::atomic<int>> slots;
        int socket = -1;
        std::mutex mutex;
        std::condition_variable ready;
        bool finished = false;
        ~Transfer() {
            if (socket >= 0) close(socket);
            if (slots) slots->fetch_sub(1);
        }
    };
    static const auto slots = std::make_shared<std::atomic<int>>(0);
    auto transfer = std::make_shared<Transfer>();
    if (slots->fetch_add(1) >= 2) {
        slots->fetch_sub(1);
        send_response(fd, "HTTP/1.1 503 Service Unavailable", "text/plain", "Preview transfers are busy");
        return;
    }
    transfer->slots = slots;
    transfer->socket = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (transfer->socket < 0) {
        send_response(fd, "HTTP/1.1 503 Service Unavailable", "text/plain", "Could not open the preview transfer");
        return;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(response_timeout_ms);
    try {
        std::thread worker([transfer, path = std::move(path), mime = std::move(mime), timeout = response_timeout_ms] {
            response_timeout_ms = timeout;
            try {
                stream_regular_file(transfer->socket, path, mime, "File not found on disk");
            } catch (...) {}
            {
                std::lock_guard lock(transfer->mutex);
                transfer->finished = true;
            }
            transfer->ready.notify_one();
        });
        worker.detach();
    } catch (const std::system_error&) {
        send_response(fd, "HTTP/1.1 503 Service Unavailable", "text/plain", "Could not start the preview transfer");
        return;
    }
    using namespace std::chrono_literals;
    std::unique_lock lock(transfer->mutex);
    while (!transfer->finished && g_server_running.load() && std::chrono::steady_clock::now() < deadline) {
        transfer->ready.wait_until(lock, std::min(deadline, std::chrono::steady_clock::now() + 100ms));
    }
    if (!transfer->finished) shutdown(fd, SHUT_RDWR);
}

static void handle_client(int client_fd, uint32_t peer_ip) {
    struct ClientFdGuard {
        int fd;
        ClientFdGuard(int f) : fd(f) { try { register_client_fd(fd); } catch (...) { close(fd); throw; } }
        ~ClientFdGuard() { unregister_client_fd(fd); close(fd); }
    };
    ClientFdGuard guard(client_fd);
    if (!g_server_running.load()) return;

    int socket_timeout_secs = 5;
    { std::shared_lock lk(g_config_mtx); socket_timeout_secs = g_cfg.http_socket_timeout; }
    response_timeout_ms = std::clamp<int>(socket_timeout_secs, 2, 60) * 1000;

    std::string request;
    http_protocol::Request parsed_request;
    auto received = http_protocol::receive(client_fd, request, parsed_request, response_timeout_ms);
    if (received != http_protocol::Result::complete) {
        if (received == http_protocol::Result::closed) return;
        const char* status = received == http_protocol::Result::too_large ? "HTTP/1.1 413 Payload Too Large" :
                             received == http_protocol::Result::timeout ? "HTTP/1.1 408 Request Timeout" :
                             "HTTP/1.1 400 Bad Request";
        send_response(client_fd, status, "text/plain", "Incomplete or invalid HTTP request");
        return;
    }
    const auto host = parsed_request.headers.find("host");
    if (host == parsed_request.headers.end() || !http_protocol::controller_host_allowed(host->second)) {
        send_response(client_fd, "HTTP/1.1 400 Bad Request", "text/plain",
                      "Open piTrove using its LAN IP address or .local hostname");
        return;
    }
    auto matches_route = [&](std::string_view method, std::string_view path) {
        return parsed_request.method == method && parsed_request.path == path;
    };

    if (!request.empty()) {
        struct RequestLog {
            const http_protocol::Request& request;
            bool verified = false;
            bool written = false;
            ~RequestLog() { write(); }
            void write() noexcept {
                if (std::exchange(written, true)) return;
                try {
                    if (verified || allow_unverified_request_log())
                        g_logger.info("HTTP: Request: {} {}", std::string_view(request.method).substr(0, 16),
                                      std::string_view(request.path).substr(0, 128));
                } catch (...) {}
            }
        } request_log{parsed_request};
        const auto oauth_loopback = [&] {
            const auto hostname = host->second.substr(0, host->second.find(':'));
            // The current listener is IPv4. Require the actual local peer as well as a loopback Host.
            return peer_ip == htonl(INADDR_LOOPBACK) &&
                   (strcasecmp(hostname.c_str(), "localhost") == 0 || hostname == "127.0.0.1");
        };
        // Each source has its own bounded failed-attempt window.
        using Clock = std::chrono::steady_clock;
        struct AuthAttempts {
            Clock::time_point expires;
            unsigned failures;
        };
        static std::mutex auth_mutex;
        static std::unordered_map<uint32_t, AuthAttempts> attempts;
        constexpr unsigned max_failures = 5;
        constexpr auto lockout = std::chrono::minutes(1);
        const auto configured_key = [] {
            std::shared_lock lock(g_config_mtx);
            return g_cfg.http_api_key;
        };
        const auto valid_key = [&](std::string_view api_key) {
            const auto header = parsed_request.headers.find("authorization");
            if (header == parsed_request.headers.end()) return false;
            std::string_view supplied = header->second;
            if (supplied.size() >= 7 && strncasecmp(supplied.data(), "Bearer ", 7) == 0)
                supplied.remove_prefix(7);
            return supplied.size() == api_key.size() &&
                   sodium_memcmp(supplied.data(), api_key.data(), api_key.size()) == 0;
        };

        auto is_authorized = [&](bool* status_details = nullptr) {
            if (!http_protocol::controller_origin_allowed(parsed_request)) {
                send_response(client_fd, "HTTP/1.1 403 Forbidden", "text/plain",
                              "Open this action from your piTrove controller");
                return false;
            }
            const auto api_key = configured_key();
            const bool has_credentials = parsed_request.headers.contains("authorization");
            if (status_details && !has_credentials) {
                *status_details = api_key.empty();
                return true;
            }
            if (status_details) *status_details = true;
            // Opt-in: with no key configured the control API stays open. Reported at
            // startup rather than enforced, so an absent key is a deliberate choice.
            if (api_key.empty()) return true;

            if (!has_credentials) {
                send_response(client_fd, "HTTP/1.1 401 Unauthorized", "text/plain", "API key required");
                return false;
            }

            bool limited = false;
            {
                std::lock_guard lock(auth_mutex);
                const auto now = Clock::now();
                std::erase_if(attempts, [&](const auto& item) { return item.second.expires <= now; });
                const auto previous = attempts.find(peer_ip);
                if (previous != attempts.end() && previous->second.failures >= max_failures) {
                    limited = true;
                } else if (valid_key(api_key)) {
                    if (previous != attempts.end()) attempts.erase(previous);
                    request_log.verified = true;
                    return true;
                } else if (previous != attempts.end()) {
                    if (++previous->second.failures == max_failures) previous->second.expires = now + lockout;
                } else if (attempts.size() < 1024) {
                    attempts.emplace(peer_ip, AuthAttempts{now + lockout, 1});
                } else {
                    limited = true;
                }
            }
            send_response(client_fd, limited ? "HTTP/1.1 429 Too Many Requests" : "HTTP/1.1 401 Unauthorized",
                          "text/plain", limited ? "Too many failed attempts" : "Invalid API key");
            return false;
        };

        // Very simple router
        if (matches_route("GET", "/") || matches_route("GET", "/dashboard")) {
            send_response(client_fd, "HTTP/1.1 200 OK", "text/html", get_dashboard_html(VERSION));
        } 
        else if (matches_route("GET", "/chores")) {
            send_response(client_fd, "HTTP/1.1 200 OK", "text/html; charset=utf-8", get_chores_page(VERSION));
        }
        else if (matches_route("GET", "/config")) {
            send_response(client_fd, "HTTP/1.1 200 OK", "text/html; charset=utf-8", get_config_page(VERSION));
        }
        else if (parsed_request.path == "/api/config") {
            if (!is_authorized()) return;
            config_editor::Result result;
            if (parsed_request.method == "GET") {
                std::shared_lock lock(g_config_mtx);
                result = config_editor::handle(g_cfg, parsed_request.method, request, "");
            } else {
                std::unique_lock lock(g_config_mtx);
                const auto path = g_cfg.loaded_path.empty() ? "/app/config/config.toml" : g_cfg.loaded_path;
                result = config_editor::handle(g_cfg, parsed_request.method, request, path);
            }
            // Each subsystem reads config under its own lock; never hold the editor lock here.
            if (result.status == 200 && !result.changed.empty()) {
                const auto touched = [&](std::string_view prefix) {
                    return std::any_of(result.changed.begin(), result.changed.end(),
                                       [&](const std::string& id) { return id.starts_with(prefix); });
                };
                const auto touched_exact = [&](std::string_view exact) {
                    return std::find(result.changed.begin(), result.changed.end(), exact) != result.changed.end();
                };
                const bool master_changed = touched_exact("infopanels.enabled");
                const bool news_lifecycle = master_changed || touched_exact("news.enabled");
                const bool news_data = touched_exact("news.local_query") || touched_exact("news.blacklist") || touched_exact("mqtt.timezone");
                const bool cal_lifecycle = master_changed || touched_exact("gcalendar.enabled");
                const bool cal_data = touched_exact("gcalendar.ical_url") || touched_exact("gcalendar.calendar_name") ||
                                      touched_exact("gcalendar.max_events") || touched_exact("mqtt.timezone");
                const bool stocks_lifecycle = master_changed || touched_exact("stockstreamer.enabled");
                const bool stocks_data = touched_exact("stockstreamer.preset") || touched_exact("stockstreamer.symbols") ||
                                         touched_exact("stockstreamer.crypto");
                const bool update_photos = touched("google_photos.");
                bool sync_news = false, sync_calendar = false, sync_stocks = false;
                if (news_lifecycle || news_data || cal_lifecycle || cal_data ||
                    stocks_lifecycle || stocks_data || update_photos || touched_exact("log.level")) {
                    // Update lifecycle against the latest saved config under the lifecycle lock,
                    // then run network refreshes asynchronously so POST /api/config stays responsive.
                    std::lock_guard lifecycle(g_infopanels_lifecycle_mtx);
                    bool news, calendar, stocks, photos;
                    std::string level;
                    {
                        std::shared_lock lock(g_config_mtx);
                        news = g_cfg.infopanels_enabled && g_cfg.news_enabled;
                        calendar = g_cfg.infopanels_enabled && g_cfg.gcalendar_enabled;
                        stocks = g_cfg.infopanels_enabled && g_cfg.stockstreamer_enabled;
                        photos = g_cfg.google_photos_enabled;
                        level = g_cfg.log_level;
                    }
                    const auto reconcile = [](auto& integration, bool enabled, bool data_changed, bool& need_sync) {
                        if (!enabled) integration.stop();
                        else if (!integration.is_running()) integration.start();
                        else if (data_changed) need_sync = true;
                    };
                    if (news_lifecycle || news_data) reconcile(g_news_ticker, news, news_data, sync_news);
                    if (cal_lifecycle || cal_data) reconcile(g_calendar, calendar, cal_data, sync_calendar);
                    if (stocks_lifecycle || stocks_data) reconcile(g_stock_streamer, stocks, stocks_data, sync_stocks);
                    if (update_photos) {
                        g_google_photos.stop();
                        if (photos) g_google_photos.start();
                    }
                    if (touched_exact("log.level")) {
                        g_logger.level.store(level == "debug" || level == "trace" ? LogLevel::DEBUG :
                            level == "warn" || level == "warning" ? LogLevel::WARN :
                            level == "error" ? LogLevel::ERROR : LogLevel::INFO);
                    }
                }
                if (sync_news) spawn_tracked_thread([]() { if (g_news_ticker.is_running()) g_news_ticker.sync(); });
                if (sync_calendar) spawn_tracked_thread([]() { if (g_calendar.is_running()) g_calendar.sync(); });
                if (sync_stocks) spawn_tracked_thread([]() { if (g_stock_streamer.is_running()) g_stock_streamer.sync(); });
            }
            send_response(client_fd, "HTTP/1.1 " + std::to_string(result.status) + (result.status==200?" OK":" Error"), "application/json; charset=utf-8", result.body);
        }
        else if (parsed_request.path == "/api/chores" || parsed_request.path.starts_with("/api/chores/")) {
            if (!is_authorized()) return;
            std::string timezone;
            { std::shared_lock lock(g_config_mtx); timezone = g_cfg.timezone; }
            std::string today = format_epoch_tz(time(nullptr), timezone, "%Y-%m-%d");
            if (!chores::valid_date(today)) today = format_epoch_tz(time(nullptr), "UTC", "%Y-%m-%d");
            const auto response = chores::handle_http(chores::g_store, parsed_request.method,
                                                     parsed_request.path, request, today, timezone);
            if (response.status == 404) request_log.verified = false;
            send_response(client_fd, "HTTP/1.1 " + std::to_string(response.status) +
                          (response.status == 200 ? " OK" : " Error"), "application/json; charset=utf-8", response.body);
        }
        else if (matches_route("GET", "/google_photos_setup")) {
            send_response(client_fd, "HTTP/1.1 200 OK", "text/html; charset=utf-8", get_setup_html());
        }
        else if (matches_route("POST", "/google_photos_setup")) {
            if (!oauth_loopback() || parsed_request.target != parsed_request.path) {
                send_response(client_fd, "HTTP/1.1 400 Bad Request", "text/plain",
                              "Use the localhost controller to link Google Photos.");
                return;
            }
            if (!is_authorized()) return;
            const auto client_id = get_query_param(request, "client_id");
            const auto client_secret = get_query_param(request, "client_secret");
            if (client_id.empty() || client_id.size() > 512 || client_secret.empty() || client_secret.size() > 512) {
                send_response(client_fd, "HTTP/1.1 400 Bad Request", "text/plain", "Enter both OAuth credentials.");
                return;
            }
            const std::string redirect_uri = "http://" + host->second + "/google_photos_callback";
            std::string state;
            {
                std::lock_guard lock(g_oauth_flow_mtx);
                state = g_oauth_state.begin(client_id, client_secret, redirect_uri,
                                            OAuthState::Clock::now(), g_google_photos.generation());
                if (!state.empty()) g_oauth_authority = host->second;
            }
            if (state.empty()) {
                send_response(client_fd, "HTTP/1.1 500 Internal Server Error", "text/plain", "Failed to initialize authorization");
                return;
            }
            const auto url = "https://accounts.google.com/o/oauth2/v2/auth?client_id=" + http_protocol::url_encode(client_id) +
                "&redirect_uri=" + http_protocol::url_encode(redirect_uri) +
                "&response_type=code&scope=https%3A%2F%2Fwww.googleapis.com%2Fauth%2Fphotospicker.mediaitems.readonly&access_type=offline&prompt=consent&state=" + state;
            send_response(client_fd, "HTTP/1.1 200 OK", "application/json", "{\"authorization_url\":\"" + escape_json(url) + "\"}");
        }
        else if (matches_route("GET", "/api/google_photos/picker") || matches_route("POST", "/api/google_photos/picker")) {
            if (!is_authorized()) return;
            const auto response = parsed_request.method == "POST" ? g_google_photos.create_picker() : g_google_photos.picker_status();
            send_response(client_fd, "HTTP/1.1 200 OK", "application/json", response);
        }
        else if (matches_route("GET", "/google_photos_callback") || matches_route("GET", "/oauth2callback")) {
            std::optional<OAuthState::Flow> flow;
            if (oauth_loopback()) {
                std::lock_guard lock(g_oauth_flow_mtx);
                if (strcasecmp(host->second.c_str(), g_oauth_authority.c_str()) == 0)
                    flow = g_oauth_state.consume(get_query_param(request, "state"));
                if (flow) g_oauth_authority.clear();
            }
            if (!flow) {
                send_response(client_fd, "HTTP/1.1 400 Bad Request", "text/plain", "Invalid or expired authorization state; restart setup");
                return;
            }
            std::string code = get_query_param(request, "code");
            std::string error = get_query_param(request, "error");
            
            if (!error.empty()) {
                send_response(client_fd, "HTTP/1.1 200 OK", "text/html", get_error_html("Access denied or authentication cancelled: " + error));
            } else if (code.empty()) {
                send_response(client_fd, "HTTP/1.1 200 OK", "text/html", get_error_html("OAuth code parameter is missing."));
            } else {
                // Keep credentials out of shell arguments; encode every form value.
                std::string body = "client_id=" + http_protocol::url_encode(flow->client_id) +
                    "&client_secret=" + http_protocol::url_encode(flow->client_secret) +
                    "&code=" + http_protocol::url_encode(code) +
                    "&redirect_uri=" + http_protocol::url_encode(flow->redirect_uri) +
                    "&grant_type=authorization_code";
                std::string json;
                const bool exchanged = http_transfer::post_form("https://oauth2.googleapis.com/token", body, json, &g_server_running);
                std::string refresh_token = exchanged ? parse_json_value(json, "refresh_token") : "";
                
                if (refresh_token.empty()) {
                    // Try to parse error details
                    std::string err_desc = parse_json_value(json, "error_description");
                    if (err_desc.empty()) err_desc = parse_json_value(json, "error");
                    if (err_desc.empty()) err_desc = "Could not obtain refresh token. Note that Google only sends the refresh_token on the FIRST authorization. If you are re-authorizing, go to your Google Account and remove piTrove's permissions first, then retry.";
                    
                    send_response(client_fd, "HTTP/1.1 200 OK", "text/html", get_error_html(err_desc));
                } else {
                    const auto result = g_google_photos.link_account(flow->generation, flow->client_id,
                                                                    flow->client_secret, refresh_token);
                    if (result == GooglePhotosManager::LinkResult::stale) {
                        send_response(client_fd, "HTTP/1.1 409 Conflict", "text/html",
                                      get_error_html("Google Photos settings changed. Start setup again."));
                        return;
                    }
                    if (result == GooglePhotosManager::LinkResult::save_failed) {
                        send_response(client_fd, "HTTP/1.1 500 Internal Server Error", "text/plain", "Failed to save configuration");
                        return;
                    }
                    for (int code = 301; code <= 318; ++code) clear_error(code);

                    send_response(client_fd, "HTTP/1.1 200 OK", "text/html", get_success_html());
                }
            }
        } 
        else if (matches_route("GET", "/api/settings/update") || matches_route("POST", "/api/settings/update")) {
            if (!is_authorized()) return;
            bool changed = false;
            bool validation_failed = false;
            std::string err_msg = "";
            // NewsTicker::fetch_sync() takes a shared_lock on g_config_mtx. Calling it
            // from inside the exclusive lock below self-deadlocks the whole process
            // (std::shared_mutex is not recursive), stalling every subsystem that
            // needs a shared lock. Defer it until the lock has been released.
            bool refetch_news = false;
            bool refetch_calendar = false;
            bool reconfigure_panels = false;
            
            {
                std::lock_guard lock(g_config_mtx);
                Config previous = g_cfg;

                for (const auto* key : {"left_panel_enabled", "left_panel_show_completed", "left_panel_clock_enabled"}) {
                    if (has_query_param(request, key)) {
                        const auto value = get_query_param(request, key);
                        if (value != "0" && value != "1" && value != "true" && value != "false") {
                            validation_failed = true; err_msg = "Choose a valid left panel setting";
                        }
                    }
                }
                if (has_query_param(request, "left_panel_max_chores")) {
                    const int value = safe_stoi(get_query_param(request, "left_panel_max_chores"), -1);
                    if (value < 1 || value > 20) { validation_failed = true; err_msg = "Visible chores must be between 1 and 20"; }
                }
                // 1. Validation Checks
                if (has_query_param(request, "transition_delay")) {
                    double val = safe_stod(get_query_param(request, "transition_delay"), -999.0);
                    if (!std::isfinite(val) || val < 1.0) {
                        validation_failed = true;
                        err_msg = "transition_delay must be >= 1.0";
                    }
                }
                if (!validation_failed && has_query_param(request, "transition_duration")) {
                    double val = safe_stod(get_query_param(request, "transition_duration"), -999.0);
                    if (!std::isfinite(val) || val < 0.1 || val > 10.0) {
                        validation_failed = true;
                        err_msg = "transition_duration must be between 0.1 and 10.0";
                    }
                }
                if (!validation_failed && has_query_param(request, "ken_burns_speed")) {
                    double val = safe_stod(get_query_param(request, "ken_burns_speed"), -999.0);
                    if (!std::isfinite(val) || val < 0.001 || val > 5.0) {
                        validation_failed = true;
                        err_msg = "ken_burns_speed must be between 0.001 and 5.0";
                    }
                }
                if (!validation_failed && has_query_param(request, "video_volume")) {
                    int val = safe_stoi(get_query_param(request, "video_volume"), -999);
                    if (val < 0 || val > 150) {
                        validation_failed = true;
                        err_msg = "video_volume must be between 0 and 150";
                    }
                }
                if (!validation_failed && has_query_param(request, "mqtt_port")) {
                    int val = safe_stoi(get_query_param(request, "mqtt_port"), -999);
                    if (val < 1 || val > 65535) {
                        validation_failed = true;
                        err_msg = "mqtt_port must be between 1 and 65535";
                    }
                }
                if (!validation_failed && has_query_param(request, "google_photos_sync_interval")) {
                    int val = safe_stoi(get_query_param(request, "google_photos_sync_interval"), -999);
                    if (val < 1) {
                        validation_failed = true;
                        err_msg = "google_photos_sync_interval must be >= 1";
                    }
                }
                if (!validation_failed && has_query_param(request, "gcalendar_ical_url")) {
                    validation_failed = true;
                    err_msg = "Use POST /api/config to update secret URLs";
                }
                if (!validation_failed && has_query_param(request, "timezone")) {
                    const std::string tz_val = get_query_param(request, "timezone");
                    if (!config_editor::is_valid_timezone(tz_val)) {
                        validation_failed = true;
                        err_msg = "Choose an installed display timezone, such as America/Los_Angeles";
                    }
                }
                if (!validation_failed && has_query_param(request, "log_level")) {
                    const std::string lvl = get_query_param(request, "log_level");
                    if (lvl != "debug" && lvl != "trace" && lvl != "info" &&
                        lvl != "warn" && lvl != "warning" && lvl != "error") {
                        validation_failed = true;
                        err_msg = "Invalid log_level";
                    }
                }
                auto valid_text_param = [](const std::string& v, size_t max_len) {
                    return v.size() <= max_len &&
                           std::none_of(v.begin(), v.end(), [](unsigned char ch) { return ch < 32 || ch == 127; });
                };
                for (const auto* key : {"transition_effect", "news_source", "news_local_query",
                                        "gcalendar_name", "mqtt_broker", "mqtt_topic_prefix",
                                        "google_photos_album_id", "timezone"}) {
                    if (!validation_failed && has_query_param(request, key)) {
                        if (!valid_text_param(get_query_param(request, key), 512)) {
                            validation_failed = true;
                            err_msg = std::string("Invalid characters or length for ") + key;
                        }
                    }
                }
                if (!validation_failed && has_query_param(request, "transition_effect")) {
                    const std::string eff = get_query_param(request, "transition_effect");
                    if (eff != "crossfade" && eff != "wipe" && eff != "pixelate" && eff != "dissolve" && eff != "ken_burns") {
                        validation_failed = true;
                        err_msg = "Invalid transition_effect";
                    }
                }
                if (!validation_failed && has_query_param(request, "news_source")) {
                    const std::string src = get_query_param(request, "news_source");
                    if (src != "global" && src != "local") {
                        validation_failed = true;
                        err_msg = "Invalid news_source";
                    }
                }
                if (!validation_failed && has_query_param(request, "mqtt_topic_prefix")) {
                    const std::string pfx = get_query_param(request, "mqtt_topic_prefix");
                    if (pfx.find_first_of("+#") != std::string::npos) {
                        validation_failed = true;
                        err_msg = "mqtt_topic_prefix must not contain '+' or '#'";
                    }
                }
                if (!validation_failed && has_query_param(request, "news_refresh_minutes")) {
                    int v = safe_stoi(get_query_param(request, "news_refresh_minutes"), -1);
                    if (v < 5 || v > 120) { validation_failed = true; err_msg = "news_refresh_minutes must be between 5 and 120"; }
                }
                if (!validation_failed && has_query_param(request, "news_scroll_speed")) {
                    int v = safe_stoi(get_query_param(request, "news_scroll_speed"), -1);
                    if (v < 10 || v > 150) { validation_failed = true; err_msg = "news_scroll_speed must be between 10 and 150"; }
                }
                if (!validation_failed && has_query_param(request, "news_font_size")) {
                    int v = safe_stoi(get_query_param(request, "news_font_size"), -1);
                    if (v < 9 || v > 16) { validation_failed = true; err_msg = "news_font_size must be between 9 and 16"; }
                }
                if (!validation_failed && has_query_param(request, "gcalendar_refresh_minutes")) {
                    int v = safe_stoi(get_query_param(request, "gcalendar_refresh_minutes"), -1);
                    if (v < 5 || v > 120) { validation_failed = true; err_msg = "gcalendar_refresh_minutes must be between 5 and 120"; }
                }
                if (!validation_failed && has_query_param(request, "gcalendar_max_events")) {
                    int v = safe_stoi(get_query_param(request, "gcalendar_max_events"), -1);
                    if (v < 1 || v > 16) { validation_failed = true; err_msg = "gcalendar_max_events must be between 1 and 16"; }
                }
                if (!validation_failed && has_query_param(request, "matting_size")) {
                    int v = safe_stoi(get_query_param(request, "matting_size"), -1);
                    if (v < 0 || v > 500) { validation_failed = true; err_msg = "matting_size must be between 0 and 500"; }
                }
                if (!validation_failed && has_query_param(request, "geotag_offset_x")) {
                    int v = safe_stoi(get_query_param(request, "geotag_offset_x"), 999999);
                    if (v < -10000 || v > 10000) { validation_failed = true; err_msg = "geotag_offset_x must be between -10000 and 10000"; }
                }
                if (!validation_failed && has_query_param(request, "geotag_offset_y")) {
                    int v = safe_stoi(get_query_param(request, "geotag_offset_y"), 999999);
                    if (v < -10000 || v > 10000) { validation_failed = true; err_msg = "geotag_offset_y must be between -10000 and 10000"; }
                }
                if (!validation_failed && has_query_param(request, "news_blacklist")) {
                    if (!valid_text_param(get_query_param(request, "news_blacklist"), 4096)) {
                        validation_failed = true;
                        err_msg = "Invalid characters or length for news_blacklist";
                    }
                }
                
                // 2. Apply updates if validation succeeded
                if (!validation_failed) {
                    if (has_query_param(request, "transition_delay")) {
                        double val = safe_stod(get_query_param(request, "transition_delay"), g_cfg.transition_delay);
                        if (g_cfg.transition_delay != val) { g_cfg.transition_delay = val; changed = true; }
                    }
                    if (has_query_param(request, "transition_duration")) {
                        double val = safe_stod(get_query_param(request, "transition_duration"), g_cfg.transition_duration);
                        if (g_cfg.transition_duration != val) { g_cfg.transition_duration = val; changed = true; }
                    }
                    if (has_query_param(request, "transition_effect")) {
                        std::string val = get_query_param(request, "transition_effect");
                        if (!val.empty() && g_cfg.transition_effect != val) { g_cfg.transition_effect = val; changed = true; }
                    }
                    if (has_query_param(request, "ken_burns")) {
                        std::string val = get_query_param(request, "ken_burns");
                        bool desired = (val == "true" || val == "1");
                        if (g_cfg.ken_burns != desired) { g_cfg.ken_burns = desired; changed = true; }
                    }
                    if (has_query_param(request, "ken_burns_speed")) {
                        double val = safe_stod(get_query_param(request, "ken_burns_speed"), g_cfg.ken_burns_speed);
                        if (g_cfg.ken_burns_speed != val) { g_cfg.ken_burns_speed = val; changed = true; }
                    }
                    if (has_query_param(request, "shuffle")) {
                        std::string val = get_query_param(request, "shuffle");
                        bool desired = (val == "true" || val == "1");
                        if (g_cfg.shuffle != desired) { g_cfg.shuffle = desired; changed = true; }
                    }
                    if (has_query_param(request, "play_just_photos")) {
                        std::string val = get_query_param(request, "play_just_photos");
                        bool desired = (val == "true" || val == "1");
                        if (g_cfg.play_just_photos != desired) { g_cfg.play_just_photos = desired; changed = true; }
                    }
                    if (has_query_param(request, "play_just_videos")) {
                        std::string val = get_query_param(request, "play_just_videos");
                        bool desired = (val == "true" || val == "1");
                        if (g_cfg.play_just_videos != desired) { g_cfg.play_just_videos = desired; changed = true; }
                    }
                    if (has_query_param(request, "twin_portrait_enabled")) {
                        std::string val = get_query_param(request, "twin_portrait_enabled");
                        bool desired = (val == "true" || val == "1");
                        if (g_cfg.twin_portrait_enabled != desired) { g_cfg.twin_portrait_enabled = desired; changed = true; }
                    }
                    if (has_query_param(request, "video_volume")) {
                        int val = safe_stoi(get_query_param(request, "video_volume"), g_cfg.video_volume);
                        if (g_cfg.video_volume != val) { g_cfg.video_volume = val; changed = true; }
                    }
                    if (has_query_param(request, "timer_enabled")) {
                        std::string val = get_query_param(request, "timer_enabled");
                        bool desired = (val == "true" || val == "1");
                        if (g_cfg.timer_enabled != desired) { g_cfg.timer_enabled = desired; changed = true; }
                    }
                    if (has_query_param(request, "filename_enabled")) {
                        std::string val = get_query_param(request, "filename_enabled");
                        bool desired = (val == "true" || val == "1");
                        if (g_cfg.filename_enabled != desired) { g_cfg.filename_enabled = desired; changed = true; }
                    }
                    if (has_query_param(request, "count_enabled")) {
                        std::string val = get_query_param(request, "count_enabled");
                        bool desired = (val == "true" || val == "1");
                        if (g_cfg.count_enabled != desired) { g_cfg.count_enabled = desired; changed = true; }
                    }
                    if (has_query_param(request, "date_overlay_enabled")) {
                        std::string val = get_query_param(request, "date_overlay_enabled");
                        bool desired = (val == "true" || val == "1");
                        if (g_cfg.date_overlay_enabled != desired) { g_cfg.date_overlay_enabled = desired; changed = true; }
                    }
                    if (has_query_param(request, "clock_enabled")) {
                        std::string val = get_query_param(request, "clock_enabled");
                        bool desired = (val == "true" || val == "1");
                        if (g_cfg.clock_enabled != desired) { g_cfg.clock_enabled = desired; changed = true; }
                    }
                    if (has_query_param(request, "blurred_background")) {
                        std::string val = get_query_param(request, "blurred_background");
                        bool desired = (val == "true" || val == "1");
                        if (g_cfg.blurred_background != desired) { g_cfg.blurred_background = desired; changed = true; }
                    }
                    if (has_query_param(request, "color_matched_matte")) {
                        std::string val = get_query_param(request, "color_matched_matte");
                        bool desired = (val == "true" || val == "1");
                        if (g_cfg.color_matched_matte != desired) { g_cfg.color_matched_matte = desired; changed = true; }
                    }
                    if (has_query_param(request, "matting")) {
                        std::string val = get_query_param(request, "matting");
                        bool desired = (val == "true" || val == "1");
                        if (g_cfg.matting != desired) { g_cfg.matting = desired; changed = true; }
                    }
                    if (has_query_param(request, "matting_size")) {
                        int v = std::clamp(safe_stoi(get_query_param(request, "matting_size"), g_cfg.matting_size), 0, 500);
                        if (g_cfg.matting_size != v) { g_cfg.matting_size = v; changed = true; }
                    }
                    if (has_query_param(request, "geotag_enabled")) {
                        std::string val = get_query_param(request, "geotag_enabled");
                        bool desired = (val == "true" || val == "1");
                        if (g_cfg.geotag_enabled != desired) { g_cfg.geotag_enabled = desired; changed = true; }
                    }
                    if (has_query_param(request, "timezone")) {
                        std::string val = get_query_param(request, "timezone");
                        if (!val.empty() && g_cfg.timezone != val) {
                            g_cfg.timezone = val;
                            changed = refetch_news = refetch_calendar = true;
                        }
                    }
                    if (has_query_param(request, "left_panel_enabled")) {
                        const auto value = get_query_param(request, "left_panel_enabled");
                        const bool desired = value == "1" || value == "true";
                        if (g_cfg.left_panel_enabled != desired) { g_cfg.left_panel_enabled = desired; changed = true; }
                    }
                    if (has_query_param(request, "left_panel_show_completed")) {
                        const auto value = get_query_param(request, "left_panel_show_completed");
                        const bool desired = value == "1" || value == "true";
                        if (g_cfg.left_panel_show_completed != desired) { g_cfg.left_panel_show_completed = desired; changed = true; }
                    }
                    if (has_query_param(request, "left_panel_clock_enabled")) {
                        const auto value = get_query_param(request, "left_panel_clock_enabled");
                        const bool desired = value == "1" || value == "true";
                        if (g_cfg.left_panel_clock_enabled != desired) { g_cfg.left_panel_clock_enabled = desired; changed = true; }
                    }
                    if (has_query_param(request, "left_panel_max_chores")) {
                        const int desired = safe_stoi(get_query_param(request, "left_panel_max_chores"), 10);
                        if (g_cfg.left_panel_max_chores != desired) { g_cfg.left_panel_max_chores = desired; changed = true; }
                    }
                    if (has_query_param(request, "infopanels_enabled")) {
                        std::string val = get_query_param(request, "infopanels_enabled");
                        bool desired = (val == "true" || val == "1");
                        if (g_cfg.infopanels_enabled != desired) {
                            g_cfg.infopanels_enabled = desired;
                            changed = true;
                            reconfigure_panels = true;
                        }
                    }
                    if (has_query_param(request, "news_enabled")) {
                        std::string val = get_query_param(request, "news_enabled");
                        bool desired = (val == "true" || val == "1");
                        if (g_cfg.news_enabled != desired) {
                            g_cfg.news_enabled = desired;
                            changed = true;
                            reconfigure_panels = true;
                        }
                    }
                    if (has_query_param(request, "news_source")) {
                        std::string val = get_query_param(request, "news_source");
                        if (!val.empty() && g_cfg.news_source != val) { g_cfg.news_source = val; changed = true; }
                    }
                    if (has_query_param(request, "news_local_query")) {
                        std::string val = trim(get_query_param(request, "news_local_query"));
                        if (g_cfg.news_local_query != val) {
                            g_cfg.news_local_query = val;
                            changed = true;
                            g_logger.info("HTTP: Updated news local query/zipcode to '{}'", val);
                            refetch_news = true; // deferred: sync() re-locks g_config_mtx
                        }
                    }
                    if (has_query_param(request, "news_refresh_minutes")) {
                        int v = std::clamp(safe_stoi(get_query_param(request, "news_refresh_minutes"), g_cfg.news_refresh_minutes), 5, 120);
                        if (g_cfg.news_refresh_minutes != v) { g_cfg.news_refresh_minutes = v; changed = true; }
                    }
                    if (has_query_param(request, "news_scroll_speed")) {
                        int v = std::clamp(safe_stoi(get_query_param(request, "news_scroll_speed"), g_cfg.news_scroll_speed), 10, 150);
                        if (g_cfg.news_scroll_speed != v) { g_cfg.news_scroll_speed = v; changed = true; }
                    }
                    if (has_query_param(request, "news_font_size")) {
                        int v = std::clamp(safe_stoi(get_query_param(request, "news_font_size"), g_cfg.news_font_size), 9, 16);
                        if (g_cfg.news_font_size != v) { g_cfg.news_font_size = v; changed = true; }
                    }
                    if (has_query_param(request, "news_blacklist")) {
                        std::string val = get_query_param(request, "news_blacklist");
                        std::vector<std::string> bl;
                        std::stringstream ss(val);
                        std::string dom;
                        while (std::getline(ss, dom, ',')) {
                            dom = trim(dom);
                            if (!dom.empty()) bl.push_back(dom);
                        }
                        if (g_cfg.news_blacklist != bl) {
                            g_cfg.news_blacklist = std::move(bl);
                            changed = true;
                            g_logger.info("HTTP: Updated news blacklist ({} entries)", g_cfg.news_blacklist.size());
                            refetch_news = true; // deferred: sync() re-locks g_config_mtx
                        }
                    }
                    if (has_query_param(request, "gcalendar_enabled")) {
                        std::string val = get_query_param(request, "gcalendar_enabled");
                        bool desired = (val == "true" || val == "1");
                        if (g_cfg.gcalendar_enabled != desired) {
                            g_cfg.gcalendar_enabled = desired;
                            changed = true;
                            reconfigure_panels = true;
                        }
                    }

                    if (has_query_param(request, "gcalendar_refresh_minutes")) {
                        int v = std::clamp(safe_stoi(get_query_param(request, "gcalendar_refresh_minutes"), g_cfg.gcalendar_refresh_minutes), 5, 120);
                        if (g_cfg.gcalendar_refresh_minutes != v) {
                            g_cfg.gcalendar_refresh_minutes = v;
                            changed = true;
                        }
                    }
                    if (has_query_param(request, "gcalendar_max_events")) {
                        int v = std::clamp(safe_stoi(get_query_param(request, "gcalendar_max_events"), g_cfg.gcalendar_max_events), 1, 16);
                        if (g_cfg.gcalendar_max_events != v) {
                            g_cfg.gcalendar_max_events = v;
                            changed = refetch_calendar = true;
                        }
                    }
                    if (has_query_param(request, "gcalendar_name")) {
                        std::string val = get_query_param(request, "gcalendar_name");
                        if (!val.empty() && g_cfg.gcalendar_name != val) { g_cfg.gcalendar_name = val; changed = refetch_calendar = true; }
                    }
                    if (has_query_param(request, "geotag_offset_x")) {
                        int v = std::clamp(safe_stoi(get_query_param(request, "geotag_offset_x"), g_cfg.geotag_offset_x), -10000, 10000);
                        if (g_cfg.geotag_offset_x != v) { g_cfg.geotag_offset_x = v; changed = true; }
                    }
                    if (has_query_param(request, "geotag_offset_y")) {
                        int v = std::clamp(safe_stoi(get_query_param(request, "geotag_offset_y"), g_cfg.geotag_offset_y), -10000, 10000);
                        if (g_cfg.geotag_offset_y != v) { g_cfg.geotag_offset_y = v; changed = true; }
                    }
                    if (has_query_param(request, "log_level")) {
                        std::string val = get_query_param(request, "log_level");
                        if (!val.empty() && g_cfg.log_level != val) {
                            g_cfg.log_level = val;
                            g_cfg.verbose = (val == "debug" || val == "trace");
                            changed = true;
                        }
                    }
                    if (has_query_param(request, "mqtt_enabled")) {
                        std::string val = get_query_param(request, "mqtt_enabled");
                        bool desired = (val == "true" || val == "1");
                        if (g_cfg.mqtt_enabled != desired) { g_cfg.mqtt_enabled = desired; changed = true; }
                    }
                    if (has_query_param(request, "mqtt_broker")) {
                        std::string val = get_query_param(request, "mqtt_broker");
                        if (!val.empty() && g_cfg.mqtt_broker != val) { g_cfg.mqtt_broker = val; changed = true; }
                    }
                    if (has_query_param(request, "mqtt_port")) {
                        int val = safe_stoi(get_query_param(request, "mqtt_port"), g_cfg.mqtt_port);
                        if (g_cfg.mqtt_port != val) { g_cfg.mqtt_port = val; changed = true; }
                    }
                    if (has_query_param(request, "mqtt_topic_prefix")) {
                        std::string val = get_query_param(request, "mqtt_topic_prefix");
                        if (!val.empty() && g_cfg.mqtt_topic_prefix != val) { g_cfg.mqtt_topic_prefix = val; changed = true; }
                    }
                    if (has_query_param(request, "google_photos_enabled")) {
                        std::string val = get_query_param(request, "google_photos_enabled");
                        bool desired = (val == "true" || val == "1");
                        if (g_cfg.google_photos_enabled != desired) { g_cfg.google_photos_enabled = desired; changed = true; reconfigure_panels = true; }
                    }
                    if (has_query_param(request, "google_photos_album_id")) {
                        std::string val = get_query_param(request, "google_photos_album_id");
                        if (g_cfg.google_photos_album_id != val) { g_cfg.google_photos_album_id = val; changed = true; }
                    }
                    if (has_query_param(request, "google_photos_sync_interval")) {
                        int val = safe_stoi(get_query_param(request, "google_photos_sync_interval"), g_cfg.google_photos_sync_interval);
                        if (g_cfg.google_photos_sync_interval != val) { g_cfg.google_photos_sync_interval = val; changed = true; }
                    }
                    if (has_query_param(request, "touch_enabled")) {
                        std::string val = get_query_param(request, "touch_enabled");
                        bool desired = (val == "true" || val == "1");
                        if (g_cfg.touch_enabled != desired) { g_cfg.touch_enabled = desired; changed = true; }
                    }
                }
                if (!validation_failed && g_cfg.play_just_photos && g_cfg.play_just_videos) {
                    g_cfg = std::move(previous);
                    validation_failed = true;
                    err_msg = "Choose photos only or videos only, not both";
                }
                if (!validation_failed && changed) {
                    std::string save_path = g_cfg.loaded_path.empty() ? "/app/config/config.toml" : g_cfg.loaded_path;
                    if (!g_cfg.save(save_path)) {
                        g_cfg = std::move(previous);
                        send_response(client_fd, "HTTP/1.1 500 Internal Server Error", "text/plain", "Failed to save configuration");
                        return;
                    }
                    if (g_cfg.log_level != previous.log_level) {
                        const auto& lvl = g_cfg.log_level;
                        g_logger.level.store(lvl == "debug" || lvl == "trace" ? LogLevel::DEBUG :
                            lvl == "warn" || lvl == "warning" ? LogLevel::WARN :
                            lvl == "error" ? LogLevel::ERROR : LogLevel::INFO);
                    }
                }
            }
            // Lifecycle calls can join workers that read config. Serialize callers and
            // snapshot the latest desired state after releasing the config mutex.
            bool started_news = false, started_calendar = false;
            if (!validation_failed && reconfigure_panels) {
                std::lock_guard lifecycle(g_infopanels_lifecycle_mtx);
                bool news, calendar, stocks, photos;
                {
                    std::shared_lock lock(g_config_mtx);
                    news = g_cfg.infopanels_enabled && g_cfg.news_enabled;
                    calendar = g_cfg.infopanels_enabled && g_cfg.gcalendar_enabled;
                    stocks = g_cfg.infopanels_enabled && g_cfg.stockstreamer_enabled;
                    photos = g_cfg.google_photos_enabled;
                }
                if (news != g_news_ticker.is_running()) { if (news) { g_news_ticker.start(); started_news = true; } else g_news_ticker.stop(); }
                if (calendar != g_calendar.is_running()) { if (calendar) { g_calendar.start(); started_calendar = true; } else g_calendar.stop(); }
                if (stocks != g_stock_streamer.is_running()) { if (stocks) g_stock_streamer.start(); else g_stock_streamer.stop(); }
                if (photos != g_google_photos.is_running()) { if (photos) g_google_photos.start(); else g_google_photos.stop(); }
            }
            // g_config_mtx is released above; dispatch refreshes asynchronously if active.
            if (!validation_failed && refetch_news && !started_news && g_news_ticker.is_running()) {
                spawn_tracked_thread([]() { if (g_news_ticker.is_running()) g_news_ticker.sync(); });
            }
            if (!validation_failed && refetch_calendar && !started_calendar && g_calendar.is_running()) {
                spawn_tracked_thread([]() { if (g_calendar.is_running()) g_calendar.sync(); });
            }

            if (validation_failed) {
                trigger_error(807); // E807: HTTP_SETTINGS_CLAMP_VIOLATION
                g_logger.error("HTTP settings clamp violation: {}", err_msg);
                std::string json_err = std::format("{{\n  \"status\": \"error\",\n  \"message\": \"HTTP settings clamp violation: {}\"\n}}", escape_json(err_msg));
                send_response(client_fd, "HTTP/1.1 400 Bad Request", "application/json", json_err);
            } else {
                if (is_error_active(807)) {
                    clear_error(807);
                }
                send_response(client_fd, "HTTP/1.1 200 OK", "application/json", "{\"status\":\"ok\"}");
            }
        }
        else if (matches_route("GET", "/api/settings")) {
            if (is_authorized()) {
                send_response(client_fd, "HTTP/1.1 200 OK", "application/json", get_api_settings());
            }
        }
        else if (matches_route("GET", "/api/logs")) {
            if (is_authorized()) {
            std::string log_content = "";
            std::string path = g_logger.get_log_file_path();
            bool read_success = false;
            
            if (!path.empty() && std::filesystem::exists(path)) {
                std::ifstream log_file(path);
                if (log_file.is_open()) {
                    log_file.seekg(0, std::ios::end);
                    const std::streamoff size = log_file.tellg();
                    if (size >= 0) {
                        const auto length = std::min<std::streamoff>(size, 30720);
                        log_file.seekg(size - length);
                        log_content.resize(static_cast<size_t>(length));
                        log_file.read(log_content.data(), length);
                        log_content.resize(static_cast<size_t>(log_file.gcount()));
                        if (size > length) {
                            const auto first_line = log_content.find('\n');
                            if (first_line != log_content.npos) log_content.erase(0, first_line + 1);
                        }
                        read_success = !log_file.bad();
                    }
                }
            }
            
            if (!read_success) {
                trigger_error(126); // E126: HTTP_LOG_STREAM_IO_ERROR
                log_content = "No logs available or log file not initialized yet.";
            } else {
                if (is_error_active(126)) {
                    clear_error(126);
                }
            }
            
            std::string json_oss = std::format("{{\n  \"logs\": \"{}\"\n}}", escape_json(log_content));
            send_response(client_fd, "HTTP/1.1 200 OK", "application/json", json_oss);
                    }
        }
        else if (matches_route("GET", "/api/news")) {
            if (!is_authorized()) return;
            send_response(client_fd, "HTTP/1.1 200 OK", "application/json", g_news_ticker.get_status_json());
        }
        else if (matches_route("GET", "/api/calendar/sync") || matches_route("POST", "/api/calendar/sync")) {
            if (is_authorized()) {
                if (!g_calendar.is_running()) {
                    send_response(client_fd, "HTTP/1.1 200 OK", "application/json", "{\"status\":\"disabled\",\"message\":\"Calendar is disabled\"}");
                } else if (spawn_tracked_thread([]() {
                    if (g_calendar.is_running()) g_calendar.sync();
                })) {
                    send_response(client_fd, "HTTP/1.1 200 OK", "application/json", "{\"status\":\"ok\",\"message\":\"Calendar sync triggered\"}");
                } else {
                    send_response(client_fd, "HTTP/1.1 503 Service Unavailable", "application/json", "{\"status\":\"error\",\"message\":\"Failed to start calendar sync\"}");
                }
            }
        }
        else if (matches_route("GET", "/api/calendar")) {
            if (!is_authorized()) return;
            send_response(client_fd, "HTTP/1.1 200 OK", "application/json", g_calendar.get_status_json());
        }
        else if (matches_route("GET", "/api/status")) {
            bool include_private_details = false;
            if (!is_authorized(&include_private_details)) return;
            send_response(client_fd, "HTTP/1.1 200 OK", "application/json", get_api_status(include_private_details));
        } 
        else if (matches_route("GET", "/api/next") || matches_route("POST", "/api/next")) {
            if (!is_authorized()) return;
            static std::atomic<int64_t> last_next_ms{std::numeric_limits<int64_t>::min() / 2};
            if (!try_acquire_cooldown(last_next_ms, 500)) {
                send_response(client_fd, "HTTP/1.1 429 Too Many Requests", "text/plain", "Rate limited");
                return;
            }
            g_remote_command.store(1);
            send_response(client_fd, "HTTP/1.1 200 OK", "application/json", "{\"status\":\"ok\"}");
        } 
        else if (parsed_request.method == "GET" && parsed_request.path.starts_with("/api/screenshots/")) {
            if (!is_authorized()) return;
            std::string sub = parsed_request.path.substr(std::string_view("/api/screenshots/").size());
            handle_screenshot_file(client_fd, http_protocol::decode_percent(sub));
        }
        else if (matches_route("GET", "/api/screenshots")) {
            if (!is_authorized()) return;
            handle_screenshots_list(client_fd);
        }
        else if (matches_route("GET", "/api/screenshot")) {
            // Each call blocks its worker up to 5s and forces a full framebuffer readback
            // on the render thread. The HTTP worker encodes and publishes the PNG.
            if (!is_authorized()) return;
            static std::atomic<int64_t> last_shot_ms{std::numeric_limits<int64_t>::min() / 2};
            if (!try_acquire_cooldown(last_shot_ms, 2000)) {
                send_response(client_fd, "HTTP/1.1 429 Too Many Requests", "text/plain", "Rate limited");
                return;
            }
            handle_screenshot(client_fd);
        }
        else if (matches_route("GET", "/api/preview")) {
            if (!is_authorized()) return;
            handle_preview(client_fd);
        } 
        else if (matches_route("GET", "/api/prev") || matches_route("POST", "/api/prev")) {
            if (!is_authorized()) return;
            static std::atomic<int64_t> last_prev_ms{std::numeric_limits<int64_t>::min() / 2};
            if (!try_acquire_cooldown(last_prev_ms, 500)) {
                send_response(client_fd, "HTTP/1.1 429 Too Many Requests", "text/plain", "Rate limited");
                return;
            }
            g_remote_command.store(2);
            send_response(client_fd, "HTTP/1.1 200 OK", "application/json", "{\"status\":\"ok\"}");
        } 
        else if (matches_route("GET", "/api/pause") || matches_route("POST", "/api/pause")) {
            if (!is_authorized()) return;
            static std::atomic<int64_t> last_pause_ms{std::numeric_limits<int64_t>::min() / 2};
            if (!try_acquire_cooldown(last_pause_ms, 500)) {
                send_response(client_fd, "HTTP/1.1 429 Too Many Requests", "text/plain", "Rate limited");
                return;
            }
            g_remote_command.store(3);
            send_response(client_fd, "HTTP/1.1 200 OK", "application/json", "{\"status\":\"ok\"}");
        } 
        else if (matches_route("GET", "/api/toggle_shuffle") || matches_route("POST", "/api/toggle_shuffle")) {
            if (!is_authorized()) return;
            static std::atomic<int64_t> last_shuffle_ms{std::numeric_limits<int64_t>::min() / 2};
            if (!try_acquire_cooldown(last_shuffle_ms, 500)) {
                send_response(client_fd, "HTTP/1.1 429 Too Many Requests", "text/plain", "Rate limited");
                return;
            }
            {
                std::lock_guard lock(g_config_mtx);
                const bool previous = g_cfg.shuffle;
                g_cfg.shuffle = !previous;
                const auto path = g_cfg.loaded_path.empty() ? "/app/config/config.toml" : g_cfg.loaded_path;
                if (!g_cfg.save(path)) {
                    g_cfg.shuffle = previous;
                    send_response(client_fd, "HTTP/1.1 500 Internal Server Error", "application/json", "{\"error\":\"Shuffle could not be saved\"}");
                    return;
                }
            }
            g_config_changed.store(true);
            send_response(client_fd, "HTTP/1.1 200 OK", "application/json", "{\"status\":\"ok\"}");
        } 
        else if (matches_route("GET", "/api/stocks")) {
            if (!is_authorized()) return;
            send_response(client_fd, "HTTP/1.1 200 OK", "application/json", g_stock_streamer.get_status_json());
        }
        else if (matches_route("GET", "/api/news/refresh") || matches_route("POST", "/api/news/refresh")) {
            if (!is_authorized()) return;
            if (g_news_ticker.is_running()) g_news_ticker.sync();
            send_response(client_fd, "HTTP/1.1 200 OK", "application/json", g_news_ticker.get_status_json());
        }
        else if (matches_route("GET", "/api/restart") || matches_route("POST", "/api/restart")) {
            if (!is_authorized()) return;
            static std::atomic<int64_t> last_restart_ms{std::numeric_limits<int64_t>::min() / 2};
            if (!try_acquire_cooldown(last_restart_ms, 500)) {
                send_response(client_fd, "HTTP/1.1 429 Too Many Requests", "text/plain", "Rate limited");
                return;
            }
            request_log.write();
            g_running.store(false);
            send_response(client_fd, "HTTP/1.1 200 OK", "application/json", "{\"status\":\"ok\"}");
        } 
        else if (matches_route("GET", "/api/toggle_screen") || matches_route("POST", "/api/toggle_screen")) {
            if (!is_authorized()) return;
            static std::atomic<int64_t> last_toggle_screen_ms{std::numeric_limits<int64_t>::min() / 2};
            if (!try_acquire_cooldown(last_toggle_screen_ms, 500)) {
                send_response(client_fd, "HTTP/1.1 429 Too Many Requests", "text/plain", "Rate limited");
                return;
            }
            toggle_display_power();
            std::string prefix;
            { std::shared_lock lk(g_config_mtx); prefix = g_cfg.mqtt_topic_prefix; }
            mqtt_publish(prefix + "/status/screen", g_screen_blanked.load() ? "OFF" : "ON", true);
            send_response(client_fd, "HTTP/1.1 200 OK", "application/json", "{\"status\":\"ok\"}");
        }
        else if (matches_route("GET", "/api/trigger_motion") || matches_route("POST", "/api/trigger_motion")) {
            if (!is_authorized()) return;
            static std::atomic<int64_t> last_motion_ms{std::numeric_limits<int64_t>::min() / 2};
            if (!try_acquire_cooldown(last_motion_ms, 500)) {
                send_response(client_fd, "HTTP/1.1 429 Too Many Requests", "text/plain", "Rate limited");
                return;
            }
            g_last_motion_time.store(static_cast<int64_t>(std::time(nullptr)));
            std::string prefix, sensor_topic;
            { std::shared_lock lk(g_config_mtx); prefix = g_cfg.mqtt_topic_prefix; sensor_topic = g_cfg.mqtt_motionsensor_topic; }
            if (set_display_power(true)) {
                mqtt_publish(prefix + "/status/screen", "ON", true);
            }
            if (!sensor_topic.empty()) {
                mqtt_publish(sensor_topic, "ON", false);
                std::string topic_copy = sensor_topic;
                if (!spawn_tracked_thread([topic_copy]() {
                    for (int i = 0; i < 20 && g_server_running.load(); i++) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    }
                    if (g_server_running.load()) {
                        mqtt_publish(topic_copy, "OFF", false);
                    }
                })) {
                    g_logger.warn("HTTP: Could not schedule motion-reset OFF publish");
                }
            }
            send_response(client_fd, "HTTP/1.1 200 OK", "application/json", "{\"status\":\"ok\"}");
        }
        else if (matches_route("GET", "/api/play_video") || matches_route("POST", "/api/play_video")) {
            if (!is_authorized()) return;
            static std::atomic<int64_t> last_video_ms{std::numeric_limits<int64_t>::min() / 2};
            if (!try_acquire_cooldown(last_video_ms, 500)) {
                send_response(client_fd, "HTTP/1.1 429 Too Many Requests", "text/plain", "Rate limited");
                return;
            }
            g_remote_command.store(5);
            send_response(client_fd, "HTTP/1.1 200 OK", "application/json", "{\"status\":\"forcing_next_video\"}");
        }
        else {
            send_response(client_fd, "HTTP/1.1 404 Not Found", "text/plain", "Not Found");
        }
    }
}

static void server_loop(int port) {
    struct sockaddr_in server_addr;
    int current_port = port;
    int max_attempts;
    { std::shared_lock lk(g_config_mtx); max_attempts = g_cfg.http_bind_attempts; }
    bool bound = false;

    for (int attempt = 0; attempt < max_attempts && current_port <= 65535; attempt++) {
        int socket_fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (socket_fd < 0) {
            g_logger.error("HTTP: Failed to open stream socket.");
            return;
        }

        // Set SO_REUSEADDR to avoid address in use crashes on quick restart
        int optval = 1;
        setsockopt(socket_fd, SOL_SOCKET, SO_REUSEADDR, &optval, sizeof(optval));

        std::memset(&server_addr, 0, sizeof(server_addr));
        server_addr.sin_family = AF_INET;
        server_addr.sin_addr.s_addr = INADDR_ANY;
        server_addr.sin_port = htons(current_port);

        if (bind(socket_fd, (struct sockaddr*)&server_addr, sizeof(server_addr)) >= 0) {
            {
                std::lock_guard lk(g_listen_fd_mtx);
                g_listen_fd.store(socket_fd);
            }
            bound = true;
            break;
        }

        g_logger.warn("HTTP: Port {} was in use, trying next port...", current_port);
        close(socket_fd);
        current_port++;
    }

    if (!bound) {
        trigger_error(104); // E104: PORT_BIND_CONFLICT
        return;
    }

    if (current_port != port) {
        g_logger.warn("HTTP: Port {} was in use. Dynamic fallback bound to port {} (configured http_port unchanged)", port, current_port);
    }

    int active_fd = g_listen_fd.load();
    if (active_fd < 0 || listen(active_fd, 64) < 0) {
        g_logger.error("HTTP: Listen failed on socket.");
        std::lock_guard lk(g_listen_fd_mtx);
        int fd_to_close = g_listen_fd.exchange(-1);
        if (fd_to_close >= 0) {
            close(fd_to_close);
        }
        return;
    }

    g_logger.info("HTTP: Background Web Remote server active on port {}", current_port);
    // Report the effective auth state at startup. Deliberately advisory: setting
    // [remote] api_key is opt-in and no key means the control API stays open, so this
    // makes the trade-off visible in the log instead of enforcing it.
    {
        std::string key;
        {
            std::shared_lock<std::shared_mutex> lk(g_config_mtx);
            key = g_cfg.http_api_key;
        }
        if (key.empty()) {
            g_logger.warn("HTTP: control API is UNAUTHENTICATED (no [remote] api_key set). Set one in config.toml if this host is on a shared network.");
        } else {
            g_logger.info("HTTP: control API requires a bearer API key ([remote] api_key is set).");
        }
    }

    while (g_server_running.load()) {
        int fd = g_listen_fd.load();
        if (fd < 0) break;

        pollfd listener{fd, POLLIN, 0};
        int select_rc = poll(&listener, 1, 1000);
        if (select_rc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (select_rc == 0) continue; // select timed out, loop around to check running status

        if (!g_server_running.load() || (listener.revents & (POLLHUP | POLLERR | POLLNVAL))) break;
        if (!(listener.revents & POLLIN)) continue;
        struct sockaddr_in client_addr{};
        socklen_t client_len = sizeof(client_addr);
        int current_fd = g_listen_fd.load();
        if (current_fd < 0) break;
        int client_fd = accept4(current_fd, (struct sockaddr*)&client_addr, &client_len, SOCK_CLOEXEC);
        if (client_fd < 0) {
            if (!g_server_running.load()) break;
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == ECONNABORTED || errno == EMFILE) {
                if (errno == EMFILE) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                }
                continue;
            }
            g_logger.error("HTTP server accept failed: {}", strerror(errno));
            continue;
        }

        // Set a socket read/write timeout to prevent slow/hanging clients from starving the connection pool
        struct timeval timeout;
        {
            std::shared_lock lk(g_config_mtx);
            timeout.tv_sec = std::max(2, g_cfg.http_socket_timeout);
        }
        timeout.tv_usec = 0;
        if (setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0) {
            g_logger.warn("HTTP: Failed to set SO_RCVTIMEO on client socket.");
        }
        if (setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) < 0) {
            g_logger.warn("HTTP: Failed to set SO_SNDTIMEO on client socket.");
        }

        const auto peer_ip = client_addr.sin_addr.s_addr;
        if (!reserve_connection(peer_ip)) {
            constexpr std::string_view busy =
                "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            send(client_fd, busy.data(), busy.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
            close(client_fd);
            continue;
        }
        if (!spawn_tracked_thread([client_fd, peer_ip]() {
            struct ConnectionCountGuard {
                uint32_t peer;
                ~ConnectionCountGuard() { release_connection(peer); }
            } count_guard{peer_ip};
            handle_client(client_fd, peer_ip);
        })) {
            release_connection(peer_ip);
            close(client_fd);
        }
    }

    {
        std::lock_guard lk(g_listen_fd_mtx);
        int fd_to_close = g_listen_fd.exchange(-1);
        if (fd_to_close >= 0) {
            close(fd_to_close);
        }
    }
    g_logger.info("HTTP: Background remote controller server stopped.");
}

void start_http_server(int port) {
    if (g_server_running.load()) return;
    g_server_running.store(true);
    if (!spawn_thread_safe(g_server_thread, "http_server", server_loop, port)) {
        g_server_running.store(false);
        return;
    }
}

void stop_http_server() {
    if (!g_server_running.load()) return;
    g_server_running.store(false);
    
    // shutdown socket to interrupt select/accept
    {
        std::lock_guard lk(g_listen_fd_mtx);
        int fd = g_listen_fd.load();
        if (fd >= 0) {
            shutdown(fd, SHUT_RDWR);
        }
    }

    // shutdown all active client connections to unblock reads/writes
    {
        std::lock_guard<std::mutex> lk(g_active_fds_mtx);
        for (int cfd : g_active_client_fds) {
            shutdown(cfd, SHUT_RDWR);
        }
    }
    
    if (g_server_thread.joinable()) {
        g_server_thread.join();
    }

    // A client can spawn a background request while it is finishing. Never hold
    // the registry mutex while joining it; shutdown rejects further admission.
    std::vector<TrackedThreadInfo> pending;
    {
        std::lock_guard lock(g_http_threads_mtx);
        pending.swap(g_http_client_threads);
    }
    for (auto& info : pending) if (info.thread.joinable()) info.thread.join();
}
