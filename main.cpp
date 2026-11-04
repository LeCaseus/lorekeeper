#include "httplib.h"
#include "vendor/nlohmann/json.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <ctime>
#include <iomanip>
#include <optional>
#include <openssl/evp.h>
#include <regex>
#include <sqlite3.h>
#include <sstream>
#include <string>

using json = nlohmann::json;

std::string envValueOrDefault(const char *envVarName, const std::string &fallbackValue) {
  const char *foundValue = std::getenv(envVarName);
  return foundValue ? std::string(foundValue) : fallbackValue;
}

const std::string reactionsDbFilePath = envValueOrDefault("LOREKEEPER_REACTIONS_DB", "/data/reactions.db");
// The env var and filename keep the old "guestbook" name so the existing deployment and volume mount keep working
const std::string messagesDbFilePath = envValueOrDefault("LOREKEEPER_GUESTBOOK_DB", "/data/guestbook.db");
const std::string webmentionDbFilePath = envValueOrDefault("LOREKEEPER_WEBMENTION_DB", "/data/webmention.db");
const std::string siteBaseUrl = envValueOrDefault("LOREKEEPER_SITE_BASE_URL", "https://cheztervargas.com");
const int serverPortNumber = std::stoi(envValueOrDefault("LOREKEEPER_PORT", "3050"));

const std::string guestbookPage = "guestbook";
const std::string blogPagePrefix = "blog/";
const std::string notesPagePrefix = "notes/";
const size_t maxPageLength = 120;
const size_t maxMessageLength = 1000;
const int maxMessagesPerHour = 5;
const int maxWebmentionsPerHour = 10;
const int authorReactionCount = 1;

std::string trimWhitespace(const std::string &inputText) {
  size_t firstNonSpace = inputText.find_first_not_of(" \t\r\n");
  if (firstNonSpace == std::string::npos) return "";
  size_t lastNonSpace = inputText.find_last_not_of(" \t\r\n");
  return inputText.substr(firstNonSpace, lastNonSpace - firstNonSpace + 1);
}

std::string hashIpAddress(const std::string &ipAddress) {
  unsigned char digestBytes[EVP_MAX_MD_SIZE];
  unsigned int digestLength = 0;

  EVP_MD_CTX *digestContext = EVP_MD_CTX_new();
  EVP_DigestInit_ex(digestContext, EVP_sha256(), nullptr);
  EVP_DigestUpdate(digestContext, ipAddress.c_str(), ipAddress.size());
  EVP_DigestFinal_ex(digestContext, digestBytes, &digestLength);
  EVP_MD_CTX_free(digestContext);

  std::stringstream hexDigest;
  for (unsigned int i = 0; i < digestLength; i++) {
    hexDigest << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(digestBytes[i]);
  }
  return hexDigest.str();
}

std::string getVisitorIpAddress(const httplib::Request &request) {
  std::string realIpHeaderValue = request.get_header_value("X-Real-IP");
  if (!realIpHeaderValue.empty()) return realIpHeaderValue;
  return request.remote_addr;
}

bool hasPrefix(const std::string &text, const std::string &prefix) {
  return text.compare(0, prefix.size(), prefix) == 0;
}

bool isValidSlug(const std::string &candidateSlug) {
  return !candidateSlug.empty() &&
         std::all_of(candidateSlug.begin(), candidateSlug.end(), [](unsigned char character) {
           return std::isalnum(character) || character == '-';
         });
}

bool isValidId(const std::string &candidateIdText) {
  const size_t maxIdDigits = 18;
  return !candidateIdText.empty() && candidateIdText.size() <= maxIdDigits &&
         std::all_of(candidateIdText.begin(), candidateIdText.end(), [](unsigned char character) {
           return std::isdigit(character);
         });
}

bool isValidPage(const std::string &candidatePage) {
  if (candidatePage.size() > maxPageLength) return false;
  if (candidatePage == guestbookPage) return true;
  if (hasPrefix(candidatePage, blogPagePrefix)) return isValidSlug(candidatePage.substr(blogPagePrefix.size()));
  if (hasPrefix(candidatePage, notesPagePrefix)) return isValidId(candidatePage.substr(notesPagePrefix.size()));
  return false;
}

bool isUrlOnThisSite(const std::string &url) {
  return url == siteBaseUrl || hasPrefix(url, siteBaseUrl + "/");
}

std::string getStringField(const json &jsonObject, const std::string &fieldName,
                           const std::string &fallbackValue = "") {
  auto foundField = jsonObject.find(fieldName);
  if (foundField == jsonObject.end() || !foundField->is_string()) return fallbackValue;
  return foundField->get<std::string>();
}

