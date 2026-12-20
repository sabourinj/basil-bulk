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
// says what pairing last said, and who is signed in. It looks like Capture's
// page: the same header, cards, sign-in card and credit line. The leaf in its
// header is basil_web_logo.h, served from flash at /logo.png.
//
// It is not ESPHome's web_server, which only knows a fixed username and
// password. It is an HTTP server of its own on port 8088, Basil Capture's web
// admin port. Not the server captive_portal runs: that one stays on port 80,
// where a phone joined to the setup access point looks for it, and a second
// AsyncWebServer can't start beside it (both would take ESP-IDF httpd's
// default control port). PageServer below starts one with its own control
// port, and the hardware profile's CONFIG_LWIP_MAX_SOCKETS makes room for its
// sockets, which ESPHome's own socket count doesn't know about.
//
// Threads. Requests are answered on the HTTP server's task, not ESPHome's
// loop, so nothing here touches a YAML global or a widget. The YAML pushes
// what the page shows (set_state, set_status) and pulls what the page asks for
// (take_pair), all under one mutex. The login check is three HTTP calls,
// possibly over TLS, and an HTTP server task's stack is too small for a
// TLS handshake, so it runs on a short-lived task of its own while the request
// waits for it.
// =============================================================================
#pragma once

#include "basil_bulk.h"
#include "basil_web_logo.h"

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
  std::string name, username;  // the Basil Server user; empty: the setup link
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
  std::string name, user;  // who, when ok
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
  job.name = name;
  job.user = jstr(doc["user"]["username"]);
  if (job.user.empty()) job.user = job.username;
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
                      std::string *message, std::string *name, std::string *username) {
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
  *name = job->name;
  *username = job->user;
  return job->ok;
}

// --- The page ------------------------------------------------------------------
// Basil Capture's web admin's template (basil-capture/pi/web_admin.py: page(),
// login_page(), pairing_card(), STYLE and CREDIT), so the two devices' pages
// are one family: the same header, cards, sign-in card and credit line. The
// style sheet is Capture's, cut to the rules this page uses.

using esphome::web_server_idf::AsyncWebHandler;
using esphome::web_server_idf::AsyncWebServerRequest;

// The credit line at the foot of every page, as in the Android app's About.
static const char *const CREDIT = "Developed with \u2764\ufe0f in Massachusetts by Justin Sabourin";

static const char *const STYLE =
    ":root{color-scheme:dark}"
    "body{margin:0;padding:1.5rem;font:16px/1.5 system-ui,sans-serif;background:#5D3A50;color:#fff}"
    "main{max-width:40rem;margin:0 auto}"
    "h2{font-size:.95rem;font-weight:600;letter-spacing:.03em;text-transform:uppercase;color:#D3D3D3;"
    "margin:0 0 .75rem}"
    // Basil, the leaf, then what this part of Basil is, lighter. The leaf is
    // 32px tall and the wordmark's capitals stand a little shorter.
    "h1{margin:0 0 1rem;display:flex;align-items:center;gap:.25em;"
    "font-family:Roboto,'Segoe UI',system-ui,-apple-system,sans-serif;font-weight:700;"
    "font-size:calc(32px / .82);line-height:1}"
    "h1 .module{font-weight:300;color:#D3D3D3}"
    ".logo{height:32px;width:auto;aspect-ratio:84 / 64;flex:none}"
    ".card{background:#422939;border-radius:12px;padding:1rem 1.25rem;margin-bottom:1rem}"
    "dl{display:grid;grid-template-columns:auto 1fr;gap:.25rem 1rem;margin:0}"
    "dt{color:#D3D3D3}dd{margin:0;word-break:break-word}"
    "button{font:inherit;padding:.6rem 1rem;border-radius:999px;border:0;background:#fff;color:#5D3A50;"
    "font-weight:600;cursor:pointer}"
    "button.secondary{background:#8E6C88;color:#fff}"
    "form{display:inline}"
    "form.card{display:flex;gap:.5rem;align-items:center;flex-wrap:wrap}"
    ".row{display:flex;gap:.5rem;flex-wrap:wrap}"
    ".msg,.err{white-space:pre-wrap}"
    ".msg{background:#A5D6A7;color:#422939}"
    ".err{background:#EF9A9A;color:#422939}"
    ".hint{color:#D3D3D3;font-size:14px;margin:-.5rem 0 1rem}"
    ".credit{max-width:40rem;margin:2rem auto 1rem;text-align:center;color:#D3D3D3;font-size:13px;opacity:.8}"
    "a{color:#fff}"
    "form.pair{display:flex;gap:.5rem;align-items:center;flex-wrap:wrap}"
    "form.signin input{font:inherit;padding:.6rem;border-radius:8px;border:0;flex:1 1 12rem;min-width:0}"
    "form.signin .hint{flex-basis:100%;margin:.25rem 0 0}"
    "input[type=password],form.pair input{font:inherit;padding:.6rem;border-radius:8px;border:0;"
    "flex:1 1 12rem;min-width:0}";

