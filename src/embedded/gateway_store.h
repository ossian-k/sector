#pragma once

#include <Arduino.h>
#include "espnow_link.h"

// Gateway-side v3 opaque file receiver.  It writes source bytes to .part,
// uses actual part length for resume, verifies the sealed-byte CRC, then
// atomically promotes the deterministic file-id path.
namespace gatewayStore {
typedef void (*InitProgressFn)(const char *stage, uint32_t count);
void init(const EspNowGatewayConfig &cfg, uint32_t gwBootId, bool reconcileDue,
          InitProgressFn progress = nullptr);
void onFrame(const uint8_t *peerMac, const uint8_t *data, size_t len);
void tick();
int runUploadPass(const String &deviceId, const String &mac,
                  void (*displayCallback)(const char *filename, int current, int total) = nullptr);
struct GatewayStoreStats {
    uint32_t filesBegun = 0;
    uint32_t dataFramesAccepted = 0;
    uint32_t duplicateFrames = 0;
    uint32_t futureGaps = 0;
    uint32_t filesStored = 0;
    uint32_t crcFailures = 0;
    uint32_t writeFailures = 0;
    uint32_t framesUnknownPeerDropped = 0;
    uint32_t crcSlices = 0;
    // Duplicate FILE_BEGINs absorbed without restarting an in-flight
    // verification. A climbing count is normal on a lossy link; what it must
    // not do is drag crcSlices up with it.
    uint32_t duplicateBegins = 0;
    uint32_t reconciledFiles = 0;
    uint32_t reconcileFailures = 0;
};
const GatewayStoreStats &stats();
void resetState();
}  // namespace gatewayStore
