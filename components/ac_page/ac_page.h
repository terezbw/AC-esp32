#pragma once

// IDF headers FIRST, so that esphome/core/log.h (included after) wins the
// ESP_LOGx macro definitions. If esp_http_server.h (which pulls in esp_log.h)
// is included last, IDF's ESP_LOGx shadow ESPHome's and our logs vanish to
// the UART console instead of the API log stream.
#include "esp_http_server.h"
#include "esp_err.h"
#include "mbedtls/base64.h"

#include "esphome/core/component.h"
#include "esphome/core/log.h"
#include "esphome/components/switch/switch.h"
#include "esphome/components/sensor/sensor.h"
#include "esphome/components/text_sensor/text_sensor.h"
#include "esphome/components/select/select.h"
#include "esphome/components/number/number.h"

#include <map>
#include <string>
#include <utility>
#include <cmath>

namespace esphome {
namespace ac_page {

static const char *const TAG = "ac_page";

class ACPage : public Component {
 public:
  void set_port(uint16_t port) { this->port_ = port; }
  void add_command(const std::string &token, switch_::Switch *sw) {
    this->commands_[token] = sw;
  }
  void add_sensor(const std::string &key, sensor::Sensor *s) {
    this->sensors_[key] = s;
  }
  void add_text_sensor(const std::string &key, text_sensor::TextSensor *s) {
    this->text_sensors_[key] = s;
  }
  // Stateful toggle switches (Auto, Predictive, Schedule) - distinct from
  // the momentary IR commands_. These can be read and set on/off.
  void add_toggle(const std::string &key, switch_::Switch *sw) {
    this->toggles_[key] = sw;
  }
  void add_select(const std::string &key, select::Select *sel) {
    this->selects_[key] = sel;
  }
  void add_number(const std::string &key, number::Number *num) {
    this->numbers_[key] = num;
  }

  // Set HTTP basic auth credentials. Precomputes the expected
  // "Basic <base64(user:pass)>" header value once, at config time.
  void set_auth(const std::string &user, const std::string &pass) {
    this->auth_enabled_ = !user.empty();
    if (!this->auth_enabled_)
      return;
    std::string raw = user + ":" + pass;
    unsigned char out[128];
    size_t olen = 0;
    if (mbedtls_base64_encode(out, sizeof(out), &olen,
                              reinterpret_cast<const unsigned char *>(raw.c_str()),
                              raw.size()) == 0) {
      this->expected_auth_ = "Basic " + std::string(reinterpret_cast<char *>(out), olen);
    }
  }

  // Start AFTER wifi/network is up. WIFI-level setup priority is fine.
  float get_setup_priority() const override { return setup_priority::LATE; }

  void setup() override {
    ESP_LOGI(TAG, "ac_page setup() starting, target port %u", this->port_);

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = this->port_;
    cfg.ctrl_port = this->port_ + 1;   // control socket must also be unique
    // give a little headroom for our two handlers
    cfg.max_uri_handlers = 8;
    cfg.lru_purge_enable = true;

    esp_err_t err = httpd_start(&this->server_, &cfg);
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "httpd_start failed on port %u: %s (0x%x)",
               this->port_, esp_err_to_name(err), err);
      this->mark_failed();
      return;
    }

    // stash `this` so the static handlers can reach the instance
    httpd_uri_t root = {};
    root.uri = "/";
    root.method = HTTP_GET;
    root.handler = &ACPage::handle_root_;
    root.user_ctx = this;
    httpd_register_uri_handler(this->server_, &root);

    httpd_uri_t cmd = {};
    cmd.uri = "/cmd";
    cmd.method = HTTP_GET;   // GET keeps the JS trivial; it's a LAN action
    cmd.handler = &ACPage::handle_cmd_;
    cmd.user_ctx = this;
    httpd_register_uri_handler(this->server_, &cmd);

    httpd_uri_t state = {};
    state.uri = "/state";
    state.method = HTTP_GET;
    state.handler = &ACPage::handle_state_;
    state.user_ctx = this;
    httpd_register_uri_handler(this->server_, &state);

    httpd_uri_t setu = {};
    setu.uri = "/set";
    setu.method = HTTP_GET;
    setu.handler = &ACPage::handle_set_;
    setu.user_ctx = this;
    httpd_register_uri_handler(this->server_, &setu);

