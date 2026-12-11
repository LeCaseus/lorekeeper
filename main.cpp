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
#include <thread>
#include <unordered_map>
#include <unordered_set>

// ---------- configuration ----------

std::string
  env_value_or_default(const char        *env_var_name,
                       const std::string &fallback_value) {
  const char *found_value = std::getenv(env_var_name);
  return found_value ? std::string(found_value)
                     : fallback_value;
}

const std::string reactions_db_file_path =
  env_value_or_default("LOREKEEPER_REACTIONS_DB",
                       "/data/reactions.db");
// The env var and filename keep the old "guestbook" name so
// the existing deployment and volume mount keep working
const std::string messages_db_file_path =
  env_value_or_default("LOREKEEPER_GUESTBOOK_DB",
                       "/data/guestbook.db");
const std::string webmention_db_file_path =
  env_value_or_default("LOREKEEPER_WEBMENTION_DB",
                       "/data/webmention.db");
const std::string site_base_url = env_value_or_default(
  "LOREKEEPER_SITE_BASE_URL", "https://cheztervargas.com");
const std::string bind_address = env_value_or_default(
  "LOREKEEPER_BIND_ADDRESS", "0.0.0.0");
const std::string admin_token =
  env_value_or_default("LOREKEEPER_ADMIN_TOKEN", "");
const std::string ip_hash_secret =
  env_value_or_default("LOREKEEPER_IP_HASH_SECRET", "");
// Switch to 0 to turn off
const bool message_token_required =
  env_value_or_default("LOREKEEPER_REQUIRE_MESSAGE_TOKEN",
                       "1") == "1" &&
  !ip_hash_secret.empty();
const int server_port_number = std::stoi(
  env_value_or_default("LOREKEEPER_PORT", "3050"));
const std::string guestbook_page           = "guestbook";
const std::string blog_page_prefix         = "blog/";
const std::string notes_page_prefix        = "notes/";
const std::string photos_page_prefix       = "photos/";
const std::string message_honeypot_field   = "fax";
const size_t      max_page_length          = 120;
const size_t      max_name_length          = 80;
const size_t      max_website_length       = 200;
const size_t      max_message_length       = 1000;
const size_t      max_url_length           = 2048;
const size_t      max_request_body_bytes   = 16 * 1024;
const size_t      max_fetched_page_bytes   = 512 * 1024;
const int         max_fetch_seconds        = 10;
const int         max_messages_per_hour    = 5;
const int         max_webmentions_per_hour = 10;
const int         max_queued_webmentions   = 50;
const int         max_mentions_per_host_per_day       = 5;
const int         webmention_requeue_cooldown_minutes = 5;
const int webmention_worker_idle_milliseconds = 2000;
const int min_message_submit_seconds          = 3;
const int max_message_token_age_seconds       = 3600;
const int author_reaction_count               = 1;
const int sqlite_busy_timeout_milliseconds    = 5000;

// ---------- shared helpers: text and validation ----------

std::string trim_whitespace(const std::string &input_text) {
  size_t first_non_space =
    input_text.find_first_not_of(" \t\r\n");
  if (first_non_space == std::string::npos) { return ""; }
  size_t last_non_space =
    input_text.find_last_not_of(" \t\r\n");
  return input_text.substr(
    first_non_space, last_non_space - first_non_space + 1);
}

std::string to_lowercase(const std::string &input_text) {
  std::string lowercased = input_text;
  std::transform(lowercased.begin(), lowercased.end(),
                 lowercased.begin(),
                 [](unsigned char character) {
                   return std::tolower(character);
                 });
  return lowercased;
}

bool has_prefix(const std::string &text,
                const std::string &prefix) {
  return text.compare(0, prefix.size(), prefix) == 0;
}

bool is_valid_slug(const std::string &candidate_slug) {
  return !candidate_slug.empty() &&
         std::all_of(candidate_slug.begin(),
                     candidate_slug.end(),
                     [](unsigned char character) {
                       return std::isalnum(character) ||
                              character == '-';
                     });
}

bool is_valid_id(const std::string &candidate_id_text) {
  const size_t max_id_digits = 18;
  return !candidate_id_text.empty() &&
         candidate_id_text.size() <= max_id_digits &&
         std::all_of(candidate_id_text.begin(),
                     candidate_id_text.end(),
                     [](unsigned char character) {
                       return std::isdigit(character);
                     });
}

bool is_valid_page(const std::string &candidate_page) {
  if (candidate_page.size() > max_page_length) {
    return false;
  }
  if (candidate_page == guestbook_page) { return true; }
  if (has_prefix(candidate_page, blog_page_prefix)) {
    return is_valid_slug(
      candidate_page.substr(blog_page_prefix.size()));
  }
  if (has_prefix(candidate_page, notes_page_prefix)) {
    return is_valid_id(
      candidate_page.substr(notes_page_prefix.size()));
  }
  if (has_prefix(candidate_page, photos_page_prefix)) {
    return is_valid_slug(
      candidate_page.substr(photos_page_prefix.size()));
  }
  return false;
}

bool is_url_on_this_site(const std::string &url) {
  return url == site_base_url ||
         has_prefix(url, site_base_url + "/");
}

bool is_https_url(const std::string &url) {
  return has_prefix(url, "https://");
}

// A sender may write the same page with or without a
// trailing slash
std::string alternate_trailing_slash_spelling(
  const std::string &url) {
  bool has_trailing_slash =
    !url.empty() && url.back() == '/';
  return has_trailing_slash ? url.substr(0, url.size() - 1)
                            : url + "/";
}

// Deliberately crude: any "://" or "www." counts as a link
bool contains_link_text(const std::string &text) {
  std::string lowercased_text = to_lowercase(text);
  return lowercased_text.find("://") != std::string::npos ||
         lowercased_text.find("www.") != std::string::npos;
}

// ---------- shared helpers: visitor identity ----------

std::string to_hex_string(const unsigned char *bytes,
                          unsigned int         length) {
  std::stringstream hex_text;
  for (unsigned int i = 0; i < length; i++) {
    hex_text << std::hex << std::setw(2)
             << std::setfill('0')
             << static_cast<int>(bytes[i]);
  }
  return hex_text.str();
}

// Plain SHA-256 until LOREKEEPER_IP_HASH_SECRET is set.
// Setting or changing the secret changes every hash, so
// stored hashes stop matching their visitors
std::string hash_ip_address(const std::string &ip_address) {
  unsigned char digest_bytes[EVP_MAX_MD_SIZE];
  unsigned int  digest_length = 0;
  const auto   *ip_bytes =
    reinterpret_cast<const unsigned char *>(
      ip_address.data());

  if (ip_hash_secret.empty()) {
    EVP_Digest(ip_bytes, ip_address.size(), digest_bytes,
               &digest_length, EVP_sha256(), nullptr);
  } else {
    HMAC(EVP_sha256(), ip_hash_secret.data(),
         static_cast<int>(ip_hash_secret.size()), ip_bytes,
         ip_address.size(), digest_bytes, &digest_length);
  }

  return to_hex_string(digest_bytes, digest_length);
}

// X-Real-IP is only trustworthy while Caddy sets it and
// this port is not reachable except through Caddy
std::string
  get_visitor_ip_hash(const httplib::Request &request) {
  std::string forwarded_ip_address =
    request.get_header_value("X-Real-IP");
  in6_addr address_buffer;
  bool     is_valid_ip_address =
    inet_pton(AF_INET, forwarded_ip_address.c_str(),
              &address_buffer) == 1 ||
    inet_pton(AF_INET6, forwarded_ip_address.c_str(),
              &address_buffer) == 1;
  return hash_ip_address(is_valid_ip_address
                           ? forwarded_ip_address
                           : request.remote_addr);
}

// ---------- shared helpers: json responses and request
// params ----------

std::string
  get_string_field(const json        &json_object,
                   const std::string &field_name,
                   const std::string &fallback_value) {
  auto found_field = json_object.find(field_name);
  if (found_field == json_object.end() ||
      !found_field->is_string()) {
    return fallback_value;
  }
  return found_field->get<std::string>();
}

// replace keeps invalid UTF-8 from scraped pages from
// throwing when a list is serialized
void send_json(httplib::Response &response, int status_code,
               const json &body) {
  response.status = status_code;
  response.set_content(
    body.dump(-1, ' ', false,
              json::error_handler_t::replace),
    "application/json");
}

void send_message_error(httplib::Response &response,
                        int                status_code,
                        const std::string &error_text) {
  send_json(response, status_code,
            json{
              {"message", error_text}
  });
}

std::optional<std::string> get_slug_param_or_send_not_found(
  const httplib::Request &request,
  httplib::Response      &response) {
  std::string post_slug = request.path_params.at("slug");
  if (is_valid_slug(post_slug)) { return post_slug; }

  response.status = 404;
  response.set_content("not found", "text/plain");
  return std::nullopt;
}

std::optional<sqlite3_int64> get_id_param_or_send_not_found(
  const httplib::Request &request,
  httplib::Response      &response) {
  std::string id_text = request.path_params.at("id");
  if (is_valid_id(id_text)) { return std::stoll(id_text); }

  response.status = 404;
  return std::nullopt;
}

// ---------- shared helpers: admin routes ----------

// Caddy adds X-Admin-Token after basic_auth passes, so an
// admin route Caddy forgot to gate is still refused here
httplib::Server::Handler
  require_admin(httplib::Server::Handler admin_handler) {
  return [admin_handler](const httplib::Request &request,
                         httplib::Response      &response) {
    std::string sent_token =
      request.get_header_value("X-Admin-Token");
    bool is_admin =
      !admin_token.empty() &&
      sent_token.size() == admin_token.size() &&
      CRYPTO_memcmp(sent_token.data(), admin_token.data(),
                    admin_token.size()) == 0;
    if (!is_admin) {
      send_json(response, 403,
                json{
                  {"error", "forbidden"}
      });
      return;
    }
    admin_handler(request, response);
  };
}

// ---------- shared helpers: sqlite ----------

bool execute_sql(sqlite3    *database_handle,
                 const char *sql_text) {
  return sqlite3_exec(database_handle, sql_text, nullptr,
                      nullptr, nullptr) == SQLITE_OK;
}

bool column_exists(sqlite3           *database_handle,
                   const std::string &table_name,
                   const std::string &column_name) {
  SqliteStatement table_info(database_handle,
                             "PRAGMA table_info(" +
                               table_name + ")");
  if (!table_info.is_prepared()) { return false; }

  while (table_info.step_row()) {
    if (table_info.column_text_or_null(1) == column_name) {
      return true;
    }
  }
  return false;
}

// CREATE TABLE IF NOT EXISTS never changes a table that is
// already there, so a new column needs this on startup
bool add_column_if_missing(
  sqlite3 *database_handle, const std::string &table_name,
  const std::string &column_name,
  const std::string &column_definition) {
  if (column_exists(database_handle, table_name,
                    column_name)) {
    return true;
  }
  std::string alter_sql = "ALTER TABLE " + table_name +
                          " ADD COLUMN " + column_name +
                          " " + column_definition;
  return execute_sql(database_handle, alter_sql.c_str());
}

