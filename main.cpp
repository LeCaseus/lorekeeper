#include "httplib.h"
#include "vendor/nlohmann/json.hpp"
#include <iostream>
#include <fstream>
#include <sstream>
#include <sqlite3.h>
#include <ctime>
#include <iomanip>
#include <cctype>
#include <optional>
#include <openssl/evp.h>

using json = nlohmann::json;

const std::string content_dir = "/content";
const std::string reactions_db_path = "/data/reactions.db";
const std::string guestbook_db_path = "/data/guestbook.db";
const int server_port = 3050;

std::string read_file(const std::string &path) {
  std::ifstream file(path);
  if (!file.is_open()) return "";
  std::stringstream buffer;
  buffer << file.rdbuf();
  return buffer.str();
}

std::string trim(const std::string &input) {
  size_t start = input.find_first_not_of(" \t\r\n");
  if (start == std::string::npos) return "";
  size_t end = input.find_last_not_of(" \t\r\n");
  return input.substr(start, end - start + 1);
}

std::string xml_escape(const std::string& input) {
  std::string output;
  output.reserve(input.size());
  for (char c : input) {
    switch (c) {
      case '&':
        output += "&amp;";
        break;
      case '<':
        output += "&lt;";
        break;
      case '>':
        output += "&gt;";
        break;
      case '"':
        output += "&quot;";
        break;
      case '\'':
        output += "&apos;";
        break;
      default:
        output += c;
    }
  }
    return output;
}

std::string to_rfc822(const std::string& iso_date) {
  std::tm tm = {};

  std::istringstream ss(iso_date);
  bool has_time_component = iso_date.find('T') != std::string::npos;

  if (!has_time_component) {
    ss >> std::get_time(&tm, "%Y-%m-%d");
    if (ss.fail())
      return "";

    tm.tm_hour = 0;
    tm.tm_min = 0;
    tm.tm_sec = 0;

    std::time_t t = timegm(&tm);
    std::tm* utc = std::gmtime(&t);
    if (!utc)
      return "";

    std::ostringstream out;
    out << std::put_time(utc, "%a, %d %b %Y %H:%M:%S GMT");
    return out.str();
  }
  ss >> std::get_time(&tm, "%Y-%m-%dT%H:%M");
  if (ss.fail())
    return "";

  if (ss.peek() == ':') {
    ss.ignore(1);
    int seconds;
    ss >> seconds;
    if (ss.fail() || (seconds < 0 || seconds > 60))
      return "";
    tm.tm_sec = seconds;
  }

  char sign;
  int offset_hours;
  char colon;
  int offset_minutes;
  
  ss >> sign >> offset_hours >> colon >> offset_minutes;

  if (ss.fail() || (sign != '+' && sign != '-') || colon != ':')
    return "";

  int offset_seconds = (offset_hours * 3600) + (offset_minutes * 60);

  if (sign == '-')
    offset_seconds = -offset_seconds;

  // Convert the parsed date/time as if it were UTC
  std::time_t t = timegm(&tm);

  // Adjust for the original timezone offset
  t -= offset_seconds;

  std::tm* utc = std::gmtime(&t);

  if (!utc)
    return "";

  std::ostringstream out;
  out << std::put_time(utc, "%a, %d %b %Y %H:%M:%S GMT");

  return out.str();
}

