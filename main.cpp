#include "main.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <netdb.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

// ---------- configuration ----------

std::string env_value_or_default(const char *env_var_name, const std::string &fallback_value) {
  const char *found_value = std::getenv(env_var_name);
  return found_value ? std::string(found_value) : fallback_value;
}
const std::string reactions_db_file_path = env_value_or_default("LOREKEEPER_REACTIONS_DB", "/data/reactions.db");
// The env var and filename keep the old "guestbook" name so the existing deployment and volume mount keep working
const std::string messages_db_file_path = env_value_or_default("LOREKEEPER_GUESTBOOK_DB", "/data/guestbook.db");
const std::string webmention_db_file_path = env_value_or_default("LOREKEEPER_WEBMENTION_DB", "/data/webmention.db");
const std::string site_base_url = env_value_or_default("LOREKEEPER_SITE_BASE_URL", "https://cheztervargas.com");
const std::string bind_address = env_value_or_default("LOREKEEPER_BIND_ADDRESS", "0.0.0.0");
const std::string admin_token = env_value_or_default("LOREKEEPER_ADMIN_TOKEN", "");
const std::string ip_hash_secret = env_value_or_default("LOREKEEPER_IP_HASH_SECRET", "");
const int server_port_number = std::stoi(env_value_or_default("LOREKEEPER_PORT", "3050"));
const std::string guestbook_page = "guestbook";
const std::string blog_page_prefix = "blog/";
const std::string notes_page_prefix = "notes/";
const std::string photos_page_prefix = "photos/";
const size_t max_page_length = 120;
const size_t max_name_length = 80;
const size_t max_website_length = 200;
const size_t max_message_length = 1000;
const size_t max_url_length = 2048;
const size_t max_request_body_bytes = 16 * 1024;
const size_t max_fetched_page_bytes = 512 * 1024;
const int max_fetch_seconds = 10;
const int max_messages_per_hour = 5;
const int max_webmentions_per_hour = 10;
const int author_reaction_count = 1;
const int sqlite_busy_timeout_milliseconds = 5000;

// ---------- shared helpers: text and validation ----------

std::string trim_whitespace(const std::string &input_text) {
  size_t first_non_space = input_text.find_first_not_of(" \t\r\n");
  if (first_non_space == std::string::npos) return "";
  size_t last_non_space = input_text.find_last_not_of(" \t\r\n");
  return input_text.substr(first_non_space, last_non_space - first_non_space + 1);
}

bool has_prefix(const std::string &text, const std::string &prefix) {
  return text.compare(0, prefix.size(), prefix) == 0;
}

bool is_valid_slug(const std::string &candidate_slug) {
  return !candidate_slug.empty() &&
         std::all_of(candidate_slug.begin(), candidate_slug.end(), [](unsigned char character) {
           return std::isalnum(character) || character == '-';
         });
}

bool is_valid_id(const std::string &candidate_id_text) {
  const size_t max_id_digits = 18;
  return !candidate_id_text.empty() && candidate_id_text.size() <= max_id_digits &&
         std::all_of(candidate_id_text.begin(), candidate_id_text.end(), [](unsigned char character) {
           return std::isdigit(character);
         });
}

bool is_valid_page(const std::string &candidate_page) {
  if (candidate_page.size() > max_page_length) return false;
  if (candidate_page == guestbook_page) return true;
  if (has_prefix(candidate_page, blog_page_prefix)) return is_valid_slug(candidate_page.substr(blog_page_prefix.size()));
  if (has_prefix(candidate_page, notes_page_prefix)) return is_valid_id(candidate_page.substr(notes_page_prefix.size()));
  if (has_prefix(candidate_page, photos_page_prefix)) return is_valid_slug(candidate_page.substr(photos_page_prefix.size()));
  return false;
}

bool is_url_on_this_site(const std::string &url) {
  return url == site_base_url || has_prefix(url, site_base_url + "/");
}

// ---------- shared helpers: visitor identity ----------

// Plain SHA-256 until LOREKEEPER_IP_HASH_SECRET is set. Setting or changing the secret changes every hash,
// so stored hashes stop matching their visitors
std::string hash_ip_address(const std::string &ip_address) {
  unsigned char digest_bytes[EVP_MAX_MD_SIZE];
  unsigned int digest_length = 0;
  const auto *ip_bytes = reinterpret_cast<const unsigned char *>(ip_address.data());

  if (ip_hash_secret.empty()) {
    EVP_Digest(ip_bytes, ip_address.size(), digest_bytes, &digest_length, EVP_sha256(), nullptr);
  } else {
    HMAC(EVP_sha256(), ip_hash_secret.data(), static_cast<int>(ip_hash_secret.size()), ip_bytes, ip_address.size(),
         digest_bytes, &digest_length);
  }

  std::stringstream hex_digest;
  for (unsigned int i = 0; i < digest_length; i++) {
    hex_digest << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(digest_bytes[i]);
  }
  return hex_digest.str();
}

// X-Real-IP is only trustworthy while Caddy sets it and this port is not reachable except through Caddy
std::string get_visitor_ip_hash(const httplib::Request &request) {
  std::string forwarded_ip_address = request.get_header_value("X-Real-IP");
  in6_addr address_buffer;
  bool is_valid_ip_address = inet_pton(AF_INET, forwarded_ip_address.c_str(), &address_buffer) == 1 ||
                             inet_pton(AF_INET6, forwarded_ip_address.c_str(), &address_buffer) == 1;
  return hash_ip_address(is_valid_ip_address ? forwarded_ip_address : request.remote_addr);
}

// ---------- shared helpers: json responses and request params ----------

std::string get_string_field(const json &json_object, const std::string &field_name,
                           const std::string &fallback_value) {
  auto found_field = json_object.find(field_name);
  if (found_field == json_object.end() || !found_field->is_string()) return fallback_value;
  return found_field->get<std::string>();
}

// replace keeps invalid UTF-8 from scraped pages from throwing when a list is serialized
void send_json(httplib::Response &response, int status_code, const json &body) {
  response.status = status_code;
  response.set_content(body.dump(-1, ' ', false, json::error_handler_t::replace), "application/json");
}

void send_message_error(httplib::Response &response, int status_code, const std::string &error_text) {
  send_json(response, status_code, json{{"message", error_text}});
}

