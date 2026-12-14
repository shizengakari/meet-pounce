#include "config.hpp"

#include "common.hpp"

#include <algorithm>

namespace mp {
namespace {

constexpr wchar_t kRunSubkey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kAppRegName[] = L"MeetPounce";

} // namespace

std::wstring AppConfig::file_path(bool create_dir) {
    wchar_t appdata[MAX_PATH]{};
    const DWORD len = GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        std::wstring dir(appdata, len);
        dir += L"\\meetpounce\\meet-pounce\\config";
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
                auto email = item.get_string("email");
                auto token = item.get_string("refresh_token");
                if (!email.empty()) {
                    cfg.accounts.push_back({std::move(email), std::move(token)});
                }
            }
        }
    }

    cfg.meeting_enabled = root.get_bool("meeting_enabled", true);
    cfg.notify_minutes_before = root.get_u32("notify_minutes_before", 1);
    cfg.sound_type = root.get_string("sound_type", "calendar");
    cfg.sound_volume = root.get_u32("sound_volume", 200);

    cfg.event_enabled = root.get_bool("event_enabled", true);
    cfg.event_notify_minutes_before = root.get_u32("event_notify_minutes_before", 1);
    cfg.event_sound_type = root.get_string("event_sound_type", "calendar");
    cfg.event_sound_volume = root.get_u32("event_sound_volume", 200);
    return cfg;
}

JsonValue AppConfig::to_json() const {
    JsonValue::Array accs;
    accs.reserve(accounts.size());
    for (const auto& a : accounts) {
        accs.emplace_back(JsonValue::Object{
            {"email", a.email},
            {"refresh_token", a.refresh_token},
        });
    }

    return JsonValue::Object{
        {"client_id", client_id},
        {"client_secret", client_secret},
        {"accounts", std::move(accs)},
        {"meeting_enabled", meeting_enabled},
        {"notify_minutes_before", notify_minutes_before},
        {"sound_type", sound_type},
        {"sound_volume", sound_volume},
        {"event_enabled", event_enabled},
        {"event_notify_minutes_before", event_notify_minutes_before},
        {"event_sound_type", event_sound_type},
        {"event_sound_volume", event_sound_volume},
    };
}

AppConfig AppConfig::load() {
    auto bytes = read_file_bytes(file_path());
    if (!bytes) return {};

    std::string_view text(reinterpret_cast<const char*>(bytes->data()), bytes->size());
    auto parsed = parse_json(text);
    return parsed ? from_json(*parsed) : AppConfig{};
}

bool AppConfig::save() const {
    return write_file_utf8(file_path(true), dump_json(to_json(), 2));
}

NotifyRule AppConfig::rule_for(bool is_online) const noexcept {
    if (is_online) {
        return {meeting_enabled, static_cast<int64_t>(notify_minutes_before), sound_type, sound_volume};
    }
    return {event_enabled, static_cast<int64_t>(event_notify_minutes_before), event_sound_type, event_sound_volume};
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
    accounts.erase(
        std::remove_if(accounts.begin(), accounts.end(), [&](const Account& a) { return a.email == email; }),
        accounts.end());
    save();
}

bool set_startup(bool enable) {
    if (enable) {
        wchar_t exe_path[MAX_PATH]{};
        const DWORD len = GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
        if (len == 0 || len >= MAX_PATH) return false;
        std::wstring value = L"\"";
        value.append(exe_path, len);
        value.push_back(L'"');
        return reg_set_sz(kRunSubkey, kAppRegName, value);
    }
    reg_delete_value(kRunSubkey, kAppRegName);
    return true;
}

bool is_startup_enabled() {
    return reg_value_exists(kRunSubkey, kAppRegName);
}

} // namespace mp
