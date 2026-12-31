#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>

using esp_err_t = int;
inline constexpr int ESP_OK = 0, ESP_FAIL = -1, ESP_ERR_INVALID_ARG = 258, ESP_ERR_NO_MEM = 257;
enum esp_http_client_method_t { HTTP_METHOD_GET, HTTP_METHOD_POST };
inline constexpr int HTTP_EVENT_ON_HEADER = 1;

struct esp_http_client_event_t {
  int event_id;
  void* user_data;
  const char* header_key;
  const char* header_value;
};

struct esp_http_client_config_t {
  const char* url = nullptr;
  int buffer_size = 0, buffer_size_tx = 0, timeout_ms = 0;
  esp_err_t (*crt_bundle_attach)(void*) = nullptr;
  esp_http_client_method_t method = HTTP_METHOD_GET;
  bool keep_alive_enable = false;
  bool disable_auto_redirect = false;
  esp_err_t (*event_handler)(esp_http_client_event_t*) = nullptr;
  void* user_data = nullptr;
};

struct MockEspHttpClient {
  std::string url;
  esp_http_client_method_t method = HTTP_METHOD_GET;
  int timeoutMs = 0;
  bool keepAlive = false;
  bool disableAutoRedirect = false;
  esp_err_t (*crtBundleAttach)(void*) = nullptr;
  esp_err_t (*eventHandler)(esp_http_client_event_t*) = nullptr;
  void* userData = nullptr;
  std::map<std::string, std::string> headers;
};

using esp_http_client_handle_t = MockEspHttpClient*;

namespace fixture {
enum class Phase { Idle, BeforeOpen, Open, Write, Headers, Body };
inline Phase phase = Phase::Idle, cancelAt = Phase::Idle;
inline bool oneShot = false;
inline int cancellations = 0;
inline int statusCode = 200;
inline std::string body;
inline size_t position = 0;
inline size_t maxReadChunk = 64;
inline bool complete = true;
inline bool persistent = false;
inline int failOpenCount = 0;
inline int failHeadersCount = 0;
inline int tlsError = 0;
inline int tlsVerify = 0;
inline int initCount = 0;
inline int openCount = 0;
inline int writeCount = 0;
inline int cleanupCount = 0;
inline int deleteAllHeadersCount = 0;
inline bool lastKeepAlive = false;
inline bool lastDisableAutoRedirect = false;
inline esp_err_t (*lastCrtBundleAttach)(void*) = nullptr;
inline std::map<std::string, std::string> lastSentHeaders;
inline std::map<std::string, std::string> responseHeaders;
inline void* lastUserData = nullptr;

inline void resetFixture() {
  phase = Phase::Idle;
  cancelAt = Phase::Idle;
  oneShot = false;
  cancellations = 0;
  statusCode = 200;
  body.clear();
  position = 0;
  maxReadChunk = 64;
  complete = true;
  persistent = false;
  failOpenCount = 0;
  failHeadersCount = 0;
  tlsError = 0;
  tlsVerify = 0;
  initCount = 0;
  openCount = 0;
  writeCount = 0;
  cleanupCount = 0;
  deleteAllHeadersCount = 0;
  lastKeepAlive = false;
  lastDisableAutoRedirect = false;
  lastCrtBundleAttach = nullptr;
  lastSentHeaders.clear();
  responseHeaders.clear();
  lastUserData = nullptr;
}

inline bool cancel(void*) {
  if (cancelAt == Phase::Idle || phase != cancelAt) return false;
  ++cancellations;
  if (oneShot) cancelAt = Phase::Idle;
  return true;
}
}  // namespace fixture

inline const char* esp_err_to_name(esp_err_t) { return "mock_err"; }

inline esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t* config) {
  ++fixture::initCount;
  auto* client = new MockEspHttpClient();
  client->url = config->url ? config->url : "";
  client->method = config->method;
  client->timeoutMs = config->timeout_ms;
  client->keepAlive = config->keep_alive_enable;
  client->disableAutoRedirect = config->disable_auto_redirect;
  client->crtBundleAttach = config->crt_bundle_attach;
  client->eventHandler = config->event_handler;
  client->userData = config->user_data;
  fixture::lastKeepAlive = config->keep_alive_enable;
  fixture::lastDisableAutoRedirect = config->disable_auto_redirect;
  fixture::lastCrtBundleAttach = config->crt_bundle_attach;
  fixture::lastUserData = config->user_data;
  return client;
}