std::optional<std::string> get_slug_param_or_send_not_found(const httplib::Request &request, httplib::Response &response) {
  std::string post_slug = request.path_params.at("slug");
  if (is_valid_slug(post_slug)) return post_slug;

  response.status = 404;
  response.set_content("not found", "text/plain");
  return std::nullopt;
}

std::optional<sqlite3_int64> get_id_param_or_send_not_found(const httplib::Request &request, httplib::Response &response) {
  std::string id_text = request.path_params.at("id");
  if (is_valid_id(id_text)) return std::stoll(id_text);

  response.status = 404;
  return std::nullopt;
}

// ---------- shared helpers: admin routes ----------

// Caddy adds X-Admin-Token after basic_auth passes, so an admin route Caddy forgot to gate is still refused here
httplib::Server::Handler require_admin(httplib::Server::Handler admin_handler) {
  return [admin_handler](const httplib::Request &request, httplib::Response &response) {
    std::string sent_token = request.get_header_value("X-Admin-Token");
    bool is_admin = !admin_token.empty() && sent_token.size() == admin_token.size() &&
                    CRYPTO_memcmp(sent_token.data(), admin_token.data(), admin_token.size()) == 0;
    if (!is_admin) {
      send_json(response, 403, json{{"error", "forbidden"}});
      return;
    }
    admin_handler(request, response);
  };
}

// ---------- shared helpers: sqlite ----------

bool execute_sql(sqlite3 *database_handle, const char *sql_text) {
  return sqlite3_exec(database_handle, sql_text, nullptr, nullptr, nullptr) == SQLITE_OK;
}

bool open_database_or_send_error(const SqliteConnection &database, httplib::Response &response) {
  if (database.is_open()) return true;
  send_json(response, 500, json{{"error", "db_open_failed"}});
  return false;
}

bool too_many_recent_submissions(sqlite3 *database_handle, const std::string &table_name,
                              const std::string &visitor_ip_hash, int max_per_hour) {
  SqliteStatement statement(database_handle,
                            "SELECT COUNT(*) FROM " + table_name +
                              " WHERE ip_hash = ? AND created_at > datetime('now', '-1 hour')");
  if (!statement.is_prepared()) return false;

  statement.bind_text(1, visitor_ip_hash);
  return statement.step_row() && statement.column_int(0) >= max_per_hour;
}

// ---------- reactions ----------

bool visitor_has_reacted(sqlite3 *database_handle, const std::string &post_slug, const std::string &visitor_ip_hash) {
  SqliteStatement statement(database_handle, "SELECT 1 FROM reaction_log WHERE slug = ? AND ip_hash = ?");
  if (!statement.is_prepared()) return false;

  statement.bind_text(1, post_slug);
  statement.bind_text(2, visitor_ip_hash);
  return statement.step_row();
}

int count_approved_likes_for_post(const std::string &post_slug) {
  SqliteConnection database(webmention_db_file_path);
  if (!database.is_open()) return 0;

  std::string post_url = site_base_url + "/blog/" + post_slug + "/";
  SqliteStatement statement(database.handle(),
                            "SELECT COUNT(*) FROM webmention_log "
                            "WHERE type = 'like' AND status = 'approved' AND target IN (?, ?)");
  if (!statement.is_prepared()) return 0;

  statement.bind_text(1, post_url);
  statement.bind_text(2, post_url.substr(0, post_url.size() - 1));
  return statement.step_row() ? statement.column_int(0) : 0;
}

int count_reactions_for_post(sqlite3 *database_handle, const std::string &post_slug) {
  SqliteStatement statement(database_handle, "SELECT COUNT(*) FROM reaction_log WHERE slug = ?");
  int visitor_reaction_count = 0;
  if (statement.is_prepared()) {
    statement.bind_text(1, post_slug);
    visitor_reaction_count = statement.step_row() ? statement.column_int(0) : 0;
  }
  return visitor_reaction_count + author_reaction_count + count_approved_likes_for_post(post_slug);
}

bool add_reaction(sqlite3 *database_handle, const std::string &post_slug, const std::string &visitor_ip_hash) {
  SqliteStatement statement(database_handle, "INSERT INTO reaction_log(slug, ip_hash, reacted_at) VALUES (?, ?, ?)");
  if (!statement.is_prepared()) return false;

  statement.bind_text(1, post_slug);
  statement.bind_text(2, visitor_ip_hash);
  statement.bind_int64(3, static_cast<sqlite3_int64>(std::time(nullptr)));
  return statement.execute();
}

bool remove_reaction(sqlite3 *database_handle, const std::string &post_slug, const std::string &visitor_ip_hash) {
  SqliteStatement statement(database_handle, "DELETE FROM reaction_log WHERE slug = ? AND ip_hash = ?");
  if (!statement.is_prepared()) return false;

  statement.bind_text(1, post_slug);
  statement.bind_text(2, visitor_ip_hash);
  return statement.execute();
}

void send_reaction_state_response(httplib::Response &response, const std::string &post_slug,
                               int reaction_count, bool visitor_has_reacted_now) {
  send_json(response, 200, json{{"slug", post_slug}, {"count", reaction_count}, {"reacted", visitor_has_reacted_now}});
}

void handle_get_reaction_state(const httplib::Request &request, httplib::Response &response) {
  std::optional<std::string> post_slug = get_slug_param_or_send_not_found(request, response);
  if (!post_slug) return;

  SqliteConnection database(reactions_db_file_path);
  if (!open_database_or_send_error(database, response)) return;

  bool visitor_has_reacted_now = visitor_has_reacted(database.handle(), *post_slug, get_visitor_ip_hash(request));
  int reaction_count = count_reactions_for_post(database.handle(), *post_slug);
  send_reaction_state_response(response, *post_slug, reaction_count, visitor_has_reacted_now);
}

void handle_toggle_reaction(const httplib::Request &request, httplib::Response &response) {
  std::optional<std::string> post_slug = get_slug_param_or_send_not_found(request, response);
  if (!post_slug) return;

  std::string visitor_ip_hash = get_visitor_ip_hash(request);

  SqliteConnection database(reactions_db_file_path);
  if (!open_database_or_send_error(database, response)) return;

  if (!execute_sql(database.handle(), "BEGIN IMMEDIATE;")) {
    send_json(response, 503, json{{"error", "db_busy"}});
    return;
  }

  bool visitor_has_reacted_now = !visitor_has_reacted(database.handle(), *post_slug, visitor_ip_hash);
  bool saved = visitor_has_reacted_now ? add_reaction(database.handle(), *post_slug, visitor_ip_hash)
                                       : remove_reaction(database.handle(), *post_slug, visitor_ip_hash);
  bool finished = execute_sql(database.handle(), saved ? "COMMIT;" : "ROLLBACK;");
  if (!saved || !finished) {
    send_json(response, 500, json{{"error", "db_write_failed"}});
    return;
  }

  int reaction_count = count_reactions_for_post(database.handle(), *post_slug);
  send_reaction_state_response(response, *post_slug, reaction_count, visitor_has_reacted_now);
}