bool open_database_or_send_error(
  const SqliteConnection &database,
  httplib::Response      &response) {
  if (database.is_open()) { return true; }
  send_json(response, 500,
            json{
              {"error", "db_open_failed"}
  });
  return false;
}

bool too_many_recent_submissions(
  sqlite3 *database_handle, const std::string &table_name,
  const std::string &visitor_ip_hash, int max_per_hour) {
  SqliteStatement statement(
    database_handle, "SELECT COUNT(*) FROM " + table_name +
                       " WHERE ip_hash = ? AND created_at "
                       "> datetime('now', '-1 hour')");
  if (!statement.is_prepared()) { return false; }

  statement.bind_text(1, visitor_ip_hash);
  return statement.step_row() &&
         statement.column_int(0) >= max_per_hour;
}

// ---------- reactions ----------

bool visitor_has_reacted(
  sqlite3 *database_handle, const std::string &post_slug,
  const std::string &visitor_ip_hash) {
  SqliteStatement statement(
    database_handle, "SELECT 1 FROM reaction_log WHERE "
                     "slug = ? AND ip_hash = ?");
  if (!statement.is_prepared()) { return false; }

  statement.bind_text(1, post_slug);
  statement.bind_text(2, visitor_ip_hash);
  return statement.step_row();
}

int count_approved_likes_for_post(
  const std::string &post_slug) {
  SqliteConnection database(webmention_db_file_path);
  if (!database.is_open()) { return 0; }

  std::string post_url =
    site_base_url + "/blog/" + post_slug + "/";
  SqliteStatement statement(
    database.handle(),
    "SELECT COUNT(*) FROM webmention_log "
    "WHERE type = 'like' AND status = 'approved' AND "
    "target IN (?, ?)");
  if (!statement.is_prepared()) { return 0; }

  statement.bind_text(1, post_url);
  statement.bind_text(
    2, alternate_trailing_slash_spelling(post_url));
  return statement.step_row() ? statement.column_int(0) : 0;
}

int count_reactions_for_post(sqlite3 *database_handle,
                             const std::string &post_slug) {
  SqliteStatement statement(
    database_handle,
    "SELECT COUNT(*) FROM reaction_log WHERE slug = ?");
  int visitor_reaction_count = 0;
  if (statement.is_prepared()) {
    statement.bind_text(1, post_slug);
    visitor_reaction_count =
      statement.step_row() ? statement.column_int(0) : 0;
  }
  return visitor_reaction_count + author_reaction_count +
         count_approved_likes_for_post(post_slug);
}

bool add_reaction(sqlite3           *database_handle,
                  const std::string &post_slug,
                  const std::string &visitor_ip_hash) {
  SqliteStatement statement(
    database_handle,
    "INSERT INTO reaction_log(slug, ip_hash, reacted_at) "
    "VALUES (?, ?, ?)");
  if (!statement.is_prepared()) { return false; }

  statement.bind_text(1, post_slug);
  statement.bind_text(2, visitor_ip_hash);
  statement.bind_int64(
    3, static_cast<sqlite3_int64>(std::time(nullptr)));
  return statement.execute();
}

bool remove_reaction(sqlite3           *database_handle,
                     const std::string &post_slug,
                     const std::string &visitor_ip_hash) {
  SqliteStatement statement(
    database_handle, "DELETE FROM reaction_log WHERE slug "
                     "= ? AND ip_hash = ?");
  if (!statement.is_prepared()) { return false; }

  statement.bind_text(1, post_slug);
  statement.bind_text(2, visitor_ip_hash);
  return statement.execute();
}

void send_reaction_state_response(
  httplib::Response &response, const std::string &post_slug,
  int reaction_count, bool visitor_has_reacted_now) {
  send_json(response, 200,
            json{
              {   "slug",               post_slug},
              {  "count",          reaction_count},
              {"reacted", visitor_has_reacted_now}
  });
}

void handle_get_reaction_state(
  const httplib::Request &request,
  httplib::Response      &response) {
  std::optional<std::string> post_slug =
    get_slug_param_or_send_not_found(request, response);
  if (!post_slug) { return; }

  SqliteConnection database(reactions_db_file_path);
  if (!open_database_or_send_error(database, response)) {
    return;
  }

  bool visitor_has_reacted_now =
    visitor_has_reacted(database.handle(), *post_slug,
                        get_visitor_ip_hash(request));
  int reaction_count =
    count_reactions_for_post(database.handle(), *post_slug);
  send_reaction_state_response(response, *post_slug,
                               reaction_count,
                               visitor_has_reacted_now);
}

void handle_toggle_reaction(const httplib::Request &request,
                            httplib::Response &response) {
  std::optional<std::string> post_slug =
    get_slug_param_or_send_not_found(request, response);
  if (!post_slug) { return; }

  std::string visitor_ip_hash =
    get_visitor_ip_hash(request);

  SqliteConnection database(reactions_db_file_path);
  if (!open_database_or_send_error(database, response)) {
    return;
  }

  if (!execute_sql(database.handle(), "BEGIN IMMEDIATE;")) {
    send_json(response, 503,
              json{
                {"error", "db_busy"}
    });
    return;
  }

  bool visitor_has_reacted_now = !visitor_has_reacted(
    database.handle(), *post_slug, visitor_ip_hash);
  bool saved =
    visitor_has_reacted_now
      ? add_reaction(database.handle(), *post_slug,
                     visitor_ip_hash)
      : remove_reaction(database.handle(), *post_slug,
                        visitor_ip_hash);
  bool finished = execute_sql(
    database.handle(), saved ? "COMMIT;" : "ROLLBACK;");
  if (!saved || !finished) {
    send_json(response, 500,
              json{
                {"error", "db_write_failed"}
    });
    return;
  }

  int reaction_count =
    count_reactions_for_post(database.handle(), *post_slug);
  send_reaction_state_response(response, *post_slug,
                               reaction_count,
                               visitor_has_reacted_now);
}

bool init_reactions_db() {
  SqliteConnection database(reactions_db_file_path);
  const char      *create_table_sql =
    "CREATE TABLE IF NOT EXISTS reaction_log ("
    "  slug       TEXT NOT NULL,"
    "  ip_hash    TEXT NOT NULL,"
    "  reacted_at INTEGER NOT NULL,"
    "  PRIMARY KEY (slug, ip_hash)"
    ");";
  return database.is_open() &&
         execute_sql(database.handle(), create_table_sql);
}

void register_reaction_routes(httplib::Server &server) {
  server.Get("/api/reactions/:slug",
             handle_get_reaction_state);
  server.Post("/api/reactions/:slug",
              handle_toggle_reaction);
}

// ---------- messages (guestbook and comments) ----------

std::string
  read_reply_text(const std::string &request_body) {
  json parsed_body =
    json::parse(request_body, nullptr, false);
  if (!parsed_body.is_object()) { return ""; }
  return trim_whitespace(
    get_string_field(parsed_body, "reply_message"));
}

// Browsers always send Origin on a cross-site POST, so this
// stops other sites' forms. A script can forge the header,
// so it is not a spam defence on its own
bool is_allowed_origin(const httplib::Request &request) {
  std::string origin = request.get_header_value("Origin");
  return origin.empty() || origin == site_base_url;
}

// The token is the time it was issued plus an HMAC of that
// time and the visitor, so the server can tell how long the
// form was open without storing anything
std::string
  sign_message_token(const std::string &issued_at_text,
                     const std::string &visitor_ip_hash) {
  std::string signed_text =
    "message-token:" + issued_at_text + ":" +
    visitor_ip_hash;
  unsigned char digest_bytes[EVP_MAX_MD_SIZE];
  unsigned int  digest_length = 0;
  HMAC(EVP_sha256(), ip_hash_secret.data(),
       static_cast<int>(ip_hash_secret.size()),
       reinterpret_cast<const unsigned char *>(
         signed_text.data()),
       signed_text.size(), digest_bytes, &digest_length);
  return to_hex_string(digest_bytes, digest_length);
}

std::string
  make_message_token(const std::string &visitor_ip_hash) {
  std::string issued_at_text =
    std::to_string(std::time(nullptr));
  return issued_at_text + "." +
         sign_message_token(issued_at_text,
                            visitor_ip_hash);
}

bool is_message_token_valid(
  const std::string &token,
  const std::string &visitor_ip_hash) {
  size_t separator_position = token.find('.');
  if (separator_position == std::string::npos) {
    return false;
  }

  std::string issued_at_text =
    token.substr(0, separator_position);
  std::string sent_signature =
    token.substr(separator_position + 1);
  if (!is_valid_id(issued_at_text)) { return false; }

  std::string expected_signature =
    sign_message_token(issued_at_text, visitor_ip_hash);
  bool signature_matches =
    sent_signature.size() == expected_signature.size() &&
    CRYPTO_memcmp(sent_signature.data(),
                  expected_signature.data(),
                  expected_signature.size()) == 0;
  if (!signature_matches) { return false; }

  long long age_seconds =
    static_cast<long long>(std::time(nullptr)) -
    std::stoll(issued_at_text);
  return age_seconds >= min_message_submit_seconds &&
         age_seconds <= max_message_token_age_seconds;
}

bool message_text_seen_recently(
  sqlite3           *database_handle,
  const std::string &message_text) {
  SqliteStatement statement(
    database_handle,
    "SELECT COUNT(*) FROM messages WHERE message = ? AND "
    "created_at > datetime('now', '-1 day')");
  if (!statement.is_prepared()) { return false; }

  statement.bind_text(1, message_text);
  return statement.step_row() &&
         statement.column_int(0) > 0;
}

// An empty string means nothing looked wrong. The checks
// are meant to catch obvious spam, anything else is
// published
std::string find_message_spam_reason(
  sqlite3 *database_handle, const std::string &name,
  const std::string &website,
  const std::string &message_text) {
  if (contains_link_text(message_text)) {
    return "link in message";
  }
  if (contains_link_text(name)) { return "link in name"; }

  std::string lowercased_website = to_lowercase(website);
  bool        website_is_link =
    has_prefix(lowercased_website, "http://") ||
    has_prefix(lowercased_website, "https://");
  if (!website.empty() && !website_is_link) {
    return "website is not an http(s) link";
  }
  if (message_text_seen_recently(database_handle,
                                 message_text)) {
    return "duplicate message";
  }
  return "";
}

