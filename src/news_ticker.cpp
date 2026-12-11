#include "news_ticker.h"
#include "http_protocol.h"
#include "http_transfer.h"
#include "config.h"
#include "config_text.h"
#include "infopanel_render.h"
#include "util.h"
#include "error_db.h"
#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <regex>
#include <sstream>
#include <iomanip>
#include <ctime>
#include <cmath>
#include <cctype>
#include <charconv>
#include <algorithm>
#include <unordered_set>

static void append_utf8(std::string& out, uint32_t cp) {
    if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return;
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

static std::string decode_html_entities(const std::string& raw_input) {
    static const std::pair<std::string_view, std::string_view> entities[] = {
        {"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""},
        {"&#39;", "'"}, {"&apos;", "'"}, {"&nbsp;", " "}, {"&mdash;", "—"},
        {"&ndash;", "–"}, {"&hellip;", "..."}, {"&lsquo;", "‘"}, {"&rsquo;", "’"},
        {"&ldquo;", "“"}, {"&rdquo;", "”"}
    };
    const std::string trimmed_in = trim(raw_input);
    std::string_view input(trimmed_in);
    if (input.starts_with("<![CDATA[") && input.ends_with("]]>")) {
        input = input.substr(9, input.size() - 12);
    }
    std::string result;
    result.reserve(input.size());
    for (size_t offset = 0; offset < input.size();) {
        const std::string_view rest = input.substr(offset);
        if (rest.starts_with("<![CDATA[")) {
            if (const auto end = rest.find("]]>"); end != rest.npos) {
                result.append(rest.substr(9, end - 9));
                offset += end + 3;
                continue;
            }
        }
        if (rest.front() == '<') {
            if (const auto end = rest.find('>'); end != rest.npos) { offset += end + 1; continue; }
        }
        bool matched = false;
        if (rest.front() == '&') {
            if (rest.size() >= 4 && rest[1] == '#') {
                const auto semi = rest.find(';');
                if (semi != rest.npos && semi <= 10) {
                    const bool hex = (rest[2] == 'x' || rest[2] == 'X');
                    const std::string_view digits = rest.substr(hex ? 3 : 2, semi - (hex ? 3 : 2));
                    uint32_t cp = 0;
                    if (!digits.empty()) {
                        const auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), cp, hex ? 16 : 10);
                        if (parsed.ec == std::errc{} && parsed.ptr == digits.data() + digits.size() && cp >= 32 && cp <= 0x10FFFF) {
                            append_utf8(result, cp);
                            offset += semi + 1;
                            matched = true;
                        }
                    }
                }
            }
            if (!matched) {
                for (const auto& [entity, replacement] : entities) {
                    if (!rest.starts_with(entity)) continue;
                    result.append(replacement);
                    offset += entity.size();
                    matched = true;
                    break;
                }
            }
        }
        if (!matched) result.push_back(input[offset++]);
    }
    return trim(result);
}

static std::string url_encode_query(const std::string& value) {
    std::ostringstream escaped;
    escaped.fill('0');
    escaped << std::hex;
    for (char c : value) {
        if (isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.' || c == '~') {
            escaped << c;
        } else if (c == ' ') {
            escaped << '+';
        } else {
            escaped << '%' << std::setw(2) << static_cast<int>(static_cast<unsigned char>(c));
        }
    }
    return escaped.str();
}

static std::string extract_us_zip5(const std::string& raw) {
    const std::string t = trim(raw);
    if (t.size() == 5 && std::all_of(t.begin(), t.end(), [](unsigned char c) { return std::isdigit(c); })) {
        return t;
    }
    if (t.size() == 10 && t[5] == '-' &&
        std::all_of(t.begin(), t.begin() + 5, [](unsigned char c) { return std::isdigit(c); }) &&
        std::all_of(t.begin() + 6, t.end(), [](unsigned char c) { return std::isdigit(c); })) {
        return t.substr(0, 5);
    }
    return {};
}

static bool has_search_operators(const std::string& q) {
    return q.find("when:") != std::string::npos ||
           q.find("site:") != std::string::npos ||
           q.find("intitle:") != std::string::npos ||
           q.find("inurl:") != std::string::npos ||
           q.find('"') != std::string::npos ||
           q.find(" OR ") != std::string::npos ||
           q.find(" AND ") != std::string::npos;
}

static std::string to_lower_ascii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

