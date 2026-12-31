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
#include <cwchar>
#include <thread>
#include <vector>

#include <shellapi.h>

namespace mp {
namespace {

constexpr int64_t kTokenTtlSec = 3000;
constexpr int64_t kEventCutoffSec = 120;
constexpr int64_t kSoonThresholdSec = 30 * 60;
constexpr ULONG kCoalesceAcMs = 30000;
constexpr ULONG kCoalesceBatteryMs = 60000;

// アカウント単位のキャッシュ
struct AccountCache {
    std::string email;
    std::string access_token;
    int64_t token_obtained_at = 0;
    std::string etag;
    std::vector<MeetingEvent> events;
};

// 通知済みイベントのハッシュ記録
struct NotifiedEntry {
    uint64_t id_hash = 0;
    uint64_t dedup_hash = 0;
    int64_t start_time = 0;
};

// UI とワーカー間で共有する制御状態
struct AppState {
    ScopedHandle wake_event;
    std::atomic<bool> sync_requested{true};
    std::atomic<bool> reload_config{true};
    std::atomic<bool> reset_backoff{false};
    std::atomic<bool> display_on{true};
    std::atomic<bool> quit_requested{false};
    std::atomic<bool> settings_open{false};
};

// ワーカーを即時起床して同期を要求
void trigger_sync(AppState& state, bool reload_cfg) {
    if (reload_cfg) state.reload_config.store(true, std::memory_order_release);
    state.reset_backoff.store(true, std::memory_order_release);
    state.sync_requested.store(true, std::memory_order_release);
    SetEvent(state.wake_event.get());
}

// 通知処理を短命子プロセスへ委譲
void launch_notify(
    std::string_view title,
    std::string_view service,
    std::string_view url,
    const NotifyRule& rule) {
    const JsonValue payload = JsonValue::Object{
        {"title", std::string(title)},
        {"service", std::string(service)},
        {"url", std::string(url)},
        {"mins", rule.minutes_before},
        {"sound", rule.sound_type},
        {"vol", rule.sound_volume},
    };
    spawn_self(L"--notify", dump_json(payload, 0), false);
}

// 設定画面を短命子プロセスで起動
void open_settings_async(AppState& state) {
    bool expected = false;
    if (!state.settings_open.compare_exchange_strong(expected, true)) {
        spawn_self(L"--settings", {}, false);
        return;
    }
    std::thread([&state] {
        spawn_self(L"--settings", {}, true);
        state.settings_open.store(false, std::memory_order_release);
        trigger_sync(state, true);
    }).detach();
}

// 電源状態と予定の近さから同期間隔を算出
int64_t compute_sync_interval_sec(
    PowerState power,
    bool has_next_event,
    int64_t sec_to_next,
    uint32_t fail_streak) noexcept {
    // [AC / バッテリー / 節約機能] x [30分以内 / 予定あり / 予定なし] (秒)
    static constexpr int64_t kIntervals[3][3] = {
        {600, 900, 1800},
        {900, 1800, 3600},
        {1200, 2700, 5400},
    };
    const int mode = power.power_saver ? 2 : (power.on_battery ? 1 : 0);
    const int slot = !has_next_event ? 2 : (sec_to_next <= kSoonThresholdSec ? 0 : 1);
    int64_t base = kIntervals[mode][slot];

    if (fail_streak > 0) {
        const int64_t cap = power.power_saver ? 5400 : 3600;
        base = std::min(base << std::min(fail_streak, 2u), cap);
    }
    return base;
}

// 1 アカウント分の予定を差分同期
bool sync_single_account(
    const HttpClient& client,
    const AppConfig& cfg,
    const Account& acc,
    AccountCache& cache,
    int64_t win_start,
    int64_t win_end) {
    const int64_t now = now_unix();
    if (cache.access_token.empty() || (now - cache.token_obtained_at) >= kTokenTtlSec) {
        auto tok = refresh_access_token(client, cfg.client_id, cfg.client_secret, acc.refresh_token);
        if (!tok) return false;
        cache.access_token = std::move(*tok);
        cache.token_obtained_at = now;
    }

    FetchResult res = fetch_window_events(client, cache.access_token, win_start, win_end, cache.etag);
    // 401 時のみトークンを再取得しオフライン時は再試行しない
    if (res.status == FetchStatus::AuthError) {
        if (auto tok = refresh_access_token(client, cfg.client_id, cfg.client_secret, acc.refresh_token)) {
            cache.access_token = std::move(*tok);
            cache.token_obtained_at = now_unix();
            res = fetch_window_events(client, cache.access_token, win_start, win_end);
        }
    }

    if (res.status == FetchStatus::Updated) {
        cache.etag = std::move(res.etag);
        cache.events = std::move(res.events);
        cache.events.shrink_to_fit();
        return true;
    }
    return res.status == FetchStatus::Unchanged;
}

// コアレッシング対応タイマーまたはイベントで起床まで待機
void wait_for_next_event(HANDLE wake_event, HANDLE timer, int64_t wait_sec, ULONG tolerable_ms) {
    if (wait_sec < 0 || !timer) {
        if (timer) CancelWaitableTimer(timer);
        WaitForSingleObject(wake_event, INFINITE);
        return;
    }
    LARGE_INTEGER due{};
    due.QuadPart = -std::max<int64_t>(1, wait_sec) * 10000000LL;
    SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, tolerable_ms);

