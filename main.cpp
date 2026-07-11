#include "httplib.h"
#include <iostream>
#include <fstream>
#include <sstream>
#include <sqlite3.h>
#include <ctime>
#include <iomanip>
#include <cctype>
#include <openssl/evp.h>

const std::string content_dir = "/content";
const std::string reactions_db_path = "/data/reactions.db";
const int server_port = 3050;

std::string read_file(const std::string &path) {
  std::ifstream file(path);
  if (!file.is_open()) return "";
  std::stringstream buffer;
  buffer << file.rdbuf();
  return buffer.str();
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

int main() {
  init_reactions_db();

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
  svr.Get("/sitemap.xml", sitemap_route);

  svr.listen("0.0.0.0", server_port);
}
