#include "httplib.h"
#include "lorekeeper.h"

void get_health(const httplib::Request &req, httplib::Response &res) {
  res.set_content("ok", "text/plain");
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

  reactions::register_routes(svr);
  guestbook::register_routes(svr);

  svr.listen("0.0.0.0", server_port);
}
