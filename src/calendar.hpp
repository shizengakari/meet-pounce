#pragma once

#include "http.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mp {

struct JsonValue;

// 抽出した会議・予定イベント
struct MeetingEvent {
    uint64_t id_hash = 0;
    uint64_t dedup_hash = 0;
    std::string title;
    int64_t start_time = 0;
    std::string meeting_url;
    const char* service_type = "予定";

    bool has_meeting_url() const noexcept { return !meeting_url.empty(); }
    bool operator==(const MeetingEvent&) const = default;
};

// カレンダー差分取得の結果状態
enum class FetchStatus { Error, AuthError, Unchanged, Updated };

// カレンダー差分取得の結果
struct FetchResult {
    FetchStatus status = FetchStatus::Error;
    std::vector<MeetingEvent> events;
    std::string etag;
};

// 3 時間境界に揃えた 6 時間先読みウィンドウを算出
std::pair<int64_t, int64_t> compute_sync_window(int64_t now) noexcept;

// OAuth トークン更新とカレンダー予定の差分取得
std::optional<std::string> refresh_access_token(
    const HttpClient& client,
    std::string_view client_id,
    std::string_view client_secret,
    std::string_view refresh_token);

FetchResult fetch_window_events(
    const HttpClient& client,
    std::string_view access_token,
    int64_t window_start,
    int64_t window_end,
    std::string_view prev_etag = {});

// キャンセル済みまたは自身が参加拒否した予定か判定
bool is_declined_event(const JsonValue& item);

// 会議サービスの判定と URL 抽出
const char* detect_service(std::string_view url) noexcept;
std::pair<std::string, const char*> extract_meeting_url(
    std::string_view description,
    std::string_view location,
    std::string_view conference_video_uri = {});

} // namespace mp
