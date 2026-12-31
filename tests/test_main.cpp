#include "calendar.hpp"
#include "common.hpp"
#include "config.hpp"
#include "json.hpp"
#include "notification.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

int g_failed = 0;

#define CHECK(expr)                                                                \
    do {                                                                           \
        if (!(expr)) {                                                             \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #expr); \
            ++g_failed;                                                            \
        }                                                                          \
    } while (false)

// JSON パース・シリアライズとサロゲートペアの検証
void test_json_roundtrip_and_unicode() {
    auto parsed = mp::parse_json(R"({"title":"定例 \u30C6\u30B9\u30C8 \uD83D\uDE80","n":42,"ok":true,"arr":[1,2]})");
    CHECK(parsed.has_value());
    CHECK(parsed->get_string("title") == "定例 テスト 🚀");
    CHECK(parsed->get_u32("n", 0) == 42);
    CHECK(parsed->get_bool("ok", false));
    CHECK(parsed->find("arr")->as_array()->size() == 2);

    auto reparsed = mp::parse_json(mp::dump_json(*parsed, 2));
    CHECK(reparsed.has_value());
    CHECK(reparsed->get_string("title") == "定例 テスト 🚀");
    CHECK(!mp::parse_json("01").has_value());
    CHECK(!mp::parse_json("1.").has_value());
}

// 設定の既定値と JSON 往復変換の検証
void test_config_default_and_roundtrip() {
    const mp::AppConfig def;
    CHECK(def.client_id.empty());
    CHECK(def.meeting.enabled && def.event.enabled);

    const auto& mr = def.rule_for(true);
    CHECK(mr.enabled && mr.minutes_before == 1 && mr.sound_type == "calendar" && mr.sound_volume == 200);

    mp::AppConfig orig;
    orig.client_id = "id";
    orig.client_secret = "sec";
    orig.accounts.push_back({"test@domain.com", "token"});
    orig.meeting = {true, 3, "alarm", 300};
    orig.event = {false, 5, "chimes", 150};

    auto parsed = mp::parse_json(mp::dump_json(orig.to_json(), 2));
    CHECK(parsed.has_value());
    CHECK(mp::AppConfig::from_json(*parsed) == orig);
}

// 各会議サービスの URL 抽出検証
void test_extract_meeting_urls() {
    {
        auto [url, s] = mp::extract_meeting_url("参加URL: https://meet.google.com/abc-defg-hij", "");
        CHECK(url == "https://meet.google.com/abc-defg-hij" && std::string_view(s) == "Meet");
    }
    {
        auto [url, s] = mp::extract_meeting_url("", "https://zoom.us/j/12345678?pwd=abcdef");
        CHECK(url == "https://zoom.us/j/12345678?pwd=abcdef" && std::string_view(s) == "Zoom");
    }
    {
        auto [url, s] = mp::extract_meeting_url("Teams会議: https://teams.microsoft.com/l/meetup-join/123-456", "");
        CHECK(url == "https://teams.microsoft.com/l/meetup-join/123-456" && std::string_view(s) == "Teams");
    }
    {
        auto [url, s] = mp::extract_meeting_url("Webex: https://company.webex.com/meet/myroom", "");
        CHECK(url == "https://company.webex.com/meet/myroom" && std::string_view(s) == "Webex");
    }
    {
        auto [url, s] = mp::extract_meeting_url("定例ランチ会議", "会議室A");
        CHECK(url.empty() && std::string_view(s) == "予定");
    }
    {
        auto [url, s] = mp::extract_meeting_url("別 https://zoom.us/j/99999999", "", "https://meet.google.com/xyz-uvwx-rst");
        CHECK(url == "https://meet.google.com/xyz-uvwx-rst" && std::string_view(s) == "Meet");
    }
}

// 参加拒否・キャンセル済みイベント判定の検証
void test_declined_event_filter() {
    auto declined = mp::parse_json(R"({"status":"confirmed","attendees":[{"self":false,"responseStatus":"accepted"},{"self":true,"responseStatus":"declined"}]})");
    auto accepted = mp::parse_json(R"({"status":"confirmed","attendees":[{"self":true,"responseStatus":"accepted"}]})");
    auto other_declined = mp::parse_json(R"({"status":"confirmed","attendees":[{"self":false,"responseStatus":"declined"},{"self":true,"responseStatus":"needsAction"}]})");
    auto solo = mp::parse_json(R"({"status":"confirmed"})");
    auto cancelled = mp::parse_json(R"({"status":"cancelled"})");

    CHECK(declined && mp::is_declined_event(*declined));
    CHECK(accepted && !mp::is_declined_event(*accepted));
    CHECK(other_declined && !mp::is_declined_event(*other_declined));
    CHECK(solo && !mp::is_declined_event(*solo));
    CHECK(cancelled && mp::is_declined_event(*cancelled));
}

