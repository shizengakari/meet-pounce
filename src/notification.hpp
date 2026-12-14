#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace mp {

/// 通知サウンドのファイル名を返す（無音時は空文字列）
std::string_view resolve_sound_file(std::string_view sound_type) noexcept;

/// 残り時間に応じた表示文言を生成する
std::string format_time_text(int64_t minutes_left);

/// サービス短縮名を正式名称に変換する
std::string_view format_service_name(std::string_view service) noexcept;

/// トースト通知用 XML 文字列を組み立てる
std::string build_toast_xml(
    std::string_view title,
    std::string_view service,
    std::string_view meeting_url,
    int64_t minutes_left);

/// 16bit PCM WAV データの音量をインプレースで調整する
void boost_wav_in_place(std::vector<uint8_t>& data, uint32_t volume_percent);

/// Windows 標準 WAV ファイルを指定音量で再生する
void play_sound(std::string_view sound_type, uint32_t sound_volume, bool wait = false);

/// 会議・予定のトースト通知を Windows ネイティブで表示する
bool show_meeting_toast(
    std::string_view title,
    std::string_view service,
    std::string_view meeting_url,
    int64_t minutes_left,
    std::string_view sound_type,
    uint32_t sound_volume,
    bool wait_sound = false);

} // namespace mp
