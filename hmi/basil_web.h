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
  bool unpair_pending = false;
  std::string device_name;  // what Basil Server calls this panel
  std::array<Session, MAX_SESSIONS> sessions;
  // The screen as /state serves it, built on ESPHome's loop, and when the
  // page last asked for it: the loop only builds one while it's being read.
  std::string screen;
  uint32_t screen_polled_ms = 0;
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

/// The name Basil Server gave this panel, for the Basil Server card.
inline void set_device_name(const std::string &name) {
  State &s = state();
  std::lock_guard<std::mutex> g(s.lock);
  s.device_name = name;
}

/// Whether Unpair was pressed on the page since the last call: the YAML runs
/// the same unpair script as Settings -> Unpair on the panel.
inline bool take_unpair() {
  State &s = state();
  std::lock_guard<std::mutex> g(s.lock);
  bool pending = s.unpair_pending;
  s.unpair_pending = false;
  return pending;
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

/// Whether a signed-in page has asked for the screen in the last 15 s: the
/// YAML builds the snapshot only then.
inline bool screen_wanted() {
  State &s = state();
  std::lock_guard<std::mutex> g(s.lock);
  return s.screen_polled_ms != 0 && esphome::millis() - s.screen_polled_ms < 15000;
}

/// The screen, as JSON, for /state.
inline void set_screen(const std::string &json) {
  State &s = state();
  std::lock_guard<std::mutex> g(s.lock);
  s.screen = json;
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
    // A title's icon, as on Basil Server's admin page
    "h2:has(>.hi){display:flex;align-items:center;gap:.5em}"
    "h2>.hi{width:1.3em;height:1.3em;flex:none;fill:#A5D6A7}"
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
    // .hint tucks up under a form; under a details list it needs room instead.
    "dl+.hint{margin-top:.75rem}"
    ".credit{max-width:40rem;margin:2rem auto 1rem;text-align:center;color:#D3D3D3;font-size:13px;opacity:.8}"
    "a{color:#fff}"
    "form.pair{display:flex;gap:.5rem;align-items:center;flex-wrap:wrap}"
    "form.signin input{font:inherit;padding:.6rem;border-radius:8px;border:0;flex:1 1 12rem;min-width:0}"
    "form.signin .hint{flex-basis:100%;margin:.25rem 0 0}"
    "input[type=password],form.pair input{font:inherit;padding:.6rem;border-radius:8px;border:0;"
    "flex:1 1 12rem;min-width:0}"
    // Collapsible cards, as on Capture's page and Basil Server's admin page
    "details summary{cursor:pointer;margin:.5rem 0}"
    "details.fold>summary{display:flex;align-items:center;gap:.6rem;list-style:none;cursor:pointer;"
    "margin:-1rem -1.25rem;padding:1rem 1.25rem;border-radius:12px;user-select:none}"
    "details.fold>summary::-webkit-details-marker{display:none}"
    "details.fold>summary h2{margin:0}"
    "details.fold>summary .sum{color:#D3D3D3;font-size:14px;flex:1;text-align:right;white-space:nowrap;"
    "overflow:hidden;text-overflow:ellipsis}"
    "details.fold>summary::after{content:'';flex:none;width:.5rem;height:.5rem;margin:0 .2rem 0 .1rem;"
    "border-right:2px solid #D3D3D3;border-bottom:2px solid #D3D3D3;transform:translateY(-25%) rotate(45deg);"
    "transition:transform .15s}"
    "details.fold[open]>summary::after{transform:translateY(25%) rotate(-135deg)}"
    "details.fold[open]>summary{margin-bottom:.75rem}"
    "details.fold>summary:hover h2{color:#fff}";

// Folded cards, remembered per browser, as Capture's page does.
static const char *const FOLD_JS =
    "<script>(function(){var K='basil-bulk-folds',s={};"
    "try{s=JSON.parse(localStorage.getItem(K))||{}}catch(e){}"
    "document.querySelectorAll('details.fold').forEach(function(d){"
    "if(d.dataset.fold in s)d.open=s[d.dataset.fold];"
    "d.addEventListener('toggle',function(){s[d.dataset.fold]=d.open;"
    "try{localStorage.setItem(K,JSON.stringify(s))}catch(e){}})})})()</script>";

// The cards' title icons, as on Basil Server's admin page and Capture's: drawn
// once and used by each <h2> (hi()). Status and Account are the server's own;
// the server one (pairing) is Material's link, as on Capture.
static const char *const SPRITE =
    "<svg width=0 height=0 style='position:absolute' aria-hidden=true>"
    "<symbol id=i-status viewBox='0 0 24 24'><path d='M20 13H4c-.55 0-1 .45-1 1v6c0 .55.45 1 1 1h16c.55 0 1-.45 1-1v-6c0-.55-.45-1-1-1zM7 19c-1.1 0-2-.9-2-2s.9-2 2-2 2 .9 2 2-.9 2-2 2zM20 3H4c-.55 0-1 .45-1 1v6c0 .55.45 1 1 1h16c.55 0 1-.45 1-1V4c0-.55-.45-1-1-1zM7 9c-1.1 0-2-.9-2-2s.9-2 2-2 2 .9 2 2-.9 2-2 2z'/></symbol>"
    "<symbol id=i-server viewBox='0 0 24 24'><path d='M3.9 12c0-1.71 1.39-3.1 3.1-3.1h4V7H7c-2.76 0-5 2.24-5 5s2.24 5 5 5h4v-1.9H7c-1.71 0-3.1-1.39-3.1-3.1zM8 13h8v-2H8v2zm9-6h-4v1.9h4c1.71 0 3.1 1.39 3.1 3.1s-1.39 3.1-3.1 3.1h-4V17h4c2.76 0 5-2.24 5-5s-2.24-5-5-5z'/></symbol>"
    "<symbol id=i-account viewBox='0 0 24 24'><path d='M12 2C6.48 2 2 6.48 2 12s4.48 10 10 10 10-4.48 10-10S17.52 2 12 2zm0 3c1.66 0 3 1.34 3 3s-1.34 3-3 3-3-1.34-3-3 1.34-3 3-3zm0 14.2c-2.5 0-4.71-1.28-6-3.22.03-1.99 4-3.08 6-3.08 1.99 0 5.97 1.09 6 3.08-1.29 1.94-3.5 3.22-6 3.22z'/></symbol>"
    "</svg>";

/// A card title's icon from SPRITE: status, server or account.
inline std::string hi(const char *name) {
  return std::string("<svg class=hi aria-hidden=true><use href='#i-") + name + "'/></svg>";
}

/// A card that folds to its heading, as Capture's fold(): `key` is what the
/// browser remembers it by, and its icon's name in SPRITE; `open` how it
/// starts before anything is.
inline std::string fold(const char *key, const char *title, const std::string &summary, const std::string &body,
                        bool open = false) {
  return std::string("<details class='card fold' data-fold=") + key + (open ? " open" : "") + "><summary><h2>" + hi(key) +
         title + "</h2><span class=sum>" + summary + "</span></summary>" + body + "</details>";
}

// The panel's screen, redrawn from /state every two seconds, as Basil
// Capture's page redraws the Indicator: what every label on the glass says,
// drawn at the firmware's own sizes. One --u is one of the panel's pixels
// (800 x 1280), so every number below is hardware-reterminal.yaml's.
static const char *const SCREEN_CSS =
    ".scan{display:grid;grid-template-columns:minmax(0,1fr) 200px;gap:1rem;align-items:start}"
    ".scan>h2{grid-column:1/-1;margin:0}"
    "@media(max-width:34rem){.scan{grid-template-columns:minmax(0,1fr)}.scan .scr{width:220px;justify-self:center}}"
    // Basil Server's admin page's health line (0.5.2): a dot and a word, the
    // reasons under it.
    ".health{display:flex;align-items:center;gap:.5rem;font-weight:600;margin:0 0 .75rem}"
    ".health::before{content:'';flex:none;width:.75rem;height:.75rem;border-radius:50%;background:currentColor}"
    ".health.ok{color:#A5D6A7}.health.warn{color:#FFCC80}.health.bad{color:#EF9A9A}"
    ".notes{margin:-.25rem 0 .75rem;padding-left:1.1rem;color:#D3D3D3;font-size:14px}"
    ".notes li+li{margin-top:.25rem}.notes.warn{color:#FFCC80}"
    ".scr{position:relative;width:100%;aspect-ratio:800/1280;container-type:inline-size;overflow:hidden;"
    "border-radius:6px;background:#5D3A50;outline:4px solid #111;--u:calc(100cqw / 800)}"
    ".scr div,.scr img{position:absolute;box-sizing:border-box;margin:0}"
    ".scr .t{white-space:nowrap;overflow:hidden;text-overflow:ellipsis}"
    ".scr .w{white-space:normal;overflow:hidden}"
    ".scr .f{display:flex;align-items:center}.scr .f>*{position:static}"
    ".scr .c{display:flex;align-items:center;justify-content:center;text-align:center}"
    ".scr .dark{inset:0;background:#000;opacity:.88;z-index:9}"
    ".scr .z{inset:0;display:flex;align-items:center;justify-content:center;color:#D3D3D3;"
    "font-size:calc(72*var(--u));z-index:10}";

static const char *const SCREEN_JS = R"JS(
const P={bg:'#5D3A50',dk:'#422939',ok:'#A5D6A7',err:'#EF9A9A',low:'#FFCC80',w:'#fff',dim:'#D3D3D3'};
const u=n=>`calc(${n}*var(--u))`;
const esc=s=>String(s??'').replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));
function box(x,y,w,h,st,inner,cls){
  let s=`left:${typeof x=='string'?x:u(x)};top:${typeof y=='string'?y:u(y)};`;
  if(w!=null)s+=`width:${typeof w=='string'?w:u(w)};`;
  if(h!=null)s+=`height:${typeof h=='string'?h:u(h)};`;
  return `<div class='${cls||''}' style="${s}${st||''}">${inner||''}</div>`;
}
const font=(px,bold,c,extra)=>`font-size:${u(px)};line-height:1.15;font-weight:${bold?700:400};color:${c||P.w};${extra||''}`;
function banner(title,right){
  let h=box(0,0,800,120,`background:${P.dk}`);
  h+=box(36,0,null,120,'gap:'+u(23),
    `<span style="font:700 ${u(98)}/1 Roboto,system-ui,sans-serif;color:#fff">Basil</span>`+
    `<img src='/logo.png' alt='' style="width:${u(104)};height:${u(80)}">`,'f');
  if(title)h+=box(500,0,264,120,font(36,0,P.dim,'justify-content:flex-end'),esc(title),'f t');
  return h+(right||'');
}
function btn(x,y,w,h,label,bg,ink,px,r){
  return box(x,y,w,h,`background:${bg};border-radius:${u(r??24)};`+font(px||48,1,ink),esc(label),'c');
}
function list(s){
  const bars=s.wifi<0?0:s.wifi;let st='';
  for(let i=0;i<4;i++)st+=box(i*10,27-[9,15,21,27][i],8,[9,15,21,27][i],`background:${bars>i?P.w:P.bg};border-radius:2px`);
  const pct=s.batt<0?0:s.batt, bc=s.charging?P.ok:pct<=10?P.err:pct<=20?P.low:P.w;
  st=box(800-292-120,46,120,36,'',
    box(0,4,38,27,'',st)+
    box(52,6,44,24,`border:${u(2)} solid ${P.dim};border-radius:${u(4)}`)+
    (s.batt<0?'':box(56,10,36*pct/100,16,`background:${bc};border-radius:2px`))+
    box(96,12,5,11,`background:${P.dim};border-radius:2px`));
  let h=banner('',st+btn(800-156-96,12,96,96,'\u27f3','transparent',P.w,56,48)+btn(800-20-96,12,96,96,'\u2699','transparent',P.w,56,48));
  if(s.sync>=0)h+=box(0,120,800,8,`background:${P.dk}`,box(0,0,8*s.sync,8,`background:${P.ok}`));
  let rows='';
  (s.rows||[]).forEach((r,i)=>{
    const y=i*142;
    let row=(r.low?box(20,56,20,20,`background:${P.low};border-radius:50%`):'')+
      box(56,0,361,132,font(48),esc(r.n),'f t')+
      box(460,0,160,132-36,font(64,1,P.w,'justify-content:flex-end'),esc(r.c),'f t')+
      box(460,84,160,40,font(36,0,P.dim,'text-align:right'),esc(r.u),'t')+
      btn(632,14,104,104,'\u2212',P.bg,P.w,64,52);
    rows+=box(24,y,752,132,`background:${P.dk};border-radius:${u(20)}`,row);
  });
  h+=box(0,136,800,1022,'overflow:hidden',box(0,-(s.scroll||0),800,null,'',rows));
  if(s.spinner)h+=box(352,470,96,96,`border:${u(10)} solid ${P.dk};border-top-color:#fff;border-radius:50%`);
  h+=box(24,1176,752,null,font(32,0,s.msg_ink,'text-align:center'),esc(s.msg),'w');
  return h;
}
function item(s){
  const i=s.item;let h=banner('Item');
  h+=box(40,136,720,80,font(64,1,P.w,'text-align:center'),esc(i.n),'t');
  h+=box(40,224,720,228,'flex-direction:column;gap:'+u(16),
    `<span style="${font(96,1)}">${esc(i.c)}</span><span style="${font(36,0,P.dim)}">${esc(i.u)}</span>`,'c');
  h+=btn(46,486,340,120,'Take 1',P.dk,P.w)+btn(414,486,340,120,'Take 2',P.dk,P.w)+
     btn(46,634,340,120,'Take 3',P.dk,P.w)+btn(414,634,340,120,'Take 4',P.dk,P.w)+
     btn(46,782,708,120,'Take\u2026',P.dk,P.w)+box(46,930,708,2,`background:${P.dk}`)+
     btn(46,960,340,120,'Set count',P.w,P.bg)+btn(414,960,340,120,'\u{1F6D2}',P.dk,P.w)+
     btn(240,1120,320,120,'Done',P.w,P.bg);
  return h;
}
function keypad(s){
  const k=s.keypad;
  let h=box(0,0,800,120,`background:${P.dk}`)+btn(20,12,96,96,'\u2190','transparent',P.w,56,48)+
    box(136,0,600,120,font(36,0,P.w),esc(k.t),'f t');
  h+=box(40,120,720,110,font(96,1,P.w,'text-align:center'),esc(k.e),'t');
  h+=box(40,244,720,100,font(32,0,P.dim,'text-align:center'),esc(k.h),'w');
  const keys=['1','2','3','4','5','6','7','8','9','\u232b','0',k.ok||'Set'];
  keys.forEach((t,i)=>{const x=84+(i%3)*216,y=416+Math.floor(i/3)*156;
    h+=btn(x,y,200,140,t,i==11?P.ok:P.dk,i==11?P.bg:P.w,i==11?48:64,20);});
  return h;
}
function settings(s){
  const t=s.settings;let y=150,h=banner('Settings');
  const line=(txt,px,b,c,hh)=>{h+=box(80,y,640,hh,font(px,b,c),esc(txt),'w');y+=hh+16;};
  line('How often to re-read the counts',36,0,P.dim,46);line(t.refresh,48,1,P.w,60);
  h+=box(80,y,640,40,`background:${P.dk};border-radius:${u(20)}`);y+=80;
  line('Screen backlight timeout',36,0,P.dim,46);line(t.sleep,48,1,P.w,60);
  h+=box(80,y,640,40,`background:${P.dk};border-radius:${u(20)}`);y+=80;
  h+=btn(80,y,640,110,'Resync products',P.dk,P.w,48);y+=140;
  line(t.server,36,0,P.w,100);
  if(t.unpair)h+=btn(80,y,640,110,t.unpair,P.dk,P.err,48);
  h+=btn(240,1120,320,120,'Done',P.w,P.bg);
  return h;
}
function pair(s){
  const p=s.pair;let h=banner('Pair');
  h+=box(40,140,720,200,font(36),esc(p.help),'w');
  const field=(y,label,val)=>{h+=box(40,y,720,46,font(36,0,P.dim),esc(label),'t')+
    box(40,y+56,720,76,`background:${P.dk};border:${u(2)} solid #6A4560;border-radius:${u(20)};padding:0 ${u(16)};`+font(36),esc(val),'f t');};
  field(350,'Server address',p.server);field(492,'Pairing code',p.code);
  h+=box(40,634,720,90,font(36,0,p.msg_ink),esc(p.msg),'w');
  h+=btn(240,730,320,120,'Pair',P.w,P.bg);
  if(p.kb)h+=box(0,860,800,420,`background:${P.dk}`,box(0,0,800,420,font(36,0,P.dim),'keyboard','c'));
  else h+=box(0,860,800,420,`background:${P.dk}`,
    box(40,40,340,340,`background:#fff;border-radius:${u(20)};`+font(40,1,'#000'),'QR','c')+
    box(420,40,340,340,font(36),esc(p.qr),'w f'));
  return h;
}
function boot(s){
  return banner('')+box(80,500,640,60,font(48,0,P.w,'text-align:center'),'Starting Up','t')+
    box(352,600,96,96,`border:${u(10)} solid ${P.dk};border-top-color:#fff;border-radius:50%`)+
    box(80,736,640,120,font(36,0,P.dim,'text-align:center'),esc(s.boot),'w');
}
const PAGES={list:'the list',item:'an item',keypad:'the keypad',settings:'Settings',pair:'pairing',boot:'starting up'};
function ago(n){if(n<0)return 'not yet';if(n<90)return n+' s ago';if(n<5400)return Math.round(n/60)+' min ago';return Math.round(n/3600)+' h ago';}
// The overall health line, as Basil Server's renderHealth(): red before amber
// before green, and the reasons under it.
function health(s){
  const bad=[],warn=[];
  if(!s.paired&&!s.server)bad.push('Not paired with Basil Server. Pair it from the Basil Server card or on the panel.');
  if(s.auth_fail>0)bad.push('Basil Server refused this panel\u2019s key. It unpairs if that happens twice.');
  else if(s.server&&s.tried&&!s.ok&&!s.busy)bad.push(s.result||'The last sync failed.');
  if(s.starting||(s.server&&s.sync_age<0))warn.push('Starting up: the first sync hasn\u2019t finished yet.');
  else if(s.ok){
    if(s.sync_age>s.resync_h*3600+1800)warn.push('The product list was last read '+ago(s.sync_age)+'.');
    else if(s.refresh_age>3*s.refresh_every+60)warn.push('The counts were last read '+ago(s.refresh_age)+'.');
  }
  const level=bad.length?'bad':warn.length?'warn':'ok';
  const notes=bad.concat(warn);
  return `<p id=health class='health ${level}'>${level=='bad'?'Needs attention':level=='warn'?'Running, with a warning':'Healthy'}</p>`+
    (notes.length?`<ul class='notes${level=='warn'?' warn':''}'>${notes.map(n=>'<li>'+esc(n)+'</li>').join('')}</ul>`:'');
}
function draw(s){
  let h=({list,item,keypad,settings,pair,boot}[s.page]||boot)(s);
  if(s.toast)h+=btn(24,1280-16-104,752,104,s.toast.t,s.toast.bg,s.toast.ink,36,20);
  if(!s.awake)h+=box(0,0,800,1280,'','','dark')+box(0,0,800,1280,'','Asleep','z');
  document.getElementById('scr').innerHTML=h;
  document.getElementById('hl').innerHTML=health(s);
  const st=document.getElementById('st');
  st.innerHTML=`<dt>Screen</dt><dd>${s.awake?'Awake'+(s.bright<100?' \u00b7 '+s.bright+'%':''):'Asleep'}</dd>`+
    `<dt>Showing</dt><dd>${PAGES[s.page]||s.page}</dd>`+
    `<dt>Server</dt><dd>${esc(s.server||'not paired')}</dd>`+
    `<dt>Items</dt><dd>${s.items}</dd>`+
    `<dt>Last sync</dt><dd>${s.busy?'reading now':ago(s.sync_age)}</dd>`+
    `<dt>Last result</dt><dd>${s.ok?'OK':esc(s.result||'nothing yet')}</dd>`;
}
async function tick(){
  try{const r=await fetch('/state',{cache:'no-store'});
    if(r.status==401){location.reload();return;}
    if(r.status==200)draw(await r.json());
  }catch(e){}
  setTimeout(tick,2000);
}
tick();
)JS";

