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

/// WinHTTP ハンドルの RAII ラッパー
class ScopedHInternet {
public:
    explicit ScopedHInternet(HINTERNET h = nullptr) : handle_(h) {}
    ~ScopedHInternet() {
        if (handle_) WinHttpCloseHandle(handle_);
    }

    ScopedHInternet(const ScopedHInternet&) = delete;
    ScopedHInternet& operator=(const ScopedHInternet&) = delete;

    HINTERNET get() const noexcept { return handle_; }
    explicit operator bool() const noexcept { return handle_ != nullptr; }

private:
    HINTERNET handle_ = nullptr;
};

/// レスポンスヘッダを UTF-8 で取得
std::string query_header_utf8(HINTERNET req, DWORD info_level) {
    DWORD size = 0;
    WinHttpQueryHeaders(req, info_level, WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &size, WINHTTP_NO_HEADER_INDEX);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || size < sizeof(wchar_t)) {
        return {};
    }

    std::wstring buf(size / sizeof(wchar_t), L'\0');
    if (!WinHttpQueryHeaders(req, info_level, WINHTTP_HEADER_NAME_BY_INDEX, buf.data(), &size, WINHTTP_NO_HEADER_INDEX)) {
        return {};
    }
    buf.resize(size / sizeof(wchar_t));
    return to_utf8(buf);
}

} // namespace

HttpClient::HttpClient() {
    HINTERNET session = WinHttpOpen(
        kUserAgent,
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0);
    if (session) {
        WinHttpSetTimeouts(session, kHttpTimeoutMs, kHttpTimeoutMs, kHttpTimeoutMs, kHttpTimeoutMs);
        DWORD decomp = WINHTTP_DECOMPRESSION_FLAG_ALL;
        WinHttpSetOption(session, WINHTTP_OPTION_DECOMPRESSION, &decomp, sizeof(decomp));
    }
    session_ = session;
}

HttpClient::~HttpClient() {
    if (session_) {
        WinHttpCloseHandle(static_cast<HINTERNET>(session_));
    }
}

std::optional<HttpResponse> HttpClient::get(
    std::string_view url,
    std::string_view bearer_token,
    std::string_view if_none_match) const {
    std::wstring headers;
    if (!bearer_token.empty()) {
        headers += L"Authorization: Bearer ";
        headers += to_wide(bearer_token);
        headers += L"\r\n";
    }
    if (!if_none_match.empty()) {
        headers += L"If-None-Match: ";
        headers += to_wide(if_none_match);
        headers += L"\r\n";
    }
    return request(L"GET", url, headers, {});
}

std::optional<HttpResponse> HttpClient::post_form(
    std::string_view url,
    const std::vector<std::pair<std::string_view, std::string_view>>& params) const {
    std::string body;
    for (size_t i = 0; i < params.size(); ++i) {
        if (i > 0) body.push_back('&');
        body += url_encode(params[i].first);
        body.push_back('=');
        body += url_encode(params[i].second);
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
    uc.dwHostNameLength = static_cast<DWORD>(-1);
    uc.dwUrlPathLength = static_cast<DWORD>(-1);
    uc.dwExtraInfoLength = static_cast<DWORD>(-1);

    if (!WinHttpCrackUrl(wide_url.c_str(), static_cast<DWORD>(wide_url.size()), 0, &uc)) {
        return std::nullopt;
    }

    const std::wstring host(uc.lpszHostName, uc.dwHostNameLength);
    std::wstring path(uc.lpszUrlPath, uc.dwUrlPathLength);
    if (uc.dwExtraInfoLength > 0) {
        path.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    }

    ScopedHInternet conn(WinHttpConnect(static_cast<HINTERNET>(session_), host.c_str(), uc.nPort, 0));
    if (!conn) return std::nullopt;

    const DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    ScopedHInternet req(WinHttpOpenRequest(
        conn.get(), method, path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags));
    if (!req) return std::nullopt;

    const wchar_t* hdr_ptr = headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.data();
    const DWORD hdr_len = headers.empty() ? 0 : static_cast<DWORD>(headers.size());
    void* body_ptr = body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(body.data());
    const DWORD body_len = static_cast<DWORD>(body.size());

    if (!WinHttpSendRequest(req.get(), hdr_ptr, hdr_len, body_ptr, body_len, body_len, 0) ||
        !WinHttpReceiveResponse(req.get(), nullptr)) {
        return std::nullopt;
    }

    DWORD status_code = 0;
    DWORD status_size = sizeof(status_code);
    if (!WinHttpQueryHeaders(
            req.get(),
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX,
            &status_code,
            &status_size,
            WINHTTP_NO_HEADER_INDEX)) {
        return std::nullopt;
    }

    HttpResponse res;
    res.status = static_cast<int>(status_code);
    res.etag = query_header_utf8(req.get(), WINHTTP_QUERY_ETAG);

    DWORD content_len = 0;
    DWORD cl_size = sizeof(content_len);
    if (WinHttpQueryHeaders(
            req.get(),
            WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX,
            &content_len,
            &cl_size,
            WINHTTP_NO_HEADER_INDEX) &&
        content_len > 0) {
        res.body.reserve(std::min<size_t>(content_len, kMaxReserveBytes));
    }

    char chunk[4096];
    DWORD avail = 0;
    while (WinHttpQueryDataAvailable(req.get(), &avail) && avail > 0) {
        if (res.body.size() >= kMaxResponseBytes) break;
        const size_t remaining = kMaxResponseBytes - res.body.size();
        const DWORD cap = static_cast<DWORD>(std::min<size_t>(sizeof(chunk), remaining));
        const DWORD to_read = (avail < cap) ? avail : cap;
        DWORD read_now = 0;
        if (!WinHttpReadData(req.get(), chunk, to_read, &read_now) || read_now == 0) {
            break;
        }
        res.body.append(chunk, read_now);
    }

    return res;
}

} // namespace mp
