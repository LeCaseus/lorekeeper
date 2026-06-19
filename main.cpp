#include "httplib.h"
#include <iostream>
#include <fstream>
#include <sstream>
#include <sqlite3.h>

const std::string CONTENT_DIR = "/content";

std::string read_file(const std::string &path) {
  std::ifstream file(path);
  if (!file.is_open()) return "";
  std::stringstream buf;
  buf << file.rdbuf();
  return buf.str();
}

int main() {
  std::cout << "Content dir: " << CONTENT_DIR << "\n";

  httplib::Server svr;

  svr.set_default_headers({
    {"Access-Control-Allow-Origin", "*"},
    {"Access-Control-Allow-Methods", "GET"},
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

  sqlite3 *db;
  int open_status = sqlite3_open((CONTENT_DIR + "/reactions.db").c_str(), &db);
  if (open_status != SQLITE_OK) {
    std::cerr << "Failed to open reactions db: " << sqlite3_errmsg(db) << "\n";
  } else {
    const char *create_sql_tables = R"(
      CREATE TABLE IF NOT EXISTS reaction_counts (
        slug  TEXT PRIMARY KEY,
        count INTEGER NOT NULL DEFAULT 0
      );

      CREATE TABLE IF NOT EXISTS reaction_log (
        slug       TEXT NOT NULL,
        ip_hash    TEXT NOT NULL,
        reacted_at INTEGER NOT NULL DEFAULT (unixepoch()),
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

  std::cout << "Server running on port 3050\n";
  svr.listen("0.0.0.0", 3050);
}
