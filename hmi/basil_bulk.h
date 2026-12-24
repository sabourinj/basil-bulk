// =============================================================================
// Basil Bulk - the parts that are easier to read as C++ than as a lambda
// =============================================================================
// Pulled out of basil-bulk.yaml for two reasons, both of them about keeping
// the YAML honest:
//
//   1. The same work happens in several places. Formatting an amount, reading
//      a number out of a Grocy response, pulling an error message out of a 400
//      - each of those was going to be six lines copied into three lambdas,
//      and the third copy is always the one that drifts.
//
//   2. Grocy answers /objects/products with a top-level JSON ARRAY, and
//      ESPHome's json::parse_json() helper only ever hands back a JsonObject:
//      given an array it returns false without calling you. The product scan
//      therefore has to use ArduinoJson directly, and that is a page of code
//      that has no business being indented eight levels deep inside a YAML
//      automation.
//
// Everything here is a free function over plain types - no ESPHome ids, no
// globals, no LVGL. The YAML owns the state and passes it in.
//
// Grocy's JSON is SQLite's: almost every value arrives as a STRING, including
// ids and amounts ("48", "1.5"), and a few arrive as real numbers depending on
// the endpoint. jnum() accepts either, which is why nothing below ever uses
// ArduinoJson's `| default` operator on a numeric field.
// =============================================================================
#pragma once