inline std::string page(const std::string &body, bool refresh = false) {
  std::string out;
  out.reserve(body.size() + 3072);
  out += "<!doctype html><html><head><meta charset=utf-8>"
         "<meta name=viewport content='width=device-width,initial-scale=1'>";
  if (refresh) out += "<meta http-equiv=refresh content=2>";
  out += "<title>Basil Bulk</title><link rel=icon href='/logo.png'><style>";
  out += STYLE;
  out += SCREEN_CSS;
  // Basil, the leaf, then Bulk, as in the README's header. alt is empty on
  // purpose: the words are right beside it.
  out += "</style></head><body>";
  out += SPRITE;
  out += "<main><h1 aria-label='Basil Bulk'><span>Basil</span>"
         "<img src='/logo.png' class=logo alt=''><span class=module>Bulk</span></h1>";
  out += body;
  out += "</main>";
  out += FOLD_JS;
  out += "<footer class=credit>";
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
    return url == "/" || url == "/login" || url == "/pair" || url == "/unpair" || url == "/logout" ||
           url == "/logo.png" || url == "/state";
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
      if (request->hasArg("unpaired"))
        return this->show_(request, sid, "Unpaired. Remove it on Basil Server's admin page too, which revokes its key.",
                           false);
      return this->show_(request, sid, "", false);
    }
    if (url == "/state" && !post) return this->screen_(request, sid);
    if (url == "/login" && post) return this->login_(request);
    if (url == "/pair" && post) return this->pair_(request, sid);
    if (url == "/unpair" && post) return this->unpair_(request, sid);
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
  static void sign_in_(AsyncWebServerRequest *request, const std::string &name, const std::string &username,
                       const char *then = "/") {
    std::string sid = start_(name, username);
    std::string cookie = std::string(COOKIE) + "=" + sid + "; Path=/; HttpOnly; SameSite=Lax; Max-Age=43200";
    std::string body = std::string("<!doctype html><meta http-equiv=refresh content='0;url=") + then + "'><a href='" +
                       then + "'>Continue</a>";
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
    std::string server, status, name, username, device;
    bool bad, busy, in;
    {
      State &s = state();
      std::lock_guard<std::mutex> g(s.lock);
      mode = s.mode;
      server = s.server;
      status = s.status;
      bad = s.status_bad;
      busy = s.busy;
      device = s.device_name;
      Session *x = find_(s, sid);
      in = x != nullptr;
      if (in) {
        name = x->name;
        username = x->username;
      }
    }
    std::string body = card_note(note, note_bad);
    if (mode == GROCY) {
      body += "<div class=card><h2>" + hi("server") + "Grocy</h2><p style='margin:0'>This panel runs from a Grocy server set in "
              "its firmware, so there is nothing to pair.</p></div>";
      return send_page_(request, body);
    }
    if (!in) {
      if (mode == UNPAIRED) {
        body += "<div class=card><h2>" + hi("server") + "Basil Server</h2><p style='margin:0'>This panel isn't paired yet. Scan "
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

    // Capture's Status card: the status beside a redrawn copy of the screen,
    // which goes underneath on a phone. Filled in by SCREEN_JS from /state.
    // The one card that doesn't fold.
    body += "<div class='card scan'><h2>" + hi("status") + "Status</h2><div><div id=hl></div><dl id=st><dt>Screen</dt><dd>Reading..."
            "</dd></dl></div>"
            "<div class=scr id=scr></div></div>";
    body += "<script>";
    body += SCREEN_JS;
    body += "</script>";

    // Capture's pairing_card().
    std::string form = "<form method=post action='/pair' class=pair>"
                       "<input name=server placeholder='http://192.168.1.10:9283' aria-label='Basil Server address' "
                       "inputmode=url spellcheck=false>"
                       "<input name=code placeholder='Pairing code' aria-label='Pairing code' spellcheck=false "
                       "autocomplete=off autocapitalize=characters>"
                       "<button>Pair</button></form>";
    if (mode == PAIRED) {
      body += fold("server", "Basil Server", "Paired &middot; " + html(host_of(server)),
                   "<dl><dt>Server</dt><dd>" + html(server) + "</dd><dt>Device</dt><dd>" +
                       html(device.empty() ? std::string("?") : device) +
                       "</dd></dl>"
                       "<p class=hint style='margin:.75rem 0 1rem'>This panel's name and settings are changed on "
                       "Basil Server's admin page, under Devices. It picks them up within a minute.</p>"
                       "<details><summary class=hint>Pair with another server</summary>" +
                       form +
                       "</details><div class=row style='margin-top:.75rem'>"
                       "<form method=post action='/unpair'><button class=secondary onclick=\"return "
                       "confirm('Unpair this panel? It stops counting from Basil until it pairs again.')\">"
                       "Unpair</button></form></div>");
    } else {
      // Open until you fold it: pairing is the first thing to do.
      body += fold("server", "Basil Server", "Not paired",
                   "<p class=hint style='margin-top:0'>On Basil Server's admin page, open Devices and tap Add a "
                   "device, then type the server's address and the code here.</p>" +
                       form,
                   true);
    }

    // Capture's Account card, last and folded.
    std::string who, how, sum;
    if (name.empty()) {
      who = "This panel's setup link";
      how = "The QR code on its pairing screen";
      sum = "Setup link";
    } else {
      who = html(name);
      if (!username.empty() && username != name) who += " <span class=hint>&middot; " + html(username) + "</span>";
      how = "Basil Server";
      sum = html(name);
    }
    body += fold("account", "Account", sum,
                 "<dl><dt>Signed in as</dt><dd>" + who + "</dd><dt>With</dt><dd>" + how +
                     "</dd></dl><form method=post action='/logout' class=row style='margin-top:.75rem'>"
                     "<button class=secondary>Sign out</button></form>");
    send_page_(request, body, busy);
  }

  /// The screen as JSON, signed in only. The first ask after a quiet spell
  /// answers 204: the loop builds one within a second, and the next poll gets
  /// it.
  void screen_(AsyncWebServerRequest *request, const std::string &sid) {
    std::string json;
    {
      State &s = state();
      std::lock_guard<std::mutex> g(s.lock);
      if (find_(s, sid) == nullptr) {
        request->send(401, "text/plain", "Sign in");
        return;
      }
      uint32_t now = esphome::millis();
      bool fresh = s.screen_polled_ms != 0 && now - s.screen_polled_ms < 15000;
      s.screen_polled_ms = now;
      if (fresh) json = s.screen;
    }
    if (json.empty()) {
      request->send(204);
      return;
    }
    auto *res = request->beginResponse(200, "application/json", json);
    res->addHeader("Cache-Control", "no-store");
    request->send(res);
  }

  /// Capture's Unpair: the panel forgets the server and its key and goes
  /// back to its pairing screen, as Settings -> Unpair does. Everyone signed
  /// in against that server is signed out, as on Capture, except whoever
  /// pressed it: they stay in as the setup link would let them, so they can
  /// pair it with the next server from here.
  void unpair_(AsyncWebServerRequest *request, const std::string &sid) {
    {
      State &s = state();
      std::lock_guard<std::mutex> g(s.lock);
      if (find_(s, sid) == nullptr || s.mode != PAIRED) {
        request->redirect("/");
        return;
      }
      s.unpair_pending = true;
    }
    // ESPHome's loop picks it up within half a second; wait for it, so the
    // page that follows already shows the panel unpaired.
    for (int i = 0; i < 60; i++) {
      vTaskDelay(pdMS_TO_TICKS(50));
      State &s = state();
      std::lock_guard<std::mutex> g(s.lock);
      if (s.mode == UNPAIRED) break;
    }
    ESP_LOGI(TAG, "Unpaired from the web page");
    sign_in_(request, "", "", "/?unpaired=1");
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
