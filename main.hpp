#ifndef LOREKEEPER_TEST_HPP
#define LOREKEEPER_TEST_HPP

#include "httplib.h"
#include "vendor/nlohmann/json.hpp"

#include <arpa/inet.h>
#include <cstdint>
#include <optional>
#include <regex>
#include <sqlite3.h>
#include <string>
#include <sys/socket.h>
#include <vector>

using json = nlohmann::json;

// ---------- configuration ----------

std::string
  env_value_or_default(const char        *env_var_name,
                       const std::string &fallback_value);
extern const std::string reactions_db_file_path;
extern const std::string messages_db_file_path;
extern const std::string webmention_db_file_path;
extern const std::string site_base_url;
extern const std::string bind_address;
extern const std::string admin_token;
extern const std::string ip_hash_secret;
extern const bool        message_token_required;
extern const int         server_port_number;
extern const std::string guestbook_page;
extern const std::string blog_page_prefix;
extern const std::string notes_page_prefix;
extern const std::string photos_page_prefix;
extern const std::string message_honeypot_field;
extern const size_t      max_page_length;
extern const size_t      max_name_length;
extern const size_t      max_website_length;
extern const size_t      max_message_length;
extern const size_t      max_url_length;
extern const size_t      max_request_body_bytes;
extern const size_t      max_fetched_page_bytes;
extern const int         max_fetch_seconds;
extern const int         max_messages_per_hour;
extern const int         max_webmentions_per_hour;
extern const int         max_queued_webmentions;
extern const int         max_mentions_per_host_per_day;
extern const int webmention_requeue_cooldown_minutes;
extern const int webmention_worker_idle_milliseconds;
extern const int min_message_submit_seconds;
extern const int max_message_token_age_seconds;
extern const int author_reaction_count;
extern const int sqlite_busy_timeout_milliseconds;

// ---------- shared helpers: text and validation ----------

std::string trim_whitespace(const std::string &input_text);
std::string to_lowercase(const std::string &input_text);
bool        has_prefix(const std::string &text,
                       const std::string &prefix);
bool is_valid_slug(const std::string &candidate_slug);
bool is_valid_id(const std::string &candidate_id_text);
bool is_valid_page(const std::string &candidate_page);
bool is_url_on_this_site(const std::string &url);
bool is_https_url(const std::string &url);
std::string
  alternate_trailing_slash_spelling(const std::string &url);
bool contains_link_text(const std::string &text);

// ---------- shared helpers: visitor identity ----------

std::string to_hex_string(const unsigned char *bytes,
                          unsigned int         length);
std::string hash_ip_address(const std::string &ip_address);
std::string
  get_visitor_ip_hash(const httplib::Request &request);

// ---------- shared helpers: json responses and request
// params ----------

std::string
  get_string_field(const json        &json_object,
                   const std::string &field_name,
                   const std::string &fallback_value = "");
void send_json(httplib::Response &response, int status_code,
               const json &body);
void send_message_error(httplib::Response &response,
                        int                status_code,
                        const std::string &error_text);
std::optional<std::string> get_slug_param_or_send_not_found(
  const httplib::Request &request,
  httplib::Response      &response);
std::optional<sqlite3_int64> get_id_param_or_send_not_found(
  const httplib::Request &request,
  httplib::Response      &response);

// ---------- shared helpers: admin routes ----------

httplib::Server::Handler
  require_admin(httplib::Server::Handler admin_handler);

// ---------- shared helpers: sqlite ----------

class SqliteConnection {
  public:
    explicit SqliteConnection(
      const std::string &database_file_path) {
      opened_successfully =
        sqlite3_open(database_file_path.c_str(),
                     &database_handle) == SQLITE_OK;
      if (opened_successfully) {
        sqlite3_busy_timeout(
          database_handle,
          sqlite_busy_timeout_milliseconds);
      }
    }

    ~SqliteConnection() {
      if (database_handle) {
        sqlite3_close(database_handle);
      }
    }

    SqliteConnection(const SqliteConnection &) = delete;
    SqliteConnection &
      operator=(const SqliteConnection &) = delete;