bool init_reactions_db() {
  SqliteConnection database(reactions_db_file_path);
  const char *create_table_sql =
    "CREATE TABLE IF NOT EXISTS reaction_log ("
    "  slug       TEXT NOT NULL,"
    "  ip_hash    TEXT NOT NULL,"
    "  reacted_at INTEGER NOT NULL,"
    "  PRIMARY KEY (slug, ip_hash)"
    ");";
  return database.is_open() && execute_sql(database.handle(), create_table_sql);
}

void register_reaction_routes(httplib::Server &server) {
  server.Get("/api/reactions/:slug", handle_get_reaction_state);
  server.Post("/api/reactions/:slug", handle_toggle_reaction);
}

// ---------- messages (guestbook and comments) ----------

std::string read_reply_text(const std::string &request_body) {
  json parsed_body = json::parse(request_body, nullptr, false);
  if (!parsed_body.is_object()) return "";
  return trim_whitespace(get_string_field(parsed_body, "reply_message"));
}

sqlite3_int64 insert_message(sqlite3 *database_handle, const std::string &name, const std::string &website,
                            const std::string &message_text, const std::string &page,
                            const std::string &visitor_ip_hash) {
  SqliteStatement statement(database_handle,
                            "INSERT INTO messages (name, website, message, ip_hash, page) VALUES (?, ?, ?, ?, ?)");
  if (!statement.is_prepared()) return 0;

  statement.bind_optional_text(1, name);
  statement.bind_optional_text(2, website);
  statement.bind_text(3, message_text);
  statement.bind_text(4, visitor_ip_hash);
  statement.bind_text(5, page);
  return statement.execute() ? sqlite3_last_insert_rowid(database_handle) : 0;
}

json list_messages_json(sqlite3 *database_handle, const std::string &status_filter,
                      bool include_private_fields, const std::string &page_filter) {
  json messages_json = json::array();
  bool has_page_filter = !page_filter.empty();

  std::string sql_query =
    "SELECT id, name, website, email, message, reply_message, ip_hash, created_at, page "
    "FROM messages WHERE status = ?";
  if (has_page_filter) sql_query += " AND page = ?";
  sql_query += " ORDER BY created_at DESC";

  SqliteStatement statement(database_handle, sql_query);
  if (!statement.is_prepared()) return messages_json;

  statement.bind_text(1, status_filter);
  if (has_page_filter) statement.bind_text(2, page_filter);

  while (statement.step_row()) {
    json message;
    message["id"] = statement.column_int64(0);
    message["name"] = statement.column_text_or_null(1);
    message["website"] = statement.column_text_or_null(2);
    message["message"] = statement.column_text_or_null(4);
    message["reply_message"] = statement.column_text_or_null(5);
    message["created_at"] = statement.column_text_or_null(7);
    message["page"] = statement.column_text_or_null(8);
    if (include_private_fields) {
      message["email"] = statement.column_text_or_null(3);
      message["ip_hash"] = statement.column_text_or_null(6);
    }
    messages_json.push_back(message);
  }
  return messages_json;
}

bool approve_message(sqlite3 *database_handle, sqlite3_int64 message_id, const std::string &reply_text) {
  bool has_reply = !reply_text.empty();
  SqliteStatement statement(
    database_handle,
    has_reply
      ? "UPDATE messages SET status = 'approved', reply_message = ?, replied_at = datetime('now') WHERE id = ?"
      : "UPDATE messages SET status = 'approved' WHERE id = ?");
  if (!statement.is_prepared()) return false;

  if (has_reply) statement.bind_text(1, reply_text);
  statement.bind_int64(has_reply ? 2 : 1, message_id);
  return statement.execute_and_check_any_row_changed();
}

bool reject_message(sqlite3 *database_handle, sqlite3_int64 message_id) {
  SqliteStatement statement(database_handle, "DELETE FROM messages WHERE id = ?");
  if (!statement.is_prepared()) return false;

  statement.bind_int64(1, message_id);
  return statement.execute_and_check_any_row_changed();
}

bool reply_to_message(sqlite3 *database_handle, sqlite3_int64 message_id, const std::string &reply_text) {
  SqliteStatement statement(database_handle,
                            "UPDATE messages SET reply_message = ?, replied_at = datetime('now') "
                            "WHERE id = ? AND status = 'approved'");
  if (!statement.is_prepared()) return false;

  statement.bind_text(1, reply_text);
  statement.bind_int64(2, message_id);
  return statement.execute_and_check_any_row_changed();
}

void handle_post_message(const httplib::Request &request, httplib::Response &response) {
  json submitted_message = json::parse(request.body, nullptr, false);
  if (!submitted_message.is_object()) {
    send_message_error(response, 400, "invalid request body");
    return;
  }

  std::string message_text = trim_whitespace(get_string_field(submitted_message, "message"));
  if (message_text.empty()) {
    send_message_error(response, 400, "message can't be empty.");
    return;
  }
  if (message_text.size() > max_message_length) {
    send_message_error(response, 400, "message is too long.");
    return;
  }

  std::string name = trim_whitespace(get_string_field(submitted_message, "name"));
  std::string website = trim_whitespace(get_string_field(submitted_message, "website"));
  if (name.size() > max_name_length || website.size() > max_website_length) {
    send_message_error(response, 400, "name or website is too long.");
    return;
  }

  std::string page = get_string_field(submitted_message, "page", guestbook_page);
  if (!is_valid_page(page)) {
    send_message_error(response, 400, "invalid page.");
    return;
  }

  std::string visitor_ip_hash = get_visitor_ip_hash(request);

  SqliteConnection database(messages_db_file_path);
  if (!open_database_or_send_error(database, response)) return;

  if (too_many_recent_submissions(database.handle(), "messages", visitor_ip_hash, max_messages_per_hour)) {
    response.status = 429;
    return;
  }

  sqlite3_int64 new_message_id =
    insert_message(database.handle(), name, website, message_text, page, visitor_ip_hash);
  if (new_message_id == 0) {
    send_json(response, 500, json{{"error", "db_write_failed"}});
    return;
  }
  send_json(response, 201, json{{"id", new_message_id}});
}

