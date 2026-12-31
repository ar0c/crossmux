"""Exercise production WeRead transport, authentication and memory ownership."""

from pathlib import Path
import subprocess
import tempfile
import unittest

from test_reading_ui_regressions import method

ROOT = Path(__file__).resolve().parents[2]
API = ROOT / "lib/WeReadWebApi/src"
ACTIVITY = ROOT / "src/activities/apps/weread/webapi/WeReadActivity.cpp"
SAX = ROOT / "freeink-sdk/libs/network/JsonSax"


def run(program, headers=None, sources=(), defines=()):
    with tempfile.TemporaryDirectory(prefix="weread-connection-") as directory:
        directory = Path(directory)
        for name, content in (headers or {}).items():
            (directory / name).write_text(content)
        cpp = directory / "check.cpp"
        cpp.write_text(program)
        binary = directory / "check"
        subprocess.run([
            "c++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-fno-exceptions", "-Wno-class-memaccess",
            "-I" + str(directory), "-I" + str(API), "-I" + str(SAX / "include"),
            "-I" + str(ROOT / "test/weread_webapi/connection_stubs"),
            *["-D" + value for value in defines], str(cpp), *map(str, sources), "-o", str(binary),
        ], check=True)
        subprocess.run([str(binary)], check=True)


ARDUINO = r'''
#pragma once
#include <cstddef>
#include <cstdint>
inline unsigned long ticks = 100;
inline unsigned long millis() { return ticks; }
inline void delay(unsigned long value) { ticks += value; }
inline int uxTaskGetStackHighWaterMark(void*) { return 4096; }
[[maybe_unused]] inline struct { unsigned getFreeHeap() { return 64000; } unsigned getMaxAllocHeap() { return 32000; } } ESP;
'''


