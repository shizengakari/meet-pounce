#include "calendar.hpp"
#include "common.hpp"
#include "config.hpp"
#include "http.hpp"
#include "notification.hpp"
#include "settings_server.hpp"
#include "tray.hpp"

#include <algorithm>
#include <atomic>
#include <thread>
#include <unordered_map>
#include <vector>

#include <shellapi.h>

namespace mp {
namespace {

constexpr int64_t kTokenTtlSec = 3000;
constexpr int64_t kEventCutoffSec = 120;
constexpr int64_t kSyncIntervalAcSec = 600;
constexpr int64_t kSyncIntervalBatterySec = 1800;

/// アカウント単位のトークン・ETag・予定キャッシュ
struct AccountCache {
    std::string access_token;
    int64_t token_obtained_at = 0;
    std::string etag;
    std::vector<MeetingEvent> events;
};

/// UI スレッドとワーカースレッド間で共有する制御状態
struct AppState {
    ScopedHandle wake_event;
    std::atomic<bool> sync_requested{true};
    std::atomic<bool> quit_requested{false};
};

/// ワーカーを即時起床して再同期を要求する
void trigger_sync(AppState& state) {
    state.sync_requested.store(true, std::memory_order_release);
    SetEvent(state.wake_event.get());
}

/// バックグラウンドで設定画面を開き、終了後に再同期とメモリ解放を行う
void open_settings_async(AppState& state) {
    std::thread([&state] {
        run_settings_server();
        trigger_sync(state);
        compact_heap();
    }).detach();
}

/// 1 アカウント分の予定を差分同期する
void sync_single_account(
    const HttpClient& client,
    const AppConfig& cfg,
    const Account& acc,
    AccountCache& cache,
    int64_t cutoff) {
    const int64_t now = now_unix();
    auto prune_cache = [&] {
        cache.events.erase(
            std::remove_if(cache.events.begin(), cache.events.end(),
                           [&](const MeetingEvent& e) { return e.start_time <= cutoff; }),
            cache.events.end());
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

    FetchResult res = fetch_today_events(client, cache.access_token, cache.etag);
    if (res.status == FetchStatus::Error) {
        auto new_tok = refresh_access_token(client, cfg.client_id, cfg.client_secret, acc.refresh_token);
        if (new_tok) {
            cache.access_token = std::move(*new_tok);
            cache.token_obtained_at = now_unix();
            res = fetch_today_events(client, cache.access_token);
        }
    }

    if (res.status == FetchStatus::Updated) {
        cache.etag = std::move(res.etag);
        cache.events = std::move(res.events);
    } else {
        prune_cache();
    }
}

/// カレンダー同期と通知スケジューリングを 1 スレッドで統合管理するループ
void scheduler_loop(AppState* state) {
    std::unordered_map<std::string, AccountCache> caches;
    std::unordered_map<std::string, int64_t> notified_ids;
    std::vector<MeetingEvent> all_events;
    AppConfig cfg = AppConfig::load();

    int last_date = local_date_key();
    int64_t last_sync_at = 0;
    int64_t next_sync_at = 0;

    while (!state->quit_requested.load(std::memory_order_acquire)) {
        const int64_t now = now_unix();
        const int today = local_date_key();
        const bool date_changed = (today != last_date);

        if (date_changed) {
            for (auto& [_, cache] : caches) {
                cache.etag.clear();
                cache.events.clear();
            }
            last_date = today;
        }

        // 電源切替時は前回の同期時刻基準で次回の同期間隔を再計算する
        if (last_sync_at > 0) {
            next_sync_at = last_sync_at + (is_on_battery() ? kSyncIntervalBatterySec : kSyncIntervalAcSec);
        }

        const bool sync_forced = state->sync_requested.exchange(false, std::memory_order_acq_rel);
        const bool active_monitoring = cfg.is_configured() && (cfg.meeting_enabled || cfg.event_enabled);

        if (sync_forced || date_changed || (active_monitoring && now >= next_sync_at)) {
            cfg = AppConfig::load();

            for (auto it = caches.begin(); it != caches.end();) {
                const bool exists = std::any_of(
                    cfg.accounts.begin(), cfg.accounts.end(),
                    [&](const Account& a) { return a.email == it->first; });
                it = exists ? std::next(it) : caches.erase(it);
            }

            all_events.clear();
            const int64_t cutoff = now - kEventCutoffSec;
            if (cfg.is_configured() && (cfg.meeting_enabled || cfg.event_enabled)) {
                HttpClient client;
                for (const auto& acc : cfg.accounts) {
                    auto& cache = caches[acc.email];
                    sync_single_account(client, cfg, acc, cache, cutoff);

                    for (const auto& ev : cache.events) {
                        if (ev.has_meeting_url() ? cfg.meeting_enabled : cfg.event_enabled) {
                            all_events.push_back(ev);
                        }
                    }
                }

                std::sort(all_events.begin(), all_events.end(), [](const MeetingEvent& a, const MeetingEvent& b) {
                    return a.start_time != b.start_time ? a.start_time < b.start_time : a.id < b.id;
                });
                all_events.erase(
                    std::unique(all_events.begin(), all_events.end(), [](const MeetingEvent& a, const MeetingEvent& b) {
                        return a.id == b.id || (a.start_time == b.start_time && a.title == b.title);
                    }),
                    all_events.end());
            }

            last_sync_at = now_unix();
            next_sync_at = last_sync_at + (is_on_battery() ? kSyncIntervalBatterySec : kSyncIntervalAcSec);
            compact_heap();
        }

        const int64_t check_now = now_unix();
        const int64_t cutoff = check_now - kEventCutoffSec;

        for (auto it = notified_ids.begin(); it != notified_ids.end();) {
            it = (it->second <= cutoff) ? notified_ids.erase(it) : std::next(it);
        }
        all_events.erase(
            std::remove_if(all_events.begin(), all_events.end(), [&](const MeetingEvent& m) {
                return notified_ids.contains(m.id) || m.start_time <= cutoff;
            }),
            all_events.end());
        if (all_events.empty()) all_events.shrink_to_fit();

        const MeetingEvent* next_event = nullptr;
        NotifyRule next_rule{};
        int64_t next_trigger = 0;

        for (const auto& ev : all_events) {
            const NotifyRule rule = cfg.rule_for(ev.has_meeting_url());
            if (!rule.enabled) continue;
            const int64_t trigger = ev.start_time - rule.minutes_before * 60;
            if (!next_event || trigger < next_trigger) {
                next_event = &ev;
                next_rule = rule;
                next_trigger = trigger;
            }
        }

        if (next_event && next_trigger <= check_now) {
            notified_ids[next_event->id] = next_event->start_time;
            show_meeting_toast(
                next_event->title,
                next_event->service_type,
                next_event->meeting_url,
                next_rule.minutes_before,
                next_rule.sound_type,
                next_rule.sound_volume);
            continue;
        }

        if (next_event) {
            update_tray_tooltip(
                "Meet Pounce - 次: " + format_local_hm(next_event->start_time) + " (" + next_event->title + ")");
        } else if (cfg.is_configured()) {
            update_tray_tooltip("Meet Pounce - 本日の残り予定なし");
        } else {
            update_tray_tooltip("Meet Pounce - 初期設定が必要です (右クリックで設定)");
        }

        // 未設定または通知が全て OFF のときは次の操作まで CPU を一切起こさない
        if (!cfg.is_configured() || (!cfg.meeting_enabled && !cfg.event_enabled)) {
            WaitForSingleObject(state->wake_event.get(), INFINITE);
            continue;
        }

        int64_t wait_sec = std::max<int64_t>(1, next_sync_at - check_now);
        if (next_event) {
            wait_sec = std::min(wait_sec, std::max<int64_t>(1, next_trigger - check_now));
        }

        const DWORD wait_ms = static_cast<DWORD>(std::min<int64_t>(wait_sec * 1000, 3600000LL));
        WaitForSingleObject(state->wake_event.get(), wait_ms);
    }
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
    const bool is_test = argv && mp::has_cli_flag(argc, argv, L"--test");
    const bool is_settings = argv && (mp::has_cli_flag(argc, argv, L"--settings") ||
                                      mp::has_cli_flag(argc, argv, L"--config"));
    if (argv) LocalFree(argv);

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
        case mp::TrayCommand::PowerResume:
            mp::trigger_sync(state);
            break;
        case mp::TrayCommand::PowerModeChanged:
            SetEvent(state.wake_event.get());
            break;
        case mp::TrayCommand::TestToast: {
            const mp::AppConfig cfg = mp::AppConfig::load();
            mp::show_meeting_toast(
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
