#include "notification.hpp"

#include "common.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <thread>

#include <mmsystem.h>
#include <objbase.h>
#include <winrt/Windows.Data.Xml.Dom.h>
#include <winrt/Windows.UI.Notifications.h>

namespace mp {
namespace {

constexpr wchar_t kAppId[] = L"MeetPounce";
constexpr wchar_t kAppDisplayName[] = L"Meet Pounce";
constexpr wchar_t kNotifyRegKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Notifications\\Settings\\MeetPounce";

// 通知用 AppUserModelId を一度だけ登録
void ensure_app_registered() {
    static std::once_flag once;
    std::call_once(once, [] {
        reg_set_sz(L"Software\\Classes\\AppUserModelId\\MeetPounce", L"DisplayName", kAppDisplayName);
        reg_set_dword(kNotifyRegKey, L"ShowInActionCenter", 1);
        reg_set_dword(kNotifyRegKey, L"Enabled", 1);
    });
}

// Windows 標準 WAV を指定音量で同期再生
void play_sound_sync(std::string_view sound_type, uint32_t sound_volume) {
    const std::string_view file = (sound_volume > 0) ? resolve_sound_file(sound_type) : std::string_view{};
    if (!file.empty()) {
        const std::wstring path = L"C:\\Windows\\Media\\" + to_wide(file);
        if (sound_volume != 100) {
            if (auto wav = read_file_bytes(path)) {
                boost_wav_in_place(*wav, sound_volume);
                PlaySoundW(reinterpret_cast<LPCWSTR>(wav->data()), nullptr, SND_SYNC | SND_MEMORY);
                wav->clear();
                wav->shrink_to_fit();
                compact_heap();
                return;
            }
        }
        PlaySoundW(path.c_str(), nullptr, SND_SYNC | SND_FILENAME);
    }
    compact_heap();
}

// トースト送信と音声再生を実行し COM リソースを即時解放
bool show_toast_and_sound_sync(std::string xml, std::string sound_type, uint32_t sound_volume) {
    ensure_app_registered();

    bool ok = false;
    bool inited = false;
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        inited = true;
    } catch (...) {
    }

    try {
        winrt::Windows::Data::Xml::Dom::XmlDocument doc;
        doc.LoadXml(to_wide(xml));
        winrt::Windows::UI::Notifications::ToastNotification toast(doc);
        winrt::Windows::UI::Notifications::ToastNotificationManager::CreateToastNotifier(kAppId).Show(toast);
        ok = true;
    } catch (...) {
    }

    winrt::clear_factory_cache();
    CoFreeUnusedLibrariesEx(0, 0);
    if (inited) winrt::uninit_apartment();

    if (ok) play_sound_sync(sound_type, sound_volume);
    else compact_heap();
    return ok;
}

} // namespace

std::string_view resolve_sound_file(std::string_view sound_type) noexcept {
    if (sound_type == "silent") return {};
    if (sound_type == "chimes") return "chimes.wav";
    if (sound_type == "ring") return "Ring01.wav";
    if (sound_type == "alarm") return "Alarm01.wav";
    if (sound_type == "generic") return "Windows Notify System Generic.wav";
    return "Windows Notify Calendar.wav";
}

std::string format_time_text(int64_t minutes_left) {
    return (minutes_left <= 0) ? "まもなく開始" : (std::to_string(minutes_left) + "分後に開始");
}

std::string_view format_service_name(std::string_view service) noexcept {
    if (service == "Meet") return "Google Meet";
    if (service == "Zoom") return "Zoom";
    if (service == "Teams") return "Microsoft Teams";
    if (service == "Webex") return "Cisco Webex";
    return service;
}

std::string build_toast_xml(
    std::string_view title,
    std::string_view service,
    std::string_view meeting_url,
    int64_t minutes_left) {
    std::string xml = "<toast scenario=\"reminder\"><visual><binding template=\"ToastGeneric\"><text>" +
                      escape_xml(title) + "</text><text>" +
                      escape_xml(format_service_name(service)) + " ・ " + format_time_text(minutes_left) +
                      "</text></binding></visual><actions>";
    if (!meeting_url.empty()) {
        xml += "<action content=\"参加する\" activationType=\"protocol\" arguments=\"" +
               escape_xml(meeting_url) + "\" />";
    }
    xml += "</actions><audio silent=\"true\" /></toast>";
    return xml;
}

void boost_wav_in_place(std::vector<uint8_t>& data, uint32_t volume_percent) {
    if (data.size() < 44 || std::memcmp(data.data(), "RIFF", 4) != 0 ||
        std::memcmp(data.data() + 8, "WAVE", 4) != 0) {
        return;
    }

    size_t start = 0, end = 0;
    for (size_t idx = 12; idx + 8 <= data.size();) {
        uint32_t chunk_size = 0;
        std::memcpy(&chunk_size, data.data() + idx + 4, sizeof(chunk_size));
        if (std::memcmp(data.data() + idx, "data", 4) == 0) {
            start = idx + 8;
            end = std::min(data.size(), start + static_cast<size_t>(chunk_size));
            break;
        }
        if (chunk_size > data.size() - (idx + 8)) break;
        idx += 8 + chunk_size;
    }
    if (start == 0 || start + 2 > end) return;

    auto get_i16 = [&](size_t pos) {
        int16_t s = 0;
        std::memcpy(&s, data.data() + pos, sizeof(s));
        return s;
    };

    int32_t peak = 0;
    for (size_t i = start; i + 2 <= end; i += 2) {
        const int32_t s = get_i16(i);
        peak = std::max(peak, s == -32768 ? 32767 : std::abs(s));
    }
    if (peak == 0) return;

    const float norm = std::max(31000.0f / static_cast<float>(peak), 1.0f);
    const float vol = static_cast<float>(std::min(volume_percent, 500u));
    float gain = vol / 100.0f;
    if (vol > 200.0f) gain = norm * (1.0f + 0.5f * (vol - 200.0f) / 100.0f);
    else if (vol > 100.0f) gain = 1.0f + (norm - 1.0f) * (vol - 100.0f) / 100.0f;

    for (size_t i = start; i + 2 <= end; i += 2) {
        float val = static_cast<float>(get_i16(i)) * gain;
        if (gain > norm) {
            const float x = val / 32768.0f;
            if (const float ax = std::fabs(x); ax > 0.85f) {
                const float ex = ax - 0.85f;
                val = std::copysign(0.85f + 0.14f * (ex / (1.0f + ex)), x) * 32768.0f;
            }
        }
        const auto out = static_cast<int16_t>(std::clamp(val, -31000.0f, 31000.0f));
        std::memcpy(data.data() + i, &out, sizeof(out));
    }
}

bool show_meeting_toast(
    std::string_view title,
    std::string_view service,
    std::string_view meeting_url,
    int64_t minutes_left,
    std::string_view sound_type,
    uint32_t sound_volume,
    bool wait_sound) {
    std::string xml = build_toast_xml(title, service, meeting_url, minutes_left);
    if (wait_sound) {
        return show_toast_and_sound_sync(std::move(xml), std::string(sound_type), sound_volume);
    }
    std::thread(show_toast_and_sound_sync, std::move(xml), std::string(sound_type), sound_volume).detach();
    return true;
}

} // namespace mp
