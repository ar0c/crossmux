#pragma once
#include "WeReadHttpClient.h"
#include "WeReadServiceBatch.h"

namespace WeReadTime {
class ServiceClient {
 public:
  enum class Result { Accepted, Confirmed, Review, Failed, Full };
  static bool configured();
  bool configure(const char* account = nullptr);
  bool connect(const char* account);
  void setSession(WeReadHttpClient::Session* session) { session_ = session; }
  void setTimeoutMs(int timeoutMs) { timeoutMs_ = timeoutMs > 0 ? timeoutMs : 15000; }
  const char* device() const { return device_; }
  const char* account() const { return account_; }
  // Runtime-only transport credential; never log or persist it outside config.
  const char* bearer() const { return token_; }
  Result exchange(const Identity& id, ServiceJournal& journal);
  // Validate the entire ordered response before the worker persists any receipt.
  Result exchangeBatch(const Identity& source, ServiceBatch& batch);
  bool supportsBatch() const { return batchLimit_ >= ServiceBatch::kMaxItems; }

 private:
  char account_[32]{}, device_[32]{}, token_[128]{};
  unsigned batchLimit_ = 0;
  WeReadHttpClient::Session* session_ = nullptr;
  int timeoutMs_ = 15000;
};

class ServicePairing {
 public:
  enum class PollState : uint8_t { Waiting, Approved, Rejected, Expired, Error };
  ServicePairing() = default;
  ~ServicePairing();
  ServicePairing(const ServicePairing&) = delete;
  ServicePairing& operator=(const ServicePairing&) = delete;

  bool start(const char* deviceName, const char* boardTag);
  PollState poll();
  bool saveAndVerify();

  const char* verifyUrl() const { return verifyUrl_; }
  const char* confirmCode() const { return confirmCode_; }
  const char* account() const { return account_; }
  void clear();

 private:
  char pairId_[40]{};
  char claimSecret_[72]{};
  char confirmCode_[12]{};
  char verifyUrl_[128]{};
  char account_[32]{};
  char device_[32]{};
  char token_[128]{};
};
}  // namespace WeReadTime
