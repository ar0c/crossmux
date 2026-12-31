#include "WeReadAutoSync.h"

#ifdef ENABLE_CHINESE_VERSION

#include <Arduino.h>
#include <GfxRenderer.h>
#include <HalSystem.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <WiFi.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "ManagedWeReadClient.h"
#include "ReadingStatsStore.h"
#include "WeReadClient.h"
#include "WeReadDeviceTimeSource.h"
#include "WeReadHttpClient.h"
#include "WeReadServiceClient.h"
#include "WeReadStore.h"
#include "WeReadTimeSync.h"
#include "WifiCredentialStore.h"
#include "components/UITheme.h"

namespace WeReadAutoSync {
namespace {

constexpr unsigned long kAutoWifiFailCooldownMs = 10UL * 60UL * 1000UL;
constexpr unsigned long kSleepWifiJoinBudgetMs = 7000UL;
constexpr unsigned long kSleepSyncTotalBudgetMs = 15000UL;
constexpr int kSleepRequestTimeoutMs = 6000;
constexpr int kMinAutoSyncBatteryPercent = 20;
constexpr size_t kMaxSleepBooks = 3;

bool hasAutoWifiFailure = false;
unsigned long lastAutoWifiFailureMs = 0;

struct SleepCandidate {
  const ReadingBookStats* stats = nullptr;
  const WeReadOwnedTime* owned = nullptr;
  char bookId[64] = {};
  bool needsProgress = false;
  bool needsTime = false;
  uint32_t lastReadAt = 0;
};

bool isStandardWeReadBookId(const char* bookId) {
  return bookId && bookId[0] != '\0' && strncmp(bookId, "MP_WXS_", 7) != 0;
}

bool pushManagedProgressOnSession(const SleepCandidate& candidate, const WeReadClient::ManagedWeReadClient& managed,
                                  WeReadHttpClient::Session& session, uint8_t* ioBuffer, const size_t ioBufferSize) {
  const std::string bookDir = WeReadStore::bookDirectory(candidate.bookId);
  const std::string pendingPath = bookDir + "/managed-progress.part";
  WeReadStore::SyncState syncState;
  const bool hasSyncState = WeReadStore::loadSyncState(bookDir, syncState);
  const bool hasOutbox = Storage.exists(pendingPath.c_str());
  if (!hasOutbox && (!hasSyncState || !syncState.localDirty() || syncState.conflictPending() ||
                     syncState.baselineUpdateTime == 0)) {
    return false;
  }

  char command[384];
  if (hasOutbox) {
    HalFile file;
    if (!Storage.openFileForRead("WRAuto", pendingPath, file)) return false;
    const auto size = file.fileSize64();
    if (!size || size >= sizeof(command) || file.read(reinterpret_cast<uint8_t*>(command), size) != int(size))
      return false;
    command[size] = '\0';
  } else {
    WeReadStore::TocRecord chapter;
    uint32_t chapterOffset = 0;
    const std::string tocPath = WeReadStore::tocPath(candidate.bookId);
    float fraction = static_cast<float>(syncState.baselineMillionths) / 1000000.0f;
    bool mapped =
        WeReadStore::mapNativeOffsetToChapter(tocPath, syncState.localTocIndex, syncState.localChapterOffset, chapter,
                                              chapterOffset);
    if (mapped) {
      uint32_t ignoredToc = 0;
      float ignoredChapterFrac = 0.0f;
      WeReadStore::mapChapterToPosition(tocPath, chapter.chapterUid, chapterOffset, ignoredToc, ignoredChapterFrac,
                                        fraction);
    } else {
      mapped = WeReadStore::mapVisibleOffsetToChapter(tocPath, syncState.localTocIndex, syncState.localChapterOffset,
                                                      chapter, chapterOffset, fraction);
    }
    if (!mapped) return false;
    const int n = snprintf(
        command, sizeof(command),
        "{\"book_id\":\"%s\",\"chapter_uid\":\"%s\",\"chapter_idx\":%u,\"chapter_offset\":%u,\"progress\":%u,"
        "\"expected_update_time\":%u}",
        candidate.bookId, chapter.chapterUid, unsigned(chapter.chapterIdx), unsigned(chapterOffset),
        unsigned(std::max(0.0f, std::min(1.0f, fraction)) * 100.0f), unsigned(syncState.baselineUpdateTime));
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(command)) return false;
    HalFile file;
    if (!Storage.openFileForWrite("WRAuto", pendingPath, file) ||
        file.write(reinterpret_cast<const uint8_t*>(command), static_cast<size_t>(n)) != static_cast<size_t>(n)) {
      return false;
    }
    file.flush();
  }

