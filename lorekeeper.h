#pragma once

#include "httplib.h"

#include <cctype>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <openssl/evp.h>
#include <sqlite3.h>
#include <sstream>
#include <string>

// ==================== config ====================
// Env-overridable so a local run never has to touch the container's
// live /content or /data paths.

inline std::string env_or_default(const char *env_name, const std::string &fallback) {
  const char *value = std::getenv(env_name);
  return value ? std::string(value) : fallback;
}

inline const std::string content_dir = env_or_default("LOREKEEPER_CONTENT_DIR", "/content");
inline const std::string reactions_db_path = env_or_default("LOREKEEPER_REACTIONS_DB", "/data/reactions.db");
inline const std::string guestbook_db_path = env_or_default("LOREKEEPER_GUESTBOOK_DB", "/data/guestbook.db");
inline const std::string site_base_url = env_or_default("LOREKEEPER_SITE_BASE_URL", "https://cheztervargas.com");
inline const int server_port = std::stoi(env_or_default("LOREKEEPER_PORT", "3050"));

// ==================== shared http/io utilities ====================
// Small enough to live here as `inline` rather than needing their own .cpp —
// `inline` is what makes it legal for this header to be included by every
// route module's .cpp without the linker seeing duplicate definitions.

inline std::string read_file(const std::string &path) {
  std::ifstream file(path);
  if (!file.is_open()) return "";
  std::stringstream buffer;
  buffer << file.rdbuf();
  return buffer.str();
}

inline std::string trim(const std::string &input) {
  size_t start = input.find_first_not_of(" \t\r\n");
  if (start == std::string::npos) return "";
  size_t end = input.find_last_not_of(" \t\r\n");
  return input.substr(start, end - start + 1);
}

inline std::string hash_ip(const std::string &ip) {
  unsigned char digest_bytes[EVP_MAX_MD_SIZE];
  unsigned int digest_length = 0;

  EVP_MD_CTX *digest_ctx = EVP_MD_CTX_new();
  EVP_DigestInit_ex(digest_ctx, EVP_sha256(), nullptr);
  EVP_DigestUpdate(digest_ctx, ip.c_str(), ip.size());
  EVP_DigestFinal_ex(digest_ctx, digest_bytes, &digest_length);
  EVP_MD_CTX_free(digest_ctx);

  std::stringstream hex_digest;
  for (unsigned int i = 0; i < digest_length; i++) {
    hex_digest << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(digest_bytes[i]);
  }
  return hex_digest.str();
}

inline std::string get_client_ip(const httplib::Request &req) {
  std::string ip = req.get_header_value("CF-Connecting-IP");
  if (!ip.empty()) return ip;
  ip = req.get_header_value("X-Forwarded-For");
  if (!ip.empty()) return ip;
  return req.remote_addr;
}

inline bool is_valid_slug(const std::string &slug) {
  for (unsigned char c : slug) {
    if (!std::isalpha(c) && !std::isdigit(c) && c != '-') return false;
  }
  return true;
}

inline bool is_valid_id(const std::string &id_str) {
  if (id_str.empty()) return false;
  for (unsigned char c : id_str) {
    if (!std::isdigit(c)) return false;
  }
  return true;
}

// ==================== sqlite RAII guard ====================
// Opens on construction, closes on destruction — every route used to
// hand-roll "open, check, close-on-every-early-return" before this existed.

class sqlite_connection {
public:
  explicit sqlite_connection(const std::string &db_path) {
    opened_ok_ = sqlite3_open(db_path.c_str(), &handle_) == SQLITE_OK;
  }

  ~sqlite_connection() {
    if (handle_) sqlite3_close(handle_);
  }

  sqlite_connection(const sqlite_connection &) = delete;
  sqlite_connection &operator=(const sqlite_connection &) = delete;

  bool ok() const { return opened_ok_; }
  sqlite3 *handle() const { return handle_; }

private:
  sqlite3 *handle_ = nullptr;
  bool opened_ok_ = false;
};

// ==================== route modules ====================
// Each .cpp still owns its own implementation and internal (anonymous-
// namespace) helpers — only the entry points main.cpp actually calls
// live here.

namespace blog {
void register_routes(httplib::Server &svr);
}

namespace reactions {
void init_db();
void register_routes(httplib::Server &svr);
}

namespace guestbook {
void init_db();
void register_routes(httplib::Server &svr);
}

namespace feed {
void register_routes(httplib::Server &svr);
}

namespace sitemap {
void register_routes(httplib::Server &svr);
}