// RFC3339 日時変換と URL エンコードの検証
void test_rfc3339_and_url_codec() {
    CHECK(mp::parse_rfc3339("1970-01-01T00:00:00Z") == 0);
    CHECK(mp::parse_rfc3339("1970-01-01T09:00:00+09:00") == 0);
    CHECK(!mp::parse_rfc3339("2026-02-30T00:00:00Z").has_value());

    auto t3 = mp::parse_rfc3339("2026-12-14T15:30:00.123+09:00");
    auto t4 = mp::parse_rfc3339("2026-12-14T06:30:00Z");
    CHECK(t3.has_value() && t4.has_value() && *t3 == *t4);
    CHECK(mp::format_utc_rfc3339(*t4) == "2026-12-14T06:30:00Z");

    const auto [ws, we] = mp::compute_sync_window(*t4);
    CHECK(ws % (3 * 3600) == 0 && ws <= *t4 && *t4 < ws + 3 * 3600 && we - ws == 6 * 3600);

    CHECK(mp::truncate_utf8("あいうえお", 7) == "あい");
    CHECK(mp::fnv1a_64("event-1") != mp::fnv1a_64("event-2"));
    CHECK(mp::url_decode(mp::url_encode("a+b=c&d 日本語")) == "a+b=c&d 日本語");
}

// トースト XML 構築と通知補助関数の検証
void test_notification_helpers() {
    CHECK(mp::escape_xml("Tom & <Jerry>") == "Tom &amp; &lt;Jerry&gt;");
    CHECK(mp::resolve_sound_file("silent").empty());
    CHECK(mp::resolve_sound_file("chimes") == "chimes.wav");
    CHECK(mp::resolve_sound_file("calendar") == "Windows Notify Calendar.wav");
    CHECK(mp::format_time_text(0) == "まもなく開始");
    CHECK(mp::format_time_text(5) == "5分後に開始");
    CHECK(mp::format_service_name("Meet") == "Google Meet");

    const std::string xml1 = mp::build_toast_xml("定例 <A&B>", "Meet", "https://meet.google.com/xyz", 1);
    CHECK(xml1.find("定例 &lt;A&amp;B&gt;") != std::string::npos);
    CHECK(xml1.find("Google Meet ・ 1分後に開始") != std::string::npos);
    CHECK(xml1.find("<action content=\"参加する\"") != std::string::npos);

    const std::string xml2 = mp::build_toast_xml("来客対応", "予定", "", 0);
    CHECK(xml2.find("予定 ・ まもなく開始") != std::string::npos);
    CHECK(xml2.find("<action content=") == std::string::npos);
}

// WAV 音量ブーストの検証
void test_wav_boost() {
    std::vector<uint8_t> wav = {
        'R','I','F','F', 36,0,0,0, 'W','A','V','E',
        'f','m','t',' ', 16,0,0,0, 1,0, 1,0, 0x44,0xAC,0,0, 0x88,0x58,1,0, 2,0, 16,0,
        'd','a','t','a', 4,0,0,0,
        0xE8,0x03, // +1000
        0x30,0xF8, // -2000
    };
    mp::boost_wav_in_place(wav, 200);
    int16_t s2 = 0;
    std::memcpy(&s2, wav.data() + 46, sizeof(s2));
    CHECK(std::abs(static_cast<int>(s2)) == 31000);
}

} // namespace

int main() {
    test_json_roundtrip_and_unicode();
    test_config_default_and_roundtrip();
    test_extract_meeting_urls();
    test_declined_event_filter();
    test_rfc3339_and_url_codec();
    test_notification_helpers();
    test_wav_boost();

    if (g_failed == 0) {
        std::printf("All tests passed!\n");
        return 0;
    }
    std::fprintf(stderr, "%d test(s) failed.\n", g_failed);
    return 1;
}