sqlite3_int64 insert_message(
  sqlite3 *database_handle, const std::string &name,
  const std::string &website,
  const std::string &message_text, const std::string &page,
  const std::string &visitor_ip_hash,
  const std::string &status,
  const std::string &flag_reason) {
  SqliteStatement statement(
    database_handle,
    "INSERT INTO messages (name, website, message, "
    "ip_hash, page, status, flag_reason) "
    "VALUES (?, ?, ?, ?, ?, ?, ?)");
  if (!statement.is_prepared()) { return 0; }

  statement.bind_optional_text(1, name);
  statement.bind_optional_text(2, website);
  statement.bind_text(3, message_text);
  statement.bind_text(4, visitor_ip_hash);
  statement.bind_text(5, page);
  statement.bind_text(6, status);
  statement.bind_optional_text(7, flag_reason);
  return statement.execute()
         ? sqlite3_last_insert_rowid(database_handle)
         : 0;
}

json list_messages_json(sqlite3           *database_handle,
                        const std::string &status_filter,
                        bool include_private_fields,
                        const std::string &page_filter) {
  json messages_json   = json::array();
  bool has_page_filter = !page_filter.empty();

  std::string sql_query =
    "SELECT id, name, website, email, message, "
    "reply_message, ip_hash, created_at, page, flag_reason "
    "FROM messages WHERE status = ?";
  if (has_page_filter) { sql_query += " AND page = ?"; }
  sql_query += " ORDER BY created_at DESC";

  SqliteStatement statement(database_handle, sql_query);
  if (!statement.is_prepared()) { return messages_json; }

  statement.bind_text(1, status_filter);
  if (has_page_filter) {
    statement.bind_text(2, page_filter);
  }

  while (statement.step_row()) {
    json message;
    message["id"]      = statement.column_int64(0);
    message["name"]    = statement.column_text_or_null(1);
    message["website"] = statement.column_text_or_null(2);
    message["message"] = statement.column_text_or_null(4);
    message["reply_message"] =
      statement.column_text_or_null(5);
    message["created_at"] =
      statement.column_text_or_null(7);
    message["page"] = statement.column_text_or_null(8);
    if (include_private_fields) {
      message["email"]   = statement.column_text_or_null(3);
      message["ip_hash"] = statement.column_text_or_null(6);
      message["flag_reason"] =
        statement.column_text_or_null(9);
    }
    messages_json.push_back(message);
  }
  return messages_json;
}

bool approve_message(sqlite3           *database_handle,
                     sqlite3_int64      message_id,
                     const std::string &reply_text) {
  bool            has_reply = !reply_text.empty();
  SqliteStatement statement(
    database_handle,
    has_reply ? "UPDATE messages SET status = 'approved', "
                "reply_message = ?, replied_at = "
                "datetime('now') WHERE id = ?"
              : "UPDATE messages SET status = 'approved' "
                "WHERE id = ?");
  if (!statement.is_prepared()) { return false; }

  if (has_reply) { statement.bind_text(1, reply_text); }
  statement.bind_int64(has_reply ? 2 : 1, message_id);
  return statement.execute_and_check_any_row_changed();
}

bool reject_message(sqlite3      *database_handle,
                    sqlite3_int64 message_id) {
  SqliteStatement statement(
    database_handle, "DELETE FROM messages WHERE id = ?");
  if (!statement.is_prepared()) { return false; }

  statement.bind_int64(1, message_id);
  return statement.execute_and_check_any_row_changed();
}

bool reply_to_message(sqlite3           *database_handle,
                      sqlite3_int64      message_id,
                      const std::string &reply_text) {
  SqliteStatement statement(
    database_handle,
    "UPDATE messages SET reply_message = ?, replied_at = "
    "datetime('now') "
    "WHERE id = ? AND status = 'approved'");
  if (!statement.is_prepared()) { return false; }

  statement.bind_text(1, reply_text);
  statement.bind_int64(2, message_id);
  return statement.execute_and_check_any_row_changed();
}

// An empty token means the secret is not set, so the form
// has nothing to send and the server has nothing to check
void handle_get_message_token(
  const httplib::Request &request,
  httplib::Response      &response) {
  response.set_header("Cache-Control", "no-store");
  std::string token =
    ip_hash_secret.empty()
      ? ""
      : make_message_token(get_visitor_ip_hash(request));
  send_json(response, 200,
            json{
              {"token", token}
  });
}

void handle_post_message(const httplib::Request &request,
                         httplib::Response      &response) {
  if (!is_allowed_origin(request)) {
    send_message_error(response, 403,
                       "request not allowed.");
    return;
  }

  json submitted_message =
    json::parse(request.body, nullptr, false);
  if (!submitted_message.is_object()) {
    send_message_error(response, 400,
                       "invalid request body");
    return;
  }

  std::string message_text = trim_whitespace(
    get_string_field(submitted_message, "message"));
  if (message_text.empty()) {
    send_message_error(response, 400,
                       "message can't be empty.");
    return;
  }
  if (message_text.size() > max_message_length) {
    send_message_error(response, 400,
                       "message is too long.");
    return;
  }

  std::string name = trim_whitespace(
    get_string_field(submitted_message, "name"));
  std::string website = trim_whitespace(
    get_string_field(submitted_message, "website"));
  if (name.size() > max_name_length ||
      website.size() > max_website_length) {
    send_message_error(response, 400,
                       "name or website is too long.");
    return;
  }

  std::string page = get_string_field(
    submitted_message, "page", guestbook_page);
  if (!is_valid_page(page)) {
    send_message_error(response, 400, "invalid page.");
    return;
  }

  // A hidden field a person never fills in. The bot gets
  // the same answer as a held message and nothing is stored
  if (!get_string_field(submitted_message,
                        message_honeypot_field)
         .empty()) {
    send_json(response, 201,
              json{
                {    "id",         0},
                {"status", "pending"}
    });
    return;
  }

  std::string visitor_ip_hash =
    get_visitor_ip_hash(request);
  if (message_token_required &&
      !is_message_token_valid(
        get_string_field(submitted_message, "token"),
        visitor_ip_hash)) {
    send_message_error(
      response, 400,
      "please reload the page and try again.");
    return;
  }

  SqliteConnection database(messages_db_file_path);
  if (!open_database_or_send_error(database, response)) {
    return;
  }

  if (too_many_recent_submissions(
        database.handle(), "messages", visitor_ip_hash,
        max_messages_per_hour)) {
    response.status = 429;
    return;
  }

  std::string flag_reason = find_message_spam_reason(
    database.handle(), name, website, message_text);
  std::string status =
    flag_reason.empty() ? "approved" : "pending";

  sqlite3_int64 new_message_id = insert_message(
    database.handle(), name, website, message_text, page,
    visitor_ip_hash, status, flag_reason);
  if (new_message_id == 0) {
    send_json(response, 500,
              json{
                {"error", "db_write_failed"}
    });
    return;
  }
  send_json(response, 201,
            json{
              {    "id", new_message_id},
              {"status",         status}
  });
}

void handle_get_messages(const httplib::Request &request,
                         httplib::Response      &response) {
  std::string page_filter =
    request.has_param("page")
      ? request.get_param_value("page")
      : guestbook_page;
  if (!is_valid_page(page_filter)) {
    response.status = 400;
    return;
  }

  SqliteConnection database(messages_db_file_path);
  if (!open_database_or_send_error(database, response)) {
    return;
  }
  send_json(response, 200,
            list_messages_json(database.handle(),
                               "approved", false,
                               page_filter));
}

// The newest published messages across every page, so one
// can be found and replied to. Admin only, since it carries
// the private fields too
void handle_get_recent_messages(
  const httplib::Request &request,
  httplib::Response      &response) {
  const size_t default_limit = 20;
  const size_t max_limit     = 100;
  std::string limit_text = request.get_param_value("limit");
  size_t      limit =
    is_valid_id(limit_text)
      ? std::min<size_t>(std::stoull(limit_text), max_limit)
      : default_limit;

  SqliteConnection database(messages_db_file_path);
  if (!open_database_or_send_error(database, response)) {
    return;
  }

  json published_messages = list_messages_json(
    database.handle(), "approved", true, "");
  json newest_messages = json::array();
  for (const json &message : published_messages) {
    if (newest_messages.size() >= limit) { break; }
    newest_messages.push_back(message);
  }
  send_json(response, 200, newest_messages);
}

void handle_get_pending_messages(
  const httplib::Request &request,
  httplib::Response      &response) {
  SqliteConnection database(messages_db_file_path);
  if (!open_database_or_send_error(database, response)) {
    return;
  }
  send_json(response, 200,
            list_messages_json(database.handle(), "pending",
                               true, ""));
}

void handle_approve_message(const httplib::Request &request,
                            httplib::Response &response) {
  std::optional<sqlite3_int64> message_id =
    get_id_param_or_send_not_found(request, response);
  if (!message_id) { return; }

  SqliteConnection database(messages_db_file_path);
  if (!open_database_or_send_error(database, response)) {
    return;
  }
  response.status =
    approve_message(database.handle(), *message_id,
                    read_reply_text(request.body))
      ? 200
      : 404;
}

void handle_reject_message(const httplib::Request &request,
                           httplib::Response &response) {
  std::optional<sqlite3_int64> message_id =
    get_id_param_or_send_not_found(request, response);
  if (!message_id) { return; }

  SqliteConnection database(messages_db_file_path);
  if (!open_database_or_send_error(database, response)) {
    return;
  }
  response.status =
    reject_message(database.handle(), *message_id) ? 200
                                                   : 404;
}

void handle_reply_to_message(
  const httplib::Request &request,
  httplib::Response      &response) {
  std::optional<sqlite3_int64> message_id =
    get_id_param_or_send_not_found(request, response);
  if (!message_id) { return; }

  std::string reply_text = read_reply_text(request.body);
  if (reply_text.empty()) {
    send_message_error(response, 400,
                       "reply_message can't be empty.");
    return;
  }

  SqliteConnection database(messages_db_file_path);
  if (!open_database_or_send_error(database, response)) {
    return;
  }
  response.status =
    reply_to_message(database.handle(), *message_id,
                     reply_text)
      ? 200
      : 404;
}

bool init_messages_db() {
  SqliteConnection database(messages_db_file_path);
  const char      *create_table_sql =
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
    "  flag_reason   TEXT,"
    "  created_at    TEXT NOT NULL DEFAULT "
    "(datetime('now'))"
    ");";
  const char *create_index_sql =
    "CREATE INDEX IF NOT EXISTS idx_messages_ip_created ON "
    "messages(ip_hash, created_at);";
  return database.is_open() &&
         execute_sql(database.handle(), create_table_sql) &&
         execute_sql(database.handle(), create_index_sql) &&
         add_column_if_missing(database.handle(),
                               "messages", "flag_reason",
                               "TEXT");
}

void register_message_routes(httplib::Server &server) {
  server.Get("/api/messages/token",
             handle_get_message_token);
  server.Post("/api/messages", handle_post_message);
  server.Get("/api/messages", handle_get_messages);
  server.Get("/api/messages/pending",
             require_admin(handle_get_pending_messages));
  server.Get("/api/messages/recent",
             require_admin(handle_get_recent_messages));
  server.Post("/api/messages/:id/approve",
              require_admin(handle_approve_message));
  server.Post("/api/messages/:id/reject",
              require_admin(handle_reject_message));
  server.Post("/api/messages/:id/reply",
              require_admin(handle_reply_to_message));
}