class WeReadConnectionTest(unittest.TestCase):
    def test_shelf_http_and_json_authentication_failures(self):
        source = (API / "WeReadClient.cpp").read_text()
        http_header = (API / "WeReadHttpClient.h").read_text()
        store_header = (API / "WeReadStore.h").read_text()
        client_header = (API / "WeReadClient.h").read_text()
        program = r'''
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include "StreamingJsonParser.h"
#define LOG_ERR(...) ((void)0)
template<class... Args> void logInfo(Args&&...) {}
#define LOG_INF(...) logInfo(__VA_ARGS__)
unsigned long millis() { return 100; }
void logMemory(const char*) {}
constexpr int kRequestTimeoutMs=20000;
constexpr const char* kUserAgent="test", *kOrigin="https://weread.qq.com", *kHost=kOrigin, *kDefaultReferer=kOrigin;
template<class T, class... Args> auto makeUniqueNoThrow(Args&&... args) {
  return std::make_unique<T>(std::forward<Args>(args)...);
}
namespace fixture { int status=200, persistedBooks=7, dataCalls=0, accountClears=0; bool networkFailure=false; std::string body; }
namespace WeReadHttpClient {
struct NetworkDiagnostic {};
using AbortCallback=bool (*)(void*);
using DataCallback=std::function<bool(const uint8_t*, size_t)>;
using HeaderCallback=std::function<void(const char*, const char*)>;
struct Header { const char* name; const char* value; };
struct Session {};
''' + method(http_header, "enum class Result") + ";\n" + method(http_header, "struct RequestOptions") + r''';
Result request(const char*, const RequestOptions& options, const DataCallback& onData, const HeaderCallback&, int& status) {
  status=-1;
  if (fixture::networkFailure) return Result::NetworkError;
  status=fixture::status;
  if (options.acceptStatus && !options.acceptStatus(status)) return Result::Aborted;
  for (size_t i=0; i<fixture::body.size(); i+=2) {
    ++fixture::dataCalls;
    if (!onData(reinterpret_cast<const uint8_t*>(fixture::body.data()+i), std::min<size_t>(2, fixture::body.size()-i)))
      return Result::Aborted;
  }
  return Result::Ok;
}
Result request(Session&, const char* url, const RequestOptions& options, const DataCallback& onData,
               const HeaderCallback& onHeader, int& status) { return request(url, options, onData, onHeader, status); }
Result requestVerified(const char*, const RequestOptions&, const DataCallback&, const HeaderCallback&, int&) {
  assert(false && "direct shelf operations must not switch transport"); return Result::NetworkError;
}
}
namespace WeReadStore {
''' + method(store_header, "struct Session") + ";\n" + method(store_header, "struct ShelfRecord") + r''';
void Session::clear() { memset(this, 0, sizeof(*this)); }
bool Session::setCookie(const char* name, const char* value, size_t length) {
  char* field = strcmp(name, "wr_vid") == 0 ? vid : skey;
  memcpy(field, value, length); field[length]=0; return true;
}
constexpr const char* kShelfPath="shelf.bin"; constexpr uint32_t kShelfMagic=123;
struct IndexWriter {
  uint32_t count_=0;
  bool begin(const char*, uint32_t, size_t) { count_=0; return true; }
  void abort() {} bool append(const void*) { ++count_; return true; }
  uint32_t count() { return count_; }
  bool finish() { fixture::persistedBooks=count_; return true; }
};
bool saveSession(const Session&) { return true; }
bool clearShelf() { ++fixture::accountClears; return true; }
}
namespace WeReadBrowse { bool clearAllCaches() { ++fixture::accountClears; return true; } }
namespace WeReadProtocol {
enum class ImageType { None };
ImageType normalizeCoverImageUrl(const char*, char*, size_t) { return ImageType::None; }
uint32_t parseUint32OrZero(const char* value, size_t) { return strtoul(value, nullptr, 10); }
}
void copyDecoded(const char* value, size_t len, char* dest, size_t capacity) {
  len=std::min(len, capacity-1); memcpy(dest, value, len); dest[len]=0;
}
bool mergeSessionCookies(WeReadStore::Session*, char*, size_t) { return true; }
bool absorbSetCookie(WeReadStore::Session*, const char*, const char*, char*, size_t) { return true; }
bool noOpFinish(void*) { return true; }
''' + method(client_header, "enum class Error") + ";\n" + method(source, "struct ResponseSink") + ";\n"
        for name in ("bool acceptAuthenticatedStatus", "bool acceptChapterStatus", "Error requestOnce"):
            program += method(source, name) + "\n"
        simple = source[source.index("enum class SimpleField"):source.index("bool resetRemoteProgress")]
        program += simple.replace(method(source, "void copyDecoded"), "")
        program += source[source.index("enum class ShelfField"):source.index("enum class TocField")]
        program += '''
template<class... Args> Error managedRequestOnce(Args&&...) {
  assert(false && "direct shelf fixture must not use managed transport"); return Error::Unavailable;
}
'''
        program += r'''
struct Operation {
 enum class Kind { Sync,Browse }; enum class Phase { SyncShelf,PrepareBrowseCache };
 Kind kind_=Kind::Sync; Phase resumePhase_=Phase::SyncShelf;
 WeReadStore::Session session_; int responseStatus_=0;
 char cookie_[896]{}, url_[512]{}; uint8_t ioBuffer_[4096]{};
 char loginUid_[128]{}, previousVid_[64]{};
 bool loginConfirmed_=false, browseCacheActive_=false; int browseManifest_=0;
 bool managedMode_=false, cancelRequested_=false; int managed_=0;
 bool persistAccount() { return WeReadStore::saveSession(session_); }
 uint32_t progressCompleted_=0, progressTotal_=0;
 static bool checkCancellation(void*) { return false; }
 Error syncShelfOnce(); Error fetchLoginUid(); Error pollLogin();
};
'''
        for name in ("Error Operation::syncShelfOnce", "Error Operation::fetchLoginUid", "Error Operation::pollLogin"):
            program += method(source, name) + "\n"
        program += r'''
int main() {
  for (int status : {401, 403}) {
    for (const char* body : {"", "<html>denied</html>", "{\"errcode\":-2012}"}) {
      fixture::status=status; fixture::body=body; fixture::dataCalls=0;
      Operation op;
      assert(op.syncShelfOnce() == Error::SessionExpired);
      assert(fixture::dataCalls == 0 && fixture::persistedBooks == 7);
    }
  }
  fixture::status=200;
  for (const char* body : {"{\"errcode\":-2012}", "{\"errCode\":-2012}"}) {
    fixture::body=body; Operation op;
    assert(op.syncShelfOnce() == Error::SessionExpired && fixture::persistedBooks == 7);
  }
  fixture::networkFailure=true; Operation network;
  assert(network.syncShelfOnce() == Error::Network && fixture::persistedBooks == 7);
  fixture::networkFailure=false;
  fixture::body="{\"books\":[{\"bookId\":\"123\",\"title\":\"book\"}]}";
  Operation normal; assert(normal.syncShelfOnce() == Error::Ok);
  assert(fixture::persistedBooks == 1 && normal.progressCompleted_ == 1);
  assert(!acceptAuthenticatedStatus(403) && acceptChapterStatus(403) && !acceptChapterStatus(401));
  fixture::body="{\"errcode\":-2012}";
  Operation expired; assert(expired.fetchLoginUid() == Error::SessionExpired);
  assert(expired.pollLogin() == Error::SessionExpired);
  Operation login; strcpy(login.previousVid_, "account");
  fixture::body="{\"uid\":\"challenge\"}";
  assert(login.fetchLoginUid() == Error::Ok && std::string(login.loginUid_) == "challenge");
  fixture::body="{\"succeed\":true,\"webLoginVid\":\"account\",\"accessToken\":\"new-key\"}";
  assert(login.pollLogin() == Error::Ok && login.loginConfirmed_);
  assert(login.session_.valid() && fixture::accountClears == 0);
  assert(login.resumePhase_ == Operation::Phase::SyncShelf);
  fixture::body="{\"succeed\":true,\"webLoginVid\":\"other\",\"accessToken\":\"other-key\"}";
  assert(login.pollLogin() == Error::Ok && fixture::accountClears == 2);
}
'''
        run(program, sources=[SAX / "src/StreamingJsonParser.cpp"])

    def test_transport_rejects_auth_before_body_and_cancels_waits(self):
        program = r'''
#include <cassert>
#include <string>
#include <esp_crt_bundle.h>
#include "WeReadHttpClient.h"
int main() {
  using namespace WeReadHttpClient;
  uint8_t buffer[256];
  RequestOptions options;
  options.readBuffer = buffer;
  options.readBufferSize = sizeof(buffer);
  options.timeoutMs = 15000;
  options.shouldAbort = fixture::cancel;
  options.acceptStatus = [](int status) { return status != 401 && status != 403; };
  int status = -1, dataCalls = 0;
  const auto sink = [&](const uint8_t*, size_t) { ++dataCalls; return true; };

  // 1. Auth rejection aborts before reading body and cleans up user_data.
  for (int code : {401, 403}) {
    for (const char* body : {"", "<html>login required</html>", "{\"errcode\":-2012}"}) {
      fixture::resetFixture();
      fixture::statusCode = code;
      fixture::body = body;
      dataCalls = 0;
      assert(request("https://weread.qq.com/web/shelf/sync", options, sink, {}, status) == Result::Aborted);
      assert(status == code && dataCalls == 0 && fixture::lastUserData == nullptr);
      assert(fixture::lastCrtBundleAttach == esp_crt_bundle_attach);
      assert(!fixture::lastKeepAlive && fixture::lastDisableAutoRedirect);
    }
  }

  // 2. Header validation rejects null and CR/LF before touching transport.
  {
    fixture::resetFixture();
    Header badHeaders[] = {{"Cookie", "wr_vid=1\r\nX-Injected: 1"}};
    RequestOptions bad = options;
    bad.headers = badHeaders;
    bad.headerCount = 1;
    assert(request("https://weread.qq.com/web/shelf/sync", bad, sink, {}, status) == Result::NetworkError);
    assert(fixture::initCount == 0 && fixture::openCount == 0);

    Header nullHeader[] = {{"Cookie", nullptr}};
    bad.headers = nullHeader;
    assert(request("https://weread.qq.com/web/shelf/sync", bad, sink, {}, status) == Result::NetworkError);
    assert(fixture::initCount == 0 && fixture::openCount == 0);
  }

  // 3. Session enables keep-alive, scrubs headers across POST -> GET reuse, and resets on host switch.
  {
    fixture::resetFixture();
    fixture::persistent = true;
    fixture::body = "{}";
    Session session;
    const uint8_t payload[] = "{\"bookId\":\"123\"}";
    Header postHeaders[] = {{"Cookie", "wr_skey=secret"}, {"Content-Type", "application/json"}};
    RequestOptions postOpt = options;
    postOpt.method = "POST";
    postOpt.body = payload;
    postOpt.bodySize = sizeof(payload) - 1;
    postOpt.headers = postHeaders;
    postOpt.headerCount = 2;
    assert(request(session, "https://weread.qq.com/web/book/chapterInfos", postOpt, sink, {}, status) == Result::Ok);
    assert(fixture::lastKeepAlive && fixture::lastDisableAutoRedirect);
    assert(fixture::lastCrtBundleAttach == esp_crt_bundle_attach);
    assert(session.reusable() && session.newConnections() == 1 && session.reusedRequests() == 0);
    assert(fixture::lastSentHeaders.count("Content-Type") == 1 && fixture::lastSentHeaders.count("Cookie") == 1);

    // Follow-up GET on same host with no Cookie/Content-Type must scrub previous headers.
    assert(request(session, "https://weread.qq.com/web/book/getProgress", options, sink, {}, status) == Result::Ok);
    assert(fixture::deleteAllHeadersCount == 1);
    assert(session.newConnections() == 1 && session.reusedRequests() == 1);
    assert(fixture::lastSentHeaders.count("Content-Type") == 0 && fixture::lastSentHeaders.count("Cookie") == 0);
    assert(fixture::lastSentHeaders["Host"] == "weread.qq.com");

    // Switching host tears down the old connection and opens a new one.
    assert(request(session, "https://res.weread.qq.com/img.jpg", options, sink, {}, status) == Result::Ok);
    assert(fixture::cleanupCount == 1 && session.newConnections() == 2 && session.reusedRequests() == 1);
    assert(fixture::lastSentHeaders.count("Cookie") == 0);
  }

  // 4. Stale keep-alive GET transparently reconnects once; POST never retries; cert verify error never retries.
  {
    fixture::resetFixture();
    fixture::persistent = true;
    fixture::body = "{}";
    Session session;
    assert(request(session, "https://weread.qq.com/web/book/info", options, sink, {}, status) == Result::Ok);
    assert(session.reusable());

    fixture::failOpenCount = 1;
    assert(request(session, "https://weread.qq.com/web/book/getProgress", options, sink, {}, status) == Result::Ok);
    assert(session.newConnections() == 2 && session.reusedRequests() == 1);

    fixture::failHeadersCount = 1;
    assert(request(session, "https://weread.qq.com/web/book/getProgress", options, sink, {}, status) == Result::Ok);
    assert(session.newConnections() == 3 && session.reusedRequests() == 2);

    // Reused POST must NOT retry on open failure.
    const uint8_t payload[] = "{}";
    RequestOptions postOpt = options;
    postOpt.method = "POST";
    postOpt.body = payload;
    postOpt.bodySize = 2;
    fixture::failOpenCount = 1;
    const int opensBefore = fixture::openCount;
    assert(request(session, "https://weread.qq.com/web/book/read", postOpt, sink, {}, status) == Result::NetworkError);
    assert(fixture::openCount == opensBefore + 1 && !session.reusable());

    // Reused GET with TLS verify failure must NOT retry or downgrade.
    assert(request(session, "https://weread.qq.com/web/book/info", options, sink, {}, status) == Result::Ok);
    fixture::failOpenCount = 1;
    fixture::tlsVerify = 8;
    NetworkDiagnostic diag;
    RequestOptions diagOpt = options;
    diagOpt.diagnostic = &diag;
    const int opensBeforeCert = fixture::openCount;
    assert(request(session, "https://weread.qq.com/web/book/info", diagOpt, sink, {}, status) == Result::NetworkError);
    assert(fixture::openCount == opensBeforeCert + 1 && diag.verify == 8 && !diag.transientReadFailure());
  }

  // 5. Cancellation across BeforeOpen, Write, Body (persistent and one-shot) plus sink abort.
  for (bool oneShot : {false, true}) {
    for (auto phase : {fixture::Phase::BeforeOpen, fixture::Phase::Write, fixture::Phase::Body}) {
      fixture::resetFixture();
      fixture::oneShot = oneShot;
      fixture::cancelAt = phase;
      fixture::body = "0123456789abcdef";
      fixture::maxReadChunk = 4;
      if (phase == fixture::Phase::BeforeOpen) fixture::phase = fixture::Phase::BeforeOpen;
      const uint8_t payload[] = "01234567";
      RequestOptions cancelOpt = options;
      if (phase == fixture::Phase::Write) {
        cancelOpt.method = "POST";
        cancelOpt.body = payload;
        cancelOpt.bodySize = sizeof(payload) - 1;
      }
      assert(request("https://weread.qq.com/web/shelf/sync", cancelOpt, sink, {}, status) == Result::Cancelled);
      assert(fixture::cancellations > 0 && fixture::lastUserData == nullptr);
      if (oneShot) assert(fixture::cancellations == 1);
    }
  }
  fixture::resetFixture();
  fixture::body = "{}";
  assert(request("https://weread.qq.com/web/shelf/sync", options,
                 [](const uint8_t*, size_t) { return false; }, {}, status) == Result::Aborted);
  assert(fixture::lastUserData == nullptr);
}
'''
        run(program, headers={
            "Arduino.h": ARDUINO,
            "Logging.h": "#pragma once\n#define LOG_DBG(...) ((void)0)\n#define LOG_INF(...) ((void)0)\n#define LOG_ERR(...) ((void)0)\n",
            "WiFi.h": "#pragma once\nusing wifi_mode_t=int; constexpr int WIFI_MODE_STA=1, WL_CONNECTED=3;\ninline struct { int getMode() { return 1; } int status() { return 3; } } WiFi;\n",
        }, sources=[API / "WeReadHttpClient.cpp"], defines=["FREEINK_NET_WOLFSSL=1", "CROSSPOINT_VERSION=\"test\""])

    def test_authentication_recovery_and_one_retry_limit(self):
        source = (API / "WeReadClient.cpp").read_text()
        header = (API / "WeReadClient.h").read_text()
        enums = method(header, "enum class Error") + ";\n"
        enums += "class Operation { public:\n"
        for name in ("Kind", "Event", "Phase"):
            enums += method(header, "enum class " + name) + ";\n"
        program = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#define LOG_INF(...) ((void)0)