// replace keeps invalid UTF-8 from scraped pages from throwing when a list is serialized
void sendJson(httplib::Response &response, int statusCode, const json &body) {
  response.status = statusCode;
  response.set_content(body.dump(-1, ' ', false, json::error_handler_t::replace), "application/json");
}

void sendMessageError(httplib::Response &response, int statusCode, const std::string &errorText) {
  sendJson(response, statusCode, json{{"message", errorText}});
}

std::optional<std::string> getSlugParamOrSendNotFound(const httplib::Request &request, httplib::Response &response) {
  std::string postSlug = request.path_params.at("slug");
  if (isValidSlug(postSlug)) return postSlug;

  response.status = 404;
  response.set_content("not found", "text/plain");
  return std::nullopt;
}

std::optional<sqlite3_int64> getIdParamOrSendNotFound(const httplib::Request &request, httplib::Response &response) {
  std::string idText = request.path_params.at("id");
  if (isValidId(idText)) return std::stoll(idText);

  response.status = 404;
  return std::nullopt;
}

class SqliteConnection {
public:
  explicit SqliteConnection(const std::string &databaseFilePath) {
    openedSuccessfully = sqlite3_open(databaseFilePath.c_str(), &databaseHandle) == SQLITE_OK;
  }

  ~SqliteConnection() {
    if (databaseHandle) sqlite3_close(databaseHandle);
  }

  SqliteConnection(const SqliteConnection &) = delete;
  SqliteConnection &operator=(const SqliteConnection &) = delete;

  bool isOpen() const { return openedSuccessfully; }
  sqlite3 *handle() const { return databaseHandle; }

private:
  sqlite3 *databaseHandle = nullptr;
  bool openedSuccessfully = false;
};

class SqliteStatement {
public:
  SqliteStatement(sqlite3 *openDatabaseHandle, const std::string &sqlQuery) : databaseHandle(openDatabaseHandle) {
    sqlite3_prepare_v2(databaseHandle, sqlQuery.c_str(), -1, &statement, nullptr);
  }

  ~SqliteStatement() { sqlite3_finalize(statement); }

  SqliteStatement(const SqliteStatement &) = delete;
  SqliteStatement &operator=(const SqliteStatement &) = delete;

  bool isPrepared() const { return statement != nullptr; }

  void bindText(int bindIndex, const std::string &value) {
    sqlite3_bind_text(statement, bindIndex, value.c_str(), -1, SQLITE_TRANSIENT);
  }

  void bindOptionalText(int bindIndex, const std::string &value) {
    if (value.empty()) {
      sqlite3_bind_null(statement, bindIndex);
      return;
    }
    bindText(bindIndex, value);
  }

  void bindInt64(int bindIndex, sqlite3_int64 value) { sqlite3_bind_int64(statement, bindIndex, value); }

  bool stepRow() { return sqlite3_step(statement) == SQLITE_ROW; }

  void execute() { sqlite3_step(statement); }

  bool executeAndCheckAnyRowChanged() {
    sqlite3_step(statement);
    return sqlite3_changes(databaseHandle) > 0;
  }

  int columnInt(int columnIndex) const { return sqlite3_column_int(statement, columnIndex); }

  sqlite3_int64 columnInt64(int columnIndex) const { return sqlite3_column_int64(statement, columnIndex); }

  json columnTextOrNull(int columnIndex) const {
    const unsigned char *rawText = sqlite3_column_text(statement, columnIndex);
    if (!rawText) return nullptr;
    return std::string(reinterpret_cast<const char *>(rawText));
  }

private:
  sqlite3 *databaseHandle;
  sqlite3_stmt *statement = nullptr;
};

bool openDatabaseOrSendError(const SqliteConnection &database, httplib::Response &response) {
  if (database.isOpen()) return true;
  sendJson(response, 500, json{{"error", "db_open_failed"}});
  return false;
}

bool tooManyRecentSubmissions(sqlite3 *databaseHandle, const std::string &tableName,
                              const std::string &visitorIpHash, int maxPerHour) {
  SqliteStatement statement(databaseHandle,
                            "SELECT COUNT(*) FROM " + tableName +
                              " WHERE ip_hash = ? AND created_at > datetime('now', '-1 hour')");
  if (!statement.isPrepared()) return false;

  statement.bindText(1, visitorIpHash);
  return statement.stepRow() && statement.columnInt(0) >= maxPerHour;
}

// WARN: Not a general URL parser, will upgrade later.
struct ParsedUrl {
  std::string scheme;
  std::string host;
  std::string path;
  bool parsedOk = false;
};

