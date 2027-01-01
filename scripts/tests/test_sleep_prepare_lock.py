"""Verify ActivityManager::prepareForSleep() and EpubReaderActivity::prepareForSleep() never re-enter RenderLock."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def extract_method(source: str, signature: str) -> str:
    start = source.index(signature)
    return source[start:source.index("\n}\n", start) + 3]


activity_mgr_src = (ROOT / "src/activities/ActivityManager.cpp").read_text(encoding="utf-8")
epub_reader_src = (ROOT / "src/activities/reader/EpubReaderActivity.cpp").read_text(encoding="utf-8")

harness = (
    r"""
#include <cassert>
#include <memory>
#include <vector>

#define ENABLE_CHINESE_VERSION 1

bool renderLocked = false;
int lockCount = 0;

struct RenderLock {
  RenderLock() {
    // Models FreeRTOS non-recursive xSemaphoreCreateMutex() (RenderLock in ActivityManager.cpp):
    // re-acquiring on the same task deadlocks indefinitely on device.
    assert(!renderLocked && "RenderLock re-entered while already held (self-deadlock)");
    renderLocked = true;
    ++lockCount;
  }
  template <class T>
  explicit RenderLock(T&) : RenderLock() {}
  ~RenderLock() { renderLocked = false; }
};

struct Activity {
  virtual ~Activity() = default;
  virtual void prepareForSleep() {}
};

struct ActivityManager {
  std::vector<std::unique_ptr<Activity>> stackActivities;
  std::unique_ptr<Activity> currentActivity;
  void prepareForSleep();
};

struct StatsStore {
  int ended = 0;
  int saved = 0;
  void endSession() { ++ended; }
  int getLastSessionSnapshot() const { return ended; }
  bool saveToFile() { ++saved; return true; }
} READING_STATS;

struct AchievementsStore {
  int recorded = 0;
  void recordSessionEnded(int) { ++recorded; }
} ACHIEVEMENTS;

struct Section {
  int currentPage = 7;
  int estimatedTotalPages() const { return 21; }
};

struct ChapterPosition {
  int pageIndex = 0;
  int totalPages = 0;
};

struct SavedPosition {
  int spineIndex = 0;
  int pageNumber = 0;
  int pageCount = 0;
};

struct ReaderActivity : Activity {
  int basePrepared = 0;
  void prepareForSleep() override {
    assert(renderLocked);
    ++basePrepared;
  }
};

struct EpubReaderActivity : ReaderActivity {
  bool sleepPrepared_ = false;
  int currentSpineIndex = 3;
  int nextPageNumber = 0;
  int cachedChapterTotalPageCount = 0;
  int footnoteDepth = 0;
  SavedPosition savedPositions[1]{};
  std::shared_ptr<int> epub = std::make_shared<int>(1);
  std::unique_ptr<Section> section = std::make_unique<Section>();

  int cancelCalls = 0;
  int saveCalls = 0;
  int flushCalls = 0;

  void cancelWeReadAutoPull(bool) { ++cancelCalls; }
  bool isViewingNonlinearSpine() const { return false; }
  ChapterPosition chapterPosition() const { return {0, 0}; }
  void saveProgress(int spine, int page, int total) {
    assert(renderLocked && spine == 3 && page == 7 && total == 21);
    ++saveCalls;
  }
  void flushWeReadSyncState() {
    assert(renderLocked);
    ++flushCalls;
  }
  void prepareForSleep() override;
};
"""
    + extract_method(activity_mgr_src, "void ActivityManager::prepareForSleep()")
    + "\n"
    + extract_method(epub_reader_src, "void EpubReaderActivity::prepareForSleep()")
    + r"""
int main() {
  ActivityManager manager;
  auto reader = std::make_unique<EpubReaderActivity>();
  auto* readerPtr = reader.get();
  manager.currentActivity = std::move(reader);

  manager.prepareForSleep();
  assert(!renderLocked);
  assert(lockCount == 1);
  assert(readerPtr->sleepPrepared_);
  assert(!readerPtr->section);
  assert(readerPtr->nextPageNumber == 7);
  assert(readerPtr->cachedChapterTotalPageCount == 21);
  assert(readerPtr->cancelCalls == 1);
  assert(readerPtr->saveCalls == 1);
  assert(readerPtr->flushCalls == 1);
  assert(readerPtr->basePrepared == 1);
  assert(READING_STATS.ended == 1 && READING_STATS.saved == 1 && ACHIEVEMENTS.recorded == 1);

  // Second call (e.g. deliverSleepPluginEvents calling prepareForSleep again) must stay idempotent and non-deadlocking.
  manager.prepareForSleep();
  assert(!renderLocked);
  assert(lockCount == 2);
  assert(readerPtr->saveCalls == 1);
  assert(readerPtr->flushCalls == 1);
  assert(READING_STATS.ended == 1 && READING_STATS.saved == 1 && ACHIEVEMENTS.recorded == 1);
  return 0;
}
"""
)

with tempfile.TemporaryDirectory() as directory:
    cpp = Path(directory) / "sleep-prepare-lock.cpp"
    cpp.write_text(harness, encoding="utf-8")
    binary = Path(directory) / "sleep-prepare-lock"
    subprocess.run(
        shlex.split(os.environ.get("CXX", "c++"))
        + ["-std=c++20", "-fno-exceptions", "-Wall", "-Wextra", "-Werror", str(cpp), "-o", str(binary)],
        check=True,
    )
    subprocess.run([str(binary)], check=True)
print("Sleep prepareForSleep lock contract: non-reentrant RenderLock and idempotency pass")