unsigned long millis() { return 100; }
constexpr unsigned long kNetworkRetryBaseMs = 1000;
namespace WeReadHttpClient { using AbortCallback = bool (*)(void*); bool networkReady() { return true; } }
namespace WeReadStore {
bool clearOk = true; int clears = 0;
bool clearSession() { ++clears; return clearOk; }
}
''' + enums + r'''
struct Session { char vid[64] = "account", rt[384] = "old-token"; void clear() { vid[0]=rt[0]=0; } } session_;
struct { int resets=0; void reset() { ++resets; } } bookSession_;
Phase phase_=Phase::SyncShelf, resumePhase_=Phase::Idle;
Kind kind_=Kind::Sync; Error error_=Error::Ok;
bool cancelRequested_=false, renewalAttempted_=false, loginRecoveryAttempted_=false, loginConfirmed_=false;
bool managedMode_=false;
bool initialProgressValid_=false; float initialProgressFraction_=0.0f;
Error nextRequestError_=Error::Ok;
WeReadHttpClient::AbortCallback shouldCancel_=nullptr; void* cancelContext_=nullptr;
uint8_t requestAttempt_=0; static constexpr uint8_t kMaxRequestAttempts=3;
unsigned long nextActionAt_=0, loginStartedAt_=0;
char previousVid_[64]{}, loginUid_[128]{}, cookie_[896]{}, url_[512]{}, psvts_[128]{};
void startLogin(Phase); void requestAuthentication(Phase); void requestSucceeded();
bool authenticating() const; static bool checkCancellation(void*);
Event handleRequestError(Error, Phase); Event reauthenticateChapter();
Event stepFetchProgress();
Error fetchProgressOnce(bool) { return nextRequestError_; }
float normalizedRemoteProgress() { return 0.25f; }
Event cancelNow() { phase_=Phase::Cancelled; error_=Error::Cancelled; return Event::Cancelled; }
Event fail(Error e) { if(e==Error::Cancelled) return cancelNow(); phase_=Phase::Failed; error_=e; return Event::Failed; }
};
'''
        for name in ("void Operation::startLogin", "void Operation::requestAuthentication",
                     "void Operation::requestSucceeded", "bool Operation::authenticating",
                     "bool Operation::checkCancellation", "Operation::Event Operation::handleRequestError",
                     "Operation::Event Operation::reauthenticateChapter"):
            program += method(source, name) + "\n"
        program += "Operation::Event Operation::stepFetchProgress() { switch(phase_) {\n"
        program += method(method(source, "Operation::Event Operation::step("), "case Phase::FetchProgress:")
        program += "\ndefault: assert(false); return Event::None;\n} }\n"
        program += r'''
