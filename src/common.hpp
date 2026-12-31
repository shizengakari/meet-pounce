#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <windows.h>

namespace mp {

// Win32 HANDLE の RAII ラッパー
class ScopedHandle {
public:
    ScopedHandle() = default;
    explicit ScopedHandle(HANDLE h) noexcept : handle_(h) {}
    ~ScopedHandle() { reset(); }

    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;

    ScopedHandle(ScopedHandle&& o) noexcept : handle_(std::exchange(o.handle_, nullptr)) {}
    ScopedHandle& operator=(ScopedHandle&& o) noexcept {
        if (this != &o) reset(std::exchange(o.handle_, nullptr));
        return *this;
    }

    void reset(HANDLE h = nullptr) noexcept {
        if (*this) CloseHandle(handle_);
        handle_ = h;
    }

    HANDLE get() const noexcept { return handle_; }
    explicit operator bool() const noexcept {
        return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE;
    }

private:
    HANDLE handle_ = nullptr;
};

// 電源とバッテリー節約の状態
struct PowerState {
    bool on_battery = false;
    bool power_saver = false;
    bool operator==(const PowerState&) const = default;
};

// 文字コード・URL・XML 変換
std::wstring to_wide(std::string_view utf8);
std::string to_utf8(std::wstring_view wide);
std::string url_encode(std::string_view s);
std::string url_decode(std::string_view s);
std::string escape_xml(std::string_view s);

// ハッシュと UTF-8 文字列切り詰め
uint64_t fnv1a_64(std::string_view s) noexcept;
std::string truncate_utf8(std::string_view s, size_t max_bytes);

// 日時取得・RFC3339 変換・ローカル時刻整形
int64_t now_unix();
std::string format_utc_rfc3339(int64_t unix_sec);
std::optional<int64_t> parse_rfc3339(std::string_view s);
std::string format_local_hm(int64_t unix_sec);

// HKCU レジストリ操作
bool reg_set_sz(const wchar_t* subkey, const wchar_t* name, const wchar_t* value);
bool reg_set_dword(const wchar_t* subkey, const wchar_t* name, uint32_t value);
void reg_delete_value(const wchar_t* subkey, const wchar_t* name);
bool reg_value_exists(const wchar_t* subkey, const wchar_t* name);

// 電源状態・省電力・プロセス管理
PowerState query_power_state();
void enable_efficiency_mode();
void disable_ime_for_process();
void compact_heap();
bool spawn_self(std::wstring_view args, std::string_view stdin_payload = {}, bool wait = false);
std::string read_stdin_utf8();
ScopedHandle acquire_single_instance_lock();

// ファイル・ディレクトリ操作
void ensure_directory_tree(std::wstring_view path);
std::optional<std::vector<uint8_t>> read_file_bytes(std::wstring_view path);
bool write_file_utf8(std::wstring_view path, std::string_view content);

} // namespace mp