void handle_get_messages(const httplib::Request &request, httplib::Response &response) {
  std::string page_filter = request.has_param("page") ? request.get_param_value("page") : guestbook_page;
  if (!is_valid_page(page_filter)) {
    response.status = 400;
    return;
  }

  SqliteConnection database(messages_db_file_path);
  if (!open_database_or_send_error(database, response)) return;
  send_json(response, 200, list_messages_json(database.handle(), "approved", false, page_filter));
}

void handle_get_pending_messages(const httplib::Request &request, httplib::Response &response) {
  SqliteConnection database(messages_db_file_path);
  if (!open_database_or_send_error(database, response)) return;
  send_json(response, 200, list_messages_json(database.handle(), "pending", true, ""));
}

void handle_approve_message(const httplib::Request &request, httplib::Response &response) {
  std::optional<sqlite3_int64> message_id = get_id_param_or_send_not_found(request, response);
  if (!message_id) return;

  SqliteConnection database(messages_db_file_path);
  if (!open_database_or_send_error(database, response)) return;
  response.status = approve_message(database.handle(), *message_id, read_reply_text(request.body)) ? 200 : 404;
}

void handle_reject_message(const httplib::Request &request, httplib::Response &response) {
  std::optional<sqlite3_int64> message_id = get_id_param_or_send_not_found(request, response);
  if (!message_id) return;

  SqliteConnection database(messages_db_file_path);
  if (!open_database_or_send_error(database, response)) return;
  response.status = reject_message(database.handle(), *message_id) ? 200 : 404;
}

void handle_reply_to_message(const httplib::Request &request, httplib::Response &response) {
  std::optional<sqlite3_int64> message_id = get_id_param_or_send_not_found(request, response);
  if (!message_id) return;

  std::string reply_text = read_reply_text(request.body);
  if (reply_text.empty()) {
    send_message_error(response, 400, "reply_message can't be empty.");
    return;
  }

  SqliteConnection database(messages_db_file_path);
  if (!open_database_or_send_error(database, response)) return;
  response.status = reply_to_message(database.handle(), *message_id, reply_text) ? 200 : 404;
}

bool init_messages_db() {
  SqliteConnection database(messages_db_file_path);
  const char *create_table_sql =
    "CREATE TABLE IF NOT EXISTS messages ("
    "  id            INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  name          TEXT,"
    "  website       TEXT,"
    "  email         TEXT,"
    "  message       TEXT NOT NULL,"
    "  status        TEXT NOT NULL DEFAULT 'pending',"
    "  reply_message TEXT,"
    "  replied_at    TEXT,"
    "  ip_hash       TEXT NOT NULL,"
    "  page          TEXT NOT NULL DEFAULT 'guestbook',"
    "  created_at    TEXT NOT NULL DEFAULT (datetime('now'))"
    ");";
  const char *create_index_sql =
    "CREATE INDEX IF NOT EXISTS idx_messages_ip_created ON messages(ip_hash, created_at);";
  return database.is_open() && execute_sql(database.handle(), create_table_sql) &&
         execute_sql(database.handle(), create_index_sql);
}

void register_message_routes(httplib::Server &server) {
  server.Post("/api/messages", handle_post_message);
  server.Get("/api/messages", handle_get_messages);
  server.Get("/api/messages/pending", require_admin(handle_get_pending_messages));
  server.Post("/api/messages/:id/approve", require_admin(handle_approve_message));
  server.Post("/api/messages/:id/reject", require_admin(handle_reject_message));
  server.Post("/api/messages/:id/reply", require_admin(handle_reply_to_message));
}

// ---------- webmentions: fetching source pages safely ----------

ParsedUrl parse_url(const std::string &full_url) {
  ParsedUrl result;
  size_t scheme_end = full_url.find("://");
  if (scheme_end == std::string::npos) return result;

  size_t host_start = scheme_end + 3;
  size_t path_start = full_url.find('/', host_start);
  bool has_path = path_start != std::string::npos;

  result.scheme = full_url.substr(0, scheme_end);
  result.host = has_path ? full_url.substr(host_start, path_start - host_start) : full_url.substr(host_start);
  result.path = has_path ? full_url.substr(path_start) : "/";
  result.parsed_ok = !result.host.empty();
  return result;
}

bool is_public_ipv4(uint32_t address) {
  uint8_t first_octet = address >> 24;
  uint8_t second_octet = (address >> 16) & 0xff;
  uint8_t third_octet = (address >> 8) & 0xff;

  if (first_octet == 0 || first_octet == 10 || first_octet == 127 || first_octet >= 224) return false;
  if (first_octet == 100 && second_octet >= 64 && second_octet <= 127) return false;
  if (first_octet == 169 && second_octet == 254) return false;
  if (first_octet == 172 && second_octet >= 16 && second_octet <= 31) return false;
  if (first_octet == 192 && second_octet == 168) return false;
  if (first_octet == 192 && second_octet == 0 && third_octet == 0) return false;
  if (first_octet == 198 && (second_octet == 18 || second_octet == 19)) return false;
  return true;
}

uint32_t read_ipv4_from_bytes(const uint8_t *bytes) {
  return (uint32_t(bytes[0]) << 24) | (uint32_t(bytes[1]) << 16) | (uint32_t(bytes[2]) << 8) | bytes[3];
}

bool is_public_ipv6(const in6_addr &address) {
  const uint8_t *bytes = address.s6_addr;

  bool first_ten_bytes_zero = std::all_of(bytes, bytes + 10, [](uint8_t byte) { return byte == 0; });
  bool is_v4_mapped = first_ten_bytes_zero && bytes[10] == 0xff && bytes[11] == 0xff;
  bool is_v4_compatible = first_ten_bytes_zero && bytes[10] == 0 && bytes[11] == 0;
  if (is_v4_mapped || is_v4_compatible) return is_public_ipv4(read_ipv4_from_bytes(bytes + 12));

  bool is_nat64 = bytes[0] == 0x00 && bytes[1] == 0x64 && bytes[2] == 0xff && bytes[3] == 0x9b;
  if (is_nat64) return is_public_ipv4(read_ipv4_from_bytes(bytes + 12));

  bool is_six_to_four = bytes[0] == 0x20 && bytes[1] == 0x02;
  if (is_six_to_four) return is_public_ipv4(read_ipv4_from_bytes(bytes + 2));

  if ((bytes[0] & 0xfe) == 0xfc) return false;
  if (bytes[0] == 0xfe || bytes[0] == 0xff) return false;
  if (bytes[0] == 0x20 && bytes[1] == 0x01 && bytes[2] == 0x00 && bytes[3] == 0x00) return false;
  if (bytes[0] == 0x20 && bytes[1] == 0x01 && bytes[2] == 0x0d && bytes[3] == 0xb8) return false;
  return true;
}

