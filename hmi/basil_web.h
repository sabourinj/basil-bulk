// =============================================================================
// Basil Bulk - the panel's own web page, for pairing from a phone
// =============================================================================
// The pairing screen's QR code opens this page. It signs in the way Basil
// Capture's web admin does (basil-capture/pi/basil_capture/pairing.py):
//
//   * Unpaired: the panel makes a random setup token, and the QR code is
//     http://<panel>/?setup=<token>. Opening it signs the phone in. The token
//     only works while the panel is unpaired, and pairing forgets it.
//   * Paired with Basil Server: a Basil Server username and password. The
//     panel posts them to <server>/api/admin/login, reads /api/admin/me with
//     the BASIL-SESSION it got, lets only an admin in, and logs that server
//     session out again at once. The page keeps a session of its own, in a
//     cookie. A server the panel can't reach lets nobody in: Settings ->
//     Unpair on the panel itself brings back the setup token.
//   * Grocy, set in the firmware: nothing to pair, and the page says so.
//
// Signed in, the page has the pairing screen's two fields and its Pair button,
// and says what pairing last said.
//
// It is not ESPHome's web_server, which only knows a fixed username and
// password. It is a handler on web_server_base, the HTTP server
// captive_portal already brings in, on port 80.
//
// Threads. Requests are answered on the HTTP server's task, not ESPHome's
// loop, so nothing here touches a YAML global or a widget. The YAML pushes
// what the page shows (set_state, set_status) and pulls what the page asks for
// (take_pair), all under one mutex. The login check is three HTTP calls,
// possibly over TLS, and the server task's stack (4.5 kB) is too small for a
// TLS handshake, so it runs on a short-lived task of its own while the request
// waits for it.
// =============================================================================
#pragma once

#include "basil_bulk.h"

#include "esphome/components/web_server_base/web_server_base.h"
#include "esphome/core/hal.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"

#include <esp_http_client.h>
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
#include "esp_crt_bundle.h"
#endif
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <array>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>

namespace basil_web {

using basil_bulk::jstr;

enum Mode { UNPAIRED = 0, PAIRED = 1, GROCY = 2 };

static const char *const TAG = "bulk.web";
static const char *const COOKIE = "basil_bulk";
static const uint32_t SESSION_MS = 12UL * 3600UL * 1000UL;  // as Capture's
static const size_t MAX_SESSIONS = 4;

struct Session {
  std::string id;
  uint32_t expires_ms = 0;
};

struct State {
  std::mutex lock;
  int mode = UNPAIRED;
  std::string server;  // the paired Basil Server, no /api
  std::string setup_token;
  std::string status;  // what pairing last said; empty: nothing to say
  bool status_bad = false;
  bool busy = false;
  bool pair_pending = false;
  std::string pair_server, pair_code;
  std::array<Session, MAX_SESSIONS> sessions;
};

inline State &state() {
  static State s;
  return s;
}

// --- Small helpers -------------------------------------------------------------

inline std::string random_hex(size_t bytes) {
  std::string out;
  char buf[9];
  for (size_t i = 0; i < bytes; i += 4) {
    snprintf(buf, sizeof(buf), "%08x", (unsigned) esphome::random_uint32());
    out += buf;
  }
  return out.substr(0, bytes * 2);
}

/// Equal strings, in time that doesn't depend on where they differ.
inline bool same(const std::string &a, const std::string &b) {
  if (a.size() != b.size() || a.empty()) return false;
  unsigned char diff = 0;
  for (size_t i = 0; i < a.size(); i++) diff |= (unsigned char) (a[i] ^ b[i]);
  return diff == 0;
}

inline std::string html(const std::string &s) {
  std::string out;
  for (char c : s) {
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      case '\'': out += "&#39;"; break;
      default: out += c;
    }
  }
  return out;
}

inline bool alive(const Session &s, uint32_t now) {
  return !s.id.empty() && (int32_t) (s.expires_ms - now) > 0;
}

// --- Called from the YAML, on ESPHome's loop --------------------------------------

/// What the panel is now: unpaired, paired with `server`, or running from a
/// Grocy in its firmware. Unpaired makes a setup token if there isn't one;
/// anything else forgets it. A change of server or mode signs everyone out,
/// because they were let in against the old one.
inline void set_state(int mode, const std::string &server) {
  State &s = state();
  std::lock_guard<std::mutex> g(s.lock);
  if (mode != s.mode || server != s.server) {
    for (auto &x : s.sessions) x = Session();
  }
  s.mode = mode;
  s.server = server;
  if (mode == UNPAIRED) {
    if (s.setup_token.empty()) s.setup_token = random_hex(16);
  } else {
    s.setup_token.clear();
  }
}