// ---------- webmentions: fetching source pages safely
// ----------

ParsedUrl parse_url(const std::string &full_url) {
  ParsedUrl result;
  size_t    scheme_end = full_url.find("://");
  if (scheme_end == std::string::npos) { return result; }

  size_t host_start = scheme_end + 3;
  size_t path_start = full_url.find('/', host_start);
  bool   has_path   = path_start != std::string::npos;

  result.scheme = full_url.substr(0, scheme_end);
  result.host =
    has_path
      ? full_url.substr(host_start, path_start - host_start)
      : full_url.substr(host_start);
  result.path =
    has_path ? full_url.substr(path_start) : "/";
  result.parsed_ok = !result.host.empty();
  return result;
}

bool is_public_ipv4(uint32_t address) {
  uint8_t first_octet  = address >> 24;
  uint8_t second_octet = (address >> 16) & 0xff;
  uint8_t third_octet  = (address >> 8) & 0xff;

  if (first_octet == 0 || first_octet == 10 ||
      first_octet == 127 || first_octet >= 224) {
    return false;
  }
  if (first_octet == 100 && second_octet >= 64 &&
      second_octet <= 127) {
    return false;
  }
  if (first_octet == 169 && second_octet == 254) {
    return false;
  }
  if (first_octet == 172 && second_octet >= 16 &&
      second_octet <= 31) {
    return false;
  }
  if (first_octet == 192 && second_octet == 168) {
    return false;
  }
  if (first_octet == 192 && second_octet == 0 &&
      third_octet == 0) {
    return false;
  }
  if (first_octet == 198 &&
      (second_octet == 18 || second_octet == 19)) {
    return false;
  }
  return true;
}

uint32_t read_ipv4_from_bytes(const uint8_t *bytes) {
  return (uint32_t(bytes[0]) << 24) |
         (uint32_t(bytes[1]) << 16) |
         (uint32_t(bytes[2]) << 8) | bytes[3];
}

bool is_public_ipv6(const in6_addr &address) {
  const uint8_t *bytes = address.s6_addr;

  bool first_ten_bytes_zero =
    std::all_of(bytes, bytes + 10,
                [](uint8_t byte) { return byte == 0; });
  bool is_v4_mapped     = first_ten_bytes_zero &&
                          bytes[10] == 0xff &&
                          bytes[11] == 0xff;
  bool is_v4_compatible = first_ten_bytes_zero &&
                          bytes[10] == 0 && bytes[11] == 0;
  if (is_v4_mapped || is_v4_compatible) {
    return is_public_ipv4(read_ipv4_from_bytes(bytes + 12));
  }

  bool is_nat64 = bytes[0] == 0x00 && bytes[1] == 0x64 &&
                  bytes[2] == 0xff && bytes[3] == 0x9b;
  if (is_nat64) {
    return is_public_ipv4(read_ipv4_from_bytes(bytes + 12));
  }

  bool is_six_to_four =
    bytes[0] == 0x20 && bytes[1] == 0x02;
  if (is_six_to_four) {
    return is_public_ipv4(read_ipv4_from_bytes(bytes + 2));
  }

  if ((bytes[0] & 0xfe) == 0xfc) { return false; }
  if (bytes[0] == 0xfe || bytes[0] == 0xff) {
    return false;
  }
  if (bytes[0] == 0x20 && bytes[1] == 0x01 &&
      bytes[2] == 0x00 && bytes[3] == 0x00) {
    return false;
  }
  if (bytes[0] == 0x20 && bytes[1] == 0x01 &&
      bytes[2] == 0x0d && bytes[3] == 0xb8) {
    return false;
  }
  return true;
}

bool is_public_socket_address(const sockaddr &address) {
  if (address.sa_family == AF_INET) {
    const auto &ipv4_address =
      reinterpret_cast<const sockaddr_in &>(address);
    return is_public_ipv4(
      ntohl(ipv4_address.sin_addr.s_addr));
  }
  if (address.sa_family == AF_INET6) {
    return is_public_ipv6(
      reinterpret_cast<const sockaddr_in6 &>(address)
        .sin6_addr);
  }
  return false;
}

// Every resolved address must be public, so a host with one
// public and one private record is refused
std::optional<std::string>
  resolve_public_address(const std::string &host) {
  addrinfo hints{};
  hints.ai_family   = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;

  addrinfo *resolved_list = nullptr;
  if (getaddrinfo(host.c_str(), nullptr, &hints,
                  &resolved_list) != 0) {
    return std::nullopt;
  }

  std::optional<std::string> first_address;
  bool                       all_public = true;
  for (addrinfo *entry = resolved_list; entry;
       entry           = entry->ai_next) {
    if (!is_public_socket_address(*entry->ai_addr)) {
      all_public = false;
      break;
    }
    if (first_address) { continue; }

    char numeric_address[NI_MAXHOST];
    if (getnameinfo(entry->ai_addr, entry->ai_addrlen,
                    numeric_address,
                    sizeof(numeric_address), nullptr, 0,
                    NI_NUMERICHOST) == 0) {
      first_address = numeric_address;
    }
  }
  freeaddrinfo(resolved_list);
  return all_public ? first_address : std::nullopt;
}

std::optional<FetchTarget>
  parse_fetch_target(const std::string &full_url) {
  ParsedUrl parsed = parse_url(full_url);
  if (!parsed.parsed_ok) { return std::nullopt; }
  if (parsed.scheme != "http" && parsed.scheme != "https") {
    return std::nullopt;
  }
  if (parsed.host.find('@') != std::string::npos) {
    return std::nullopt;
  }

  FetchTarget target;
  target.scheme    = parsed.scheme;
  target.authority = parsed.host;
  target.path =
    parsed.path.substr(0, parsed.path.find('#'));

  bool   is_bracketed = parsed.host.front() == '[';
  size_t host_start   = is_bracketed ? 1 : 0;
  size_t host_end =
    parsed.host.find(is_bracketed ? ']' : ':', host_start);
  if (is_bracketed && host_end == std::string::npos) {
    return std::nullopt;
  }
  if (host_end == std::string::npos) {
    host_end = parsed.host.size();
  }
  target.host =
    parsed.host.substr(host_start, host_end - host_start);

  std::string after_host = parsed.host.substr(
    is_bracketed ? host_end + 1 : host_end);
  bool has_valid_port =
    after_host.empty() ||
    (after_host.size() > 1 && after_host.size() <= 6 &&
     after_host[0] == ':' &&
     std::all_of(after_host.begin() + 1, after_host.end(),
                 [](unsigned char character) {
                   return std::isdigit(character);
                 }));
  if (target.host.empty() || !has_valid_port) {
    return std::nullopt;
  }
  return target;
}

std::string
  resolve_redirect_location(const FetchTarget &current,
                            const std::string &location) {
  if (has_prefix(location, "http://") ||
      has_prefix(location, "https://")) {
    return location;
  }
  if (has_prefix(location, "//")) {
    return current.scheme + ":" + location;
  }
  if (has_prefix(location, "/")) {
    return current.scheme + "://" + current.authority +
           location;
  }
  return "";
}

// Redirects are followed by hand so every hop is checked,
// and the client is pinned to the checked address so a
// second DNS lookup cannot swap in a private one. One size
// cap and one deadline cover the whole chain. final_status
// tells the caller a page that is gone (404, 410) from one
// that could not be reached
std::optional<std::string>
  fetch_url_body(const std::string &start_url,
                 int               *final_status) {
  const int  max_redirects = 3;
  const auto fetch_deadline =
    std::chrono::steady_clock::now() +
    std::chrono::seconds(max_fetch_seconds);
  std::string current_url = start_url;
  if (final_status) { *final_status = 0; }

  for (int redirect_count = 0;
       redirect_count <= max_redirects; redirect_count++) {
    std::optional<FetchTarget> target =
      parse_fetch_target(current_url);
    if (!target) { return std::nullopt; }

    std::optional<std::string> public_address =
      resolve_public_address(target->host);
    if (!public_address) { return std::nullopt; }

    httplib::Client http_client(target->scheme + "://" +
                                target->authority);
    http_client.set_hostname_addr_map({
      {target->host, *public_address}
    });
    http_client.set_follow_location(false);
    http_client.set_connection_timeout(5);
    http_client.set_read_timeout(5);
    http_client.set_default_headers({
      {"User-Agent", "lorementions/1.0"}
    });
    http_client.set_hostname_addr_map({
      {target->host, *public_address}
    });

    std::string response_body;
    auto        fetch_result = http_client.Get(
      target->path,
      [&](const char *data, size_t data_length) {
        bool within_limits =
          response_body.size() + data_length <=
            max_fetched_page_bytes &&
          std::chrono::steady_clock::now() < fetch_deadline;
        if (within_limits) {
          response_body.append(data, data_length);
        }
        return within_limits;
      });
    if (!fetch_result) { return std::nullopt; }
    int status_code = fetch_result->status;
    if (final_status) { *final_status = status_code; }
    if (status_code == 200) { return response_body; }

    bool is_redirect =
      status_code == 301 || status_code == 302 ||
      status_code == 303 || status_code == 307 ||
      status_code == 308;
    if (!is_redirect) { return std::nullopt; }

    current_url = resolve_redirect_location(
      *target, fetch_result->get_header_value("Location"));
  }
  return std::nullopt;
}

// ---------- webmentions: reading source pages ----------

// Matches only an attribute value equal to the whole URL,
// so a link to /blog/foo/bar/ does not count as one to
// /blog/foo/
size_t
  find_link_to_target(const std::string &source_page_html,
                      const std::string &target_url) {
  size_t double_quoted_position =
    source_page_html.find("\"" + target_url + "\"");
  size_t single_quoted_position =
    source_page_html.find("'" + target_url + "'");
  return std::min(double_quoted_position,
                  single_quoted_position);
}

// NOTE: For edge cases where a link may carry several
// relationship classes, the highest priority wins: reply,
// then repost, then like
const std::pair<const char *, const char *>
  relationship_classes[] = {
    {"u-in-reply-to",  "reply"},
    {  "u-repost-of", "repost"},
    {    "u-like-of",   "like"}
};