int main() {
  using Phase = Operation::Phase; using Event = Operation::Event; using Kind = Operation::Kind;
  Operation op;
  assert(op.handleRequestError(Error::SessionExpired, Phase::SyncShelf) == Event::None);
  assert(op.authenticating() && op.resumePhase_ == Phase::SyncShelf);
  assert(op.phase_ == Phase::LoginUid && !op.renewalAttempted_);
  assert(!op.cookie_[0] && !op.session_.vid[0] && std::string(op.previousVid_) == "account");
  op.startLogin(Phase::SyncShelf); // Refreshing a QR challenge must retain the old account identity.
  assert(std::string(op.previousVid_) == "account");
  op.phase_ = Phase::SyncShelf; // A successful scan resumes the interrupted operation.
  op.requestSucceeded();
  assert(op.handleRequestError(Error::SessionExpired, Phase::SyncShelf) == Event::Failed);
  assert(op.error_ == Error::SessionExpired && !op.authenticating());
  Operation network;
  int clears = WeReadStore::clears;
  assert(network.handleRequestError(Error::Network, Phase::SyncShelf) == Event::None);
  assert(network.phase_ == Phase::SyncShelf && WeReadStore::clears == clears);
  Operation download; download.kind_ = Kind::Download;
  strcpy(download.psvts_, "stale");
  assert(download.handleRequestError(Error::SessionExpired, Phase::FetchText1) == Event::None);
  assert(download.resumePhase_ == Phase::LoadChapter && !download.psvts_[0]);
  Operation toc; toc.kind_=Kind::Download;
  assert(toc.handleRequestError(Error::SessionExpired, Phase::FetchToc)==Event::None);
  assert(toc.resumePhase_==Phase::FetchToc);
  Operation challenge; challenge.phase_=Phase::LoginUid; challenge.resumePhase_=Phase::SyncShelf;
  assert(challenge.handleRequestError(Error::SessionExpired, Phase::LoginUid)==Event::None);
  assert(challenge.resumePhase_==Phase::SyncShelf);
  Operation report; report.kind_=Kind::ProgressSync;
  assert(report.handleRequestError(Error::SessionExpired, Phase::SendProgressReport)==Event::None);
  assert(report.phase_==Phase::Renew && report.resumePhase_==Phase::FetchProgressReader);
  for(Error error:{Error::Ok,Error::Network,Error::Cancelled,Error::SessionExpired}) {
    Operation prefetch; prefetch.kind_=Kind::Download; prefetch.phase_=Phase::FetchProgress;
    prefetch.nextRequestError_=error;
    const auto event=prefetch.stepFetchProgress();
    if(error==Error::Cancelled) {
      assert(event==Event::Cancelled && prefetch.phase_==Phase::Cancelled);
    } else if(error==Error::SessionExpired) {
      assert(prefetch.authenticating() && prefetch.resumePhase_==Phase::FetchProgress);
    } else {
      assert(event==Event::None && prefetch.phase_==Phase::OpenToc);
      assert(prefetch.initialProgressValid_==(error==Error::Ok));
    }
  }
  Operation progress; progress.kind_ = Kind::ProgressSync;
  progress.requestAuthentication(Phase::FetchProgress);
  assert(progress.phase_ == Phase::Renew);
  progress.requestAuthentication(Phase::FetchProgress);
  assert(progress.phase_ == Phase::Failed && progress.error_ == Error::SessionExpired);
  Operation storage; WeReadStore::clearOk = false;
  storage.requestAuthentication(Phase::SyncShelf);
  assert(storage.phase_ == Phase::Failed && storage.error_ == Error::SdCard);
  Operation cancel; int polls=0;
  cancel.shouldCancel_ = [](void* context) { ++*static_cast<int*>(context); return true; };
  cancel.cancelContext_ = &polls;
  assert(Operation::checkCancellation(&cancel)); assert(Operation::checkCancellation(&cancel));
  assert(polls == 1);
  assert(cancel.handleRequestError(Error::Cancelled, Phase::SyncShelf) == Event::Cancelled);
}
'''
        run(program)

    def test_shelf_covers_use_sources_before_requesting_details(self):
        source = (API / "WeReadClient.cpp").read_text()
        header = (API / "WeReadClient.h").read_text()
        program = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
namespace WeReadProtocol { enum class ImageType { None,Jpeg }; }
namespace WeReadStore {
struct ShelfRecord { char bookId[64]="book", coverUrl[512]="https://cover"; };
std::string bookDirectory(const char* id) { return id; }
std::string coverPath(const std::string& dir) { return dir+"/cover.bmp"; }
}
struct { bool bmp=false; bool exists(const char*) { return bmp; } } Storage;
bool sourceExists=false;
WeReadProtocol::ImageType findCoverSource(const std::string&, std::string&) {
  return sourceExists ? WeReadProtocol::ImageType::Jpeg : WeReadProtocol::ImageType::None;
}
WeReadProtocol::ImageType selectCoverUrl(const char*, const char* shelf, char* out, size_t size) {
  snprintf(out,size,"%s",strcmp(shelf,"https://cover")==0 ? shelf : "");
  return out[0] ? WeReadProtocol::ImageType::Jpeg : WeReadProtocol::ImageType::None;
}
struct Operation {
''' + "\n".join(method(header, "enum class " + name) + ";" for name in ("Phase", "Kind", "Event")) + r'''
Phase phase_=Phase::Idle, resumePhase_=Phase::Idle;
bool sessionValid=true, beginOk=true;
WeReadStore::ShelfRecord book_;
std::unique_ptr<char[]> shelfCoverUrl_;
char url_[512]={}; std::string bookDir_, outputPath_;
WeReadProtocol::ImageType coverType_=WeReadProtocol::ImageType::None;
bool begin(Kind kind, const WeReadStore::ShelfRecord* book) {
  assert(kind==Kind::Detail);
  if(!beginOk) return false;
  book_=*book; shelfCoverUrl_=std::make_unique<char[]>(512);
  strcpy(shelfCoverUrl_.get(),book->coverUrl);
  phase_=sessionValid ? Phase::PrepareDetail : Phase::LoginUid; return true;
}
bool authenticating() const { return phase_==Phase::LoginUid; }
bool beginCover(const WeReadStore::ShelfRecord& book);
Event step() { switch(phase_) {
''' + method(method(source, "Operation::Event Operation::step("), "case Phase::PrepareCover:") + r'''
default: assert(false); return Event::None;
} }
};
''' + method(source, "bool Operation::beginCover(") + r'''
int main() {
  using Phase=Operation::Phase; using Event=Operation::Event;
  WeReadStore::ShelfRecord book;
  Operation cached; Storage.bmp=true;
  assert(cached.beginCover(book)); assert(cached.step()==Event::Complete);
  assert(cached.phase_==Phase::Complete);
  Storage.bmp=false; sourceExists=true;
  Operation source; assert(source.beginCover(book)); source.step();
  assert(source.phase_==Phase::ConvertCover);
  sourceExists=false;
  Operation remote; assert(remote.beginCover(book)); remote.step();
  assert(remote.phase_==Phase::FetchCover && strcmp(remote.url_,book.coverUrl)==0);
  for(const char* url:{"","invalid"}) {
    strcpy(book.coverUrl,url);
    Operation fallback; assert(fallback.beginCover(book)); fallback.step();
    assert(fallback.phase_==Phase::PrepareDetail);
  }
  Operation login; login.sessionValid=false;
  assert(login.beginCover(book));
  assert(login.phase_==Phase::LoginUid && login.resumePhase_==Phase::PrepareCover);
  Operation failed; failed.beginOk=false; assert(!failed.beginCover(book));
}
'''
        run(program)

    def test_background_cover_failure_does_not_stop_the_page(self):
        source = ACTIVITY.read_text()
        header = (API / "WeReadClient.h").read_text()
        program = r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <climits>