/// The token the pairing screen's QR code carries; empty when paired.
inline std::string setup_token() {
  State &s = state();
  std::lock_guard<std::mutex> g(s.lock);
  return s.setup_token;
}

/// What the pairing screen says under its fields, for the page to say too.
inline void set_status(const std::string &msg, bool bad, bool busy) {
  State &s = state();
  std::lock_guard<std::mutex> g(s.lock);
  s.status = msg;
  s.status_bad = bad;
  s.busy = busy;
}

/// A Pair pressed on the page since the last call, if any: the YAML fills the
/// pairing screen's fields from it and runs pair_run.
inline bool take_pair(std::string *server, std::string *code) {
  State &s = state();
  std::lock_guard<std::mutex> g(s.lock);
  if (!s.pair_pending) return false;
  s.pair_pending = false;
  *server = s.pair_server;
  *code = s.pair_code;
  return true;
}

// --- The login check, on a task of its own ----------------------------------------

struct HttpAnswer {
  int status = -1;  // -1: no answer at all
  std::string body;
};

inline HttpAnswer http_call(const std::string &url, esp_http_client_method_t method, const std::string &body,
                            const std::string &session) {
  HttpAnswer out;
  esp_http_client_config_t cfg = {};
  cfg.url = url.c_str();
  cfg.method = method;
  cfg.timeout_ms = 8000;
  cfg.disable_auto_redirect = true;
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
  if (url.rfind("https://", 0) == 0) cfg.crt_bundle_attach = esp_crt_bundle_attach;
#endif
  esp_http_client_handle_t c = esp_http_client_init(&cfg);
  if (c == nullptr) return out;
  esp_http_client_set_header(c, "Accept", "application/json");
  if (!body.empty()) esp_http_client_set_header(c, "Content-Type", "application/json");
  if (!session.empty()) esp_http_client_set_header(c, "BASIL-SESSION", session.c_str());
  if (esp_http_client_open(c, (int) body.size()) == ESP_OK) {
    if (body.empty() || esp_http_client_write(c, body.data(), (int) body.size()) == (int) body.size()) {
      esp_http_client_fetch_headers(c);
      out.status = esp_http_client_get_status_code(c);
      char buf[256];
      int n;
      while (out.body.size() < 4096 && (n = esp_http_client_read(c, buf, sizeof(buf))) > 0) out.body.append(buf, n);
    }
  }
  esp_http_client_close(c);
  esp_http_client_cleanup(c);
  return out;
}

/// The server's own words for a refusal, or `fallback`.
inline std::string server_error(const std::string &body, const std::string &fallback) {
  BASIL_JSON_DOC(doc, 1024);
  if (!deserializeJson(doc, body)) {
    std::string msg = jstr(doc["error_message"]);
    if (msg.empty()) msg = jstr(doc["detail"]);
    if (!msg.empty()) return msg;
  }
  return fallback;
}

struct LoginJob {
  std::string server, username, password;
  bool ok = false;
  std::string message;  // why not
  SemaphoreHandle_t done = xSemaphoreCreateBinary();
  ~LoginJob() {
    if (done != nullptr) vSemaphoreDelete(done);
  }
};

