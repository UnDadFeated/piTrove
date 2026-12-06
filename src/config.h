#ifndef PITROVE_CONFIG_H
#define PITROVE_CONFIG_H

#include <cmath>
#include <string>
#include <vector>
#include <mutex>
#include <shared_mutex>

struct Config {
    Config();
    std::string media_dir{"/app/media"};
    std::string cache_dir{"/app/cache"};
    std::string log_dir{"/app/logs"};
    std::string splash_file{"src/splash.png"};
    int     screen_w{1920};
    int     screen_h{1080};
    bool    fullscreen{false};
    int     rotation{0}; // Deprecated/Ignored in Modesetting DRM pipeline
    double  transition_delay{120.0};
    double  transition_duration{1.5};
    std::string transition_effect{"crossfade"};
    double  ken_burns_speed{0.1};
    bool    ken_burns{false};
    bool    matting{true};
    int     matting_size{96};
    bool    bias_lighting{true};
    float   bias_anim_speed{0.5f};
    std::string bias_anim_style{"edge_glow"};
    std::string bias_color_mode{"auto"};
    float   splash_overlay_y{0.5f};
    int     scan_depth{10};
    int     max_concurrent{4};
    bool    recursive{true};
    int     scan_window_days{5};
    long long cache_mmap_size{67108864};
    bool    verbose{false};
    std::string log_level{"info"};
    int     slideshow_fps{30};
    int     cooldown_days{330};
    bool    reset_cooldown_on_restart{false};
    int     log_keep_count{3};
    int     preload_capacity{4};
    int     preload_workers{2};

    // ---- Timer System ----
    bool    timer_enabled{true};
    float   timer_x{0.94f}, timer_y{0.05f};
    int     timer_font_size{12};
    std::string timer_color{"yellow"};
    bool    filename_enabled{true};
    float   filename_x{0.04f}, filename_y{0.966f};
    bool    count_enabled{false};
    float   count_x{0.5f}, count_y{0.02f};
    int     videos_per_photos{10};
    int     video_volume{0};
    bool    av_sync{true};
    int     video_probe_timeout{3};
    bool    play_just_photos{false};
    bool    play_just_videos{false};
    bool    show_people_faces{true};
    bool    keep_animals{true};

    // [display] border
    bool    on_this_day_enabled{false};
    int     on_this_day_range{0};  // +/- days for on-this-day matching (0=exact)
    bool    web_dashboard_enabled{true};
    bool    diagnostics_hud_enabled{false};
    bool    adaptive_text_enabled{true};
    bool    twin_portrait_enabled{true};
    bool    progress_bar_enabled{false};  // Show transition progress bar at bottom
    bool    closed_captions_enabled{true};

    // [display] drm/video devices
    std::string drm_connector{"auto"};
    std::string drm_card{"auto"};
    std::string font_path{"auto"};
    std::string video_audio_device{"auto"};

    // Subtitles
    std::string video_subtitles_dir{"/app/subtitles"};
    int     osd_offset_x{-50};
    int     osd_offset_y{-80};
    int     max_texture_dim{1920};
    int     http_socket_timeout{2};
    int     http_bind_attempts{10};
    std::string http_api_key{""};

    // [slideshow] advanced
    std::string sleep_time{""};
    std::string wake_time{""};
    int     fan_speed{30};

    // [dashboard]
    bool    weather_enabled{false};
    std::string weather_location{"Elk Grove, CA"};
    float   weather_lat{38.4088f};
    float   weather_lon{-121.3716f};

    // [remote]
    bool    http_enabled{false};
    int     http_port{9000};

    // [date_overlay]
    bool    date_overlay_enabled{false};
    std::string date_text{"%Y-%m-%d"};
    float   date_x{0.1f}, date_y{0.08f};
    int     date_font_size{20};
    std::string date_color{"cyan"};

    // [geotag]
    bool        geotag_enabled{false};
    float       geotag_x{0.5f};
    float       geotag_y{0.966f};
    int         geotag_offset_x{0};
    int         geotag_offset_y{0};
    int         geotag_font_size{12};
    std::string geotag_color{"white"};

    // [brightness]
    bool    brightness_auto{false};
    int     brightness_auto_min{50};
    int     brightness_auto_max{100};

    // [touch]
    bool    touch_enabled{false};
    std::string dashboard_pin{""};
    bool        pin_changed{false};
    std::string pin_hash{""};

    // [collage]
    bool    collage_enabled{false};

    // [display] advanced
    bool    auto_display_rotation{false}; // Deprecated/Ignored in Modesetting DRM pipeline
    bool    enforce_read_only_media{false};

    // [display] border
    std::string border_mode{"white"};
    int     border_width{10};
    bool    vignette_enabled{true};

