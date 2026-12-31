#include "http.hpp"

#include "common.hpp"

#include <algorithm>

#include <winhttp.h>

namespace mp {
namespace {

constexpr wchar_t kUserAgent[] = L"MeetPounce/1.0";
constexpr int kHttpTimeoutMs = 15000;
constexpr size_t kMaxResponseBytes = 1024 * 1024;
constexpr size_t kMaxReserveBytes = 512 * 1024;

// WinHTTP ハンドルの RAII ラッパー
struct ScopedHInternet {
    HINTERNET h = nullptr;
    explicit ScopedHInternet(HINTERNET handle = nullptr) : h(handle) {}
    ~ScopedHInternet() { if (h) WinHttpCloseHandle(h); }
    ScopedHInternet(const ScopedHInternet&) = delete;
    ScopedHInternet& operator=(const ScopedHInternet&) = delete;
    explicit operator bool() const noexcept { return h != nullptr; }
};

// 数値型のレスポンスヘッダを取得
std::optional<DWORD> query_dword(HINTERNET req, DWORD flag) {
    DWORD val = 0, size = sizeof(val);
    if (!WinHttpQueryHeaders(req, flag | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                             &val, &size, WINHTTP_NO_HEADER_INDEX)) {
        return std::nullopt;
    }
    return val;
}

// 文字列型のレスポンスヘッダを UTF-8 で取得
std::string query_header_utf8(HINTERNET req, DWORD flag) {
    DWORD size = 0;
    WinHttpQueryHeaders(req, flag, WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &size, WINHTTP_NO_HEADER_INDEX);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || size < sizeof(wchar_t)) return {};

    std::wstring buf(size / sizeof(wchar_t), L'\0');
    if (!WinHttpQueryHeaders(req, flag, WINHTTP_HEADER_NAME_BY_INDEX, buf.data(), &size, WINHTTP_NO_HEADER_INDEX)) {
        return {};
    }
    buf.resize(size / sizeof(wchar_t));
    return to_utf8(buf);
}

} // namespace

HttpClient::HttpClient() {
    HINTERNET s = WinHttpOpen(kUserAgent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                              WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (s) {
        WinHttpSetTimeouts(s, kHttpTimeoutMs, kHttpTimeoutMs, kHttpTimeoutMs, kHttpTimeoutMs);
        DWORD decomp = WINHTTP_DECOMPRESSION_FLAG_ALL;
        WinHttpSetOption(s, WINHTTP_OPTION_DECOMPRESSION, &decomp, sizeof(decomp));
    }
    session_ = s;
}

HttpClient::~HttpClient() {
    if (session_) WinHttpCloseHandle(static_cast<HINTERNET>(session_));
}

std::optional<HttpResponse> HttpClient::get(
    std::string_view url,
    std::string_view bearer_token,
    std::string_view if_none_match) const {
    std::wstring headers;
    if (!bearer_token.empty()) headers += L"Authorization: Bearer " + to_wide(bearer_token) + L"\r\n";
    if (!if_none_match.empty()) headers += L"If-None-Match: " + to_wide(if_none_match) + L"\r\n";
    return request(L"GET", url, headers, {});
}

std::optional<HttpResponse> HttpClient::post_form(
    std::string_view url,
    std::initializer_list<std::pair<std::string_view, std::string_view>> params) const {
    std::string body;
    for (const auto& [k, v] : params) {
        if (!body.empty()) body += '&';
        body += url_encode(k) + '=' + url_encode(v);
    }
    return request(L"POST", url, L"Content-Type: application/x-www-form-urlencoded\r\n", body);
}

std::optional<HttpResponse> HttpClient::request(
    const wchar_t* method,
    std::string_view url,
    std::wstring_view headers,
    std::string_view body) const {
    if (!session_) return std::nullopt;

    const std::wstring wide_url = to_wide(url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    uc.dwHostNameLength = uc.dwUrlPathLength = uc.dwExtraInfoLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(wide_url.c_str(), static_cast<DWORD>(wide_url.size()), 0, &uc)) {
        return std::nullopt;
    }

    const std::wstring host(uc.lpszHostName, uc.dwHostNameLength);
    std::wstring path(uc.lpszUrlPath, uc.dwUrlPathLength);
    if (uc.dwExtraInfoLength > 0) path.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);

    ScopedHInternet conn(WinHttpConnect(static_cast<HINTERNET>(session_), host.c_str(), uc.nPort, 0));
    if (!conn) return std::nullopt;

    const DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    ScopedHInternet req(WinHttpOpenRequest(conn.h, method, path.c_str(), nullptr,
                                           WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags));
    if (!req) return std::nullopt;

    const wchar_t* hdr_ptr = headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.data();
    const DWORD hdr_len = static_cast<DWORD>(headers.size());
    void* body_ptr = body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(body.data());
    const DWORD body_len = static_cast<DWORD>(body.size());

    if (!WinHttpSendRequest(req.h, hdr_ptr, hdr_len, body_ptr, body_len, body_len, 0) ||
        !WinHttpReceiveResponse(req.h, nullptr)) {
        return std::nullopt;
    }

    const auto status = query_dword(req.h, WINHTTP_QUERY_STATUS_CODE);
    if (!status) return std::nullopt;

    HttpResponse res{static_cast<int>(*status), {}, query_header_utf8(req.h, WINHTTP_QUERY_ETAG)};
    if (auto len = query_dword(req.h, WINHTTP_QUERY_CONTENT_LENGTH); len && *len > 0) {
        res.body.reserve(std::min<size_t>(*len, kMaxReserveBytes));
    }

    char chunk[4096];
    DWORD avail = 0, read_now = 0;
    while (res.body.size() < kMaxResponseBytes && WinHttpQueryDataAvailable(req.h, &avail) && avail > 0) {
        const auto to_read = static_cast<DWORD>(std::min({static_cast<size_t>(avail), sizeof(chunk), kMaxResponseBytes - res.body.size()}));
        if (!WinHttpReadData(req.h, chunk, to_read, &read_now) || read_now == 0) break;
        res.body.append(chunk, read_now);
    }
    return res;
}

} // namespace mp