/// Capture's check_login: only Basil Server's admins get in, and the server
/// session this opens is closed again at once.
inline void check_login(LoginJob &job) {
  std::string body;
  {
    BASIL_JSON_DOC(doc, 512);
    doc["username"] = job.username;
    doc["password"] = job.password;
    serializeJson(doc, body);
  }
  HttpAnswer login = http_call(job.server + "/api/admin/login", HTTP_METHOD_POST, body, "");
  if (login.status < 0) {
    job.message = "Can't reach Basil Server at " + job.server;
    return;
  }
  if (login.status == 400 || login.status == 401 || login.status == 403) {
    job.message = server_error(login.body, "Wrong username or password");
    return;
  }
  if (login.status != 200) {
    job.message = "Basil Server said HTTP " + std::to_string(login.status);
    return;
  }
  std::string token;
  {
    BASIL_JSON_DOC(doc, 1024);
    if (!deserializeJson(doc, login.body)) token = jstr(doc["token"]);
  }
  if (token.empty()) {
    job.message = "Basil Server's answer wouldn't parse";
    return;
  }
  HttpAnswer me = http_call(job.server + "/api/admin/me", HTTP_METHOD_GET, "", token);
  http_call(job.server + "/api/admin/logout", HTTP_METHOD_POST, "{}", token);
  if (me.status != 200) {
    job.message = me.status < 0 ? "Can't reach Basil Server at " + job.server
                                : "Basil Server said HTTP " + std::to_string(me.status);
    return;
  }
  BASIL_JSON_DOC(doc, 2048);
  if (deserializeJson(doc, me.body)) {
    job.message = "Basil Server's answer wouldn't parse";
    return;
  }
  std::string name = jstr(doc["user"]["display_name"]);
  if (name.empty()) name = jstr(doc["user"]["username"]);
  if (name.empty()) name = job.username;
  if (!doc["is_admin"].as<bool>()) {
    job.message = name + " isn't an admin on Basil Server.";
    return;
  }
  job.ok = true;
}

inline void login_task(void *arg) {
  auto *holder = static_cast<std::shared_ptr<LoginJob> *>(arg);
  std::shared_ptr<LoginJob> job = *holder;
  delete holder;
  check_login(*job);
  // A wrong password costs a second, so guessing costs something.
  if (!job->ok) vTaskDelay(pdMS_TO_TICKS(1000));
  xSemaphoreGive(job->done);
  job.reset();
  vTaskDelete(nullptr);
}

/// Runs the check on its own task and waits for it. False with a message if
/// the answer is no, or doesn't come.
inline bool run_login(const std::string &server, const std::string &user, const std::string &pass,
                      std::string *message) {
  auto job = std::make_shared<LoginJob>();
  job->server = server;
  job->username = user;
  job->password = pass;
  if (job->done == nullptr) {
    *message = "Out of memory";
    return false;
  }
  auto *holder = new std::shared_ptr<LoginJob>(job);
  if (xTaskCreate(login_task, "basil_login", 12288, holder, 5, nullptr) != pdPASS) {
    delete holder;
    *message = "Out of memory";
    return false;
  }
  if (xSemaphoreTake(job->done, pdMS_TO_TICKS(30000)) != pdTRUE) {
    *message = "Basil Server took too long to answer";
    return false;
  }
  *message = job->message;
  return job->ok;
}

// --- The page ------------------------------------------------------------------

using esphome::web_server_idf::AsyncWebHandler;
using esphome::web_server_idf::AsyncWebServerRequest;

inline std::string page(const std::string &body, bool refresh = false) {
  // Basil Web's dark palette (basil-web/basil/www/basil.css): the plum body,
  // the darker banner, the pale green accent.
  std::string out =
      "<!DOCTYPE html><html lang=en><head><meta charset=utf-8>"
      "<meta name=viewport content='width=device-width,initial-scale=1'>"
      "<title>Basil Bulk</title>";
  if (refresh) out += "<meta http-equiv=refresh content=2>";
  out +=
      "<style>"
      "body{margin:0;background:#5d3a50;color:#fbf6f9;font:16px/1.45 system-ui,-apple-system,'Segoe UI',sans-serif}"
      "header{background:#422939;padding:14px 20px;display:flex;align-items:baseline;gap:10px}"
      "header b{font:700 28px Roboto,system-ui,sans-serif}header span{opacity:.7}"
      "main{max-width:480px;margin:0 auto;padding:20px}"
      "label{display:block;margin:14px 0 4px;opacity:.8}"
      "input{box-sizing:border-box;width:100%;padding:12px;font:inherit;color:#fbf6f9;"
      "background:rgba(0,0,0,.16);border:1px solid rgba(255,255,255,.16);border-radius:10px}"
      "input:focus{outline:2px solid #a5d6a7;border-color:transparent}"
      "button{margin-top:18px;width:100%;padding:13px;font:600 16px system-ui,sans-serif;border:0;"
      "border-radius:16px;background:#a5d6a7;color:#1f3d22}"
      "button.quiet{background:transparent;color:#fbf6f9;border:1px solid rgba(255,255,255,.4)}"
      ".msg{padding:12px 14px;border-radius:10px;background:rgba(255,255,255,.08);margin:14px 0}"
      ".bad{background:rgba(239,154,154,.16);color:#ef9a9a}"
      "</style></head><body><header><b>Basil</b><span>Bulk</span></header><main>";
  out += body;
  out += "</main></body></html>";
  return out;
}