std::string hash_ip(const std::string &ip) {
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

std::string get_client_ip(const httplib::Request &req) {
  std::string ip = req.get_header_value("CF-Connecting-IP");
  if (!ip.empty()) return ip;
  ip = req.get_header_value("X-Forwarded-For");
  if (!ip.empty()) return ip;
  return req.remote_addr;
}

bool is_valid_slug(const std::string &slug) {
  for (unsigned char c : slug) {
    if (!std::isalpha(c) && !std::isdigit(c) && c != '-') return false;
  }
  return true;
}

bool is_valid_id(const std::string &id_str) {
  if (id_str.empty()) return false;
  for (unsigned char c : id_str) {
    if (!std::isdigit(c)) return false;
  }
  return true;
}

void manage_health_route(const httplib::Request &req, httplib::Response &res) {
  res.set_content("ok", "text/plain");
}

void manage_posts_index_route(const httplib::Request &req, httplib::Response &res) {
  std::string posts_index_json = read_file(content_dir + "/posts/index.json");
  if (posts_index_json.empty()) {
    res.status = 404;
    res.set_content("not found", "text/plain");
    return;
  }
  res.set_content(posts_index_json, "application/json");
}

void manage_post_by_slug_route(const httplib::Request &req, httplib::Response &res) {
  std::string slug = req.path_params.at("slug");
  if (!is_valid_slug(slug)) {
    res.status = 404;
    res.set_content("not found", "text/plain");
    return;
  }

  std::string post_markdown = read_file(content_dir + "/posts/" + slug + ".md");
  if (post_markdown.empty()) {
    res.status = 404;
    res.set_content("not found", "text/plain");
    return;
  }
  res.set_content(post_markdown, "text/markdown");
}

void manage_notes_route(const httplib::Request &req, httplib::Response &res) {
  std::string notes_json = read_file(content_dir + "/notes.json");
  if (notes_json.empty()) {
    res.status = 404;
    res.set_content("not found", "text/plain");
    return;
  }
  res.set_content(notes_json, "application/json");
}

bool reaction_exists(sqlite3 *db, const std::string &slug, const std::string &ip_hash) {
  bool exists = false;
  sqlite3_stmt *exists_stmt = nullptr;
  const char *exists_sql = "SELECT 1 FROM reaction_log WHERE slug = ? AND ip_hash = ?";
  if (sqlite3_prepare_v2(db, exists_sql, -1, &exists_stmt, nullptr) == SQLITE_OK) {
    sqlite3_bind_text(exists_stmt, 1, slug.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(exists_stmt, 2, ip_hash.c_str(), -1, SQLITE_TRANSIENT);
    exists = sqlite3_step(exists_stmt) == SQLITE_ROW;
  }
  sqlite3_finalize(exists_stmt);
  return exists;
}

int count_reactions(sqlite3 *db, const std::string &slug) {
  int reaction_count = 0;
  sqlite3_stmt *count_stmt = nullptr;
  const char *count_sql = "SELECT COUNT(*) FROM reaction_log WHERE slug = ?";
  if (sqlite3_prepare_v2(db, count_sql, -1, &count_stmt, nullptr) == SQLITE_OK) {
    sqlite3_bind_text(count_stmt, 1, slug.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(count_stmt) == SQLITE_ROW) {
      reaction_count = sqlite3_column_int(count_stmt, 0);
    }
  }
  sqlite3_finalize(count_stmt);
  return reaction_count;
}

void manage_reactions_get_route(const httplib::Request &req, httplib::Response &res) {
  std::string slug = req.path_params.at("slug");
  if (!is_valid_slug(slug)) {
    res.status = 404;
    res.set_content("not found", "text/plain");
    return;
  }

  std::string ip_hash = hash_ip(get_client_ip(req));

  sqlite3 *db = nullptr;
  if (sqlite3_open(reactions_db_path.c_str(), &db) != SQLITE_OK) {
    sqlite3_close(db);
    res.status = 500;
    res.set_content(R"({"error":"db_open_failed"})", "application/json");
    return;
  }

  bool reacted = reaction_exists(db, slug, ip_hash);
  int reaction_count = count_reactions(db, slug);
  sqlite3_close(db);

  res.set_content(
    "{\"slug\":\"" + slug + "\",\"count\":" + std::to_string(reaction_count) +
      ",\"reacted\":" + (reacted ? "true" : "false") + "}",
    "application/json");
}

void manage_reactions_post_route(const httplib::Request &req, httplib::Response &res) {
  std::string slug = req.path_params.at("slug");
  if (!is_valid_slug(slug)) {
    res.status = 404;
    res.set_content("not found", "text/plain");
    return;
  }

  std::string ip_hash = hash_ip(get_client_ip(req));

  sqlite3 *db = nullptr;
  if (sqlite3_open(reactions_db_path.c_str(), &db) != SQLITE_OK) {
    sqlite3_close(db);
    res.status = 500;
    res.set_content(R"({"error":"db_open_failed"})", "application/json");
    return;
  }

  sqlite3_exec(db, "BEGIN TRANSACTION;", nullptr, nullptr, nullptr);

  bool already_reacted = reaction_exists(db, slug, ip_hash);
  bool reacted;

  if (already_reacted) {
    sqlite3_stmt *delete_stmt = nullptr;
    const char *delete_sql = "DELETE FROM reaction_log WHERE slug = ? AND ip_hash = ?";
    if (sqlite3_prepare_v2(db, delete_sql, -1, &delete_stmt, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(delete_stmt, 1, slug.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(delete_stmt, 2, ip_hash.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_step(delete_stmt);
    }
    sqlite3_finalize(delete_stmt);
    reacted = false;
  } else {
    sqlite3_stmt *insert_stmt = nullptr;
    const char *insert_sql = "INSERT INTO reaction_log(slug, ip_hash, reacted_at) VALUES (?, ?, ?)";
    if (sqlite3_prepare_v2(db, insert_sql, -1, &insert_stmt, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(insert_stmt, 1, slug.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(insert_stmt, 2, ip_hash.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_int64(insert_stmt, 3, static_cast<sqlite3_int64>(std::time(nullptr)));
      sqlite3_step(insert_stmt);
    }
    sqlite3_finalize(insert_stmt);
    reacted = true;
  }

  sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr);

  int reaction_count = count_reactions(db, slug);
  sqlite3_close(db);

  res.set_content(
    "{\"slug\":\"" + slug + "\",\"count\":" + std::to_string(reaction_count) +
      ",\"reacted\":" + (reacted ? "true" : "false") + "}",
    "application/json");
}

void init_reactions_db() {
  sqlite3 *db = nullptr;
  if (sqlite3_open(reactions_db_path.c_str(), &db) != SQLITE_OK) {
    sqlite3_close(db);
    return;
  }

  const char *create_reaction_log_table_sql = R"(
    CREATE TABLE IF NOT EXISTS reaction_log (
      slug       TEXT NOT NULL,
      ip_hash    TEXT NOT NULL,
      reacted_at INTEGER NOT NULL,
      PRIMARY KEY (slug, ip_hash)
    );
  )";
  sqlite3_exec(db, create_reaction_log_table_sql, nullptr, nullptr, nullptr);
  sqlite3_close(db);
}

// ---- guestbook ----

void init_guestbook_db() {
  sqlite3 *db = nullptr;
  if (sqlite3_open(guestbook_db_path.c_str(), &db) != SQLITE_OK) {
    sqlite3_close(db);
    return;
  }
  const char *create_guestbook_table_sql = R"(
    CREATE TABLE IF NOT EXISTS guestbook_entries (
      id            INTEGER PRIMARY KEY AUTOINCREMENT,
      name          TEXT,
      website       TEXT,
      email         TEXT,
      message       TEXT NOT NULL,
      status        TEXT NOT NULL DEFAULT 'pending',
      reply_message TEXT,
      replied_at    TEXT,
      ip_hash       TEXT NOT NULL,
      created_at    TEXT NOT NULL DEFAULT (datetime('now'))
    );
  )";
  sqlite3_exec(db, create_guestbook_table_sql, nullptr, nullptr, nullptr);
  const char *create_index_sql =
    "CREATE INDEX IF NOT EXISTS idx_guestbook_ip_created "
    "ON guestbook_entries(ip_hash, created_at);";
  sqlite3_exec(db, create_index_sql, nullptr, nullptr, nullptr);
  sqlite3_close(db);
}

bool guestbook_rate_limited(sqlite3 *db, const std::string &ip_hash) {
  bool limited = false;
  sqlite3_stmt *stmt = nullptr;
  const char *sql =
    "SELECT COUNT(*) FROM guestbook_entries "
    "WHERE ip_hash = ? AND created_at > datetime('now', '-1 hour')";
  if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
    sqlite3_bind_text(stmt, 1, ip_hash.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt) == SQLITE_ROW) {
      limited = sqlite3_column_int(stmt, 0) >= 5;
    }
  }
  sqlite3_finalize(stmt);
  return limited;
}

sqlite3_int64 guestbook_insert(sqlite3 *db, const json &body, const std::string &ip_hash) {
  sqlite3_stmt *stmt = nullptr;
  const char *sql =
    "INSERT INTO guestbook_entries (name, website, email, message, ip_hash) "
    "VALUES (?, ?, ?, ?, ?)";
  sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr);

  auto bind_optional_field = [&](int index, const std::string &key) {
    std::string value = trim(body.value(key, ""));
    if (value.empty()) {
      sqlite3_bind_null(stmt, index);
    } else {
      sqlite3_bind_text(stmt, index, value.c_str(), -1, SQLITE_TRANSIENT);
    }
  };
  bind_optional_field(1, "name");
  bind_optional_field(2, "website");
  bind_optional_field(3, "email");

  std::string message = body.value("message", "");
  sqlite3_bind_text(stmt, 4, message.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 5, ip_hash.c_str(), -1, SQLITE_TRANSIENT);

  sqlite3_step(stmt);
  sqlite3_int64 new_id = sqlite3_last_insert_rowid(db);
  sqlite3_finalize(stmt);
  return new_id;
}

json guestbook_list_json(sqlite3 *db, const std::string &status, bool include_private) {
  json entries = json::array();
  sqlite3_stmt *stmt = nullptr;
  const char *sql =
    "SELECT id, name, website, email, message, reply_message, ip_hash, created_at "
    "FROM guestbook_entries WHERE status = ? ORDER BY created_at DESC";
  if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
    sqlite3_bind_text(stmt, 1, status.c_str(), -1, SQLITE_TRANSIENT);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
      auto column_or_null = [&](int index) -> json {
        const unsigned char *raw = sqlite3_column_text(stmt, index);
        if (!raw) return nullptr;
        return std::string(reinterpret_cast<const char *>(raw));
      };
      json entry;
      entry["id"] = sqlite3_column_int64(stmt, 0);
      entry["name"] = column_or_null(1);
      entry["website"] = column_or_null(2);
      entry["message"] = column_or_null(4);
      entry["reply_message"] = column_or_null(5);
      entry["created_at"] = column_or_null(7);
      if (include_private) {
        entry["email"] = column_or_null(3);
        entry["ip_hash"] = column_or_null(6);
      }
      entries.push_back(entry);
    }
  }
  sqlite3_finalize(stmt);
  return entries;
}

