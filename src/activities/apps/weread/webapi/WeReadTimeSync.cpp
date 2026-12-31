#include "WeReadTimeSync.h"
#ifdef ENABLE_CHINESE_VERSION
#include <Arduino.h>
#include <HalMemory.h>
#include <HalSystem.h>
#include <HalTlsMemory.h>
#include <Logging.h>
#include <Memory.h>
#include <WiFi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <mbedtls/sha256.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <ctime>

#include "ReadingStatsStore.h"
#include "WeReadDeviceTimeSource.h"
#include "WeReadDeviceTimeTransport.h"
#include "WeReadHandoverManifest.h"
#include "WeReadServiceClient.h"
#include "WeReadServiceJournal.h"
#include "WeReadTimeStorage.h"

namespace WeReadTimeSync {
struct Accounting::Scratch {
  WeReadTime::SdByteLog serviceLog;
  WeReadTime::ServiceJournal service{serviceLog};
  WeReadTime::SdByteLog legacyLog, pacedLog;
  WeReadTime::Journal legacy{legacyLog};
  WeReadTime::PacedJournal paced{pacedLog};
  WeReadTime::ExternalTimeStorage external;
  WeReadTime::HandoverManifest manifest;
  WeReadTime::ExternalTime receipt;
  uint8_t digest[32];
  char hex[65];
  char path[176];
};

Accounting::Accounting() = default;
Accounting::~Accounting() = default;
void Accounting::clear() { scratch_.reset(); }
bool Accounting::audit(const Source& source, const char* account, Totals& totals, WeReadTime::ExternalTime* selected,
                       uint64_t* measured) {
  totals.hostPaused = false;
  totals.selectedDay = 0;
  totals.pending = totals.externalConfirmed = totals.externalUnknown = 0;
  totals.deviceConfirmed = totals.deviceUnknown = 0;
  totals.servicePending = totals.serviceConfirmed = 0;
  totals.serviceCheckedAt = 0;
  totals.serviceMode = WeReadTime::ServiceClient::configured();
  if (!source.days || !source.count || source.count > 4096) return false;
  if (source.deviceOwned) {
    HalSystem::DeviceId device{};
    if (!HalSystem::getDeviceId(device) || !WeReadTime::belongsToDevice(source.source, device.data())) return false;
  }
  static_assert(sizeof(Scratch) < 6 * 1024, "Handover audit must stay bounded");
  // Fixed audit scratch, reused across every batch; too large for the task stack.
  if (!scratch_) scratch_ = makeUniqueNoThrow<Scratch>();
  auto* work = scratch_.get();
  if (!work) {
    LOG_ERR("WRTime", "OOM: handover audit (%u bytes)", unsigned(sizeof(Scratch)));
    return false;
  }
  if (!source.deviceOwned && !work->external.organizeManifest()) return false;
  bool blocked = false;
  bool serviceObserved = false;
  for (unsigned pass = 0; pass < 2; ++pass) {
    HalFile manifest;
    if (!source.deviceOwned && !Storage.openFileForRead("WRTime", WeReadTime::kTimeManifest, manifest)) return false;
    uint64_t assigned = 0;
    uint32_t previousDay = 0;
    bool sealed = false;
    for (size_t index = 0; index < source.count; ++index) {
      // Long histories must also give the reader and C3 idle watchdog CPU time.
      vTaskDelay(1);
      const auto& day = source.days[index];
      if (day.dayOrdinal <= previousDay || day.readingMs > UINT64_MAX - assigned) return false;
      previousDay = day.dayOrdinal;
      assigned += day.readingMs;
      if (!work->legacyLog.configure(account, source.book, source.source, day.dayOrdinal)) return false;
      uint64_t size = 0;
      const auto legacyState = work->legacyLog.size(size);
      if ((!source.deviceOwned && !sealed && legacyState != WeReadTime::ByteLog::ReadState::Ready) ||
          legacyState == WeReadTime::ByteLog::ReadState::Error ||
          !work->legacy.open(account, source.book, source.source, day.dayOrdinal) ||
          !work->legacy.collect(day.readingMs))
        return false;
      uint64_t pending = 0, confirmed = 0, unknown = 0;
      if (source.deviceOwned) {
        // A device-bound source has no companion-owned prefix. Its original
        // measured milliseconds come from the same atomic stats document.
        // Reject any older reservation/credit or external receipt.
        work->receipt = {};
        work->receipt.identity = work->legacy.ledger().identity();
        if (work->external.hasExternal(work->receipt.identity) ||
            !work->receipt.balance(work->legacy.ledger(), pending))
          return false;
      } else if (!sealed) {
        if (!work->external.reconcile(work->legacy.ledger(), pending, confirmed, unknown) || !work->external.receipt())
          return false;
        work->receipt = *work->external.receipt();
        if (index == 0 && !work->manifest.begin(manifest, work->receipt.identity)) {
          totals.hostPaused = work->manifest.hostPaused(manifest, work->receipt.identity);
          return false;
        }
        mbedtls_sha256_context digestContext;
        mbedtls_sha256_init(&digestContext);
        const bool digestReady = mbedtls_sha256_starts(&digestContext, 0) == 0 &&
                                 mbedtls_sha256_update(&digestContext, work->external.receiptBytes(),
                                                       WeReadTime::ExternalTime::kSize) == 0 &&
                                 mbedtls_sha256_finish(&digestContext, work->digest) == 0;
        mbedtls_sha256_free(&digestContext);
        if (!digestReady) return false;
        for (unsigned i = 0; i < 32; ++i) std::snprintf(work->hex + i * 2, 3, "%02x", work->digest[i]);
        if (!work->manifest.receipt(manifest, work->receipt.identity, work->hex)) return false;
        switch (work->manifest.next(manifest)) {
          case WeReadTime::HandoverManifest::Next::Invalid:
            return false;
          case WeReadTime::HandoverManifest::Next::More:
            break;
          case WeReadTime::HandoverManifest::Next::End:
            if (!work->manifest.finish(manifest, work->receipt.identity)) return false;
            sealed = true;
            break;
        }
      } else {
        // Dates AFTER the completely verified handover belong to the device.
        // No synthetic duration: seed zero coverage, import measured source ms.
        work->receipt = {};
        work->receipt.identity = work->legacy.ledger().identity();
        if (!work->manifest.deviceOwnedDay(work->receipt.identity)) return false;
        if (work->external.hasExternal(work->receipt.identity) ||
            !work->receipt.balance(work->legacy.ledger(), pending))
          return false;
      }
      const auto& receipt = work->receipt;
      // First pass validates the complete handover before creating any WRP2 journal.
      if (!pass) continue;
      if (!work->pacedLog.configure(account, source.book, source.source, day.dayOrdinal,
                                    WeReadTime::SdByteLog::Format::Paced30) ||
          !work->paced.open(receipt) || !work->paced.collect(day.readingMs))
        return false;
      const auto& ledger = work->paced.ledger();
      totals.serviceMode = WeReadTime::ServiceClient::configured();
      if (!work->serviceLog.configure(account, source.book, source.source, day.dayOrdinal,
                                      WeReadTime::SdByteLog::Format::Service))
        return false;
      const uint64_t consumed = ledger.measuredMs() / 1000 - ledger.remaining();
      if (!work->service.open(ledger.identity(), consumed, ledger.measuredMs() / 1000)) return false;
      // Losing configuration never gives an already delegated range back to the
      // direct sender. Changed direct counters invalidate the service journal.
      if (work->service.owned() && (!totals.serviceMode || ledger.state() != WeReadTime::PacedLedger::State::Idle))
        return false;
      if (work->service.owned() > ledger.remaining()) return false;
      const uint64_t remaining = ledger.remaining() - work->service.owned();
      totals.pending += remaining + work->service.unacknowledged();
      totals.servicePending += work->service.pending() - work->service.unacknowledged();
      totals.serviceConfirmed += work->service.confirmed();
      if (work->service.owned()) {
        const auto checked = work->service.checkedAt();
        totals.serviceCheckedAt = serviceObserved ? std::min(totals.serviceCheckedAt, checked) : checked;
        serviceObserved = true;
      }
      totals.externalConfirmed += confirmed;
      totals.externalUnknown += unknown;
      totals.deviceConfirmed += ledger.verified();
      totals.deviceUnknown += ledger.quarantinedSeconds();
      const bool unresolved = ledger.state() != WeReadTime::PacedLedger::State::Idle;
      const bool choose =
          (unresolved && !blocked) || (!blocked && !totals.selectedDay && (remaining >= 1 || work->service.pending()));
      if (choose) {
        totals.selectedDay = day.dayOrdinal;
        if (selected) *selected = receipt;
        if (measured) *measured = day.readingMs;
      }
      if (unresolved) {
        totals.deviceUnknown += ledger.batchSeconds();
        blocked = true;
      }
    }
    if ((!source.deviceOwned && !sealed) || assigned != source.totalMs) return false;
  }
  return true;  // Unresolved records are selected for read-only recovery, never resends.
}

namespace {
// Main-task-owned lifetime, independent of screens. One process-wide sender.
WeReadTime::SendCoordinator& coordinator() {
  static WeReadTime::SendCoordinator value(millis());
  return value;
}
portMUX_TYPE statusLock = portMUX_INITIALIZER_UNLOCKED;
Status published;
char publishedBook[64] = {};
char publishedAccount[32] = {};
std::atomic<bool> workerDone{true};
bool wifiOwned = false;

void publish(Status value) {
  taskENTER_CRITICAL(&statusLock);
  value.revision = published.revision + 1;
  published = value;
  taskEXIT_CRITICAL(&statusLock);
}

void persistDiagnostic(const Status& status) {
  char record[768];
  auto diagnostic = status.diagnostic;
  diagnostic.preparationRetries = status.retries;
  const int n = diagnostic.encode(record, sizeof(record), unsigned(status.queue), unsigned(status.phase),
                                  unsigned(status.issue), millis());
  HalFile file;
  if (!n || !Storage.ensureDirectoryExists("/WeReadSync") ||
      !Storage.openFileForWrite("WRDiag", "/WeReadSync/last-sync-diagnostic.json", file)) {
    LOG_ERR("WRTime", "Diagnostic persistence failed; accounting unchanged");
    return;
  }
  if (file.write(reinterpret_cast<const uint8_t*>(record), n) != size_t(n)) {
    LOG_ERR("WRTime", "Diagnostic write failed; accounting unchanged");
  }
  file.flush();
}

struct ServiceWorkspace {
  explicit ServiceWorkspace(WeReadTime::ByteLog& log) : journal(log) {}
  WeReadTime::ServiceJournal journal;
  WeReadTime::ServiceBatch batch;
};
static_assert(sizeof(ServiceWorkspace) < 12 * 1024, "Batch handoff scratch exceeds fixed budget");

struct Job final : WeReadTime::TimeQueueSource {
  char account[32] = {}, book[64] = {}, sourceId[64] = {};
  std::unique_ptr<ReadingDayStats[]> days;
  size_t dayCount = 0;
  uint64_t totalMs = 0;
  bool deviceOwned = false;
  bool serviceMode = false;  // Frozen before task start; main-task reads are safe.
  Accounting accounting;
  WeReadTime::SdByteLog log;
  WeReadTime::PacedJournal journal{log};
  WeReadClient::DeviceTimeTransport transport;
  WeReadTime::TimeQueue queue{*this, journal, coordinator(), transport,
                              WeReadTime::TimeTransaction::BatchMode::Bounded60};
  WeReadTime::ExternalTime selected;
  uint64_t measured = 0;
  std::atomic<bool> stopping{false};
  Status current;