ParsedUrl parseUrl(const std::string &fullUrl) {
  ParsedUrl result;
  size_t schemeEnd = fullUrl.find("://");
  if (schemeEnd == std::string::npos) return result;

  size_t hostStart = schemeEnd + 3;
  size_t pathStart = fullUrl.find('/', hostStart);
  bool hasPath = pathStart != std::string::npos;

  result.scheme = fullUrl.substr(0, schemeEnd);
  result.host = hasPath ? fullUrl.substr(hostStart, pathStart - hostStart) : fullUrl.substr(hostStart);
  result.path = hasPath ? fullUrl.substr(pathStart) : "/";
  result.parsedOk = !result.host.empty();
  return result;
}

std::optional<std::string> fetchUrlBody(const std::string &targetUrl) {
  ParsedUrl parsed = parseUrl(targetUrl);
  if (!parsed.parsedOk) return std::nullopt;

  httplib::Client httpClient(parsed.scheme + "://" + parsed.host);
  httpClient.set_follow_location(true);
  httpClient.set_connection_timeout(5);
  httpClient.set_read_timeout(5);

  auto fetchResult = httpClient.Get(parsed.path.c_str());
  if (!fetchResult || fetchResult->status != 200) return std::nullopt;
  return fetchResult->body;
}

bool visitorHasReacted(sqlite3 *databaseHandle, const std::string &postSlug, const std::string &visitorIpHash) {
  SqliteStatement statement(databaseHandle, "SELECT 1 FROM reaction_log WHERE slug = ? AND ip_hash = ?");
  if (!statement.isPrepared()) return false;

  statement.bindText(1, postSlug);
  statement.bindText(2, visitorIpHash);
  return statement.stepRow();
}

int countApprovedLikesForPost(const std::string &postSlug) {
  SqliteConnection database(webmentionDbFilePath);
  if (!database.isOpen()) return 0;

  std::string postUrl = siteBaseUrl + "/blog/" + postSlug + "/";
  SqliteStatement statement(database.handle(),
                            "SELECT COUNT(*) FROM webmention_log "
                            "WHERE type = 'like' AND status = 'approved' AND target IN (?, ?)");
  if (!statement.isPrepared()) return 0;

  statement.bindText(1, postUrl);
  statement.bindText(2, postUrl.substr(0, postUrl.size() - 1));
  return statement.stepRow() ? statement.columnInt(0) : 0;
}

int countReactionsForPost(sqlite3 *databaseHandle, const std::string &postSlug) {
  SqliteStatement statement(databaseHandle, "SELECT COUNT(*) FROM reaction_log WHERE slug = ?");
  if (!statement.isPrepared()) return authorReactionCount;

  statement.bindText(1, postSlug);
  int visitorReactionCount = statement.stepRow() ? statement.columnInt(0) : 0;
  return visitorReactionCount + authorReactionCount + countApprovedLikesForPost(postSlug);
}

void addReaction(sqlite3 *databaseHandle, const std::string &postSlug, const std::string &visitorIpHash) {
  SqliteStatement statement(databaseHandle, "INSERT INTO reaction_log(slug, ip_hash, reacted_at) VALUES (?, ?, ?)");
  if (!statement.isPrepared()) return;

  statement.bindText(1, postSlug);
  statement.bindText(2, visitorIpHash);
  statement.bindInt64(3, static_cast<sqlite3_int64>(std::time(nullptr)));
  statement.execute();
}

void removeReaction(sqlite3 *databaseHandle, const std::string &postSlug, const std::string &visitorIpHash) {
  SqliteStatement statement(databaseHandle, "DELETE FROM reaction_log WHERE slug = ? AND ip_hash = ?");
  if (!statement.isPrepared()) return;

  statement.bindText(1, postSlug);
  statement.bindText(2, visitorIpHash);
  statement.execute();
}

void sendReactionStateResponse(httplib::Response &response, const std::string &postSlug,
                               int reactionCount, bool visitorHasReactedNow) {
  sendJson(response, 200, json{{"slug", postSlug}, {"count", reactionCount}, {"reacted", visitorHasReactedNow}});
}

void handleGetReactionState(const httplib::Request &request, httplib::Response &response) {
  std::optional<std::string> postSlug = getSlugParamOrSendNotFound(request, response);
  if (!postSlug) return;

  std::string visitorIpHash = hashIpAddress(getVisitorIpAddress(request));

  SqliteConnection database(reactionsDbFilePath);
  if (!openDatabaseOrSendError(database, response)) return;

  bool visitorHasReactedNow = visitorHasReacted(database.handle(), *postSlug, visitorIpHash);
  int reactionCount = countReactionsForPost(database.handle(), *postSlug);
  sendReactionStateResponse(response, *postSlug, reactionCount, visitorHasReactedNow);
}

