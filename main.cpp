#include "httplib.h"
#include <iostream>
#include <fstream>
#include <sstream>
#include <sqlite3.h>
#include <ctime>
#include <iomanip>
#include <openssl/evp.h>

const std::string CONTENT_DIR = "/content";
const std::string REACTIONS_DB = "/data/reactions.db";

std::string read_file(const std::string &path) {
  std::ifstream file(path);
  if (!file.is_open()) return "";
  std::stringstream buf;
  buf << file.rdbuf();
  return buf.str();
}

std::string hash_ip(const std::string &ip) {
  unsigned char hash[EVP_MAX_MD_SIZE];
  unsigned int hash_len = 0;

  EVP_MD_CTX *ctx = EVP_MD_CTX_new();
  EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr);
  EVP_DigestUpdate(ctx, ip.c_str(), ip.size());
  EVP_DigestFinal_ex(ctx, hash, &hash_len);
  EVP_MD_CTX_free(ctx);

  std::stringstream hex_stream;
  for (unsigned int i = 0; i < hash_len; i++) {
    hex_stream << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(hash[i]);
  }
  return hex_stream.str();
}

std::string get_client_ip(const httplib::Request &req) {
  std::string ip = req.get_header_value("CF-Connecting-IP");
  if (!ip.empty()) return ip;
  ip = req.get_header_value("X-Forwarded-For");
  if (!ip.empty()) return ip;
  return req.remote_addr;
}

