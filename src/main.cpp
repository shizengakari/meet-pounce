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
constexpr ULONG kCoalesceAcMs = 30000;
constexpr ULONG kCoalesceBatteryMs = 60000;

/// アカウント単位の最小キャッシュ
struct AccountCache {
    std::string email;
    std::string access_token;
    int64_t token_obtained_at = 0;
    std::string etag;
    std::vector<MeetingEvent> events;
};

/// 通知済みイベントのハッシュ記録
struct NotifiedEntry {
    uint64_t id_hash = 0;
    uint64_t dedup_hash = 0;
    int64_t start_time = 0;
};

/// UI とワーカー間で共有する制御状態
struct AppState {
    ScopedHandle wake_event;
    std::atomic<bool> sync_requested{true};
    std::atomic<bool> reload_config{true};
    std::atomic<bool> reset_backoff{false};
    std::atomic<bool> display_on{true};
    std::atomic<bool> quit_requested{false};
    std::atomic<bool> settings_open{false};
};

/// ワーカーを即時起床して同期を要求
void trigger_sync(AppState& state, bool reload_cfg) {
    if (reload_cfg) state.reload_config.store(true, std::memory_order_release);
    state.reset_backoff.store(true, std::memory_order_release);
    state.sync_requested.store(true, std::memory_order_release);
    SetEvent(state.wake_event.get());
}

/// 通知処理を短命子プロセスへ委譲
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

/// 設定画面を短命子プロセスで起動
void open_settings_async(AppState& state) {
    bool expected = false;
    if (!state.settings_open.compare_exchange_strong(expected, true)) {
        // 既に起動中なら既存 URL を開く
        spawn_self(L"--settings", {}, false);
        return;
    }

    std::thread([&state] {
        spawn_self(L"--settings", {}, true);
        state.settings_open.store(false, std::memory_order_release);
        trigger_sync(state, true);
    }).detach();
}

/// 電源状態と予定の近さから同期間隔を算出
int64_t compute_sync_interval_sec(
    PowerState power,
    bool has_next_event,
    int64_t sec_to_next,
    uint32_t fail_streak) noexcept {
    int64_t base = 0;
    if (power.power_saver) {
        if (!has_next_event) base = 5400;
        else if (sec_to_next <= kSoonThresholdSec) base = 1200;
        else base = 2700;
    } else if (power.on_battery) {
        if (!has_next_event) base = 3600;
        else if (sec_to_next <= kSoonThresholdSec) base = 900;
        else base = 1800;
    } else {
        if (!has_next_event) base = 1800;
        else if (sec_to_next <= kSoonThresholdSec) base = 600;
        else base = 900;
    }

    if (fail_streak > 0) {
        const uint32_t shift = std::min(fail_streak, 2u);
        const int64_t cap = power.power_saver ? 5400 : 3600;
        base = std::min(base << shift, cap);
    }
    return base;
}

/// 1 アカウント分の予定を差分同期し成否を返す
bool sync_single_account(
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
            return false;
        }
        cache.access_token = std::move(*tok);
        cache.token_obtained_at = now;
    }

    FetchResult res = fetch_window_events(client, cache.access_token, window_start, window_end, cache.etag);

    // 401 時のみトークンを再取得しオフライン時は再試行しない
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
        return true;
    }

    prune_cache();
    return res.status == FetchStatus::Unchanged;
}

/// 指定メールのキャッシュを取得または作成
AccountCache& get_or_create_cache(std::vector<AccountCache>& caches, const std::string& email) {
    for (auto& c : caches) {
        if (c.email == email) return c;
    }
    caches.push_back({email, {}, 0, {}, {}});
    return caches.back();
}

/// ID または時刻とタイトルで通知済みか判定
bool is_notified(const std::vector<NotifiedEntry>& notified, const MeetingEvent& ev) noexcept {
    for (const auto& n : notified) {
        if (n.id_hash == ev.id_hash || n.dedup_hash == ev.dedup_hash) return true;
    }
    return false;
}

/// コアレッシング対応タイマーまたはイベントで起床まで待機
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

