#pragma once
#include <stdint.h>

// Car-side v3 closed-file sender. The durable catalogue selects sealed files;
// records are never mirrored into a live ESP-NOW queue.
namespace espnowSync {
bool init(uint32_t bootId);
// `loopStartMs` is the runtime's absolute 100 ms logging-loop origin. Relay
// work is admitted only when its own 8 ms budget and the final 8 ms tail both
// still fit; a slow log write therefore sheds relay work instead of overrunning.
void tick(unsigned long loopStartMs);
struct EspNowSyncStats {
    uint32_t framesSent = 0;
    uint32_t acksReceived = 0;
    uint32_t filesStored = 0;
    uint32_t noProgressDeferrals = 0;
    uint32_t readAheadRefills = 0;
    uint32_t readFailures = 0;
    uint32_t restartsReceived = 0;
    uint32_t filesRelayBlocked = 0;
};
const EspNowSyncStats &stats();
void resetState();
}  // namespace espnowSync