    HANDLE handles[2] = {wake_event, timer};
    WaitForMultipleObjects(2, handles, FALSE, INFINITE);
}

// 同期と通知スケジューリングの統合ループ
void scheduler_loop(AppState* state) {
    ScopedHandle timer(CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS));
    std::vector<AccountCache> caches;
    std::vector<NotifiedEntry> notified;
    AppConfig cfg = AppConfig::load();

    int64_t last_win_start = -1;
    int64_t last_sync_at = 0;
    int64_t next_event_start = 0;
    uint32_t fail_streak = 0;

    auto next_sync_due = [&](int64_t now, PowerState power) {
        if (last_sync_at == 0) return int64_t{0};
        const bool has_next = (next_event_start > 0);
        const int64_t sec_to_next = has_next ? std::max<int64_t>(0, next_event_start - now) : 0;
        return last_sync_at + compute_sync_interval_sec(power, has_next, sec_to_next, fail_streak);
    };

    while (!state->quit_requested.load(std::memory_order_acquire)) {
        const int64_t now = now_unix();
        const auto [win_start, win_end] = compute_sync_window(now);
        const bool win_shifted = (last_win_start != -1 && win_start != last_win_start);
        const bool screen_on = state->display_on.load(std::memory_order_acquire);

        if (win_shifted) {
            for (auto& c : caches) c.etag.clear();
        }
        if (state->reset_backoff.exchange(false, std::memory_order_acq_rel)) fail_streak = 0;
        if (state->reload_config.exchange(false, std::memory_order_acq_rel)) cfg = AppConfig::load();

        const bool active = cfg.is_active();
        const bool sync_forced = state->sync_requested.exchange(false, std::memory_order_acq_rel);
        const bool due_sync = active && screen_on && (win_shifted || now >= next_sync_due(now, query_power_state()));

        if (sync_forced || due_sync) {
            std::erase_if(caches, [&](const AccountCache& c) {
                return std::none_of(cfg.accounts.begin(), cfg.accounts.end(),
                                    [&](const Account& a) { return a.email == c.email; });
            });

            if (active) {
                HttpClient client;
                bool any_ok = false;
                for (const auto& acc : cfg.accounts) {
                    auto it = std::find_if(caches.begin(), caches.end(),
                                           [&](const AccountCache& c) { return c.email == acc.email; });
                    AccountCache& cache = (it != caches.end()) ? *it : caches.emplace_back(AccountCache{acc.email});
                    if (sync_single_account(client, cfg, acc, cache, win_start, win_end)) any_ok = true;
                }
                fail_streak = any_ok ? 0 : std::min(fail_streak + 1, 4u);
            } else {
                for (auto& c : caches) {
                    c.events.clear();
                    c.events.shrink_to_fit();
                }
                fail_streak = 0;
            }
            last_win_start = win_start;
            last_sync_at = now_unix();
            compact_heap();
        }

        const int64_t check_now = now_unix();
        const int64_t cutoff = check_now - kEventCutoffSec;

        std::erase_if(notified, [&](const NotifiedEntry& n) { return n.start_time <= cutoff; });
        if (notified.empty()) notified.shrink_to_fit();

        // 期限切れ・通知済み予定を除外しながら最短の通知対象を抽出
        const MeetingEvent* next_event = nullptr;
        const NotifyRule* next_rule = nullptr;
        int64_t next_trigger = 0;

        for (auto& cache : caches) {
            std::erase_if(cache.events, [&](const MeetingEvent& ev) {
                return ev.start_time <= cutoff ||
                       std::any_of(notified.begin(), notified.end(), [&](const NotifiedEntry& n) {
                           return n.id_hash == ev.id_hash || n.dedup_hash == ev.dedup_hash;
                       });
            });
            if (cache.events.empty()) cache.events.shrink_to_fit();

            for (const auto& ev : cache.events) {
                const NotifyRule& rule = cfg.rule_for(ev.has_meeting_url());
                if (!rule.enabled) continue;
                const int64_t trigger = ev.start_time - static_cast<int64_t>(rule.minutes_before) * 60;
                if (!next_event || trigger < next_trigger) {
                    next_event = &ev;
                    next_rule = &rule;
                    next_trigger = trigger;
                }
            }
        }

        if (next_event && next_trigger <= check_now) {
            notified.push_back({next_event->id_hash, next_event->dedup_hash, next_event->start_time});
            launch_notify(next_event->title, next_event->service_type, next_event->meeting_url, *next_rule);
            continue;
        }

        next_event_start = next_event ? next_event->start_time : 0;

        if (next_event) {
            update_tray_tooltip("Meet Pounce - 次: " + format_local_hm(next_event->start_time) + " (" + next_event->title + ")");
        } else if (cfg.is_configured()) {
            update_tray_tooltip("Meet Pounce - 直近の予定なし");
        } else {
            update_tray_tooltip("Meet Pounce - 初期設定が必要です (右クリックで設定)");
        }

        // 監視無効時・画面消灯中は通信を止め必要な通知時刻のみ待機
        if (!active || !screen_on) {
            const int64_t wait_sec = (active && next_event) ? std::max<int64_t>(1, next_trigger - check_now) : -1;
            wait_for_next_event(state->wake_event.get(), timer.get(), wait_sec, 0);
            continue;
        }

        const PowerState power = query_power_state();
        const int64_t sync_wait = std::max<int64_t>(1, next_sync_due(check_now, power) - check_now);
        const int64_t notify_wait = next_event ? std::max<int64_t>(1, next_trigger - check_now) : sync_wait + 1;

        if (next_event && notify_wait <= sync_wait) {
            wait_for_next_event(state->wake_event.get(), timer.get(), notify_wait, 0);
        } else {
            const ULONG coalesce = (power.on_battery || power.power_saver) ? kCoalesceBatteryMs : kCoalesceAcMs;
            wait_for_next_event(state->wake_event.get(), timer.get(), sync_wait, coalesce);
        }
    }
}

