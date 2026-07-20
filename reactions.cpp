#include "lorekeeper.h"

#include <ctime>

namespace reactions {
namespace {

bool has_reacted(sqlite3 *db, const std::string &slug, const std::string &ip_hash) {
  bool reacted = false;
  sqlite3_stmt *stmt = nullptr;
  const char *sql = "SELECT 1 FROM reaction_log WHERE slug = ? AND ip_hash = ?";
  if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
    sqlite3_bind_text(stmt, 1, slug.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, ip_hash.c_str(), -1, SQLITE_TRANSIENT);
    reacted = sqlite3_step(stmt) == SQLITE_ROW;
  }
  sqlite3_finalize(stmt);
  return reacted;
}

int count_reactions(sqlite3 *db, const std::string &slug) {
  int count = 0;
  sqlite3_stmt *stmt = nullptr;
  const char *sql = "SELECT COUNT(*) FROM reaction_log WHERE slug = ?";
  if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
    sqlite3_bind_text(stmt, 1, slug.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt) == SQLITE_ROW) {
      count = sqlite3_column_int(stmt, 0);
    }
  }
  sqlite3_finalize(stmt);
  return count;
}

void add_reaction(sqlite3 *db, const std::string &slug, const std::string &ip_hash) {
  sqlite3_stmt *stmt = nullptr;
  const char *sql = "INSERT INTO reaction_log(slug, ip_hash, reacted_at) VALUES (?, ?, ?)";
  if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
    sqlite3_bind_text(stmt, 1, slug.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, ip_hash.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, static_cast<sqlite3_int64>(std::time(nullptr)));
    sqlite3_step(stmt);
  }
  sqlite3_finalize(stmt);
}

void remove_reaction(sqlite3 *db, const std::string &slug, const std::string &ip_hash) {
  sqlite3_stmt *stmt = nullptr;
  const char *sql = "DELETE FROM reaction_log WHERE slug = ? AND ip_hash = ?";
  if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
    sqlite3_bind_text(stmt, 1, slug.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, ip_hash.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
  }
  sqlite3_finalize(stmt);
}

void send_reaction_state(httplib::Response &res, const std::string &slug, int count, bool reacted) {
  res.set_content(
    "{\"slug\":\"" + slug + "\",\"count\":" + std::to_string(count) +
      ",\"reacted\":" + (reacted ? "true" : "false") + "}",
    "application/json");
}

bool open_reactions_db_or_fail(sqlite_connection &db, httplib::Response &res) {
  if (db.ok()) return true;
  res.status = 500;
  res.set_content(R"({"error":"db_open_failed"})", "application/json");
  return false;
}

void get_reaction_state(const httplib::Request &req, httplib::Response &res) {
  std::string slug = req.path_params.at("slug");
  if (!is_valid_slug(slug)) {
    res.status = 404;
    res.set_content("not found", "text/plain");
    return;
  }

  std::string ip_hash = hash_ip(get_client_ip(req));

  sqlite_connection db(reactions_db_path);
  if (!open_reactions_db_or_fail(db, res)) return;

  bool reacted = has_reacted(db.handle(), slug, ip_hash);
  int count = count_reactions(db.handle(), slug);
  send_reaction_state(res, slug, count, reacted);
}

void toggle_reaction(const httplib::Request &req, httplib::Response &res) {
  std::string slug = req.path_params.at("slug");
  if (!is_valid_slug(slug)) {
    res.status = 404;
    res.set_content("not found", "text/plain");
    return;
  }

  std::string ip_hash = hash_ip(get_client_ip(req));

  sqlite_connection db(reactions_db_path);
  if (!open_reactions_db_or_fail(db, res)) return;

  sqlite3_exec(db.handle(), "BEGIN TRANSACTION;", nullptr, nullptr, nullptr);

  bool reacted = !has_reacted(db.handle(), slug, ip_hash);
  if (reacted) {
    add_reaction(db.handle(), slug, ip_hash);
  } else {
    remove_reaction(db.handle(), slug, ip_hash);
  }

  sqlite3_exec(db.handle(), "COMMIT;", nullptr, nullptr, nullptr);

  int count = count_reactions(db.handle(), slug);
  send_reaction_state(res, slug, count, reacted);
}

}  // namespace

void init_db() {
  sqlite_connection db(reactions_db_path);
  if (!db.ok()) return;

  const char *create_table_sql = R"(
    CREATE TABLE IF NOT EXISTS reaction_log (
      slug       TEXT NOT NULL,
      ip_hash    TEXT NOT NULL,
      reacted_at INTEGER NOT NULL,
      PRIMARY KEY (slug, ip_hash)
    );
  )";
  sqlite3_exec(db.handle(), create_table_sql, nullptr, nullptr, nullptr);
}

void register_routes(httplib::Server &svr) {
  svr.Get("/api/reactions/:slug", get_reaction_state);
  svr.Post("/api/reactions/:slug", toggle_reaction);
}

}  // namespace reactions
