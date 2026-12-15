#include "calendar.hpp"

#include "common.hpp"
#include "json.hpp"

namespace mp {
namespace {

constexpr int64_t kWindowStepSec = 3 * 3600;
constexpr int64_t kWindowSpanSec = 6 * 3600;
constexpr size_t kMaxTitleBytes = 120;

constexpr char kTokenUrl[] = "https://oauth2.googleapis.com/token";
constexpr char kCalendarBaseUrl[] = "https://www.googleapis.com/calendar/v3/calendars/primary/events";
constexpr char kCalendarFields[] =
    "etag,items(id,summary,description,location,start/dateTime,conferenceData/entryPoints(entryPointType,uri))";

bool is_alnum(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

bool is_host_char(char c) noexcept {
    return is_alnum(c) || c == '.' || c == '-';
}

bool is_url_char(char c, bool allow_slash) noexcept {
    return is_alnum(c) || c == '?' || c == '=' || c == '_' || c == '&' || c == '%' || c == '-' ||
           (allow_slash && c == '/');
}

bool all_host_chars(std::string_view s) noexcept {
    for (char c : s) {
        if (!is_host_char(c)) return false;
    }
    return !s.empty();
}

size_t count_while(std::string_view s, bool (*pred)(char)) noexcept {
    size_t n = 0;
    while (n < s.size() && pred(s[n])) ++n;
    return n;
}

bool is_meet_path_char(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
}

bool is_url_noslash(char c) noexcept { return is_url_char(c, false); }
bool is_url_withslash(char c) noexcept { return is_url_char(c, true); }

/// テキストから対応会議サービスの URL を走査
std::optional<std::pair<std::string, const char*>> scan_service_url(std::string_view text) {
    size_t pos = 0;
    while ((pos = text.find("http", pos)) != std::string_view::npos) {
        const std::string_view rest = text.substr(pos);
        pos += 4;

        size_t scheme_len = 0;
        if (rest.starts_with("https://")) scheme_len = 8;
        else if (rest.starts_with("http://")) scheme_len = 7;
        else continue;

        const std::string_view body = rest.substr(scheme_len);
        const size_t slash = body.find('/');
        if (slash == std::string_view::npos) continue;

        const std::string_view host = body.substr(0, slash);
        const std::string_view path = body.substr(slash + 1);

        size_t valid_len = 0;
        const char* service = "";

        if (host == "meet.google.com") {
            valid_len = count_while(path, is_meet_path_char);
            service = "Meet";
        } else if ((host == "zoom.us" || host.ends_with(".zoom.us")) && all_host_chars(host)) {
            const size_t pfx = path.starts_with("j/") ? 2 : (path.starts_with("my/") ? 3 : 0);
            if (pfx > 0) {
                const size_t tail = count_while(path.substr(pfx), is_url_noslash);
                if (tail > 0) {
                    valid_len = pfx + tail;
                    service = "Zoom";
                }
            }
        } else if (host == "teams.microsoft.com" || host == "teams.live.com") {
            const size_t pfx = path.starts_with("l/meetup-join/") ? 14 : (path.starts_with("meet/") ? 5 : 0);
            if (pfx > 0) {
                const size_t tail = count_while(path.substr(pfx), is_url_withslash);
                if (tail > 0) {
                    valid_len = pfx + tail;
                    service = "Teams";
                }
            }
        } else if ((host == "webex.com" || host.ends_with(".webex.com")) && all_host_chars(host)) {
            valid_len = count_while(path, is_url_withslash);
            service = "Webex";
        }

        if (valid_len > 0) {
            const size_t total = scheme_len + host.size() + 1 + valid_len;
            return std::pair<std::string, const char*>{std::string(rest.substr(0, total)), service};
        }
    }
    return std::nullopt;
}

/// conferenceData から video エントリポイント URI を取得
std::string_view find_conference_video_uri(const JsonValue& item) {
    const auto* conf = item.find("conferenceData");
    if (!conf) return {};
    const auto* eps = conf->find("entryPoints");
    if (!eps) return {};
    const auto* arr = eps->as_array();
    if (!arr) return {};

    for (const auto& ep : *arr) {
        if (ep.get_string("entryPointType") == "video") {
            if (const auto* uri = ep.find("uri")) {
                if (const auto* s = uri->as_string()) return *s;
            }
        }
    }
    return {};
}

/// 同一開始時刻とタイトルの重複排除ハッシュを計算
uint64_t make_dedup_hash(int64_t start_time, std::string_view title) noexcept {
    return fnv1a_64(title) ^ (static_cast<uint64_t>(start_time) * 0x9E3779B97F4A7C15ULL);
}

} // namespace

std::pair<int64_t, int64_t> compute_sync_window(int64_t now) noexcept {
    const int64_t start = (now / kWindowStepSec) * kWindowStepSec;
    return {start, start + kWindowSpanSec};
}

std::optional<std::string> refresh_access_token(
    const HttpClient& client,
    std::string_view client_id,
    std::string_view client_secret,
    std::string_view refresh_token) {
    auto res = client.post_form(kTokenUrl, {
        {"client_id", client_id},
        {"client_secret", client_secret},
        {"refresh_token", refresh_token},
        {"grant_type", "refresh_token"},
    });
    if (!res || res->status < 200 || res->status >= 300) return std::nullopt;

    auto json = parse_json(res->body);
    if (!json) return std::nullopt;
    auto token = json->get_string("access_token");
    return token.empty() ? std::nullopt : std::optional<std::string>(std::move(token));
}

FetchResult fetch_window_events(
    const HttpClient& client,
    std::string_view access_token,
    int64_t window_start,
    int64_t window_end,
    std::string_view prev_etag) {
    std::string url = kCalendarBaseUrl;
    url += "?timeMin=" + url_encode(format_utc_rfc3339(window_start));
    url += "&timeMax=" + url_encode(format_utc_rfc3339(window_end));
    url += "&singleEvents=true&orderBy=startTime&maxResults=20";
    url += "&fields=" + url_encode(kCalendarFields);

    auto res = client.get(url, access_token, prev_etag);
    if (!res) return {};

    if (res->status == 304) return {FetchStatus::Unchanged, {}, {}};
    if (res->status == 401) return {FetchStatus::AuthError, {}, {}};
    if (res->status < 200 || res->status >= 300) return {};

    auto root = parse_json(res->body);
    std::string header_etag = std::move(res->etag);
    res.reset();
    if (!root || !root->is_object()) return {};

    FetchResult result;
    result.status = FetchStatus::Updated;
    result.etag = !header_etag.empty() ? std::move(header_etag) : root->get_string("etag");

    const int64_t cutoff = now_unix() - 120;
    if (const auto* items = root->find("items")) {
        if (const auto* arr = items->as_array()) {
            result.events.reserve(arr->size());
            for (const auto& item : *arr) {
                const auto* start = item.find("start");
                if (!start) continue;
                const auto dt = parse_rfc3339(start->get_string("dateTime"));
                if (!dt || *dt <= cutoff) continue;

                const std::string raw_id = item.get_string("id");
                std::string raw_title = item.get_string("summary", "無題の予定");
                if (raw_title.empty()) raw_title = "無題の予定";
                std::string title = truncate_utf8(raw_title, kMaxTitleBytes);

                const std::string desc = item.get_string("description");
                const std::string loc = item.get_string("location");
                auto [meeting_url, service] = extract_meeting_url(desc, loc, find_conference_video_uri(item));

                result.events.push_back({
                    fnv1a_64(raw_id),
                    make_dedup_hash(*dt, title),
                    std::move(title),
                    *dt,
                    std::move(meeting_url),
                    service,
                });
            }
        }
    }
    return result;
}

const char* detect_service(std::string_view url) noexcept {
    if (url.find("meet.google.com") != std::string_view::npos) return "Meet";
    if (url.find("zoom.us") != std::string_view::npos) return "Zoom";
    if (url.find("teams.") != std::string_view::npos) return "Teams";
    return "Webex";
}

std::pair<std::string, const char*> extract_meeting_url(
    std::string_view description,
    std::string_view location,
    std::string_view conference_video_uri) {
    if (!conference_video_uri.empty()) {
        return {std::string(conference_video_uri), detect_service(conference_video_uri)};
    }
    if (auto found = scan_service_url(location)) return std::move(*found);
    if (auto found = scan_service_url(description)) return std::move(*found);
    return {{}, "予定"};
}

} // namespace mp
