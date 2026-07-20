#include "httplib.h"
#include "lorekeeper.h"

void get_health(const httplib::Request &req, httplib::Response &res) {
  res.set_content("ok", "text/plain");
}

void get_notes(const httplib::Request &req, httplib::Response &res) {
  std::string notes_json = read_file(content_dir + "/notes.json");
  if (notes_json.empty()) {
    res.status = 404;
    res.set_content("not found", "text/plain");
    return;
  }
  res.set_content(notes_json, "application/json");
}

int main() {
  reactions::init_db();
  guestbook::init_db();

  httplib::Server svr;
  svr.set_default_headers({
    {"Access-Control-Allow-Origin", "*"},
    {"Access-Control-Allow-Methods", "GET, POST"},
    {"Access-Control-Allow-Headers", "Content-Type"}
  });

  svr.Get("/health", get_health);
  svr.Get("/api/notes", get_notes);

  blog::register_routes(svr);
  reactions::register_routes(svr);
  guestbook::register_routes(svr);
  feed::register_routes(svr);
  sitemap::register_routes(svr);

  svr.listen("0.0.0.0", server_port);
}
