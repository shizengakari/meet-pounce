#pragma once

#include "json.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace mp {

// Google アカウント連携情報
struct Account {
    std::string email;
    std::string refresh_token;
    bool operator==(const Account&) const = default;
};

// 予定種別ごとの通知ルール
struct NotifyRule {
    bool enabled = true;
    uint32_t minutes_before = 1;
    std::string sound_type = "calendar";
    uint32_t sound_volume = 200;
    bool operator==(const NotifyRule&) const = default;
};

// アプリケーション設定
struct AppConfig {
    std::string client_id;
    std::string client_secret;
    std::vector<Account> accounts;
    NotifyRule meeting;
    NotifyRule event;

    bool operator==(const AppConfig&) const = default;

    // 設定ファイルの読み書きと JSON 変換
    static std::wstring file_path(bool create_dir = false);
    static AppConfig load();
    static AppConfig from_json(const JsonValue& root);
    JsonValue to_json() const;
    bool save() const;

    // 予定種別に応じた通知ルールを取得
    const NotifyRule& rule_for(bool is_online) const noexcept {
        return is_online ? meeting : event;
    }

    // 連携アカウントの追加・更新・削除
    void add_or_update_account(std::string email, std::string refresh_token);
    void remove_account(std::string_view email);

    // 連携状態と監視有効性の判定
    bool is_configured() const noexcept { return !client_id.empty() && !accounts.empty(); }
    bool is_active() const noexcept { return is_configured() && (meeting.enabled || event.enabled); }
};

// スタートアップ自動起動の設定と状態確認
bool set_startup(bool enable);
bool is_startup_enabled();

} // namespace mp