    // [display] blurred background + color-matched matte
     bool    blurred_background{true};
     bool    color_matched_matte{true};
      std::string bg_style{"pattern"};
       int     pattern_offset{45};
       std::string pattern_style{"random_animated"};
       int     pattern_blend_count{2};
       int     pattern_fps{10};
       int     display_offset_x{0};
       int     display_offset_y{0};
      int     blur_radius{14};
     int     glow_depth{43};
     bool    edge_glow_shadow{true};
    float    matte_opacity{0.50f};
     float   vignette_strength{0.35f};

     // Scale a base-pixel value (defined for 1080p) to current resolution
     int scale_px(int base_px_1080p) const {
         return (int)round((double)base_px_1080p * screen_w / 1920.0);
     }

    // [slideshow] extended
    bool    shuffle{true};
    float   ken_burns_zoom{0.15f};
    int     bias_strength{110};

    // [overlay] clock
    bool    clock_enabled{false};
    float   clock_x{0.5f}, clock_y{0.96f};
    int     clock_font_size{18};
    std::string clock_color{"white"};
    bool    clock_24h{true};

    // [overlay] font sizes
    int     filename_font_size{12};
    int     count_font_size{20};

    // [mqtt]
    bool        mqtt_enabled{false};
    std::string mqtt_broker{"localhost"};
    int         mqtt_port{1883};
    std::string mqtt_user{""};
    std::string mqtt_pass{""};
    std::string mqtt_topic_prefix{"piTrove"};
    std::string mqtt_motionsensor_topic{"home/motionsensor"};
    int         mqtt_motionsensor_cooldown{60};
    bool        mqtt_tls_enabled{false};
    std::string mqtt_ca_cert{""};

    // [timezone]
    std::string timezone{"UTC"};

    // [infopanels]
    bool        infopanels_enabled{false};
    bool        left_panel_enabled{false};
    int         left_panel_max_chores{10};
    bool        left_panel_show_completed{false};
    bool        left_panel_clock_enabled{true};

    // [news]
    bool        news_enabled{false};
    std::string news_source{"global"};
    std::string news_local_query{"10001"};
    std::vector<std::string> news_blacklist{"realtor.com", "legacy.com", "legacy obituary", "obituary", "echovita.com", "tributes.com", "dignitymemorial.com", "everloved.com"};
    int         news_refresh_minutes{15};
    int         news_scroll_speed{35};
    int         news_font_size{12};

    // [stockstreamer]
    bool                     stockstreamer_enabled{false};
    std::string              stockstreamer_preset{"sp500_top10"};
    int                      stockstreamer_refresh_seconds{10};
    std::vector<std::string> stockstreamer_symbols{"NVDA", "AAPL", "MSFT", "AMZN", "GOOGL", "META", "BRK-B", "TSLA", "AVGO", "JPM"};
    std::string              stockstreamer_crypto{"BTC-USD"};
    // TLS certificate + hostname verification for the stock/crypto HTTP client.
    // On by default. Set to 0 only behind a TLS-intercepting proxy (accepts MITM).
    bool                     stockstreamer_tls_verify{true};

    // [gcalendar]
    bool        gcalendar_enabled{false};
    std::string gcalendar_source_type{"ical"};
    std::string gcalendar_ical_url{""};
    std::string gcalendar_name{"Family"};
    std::string gcalendar_api_key{""};
    int         gcalendar_refresh_minutes{15};
    int         gcalendar_max_events{10};

    // [google_photos]
    bool        google_photos_enabled{false};
    std::string google_photos_client_id{""};
    std::string google_photos_client_secret{""};
    std::string google_photos_refresh_token{""};
    std::string google_photos_album_id{""};
    int         google_photos_sync_interval{60};
    std::string google_photos_cache_dir{"/app/cache/google_photos"};

    // [video] decode budgets
    bool        video_decode_budget_enabled{false};
    int         video_max_width{1920};
    int         video_max_height{1080};
    int64_t     video_max_bitrate{20LL * 1000 * 1000};
    int         video_max_duration_seconds{300};

    // [updates]
    bool        auto_update{false};
    std::string auto_update_branch{"main"};

    // [keepalive]
    bool        keepalive_enabled{true};
    int         keepalive_interval{120};
    std::string keepalive_gateway{"192.168.4.1"};
    std::string keepalive_interface{"wlan0"};

    std::vector<std::string> ignore_folders;

    // CLI Overrides
    bool    dry_run{false};

    std::string loaded_path;

    bool load(const std::string& path);
    bool save(const std::string& path);
    void parse_args(int argc, char** argv);
};

inline Config g_cfg;
inline std::shared_mutex g_config_mtx;

#endif // PITROVE_CONFIG_H
