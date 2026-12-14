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

/// Windows に通知アプリ情報を一度だけ登録する（登録済みなら書き込みを行わない）
void ensure_app_registered() {
    static std::once_flag once;
    std::call_once(once, [] {
        reg_set_sz(L"Software\\Classes\\AppUserModelId\\MeetPounce", L"DisplayName", kAppDisplayName);
        reg_set_dword(L"Software\\Microsoft\\Windows\\CurrentVersion\\Notifications\\Settings\\MeetPounce", L"ShowInActionCenter", 1);
        reg_set_dword(L"Software\\Microsoft\\Windows\\CurrentVersion\\Notifications\\Settings\\MeetPounce", L"Enabled", 1);
    });
}

uint32_t read_u32_le(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

int16_t read_i16_le(const uint8_t* p) noexcept {
    return static_cast<int16_t>(static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8));
}

void write_i16_le(uint8_t* p, int16_t v) noexcept {
    const auto u = static_cast<uint16_t>(v);
    p[0] = static_cast<uint8_t>(u & 0xFF);
    p[1] = static_cast<uint8_t>(u >> 8);
}

/// 指定 WAV ファイルを同期再生してメモリを返却する
void play_sound_sync(std::wstring path, uint32_t sound_volume) {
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
    compact_heap();
}

/// トースト送信・WinRT キャッシュ解放・音声再生を 1 スレッド内で完結させる
bool show_toast_and_sound_sync(
    std::string xml,
    std::string sound_type,
    uint32_t sound_volume) {
    ensure_app_registered();

    bool ok = false;
    bool apartment_inited = false;
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        apartment_inited = true;
    } catch (...) {
        // 既に別モードで初期化済みの場合はそのまま利用する
    }

    try {
        using winrt::Windows::Data::Xml::Dom::XmlDocument;
        using winrt::Windows::UI::Notifications::ToastNotification;
        using winrt::Windows::UI::Notifications::ToastNotificationManager;

        XmlDocument doc;
        doc.LoadXml(to_wide(xml));

        ToastNotification toast(doc);
        auto notifier = ToastNotificationManager::CreateToastNotifier(kAppId);
        notifier.Show(toast);
        ok = true;
    } catch (...) {
        ok = false;
    }

    // 送信直後に WinRT ファクトリキャッシュと未使用 COM DLL を即時解放する
    winrt::clear_factory_cache();
    CoFreeUnusedLibrariesEx(0, 0);
    if (apartment_inited) {
        winrt::uninit_apartment();
    }

    if (ok) {
        play_sound(sound_type, sound_volume, true);
    } else {
        compact_heap();
    }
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
    if (minutes_left <= 0) return "まもなく開始";
    return std::to_string(minutes_left) + "分後に開始";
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
    const std::string title_esc = escape_xml(title);
    const std::string service_esc = escape_xml(format_service_name(service));
    const std::string time_text = format_time_text(minutes_left);

    std::string xml;
    xml.reserve(320 + title_esc.size() + meeting_url.size());
    xml += "<toast scenario=\"reminder\"><visual><binding template=\"ToastGeneric\"><text>";
    xml += title_esc;
    xml += "</text><text>";
    xml += service_esc;
    xml += " ・ ";
    xml += time_text;
    xml += "</text></binding></visual><actions>";
    if (!meeting_url.empty()) {
        xml += "<action content=\"参加する\" activationType=\"protocol\" arguments=\"";
        xml += escape_xml(meeting_url);
        xml += "\" />";
    }
    xml += "</actions><audio silent=\"true\" /></toast>";
    return xml;
}

void boost_wav_in_place(std::vector<uint8_t>& data, uint32_t volume_percent) {
    if (data.size() < 44 || std::memcmp(data.data(), "RIFF", 4) != 0 ||
        std::memcmp(data.data() + 8, "WAVE", 4) != 0) {
        return;
    }

    size_t start = 0;
    size_t end = 0;
    size_t idx = 12;
    while (idx + 8 <= data.size()) {
        const size_t size = read_u32_le(data.data() + idx + 4);
        if (std::memcmp(data.data() + idx, "data", 4) == 0) {
            start = idx + 8;
            end = (size <= data.size() - start) ? (start + size) : data.size();
            break;
        }
        if (size > data.size() - (idx + 8)) break;
        idx += 8 + size;
    }
    if (start == 0 || start + 2 > end) return;

    int32_t max_peak = 0;
    for (size_t i = start; i + 2 <= end; i += 2) {
        const int32_t s = read_i16_le(data.data() + i);
        const int32_t abs_s = (s == -32768) ? 32767 : std::abs(s);
        if (abs_s > max_peak) max_peak = abs_s;
    }
    if (max_peak == 0) return;

    const float norm_gain = std::max(31000.0f / static_cast<float>(max_peak), 1.0f);
    const uint32_t vol = std::min(volume_percent, 500u);
    float total_gain = 1.0f;
    if (vol <= 100) {
        total_gain = static_cast<float>(vol) / 100.0f;
    } else if (vol <= 200) {
        const float t = static_cast<float>(vol - 100) / 100.0f;
        total_gain = 1.0f + (norm_gain - 1.0f) * t;
    } else {
        const float t = static_cast<float>(vol - 200) / 100.0f;
        total_gain = norm_gain * (1.0f + 0.5f * t);
    }

    for (size_t i = start; i + 2 <= end; i += 2) {
        float val = static_cast<float>(read_i16_le(data.data() + i)) * total_gain;
        if (total_gain > norm_gain) {
            const float x = val / 32768.0f;
            const float abs_x = std::fabs(x);
            if (abs_x > 0.85f) {
                const float excess = abs_x - 0.85f;
                const float sign = (x < 0.0f) ? -1.0f : 1.0f;
                val = sign * (0.85f + 0.14f * (excess / (1.0f + excess))) * 32768.0f;
            }
        }
        val = std::clamp(val, -31000.0f, 31000.0f);
        write_i16_le(data.data() + i, static_cast<int16_t>(val));
    }
}

void play_sound(std::string_view sound_type, uint32_t sound_volume, bool wait) {
    if (sound_volume == 0) {
        compact_heap();
        return;
    }
    const std::string_view file_name = resolve_sound_file(sound_type);
    if (file_name.empty()) {
        compact_heap();
        return;
    }

    std::wstring path = L"C:\\Windows\\Media\\";
    path += to_wide(file_name);

    if (wait) {
        play_sound_sync(std::move(path), sound_volume);
    } else {
        std::thread(play_sound_sync, std::move(path), sound_volume).detach();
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
