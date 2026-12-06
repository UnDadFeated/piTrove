#include "config.h"
#include "config_text.h"
#include "file_ops.h"
#include "util.h"
#include "auth.h"
#include "stock_presets.h"

Config::Config() {
    unsigned int cores = std::thread::hardware_concurrency();
    if (cores == 0) cores = 4;
    preload_workers = std::clamp(static_cast<int>(cores / 2), 1, 8);
    preload_capacity = std::clamp(preload_workers * 2, 2, 16);
    cache_mmap_size = std::clamp(static_cast<long long>(get_total_ram_bytes() * 0.02), 16LL * 1024 * 1024, 256LL * 1024 * 1024);
}
#include <filesystem>
#include <fstream>
#include <sstream>
#include <iostream>
#include <algorithm>
#include <cstring>
#include <cstdio>


using config_text::strip_comments;

bool Config::load(const std::string& path) {
    this->loaded_path = path;
    std::ifstream f(path);
    if (!f.is_open()) {
        trigger_error(802); // E802: CONFIG_SECTION_MISSING
        return false;
    }

    bool credentials_in_config = false;
    bool saw_stock_symbols = false;
    std::string section;
    std::string line;
    while (std::getline(f, line)) {
        line = trim(strip_comments(line));
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        if (line[0] == '[' && line.back() == ']') {
            section = line.substr(1, line.size() - 2);
            continue;
        }
        if (auto eq = line.find('='); eq == std::string::npos) {
            trigger_error(801); // E801: TOML_PARSE_FAILURE
            continue;
        } else {

        std::string key = trim(line.substr(0, eq));
        std::string val = trim(line.substr(eq + 1));

        if (!val.empty() && (val.front() == '"' || val.front() == '\'')) {
            auto decoded = config_text::decode(val);
            if (!decoded) { trigger_error(801); continue; }
            val = std::move(*decoded);
        }

        if (key == "credentials_in_config" && section == "remote") credentials_in_config = (val == "1" || val == "true");
        else if (key == "media_dir")              this->media_dir = val;
        else if (key == "cache_dir" && (section == "paths" || section.empty())) this->cache_dir = val;
        else if (key == "log_dir")           this->log_dir = val;
        else if (key == "splash_file")       this->splash_file = val;
        else if (key == "enforce_read_only_media") this->enforce_read_only_media = (val == "1" || val == "true");
        else if (key == "decode_budget_enabled" && section == "video") this->video_decode_budget_enabled = (val == "1" || val == "true");
        else if (key == "auto_display_rotation" && section == "display") this->auto_display_rotation = (val == "1" || val == "true");
        else if (key == "max_width" && section == "video") this->video_max_width = safe_stoi(val, this->video_max_width);
        else if (key == "max_height" && section == "video") this->video_max_height = safe_stoi(val, this->video_max_height);
        else if (key == "max_bitrate" && section == "video") this->video_max_bitrate = safe_stoll(val, this->video_max_bitrate);
        else if (key == "max_duration_seconds" && section == "video") this->video_max_duration_seconds = safe_stoi(val, this->video_max_duration_seconds);
        else if (key == "fullscreen")        this->fullscreen = (val == "1" || val == "true");
        else if (key == "rotation") {
            // Deprecated/Ignored in Modesetting DRM pipeline
            int r = safe_stoi(val, this->rotation);
            if (r != 0 && r != 90 && r != 180 && r != 270) {
                r = 0;
            }
            this->rotation = r;
        }
        else if (key == "splash_overlay_y")  this->splash_overlay_y = safe_stof(val, this->splash_overlay_y);
        else if (key == "timer_enabled")     this->timer_enabled = (val == "1" || val == "true");
        else if (key == "timer_x")           this->timer_x = safe_stof(val, this->timer_x);
        else if (key == "timer_y")           this->timer_y = safe_stof(val, this->timer_y);
        else if (key == "timer_font_size")   this->timer_font_size = std::clamp(safe_stoi(val, this->timer_font_size), 6, 160);
        else if (key == "timer_color")        this->timer_color = val;
        else if (key == "filename_enabled")  this->filename_enabled = (val == "1" || val == "true");
        else if (key == "filename_x")        this->filename_x = safe_stof(val, this->filename_x);
        else if (key == "filename_y")        this->filename_y = safe_stof(val, this->filename_y);
        else if (key == "count_enabled")     this->count_enabled = (val == "1" || val == "true");
        else if (key == "count_x")           this->count_x = safe_stof(val, this->count_x);
        else if (key == "count_y")           this->count_y = safe_stof(val, this->count_y);
        else if (key == "videos_per_photos") {
            int parsed = safe_stoi(val, 3);
            this->videos_per_photos = std::clamp(parsed, 1, 100);
        }
        else if (key == "play_just_photos")  this->play_just_photos = (val == "1" || val == "true");
        else if (key == "play_just_videos")  this->play_just_videos = (val == "1" || val == "true");
        else if (key == "show_people_faces") this->show_people_faces = !(val == "0" || val == "false");
        else if (key == "keep_animals")      this->keep_animals = !(val == "0" || val == "false");
        else if (key == "on_this_day_enabled") this->on_this_day_enabled = (val == "1" || val == "true");
        else if (key == "on_this_day_range") this->on_this_day_range = std::clamp(safe_stoi(val, this->on_this_day_range), 0, 31);
        else if (key == "progress_bar_enabled") this->progress_bar_enabled = (val == "1" || val == "true");
        else if (key == "web_dashboard_enabled") this->web_dashboard_enabled = !(val == "0" || val == "false");
        else if (key == "diagnostics_hud_enabled") this->diagnostics_hud_enabled = (val == "1" || val == "true");
        else if (key == "adaptive_text_enabled") this->adaptive_text_enabled = !(val == "0" || val == "false");
        else if (key == "twin_portrait_enabled") this->twin_portrait_enabled = !(val == "0" || val == "false");
        else if (key == "closed_captions_enabled") this->closed_captions_enabled = !(val == "0" || val == "false");
        else if (key == "drm_connector")     this->drm_connector = val;
        else if (key == "drm_card")          this->drm_card = val;
        else if (key == "font_path")         this->font_path = val;
        else if (key == "video_audio_device")this->video_audio_device = val;
        else if (key == "subtitles_dir")     this->video_subtitles_dir = val;
        else if (key == "osd_offset_x")      this->osd_offset_x = safe_stoi(val, this->osd_offset_x);
        else if (key == "osd_offset_y")      this->osd_offset_y = safe_stoi(val, this->osd_offset_y);
        else if (key == "max_texture_dim")   this->max_texture_dim = std::clamp(safe_stoi(val, this->max_texture_dim), 256, 8192);
        else if (key == "http_socket_timeout") this->http_socket_timeout = std::clamp(safe_stoi(val, this->http_socket_timeout), 1, 60);
        else if (key == "http_bind_attempts")  this->http_bind_attempts = std::clamp(safe_stoi(val, this->http_bind_attempts), 1, 100);
        else if (key == "sleep_time")        this->sleep_time = val;

        else if (key == "wake_time")         this->wake_time = val;
        else if (key == "fan_speed")          this->fan_speed = std::clamp(safe_stoi(val, this->fan_speed), 0, 100);
        else if (key == "weather_enabled")   this->weather_enabled = (val == "1" || val == "true");
        else if (key == "weather_location")  this->weather_location = val;
        else if (key == "weather_lat")       this->weather_lat = safe_stof(val, this->weather_lat);
        else if (key == "weather_lon")       this->weather_lon = safe_stof(val, this->weather_lon);
        else if (key == "dashboard_pin")      this->dashboard_pin = val;
        else if (key == "pin_hash" && section == "dashboard") this->pin_hash = val;
        else if (key == "pin_changed" && section == "dashboard") this->pin_changed = (val == "1" || val == "true");
        else if (key == "http_enabled")      this->http_enabled = (val == "1" || val == "true");
        else if (key == "http_port") {
            int p = safe_stoi(val, this->http_port);
            this->http_port = (p >= 1 && p <= 65535) ? p : 9000;
        }
        else if (key == "api_key" && (section == "remote" || section.empty())) this->http_api_key = val;
        else if (key == "volume")            this->video_volume = std::clamp(safe_stoi(val, this->video_volume), 0, 150);
        else if (key == "av_sync")          this->av_sync = !(val == "0" || val == "false");
        else if (key == "probe_timeout")     this->video_probe_timeout = std::clamp(safe_stoi(val, this->video_probe_timeout), 1, 30);
        else if (key == "enabled" && section == "date_overlay") this->date_overlay_enabled = (val == "1" || val == "true");
        else if (key == "text" && section == "date_overlay")    this->date_text = val;
        else if (key == "x" && section == "date_overlay")       this->date_x = safe_stof(val, this->date_x);
        else if (key == "y" && section == "date_overlay")       this->date_y = safe_stof(val, this->date_y);
        else if (key == "font_size" && section == "date_overlay") this->date_font_size = std::clamp(safe_stoi(val, this->date_font_size), 6, 160);
        else if (key == "color" && section == "date_overlay")   this->date_color = val;
        else if ((key == "enabled" && section == "geotag") || key == "geotag_enabled") this->geotag_enabled = (val == "1" || val == "true");
        else if ((key == "x" && section == "geotag") || key == "geotag_x")             this->geotag_x = safe_stof(val, this->geotag_x);
        else if ((key == "y" && section == "geotag") || key == "geotag_y")             this->geotag_y = safe_stof(val, this->geotag_y);
        else if ((key == "offset_x" && section == "geotag") || key == "geotag_offset_x") this->geotag_offset_x = safe_stoi(val, this->geotag_offset_x);
        else if ((key == "offset_y" && section == "geotag") || key == "geotag_offset_y") this->geotag_offset_y = safe_stoi(val, this->geotag_offset_y);
        else if ((key == "font_size" && section == "geotag") || key == "geotag_font_size") this->geotag_font_size = std::clamp(safe_stoi(val, this->geotag_font_size), 6, 160);
        else if ((key == "color" && section == "geotag") || key == "geotag_color")     this->geotag_color = val;
        else if (key == "enabled" && section == "touch")        this->touch_enabled = (val == "1" || val == "true");
        else if (key == "enabled" && section == "collage")      this->collage_enabled = (val == "1" || val == "true");
        else if (key == "transition_delay")  this->transition_delay = std::max(1.0, safe_stod(val, this->transition_delay));
        else if (key == "transition_duration") {
            double d = safe_stod(val, 1.5);
            this->transition_duration = std::clamp(d, 0.1, 10.0);
        }
        else if (key == "slideshow_fps")     this->slideshow_fps = std::clamp(safe_stoi(val, this->slideshow_fps), 1, 120);
        else if (key == "transition_effect") this->transition_effect = val;
        else if (key == "ken_burns_speed")   this->ken_burns_speed = std::clamp(safe_stod(val, this->ken_burns_speed), 0.001, 5.0);
        else if (key == "ken_burns")         this->ken_burns = (val == "1" || val == "true");
        else if (key == "matting")           this->matting = (val == "1" || val == "true");
        else if (key == "matting_size")      this->matting_size = std::clamp(safe_stoi(val, this->matting_size), 0, 500);
        else if (key == "bias_lighting")     this->bias_lighting = (val == "1" || val == "true");
        else if (key == "bias_anim_speed")   this->bias_anim_speed = safe_stof(val, this->bias_anim_speed);
        else if (key == "bias_anim_style")   this->bias_anim_style = val;
        else if (key == "bias_color_mode")   this->bias_color_mode = val;
        else if (key == "cooldown_days")     this->cooldown_days = std::clamp(safe_stoi(val, this->cooldown_days), 0, 3650);
        else if (key == "reset_cooldown_on_restart") this->reset_cooldown_on_restart = (val == "1" || val == "true");
        else if ((key == "brightness_auto" || (section == "brightness" && key == "auto"))) this->brightness_auto = (val == "1" || val == "true");
        else if ((key == "brightness_auto_min" || (section == "brightness" && key == "auto_min"))) this->brightness_auto_min = std::clamp(safe_stoi(val, this->brightness_auto_min), 0, 100);
        else if ((key == "brightness_auto_max" || (section == "brightness" && key == "auto_max"))) this->brightness_auto_max = std::clamp(safe_stoi(val, this->brightness_auto_max), 0, 100);
        else if (key == "border_mode")       this->border_mode = val;
        else if (key == "border_enabled") {
            if (val == "0" || val == "false") {
                this->border_mode = "off";
            } else if (val == "1" || val == "true") {
                this->border_mode = "3d";
            }
        }
        else if (key == "border_width")      this->border_width = std::clamp(safe_stoi(val, this->border_width), 0, 250);
        else if (key == "vignette_enabled")  this->vignette_enabled = (val == "1" || val == "true");
        else if (key == "blurred_background") this->blurred_background = !(val == "0" || val == "false");
        else if (key == "color_matched_matte") this->color_matched_matte = !(val == "0" || val == "false");
        else if (key == "bg_style")          this->bg_style = val;
        else if (key == "pattern_brightness" || key == "pattern_offset") this->pattern_offset = std::clamp(safe_stoi(val, this->pattern_offset), 0, 150);
        else if (key == "pattern_style")     this->pattern_style = val;
        else if (key == "pattern_blend_count") this->pattern_blend_count = std::clamp(safe_stoi(val, this->pattern_blend_count), 1, 3);
        else if (key == "pattern_fps")         this->pattern_fps = std::clamp(safe_stoi(val, this->pattern_fps), 1, 60);
        else if (key == "display_offset_x")    this->display_offset_x = std::clamp(safe_stoi(val, this->display_offset_x), -1000, 1000);
        else if (key == "display_offset_y")    this->display_offset_y = std::clamp(safe_stoi(val, this->display_offset_y), -1000, 1000);
        else if (key == "blur_radius") {
            int v = std::clamp(safe_stoi(val, this->blur_radius), 6, 24);
            this->blur_radius = v;
        }
        else if (key == "glow_depth") {
            int v = std::clamp(safe_stoi(val, this->glow_depth), 16, 120);
            this->glow_depth = v;
        }
        else if (key == "edge_glow_shadow")  this->edge_glow_shadow = (val == "1" || val == "true");
        else if (key == "matte_opacity") {
            float v = safe_stof(val, this->matte_opacity);
            this->matte_opacity = std::clamp(v, 0.05f, 0.50f);
        }
        else if (key == "vignette_strength") {
            float v = safe_stof(val, this->vignette_strength);
            this->vignette_strength = std::clamp(v, 0.10f, 0.80f);
        }
        else if (key == "shuffle")           this->shuffle = !(val == "0" || val == "false");
        else if (key == "ken_burns_zoom")    this->ken_burns_zoom = std::clamp(safe_stof(val, this->ken_burns_zoom), 0.0f, 1.0f);
        else if (key == "bias_strength")     this->bias_strength = std::clamp(safe_stoi(val, this->bias_strength), 0, 255);
        else if (key == "clock_enabled")     this->clock_enabled = (val == "1" || val == "true");
        else if (key == "clock_x")           this->clock_x = safe_stof(val, this->clock_x);
        else if (key == "clock_y")           this->clock_y = safe_stof(val, this->clock_y);
        else if (key == "clock_font_size")   this->clock_font_size = std::clamp(safe_stoi(val, this->clock_font_size), 6, 160);
        else if (key == "clock_color")       this->clock_color = val;
        else if (key == "clock_24h")         this->clock_24h = (val == "1" || val == "true");
        else if (key == "filename_font_size") this->filename_font_size = std::clamp(safe_stoi(val, this->filename_font_size), 6, 160);
        else if (key == "count_font_size")    this->count_font_size = std::clamp(safe_stoi(val, this->count_font_size), 6, 160);
        else if (key == "recursive")         this->recursive = (val == "1" || val == "true");
        else if (key == "depth")             this->scan_depth = std::clamp(safe_stoi(val, this->scan_depth), 1, 100);
        else if (key == "max_concurrent")    this->max_concurrent = std::clamp(safe_stoi(val, this->max_concurrent), 1, 64);
        else if (key == "window_days")       this->scan_window_days = std::clamp(safe_stoi(val, this->scan_window_days), 0, 365);
        else if (key == "mmap_size")         this->cache_mmap_size = std::clamp(safe_stoll(val, this->cache_mmap_size), 0LL, 268435456LL);
        else if (key == "level" || key == "log_level") {
            if (val == "debug" || val == "trace") {
                this->log_level = "debug";
                this->verbose = true;
            } else if (val == "warn" || val == "warning") {
                this->log_level = "warn";
                this->verbose = false;
            } else if (val == "error") {
                this->log_level = "error";
                this->verbose = false;
            } else {
                this->log_level = "info";
                this->verbose = false;
            }
        }
        else if (key == "log_keep_count")    this->log_keep_count = std::clamp(safe_stoi(val, this->log_keep_count), 1, 100);
        else if (key == "preload_capacity")  this->preload_capacity = std::clamp(safe_stoi(val, this->preload_capacity), 1, 32);
        else if (key == "preload_workers")   this->preload_workers = std::clamp(safe_stoi(val, this->preload_workers), 1, 16);
        else if (key == "ignore_folders") {
            if (auto parsed = config_text::array(val)) this->ignore_folders = std::move(*parsed);
            else trigger_error(801);
        }
        else if (key == "enabled" && section == "mqtt")             this->mqtt_enabled = (val == "1" || val == "true");
        else if (key == "broker" && section == "mqtt")              this->mqtt_broker = val;
        else if (key == "port" && section == "mqtt")                this->mqtt_port = std::clamp(safe_stoi(val, this->mqtt_port), 1, 65535);
        else if (key == "user" && section == "mqtt")                this->mqtt_user = val;
        else if (key == "pass" && section == "mqtt")                this->mqtt_pass = val;
        else if (key == "tls" && section == "mqtt")                 this->mqtt_tls_enabled = (val == "1" || val == "true");
        else if (key == "ca_cert" && section == "mqtt")             this->mqtt_ca_cert = val;
        else if (key == "topic_prefix" && section == "mqtt")        this->mqtt_topic_prefix = val;
        else if (key == "motionsensor_topic" && section == "mqtt")  this->mqtt_motionsensor_topic = val;
        else if (key == "motionsensor_cooldown" && section == "mqtt") this->mqtt_motionsensor_cooldown = std::clamp(safe_stoi(val, this->mqtt_motionsensor_cooldown), 0, 86400);
        else if (key == "timezone")                                           this->timezone = val;
        else if (key == "enabled" && section == "infopanels")                 this->infopanels_enabled = (val == "1" || val == "true");
        else if (key == "left_panel_enabled" && section == "infopanels") this->left_panel_enabled = (val == "1" || val == "true");
        else if (key == "left_panel_max_chores" && section == "infopanels") this->left_panel_max_chores = std::clamp(safe_stoi(val, this->left_panel_max_chores), 1, 20);
        else if (key == "left_panel_show_completed" && section == "infopanels") this->left_panel_show_completed = (val == "1" || val == "true");
        else if (key == "left_panel_clock_enabled" && section == "infopanels") this->left_panel_clock_enabled = (val == "1" || val == "true");
        else if (key == "enabled" && section == "news")                       this->news_enabled = (val == "1" || val == "true");
        else if (key == "source" && section == "news")                        this->news_source = val;
        else if (key == "local_query" && section == "news")                   this->news_local_query = val;
        else if (key == "blacklist" && section == "news") {
            if (auto parsed = config_text::array(val)) this->news_blacklist = std::move(*parsed);
            else trigger_error(801);
        }
        else if (key == "refresh_minutes" && section == "news")               this->news_refresh_minutes = std::clamp(safe_stoi(val, this->news_refresh_minutes), 5, 120);
        else if (key == "scroll_speed" && section == "news")                  this->news_scroll_speed = std::clamp(safe_stoi(val, this->news_scroll_speed), 10, 150);
        else if (key == "font_size" && section == "news")                     this->news_font_size = std::clamp(safe_stoi(val, this->news_font_size), 9, 16);
        else if (key == "enabled" && section == "stockstreamer")              this->stockstreamer_enabled = (val == "1" || val == "true");
        else if (key == "preset" && section == "stockstreamer")               this->stockstreamer_preset = val;
        else if (key == "refresh_seconds" && section == "stockstreamer")      this->stockstreamer_refresh_seconds = std::clamp(safe_stoi(val, this->stockstreamer_refresh_seconds), 5, 86400);
        else if (key == "symbols" && section == "stockstreamer") {
            if (auto parsed = config_text::array(val)) {
                this->stockstreamer_symbols = std::move(*parsed);
                saw_stock_symbols = true;
            } else {
                trigger_error(801);
            }
        }
        else if (key == "crypto" && section == "stockstreamer")               this->stockstreamer_crypto = val;
        else if (key == "tls_verify" && section == "stockstreamer")           this->stockstreamer_tls_verify = !(val == "0" || val == "false");
        else if (key == "enabled" && section == "gcalendar")                  this->gcalendar_enabled = (val == "1" || val == "true");
        else if (key == "source_type" && section == "gcalendar")              this->gcalendar_source_type = val;
        else if (key == "ical_url" && section == "gcalendar")                 this->gcalendar_ical_url = val;
        else if (key == "calendar_name" && section == "gcalendar")            this->gcalendar_name = val;
        else if (key == "api_key" && section == "gcalendar")                 this->gcalendar_api_key = val;
        else if (key == "refresh_minutes" && section == "gcalendar")          this->gcalendar_refresh_minutes = std::clamp(safe_stoi(val, this->gcalendar_refresh_minutes), 5, 120);
        else if (key == "max_events" && section == "gcalendar")              this->gcalendar_max_events = std::clamp(safe_stoi(val, this->gcalendar_max_events), 1, 16);
        else if (key == "enabled" && section == "google_photos")             this->google_photos_enabled = (val == "1" || val == "true");
        else if (key == "client_id" && section == "google_photos")            this->google_photos_client_id = val;
        else if (key == "client_secret" && section == "google_photos")        this->google_photos_client_secret = val;
        else if (key == "refresh_token" && section == "google_photos")        this->google_photos_refresh_token = val;
        else if (key == "album_id" && section == "google_photos")             this->google_photos_album_id = val;
        else if (key == "sync_interval_mins" && section == "google_photos")   this->google_photos_sync_interval = safe_stoi(val, this->google_photos_sync_interval);
        else if (key == "cache_dir" && section == "google_photos")            this->google_photos_cache_dir = val;
        else if (key == "auto_update" && section == "updates")                this->auto_update = (val == "1" || val == "true");
        else if (key == "auto_update_branch" && section == "updates")         this->auto_update_branch = val;
        else if (key == "enabled" && section == "keepalive")                  this->keepalive_enabled = (val == "1" || val == "true");
        else if (key == "interval_secs" && section == "keepalive")            this->keepalive_interval = std::clamp(safe_stoi(val, this->keepalive_interval), 5, 86400);
        else if (key == "gateway_ip" && section == "keepalive")               this->keepalive_gateway = val;
        else if (key == "wifi_interface" && section == "keepalive")           this->keepalive_interface = val;
        else if (key == "resolution") {
            auto comma = val.find(',');
            if (comma != std::string::npos) {
                this->screen_w = std::clamp(safe_stoi(val.substr(0, comma), this->screen_w), 320, 16384);
                this->screen_h = std::clamp(safe_stoi(val.substr(comma + 1), this->screen_h), 240, 16384);
            }
        }
        else {
            if (g_logger.is_initialized())
                g_logger.warn("UNRECOGNIZED_KEY: [{}] '{}' in config.toml", section.c_str(), key.c_str());
        }
        } // else (eq != npos)
    }


    // Load secrets from separate secrets.toml file
    {
        std::filesystem::path config_dir = std::filesystem::path(path).parent_path();
        std::filesystem::path secrets_path = config_dir / "secrets.toml";

        if (!credentials_in_config && std::filesystem::exists(secrets_path)) {
            std::ifstream sf(secrets_path.string());
            std::string ssection, sline;
            while (std::getline(sf, sline)) {
                sline = trim(strip_comments(sline));
                if (sline.empty()) continue;
                if (sline[0] == '[' && sline.back() == ']') {
                    ssection = sline.substr(1, sline.size() - 2);
                    continue;
                }
                auto seq = sline.find('=');
                if (seq == std::string::npos) continue;
                std::string skey = trim(sline.substr(0, seq));
                std::string sval = trim(sline.substr(seq + 1));
                if (!sval.empty() && (sval.front() == '"' || sval.front() == '\'')) {
                    auto decoded = config_text::decode(sval);
                    if (!decoded) { trigger_error(801); continue; }
                    sval = std::move(*decoded);
                }

                if (ssection == "remote") {
                    if (skey == "api_key") this->http_api_key = sval;
                    else if (skey == "pin_hash") this->pin_hash = sval;
                    else if (skey == "pin_changed") this->pin_changed = (sval == "1" || sval == "true");
                }
                else if (ssection == "mqtt") {
                    if (skey == "password") this->mqtt_pass = sval;
                }
                else if (ssection == "google_photos") {
                    if (skey == "client_secret") this->google_photos_client_secret = sval;
                    else if (skey == "refresh_token") this->google_photos_refresh_token = sval;
                }
            }
            g_logger.info("Loaded secrets from secrets.toml");
        }
    }

    if (!saw_stock_symbols && this->stockstreamer_preset != "custom") {
        this->stockstreamer_symbols = get_stock_preset_symbols(this->stockstreamer_preset);
    }

    if (!this->pin_hash.empty()) this->dashboard_pin.clear();

    // Disable dashboard if default PIN 0000 is still active
    if (this->web_dashboard_enabled && this->dashboard_pin == "0000" && !this->pin_changed) {
        this->web_dashboard_enabled = false;
        g_logger.warn("Web dashboard disabled: default PIN 0000 must be changed via pitrove config");
    }

    return true;
}