void handleToggleReaction(const httplib::Request &request, httplib::Response &response) {
  std::optional<std::string> postSlug = getSlugParamOrSendNotFound(request, response);
  if (!postSlug) return;

  std::string visitorIpHash = hashIpAddress(getVisitorIpAddress(request));

  SqliteConnection database(reactionsDbFilePath);
  if (!openDatabaseOrSendError(database, response)) return;

  sqlite3_exec(database.handle(), "BEGIN TRANSACTION;", nullptr, nullptr, nullptr);

  bool visitorHasReactedNow = !visitorHasReacted(database.handle(), *postSlug, visitorIpHash);
  if (visitorHasReactedNow) {
    addReaction(database.handle(), *postSlug, visitorIpHash);
  } else {
    removeReaction(database.handle(), *postSlug, visitorIpHash);
  }

  sqlite3_exec(database.handle(), "COMMIT;", nullptr, nullptr, nullptr);

  int reactionCount = countReactionsForPost(database.handle(), *postSlug);
  sendReactionStateResponse(response, *postSlug, reactionCount, visitorHasReactedNow);
}

void initReactionsDb() {
  SqliteConnection database(reactionsDbFilePath);
  if (!database.isOpen()) return;

  const char *createTableSql =
    "CREATE TABLE IF NOT EXISTS reaction_log ("
    "  slug       TEXT NOT NULL,"
    "  ip_hash    TEXT NOT NULL,"
    "  reacted_at INTEGER NOT NULL,"
    "  PRIMARY KEY (slug, ip_hash)"
    ");";
  sqlite3_exec(database.handle(), createTableSql, nullptr, nullptr, nullptr);
}

void registerReactionRoutes(httplib::Server &server) {
  server.Get("/api/reactions/:slug", handleGetReactionState);
  server.Post("/api/reactions/:slug", handleToggleReaction);
}

std::string readReplyText(const std::string &requestBody) {
  json parsedBody = json::parse(requestBody, nullptr, false);
  if (!parsedBody.is_object()) return "";
  return trimWhitespace(getStringField(parsedBody, "reply_message"));
}

sqlite3_int64 insertMessage(sqlite3 *databaseHandle, const json &submittedMessage,
                            const std::string &page, const std::string &visitorIpHash) {
  SqliteStatement statement(databaseHandle,
                            "INSERT INTO messages (name, website, email, message, ip_hash, page) "
                            "VALUES (?, ?, ?, ?, ?, ?)");
  if (!statement.isPrepared()) return 0;

  statement.bindOptionalText(1, trimWhitespace(getStringField(submittedMessage, "name")));
  statement.bindOptionalText(2, trimWhitespace(getStringField(submittedMessage, "website")));
  statement.bindOptionalText(3, trimWhitespace(getStringField(submittedMessage, "email")));
  statement.bindText(4, getStringField(submittedMessage, "message"));
  statement.bindText(5, visitorIpHash);
  statement.bindText(6, page);
  statement.execute();
  return sqlite3_last_insert_rowid(databaseHandle);
}

json listMessagesJson(sqlite3 *databaseHandle, const std::string &statusFilter,
                      bool includePrivateFields, const std::string &pageFilter) {
  json messagesJson = json::array();
  bool hasPageFilter = !pageFilter.empty();

  std::string sqlQuery =
    "SELECT id, name, website, email, message, reply_message, ip_hash, created_at, page "
    "FROM messages WHERE status = ?";
  if (hasPageFilter) sqlQuery += " AND page = ?";
  sqlQuery += " ORDER BY created_at DESC";

  SqliteStatement statement(databaseHandle, sqlQuery);
  if (!statement.isPrepared()) return messagesJson;

  statement.bindText(1, statusFilter);
  if (hasPageFilter) statement.bindText(2, pageFilter);

  while (statement.stepRow()) {
    json message;
    message["id"] = statement.columnInt64(0);
    message["name"] = statement.columnTextOrNull(1);
    message["website"] = statement.columnTextOrNull(2);
    message["message"] = statement.columnTextOrNull(4);
    message["reply_message"] = statement.columnTextOrNull(5);
    message["created_at"] = statement.columnTextOrNull(7);
    message["page"] = statement.columnTextOrNull(8);
    if (includePrivateFields) {
      message["email"] = statement.columnTextOrNull(3);
      message["ip_hash"] = statement.columnTextOrNull(6);
    }
    messagesJson.push_back(message);
  }
  return messagesJson;
}

