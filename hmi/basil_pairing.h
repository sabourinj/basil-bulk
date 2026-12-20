// =============================================================================
// Basil Bulk - pairing with Basil Server
// =============================================================================
// The panel pairs itself: its pairing screen takes Basil Server's address and
// the 8-character code from the server's admin page (Devices -> Add a device),
// and POST /api/basil/devices/pair answers with this panel's own API key and
// its settings. basil-bulk.yaml keeps those in flash and sends a heartbeat to
// /api/basil/devices/me/heartbeat every minute; when the heartbeat's
// config_version moves, it refetches /api/basil/devices/me/config.
//
// Like basil_bulk.h, these are free functions over plain types: the YAML owns
// the state and passes it in. They are kept apart from basil_bulk.h because
// that file's rules have a Python twin (tools/basil_bulk_rules.py) and these
// don't.
// =============================================================================
#pragma once

#include "basil_bulk.h"

#include <string>

namespace basil_pairing {

using basil_bulk::jnum;
using basil_bulk::jstr;

/// What the panel runs with once paired: from the pairing answer, and again
/// from every config refetch.
struct Config {
  std::string api_key;      // only in the pairing answer
  std::string kind;         // "bulk"; an older server says "capture"
  std::string device_name;
  // The product userfield that marks a bulk item, from an older Basil Server.
  // Empty means the product's own `bulk` column: a server that has the column
  // sends no bulk_field at all.
  std::string bulk_field;
  int shopping_list_id = 1;
  int config_version = 0;
};

/// A server address as typed: spaces dropped, http:// added when there is no
/// scheme, and no trailing slash or /api (the panel adds /api itself).
inline std::string normalize_server(const std::string &typed) {
  std::string s;
  for (char c : typed)
    if (!isspace((unsigned char) c)) s += c;
  if (s.empty()) return s;
  std::string lower = s;
  for (auto &c : lower) c = (char) tolower((unsigned char) c);
  if (lower.rfind("http://", 0) != 0 && lower.rfind("https://", 0) != 0) s = "http://" + s;
  while (!s.empty() && s.back() == '/') s.pop_back();
  if (s.size() >= 4 && s.compare(s.size() - 4, 4, "/api") == 0) s.resize(s.size() - 4);
  while (!s.empty() && s.back() == '/') s.pop_back();
  return s;
}

/// A pairing code as typed: upper case, without spaces or dashes. The server
/// also reads O, I and L as 0, 1 and 1, so those are left to it.
inline std::string normalize_code(const std::string &typed) {
  std::string s;
  for (char c : typed) {
    if (isspace((unsigned char) c) || c == '-') continue;
    s += (char) toupper((unsigned char) c);
  }
  return s;
}

/// Reads the pairing answer or a config refetch. The pairing answer is the
/// config with "api_key" beside it. False if it wouldn't parse.
inline bool parse_config(const std::string &body, Config *out) {
  BASIL_JSON_DOC(doc, 4096);
  if (deserializeJson(doc, body)) return false;
  if (!doc["api_key"].isNull()) out->api_key = jstr(doc["api_key"]);
  JsonVariantConst device = doc["device"];
  out->kind = jstr(device["kind"]);
  out->device_name = jstr(device["name"]);
  out->config_version = (int) jnum(doc["config_version"], 0);
  JsonVariantConst settings = doc["settings"];
  // Absent: the server has the `bulk` column. Present but blank: an older
  // server's default, which was always the "bulk" userfield.
  if (settings["bulk_field"].isNull()) {
    out->bulk_field.clear();
  } else {
    std::string field = jstr(settings["bulk_field"]);
    out->bulk_field = field.empty() ? std::string("bulk") : field;
  }
  int list = (int) jnum(settings["shopping_list_id"], 0);
  if (list > 0) out->shopping_list_id = list;
  return true;
}

/// The config_version in a heartbeat's answer, or -1 if it wouldn't parse.
inline int parse_heartbeat(const std::string &body) {
  BASIL_JSON_DOC(doc, 512);
  if (deserializeJson(doc, body)) return -1;
  return (int) jnum(doc["config_version"], -1);
}

/// What the pairing screen says when the server refused: its own words when it
/// sent some ("That pairing code is wrong, used or expired..."), else why.
inline std::string pair_error(int status, const std::string &body) {
  if (status == 404) return "That address isn't a Basil Server that pairs devices";
  // Not grocy_error(): that cuts at 48 characters for a toast, and the
  // pairing screen has room for the server's whole sentence.
  BASIL_JSON_DOC(doc, 1024);
  if (!deserializeJson(doc, body)) {
    std::string msg = jstr(doc["error_message"]);
    if (!msg.empty()) return msg;
  }
  return "Basil Server said HTTP " + std::to_string(status);
}

}  // namespace basil_pairing
