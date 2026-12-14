#pragma once

#include "json.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace mp {

/// Google アカウント連携情報
struct Account {
    std::string email;
    std::string refresh_token;

    bool operator==(const Account&) const = default;
};

/// 予定種別ごとの通知ルール
struct NotifyRule {
    bool enabled = true;
    int64_t minutes_before = 1;
    std::string_view sound_type = "calendar";
    uint32_t sound_volume = 200;
};

/// アプリケーション設定
struct AppConfig {
    std::string client_id;
    std::string client_secret;
    std::vector<Account> accounts;

    // オンライン会議の通知設定
    bool meeting_enabled = true;
    uint32_t notify_minutes_before = 1;
    std::string sound_type = "calendar";
    uint32_t sound_volume = 200;

    // 通常の予定の通知設定
    bool event_enabled = true;
    uint32_t event_notify_minutes_before = 1;
    std::string event_sound_type = "calendar";
    uint32_t event_sound_volume = 200;

    bool operator==(const AppConfig&) const = default;

    /// 設定ファイルのパスを返す（create_dir=true 時のみ保存先ディレクトリを作成）
    static std::wstring file_path(bool create_dir = false);

    /// ディスクから設定を読み込む（未作成時はデフォルト値）
    static AppConfig load();

    /// JSON 値から設定を復元する
    static AppConfig from_json(const JsonValue& root);

    /// 設定を JSON 値へ変換する
    JsonValue to_json() const;

    /// 設定をディスクへ保存する
    bool save() const;

    /// 予定種別に応じた通知ルールを返す
    NotifyRule rule_for(bool is_online) const noexcept;

    /// 連携アカウントを追加または更新して保存する
    void add_or_update_account(std::string email, std::string refresh_token);

    /// 連携アカウントを削除して保存する
    void remove_account(std::string_view email);

    /// OAuth クライアントとアカウントが設定済みか判定する
    bool is_configured() const noexcept {
        return !client_id.empty() && !accounts.empty();
    }
};

/// Windows スタートアップ自動起動を設定する
bool set_startup(bool enable);

/// Windows スタートアップ自動起動が有効か判定する
bool is_startup_enabled();

} // namespace mp
