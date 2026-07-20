#include "lorekeeper.h"

namespace blog {
namespace {

void get_posts_index(const httplib::Request &req, httplib::Response &res) {
  std::string posts_index_json = read_file(content_dir + "/posts/index.json");
  if (posts_index_json.empty()) {
    res.status = 404;
    res.set_content("not found", "text/plain");
    return;
  }
  res.set_content(posts_index_json, "application/json");
}

void get_post_by_slug(const httplib::Request &req, httplib::Response &res) {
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

}  // namespace

void register_routes(httplib::Server &svr) {
  svr.Get("/api/posts", get_posts_index);
  svr.Get("/api/posts/:slug", get_post_by_slug);
}

}  // namespace blog