    ESP_LOGI(TAG, "custom AC page serving on http://<device>:%u/", this->port_);
  }

  void dump_config() override {
    ESP_LOGCONFIG(TAG, "AC Page:");
    ESP_LOGCONFIG(TAG, "  Port: %u", this->port_);
    ESP_LOGCONFIG(TAG, "  Commands: %u", (unsigned) this->commands_.size());
    ESP_LOGCONFIG(TAG, "  Basic auth: %s", this->auth_enabled_ ? "ENABLED" : "disabled");
  }

 protected:
  uint16_t port_{80};
  httpd_handle_t server_{nullptr};
  std::map<std::string, switch_::Switch *> commands_;
  std::map<std::string, sensor::Sensor *> sensors_;
  std::map<std::string, text_sensor::TextSensor *> text_sensors_;
  std::map<std::string, switch_::Switch *> toggles_;
  std::map<std::string, select::Select *> selects_;
  std::map<std::string, number::Number *> numbers_;
  bool auth_enabled_{false};
  std::string expected_auth_;

  // Returns true if the request is authorized (or auth is disabled).
  // On failure, sends a 401 with WWW-Authenticate so the browser shows
  // its native username/password prompt, and returns false.
  static bool check_auth_(httpd_req_t *req) {
    auto *self = static_cast<ACPage *>(req->user_ctx);
    if (!self->auth_enabled_)
      return true;

    char hdr[160] = {0};
    if (httpd_req_get_hdr_value_str(req, "Authorization", hdr, sizeof(hdr)) == ESP_OK &&
        self->expected_auth_ == hdr) {
      return true;
    }

    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"AC Panel\"");
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_sendstr(req, "Authentication required");
    return false;
  }

  // ---- GET /  -> the page ----
  static esp_err_t handle_root_(httpd_req_t *req) {
    if (!check_auth_(req))
      return ESP_OK;   // 401 already sent
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    // Serve in one shot. PAGE is a static string below.
    return httpd_resp_send(req, PAGE, HTTPD_RESP_USE_STRLEN);
  }

  // ---- GET /cmd?c=<token> -> press the matching switch ----
  static esp_err_t handle_cmd_(httpd_req_t *req) {
    if (!check_auth_(req))
      return ESP_OK;   // 401 already sent
    auto *self = static_cast<ACPage *>(req->user_ctx);

    char query[64] = {0};
    char token[32] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "c", token, sizeof(token)) == ESP_OK) {
      auto it = self->commands_.find(std::string(token));
      if (it != self->commands_.end()) {
        ESP_LOGI(TAG, "web page -> press '%s'", token);
        it->second->turn_on();   // fires the switch's turn_on_action (IR + 2s auto-off)
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"ok\":true}");
      }
      ESP_LOGW(TAG, "unknown command token '%s'", token);
    }
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":false}");
  }

  // ---- GET /state -> current readouts as JSON ----
  // Builds e.g. {"temp":26.8,"hum":63,"state":"OFF","mode":"FAN",...}
  // NaN sensor values are emitted as null so the page can show a dash.
  static esp_err_t handle_state_(httpd_req_t *req) {
    if (!check_auth_(req))
      return ESP_OK;
    auto *self = static_cast<ACPage *>(req->user_ctx);

    std::string json = "{";
    bool first = true;

    for (auto &kv : self->sensors_) {
      if (!first) json += ",";
      first = false;
      float v = kv.second->state;   // may be NaN before first read
      json += "\"" + kv.first + "\":";
      if (std::isnan(v)) {
        json += "null";
      } else {
        char buf[16];
        snprintf(buf, sizeof(buf), "%.1f", v);
        json += buf;
      }
    }

    for (auto &kv : self->text_sensors_) {
      if (!first) json += ",";
      first = false;
      json += "\"" + kv.first + "\":\"" + kv.second->state + "\"";
    }

    for (auto &kv : self->toggles_) {
      if (!first) json += ",";
      first = false;
      json += "\"" + kv.first + "\":" + (kv.second->state ? "true" : "false");
    }

    for (auto &kv : self->selects_) {
      if (!first) json += ",";
      first = false;
      // Select::state was removed in 2026.7; current_option() returns a
      // StringRef. It is null-terminated, so c_str() is safe and avoids
      // any ambiguity in the string concatenation.
      json += "\"" + kv.first + "\":\"" + kv.second->current_option().c_str() + "\"";
    }

    for (auto &kv : self->numbers_) {
      if (!first) json += ",";
      first = false;
      float v = kv.second->state;
      json += "\"" + kv.first + "\":";
      if (std::isnan(v)) {
        json += "null";
      } else {
        char buf[16];
        snprintf(buf, sizeof(buf), "%.1f", v);
        json += buf;
      }
    }

    json += "}";

    httpd_resp_set_type(req, "application/json");
    // allow the page to poll without caching
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, json.c_str());
  }

  // ---- GET /set?t=<type>&k=<key>&v=<value> ----
  // t=toggle  v=on|off      -> switch on/off
  // t=select  v=<option>    -> select set option (URL-encoded)
  // t=number  v=<float>     -> number set value
  static esp_err_t handle_set_(httpd_req_t *req) {
    if (!check_auth_(req))
      return ESP_OK;
    auto *self = static_cast<ACPage *>(req->user_ctx);

    char query[128] = {0};
    char type[16] = {0}, key[32] = {0}, val[48] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "t", type, sizeof(type)) == ESP_OK &&
        httpd_query_key_value(query, "k", key, sizeof(key)) == ESP_OK &&
        httpd_query_key_value(query, "v", val, sizeof(val)) == ESP_OK) {

      // URL-decode val in place (handles %20, + etc. minimally: %XX and +)
      url_decode_(val);
      std::string k(key), v(val), t(type);

      if (t == "toggle") {
        auto it = self->toggles_.find(k);
        if (it != self->toggles_.end()) {
          if (v == "on")  it->second->turn_on();
          else            it->second->turn_off();
          ESP_LOGI(TAG, "set toggle %s -> %s", key, v.c_str());
          return ok_(req);
        }
      } else if (t == "select") {
        auto it = self->selects_.find(k);
        if (it != self->selects_.end()) {
          auto call = it->second->make_call();
          call.set_option(v);
          call.perform();
          ESP_LOGI(TAG, "set select %s -> %s", key, v.c_str());
          return ok_(req);
        }
      } else if (t == "number") {
        auto it = self->numbers_.find(k);
        if (it != self->numbers_.end()) {
          float f = strtof(v.c_str(), nullptr);
          auto call = it->second->make_call();
          call.set_value(f);
          call.perform();
          ESP_LOGI(TAG, "set number %s -> %.2f", key, f);
          return ok_(req);
        }
      }
      ESP_LOGW(TAG, "set: unknown %s/%s", type, key);
    }
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":false}");
  }

  static esp_err_t ok_(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
  }

  // Minimal in-place URL decode: %XX hex and '+' -> space.
  static void url_decode_(char *s) {
    char *d = s;
    for (char *p = s; *p; ++p) {
      if (*p == '+') {
        *d++ = ' ';
      } else if (*p == '%' && p[1] && p[2]) {
        auto hex = [](char c) -> int {
          if (c >= '0' && c <= '9') return c - '0';
          if (c >= 'a' && c <= 'f') return c - 'a' + 10;
          if (c >= 'A' && c <= 'F') return c - 'A' + 10;
          return 0;
        };
        *d++ = (char) ((hex(p[1]) << 4) | hex(p[2]));
        p += 2;
      } else {
        *d++ = *p;
      }
    }
    *d = '\0';
  }

  // ---- the embedded page ----
  // Raw string literal; the JS calls same-origin /cmd?c=<token>, so there
  // is no CORS, no auth juggling, no mixed content.
  static constexpr const char *PAGE = R"HTMLPAGE(<!DOCTYPE html>