bool is_public_socket_address(const sockaddr &address) {
  if (address.sa_family == AF_INET) {
    const auto &ipv4_address = reinterpret_cast<const sockaddr_in &>(address);
    return is_public_ipv4(ntohl(ipv4_address.sin_addr.s_addr));
  }
  if (address.sa_family == AF_INET6) {
    return is_public_ipv6(reinterpret_cast<const sockaddr_in6 &>(address).sin6_addr);
  }
  return false;
}

// Every resolved address must be public, so a host with one public and one private record is refused
std::optional<std::string> resolve_public_address(const std::string &host) {
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;

  addrinfo *resolved_list = nullptr;
  if (getaddrinfo(host.c_str(), nullptr, &hints, &resolved_list) != 0) return std::nullopt;

  std::optional<std::string> first_address;
  bool all_public = true;
  for (addrinfo *entry = resolved_list; entry; entry = entry->ai_next) {
    if (!is_public_socket_address(*entry->ai_addr)) {
      all_public = false;
      break;
    }
    if (first_address) continue;

    char numeric_address[NI_MAXHOST];
    if (getnameinfo(entry->ai_addr, entry->ai_addrlen, numeric_address, sizeof(numeric_address), nullptr, 0,
                    NI_NUMERICHOST) == 0) {
      first_address = numeric_address;
    }
  }
  freeaddrinfo(resolved_list);
  return all_public ? first_address : std::nullopt;
}

std::optional<FetchTarget> parse_fetch_target(const std::string &full_url) {
  ParsedUrl parsed = parse_url(full_url);
  if (!parsed.parsed_ok) return std::nullopt;
  if (parsed.scheme != "http" && parsed.scheme != "https") return std::nullopt;
  if (parsed.host.find('@') != std::string::npos) return std::nullopt;

  FetchTarget target;
  target.scheme = parsed.scheme;
  target.authority = parsed.host;
  target.path = parsed.path.substr(0, parsed.path.find('#'));

  bool is_bracketed = parsed.host.front() == '[';
  size_t host_start = is_bracketed ? 1 : 0;
  size_t host_end = parsed.host.find(is_bracketed ? ']' : ':', host_start);
  if (is_bracketed && host_end == std::string::npos) return std::nullopt;
  if (host_end == std::string::npos) host_end = parsed.host.size();
  target.host = parsed.host.substr(host_start, host_end - host_start);

  std::string after_host = parsed.host.substr(is_bracketed ? host_end + 1 : host_end);
  bool has_valid_port = after_host.empty() || (after_host.size() > 1 && after_host.size() <= 6 && after_host[0] == ':' &&
                                            std::all_of(after_host.begin() + 1, after_host.end(),
                                                        [](unsigned char character) { return std::isdigit(character); }));
  if (target.host.empty() || !has_valid_port) return std::nullopt;
  return target;
}

std::string resolve_redirect_location(const FetchTarget &current, const std::string &location) {
  if (has_prefix(location, "http://") || has_prefix(location, "https://")) return location;
  if (has_prefix(location, "//")) return current.scheme + ":" + location;
  if (has_prefix(location, "/")) return current.scheme + "://" + current.authority + location;
  return "";
}

// Redirects are followed by hand so every hop is checked, and the client is pinned to the checked address
// so a second DNS lookup cannot swap in a private one. One size cap and one deadline cover the whole chain
std::optional<std::string> fetch_url_body(const std::string &start_url) {
  const int max_redirects = 3;
  const auto fetch_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(max_fetch_seconds);
  std::string current_url = start_url;

  for (int redirect_count = 0; redirect_count <= max_redirects; redirect_count++) {
    std::optional<FetchTarget> target = parse_fetch_target(current_url);
    if (!target) return std::nullopt;

    std::optional<std::string> public_address = resolve_public_address(target->host);
    if (!public_address) return std::nullopt;

    httplib::Client http_client(target->scheme + "://" + target->authority);
    http_client.set_hostname_addr_map({{target->host, *public_address}});
    http_client.set_follow_location(false);
    http_client.set_connection_timeout(5);
    http_client.set_read_timeout(5);
    http_client.set_default_headers({{"User-Agent", "lorementions/1.0"}});
    http_client.set_hostname_addr_map({{target->host, *public_address}});

    std::string response_body;
    auto fetch_result = http_client.Get(target->path, [&](const char *data, size_t data_length) {
      bool within_limits = response_body.size() + data_length <= max_fetched_page_bytes &&
                           std::chrono::steady_clock::now() < fetch_deadline;
      if (within_limits) response_body.append(data, data_length);
      return within_limits;
    });
    if (!fetch_result) return std::nullopt;
    int status_code = fetch_result->status;
    if (status_code == 200) return response_body;

    bool is_redirect = status_code == 301 || status_code == 302 || status_code == 303 || status_code == 307 ||
                       status_code == 308;
    if (!is_redirect) return std::nullopt;

    current_url = resolve_redirect_location(*target, fetch_result->get_header_value("Location"));
  }
  return std::nullopt;
}

// ---------- webmentions: reading source pages ----------

// Matches only an attribute value equal to the whole URL, so a link to /blog/foo/bar/ does not count as one to /blog/foo/
size_t find_link_to_target(const std::string &source_page_html, const std::string &target_url) {
  size_t double_quoted_position = source_page_html.find("\"" + target_url + "\"");
  size_t single_quoted_position = source_page_html.find("'" + target_url + "'");
  return std::min(double_quoted_position, single_quoted_position);
}

// Guesses from the 500 characters before the link, only to pre-sort the moderation queue
std::string classify_mention_relationship_type(const std::string &source_page_html, size_t link_position) {
  size_t window_start_position = link_position > 500 ? link_position - 500 : 0;
  std::string preceding_html_window = source_page_html.substr(window_start_position, link_position - window_start_position);

  if (preceding_html_window.find("u-in-reply-to") != std::string::npos) return "reply";
  if (preceding_html_window.find("u-like-of") != std::string::npos) return "like";
  if (preceding_html_window.find("u-repost-of") != std::string::npos) return "repost";
  return "mention";
}