void Config::parse_args(int argc, char** argv) {
    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];
        if (arg == "--dry-run") {
            this->dry_run = true;
        } else if (arg == "--config" && i + 1 < argc) {
            // Handled inside main startup sequence
            i++;
        }
    }
}

// Escape a value for a basic TOML string. Without this, a value containing a
// quote or backslash corrupts config.toml on write (reachable from the web
// settings endpoint, e.g. api_key and dashboard_pin).
using config_text::escape;

bool Config::save(const std::string& path) {
    // The caller protects this Config with its mutex. Build one coherent snapshot
    // before writing a unique, private temporary file and atomically replacing it.
    std::string saved_hash = this->pin_hash;
    const bool migrate_pin = !this->dashboard_pin.empty();
    if (migrate_pin && !pitrove::auth::hash_pin(this->dashboard_pin, saved_hash)) return false;
    std::ostringstream f;

    f << "# ==========================================\n";
    f << "# piTrove Configuration File (v" << VERSION << ")\n";
    f << "# ==========================================\n\n";

    f << "[paths]\n";
    f << "media_dir = \"" << escape(this->media_dir) << "\"\n";
    f << "cache_dir = \"" << escape(this->cache_dir) << "\"\n";
    f << "log_dir = \"" << escape(this->log_dir) << "\"\n";
    f << "splash_file = \"" << escape(this->splash_file) << "\"\n\n";

    f << "enforce_read_only_media = " << this->enforce_read_only_media << "\n";

    f << "[display]\n";
    f << "resolution = " << this->screen_w << "," << this->screen_h << "\n";
    f << "fullscreen = " << (this->fullscreen ? "1" : "0") << "\n";
    f << "rotation = " << this->rotation << "\n";
    f << "slideshow_fps = " << this->slideshow_fps << "\n";
    f << "splash_overlay_y = " << this->splash_overlay_y << "\n";
    f << "auto_display_rotation = " << (this->auto_display_rotation ? "1" : "0") << "\n";
    f << "border_mode = \"" << escape(this->border_mode) << "\"\n";
    f << "border_width = " << this->border_width << "\n";
    f << "vignette_enabled = " << (this->vignette_enabled ? "1" : "0") << "\n";
    f << "bg_style = \"" << escape(this->bg_style) << "\"\n";
    f << "pattern_brightness = " << this->pattern_offset << "\n";
    f << "pattern_style = \"" << escape(this->pattern_style) << "\"\n";
    f << "pattern_blend_count = " << this->pattern_blend_count << "\n";
    f << "pattern_fps = " << this->pattern_fps << "\n";
    f << "display_offset_x = " << this->display_offset_x << "\n";
    f << "display_offset_y = " << this->display_offset_y << "\n";
    f << "blurred_background = " << (this->blurred_background ? "1" : "0") << "\n";
    f << "color_matched_matte = " << (this->color_matched_matte ? "1" : "0") << "\n";
    f << "matte_opacity = " << this->matte_opacity << "\n";
    f << "vignette_strength = " << this->vignette_strength << "\n";
    f << "blur_radius = " << this->blur_radius << "\n";
    f << "glow_depth = " << this->glow_depth << "\n\n";

    f << "[slideshow]\n";
    f << "transition_delay = " << this->transition_delay << "\n";
    f << "transition_duration = " << this->transition_duration << "\n";
    f << "transition_effect = \"" << escape(this->transition_effect) << "\"\n";
    f << "ken_burns = " << (this->ken_burns ? "1" : "0") << "\n";
    f << "ken_burns_speed = " << this->ken_burns_speed << "\n";
    f << "ken_burns_zoom = " << this->ken_burns_zoom << "\n";
    f << "shuffle = " << (this->shuffle ? "1" : "0") << "\n";
    f << "bias_lighting = " << (this->bias_lighting ? "1" : "0") << "\n";
    f << "bias_anim_speed = " << this->bias_anim_speed << "\n";
    f << "bias_anim_style = \"" << escape(this->bias_anim_style) << "\"\n";
    f << "bias_color_mode = \"" << escape(this->bias_color_mode) << "\"\n";
    f << "bias_strength = " << this->bias_strength << "\n";
    f << "edge_glow_shadow = " << (this->edge_glow_shadow ? "1" : "0") << "\n";
    f << "matting = " << (this->matting ? "1" : "0") << "\n";
    f << "matting_size = " << this->matting_size << "\n";
    f << "cooldown_days = " << this->cooldown_days << "\n";
    f << "reset_cooldown_on_restart = " << (this->reset_cooldown_on_restart ? "1" : "0") << "\n";
    f << "preload_capacity = " << this->preload_capacity << "\n";
    f << "preload_workers = " << this->preload_workers << "\n";
    f << "clock_enabled = " << (this->clock_enabled ? "1" : "0") << "\n";
    f << "clock_x = " << this->clock_x << "\n";
    f << "clock_y = " << this->clock_y << "\n";
    f << "clock_font_size = " << this->clock_font_size << "\n";
    f << "clock_color = \"" << escape(this->clock_color) << "\"\n";
    f << "clock_24h = " << (this->clock_24h ? "1" : "0") << "\n\n";

    f << "[scan]\n";
    f << "recursive = " << (this->recursive ? "1" : "0") << "\n";
    f << "depth = " << this->scan_depth << "\n";
    f << "max_concurrent = " << this->max_concurrent << "\n";
    f << "window_days = " << this->scan_window_days << "\n";
    f << "ignore_folders = [";
    for (size_t j = 0; j < this->ignore_folders.size(); j++)
        f << "\"" << escape(this->ignore_folders[j]) << "\"" << (j < this->ignore_folders.size() - 1 ? ", " : "");
    f << "]\n\n";

    f << "[sqlite]\n";
    f << "mmap_size = " << this->cache_mmap_size << "\n\n";

    f << "[overlay]\n";
    f << "timer_enabled = " << (this->timer_enabled ? "1" : "0") << "\n";
    f << "timer_x = " << this->timer_x << "\n";
    f << "timer_y = " << this->timer_y << "\n";
    f << "timer_font_size = " << this->timer_font_size << "\n";
    f << "timer_color = \"" << escape(this->timer_color) << "\"\n";
    f << "filename_enabled = " << (this->filename_enabled ? "1" : "0") << "\n";
    f << "filename_x = " << this->filename_x << "\n";
    f << "filename_y = " << this->filename_y << "\n";
    f << "count_enabled = " << (this->count_enabled ? "1" : "0") << "\n";
    f << "count_x = " << this->count_x << "\n";
    f << "count_y = " << this->count_y << "\n";
    f << "videos_per_photos = " << this->videos_per_photos << "\n";
    f << "play_just_photos = " << (this->play_just_photos ? "1" : "0") << "\n";
    f << "play_just_videos = " << (this->play_just_videos ? "1" : "0") << "\n";
    f << "show_people_faces = " << (this->show_people_faces ? "1" : "0") << "\n";
    f << "keep_animals = " << (this->keep_animals ? "1" : "0") << "\n";
    f << "sleep_time = " << (this->sleep_time.empty() ? "\"\"" : "\"" + escape(this->sleep_time) + "\"") << "\n";
    f << "wake_time = " << (this->wake_time.empty() ? "\"\"" : "\"" + escape(this->wake_time) + "\"") << "\n";
    f << "fan_speed = " << this->fan_speed << "\n";
    f << "filename_font_size = " << this->filename_font_size << "\n";
    f << "count_font_size = " << this->count_font_size << "\n";
    f << "progress_bar_enabled = " << (this->progress_bar_enabled ? "1" : "0") << "\n";
    f << "font_path = \"" << escape(this->font_path.empty() ? "auto" : this->font_path) << "\"\n\n";

    f << "[video]\n";
    f << "decode_budget_enabled = " << (this->video_decode_budget_enabled ? "1" : "0") << "\n";
    f << "max_width = " << this->video_max_width << "\n";
    f << "max_height = " << this->video_max_height << "\n";
    f << "max_bitrate = " << this->video_max_bitrate << "\n";
    f << "max_duration_seconds = " << this->video_max_duration_seconds << "\n";
    f << "volume = " << this->video_volume << "\n";
    f << "av_sync = " << (this->av_sync ? "1" : "0") << "\n";
    f << "probe_timeout = " << this->video_probe_timeout << "\n";
    f << "closed_captions_enabled = " << (this->closed_captions_enabled ? "1" : "0") << "\n";
    f << "drm_connector = \"" << escape(this->drm_connector.empty() ? "auto" : this->drm_connector) << "\"\n";
    f << "drm_card = \"" << escape(this->drm_card.empty() ? "auto" : this->drm_card) << "\"\n";
    f << "video_audio_device = \"" << escape(this->video_audio_device.empty() ? "auto" : this->video_audio_device) << "\"\n";
    f << "subtitles_dir = \"" << escape(this->video_subtitles_dir) << "\"\n";
    f << "osd_offset_x = " << this->osd_offset_x << "\n";
    f << "osd_offset_y = " << this->osd_offset_y << "\n";
    f << "max_texture_dim = " << this->max_texture_dim << "\n";
    f << "http_socket_timeout = " << this->http_socket_timeout << "\n";
    f << "http_bind_attempts = " << this->http_bind_attempts << "\n\n";

    f << "[dashboard]\n";
    f << "weather_enabled = " << (this->weather_enabled ? "1" : "0") << "\n";
    f << "weather_location = \"" << escape(this->weather_location) << "\"\n";
    f << "weather_lat = " << this->weather_lat << "\n";
    f << "weather_lon = " << this->weather_lon << "\n\n";
    f << "dashboard_pin = \"\"\n";
    f << "pin_hash = \"" << escape(saved_hash) << "\"\n";
    f << "pin_changed = " << (this->pin_changed || migrate_pin ? 1 : 0) << "\n";

    f << "[remote]\n";
    f << "credentials_in_config = 1\n"; // All credentials are included in this atomic snapshot.

    f << "http_enabled = " << (this->http_enabled ? "1" : "0") << "\n";
    f << "http_port = " << this->http_port << "\n";
    f << "web_dashboard_enabled = " << (this->web_dashboard_enabled ? "1" : "0") << "\n";
    f << "api_key = \"" << escape(this->http_api_key) << "\"\n\n";

    f << "[features]\n";
    f << "on_this_day_enabled = " << (this->on_this_day_enabled ? "1" : "0") << "\n";
    f << "on_this_day_range = " << this->on_this_day_range << "\n";
    f << "diagnostics_hud_enabled = " << (this->diagnostics_hud_enabled ? "1" : "0") << "\n";
    f << "adaptive_text_enabled = " << (this->adaptive_text_enabled ? "1" : "0") << "\n";
    f << "twin_portrait_enabled = " << (this->twin_portrait_enabled ? "1" : "0") << "\n\n";

    f << "[date_overlay]\n";
    f << "enabled = " << (this->date_overlay_enabled ? "1" : "0") << "\n";
    f << "text = \"" << escape(this->date_text) << "\"\n";
    f << "x = " << this->date_x << "\n";
    f << "y = " << this->date_y << "\n";
    f << "font_size = " << this->date_font_size << "\n";
    f << "color = \"" << escape(this->date_color) << "\"\n\n";

    f << "[brightness]\n";
    f << "auto = " << (this->brightness_auto ? "1" : "0") << "\n";
    f << "auto_min = " << this->brightness_auto_min << "\n";
    f << "auto_max = " << this->brightness_auto_max << "\n\n";

    f << "[touch]\n";
    f << "enabled = " << (this->touch_enabled ? "1" : "0") << "\n\n";

    f << "[collage]\n";
    f << "enabled = " << (this->collage_enabled ? "1" : "0") << "\n\n";

    f << "[geotag]\n";
    f << "enabled = " << (this->geotag_enabled ? "1" : "0") << "\n";
    f << "x = " << this->geotag_x << "\n";
    f << "y = " << this->geotag_y << "\n";
    f << "offset_x = " << this->geotag_offset_x << "\n";
    f << "offset_y = " << this->geotag_offset_y << "\n";
    f << "font_size = " << this->geotag_font_size << "\n";
    f << "color = \"" << escape(this->geotag_color) << "\"\n\n";

    f << "[log]\n";
    f << "level = \"" << escape(this->log_level) << "\"\n";
    f << "log_keep_count = " << this->log_keep_count << "\n\n";

    f << "[mqtt]\n";
    f << "enabled = " << (this->mqtt_enabled ? "1" : "0") << "\n";
    f << "broker = \"" << escape(this->mqtt_broker) << "\"\n";
    f << "port = " << this->mqtt_port << "\n";
    f << "tls = " << (this->mqtt_tls_enabled ? 1 : 0) << "\n";
    f << "ca_cert = \"" << escape(this->mqtt_ca_cert) << "\"\n";
    f << "user = \"" << escape(this->mqtt_user) << "\"\n";
    f << "pass = \"" << escape(this->mqtt_pass) << "\"\n";
    f << "topic_prefix = \"" << escape(this->mqtt_topic_prefix) << "\"\n";
    f << "motionsensor_topic = \"" << escape(this->mqtt_motionsensor_topic) << "\"\n";
    f << "motionsensor_cooldown = " << this->mqtt_motionsensor_cooldown << "\n\n";

    f << "timezone = \"" << escape(this->timezone) << "\"\n\n";

    f << "[infopanels]\n";
    f << "enabled = " << (this->infopanels_enabled ? "1" : "0") << "\n";
    f << "left_panel_enabled = " << this->left_panel_enabled << "\n";
    f << "left_panel_max_chores = " << this->left_panel_max_chores << "\n";
    f << "left_panel_show_completed = " << this->left_panel_show_completed << "\n";
    f << "left_panel_clock_enabled = " << this->left_panel_clock_enabled << "\n\n";

    f << "[news]\n";
    f << "enabled = " << (this->news_enabled ? "1" : "0") << "\n";
    f << "source = \"" << escape(this->news_source) << "\"\n";
    f << "local_query = \"" << escape(this->news_local_query) << "\"\n";
    f << "blacklist = [";
    for (size_t j = 0; j < this->news_blacklist.size(); j++)
        f << "\"" << escape(this->news_blacklist[j]) << "\"" << (j < this->news_blacklist.size() - 1 ? ", " : "");
    f << "]\n";
    f << "refresh_minutes = " << this->news_refresh_minutes << "\n";
    f << "scroll_speed = " << this->news_scroll_speed << "\n";
    f << "font_size = " << this->news_font_size << "\n\n";

    f << "[stockstreamer]\n";
    f << "enabled = " << (this->stockstreamer_enabled ? "1" : "0") << "\n";
    f << "preset = \"" << escape(this->stockstreamer_preset) << "\"\n";
    f << "refresh_seconds = " << this->stockstreamer_refresh_seconds << "\n";
    f << "symbols = [";
    for (size_t j = 0; j < this->stockstreamer_symbols.size(); ++j)
        f << "\"" << escape(this->stockstreamer_symbols[j]) << "\"" << (j + 1 < this->stockstreamer_symbols.size() ? ", " : "");
    f << "]\n";
    f << "crypto = \"" << escape(this->stockstreamer_crypto) << "\"\n";
    f << "tls_verify = " << (this->stockstreamer_tls_verify ? "1" : "0") << "\n\n";

    f << "[gcalendar]\n";
    f << "enabled = " << (this->gcalendar_enabled ? "1" : "0") << "\n";
    f << "source_type = \"" << escape(this->gcalendar_source_type) << "\"\n";
    f << "ical_url = \"" << escape(this->gcalendar_ical_url) << "\"\n";
    f << "calendar_name = \"" << escape(this->gcalendar_name) << "\"\n";
    f << "api_key = \"" << escape(this->gcalendar_api_key) << "\"\n";
    f << "refresh_minutes = " << this->gcalendar_refresh_minutes << "\n";
    f << "max_events = " << this->gcalendar_max_events << "\n\n";

    f << "[google_photos]\n";
    f << "enabled = " << (this->google_photos_enabled ? "1" : "0") << "\n";
    f << "client_id = \"" << escape(this->google_photos_client_id) << "\"\n";
    f << "client_secret = \"" << escape(this->google_photos_client_secret) << "\"\n";
    f << "refresh_token = \"" << escape(this->google_photos_refresh_token) << "\"\n";
    f << "album_id = \"" << escape(this->google_photos_album_id) << "\"\n";
    f << "sync_interval_mins = " << this->google_photos_sync_interval << "\n";
    f << "cache_dir = \"" << escape(this->google_photos_cache_dir) << "\"\n\n";

    f << "[updates]\n";
    f << "auto_update = " << (this->auto_update ? "1" : "0") << "\n";
    f << "auto_update_branch = \"" << escape(this->auto_update_branch) << "\"\n\n";

    f << "[keepalive]\n";
    f << "enabled = " << (this->keepalive_enabled ? "1" : "0") << "\n";
    f << "interval_secs = " << this->keepalive_interval << "\n";
    f << "gateway_ip = \"" << escape(this->keepalive_gateway) << "\"\n";
    f << "wifi_interface = \"" << escape(this->keepalive_interface) << "\"\n";


    if (!f || !write_file_atomic(path, f.str())) return false;
    if (migrate_pin) {
        this->pin_hash = std::move(saved_hash);
        this->dashboard_pin.clear();
        this->pin_changed = true;
    }
    g_config_changed.store(true);
    return true;
}