<html lang="en"><head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1, viewport-fit=cover">
<meta name="apple-mobile-web-app-capable" content="yes">
<meta name="apple-mobile-web-app-status-bar-style" content="default">
<meta name="theme-color" content="#f7f8fa">
<title>AC Panel</title>
<style>
:root{--panel:#ffffff;--panel-edge:#e2e5e9;--groove:#eceef1;--ink:#1c2024;--dim:#6a737c;--faint:#9aa2ab;--ledoff:#c8d0c6;--ledon:#22b34a;--btn:#f4f6f8;--btnedge:#d5dae0;--btnpress:#e6e9ed;--accent:#0d97b8;--danger:#d9541f;}
*{box-sizing:border-box;margin:0;padding:0;}
body{min-height:100vh;background:linear-gradient(180deg,#f7f8fa,#eef0f3);color:var(--ink);font-family:"SF Mono",ui-monospace,monospace;display:flex;justify-content:center;padding:max(24px,env(safe-area-inset-top)) 14px 48px;}
.device{width:100%;max-width:460px;}
.panel{background:var(--panel);border:1px solid var(--panel-edge);border-radius:18px;box-shadow:0 12px 32px -12px rgba(20,30,45,.18);overflow:hidden;}
.head{padding:18px 20px 16px;border-bottom:1px solid var(--panel-edge);}
.head h1{font-size:15px;font-weight:600;}
.head .sub{font-size:11px;color:var(--dim);margin-top:2px;}
.dot{display:inline-block;width:7px;height:7px;border-radius:50%;background:var(--accent);box-shadow:0 0 8px var(--accent);margin-right:6px;vertical-align:middle;animation:pulse 2.4s ease-in-out infinite;}
@keyframes pulse{0%,100%{opacity:1}50%{opacity:.35}}
.readout{display:grid;grid-template-columns:repeat(3,1fr);gap:1px;background:var(--panel-edge);border-bottom:1px solid var(--panel-edge);}
.cell{background:#fafbfc;padding:11px 10px 10px;text-align:center;}
.cell .k{font-size:9px;color:var(--dim);letter-spacing:.07em;text-transform:uppercase;}
.cell .v{font-size:15px;margin-top:3px;font-weight:600;}
.cell .v.cold{color:var(--accent);}
.cell .v.on{color:var(--ledon);}
.nextbar{display:flex;align-items:center;justify-content:space-between;padding:9px 20px;background:#f2f9f4;border-bottom:1px solid var(--panel-edge);}
.nextbar .nk{font-size:9px;text-transform:uppercase;letter-spacing:.08em;color:var(--dim);}
.nextbar .nv{font-size:13px;font-weight:600;color:var(--ledon);font-variant-numeric:tabular-nums;}
.rows{padding:6px 0 10px;}
.row{display:grid;grid-template-columns:30px 1fr auto 84px;align-items:center;gap:11px;padding:12px 20px;position:relative;}
.row+.row::before{content:"";position:absolute;top:0;left:20px;right:20px;height:1px;background:linear-gradient(90deg,transparent,#e6e9ed 12%,#e6e9ed 88%,transparent);}
.ic{width:20px;height:20px;color:var(--dim);}.ic svg{width:100%;height:100%;display:block;}
.row.power .ic{color:var(--danger);}
.name{font-size:14px;font-weight:500;}.code{font-size:10px;color:var(--faint);margin-top:3px;letter-spacing:.04em;}
.led{width:13px;height:13px;border-radius:50%;background:var(--ledoff);border:1px solid #b3bcb0;box-shadow:0 0 0 1px rgba(0,0,0,.04) inset;transition:background .45s,box-shadow .45s;justify-self:center;}
.led.lit{background:var(--ledon);border-color:var(--ledon);box-shadow:0 0 5px 1px rgba(34,179,74,.7),0 0 10px 2px rgba(34,179,74,.35);transition:background .05s,box-shadow .05s;}
.press{font-family:inherit;font-size:11px;font-weight:600;letter-spacing:.12em;color:var(--ink);background:linear-gradient(180deg,#ffffff,var(--btn));border:1px solid var(--btnedge);border-radius:9px;padding:11px 0;cursor:pointer;transition:transform .08s,background .12s,border-color .12s;box-shadow:0 1px 2px rgba(20,30,45,.06);-webkit-tap-highlight-color:transparent;user-select:none;}
.press:active{transform:translateY(1px);background:var(--btnpress);}
.press.busy{color:var(--ledon);border-color:rgba(34,179,74,.5);}
.press:focus-visible{outline:2px solid var(--accent);outline-offset:2px;}
.foot{margin-top:14px;font-size:10.5px;line-height:1.6;color:var(--faint);text-align:center;}
.sec{border-top:1px solid var(--panel-edge);padding:4px 0 8px;}
.sec-h{font-size:10px;text-transform:uppercase;letter-spacing:.08em;color:var(--dim);padding:12px 20px 6px;}
.ctl{display:grid;grid-template-columns:1fr auto;align-items:center;gap:12px;padding:9px 20px;position:relative;}
.ctl+.ctl::before{content:"";position:absolute;top:0;left:20px;right:20px;height:1px;background:#eef0f3;}
.ctl .lab{font-size:13px;}
.ctl .lab .u{color:var(--faint);font-size:11px;margin-left:4px;}
/* toggle */
.sw{width:42px;height:24px;border-radius:12px;background:#cfd6dd;position:relative;cursor:pointer;transition:background .18s;flex:none;}
.sw.on{background:var(--ledon);}
.sw::after{content:"";position:absolute;top:2px;left:2px;width:20px;height:20px;border-radius:50%;background:#fff;box-shadow:0 1px 2px rgba(0,0,0,.25);transition:left .18s;}
.sw.on::after{left:20px;}
/* select */
.sel{font-family:inherit;font-size:13px;color:var(--ink);background:var(--btn);border:1px solid var(--btnedge);border-radius:8px;padding:7px 10px;cursor:pointer;min-width:78px;}
.sel:focus{outline:2px solid var(--accent);outline-offset:1px;}
/* number stepper */
.num{display:flex;align-items:center;gap:8px;}
.num button{width:30px;height:30px;border-radius:8px;border:1px solid var(--btnedge);background:var(--btn);font-size:16px;font-weight:600;color:var(--ink);cursor:pointer;line-height:1;}
.num button:active{background:var(--btnpress);}
.num .val{min-width:44px;text-align:center;font-size:14px;font-weight:600;}
@media(prefers-reduced-motion:reduce){.dot{animation:none;}.led{transition:background .2s,box-shadow .2s;}}
</style></head><body>
<div class="device"><div class="panel">
<div class="head"><h1>De'Longhi EX93 &middot; Manual IR</h1><div class="sub"><span class="dot"></span>esp32-elegoo-startkit</div></div>
<div class="readout">
<div class="cell"><div class="k">Room</div><div class="v" id="r-temp">&mdash;</div></div>
<div class="cell"><div class="k">Humidity</div><div class="v" id="r-hum">&mdash;</div></div>
<div class="cell"><div class="k">State</div><div class="v" id="r-state">&mdash;</div></div>
<div class="cell"><div class="k">Mode</div><div class="v" id="r-mode">&mdash;</div></div>
<div class="cell"><div class="k">Phase</div><div class="v" id="r-phase">&mdash;</div></div>
<div class="cell"><div class="k">Setpoint</div><div class="v" id="r-set">&mdash;</div></div>
</div>
<div class="nextbar" id="nextbar"><span class="nk">Next</span><span class="nv" id="r-next">&mdash;</span></div>
<div class="rows" id="rows"></div>
<div class="sec"><div class="sec-h">Auto settings</div><div id="toggles"></div><div id="autonums"></div></div>
<div class="sec"><div class="sec-h">Schedule</div><div id="sched"></div></div>
<div class="sec"><div class="sec-h">Prediction</div><div id="predbox"></div></div>
</div>
<p class="foot">Tap PRESS &mdash; the LED confirms the IR code was sent.<br>Served from the ESP32 &middot; commands proxied on-device.</p>
</div>
<script>
var C=[
 {k:"power",n:"Power",c:"0x7C83",i:"power"},
 {k:"mode",n:"Mode",c:"0x3EC1",i:"snow"},
 {k:"up",n:"Temp Up",c:"0x7B84",i:"up"},
 {k:"down",n:"Temp Down",c:"0x7F80",i:"down"},
 {k:"fan",n:"Fan Speed",c:"0x3FC0",i:"fan"},
 {k:"eco",n:"Eco",c:"0x7D82",i:"leaf"},
 {k:"night",n:"Night",c:"0x7986",i:"moon"}
];
var I={
 power:'<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round"><path d="M12 4v8"/><path d="M7.5 7a7 7 0 1 0 9 0"/></svg>',
 snow:'<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.6" stroke-linecap="round"><path d="M12 3v18M4.5 7.5l15 9M19.5 7.5l-15 9"/></svg>',
 up:'<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round"><path d="M12 19V6"/><path d="M6 12l6-6 6 6"/></svg>',
 down:'<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round"><path d="M12 5v13"/><path d="M6 12l6 6 6-6"/></svg>',
 fan:'<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.6"><circle cx="12" cy="12" r="1.6"/><path d="M12 10.4C12 6 13 3 15.5 3S18 6.5 12 10.4Z" fill="currentColor" stroke="none"/><path d="M13.6 12C18 12 21 13 21 15.5S17.5 18 13.6 12Z" fill="currentColor" stroke="none"/><path d="M12 13.6C12 18 11 21 8.5 21S6 17.5 12 13.6Z" fill="currentColor" stroke="none"/><path d="M10.4 12C6 12 3 11 3 8.5S6.5 6 10.4 12Z" fill="currentColor" stroke="none"/></svg>',
 leaf:'<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.6" stroke-linecap="round" stroke-linejoin="round"><path d="M4 20C4 11 10 5 20 5c0 10-6 15-15 15Z"/></svg>',
 moon:'<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.6" stroke-linecap="round" stroke-linejoin="round"><path d="M20 14.5A7.5 7.5 0 1 1 9.5 4a6 6 0 0 0 10.5 10.5Z"/></svg>'
};
var rows=document.getElementById("rows"),T={};
C.forEach(function(x){
 var r=document.createElement("div");
 r.className="row"+(x.k==="power"?" power":"");
 r.innerHTML='<span class="ic">'+I[x.i]+'</span>'
  +'<span><span class="name" style="display:block">'+x.n+'</span><span class="code" style="display:block">NEC &middot; '+x.c+'</span></span>'
  +'<span class="led" id="l-'+x.k+'"></span>'
  +'<button class="press" id="b-'+x.k+'">PRESS</button>';
 rows.appendChild(r);
 var led=r.querySelector(".led"),btn=r.querySelector(".press");
 btn.addEventListener("click",function(){fire(x,led,btn);});
});
function fire(x,led,btn){
 clearTimeout(T[x.k]);
 led.classList.add("lit");btn.classList.add("busy");
 fetch("/cmd?c="+x.k).then(function(r){if(!r.ok)throw 0;
   T[x.k]=setTimeout(function(){led.classList.remove("lit");btn.classList.remove("busy");},2000);
 }).catch(function(){
   led.style.background="var(--danger)";led.style.boxShadow="0 0 8px 2px var(--danger)";
   T[x.k]=setTimeout(function(){led.classList.remove("lit");led.style.background="";led.style.boxShadow="";btn.classList.remove("busy");},1200);
 });
}
/* ---- stateful controls: toggles, selects, numbers ---- */
function set(t,k,v){return fetch("/set?t="+t+"&k="+k+"&v="+encodeURIComponent(v));}

var TOG=[{k:"auto",n:"Auto"}];                       // Auto settings section
var TOG_PRED=[{k:"pred",n:"Predictive turn-on"}];    // Prediction section
var TOG_SCHED=[{k:"sched",n:"Schedule enabled"}];    // Schedule section
var TOG_ALL=[].concat(TOG,TOG_PRED,TOG_SCHED);       // for poll() sync
var SELA=[
 {k:"target",n:"Target temp",u:"\u00b0C",o:["24.0","24.5","25.0","25.5","26.0","26.5","27.0","27.5","28.0"]},
 {k:"delay",n:"Fan on after",o:["2min","3min","4min","5min"]},
 {k:"timeout",n:"Turn off after",o:["10min","11min","12min","13min","14min","15min","16min","17min","18min","19min","20min"]}
];
var NUMA=[
 {k:"gap",n:"Sensitive gap",u:"\u00b0C",min:0.2,max:2.0,step:0.1,dec:1},
 {k:"minoff",n:"AC protection",u:"min",min:5,max:30,step:1,dec:0}
];
var HRS=[];for(var i=0;i<24;i++)HRS.push(""+i);
var MINS=["00","05","10","15","20","25","30","35","40","45","50","55"];
var SELS=[
 {k:"onhour",n:"ON hour",o:HRS},{k:"onmin",n:"ON minute",o:MINS},
 {k:"offhour",n:"OFF hour",o:HRS},{k:"offmin",n:"OFF minute",o:MINS}
];
var SELP=[{k:"predint",n:"Interval",o:["30s","1min","2min","5min"]}];
var NUMP=[{k:"predpts",n:"Points",u:"",min:3,max:12,step:1,dec:0}];

function mkToggle(x){
 var r=document.createElement("div");r.className="ctl";
 r.innerHTML='<span class="lab">'+x.n+'</span><div class="sw" id="tg-'+x.k+'"></div>';
 r.querySelector(".sw").addEventListener("click",function(){
   var el=this,on=!el.classList.contains("on");
   el.classList.toggle("on",on);            // optimistic
   set("toggle",x.k,on?"on":"off").catch(function(){el.classList.toggle("on",!on);});
 });
 return r;
}
function mkSelect(x){
 var r=document.createElement("div");r.className="ctl";
 var opts=x.o.map(function(o){return '<option value="'+o+'">'+o+'</option>';}).join("");
 r.innerHTML='<span class="lab">'+x.n+(x.u?' <span class="u">'+x.u+'</span>':'')+'</span>'
  +'<select class="sel" id="se-'+x.k+'">'+opts+'</select>';
 r.querySelector("select").addEventListener("change",function(){set("select",x.k,this.value);});
 return r;
}
function mkNumber(x){
 var r=document.createElement("div");r.className="ctl";
 r.innerHTML='<span class="lab">'+x.n+(x.u?' <span class="u">'+x.u+'</span>':'')+'</span>'
  +'<div class="num"><button data-d="-1">\u2212</button><span class="val" id="nu-'+x.k+'">\u2014</span><button data-d="1">+</button></div>';
 var val=r.querySelector(".val");
 r.querySelectorAll("button").forEach(function(b){
   b.addEventListener("click",function(){
     var cur=parseFloat(val.textContent);if(isNaN(cur))cur=x.min;
     var nv=Math.min(x.max,Math.max(x.min,cur+parseInt(b.dataset.d)*x.step));
     nv=Math.round(nv/x.step)*x.step;
     val.textContent=nv.toFixed(x.dec);                 // optimistic
     set("number",x.k,nv.toFixed(x.dec));
   });
 });
 return r;
}
(function build(){
 var tg=document.getElementById("toggles");TOG.forEach(function(x){tg.appendChild(mkToggle(x));});
 var an=document.getElementById("autonums");
 SELA.forEach(function(x){an.appendChild(mkSelect(x));});
 NUMA.forEach(function(x){an.appendChild(mkNumber(x));});
 // Schedule section: enable toggle first, then the times
 var sc=document.getElementById("sched");
 TOG_SCHED.forEach(function(x){sc.appendChild(mkToggle(x));});
 SELS.forEach(function(x){sc.appendChild(mkSelect(x));});
 // Prediction section: enable toggle first, then interval + points
 var pb=document.getElementById("predbox");
 TOG_PRED.forEach(function(x){pb.appendChild(mkToggle(x));});
 SELP.forEach(function(x){pb.appendChild(mkSelect(x));});
 NUMP.forEach(function(x){pb.appendChild(mkNumber(x));});
})();

/* ---- live readouts: poll /state every 5s ---- */
function setv(id,txt,cls){var e=document.getElementById(id);if(!e)return;e.textContent=txt;e.className="v"+(cls?" "+cls:"");}
function poll(){
 fetch("/state").then(function(r){return r.json();}).then(function(s){
   setv("r-temp", s.temp==null?"\u2014":s.temp.toFixed(1)+"\u00b0");
   setv("r-hum",  s.hum==null?"\u2014":Math.round(s.hum)+"%");
   setv("r-state",s.state||"\u2014", s.state==="ON"?"on":"");
   setv("r-mode", s.mode||"\u2014",  s.mode==="COLD"?"cold":"");
   setv("r-phase",s.phase||"\u2014");
   setv("r-set",  s.setpoint==null?"\u2014":Math.round(s.setpoint)+"\u00b0");
   var nb=document.getElementById("r-next");if(nb&&s.next!=null)nb.textContent=s.next;
   // sync stateful controls (skip a control the user is actively editing)
   TOG_ALL.forEach(function(x){var e=document.getElementById("tg-"+x.k);if(e&&typeof s[x.k]==="boolean")e.classList.toggle("on",s[x.k]);});
   [].concat(SELA,SELS,SELP).forEach(function(x){var e=document.getElementById("se-"+x.k);if(e&&s[x.k]!=null&&e!==document.activeElement)e.value=s[x.k];});
   [].concat(NUMA,NUMP).forEach(function(x){var e=document.getElementById("nu-"+x.k);if(e&&s[x.k]!=null)e.textContent=Number(s[x.k]).toFixed(x.dec);});
 }).catch(function(){});
}
poll();
setInterval(poll,2000);
</script>
</body></html>
)HTMLPAGE";
};

}  // namespace ac_page
}  // namespace esphome
