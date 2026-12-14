#include "calendar.hpp"
#include "common.hpp"
#include "config.hpp"
#include "http.hpp"
#include "json.hpp"
#include "notification.hpp"
#include "settings_server.hpp"
#include "tray.hpp"

#include <algorithm>
#include <atomic>
#include <thread>
#include <vector>

#include <shellapi.h>

namespace mp {
namespace {

constexpr int64_t kTokenTtlSec = 3000;
constexpr int64_t kEventCutoffSec = 120;
constexpr int64_t kSoonThresholdSec = 30 * 60;

/// アカウント単位の最小キャッシュ（直近 6 時間ウィンドウ分のみ保持）
struct AccountCache {
    std::string email;
    std::string access_token;
    int64_t token_obtained_at = 0;
    std::string etag;
    std::vector<MeetingEvent> events;
};

/// 通知済みイベントの軽量記録（文字列を持たずハッシュのみ保持）
struct NotifiedEntry {
    uint64_t id_hash = 0;
    uint64_t dedup_hash = 0;
    int64_t start_time = 0;
};

/// UI スレッドとワーカースレッド間で共有する制御状態
struct AppState {
    ScopedHandle wake_event;
    std::atomic<bool> sync_requested{true};
    std::atomic<bool> reload_config{true};
    std::atomic<bool> quit_requested{false};
    std::atomic<bool> settings_open{false};
};

/// ワーカーを即時起床して同期を要求する
void trigger_sync(AppState& state, bool reload_cfg) {
    if (reload_cfg) state.reload_config.store(true, std::memory_order_release);
    state.sync_requested.store(true, std::memory_order_release);
    SetEvent(state.wake_event.get());
}

/// 通知処理を短命子プロセス（--notify）へ委譲し、常駐側に WinRT/音声 DLL を載せない
void launch_notify(
    std::string_view title,
    std::string_view service,
    std::string_view meeting_url,
    int64_t minutes_left,
    std::string_view sound_type,
    uint32_t sound_volume) {
    const JsonValue payload = JsonValue::Object{
        {"title", std::string(title)},
        {"service", std::string(service)},
        {"url", std::string(meeting_url)},
        {"mins", minutes_left},
        {"sound", std::string(sound_type)},
        {"vol", sound_volume},
    };
    spawn_self(L"--notify", dump_json(payload, 0), false);
}

/// 設定画面を短命子プロセス（--settings）で開き、終了後に設定を再読込・再同期する
void open_settings_async(AppState& state) {
    bool expected = false;
    if (!state.settings_open.compare_exchange_strong(expected, true)) {
        // 既に起動中なら既存サーバーの URL をブラウザで開かせる
        spawn_self(L"--settings", {}, false);
        return;
    }

    std::thread([&state] {
        spawn_self(L"--settings", {}, true);
        state.settings_open.store(false, std::memory_order_release);
        trigger_sync(state, true);
    }).detach();
}

/// 予定の近さと電源状態から最適な次回同期間隔（秒）を算出する
int64_t compute_sync_interval_sec(bool on_battery, bool has_next_event, int64_t sec_to_next) noexcept {
    if (!has_next_event) {
        return on_battery ? 3600 : 1800; // 予定なし: AC 30分 / バッテリー 60分
    }
    if (sec_to_next <= kSoonThresholdSec) {
        return on_battery ? 900 : 600;   // 30分以内: AC 10分 / バッテリー 15分
    }
    return on_battery ? 1800 : 900;      // それ以外: AC 15分 / バッテリー 30分
}

/// 1 アカウント分の 6 時間ウィンドウ予定を差分同期する
void sync_single_account(
    const HttpClient& client,
    const AppConfig& cfg,
    const Account& acc,
    AccountCache& cache,
    int64_t window_start,
    int64_t window_end,
    int64_t cutoff) {
    const int64_t now = now_unix();
    auto prune_cache = [&] {
        cache.events.erase(
            std::remove_if(cache.events.begin(), cache.events.end(),
                           [&](const MeetingEvent& e) { return e.start_time <= cutoff; }),
            cache.events.end());
        if (cache.events.empty()) cache.events.shrink_to_fit();
    };

    if (cache.access_token.empty() || (now - cache.token_obtained_at) >= kTokenTtlSec) {
        auto tok = refresh_access_token(client, cfg.client_id, cfg.client_secret, acc.refresh_token);
        if (!tok) {
            prune_cache();
            return;
        }
        cache.access_token = std::move(*tok);
        cache.token_obtained_at = now;
    }

    FetchResult res = fetch_window_events(client, cache.access_token, window_start, window_end, cache.etag);

    // 401（トークン失効）時のみ再取得してリトライし、オフライン時は無駄な通信を行わない
    if (res.status == FetchStatus::AuthError) {
        if (auto new_tok = refresh_access_token(client, cfg.client_id, cfg.client_secret, acc.refresh_token)) {
            cache.access_token = std::move(*new_tok);
            cache.token_obtained_at = now_unix();
            res = fetch_window_events(client, cache.access_token, window_start, window_end);
        }
    }

    if (res.status == FetchStatus::Updated) {
        cache.etag = std::move(res.etag);
        cache.events = std::move(res.events);
        cache.events.shrink_to_fit();
    } else {
        prune_cache();
    }
}

/// アカウント別キャッシュから指定メールのエントリを取得・作成する
AccountCache& get_or_create_cache(std::vector<AccountCache>& caches, const std::string& email) {
    for (auto& c : caches) {
        if (c.email == email) return c;
    }
    caches.push_back({email, {}, 0, {}, {}});
    return caches.back();
}

/// 通知済みか判定する（ID または同一時刻＋タイトルで重複抑止）
bool is_notified(const std::vector<NotifiedEntry>& notified, const MeetingEvent& ev) noexcept {
    for (const auto& n : notified) {
        if (n.id_hash == ev.id_hash || n.dedup_hash == ev.dedup_hash) return true;
    }
    return false;
}

/// 同期と通知スケジューリングを 1 スレッド・最小メモリで実行するループ
void scheduler_loop(AppState* state) {
    std::vector<AccountCache> caches;
    std::vector<NotifiedEntry> notified;
    AppConfig cfg = AppConfig::load();

    int64_t last_window_start = -1;
    int64_t last_sync_at = 0;
    int64_t next_sync_at = 0;
    bool has_upcoming = false;
    int64_t next_event_start = 0;

    while (!state->quit_requested.load(std::memory_order_acquire)) {
        const int64_t now = now_unix();
        const auto [win_start, win_end] = compute_sync_window(now);
        const bool window_shifted = (last_window_start != -1 && win_start != last_window_start);

        if (window_shifted) {
            for (auto& c : caches) c.etag.clear();
        }

        if (last_sync_at > 0) {
            const int64_t sec_to_next = has_upcoming ? std::max<int64_t>(0, next_event_start - now) : 0;
            next_sync_at = last_sync_at + compute_sync_interval_sec(is_on_battery(), has_upcoming, sec_to_next);
        }

        const bool sync_forced = state->sync_requested.exchange(false, std::memory_order_acq_rel);
        const bool reload_cfg = state->reload_config.exchange(false, std::memory_order_acq_rel);
        const bool active_monitoring = cfg.is_configured() && (cfg.meeting_enabled || cfg.event_enabled);

        if (reload_cfg) {
            cfg = AppConfig::load();
        }

        if (sync_forced || window_shifted || (active_monitoring && now >= next_sync_at)) {
            caches.erase(
                std::remove_if(caches.begin(), caches.end(), [&](const AccountCache& c) {
                    return std::none_of(cfg.accounts.begin(), cfg.accounts.end(),
                                        [&](const Account& a) { return a.email == c.email; });
                }),
                caches.end());

            const int64_t cutoff = now - kEventCutoffSec;
            if (cfg.is_configured() && (cfg.meeting_enabled || cfg.event_enabled)) {
                HttpClient client;
                for (const auto& acc : cfg.accounts) {
                    auto& cache = get_or_create_cache(caches, acc.email);
                    sync_single_account(client, cfg, acc, cache, win_start, win_end, cutoff);
                }
            } else {
                for (auto& c : caches) {
                    c.events.clear();
                    c.events.shrink_to_fit();
                }
            }

            last_window_start = win_start;
            last_sync_at = now_unix();
            compact_heap();
        }

        const int64_t check_now = now_unix();
        const int64_t cutoff = check_now - kEventCutoffSec;

        notified.erase(
            std::remove_if(notified.begin(), notified.end(),
                           [&](const NotifiedEntry& n) { return n.start_time <= cutoff; }),
            notified.end());
        if (notified.empty()) notified.shrink_to_fit();

        // 重複コピーを作らずキャッシュを直接走査して最短の通知対象を求める
        const MeetingEvent* next_event = nullptr;
        NotifyRule next_rule{};
        int64_t next_trigger = 0;

        for (auto& cache : caches) {
            cache.events.erase(
                std::remove_if(cache.events.begin(), cache.events.end(), [&](const MeetingEvent& ev) {
                    return ev.start_time <= cutoff || is_notified(notified, ev);
                }),
                cache.events.end());
            if (cache.events.empty()) cache.events.shrink_to_fit();

            for (const auto& ev : cache.events) {
                const NotifyRule rule = cfg.rule_for(ev.has_meeting_url());
                if (!rule.enabled) continue;
                const int64_t trigger = ev.start_time - rule.minutes_before * 60;
                if (!next_event || trigger < next_trigger) {
                    next_event = &ev;
                    next_rule = rule;
                    next_trigger = trigger;
                }
            }
        }

        if (next_event && next_trigger <= check_now) {
            notified.push_back({next_event->id_hash, next_event->dedup_hash, next_event->start_time});
            launch_notify(
                next_event->title,
                next_event->service_type,
                next_event->meeting_url,
                next_rule.minutes_before,
                next_rule.sound_type,
                next_rule.sound_volume);
            continue;
        }

        has_upcoming = (next_event != nullptr);
        next_event_start = has_upcoming ? next_event->start_time : 0;

        if (next_event) {
            update_tray_tooltip(
                "Meet Pounce - 次: " + format_local_hm(next_event->start_time) + " (" + next_event->title + ")");
        } else if (cfg.is_configured()) {
            update_tray_tooltip("Meet Pounce - 直近の予定なし");
        } else {
            update_tray_tooltip("Meet Pounce - 初期設定が必要です (右クリックで設定)");
        }

        if (!cfg.is_configured() || (!cfg.meeting_enabled && !cfg.event_enabled)) {
            WaitForSingleObject(state->wake_event.get(), INFINITE);
            continue;
        }

        const int64_t sec_to_next = has_upcoming ? std::max<int64_t>(0, next_event_start - check_now) : 0;
        next_sync_at = last_sync_at + compute_sync_interval_sec(is_on_battery(), has_upcoming, sec_to_next);

        int64_t wait_sec = std::max<int64_t>(1, next_sync_at - check_now);
        if (next_event) {
            wait_sec = std::min(wait_sec, std::max<int64_t>(1, next_trigger - check_now));
        }

        const DWORD wait_ms = static_cast<DWORD>(std::min<int64_t>(wait_sec * 1000, 3600000LL));
        WaitForSingleObject(state->wake_event.get(), wait_ms);
    }
}

/// 標準入力の JSON ペイロードから通知を実行する（--notify 短命子プロセス用）
int run_notify_worker() {
    auto json = parse_json(read_stdin_utf8());
    if (!json || !json->is_object()) return 1;

    const std::string title = json->get_string("title");
    const std::string service = json->get_string("service", "予定");
    const std::string url = json->get_string("url");
    const int64_t mins = static_cast<int64_t>(json->get_u32("mins", 1));
    const std::string sound = json->get_string("sound", "calendar");
    const uint32_t vol = json->get_u32("vol", 200);

    show_meeting_toast(title, service, url, mins, sound, vol, true);
    return 0;
}

/// コマンドライン引数に指定オプションが含まれるか判定する
bool has_cli_flag(int argc, LPWSTR* argv, const wchar_t* flag) {
    for (int i = 1; i < argc; ++i) {
        if (std::wcscmp(argv[i], flag) == 0) return true;
    }
    return false;
}

} // namespace
} // namespace mp

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    const bool is_notify = argv && mp::has_cli_flag(argc, argv, L"--notify");
    const bool is_test = argv && mp::has_cli_flag(argc, argv, L"--test");
    const bool is_settings = argv && (mp::has_cli_flag(argc, argv, L"--settings") ||
                                      mp::has_cli_flag(argc, argv, L"--config"));
    if (argv) LocalFree(argv);

    if (is_notify) {
        return mp::run_notify_worker();
    }

    if (is_test) {
        const mp::AppConfig cfg = mp::AppConfig::load();
        mp::show_meeting_toast(
            "開発定例ミーティング", "Meet", "https://meet.google.com",
            1, cfg.sound_type, cfg.sound_volume, true);
        return 0;
    }

    if (is_settings) {
        mp::run_settings_server();
        return 0;
    }

    mp::disable_ime_for_process();

    mp::ScopedHandle instance_lock = mp::acquire_single_instance_lock();
    if (!instance_lock) return 0;

    mp::enable_efficiency_mode();

    mp::AppState state;
    state.wake_event.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!state.wake_event) return 1;

    if (!mp::AppConfig::load().is_configured()) {
        mp::open_settings_async(state);
    }

    std::thread worker(mp::scheduler_loop, &state);

    const int exit_code = mp::run_tray_loop([&](mp::TrayCommand cmd) {
        switch (cmd) {
        case mp::TrayCommand::OpenSettings:
            mp::open_settings_async(state);
            break;
        case mp::TrayCommand::SyncNow:
            mp::trigger_sync(state, true);
            break;
        case mp::TrayCommand::PowerResume:
            mp::trigger_sync(state, false);
            break;
        case mp::TrayCommand::PowerModeChanged:
            SetEvent(state.wake_event.get());
            break;
        case mp::TrayCommand::TestToast: {
            const mp::AppConfig cfg = mp::AppConfig::load();
            mp::launch_notify(
                "通知テストミーティング", "Meet", "https://meet.google.com",
                1, cfg.sound_type, cfg.sound_volume);
            break;
        }
        case mp::TrayCommand::Quit:
            state.quit_requested.store(true, std::memory_order_release);
            SetEvent(state.wake_event.get());
            break;
        }
    });

    state.quit_requested.store(true, std::memory_order_release);
    SetEvent(state.wake_event.get());
    if (worker.joinable()) worker.join();
    return exit_code;
}