    bool is_open() const { return opened_successfully; }

    sqlite3 *handle() const { return database_handle; }

  private:
    sqlite3 *database_handle     = nullptr;
    bool     opened_successfully = false;
};

class SqliteStatement {
  public:
    SqliteStatement(sqlite3           *open_database_handle,
                    const std::string &sql_query)
        : database_handle(open_database_handle) {
      sqlite3_prepare_v2(database_handle, sql_query.c_str(),
                         -1, &statement, nullptr);
    }

    ~SqliteStatement() { sqlite3_finalize(statement); }

    SqliteStatement(const SqliteStatement &) = delete;
    SqliteStatement &
      operator=(const SqliteStatement &) = delete;

    bool is_prepared() const {
      return statement != nullptr;
    }

    void bind_text(int                bind_index,
                   const std::string &value) {
      sqlite3_bind_text(statement, bind_index,
                        value.c_str(), -1,
                        SQLITE_TRANSIENT);
    }

    void bind_optional_text(int                bind_index,
                            const std::string &value) {
      if (value.empty()) {
        sqlite3_bind_null(statement, bind_index);
        return;
      }
      bind_text(bind_index, value);
    }

    void bind_int64(int bind_index, sqlite3_int64 value) {
      sqlite3_bind_int64(statement, bind_index, value);
    }

    bool step_row() {
      return sqlite3_step(statement) == SQLITE_ROW;
    }

    bool execute() {
      return sqlite3_step(statement) == SQLITE_DONE;
    }

    bool execute_and_check_any_row_changed() {
      return execute() &&
             sqlite3_changes(database_handle) > 0;
    }

    int column_int(int column_index) const {
      return sqlite3_column_int(statement, column_index);
    }

    sqlite3_int64 column_int64(int column_index) const {
      return sqlite3_column_int64(statement, column_index);
    }

    json column_text_or_null(int column_index) const {
      const unsigned char *raw_text =
        sqlite3_column_text(statement, column_index);
      if (!raw_text) { return nullptr; }
      return std::string(
        reinterpret_cast<const char *>(raw_text));
    }

  private:
    sqlite3      *database_handle;
    sqlite3_stmt *statement = nullptr;
};

bool execute_sql(sqlite3    *database_handle,
                 const char *sql_text);
bool column_exists(sqlite3           *database_handle,
                   const std::string &table_name,
                   const std::string &column_name);
bool add_column_if_missing(
  sqlite3 *database_handle, const std::string &table_name,
  const std::string &column_name,
  const std::string &column_definition);
bool open_database_or_send_error(
  const SqliteConnection &database,
  httplib::Response      &response);
bool too_many_recent_submissions(
  sqlite3 *database_handle, const std::string &table_name,
  const std::string &visitor_ip_hash, int max_per_hour);

// ---------- reactions ----------

bool visitor_has_reacted(
  sqlite3 *database_handle, const std::string &post_slug,
  const std::string &visitor_ip_hash);
int count_approved_likes_for_post(
  const std::string &post_slug);
int  count_reactions_for_post(sqlite3 *database_handle,
                              const std::string &post_slug);
bool add_reaction(sqlite3           *database_handle,
                  const std::string &post_slug,
                  const std::string &visitor_ip_hash);
bool remove_reaction(sqlite3           *database_handle,
                     const std::string &post_slug,
                     const std::string &visitor_ip_hash);
void send_reaction_state_response(
  httplib::Response &response, const std::string &post_slug,
  int reaction_count, bool visitor_has_reacted_now);
void handle_get_reaction_state(
  const httplib::Request &request,
  httplib::Response      &response);
void handle_toggle_reaction(const httplib::Request &request,
                            httplib::Response &response);
bool init_reactions_db();
void register_reaction_routes(httplib::Server &server);

// ---------- messages (guestbook and comments) ----------

std::string
     read_reply_text(const std::string &request_body);
bool is_allowed_origin(const httplib::Request &request);
std::string
  sign_message_token(const std::string &issued_at_text,
                     const std::string &visitor_ip_hash);
std::string
     make_message_token(const std::string &visitor_ip_hash);