void append_utf8(std::string &output_text, uint32_t code_point) {
  if (code_point < 0x80) {
    output_text += static_cast<char>(code_point);
    return;
  }
  if (code_point < 0x800) {
    output_text += static_cast<char>(0xC0 | (code_point >> 6));
    output_text += static_cast<char>(0x80 | (code_point & 0x3F));
    return;
  }
  if (code_point < 0x10000) {
    output_text += static_cast<char>(0xE0 | (code_point >> 12));
    output_text += static_cast<char>(0x80 | ((code_point >> 6) & 0x3F));
    output_text += static_cast<char>(0x80 | (code_point & 0x3F));
    return;
  }
  output_text += static_cast<char>(0xF0 | (code_point >> 18));
  output_text += static_cast<char>(0x80 | ((code_point >> 12) & 0x3F));
  output_text += static_cast<char>(0x80 | ((code_point >> 6) & 0x3F));
  output_text += static_cast<char>(0x80 | (code_point & 0x3F));
}

std::string decode_html_entities(const std::string &input_text) {
  static const std::unordered_map<std::string, std::string> named_entities = {
    {"amp", "&"}, {"lt", "<"}, {"gt", ">"}, {"quot", "\""}, {"apos", "'"}, {"nbsp", " "},
    {"lsquo", "\xE2\x80\x98"}, {"rsquo", "\xE2\x80\x99"}, {"ldquo", "\xE2\x80\x9C"},
    {"rdquo", "\xE2\x80\x9D"}, {"ndash", "\xE2\x80\x93"}, {"mdash", "\xE2\x80\x94"},
    {"hellip", "\xE2\x80\xA6"}};

  std::string decoded_text;
  decoded_text.reserve(input_text.size());
  size_t position = 0;
  while (position < input_text.size()) {
    size_t semicolon_position = input_text.find(';', position);
    if (input_text[position] != '&' || semicolon_position == std::string::npos || semicolon_position - position > 10) {
      decoded_text += input_text[position++];
      continue;
    }

    std::string entity_name = input_text.substr(position + 1, semicolon_position - position - 1);

    if (!entity_name.empty() && entity_name[0] == '#') {
      bool is_hex = entity_name.size() > 1 && (entity_name[1] == 'x' || entity_name[1] == 'X');
      std::string digits = entity_name.substr(is_hex ? 2 : 1);
      char *parse_end = nullptr;
      unsigned long code_point = std::strtoul(digits.c_str(), &parse_end, is_hex ? 16 : 10);
      if (!digits.empty() && *parse_end == '\0' && code_point > 0 && code_point <= 0x10FFFF &&
          (code_point < 0xD800 || code_point > 0xDFFF)) {
        append_utf8(decoded_text, static_cast<uint32_t>(code_point));
        position = semicolon_position + 1;
        continue;
      }
    }

    auto named_match = named_entities.find(entity_name);
    if (named_match != named_entities.end()) {
      decoded_text += named_match->second;
      position = semicolon_position + 1;
      continue;
    }

    decoded_text += input_text[position++];
  }
  return decoded_text;
}

std::string first_capture_or_empty(const std::string &text, const std::regex &pattern) {
  std::smatch match;
  return std::regex_search(text, match, pattern) ? match[1].str() : "";
}

bool class_value_has_all_classes(const std::string &class_value, const std::vector<std::string> &required_classes) {
  std::istringstream class_stream(class_value);
  std::unordered_set<std::string> present_classes;
  std::string class_name;
  while (class_stream >> class_name) present_classes.insert(class_name);

  return std::all_of(required_classes.begin(), required_classes.end(),
                     [&](const std::string &required_class) { return present_classes.count(required_class) > 0; });
}

// Scans by hand because std::regex overflows the stack on a long attribute value in an untrusted page.
// Returns the position of the first class="..." or class='...' attribute that lists every required class
size_t find_class_attribute_with_classes(const std::string &html, const std::vector<std::string> &required_classes) {
  const std::string attribute_name = "class=";
  size_t position = html.find(attribute_name);
  while (position != std::string::npos) {
    size_t quote_position = position + attribute_name.size();
    char quote = html[quote_position];
    size_t value_end = (quote == '"' || quote == '\'') ? html.find(quote, quote_position + 1) : std::string::npos;
    if (value_end == std::string::npos) {
      position = html.find(attribute_name, quote_position);
      continue;
    }

    std::string class_value = html.substr(quote_position + 1, value_end - quote_position - 1);
    if (class_value_has_all_classes(class_value, required_classes)) return position;
    position = html.find(attribute_name, value_end + 1);
  }
  return std::string::npos;
}