static time_t parse_rfc822_date(const std::string& raw_date) {
    const std::string date_str = trim(raw_date);
    if (date_str.empty()) return 0;
    const char* formats[] = {
        "%a, %d %b %Y %H:%M:%S",
        "%d %b %Y %H:%M:%S",
        "%Y-%m-%dT%H:%M:%S"
    };
    for (const char* fmt : formats) {
        struct tm tm_buf {};
        const char* rest = strptime(date_str.c_str(), fmt, &tm_buf);
        if (!rest) continue;
        time_t epoch = timegm(&tm_buf);
        while (*rest == ' ' || *rest == '\t') ++rest;
        if (*rest == '+' || *rest == '-') {
            const int sign = (*rest == '+') ? 1 : -1;
            ++rest;
            int hh = 0, mm = 0;
            bool ok = false;
            if (std::isdigit(static_cast<unsigned char>(rest[0])) &&
                std::isdigit(static_cast<unsigned char>(rest[1]))) {
                hh = (rest[0] - '0') * 10 + (rest[1] - '0');
                const char* mptr = rest + 2;
                if (*mptr == ':') ++mptr;
                if (std::isdigit(static_cast<unsigned char>(mptr[0])) &&
                    std::isdigit(static_cast<unsigned char>(mptr[1]))) {
                    mm = (mptr[0] - '0') * 10 + (mptr[1] - '0');
                    ok = (hh <= 14 && mm <= 59);
                }
            }
            if (ok) epoch -= sign * (hh * 3600 + mm * 60);
        }
        return epoch;
    }
    return 0;
}

static void deduplicate_items(std::vector<NewsItem>& items) {
    std::unordered_set<std::string> seen;
    std::vector<NewsItem> out;
    out.reserve(items.size());
    for (auto& item : items) {
        std::string key = to_lower_ascii(trim(item.title));
        if (key.empty() || !seen.insert(std::move(key)).second) continue;
        out.push_back(std::move(item));
    }
    items = std::move(out);
}

NewsTicker::NewsTicker() = default;

NewsTicker::~NewsTicker() {
    stop();
}

std::string NewsTicker::geocode_us_zip(const std::string& zip5) {
    if (zip5.empty() || !m_allow_io.load()) return {};
    CURL* curl = curl_easy_init();
    if (!curl) return {};
    http_transfer::configure_public_https(curl);
    http_transfer::set_cancel_flag(curl, &m_allow_io);
    std::string body;
    http_transfer::TextBuffer response_buffer{&body, 64 * 1024};
    const std::string url = "https://api.zippopotam.us/us/" + zip5;
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, http_transfer::append_text);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response_buffer);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 3L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "piTrove/" VERSION);

    const CURLcode res = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    curl_easy_cleanup(curl);

    if (res != CURLE_OK || http_code != 200 || body.empty()) {
        g_logger.debug("NEWS: ZIP geocode lookup failed for {} (curl_res={}, http_code={})", zip5, (int)res, http_code);
        return {};
    }
    const auto doc = nlohmann::json::parse(body, nullptr, false);
    if (!doc.is_object() || !doc.contains("places") || !doc["places"].is_array() || doc["places"].empty()) {
        return {};
    }
    const auto& place = doc["places"][0];
    if (!place.is_object()) return {};
    std::string city = place.contains("place name") && place["place name"].is_string()
        ? trim(place["place name"].get<std::string>()) : "";
    std::string state = place.contains("state abbreviation") && place["state abbreviation"].is_string()
        ? trim(place["state abbreviation"].get<std::string>()) : "";
    if (state.empty() && place.contains("state") && place["state"].is_string()) {
        state = trim(place["state"].get<std::string>());
    }
    if (city.empty()) return {};
    std::string resolved = state.empty() ? city : (city + ", " + state);
    g_logger.info("NEWS: Geocoded ZIP {} -> '{}'", zip5, resolved);
    return resolved;
}

