#include "tray.hpp"

#include "common.hpp"
#include "config.hpp"

#include <atomic>
#include <cstring>
#include <cwchar>
#include <mutex>

#include <shellapi.h>

namespace mp {
namespace {

constexpr UINT kWmTrayIcon = WM_USER + 1;
constexpr wchar_t kTrayClassName[] = L"MeetPounceTrayClass";
constexpr UINT kTrayIconId = 1;

enum MenuId : UINT_PTR {
    kIdmSettings = 1001,
    kIdmSync,
    kIdmTest,
    kIdmStartup,
    kIdmQuit,
};

std::atomic<HWND> g_hwnd{nullptr};
HICON g_icon = nullptr;
UINT g_wm_taskbar_created = 0;
PowerState g_last_power{};
bool g_display_on = true;
std::function<void(TrayCommand)> g_on_command;
std::mutex g_tip_mutex;
std::string g_last_tip;

void emit(TrayCommand cmd) {
    if (g_on_command) g_on_command(cmd);
}

// トレイアイコンを追加または更新
void notify_tray_icon(HWND hwnd, DWORD action, const wchar_t* tip, bool with_icon) {
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd;
    nid.uID = kTrayIconId;
    if (tip) {
        nid.uFlags |= NIF_TIP;
        wcsncpy_s(nid.szTip, tip, _TRUNCATE);
    }
    if (with_icon) {
        nid.uFlags |= NIF_MESSAGE | NIF_ICON;
        nid.uCallbackMessage = kWmTrayIcon;
        nid.hIcon = g_icon;
    }
    Shell_NotifyIconW(action, &nid);
}

// 右クリックメニューを表示
void show_context_menu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    AppendMenuW(menu, MF_STRING, kIdmSettings, L"設定");
    AppendMenuW(menu, MF_STRING, kIdmSync, L"今すぐ同期");
    AppendMenuW(menu, MF_STRING, kIdmTest, L"通知テスト");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (is_startup_enabled() ? MF_CHECKED : 0), kIdmStartup, L"スタートアップ登録");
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

// 電源設定変更イベントを処理
void handle_power_setting(const POWERBROADCAST_SETTING* ps) {
    if (!ps || ps->DataLength < sizeof(DWORD)) return;
    DWORD val = 0;
    std::memcpy(&val, ps->Data, sizeof(val));

    if (IsEqualGUID(ps->PowerSetting, GUID_CONSOLE_DISPLAY_STATE)) {
        if (const bool on = (val != 0); on != g_display_on) {
            g_display_on = on;
            emit(on ? TrayCommand::DisplayOn : TrayCommand::DisplayOff);
        }
    } else if (IsEqualGUID(ps->PowerSetting, GUID_POWER_SAVING_STATUS)) {
        if (const PowerState cur = query_power_state(); cur != g_last_power) {
            g_last_power = cur;
            emit(TrayCommand::PowerModeChanged);
        }
    }
}

LRESULT CALLBACK tray_wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (g_wm_taskbar_created != 0 && msg == g_wm_taskbar_created) {
        std::lock_guard lock(g_tip_mutex);
        const std::wstring tip = g_last_tip.empty() ? L"Meet Pounce - 常駐中" : to_wide(g_last_tip);
        notify_tray_icon(hwnd, NIM_ADD, tip.c_str(), true);
        return 0;
    }

    switch (msg) {
    case kWmTrayIcon:
        if (LOWORD(lparam) == WM_RBUTTONUP) show_context_menu(hwnd);
        else if (LOWORD(lparam) == WM_LBUTTONDBLCLK) emit(TrayCommand::OpenSettings);
        return 0;

    case WM_COMMAND:
        switch (LOWORD(wparam)) {
        case kIdmSettings: emit(TrayCommand::OpenSettings); break;
        case kIdmSync:     emit(TrayCommand::SyncNow); break;
        case kIdmTest:     emit(TrayCommand::TestToast); break;
        case kIdmStartup:  set_startup(!is_startup_enabled()); break;
        case kIdmQuit:
            emit(TrayCommand::Quit);
            DestroyWindow(hwnd);
            break;
        }
        return 0;

    case WM_POWERBROADCAST:
        if (wparam == PBT_APMRESUMEAUTOMATIC) {
            g_last_power = query_power_state();
            emit(TrayCommand::PowerResume);
        } else if (wparam == PBT_APMPOWERSTATUSCHANGE) {
            // 残量変化では起こさず AC や節約モード切替時のみ通知
            if (const PowerState cur = query_power_state(); cur != g_last_power) {
                g_last_power = cur;
                emit(TrayCommand::PowerModeChanged);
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
        std::lock_guard lock(g_tip_mutex);
        if (g_last_tip == tip_text) return;
        g_last_tip.assign(tip_text);
    }
    const std::wstring wide = to_wide(tip_text);
    notify_tray_icon(hwnd, NIM_MODIFY, wide.c_str(), false);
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
    if (!g_icon) g_icon = LoadIconW(nullptr, IDI_APPLICATION);

    WNDCLASSW wc{};
    wc.lpfnWndProc = tray_wnd_proc;
    wc.hInstance = hinst;
    wc.hIcon = g_icon;
    wc.lpszClassName = kTrayClassName;
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowExW(0, kTrayClassName, kTrayClassName, 0, 0, 0, 0, 0, nullptr, nullptr, hinst, nullptr);
    if (!hwnd) return 1;

    HPOWERNOTIFY h_disp = RegisterPowerSettingNotification(hwnd, &GUID_CONSOLE_DISPLAY_STATE, DEVICE_NOTIFY_WINDOW_HANDLE);
    HPOWERNOTIFY h_saver = RegisterPowerSettingNotification(hwnd, &GUID_POWER_SAVING_STATUS, DEVICE_NOTIFY_WINDOW_HANDLE);

    g_hwnd.store(hwnd, std::memory_order_release);
    notify_tray_icon(hwnd, NIM_ADD, L"Meet Pounce - 常駐中", true);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (h_disp) UnregisterPowerSettingNotification(h_disp);
    if (h_saver) UnregisterPowerSettingNotification(h_saver);

    notify_tray_icon(hwnd, NIM_DELETE, nullptr, false);
    g_hwnd.store(nullptr, std::memory_order_release);
    return static_cast<int>(msg.wParam);
}

} // namespace mp
