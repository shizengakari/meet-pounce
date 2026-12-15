#include "common.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <imm.h>

namespace mp {
namespace {

constexpr uint64_t kWindowsEpochDiffSec = 11644473600ULL;
constexpr uint64_t kTicksPerSec = 10000000ULL;
constexpr wchar_t kSingleInstanceMutex[] = L"Local\\MeetPounce_SingleInstance_Mutex";

#ifndef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
constexpr ULONG kIgnoreTimerResolution = 0x4;
#else
constexpr ULONG kIgnoreTimerResolution = PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
#endif

/// グレゴリオ暦を 1970-01-01 基準の日数へ変換
int64_t days_from_civil(int year, unsigned month, unsigned day) {
    year -= (month <= 2) ? 1 : 0;
    const int era = (year >= 0 ? year : year - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(year - era * 400);
    const unsigned doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(doe) - 719468;
}

/// 16 進文字を数値へ変換
int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/// 固定桁の整数をパース
bool parse_digits(std::string_view s, size_t pos, size_t count, int& out) {
    if (pos + count > s.size()) return false;
    int val = 0;
    for (size_t i = 0; i < count; ++i) {
        const char c = s[pos + i];
        if (c < '0' || c > '9') return false;
        val = val * 10 + (c - '0');
    }
    out = val;
    return true;
}

} // namespace

std::wstring to_wide(std::string_view utf8) {
    if (utf8.empty()) return {};
    const int len = MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring wide(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), len);
    return wide;
}

std::string to_utf8(std::wstring_view wide) {
    if (wide.empty()) return {};
    const int len = WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string utf8(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), utf8.data(), len, nullptr, nullptr);
    return utf8;
}

std::string url_encode(std::string_view s) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() + 16);
    for (unsigned char b : s) {
        const bool safe = (b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z') ||
                          (b >= '0' && b <= '9') || b == '-' || b == '_' || b == '.' || b == '~';
        if (safe) {
            out.push_back(static_cast<char>(b));
        } else {
            out.push_back('%');
            out.push_back(kHex[b >> 4]);
            out.push_back(kHex[b & 0x0F]);
        }
    }
    return out;
}

std::string url_decode(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '+') {
            out.push_back(' ');
        } else if (s[i] == '%' && i + 2 < s.size()) {
            const int hi = hex_digit(s[i + 1]);
            const int lo = hex_digit(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
            out.push_back(s[i]);
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

std::string escape_xml(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
        case '&':  out += "&amp;";  break;
        case '<':  out += "&lt;";   break;
        case '>':  out += "&gt;";   break;
        case '"':  out += "&quot;"; break;
        case '\'': out += "&apos;"; break;
        default:   out.push_back(c); break;
        }
    }
    return out;
}

uint64_t fnv1a_64(std::string_view s) noexcept {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

std::string truncate_utf8(std::string_view s, size_t max_bytes) {
    if (s.size() <= max_bytes) return std::string(s);
    size_t len = max_bytes;
    while (len > 0 && (static_cast<unsigned char>(s[len]) & 0xC0) == 0x80) {
        --len;
    }
    return std::string(s.substr(0, len));
}

int64_t now_unix() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    const uint64_t ticks = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    return static_cast<int64_t>(ticks / kTicksPerSec - kWindowsEpochDiffSec);
}

std::string format_utc_rfc3339(int64_t unix_sec) {
    const uint64_t ticks = (static_cast<uint64_t>(unix_sec) + kWindowsEpochDiffSec) * kTicksPerSec;
    FILETIME ft{};
    ft.dwLowDateTime = static_cast<DWORD>(ticks & 0xFFFFFFFFULL);
    ft.dwHighDateTime = static_cast<DWORD>(ticks >> 32);

    SYSTEMTIME utc{};
    if (!FileTimeToSystemTime(&ft, &utc)) return "1970-01-01T00:00:00Z";

    char buf[24];
    std::snprintf(
        buf, sizeof(buf), "%04u-%02u-%02uT%02u:%02u:%02uZ",
        utc.wYear, utc.wMonth, utc.wDay, utc.wHour, utc.wMinute, utc.wSecond);
    return buf;
}

std::optional<int64_t> parse_rfc3339(std::string_view s) {
    int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
    if (s.size() < 20 || s[4] != '-' || s[7] != '-' || (s[10] != 'T' && s[10] != 't') ||
        s[13] != ':' || s[16] != ':') {
        return std::nullopt;
    }
    if (!parse_digits(s, 0, 4, year) || !parse_digits(s, 5, 2, month) ||
        !parse_digits(s, 8, 2, day) || !parse_digits(s, 11, 2, hour) ||
        !parse_digits(s, 14, 2, minute) || !parse_digits(s, 17, 2, second)) {
        return std::nullopt;
    }
    if (month < 1 || month > 12 || day < 1 || day > 31 || hour > 23 || minute > 59 || second > 60) {
        return std::nullopt;
    }

    size_t pos = 19;
    if (pos < s.size() && s[pos] == '.') {
        ++pos;
        while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
            ++pos;
        }
    }

    int offset_sec = 0;
    if (pos >= s.size()) return std::nullopt;

    if (s[pos] == 'Z' || s[pos] == 'z') {
        offset_sec = 0;
    } else if (s[pos] == '+' || s[pos] == '-') {
        const int sign = (s[pos] == '+') ? 1 : -1;
        int oh = 0, om = 0;
        if (pos + 6 > s.size() || s[pos + 3] != ':' ||
            !parse_digits(s, pos + 1, 2, oh) || !parse_digits(s, pos + 4, 2, om)) {
            return std::nullopt;
        }
        offset_sec = sign * (oh * 3600 + om * 60);
    } else {
        return std::nullopt;
    }

    const int64_t days = days_from_civil(year, static_cast<unsigned>(month), static_cast<unsigned>(day));
    return days * 86400 + hour * 3600 + minute * 60 + second - offset_sec;
}