std::string read_class_value_of_link_tag(
  const std::string &source_page_html,
  size_t             link_position) {
  size_t tag_start_position =
    source_page_html.rfind('<', link_position);
  size_t tag_end_position =
    source_page_html.find('>', link_position);
  if (tag_start_position == std::string::npos ||
      tag_end_position == std::string::npos) {
    return "";
  }

  std::string link_tag = source_page_html.substr(
    tag_start_position,
    tag_end_position - tag_start_position);
  const std::string attribute_name = " class=";
  size_t attribute_position = link_tag.find(attribute_name);
  if (attribute_position == std::string::npos) {
    return "";
  }

  size_t quote_position =
    attribute_position + attribute_name.size();
  char   quote = quote_position < link_tag.size()
                 ? link_tag[quote_position]
                 : '\0';
  size_t value_end =
    (quote == '"' || quote == '\'')
      ? link_tag.find(quote, quote_position + 1)
      : std::string::npos;
  if (value_end == std::string::npos) { return ""; }
  return link_tag.substr(quote_position + 1,
                         value_end - quote_position - 1);
}

// Reads the link's own class first. A wrapper such as <span
// class="u-in-reply-to"><a ...> is only caught by the 500
// characters before the link, which is a guess and can pick
// up a neighbouring link's class

std::string classify_mention_relationship_type(
  const std::string &source_page_html,
  size_t             link_position) {
  std::string link_class_value =
    read_class_value_of_link_tag(source_page_html,
                                 link_position);
  for (const auto &[class_name, relationship_type] :
       relationship_classes) {
    if (class_value_has_all_classes(link_class_value,
                                    {class_name})) {
      return relationship_type;
    }
  }

  size_t window_start_position =
    link_position > 500 ? link_position - 500 : 0;
  std::string preceding_html_window =
    source_page_html.substr(window_start_position,
                            link_position -
                              window_start_position);

  for (const auto &[class_name, relationship_type] :
       relationship_classes) {
    if (preceding_html_window.find(class_name) !=
        std::string::npos) {
      return relationship_type;
    }
  }
  return "mention";
}

void append_utf8(std::string &output_text,
                 uint32_t     code_point) {
  if (code_point < 0x80) {
    output_text += static_cast<char>(code_point);
    return;
  }
  if (code_point < 0x800) {
    output_text +=
      static_cast<char>(0xC0 | (code_point >> 6));
    output_text +=
      static_cast<char>(0x80 | (code_point & 0x3F));
    return;
  }
  if (code_point < 0x10000) {
    output_text +=
      static_cast<char>(0xE0 | (code_point >> 12));
    output_text +=
      static_cast<char>(0x80 | ((code_point >> 6) & 0x3F));
    output_text +=
      static_cast<char>(0x80 | (code_point & 0x3F));
    return;
  }
  output_text +=
    static_cast<char>(0xF0 | (code_point >> 18));
  output_text +=
    static_cast<char>(0x80 | ((code_point >> 12) & 0x3F));
  output_text +=
    static_cast<char>(0x80 | ((code_point >> 6) & 0x3F));
  output_text +=
    static_cast<char>(0x80 | (code_point & 0x3F));
}