inline std::string msg_box(const std::string &text, bool bad) {
  if (text.empty()) return "";
  return std::string("<p class='msg") + (bad ? " bad" : "") + "'>" + html(text) + "</p>";
}

class Handler : public AsyncWebHandler {
 public:
  bool canHandle(AsyncWebServerRequest *request) const override {
    std::array<char, AsyncWebServerRequest::URL_BUF_SIZE> buf;
    std::string url = request->url_to(buf).str();
    return url == "/" || url == "/login" || url == "/pair" || url == "/logout";
  }

  void handleRequest(AsyncWebServerRequest *request) override {
    std::array<char, AsyncWebServerRequest::URL_BUF_SIZE> buf;
    std::string url = request->url_to(buf).str();
    bool post = request->method() == HTTP_POST;
    std::string sid = cookie_(request);
    if (url == "/" && !post) {
      if (request->hasArg("setup")) return this->setup_(request, request->arg("setup"));
      if (request->hasArg("paired")) return this->show_(request, sid, "Paired. To change it, sign in with a Basil "
                                                                      "Server admin.", false);
      return this->show_(request, sid, "", false);
    }
    if (url == "/login" && post) return this->login_(request);
    if (url == "/pair" && post) return this->pair_(request, sid);
    if (url == "/logout" && post) {
      this->end_(sid);
      return request->redirect("/");
    }
    request->redirect("/");
  }

 protected:
  static std::string cookie_(AsyncWebServerRequest *request) {
    auto raw = request->get_header("Cookie");
    if (!raw.has_value()) return "";
    const std::string &c = raw.value();
    std::string key = std::string(COOKIE) + "=";
    size_t at = 0;
    while ((at = c.find(key, at)) != std::string::npos) {
      if (at == 0 || c[at - 1] == ' ' || c[at - 1] == ';') {
        size_t start = at + key.size();
        size_t end = c.find(';', start);
        return c.substr(start, end == std::string::npos ? std::string::npos : end - start);
      }
      at += key.size();
    }
    return "";
  }

  /// Signed in? Renews the session if so.
  static bool signed_in_(const std::string &sid) {
    if (sid.empty()) return false;
    State &s = state();
    std::lock_guard<std::mutex> g(s.lock);
    uint32_t now = esphome::millis();
    for (auto &x : s.sessions) {
      if (alive(x, now) && same(x.id, sid)) {
        x.expires_ms = now + SESSION_MS;
        return true;
      }
    }
    return false;
  }

  static std::string start_() {
    State &s = state();
    std::lock_guard<std::mutex> g(s.lock);
    uint32_t now = esphome::millis();
    // A free or expired slot, else the one closest to expiring.
    Session *slot = &s.sessions[0];
    for (auto &x : s.sessions) {
      if (!alive(x, now)) {
        slot = &x;
        break;
      }
      if ((int32_t) (x.expires_ms - slot->expires_ms) < 0) slot = &x;
    }
    slot->id = random_hex(24);
    slot->expires_ms = now + SESSION_MS;
    return slot->id;
  }

  static void end_(const std::string &sid) {
    if (sid.empty()) return;
    State &s = state();
    std::lock_guard<std::mutex> g(s.lock);
    for (auto &x : s.sessions)
      if (same(x.id, sid)) x = Session();
  }

  /// 200 with the cookie, then on to the page. Not a 302 with the cookie:
  /// this server only sends a fixed set of status codes, and a meta refresh
  /// also takes the token out of the address bar.
  static void sign_in_(AsyncWebServerRequest *request) {
    std::string sid = start_();
    std::string cookie = std::string(COOKIE) + "=" + sid + "; Path=/; HttpOnly; SameSite=Lax; Max-Age=43200";
    std::string body = "<!DOCTYPE html><meta http-equiv=refresh content='0;url=/'><a href='/'>Continue</a>";
    auto *res = request->beginResponse(200, "text/html; charset=utf-8", body);
    res->addHeader("Set-Cookie", cookie.c_str());
    res->addHeader("Cache-Control", "no-store");
    request->send(res);
  }

  static void send_page_(AsyncWebServerRequest *request, const std::string &body, bool refresh = false,
                         int code = 200) {
    auto *res = request->beginResponse(code, "text/html; charset=utf-8", page(body, refresh));
    res->addHeader("Cache-Control", "no-store");
    request->send(res);
  }

