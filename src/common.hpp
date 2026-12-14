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

/// Win32 HANDLE を RAII で安全に管理するラッパー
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

/// UTF-8 文字列を UTF-16 に変換する
std::wstring to_wide(std::string_view utf8);

/// UTF-16 文字列を UTF-8 に変換する
std::string to_utf8(std::wstring_view wide);

/// URL クエリ用にパーセントエンコードする
std::string url_encode(std::string_view s);

/// URL クエリ文字列をデコードする
std::string url_decode(std::string_view s);

/// XML / HTML 特殊文字をエスケープする
std::string escape_xml(std::string_view s);

/// FNV-1a 64bit ハッシュを計算する
uint64_t fnv1a_64(std::string_view s) noexcept;

/// UTF-8 の文字境界を保ったまま最大バイト数以内に切り詰める
std::string truncate_utf8(std::string_view s, size_t max_bytes);

/// 現在の UTC Unix 秒を返す
int64_t now_unix();

/// UTC Unix 秒を RFC3339 文字列 ("YYYY-MM-DDTHH:MM:SSZ") でフォーマットする
std::string format_utc_rfc3339(int64_t unix_sec);

/// RFC3339 文字列を UTC Unix 秒にパースする
std::optional<int64_t> parse_rfc3339(std::string_view s);

/// UTC Unix 秒をローカル時刻 "HH:MM" 形式でフォーマットする
std::string format_local_hm(int64_t unix_sec);

/// HKCU レジストリに文字列値を書き込む
bool reg_set_sz(std::wstring_view subkey, std::wstring_view name, std::wstring_view value);

/// HKCU レジストリに DWORD 値を書き込む
bool reg_set_dword(std::wstring_view subkey, std::wstring_view name, uint32_t value);

/// HKCU レジストリの値を削除する
void reg_delete_value(std::wstring_view subkey, std::wstring_view name);

/// HKCU レジストリに値が存在するか判定する
bool reg_value_exists(std::wstring_view subkey, std::wstring_view name);

/// バッテリー駆動中か判定する
bool is_on_battery();

/// Windows 効率モード（EcoQoS）を有効にして消費電力を抑える
void enable_efficiency_mode();

/// プロセス全体で IME の自動注入を無効化する
void disable_ime_for_process();

/// 解放済みヒープ領域を圧縮して OS へ返却する（強制ページアウトは行わない）
void compact_heap();

/// 自身の実行ファイルを短命子プロセスとして起動する（stdin 経由で任意データ受け渡し可）
bool spawn_self(std::wstring_view args, std::string_view stdin_payload = {}, bool wait = false);

/// 標準入力から UTF-8 ペイロードを読み込む（子プロセス受信用）
std::string read_stdin_utf8();

/// 多重起動防止ロックを取得する（すでに起動中なら空のハンドルを返す）
ScopedHandle acquire_single_instance_lock();

/// 中間ディレクトリを含めてディレクトリを作成する
void ensure_directory_tree(std::wstring_view path);

/// ファイルをバイト列として読み込む
std::optional<std::vector<uint8_t>> read_file_bytes(std::wstring_view path);

/// UTF-8 文字列をファイルに書き込む
bool write_file_utf8(std::wstring_view path, std::string_view content);

} // namespace mp
