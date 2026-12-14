#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mp {

/// WinHTTP レスポンス情報
struct HttpResponse {
    int status = 0;
    std::string body;
    std::string etag;
};

/// WinHTTP を利用した軽量 HTTPS クライアント
class HttpClient {
public:
    HttpClient();
    ~HttpClient();

    HttpClient(const HttpClient&) = delete;
    HttpClient& operator=(const HttpClient&) = delete;

    /// Bearer 認証付き GET リクエストを送信する
    std::optional<HttpResponse> get(
        std::string_view url,
        std::string_view bearer_token,
        std::string_view if_none_match = {}) const;

    /// application/x-www-form-urlencoded で POST リクエストを送信する
    std::optional<HttpResponse> post_form(
        std::string_view url,
        const std::vector<std::pair<std::string_view, std::string_view>>& params) const;

private:
    std::optional<HttpResponse> request(
        const wchar_t* method,
        std::string_view url,
        std::wstring_view headers,
        std::string_view body) const;

    void* session_ = nullptr;
};

} // namespace mp
