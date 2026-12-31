// clang-format off
// Arduino/WiFi must be included before esp_http_client.h (which pulls lwip/ip4_addr.h
// and collides with Arduino IPAddress.h INADDR_NONE macros otherwise).
#include "WeReadHttpClient.h"

#include <Arduino.h>
#include <Logging.h>
#include <WiFi.h>
#include <esp_crt_bundle.h>
#include <esp_http_client.h>
// clang-format on

#include <cctype>
#include <cstring>

namespace {

bool containsNewline(const char* value) { return value && (strchr(value, '\r') || strchr(value, '\n')); }

bool isAborted(const WeReadHttpClient::RequestOptions& options) {
  return options.shouldAbort && options.shouldAbort(options.abortContext);
}

bool copyHttpsUrlParts(const char* url, char* host, const size_t hostSize, const char*& path) {
  WeReadHttpClient::HttpsUrlView view;
  if (!host || hostSize < 2 || !WeReadHttpClient::parseHttpsUrl(url, view) || view.hostLength >= hostSize) return false;
  for (size_t i = 0; i < view.hostLength; ++i) {
    host[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(view.host[i])));
  }
  host[view.hostLength] = '\0';
  path = view.path;
  return true;
}

constexpr int HTTP_RX_BUF = 2048;
constexpr int HTTP_TX_BUF = 1024;

struct RequestEventContext {
  const WeReadHttpClient::HeaderCallback* onHeader = nullptr;
};