  WeReadClient::ManagedWeReadClient::Metadata metadata;
  if (!managed.metadata("/api/v2/progress-jobs", reinterpret_cast<const uint8_t*>(command), strlen(command), ioBuffer,
                        ioBufferSize, metadata, &session, kSleepRequestTimeoutMs)) {
    return false;
  }
  if (strcmp(metadata.book, candidate.bookId) != 0) return false;
  if (!strcmp(metadata.state, "conflict")) {
    Storage.remove(pendingPath.c_str());
    syncState.flags |= WeReadStore::kSyncFlagConflictPending;
    WeReadStore::saveSyncState(bookDir, syncState);
    LOG_INF("WRAuto", "Sleep managed progress conflict recorded for %s", candidate.bookId);
    return true;
  }
  if (!strcmp(metadata.state, "verified")) {
    Storage.remove(pendingPath.c_str());
    syncState.flags = 0;
    WeReadStore::saveSyncState(bookDir, syncState);
    LOG_INF("WRAuto", "Sleep managed progress verified for %s", candidate.bookId);
    return true;
  }
  if (metadata.accepted && (!strcmp(metadata.state, "queued") || !strcmp(metadata.state, "running"))) {
    // Keep managed-progress.part intact for idempotent follow-up verification.
    syncState.flags = static_cast<uint8_t>((syncState.flags & ~WeReadStore::kSyncFlagLocalDirty) |
                                           WeReadStore::kSyncFlagBaselinePendingVerify);
    WeReadStore::saveSyncState(bookDir, syncState);
    LOG_INF("WRAuto", "Sleep managed progress durably accepted (%s) for %s", metadata.state, candidate.bookId);
    return true;
  }
  return false;
}

void pushDirectProgressBounded(const SleepCandidate& candidate, const unsigned long deadlineMs) {
  WeReadStore::SyncState syncState;
  const std::string bookDir = WeReadStore::bookDirectory(candidate.bookId);
  if (!WeReadStore::loadSyncState(bookDir, syncState) || !syncState.localDirty() || syncState.conflictPending() ||
      syncState.baselineUpdateTime == 0) {
    return;
  }
  auto op = makeUniqueNoThrow<WeReadClient::Operation>();
  if (!op) {
    LOG_ERR("WRAuto", "OOM: direct sleep progress operation");
    return;
  }
  WeReadClient::ProgressSyncInput input;
  input.localFraction = static_cast<float>(syncState.baselineMillionths) / 1000000.0f;
  input.localTocIndex = syncState.localTocIndex;
  input.localOffset = syncState.localChapterOffset;
  input.localOffsetBasis = WeReadClient::LocalOffsetBasis::RawXhtmlUtf16;
  if (!op->beginProgressSync(candidate.bookId, input, WeReadClient::ProgressSyncMode::AutoPush)) return;

  struct DeadlineCtx {
    unsigned long deadlineMs;
  } ctx{deadlineMs};
  const auto abortOnDeadline = [](void* raw) {
    return static_cast<long>(millis() - static_cast<const DeadlineCtx*>(raw)->deadlineMs) >= 0;
  };
  while (op->active()) {
    if (abortOnDeadline(&ctx)) {
      op->cancel();
      break;
    }
    const auto ev = op->step(nullptr, nullptr, abortOnDeadline, &ctx);
    if (ev == WeReadClient::Operation::Event::Complete || ev == WeReadClient::Operation::Event::Failed ||
        ev == WeReadClient::Operation::Event::Cancelled) {
      break;
    }
    delay(10);
  }
  op->reset();
}

}  // namespace