// 標準入力の JSON ペイロードから通知を実行
int run_notify_worker() {
    auto json = parse_json(read_stdin_utf8());
    if (!json || !json->is_object()) return 1;

    show_meeting_toast(
        json->get_string("title"),
        json->get_string("service", "予定"),
        json->get_string("url"),
        static_cast<int64_t>(json->get_u32("mins", 1)),
        json->get_string("sound", "calendar"),
        json->get_u32("vol", 200),
        true);
    return 0;
}

bool has_cli_flag(int argc, LPWSTR* argv, const wchar_t* flag) noexcept {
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

    if (is_notify) return mp::run_notify_worker();
    if (is_test) {
        const auto cfg = mp::AppConfig::load();
        mp::show_meeting_toast("開発定例ミーティング", "Meet", "https://meet.google.com",
                               1, cfg.meeting.sound_type, cfg.meeting.sound_volume, true);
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

    if (!mp::AppConfig::load().is_configured()) mp::open_settings_async(state);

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
        case mp::TrayCommand::DisplayOn:
            state.display_on.store(true, std::memory_order_release);
            state.reset_backoff.store(true, std::memory_order_release);
            SetEvent(state.wake_event.get());
            break;
        case mp::TrayCommand::DisplayOff:
            state.display_on.store(false, std::memory_order_release);
            SetEvent(state.wake_event.get());
            break;
        case mp::TrayCommand::TestToast: {
            const auto cfg = mp::AppConfig::load();
            mp::launch_notify("通知テストミーティング", "Meet", "https://meet.google.com", cfg.meeting);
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
