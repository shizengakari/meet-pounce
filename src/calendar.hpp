#pragma once

#include "http.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mp {

/// カレンダーから抽出した会議・予定イベント
struct MeetingEvent {
    std::string id;
    std::string title;
    int64_t start_time = 0;
    std::string meeting_url;
    const char* service_type = "予定";

    bool has_meeting_url() const noexcept { return !meeting_url.empty(); }
    bool operator==(const MeetingEvent&) const = default;
};

/// カレンダー差分取得の結果状態
enum class FetchStatus {
    Error,
    Unchanged,
    Updated,
};

/// カレンダー差分取得の結果
struct FetchResult {
    FetchStatus status = FetchStatus::Error;
    std::vector<MeetingEvent> events;
    std::string etag;
};

/// リフレッシュトークンから新しいアクセストークンを取得する
std::optional<std::string> refresh_access_token(
    const HttpClient& client,
    std::string_view client_id,
    std::string_view client_secret,
    std::string_view refresh_token);

/// Google Calendar API から本日の今後の予定を差分取得する
FetchResult fetch_today_events(
    const HttpClient& client,
    std::string_view access_token,
    std::string_view prev_etag = {});

/// URL からオンライン会議サービス短縮名を判定する
const char* detect_service(std::string_view url) noexcept;

/// 予定情報から会議 URL とサービス種別を抽出する
std::pair<std::string, const char*> extract_meeting_url(
    std::string_view description,
    std::string_view location,
    std::string_view conference_video_uri = {});

} // namespace mp
