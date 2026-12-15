#include "tray.hpp"

#include "common.hpp"
#include "config.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>

#include <shellapi.h>

namespace mp {
namespace {

constexpr UINT kWmTrayIcon = WM_USER + 1;
constexpr wchar_t kTrayClassName[] = L"MeetPounceTrayClass";
constexpr UINT kTrayIconId = 1;

constexpr UINT_PTR kIdmSettings = 1001;
constexpr UINT_PTR kIdmSync = 1002;
constexpr UINT_PTR kIdmTest = 1003;
constexpr UINT_PTR kIdmStartup = 1004;
constexpr UINT_PTR kIdmQuit = 1005;

std::atomic<HWND> g_hwnd{nullptr};
HICON g_icon = nullptr;
UINT g_wm_taskbar_created = 0;
PowerState g_last_power{};
bool g_display_on = true;
std::function<void(TrayCommand)> g_on_command;
std::mutex g_tip_mutex;
std::string g_last_tip;

/// ツールチップ文字列を安全にコピー
void copy_tip(wchar_t (&dst)[128], std::wstring_view src) {
    const size_t n = std::min(src.size(), static_cast<size_t>(127));
    if (n > 0) std::wmemcpy(dst, src.data(), n);
    dst[n] = L'\0';
}

/// トレイアイコンをタスクバーへ登録
void add_tray_icon(HWND hwnd, std::wstring_view tip) {
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd;
    nid.uID = kTrayIconId;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = kWmTrayIcon;
    nid.hIcon = g_icon;
    copy_tip(nid.szTip, tip);
    Shell_NotifyIconW(NIM_ADD, &nid);
}

/// 右クリックメニューを表示
void show_context_menu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    const UINT startup_flags = is_startup_enabled() ? (MF_STRING | MF_CHECKED) : MF_STRING;
    AppendMenuW(menu, MF_STRING, kIdmSettings, L"設定");
    AppendMenuW(menu, MF_STRING, kIdmSync, L"今すぐ同期");
    AppendMenuW(menu, MF_STRING, kIdmTest, L"通知テスト");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, startup_flags, kIdmStartup, L"スタートアップ登録");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kIdmQuit, L"終了");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
    compact_heap();
}

void emit_command(TrayCommand cmd) {
    if (g_on_command) g_on_command(cmd);
}

/// 電源設定変更イベントを処理
void handle_power_setting(const POWERBROADCAST_SETTING* ps) {
    if (!ps || ps->DataLength < sizeof(DWORD)) return;

    DWORD val = 0;
    std::memcpy(&val, ps->Data, sizeof(val));

    if (IsEqualGUID(ps->PowerSetting, GUID_CONSOLE_DISPLAY_STATE)) {
        const bool now_on = (val != 0);
        if (now_on != g_display_on) {
            g_display_on = now_on;
            emit_command(now_on ? TrayCommand::DisplayOn : TrayCommand::DisplayOff);
        }
    } else if (IsEqualGUID(ps->PowerSetting, GUID_POWER_SAVING_STATUS)) {
        const PowerState cur = query_power_state();
        if (cur != g_last_power) {
            g_last_power = cur;
            emit_command(TrayCommand::PowerModeChanged);
        }
    }
}

LRESULT CALLBACK tray_wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (g_wm_taskbar_created != 0 && msg == g_wm_taskbar_created) {
        std::lock_guard<std::mutex> lock(g_tip_mutex);
        add_tray_icon(hwnd, g_last_tip.empty() ? L"Meet Pounce - 常駐中" : to_wide(g_last_tip));
        return 0;
    }

    switch (msg) {
    case kWmTrayIcon:
        if (LOWORD(lparam) == WM_RBUTTONUP) {
            show_context_menu(hwnd);
        } else if (LOWORD(lparam) == WM_LBUTTONDBLCLK) {
            emit_command(TrayCommand::OpenSettings);
        }
        return 0;

    case WM_COMMAND:
        switch (LOWORD(wparam)) {
        case kIdmSettings: emit_command(TrayCommand::OpenSettings); break;
        case kIdmSync:     emit_command(TrayCommand::SyncNow); break;
        case kIdmTest:     emit_command(TrayCommand::TestToast); break;
        case kIdmStartup:  set_startup(!is_startup_enabled()); break;
        case kIdmQuit:
            emit_command(TrayCommand::Quit);
            DestroyWindow(hwnd);
            break;
        default: break;
        }
        return 0;

    case WM_POWERBROADCAST:
        if (wparam == PBT_APMRESUMEAUTOMATIC) {
            g_last_power = query_power_state();
            emit_command(TrayCommand::PowerResume);
        } else if (wparam == PBT_APMPOWERSTATUSCHANGE) {
            // 残量変化では起こさず AC や節約モード切替時のみ通知
            const PowerState cur = query_power_state();
            if (cur != g_last_power) {
                g_last_power = cur;
                emit_command(TrayCommand::PowerModeChanged);
            }
        } else if (wparam == PBT_POWERSETTINGCHANGE && lparam != 0) {
            handle_power_setting(reinterpret_cast<const POWERBROADCAST_SETTING*>(lparam));
        }
        return TRUE;

    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;

    default:
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }
}

} // namespace

void update_tray_tooltip(std::string_view tip_text) {
    HWND hwnd = g_hwnd.load(std::memory_order_acquire);
    if (!hwnd) return;

    {
        std::lock_guard<std::mutex> lock(g_tip_mutex);
        if (g_last_tip == tip_text) return;
        g_last_tip.assign(tip_text);
    }

    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd;
    nid.uID = kTrayIconId;
    nid.uFlags = NIF_TIP;
    copy_tip(nid.szTip, to_wide(tip_text));
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

int run_tray_loop(std::function<void(TrayCommand)> on_command) {
    g_on_command = std::move(on_command);
    g_wm_taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
    g_last_power = query_power_state();
    g_display_on = true;

    HINSTANCE hinst = GetModuleHandleW(nullptr);
    g_icon = static_cast<HICON>(LoadImageW(
        hinst, MAKEINTRESOURCEW(1), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
    if (!g_icon) g_icon = LoadIconW(hinst, MAKEINTRESOURCEW(1));
    if (!g_icon) g_icon = LoadIconW(nullptr, MAKEINTRESOURCEW(32512));

    WNDCLASSW wc{};
    wc.lpfnWndProc = tray_wnd_proc;
    wc.hInstance = hinst;
    wc.hIcon = g_icon;
    wc.lpszClassName = kTrayClassName;
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowExW(
        0, kTrayClassName, kTrayClassName, 0,
        0, 0, 0, 0, nullptr, nullptr, hinst, nullptr);
    if (!hwnd) return 1;

    HPOWERNOTIFY h_disp = RegisterPowerSettingNotification(hwnd, &GUID_CONSOLE_DISPLAY_STATE, DEVICE_NOTIFY_WINDOW_HANDLE);
    HPOWERNOTIFY h_saver = RegisterPowerSettingNotification(hwnd, &GUID_POWER_SAVING_STATUS, DEVICE_NOTIFY_WINDOW_HANDLE);

    g_hwnd.store(hwnd, std::memory_order_release);
    add_tray_icon(hwnd, L"Meet Pounce - 常駐中");

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (h_disp) UnregisterPowerSettingNotification(h_disp);
    if (h_saver) UnregisterPowerSettingNotification(h_saver);

    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd;
    nid.uID = kTrayIconId;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    g_hwnd.store(nullptr, std::memory_order_release);
    return static_cast<int>(msg.wParam);
}

} // namespace mp