inline std::string page(const std::string &body, bool refresh = false) {
  std::string out;
  out.reserve(body.size() + 3072);
  out += "<!doctype html><html><head><meta charset=utf-8>"
         "<meta name=viewport content='width=device-width,initial-scale=1'>";
  if (refresh) out += "<meta http-equiv=refresh content=2>";
  out += "<title>Basil Bulk</title><link rel=icon href='/logo.png'><style>";
  out += STYLE;
  // Basil, the leaf, then Bulk, as in the README's header. alt is empty on
  // purpose: the words are right beside it.
  out += "</style></head><body><main><h1 aria-label='Basil Bulk'><span>Basil</span>"
         "<img src='/logo.png' class=logo alt=''><span class=module>Bulk</span></h1>";
  out += body;
  out += "</main><footer class=credit>";
  out += CREDIT;
  out += "</footer></body></html>";
  return out;
}

inline std::string card_note(const std::string &text, bool bad) {
  if (text.empty()) return "";
  return std::string("<div class='card ") + (bad ? "err" : "msg") + "'>" + html(text) + "</div>";
}

/// "http://192.168.1.10:9283" as "192.168.1.10:9283", as Capture's sign-in
/// card names the server.
inline std::string host_of(const std::string &server) {
  size_t at = server.find("://");
  std::string host = at == std::string::npos ? server : server.substr(at + 3);
  while (!host.empty() && host.back() == '/') host.pop_back();
  return host;
}

class Handler : public AsyncWebHandler {
 public:
  bool canHandle(AsyncWebServerRequest *request) const override {
    std::array<char, AsyncWebServerRequest::URL_BUF_SIZE> buf;
    std::string url = request->url_to(buf).str();
    return url == "/" || url == "/login" || url == "/pair" || url == "/logout" || url == "/logo.png";
  }

