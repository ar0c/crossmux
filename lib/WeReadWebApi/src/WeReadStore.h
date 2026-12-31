#pragma once

#include <HalStorage.h>

#include <cstddef>
#include <cstdint>
#include <string>

namespace WeReadStore {

using WorkCallback = void (*)(void*);

constexpr const char* kRoot = "/.crosspoint/weread";
constexpr const char* kDisclaimerAcceptancePath = "/.crosspoint/weread/disclaimer.accepted";
constexpr const char* kSessionPath = "/.crosspoint/weread/session.bin";
constexpr const char* kShelfPath = "/.crosspoint/weread/shelf.bin";
constexpr uint32_t kShelfMagic = 0x36535257;            // WRS6
constexpr uint32_t kTocMagic = 0x32545257;              // WRT2
constexpr uint32_t kImageMagic = 0x34495257;            // WRI4
constexpr uint32_t kImageWorkMagic = 0x31504957;        // WIP1
constexpr uint32_t kBookOptionsMagic = 0x314F5257;      // WRO1
constexpr uint32_t kBookDetailMagic = 0x31444257;       // WBD1
constexpr uint32_t kInitialProgressMagic = 0x31505257;  // WRP1
constexpr uint32_t kSyncStateMagic = 0x59535257;        // WRSY
constexpr uint16_t kIndexVersion = 1;
constexpr uint16_t kBookOptionsVersionV1 = 1;
constexpr uint16_t kBookOptionsVersion = 2;
constexpr uint16_t kBookDetailVersion = 1;
constexpr uint16_t kSyncStateVersion = 1;
constexpr uint8_t kSyncFlagLocalDirty = 1U << 0;
constexpr uint8_t kSyncFlagConflictPending = 1U << 1;
constexpr uint8_t kSyncFlagBaselinePendingVerify = 1U << 2;
constexpr uint8_t kSyncFlagPendingWindowEnd = 1U << 3;
constexpr uint32_t kOnlineWindowChapters = 5;
constexpr uint16_t kBookDetailHeaderSize = 1024;
constexpr uint32_t kMaxBookIntroBytes = 64 * 1024;
constexpr uint16_t kBookDetailIntroTruncated = 1U << 0;
constexpr uint32_t kLargeShelfThreshold = 500;
constexpr uint32_t kRecentShelfWindow = 20;
constexpr int kCoverThumbWidth = 112;
constexpr int kCoverThumbHeight = 164;

enum class ImagePolicy : uint8_t {
  Embed,
  Exclude,
};

enum class BookCacheMode : uint8_t {
  FullBook = 0,
  ManualRange = 1,
  OnlineWindow = 2,
};

enum class OnlineWindowAlign : uint8_t {
  Forward = 0,
  OverlapPrevious = 1,
  BackwardOverlapNext = 2,
};

struct BookOptions {
  uint32_t magic = kBookOptionsMagic;
  uint16_t version = kBookOptionsVersion;
  ImagePolicy imagePolicy = ImagePolicy::Embed;
  BookCacheMode cacheMode = BookCacheMode::FullBook;
  uint32_t firstChapter = 0;
  uint32_t lastChapter = 0;
  uint32_t totalChapters = 0;
  uint32_t reserved = 0;
};
static_assert(sizeof(BookOptions) == 24);

struct InitialProgress {
  uint32_t magic = kInitialProgressMagic;
  uint32_t millionths = 0;
};
static_assert(sizeof(InitialProgress) == 8);

struct SyncState {
  uint32_t magic = kSyncStateMagic;
  uint16_t version = kSyncStateVersion;
  uint8_t flags = 0;
  uint8_t reserved = 0;
  uint32_t baselineUpdateTime = 0;
  uint32_t baselineChapterOffset = 0;
  uint32_t baselineMillionths = 0;
  char baselineChapterUid[64] = {};
  uint32_t localChapterOffset = 0;
  uint32_t localTocIndex = 0;
  uint32_t crc32 = 0;

  bool localDirty() const { return (flags & kSyncFlagLocalDirty) != 0; }
  bool conflictPending() const { return (flags & kSyncFlagConflictPending) != 0; }
  bool baselinePendingVerify() const { return (flags & kSyncFlagBaselinePendingVerify) != 0; }
  bool pendingWindowEnd() const { return (flags & kSyncFlagPendingWindowEnd) != 0; }
};
static_assert(sizeof(SyncState) == 96);

enum class AutoSyncDecision : uint8_t {
  NoOp,
  ApplyRemote,
  UploadLocal,
  Conflict,
};

AutoSyncDecision decideAutoPull(const SyncState& state, bool hasSavedProgress, uint32_t remoteUpdateTime,
                                bool samePosition);
AutoSyncDecision decideAutoPush(const SyncState& state, uint32_t remoteUpdateTime, bool samePosition);

struct Session {
  char vid[64] = {};
  char skey[384] = {};
  char rt[384] = {};

