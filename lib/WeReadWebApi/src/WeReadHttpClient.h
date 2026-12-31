#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>

#include "WeReadNetworkDiagnostic.h"

#include <esp_http_client.h>

namespace WeReadHttpClient {

using DataCallback = std::function<bool(const uint8_t* data, size_t len)>;
using HeaderCallback = std::function<void(const char* name, const char* value)>;
using AbortCallback = bool (*)(void*);

enum class Result : uint8_t {
  Ok,
  NetworkError,
  Aborted,
  Cancelled,
};

struct Header {
  const char* name;
  const char* value;
};

struct RequestOptions {
  const char* method = "GET";
  const uint8_t* body = nullptr;
  size_t bodySize = 0;
  const Header* headers = nullptr;
  size_t headerCount = 0;
  int timeoutMs = 15000;
  uint8_t* readBuffer = nullptr;
  size_t readBufferSize = 0;
  NetworkDiagnostic* diagnostic = nullptr;
  bool (*acceptStatus)(int) = nullptr;
  AbortCallback shouldAbort = nullptr;
  void* abortContext = nullptr;
};

struct HttpsUrlView {
  const char* host = nullptr;
  size_t hostLength = 0;
  const char* path = nullptr;
};

class Session {
 public:
  Session() = default;
  ~Session();
  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;

  bool reusable();
  void reset();
  void clearStats();
  uint32_t newConnections() const { return newConnections_; }
  uint32_t reusedRequests() const { return reusedRequests_; }

 private:
  friend Result request(Session& session, const char* url, const RequestOptions& options, const DataCallback& onData,
                        const HeaderCallback& onHeader, int& status);
  esp_http_client_handle_t client_ = nullptr;
  char host_[128] = {};
  uint32_t newConnections_ = 0;
  uint32_t reusedRequests_ = 0;
};

bool parseHttpsUrl(const char* url, HttpsUrlView& view);
bool extractHttpsHost(const char* url, char* host, size_t hostSize);
bool networkReady();
// Always use the CA-bundle-verifying transport with a fresh single connection
// and zero transport-level retries; never fall back to an unverified connection.
Result requestVerified(const char* url, const RequestOptions& options, const DataCallback& onData,
                       const HeaderCallback& onHeader, int& status);
// CA-bundle-verifying transport. Stateless request() uses a single connection;
// Session overloads enable HTTP keep-alive on hardware and scrub headers per request.
Result request(const char* url, const RequestOptions& options, const DataCallback& onData,
               const HeaderCallback& onHeader, int& status);
Result request(Session& session, const char* url, const RequestOptions& options, const DataCallback& onData,
               const HeaderCallback& onHeader, int& status);

}  // namespace WeReadHttpClient