// Reads the first p-author h-card from a short window with regexes, not a full microformats parser
MentionAuthor extract_author_hcard(const std::string &source_page_html) {
  static const std::regex single_tag_pattern(
    R"(<a[^>]*class=["'][^"']*\bp-author\b[^"']*\bh-card\b[^"']*["'][^>]*href=["']([^"']+)["'][^>]*>([^<]*)</a>)");
  static const std::regex name_tag_pattern(R"(class=["'][^"']*\bp-name\b[^"']*["'][^>]*>([^<]*)<)");
  static const std::regex url_tag_pattern(R"(class=["'][^"']*\bu-url\b[^"']*["'][^>]*href=["']([^"']+)["'])");
  static const std::regex photo_tag_pattern(R"(class=["'][^"']*\bu-photo\b[^"']*["'][^>]*src=["']([^"']+)["'])");
  const size_t search_window_length = 800;

  MentionAuthor author;

  size_t class_attribute_position = find_class_attribute_with_classes(source_page_html, {"p-author", "h-card"});
  if (class_attribute_position == std::string::npos) return author;

  size_t opening_tag_start = source_page_html.rfind('<', class_attribute_position);
  if (opening_tag_start == std::string::npos) return author;

  std::string search_window = source_page_html.substr(opening_tag_start, search_window_length);

  std::smatch single_tag_match;
  if (std::regex_search(search_window, single_tag_match, single_tag_pattern)) {
    author.profile_url = single_tag_match[1].str();
    author.display_name = trim_whitespace(single_tag_match[2].str());
  } else {
    author.display_name = trim_whitespace(first_capture_or_empty(search_window, name_tag_pattern));
    author.profile_url = first_capture_or_empty(search_window, url_tag_pattern);
  }
  author.display_name = decode_html_entities(author.display_name);
  author.photo_url = first_capture_or_empty(search_window, photo_tag_pattern);
  return author;
}

std::string strip_html_tags(const std::string &html) {
  static const std::unordered_set<std::string> block_tags = {
    "p", "br", "div", "li", "ul", "ol", "blockquote", "pre", "hr", "h1", "h2", "h3", "h4", "h5", "h6"};
  std::string plain_text;
  plain_text.reserve(html.size());
  size_t position = 0;
  while (position < html.size()) {
    if (html[position] != '<') {
      plain_text += html[position++];
      continue;
    }

    size_t tag_end = html.find('>', position);
    if (tag_end == std::string::npos) break;

    size_t name_start = html[position + 1] == '/' ? position + 2 : position + 1;
    size_t name_end = std::min(html.find_first_of(" \t\r\n/>", name_start), tag_end);
    std::string tag_name = html.substr(name_start, name_end - name_start);
    std::transform(tag_name.begin(), tag_name.end(), tag_name.begin(),
                   [](unsigned char character) { return std::tolower(character); });
    if (block_tags.count(tag_name)) plain_text += ' ';

    position = tag_end + 1;
  }
  return plain_text;
}

size_t find_element_end(const std::string &html, size_t content_start, const std::string &tag_name) {
  const std::string open_marker = "<" + tag_name;
  const std::string close_marker = "</" + tag_name;
  int nesting_depth = 1;
  size_t position = content_start;
  while (true) {
    size_t next_open = html.find(open_marker, position);
    size_t next_close = html.find(close_marker, position);
    if (next_close == std::string::npos) return std::string::npos;
    if (next_open != std::string::npos && next_open < next_close) {
      nesting_depth++;
      position = next_open + open_marker.size();
      continue;
    }
    if (--nesting_depth == 0) return next_close;
    position = next_close + close_marker.size();
  }
}

std::string extract_content_excerpt(const std::string &source_page_html) {
  static const std::regex whitespace_run_pattern(R"(\s+)");
  const size_t excerpt_search_length = 2000;
  const size_t max_excerpt_chars = 280;

  size_t class_attribute_position = find_class_attribute_with_classes(source_page_html, {"e-content"});
  if (class_attribute_position == std::string::npos) return "";

  size_t opening_tag_start = source_page_html.rfind('<', class_attribute_position);
  size_t content_tag_end = source_page_html.find('>', class_attribute_position);
  if (opening_tag_start == std::string::npos || content_tag_end == std::string::npos) return "";

  size_t tag_name_end = source_page_html.find_first_of(" \t\r\n>", opening_tag_start + 1);
  std::string tag_name = source_page_html.substr(opening_tag_start + 1, tag_name_end - opening_tag_start - 1);

  // Looking for the closing tag only inside this window keeps a page full of nested tags from making the search crawl
  std::string excerpt_region = source_page_html.substr(content_tag_end + 1, excerpt_search_length);
  size_t element_end = find_element_end(excerpt_region, 0, tag_name);

  std::string excerpt_text = decode_html_entities(strip_html_tags(excerpt_region.substr(0, element_end)));
  excerpt_text = trim_whitespace(std::regex_replace(excerpt_text, whitespace_run_pattern, " "));
  if (excerpt_text.size() <= max_excerpt_chars) return excerpt_text;

  size_t cut_position = excerpt_text.rfind(' ', max_excerpt_chars);
  if (cut_position == std::string::npos || cut_position == 0) {
    cut_position = max_excerpt_chars;
    while (cut_position > 0 && (static_cast<unsigned char>(excerpt_text[cut_position]) & 0xC0) == 0x80) --cut_position;
  }
  return excerpt_text.substr(0, cut_position) + "…";
}

// ---------- webmentions: storage, handlers and routes ----------

// Any page on this site can receive a mention. Only the API is left out, since it is not a page
bool is_webmention_target_page(const std::string &target_url) {
  return is_url_on_this_site(target_url) && !has_prefix(target_url.substr(site_base_url.size()), "/api/");
}

bool upsert_webmention_record(sqlite3 *database_handle, const std::string &source_url, const std::string &target_url,
                            const std::string &relationship_type, const MentionAuthor &author,
                            const std::string &content_excerpt, const std::string &visitor_ip_hash) {
  SqliteStatement statement(database_handle,
                            "INSERT INTO webmention_log (source, target, type, author_name, author_url, author_photo, content, ip_hash) "
                            "VALUES (?, ?, ?, ?, ?, ?, ?, ?) "
                            "ON CONFLICT(source, target) DO UPDATE SET "
                            "type = excluded.type, author_name = excluded.author_name, "
                            "author_url = excluded.author_url, author_photo = excluded.author_photo, "
                            "content = excluded.content, "
                            "status = CASE WHEN webmention_log.type = excluded.type "
                            "AND webmention_log.author_name IS excluded.author_name "
                            "AND webmention_log.author_url IS excluded.author_url "
                            "AND webmention_log.content IS excluded.content "
                            "THEN webmention_log.status ELSE 'pending' END, created_at = datetime('now')");
  if (!statement.is_prepared()) return false;

  statement.bind_text(1, source_url);
  statement.bind_text(2, target_url);
  statement.bind_text(3, relationship_type);
  statement.bind_optional_text(4, author.display_name);
  statement.bind_optional_text(5, author.profile_url);
  statement.bind_optional_text(6, author.photo_url);
  statement.bind_optional_text(7, content_excerpt);
  statement.bind_text(8, visitor_ip_hash);
  return statement.execute();
}

json list_webmentions_json(sqlite3 *database_handle, const std::string &status_filter,
                         const std::string &target_url_filter) {
  json mentions_json = json::array();
  bool has_target_filter = !target_url_filter.empty();

  std::string sql_query =
    "SELECT id, source, target, type, author_name, author_url, content, created_at "
    "FROM webmention_log WHERE status = ?";
  if (has_target_filter) sql_query += " AND target = ?";
  sql_query += " ORDER BY created_at DESC";

  SqliteStatement statement(database_handle, sql_query);
  if (!statement.is_prepared()) return mentions_json;

  statement.bind_text(1, status_filter);
  if (has_target_filter) statement.bind_text(2, target_url_filter);

  while (statement.step_row()) {
    json mention;
    mention["id"] = statement.column_int64(0);
    mention["source"] = statement.column_text_or_null(1);
    mention["target"] = statement.column_text_or_null(2);
    mention["type"] = statement.column_text_or_null(3);
    mention["author_name"] = statement.column_text_or_null(4);
    mention["author_url"] = statement.column_text_or_null(5);
    mention["content"] = statement.column_text_or_null(6);
    mention["created_at"] = statement.column_text_or_null(7);
    mentions_json.push_back(mention);
  }
  return mentions_json;
}

bool set_webmention_status(sqlite3 *database_handle, sqlite3_int64 mention_id, const std::string &new_status) {
  SqliteStatement statement(database_handle, "UPDATE webmention_log SET status = ? WHERE id = ?");
  if (!statement.is_prepared()) return false;

  statement.bind_text(1, new_status);
  statement.bind_int64(2, mention_id);
  return statement.execute_and_check_any_row_changed();
}

void handle_post_webmention(const httplib::Request &request, httplib::Response &response) {
  std::string source_url = request.get_param_value("source");
  std::string target_url = request.get_param_value("target");

  if (source_url.empty() || target_url.empty()) {
    send_json(response, 400, json{{"error", "source and target are required"}});
    return;
  }
  if (source_url.size() > max_url_length || target_url.size() > max_url_length) {
    send_json(response, 400, json{{"error", "source or target is too long"}});
    return;
  }
  if (source_url == target_url) {
    send_json(response, 400, json{{"error", "source and target must differ"}});
    return;
  }
  if (!is_webmention_target_page(target_url)) {
    send_json(response, 400, json{{"error", "target is not a page on this site"}});
    return;
  }

  std::string visitor_ip_hash = get_visitor_ip_hash(request);

  SqliteConnection database(webmention_db_file_path);
  if (!open_database_or_send_error(database, response)) return;

  if (too_many_recent_submissions(database.handle(), "webmention_log", visitor_ip_hash, max_webmentions_per_hour)) {
    response.status = 429;
    return;
  }

  std::optional<std::string> source_page_html = fetch_url_body(source_url);
  size_t link_position = source_page_html ? find_link_to_target(*source_page_html, target_url) : std::string::npos;
  if (link_position == std::string::npos) {
    send_json(response, 400, json{{"error", "source does not link to target"}});
    return;
  }

  std::string relationship_type = classify_mention_relationship_type(*source_page_html, link_position);
  MentionAuthor author = extract_author_hcard(*source_page_html);
  std::string content_excerpt = extract_content_excerpt(*source_page_html);
  std::string target_page_url = target_url.substr(0, target_url.find('#'));
  bool saved = upsert_webmention_record(database.handle(), source_url, target_page_url, relationship_type, author,
                                        content_excerpt, visitor_ip_hash);
  if (!saved) {
    send_json(response, 500, json{{"error", "db_write_failed"}});
    return;
  }

  send_json(response, 202, json{{"status", "accepted"}});
}

void handle_get_webmentions(const httplib::Request &request, httplib::Response &response) {
  SqliteConnection database(webmention_db_file_path);
  if (!open_database_or_send_error(database, response)) return;
  send_json(response, 200,
           list_webmentions_json(database.handle(), "approved", request.get_param_value("target")));
}

void handle_get_pending_webmentions(const httplib::Request &request, httplib::Response &response) {
  SqliteConnection database(webmention_db_file_path);
  if (!open_database_or_send_error(database, response)) return;
  send_json(response, 200, list_webmentions_json(database.handle(), "pending", ""));
}

void handle_set_webmention_status(const httplib::Request &request, httplib::Response &response,
                               const std::string &new_status) {
  std::optional<sqlite3_int64> mention_id = get_id_param_or_send_not_found(request, response);
  if (!mention_id) return;

  SqliteConnection database(webmention_db_file_path);
  if (!open_database_or_send_error(database, response)) return;
  response.status = set_webmention_status(database.handle(), *mention_id, new_status) ? 200 : 404;
}

bool init_webmention_db() {
  SqliteConnection database(webmention_db_file_path);
  const char *create_table_sql =
    "CREATE TABLE IF NOT EXISTS webmention_log ("
    "  id           INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  source       TEXT NOT NULL,"
    "  target       TEXT NOT NULL,"
    "  type         TEXT NOT NULL DEFAULT 'mention',"
    "  author_name  TEXT,"
    "  author_url   TEXT,"
    "  author_photo TEXT,"
    "  content      TEXT,"
    "  status       TEXT NOT NULL DEFAULT 'pending',"
    "  ip_hash      TEXT NOT NULL,"
    "  created_at   TEXT NOT NULL DEFAULT (datetime('now')),"
    "  UNIQUE(source, target)"
    ");";
  const char *create_index_sql =
    "CREATE INDEX IF NOT EXISTS idx_webmention_target_status ON webmention_log(target, status);";
  return database.is_open() && execute_sql(database.handle(), create_table_sql) &&
         execute_sql(database.handle(), create_index_sql);
}

void register_webmention_routes(httplib::Server &server) {
  server.Post("/api/webmention", handle_post_webmention);
  server.Get("/api/webmentions", handle_get_webmentions);
  server.Get("/api/webmentions/pending", require_admin(handle_get_pending_webmentions));
  server.Post("/api/webmentions/:id/approve",
              require_admin([](const httplib::Request &request, httplib::Response &response) {
                handle_set_webmention_status(request, response, "approved");
              }));
  server.Post("/api/webmentions/:id/reject",
              require_admin([](const httplib::Request &request, httplib::Response &response) {
                handle_set_webmention_status(request, response, "rejected");
              }));
}

// ---------- server ----------

int main() {
  if (!(init_reactions_db() && init_messages_db() && init_webmention_db())) {
    std::cerr << "lorekeeper: could not set up the databases, check the db paths and permissions\n";
    return 1;
  }
  if (admin_token.empty()) {
    std::cerr << "lorekeeper: LOREKEEPER_ADMIN_TOKEN is not set, every admin route will answer 403\n";
  }

  httplib::Server server;
  server.set_payload_max_length(max_request_body_bytes);

  server.Get("/health", [](const httplib::Request &, httplib::Response &response) {
    response.set_content("ok", "text/plain");
  });

  register_reaction_routes(server);
  register_message_routes(server);
  register_webmention_routes(server);

  if (!server.listen(bind_address, server_port_number)) {
    std::cerr << "lorekeeper: could not listen on " << bind_address << ":" << server_port_number << "\n";
    return 1;
  }
}