bool approveMessage(sqlite3 *databaseHandle, sqlite3_int64 messageId, const std::string &replyText) {
  bool hasReply = !replyText.empty();
  SqliteStatement statement(
    databaseHandle,
    hasReply
      ? "UPDATE messages SET status = 'approved', reply_message = ?, replied_at = datetime('now') WHERE id = ?"
      : "UPDATE messages SET status = 'approved' WHERE id = ?");
  if (!statement.isPrepared()) return false;

  if (hasReply) statement.bindText(1, replyText);
  statement.bindInt64(hasReply ? 2 : 1, messageId);
  return statement.executeAndCheckAnyRowChanged();
}

bool rejectMessage(sqlite3 *databaseHandle, sqlite3_int64 messageId) {
  SqliteStatement statement(databaseHandle, "DELETE FROM messages WHERE id = ?");
  if (!statement.isPrepared()) return false;

  statement.bindInt64(1, messageId);
  return statement.executeAndCheckAnyRowChanged();
}

bool replyToMessage(sqlite3 *databaseHandle, sqlite3_int64 messageId, const std::string &replyText) {
  SqliteStatement statement(databaseHandle,
                            "UPDATE messages SET reply_message = ?, replied_at = datetime('now') "
                            "WHERE id = ? AND status = 'approved'");
  if (!statement.isPrepared()) return false;

  statement.bindText(1, replyText);
  statement.bindInt64(2, messageId);
  return statement.executeAndCheckAnyRowChanged();
}

void handlePostMessage(const httplib::Request &request, httplib::Response &response) {
  json submittedMessage = json::parse(request.body, nullptr, false);
  if (!submittedMessage.is_object()) {
    sendMessageError(response, 400, "invalid request body");
    return;
  }

  std::string messageText = trimWhitespace(getStringField(submittedMessage, "message"));
  if (messageText.empty()) {
    sendMessageError(response, 400, "message can't be empty.");
    return;
  }
  if (messageText.size() > maxMessageLength) {
    sendMessageError(response, 400, "message is too long.");
    return;
  }
  submittedMessage["message"] = messageText;

  std::string page = getStringField(submittedMessage, "page", guestbookPage);
  if (!isValidPage(page)) {
    sendMessageError(response, 400, "invalid page.");
    return;
  }

  std::string visitorIpHash = hashIpAddress(getVisitorIpAddress(request));

  SqliteConnection database(messagesDbFilePath);
  if (!openDatabaseOrSendError(database, response)) return;

  if (tooManyRecentSubmissions(database.handle(), "messages", visitorIpHash, maxMessagesPerHour)) {
    response.status = 429;
    return;
  }

  sqlite3_int64 newMessageId = insertMessage(database.handle(), submittedMessage, page, visitorIpHash);
  sendJson(response, 201, json{{"id", newMessageId}});
}

void handleGetMessages(const httplib::Request &request, httplib::Response &response) {
  std::string pageFilter = request.has_param("page") ? request.get_param_value("page") : guestbookPage;
  if (!isValidPage(pageFilter)) {
    response.status = 400;
    return;
  }

  SqliteConnection database(messagesDbFilePath);
  if (!openDatabaseOrSendError(database, response)) return;
  sendJson(response, 200, listMessagesJson(database.handle(), "approved", false, pageFilter));
}

void handleGetPendingMessages(const httplib::Request &request, httplib::Response &response) {
  SqliteConnection database(messagesDbFilePath);
  if (!openDatabaseOrSendError(database, response)) return;
  sendJson(response, 200, listMessagesJson(database.handle(), "pending", true, ""));
}

void handleApproveMessage(const httplib::Request &request, httplib::Response &response) {
  std::optional<sqlite3_int64> messageId = getIdParamOrSendNotFound(request, response);
  if (!messageId) return;

  SqliteConnection database(messagesDbFilePath);
  if (!openDatabaseOrSendError(database, response)) return;
  response.status = approveMessage(database.handle(), *messageId, readReplyText(request.body)) ? 200 : 404;
}

void handleRejectMessage(const httplib::Request &request, httplib::Response &response) {
  std::optional<sqlite3_int64> messageId = getIdParamOrSendNotFound(request, response);
  if (!messageId) return;

  SqliteConnection database(messagesDbFilePath);
  if (!openDatabaseOrSendError(database, response)) return;
  response.status = rejectMessage(database.handle(), *messageId) ? 200 : 404;
}

void handleReplyToMessage(const httplib::Request &request, httplib::Response &response) {
  std::optional<sqlite3_int64> messageId = getIdParamOrSendNotFound(request, response);
  if (!messageId) return;

  std::string replyText = readReplyText(request.body);
  if (replyText.empty()) {
    sendMessageError(response, 400, "reply_message can't be empty.");
    return;
  }

  SqliteConnection database(messagesDbFilePath);
  if (!openDatabaseOrSendError(database, response)) return;
  response.status = replyToMessage(database.handle(), *messageId, replyText) ? 200 : 404;
}