std::string
  decode_html_entities(const std::string &input_text) {
  static const std::unordered_map<std::string, std::string>
    named_entities = {
      {   "amp",            "&"},
      {    "lt",            "<"},
      {    "gt",            ">"},
      {  "quot",           "\""},
      {  "apos",            "'"},
      {  "nbsp",            " "},
      { "lsquo", "\xE2\x80\x98"},
      { "rsquo", "\xE2\x80\x99"},
      { "ldquo", "\xE2\x80\x9C"},
      { "rdquo", "\xE2\x80\x9D"},
      { "ndash", "\xE2\x80\x93"},
      { "mdash", "\xE2\x80\x94"},
      {"hellip", "\xE2\x80\xA6"}
  };

  std::string decoded_text;
  decoded_text.reserve(input_text.size());
  size_t position = 0;
  while (position < input_text.size()) {
    size_t semicolon_position =
      input_text.find(';', position);
    if (input_text[position] != '&' ||
        semicolon_position == std::string::npos ||
        semicolon_position - position > 10) {
      decoded_text += input_text[position++];
      continue;
    }

    std::string entity_name = input_text.substr(
      position + 1, semicolon_position - position - 1);

    if (!entity_name.empty() && entity_name[0] == '#') {
      bool is_hex =
        entity_name.size() > 1 &&
        (entity_name[1] == 'x' || entity_name[1] == 'X');
      std::string digits =
        entity_name.substr(is_hex ? 2 : 1);
      char         *parse_end  = nullptr;
      unsigned long code_point = std::strtoul(
        digits.c_str(), &parse_end, is_hex ? 16 : 10);
      if (!digits.empty() && *parse_end == '\0' &&
          code_point > 0 && code_point <= 0x10FFFF &&
          (code_point < 0xD800 || code_point > 0xDFFF)) {
        append_utf8(decoded_text,
                    static_cast<uint32_t>(code_point));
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

bool class_value_has_all_classes(
  const std::string              &class_value,
  const std::vector<std::string> &required_classes) {
  std::istringstream              class_stream(class_value);
  std::unordered_set<std::string> present_classes;
  std::string                     class_name;
  while (class_stream >> class_name) {
    present_classes.insert(class_name);
  }

  return std::all_of(
    required_classes.begin(), required_classes.end(),
    [&](const std::string &required_class) {
      return present_classes.count(required_class) > 0;
    });
}

// Scans by hand because std::regex overflows the stack on a
// long attribute value in an untrusted page. Returns the
// position of the first class="..." or class='...'
// attribute that lists every required class
size_t find_class_attribute_with_classes(
  const std::string              &html,
  const std::vector<std::string> &required_classes,
  size_t                          search_start) {
  return find_attribute_with_tokens(
    html, "class=", required_classes, search_start);
}

// attribute_name includes the equals sign, so "class=" or
// "rel="
size_t find_attribute_with_tokens(
  const std::string              &html,
  const std::string              &attribute_name,
  const std::vector<std::string> &required_tokens,
  size_t                          search_start) {
  size_t position = html.find(attribute_name, search_start);
  while (position != std::string::npos) {
    size_t quote_position =
      position + attribute_name.size();
    char   quote = html[quote_position];
    size_t value_end =
      (quote == '"' || quote == '\'')
        ? html.find(quote, quote_position + 1)
        : std::string::npos;
    if (value_end == std::string::npos) {
      position = html.find(attribute_name, quote_position);
      continue;
    }

    std::string class_value = html.substr(
      quote_position + 1, value_end - quote_position - 1);
    if (class_value_has_all_classes(class_value,
                                    required_tokens)) {
      return position;
    }
    position = html.find(attribute_name, value_end + 1);
  }
  return std::string::npos;
}

std::string collapse_whitespace(const std::string &text) {
  std::string collapsed;
  bool        previous_was_space = true;
  for (unsigned char character : text) {
    bool is_space = std::isspace(character) != 0;
    if (is_space && previous_was_space) { continue; }
    collapsed +=
      is_space ? ' ' : static_cast<char>(character);
    previous_was_space = is_space;
  }
  if (!collapsed.empty() && collapsed.back() == ' ') {
    collapsed.pop_back();
  }
  return collapsed;
}

// The content is cut at max_element_bytes, so a hostile
// page cannot make the closing tag search crawl
std::optional<HtmlElement>
  read_element_at(const std::string &html,
                  size_t position_in_opening_tag) {
  static const std::unordered_set<std::string> void_tags = {
    "img", "input", "link", "meta",
    "br",  "hr",    "area", "source"};
  const size_t max_element_bytes = 4000;

  size_t tag_start =
    html.rfind('<', position_in_opening_tag);
  size_t tag_end = html.find('>', position_in_opening_tag);
  if (tag_start == std::string::npos ||
      tag_end == std::string::npos) {
    return std::nullopt;
  }

  HtmlElement element;
  element.opening_tag =
    html.substr(tag_start, tag_end - tag_start + 1);
  size_t name_end =
    element.opening_tag.find_first_of(" \t\r\n/>", 1);
  element.tag_name =
    element.opening_tag.substr(1, name_end - 1);
  std::transform(
    element.tag_name.begin(), element.tag_name.end(),
    element.tag_name.begin(), [](unsigned char character) {
      return std::tolower(character);
    });
  if (void_tags.count(element.tag_name)) { return element; }

  std::string content_region =
    html.substr(tag_end + 1, max_element_bytes);
  element.inner_html = content_region.substr(
    0,
    find_element_end(content_region, 0, element.tag_name));
  return element;
}

std::string
  read_attribute_value(const std::string &opening_tag,
                       const std::string &attribute_name) {
  std::string spaced_tag = opening_tag;
  std::replace_if(
    spaced_tag.begin(), spaced_tag.end(),
    [](unsigned char character) {
      return character == '\t' || character == '\r' ||
             character == '\n';
    },
    ' ');
  const std::string attribute_prefix =
    " " + attribute_name + "=";
  size_t attribute_position =
    spaced_tag.find(attribute_prefix);
  if (attribute_position == std::string::npos) {
    return "";
  }

  size_t quote_position =
    attribute_position + attribute_prefix.size();
  char   quote = quote_position < spaced_tag.size()
                 ? spaced_tag[quote_position]
                 : '\0';
  size_t value_end =
    (quote == '"' || quote == '\'')
      ? spaced_tag.find(quote, quote_position + 1)
      : std::string::npos;
  if (value_end == std::string::npos) { return ""; }
  return decode_html_entities(spaced_tag.substr(
    quote_position + 1, value_end - quote_position - 1));
}

// The microformats2 value rules for the elements that carry
// them, falling back to the element's text
std::string read_property_value(const HtmlElement &element,
                                bool is_url_property) {
  const std::string &tag = element.tag_name;
  if (is_url_property &&
      (tag == "a" || tag == "area" || tag == "link")) {
    return read_attribute_value(element.opening_tag,
                                "href");
  }
  if (is_url_property && tag == "img") {
    return read_attribute_value(element.opening_tag, "src");
  }
  if (tag == "data" || tag == "input") {
    return read_attribute_value(element.opening_tag,
                                "value");
  }
  if (tag == "abbr") {
    return read_attribute_value(element.opening_tag,
                                "title");
  }
  if (tag == "img") {
    return read_attribute_value(element.opening_tag, "alt");
  }
  return collapse_whitespace(decode_html_entities(
    strip_html_tags(element.inner_html)));
}

std::string
  read_property_inside(const HtmlElement &card,
                       const std::string &property_class,
                       bool               is_url_property) {
  size_t class_attribute_position =
    find_class_attribute_with_classes(card.inner_html,
                                      {property_class});
  if (class_attribute_position == std::string::npos) {
    return "";
  }

  std::optional<HtmlElement> property_element =
    read_element_at(card.inner_html,
                    class_attribute_position);
  return property_element
         ? read_property_value(*property_element,
                               is_url_property)
         : "";
}

// A missing p-name falls back to the element's text and a
// missing u-url to its href, as the implied property rules
// do, so a plain author link or name goes through here too
MentionAuthor
  read_author_from_card(const HtmlElement &card) {
  const size_t  max_author_name_bytes = 100;
  MentionAuthor author;

  author.display_name =
    read_property_inside(card, "p-name", false);
  author.profile_url =
    read_property_inside(card, "u-url", true);
  author.photo_url =
    read_property_inside(card, "u-photo", true);

  if (author.display_name.empty()) {
    author.display_name = read_property_value(card, false);
  }
  if (author.profile_url.empty() && card.tag_name == "a") {
    author.profile_url =
      read_attribute_value(card.opening_tag, "href");
  }
  if (author.display_name.size() > max_author_name_bytes) {
    author.display_name.clear();
  }
  return author;
}

// An author element may be the h-card itself, a wrapper
// holding one, or a plain name or link
MentionAuthor
  read_author_at(const std::string &source_page_html,
                 size_t             attribute_position) {
  std::optional<HtmlElement> author_element =
    read_element_at(source_page_html, attribute_position);
  if (!author_element) { return MentionAuthor{}; }

  bool is_card = class_value_has_all_classes(
    read_attribute_value(author_element->opening_tag,
                         "class"),
    {"h-card"});
  size_t nested_card_position =
    is_card ? std::string::npos
            : find_class_attribute_with_classes(
                author_element->inner_html, {"h-card"});
  if (nested_card_position == std::string::npos) {
    return read_author_from_card(*author_element);
  }

  std::optional<HtmlElement> nested_card = read_element_at(
    author_element->inner_html, nested_card_position);
  return read_author_from_card(
    nested_card ? *nested_card : *author_element);
}

size_t
  find_author_element(const std::string &source_page_html,
                      size_t             search_start) {
  return std::min(
    find_class_attribute_with_classes(
      source_page_html, {"p-author"}, search_start),
    find_class_attribute_with_classes(
      source_page_html, {"u-author"}, search_start));
}

// Last resort: a rel="author" link that has text. A link
// tag has none, so it is skipped
MentionAuthor
  find_rel_author(const std::string &source_page_html) {
  const int max_links_checked = 5;
  size_t    search_start      = 0;
  for (int links_checked = 0;
       links_checked < max_links_checked; links_checked++) {
    size_t rel_position = find_attribute_with_tokens(
      source_page_html, "rel=", {"author"}, search_start);
    if (rel_position == std::string::npos) { break; }

    std::optional<HtmlElement> link =
      read_element_at(source_page_html, rel_position);
    if (link && link->tag_name == "a") {
      MentionAuthor author = read_author_from_card(*link);
      if (!author.display_name.empty() &&
          !is_url_on_this_site(author.profile_url)) {
        return author;
      }
    }
    search_start = rel_position + 1;
  }
  return MentionAuthor{};
}

// The nearest h-entry before the link, so a page listing
// several entries gives the author of the one that links
// here
std::optional<size_t> find_entry_start_before(
  const std::string &source_page_html,
  size_t             link_position) {
  std::optional<size_t> entry_start;
  size_t                class_attribute_position =
    find_class_attribute_with_classes(source_page_html,
                                      {"h-entry"});
  while (class_attribute_position != std::string::npos &&
         class_attribute_position < link_position) {
    size_t tag_start =
      source_page_html.rfind('<', class_attribute_position);
    if (tag_start != std::string::npos) {
      entry_start = tag_start;
    }
    class_attribute_position =
      find_class_attribute_with_classes(
        source_page_html, {"h-entry"},
        class_attribute_position + 1);
  }
  return entry_start;
}

// Relative references resolve against the source page.
// Anything that is not http(s), and any path-relative
// reference, comes back empty
std::string
  make_absolute_url(const std::string &source_url,
                    const std::string &reference) {
  std::optional<FetchTarget> source_target =
    parse_fetch_target(source_url);
  if (!source_target) { return ""; }
  return resolve_redirect_location(*source_target,
                                   reference);
}

// Skips authors pointing at this site, since a reply page
// often quotes the post it answers together with its
// author. The cap keeps a hostile page full of such
// elements from making this run for long. With an h-entry
// before the link, only an author in its first
// max_entry_header_bytes counts
MentionAuthor
  extract_author(const std::string &source_page_html,
                 size_t             link_position) {
  const int             max_authors_checked    = 5;
  const size_t          max_entry_header_bytes = 4000;
  std::optional<size_t> entry_start =
    find_entry_start_before(source_page_html,
                            link_position);
  size_t search_start = entry_start.value_or(0);
  size_t search_end =
    entry_start ? search_start + max_entry_header_bytes
                : std::string::npos;
  for (int authors_checked = 0;
       authors_checked < max_authors_checked;
       authors_checked++) {
    size_t author_position =
      find_author_element(source_page_html, search_start);
    if (author_position == std::string::npos ||
        author_position > search_end) {
      break;
    }

    MentionAuthor author =
      read_author_at(source_page_html, author_position);
    bool has_identity = !author.display_name.empty() ||
                        !author.profile_url.empty();
    if (has_identity &&
        !is_url_on_this_site(author.profile_url)) {
      return author;
    }
    search_start = author_position + 1;
  }
  return find_rel_author(source_page_html);
}

std::string strip_html_tags(const std::string &html) {
  static const std::unordered_set<std::string> block_tags =
    {"p",  "br",         "div", "li", "ul",
     "ol", "blockquote", "pre", "hr", "h1",
     "h2", "h3",         "h4",  "h5", "h6"};
  std::string plain_text;
  plain_text.reserve(html.size());
  size_t position = 0;
  while (position < html.size()) {
    if (html[position] != '<') {
      plain_text += html[position++];
      continue;
    }

    size_t tag_end = html.find('>', position);
    if (tag_end == std::string::npos) { break; }

    size_t name_start = html[position + 1] == '/'
                        ? position + 2
                        : position + 1;
    size_t name_end   = std::min(
      html.find_first_of(" \t\r\n/>", name_start), tag_end);
    std::string tag_name =
      html.substr(name_start, name_end - name_start);
    std::transform(tag_name.begin(), tag_name.end(),
                   tag_name.begin(),
                   [](unsigned char character) {
                     return std::tolower(character);
                   });
    if (block_tags.count(tag_name)) { plain_text += ' '; }

    position = tag_end + 1;
  }
  return plain_text;
}

size_t find_element_end(const std::string &html,
                        size_t             content_start,
                        const std::string &tag_name) {
  const std::string open_marker   = "<" + tag_name;
  const std::string close_marker  = "</" + tag_name;
  int               nesting_depth = 1;
  size_t            position      = content_start;
  while (true) {
    size_t next_open  = html.find(open_marker, position);
    size_t next_close = html.find(close_marker, position);
    if (next_close == std::string::npos) {
      return std::string::npos;
    }
    if (next_open != std::string::npos &&
        next_open < next_close) {
      nesting_depth++;
      position = next_open + open_marker.size();
      continue;
    }
    if (--nesting_depth == 0) { return next_close; }
    position = next_close + close_marker.size();
  }
}

std::string extract_content_excerpt(
  const std::string &source_page_html) {
  static const std::regex whitespace_run_pattern(R"(\s+)");
  const size_t            excerpt_search_length = 2000;
  const size_t            max_excerpt_chars     = 280;

  size_t class_attribute_position =
    find_class_attribute_with_classes(source_page_html,
                                      {"e-content"});
  if (class_attribute_position == std::string::npos) {
    return "";
  }

  size_t opening_tag_start =
    source_page_html.rfind('<', class_attribute_position);
  size_t content_tag_end =
    source_page_html.find('>', class_attribute_position);
  if (opening_tag_start == std::string::npos ||
      content_tag_end == std::string::npos) {
    return "";
  }

  size_t tag_name_end = source_page_html.find_first_of(
    " \t\r\n>", opening_tag_start + 1);
  std::string tag_name = source_page_html.substr(
    opening_tag_start + 1,
    tag_name_end - opening_tag_start - 1);

  // Looking for the closing tag only inside this window
  // keeps a page full of nested tags from making the search
  // crawl
  std::string excerpt_region = source_page_html.substr(
    content_tag_end + 1, excerpt_search_length);
  size_t element_end =
    find_element_end(excerpt_region, 0, tag_name);

  std::string excerpt_text = decode_html_entities(
    strip_html_tags(excerpt_region.substr(0, element_end)));
  excerpt_text = trim_whitespace(std::regex_replace(
    excerpt_text, whitespace_run_pattern, " "));
  if (excerpt_text.size() <= max_excerpt_chars) {
    return excerpt_text;
  }

  size_t cut_position =
    excerpt_text.rfind(' ', max_excerpt_chars);
  if (cut_position == std::string::npos ||
      cut_position == 0) {
    cut_position = max_excerpt_chars;
    while (cut_position > 0 &&
           (static_cast<unsigned char>(
              excerpt_text[cut_position]) &
            0xC0) == 0x80) {
      --cut_position;
    }
  }
  return excerpt_text.substr(0, cut_position) + "…";
}

// ---------- webmentions: storage, queue, handlers and
// routes
// ----------

// Any page on this site can receive a mention. Only the API
// is left out, since it is not a page
bool is_webmention_target_page(
  const std::string &target_url) {
  return is_url_on_this_site(target_url) &&
         !has_prefix(
           target_url.substr(site_base_url.size()),
           "/api/");
}

// Hugo writes every page URL with a trailing slash, so the
// stored spelling is the slash one unless the last segment
// looks like a file (/notes.html). Rows stored before this
// existed are still found, because reads try both spellings
std::string
  canonical_target_url(const std::string &target_url) {
  std::string page_url =
    target_url.substr(0, target_url.find('#'));
  if (page_url == site_base_url) { return page_url + "/"; }

  bool has_query = page_url.find('?') != std::string::npos;
  bool ends_with_slash = page_url.back() == '/';
  std::string last_segment =
    page_url.substr(page_url.rfind('/') + 1);
  bool last_segment_is_file =
    last_segment.find('.') != std::string::npos;
  if (has_query || ends_with_slash ||
      last_segment_is_file) {
    return page_url;
  }
  return page_url + "/";
}

// A sender may write the same page with or without a
// trailing slash, so reuse the spelling already stored
std::string find_stored_source_spelling(
  sqlite3 *database_handle, const std::string &source_url,
  const std::string &target_page_url) {
  std::string other_spelling =
    alternate_trailing_slash_spelling(source_url);
  SqliteStatement statement(
    database_handle,
    "SELECT source FROM webmention_log WHERE target = ? "
    "AND source IN (?, ?) "
    "ORDER BY source = ? DESC LIMIT 1");
  if (!statement.is_prepared()) { return source_url; }

  statement.bind_text(1, target_page_url);
  statement.bind_text(2, source_url);
  statement.bind_text(3, other_spelling);
  statement.bind_text(4, source_url);
  if (!statement.step_row()) { return source_url; }

  json stored_source = statement.column_text_or_null(0);
  return stored_source.is_string()
         ? stored_source.get<std::string>()
         : source_url;
}

int count_queued_webmentions(sqlite3 *database_handle) {
  SqliteStatement statement(
    database_handle,
    "SELECT COUNT(*) FROM webmention_queue WHERE status = "
    "'queued'");
  if (!statement.is_prepared()) { return 0; }

  return statement.step_row() ? statement.column_int(0) : 0;
}

// A pair that is already waiting is left alone, and one
// that was checked a moment ago is not checked again, so
// sending the same webmention over and over cannot make the
// worker fetch the same page over and over. Either way the
// sender gets the same answer
bool queue_webmention(sqlite3           *database_handle,
                      const std::string &source_url,
                      const std::string &target_url,
                      const std::string &visitor_ip_hash) {
  SqliteStatement statement(
    database_handle,
    "INSERT INTO webmention_queue (source, target, "
    "ip_hash) "
    "VALUES (?, ?, ?) "
    "ON CONFLICT(source, target) DO UPDATE SET "
    "status = 'queued', ip_hash = excluded.ip_hash, "
    "created_at = datetime('now') "
    "WHERE webmention_queue.status IN ('done', 'failed') "
    "AND webmention_queue.created_at < datetime('now', '-" +
      std::to_string(webmention_requeue_cooldown_minutes) +
      " minutes')");
  if (!statement.is_prepared()) { return false; }

  statement.bind_text(1, source_url);
  statement.bind_text(2, target_url);
  statement.bind_text(3, visitor_ip_hash);
  return statement.execute();
}

// Marks the row as verifying before the fetch, so a page
// that crashes the parser is not picked up again after the
// restart (init_webmention_db fails whatever was left)
std::optional<QueuedWebmention>
  claim_next_queued_webmention(sqlite3 *database_handle) {
  QueuedWebmention queued;
  {
    SqliteStatement statement(
      database_handle,
      "SELECT id, source, target, ip_hash FROM "
      "webmention_queue WHERE status = 'queued' "
      "ORDER BY created_at, id LIMIT 1");
    if (!statement.is_prepared() || !statement.step_row()) {
      return std::nullopt;
    }

    auto read_text = [&statement](int column_index) {
      json column_text =
        statement.column_text_or_null(column_index);
      return column_text.is_string()
             ? column_text.get<std::string>()
             : std::string();
    };
    queued.id      = statement.column_int64(0);
    queued.source  = read_text(1);
    queued.target  = read_text(2);
    queued.ip_hash = read_text(3);
  }

  SqliteStatement claim_statement(
    database_handle,
    "UPDATE webmention_queue SET status = 'verifying' "
    "WHERE id = ? AND status = 'queued'");
  if (!claim_statement.is_prepared()) {
    return std::nullopt;
  }

  claim_statement.bind_int64(1, queued.id);
  if (!claim_statement
         .execute_and_check_any_row_changed()) {
    return std::nullopt;
  }
  return queued;
}

bool finish_queued_webmention(
  sqlite3 *database_handle, sqlite3_int64 queue_id,
  const std::string &final_status) {
  SqliteStatement statement(
    database_handle,
    "UPDATE webmention_queue SET status = ? WHERE id = ?");
  if (!statement.is_prepared()) { return false; }

  statement.bind_text(1, final_status);
  statement.bind_int64(2, queue_id);
  return statement.execute();
}

// Replies and mentions from other sources of the same host,
// not counting this one, so re-checking a page does not
// count against itself
int count_recent_mentions_from_host(
  sqlite3 *database_handle, const std::string &source_url) {
  ParsedUrl parsed_source = parse_url(source_url);
  if (!parsed_source.parsed_ok) { return 0; }

  SqliteStatement statement(
    database_handle,
    "SELECT COUNT(*) FROM webmention_log WHERE "
    "(instr(source, ?) = 1 OR instr(source, ?) = 1) "
    "AND source != ? AND type IN ('reply', 'mention') "
    "AND created_at > datetime('now', '-1 day')");
  if (!statement.is_prepared()) { return 0; }

  statement.bind_text(1,
                      "http://" + parsed_source.host + "/");
  statement.bind_text(2, "https://" + parsed_source.host +
                           "/");
  statement.bind_text(3, source_url);
  return statement.step_row() ? statement.column_int(0) : 0;
}

// An empty string means nothing looked wrong. Likes and
// reposts carry no text of their own, so only the author's
// name is checked for them
std::string find_webmention_spam_reason(
  sqlite3             *database_handle,
  const std::string   &relationship_type,
  const std::string   &source_url,
  const MentionAuthor &author,
  const std::string   &content_excerpt) {
  if (contains_link_text(author.display_name)) {
    return "link in author name";
  }

  bool is_like_or_repost = relationship_type == "like" ||
                           relationship_type == "repost";
  if (is_like_or_repost) { return ""; }

  if (contains_link_text(content_excerpt)) {
    return "link in excerpt";
  }
  if (count_recent_mentions_from_host(database_handle,
                                      source_url) >=
      max_mentions_per_host_per_day) {
    return "many mentions from one host";
  }
  return "";
}

// A source that is gone or no longer links is rejected
// rather than deleted, and the reason lets a returning
// source be published again (see upsert_webmention_record)
bool mark_webmention_source_gone(
  sqlite3 *database_handle, const std::string &source_url,
  const std::string &target_page_url) {
  std::string stored_source = find_stored_source_spelling(
    database_handle, source_url, target_page_url);
  SqliteStatement statement(
    database_handle,
    "UPDATE webmention_log SET status = 'rejected', "
    "flag_reason = 'source gone' WHERE source = ? AND "
    "target = ? AND status != 'rejected'");
  if (!statement.is_prepared()) { return false; }

  statement.bind_text(1, stored_source);
  statement.bind_text(2, target_page_url);
  return statement.execute();
}

// When the entry is unchanged its stored status stands, so
// a mention you approved or rejected by hand keeps that
// decision when the sender sends it again. A changed entry
// takes the new decision, so an edit cannot keep an old
// approval. A rejection for a vanished source is the one
// that does not stick, so the mention returns with the page
bool upsert_webmention_record(
  sqlite3 *database_handle, const std::string &source_url,
  const std::string   &target_url,
  const std::string   &relationship_type,
  const MentionAuthor &author,
  const std::string   &content_excerpt,
  const std::string   &visitor_ip_hash,
  const std::string   &status,
  const std::string   &flag_reason) {
  const std::string source_came_back =
    "webmention_log.status = 'rejected' "
    "AND webmention_log.flag_reason IS 'source gone'";
  const std::string entry_unchanged =
    "webmention_log.type = excluded.type "
    "AND webmention_log.author_name IS "
    "excluded.author_name "
    "AND webmention_log.author_url IS excluded.author_url "
    "AND webmention_log.content IS excluded.content";
  const std::string insert_sql =
    "INSERT INTO webmention_log (source, target, type, "
    "author_name, author_url, author_photo, content, "
    "status, flag_reason, ip_hash) "
    "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?) "
    "ON CONFLICT(source, target) DO UPDATE SET "
    "type = excluded.type, author_name = "
    "excluded.author_name, "
    "author_url = excluded.author_url, author_photo = "
    "excluded.author_photo, "
    "content = excluded.content, "
    "status = CASE WHEN " +
    source_came_back + " THEN excluded.status WHEN " +
    entry_unchanged +
    " THEN webmention_log.status ELSE excluded.status END, "
    "flag_reason = CASE WHEN " +
    source_came_back + " THEN excluded.flag_reason WHEN " +
    entry_unchanged +
    " THEN webmention_log.flag_reason "
    "ELSE excluded.flag_reason END, "
    "created_at = datetime('now')";
  SqliteStatement statement(database_handle, insert_sql);
  if (!statement.is_prepared()) { return false; }

  statement.bind_text(1, source_url);
  statement.bind_text(2, target_url);
  statement.bind_text(3, relationship_type);
  statement.bind_optional_text(4, author.display_name);
  statement.bind_optional_text(5, author.profile_url);
  statement.bind_optional_text(6, author.photo_url);
  statement.bind_optional_text(7, content_excerpt);
  statement.bind_text(8, status);
  statement.bind_optional_text(9, flag_reason);
  statement.bind_text(10, visitor_ip_hash);
  return statement.execute();
}

// Both slash spellings of the target are matched, since
// rows stored before targets were made canonical may use
// either. The photo is only passed on when it is an https
// URL
json list_webmentions_json(
  sqlite3           *database_handle,
  const std::string &status_filter,
  const std::string &target_url_filter,
  bool               include_private_fields) {
  json mentions_json     = json::array();
  bool has_target_filter = !target_url_filter.empty();

  std::string sql_query =
    "SELECT id, source, target, type, author_name, "
    "author_url, content, created_at, author_photo, "
    "flag_reason "
    "FROM webmention_log WHERE status = ?";
  if (has_target_filter) {
    sql_query += " AND target IN (?, ?)";
  }
  sql_query += " ORDER BY created_at DESC";

  SqliteStatement statement(database_handle, sql_query);
  if (!statement.is_prepared()) { return mentions_json; }

  statement.bind_text(1, status_filter);
  if (has_target_filter) {
    statement.bind_text(2, target_url_filter);
    statement.bind_text(
      3,
      alternate_trailing_slash_spelling(target_url_filter));
  }

  while (statement.step_row()) {
    json mention;
    mention["id"]     = statement.column_int64(0);
    mention["source"] = statement.column_text_or_null(1);
    mention["target"] = statement.column_text_or_null(2);
    mention["type"]   = statement.column_text_or_null(3);
    mention["author_name"] =
      statement.column_text_or_null(4);
    mention["author_url"] =
      statement.column_text_or_null(5);
    mention["content"] = statement.column_text_or_null(6);
    mention["created_at"] =
      statement.column_text_or_null(7);

    json author_photo = statement.column_text_or_null(8);
    bool photo_is_https =
      author_photo.is_string() &&
      is_https_url(author_photo.get<std::string>());
    mention["author_photo"] =
      photo_is_https ? author_photo : json(nullptr);

    if (include_private_fields) {
      mention["flag_reason"] =
        statement.column_text_or_null(9);
    }
    mentions_json.push_back(mention);
  }
  return mentions_json;
}

bool set_webmention_status(sqlite3      *database_handle,
                           sqlite3_int64 mention_id,
                           const std::string &new_status) {
  SqliteStatement statement(
    database_handle,
    "UPDATE webmention_log SET status = ? WHERE id = ?");
  if (!statement.is_prepared()) { return false; }

  statement.bind_text(1, new_status);
  statement.bind_int64(2, mention_id);
  return statement.execute_and_check_any_row_changed();
}

// Verifies one queued webmention and decides what happens
// to it. Likes and reposts that check out are published.
// Replies and mentions are too, unless something looks like
// spam, in which case they wait as pending for a look. A
// source that is gone or no longer links takes the stored
// mention down. A source that could not be reached changes
// nothing
void process_queued_webmention(
  const QueuedWebmention &queued) {
  SqliteConnection database(webmention_db_file_path);
  if (!database.is_open()) { return; }

  int                        fetch_status = 0;
  std::optional<std::string> source_page_html =
    fetch_url_body(queued.source, &fetch_status);
  size_t link_position =
    source_page_html ? find_link_to_target(
                         *source_page_html, queued.target)
                     : std::string::npos;
  std::string target_page_url =
    canonical_target_url(queued.target);

  if (link_position == std::string::npos) {
    bool source_is_gone = source_page_html.has_value() ||
                          fetch_status == 404 ||
                          fetch_status == 410;
    if (source_is_gone) {
      mark_webmention_source_gone(
        database.handle(), queued.source, target_page_url);
    }
    finish_queued_webmention(database.handle(), queued.id,
                             "failed");
    return;
  }

  std::string relationship_type =
    classify_mention_relationship_type(*source_page_html,
                                       link_position);
  MentionAuthor author =
    extract_author(*source_page_html, link_position);
  author.profile_url =
    make_absolute_url(queued.source, author.profile_url);
  author.photo_url =
    make_absolute_url(queued.source, author.photo_url);
  if (!is_https_url(author.photo_url)) {
    author.photo_url.clear();
  }
  std::string content_excerpt =
    extract_content_excerpt(*source_page_html);

  std::string flag_reason = find_webmention_spam_reason(
    database.handle(), relationship_type, queued.source,
    author, content_excerpt);
  std::string status =
    flag_reason.empty() ? "approved" : "pending";
  std::string stored_source_url =
    find_stored_source_spelling(
      database.handle(), queued.source, target_page_url);

  bool saved = upsert_webmention_record(
    database.handle(), stored_source_url, target_page_url,
    relationship_type, author, content_excerpt,
    queued.ip_hash, status, flag_reason);
  finish_queued_webmention(database.handle(), queued.id,
                           saved ? "done" : "failed");
}

// Returns false when there was nothing to do. The parsers
// read untrusted pages by hand, so an exception from one
// must not take the worker thread, and with it the server,
// down: the entry is failed and the worker moves on
bool process_next_queued_webmention() {
  std::optional<QueuedWebmention> queued;
  {
    SqliteConnection database(webmention_db_file_path);
    if (!database.is_open()) { return false; }
    queued =
      claim_next_queued_webmention(database.handle());
  }
  if (!queued) { return false; }

  try {
    process_queued_webmention(*queued);
  } catch (...) {
    SqliteConnection database(webmention_db_file_path);
    if (database.is_open()) {
      finish_queued_webmention(database.handle(),
                               queued->id, "failed");
    }
  }
  return true;
}

// Finished entries stay for a day, which is longer than the
// hourly limit looks back, so failed attempts keep counting
void prune_old_webmention_queue_rows() {
  SqliteConnection database(webmention_db_file_path);
  if (!database.is_open()) { return; }

  execute_sql(
    database.handle(),
    "DELETE FROM webmention_queue WHERE status IN "
    "('done', 'failed') AND created_at < "
    "datetime('now', '-1 day')");
}

void run_webmention_worker() {
  const auto prune_interval = std::chrono::hours(1);
  auto next_prune_time = std::chrono::steady_clock::now();
  while (true) {
    if (process_next_queued_webmention()) { continue; }

    if (std::chrono::steady_clock::now() >=
        next_prune_time) {
      prune_old_webmention_queue_rows();
      next_prune_time =
        std::chrono::steady_clock::now() + prune_interval;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(
      webmention_worker_idle_milliseconds));
  }
}

// Only what can be checked without fetching is checked
// here. The source is fetched later by the worker, so a
// sender sees 202 whether or not the source links to the
// target
void handle_post_webmention(const httplib::Request &request,
                            httplib::Response &response) {
  std::string source_url =
    request.get_param_value("source");
  std::string target_url =
    request.get_param_value("target");

  if (source_url.empty() || target_url.empty()) {
    send_json(
      response, 400,
      json{
        {"error", "source and target are required"}
    });
    return;
  }
  if (source_url.size() > max_url_length ||
      target_url.size() > max_url_length) {
    send_json(response, 400,
              json{
                {"error", "source or target is too long"}
    });
    return;
  }
  if (source_url == target_url) {
    send_json(
      response, 400,
      json{
        {"error", "source and target must differ"}
    });
    return;
  }
  if (!is_webmention_target_page(target_url)) {
    send_json(
      response, 400,
      json{
        {"error", "target is not a page on this site"}
    });
    return;
  }
  if (!parse_fetch_target(source_url)) {
    send_json(response, 400,
              json{
                {"error", "source is not an http(s) url"}
    });
    return;
  }

  std::string visitor_ip_hash =
    get_visitor_ip_hash(request);

  SqliteConnection database(webmention_db_file_path);
  if (!open_database_or_send_error(database, response)) {
    return;
  }

  if (too_many_recent_submissions(
        database.handle(), "webmention_queue",
        visitor_ip_hash, max_webmentions_per_hour)) {
    response.status = 429;
    return;
  }
  if (count_queued_webmentions(database.handle()) >=
      max_queued_webmentions) {
    response.set_header("Retry-After", "60");
    send_json(response, 503,
              json{
                {"error", "queue_full"}
    });
    return;
  }

  if (!queue_webmention(database.handle(), source_url,
                        target_url, visitor_ip_hash)) {
    send_json(response, 500,
              json{
                {"error", "db_write_failed"}
    });
    return;
  }

  send_json(response, 202,
            json{
              {"status", "accepted"}
  });
}

void handle_get_webmentions(const httplib::Request &request,
                            httplib::Response &response) {
  SqliteConnection database(webmention_db_file_path);
  if (!open_database_or_send_error(database, response)) {
    return;
  }
  response.set_header("Cache-Control",
                      "public, max-age=60");
  send_json(response, 200,
            list_webmentions_json(
              database.handle(), "approved",
              request.get_param_value("target"), false));
}

void handle_get_pending_webmentions(
  const httplib::Request &request,
  httplib::Response      &response) {
  SqliteConnection database(webmention_db_file_path);
  if (!open_database_or_send_error(database, response)) {
    return;
  }
  send_json(response, 200,
            list_webmentions_json(database.handle(),
                                  "pending", "", true));
}

void handle_set_webmention_status(
  const httplib::Request &request,
  httplib::Response      &response,
  const std::string      &new_status) {
  std::optional<sqlite3_int64> mention_id =
    get_id_param_or_send_not_found(request, response);
  if (!mention_id) { return; }

  SqliteConnection database(webmention_db_file_path);
  if (!open_database_or_send_error(database, response)) {
    return;
  }
  response.status =
    set_webmention_status(database.handle(), *mention_id,
                          new_status)
      ? 200
      : 404;
}

// Anything left verifying was interrupted by a restart or a
// crash. It is failed instead of retried, so a page that
// brings the process down cannot do it again on every start
bool init_webmention_db() {
  SqliteConnection database(webmention_db_file_path);
  const char      *create_table_sql =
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
    "  flag_reason  TEXT,"
    "  ip_hash      TEXT NOT NULL,"
    "  created_at   TEXT NOT NULL DEFAULT "
    "(datetime('now')),"
    "  UNIQUE(source, target)"
    ");";
  const char *create_index_sql =
    "CREATE INDEX IF NOT EXISTS "
    "idx_webmention_target_status ON "
    "webmention_log(target, status);";
  const char *create_queue_sql =
    "CREATE TABLE IF NOT EXISTS webmention_queue ("
    "  id         INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  source     TEXT NOT NULL,"
    "  target     TEXT NOT NULL,"
    "  status     TEXT NOT NULL DEFAULT 'queued',"
    "  ip_hash    TEXT NOT NULL,"
    "  created_at TEXT NOT NULL DEFAULT "
    "(datetime('now')),"
    "  UNIQUE(source, target)"
    ");";
  const char *create_queue_status_index_sql =
    "CREATE INDEX IF NOT EXISTS "
    "idx_webmention_queue_status ON "
    "webmention_queue(status, created_at);";
  const char *create_queue_ip_index_sql =
    "CREATE INDEX IF NOT EXISTS "
    "idx_webmention_queue_ip_created ON "
    "webmention_queue(ip_hash, created_at);";
  const char *fail_interrupted_checks_sql =
    "UPDATE webmention_queue SET status = 'failed' WHERE "
    "status = 'verifying';";
  return database.is_open() &&
         execute_sql(database.handle(), create_table_sql) &&
         execute_sql(database.handle(), create_index_sql) &&
         add_column_if_missing(database.handle(),
                               "webmention_log",
                               "flag_reason", "TEXT") &&
         execute_sql(database.handle(), create_queue_sql) &&
         execute_sql(database.handle(),
                     create_queue_status_index_sql) &&
         execute_sql(database.handle(),
                     create_queue_ip_index_sql) &&
         execute_sql(database.handle(),
                     fail_interrupted_checks_sql);
}

void register_webmention_routes(httplib::Server &server) {
  server.Post("/api/webmention", handle_post_webmention);
  server.Get("/api/webmentions", handle_get_webmentions);
  server.Get("/api/webmentions/pending",
             require_admin(handle_get_pending_webmentions));
  server.Post(
    "/api/webmentions/:id/approve",
    require_admin([](const httplib::Request &request,
                     httplib::Response      &response) {
      handle_set_webmention_status(request, response,
                                   "approved");
    }));
  server.Post(
    "/api/webmentions/:id/reject",
    require_admin([](const httplib::Request &request,
                     httplib::Response      &response) {
      handle_set_webmention_status(request, response,
                                   "rejected");
    }));
}

// ---------- server ----------

int main() {
  if (!(init_reactions_db() && init_messages_db() &&
        init_webmention_db())) {
    std::cerr
      << "lorekeeper: could not set up the databases, "
         "check the db paths and permissions\n";
    return 1;
  }
  if (admin_token.empty()) {
    std::cerr
      << "lorekeeper: LOREKEEPER_ADMIN_TOKEN is not set, "
         "every admin route will answer 403\n";
  }
  if (ip_hash_secret.empty()) {
    std::cerr
      << "lorekeeper: LOREKEEPER_IP_HASH_SECRET is not "
         "set, "
         "ip hashes are plain SHA-256 and message tokens "
         "are off\n";
  }
  if (message_token_required) {
    std::cerr << "lorekeeper: message tokens are required, "
                 "the forms must send one\n";
  }

  std::thread(run_webmention_worker).detach();

  httplib::Server server;
  server.set_payload_max_length(max_request_body_bytes);

  server.Get("/health", [](const httplib::Request &,
                           httplib::Response &response) {
    response.set_content("ok", "text/plain");
  });

  register_reaction_routes(server);
  register_message_routes(server);
  register_webmention_routes(server);

  if (!server.listen(bind_address, server_port_number)) {
    std::cerr << "lorekeeper: could not listen on "
              << bind_address << ":" << server_port_number
              << "\n";
    return 1;
  }
}