  Source source() const { return {book, sourceId, days.get(), dayCount, totalMs, deviceOwned}; }
  Result selectNext() override {
    // Audit a frozen source snapshot. Reading can append live stats concurrently
    // without racing a vector, changing this run's budget or invalidating pointers.
    if (!accounting.audit(source(), account, current.totals, &selected, &measured)) {
      current.auditFailed = true;
      return Result::Error;
    }
    if (!current.totals.selectedDay) return Result::Complete;
    if (!log.configure(account, book, sourceId, current.totals.selectedDay, WeReadTime::SdByteLog::Format::Paced30) ||
        !journal.open(selected) || !journal.collect(measured))
      return Result::Error;
    return Result::Ready;
  }
  void sample() {
    current.queue = queue.state();
    current.phase = queue.phase();
    current.issue = queue.issue();
    current.confirmed = queue.confirmed();
    current.retries = queue.preparationRetries();
    const auto waiting = queue.waitingSeconds();
    current.waitSeconds =
        current.phase == WeReadTime::TimeTransaction::State::RetryWait ? waiting : ((waiting + 4) / 5) * 5;
    current.diagnostic = transport.diagnostic();
  }
  void run() {
    if (serviceMode) {
      runService();
      return;
    }
    current.available = current.running = true;
    queue.begin();
    sample();
    publish(current);
    for (;;) {
      const auto before = current;
      const auto journalBefore = journal.ledger().state();
      const auto batchBefore = journal.ledger().batchSeconds();
      // Cooperative cancellation only BETWEEN complete TLS/journal operations.
      // A received ACK is persisted by step() before cancellation is observed.
      if (stopping.load())
        queue.cancel();
      else
        queue.step();
      sample();
      if (before.queue == WeReadTime::TimeQueue::State::Running &&
          journalBefore == WeReadTime::PacedLedger::State::Idle &&
          journal.ledger().state() != WeReadTime::PacedLedger::State::Idle) {
        const auto reserved = journal.ledger().batchSeconds();
        current.totals.pending = current.totals.pending >= reserved ? current.totals.pending - reserved : 0;
        current.totals.deviceUnknown += reserved;
      }
      if (before.queue == WeReadTime::TimeQueue::State::Running &&
          current.queue == WeReadTime::TimeQueue::State::Selecting) {
        current.totals.deviceConfirmed += batchBefore;
        current.totals.deviceUnknown =
            current.totals.deviceUnknown >= batchBefore ? current.totals.deviceUnknown - batchBefore : 0;
      }
      const bool changed = before.queue != current.queue || before.phase != current.phase ||
                           before.waitSeconds != current.waitSeconds || before.retries != current.retries;
      using Q = WeReadTime::TimeQueue::State;
      switch (current.queue) {
        case Q::Complete:
        case Q::Paused:
        case Q::Uncertain:
        case Q::StorageError:
          current.auditFailed = !accounting.audit(source(), account, current.totals);
          current.running = false;
          persistDiagnostic(current);
          publish(current);
          LOG_INF("WRTime", "Background finished queue=%u confirmed=%llu stack=%u", unsigned(current.queue),
                  static_cast<unsigned long long>(current.confirmed), unsigned(uxTaskGetStackHighWaterMark(nullptr)));
          return;
        case Q::Idle:
        case Q::Selecting:
        case Q::Running:
          break;
      }
      if (changed) publish(current);
      if (before.phase != current.phase && current.phase == WeReadTime::TimeTransaction::State::RetryWait) {
        persistDiagnostic(current);
      }
      vTaskDelay(pdMS_TO_TICKS(50));
    }
  }
  void runService() {
    using Q = WeReadTime::TimeQueue::State;
    [[maybe_unused]] const unsigned long runStartedAt = millis();
    LOG_INF("WRTime", "Service handoff begin days=%u", unsigned(dayCount));
    current.available = current.running = true;
    current.totals.serviceMode = true;
    current.queue = Q::Running;
    current.phase = WeReadTime::TimeTransaction::State::Sending;
    publish(current);
    WeReadTime::ServiceClient client;
    WeReadTime::SdByteLog serviceLog;
    const auto finish = [&](Q result) {
      [[maybe_unused]] const unsigned long auditStartedAt = millis();
      current.auditFailed = !accounting.audit(source(), account, current.totals);
      current.queue = current.auditFailed ? Q::StorageError : result;
      current.running = false;
      current.confirmed = current.totals.serviceConfirmed;
      publish(current);
      LOG_INF("WRTime", "Service handoff finished queue=%u elapsed_ms=%lu final_audit_ms=%lu stack=%u",
              unsigned(current.queue), millis() - runStartedAt, millis() - auditStartedAt,
              unsigned(uxTaskGetStackHighWaterMark(nullptr)));
    };
    // One fixed <=12 KiB journal/batch workspace cannot live on the TLS stack.
    // It exists only during this explicit run, preferably in PSRAM.
    memory::ByteBuffer serviceStorage;
    if (memory::psramHasHeadroom(sizeof(ServiceWorkspace), sizeof(ServiceWorkspace), 32 * 1024))
      serviceStorage = memory::makePsramByteBufferNoThrow(sizeof(ServiceWorkspace));
    std::unique_ptr<ServiceWorkspace> internalService;
    if (!serviceStorage &&
        memory::hasAllocationHeadroom(ESP.getFreeHeap(), ESP.getMaxAllocHeap(), sizeof(ServiceWorkspace),
                                      sizeof(ServiceWorkspace), 96 * 1024, 32 * 1024))
      internalService = makeUniqueNoThrow<ServiceWorkspace>(serviceLog);
    if (!serviceStorage && !internalService) {
      LOG_ERR("WRTime", "OOM: service batch workspace");
      finish(Q::Paused);
      return;
    }
    auto* workspace = serviceStorage ? new (serviceStorage.get()) ServiceWorkspace(serviceLog) : internalService.get();
    auto& service = workspace->journal;
    auto& batch = workspace->batch;
    ScopedCleanup serviceCleanup{[&] {
      if (serviceStorage) workspace->~ServiceWorkspace();
    }};
    if (!accounting.audit(source(), account, current.totals)) {
      finish(Q::StorageError);
      return;
    }
    LOG_INF("WRTime", "Service handoff audit ready elapsed_ms=%lu", millis() - runStartedAt);
    if (!client.connect(account) || !client.supportsBatch()) {
      finish(Q::Paused);
      return;
    }
    LOG_INF("WRTime", "Service handoff identity ready elapsed_ms=%lu", millis() - runStartedAt);
    bool review = false, recoveredTail = false;
    const unsigned long startedAt = millis();
    constexpr unsigned long handoffBudgetMs = 60000;
    const auto interrupted = [&] {
      if (stopping.load() || millis() - startedAt >= handoffBudgetMs) {
        finish(Q::Paused);
        return true;
      }
      return false;
    };
    WeReadTime::PacedLedger ledger;
    const auto loadDay = [&](uint32_t day) {
      if (!log.configure(account, book, sourceId, day, WeReadTime::SdByteLog::Format::Paced30)) return false;
      uint64_t length = 0;
      uint8_t frame[WeReadTime::PacedLedger::kSize];
      if (log.size(length) != WeReadTime::ByteLog::ReadState::Ready || length < sizeof(frame) ||
          !log.read(length - sizeof(frame), frame, sizeof(frame)) || !ledger.decode(frame) ||
          ledger.state() != WeReadTime::PacedLedger::State::Idle ||
          !serviceLog.configure(account, book, sourceId, day, WeReadTime::SdByteLog::Format::Service) ||
          !service.open(ledger.identity(), ledger.measuredMs() / 1000 - ledger.remaining(),
                        ledger.measuredMs() / 1000) ||
          !service.matchesDevice(client.device()))
        return false;
      return true;
    };
    const auto flush = [&] {
      if (!batch.count) return true;
      if (interrupted()) return false;
      [[maybe_unused]] const unsigned long batchStartedAt = millis();
      LOG_INF("WRTime", "Service handoff batch begin items=%u elapsed_ms=%lu", unsigned(batch.count),
              batchStartedAt - runStartedAt);
      const auto result = client.exchangeBatch(ledger.identity(), batch);
      LOG_INF("WRTime", "Service handoff batch result=%u request_ms=%lu", unsigned(result), millis() - batchStartedAt);
      using R = WeReadTime::ServiceClient::Result;
      switch (result) {
        case R::Full:
          current.serviceQueueFull = true;
          finish(Q::Paused);
          return false;
        case R::Failed:
          finish(Q::Paused);
          return false;
        case R::Review:
          review = true;
          break;
        case R::Accepted:
        case R::Confirmed:
          break;
      }
      // Validate the complete ordered response before persisting any receipt.
      // Power loss here leaves the remaining immutable Reserved IDs recoverable.
      const auto now = std::time(nullptr);
      for (size_t i = 0; i < batch.count; ++i) {
        const auto& item = batch.items[i];
        if (!loadDay(item.day) || !service.select(item.start, item.end) ||
            !service.accept(item.receipt == WeReadTime::ServiceBatch::Receipt::Confirmed, item.receivedCredit,
                            now > 0 ? uint64_t(now) : 0)) {
          finish(Q::StorageError);
          return false;
        }
      }
      batch.count = 0;
      return true;
    };
    const auto collect = [&](uint32_t day) {
      if (!batch.add(day, service)) {
        finish(Q::StorageError);
        return false;
      }
      return batch.count < WeReadTime::ServiceBatch::kMaxItems || flush();
    };
    // Combine old receipts with one reserved/new range per date. Recovering
    // an older tail may expose one more range, collected in the second round.
    for (unsigned pass = 0; pass < 2; ++pass) {
      if (pass && !recoveredTail) break;
      for (size_t index = 0; index < dayCount; ++index) {
        if (interrupted()) return;
        const auto day = days[index].dayOrdinal;
        if (!loadDay(day)) {
          finish(Q::StorageError);
          return;
        }
        if (!pass) {
          uint64_t cursor = 0;
          for (unsigned queries = 0; queries < 4 && service.selectAccepted(cursor); ++queries) {
            cursor = service.end();
            if (!collect(day)) return;
          }
        }
        if (service.selectReserved()) {
          recoveredTail |= service.end() < ledger.measuredMs() / 1000;
          if (!collect(day)) return;
        } else if (ledger.remaining() > service.owned()) {
          // A full local task array must still query old receipts. Confirmed
          // tasks can free slots before reserving new measured time.
          if (!service.capacity() && batch.count) {
            if (!flush()) return;
            if (!loadDay(day)) {
              finish(Q::StorageError);
              return;
            }
          }
          if (!service.capacity()) {
            current.serviceQueueFull = true;
            finish(Q::Paused);
            return;
          }
          if (!service.reserve(client.device())) {
            finish(Q::StorageError);
            return;
          }
          if (!collect(day)) return;
        }
        vTaskDelay(1);
      }
      if (!flush()) return;
    }
    // Acceptance ends the device network task; cloud work continues on server.
    finish(review ? Q::Uncertain : Q::Complete);
  }
};
static_assert(sizeof(Job) < 21 * 1024, "Background job exceeds fixed workspace budget");
struct JobDeleter {
  bool external = false;
  void operator()(Job* ptr) const {
    if (!ptr) return;
    if (external) {
      ptr->~Job();
      memory::FreeDeleter{}(reinterpret_cast<uint8_t*>(ptr));
    } else {
      delete ptr;
    }
  }
};
using JobPtr = std::unique_ptr<Job, JobDeleter>;
JobPtr job;

void worker(void* argument) {
  // The starter checks real heap headroom after FreeRTOS allocates this task's
  // stack. Do not touch the shared job before that check completes.
  if (ulTaskNotifyTake(pdTRUE, portMAX_DELAY) == 0) {
    workerDone.store(true, std::memory_order_release);
    vTaskDelete(nullptr);
    return;
  }
  static_cast<Job*>(argument)->run();
  // Last access to Job precedes this release. Main may now destroy all scratch.
  workerDone.store(true, std::memory_order_release);
  vTaskDelete(nullptr);
}
}  // namespace

bool active() { return job && !workerDone.load(std::memory_order_acquire); }
bool showSyncIndicator() {
  taskENTER_CRITICAL(&statusLock);
  const bool running = published.available && published.running;
  taskEXIT_CRITICAL(&statusLock);
  return running;
}
bool ownsWifi() { return wifiOwned; }
void releaseWifi() {
  if (!wifiOwned || active()) return;
  WiFi.disconnect(false);
  WiFi.mode(WIFI_OFF);
  wifiOwned = false;
}
void poll() {
  if (job && workerDone.load(std::memory_order_acquire)) {
    job.reset();
    releaseWifi();
  }
}
void pause() {
  if (active()) job->stopping.store(true);
}
bool prepareToLeaveReading() {
  pause();
  poll();
  return !active();
}
bool prepareForSleep() {
  // Complete the frozen service handoff, without waiting for cloud credit.
  // Direct-mode uploads still pause cooperatively between complete operations.
  if (job && job->serviceMode) {
    poll();
    return !active();
  }
  return prepareToLeaveReading();
}
bool canContinueIn(const char* activityName, bool reader, bool home) {
  if (reader || home) return true;
  if (!activityName) return false;
  // Explicit local surfaces only. New network/settings/raw-storage screens
  // must drain the worker before their onEnter() can change shared resources.
  static constexpr const char* localScreens[] = {"WeReadProgressSync",
                                                 "EpubReaderMenu",
                                                 "EpubReaderBookmarks",
                                                 "EpubReaderFootnotes",
                                                 "EpubReaderChapterSelection",
                                                 "EpubReaderPercentSelection",
                                                 "TxtReaderChapterSelection",
                                                 "XtcReaderChapterSelection",
                                                 "DictionaryWordSelect",
                                                 "DictionaryDefinition",
                                                 "QrDisplay"};
  for (const auto* name : localScreens) {
    if (!strcmp(activityName, name)) return true;
  }
  return false;
}
bool status(const char* book, Status& result, const char* account) {
  taskENTER_CRITICAL(&statusLock);
  const bool matches =
      book && published.available && !strcmp(book, publishedBook) && (!account || !strcmp(account, publishedAccount));
  if (matches) result = published;
  taskEXIT_CRITICAL(&statusLock);
  return matches;
}

#if CROSSMUX_USB_DEBUG
bool debugStatus(Status& result) {
  taskENTER_CRITICAL(&statusLock);
  result = published;
  taskEXIT_CRITICAL(&statusLock);
  return result.available;
}
#endif

void dismiss(const char* book) {
  if (active()) return;
  taskENTER_CRITICAL(&statusLock);
  if (book && !strcmp(book, publishedBook)) published.available = false;
  taskEXIT_CRITICAL(&statusLock);
}

namespace {
StartFailure startFailure = StartFailure::None;
}
StartFailure lastStartFailure() { return startFailure; }

bool start(const Source& source, const char* account) {
  poll();
  startFailure = StartFailure::None;
  // A busy rejection must not compete with the live worker for SD access.
  if (active()) {
    startFailure = StartFailure::Busy;
    return false;
  }
  auto internalHeap = HalMemory::getInternalHeap();
  unsigned freeHeap = internalHeap.freeBytes;
  unsigned largestBlock = internalHeap.largestBlockBytes;
  size_t budget = 0, contiguous = 0;
  // 64 KiB stays internal for TLS/network/reader small allocations, including
  // a 16 KiB contiguous floor for remaining internal allocations.
  // TLS's external capacity is usable only with the boot-installed allocator.
  // The other 32 KiB of the old 96 KiB reserve may
  // live in PSRAM only when the job actually lives there and that heap has
  // 256 KiB plus 32 KiB spare. Stack, audit, source and fallback workspace are
  // still charged entirely to internal RAM; no default-allocator guess here.
  constexpr size_t externalReserve = 32 * 1024;
  size_t freeReserve = 96 * 1024;
  size_t blockReserve = 32 * 1024;
  bool splitReserve = false;
  bool postAllocation = false;
  const auto externalHeadroom = [&] {
    // Explicit PSRAM allocation alone does not prove malloc/TLS/reader buffers
    // can use it. Default-capability free space must include the external
    // reserve in addition to ALL free internal bytes, avoiding double counting.
    const auto available = HalMemory::getDefaultHeap();
    return HalTlsMemory::usesPsram() && memory::psramHasHeadroom(externalReserve, externalReserve, 32 * 1024) &&
           memory::hasAllocationHeadroom(available.freeBytes, available.largestBlockBytes, externalReserve,
                                         externalReserve, internalHeap.freeBytes + memory::PSRAM_FREE_RESERVE, 0);
  };
  const auto refreshHeap = [&] {
    internalHeap = HalMemory::getInternalHeap();
    freeHeap = internalHeap.freeBytes;
    largestBlock = internalHeap.largestBlockBytes;
  };
  const auto recordStart = [&](StartFailure reason) {
    // Bounded, credential-free evidence for file-manager-only devices. Keep
    // startup evidence separate from the last transaction/cloud receipt. A
    // successful start replaces a stale failure record from an earlier run.
    char record[384];
    const int n =
        std::snprintf(record, sizeof(record),
                      "{\"schema\":2,\"reason\":%u,\"free_heap\":%u,\"largest_block\":%u,"
                      "\"budget\":%u,\"contiguous\":%u,\"free_reserve\":%u,\"block_reserve\":%u,"
                      "\"psram_free\":%u,\"split_reserve\":%u,\"post_allocation\":%u,"
                      "\"wifi_connected\":%u,\"days\":%u,\"uptime_ms\":%lu}\n",
                      unsigned(reason), freeHeap, largestBlock, unsigned(budget), unsigned(contiguous),
                      unsigned(freeReserve), unsigned(blockReserve), unsigned(HalMemory::getPsramHeap().freeBytes),
                      unsigned(splitReserve), unsigned(postAllocation), unsigned(WiFi.status() == WL_CONNECTED),
                      unsigned(source.count), static_cast<unsigned long>(millis()));
    HalFile file;
    if (n > 0 && size_t(n) < sizeof(record) && Storage.ensureDirectoryExists("/WeReadSync") &&
        Storage.openFileForWrite("WRTime", "/WeReadSync/last-start-diagnostic.json", file)) {
      if (file.write(reinterpret_cast<const uint8_t*>(record), size_t(n)) != size_t(n))
        LOG_ERR("WRTime", "Startup diagnostic write failed");
      file.flush();
    }
  };
  const auto fail = [&](StartFailure reason) {
    startFailure = reason;
    recordStart(reason);
    LOG_ERR("WRTime", "Startup rejected reason=%u free=%u largest=%u budget=%u contiguous=%u", unsigned(reason),
            freeHeap, largestBlock, unsigned(budget), unsigned(contiguous));
    return false;
  };
  if (!account || !*account || strlen(account) >= 32 || !source.book || !*source.book || strlen(source.book) >= 64 ||
      !source.source || !*source.source || strlen(source.source) >= 64 || !source.days || !source.count ||
      source.count > 4096)
    return fail(StartFailure::InvalidSource);
  if (WiFi.status() != WL_CONNECTED) return fail(StartFailure::Network);
  // 12 KiB task stack + <=21 KiB job + <5 KiB audit + 16 bytes per source day
  // (<=64 KiB). Fallible, allocated only on explicit start and freed on finish.
  // A live vector reference races reading; a maximum-sized static array would
  // permanently consume C3 RAM. Keep headroom for TLS AND the resumed reader.
  // Service POST adds a nested exchange frame and TLS client below request().
  // Keep that call chain off the edge of the former 8 KiB worker stack.
  constexpr size_t stackBytes = 12 * 1024;
  // CPU-only workspace, never an ISR or DMA buffer. Allocate <=21 KiB once
  // in PSRAM where available; a task-stack/static workspace is unsuitable for
  // its size/lifetime. Preserve the conservative internal-only fallback.
  memory::ByteBuffer externalJob;
  if (memory::psramHasHeadroom(sizeof(Job), sizeof(Job), 32 * 1024))
    externalJob = memory::makePsramByteBufferNoThrow(sizeof(Job));
  refreshHeap();
  splitReserve = externalJob && externalHeadroom();
  if (splitReserve) {
    freeReserve = 64 * 1024;
    blockReserve = 16 * 1024;
  }
  const size_t internalJobBytes = externalJob ? 0 : sizeof(Job);
  const bool serviceMode = WeReadTime::ServiceClient::configured();
  const size_t serviceScratchBytes =
      serviceMode && !memory::psramHasHeadroom(sizeof(ServiceWorkspace), sizeof(ServiceWorkspace), 32 * 1024)
          ? sizeof(ServiceWorkspace)
          : 0;
  refreshHeap();
  static_assert(sizeof(ReadingDayStats) <= 16, "Source snapshot day budget changed");
#if !defined(SIMULATOR)
  budget =
      internalJobBytes + source.count * sizeof(ReadingDayStats) + stackBytes + 6 * 1024 + 1024 + serviceScratchBytes;
  contiguous = std::max({internalJobBytes, source.count * sizeof(ReadingDayStats), stackBytes, serviceScratchBytes});
  // A single largest block need not hold both the task stack and the TLS
  // reserve. Check each actual allocation first, then measure the remainder.
  contiguous = std::max(contiguous, blockReserve);
  if (!memory::hasAllocationHeadroom(freeHeap, largestBlock, budget, contiguous, freeReserve, 0)) {
    LOG_ERR("WRTime", "Insufficient heap for background sync and reader (%u bytes)", unsigned(budget));
    return fail(StartFailure::Headroom);
  }
#endif
  JobPtr next;
  if (externalJob) {
    // Placement construction performs no allocation; storage was checked above.
    auto* instance = new (externalJob.get()) Job();
    externalJob.release();
    next = JobPtr(instance, JobDeleter{true});
  } else {
    auto internal = makeUniqueNoThrow<Job>();
    next = JobPtr(internal.release(), JobDeleter{false});
  }
  if (!next) {
    LOG_ERR("WRTime", "OOM: background job");
    return fail(StartFailure::JobMemory);
  }
  next->days = makeUniqueNoThrow<ReadingDayStats[]>(source.count);
  if (!next->days) {
    LOG_ERR("WRTime", "OOM: background source snapshot");
    return fail(StartFailure::SourceMemory);
  }
  std::copy_n(source.days, source.count, next->days.get());
  next->dayCount = source.count;
  next->totalMs = source.totalMs;
  next->deviceOwned = source.deviceOwned;
  next->serviceMode = serviceMode;
  strcpy(next->account, account);
  strcpy(next->book, source.book);
  strcpy(next->sourceId, source.source);
  job = std::move(next);
  Status initial;
  initial.available = initial.running = true;
  initial.totals.serviceMode = WeReadTime::ServiceClient::configured();
  initial.queue = WeReadTime::TimeQueue::State::Selecting;
  initial.phase = WeReadTime::TimeTransaction::State::Preparing;
  taskENTER_CRITICAL(&statusLock);
  strcpy(publishedBook, source.book);
  strcpy(publishedAccount, account);
  taskEXIT_CRITICAL(&statusLock);
  publish(initial);
  workerDone.store(false, std::memory_order_release);
  TaskHandle_t task = nullptr;
  if (xTaskCreate(worker, "WeReadTime", stackBytes, job.get(), 1, &task) != pdTRUE) {
    workerDone.store(true, std::memory_order_release);
    job.reset();
    initial.available = false;  // No run exists; do not retain zero totals as an audit result.
    initial.running = false;
    initial.queue = WeReadTime::TimeQueue::State::Paused;
    initial.phase = WeReadTime::TimeTransaction::State::NotSent;
    initial.diagnostic.stage = WeReadTime::Diagnostic::Stage::StartupMemory;
    publish(initial);
    LOG_ERR("WRTime", "OOM: background task stack/TCB");
    return fail(StartFailure::TaskMemory);
  }
#if !defined(SIMULATOR)
  postAllocation = true;
  refreshHeap();
  budget = 6 * 1024 + 1024;
  contiguous = 0;
  if (!memory::hasAllocationHeadroom(freeHeap, largestBlock, budget, contiguous, freeReserve, blockReserve) ||
      (splitReserve && !externalHeadroom())) {
    vTaskDelete(task);  // The worker is still blocked on its start notification.
    workerDone.store(true, std::memory_order_release);
    job.reset();
    initial.available = false;
    initial.running = false;
    initial.queue = WeReadTime::TimeQueue::State::Paused;
    initial.phase = WeReadTime::TimeTransaction::State::NotSent;
    initial.diagnostic.stage = WeReadTime::Diagnostic::Stage::StartupMemory;
    publish(initial);
    return fail(StartFailure::Headroom);
  }
#endif
  wifiOwned = true;
  recordStart(StartFailure::None);
  LOG_INF("WRTime", "Startup admitted free=%u largest=%u reserve=%u block_reserve=%u psram=%u split=%u", freeHeap,
          largestBlock, unsigned(freeReserve), unsigned(blockReserve), unsigned(HalMemory::getPsramHeap().freeBytes),
          unsigned(splitReserve));
  xTaskNotify(task, 0, eIncrement);
  return true;
}

bool hasPendingServiceTime(const Source& source, const char* account) {
  if (!WeReadTime::ServiceClient::configured() || !account || !*account || !source.days || !source.count ||
      source.count > 4096) {
    return false;
  }
  Accounting audit;
  Totals totals;
  if (!audit.audit(source, account, totals)) return false;
  return totals.pending > 0 || totals.servicePending > 0;
}

bool handoffServiceOnSession(const Source& source, const char* account, WeReadHttpClient::Session* session,
                             const int timeoutMs, const unsigned long deadlineMs) {
  if (!WeReadTime::ServiceClient::configured() || !account || !*account || !source.book || !*source.book ||
      !source.source || !*source.source || !source.days || !source.count || source.count > 4096) {
    return false;
  }
  if (static_cast<long>(millis() - deadlineMs) >= 0) return false;

  Accounting audit;
  Totals totals;
  if (!audit.audit(source, account, totals)) return false;
  if (totals.pending == 0 && totals.servicePending == 0) return true;

  WeReadTime::ServiceClient client;
  client.setSession(session);
  client.setTimeoutMs(timeoutMs);
  if (!client.connect(account) || !client.supportsBatch()) return false;

  WeReadTime::SdByteLog log;
  WeReadTime::SdByteLog serviceLog;
  memory::ByteBuffer serviceStorage;
  if (memory::psramHasHeadroom(sizeof(ServiceWorkspace), sizeof(ServiceWorkspace), 32 * 1024))
    serviceStorage = memory::makePsramByteBufferNoThrow(sizeof(ServiceWorkspace));
  std::unique_ptr<ServiceWorkspace> internalService;
  if (!serviceStorage &&
      memory::hasAllocationHeadroom(ESP.getFreeHeap(), ESP.getMaxAllocHeap(), sizeof(ServiceWorkspace),
                                    sizeof(ServiceWorkspace), 64 * 1024, 16 * 1024))
    internalService = makeUniqueNoThrow<ServiceWorkspace>(serviceLog);
  if (!serviceStorage && !internalService) {
    LOG_ERR("WRTime", "OOM: sleep service batch workspace");
    return false;
  }
  auto* workspace = serviceStorage ? new (serviceStorage.get()) ServiceWorkspace(serviceLog) : internalService.get();
  auto& service = workspace->journal;
  auto& batch = workspace->batch;
  ScopedCleanup serviceCleanup{[&] {
    if (serviceStorage) workspace->~ServiceWorkspace();
  }};

  WeReadTime::PacedLedger ledger;
  const auto loadDay = [&](const uint32_t day) {
    if (!log.configure(account, source.book, source.source, day, WeReadTime::SdByteLog::Format::Paced30)) return false;
    uint64_t length = 0;
    uint8_t frame[WeReadTime::PacedLedger::kSize];
    if (log.size(length) != WeReadTime::ByteLog::ReadState::Ready || length < sizeof(frame) ||
        !log.read(length - sizeof(frame), frame, sizeof(frame)) || !ledger.decode(frame) ||
        ledger.state() != WeReadTime::PacedLedger::State::Idle ||
        !serviceLog.configure(account, source.book, source.source, day, WeReadTime::SdByteLog::Format::Service) ||
        !service.open(ledger.identity(), ledger.measuredMs() / 1000 - ledger.remaining(), ledger.measuredMs() / 1000) ||
        !service.matchesDevice(client.device())) {
      return false;
    }
    return true;
  };
  const auto expired = [&] { return static_cast<long>(millis() - deadlineMs) >= 0; };
  const auto flush = [&] {
    if (!batch.count) return true;
    if (expired()) return false;
    const auto result = client.exchangeBatch(ledger.identity(), batch);
    using R = WeReadTime::ServiceClient::Result;
    if (result == R::Full || result == R::Failed) return false;
    const auto now = std::time(nullptr);
    for (size_t i = 0; i < batch.count; ++i) {
      const auto& item = batch.items[i];
      if (!loadDay(item.day) || !service.select(item.start, item.end) ||
          !service.accept(item.receipt == WeReadTime::ServiceBatch::Receipt::Confirmed, item.receivedCredit,
                          now > 0 ? uint64_t(now) : 0)) {
        return false;
      }
    }
    batch.count = 0;
    return true;
  };
  const auto collect = [&](const uint32_t day) {
    if (!batch.add(day, service)) return false;
    return batch.count < WeReadTime::ServiceBatch::kMaxItems || flush();
  };

  bool recoveredTail = false;
  for (unsigned pass = 0; pass < 2; ++pass) {
    if (pass && !recoveredTail) break;
    for (size_t index = 0; index < source.count; ++index) {
      if (expired()) return false;
      const uint32_t day = source.days[index].dayOrdinal;
      if (!loadDay(day)) return false;
      if (!pass) {
        uint64_t cursor = 0;
        for (unsigned queries = 0; queries < 4 && service.selectAccepted(cursor); ++queries) {
          cursor = service.end();
          if (!collect(day)) return false;
        }
      }
      if (service.selectReserved()) {
        recoveredTail |= service.end() < ledger.measuredMs() / 1000;
        if (!collect(day)) return false;
      } else if (ledger.remaining() > service.owned()) {
        if (!service.capacity() && batch.count) {
          if (!flush() || !loadDay(day)) return false;
        }
        if (!service.capacity()) return false;
        if (!service.reserve(client.device())) return false;
        if (!collect(day)) return false;
      }
    }
    if (!flush()) return false;
  }
  return true;
}
}  // namespace WeReadTimeSync
#endif
