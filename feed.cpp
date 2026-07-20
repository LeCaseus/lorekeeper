#include "lorekeeper.h"

#include "vendor/nlohmann/json.hpp"

#include <algorithm>
#include <ctime>
#include <iomanip>
#include <sstream>

namespace feed {
namespace {

std::string xml_escape(const std::string &input) {
  std::string output;
  output.reserve(input.size());
  for (char c : input) {
    switch (c) {
      case '&':  output += "&amp;";  break;
      case '<':  output += "&lt;";   break;
      case '>':  output += "&gt;";   break;
      case '"':  output += "&quot;"; break;
      case '\'': output += "&apos;"; break;
      default:   output += c;
    }
  }
  return output;
}

std::string to_rfc822(const std::string &iso_date) {
  std::tm tm = {};
  std::istringstream ss(iso_date);
  bool has_time_component = iso_date.find('T') != std::string::npos;

  if (!has_time_component) {
    ss >> std::get_time(&tm, "%Y-%m-%d");
    if (ss.fail()) return "";

    tm.tm_hour = 0;
    tm.tm_min = 0;
    tm.tm_sec = 0;

    std::time_t t = timegm(&tm);
    std::tm *utc = std::gmtime(&t);
    if (!utc) return "";

    std::ostringstream out;
    out << std::put_time(utc, "%a, %d %b %Y %H:%M:%S GMT");
    return out.str();
  }

  ss >> std::get_time(&tm, "%Y-%m-%dT%H:%M");
  if (ss.fail()) return "";

  if (ss.peek() == ':') {
    ss.ignore(1);
    int seconds;
    ss >> seconds;
    if (ss.fail() || seconds < 0 || seconds > 60) return "";
    tm.tm_sec = seconds;
  }

  char sign;
  int offset_hours;
  char colon;
  int offset_minutes;
  ss >> sign >> offset_hours >> colon >> offset_minutes;
  if (ss.fail() || (sign != '+' && sign != '-') || colon != ':') return "";

  int offset_seconds = (offset_hours * 3600) + (offset_minutes * 60);
  if (sign == '-') offset_seconds = -offset_seconds;

  // Parsed date/time is treated as UTC, then shifted by the original offset.
  std::time_t t = timegm(&tm);
  t -= offset_seconds;

  std::tm *utc = std::gmtime(&t);
  if (!utc) return "";

  std::ostringstream out;
  out << std::put_time(utc, "%a, %d %b %Y %H:%M:%S GMT");
  return out.str();
}

void get_feed(const httplib::Request &req, httplib::Response &res) {
  std::string index_json_content = read_file(content_dir + "/posts/index.json");
  if (index_json_content.empty()) {
    res.status = 500;
    res.set_content("feed generation failed", "text/plain");
    return;
  }

  nlohmann::json posts = nlohmann::json::parse(index_json_content);
  std::sort(posts.begin(), posts.end(), [](const nlohmann::json &a, const nlohmann::json &b) {
    return a["date"].get<std::string>() > b["date"].get<std::string>();
  });

  std::ostringstream xml;
  xml << R"(<?xml version="1.0" encoding="UTF-8"?>)" << "\n";
  xml << R"(<rss version="2.0">)" << "\n";
  xml << "<channel>\n";
  xml << "<title>Chezter's Readings</title>\n";
  xml << "<link>" << site_base_url << "/blog.html</link>\n";
  xml << "<description>Creative non-fiction and Personal essays</description>\n";
  xml << "<language>en-us</language>\n";

  for (const auto &post : posts) {
    std::string slug = post.value("slug", "");
    std::string title = post.value("title", "");
    std::string date = post.value("date", "");
    std::string summary = post.value("summary", "");
    if (slug.empty()) continue;

    std::string url = site_base_url + "/blog/" + slug;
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

  xml << "</channel>\n";
  xml << "</rss>";
  res.set_content(xml.str(), "application/xml; charset=utf-8");
}

}  // namespace

void register_routes(httplib::Server &svr) {
  svr.Get("/feed.xml", get_feed);
}

}  // namespace feed