void cleanupClient(esp_http_client_handle_t& client) {
  if (!client) return;
  esp_http_client_set_user_data(client, nullptr);
  esp_http_client_cleanup(client);
  client = nullptr;
  LOG_DBG("WR", "TLS closed: free=%u largest=%u stack=%u", static_cast<unsigned>(ESP.getFreeHeap()),
          static_cast<unsigned>(ESP.getMaxAllocHeap()), static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
}

esp_err_t onRequestEvent(esp_http_client_event_t* event) {
  auto* context = static_cast<RequestEventContext*>(event->user_data);
  if (event->event_id == HTTP_EVENT_ON_HEADER && context && context->onHeader && *context->onHeader &&
      event->header_key && event->header_value) {
    (*context->onHeader)(event->header_key, event->header_value);
  }
  return ESP_OK;
}

WeReadHttpClient::Result runRequest(const char* url, const WeReadHttpClient::RequestOptions& options,
                                    const WeReadHttpClient::DataCallback& onData,
                                    const WeReadHttpClient::HeaderCallback& onHeader, int& status,
                                    esp_http_client_handle_t& client, char* sessionHost, const size_t sessionHostSize,
                                    uint32_t& newConnections, uint32_t& reusedRequests,
                                    const bool allowKeepAlive = false) {
  status = -1;
  using Stage = WeReadHttpClient::NetworkDiagnostic::Stage;
  const auto stage = [&](Stage value) {
    if (options.diagnostic) options.diagnostic->stage = value;
  };
  const auto failure = [&](int code) {
    if (options.diagnostic) {
      options.diagnostic->error = code;
      if (client) {
#ifndef SIMULATOR
        options.diagnostic->socket = esp_http_client_get_errno(client);
#endif
        esp_http_client_get_and_clear_last_tls_error(client, &options.diagnostic->tls, &options.diagnostic->verify);
      }
    }
    cleanupClient(client);
    if (sessionHost && sessionHostSize > 0) sessionHost[0] = '\0';
    return WeReadHttpClient::Result::NetworkError;
  };
  stage(Stage::Input);
  char host[128];
  const char* path = nullptr;
  if (!url || !options.method || (strcmp(options.method, "GET") != 0 && strcmp(options.method, "POST") != 0) ||
      (options.bodySize > 0 && !options.body) || (options.headerCount > 0 && !options.headers) ||
      options.timeoutMs <= 0 || !options.readBuffer || options.readBufferSize == 0 ||
      !copyHttpsUrlParts(url, host, sizeof(host), path) || !sessionHost || sessionHostSize < sizeof(host)) {
    return failure(ESP_ERR_INVALID_ARG);
  }
  for (size_t i = 0; i < options.headerCount; ++i) {
    const auto& header = options.headers[i];
    if (!header.name || !header.value || containsNewline(header.name) || containsNewline(header.value)) {
      return failure(ESP_ERR_INVALID_ARG);
    }
  }

  if (isAborted(options)) return WeReadHttpClient::Result::Cancelled;

  if (client && strcmp(sessionHost, host) != 0) {
    LOG_INF("WR", "TLS host switch: %s -> %s", sessionHost, host);
    cleanupClient(client);
    sessionHost[0] = '\0';
  }
  const esp_http_client_method_t method = strcmp(options.method, "POST") == 0 ? HTTP_METHOD_POST : HTTP_METHOD_GET;
  const bool canRetryStaleGet = allowKeepAlive && method == HTTP_METHOD_GET;
  RequestEventContext eventContext{&onHeader};

  for (int attempt = 0; attempt < 2; ++attempt) {
    const bool reused = client != nullptr;
    LOG_DBG("WR", "TLS %s: host=%s free=%u largest=%u stack=%u", reused ? "reused" : "new", host,
            static_cast<unsigned>(ESP.getFreeHeap()), static_cast<unsigned>(ESP.getMaxAllocHeap()),
            static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
    if (client) {
      stage(Stage::Setup);
#ifndef SIMULATOR
      if (esp_http_client_delete_all_headers(client) != ESP_OK) {
        LOG_ERR("HTTP", "verified request header clear failed");
        return failure(ESP_FAIL);
      }
#endif
      if (esp_http_client_set_url(client, url) != ESP_OK || esp_http_client_set_method(client, method) != ESP_OK ||
          esp_http_client_set_timeout_ms(client, options.timeoutMs) != ESP_OK ||
          esp_http_client_set_user_data(client, &eventContext) != ESP_OK ||
          esp_http_client_set_header(client, "Host", host) != ESP_OK) {
        LOG_ERR("HTTP", "verified request reuse setup failed");
        return failure(ESP_FAIL);
      }
    } else {
      esp_http_client_config_t config = {};
      config.url = url;
      config.buffer_size = HTTP_RX_BUF;
      config.buffer_size_tx = HTTP_TX_BUF;
      config.timeout_ms = options.timeoutMs;
      config.crt_bundle_attach = esp_crt_bundle_attach;
      config.method = method;
#ifdef SIMULATOR
      config.keep_alive_enable = false;
#else
      config.keep_alive_enable = allowKeepAlive;
      config.disable_auto_redirect = true;
#endif
      config.event_handler = onRequestEvent;
      config.user_data = &eventContext;

      stage(Stage::Init);
      client = esp_http_client_init(&config);
      if (!client) {
        LOG_ERR("HTTP", "verified request init failed");
        return failure(ESP_ERR_NO_MEM);
      }
    }
    if (reused) {
      ++reusedRequests;
    } else {
      ++newConnections;
    }
    memcpy(sessionHost, host, strlen(host) + 1);

    stage(Stage::Setup);
    if (esp_http_client_set_header(client, "User-Agent", "CrossPoint-ESP32-" CROSSPOINT_VERSION) != ESP_OK) {
      return failure(ESP_FAIL);
    }
    for (size_t i = 0; i < options.headerCount; ++i) {
      const auto& header = options.headers[i];
      if (esp_http_client_set_header(client, header.name, header.value) != ESP_OK) {
        return failure(ESP_FAIL);
      }
    }

    stage(Stage::Open);
    const esp_err_t err = esp_http_client_open(client, static_cast<int>(options.bodySize));
    if (err != ESP_OK) {
      if (reused && canRetryStaleGet && attempt == 0 && !isAborted(options)) {
        int tlsErr = 0, tlsVerify = 0;
        esp_http_client_get_and_clear_last_tls_error(client, &tlsErr, &tlsVerify);
        if (tlsVerify == 0) {
          LOG_INF("WR", "TLS stale keep-alive retry: host=%s", host);
          cleanupClient(client);
          sessionHost[0] = '\0';
          continue;
        }
      }
      LOG_ERR("HTTP", "verified request open failed: %s", esp_err_to_name(err));
      return failure(err);
    }

    size_t sent = 0;
    stage(Stage::Write);
    while (sent < options.bodySize) {
      if (isAborted(options)) {
        cleanupClient(client);
        sessionHost[0] = '\0';
        return WeReadHttpClient::Result::Cancelled;
      }
      const int written = esp_http_client_write(client, reinterpret_cast<const char*>(options.body + sent),
                                                static_cast<int>(options.bodySize - sent));
      if (written <= 0) {
        LOG_ERR("HTTP", "verified request body write failed after %u bytes", static_cast<unsigned>(sent));
        return failure(written);
      }
      sent += static_cast<size_t>(written);
    }

    stage(Stage::Headers);
    const int64_t headerResult = esp_http_client_fetch_headers(client);
    if (headerResult < 0) {
      if (reused && canRetryStaleGet && attempt == 0 && !isAborted(options)) {
        int tlsErr = 0, tlsVerify = 0;
        esp_http_client_get_and_clear_last_tls_error(client, &tlsErr, &tlsVerify);
        if (tlsVerify == 0) {
          LOG_INF("WR", "TLS stale keep-alive header retry: host=%s", host);
          cleanupClient(client);
          sessionHost[0] = '\0';
          continue;
        }
      }
      LOG_ERR("HTTP", "verified request header read failed");
      return failure(static_cast<int>(headerResult));
    }
    status = esp_http_client_get_status_code(client);
    if (options.acceptStatus && !options.acceptStatus(status)) {
      cleanupClient(client);
      sessionHost[0] = '\0';
      return WeReadHttpClient::Result::Aborted;
    }

    stage(Stage::Body);
    while (true) {
      if (isAborted(options)) {
        cleanupClient(client);
        sessionHost[0] = '\0';
        return WeReadHttpClient::Result::Cancelled;
      }
      const int got = esp_http_client_read(client, reinterpret_cast<char*>(options.readBuffer),
                                           static_cast<int>(options.readBufferSize));
      if (got < 0) {
        LOG_ERR("HTTP", "verified request read failed");
        return failure(got);
      }
      if (got == 0) break;
      if (onData && !onData(options.readBuffer, static_cast<size_t>(got))) {
        cleanupClient(client);
        sessionHost[0] = '\0';
        return WeReadHttpClient::Result::Aborted;
      }
    }

    const bool complete = esp_http_client_is_complete_data_received(client);
    if (!complete) {
      stage(Stage::Incomplete);
      return failure(ESP_FAIL);
    }
    stage(Stage::Complete);
#ifdef SIMULATOR
    const bool persistent = false;
#else
    const bool persistent = allowKeepAlive && complete && esp_http_client_is_persistent_connection(client);
#endif
    esp_http_client_set_user_data(client, nullptr);
    if (!persistent) {
      LOG_INF("WR", "TLS peer closed: host=%s", host);
      cleanupClient(client);
      sessionHost[0] = '\0';
    }
    LOG_DBG("WR", "TLS response: host=%s persistent=%u free=%u largest=%u stack=%u", host, persistent ? 1U : 0U,
            static_cast<unsigned>(ESP.getFreeHeap()), static_cast<unsigned>(ESP.getMaxAllocHeap()),
            static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
    return WeReadHttpClient::Result::Ok;
  }
  return failure(ESP_FAIL);
}

}  // namespace

namespace WeReadHttpClient {

bool parseHttpsUrl(const char* url, HttpsUrlView& view) {
  view = {};
  static constexpr char kPrefix[] = "https://";
  if (!url || strncmp(url, kPrefix, sizeof(kPrefix) - 1) != 0 || strchr(url, '\r') || strchr(url, '\n') ||
      strchr(url, '#')) {
    return false;
  }
  view.host = url + sizeof(kPrefix) - 1;
  view.path = strchr(view.host, '/');
  if (!view.path || view.path == view.host || view.host[0] == '.' || view.path[-1] == '.') return false;
  view.hostLength = static_cast<size_t>(view.path - view.host);
  bool previousDot = false;
  for (size_t i = 0; i < view.hostLength; ++i) {
    const unsigned char value = static_cast<unsigned char>(view.host[i]);
    if (!std::isalnum(value) && value != '.' && value != '-') return false;
    if (value == '.' && previousDot) return false;
    previousDot = value == '.';
  }
  return true;
}

bool extractHttpsHost(const char* url, char* host, const size_t hostSize) {
  HttpsUrlView view;
  if (!host || hostSize < 2 || !parseHttpsUrl(url, view) || view.hostLength >= hostSize) return false;
  for (size_t i = 0; i < view.hostLength; ++i) {
    host[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(view.host[i])));
  }
  host[view.hostLength] = '\0';
  return true;
}

bool networkReady() {
#ifdef CROSSPOINT_EMULATED
  return true;
#else
  const wifi_mode_t mode = WiFi.getMode();
  return (mode & WIFI_MODE_STA) && WiFi.status() == WL_CONNECTED;
#endif
}

Session::~Session() { reset(); }

bool Session::reusable() { return host_[0] && client_ != nullptr; }

void Session::reset() {
  auto client = static_cast<esp_http_client_handle_t>(client_);
  cleanupClient(client);
  client_ = client;
  host_[0] = '\0';
}

void Session::clearStats() {
  newConnections_ = 0;
  reusedRequests_ = 0;
}

Result request(const char* url, const RequestOptions& options, const DataCallback& onData,
               const HeaderCallback& onHeader, int& status) {
  if (options.diagnostic) *options.diagnostic = {};
  if (!networkReady()) {
    if (options.diagnostic) options.diagnostic->stage = NetworkDiagnostic::Stage::Network;
    status = -1;
    LOG_INF("HTTP", "Request skipped: Wi-Fi not ready");
    return Result::NetworkError;
  }
  LOG_DBG("HTTP", "%s %s", options.method ? options.method : "?", url ? url : "?");
  struct AbortState {
    const RequestOptions& options;
    bool cancelled = false;
  } abort{options};
  RequestOptions requestOptions = options;
  if (options.shouldAbort) {
    requestOptions.shouldAbort = [](void* context) {
      auto& state = *static_cast<AbortState*>(context);
      state.cancelled = state.cancelled || isAborted(state.options);
      return state.cancelled;
    };
    requestOptions.abortContext = &abort;
  }
  esp_http_client_handle_t client = nullptr;
  char host[128] = {};
  uint32_t connections = 0, reused = 0;
  const uint32_t started = millis();
  const Result result =
      runRequest(url, requestOptions, onData, onHeader, status, client, host, sizeof(host), connections, reused, false);
  if (options.diagnostic) options.diagnostic->elapsedMs = uint32_t(millis() - started);
  cleanupClient(client);
  if (isAborted(requestOptions)) return Result::Cancelled;
  return result;
}

Result requestVerified(const char* url, const RequestOptions& options, const DataCallback& onData,
                       const HeaderCallback& onHeader, int& status) {
#if defined(SIMULATOR) && defined(CROSSPOINT_MANAGED_ACCEPTANCE)
  extern Result acceptanceRequest(const char*, const RequestOptions&, const DataCallback&, const HeaderCallback&, int&);
  return acceptanceRequest(url, options, onData, onHeader, status);
#endif
  if (options.diagnostic) *options.diagnostic = {};
  if (!networkReady()) {
    if (options.diagnostic) options.diagnostic->stage = NetworkDiagnostic::Stage::Network;
    status = -1;
    return Result::NetworkError;
  }
  esp_http_client_handle_t client = nullptr;
  char host[128] = {};
  uint32_t connections = 0, reused = 0;
  const uint32_t started = millis();
  const Result result =
      runRequest(url, options, onData, onHeader, status, client, host, sizeof(host), connections, reused, false);
  if (options.diagnostic) options.diagnostic->elapsedMs = uint32_t(millis() - started);
  cleanupClient(client);
  return result;
}

Result request(Session& session, const char* url, const RequestOptions& options, const DataCallback& onData,
               const HeaderCallback& onHeader, int& status) {
  if (options.diagnostic) *options.diagnostic = {};
  if (!networkReady()) {
    if (options.diagnostic) options.diagnostic->stage = NetworkDiagnostic::Stage::Network;
    status = -1;
    LOG_INF("HTTP", "Request skipped: Wi-Fi not ready");
    return Result::NetworkError;
  }
  LOG_DBG("HTTP", "%s %s", options.method ? options.method : "?", url ? url : "?");
  struct AbortState {
    const RequestOptions& options;
    bool cancelled = false;
  } abort{options};
  RequestOptions requestOptions = options;
  if (options.shouldAbort) {
    requestOptions.shouldAbort = [](void* context) {
      auto& state = *static_cast<AbortState*>(context);
      state.cancelled = state.cancelled || isAborted(state.options);
      return state.cancelled;
    };
    requestOptions.abortContext = &abort;
  }
  const uint32_t started = millis();
  auto client = static_cast<esp_http_client_handle_t>(session.client_);
  const Result result = runRequest(url, requestOptions, onData, onHeader, status, client, session.host_,
                                   sizeof(session.host_), session.newConnections_, session.reusedRequests_, true);
  session.client_ = client;
  if (options.diagnostic) options.diagnostic->elapsedMs = uint32_t(millis() - started);
  if (isAborted(requestOptions)) {
    session.reset();
    return Result::Cancelled;
  }
  return result;
}

}  // namespace WeReadHttpClient