#include <cstdint>
#include <string>
#define LOG_ERR(...) ((void)0)
constexpr int WL_CONNECTED=3;
struct { int status() { return WL_CONNECTED; } } WiFi;
struct { bool exists(const char*) { return false; } } Storage;
namespace WeReadStore {
struct ShelfRecord { char bookId[64]="book"; };
std::string bookDirectory(const char* id) { return id; }
std::string coverPath(const std::string& dir) { return dir+"/cover.bmp"; }
}
namespace WeReadClient { struct Operation {
''' + method(header, "enum class Event") + r''';
bool active_=true; int resets=0, begins=0;
bool active() { return active_; }
void reset() { active_=false; ++resets; }
bool beginCover(const WeReadStore::ShelfRecord&) { active_=true; ++begins; return true; }
int error() { return 2; }
}; }
struct WeReadActivity {
bool shelfCoverStopped_=false;
uint32_t shelfCount_=3;
int shelfCoverPageStart_=0, shelfCoverCursor_=0, lastRead=-1;
std::atomic<int> shelfSelected_{0}; std::atomic<bool> shelfFrameInvalidated_{false};
WeReadClient::Operation operation_;
WeReadClient::Operation::Event next=WeReadClient::Operation::Event::Failed;
bool prepareNetworkMemory() { return true; }
int shelfItemsPerPage() { return 3; }
bool readShelf(int index, WeReadStore::ShelfRecord&) { lastRead=index; return true; }
auto stepOperation() { return next; }
void requestUpdate() {}
void advanceShelfCovers();
};
''' + method(source, "void WeReadActivity::advanceShelfCovers(") + r'''
int main() {
  using Event=WeReadClient::Operation::Event;
  WeReadActivity page;
  page.advanceShelfCovers();
  assert(!page.shelfCoverStopped_ && page.shelfCoverCursor_==1);
  assert(page.lastRead==1 && page.operation_.begins==1);
  page.next=Event::Complete; page.advanceShelfCovers();
  assert(page.lastRead==2 && page.shelfFrameInvalidated_);
  page.next=Event::Cancelled; page.advanceShelfCovers();
  assert(page.shelfCoverStopped_);
}
'''
        run(program)

    def test_statistics_lifetime_and_blocking_input_owner(self):
        source = ACTIVITY.read_text()
        program = r'''