void initMessagesDb() {
  SqliteConnection database(messagesDbFilePath);
  if (!database.isOpen()) return;

  const char *createTableSql =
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
  sqlite3_exec(database.handle(), createTableSql, nullptr, nullptr, nullptr);

  const char *createIndexSql =
    "CREATE INDEX IF NOT EXISTS idx_messages_ip_created ON messages(ip_hash, created_at);";
  sqlite3_exec(database.handle(), createIndexSql, nullptr, nullptr, nullptr);
}

void registerMessageRoutes(httplib::Server &server) {
  server.Post("/api/messages", handlePostMessage);
  server.Get("/api/messages", handleGetMessages);
  server.Get("/api/messages/pending", handleGetPendingMessages);
  server.Post("/api/messages/:id/approve", handleApproveMessage);
  server.Post("/api/messages/:id/reject", handleRejectMessage);
  server.Post("/api/messages/:id/reply", handleReplyToMessage);
}

bool sourcePageLinksToTarget(const std::string &sourcePageHtml, const std::string &targetUrl) {
  return sourcePageHtml.find(targetUrl) != std::string::npos;
}

// WARN: No real DOM/mf2 parsing yet but good enough to pre-sort the moderation queue
std::string classifyMentionRelationshipType(const std::string &sourcePageHtml, const std::string &targetUrl) {
  size_t targetPosition = sourcePageHtml.find(targetUrl);
  if (targetPosition == std::string::npos) return "mention";

  size_t windowStartPosition = targetPosition > 500 ? targetPosition - 500 : 0;
  std::string precedingHtmlWindow = sourcePageHtml.substr(windowStartPosition, targetPosition - windowStartPosition);

  if (precedingHtmlWindow.find("u-in-reply-to") != std::string::npos) return "reply";
  if (precedingHtmlWindow.find("u-like-of") != std::string::npos) return "like";
  if (precedingHtmlWindow.find("u-repost-of") != std::string::npos) return "repost";
  return "mention";
}

struct MentionAuthor {
  std::string displayName;
  std::string profileUrl;
  std::string photoUrl;
};

std::string firstCaptureOrEmpty(const std::string &text, const std::regex &pattern) {
  std::smatch match;
  return std::regex_search(text, match, pattern) ? match[1].str() : "";
}