bool canAttemptAutoWifi() {
  if (!hasAutoWifiFailure) return true;
  return (millis() - lastAutoWifiFailureMs) >= kAutoWifiFailCooldownMs;
}

void noteAutoWifiJoinFailed() {
  hasAutoWifiFailure = true;
  lastAutoWifiFailureMs = millis();
}

void noteAutoWifiJoinSucceeded() { hasAutoWifiFailure = false; }

bool hasSavedWifiCredential() {
  WIFI_STORE.loadFromFile();
  return WIFI_STORE.findCredential(WIFI_STORE.getLastConnectedSsid()).has_value();
}

void runSleepAutoSync(GfxRenderer& renderer, const int batteryPercent, const bool allowNetwork, const bool showPopup) {
  if (!allowNetwork || batteryPercent < kMinAutoSyncBatteryPercent || WeReadTimeSync::active()) return;

  auto session = makeUniqueNoThrow<WeReadStore::Session>();
  if (!session || !WeReadClient::ManagedWeReadClient::loadAccount(*session)) return;
  char account[64] = {};
  strncpy(account, session->vid, sizeof(account) - 1);
  session->clear();
  session.reset();
  if (!account[0]) return;

  const bool managedMode = WeReadClient::ManagedWeReadClient::required();
  HalSystem::DeviceId device{};
  const bool hasDeviceId = HalSystem::getDeviceId(device);

  SleepCandidate candidates[kMaxSleepBooks];
  size_t candidateCount = 0;

  for (const auto& book : READING_STATS.getBooks()) {
    char bookId[64] = {};
    if (!WeReadStore::findBookIdForPath(book.path, bookId, sizeof(bookId)) || !isStandardWeReadBookId(bookId)) {
      continue;
    }
    const std::string bookDir = WeReadStore::bookDirectory(bookId);
    WeReadStore::SyncState syncState;
    const bool hasSync = WeReadStore::loadSyncState(bookDir, syncState);
    const bool hasOutbox = managedMode && Storage.exists((bookDir + "/managed-progress.part").c_str());
    const bool needsProgress =
        hasOutbox || (hasSync && syncState.localDirty() && !syncState.conflictPending() &&
                      (managedMode || syncState.baselineUpdateTime > 0));

    const WeReadOwnedTime* owned = nullptr;
    bool needsTime = false;
    if (managedMode && hasDeviceId) {
      char expectedSource[64] = {};
      if (WeReadTime::deviceSource(device.data(), book.bookId.c_str(), expectedSource)) {
        for (const auto& entry : book.wereadOwnedTime) {
          if (!strcmp(entry.account, account) && !strcmp(entry.remoteBook, bookId) &&
              !strcmp(entry.source, expectedSource) && !entry.days.empty()) {
            WeReadTimeSync::Source src(bookId, entry.source, entry.days.data(), entry.days.size(), entry.totalMs, true);
            if (WeReadTimeSync::hasPendingServiceTime(src, account)) {
              owned = &entry;
              needsTime = true;
            }
            break;
          }
        }
      }
    }

    if (!needsProgress && !needsTime) continue;

    SleepCandidate candidate;
    candidate.stats = &book;
    candidate.owned = owned;
    strncpy(candidate.bookId, bookId, sizeof(candidate.bookId) - 1);
    candidate.needsProgress = needsProgress;
    candidate.needsTime = needsTime;
    candidate.lastReadAt = book.lastReadAt;

    // Keep top kMaxSleepBooks ordered by most recently read.
    size_t insertAt = candidateCount;
    for (size_t i = 0; i < candidateCount; ++i) {
      if (candidate.lastReadAt > candidates[i].lastReadAt) {
        insertAt = i;
        break;
      }
    }
    if (insertAt < kMaxSleepBooks) {
      const size_t limit = std::min(candidateCount, kMaxSleepBooks - 1);
      for (size_t j = limit; j > insertAt; --j) candidates[j] = candidates[j - 1];
      candidates[insertAt] = candidate;
      if (candidateCount < kMaxSleepBooks) ++candidateCount;
    }
  }

  if (candidateCount == 0) return;

  const unsigned long startedAt = millis();
  const unsigned long deadlineMs = startedAt + kSleepSyncTotalBudgetMs;

  if (WiFi.status() != WL_CONNECTED) {
    WIFI_STORE.loadFromFile();
    const auto cred = WIFI_STORE.findCredential(WIFI_STORE.getLastConnectedSsid());
    if (!cred) return;
    if (showPopup) GUI.drawPopup(renderer, tr(STR_WEREAD_SYNCING_PROGRESS));
    WiFi.mode(WIFI_STA);
    WiFi.begin(cred->ssid.c_str(), cred->password.c_str());
    const unsigned long joinDeadline = startedAt + kSleepWifiJoinBudgetMs;
    while (WiFi.status() != WL_CONNECTED && static_cast<long>(millis() - joinDeadline) < 0) {
      delay(50);
    }
    if (WiFi.status() != WL_CONNECTED) {
      noteAutoWifiJoinFailed();
      LOG_INF("WRAuto", "Sleep Wi-Fi join timed out; preserving dirty state");
      return;
    }
    noteAutoWifiJoinSucceeded();
  }

  LOG_INF("WRAuto", "Sleep auto-sync start: books=%u managed=%u", unsigned(candidateCount), unsigned(managedMode));
  if (managedMode) {
    // Share ONE Keep-Alive CA-verified TLS session to wesync.ar0c.com across
    // both progress CAS (/api/v2/progress-jobs) and WRS1 time batch handoffs.
    WeReadHttpClient::Session sharedSession;
    auto ioBuffer = makeUniqueNoThrow<uint8_t[]>(4096);
    if (ioBuffer) {
      bool anyProgress = false;
      for (size_t i = 0; i < candidateCount; ++i) anyProgress |= candidates[i].needsProgress;
      if (anyProgress && static_cast<long>(millis() - deadlineMs) < 0) {
        WeReadClient::ManagedWeReadClient managed;
        char connectedAccount[64] = {};
        char connectedDevice[64] = {};
        if (managed.connect(ioBuffer.get(), 4096, connectedAccount, sizeof(connectedAccount), connectedDevice,
                            sizeof(connectedDevice), &sharedSession, kSleepRequestTimeoutMs)) {
          for (size_t i = 0; i < candidateCount; ++i) {
            if (!candidates[i].needsProgress || static_cast<long>(millis() - deadlineMs) >= 0) continue;
            pushManagedProgressOnSession(candidates[i], managed, sharedSession, ioBuffer.get(), 4096);
          }
        }
      }
      ioBuffer.reset();
    }

    for (size_t i = 0; i < candidateCount; ++i) {
      if (!candidates[i].needsTime || !candidates[i].owned || static_cast<long>(millis() - deadlineMs) >= 0) continue;
      const auto& owned = *candidates[i].owned;
      WeReadTimeSync::Source src(candidates[i].bookId, owned.source, owned.days.data(), owned.days.size(),
                                 owned.totalMs, true);
      WeReadTimeSync::handoffServiceOnSession(src, account, &sharedSession, kSleepRequestTimeoutMs, deadlineMs);
    }
    LOG_INF("WRAuto", "Sleep managed TLS stats: new=%u reused=%u elapsed_ms=%lu",
            unsigned(sharedSession.newConnections()), unsigned(sharedSession.reusedRequests()), millis() - startedAt);
    sharedSession.reset();
  } else {
    // Direct mode: progress CAS only during sleep; never run 30s/60s paced time uploads here.
    for (size_t i = 0; i < candidateCount; ++i) {
      if (!candidates[i].needsProgress || static_cast<long>(millis() - deadlineMs) >= 0) continue;
      pushDirectProgressBounded(candidates[i], deadlineMs);
      break;  // Keep direct sleep window tightly bounded to the active/most-recent book.
    }
  }
}

}  // namespace WeReadAutoSync

#else
namespace WeReadAutoSync {
bool canAttemptAutoWifi() { return false; }
void noteAutoWifiJoinFailed() {}
void noteAutoWifiJoinSucceeded() {}
bool hasSavedWifiCredential() { return false; }
void runSleepAutoSync(GfxRenderer&, int, bool, bool) {}
}  // namespace WeReadAutoSync
#endif
