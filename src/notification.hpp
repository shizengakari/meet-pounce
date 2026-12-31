#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace mp {

// 通知文言・サウンド名・トースト XML の構築
std::string_view resolve_sound_file(std::string_view sound_type) noexcept;
std::string format_time_text(int64_t minutes_left);
std::string_view format_service_name(std::string_view service) noexcept;
std::string build_toast_xml(
    std::string_view title,
    std::string_view service,
    std::string_view meeting_url,
    int64_t minutes_left);

// 16bit PCM WAV の音量をインプレース調整
void boost_wav_in_place(std::vector<uint8_t>& data, uint32_t volume_percent);

// 会議・予定のトースト通知とサウンド再生
bool show_meeting_toast(
    std::string_view title,
    std::string_view service,
    std::string_view meeting_url,
    int64_t minutes_left,
    std::string_view sound_type,
    uint32_t sound_volume,
    bool wait_sound = false);

} // namespace mp