#include <ArduinoJson.h>

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace basil_bulk {

// ArduinoJson 7 dropped the capacity argument and grows the document itself;
// 6 needs to be told. The product page is the only big one, so the caller
// passes its buffer size and it is simply ignored on 7.
#if defined(ARDUINOJSON_VERSION_MAJOR) && ARDUINOJSON_VERSION_MAJOR >= 7
#define BASIL_JSON_DOC(name, cap) JsonDocument name
#else
#define BASIL_JSON_DOC(name, cap) DynamicJsonDocument name(cap)
#endif

/// A number out of a Grocy field that may be a JSON number, a numeric string,
/// or absent. Returns `dflt` for absent, null and unparseable.
inline float jnum(JsonVariantConst v, float dflt) {
  if (v.isNull()) return dflt;
  if (v.is<float>()) return v.as<float>();
  const char *s = v.as<const char *>();
  if (s == nullptr || *s == '\0') return dflt;
  char *end = nullptr;
  float out = strtof(s, &end);
  if (end == s) return dflt;
  return out;
}

/// A string out of a Grocy field, empty for absent or null.
inline std::string jstr(JsonVariantConst v) {
  if (v.isNull()) return std::string();
  const char *s = v.as<const char *>();
  if (s == nullptr) return std::string();
  return std::string(s);
}

/// Is a checkbox userfield ticked, or Basil Server's `bulk` column set? Grocy
/// stores "1" for a ticked checkbox and leaves the value null when it has
/// never been touched, but a field edited through the API by hand can end up
/// holding any of these. Basil Server's column arrives as a number, 0 or 1.
inline bool is_ticked(JsonVariantConst v) {
  if (v.isNull()) return false;
  if (v.is<bool>()) return v.as<bool>();
  if (v.is<float>()) return v.as<float>() != 0.0f;
  std::string s = jstr(v);
  if (s.empty()) return false;
  for (auto &c : s) c = (char) tolower((unsigned char) c);
  return s == "1" || s == "true" || s == "yes" || s == "on";
}

/// An amount as the screen should read it: no trailing zeros, at most two
/// decimals, and an em dash for "we have not asked Grocy yet".
///
/// 37 -> "37"   1.5 -> "1.5"   0.25 -> "0.25"   NAN -> "-"
inline std::string fmt_amount(float v) {
  if (std::isnan(v)) return "-";
  char buf[24];
  float r = roundf(v * 100.0f) / 100.0f;
  if (fabsf(r - roundf(r)) < 0.005f) {
    snprintf(buf, sizeof(buf), "%.0f", roundf(r));
  } else if (fabsf(r * 10.0f - roundf(r * 10.0f)) < 0.005f) {
    snprintf(buf, sizeof(buf), "%.1f", r);
  } else {
    snprintf(buf, sizeof(buf), "%.2f", r);
  }
  return std::string(buf);
}

/// The unit to print beside an amount. Grocy keeps a singular and a plural per
/// quantity unit; it falls back to the singular because plenty of installs
/// never fill the plural in.
inline std::string unit_for(float amount, const std::string &name,
                           const std::string &plural) {
  bool one = !std::isnan(amount) && fabsf(amount - 1.0f) < 0.001f;
  if (one) return name;
  return plural.empty() ? name : plural;
}

/// The message out of a Grocy 400 body ({"error_message": "..."}), clipped to
/// something a toast can hold. Returns `fallback` for anything else.
inline std::string grocy_error(const std::string &body, const char *fallback) {
  BASIL_JSON_DOC(doc, 2048);
  if (deserializeJson(doc, body)) return std::string(fallback);
  std::string msg = jstr(doc["error_message"]);
  if (msg.empty()) return std::string(fallback);
  if (msg.size() > 48) msg = msg.substr(0, 45) + "...";
  return msg;
}

/// Read one page of GET /objects/products and append the bulk-flagged ones to
/// the caller's arrays.
///
/// Returns how many products the page contained - NOT how many were kept - so
/// the caller can tell a full page (ask for another) from a short one (that
/// was the end). Returns -1 if the body would not parse at all, which on this
/// device almost always means the page was bigger than the response buffer and
/// arrived truncated.
///
/// `count` is both the number of items already collected and where the next
/// one goes; it is advanced in place. `truncated` is set, never cleared, when
/// Grocy has more ticked products than `max_items` slots.
///
/// `bulk_field` says where the flag is. A field name reads that product
/// userfield (Grocy, or a Basil Server older than the `bulk` column). Empty or
/// null reads the product's own `bulk` column, which a Basil Server that no
/// longer sends a `bulk_field` setting has on every product.
inline int parse_products(const std::string &body, int max_items,
                          size_t json_capacity, const char *bulk_field,
                          int *count, int *ids, std::string *names,
                          float *amounts, float *mins,
                          bool *truncated) {
  BASIL_JSON_DOC(doc, json_capacity);
  if (deserializeJson(doc, body)) return -1;
  JsonArrayConst arr = doc.as<JsonArrayConst>();
  if (arr.isNull()) return -1;

  bool use_column = bulk_field == nullptr || bulk_field[0] == '\0';
  int seen = 0;
  for (JsonObjectConst p : arr) {
    seen++;

    // `active` is 1 for a normal product. A product retired in Grocy should
    // not sit on the shelf display waiting to be consumed.
    if (jnum(p["active"], 1.0f) == 0.0f) continue;
    if (!is_ticked(use_column ? p["bulk"] : p["userfields"][bulk_field])) continue;

    if (*count >= max_items) {
      *truncated = true;
      continue;
    }

    int pid = (int) jnum(p["id"], 0);
    std::string pname = jstr(p["name"]);
    if (pid <= 0 || pname.empty()) continue;  // not a row we could act on

    int i = *count;
    ids[i] = pid;
    names[i] = pname;
    amounts[i] = NAN;  // nothing is known about stock until phase two
    mins[i] = jnum(p["min_stock_amount"], 0.0f);
    // Grocy's per-product "quick consume amount". It defaults to 1, which
    // makes a second take button pointless, so the caller substitutes its own
    // step for anything not greater than 1.
    (*count)++;
  }
  return seen;
}

/// Read GET /stock/products/{id} into one item's amount and unit.
///
/// Returns false if the body would not parse. `min` is refreshed from the
/// product object here too, so a minimum changed in Grocy shows up on the next
/// amount refresh rather than waiting for the next product sync.
inline bool parse_stock_detail(const std::string &body, float *amount,
                               std::string *unit, float *min) {
  BASIL_JSON_DOC(doc, 16384);
  if (deserializeJson(doc, body)) return false;
  JsonObjectConst root = doc.as<JsonObjectConst>();
  if (root.isNull()) return false;

  // stock_amount is absent for a product that has never had stock; that is a
  // real zero, not a missing answer.
  *amount = jnum(root["stock_amount"], 0.0f);
  *unit = unit_for(*amount, jstr(root["quantity_unit_stock"]["name"]),
                   jstr(root["quantity_unit_stock"]["name_plural"]));
  *min = jnum(root["product"]["min_stock_amount"], *min);
  return true;
}

/// Read GET /api/basil/bulk - Basil Server's answer to both phases at once:
/// {"items": [{"id", "name", "amount", "min_stock_amount", "unit",
/// "unit_plural"}]}, the active products marked Bulk, by name, with their
/// stock. One request of a few KB instead of paging through every product and
/// then asking about each bulk one.
///
/// Fills the caller's arrays from the top and returns how many items it wrote,
/// or -1 if the body would not parse (nothing is written then, so the list on
/// screen stays as it was). `truncated` is set when the server marks more
/// products Bulk than `max_items` slots, and cleared when it doesn't.
inline int parse_bulk_items(const std::string &body, int max_items,
                            size_t json_capacity, int *ids,
                            std::string *names, float *amounts,
                            std::string *units, float *mins,
                            bool *truncated) {
  BASIL_JSON_DOC(doc, json_capacity);
  if (deserializeJson(doc, body)) return -1;
  JsonArrayConst arr = doc["items"].as<JsonArrayConst>();
  if (arr.isNull()) return -1;

  int count = 0;
  *truncated = false;
  for (JsonObjectConst p : arr) {
    int pid = (int) jnum(p["id"], 0);
    std::string pname = jstr(p["name"]);
    if (pid <= 0 || pname.empty()) continue;  // not a row we could act on
    if (count >= max_items) {
      *truncated = true;
      break;
    }
    float amount = jnum(p["amount"], 0.0f);
    ids[count] = pid;
    names[count] = pname;
    amounts[count] = amount;
    units[count] = unit_for(amount, jstr(p["unit"]), jstr(p["unit_plural"]));
    mins[count] = jnum(p["min_stock_amount"], 0.0f);
    count++;
  }
  return count;
}

/// Where the item with `id` sits in `ids` now, or -1 when it is gone. A
/// re-read list can gain or lose a row above the one the item page shows.
inline int index_of(const int *ids, int count, int id) {
  if (id <= 0) return -1;
  for (int i = 0; i < count; i++)
    if (ids[i] == id) return i;
  return -1;
}

/// Battery percentage from the pack voltage, in volts.
///
/// The table is Seeed's own discharge curve for this unit's 2500 mAh cell,
/// lifted verbatim from their BSP (battery_level_percent_table in
/// Seeed-Studio/reTerminal-D1001, components/esp32_p4_re_terminal_d1001/src):
/// 21 points in millivolts, one every 5%, interpolated between. A LiPo's
/// voltage does not track its charge anywhere near linearly - two thirds of
/// this curve lives between 3.65 V and 3.98 V - so a straight line from 3.3 to
/// 4.2 would read about 40% when the pack is actually half empty.
// How many of four bars a signal strength is worth. The thresholds are the
// ones everything else uses, so a panel beside a phone agrees with it.
inline int wifi_bars(float rssi) {
  if (std::isnan(rssi)) return -1;
  if (rssi >= -55) return 4;
  if (rssi >= -65) return 3;
  if (rssi >= -75) return 2;
  if (rssi >= -85) return 1;
  return 0;
}

inline int battery_percent(float volts) {
  static const int kCurve[21] = {3262, 3390, 3467, 3554, 3619, 3659, 3686,
                                 3710, 3731, 3752, 3774, 3797, 3827, 3855,
                                 3880, 3901, 3915, 3934, 3958, 3978, 4047};
  if (std::isnan(volts)) return -1;
  int mv = (int) (volts * 1000.0f);
  if (mv < kCurve[0]) return 0;
  for (int i = 1; i < 21; i++) {
    if (mv < kCurve[i]) {
      int span = kCurve[i] - kCurve[i - 1];
      if (span <= 0) return i * 5;
      return (i - 1) * 5 + (5 * (mv - kCurve[i - 1])) / span;
    }
  }
  return 100;
}

}  // namespace basil_bulk