/// 同期と通知スケジューリングの統合ループ
void scheduler_loop(AppState* state) {
    ScopedHandle timer(CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS));
    std::vector<AccountCache> caches;
    std::vector<NotifiedEntry> notified;
    AppConfig cfg = AppConfig::load();

    int64_t last_window_start = -1;
    int64_t last_sync_at = 0;
    int64_t next_sync_at = 0;
    uint32_t fail_streak = 0;
    bool has_upcoming = false;
    int64_t next_event_start = 0;

    while (!state->quit_requested.load(std::memory_order_acquire)) {
        const int64_t now = now_unix();
        const auto [win_start, win_end] = compute_sync_window(now);
        const bool window_shifted = (last_window_start != -1 && win_start != last_window_start);
        const bool screen_on = state->display_on.load(std::memory_order_acquire);

        if (window_shifted) {
            for (auto& c : caches) c.etag.clear();
        }
        if (state->reset_backoff.exchange(false, std::memory_order_acq_rel)) {
            fail_streak = 0;
        }

        const PowerState power = query_power_state();
        if (last_sync_at > 0) {
            const int64_t sec_to_next = has_upcoming ? std::max<int64_t>(0, next_event_start - now) : 0;
            next_sync_at = last_sync_at + compute_sync_interval_sec(power, has_upcoming, sec_to_next, fail_streak);
        }

        const bool sync_forced = state->sync_requested.exchange(false, std::memory_order_acq_rel);
        const bool reload_cfg = state->reload_config.exchange(false, std::memory_order_acq_rel);
        if (reload_cfg) cfg = AppConfig::load();

        const bool active_monitoring = cfg.is_configured() && (cfg.meeting_enabled || cfg.event_enabled);
        const bool due_sync = active_monitoring && screen_on && (window_shifted || now >= next_sync_at);

        if (sync_forced || due_sync) {
            caches.erase(
                std::remove_if(caches.begin(), caches.end(), [&](const AccountCache& c) {
                    return std::none_of(cfg.accounts.begin(), cfg.accounts.end(),
                                        [&](const Account& a) { return a.email == c.email; });
                }),
                caches.end());

            const int64_t cutoff = now - kEventCutoffSec;
            if (active_monitoring) {
                HttpClient client;
                bool any_ok = false;
                for (const auto& acc : cfg.accounts) {
                    auto& cache = get_or_create_cache(caches, acc.email);
                    if (sync_single_account(client, cfg, acc, cache, win_start, win_end, cutoff)) {
                        any_ok = true;
                    }
                }
                fail_streak = any_ok ? 0 : std::min(fail_streak + 1, 4u);
            } else {
                for (auto& c : caches) {
                    c.events.clear();
                    c.events.shrink_to_fit();
                }
                fail_streak = 0;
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

        // キャッシュを直接走査して最短の通知対象を抽出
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

        if (!active_monitoring) {
            wait_for_next_event(state->wake_event.get(), timer.get(), -1, 0);
            continue;
        }

        // 画面消灯中は同期を止めキャッシュ済み予定の通知時刻のみ正確に待機
        if (!screen_on) {
            const int64_t wait_sec = next_event ? std::max<int64_t>(1, next_trigger - check_now) : -1;
            wait_for_next_event(state->wake_event.get(), timer.get(), wait_sec, 0);
            continue;
        }

        const PowerState cur_power = query_power_state();
        const int64_t sec_to_next = has_upcoming ? std::max<int64_t>(0, next_event_start - check_now) : 0;
        next_sync_at = last_sync_at + compute_sync_interval_sec(cur_power, has_upcoming, sec_to_next, fail_streak);

        const int64_t sync_wait = std::max<int64_t>(1, next_sync_at - check_now);
        const int64_t notify_wait = next_event ? std::max<int64_t>(1, next_trigger - check_now) : sync_wait + 1;

        if (next_event && notify_wait <= sync_wait) {
            wait_for_next_event(state->wake_event.get(), timer.get(), notify_wait, 0);
        } else {
            const ULONG coalesce = (cur_power.on_battery || cur_power.power_saver) ? kCoalesceBatteryMs : kCoalesceAcMs;
            wait_for_next_event(state->wake_event.get(), timer.get(), sync_wait, coalesce);
        }
    }
}

/// 標準入力の JSON ペイロードから通知を実行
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

/// 指定コマンドライン引数の有無を判定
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