bool guestbook_approve(sqlite3 *db, sqlite3_int64 id, const std::optional<std::string> &reply_message) {
  sqlite3_stmt *stmt = nullptr;
  const char *sql = reply_message
    ? "UPDATE guestbook_entries SET status = 'approved', reply_message = ?, replied_at = datetime('now') WHERE id = ?"
    : "UPDATE guestbook_entries SET status = 'approved' WHERE id = ?";
  if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
  if (reply_message) {
    sqlite3_bind_text(stmt, 1, reply_message->c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, id);
  } else {
    sqlite3_bind_int64(stmt, 1, id);
  }
  sqlite3_step(stmt);
  int changed = sqlite3_changes(db);
  sqlite3_finalize(stmt);
  return changed > 0;
}

bool guestbook_reject(sqlite3 *db, sqlite3_int64 id) {
  sqlite3_stmt *stmt = nullptr;
  const char *sql = "DELETE FROM guestbook_entries WHERE id = ?";
  if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(stmt, 1, id);
  sqlite3_step(stmt);
  int changed = sqlite3_changes(db);
  sqlite3_finalize(stmt);
  return changed > 0;
}

bool guestbook_reply(sqlite3 *db, sqlite3_int64 id, const std::string &reply_message) {
  sqlite3_stmt *stmt = nullptr;
  const char *sql =
    "UPDATE guestbook_entries SET reply_message = ?, replied_at = datetime('now') "
    "WHERE id = ? AND status = 'approved'";
  if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_text(stmt, 1, reply_message.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt, 2, id);
  sqlite3_step(stmt);
  int changed = sqlite3_changes(db);
  sqlite3_finalize(stmt);
  return changed > 0;
}

