#include "lorekeeper.h"

#include "vendor/nlohmann/json.hpp"

#include <optional>

using json = nlohmann::json;

namespace guestbook {
namespace {

bool is_rate_limited(sqlite3 *db, const std::string &ip_hash) {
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

sqlite3_int64 insert_entry(sqlite3 *db, const json &body, const std::string &ip_hash) {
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

json list_entries_json(sqlite3 *db, const std::string &status, bool include_private) {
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

bool approve_entry(sqlite3 *db, sqlite3_int64 id, const std::optional<std::string> &reply_message) {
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

bool reject_entry(sqlite3 *db, sqlite3_int64 id) {
  sqlite3_stmt *stmt = nullptr;
  const char *sql = "DELETE FROM guestbook_entries WHERE id = ?";
  if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(stmt, 1, id);
  sqlite3_step(stmt);
  int changed = sqlite3_changes(db);
  sqlite3_finalize(stmt);
  return changed > 0;
}

bool reply_to_entry(sqlite3 *db, sqlite3_int64 id, const std::string &reply_message) {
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

bool open_guestbook_db_or_fail(sqlite_connection &db, httplib::Response &res) {
  if (db.ok()) return true;
  res.status = 500;
  res.set_content(R"({"error":"db_open_failed"})", "application/json");
  return false;
}

void post_entry(const httplib::Request &req, httplib::Response &res) {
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

  sqlite_connection db(guestbook_db_path);
  if (!open_guestbook_db_or_fail(db, res)) return;

  if (is_rate_limited(db.handle(), ip_hash)) {
    res.status = 429;
    return;
  }

  sqlite3_int64 new_id = insert_entry(db.handle(), body, ip_hash);

  res.status = 201;
  res.set_content(json{{"id", new_id}}.dump(), "application/json");
}

void get_entries(const httplib::Request &req, httplib::Response &res) {
  sqlite_connection db(guestbook_db_path);
  if (!open_guestbook_db_or_fail(db, res)) return;
  res.set_content(list_entries_json(db.handle(), "approved", false).dump(), "application/json");
}

// caddy basicauth gates this route upstream — lorekeeper doesn't re-check auth here
void get_pending_entries(const httplib::Request &req, httplib::Response &res) {
  sqlite_connection db(guestbook_db_path);
  if (!open_guestbook_db_or_fail(db, res)) return;
  res.set_content(list_entries_json(db.handle(), "pending", true).dump(), "application/json");
}

void approve_route(const httplib::Request &req, httplib::Response &res) {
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

  sqlite_connection db(guestbook_db_path);
  if (!open_guestbook_db_or_fail(db, res)) return;
  res.status = approve_entry(db.handle(), id, reply_message) ? 200 : 404;
}

void reject_route(const httplib::Request &req, httplib::Response &res) {
  std::string id_str = req.path_params.at("id");
  if (!is_valid_id(id_str)) {
    res.status = 404;
    return;
  }
  sqlite3_int64 id = std::stoll(id_str);

  sqlite_connection db(guestbook_db_path);
  if (!open_guestbook_db_or_fail(db, res)) return;
  res.status = reject_entry(db.handle(), id) ? 200 : 404;
}

void reply_route(const httplib::Request &req, httplib::Response &res) {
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

  sqlite_connection db(guestbook_db_path);
  if (!open_guestbook_db_or_fail(db, res)) return;
  res.status = reply_to_entry(db.handle(), id, reply_message) ? 200 : 404;
}

}  // namespace

void init_db() {
  sqlite_connection db(guestbook_db_path);
  if (!db.ok()) return;

  const char *create_table_sql = R"(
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
  sqlite3_exec(db.handle(), create_table_sql, nullptr, nullptr, nullptr);

  const char *create_index_sql =
    "CREATE INDEX IF NOT EXISTS idx_guestbook_ip_created "
    "ON guestbook_entries(ip_hash, created_at);";
  sqlite3_exec(db.handle(), create_index_sql, nullptr, nullptr, nullptr);
}

void register_routes(httplib::Server &svr) {
  svr.Post("/api/guestbook", post_entry);
  svr.Get("/api/guestbook", get_entries);
  svr.Get("/api/guestbook/pending", get_pending_entries);
  svr.Post("/api/guestbook/:id/approve", approve_route);
  svr.Post("/api/guestbook/:id/reject", reject_route);
  svr.Post("/api/guestbook/:id/reply", reply_route);
}

}  // namespace guestbook