std::string format_local_hm(int64_t unix_sec) {
    const uint64_t ticks = (static_cast<uint64_t>(unix_sec) + kWindowsEpochDiffSec) * kTicksPerSec;
    FILETIME ft{};
    ft.dwLowDateTime = static_cast<DWORD>(ticks & 0xFFFFFFFFULL);
    ft.dwHighDateTime = static_cast<DWORD>(ticks >> 32);

    SYSTEMTIME utc{};
    SYSTEMTIME local{};
    if (!FileTimeToSystemTime(&ft, &utc) || !SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local)) {
        return "00:00";
    }

    char buf[8];
    std::snprintf(buf, sizeof(buf), "%02u:%02u", local.wHour, local.wMinute);
    return buf;
}

bool reg_set_sz(std::wstring_view subkey, std::wstring_view name, std::wstring_view value) {
    const std::wstring key_s(subkey);
    const std::wstring name_s(name);
    const std::wstring val_s(value);

    // 同一値が登録済みなら書き込みを省略
    HKEY hread = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, key_s.c_str(), 0, KEY_READ, &hread) == ERROR_SUCCESS) {
        DWORD type = 0;
        DWORD size = 0;
        const bool same_size =
            RegQueryValueExW(hread, name_s.c_str(), nullptr, &type, nullptr, &size) == ERROR_SUCCESS &&
            type == REG_SZ && size == (val_s.size() + 1) * sizeof(wchar_t);
        if (same_size) {
            std::wstring cur(val_s.size() + 1, L'\0');
            if (RegQueryValueExW(hread, name_s.c_str(), nullptr, nullptr,
                                 reinterpret_cast<BYTE*>(cur.data()), &size) == ERROR_SUCCESS &&
                std::memcmp(cur.data(), val_s.c_str(), size) == 0) {
                RegCloseKey(hread);
                return true;
            }
        }
        RegCloseKey(hread);
    }

    HKEY hkey = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, key_s.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &hkey, nullptr) != ERROR_SUCCESS) {
        return false;
    }
    const DWORD bytes = static_cast<DWORD>((val_s.size() + 1) * sizeof(wchar_t));
    const LSTATUS res = RegSetValueExW(
        hkey, name_s.c_str(), 0, REG_SZ, reinterpret_cast<const BYTE*>(val_s.c_str()), bytes);
    RegCloseKey(hkey);
    return res == ERROR_SUCCESS;
}

bool reg_set_dword(std::wstring_view subkey, std::wstring_view name, uint32_t value) {
    const std::wstring key_s(subkey);
    const std::wstring name_s(name);

    // 同一値が登録済みなら書き込みを省略
    HKEY hread = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, key_s.c_str(), 0, KEY_READ, &hread) == ERROR_SUCCESS) {
        DWORD type = 0;
        DWORD cur = 0;
        DWORD size = sizeof(cur);
        const bool same =
            RegQueryValueExW(hread, name_s.c_str(), nullptr, &type, reinterpret_cast<BYTE*>(&cur), &size) == ERROR_SUCCESS &&
            type == REG_DWORD && cur == value;
        RegCloseKey(hread);
        if (same) return true;
    }

    HKEY hkey = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, key_s.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &hkey, nullptr) != ERROR_SUCCESS) {
        return false;
    }
    const DWORD data = value;
    const LSTATUS res = RegSetValueExW(
        hkey, name_s.c_str(), 0, REG_DWORD, reinterpret_cast<const BYTE*>(&data), sizeof(data));
    RegCloseKey(hkey);
    return res == ERROR_SUCCESS;
}

void reg_delete_value(std::wstring_view subkey, std::wstring_view name) {
    const std::wstring key_s(subkey);
    const std::wstring name_s(name);

    HKEY hkey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, key_s.c_str(), 0, KEY_WRITE, &hkey) == ERROR_SUCCESS) {
        RegDeleteValueW(hkey, name_s.c_str());
        RegCloseKey(hkey);
    }
}

bool reg_value_exists(std::wstring_view subkey, std::wstring_view name) {
    const std::wstring key_s(subkey);
    const std::wstring name_s(name);

    HKEY hkey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, key_s.c_str(), 0, KEY_READ, &hkey) != ERROR_SUCCESS) {
        return false;
    }
    const bool exists =
        RegQueryValueExW(hkey, name_s.c_str(), nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
    RegCloseKey(hkey);
    return exists;
}

