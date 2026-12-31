#include "settings_server.hpp"

#include "common.hpp"
#include "config.hpp"
#include "http.hpp"
#include "json.hpp"
#include "notification.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <unordered_map>

#include <shellapi.h>
#include <winsock2.h>
#include <ws2tcpip.h>

namespace mp {
namespace {

constexpr uint16_t kSettingsPort = 8989;
constexpr int kDefaultTimeoutMs = 600000;
constexpr int kCloseGraceTimeoutMs = 1500;

std::atomic<bool> g_server_running{false};

// 既定ブラウザで URL を開く
void open_browser(std::string_view url) {
    const std::wstring wurl = to_wide(url);
    ShellExecuteW(nullptr, L"open", wurl.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

// Winsock2 の RAII ラッパー
struct WsaScope {
    bool ok = false;
    WsaScope() {
        WSADATA wsa{};
        ok = (WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
    }
    ~WsaScope() { if (ok) WSACleanup(); }
};

// SOCKET の RAII ラッパー
struct ScopedSocket {
    SOCKET s = INVALID_SOCKET;
    explicit ScopedSocket(SOCKET sock = INVALID_SOCKET) : s(sock) {}
    ~ScopedSocket() { if (s != INVALID_SOCKET) closesocket(s); }
    ScopedSocket(const ScopedSocket&) = delete;
    ScopedSocket& operator=(const ScopedSocket&) = delete;
    explicit operator bool() const noexcept { return s != INVALID_SOCKET; }
};

// 前後の空白を除去
std::string trim(std::string_view s) {
    const auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string_view::npos) return {};
    const auto e = s.find_last_not_of(" \t\r\n");
    return std::string(s.substr(b, e - b + 1));
}

// クエリ文字列をキー・値マップへ分解
std::unordered_map<std::string, std::string> parse_query(std::string_view q) {
    std::unordered_map<std::string, std::string> map;
    while (!q.empty()) {
        const size_t amp = q.find('&');
        const std::string_view pair = q.substr(0, amp);
        if (!pair.empty()) {
            const size_t eq = pair.find('=');
            const std::string_view v = (eq == std::string_view::npos) ? std::string_view{} : pair.substr(eq + 1);
            map[url_decode(pair.substr(0, eq))] = url_decode(v);
        }
        if (amp == std::string_view::npos) break;
        q.remove_prefix(amp + 1);
    }
    return map;
}

// 範囲制限・既定値付きで整数をパース
template <typename T>
T parse_int_or(std::optional<std::string_view> s, T min_v, T max_v, T fallback) noexcept {
    T val = 0;
    if (!s) return fallback;
    const auto [ptr, ec] = std::from_chars(s->data(), s->data() + s->size(), val);
    return (ec == std::errc{} && ptr == s->data() + s->size()) ? std::clamp(val, min_v, max_v) : fallback;
}

// HTTP 200 レスポンスを送信
void send_http(SOCKET sock, std::string_view content_type, std::string_view body) {
    const std::string res = "HTTP/1.1 200 OK\r\nContent-Type: " + std::string(content_type) +
                            "\r\nContent-Length: " + std::to_string(body.size()) +
                            "\r\nConnection: close\r\n\r\n" + std::string(body);
    for (size_t sent = 0; sent < res.size();) {
        const int n = send(sock, res.data() + sent, static_cast<int>(res.size() - sent), 0);
        if (n <= 0) break;
        sent += static_cast<size_t>(n);
    }
}

// OAuth 認可コードをトークンとメールアドレスへ交換
bool exchange_oauth_code(std::string_view code, AppConfig& cfg) {
    const std::string redirect_uri = "http://127.0.0.1:" + std::to_string(kSettingsPort) + "/oauth-callback";
    HttpClient client;
    auto tres = client.post_form("https://oauth2.googleapis.com/token", {
        {"client_id", cfg.client_id},
        {"client_secret", cfg.client_secret},
        {"code", code},
        {"grant_type", "authorization_code"},
        {"redirect_uri", redirect_uri},
    });
    if (!tres || tres->status < 200 || tres->status >= 300) return false;

    auto tjson = parse_json(tres->body);
    if (!tjson) return false;
    std::string rt = tjson->get_string("refresh_token");
    const std::string at = tjson->get_string("access_token");
    if (rt.empty() || at.empty()) return false;

    auto ures = client.get("https://www.googleapis.com/oauth2/v2/userinfo", at);
    if (!ures || ures->status < 200 || ures->status >= 300) return false;

    auto ujson = parse_json(ures->body);
    std::string email = ujson ? ujson->get_string("email") : std::string{};
    if (email.empty()) return false;

    cfg.add_or_update_account(std::move(email), std::move(rt));
    return true;
}

// 通知ルールセクションの HTML を生成
std::string render_rule_section(std::string_view title, std::string_view pfx, const NotifyRule& rule) {
    static constexpr std::pair<const char*, const char*> kSounds[] = {
        {"calendar", "カレンダー通知音"},
        {"chimes", "チャイム音"},
        {"ring", "着信音"},
        {"alarm", "アラーム音"},
        {"generic", "Windows 標準通知音"},
        {"silent", "無音"},
    };

    const std::string p(pfx);
    std::string opts;
    for (const auto& [val, label] : kSounds) {
        opts += std::string("<option value=\"") + val + (rule.sound_type == val ? "\" selected>" : "\">") + label + "</option>";
    }

    return "<section class=\"sec\">"
           "<div class=\"sec-head\"><h2>" + std::string(title) + "</h2>"
           "<label class=\"check\"><input type=\"checkbox\" name=\"" + p + "_enabled\" value=\"1\"" +
           (rule.enabled ? " checked" : "") + ">通知する</label></div>"
           "<div class=\"grid\">"
           "<div class=\"field\"><label for=\"" + p + "_mins\">通知タイミング</label>"
           "<div class=\"unit\"><input type=\"number\" id=\"" + p + "_mins\" name=\"" + p + "_mins\" value=\"" +
           std::to_string(rule.minutes_before) + "\" min=\"0\" max=\"120\" required><span>分前</span></div></div>"
           "<div class=\"field\"><label for=\"" + p + "_vol\">音量 (0〜500%)</label>"
           "<div class=\"unit\"><input type=\"number\" id=\"" + p + "_vol\" name=\"" + p + "_vol\" value=\"" +
           std::to_string(rule.sound_volume) + "\" min=\"0\" max=\"500\" required><span>%</span></div></div>"
           "</div>"
           "<div class=\"field\"><label for=\"" + p + "_sound\">通知サウンド</label>"
           "<div class=\"sound-row\"><select id=\"" + p + "_sound\" name=\"" + p + "_sound\">" + opts + "</select>"
           "<button type=\"button\" class=\"btn\" onclick=\"testSound('" + p + "')\">テスト</button></div></div>"
           "</section>";
}

// 設定画面全体の HTML を生成
std::string render_settings_html(const AppConfig& cfg, bool startup_enabled) {
    std::string acc_html;
    if (cfg.accounts.empty()) {
        acc_html = "<p class=\"muted\">連携されているアカウントはありません</p>";
    } else {
        acc_html = "<div class=\"acc-list\">";
        for (const auto& acc : cfg.accounts) {
            const std::string esc = escape_xml(acc.email);
            acc_html += "<div class=\"acc-row\"><span>" + esc + "</span>"
                        "<button type=\"button\" class=\"btn btn-sm\" data-email=\"" + esc +
                        "\" onclick=\"removeAccount(this.dataset.email)\">解除</button></div>";
        }
        acc_html += "</div>";
    }

    std::string html;
    html.reserve(5120);
    html += R"HTML(<!DOCTYPE html>
<html lang="ja">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Meet Pounce 設定</title>
<style>
  :root {
    --bg: #ffffff;
    --text: #111827;
    --sub: #4b5563;
    --line: #e5e7eb;
    --border: #d1d5db;
    --accent: #2563eb;
  }
  * { box-sizing: border-box; }
  body {
    margin: 0;
    padding: 36px 20px 48px;
    background: var(--bg);
    color: var(--text);
    font-family: 'Segoe UI', 'Yu Gothic UI', Meiryo, sans-serif;
    font-size: 14px;
    line-height: 1.5;
  }
  .wrap { max-width: 460px; margin: 0 auto; }
  h1 { font-size: 20px; font-weight: 700; margin: 0 0 16px; letter-spacing: -0.01em; }
  h2 { font-size: 15px; font-weight: 600; margin: 0; }
  .sec { padding: 20px 0; border-top: 1px solid var(--line); }
  .sec-head { display: flex; justify-content: space-between; align-items: center; margin-bottom: 14px; }
  .steps { margin: 10px 0 16px; padding-left: 20px; color: var(--sub); font-size: 13px; line-height: 1.65; }
  .steps a { color: var(--accent); text-decoration: none; }
  .steps a:hover { text-decoration: underline; }
  .grid { display: grid; grid-template-columns: 1fr 1fr; gap: 12px; }
  .field { margin-bottom: 12px; }
  .field:last-child { margin-bottom: 0; }
  .field label { display: block; font-size: 13px; color: var(--sub); margin-bottom: 4px; }
  input[type="text"], input[type="number"], select {
    width: 100%;
    height: 36px;
    padding: 0 10px;
    background: var(--bg);
    color: var(--text);
    border: 1px solid var(--border);
    border-radius: 6px;
    font: inherit;
    font-variant-numeric: tabular-nums;
    outline: none;
  }
  input[type="text"]:focus, input[type="number"]:focus, select:focus, .unit:focus-within {
    border-color: var(--accent);
  }
  .unit {
    display: flex;
    align-items: center;
    border: 1px solid var(--border);
    border-radius: 6px;
    padding-right: 10px;
  }
  .unit input[type="number"] { border: none; height: 34px; padding-right: 6px; }
  .unit span { color: var(--sub); font-size: 13px; white-space: nowrap; }
  .sound-row { display: flex; gap: 8px; }
  .sound-row select { flex: 1; }
  .acc-list { margin-bottom: 10px; }
  .acc-row { display: flex; justify-content: space-between; align-items: center; padding: 6px 0; }
  .muted { color: var(--sub); font-size: 13px; margin: 4px 0 10px; }
  .check { display: inline-flex; align-items: center; gap: 6px; cursor: pointer; user-select: none; }
  .check input { accent-color: var(--accent); width: 15px; height: 15px; margin: 0; }
  .btn {
    height: 36px;
    padding: 0 12px;
    background: var(--bg);
    color: var(--text);
    border: 1px solid var(--border);
    border-radius: 6px;
    font: inherit;
    cursor: pointer;
    white-space: nowrap;
  }
  .btn:hover { background: #f9fafb; }
  .btn-sm { height: 28px; padding: 0 10px; font-size: 13px; color: var(--sub); }
  .btn-sm:hover { color: #dc2626; border-color: #fca5a5; background: #fef2f2; }
  .btn-primary {
    width: 100%;
    height: 40px;
    margin-top: 4px;
    background: var(--accent);
    color: #ffffff;
    border: none;
    border-radius: 6px;
    font: inherit;
    font-weight: 600;
    cursor: pointer;
  }
  .btn-primary:hover { background: #1d4ed8; }
  @media (max-width: 440px) { .grid { grid-template-columns: 1fr; } }
</style>
</head>
<body>
<main class="wrap">
  <h1>Meet Pounce 設定</h1>
  <form onsubmit="saveSettings(event)">
    <section class="sec">
      <h2>Google カレンダー連携</h2>
      <ol class="steps">
        <li><a href="https://console.cloud.google.com/apis/credentials" target="_blank" rel="noopener">Google Cloud Console</a> でプロジェクトを作成し、Google Calendar API を有効化</li>
        <li>「認証情報を作成」から OAuth クライアント ID（デスクトップ アプリ）を作成</li>
        <li>発行された Client ID と Client Secret を入力してアカウントを追加</li>
      </ol>
      <div class="field">
        <label for="client_id">Client ID</label>
        <input type="text" id="client_id" name="client_id" value=")HTML";
    html += escape_xml(cfg.client_id);
    html += R"HTML(" placeholder="xxxx.apps.googleusercontent.com" required>
      </div>
      <div class="field">
        <label for="client_secret">Client Secret</label>
        <input type="text" id="client_secret" name="client_secret" value=")HTML";
    html += escape_xml(cfg.client_secret);
    html += R"HTML(" placeholder="GOCSPX-xxxx" required>
      </div>
      <div class="field">
        <label>連携アカウント</label>)HTML";
    html += acc_html;
    html += R"HTML(<button type="button" class="btn" onclick="addAccount()">Google アカウントを追加</button>
      </div>
    </section>)HTML";
    html += render_rule_section("オンライン会議 (Meet / Zoom / Teams / Webex)", "m", cfg.meeting);
    html += render_rule_section("通常の予定", "e", cfg.event);
    html += R"HTML(<section class="sec">
      <label class="check">
        <input type="checkbox" name="startup" value="1")HTML";
    html += startup_enabled ? " checked" : "";
    html += R"HTML(>Windows 起動時に自動起動する
      </label>
    </section>
    <button type="submit" id="save_btn" class="btn-primary">設定を保存</button>
  </form>
</main>
<script>
let reloading = false;
window.addEventListener('pagehide', () => { if (!reloading) navigator.sendBeacon('/close'); });
function reloadPage() { reloading = true; location.replace('/'); }
function addAccount() {
  const cid = encodeURIComponent(document.getElementById('client_id').value.trim());
  const csec = encodeURIComponent(document.getElementById('client_secret').value.trim());
  window.open('/add-account?client_id=' + cid + '&client_secret=' + csec, 'oauth', 'width=520,height=640');
}
async function removeAccount(email) {
  await fetch('/remove-account?email=' + encodeURIComponent(email));
  reloadPage();
}
async function saveSettings(e) {
  e.preventDefault();
  reloading = true;
  await fetch('/save?' + new URLSearchParams(new FormData(e.target)));
  document.getElementById('save_btn').textContent = '保存しました';
  window.open('', '_self').close();
  window.close();
}
function testSound(p) {
  const q = new URLSearchParams({
    sound: document.getElementById(p + '_sound').value,
    volume: document.getElementById(p + '_vol').value,
    mins: document.getElementById(p + '_mins').value,
    kind: p === 'e' ? 'event' : 'meeting',
  });
  fetch('/test-sound?' + q);
}
</script>
</body>
</html>)HTML";
    return html;
}

// 1 リクエストを処理しサーバー終了要否を返す
bool handle_request(SOCKET client, int& timeout_ms) {
    char buf[4096];
    const int n = recv(client, buf, sizeof(buf), 0);
    if (n <= 0) return false;

    const std::string_view req(buf, static_cast<size_t>(n));
    const std::string_view line = req.substr(0, req.find("\r\n"));
    const size_t sp1 = line.find(' ');
    const size_t sp2 = (sp1 == std::string_view::npos) ? std::string_view::npos : line.find(' ', sp1 + 1);
    if (sp2 == std::string_view::npos) return false;

    const std::string_view target = line.substr(sp1 + 1, sp2 - sp1 - 1);
    const size_t qpos = target.find('?');
    const std::string_view path = target.substr(0, qpos);
    const auto query = parse_query(qpos == std::string_view::npos ? std::string_view{} : target.substr(qpos + 1));

    auto qget = [&](const std::string& key) -> std::optional<std::string_view> {
        if (auto it = query.find(key); it != query.end()) return it->second;
        return std::nullopt;
    };

    if (path == "/") {
        send_http(client, "text/html; charset=utf-8", render_settings_html(AppConfig::load(), is_startup_enabled()));
        return false;
    }

    if (path == "/save") {
        const AppConfig orig = AppConfig::load();
        AppConfig cfg = orig;
        if (auto v = qget("client_id")) cfg.client_id = trim(*v);
        if (auto v = qget("client_secret")) cfg.client_secret = trim(*v);

        auto apply_rule = [&](const std::string& p, NotifyRule& rule) {
            rule.enabled = (qget(p + "_enabled") == "1");
            rule.minutes_before = parse_int_or<uint32_t>(qget(p + "_mins"), 0, 120, rule.minutes_before);
            if (auto v = qget(p + "_sound")) rule.sound_type = std::string(*v);
            rule.sound_volume = parse_int_or<uint32_t>(qget(p + "_vol"), 0, 500, rule.sound_volume);
        };
        apply_rule("m", cfg.meeting);
        apply_rule("e", cfg.event);

        if (cfg != orig) cfg.save();
        if (const bool startup = (qget("startup") == "1"); startup != is_startup_enabled()) {
            set_startup(startup);
        }
        send_http(client, "text/plain", "OK");
        return true;
    }

    if (path == "/close") {
        send_http(client, "text/plain", "OK");
        timeout_ms = kCloseGraceTimeoutMs;
        return false;
    }

    if (path == "/test-sound") {
        const std::string_view sound = qget("sound").value_or("calendar");
        const uint32_t vol = parse_int_or<uint32_t>(qget("volume"), 0, 500, 200);
        const int64_t mins = parse_int_or<int64_t>(qget("mins"), 0, 120, 1);
        const bool is_event = (qget("kind") == "event");
        show_meeting_toast(
            is_event ? "テスト予定" : "テストミーティング",
            is_event ? "予定" : "Meet",
            is_event ? "" : "https://meet.google.com",
            mins, sound, vol);
        send_http(client, "text/plain", "OK");
        return false;
    }

    if (path == "/add-account") {
        const AppConfig orig = AppConfig::load();
        AppConfig cfg = orig;
        if (auto v = qget("client_id")) if (auto t = trim(*v); !t.empty()) cfg.client_id = std::move(t);
        if (auto v = qget("client_secret")) if (auto t = trim(*v); !t.empty()) cfg.client_secret = std::move(t);
        if (cfg != orig) cfg.save();

        const std::string html = (cfg.client_id.empty() || cfg.client_secret.empty())
            ? "<script>alert('先に Client ID と Client Secret を入力してください。'); window.close();</script>"
            : "<script>location.replace('https://accounts.google.com/o/oauth2/v2/auth?client_id=" +
              url_encode(cfg.client_id) + "&redirect_uri=http://127.0.0.1:" + std::to_string(kSettingsPort) +
              "/oauth-callback&response_type=code&scope=https://www.googleapis.com/auth/calendar.readonly%20https://www.googleapis.com/auth/userinfo.email&access_type=offline&prompt=consent');</script>";
        send_http(client, "text/html; charset=utf-8", html);
        return false;
    }

    if (path == "/oauth-callback") {
        if (auto code = qget("code")) {
            AppConfig cfg = AppConfig::load();
            exchange_oauth_code(*code, cfg);
        }
        send_http(client, "text/html; charset=utf-8",
                  "<script>if(window.opener){window.opener.reloadPage();window.close();}else{location.replace('/');}</script>");
        return false;
    }

    if (path == "/remove-account") {
        if (auto email = qget("email")) AppConfig::load().remove_account(*email);
        send_http(client, "text/plain", "OK");
        return false;
    }

    send_http(client, "text/plain", "Not Found");
    return false;
}

} // namespace

void run_settings_server() {
    const std::string url = "http://127.0.0.1:" + std::to_string(kSettingsPort);
    bool expected = false;
    if (!g_server_running.compare_exchange_strong(expected, true)) {
        open_browser(url);
        return;
    }
    struct ResetGuard { ~ResetGuard() { g_server_running.store(false); } } reset_guard;

    WsaScope wsa;
    if (!wsa.ok) return;

    ScopedSocket listener(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (!listener) return;

    const BOOL reuse = TRUE;
    setsockopt(listener.s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kSettingsPort);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (bind(listener.s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR ||
        listen(listener.s, SOMAXCONN) == SOCKET_ERROR) {
        open_browser(url);
        return;
    }

    open_browser(url);

    int timeout_ms = kDefaultTimeoutMs;
    while (true) {
        fd_set read_set{};
        FD_ZERO(&read_set);
        FD_SET(listener.s, &read_set);

        timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
        if (select(0, &read_set, nullptr, nullptr, &tv) <= 0) break;

        timeout_ms = kDefaultTimeoutMs;
        ScopedSocket client(accept(listener.s, nullptr, nullptr));
        if (!client) continue;

        const DWORD recv_timeout = 5000;
        setsockopt(client.s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&recv_timeout), sizeof(recv_timeout));
        if (handle_request(client.s, timeout_ms)) break;
    }
}

} // namespace mp
