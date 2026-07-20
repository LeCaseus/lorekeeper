#include "lorekeeper.h"

#include "vendor/nlohmann/json.hpp"

#include <algorithm>
#include <sstream>

namespace sitemap {
namespace {

void get_sitemap(const httplib::Request &req, httplib::Response &res) {
  std::string index_json_content = read_file(content_dir + "/posts/index.json");
  if (index_json_content.empty()) {
    res.status = 500;
    res.set_content("sitemap generation failed", "text/plain");
    return;
  }

  nlohmann::json posts = nlohmann::json::parse(index_json_content);
  std::sort(posts.begin(), posts.end(), [](const nlohmann::json &a, const nlohmann::json &b) {
    return a["date"].get<std::string>() > b["date"].get<std::string>();
  });

  std::ostringstream xml;
  xml << R"(<?xml version="1.0" encoding="UTF-8"?>)" << "\n";
  xml << R"(<urlset xmlns="http://www.sitemaps.org/schemas/sitemap/0.9">)" << "\n";
  xml << "  <url>\n    <loc>" << site_base_url << "/</loc>\n  </url>\n";
  xml << "  <url>\n    <loc>" << site_base_url << "/blog.html</loc>\n  </url>\n";
  xml << "  <url>\n    <loc>" << site_base_url << "/privacy.html</loc>\n  </url>\n";
  xml << "  <url>\n    <loc>" << site_base_url << "/sitemap.html</loc>\n  </url>\n";
  xml << "  <url>\n    <loc>" << site_base_url << "/guestbook.html</loc>\n  </url>\n";

  for (const auto &post : posts) {
    std::string slug = post.value("slug", "");
    std::string date = post.value("date", "");
    if (slug.empty()) continue;
    xml << "  <url>\n";
    xml << "    <loc>" << site_base_url << "/blog/" << slug << "</loc>\n";
    xml << "    <lastmod>" << date << "</lastmod>\n";
    xml << "  </url>\n";
  }

  xml << "</urlset>";
  res.set_content(xml.str(), "application/xml; charset=utf-8");
}

}  // namespace

void register_routes(httplib::Server &svr) {
  svr.Get("/sitemap.xml", get_sitemap);
}

}  // namespace sitemap