#include <atomic>
#include <cassert>
#include <cstdint>
#include <vector>
#define LOG_DBG(...) ((void)0)
#define LOG_INF(...) ((void)0)
unsigned long ticks=100; unsigned long millis() { return ticks; }
int restarts=0; void silentRestart();
void delay(int) {} void esp_wifi_deinit() {}
struct { int mode=1; int getMode() { return mode; } void disconnect(bool) {} void modeOff(int m) { mode=m; } } wifi;
struct WiFiType { int getMode() { return wifi.mode; } void disconnect(bool) {} void mode(int value) { wifi.modeOff(value); } } WiFi;
constexpr int WIFI_MODE_NULL=0, WIFI_OFF=0;
void silentRestart() { assert(wifi.mode==0); ++restarts; }
struct { bool saveOk=true; int releases=0;
 bool releaseMemoryForNetwork() { ++releases; return saveOk; }
 bool reloadAfterNetwork() { assert(false && "fragmented-heap restore may abort"); return false; }
} READING_STATS;
namespace WeReadClient { enum class Error { Ok,SdCard }; }
struct Activity { void onExit() {} };
struct RenderLock { template<class T> explicit RenderLock(T&) {} };
struct MappedInputManager {
 enum class Button { Back };
 bool released=false, home=false; int updates=0;
 void update(bool deferHome) { assert(deferHome); ++updates; }
 bool wasReleased(Button) { return released; } bool wasHomeGesture() { return home; }
};
struct WeReadActivity : Activity {
 enum class State { Home,Error }; std::atomic<State> state_{State::Home};
 WeReadClient::Error error_=WeReadClient::Error::Ok;
 bool readingStatsReleased_=false, wifiSessionActive_=true; uint32_t lastCancelPollAt_=0;
 std::atomic<bool> downloadRenderPending_{false}, stageRenderPending_{false};
 struct { void reset() {} } operation_;
 struct ServicePairingStub { void clear() {} };
 struct { ServicePairingStub* operator->() { return nullptr; } void reset() {} explicit operator bool() const { return false; } } servicePairing_;
 struct { bool isOpen() { return false; } void close() {} } shelfFile_;
 struct TabInfo {}; std::vector<TabInfo> mainTabs_;
 MappedInputManager mappedInput;
 void requestJobUpdate() {} bool prepareNetworkMemory(); bool pollNetworkCancel(); void onExit();
};
'''
        for name in ("bool WeReadActivity::prepareNetworkMemory", "bool WeReadActivity::pollNetworkCancel",
                     "void WeReadActivity::onExit"):
            program += method(source, name) + "\n"
        program += r'''
