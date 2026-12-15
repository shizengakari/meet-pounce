#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace mp {

/// 通知サウンドのファイル名を取得
std::string_view resolve_sound_file(std::string_view sound_type) noexcept;

/// 残り時間に応じた表示文言を生成
std::string format_time_text(int64_t minutes_left);

/// サービス短縮名を正式名称へ変換
std::string_view format_service_name(std::string_view service) noexcept;

/// トースト通知用 XML を構築
std::string build_toast_xml(
    std::string_view title,
    std::string_view service,
    std::string_view meeting_url,
    int64_t minutes_left);

/// 16bit PCM WAV の音量をインプレース調整
void boost_wav_in_place(std::vector<uint8_t>& data, uint32_t volume_percent);

/// Windows 標準 WAV を指定音量で再生
void play_sound(std::string_view sound_type, uint32_t sound_volume, bool wait = false);

/// 会議・予定のトースト通知を表示
bool show_meeting_toast(
    std::string_view title,
    std::string_view service,
    std::string_view meeting_url,
    int64_t minutes_left,
    std::string_view sound_type,
    uint32_t sound_volume,
    bool wait_sound = false);

} // namespace mp
