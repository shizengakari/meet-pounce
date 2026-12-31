#include "config.hpp"

#include "common.hpp"

namespace mp {
namespace {

constexpr wchar_t kRunSubkey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kAppRegName[] = L"MeetPounce";

} // namespace

std::wstring AppConfig::file_path(bool create_dir) {
    wchar_t appdata[MAX_PATH]{};
    const DWORD len = GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        std::wstring dir = std::wstring(appdata, len) + L"\\meetpounce\\meet-pounce\\config";
        if (create_dir) ensure_directory_tree(dir);
        return dir + L"\\config.json";
    }
    return L"config.json";
}

AppConfig AppConfig::from_json(const JsonValue& root) {
    AppConfig cfg;
    if (!root.is_object()) return cfg;

    cfg.client_id = root.get_string("client_id");
    cfg.client_secret = root.get_string("client_secret");

    if (const auto* accs = root.find("accounts")) {
        if (const auto* arr = accs->as_array()) {
            for (const auto& item : *arr) {
                if (auto email = item.get_string("email"); !email.empty()) {
                    cfg.accounts.push_back({std::move(email), item.get_string("refresh_token")});
                }
            }
        }
    }

    cfg.meeting = {
        root.get_bool("meeting_enabled", true),
        root.get_u32("notify_minutes_before", 1),
        root.get_string("sound_type", "calendar"),
        root.get_u32("sound_volume", 200),
    };
    cfg.event = {
        root.get_bool("event_enabled", true),
        root.get_u32("event_notify_minutes_before", 1),
        root.get_string("event_sound_type", "calendar"),
        root.get_u32("event_sound_volume", 200),
    };
    return cfg;
}

JsonValue AppConfig::to_json() const {
    JsonValue::Array accs;
    accs.reserve(accounts.size());
    for (const auto& a : accounts) {
        accs.emplace_back(JsonValue::Object{{"email", a.email}, {"refresh_token", a.refresh_token}});
    }

    return JsonValue::Object{
        {"client_id", client_id},
        {"client_secret", client_secret},
        {"accounts", std::move(accs)},
        {"meeting_enabled", meeting.enabled},
        {"notify_minutes_before", meeting.minutes_before},
        {"sound_type", meeting.sound_type},
        {"sound_volume", meeting.sound_volume},
        {"event_enabled", event.enabled},
        {"event_notify_minutes_before", event.minutes_before},
        {"event_sound_type", event.sound_type},
        {"event_sound_volume", event.sound_volume},
    };
}

AppConfig AppConfig::load() {
    auto bytes = read_file_bytes(file_path());
    if (!bytes) return {};
    auto parsed = parse_json({reinterpret_cast<const char*>(bytes->data()), bytes->size()});
    return parsed ? from_json(*parsed) : AppConfig{};
}

bool AppConfig::save() const {
    return write_file_utf8(file_path(true), dump_json(to_json(), 2));
}

void AppConfig::add_or_update_account(std::string email, std::string refresh_token) {
    for (auto& acc : accounts) {
        if (acc.email == email) {
            acc.refresh_token = std::move(refresh_token);
            save();
            return;
        }
    }
    accounts.push_back({std::move(email), std::move(refresh_token)});
    save();
}

void AppConfig::remove_account(std::string_view email) {
    std::erase_if(accounts, [&](const Account& a) { return a.email == email; });
    save();
}

bool set_startup(bool enable) {
    if (!enable) {
        reg_delete_value(kRunSubkey, kAppRegName);
        return true;
    }
    wchar_t exe[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return false;
    const std::wstring val = L"\"" + std::wstring(exe, len) + L"\"";
    return reg_set_sz(kRunSubkey, kAppRegName, val.c_str());
}

bool is_startup_enabled() {
    return reg_value_exists(kRunSubkey, kAppRegName);
}

} // namespace mp