std::string NewsTicker::execute_http_get(const std::string& url, FeedState& feed, bool& unchanged,
                                         long& out_http_code, uint64_t generation) {
    out_http_code = 0;
    if (feed.url != url) feed = {url, 0};
    {
        std::lock_guard fetch(m_fetch_mtx);
        if (generation != m_fetch_generation || !m_allow_io.load()) return {};
    }
    if (std::chrono::steady_clock::now() < m_news_retry_after) return {};
    CURL* curl = curl_easy_init();
    if (!curl) return {};

    http_transfer::configure_public_https(curl);
    http_transfer::set_cancel_flag(curl, &m_allow_io);
    std::string response_string;
    http_transfer::TextBuffer response_buffer{&response_string, 4 * 1024 * 1024};
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, http_transfer::append_text);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response_buffer);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 4L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "piTrove/" VERSION);
    curl_easy_setopt(curl, CURLOPT_FILETIME, 1L);
    if (feed.modified > 0) {
        curl_easy_setopt(curl, CURLOPT_TIMECONDITION, CURL_TIMECOND_IFMODSINCE);
        curl_easy_setopt(curl, CURLOPT_TIMEVALUE_LARGE, static_cast<curl_off_t>(feed.modified));
    }

    CURLcode res = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    curl_off_t modified = -1, delay = 0;
    curl_easy_getinfo(curl, CURLINFO_FILETIME_T, &modified);
    curl_easy_getinfo(curl, CURLINFO_RETRY_AFTER, &delay);
    curl_easy_cleanup(curl);
    out_http_code = (res == CURLE_OK) ? http_code : 0;

    if (res == CURLE_OK && http_code == 429) {
        // Local, fallback and world requests all use the same Google News host.
        m_news_retry_after = std::chrono::steady_clock::now() +
            std::chrono::seconds(std::clamp<curl_off_t>(delay, m_backoff_seconds, 24 * 3600));
        m_backoff_seconds = std::min(m_backoff_seconds * 2, 4 * 3600);
    } else if (res == CURLE_OK && http_code == 304) {
        unchanged = true;
        return {};
    }
    if (res != CURLE_OK || http_code < 200 || http_code >= 300) {
        g_logger.warn("NEWS: HTTP GET failed: curl_res={}, http_code={}", (int)res, http_code);
        return {};
    }

    // A proxy error page must not displace usable headlines or its validator.
    if (response_string.find("<channel") == std::string::npos ||
        response_string.find("</channel>") == std::string::npos) {
        out_http_code = 0;
        return {};
    }
    feed.modified = std::max<curl_off_t>(0, modified);
    return response_string;
}

std::vector<NewsItem> NewsTicker::parse_rss(const std::string& xml_data, const std::string& tz,
                                            const std::vector<std::string>& blacklist) {
    std::vector<NewsItem> parsed_items;
    if (xml_data.empty()) return parsed_items;

    static const std::regex title_regex("<title[^>]*>([\\s\\S]*?)</title>");
    static const std::regex pubdate_regex("<pubDate[^>]*>([\\s\\S]*?)</pubDate>");
    static const std::regex source_regex("<source[^>]*>([\\s\\S]*?)</source>");
    static const std::regex source_url_regex("<source[^>]*url=[\"\']([^\"\']+)");
    static const std::regex link_regex("<link[^>]*>([\\s\\S]*?)</link>");
    static const std::regex guid_regex("<guid[^>]*>([\\s\\S]*?)</guid>");

    auto is_blacklisted = [&](const std::string& text) {
        if (text.empty() || blacklist.empty()) return false;
        const std::string lower_text = to_lower_ascii(text);
        for (const auto& b : blacklist) {
            if (b.empty()) continue;
            if (lower_text.find(to_lower_ascii(b)) != std::string::npos) {
                return true;
            }
        }
        return false;
    };

    size_t offset = 0;
    while ((offset = xml_data.find("<item", offset)) != std::string::npos) {
        const auto start = xml_data.find('>', offset + 5);
        if (start == std::string::npos) break;
        const auto end = xml_data.find("</item>", start + 1);
        if (end == std::string::npos) break;
        offset = end + 7;
        if (end - start > 8192) continue;
        const std::string item_xml = xml_data.substr(start + 1, end - start - 1);
        std::smatch m;
        std::string raw_title, raw_pubdate, raw_source;
        std::string raw_link, raw_guid;

        if (std::regex_search(item_xml, m, title_regex)) raw_title = m[1].str();
        if (std::regex_search(item_xml, m, pubdate_regex)) raw_pubdate = m[1].str();
        if (std::regex_search(item_xml, m, source_regex)) raw_source = m[1].str();
        std::string raw_source_url;
        if (std::regex_search(item_xml, m, source_url_regex)) raw_source_url = m[1].str();
        if (std::regex_search(item_xml, m, link_regex)) raw_link = m[1].str();
        if (std::regex_search(item_xml, m, guid_regex)) raw_guid = m[1].str();

        std::string title = decode_html_entities(raw_title);
        if (title.empty()) continue;

        std::string source = decode_html_entities(raw_source);
        std::string link = decode_html_entities(raw_link);
        std::string guid = decode_html_entities(raw_guid);

        // Remove source suffix if already embedded in title (e.g. "Headline - CNN")
        size_t dash_pos = title.rfind(" - ");
        if (dash_pos != std::string::npos && dash_pos > title.length() / 2) {
            if (source.empty()) source = title.substr(dash_pos + 3);
            title = title.substr(0, dash_pos);
        }

        // Apply Blacklist filter (checks source network, title, link, guid, and source URL)
        if (is_blacklisted(source) || is_blacklisted(title) || is_blacklisted(raw_title) ||
            is_blacklisted(link) || is_blacklisted(guid) || is_blacklisted(raw_source_url)) {
            g_logger.debug("NEWS: Filtered out blacklisted headline '{}' (source: '{}')", title, source);
            continue;
        }

        time_t pub_time = parse_rfc822_date(raw_pubdate);

        NewsItem item;
        item.title = title;
        item.source = source;
        item.published_time = pub_time;
        item.formatted_time = (pub_time > 0) ? format_epoch_tz(pub_time, tz, "%I:%M %p") : "";

        parsed_items.push_back(std::move(item));
        if (parsed_items.size() >= 30) break;
    }

    return parsed_items;
}