  void handleRequest(AsyncWebServerRequest *request) override {
    std::array<char, AsyncWebServerRequest::URL_BUF_SIZE> buf;
    std::string url = request->url_to(buf).str();
    bool post = request->method() == HTTP_POST;
    // Another site's page can't post here: a browser names the page a post
    // comes from, and it must be this one. (ESPHome's own guard does this on
    // its server; this server is ours.) The SameSite=Lax cookie is the other
    // half: another site's post wouldn't carry it.
    if (post && !same_origin_(request)) {
      request->send(403, "text/plain", "Cross-site request refused");
      return;
    }
    if (url == "/logo.png") {
      // Straight from flash: no copy on the server task's small stack.
      auto *res = request->beginResponse(200, "image/png", LOGO_PNG, LOGO_PNG_LEN);
      res->addHeader("Cache-Control", "max-age=86400");
      return request->send(res);
    }
    std::string sid = cookie_(request);
    if (url == "/" && !post) {
      if (request->hasArg("setup")) return this->setup_(request, request->arg("setup"));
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
  static bool same_origin_(AsyncWebServerRequest *request) {
    auto origin = request->get_header("Origin");
    if (!origin.has_value() || origin.value().empty() || origin.value() == "null") return true;
    auto host = request->get_header("Host");
    if (!host.has_value()) return false;
    const std::string &o = origin.value();
    return o == "http://" + host.value() || o == "https://" + host.value();
  }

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

  /// The session `sid` names, renewed, or nullptr. Call with the lock held.
  static Session *find_(State &s, const std::string &sid) {
    if (sid.empty()) return nullptr;
    uint32_t now = esphome::millis();
    for (auto &x : s.sessions) {
      if (alive(x, now) && same(x.id, sid)) {
        x.expires_ms = now + SESSION_MS;
        return &x;
      }
    }
    return nullptr;
  }

  static bool signed_in_(const std::string &sid) {
    State &s = state();
    std::lock_guard<std::mutex> g(s.lock);
    return find_(s, sid) != nullptr;
  }

  /// `name`: the Basil Server user, or empty for the setup link.
  static std::string start_(const std::string &name, const std::string &username) {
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
    slot->name = name;
    slot->username = username;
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
  static void sign_in_(AsyncWebServerRequest *request, const std::string &name, const std::string &username) {
    std::string sid = start_(name, username);
    std::string cookie = std::string(COOKIE) + "=" + sid + "; Path=/; HttpOnly; SameSite=Lax; Max-Age=43200";
    std::string body = "<!doctype html><meta http-equiv=refresh content='0;url=/'><a href='/'>Continue</a>";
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
    if (mode == UNPAIRED && same(token, current)) return sign_in_(request, "", "");
    std::string why = mode == UNPAIRED ? "That link is out of date. Scan the code on the panel's pairing screen again."
                                       : "That link no longer works: this panel is paired. Sign in with a Basil "
                                         "Server admin to change it.";
    this->show_(request, "", why, true);
  }

  void show_(AsyncWebServerRequest *request, const std::string &sid, const std::string &note, bool note_bad) {
    int mode;
    std::string server, status, name, username;
    bool bad, busy, in;
    {
      State &s = state();
      std::lock_guard<std::mutex> g(s.lock);
      mode = s.mode;
      server = s.server;
      status = s.status;
      bad = s.status_bad;
      busy = s.busy;
      Session *x = find_(s, sid);
      in = x != nullptr;
      if (in) {
        name = x->name;
        username = x->username;
      }
    }
    std::string body = card_note(note, note_bad);
    if (mode == GROCY) {
      body += "<div class=card><h2>Grocy</h2><p style='margin:0'>This panel runs from a Grocy server set in "
              "its firmware, so there is nothing to pair.</p></div>";
      return send_page_(request, body);
    }
    if (!in) {
      if (mode == UNPAIRED) {
        body += "<div class=card><h2>Basil Server</h2><p style='margin:0'>This panel isn't paired yet. Scan "
                "the QR code on its pairing screen to pair it from here.</p></div>";
        return send_page_(request, body, false, 401);
      }
      // Capture's login_page(), as it is when paired.
      body += "<form class='card signin' method=post action='/login'>"
              "<input name=username placeholder='Username' autocomplete=username autofocus required "
              "aria-label=Username>"
              "<input type=password name=password placeholder='Password' autocomplete=current-password "
              "required aria-label=Password>"
              "<button>Sign in</button>"
              "<p class=hint>Your Basil Server account, at " +
              html(host_of(server)) + ". Admins only.</p></form>";
      return send_page_(request, body, false, 401);
    }
    // What pairing last said, as Capture shows an action's outcome.
    if (!status.empty()) body += card_note(status, bad);

    // Capture's pairing_card(), without the folding.
    body += "<div class=card><h2>Basil Server</h2>";
    if (mode == PAIRED) {
      body += "<dl style='margin-bottom:.75rem'><dt>Server</dt><dd>" + html(server) +
              "</dd><dt>Status</dt><dd>Paired</dd></dl>"
              "<p class=hint style='margin:0 0 .75rem'>To pair it again, with this server or another, add a "
              "device on Basil Server's admin page and enter its address and code.</p>";
    } else {
      body += "<p class=hint style='margin-top:0'>On Basil Server's admin page, open Devices and tap Add a "
              "device, then type the server's address and the code here.</p>";
    }
    body += "<form method=post action='/pair' class=pair>"
            "<input name=server placeholder='http://192.168.1.10:9283' aria-label='Basil Server address' "
            "inputmode=url spellcheck=false value='" +
            html(server) +
            "'>"
            "<input name=code placeholder='Pairing code' aria-label='Pairing code' spellcheck=false "
            "autocomplete=off autocapitalize=characters>"
            "<button>" +
            std::string(mode == PAIRED ? "Pair again" : "Pair") + "</button></form></div>";

    // Capture's Account card.
    std::string who, how;
    if (name.empty()) {
      who = "This panel's setup link";
      how = "The QR code on its pairing screen";
    } else {
      who = html(name);
      if (!username.empty() && username != name) who += " <span class=hint>&middot; " + html(username) + "</span>";
      how = "Basil Server";
    }
    body += "<div class=card><h2>Account</h2><dl><dt>Signed in as</dt><dd>" + who + "</dd><dt>With</dt><dd>" +
            how +
            "</dd></dl><form method=post action='/logout' class=row style='margin-top:.75rem'>"
            "<button class=secondary>Sign out</button></form></div>";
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
    std::string message, name, username;
    if (run_login(server, request->arg("username"), request->arg("password"), &message, &name, &username)) {
      ESP_LOGI(TAG, "Signed in: %s", username.c_str());
      return sign_in_(request, name, username);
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

/// ESPHome's AsyncWebServer, started with a control port of its own, so it
/// runs beside captive_portal's on port 80. Its request handling (and so the
/// handler above) is ESPHome's; only the start is different.
class PageServer : public esphome::web_server_idf::AsyncWebServer {
 public:
  explicit PageServer(uint16_t port) : AsyncWebServer(port) {}

  bool start() {
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    // Room for a page built in a std::string and the handler's locals.
    config.stack_size = 6144;
    config.server_port = this->port_;
    // httpd's default control port is 32768, and captive_portal's server
    // takes it. Any other free port will do.
    config.ctrl_port = 32769;
    // One phone, maybe two tabs: three sockets, the oldest closed for a
    // fourth. CONFIG_LWIP_MAX_SOCKETS in the hardware profile counts them.
    config.max_open_sockets = 3;
    config.lru_purge_enable = true;
    config.uri_match_fn = [](const char *, const char *, size_t) { return true; };
    config.close_fn = AsyncWebServer::safe_close_with_shutdown;
    if (httpd_start(&this->server_, &config) != ESP_OK) return false;
    const httpd_uri_t get = {.uri = "", .method = HTTP_GET, .handler = AsyncWebServer::request_handler,
                             .user_ctx = this};
    httpd_register_uri_handler(this->server_, &get);
    const httpd_uri_t post = {.uri = "", .method = HTTP_POST, .handler = AsyncWebServer::request_post_handler,
                              .user_ctx = this};
    httpd_register_uri_handler(this->server_, &post);
    return true;
  }
};

/// Once, from on_boot, once the network is up: the page on its own server.
inline void begin(uint16_t port) {
  auto *server = new PageServer(port);
  server->addHandler(new Handler());
  if (server->start()) {
    ESP_LOGI(TAG, "Pairing page on port %u", (unsigned) port);
  } else {
    ESP_LOGE(TAG, "Couldn't start the pairing page on port %u", (unsigned) port);
  }
}

}  // namespace basil_web