// WARN: Same issue as above
MentionAuthor extractAuthorHcard(const std::string &sourcePageHtml) {
  static const std::regex hcardMarkerPattern(R"(class=["'][^"']*\bp-author\b[^"']*\bh-card\b[^"']*["'])");
  static const std::regex singleTagPattern(
    R"(<a[^>]*class=["'][^"']*\bp-author\b[^"']*\bh-card\b[^"']*["'][^>]*href=["']([^"']+)["'][^>]*>([^<]*)</a>)");
  static const std::regex nameTagPattern(R"(class=["'][^"']*\bp-name\b[^"']*["'][^>]*>([^<]*)<)");
  static const std::regex urlTagPattern(R"(class=["'][^"']*\bu-url\b[^"']*["'][^>]*href=["']([^"']+)["'])");
  static const std::regex photoTagPattern(R"(class=["'][^"']*\bu-photo\b[^"']*["'][^>]*src=["']([^"']+)["'])");

  MentionAuthor author;

  std::smatch hcardMarkerMatch;
  if (!std::regex_search(sourcePageHtml, hcardMarkerMatch, hcardMarkerPattern)) return author;

  size_t openingTagStart = sourcePageHtml.rfind('<', hcardMarkerMatch.position(0));
  if (openingTagStart == std::string::npos) return author;

  size_t searchWindowEnd = std::min(sourcePageHtml.size(), openingTagStart + 800);
  std::string searchWindow = sourcePageHtml.substr(openingTagStart, searchWindowEnd - openingTagStart);

  std::smatch singleTagMatch;
  if (std::regex_search(searchWindow, singleTagMatch, singleTagPattern)) {
    author.profileUrl = singleTagMatch[1].str();
    author.displayName = trimWhitespace(singleTagMatch[2].str());
  } else {
    author.displayName = trimWhitespace(firstCaptureOrEmpty(searchWindow, nameTagPattern));
    author.profileUrl = firstCaptureOrEmpty(searchWindow, urlTagPattern);
  }
  author.photoUrl = firstCaptureOrEmpty(searchWindow, photoTagPattern);
  return author;
}

std::string stripHtmlTags(const std::string &html) {
  std::string plainText;
  plainText.reserve(html.size());
  bool insideTag = false;
  for (char character : html) {
    if (character == '<') {
      insideTag = true;
      continue;
    }
    if (character == '>') {
      insideTag = false;
      continue;
    }
    if (!insideTag) plainText += character;
  }
  return plainText;
}

std::string extractContentExcerpt(const std::string &sourcePageHtml) {
  static const std::regex econtentMarkerPattern(R"(class=["'][^"']*\be-content\b[^"']*["'])");
  static const std::regex whitespaceRunPattern(R"(\s+)");
  const size_t excerptSearchLength = 2000;
  const size_t maxExcerptChars = 280;

  std::smatch econtentMarkerMatch;
  if (!std::regex_search(sourcePageHtml, econtentMarkerMatch, econtentMarkerPattern)) return "";

  size_t contentTagEnd = sourcePageHtml.find('>', econtentMarkerMatch.position(0));
  if (contentTagEnd == std::string::npos) return "";

  size_t excerptStart = contentTagEnd + 1;
  size_t excerptEnd = std::min(sourcePageHtml.size(), excerptStart + excerptSearchLength);
  std::string excerptText =
    trimWhitespace(stripHtmlTags(sourcePageHtml.substr(excerptStart, excerptEnd - excerptStart)));
  excerptText = std::regex_replace(excerptText, whitespaceRunPattern, " ");
  if (excerptText.size() <= maxExcerptChars) return excerptText;

  size_t cutPosition = excerptText.rfind(' ', maxExcerptChars);
  if (cutPosition == std::string::npos || cutPosition == 0) cutPosition = maxExcerptChars;
  return excerptText.substr(0, cutPosition) + "…";
}

void upsertWebmentionRecord(sqlite3 *databaseHandle, const std::string &sourceUrl, const std::string &targetUrl,
                            const std::string &relationshipType, const MentionAuthor &author,
                            const std::string &contentExcerpt, const std::string &visitorIpHash) {
  SqliteStatement statement(databaseHandle,
                            "INSERT INTO webmention_log (source, target, type, author_name, author_url, author_photo, content, ip_hash) "
                            "VALUES (?, ?, ?, ?, ?, ?, ?, ?) "
                            "ON CONFLICT(source, target) DO UPDATE SET "
                            "type = excluded.type, author_name = excluded.author_name, "
                            "author_url = excluded.author_url, author_photo = excluded.author_photo, "
                            "content = excluded.content, "
                            "status = 'pending', created_at = datetime('now')");
  if (!statement.isPrepared()) return;

  statement.bindText(1, sourceUrl);
  statement.bindText(2, targetUrl);
  statement.bindText(3, relationshipType);
  statement.bindOptionalText(4, author.displayName);
  statement.bindOptionalText(5, author.profileUrl);
  statement.bindOptionalText(6, author.photoUrl);
  statement.bindOptionalText(7, contentExcerpt);
  statement.bindText(8, visitorIpHash);
  statement.execute();
}

json listWebmentionsJson(sqlite3 *databaseHandle, const std::string &statusFilter,
                         const std::string &targetUrlFilter) {
  json mentionsJson = json::array();
  bool hasTargetFilter = !targetUrlFilter.empty();

  std::string sqlQuery =
    "SELECT id, source, target, type, author_name, author_url, content, created_at "
    "FROM webmention_log WHERE status = ?";
  if (hasTargetFilter) sqlQuery += " AND target = ?";
  sqlQuery += " ORDER BY created_at DESC";

  SqliteStatement statement(databaseHandle, sqlQuery);
  if (!statement.isPrepared()) return mentionsJson;

  statement.bindText(1, statusFilter);
  if (hasTargetFilter) statement.bindText(2, targetUrlFilter);

  while (statement.stepRow()) {
    json mention;
    mention["id"] = statement.columnInt64(0);
    mention["source"] = statement.columnTextOrNull(1);
    mention["target"] = statement.columnTextOrNull(2);
    mention["type"] = statement.columnTextOrNull(3);
    mention["author_name"] = statement.columnTextOrNull(4);
    mention["author_url"] = statement.columnTextOrNull(5);
    mention["content"] = statement.columnTextOrNull(6);
    mention["created_at"] = statement.columnTextOrNull(7);
    mentionsJson.push_back(mention);
  }
  return mentionsJson;
}

bool setWebmentionStatus(sqlite3 *databaseHandle, sqlite3_int64 mentionId, const std::string &newStatus) {
  SqliteStatement statement(databaseHandle, "UPDATE webmention_log SET status = ? WHERE id = ?");
  if (!statement.isPrepared()) return false;

  statement.bindText(1, newStatus);
  statement.bindInt64(2, mentionId);
  return statement.executeAndCheckAnyRowChanged();
}

void handlePostWebmention(const httplib::Request &request, httplib::Response &response) {
  std::string sourceUrl = request.get_param_value("source");
  std::string targetUrl = request.get_param_value("target");

  if (sourceUrl.empty() || targetUrl.empty()) {
    sendJson(response, 400, json{{"error", "source and target are required"}});
    return;
  }
  if (sourceUrl == targetUrl) {
    sendJson(response, 400, json{{"error", "source and target must differ"}});
    return;
  }
  if (!isUrlOnThisSite(targetUrl)) {
    sendJson(response, 400, json{{"error", "target is not on this site"}});
    return;
  }

  std::string visitorIpHash = hashIpAddress(getVisitorIpAddress(request));

  SqliteConnection database(webmentionDbFilePath);
  if (!openDatabaseOrSendError(database, response)) return;

  if (tooManyRecentSubmissions(database.handle(), "webmention_log", visitorIpHash, maxWebmentionsPerHour)) {
    response.status = 429;
    return;
  }

  std::optional<std::string> sourcePageHtml = fetchUrlBody(sourceUrl);
  if (!sourcePageHtml || !sourcePageLinksToTarget(*sourcePageHtml, targetUrl)) {
    sendJson(response, 400, json{{"error", "source does not link to target"}});
    return;
  }

  std::string relationshipType = classifyMentionRelationshipType(*sourcePageHtml, targetUrl);
  MentionAuthor author = extractAuthorHcard(*sourcePageHtml);
  std::string contentExcerpt = extractContentExcerpt(*sourcePageHtml);
  upsertWebmentionRecord(database.handle(), sourceUrl, targetUrl, relationshipType, author, contentExcerpt,
                         visitorIpHash);

  sendJson(response, 202, json{{"status", "accepted"}});
}

void handleGetWebmentions(const httplib::Request &request, httplib::Response &response) {
  SqliteConnection database(webmentionDbFilePath);
  if (!openDatabaseOrSendError(database, response)) return;
  sendJson(response, 200,
           listWebmentionsJson(database.handle(), "approved", request.get_param_value("target")));
}

void handleGetPendingWebmentions(const httplib::Request &request, httplib::Response &response) {
  SqliteConnection database(webmentionDbFilePath);
  if (!openDatabaseOrSendError(database, response)) return;
  sendJson(response, 200, listWebmentionsJson(database.handle(), "pending", ""));
}

void handleSetWebmentionStatus(const httplib::Request &request, httplib::Response &response,
                               const std::string &newStatus) {
  std::optional<sqlite3_int64> mentionId = getIdParamOrSendNotFound(request, response);
  if (!mentionId) return;

  SqliteConnection database(webmentionDbFilePath);
  if (!openDatabaseOrSendError(database, response)) return;
  response.status = setWebmentionStatus(database.handle(), *mentionId, newStatus) ? 200 : 404;
}

void initWebmentionDb() {
  SqliteConnection database(webmentionDbFilePath);
  if (!database.isOpen()) return;

  const char *createTableSql =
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
  sqlite3_exec(database.handle(), createTableSql, nullptr, nullptr, nullptr);

  const char *createIndexSql =
    "CREATE INDEX IF NOT EXISTS idx_webmention_target_status ON webmention_log(target, status);";
  sqlite3_exec(database.handle(), createIndexSql, nullptr, nullptr, nullptr);
}

void registerWebmentionRoutes(httplib::Server &server) {
  server.Post("/api/webmention", handlePostWebmention);
  server.Get("/api/webmentions", handleGetWebmentions);
  server.Get("/api/webmentions/pending", handleGetPendingWebmentions);
  server.Post("/api/webmentions/:id/approve", [](const httplib::Request &request, httplib::Response &response) {
    handleSetWebmentionStatus(request, response, "approved");
  });
  server.Post("/api/webmentions/:id/reject", [](const httplib::Request &request, httplib::Response &response) {
    handleSetWebmentionStatus(request, response, "rejected");
  });
}

void handleHealthCheck(const httplib::Request &request, httplib::Response &response) {
  response.set_content("ok", "text/plain");
}

int main() {
  initReactionsDb();
  initMessagesDb();
  initWebmentionDb();

  httplib::Server server;
  server.set_default_headers({
    {"Access-Control-Allow-Origin", "*"},
    {"Access-Control-Allow-Methods", "GET, POST"},
    {"Access-Control-Allow-Headers", "Content-Type"}
  });

  server.Get("/health", handleHealthCheck);

  registerReactionRoutes(server);
  registerMessageRoutes(server);
  registerWebmentionRoutes(server);

  server.listen("0.0.0.0", serverPortNumber);
}