void NewsTicker::refresh(bool requested) {
    std::unique_lock lock(m_fetch_mtx);
    if (!m_allow_io.load()) return;
    if (requested) ++m_fetch_generation;
    if (m_fetching) return;
    m_fetching = true;
    do {
        const auto generation = m_fetch_generation;
        lock.unlock();
        try {
            fetch_once(generation);
        } catch (...) {
            g_logger.warn("NewsTicker: Refresh failed");
        }
        lock.lock();
        if (generation == m_fetch_generation) break;
    } while (m_allow_io.load());
    m_fetching = false;
}

void NewsTicker::fetch_once(uint64_t generation) {
    std::string local_q, tz;
    std::vector<std::string> blacklist;
    {
        std::shared_lock lk(g_config_mtx);
        local_q = trim(g_cfg.news_local_query);
        tz = g_cfg.timezone;
        blacklist = g_cfg.news_blacklist;
    }

    FeedState local_feed, global_feed;
    std::string cached_zip, cached_loc;
    {
        std::lock_guard fetch(m_fetch_mtx);
        local_feed = m_local_feed;
        global_feed = m_global_feed;
        cached_zip = m_geocode_zip;
        cached_loc = m_geocode_location;
        if (blacklist != m_feed_blacklist || tz != m_feed_timezone) {
            local_feed.modified = global_feed.modified = 0;
        }
    }

    time_t now = time(nullptr);

    // 1. Resolve ZIP code -> "City, ST" when configured as a US ZIP
    std::string resolved_location = local_q;
    std::string next_zip = cached_zip;
    std::string next_loc = cached_loc;
    const std::string zip5 = extract_us_zip5(local_q);
    if (!zip5.empty()) {
        if (cached_zip == zip5 && !cached_loc.empty()) {
            resolved_location = cached_loc;
        } else {
            const std::string geocoded = geocode_us_zip(zip5);
            if (!geocoded.empty()) {
                resolved_location = geocoded;
                next_zip = zip5;
                next_loc = geocoded;
            }
        }
    } else {
        next_zip.clear();
        next_loc.clear();
    }

    // 2. Fetch Local News: prefer Google News geo headlines feed for place names,
    //    falling back to keyword search only on an empty HTTP 200 geo response
    //    or when explicit search operators are supplied.
    bool local_unchanged = false, global_unchanged = false;
    long local_http_code = 0, global_http_code = 0;
    std::string local_xml;
    std::vector<NewsItem> raw_local;
    if (!local_q.empty()) {
        const bool use_geo = !has_search_operators(resolved_location) && extract_us_zip5(resolved_location).empty();
        if (use_geo) {
            const std::string geo_url =
                "https://news.google.com/rss/headlines/section/geo/" +
                http_protocol::url_encode(resolved_location) +
                "?hl=en-US&gl=US&ceid=US:en";
            g_logger.debug("NEWS: Fetching local geo headlines for '{}'", resolved_location);
            local_xml = execute_http_get(geo_url, local_feed, local_unchanged, local_http_code, generation);
            raw_local = parse_rss(local_xml, tz, blacklist);
            // Fall back to search only if geo returned HTTP 200 with zero usable items
            // (never fall back on 429 or network error).
            if (local_http_code == 200 && raw_local.empty() && m_allow_io.load()) {
                const std::string search_q = resolved_location + " when:7d";
                const std::string search_url =
                    "https://news.google.com/rss/search?q=" + url_encode_query(search_q) +
                    "&hl=en-US&gl=US&ceid=US:en";
                g_logger.debug("NEWS: Geo feed empty for '{}', falling back to search", resolved_location);
                FeedState fallback_feed;
                bool fallback_unchanged = false;
                long fallback_code = 0;
                std::string fallback_xml = execute_http_get(search_url, fallback_feed, fallback_unchanged, fallback_code, generation);
                // A validator for the empty geo response cannot validate search results.
                local_feed.modified = 0;
                local_xml = std::move(fallback_xml);
                raw_local = parse_rss(local_xml, tz, blacklist);
            }
        } else {
            std::string local_query_with_time = resolved_location;
            if (local_query_with_time.find("when:") == std::string::npos) {
                local_query_with_time += " when:7d";
            }
            const std::string local_url =
                "https://news.google.com/rss/search?q=" + url_encode_query(local_query_with_time) +
                "&hl=en-US&gl=US&ceid=US:en";
            g_logger.debug("NEWS: Fetching local search headlines for '{}'", resolved_location);
            local_xml = execute_http_get(local_url, local_feed, local_unchanged, local_http_code, generation);
            raw_local = parse_rss(local_xml, tz, blacklist);
        }
    }
    const bool local_fetched = !local_xml.empty();
    deduplicate_items(raw_local);

    std::vector<NewsItem> local_items;
    const time_t one_week_ago = now - (7 * 86400);
    for (size_t i = 0; i < raw_local.size(); ++i) {
        if (raw_local[i].published_time == 0 || raw_local[i].published_time >= one_week_ago) {
            local_items.push_back(raw_local[i]);
        }
    }
    if (local_items.empty()) {
        local_items = std::move(raw_local);
    }

    // Sort local headlines descending by timestamp (newest first)
    std::sort(local_items.begin(), local_items.end(), [](const NewsItem& a, const NewsItem& b) {
        return a.published_time > b.published_time;
    });

    // Space out local and global Google News requests to reduce burst HTTP 429s.
    if (!local_q.empty() && m_running.load()) {
        for (int i = 0; i < 15 && m_running.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }

    // 3. Fetch World News (Google Top Stories for past 6 hours)
    const std::string global_url = "https://news.google.com/rss?hl=en-US&gl=US&ceid=US:en";
    g_logger.debug("NEWS: Fetching Google top stories");
    std::string global_xml = execute_http_get(global_url, global_feed, global_unchanged, global_http_code, generation);
    const bool global_fetched = !global_xml.empty();
    std::vector<NewsItem> raw_global = parse_rss(global_xml, tz, blacklist);
    deduplicate_items(raw_global);

    std::vector<NewsItem> global_items;
    std::vector<bool> global_used(raw_global.size(), false);
    const time_t six_hours_ago = now - (6 * 3600);
    for (size_t i = 0; i < raw_global.size(); ++i) {
        if (raw_global[i].published_time >= six_hours_ago) {
            global_items.push_back(raw_global[i]);
            global_used[i] = true;
        }
    }
    // If fewer than 5 top stories in the exact 6h window, include freshest items from Google top stories
    if (global_items.size() < 5) {
        for (size_t i = 0; i < raw_global.size(); ++i) {
            if (global_used[i]) continue;
            global_items.push_back(raw_global[i]);
            if (global_items.size() >= 25) break;
        }
    }

    // Sort world headlines descending by timestamp (newest first)
    std::sort(global_items.begin(), global_items.end(), [](const NewsItem& a, const NewsItem& b) {
        return a.published_time > b.published_time;
    });

    now = time(nullptr);
    {
        std::lock_guard fetch(m_fetch_mtx);
        if (generation != m_fetch_generation || !m_allow_io.load()) return;
        std::shared_lock config(g_config_mtx);
        if (local_q != trim(g_cfg.news_local_query) || tz != g_cfg.timezone || blacklist != g_cfg.news_blacklist) return;
        m_local_feed = local_q.empty() ? FeedState{} : std::move(local_feed);
        m_global_feed = std::move(global_feed);
        const bool filters_changed = blacklist != m_feed_blacklist || tz != m_feed_timezone;
        m_feed_blacklist = std::move(blacklist);
        m_feed_timezone = tz;
        m_geocode_zip = std::move(next_zip);
        m_geocode_location = std::move(next_loc);
        std::unique_lock lk(m_items_mtx);
        const bool loc_changed = m_local_location != resolved_location;
        m_local_location = resolved_location;
        // A failed refresh can keep cached headlines only for the same location and filters.
        if (local_fetched || loc_changed || filters_changed) m_local_items = std::move(local_items);
        if (global_fetched || filters_changed) m_global_items = std::move(global_items);
        if (local_fetched || global_fetched || loc_changed || filters_changed) ++m_items_generation;
        const bool local_ok = local_q.empty() || local_fetched || local_unchanged;
        const bool global_ok = global_fetched || global_unchanged;
        if (local_ok && global_ok) m_backoff_seconds = 1800;
        m_last_error.store(local_ok && global_ok ? 0 : 537);
        if (!local_fetched && !global_fetched && !local_unchanged && !global_unchanged) return;
        m_last_fetch_time.store(now);
        g_logger.info("NEWS: Loaded {} local ('{}') and {} global headlines ({})",
                      m_local_items.size(), resolved_location, m_global_items.size(), tz);
    }
}

void NewsTicker::sync() { refresh(true); }

void NewsTicker::fetch_sync() { sync(); }

bool NewsTicker::start() {
    std::lock_guard lifecycle(m_lifecycle_mtx);
    m_running.store(false);
    {
        std::lock_guard fetch(m_fetch_mtx);
        ++m_fetch_generation;
        m_allow_io.store(false);
    }
    if (m_worker_thread.joinable()) m_worker_thread.join();
    {
        std::lock_guard fetch(m_fetch_mtx);
        m_allow_io.store(true);
    }
    m_running.store(true);
    m_reset_scroll.store(true); // Only render() writes the scroll state.

    if (!spawn_thread_safe(m_worker_thread, "news_ticker", [this]() {
        // Initial fetch
        this->refresh(true);

        while (this->m_running.load()) {
            int refresh_mins = 15;
            {
                std::shared_lock lk(g_config_mtx);
                refresh_mins = std::clamp(g_cfg.news_refresh_minutes, 5, 120);
            }
            for (int i = 0; i < refresh_mins * 60 && this->m_running.load(); ++i) {
                std::this_thread::sleep_for(std::chrono::seconds(1));
            }
            if (this->m_running.load()) {
                this->refresh(false);
            }
        }
    })) {
        g_logger.error("NEWS: Failed to spawn background worker thread");
        m_running.store(false);
        return false;
    }
    return true;
}

void NewsTicker::stop() {
    std::lock_guard lifecycle(m_lifecycle_mtx);
    m_running.store(false);
    {
        std::lock_guard fetch(m_fetch_mtx);
        ++m_fetch_generation;
        m_allow_io.store(false);
    }
    // Join here rather than in the destructor: this is an inline global, so the
    // dtor join would happen during static destruction, after main() has already
    // torn down SDL and the cache. Worker sleeps in 1s ticks, so this is bounded.
    if (m_worker_thread.joinable()) m_worker_thread.join();
}

std::vector<NewsItem> NewsTicker::get_items() const {
    std::shared_lock lk(m_items_mtx);
    std::vector<NewsItem> all = m_local_items;
    all.insert(all.end(), m_global_items.begin(), m_global_items.end());
    return all;
}

std::string NewsTicker::get_status_json() const {
    std::shared_lock lk(m_items_mtx);
    std::ostringstream ss;
    ss << "{\"local_count\":" << m_local_items.size()
       << ",\"global_count\":" << m_global_items.size()
       << ",\"local_location\":\"" << config_text::escape(m_local_location) << "\""
       << ",\"last_sync\":" << m_last_fetch_time.load()
       << ",\"last_error\":" << m_last_error.load()
       << ",\"local_items\":[";
    for (size_t i = 0; i < m_local_items.size(); ++i) {
        if (i > 0) ss << ",";
        ss << "{\"title\":\"" << config_text::escape(m_local_items[i].title) << "\""
           << ",\"source\":\"" << config_text::escape(m_local_items[i].source) << "\""
           << ",\"time\":\"" << m_local_items[i].formatted_time << "\"}";
    }
    ss << "],\"global_items\":[";
    for (size_t i = 0; i < m_global_items.size(); ++i) {
        if (i > 0) ss << ",";
        ss << "{\"title\":\"" << config_text::escape(m_global_items[i].title) << "\""
           << ",\"source\":\"" << config_text::escape(m_global_items[i].source) << "\""
           << ",\"time\":\"" << m_global_items[i].formatted_time << "\"}";
    }
    ss << "]}";
    return ss.str();
}

void NewsTicker::render(SDL_Renderer* renderer, FontRenderer* font_renderer, const std::string& font_path, const SDL_Rect& bounds, int screen_w) {
    if (!renderer || !font_renderer || bounds.h <= 0 || bounds.w <= 0) return;
    const InfopanelClip panel_clip(renderer, bounds);
    if (!panel_clip) return;
    if (m_reset_scroll.exchange(false)) {
        m_local_scroll_offset = 0.0f;
        m_global_scroll_offset = 0.0f;
        m_last_render_ticks = SDL_GetTicks();
    }

    int font_size = 11;
    int scroll_speed = 32;
    std::string cfg_local_q;
    bool has_matting = false;
    {
        std::shared_lock lk_cfg(g_config_mtx);
        font_size = std::clamp((int)round((double)g_cfg.news_font_size * screen_w / 1920.0), 9, 16);
        scroll_speed = std::clamp(g_cfg.news_scroll_speed, 10, 150);
        cfg_local_q = trim(g_cfg.news_local_query);
        has_matting = g_cfg.matting;
    }

    const auto font_owner = font_renderer->load_font(font_path, font_size);
    FontHandle& font = *font_owner;

    // 1. Sleek Obsidian Glass backdrop
    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(renderer, 10, 14, 22, 245);
    SDL_FRect bg_rect = { (float)bounds.x, (float)bounds.y, (float)bounds.w, (float)bounds.h };
    SDL_RenderFillRect(renderer, &bg_rect);

    // Skinny 2-line layout (row 2 absorbs any odd-pixel remainder)
    const int row1_h = bounds.h / 2;
    const int row2_h = bounds.h - row1_h;

    // 2. Prepare tokens and measure total width for both rows
    std::vector<NewsItem> local_items, global_items;
    std::string resolved_loc;
    bool rebuild = false;
    {
        std::shared_lock lk(m_items_mtx);
        resolved_loc = m_local_location;
        rebuild = m_cached_items_generation != m_items_generation ||
                  m_cached_font_size != font_size || m_cached_font_path != font_path;
        if (rebuild) {
            local_items = m_local_items;
            global_items = m_global_items;
            m_cached_items_generation = m_items_generation;
        }
    }

    // Build concise local badge text (prefers resolved city name over raw ZIP)
    std::string badge_loc = !resolved_loc.empty() ? resolved_loc : cfg_local_q;
    if (const auto comma = badge_loc.find(','); comma != std::string::npos) {
        const std::string city = trim(badge_loc.substr(0, comma));
        if (!city.empty()) badge_loc = city;
    }
    const std::string local_badge_name = badge_loc.empty() ? "LOCAL" : ("LOCAL " + badge_loc);

    if (rebuild) {
        const bool fetched_once = m_last_fetch_time.load() > 0;
        const auto rebuild_row = [&](const std::vector<NewsItem>& items, bool local,
                                     std::vector<NewsHeadlineSpan>& spans, int& total_width) {
            spans.clear();
            total_width = 0;
            const auto add = [&](NewsHeadlineSpan& span, std::string text, SDL_Color color) {
                int w = 0, h = 0;
                font_renderer->measure(font, text, w, h);
                span.tokens.push_back({std::move(text), w, color});
                span.total_w += w;
                total_width += w;
            };
            const SDL_Color time_color = local ? SDL_Color{255, 195, 60, 255} : SDL_Color{100, 215, 255, 255};
            const SDL_Color source_color = local ? SDL_Color{0, 200, 255, 230} : SDL_Color{120, 225, 180, 230};
            const SDL_Color separator_color = local ? SDL_Color{255, 180, 50, 200} : SDL_Color{0, 210, 255, 200};
            for (const auto& item : items) {
                auto& span = spans.emplace_back();
                if (item.formatted_time.empty()) add(span, "   ", {255, 255, 255, 255});
                else add(span, "   [" + item.formatted_time + "] ", time_color);
                add(span, item.title, {245, 248, 255, 255});
                if (!item.source.empty()) add(span, " (" + item.source + ")", source_color);
                add(span, "   •   ", separator_color);
            }
            if (spans.empty()) {
                std::string placeholder;
                if (!fetched_once) {
                    placeholder = local
                        ? "   piTrove Local News  •  Updating latest headlines...   •   "
                        : "   piTrove World News  •  Updating latest headlines...   •   ";
                } else if (local) {
                    placeholder = badge_loc.empty()
                        ? "   piTrove Local News  •  Set a ZIP code or city in settings   •   "
                        : ("   piTrove Local News  •  No recent local headlines for " + badge_loc + "   •   ");
                } else {
                    placeholder = "   piTrove World News  •  Waiting for headlines...   •   ";
                }
                add(spans.emplace_back(), std::move(placeholder), {200, 215, 230, 255});
            }
            if (total_width <= 0) total_width = 100;
        };
        rebuild_row(local_items, true, m_cached_local_spans, m_cached_local_total_w);
        rebuild_row(global_items, false, m_cached_global_spans, m_cached_global_total_w);
        m_cached_font_size = font_size;
        m_cached_font_path = font_path;
    }

    // 3. Compute continuous scrolling offset for each row
    uint64_t now_ticks = SDL_GetTicks();
    if (m_last_render_ticks == 0) m_last_render_ticks = now_ticks;
    float dt = (now_ticks - m_last_render_ticks) / 1000.0f;
    m_last_render_ticks = now_ticks;
    if (dt > 0.5f) dt = 0.016f;

    m_local_scroll_offset += (float)scroll_speed * dt;
    if (m_local_scroll_offset >= (float)m_cached_local_total_w) {
        m_local_scroll_offset = std::fmod(m_local_scroll_offset, (float)m_cached_local_total_w);
    }

    m_global_scroll_offset += (float)(scroll_speed * 1.05f) * dt;
    if (m_global_scroll_offset >= (float)m_cached_global_total_w) {
        m_global_scroll_offset = std::fmod(m_global_scroll_offset, (float)m_cached_global_total_w);
    }

    // Fixed left pinned badge calibrated inside physical matte X in [60, 1860]
    const auto px = [screen_w](int value) { return panel_px(value, screen_w); };
    const int dot_r = px(3);
    const int dot_pad = px(10) + dot_r * 2 + px(6);
    int local_label_w = 0, label_h = 0;
    font_renderer->measure(font, local_badge_name, local_label_w, label_h);
    const int badge_w = std::clamp(dot_pad + local_label_w + px(10), px(110), px(210));
    const int matte_x = has_matting ? px(60) : 0;
    const int badge_start_x = bounds.x + (has_matting ? matte_x : px(16));
    const int visible_start_x = badge_start_x + badge_w + px(6);
    const int visible_end_x = bounds.x + bounds.w - matte_x;
    const int font_h = font.font ? TTF_GetFontHeight(font.font) : font_size;

    // Helper lambda to render colorized scrolling news row
    auto render_news_row = [&](int y_offset, int rh, float scroll_offset, const std::vector<NewsHeadlineSpan>& spans) {
        const SDL_Rect clip_rect = {
            visible_start_x,
            bounds.y + y_offset,
            std::max(0, visible_end_x - visible_start_x),
            rh
        };
        const InfopanelClip row_clip(renderer, clip_rect);
        if (!row_clip) return;

        int text_y = bounds.y + y_offset + (rh - font_h) / 2;
        int cur_x = visible_start_x - (int)scroll_offset;

        size_t start_span_idx = 0;
        while (start_span_idx < spans.size() && cur_x + spans[start_span_idx].total_w < visible_start_x) {
            cur_x += spans[start_span_idx].total_w;
            start_span_idx++;
        }

        size_t span_idx = start_span_idx;
        int loop_guard = 0;
        while (cur_x < visible_end_x && !spans.empty() && ++loop_guard < 100) {
            const auto& span = spans[span_idx % spans.size()];
            if (cur_x + span.total_w > visible_start_x && cur_x < visible_end_x) {
                int tok_x = cur_x;
                for (const auto& tok : span.tokens) {
                    if (tok_x + tok.w > visible_start_x && tok_x < visible_end_x) {
                        font_renderer->draw_text(tok_x, text_y, font, tok.text, tok.color.r, tok.color.g, tok.color.b, tok.color.a);
                    }
                    tok_x += tok.w;
                }
            }
            cur_x += span.total_w;
            span_idx++;
        }
    };

    // Render Row 1: Local News
    render_news_row(0, row1_h, m_local_scroll_offset, m_cached_local_spans);

    // Render Row 2: Global News
    render_news_row(row1_h, row2_h, m_global_scroll_offset, m_cached_global_spans);

    // 4. Render pinned left badges (anchored to bounds.x and ellipsized to badge_w)
    auto render_badge = [&](int y_offset, int rh, const std::string& label, uint8_t dot_r_c, uint8_t dot_g_c, uint8_t dot_b_c) {
        const int badge_right = badge_start_x + badge_w;
        SDL_FRect b_rect = { (float)bounds.x, (float)(bounds.y + y_offset), (float)std::max(0, badge_right - bounds.x), (float)rh };
        SDL_SetRenderDrawColor(renderer, 18, 24, 38, 250);
        SDL_RenderFillRect(renderer, &b_rect);

        SDL_SetRenderDrawColor(renderer, 0, 200, 255, 100);
        SDL_FRect div = { (float)(badge_right - 2), (float)(bounds.y + y_offset), 2.0f, (float)rh };
        SDL_RenderFillRect(renderer, &div);

        const int dot_x = badge_start_x + px(10);
        const int dot_y = bounds.y + y_offset + rh / 2;
        SDL_FRect dot = { (float)(dot_x - dot_r), (float)(dot_y - dot_r), (float)(dot_r * 2), (float)(dot_r * 2) };
        SDL_SetRenderDrawColor(renderer, dot_r_c, dot_g_c, dot_b_c, 255);
        SDL_RenderFillRect(renderer, &dot);

        const int label_x = dot_x + dot_r + px(6);
        const int label_max_w = std::max(0, badge_right - label_x - px(6));
        const int text_y = bounds.y + y_offset + (rh - font_h) / 2;
        font_renderer->draw_text(label_x, text_y, font,
                                 font_renderer->ellipsize(font, label, label_max_w),
                                 255, 255, 255, 255);
    };

    // Badge 1: LOCAL
    render_badge(0, row1_h, local_badge_name, 140, 150, 165);

    // Badge 2: WORLD
    render_badge(row1_h, row2_h, "WORLD", 140, 150, 165);

    // Accent top border line (vibrant cyan / electric blue) - drawn last across entire bar
    SDL_SetRenderDrawColor(renderer, 0, 200, 255, 220);
    SDL_FRect top_line = { (float)bounds.x, (float)bounds.y, (float)bounds.w, 2.0f };
    SDL_RenderFillRect(renderer, &top_line);
}
