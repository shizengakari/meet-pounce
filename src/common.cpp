#include "common.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwchar>

#include <imm.h>

namespace mp {
namespace {

constexpr uint64_t kEpochDiffSec = 11644473600ULL;
constexpr uint64_t kTicksPerSec = 10000000ULL;
constexpr wchar_t kSingleInstanceMutex[] = L"Local\\MeetPounce_SingleInstance_Mutex";

#ifdef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
constexpr ULONG kIgnoreTimerRes = PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
#else
constexpr ULONG kIgnoreTimerRes = 0x4;
#endif

// Unix 秒と FILETIME の相互変換
FILETIME unix_to_filetime(int64_t unix_sec) noexcept {
    const uint64_t ticks = (static_cast<uint64_t>(unix_sec) + kEpochDiffSec) * kTicksPerSec;
    return {static_cast<DWORD>(ticks), static_cast<DWORD>(ticks >> 32)};
}

int64_t filetime_to_unix(FILETIME ft) noexcept {
    const uint64_t ticks = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    return static_cast<int64_t>(ticks / kTicksPerSec - kEpochDiffSec);
}

// 16 進文字を数値へ変換
int hex_digit(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// 固定桁の 10 進整数をパース
bool parse_digits(std::string_view s, size_t pos, size_t count, int& out) noexcept {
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
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), n);
    return out;
}

std::string to_utf8(std::wstring_view wide) {
    if (wide.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::string url_encode(std::string_view s) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() + 16);
    for (unsigned char b : s) {
        if ((b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z') || (b >= '0' && b <= '9') ||
            b == '-' || b == '_' || b == '.' || b == '~') {
            out += static_cast<char>(b);
        } else {
            out += '%';
            out += kHex[b >> 4];
            out += kHex[b & 0x0F];
        }
    }
    return out;
}

std::string url_decode(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '+') {
            out += ' ';
        } else if (s[i] == '%' && i + 2 < s.size()) {
            const int hi = hex_digit(s[i + 1]);
            const int lo = hex_digit(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out += static_cast<char>((hi << 4) | lo);
                i += 2;
                continue;
            }
            out += s[i];
        } else {
            out += s[i];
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
        default:   out += c;        break;
        }
    }
    return out;
}

uint64_t fnv1a_64(std::string_view s) noexcept {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) h = (h ^ c) * 1099511628211ULL;
    return h;
}

std::string truncate_utf8(std::string_view s, size_t max_bytes) {
    if (s.size() <= max_bytes) return std::string(s);
    size_t len = max_bytes;
    while (len > 0 && (static_cast<unsigned char>(s[len]) & 0xC0) == 0x80) --len;
    return std::string(s.substr(0, len));
}

int64_t now_unix() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    return filetime_to_unix(ft);
}

std::string format_utc_rfc3339(int64_t unix_sec) {
    const FILETIME ft = unix_to_filetime(unix_sec);
    SYSTEMTIME utc{};
    if (!FileTimeToSystemTime(&ft, &utc)) return "1970-01-01T00:00:00Z";

    char buf[24];
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02uT%02u:%02u:%02uZ",
                  utc.wYear, utc.wMonth, utc.wDay, utc.wHour, utc.wMinute, utc.wSecond);
    return buf;
}

std::optional<int64_t> parse_rfc3339(std::string_view s) {
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, sec = 0;
    if (s.size() < 20 || s[4] != '-' || s[7] != '-' || (s[10] != 'T' && s[10] != 't') ||
        s[13] != ':' || s[16] != ':' ||
        !parse_digits(s, 0, 4, y) || !parse_digits(s, 5, 2, mo) || !parse_digits(s, 8, 2, d) ||
        !parse_digits(s, 11, 2, h) || !parse_digits(s, 14, 2, mi) || !parse_digits(s, 17, 2, sec) ||
        sec > 60) {
        return std::nullopt;
    }

    size_t pos = 19;
    if (pos < s.size() && s[pos] == '.') {
        for (++pos; pos < s.size() && s[pos] >= '0' && s[pos] <= '9'; ++pos) {}
    }
    if (pos >= s.size()) return std::nullopt;

    int offset = 0;
    if (s[pos] == 'Z' || s[pos] == 'z') {
        ++pos;
    } else if ((s[pos] == '+' || s[pos] == '-') && pos + 6 <= s.size() && s[pos + 3] == ':') {
        int oh = 0, om = 0;
        if (!parse_digits(s, pos + 1, 2, oh) || !parse_digits(s, pos + 4, 2, om)) return std::nullopt;
        offset = (s[pos] == '+' ? 1 : -1) * (oh * 3600 + om * 60);
        pos += 6;
    } else {
        return std::nullopt;
    }
    if (pos != s.size()) return std::nullopt;

    SYSTEMTIME st{};
    st.wYear = static_cast<WORD>(y);
    st.wMonth = static_cast<WORD>(mo);
    st.wDay = static_cast<WORD>(d);
    st.wHour = static_cast<WORD>(h);
    st.wMinute = static_cast<WORD>(mi);
    st.wSecond = static_cast<WORD>(std::min(sec, 59));

    FILETIME ft{};
    if (!SystemTimeToFileTime(&st, &ft)) return std::nullopt;
    return filetime_to_unix(ft) - offset + (sec == 60 ? 1 : 0);
}