  void setup_(AsyncWebServerRequest *request, const std::string &token) {
    std::string current;
    int mode;
    {
      State &s = state();
      std::lock_guard<std::mutex> g(s.lock);
      current = s.setup_token;
      mode = s.mode;
    }
    if (mode == UNPAIRED && same(token, current)) return sign_in_(request);
    std::string why = mode == UNPAIRED ? "That link is out of date. Scan the code on the panel's pairing screen again."
                                       : "That link no longer works: this panel is paired. Sign in with a Basil "
                                         "Server admin to change it.";
    this->show_(request, "", why, true);
  }

  void show_(AsyncWebServerRequest *request, const std::string &sid, const std::string &note, bool note_bad) {
    int mode;
    std::string server, status;
    bool bad, busy;
    {
      State &s = state();
      std::lock_guard<std::mutex> g(s.lock);
      mode = s.mode;
      server = s.server;
      status = s.status;
      bad = s.status_bad;
      busy = s.busy;
    }
    std::string body = msg_box(note, note_bad);
    if (mode == GROCY) {
      body += "<p>This panel runs from a Grocy server set in its firmware, so there is nothing to pair.</p>";
      return send_page_(request, body);
    }
    if (!signed_in_(sid)) {
      if (mode == UNPAIRED) {
        body += "<p>This panel isn't paired yet. Scan the QR code on its pairing screen to pair it from here.</p>";
        return send_page_(request, body, false, 401);
      }
      body += "<p>Paired with Basil Server at " + html(server) +
              ". Sign in with a Basil Server admin to pair it again.</p>"
              "<form method=post action=/login>"
              "<label for=u>Username</label><input id=u name=username autocomplete=username autofocus required>"
              "<label for=p>Password</label><input id=p name=password type=password "
              "autocomplete=current-password required>"
              "<button>Sign in</button></form>";
      return send_page_(request, body, false, 401);
    }
    if (status.empty())
      status = mode == PAIRED ? "Paired with Basil Server at " + server : std::string("Not paired");
    body += msg_box(status, bad);
    body +=
        "<p>On Basil Server's admin page, open Devices and tap Add a device. Enter its address and code "
        "here.</p><form method=post action=/pair>"
        "<label for=s>Basil Server address</label><input id=s name=server inputmode=url "
        "placeholder='http://192.168.1.10:9283' value='" +
        html(server) +
        "' required>"
        "<label for=c>Pairing code</label><input id=c name=code autocapitalize=characters "
        "autocomplete=off placeholder='8 letters and digits' required>"
        "<button>Pair</button></form>"
        "<form method=post action=/logout><button class=quiet>Sign out</button></form>";
    send_page_(request, body, busy);
  }

  void login_(AsyncWebServerRequest *request) {
    int mode;
    std::string server;
    {
      State &s = state();
      std::lock_guard<std::mutex> g(s.lock);
      mode = s.mode;
      server = s.server;
    }
    if (mode != PAIRED) return request->redirect("/");
    std::string message;
    if (run_login(server, request->arg("username"), request->arg("password"), &message)) {
      ESP_LOGI(TAG, "Signed in: %s", request->arg("username").c_str());
      return sign_in_(request);
    }
    ESP_LOGW(TAG, "Sign-in refused: %s", message.c_str());
    this->show_(request, "", message, true);
  }

  void pair_(AsyncWebServerRequest *request, const std::string &sid) {
    if (!signed_in_(sid)) return request->redirect("/");
    {
      State &s = state();
      std::lock_guard<std::mutex> g(s.lock);
      s.pair_server = request->arg("server");
      s.pair_code = request->arg("code");
      s.pair_pending = true;
      // Until the loop picks it up and pair_run says otherwise.
      s.status = "Pairing...";
      s.status_bad = false;
      s.busy = true;
    }
    request->redirect("/");
  }
};

/// Once, from on_boot: the page on web_server_base's server, started if
/// captive_portal hasn't started it already.
inline void begin() {
  auto *base = esphome::web_server_base::global_web_server_base;
  if (base == nullptr) {
    ESP_LOGE(TAG, "No web server to put the pairing page on");
    return;
  }
  base->init();
  base->add_handler(new Handler());
  ESP_LOGI(TAG, "Pairing page on port %u", (unsigned) base->get_port());
}

}  // namespace basil_web