int main() {
  WeReadActivity offline; wifi.mode=0; offline.onExit(); assert(restarts==0);
  WeReadActivity failed; READING_STATS.saveOk=false;
  assert(!failed.prepareNetworkMemory());
  assert(failed.state_ == WeReadActivity::State::Error && !failed.readingStatsReleased_);
  wifi.mode=0; failed.onExit(); assert(restarts == 0);
  READING_STATS.saveOk=true; READING_STATS.releases=0;
  WeReadActivity success;
  assert(success.prepareNetworkMemory() && success.prepareNetworkMemory());
  assert(READING_STATS.releases == 1);
  wifi.mode=1; success.onExit(); assert(restarts == 1);
  WeReadActivity beforeWifi; assert(beforeWifi.prepareNetworkMemory());
  wifi.mode=0; beforeWifi.onExit(); assert(restarts == 2);
  success.mappedInput.released=true;
  assert(success.pollNetworkCancel()); assert(success.mappedInput.updates == 1);
  assert(!success.pollNetworkCancel()); assert(success.mappedInput.updates == 1);
  ticks += 10; success.mappedInput.released=false;
  assert(!success.pollNetworkCancel()); assert(success.mappedInput.updates == 2);
}
'''
        run(program, defines=["CONFIG_IDF_TARGET_ESP32C3=1"])


if __name__ == "__main__":
    unittest.main()
