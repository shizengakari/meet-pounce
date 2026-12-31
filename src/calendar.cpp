#include "calendar.hpp"

#include "common.hpp"
#include "json.hpp"

namespace mp {
namespace {

constexpr int64_t kWindowStepSec = 3 * 3600;
constexpr int64_t kWindowSpanSec = 6 * 3600;
constexpr size_t kMaxTitleBytes = 120;

constexpr char kTokenUrl[] = "https://oauth2.googleapis.com/token";
constexpr char kCalendarUrl[] = "https://www.googleapis.com/calendar/v3/calendars/primary/events";
constexpr char kCalendarFields[] =
    "etag,items(id,status,summary,description,location,start/dateTime,"
    "attendees(self,responseStatus),conferenceData/entryPoints(entryPointType,uri))";

bool is_alnum(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

template <typename Pred>
size_t prefix_len(std::string_view s, Pred pred) noexcept {
    size_t n = 0;
    while (n < s.size() && pred(s[n])) ++n;
    return n;
}

bool is_domain(std::string_view host, std::string_view domain) noexcept {
    const bool match = (host == domain) ||
                       (host.size() > domain.size() && host.ends_with(domain) &&
                        host[host.size() - domain.size() - 1] == '.');
    return match && prefix_len(host, [](char c) { return is_alnum(c) || c == '.' || c == '-'; }) == host.size();
}

bool is_url_char(char c, bool allow_slash) noexcept {
    return is_alnum(c) || c == '?' || c == '=' || c == '_' || c == '&' || c == '%' || c == '-' ||
           (allow_slash && c == '/');
}

// テキストから対応会議サービスの URL を走査
std::optional<std::pair<std::string, const char*>> scan_service_url(std::string_view text) {
    for (size_t pos = 0; (pos = text.find("http", pos)) != std::string_view::npos; pos += 4) {
        const std::string_view rest = text.substr(pos);
        const size_t scheme = rest.starts_with("https://") ? 8 : (rest.starts_with("http://") ? 7 : 0);
        if (scheme == 0) continue;

        const std::string_view body = rest.substr(scheme);
        const size_t slash = body.find('/');
        if (slash == std::string_view::npos) continue;

        const std::string_view host = body.substr(0, slash);
        const std::string_view path = body.substr(slash + 1);
        size_t valid = 0;
        const char* service = "";

        if (host == "meet.google.com") {
            valid = prefix_len(path, [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; });
            service = "Meet";
        } else if (is_domain(host, "zoom.us")) {
            const size_t pfx = path.starts_with("j/") ? 2 : (path.starts_with("my/") ? 3 : 0);
            if (const size_t tail = pfx ? prefix_len(path.substr(pfx), [](char c) { return is_url_char(c, false); }) : 0) {
                valid = pfx + tail;
                service = "Zoom";
            }
        } else if (host == "teams.microsoft.com" || host == "teams.live.com") {
            const size_t pfx = path.starts_with("l/meetup-join/") ? 14 : (path.starts_with("meet/") ? 5 : 0);
            if (const size_t tail = pfx ? prefix_len(path.substr(pfx), [](char c) { return is_url_char(c, true); }) : 0) {
                valid = pfx + tail;
                service = "Teams";
            }
        } else if (is_domain(host, "webex.com")) {
            valid = prefix_len(path, [](char c) { return is_url_char(c, true); });
            service = "Webex";
        }

        if (valid > 0) {
            return std::pair{std::string(rest.substr(0, scheme + host.size() + 1 + valid)), service};
        }
    }
    return std::nullopt;
}

// conferenceData から video エントリポイント URI を取得
std::string_view find_conference_video_uri(const JsonValue& item) {
    const auto* conf = item.find("conferenceData");
    const auto* eps = conf ? conf->find("entryPoints") : nullptr;
    const auto* arr = eps ? eps->as_array() : nullptr;
    if (!arr) return {};

    for (const auto& ep : *arr) {
        if (ep.get_string("entryPointType") == "video") {
            if (const auto* uri = ep.find("uri"); uri && uri->as_string()) return *uri->as_string();
        }
    }
    return {};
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
    auto token = json ? json->get_string("access_token") : std::string{};
    return token.empty() ? std::nullopt : std::optional<std::string>(std::move(token));
}

FetchResult fetch_window_events(
    const HttpClient& client,
    std::string_view access_token,
    int64_t window_start,
    int64_t window_end,
    std::string_view prev_etag) {
    const std::string url = std::string(kCalendarUrl) +
        "?timeMin=" + url_encode(format_utc_rfc3339(window_start)) +
        "&timeMax=" + url_encode(format_utc_rfc3339(window_end)) +
        "&singleEvents=true&orderBy=startTime&maxResults=30&maxAttendees=1&fields=" +
        url_encode(kCalendarFields);

    auto res = client.get(url, access_token, prev_etag);
    if (!res) return {};
    if (res->status == 304) return {FetchStatus::Unchanged, {}, {}};
    if (res->status == 401) return {FetchStatus::AuthError, {}, {}};
    if (res->status < 200 || res->status >= 300) return {};

    auto root = parse_json(res->body);
    std::string header_etag = std::move(res->etag);
    res.reset();
    if (!root || !root->is_object()) return {};

    FetchResult result{
        FetchStatus::Updated,
        {},
        !header_etag.empty() ? std::move(header_etag) : root->get_string("etag"),
    };

    const int64_t cutoff = now_unix() - 120;
    const auto* items = root->find("items");
    const auto* arr = items ? items->as_array() : nullptr;
    if (!arr) return result;

    result.events.reserve(arr->size());
    for (const auto& item : *arr) {
        if (is_declined_event(item)) continue;
        const auto* start = item.find("start");
        const auto dt = start ? parse_rfc3339(start->get_string("dateTime")) : std::nullopt;
        if (!dt || *dt <= cutoff) continue;

        const std::string raw_title = item.get_string("summary");
        std::string title = truncate_utf8(raw_title.empty() ? "無題の予定" : raw_title, kMaxTitleBytes);
        auto [meeting_url, service] = extract_meeting_url(
            item.get_string("description"), item.get_string("location"), find_conference_video_uri(item));

        const uint64_t dedup = fnv1a_64(title) ^ (static_cast<uint64_t>(*dt) * 0x9E3779B97F4A7C15ULL);
        result.events.push_back({
            fnv1a_64(item.get_string("id")),
            dedup,
            std::move(title),
            *dt,
            std::move(meeting_url),
            service,
        });
    }
    return result;
}

bool is_declined_event(const JsonValue& item) {
    if (item.get_string("status") == "cancelled") return true;
    const auto* atts = item.find("attendees");
    const auto* arr = atts ? atts->as_array() : nullptr;
    if (!arr) return false;
    for (const auto& a : *arr) {
        if (a.get_bool("self", false) && a.get_string("responseStatus") == "declined") {
            return true;
        }
    }
    return false;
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