int main() {
  std::cout.setf(std::ios::unitbuf);
  std::cout << "Content dir: " << CONTENT_DIR << "\n";

  httplib::Server svr;
  svr.set_default_headers({
    {"Access-Control-Allow-Origin", "*"},
    {"Access-Control-Allow-Methods", "GET, POST"},
    {"Access-Control-Allow-Headers", "Content-Type"}
  });

  svr.Get("/health", [](const httplib::Request &, httplib::Response &res) {
    res.set_content("ok", "text/plain");
  });

  svr.Get("/api/posts", [](const httplib::Request &, httplib::Response &res) {
    std::string content = read_file(CONTENT_DIR + "/posts/index.json");
    if (content.empty()) {
      res.status = 404;
      res.set_content("not found", "text/plain");
      return;
    }
    res.set_content(content, "application/json");
  });

  svr.Get("/api/posts/:slug", [](const httplib::Request &req, httplib::Response &res) {
    std::string slug = req.path_params.at("slug");
    for (unsigned char c : slug) {
      if (!std::isalpha(c) && !std::isdigit(c) && c != '-') {
        res.status = 404;
        res.set_content("not found", "text/plain");
        return;
      }
    }
    std::string content = read_file(CONTENT_DIR + "/posts/" + slug + ".md");
    if (content.empty()) {
      res.status = 404;
      res.set_content("not found", "text/plain");
      return;
    }
    res.set_content(content, "text/markdown");
  });

  svr.Get("/api/notes", [](const httplib::Request &, httplib::Response &res) {
    std::string content = read_file(CONTENT_DIR + "/notes.json");
    if (content.empty()) {
      res.status = 404;
      res.set_content("not found", "text/plain");
      return;
    }
    res.set_content(content, "application/json");
  });

  {
    sqlite3 *db = nullptr;
    int open_status = sqlite3_open(REACTIONS_DB.c_str(), &db);
    if (open_status != SQLITE_OK) {
      std::cerr << "Failed to open reactions db: " << sqlite3_errmsg(db) << "\n";
    } else {
      const char *create_sql_tables = R"(
        CREATE TABLE IF NOT EXISTS reaction_log (
          slug       TEXT NOT NULL,
          ip_hash    TEXT NOT NULL,
          reacted_at INTEGER NOT NULL,
          PRIMARY KEY (slug, ip_hash)
        );
      )";
      char *error_msg = nullptr;
      int exec_status = sqlite3_exec(db, create_sql_tables, nullptr, nullptr, &error_msg);
      if (exec_status != SQLITE_OK) {
        std::cerr << "Failed to create tables: " << error_msg << "\n";
        sqlite3_free(error_msg);
      }
    }
    sqlite3_close(db);
  }

  svr.Get("/api/reactions/:slug", [](const httplib::Request &req, httplib::Response &res) {
  std::string slug = req.path_params.at("slug");
  for (unsigned char c : slug) {
    if (!std::isalpha(c) && !std::isdigit(c) && c != '-') {
      res.status = 404;
      res.set_content("not found", "text/plain");
      return;
    }
  }
  std::string ip_hash = hash_ip(get_client_ip(req));

  sqlite3 *db = nullptr;
  if (sqlite3_open(REACTIONS_DB.c_str(), &db) != SQLITE_OK) {
    std::cerr << "Failed to open reactions db: " << sqlite3_errmsg(db) << "\n";
    sqlite3_close(db);
    res.status = 500;
    res.set_content(R"({"error":"db_open_failed"})", "application/json");
    return;
  }

  bool reacted = false;
  sqlite3_stmt *exists_stmt = nullptr;
  const char *exists_sql = "SELECT 1 FROM reaction_log WHERE slug = ? AND ip_hash = ?";
  if (sqlite3_prepare_v2(db, exists_sql, -1, &exists_stmt, nullptr) == SQLITE_OK) {
    sqlite3_bind_text(exists_stmt, 1, slug.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(exists_stmt, 2, ip_hash.c_str(), -1, SQLITE_TRANSIENT);
    reacted = sqlite3_step(exists_stmt) == SQLITE_ROW;
  } else {
    std::cerr << "Failed to prepare exists check: " << sqlite3_errmsg(db) << "\n";
  }
  sqlite3_finalize(exists_stmt);

  int count = 0;
  sqlite3_stmt *count_stmt = nullptr;
  const char *count_sql = "SELECT COUNT(*) FROM reaction_log WHERE slug = ?";
  if (sqlite3_prepare_v2(db, count_sql, -1, &count_stmt, nullptr) == SQLITE_OK) {
    sqlite3_bind_text(count_stmt, 1, slug.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(count_stmt) == SQLITE_ROW) {
      count = sqlite3_column_int(count_stmt, 0);
    }
  } else {
    std::cerr << "Failed to prepare count: " << sqlite3_errmsg(db) << "\n";
  }
  sqlite3_finalize(count_stmt);
  sqlite3_close(db);

  res.set_content(
    "{\"slug\":\"" + slug + "\",\"count\":" + std::to_string(count) +
      ",\"reacted\":" + (reacted ? "true" : "false") + "}",
    "application/json");
});

  svr.Post("/api/reactions/:slug", [](const httplib::Request &req, httplib::Response &res) {
  std::string slug = req.path_params.at("slug");
  for (unsigned char c : slug) {
    if (!std::isalpha(c) && !std::isdigit(c) && c != '-') {
      res.status = 404;
      res.set_content("not found", "text/plain");
      return;
    }
  }
  std::string ip_hash = hash_ip(get_client_ip(req));

  sqlite3 *db = nullptr;
  if (sqlite3_open(REACTIONS_DB.c_str(), &db) != SQLITE_OK) {
    std::cerr << "Failed to open reactions db: " << sqlite3_errmsg(db) << "\n";
    sqlite3_close(db);
    res.status = 500;
    res.set_content(R"({"error":"db_open_failed"})", "application/json");
    return;
  }

  sqlite3_exec(db, "BEGIN TRANSACTION;", nullptr, nullptr, nullptr);

  bool already_reacted = false;
  sqlite3_stmt *exists_stmt = nullptr;
  const char *exists_sql = "SELECT 1 FROM reaction_log WHERE slug = ? AND ip_hash = ?";
  if (sqlite3_prepare_v2(db, exists_sql, -1, &exists_stmt, nullptr) == SQLITE_OK) {
    sqlite3_bind_text(exists_stmt, 1, slug.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(exists_stmt, 2, ip_hash.c_str(), -1, SQLITE_TRANSIENT);
    already_reacted = sqlite3_step(exists_stmt) == SQLITE_ROW;
  } else {
    std::cerr << "Failed to prepare exists check: " << sqlite3_errmsg(db) << "\n";
  }
  sqlite3_finalize(exists_stmt);

  bool reacted;

  if (already_reacted) {
    sqlite3_stmt *delete_stmt = nullptr;
    const char *delete_sql = "DELETE FROM reaction_log WHERE slug = ? AND ip_hash = ?";
    if (sqlite3_prepare_v2(db, delete_sql, -1, &delete_stmt, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(delete_stmt, 1, slug.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(delete_stmt, 2, ip_hash.c_str(), -1, SQLITE_TRANSIENT);
      if (sqlite3_step(delete_stmt) != SQLITE_DONE) {
        std::cerr << "Failed to delete reaction log: " << sqlite3_errmsg(db) << "\n";
      }
    } else {
      std::cerr << "Failed to prepare delete: " << sqlite3_errmsg(db) << "\n";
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
      if (sqlite3_step(insert_stmt) != SQLITE_DONE) {
        std::cerr << "Failed to insert reaction log: " << sqlite3_errmsg(db) << "\n";
      }
    } else {
      std::cerr << "Failed to prepare insert: " << sqlite3_errmsg(db) << "\n";
    }
    sqlite3_finalize(insert_stmt);
    reacted = true;
  }

  sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr);

  int count = 0;
  sqlite3_stmt *count_stmt = nullptr;
  const char *count_sql = "SELECT COUNT(*) FROM reaction_log WHERE slug = ?";
  if (sqlite3_prepare_v2(db, count_sql, -1, &count_stmt, nullptr) == SQLITE_OK) {
    sqlite3_bind_text(count_stmt, 1, slug.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(count_stmt) == SQLITE_ROW) {
      count = sqlite3_column_int(count_stmt, 0);
    }
  }
  sqlite3_finalize(count_stmt);
  sqlite3_close(db);

  res.set_content(
    "{\"slug\":\"" + slug + "\",\"count\":" + std::to_string(count) +
      ",\"reacted\":" + (reacted ? "true" : "false") + "}",
    "application/json");
});

  std::cout << "Server running on port 3050\n";
  svr.listen("0.0.0.0", 3050);
}
