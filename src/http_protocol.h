#pragma once
#include <string>
#include <chrono>
#include <string_view>
#include <unordered_map>
#include <optional>
#include <map>

namespace http_protocol {
struct Request {
    std::string method, target, path;
    std::unordered_map<std::string, std::string> headers;
    size_t content_length = 0;
};
enum class Result { complete, incomplete, bad_request, too_large, timeout, closed };
Result parse(std::string_view raw, Request& request, size_t& required);
bool controller_host_allowed(std::string_view host);
bool controller_origin_allowed(const Request& request);
Result receive(int fd, std::string& raw, Request& request, int timeout_ms, int header_timeout_ms = 5000);
using Deadline = std::chrono::steady_clock::time_point;
bool send_until(int fd, std::string_view bytes, Deadline deadline);
bool send_all(int fd, std::string_view bytes, int timeout_ms = 2000);
std::optional<std::string> query_param(std::string_view raw, std::string_view key);
std::optional<std::map<std::string, std::string>> form_fields(std::string_view body);
std::string decode_form(std::string_view value);
std::string decode_percent(std::string_view value);
std::string url_encode(std::string_view value);
}
