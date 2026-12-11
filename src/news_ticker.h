#ifndef PITROVE_NEWS_TICKER_H
#define PITROVE_NEWS_TICKER_H

#include <SDL3/SDL.h>
#include <cstdint>
#include <string>
#include <vector>
#include <shared_mutex>
#include <mutex>
#include <thread>
#include <atomic>
#include <chrono>
#include "font_render.h"

struct NewsToken {
    std::string text;
    int w{0};
    SDL_Color color{255, 255, 255, 255};
};

struct NewsHeadlineSpan {
    std::vector<NewsToken> tokens;
    int total_w{0};
};

struct NewsItem {
    std::string title;
    std::string source;
    time_t published_time{0};
    std::string formatted_time;
};

class NewsTicker {
private:
    std::vector<NewsItem> m_local_items;
    std::vector<NewsItem> m_global_items;
    mutable std::shared_mutex m_items_mtx;
    uint64_t m_items_generation = 0;
    std::jthread m_worker_thread;
    std::mutex m_lifecycle_mtx;
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_allow_io{true};
    std::mutex m_fetch_mtx;
    uint64_t m_fetch_generation = 0;
    bool m_fetching = false;
    void refresh(bool requested);
    void fetch_once(uint64_t generation);
    std::atomic<int> m_last_error{0};
    std::atomic<time_t> m_last_fetch_time{0};

    std::atomic<bool> m_reset_scroll{false};
    // The render thread owns scroll state and measured headline spans.
    float m_local_scroll_offset{0.0f};
    float m_global_scroll_offset{0.0f};
    uint64_t m_last_render_ticks{0};
    std::vector<NewsHeadlineSpan> m_cached_local_spans{};
    std::vector<NewsHeadlineSpan> m_cached_global_spans{};
    int m_cached_local_total_w{0};
    int m_cached_global_total_w{0};
    int m_cached_font_size{0};
    std::string m_cached_font_path;
    uint64_t m_cached_items_generation = 0;

    struct FeedState {
        std::string url;
        time_t modified = 0;
    };
    FeedState m_local_feed, m_global_feed;
    // Only the active refresh accesses this provider-wide rate limit.
    std::chrono::steady_clock::time_point m_news_retry_after{};
    int m_backoff_seconds = 1800;
    std::vector<std::string> m_feed_blacklist;
    std::string m_feed_timezone;
    std::string m_geocode_zip;
    std::string m_geocode_location;
    std::string m_local_location; // Protected by m_items_mtx
    std::string execute_http_get(const std::string& url, FeedState& feed, bool& unchanged,
                                 long& out_http_code, uint64_t generation);
    std::string geocode_us_zip(const std::string& zip5);
    std::vector<NewsItem> parse_rss(const std::string& xml_data, const std::string& timezone,
                                    const std::vector<std::string>& blacklist);

public:
    NewsTicker();
    ~NewsTicker();

    bool is_running() const { return m_running.load(); }
    bool start();
    void stop();

    void fetch_sync();
    void sync();
    std::vector<NewsItem> get_items() const;
    std::string get_status_json() const;
    int get_last_error() const { return m_last_error.load(); }

    void render(SDL_Renderer* renderer, FontRenderer* font_renderer, const std::string& font_path, const SDL_Rect& bounds, int screen_w);
};

inline NewsTicker g_news_ticker;

#endif // PITROVE_NEWS_TICKER_H