  bool valid() const { return vid[0] != '\0' && skey[0] != '\0'; }
  void clear();
  bool setCookie(const char* name, const char* value, size_t valueLen);
  bool cookieHeader(char* out, size_t outSize) const;
};

struct ShelfRecord {
  char bookId[64] = {};
  char title[192] = {};
  char author[96] = {};
  char coverUrl[512] = {};
  uint32_t readUpdateTime = 0;
};
static_assert(sizeof(ShelfRecord) == 868);

struct BookRecord {
  char bookId[64] = {};
  char title[192] = {};
  char author[96] = {};
  uint32_t readUpdateTime = 0;
};
static_assert(sizeof(BookRecord) == 356);

BookRecord bookRecord(const ShelfRecord& shelf);

enum class ShelfSortResult : uint8_t {
  Ok,
  Degraded,
  StorageError,
};

struct BookDetailHeader {
  uint32_t magic = kBookDetailMagic;
  uint16_t version = kBookDetailVersion;
  uint16_t headerSize = kBookDetailHeaderSize;
  uint32_t introLength = 0;
  uint16_t newRating = 0;
  uint16_t flags = 0;
  uint32_t newRatingCount = 0;
  uint32_t totalWords = 0;
  char title[192] = {};
  char author[96] = {};
  char publisher[96] = {};
  char category[96] = {};
  char coverUrl[512] = {};
  uint8_t reserved[8] = {};
};
static_assert(sizeof(BookDetailHeader) == kBookDetailHeaderSize);

struct TocRecord {
  char chapterUid[64] = {};
  char title[192] = {};
  uint32_t wordCount = 0;
  uint32_t chapterIdx = 0;
  uint8_t paid = 0;
  uint8_t reserved[3] = {};
};
static_assert(sizeof(TocRecord) == 268);

struct ImageRecord {
  char href[64] = {};
  char url[512] = {};
};
static_assert(sizeof(ImageRecord) == 576);

enum class ImageWorkState : uint8_t {
  Pending,
  Complete,
  Skipped,
};

struct ImageWorkRecord {
  ImageRecord image;
  ImageWorkState state = ImageWorkState::Pending;
  uint8_t attempts = 0;
  uint8_t redirects = 0;
  uint8_t reserved = 0;
};
static_assert(sizeof(ImageWorkRecord) == 580);

class IndexWriter {
 public:
  bool begin(const std::string& finalPath, uint32_t magic, uint16_t recordSize);
  bool append(const void* record);
  bool finish();
  void abort();
  uint32_t count() const { return count_; }

 private:
  HalFile file_;
  std::string finalPath_;
  std::string tempPath_;
  uint32_t magic_ = 0;
  uint32_t count_ = 0;
  uint16_t recordSize_ = 0;
  bool active_ = false;
};

class BookDetailWriter {
 public:
  bool begin(const std::string& bookDir);
  bool appendIntro(const uint8_t* data, size_t len);
  bool finish(BookDetailHeader header);
  void abort();