bool is_message_token_valid(
  const std::string &token,
  const std::string &visitor_ip_hash);
bool message_text_seen_recently(
  sqlite3           *database_handle,
  const std::string &message_text);
std::string
  find_message_spam_reason(sqlite3 *database_handle,
                           const std::string &name,
                           const std::string &website,
                           const std::string &message_text);
sqlite3_int64 insert_message(
  sqlite3 *database_handle, const std::string &name,
  const std::string &website,
  const std::string &message_text, const std::string &page,
  const std::string &visitor_ip_hash,
  const std::string &status,
  const std::string &flag_reason);
json list_messages_json(sqlite3           *database_handle,
                        const std::string &status_filter,
                        bool include_private_fields,
                        const std::string &page_filter);
bool approve_message(sqlite3           *database_handle,
                     sqlite3_int64      message_id,
                     const std::string &reply_text);
bool reject_message(sqlite3      *database_handle,
                    sqlite3_int64 message_id);
bool reply_to_message(sqlite3           *database_handle,
                      sqlite3_int64      message_id,
                      const std::string &reply_text);
void handle_get_message_token(
  const httplib::Request &request,
  httplib::Response      &response);
void handle_post_message(const httplib::Request &request,
                         httplib::Response      &response);
void handle_get_messages(const httplib::Request &request,
                         httplib::Response      &response);
void handle_get_pending_messages(
  const httplib::Request &request,
  httplib::Response      &response);
void handle_get_recent_messages(
  const httplib::Request &request,
  httplib::Response      &response);
void handle_approve_message(const httplib::Request &request,
                            httplib::Response &response);
void handle_reject_message(const httplib::Request &request,
                           httplib::Response &response);
void handle_reply_to_message(
  const httplib::Request &request,
  httplib::Response      &response);
bool init_messages_db();
void register_message_routes(httplib::Server &server);

// ---------- webmentions: fetching source pages safely
// ----------

// Splits the http(s) URLs this file fetches, not a general
// URL parser
struct ParsedUrl {
    std::string scheme;
    std::string host;
    std::string path;
    bool        parsed_ok = false;
};

ParsedUrl parse_url(const std::string &full_url);
bool      is_public_ipv4(uint32_t address);
uint32_t  read_ipv4_from_bytes(const uint8_t *bytes);
bool      is_public_ipv6(const in6_addr &address);
bool      is_public_socket_address(const sockaddr &address);
std::optional<std::string>
  resolve_public_address(const std::string &host);

struct FetchTarget {
    std::string scheme;
    std::string authority;
    std::string host;
    std::string path;
};

std::optional<FetchTarget>
  parse_fetch_target(const std::string &full_url);
std::string
  resolve_redirect_location(const FetchTarget &current,
                            const std::string &location);
// final_status is set to the last HTTP status received, or
// 0 when no response arrived
std::optional<std::string>
  fetch_url_body(const std::string &start_url,
                 int               *final_status = nullptr);

// ---------- webmentions: reading source pages ----------

size_t
  find_link_to_target(const std::string &source_page_html,
                      const std::string &target_url);
std::string classify_mention_relationship_type(
  const std::string &source_page_html,
  size_t             link_position);
void append_utf8(std::string &output_text,
                 uint32_t     code_point);
std::string
     decode_html_entities(const std::string &input_text);
bool class_value_has_all_classes(
  const std::string              &class_value,
  const std::vector<std::string> &required_classes);
size_t find_class_attribute_with_classes(
  const std::string              &html,
  const std::vector<std::string> &required_classes,
  size_t                          search_start = 0);
size_t find_attribute_with_tokens(
  const std::string              &html,
  const std::string              &attribute_name,
  const std::vector<std::string> &required_tokens,
  size_t                          search_start = 0);
std::string read_class_value_of_link_tag(
  const std::string &source_page_html,
  size_t             link_position);

struct MentionAuthor {
    std::string display_name;
    std::string profile_url;
    std::string photo_url;
};

struct HtmlElement {
    std::string tag_name;
    std::string opening_tag;
    std::string inner_html;
};