std::string format_local_hm(int64_t unix_sec) {
    const FILETIME ft = unix_to_filetime(unix_sec);
    SYSTEMTIME utc{}, local{};
    if (!FileTimeToSystemTime(&ft, &utc) || !SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local)) {
        return "00:00";
    }
    char buf[8];
    std::snprintf(buf, sizeof(buf), "%02u:%02u", local.wHour, local.wMinute);
    return buf;
}

bool reg_set_sz(const wchar_t* subkey, const wchar_t* name, const wchar_t* value) {
    const DWORD bytes = static_cast<DWORD>((std::wcslen(value) + 1) * sizeof(wchar_t));
    wchar_t cur[MAX_PATH + 32]{};
    DWORD size = sizeof(cur);
    // 同一値が登録済みなら書き込みを省略
    if (bytes <= sizeof(cur) &&
        RegGetValueW(HKEY_CURRENT_USER, subkey, name, RRF_RT_REG_SZ, nullptr, cur, &size) == ERROR_SUCCESS &&
        std::wcscmp(cur, value) == 0) {
        return true;
    }
    return RegSetKeyValueW(HKEY_CURRENT_USER, subkey, name, REG_SZ, value, bytes) == ERROR_SUCCESS;
}

bool reg_set_dword(const wchar_t* subkey, const wchar_t* name, uint32_t value) {
    DWORD cur = 0, size = sizeof(cur);
    if (RegGetValueW(HKEY_CURRENT_USER, subkey, name, RRF_RT_REG_DWORD, nullptr, &cur, &size) == ERROR_SUCCESS &&
        cur == value) {
        return true;
    }
    return RegSetKeyValueW(HKEY_CURRENT_USER, subkey, name, REG_DWORD, &value, sizeof(value)) == ERROR_SUCCESS;
}

void reg_delete_value(const wchar_t* subkey, const wchar_t* name) {
    RegDeleteKeyValueW(HKEY_CURRENT_USER, subkey, name);
}

bool reg_value_exists(const wchar_t* subkey, const wchar_t* name) {
    return RegGetValueW(HKEY_CURRENT_USER, subkey, name, RRF_RT_ANY, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
}

PowerState query_power_state() {
    SYSTEM_POWER_STATUS s{};
    return GetSystemPowerStatus(&s) ? PowerState{s.ACLineStatus == 0, s.SystemStatusFlag == 1} : PowerState{};
}

void enable_efficiency_mode() {
    PROCESS_POWER_THROTTLING_STATE s{};
    s.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    s.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | kIgnoreTimerRes;
    s.StateMask = s.ControlMask;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &s, sizeof(s));
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
}

void disable_ime_for_process() {
    ImmDisableIME(static_cast<DWORD>(-1));
}

void compact_heap() {
    HeapCompact(GetProcessHeap(), 0);
}

bool spawn_self(std::wstring_view args, std::string_view stdin_payload, bool wait) {
    wchar_t exe[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return false;

    std::wstring cmd = L"\"";
    cmd.append(exe, len).append(L"\" ").append(args);

    ScopedHandle read_pipe, write_pipe;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    BOOL inherit = FALSE;

    if (!stdin_payload.empty()) {
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        HANDLE r = nullptr, w = nullptr;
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
    const BOOL ok = CreateProcessW(exe, cmd.data(), nullptr, nullptr, inherit, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    read_pipe.reset();
    if (!ok) return false;

    ScopedHandle proc(pi.hProcess);
    CloseHandle(pi.hThread);

    if (write_pipe) {
        DWORD written = 0;
        WriteFile(write_pipe.get(), stdin_payload.data(), static_cast<DWORD>(stdin_payload.size()), &written, nullptr);
        write_pipe.reset();
    }
    if (wait) WaitForSingleObject(proc.get(), INFINITE);
    return true;
}

std::string read_stdin_utf8() {
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    if (!in || in == INVALID_HANDLE_VALUE) return {};

    std::string out;
    char buf[512];
    DWORD n = 0;
    while (ReadFile(in, buf, sizeof(buf), &n, nullptr) && n > 0) {
        out.append(buf, n);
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
    std::wstring s(path);
    for (size_t p = 3; (p = s.find_first_of(L"\\/", p)) != std::wstring::npos; ++p) {
        const wchar_t sep = s[p];
        s[p] = L'\0';
        CreateDirectoryW(s.c_str(), nullptr);
        s[p] = sep;
    }
    if (!s.empty()) CreateDirectoryW(s.c_str(), nullptr);
}

std::optional<std::vector<uint8_t>> read_file_bytes(std::wstring_view path) {
    const std::wstring p(path);
    ScopedHandle file(CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file) return std::nullopt;

    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file.get(), &size) || size.QuadPart < 0 || size.QuadPart > 16 * 1024 * 1024) {
        return std::nullopt;
    }

    std::vector<uint8_t> data(static_cast<size_t>(size.QuadPart));
    DWORD n = 0;
    if (!data.empty() && (!ReadFile(file.get(), data.data(), static_cast<DWORD>(data.size()), &n, nullptr) || n != data.size())) {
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

    const std::wstring p(path);
    ScopedHandle file(CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file) return false;

    DWORD written = 0;
    return content.empty() ||
           (WriteFile(file.get(), content.data(), static_cast<DWORD>(content.size()), &written, nullptr) &&
            written == content.size());
}

} // namespace mp