void manage_guestbook_post_route(const httplib::Request &req, httplib::Response &res) {
  json body = json::parse(req.body, nullptr, false);
  if (body.is_discarded() || !body.is_object()) {
    res.status = 400;
    res.set_content(R"({"message":"invalid request body"})", "application/json");
    return;
  }

  std::string message = trim(body.value("message", ""));
  if (message.empty()) {
    res.status = 400;
    res.set_content(R"({"message":"message can't be empty."})", "application/json");
    return;
  }
  if (message.size() > 1000) {
    res.status = 400;
    res.set_content(R"({"message":"message is too long."})", "application/json");
    return;
  }
  body["message"] = message;

  std::string ip_hash = hash_ip(get_client_ip(req));

  sqlite3 *db = nullptr;
  if (sqlite3_open(guestbook_db_path.c_str(), &db) != SQLITE_OK) {
    sqlite3_close(db);
    res.status = 500;
    res.set_content(R"({"error":"db_open_failed"})", "application/json");
    return;
  }

  if (guestbook_rate_limited(db, ip_hash)) {
    sqlite3_close(db);
    res.status = 429;
    return;
  }

  sqlite3_int64 new_id = guestbook_insert(db, body, ip_hash);
  sqlite3_close(db);

  res.status = 201;
  res.set_content(json{{"id", new_id}}.dump(), "application/json");
}

void manage_guestbook_get_route(const httplib::Request &req, httplib::Response &res) {
  sqlite3 *db = nullptr;
  if (sqlite3_open(guestbook_db_path.c_str(), &db) != SQLITE_OK) {
    sqlite3_close(db);
    res.status = 500;
    res.set_content(R"({"error":"db_open_failed"})", "application/json");
    return;
  }
  json entries = guestbook_list_json(db, "approved", false);
  sqlite3_close(db);
  res.set_content(entries.dump(), "application/json");
}

// caddy basicauth gates this route upstream — lorekeeper doesn't re-check auth here
void manage_guestbook_pending_route(const httplib::Request &req, httplib::Response &res) {
  sqlite3 *db = nullptr;
  if (sqlite3_open(guestbook_db_path.c_str(), &db) != SQLITE_OK) {
    sqlite3_close(db);
    res.status = 500;
    res.set_content(R"({"error":"db_open_failed"})", "application/json");
    return;
  }
  json entries = guestbook_list_json(db, "pending", true);
  sqlite3_close(db);
  res.set_content(entries.dump(), "application/json");
}

void manage_guestbook_approve_route(const httplib::Request &req, httplib::Response &res) {
  std::string id_str = req.path_params.at("id");
  if (!is_valid_id(id_str)) {
    res.status = 404;
    return;
  }
  sqlite3_int64 id = std::stoll(id_str);

  json body = json::parse(req.body, nullptr, false);
  std::optional<std::string> reply_message;
  if (!body.is_discarded() && body.is_object()) {
    std::string trimmed = trim(body.value("reply_message", ""));
    if (!trimmed.empty()) reply_message = trimmed;
  }

  sqlite3 *db = nullptr;
  if (sqlite3_open(guestbook_db_path.c_str(), &db) != SQLITE_OK) {
    sqlite3_close(db);
    res.status = 500;
    res.set_content(R"({"error":"db_open_failed"})", "application/json");
    return;
  }
  bool ok = guestbook_approve(db, id, reply_message);
  sqlite3_close(db);
  res.status = ok ? 200 : 404;
}

void manage_guestbook_reject_route(const httplib::Request &req, httplib::Response &res) {
  std::string id_str = req.path_params.at("id");
  if (!is_valid_id(id_str)) {
    res.status = 404;
    return;
  }
  sqlite3_int64 id = std::stoll(id_str);

  sqlite3 *db = nullptr;
  if (sqlite3_open(guestbook_db_path.c_str(), &db) != SQLITE_OK) {
    sqlite3_close(db);
    res.status = 500;
    res.set_content(R"({"error":"db_open_failed"})", "application/json");
    return;
  }
  bool ok = guestbook_reject(db, id);
  sqlite3_close(db);
  res.status = ok ? 200 : 404;
}

void manage_guestbook_reply_route(const httplib::Request &req, httplib::Response &res) {
  std::string id_str = req.path_params.at("id");
  if (!is_valid_id(id_str)) {
    res.status = 404;
    return;
  }
  sqlite3_int64 id = std::stoll(id_str);

  json body = json::parse(req.body, nullptr, false);
  std::string reply_message = (!body.is_discarded() && body.is_object())
    ? trim(body.value("reply_message", ""))
    : "";

  if (reply_message.empty()) {
    res.status = 400;
    res.set_content(R"({"message":"reply_message can't be empty."})", "application/json");
    return;
  }

  sqlite3 *db = nullptr;
  if (sqlite3_open(guestbook_db_path.c_str(), &db) != SQLITE_OK) {
    sqlite3_close(db);
    res.status = 500;
    res.set_content(R"({"error":"db_open_failed"})", "application/json");
    return;
  }
  bool ok = guestbook_reply(db, id, reply_message);
  sqlite3_close(db);
  res.status = ok ? 200 : 404;
}

// ---- end guestbook ----

void sitemap_route(const httplib::Request &req, httplib::Response &res) {
    const std::string base_url = "https://cheztervargas.com";

    std::string index_json_content = read_file(content_dir + "/posts/index.json");
    if (index_json_content.empty()) {
        res.status = 500;
        res.set_content("sitemap generation failed", "text/plain");
        return;
    }

    std::ostringstream xml;
    xml << R"(<?xml version="1.0" encoding="UTF-8"?>)" << "\n";
    xml << R"(<urlset xmlns="http://www.sitemaps.org/schemas/sitemap/0.9">)" << "\n";
    xml << "  <url>\n    <loc>" << base_url << "/</loc>\n  </url>\n";
    xml << "  <url>\n    <loc>" << base_url << "/blog.html</loc>\n  </url>\n";

    size_t search_pos = 0;
    while (true) {
      size_t object_start = index_json_content.find('{', search_pos);
      if (object_start == std::string::npos) break;
      size_t object_end = index_json_content.find('}', object_start);
      if (object_end == std::string::npos) break;

      std::string post_chunk = index_json_content.substr(object_start, object_end - object_start);

      std::string slug_key = "\"slug\": \"";
      std::string date_key = "\"date\": \"";

      size_t slug_key_pos = post_chunk.find(slug_key);
      size_t date_key_pos = post_chunk.find(date_key);

      if (slug_key_pos != std::string::npos && date_key_pos != std::string::npos) {
        size_t slug_value_start = slug_key_pos + slug_key.size();
        size_t slug_value_end = post_chunk.find('"', slug_value_start);

        size_t date_value_start = date_key_pos + date_key.size();
        size_t date_value_end = post_chunk.find('"', date_value_start);

        if (slug_value_end != std::string::npos && date_value_end != std::string::npos) {
          std::string slug = post_chunk.substr(slug_value_start, slug_value_end - slug_value_start);
          std::string date = post_chunk.substr(date_value_start, date_value_end - date_value_start);

          xml << "  <url>\n";
          xml << "    <loc>" << base_url << "/blog/" << slug << "</loc>\n";
          xml << "    <lastmod>" << date << "</lastmod>\n";
          xml << "  </url>\n";
        }
      }
      search_pos = object_end + 1;
    }

    xml << "</urlset>";
    res.set_content(xml.str(), "application/xml; charset=utf-8");
}

void rss_route(const httplib::Request &req, httplib::Response &res) {
  const std::string base_url = "https://cheztervargas.com";

  std::string index_json_content = read_file(content_dir + "/posts/index.json");
  if (index_json_content.empty()) {
    res.status = 500;
    res.set_content("feed generation failed", "text/plain");
    return;
  }

  std::ostringstream xml;

  xml << R"(<?xml version="1.0" encoding="UTF-8"?>)" << "\n";
  xml << R"(<rss version="2.0">)" << "\n";
  xml << "<channel>\n";
  xml << "<title>Chezter's Readings</title>\n";
  xml << "<link>" << base_url << "/blog.html</link>\n";
  xml << "<description>Creative non-fiction and Personal essays</description>\n";
  xml << "<language>en-us</language>\n";

  size_t search_pos = 0;

  while (true) {
    size_t object_start = index_json_content.find('{', search_pos);
    if (object_start == std::string::npos) break;

    size_t object_end = index_json_content.find('}', object_start);
    if (object_end == std::string::npos) break;

    std::string post_chunk =
      index_json_content.substr(object_start, object_end - object_start);

    auto extract = [&](const std::string &key) -> std::string {
      std::string pattern = "\"" + key + "\": \"";
      auto p = post_chunk.find(pattern);
      if (p == std::string::npos)
        return "";
      p += pattern.size();

      std::string value;
        while (p < post_chunk.size() && post_chunk[p] != '"') {
          if (post_chunk[p] == '\\' && p + 1 < post_chunk.size()) {
            char next = post_chunk[p + 1];
            if (next == '"' || next == '\\') {
              value += next;
              p += 2;
              continue;
            }
          }
          value += post_chunk[p];
          p++;
        }
        return value;
    };

        std::string slug = extract("slug");
        std::string title = extract("title");
        std::string date = extract("date");
        std::string summary = extract("summary");
        
        if (!slug.empty()) {
          std::string url = base_url + "/blog/" + slug;

          xml << "<item>\n";
          xml << "<title>" << xml_escape(title) << "</title>\n";
          xml << "<link>" << url << "</link>\n";
          xml << "<guid>" << url << "</guid>\n";
          xml << "<pubDate>" << to_rfc822(date) << "</pubDate>\n";
          if (!summary.empty()) {
            xml << "<description><![CDATA[" << summary << "]]></description>\n";
          }
          xml << "</item>\n";
        }
        search_pos = object_end + 1;
  }

  xml << "</channel>\n";
  xml << "</rss>";

  res.set_content(xml.str(), "application/xml; charset=utf-8");
}

int main() {
  init_reactions_db();
  init_guestbook_db();
  httplib::Server svr;
  svr.set_default_headers({
    {"Access-Control-Allow-Origin", "*"},
    {"Access-Control-Allow-Methods", "GET, POST"},
    {"Access-Control-Allow-Headers", "Content-Type"}
  });

  svr.Get("/health", manage_health_route);
  svr.Get("/api/posts", manage_posts_index_route);
  svr.Get("/api/posts/:slug", manage_post_by_slug_route);
  svr.Get("/api/notes", manage_notes_route);
  svr.Get("/api/reactions/:slug", manage_reactions_get_route);
  svr.Post("/api/reactions/:slug", manage_reactions_post_route);
  svr.Post("/api/guestbook", manage_guestbook_post_route);
  svr.Get("/api/guestbook", manage_guestbook_get_route);
  svr.Get("/api/guestbook/pending", manage_guestbook_pending_route);
  svr.Post("/api/guestbook/:id/approve", manage_guestbook_approve_route);
  svr.Post("/api/guestbook/:id/reject", manage_guestbook_reject_route);
  svr.Post("/api/guestbook/:id/reply", manage_guestbook_reply_route);
  svr.Get("/sitemap.xml", sitemap_route);
  svr.Get("/feed.xml", rss_route);

  svr.listen("0.0.0.0", server_port);
}