 private:
  HalFile file_;
  std::string finalPath_;
  std::string partPath_;
  uint32_t introLength_ = 0;
  bool truncated_ = false;
  bool active_ = false;
};

bool ensureRoot();
bool hasAcceptedDisclaimer();
bool acceptDisclaimer();
bool loadSession(Session& session);
bool saveSession(const Session& session);
bool clearSession();
bool clearShelf();
bool clearCache();

bool openShelf(HalFile& file, uint32_t& count);
ShelfSortResult sortShelfByRecent();
ShelfSortResult promoteShelfBook(const char* bookId, uint32_t timestamp);
#ifdef CROSSPOINT_EMULATED
void failNextFullShelfSortAllocationForTest();
#endif
bool openToc(const std::string& path, HalFile& file, uint32_t& count);
bool openImageIndex(const std::string& path, HalFile& file, uint32_t& count);
bool openImageWorkIndex(const std::string& path, HalFile& file, uint32_t& count);
bool openImageWorkIndexForUpdate(const std::string& path, HalFile& file, uint32_t& count);
bool readShelfRecord(HalFile& file, uint32_t index, ShelfRecord& record);
bool readTocRecord(HalFile& file, uint32_t index, TocRecord& record);
bool readImageRecord(HalFile& file, uint32_t index, ImageRecord& record);
bool readImageWorkRecord(HalFile& file, uint32_t index, ImageWorkRecord& record);
bool updateImageWorkRecord(HalFile& file, uint32_t count, uint32_t index, const ImageWorkRecord& record);

std::string bookDirectory(const char* bookId);
std::string tocPath(const char* bookId);
std::string chapterPath(const std::string& bookDir, uint32_t chapterIndex);
std::string imageIndexPath(const std::string& bookDir, uint32_t chapterIndex);
std::string notesPath(const std::string& bookDir, uint32_t chapterIndex);
std::string imageWorkPath(const std::string& bookDir);
std::string optionsPath(const std::string& bookDir);
std::string syncStatePath(const std::string& bookDir);
std::string initialProgressPath(const char* bookId);
std::string detailPath(const std::string& bookDir);
std::string coverPath(const std::string& bookDir);
std::string finalBookPath(const ShelfRecord& book);
std::string finalBookPath(const BookRecord& book);
bool findBookIdForPath(const std::string& path, char* bookId, size_t bookIdSize);
bool findShelfBookById(const char* bookId, ShelfRecord& record);
bool computeOnlineWindow(uint32_t anchorChapter, uint32_t totalChapters, OnlineWindowAlign align,
                         uint32_t& firstChapter, uint32_t& lastChapter);
bool computeBookWordRange(const std::string& tocPath, uint32_t tocIndex, uint64_t& wordsBefore, uint32_t& chapterWords,
                          uint64_t& totalWords);
bool parseGeneratedChapterHref(const std::string& href, uint32_t& tocIndex);
bool mapFractionToChapter(const std::string& path, float fraction, TocRecord& chapter, uint32_t& chapterOffset);
bool mapVisibleOffsetToChapter(const std::string& path, uint32_t tocIndex, uint32_t visibleTextOffset,
                               TocRecord& chapter, uint32_t& chapterOffset, float& fraction);
bool mapNativeOffsetToChapter(const std::string& path, uint32_t tocIndex, uint32_t nativeOffset, TocRecord& chapter,
                              uint32_t& chapterOffset);
bool mapChapterToFraction(const std::string& path, const char* chapterUid, uint32_t chapterOffset, float& fraction);
bool mapChapterToPosition(const std::string& path, const char* chapterUid, uint32_t chapterOffset, uint32_t& tocIndex,
                          float& chapterFraction, float& bookFraction);

bool loadBookOptions(const std::string& bookDir, BookOptions& options);
bool saveBookOptions(const std::string& bookDir, const BookOptions& options);
bool loadSyncState(const std::string& bookDir, SyncState& state);
bool saveSyncState(const std::string& bookDir, SyncState state);
bool loadInitialProgress(const char* bookId, float& fraction);
bool saveInitialProgress(const char* bookId, float fraction);
bool clearInitialProgress(const char* bookId);
bool openBookDetail(const std::string& bookDir, BookDetailHeader& header, HalFile& file);
bool atomicReplace(const std::string& partPath, const std::string& finalPath);
bool looksLikeZip(const std::string& path);

class StoreOnlyZipWriter {
 public:
  bool begin(const std::string& outputPath, const std::string& centralPath, uint8_t* buffer, size_t bufferSize);
  bool addBuffer(const char* name, const uint8_t* data, size_t len);
  bool addFile(const char* name, const std::string& sourcePath, WorkCallback callback = nullptr,
               void* callbackContext = nullptr);
  bool finish(WorkCallback callback = nullptr, void* callbackContext = nullptr);
  void abort();

 private:
  struct CentralRecord {
    char name[96] = {};
    uint32_t crc = 0;
    uint32_t size = 0;
    uint32_t localOffset = 0;
    uint16_t flags = 0;
  };

  bool writeLocalHeader(const char* name, uint16_t flags, uint32_t crc, uint32_t size);
  bool appendCentral(const CentralRecord& record);
  bool writeCentralHeader(const CentralRecord& record);
  bool writeU16(HalFile& file, uint16_t value);
  bool writeU32(HalFile& file, uint32_t value);
  bool writeBytes(HalFile& file, const void* data, size_t len);

  HalFile output_;
  HalFile central_;
  uint8_t* buffer_ = nullptr;
  size_t bufferSize_ = 0;
  std::string outputPath_;
  std::string centralPath_;
  uint16_t entryCount_ = 0;
  bool active_ = false;
};

}  // namespace WeReadStore
