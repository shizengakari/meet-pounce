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

/// 既定ブラウザで URL を開く
void open_browser(std::string_view url) {
    const std::wstring wurl = to_wide(url);
    ShellExecuteW(nullptr, L"open", wurl.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

/// Winsock2 の RAII ラッパー
class WsaScope {
public:
    WsaScope() {
        WSADATA wsa{};
        ok_ = (WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
    }
    ~WsaScope() {
        if (ok_) WSACleanup();
    }
    bool ok() const noexcept { return ok_; }

private:
    bool ok_ = false;
};

/// SOCKET の RAII ラッパー
class ScopedSocket {
public:
    explicit ScopedSocket(SOCKET s = INVALID_SOCKET) : sock_(s) {}
    ~ScopedSocket() {
        if (sock_ != INVALID_SOCKET) closesocket(sock_);
    }

    ScopedSocket(const ScopedSocket&) = delete;
    ScopedSocket& operator=(const ScopedSocket&) = delete;

    SOCKET get() const noexcept { return sock_; }
    explicit operator bool() const noexcept { return sock_ != INVALID_SOCKET; }

private:
    SOCKET sock_ = INVALID_SOCKET;
};

/// 前後の空白を除去
std::string trim(std::string_view s) {
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    size_t e = s.size();
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    return std::string(s.substr(b, e - b));
}

/// クエリ文字列を分解
std::unordered_map<std::string, std::string> parse_query(std::string_view q) {
    std::unordered_map<std::string, std::string> map;
    while (!q.empty()) {
        const size_t amp = q.find('&');
        const std::string_view pair = (amp == std::string_view::npos) ? q : q.substr(0, amp);
        if (!pair.empty()) {
            const size_t eq = pair.find('=');
            const std::string_view k = (eq == std::string_view::npos) ? pair : pair.substr(0, eq);
            const std::string_view v = (eq == std::string_view::npos) ? std::string_view{} : pair.substr(eq + 1);
            map[url_decode(k)] = url_decode(v);
        }
        if (amp == std::string_view::npos) break;
        q.remove_prefix(amp + 1);
    }
    return map;
}

/// 範囲制限付きで整数パース
template <typename T>
std::optional<T> parse_clamped_int(std::string_view s, T min_v, T max_v) {
    T val = 0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val);
    if (ec != std::errc{} || ptr != s.data() + s.size()) return std::nullopt;
    return std::clamp(val, min_v, max_v);
}

/// 全バイトをソケットへ送信
void send_all(SOCKET sock, std::string_view data) {
    size_t sent = 0;
    while (sent < data.size()) {
        const int n = send(sock, data.data() + sent, static_cast<int>(data.size() - sent), 0);
        if (n <= 0) break;
        sent += static_cast<size_t>(n);
    }
}

/// HTTP 200 レスポンスを送信
void send_http(SOCKET sock, std::string_view content_type, std::string_view body) {
    std::string header = "HTTP/1.1 200 OK\r\nContent-Type: ";
    header += content_type;
    header += "\r\nContent-Length: " + std::to_string(body.size());
    header += "\r\nConnection: close\r\n\r\n";
    send_all(sock, header);
    send_all(sock, body);
}

/// OAuth コードをトークンとメールへ交換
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
    std::string at = tjson->get_string("access_token");
    if (rt.empty() || at.empty()) return false;

    auto ures = client.get("https://www.googleapis.com/oauth2/v2/userinfo", at);
    if (!ures || ures->status < 200 || ures->status >= 300) return false;

    auto ujson = parse_json(ures->body);
    if (!ujson) return false;
    std::string email = ujson->get_string("email");
    if (email.empty()) return false;

    cfg.add_or_update_account(std::move(email), std::move(rt));
    return true;
}

/// 通知ルールカードの HTML を生成
std::string render_notify_card(
    std::string_view title,
    std::string_view enable_name,
    bool enabled,
    std::string_view mins_name,
    uint32_t mins_val,
    std::string_view sound_name,
    std::string_view sound_val,
    std::string_view vol_name,
    uint32_t vol_val,
    std::string_view kind) {
    static constexpr std::pair<const char*, const char*> kSounds[] = {
        {"calendar", "カレンダー通知音"},
        {"chimes", "チャイム音"},
        {"ring", "着信音"},
        {"alarm", "アラーム音"},
        {"generic", "Windows標準通知音"},
        {"silent", "無音"},
    };

    std::string opts;
    for (const auto& [val, label] : kSounds) {
        opts += "<option value=\"";
        opts += val;
        opts += (sound_val == val) ? "\" selected>" : "\">";
        opts += label;
        opts += "</option>";
    }

    std::string html;
    html.reserve(1024);
    html += "<div class=\"card\"><div class=\"row\" style=\"margin-bottom:14px;\"><span class=\"card-title\" style=\"margin:0;\">";
    html += title;
    html += "</span><label class=\"checkbox-label\" style=\"color:#60A5FA;font-weight:600;\"><input type=\"checkbox\" name=\"";
    html += enable_name;
    html += "\" value=\"1\" ";
    html += enabled ? "checked" : "";
    html += "><span>通知 ON</span></label></div><div class=\"grid-2\"><div class=\"field\"><label>通知タイミング <span class=\"hint\">(0〜120)</span></label><div class=\"input-unit\"><input type=\"number\" id=\"";
    html += mins_name;
    html += "\" name=\"";
    html += mins_name;
    html += "\" value=\"" + std::to_string(mins_val) + "\" min=\"0\" max=\"120\" required><span>分前</span></div></div><div class=\"field\"><label>音量ブースト <span class=\"hint\">(0〜500%)</span></label><div class=\"input-unit\"><input type=\"number\" id=\"";
    html += vol_name;
    html += "\" name=\"";
    html += vol_name;
    html += "\" value=\"" + std::to_string(vol_val) + "\" min=\"0\" max=\"500\" required><span>%</span></div></div></div><div class=\"field\" style=\"margin-top:12px;\"><div class=\"row\" style=\"margin-bottom:6px;\"><label style=\"margin:0;\">通知サウンド</label><button type=\"button\" class=\"btn-secondary\" onclick=\"testSound('";
    html += sound_name;
    html += "','";
    html += vol_name;
    html += "','";
    html += mins_name;
    html += "','";
    html += kind;
    html += "')\" style=\"padding:3px 10px;font-size:12px;\">試聴テスト</button></div><select id=\"";
    html += sound_name;
    html += "\" name=\"";
    html += sound_name;
    html += "\">";
    html += opts;
    html += "</select></div></div>";
    return html;
}

/// 設定画面の HTML を生成
std::string render_settings_html(const AppConfig& cfg, bool startup_enabled) {
    std::string acc_rows;
    if (cfg.accounts.empty()) {
        acc_rows = "<p style='color:#64748B;font-size:13px;margin:4px 0 10px 0;'>連携アカウントはありません</p>";
    } else {
        for (const auto& acc : cfg.accounts) {
            const std::string email_esc = escape_xml(acc.email);
            acc_rows += "<div class=\"row\" style=\"margin-bottom:8px;\"><span style=\"font-size:13.5px;color:#F8FAFC;\">";
            acc_rows += email_esc;
            acc_rows += "</span><button type=\"button\" data-email=\"";
            acc_rows += email_esc;
            acc_rows += "\" onclick=\"removeAccount(this.dataset.email)\" class=\"btn-danger\" style=\"padding:4px 10px;font-size:12px;cursor:pointer;font-family:inherit;\">解除</button></div>";
        }
    }

    const std::string meeting_card = render_notify_card(
        "オンライン会議 (Meet / Zoom / Teams 等)", "meeting_enabled", cfg.meeting_enabled,
        "notify_minutes", cfg.notify_minutes_before, "sound_type", cfg.sound_type,
        "sound_volume", cfg.sound_volume, "meeting");

    const std::string event_card = render_notify_card(
        "通常の予定 (URLなし)", "event_enabled", cfg.event_enabled,
        "event_notify_minutes", cfg.event_notify_minutes_before, "event_sound_type", cfg.event_sound_type,
        "event_sound_volume", cfg.event_sound_volume, "event");

    std::string html;
    html.reserve(6144);
    html += R"HTML(<!DOCTYPE html>
<html lang="ja">
<head>
<meta charset="utf-8">
<title>Meet Pounce 設定</title>
<style>
  body { background:#0B0F17; color:#F8FAFC; font-family:'Segoe UI','BIZ UDPGothic','Yu Gothic UI',Meiryo,sans-serif; display:flex; justify-content:center; padding:36px 16px; margin:0; line-height:1.5; }
  .container { width:100%; max-width:500px; }
  .title { font-size:17px; font-weight:700; color:#F8FAFC; margin:0 0 18px 0; letter-spacing:0.4px; }
  .card { background:#111827; border:1px solid #1E293B; border-radius:10px; padding:18px 20px; margin-bottom:14px; }
  .card-title { font-size:13px; font-weight:700; color:#E2E8F0; }
  .guide-box { background:#0F172A; border:1px solid #1E293B; border-radius:8px; padding:12px 14px; margin-bottom:14px; }
  .guide-steps { margin:0; padding-left:18px; font-size:12.5px; color:#CBD5E1; line-height:1.65; }
  .guide-steps li { margin-bottom:3px; }
  .guide-link { color:#38BDF8; font-weight:600; text-decoration:none; }
  .guide-link:hover { text-decoration:underline; }
  .grid-2 { display:grid; grid-template-columns:1fr 1fr; gap:12px; }
  .field { margin-bottom:12px; }
  .field:last-child { margin-bottom:0; }
  .field label { display:block; font-size:12.5px; color:#CBD5E1; margin-bottom:6px; font-weight:500; }
  .hint { color:#64748B; font-size:11.5px; font-weight:400; }
  input[type="text"], input[type="number"], select { width:100%; box-sizing:border-box; background:#0B0F17; border:1px solid #1F2937; color:#F8FAFC; padding:8px 12px; border-radius:6px; font-size:13.5px; font-family:inherit; outline:none; }
  input[type="text"]:focus, input[type="number"]:focus, select:focus { border-color:#3B82F6; }
  .input-unit { display:flex; align-items:center; background:#0B0F17; border:1px solid #1F2937; border-radius:6px; padding-right:10px; }
  .input-unit:focus-within { border-color:#3B82F6; }
  .input-unit input { border:none; background:transparent; padding-right:4px; }
  .input-unit span { color:#94A3B8; font-size:12.5px; white-space:nowrap; user-select:none; }
  .row { display:flex; justify-content:space-between; align-items:center; }
  .btn { background:#2563EB; color:#FFFFFF; border:none; border-radius:8px; padding:11px 16px; font-size:14px; font-weight:600; font-family:inherit; cursor:pointer; width:100%; }
  .btn:hover { background:#1D4ED8; }
  .btn-secondary { background:#1E293B; color:#E2E8F0; padding:6px 12px; font-size:12.5px; border-radius:6px; text-decoration:none; border:1px solid #334155; display:inline-block; cursor:pointer; font-family:inherit; }
  .btn-secondary:hover { background:#334155; }
  .btn-danger { background:#7F1D1D; color:#FCA5A5; border-radius:5px; border:none; }
  .btn-danger:hover { background:#991B1B; }
  .checkbox-label { display:flex; align-items:center; gap:7px; font-size:13px; color:#E2E8F0; cursor:pointer; user-select:none; }
</style>
</head>
<body>
<div class="container">
  <div class="title">Meet Pounce 設定</div>
  <form onsubmit="saveSettings(event)">
    <div class="card">
      <div class="card-title" style="margin-bottom:10px;">Google カレンダー連携</div>
      <div class="guide-box">
        <ol class="guide-steps">
          <li><a href="https://console.cloud.google.com/apis/credentials" target="_blank" class="guide-link">Google Cloud ↗</a> でプロジェクトを作成し、<strong>Google Calendar API</strong> を有効化</li>
          <li>「認証情報を作成」→「OAuth クライアント ID」（種類: <strong>デスクトップ アプリ</strong>）を作成</li>
          <li>発行された Client ID と Client Secret を下に入力</li>
        </ol>
      </div>
      <div class="field">
        <label>Client ID</label>
        <input type="text" id="client_id" name="client_id" value=")HTML";
    html += escape_xml(cfg.client_id);
    html += R"HTML(" placeholder="xxxx.apps.googleusercontent.com" required>
      </div>
      <div class="field">
        <label>Client Secret</label>
        <input type="text" id="client_secret" name="client_secret" value=")HTML";
    html += escape_xml(cfg.client_secret);
    html += R"HTML(" placeholder="GOCSPX-xxxx" required>
      </div>
      <div style="margin-top:14px;padding-top:12px;border-top:1px solid #1E293B;">
        <label style="display:block;font-size:12.5px;color:#CBD5E1;margin-bottom:6px;font-weight:500;">連携済みアカウント</label>)HTML";
    html += acc_rows;
    html += R"HTML(<button type="button" onclick="addAccount()" class="btn-secondary">+ Google アカウントを追加</button>
      </div>
    </div>)HTML";
    html += meeting_card;
    html += event_card;
    html += R"HTML(<div class="card">
      <label class="checkbox-label">
        <input type="checkbox" name="startup" value="1" )HTML";
    html += startup_enabled ? "checked" : "";
    html += R"HTML(>
        <span>Windows 起動時に自動起動する</span>
      </label>
    </div>
    <button type="submit" id="save_btn" class="btn">設定を保存</button>
  </form>
</div>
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
  const q = new URLSearchParams(new FormData(e.target)).toString();
  await fetch('/save?' + q);
  window.open('', '_self').close();
  window.close();
}
function testSound(soundId, volId, minsId, kind) {
  const sound = document.getElementById(soundId).value;
  const vol = document.getElementById(volId).value;
  const mins = document.getElementById(minsId).value;
  fetch('/test-sound?sound=' + sound + '&volume=' + vol + '&mins=' + mins + '&kind=' + kind);
}
</script>
</body>
</html>)HTML";
    return html;
}

/// 1 リクエストを処理し終了要否を返す
bool handle_request(SOCKET client, int& timeout_ms) {
    char buf[4096];
    const int n = recv(client, buf, sizeof(buf), 0);
    if (n <= 0) return false;

    const std::string_view req(buf, static_cast<size_t>(n));
    const size_t eol = req.find("\r\n");
    const std::string_view line = (eol == std::string_view::npos) ? req : req.substr(0, eol);

    const size_t sp1 = line.find(' ');
    if (sp1 == std::string_view::npos) return false;
    const size_t sp2 = line.find(' ', sp1 + 1);
    if (sp2 == std::string_view::npos) return false;

    const std::string_view target = line.substr(sp1 + 1, sp2 - sp1 - 1);
    const size_t qpos = target.find('?');
    const std::string_view path = (qpos == std::string_view::npos) ? target : target.substr(0, qpos);
    const auto query = parse_query((qpos == std::string_view::npos) ? std::string_view{} : target.substr(qpos + 1));

    auto qget = [&](const char* key) -> std::optional<std::string_view> {
        if (auto it = query.find(key); it != query.end()) return it->second;
        return std::nullopt;
    };

    if (path == "/") {
        const AppConfig cfg = AppConfig::load();
        send_http(client, "text/html; charset=utf-8", render_settings_html(cfg, is_startup_enabled()));
    } else if (path == "/save") {
        const AppConfig orig_cfg = AppConfig::load();
        AppConfig cfg = orig_cfg;
        if (auto v = qget("client_id")) cfg.client_id = trim(*v);
        if (auto v = qget("client_secret")) cfg.client_secret = trim(*v);

        cfg.meeting_enabled = (qget("meeting_enabled") == std::optional<std::string_view>("1"));
        if (auto v = qget("notify_minutes")) {
            if (auto m = parse_clamped_int<uint32_t>(*v, 0, 120)) cfg.notify_minutes_before = *m;
        }
        if (auto v = qget("sound_type")) cfg.sound_type = std::string(*v);
        if (auto v = qget("sound_volume")) {
            if (auto vol = parse_clamped_int<uint32_t>(*v, 0, 500)) cfg.sound_volume = *vol;
        }

        cfg.event_enabled = (qget("event_enabled") == std::optional<std::string_view>("1"));
        if (auto v = qget("event_notify_minutes")) {
            if (auto m = parse_clamped_int<uint32_t>(*v, 0, 120)) cfg.event_notify_minutes_before = *m;
        }
        if (auto v = qget("event_sound_type")) cfg.event_sound_type = std::string(*v);
        if (auto v = qget("event_sound_volume")) {
            if (auto vol = parse_clamped_int<uint32_t>(*v, 0, 500)) cfg.event_sound_volume = *vol;
        }

        if (cfg != orig_cfg) cfg.save();
        const bool want_startup = (qget("startup") == std::optional<std::string_view>("1"));
        if (want_startup != is_startup_enabled()) set_startup(want_startup);
        send_http(client, "text/plain", "OK");
        return true;
    } else if (path == "/close") {
        send_http(client, "text/plain", "OK");
        timeout_ms = kCloseGraceTimeoutMs;
    } else if (path == "/test-sound") {
        const std::string_view sound = qget("sound").value_or("calendar");
        uint32_t vol = 200;
        if (auto v = qget("volume")) {
            if (auto parsed = parse_clamped_int<uint32_t>(*v, 0, 500)) vol = *parsed;
        }
        int64_t mins = 1;
        if (auto v = qget("mins")) {
            if (auto parsed = parse_clamped_int<int64_t>(*v, 0, 120)) mins = *parsed;
        }
        const bool is_event = (qget("kind") == std::optional<std::string_view>("event"));
        show_meeting_toast(
            is_event ? "テスト予定" : "テストミーティング",
            is_event ? "予定" : "Meet",
            is_event ? "" : "https://meet.google.com",
            mins, sound, vol);
        send_http(client, "text/plain", "OK");
    } else if (path == "/add-account") {
        const AppConfig orig_cfg = AppConfig::load();
        AppConfig cfg = orig_cfg;
        if (auto v = qget("client_id")) {
            if (auto t = trim(*v); !t.empty()) cfg.client_id = std::move(t);
        }
        if (auto v = qget("client_secret")) {
            if (auto t = trim(*v); !t.empty()) cfg.client_secret = std::move(t);
        }
        if (cfg != orig_cfg) cfg.save();

        std::string html;
        if (cfg.client_id.empty() || cfg.client_secret.empty()) {
            html = "<script>alert('先にClient IDとClient Secretを入力してください。'); window.close();</script>";
        } else {
            html = "<script>location.replace('https://accounts.google.com/o/oauth2/v2/auth?client_id=" +
                   url_encode(cfg.client_id) + "&redirect_uri=http://127.0.0.1:" + std::to_string(kSettingsPort) +
                   "/oauth-callback&response_type=code&scope=https://www.googleapis.com/auth/calendar.readonly%20https://www.googleapis.com/auth/userinfo.email&access_type=offline&prompt=consent');</script>";
        }
        send_http(client, "text/html; charset=utf-8", html);
    } else if (path == "/oauth-callback") {
        if (auto code = qget("code")) {
            AppConfig cfg = AppConfig::load();
            exchange_oauth_code(*code, cfg);
        }
        send_http(
            client, "text/html; charset=utf-8",
            "<script>if(window.opener){window.opener.reloadPage();window.close();}else{location.replace('/');}</script>");
    } else if (path == "/remove-account") {
        if (auto email = qget("email")) {
            AppConfig cfg = AppConfig::load();
            cfg.remove_account(*email);
        }
        send_http(client, "text/plain", "OK");
    } else {
        send_http(client, "text/plain", "Not Found");
    }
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

    struct ResetGuard {
        ~ResetGuard() { g_server_running.store(false); }
    } reset_guard;

    WsaScope wsa;
    if (!wsa.ok()) return;

    ScopedSocket listener(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (!listener) return;

    BOOL reuse = TRUE;
    setsockopt(listener.get(), SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kSettingsPort);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (bind(listener.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR ||
        listen(listener.get(), SOMAXCONN) == SOCKET_ERROR) {
        open_browser(url);
        return;
    }

    open_browser(url);

    int timeout_ms = kDefaultTimeoutMs;
    while (true) {
        fd_set read_set{};
        FD_ZERO(&read_set);
        FD_SET(listener.get(), &read_set);

        timeval tv{};
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;

        if (select(0, &read_set, nullptr, nullptr, &tv) <= 0) break;

        timeout_ms = kDefaultTimeoutMs;
        ScopedSocket client(accept(listener.get(), nullptr, nullptr));
        if (!client) continue;

        DWORD recv_timeout = 5000;
        setsockopt(client.get(), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&recv_timeout), sizeof(recv_timeout));

        if (handle_request(client.get(), timeout_ms)) break;
    }
}

} // namespace mp