inline esp_err_t esp_http_client_delete_all_headers(esp_http_client_handle_t client) {
  if (!client) return ESP_FAIL;
  ++fixture::deleteAllHeadersCount;
  client->headers.clear();
  return ESP_OK;
}

inline esp_err_t esp_http_client_set_url(esp_http_client_handle_t client, const char* url) {
  if (!client || !url) return ESP_FAIL;
  client->url = url;
  return ESP_OK;
}

inline esp_err_t esp_http_client_set_method(esp_http_client_handle_t client, esp_http_client_method_t method) {
  if (!client) return ESP_FAIL;
  client->method = method;
  return ESP_OK;
}

inline esp_err_t esp_http_client_set_timeout_ms(esp_http_client_handle_t client, int timeoutMs) {
  if (!client) return ESP_FAIL;
  client->timeoutMs = timeoutMs;
  return ESP_OK;
}

inline esp_err_t esp_http_client_set_user_data(esp_http_client_handle_t client, void* userData) {
  if (!client) return ESP_FAIL;
  client->userData = userData;
  fixture::lastUserData = userData;
  return ESP_OK;
}

inline esp_err_t esp_http_client_set_header(esp_http_client_handle_t client, const char* key, const char* value) {
  if (!client || !key || !value) return ESP_FAIL;
  client->headers[key] = value;
  return ESP_OK;
}

inline esp_err_t esp_http_client_open(esp_http_client_handle_t client, int) {
  if (!client) return ESP_FAIL;
  ++fixture::openCount;
  fixture::position = 0;
  fixture::lastSentHeaders = client->headers;
  fixture::phase = fixture::Phase::Write;
  if (fixture::failOpenCount > 0) {
    --fixture::failOpenCount;
    return ESP_FAIL;
  }
  return ESP_OK;
}

inline int esp_http_client_write(esp_http_client_handle_t client, const char*, int len) {
  if (!client) return -1;
  ++fixture::writeCount;
  fixture::phase = fixture::Phase::Write;
  return len > 2 ? 2 : len;
}

inline int64_t esp_http_client_fetch_headers(esp_http_client_handle_t client) {
  if (!client) return -1;
  fixture::phase = fixture::Phase::Headers;
  if (fixture::failHeadersCount > 0) {
    --fixture::failHeadersCount;
    return -1;
  }
  if (client->eventHandler) {
    for (const auto& [k, v] : fixture::responseHeaders) {
      esp_http_client_event_t ev{HTTP_EVENT_ON_HEADER, client->userData, k.c_str(), v.c_str()};
      client->eventHandler(&ev);
    }
  }
  fixture::phase = fixture::Phase::Body;
  return static_cast<int64_t>(fixture::body.size());
}

inline int esp_http_client_get_status_code(esp_http_client_handle_t) { return fixture::statusCode; }

inline int esp_http_client_read(esp_http_client_handle_t client, char* out, int len) {
  if (!client) return -1;
  fixture::phase = fixture::Phase::Body;
  if (fixture::position >= fixture::body.size()) return 0;
  const size_t wanted = std::min<size_t>(static_cast<size_t>(len), fixture::maxReadChunk);
  const size_t count = std::min(wanted, fixture::body.size() - fixture::position);
  memcpy(out, fixture::body.data() + fixture::position, count);
  fixture::position += count;
  return static_cast<int>(count);
}

inline bool esp_http_client_is_complete_data_received(esp_http_client_handle_t) { return fixture::complete; }
inline bool esp_http_client_is_persistent_connection(esp_http_client_handle_t client) {
  return client && client->keepAlive && fixture::persistent;
}
inline int esp_http_client_get_errno(esp_http_client_handle_t) { return 0; }
inline int esp_http_client_get_and_clear_last_tls_error(esp_http_client_handle_t, int* tls, int* verify) {
  if (tls) *tls = fixture::tlsError;
  if (verify) *verify = fixture::tlsVerify;
  return ESP_OK;
}
inline esp_err_t esp_http_client_cleanup(esp_http_client_handle_t client) {
  if (client) {
    ++fixture::cleanupCount;
    delete client;
  }
  return ESP_OK;
}
