#pragma once

class GfxRenderer;

namespace WeReadAutoSync {

// Shared 10-minute backoff after an automatic Wi-Fi join failure so offline
// reading (e.g., commuting) never repeatedly stalls trying to connect.
bool canAttemptAutoWifi();
void noteAutoWifiJoinFailed();
void noteAutoWifiJoinSucceeded();
bool hasSavedWifiCredential();

// Bounded (<=15s) pre-sleep sync window. Runs after reader progress and
// READING_STATS are flushed and BLE is stopped.
// - Managed mode: shares one CA-verified Keep-Alive Session to wesync.ar0c.com
//   for progress CAS (/api/v2/progress-jobs) + WRS1 time batch handoff.
// - Direct mode: progress CAS only (never blocks sleep for 30s/60s paced time).
// Never blocks entering deep sleep on network or credential failure.
void runSleepAutoSync(GfxRenderer& renderer, int batteryPercent, bool allowNetwork, bool showPopup = true);

}  // namespace WeReadAutoSync
