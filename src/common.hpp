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
#include <vector>

#include <windows.h>

namespace mp {

/// Win32 HANDLE の RAII ラッパー
class ScopedHandle {
public:
    ScopedHandle() = default;
    explicit ScopedHandle(HANDLE handle) : handle_(handle) {}
    ~ScopedHandle() { reset(); }

    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;

    ScopedHandle(ScopedHandle&& other) noexcept : handle_(other.handle_) {
        other.handle_ = nullptr;
    }

    ScopedHandle& operator=(ScopedHandle&& other) noexcept {
        if (this != &other) {
            reset();
            handle_ = other.handle_;
            other.handle_ = nullptr;
        }
        return *this;
    }

    void reset(HANDLE handle = nullptr) noexcept {
        if (handle_ && handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
        }
        handle_ = handle;
    }

    HANDLE get() const noexcept { return handle_; }
    explicit operator bool() const noexcept {
        return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE;
    }

private:
    HANDLE handle_ = nullptr;
};

/// 電源とバッテリー節約の状態
struct PowerState {
    bool on_battery = false;
    bool power_saver = false;

    bool operator==(const PowerState&) const = default;
};

/// UTF-8 を UTF-16 に変換
std::wstring to_wide(std::string_view utf8);

/// UTF-16 を UTF-8 に変換
std::string to_utf8(std::wstring_view wide);

/// URL パーセントエンコード
std::string url_encode(std::string_view s);

/// URL デコード
std::string url_decode(std::string_view s);

/// XML と HTML の特殊文字をエスケープ
std::string escape_xml(std::string_view s);

/// FNV-1a 64bit ハッシュを計算
uint64_t fnv1a_64(std::string_view s) noexcept;

/// UTF-8 の文字境界を保って切り詰め
std::string truncate_utf8(std::string_view s, size_t max_bytes);

/// 現在の UTC Unix 秒を取得
int64_t now_unix();

/// UTC Unix 秒を RFC3339 文字列へ変換
std::string format_utc_rfc3339(int64_t unix_sec);

/// RFC3339 文字列を UTC Unix 秒へ変換
std::optional<int64_t> parse_rfc3339(std::string_view s);

/// UTC Unix 秒をローカル時刻 HH:MM へ変換
std::string format_local_hm(int64_t unix_sec);

/// HKCU レジストリへ文字列を書き込み
bool reg_set_sz(std::wstring_view subkey, std::wstring_view name, std::wstring_view value);

/// HKCU レジストリへ DWORD を書き込み
bool reg_set_dword(std::wstring_view subkey, std::wstring_view name, uint32_t value);

/// HKCU レジストリ値を削除
void reg_delete_value(std::wstring_view subkey, std::wstring_view name);

/// HKCU レジストリ値の存在を確認
bool reg_value_exists(std::wstring_view subkey, std::wstring_view name);

/// 現在の電源状態を取得
PowerState query_power_state();

/// EcoQoS とタイマー解像度スロットリングを有効化
void enable_efficiency_mode();

/// プロセス全体の IME 注入を無効化
void disable_ime_for_process();

/// 解放済みヒープを圧縮して OS へ返却
void compact_heap();

/// 自身の exe を短命子プロセスとして起動
bool spawn_self(std::wstring_view args, std::string_view stdin_payload = {}, bool wait = false);

/// 標準入力から UTF-8 ペイロードを読み込み
std::string read_stdin_utf8();

/// 多重起動防止ロックを取得
ScopedHandle acquire_single_instance_lock();

/// 中間ディレクトリを含めて作成
void ensure_directory_tree(std::wstring_view path);

/// ファイルをバイト列で読み込み
std::optional<std::vector<uint8_t>> read_file_bytes(std::wstring_view path);

/// UTF-8 文字列をファイルへ書き込み
bool write_file_utf8(std::wstring_view path, std::string_view content);

} // namespace mp