std::string collapse_whitespace(const std::string &text);
std::optional<HtmlElement>
  read_element_at(const std::string &html,
                  size_t position_in_opening_tag);
std::string
  read_attribute_value(const std::string &opening_tag,
                       const std::string &attribute_name);
std::string read_property_value(const HtmlElement &element,
                                bool is_url_property);
std::string
  read_property_inside(const HtmlElement &card,
                       const std::string &property_class,
                       bool               is_url_property);
std::optional<size_t> find_entry_start_before(
  const std::string &source_page_html,
  size_t             link_position);
std::string make_absolute_url(const std::string &source_url,
                              const std::string &reference);
MentionAuthor
  read_author_from_card(const HtmlElement &card);
MentionAuthor
  read_author_at(const std::string &source_page_html,
                 size_t             attribute_position);
size_t
  find_author_element(const std::string &source_page_html,
                      size_t             search_start);
MentionAuthor
  find_rel_author(const std::string &source_page_html);
MentionAuthor
  extract_author(const std::string &source_page_html,
                 size_t             link_position);
std::string strip_html_tags(const std::string &html);
size_t      find_element_end(const std::string &html,
                             size_t             content_start,
                             const std::string &tag_name);
std::string extract_content_excerpt(
  const std::string &source_page_html);

// ---------- webmentions: storage, queue, handlers and
// routes
// ----------

// A webmention waiting for the worker to fetch its source.
// target is kept exactly as the sender wrote it, since the
// source page has to link to that spelling
struct QueuedWebmention {
    sqlite3_int64 id = 0;
    std::string   source;
    std::string   target;
    std::string   ip_hash;
};

bool is_webmention_target_page(
  const std::string &target_url);
std::string
  canonical_target_url(const std::string &target_url);
std::string find_stored_source_spelling(
  sqlite3 *database_handle, const std::string &source_url,
  const std::string &target_page_url);
int  count_queued_webmentions(sqlite3 *database_handle);
bool queue_webmention(sqlite3           *database_handle,
                      const std::string &source_url,
                      const std::string &target_url,
                      const std::string &visitor_ip_hash);
std::optional<QueuedWebmention>
     claim_next_queued_webmention(sqlite3 *database_handle);
bool finish_queued_webmention(
  sqlite3 *database_handle, sqlite3_int64 queue_id,
  const std::string &final_status);
int count_recent_mentions_from_host(
  sqlite3 *database_handle, const std::string &source_url);
std::string find_webmention_spam_reason(
  sqlite3             *database_handle,
  const std::string   &relationship_type,
  const std::string   &source_url,
  const MentionAuthor &author,
  const std::string   &content_excerpt);
bool mark_webmention_source_gone(
  sqlite3 *database_handle, const std::string &source_url,
  const std::string &target_page_url);
bool upsert_webmention_record(
  sqlite3 *database_handle, const std::string &source_url,
  const std::string   &target_url,
  const std::string   &relationship_type,
  const MentionAuthor &author,
  const std::string   &content_excerpt,
  const std::string   &visitor_ip_hash,
  const std::string   &status,
  const std::string   &flag_reason);
json list_webmentions_json(
  sqlite3           *database_handle,
  const std::string &status_filter,
  const std::string &target_url_filter,
  bool               include_private_fields);
bool set_webmention_status(sqlite3      *database_handle,
                           sqlite3_int64 mention_id,
                           const std::string &new_status);
void process_queued_webmention(
  const QueuedWebmention &queued);
bool process_next_queued_webmention();
void prune_old_webmention_queue_rows();
void run_webmention_worker();
void handle_post_webmention(const httplib::Request &request,
                            httplib::Response &response);
void handle_get_webmentions(const httplib::Request &request,
                            httplib::Response &response);
void handle_get_pending_webmentions(
  const httplib::Request &request,
  httplib::Response      &response);
void handle_set_webmention_status(
  const httplib::Request &request,
  httplib::Response      &response,
  const std::string      &new_status);
bool init_webmention_db();
void register_webmention_routes(httplib::Server &server);

// ---------- server ----------

#endif // LOREKEEPER_TEST_HPP