PowerState query_power_state() {
    SYSTEM_POWER_STATUS status{};
    if (GetSystemPowerStatus(&status) == 0) return {};
    return {status.ACLineStatus == 0, status.SystemStatusFlag == 1};
}

void enable_efficiency_mode() {
    PROCESS_POWER_THROTTLING_STATE throttling{};
    throttling.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    throttling.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | kIgnoreTimerResolution;
    throttling.StateMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | kIgnoreTimerResolution;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &throttling, sizeof(throttling));
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
}

void disable_ime_for_process() {
    ImmDisableIME(static_cast<DWORD>(-1));
}

void compact_heap() {
    HeapCompact(GetProcessHeap(), 0);
}

bool spawn_self(std::wstring_view args, std::string_view stdin_payload, bool wait) {
    wchar_t exe_path[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return false;

    std::wstring cmdline = L"\"";
    cmdline.append(exe_path, len);
    cmdline += L"\" ";
    cmdline += args;

    ScopedHandle read_pipe;
    ScopedHandle write_pipe;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    BOOL inherit = FALSE;

    if (!stdin_payload.empty()) {
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;

        HANDLE r = nullptr;
        HANDLE w = nullptr;
        if (!CreatePipe(&r, &w, &sa, static_cast<DWORD>(stdin_payload.size() + 64))) return false;
        read_pipe.reset(r);
        write_pipe.reset(w);
        SetHandleInformation(write_pipe.get(), HANDLE_FLAG_INHERIT, 0);

        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = read_pipe.get();
        si.hStdOutput = INVALID_HANDLE_VALUE;
        si.hStdError = INVALID_HANDLE_VALUE;
        inherit = TRUE;
    }

    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(
        exe_path, cmdline.data(), nullptr, nullptr, inherit,
        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    read_pipe.reset();
    if (!ok) return false;

    ScopedHandle proc(pi.hProcess);
    CloseHandle(pi.hThread);

    if (write_pipe) {
        DWORD written = 0;
        WriteFile(write_pipe.get(), stdin_payload.data(), static_cast<DWORD>(stdin_payload.size()), &written, nullptr);
        write_pipe.reset();
    }

    if (wait) {
        WaitForSingleObject(proc.get(), INFINITE);
    }
    return true;
}

std::string read_stdin_utf8() {
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    if (!in || in == INVALID_HANDLE_VALUE) return {};

    std::string out;
    char buf[512];
    DWORD read_bytes = 0;
    while (ReadFile(in, buf, sizeof(buf), &read_bytes, nullptr) && read_bytes > 0) {
        out.append(buf, read_bytes);
        if (out.size() > 16384) break;
    }
    return out;
}

ScopedHandle acquire_single_instance_lock() {
    HANDLE mutex = CreateMutexW(nullptr, TRUE, kSingleInstanceMutex);
    if (!mutex || GetLastError() == ERROR_ALREADY_EXISTS) {
        if (mutex) CloseHandle(mutex);
        return {};
    }
    return ScopedHandle(mutex);
}

void ensure_directory_tree(std::wstring_view path) {
    std::wstring current;
    current.reserve(path.size());
    for (size_t i = 0; i < path.size(); ++i) {
        const wchar_t c = path[i];
        current.push_back(c);
        if ((c == L'\\' || c == L'/') && current.size() > 3) {
            CreateDirectoryW(current.c_str(), nullptr);
        }
    }
    if (!current.empty()) {
        CreateDirectoryW(current.c_str(), nullptr);
    }
}

std::optional<std::vector<uint8_t>> read_file_bytes(std::wstring_view path) {
    const std::wstring path_s(path);
    ScopedHandle file(CreateFileW(
        path_s.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file) return std::nullopt;

    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file.get(), &size) || size.QuadPart < 0 || size.QuadPart > 16 * 1024 * 1024) {
        return std::nullopt;
    }

    std::vector<uint8_t> data(static_cast<size_t>(size.QuadPart));
    DWORD read_bytes = 0;
    if (!data.empty() &&
        (!ReadFile(file.get(), data.data(), static_cast<DWORD>(data.size()), &read_bytes, nullptr) ||
         read_bytes != data.size())) {
        return std::nullopt;
    }
    return data;
}

bool write_file_utf8(std::wstring_view path, std::string_view content) {
    // 既存内容と一致する場合は書き込みを省略
    if (auto existing = read_file_bytes(path)) {
        if (existing->size() == content.size() &&
            (content.empty() || std::memcmp(existing->data(), content.data(), content.size()) == 0)) {
            return true;
        }
    }

    const std::wstring path_s(path);
    ScopedHandle file(CreateFileW(
        path_s.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file) return false;

    DWORD written = 0;
    return content.empty() ||
           (WriteFile(file.get(), content.data(), static_cast<DWORD>(content.size()), &written, nullptr) &&
            written == content.size());
}

} // namespace mp
